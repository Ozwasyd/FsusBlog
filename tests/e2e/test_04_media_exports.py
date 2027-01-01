"""E2E Domain 04: Private media, HTTP/2 sendfile, Canvas, DOCX/EPUB exports, governance & permanent trash purge."""
from __future__ import annotations

import hashlib
import http.client
import io
import json
import struct
import subprocess
import time
import unittest
import uuid
import zipfile
import zlib
from concurrent.futures import ThreadPoolExecutor
from threading import Barrier

from tests.e2e.base import isolated_stack, shared_stack
from tests.support.aeds_client import (
    aeds_text,
    decode_aeds,
    decode_mfa_challenge_result_proof,
    decode_passkey_login_begin,
    encode_aeds,
    make_tiny_png,
)


class MediaExportsAndGovernanceE2ETest(unittest.TestCase):
    def test_01_private_media_http2_parity_attach_and_409_guard(self) -> None:
        s = shared_stack()
        _, _, auth = s.ensure_admin()
        media_uuid = s.ensure_media_attached()

        st, hdr, _, listed = s.req("GET", "/api/v2/media/list.aeds", headers=auth)
        self.assertEqual(st, 200)
        self.assertIn("no-store", hdr.get("cache-control", ""))
        self.assertEqual(listed, s.media_list_raw)

        # HTTP/2 scheduled media list + sendfile_fd raw byte-for-byte parity
        h2_auth_args = [arg for item in auth.items() for arg in ("-H", f"{item[0]}: {item[1]}")]
        h2_media_out = s.tmpdir / "h2-media-list.bin"
        res = subprocess.run(
            ["curl", "--http2-prior-knowledge", "--fail", "--silent", "--show-error", "--noproxy", "*",
             "--max-time", "5", "--output", str(h2_media_out), "--write-out", "%{http_version}",
             *h2_auth_args, f"http://127.0.0.1:{s.h2_port}/api/v2/media/list.aeds"],
            capture_output=True, text=True, check=True, timeout=7,
        )
        self.assertEqual(res.stdout, "2")
        self.assertEqual(h2_media_out.read_bytes(), listed)

        st_raw, _, _, h1_media_raw = s.req("GET", f"/api/v2/media/raw/{media_uuid}", headers=auth)
        self.assertEqual(st_raw, 200)
        self.assertGreater(len(h1_media_raw), 0)
        h2_raw_out = s.tmpdir / "h2-media-raw.bin"
        res = subprocess.run(
            ["curl", "--http2-prior-knowledge", "--fail", "--silent", "--show-error", "--noproxy", "*",
             "--max-time", "5", "--output", str(h2_raw_out), "--write-out", "%{http_version}",
             *h2_auth_args, f"http://127.0.0.1:{s.h2_port}/api/v2/media/raw/{media_uuid}"],
            capture_output=True, text=True, check=True, timeout=7,
        )
        self.assertEqual(res.stdout, "2")
        self.assertEqual(h2_raw_out.read_bytes(), h1_media_raw)

        m_pay = decode_aeds(s.media_list_raw)[1]
        before = struct.unpack_from("<q", m_pay, 41)[0]
        # PrivateMediaItems v2 encodes UTC Unix milliseconds (not legacy .NET 100ns ticks).
        self.assertGreaterEqual(before, 1_577_836_800_000)
        self.assertLessEqual(before, 4_102_444_800_000)
        st, _, _, older = s.req("GET", f"/api/v2/media/list.aeds?before={before}&beforeId={media_uuid}", headers=auth)
        self.assertEqual(st, 200)
        self.assertEqual(struct.unpack_from("<i", decode_aeds(older)[1], 5)[0], 0)
        # Legacy .NET ticks out-of-range cursor must be rejected fail-closed with 400.
        st_bad, _, _, _ = s.req(
            "GET",
            f"/api/v2/media/list.aeds?before={before * 10000 + 621355968000000000}&beforeId={media_uuid}",
            headers=auth,
        )
        self.assertEqual(st_bad, 400)

        # EnsureUnreferenced blocks PrivateMediaRemove with 409
        st, _, _, _ = s.req("POST", f"/api/v2/media/{media_uuid}/remove.aeds", b"", auth)
        self.assertEqual(st, 409)

    def test_resumable_finalize_is_idempotent_under_concurrency(self) -> None:
        with isolated_stack() as s:
            _, _, auth = s.ensure_admin()
            png = make_tiny_png()
            part_headers = {**auth, "X-Fsus-Private-Media-SHA256": hashlib.sha384(png).hexdigest()}
            status, _, _, raw = s.req(
                "POST", f"/api/v2/media/resumable/begin.aeds?name=resume.png&type=image%2Fpng&length={len(png)}",
                b"", {**part_headers, "X-Fsus-Client-Mutation-Id": str(uuid.uuid4())},
            )
            self.assertEqual(status, 200)
            upload_id = uuid.UUID(bytes=decode_aeds(raw)[1][:16])
            prefix = f"/api/v2/media/resumable/{upload_id}"
            self.assertEqual(s.req("POST", f"{prefix}/finalize.aeds", b"", auth)[0], 400)
            self.assertEqual(s.req("PUT", f"{prefix}/parts/0.aeds?offset=0", png, part_headers)[0], 200)

            rendezvous = Barrier(2)

            def finalize() -> tuple[int, bytes]:
                rendezvous.wait(timeout=5)
                status, _, _, payload = s.req("POST", f"{prefix}/finalize.aeds", b"", auth)
                return status, payload

            with ThreadPoolExecutor(max_workers=2) as workers:
                first, second = [future.result() for future in (workers.submit(finalize), workers.submit(finalize))]
            self.assertEqual(first[0], 200)
            self.assertEqual(second, first)
            retry_status, _, _, retry = s.req("POST", f"{prefix}/finalize.aeds", b"", auth)
            self.assertEqual((retry_status, retry), first)

            # A completed manifest determines the retry response even when
            # stale fragment rows remain in a restored database.
            stale_part = b"stale fragment"
            s.sql(
                "INSERT INTO public.private_media_upload_part (upload_id, part, digest, bytes) "
                f"VALUES ('{upload_id}', 0, decode('{hashlib.sha384(stale_part).hexdigest()}', 'hex'), "
                f"decode('{stale_part.hex()}', 'hex'))"
            )
            stale_status, _, _, stale_retry = s.req("POST", f"{prefix}/finalize.aeds", b"", auth)
            self.assertEqual((stale_status, stale_retry), first)
            self.assertEqual(
                s.sql(f"SELECT count(*) FROM public.private_media_upload_part WHERE upload_id = '{upload_id}'"),
                "1",
            )
            self.assertEqual(s.sql("SELECT count(*) FROM public.private_media"), "1")
            private_files = [p for p in (s.data_dir / "private-media").iterdir() if p.is_file()]
            self.assertEqual(len(private_files), 1)

    def test_resumable_finalize_short_tail_and_error_paths_preserve_connection_sync(self) -> None:
        with isolated_stack(extra_env={"FSUSBLOG_DB_POOL_SIZE": "1"}) as s:
            _, _, auth = s.ensure_admin()

            # Build a valid multi-part PNG with 2 full 64 KiB parts + a short trailing part (~10 KiB)
            def make_uncompressed_png(width: int, height: int, seed: int) -> bytes:
                def chunk(tag: bytes, data: bytes) -> bytes:
                    return (
                        struct.pack(">I", len(data))
                        + tag
                        + data
                        + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)
                    )

                ihdr = struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0)
                row = b"\x00" + bytes(((i * 29 + seed * 11) & 0xFF) for i in range(width * 4))
                idat = zlib.compress(row * height, level=0)
                return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", idat) + chunk(b"IEND", b"")

            def begin_upload(name: str, total_len: int, digest_hex: str, part_size: int = 65536) -> uuid.UUID:
                st, _, _, raw = s.req(
                    "POST",
                    f"/api/v2/media/resumable/begin.aeds?name={name}&type=image%2Fpng&length={total_len}&partSize={part_size}",
                    b"",
                    {
                        **auth,
                        "X-Fsus-Private-Media-SHA256": digest_hex,
                        "X-Fsus-Client-Mutation-Id": str(uuid.uuid4()),
                    },
                )
                self.assertEqual(st, 200)
                return uuid.UUID(bytes=decode_aeds(raw)[1][:16])

            def put_part(uid: uuid.UUID, part_no: int, offset: int, data: bytes) -> None:
                st, _, _, _ = s.req(
                    "PUT",
                    f"/api/v2/media/resumable/{uid}/parts/{part_no}.aeds?offset={offset}",
                    data,
                    {**auth, "X-Fsus-Private-Media-SHA256": hashlib.sha384(data).hexdigest()},
                )
                self.assertEqual(st, 200)

            part_size = 65536
            png = make_uncompressed_png(192, 184, 1)  # ~141 KiB = 2 x 65536 + short final part
            self.assertGreater(len(png), 2 * part_size)
            self.assertNotEqual(len(png) % part_size, 0)
            full_dig = hashlib.sha384(png).hexdigest()

            # 1. Missing upload ID -> 404
            self.assertEqual(s.req("POST", f"/api/v2/media/resumable/{uuid.uuid4()}/finalize.aeds", b"", auth)[0], 404)

            # 1b. Upload owned by another principal -> 404 NotFound (authorization enforced before assembly)
            s.cli_json("admin-identity", "bootstrap", "other-owner")
            other_owner = s.sql("SELECT id FROM public.blog_user WHERE name = 'other-owner'")
            other_uid = uuid.uuid4()
            s.sql(
                f"INSERT INTO public.private_media_upload (id, owner_id, command_id, name, format, length, part_size, digest, expires_at) "
                f"VALUES ('{other_uid}', '{other_owner}', '{uuid.uuid4()}', 'foreign.png', 1, {len(png)}, {part_size}, "
                f"decode('{full_dig}', 'hex'), clock_timestamp() + interval '1 hour')"
            )
            foreign_part = bytes([0x21]) * part_size
            s.sql(
                f"INSERT INTO public.private_media_upload_part (upload_id, part, digest, bytes) "
                f"VALUES ('{other_uid}', 0, decode('{hashlib.sha384(foreign_part).hexdigest()}', 'hex'), "
                f"decode(repeat('21', {part_size}), 'hex'))"
            )
            self.assertEqual(s.req("POST", f"/api/v2/media/resumable/{other_uid}/finalize.aeds", b"", auth)[0], 404)
            self.assertEqual(
                s.sql(f"SELECT octet_length(bytes) FROM public.private_media_upload_part WHERE upload_id = '{other_uid}'"),
                str(part_size),
            )

            # 2. Gap (parts 0 and 2 uploaded, part 1 omitted) -> 409 Conflict
            gap_uid = begin_upload("gap.png", len(png), full_dig, part_size)
            put_part(gap_uid, 0, 0, png[:part_size])
            put_part(gap_uid, 2, 2 * part_size, png[2 * part_size:])
            self.assertEqual(s.req("POST", f"/api/v2/media/resumable/{gap_uid}/finalize.aeds", b"", auth)[0], 409)

            # 3. Overrun (part bytes exceed declared manifest length) -> 400 Invalid
            over_uid = begin_upload("over.png", 100, full_dig, part_size)
            put_part(over_uid, 0, 0, png[:128])
            put_part(over_uid, 1, part_size, png[128:256])
            self.assertEqual(s.req("POST", f"/api/v2/media/resumable/{over_uid}/finalize.aeds", b"", auth)[0], 400)

            # 4. Underrun (missing trailing part) -> 400 Invalid
            under_uid = begin_upload("under.png", len(png), full_dig, part_size)
            put_part(under_uid, 0, 0, png[:part_size])
            self.assertEqual(s.req("POST", f"/api/v2/media/resumable/{under_uid}/finalize.aeds", b"", auth)[0], 400)

            # 5. Incorrect SHA-384 digest -> 400 Invalid
            wrong_dig = hashlib.sha384(b"wrong-digest-bytes").hexdigest()
            bad_dig_uid = begin_upload("baddig.png", len(png), wrong_dig, part_size)
            for idx, off in enumerate(range(0, len(png), part_size)):
                put_part(bad_dig_uid, idx, off, png[off:off + part_size])
            self.assertEqual(s.req("POST", f"/api/v2/media/resumable/{bad_dig_uid}/finalize.aeds", b"", auth)[0], 400)

            # 6. Valid multi-part upload with short final part succeeds on the SAME 1-slot PG pool
            #    proving connection synchronization survived every earlier pipeline error!
            ok_uid = begin_upload("short_tail.png", len(png), full_dig, part_size)
            for idx, off in enumerate(range(0, len(png), part_size)):
                put_part(ok_uid, idx, off, png[off:off + part_size])
            st, _, _, ok_raw = s.req("POST", f"/api/v2/media/resumable/{ok_uid}/finalize.aeds", b"", auth)
            self.assertEqual(st, 200)
            self.assertEqual(decode_aeds(ok_raw)[0], 32795)
            # Idempotent retry of completed upload returns identical payload
            st_re, _, _, re_raw = s.req("POST", f"/api/v2/media/resumable/{ok_uid}/finalize.aeds", b"", auth)
            self.assertEqual((st_re, re_raw), (200, ok_raw))
            self.assertEqual(s.sql("SELECT count(*) FROM public.private_media"), "1")
            private_files = [p for p in (s.data_dir / "private-media").iterdir() if p.is_file()]
            self.assertEqual(len(private_files), 1)

    def test_02_canvas_workspace_and_async_document_exports_with_recovery(self) -> None:
        s = shared_stack()
        _, _, auth = s.ensure_admin()
        art_id, art2_id = s.ensure_articles()
        media_uuid = s.ensure_media_attached()
        cur_rev = int(s.sql(f"SELECT revision FROM public.article WHERE id = {art_id}"))

        # Canvas Create + List + Portable .fsuscanvas Bundle Export
        canvas_uuid = uuid.uuid4()
        edge_uuid = uuid.uuid4()
        c_create = encode_aeds(32773, canvas_uuid.bytes + edge_uuid.bytes + struct.pack("<ii", art_id, art2_id))
        st, _, _, raw = s.req("POST", "/api/v2/authoring/canvas/create.aeds", c_create, auth)
        self.assertEqual((st, decode_aeds(raw)[0]), (200, 32774))
        st, _, _, raw = s.req("GET", "/api/v2/authoring/canvas/documents.aeds", headers=auth)
        self.assertEqual((st, decode_aeds(raw)[0]), (200, 32812))
        st, bundle_hdrs, _, bundle_raw = s.req("GET", f"/api/v2/authoring/canvas/documents/{canvas_uuid}/bundle", headers=auth)
        self.assertEqual(st, 200)
        self.assertIn("application/vnd.fsus.canvas+json", bundle_hdrs.get("content-type", ""))
        self.assertIn("nodes", json.loads(bundle_raw))

        # Workspace Layout + Recent Opens + Author Full-Text Search
        lay_pay = struct.pack("<iqii", 1, 0, art_id, 1) + struct.pack("<i", art_id) + b"\x01"
        st, _, _, raw = s.req("POST", "/api/v2/authoring/workspace/layout.aeds", encode_aeds(32914, lay_pay), auth)
        self.assertEqual((st, decode_aeds(raw)[0]), (200, 32913))
        ro_pay = struct.pack("<iq", 1, 0) + uuid.uuid4().bytes + struct.pack("<iq", art_id, cur_rev)
        st, _, _, raw = s.req("POST", "/api/v2/authoring/recent-opens.aeds", encode_aeds(32959, ro_pay), auth)
        self.assertEqual((st, decode_aeds(raw)[0]), (200, 32960))
        st, _, _, _ = s.req("POST", "/api/v2/authoring/full-text/search.aeds", encode_aeds(33006, aeds_text("引擎")), auth)
        self.assertEqual(st, 200)

        # DOCX and EPUB exports preserve exact stored image bytes
        expected_image = (s.data_dir / "private-media" / str(media_uuid)).read_bytes()
        last_exp_tid = None
        for fmt, image_prefix in ((3, "word/media/image1."), (4, "OEBPS/images/img1.")):
            exp_tid = uuid.uuid4()
            last_exp_tid = exp_tid
            exp_create = encode_aeds(33044, exp_tid.bytes + struct.pack("<iqqB", art_id, cur_rev, cur_rev, fmt))
            st, _, _, _ = s.req("POST", "/api/v2/authoring/document-exports/create.aeds", exp_create, auth)
            self.assertEqual(st, 200)
            dl_bytes = b""
            for _ in range(25):
                st, _, _, dl_bytes = s.req(
                    "POST", "/api/v2/authoring/document-exports/download.aeds", encode_aeds(33045, exp_tid.bytes), auth
                )
                if st == 200:
                    break
                time.sleep(0.25)
            self.assertEqual(st, 200, f"Async document export (format={fmt}) failed")
            with zipfile.ZipFile(io.BytesIO(dl_bytes)) as archive:
                self.assertIsNone(archive.testzip())
                images = [entry for entry in archive.infolist() if entry.filename.startswith(image_prefix)]
                self.assertEqual(len(images), 1)
                self.assertEqual(images[0].compress_type, zipfile.ZIP_STORED)
                self.assertEqual(archive.read(images[0]), expected_image)

        # Abandoned running export reclaimed + expired queued export pruned
        abandoned_id, expired_id = uuid.uuid4(), uuid.uuid4()
        for task_id, state, created_age, expires_in in (
            (abandoned_id, 2, "2 minutes", "10 minutes"),
            (expired_id, 1, "4 minutes", "-2 minutes"),
        ):
            start_sql = "clock_timestamp() - interval '1 minute'" if state == 2 else "NULL"
            inserted = s.sql(
                "INSERT INTO public.author_document_export "
                "(owner_id,id,article_id,expected_revision,source_revision,author_generation,format,state,created_at,started_at,expires_at,source_digest) "
                f"SELECT owner_id,'{task_id}',article_id,expected_revision,source_revision,author_generation,1,{state},"
                f"clock_timestamp() - interval '{created_age}',{start_sql},clock_timestamp() + interval '{expires_in}',source_digest "
                f"FROM public.author_document_export WHERE id = '{last_exp_tid}' RETURNING id"
            )
            self.assertIn(str(task_id), inserted)

        exported = b""
        for _ in range(25):
            st, _, _, exported = s.req(
                "POST", "/api/v2/authoring/document-exports/download.aeds", encode_aeds(33045, abandoned_id.bytes), auth
            )
            if st == 200:
                break
            time.sleep(0.25)
        self.assertEqual(st, 200)
        self.assertIn(s.art_title.encode(), exported)

        for _ in range(25):
            if s.sql(f"SELECT count(*) FROM public.author_document_export WHERE id = '{expired_id}'") == "0":
                break
            time.sleep(0.25)
        else:
            self.fail("Expired export must be pruned, not rendered")

    def test_03_admin_governance_and_permanent_trash_purge(self) -> None:
        s = shared_stack()
        admin_key, _, auth = s.ensure_admin()
        s.ensure_articles()

        for path, ftype in (
            ("/api/v2/admin/identity/articles.aeds", 32840),
            ("/api/v2/admin/identity/taxonomy/categories.aeds", 32864),
            (f"/api/v2/admin/identity/taxonomy/categories.aeds?dependency={s.cat_id}", 33070),
            ("/api/v2/admin/identity/site-traffic.aeds", 33071),
            ("/api/v2/admin/identity/inbox.aeds", 32896),
        ):
            st, _, _, raw = s.req("GET", path, headers=auth)
            self.assertEqual((st, decode_aeds(raw)[0]), (200, ftype), path)

        st, _, _, raw = s.req("POST", f"/api/v2/admin/identity/taxonomy/categories/{s.cat_id}/delete.aeds", b"", auth)
        self.assertEqual((st, decode_aeds(raw)[0]), (409, 251))

        # V2.1.0 Permanent Trash Purge (Availability -> Preview -> Step-Up -> Execute)
        st, _, _, _ = s.req("GET", "/api/v2/admin/identity/articles/trash/purge/available.aeds", headers=auth)
        self.assertEqual(st, 204)

        td_title, td_body = aeds_text("Disposable Trash Purge Article"), aeds_text("Temporary body to purge.")
        td_draft = struct.pack("<iq", 0, 0) + uuid.uuid4().bytes + td_title + td_body
        st, _, _, raw = s.req("POST", "/api/v2/authoring/save.aeds", encode_aeds(32771, td_draft), auth)
        self.assertEqual(st, 200)
        td_id, td_rev = struct.unpack_from("<iq", decode_aeds(raw)[1])
        td_del = struct.pack("<iq", td_id, td_rev) + uuid.uuid4().bytes + td_title + td_body
        st, _, _, _ = s.req("POST", "/api/v2/authoring/delete.aeds", encode_aeds(32771, td_del), auth)
        self.assertEqual(st, 200)

        td_rev = int(s.sql(f"SELECT revision FROM public.article WHERE id={td_id}"))
        st, _, _, raw = s.req(
            "GET", f"/api/v2/admin/identity/articles/trash/purge/preview.aeds?articleId={td_id}&revision={td_rev}", headers=auth
        )
        self.assertEqual((st, decode_aeds(raw)[0]), (200, 33082))

        purge_intent = encode_aeds(33083, struct.pack("<iqB", td_id, td_rev, 1) + uuid.uuid4().bytes)
        st, _, _, raw = s.req("POST", "/api/v2/admin/identity/articles/trash/purge/step-up/begin.aeds", purge_intent, auth)
        self.assertEqual(st, 200)
        ps_state, _, ps_chall = decode_passkey_login_begin(raw)
        ps_assert = admin_key.make_assertion(ps_state, ps_chall, discoverable=False)
        st, _, _, raw = s.req("POST", "/api/v2/admin/identity/articles/trash/purge/step-up/complete.aeds", ps_assert, auth)
        self.assertEqual(st, 200)
        ps_proof = decode_mfa_challenge_result_proof(raw)
        st, _, _, raw = s.req(
            "POST", "/api/v2/admin/identity/articles/trash/purge/execute.aeds", purge_intent,
            {**auth, "X-Fsus-Mfa-Proof": ps_proof},
        )
        self.assertEqual((st, decode_aeds(raw)[0]), (200, 33084))

    def test_parked_draft_metadata(self) -> None:
        with isolated_stack() as s:
            _, _, auth = s.ensure_admin()
            _, _, reader = s.ensure_reader()
            article, other = s.ensure_articles()
            s.sql(f"""UPDATE public.article SET owner_id = (SELECT id FROM public.blog_user WHERE role = 'user' LIMIT 1)
                      WHERE id = {other}""")
            s.restart_server(extra_env={"FSUSBLOG_DB_POOL_SIZE": "1", "FSUSBLOG_WORK_THREADS": "1"})
            base = f"/api/v2/authoring/draft/{article}/"
            invalid = {**auth, "X-Fsus-Admin-Permission-Session": "invalid"}
            frames = {}
            for name, frame in (("rights.aeds", 32860), ("backdrop.aeds", 33087)):
                path = base + name
                st, headers, _, raw = s.req("GET", path, headers=auth)
                self.assertEqual(st, 200)
                self.assertEqual(decode_aeds(raw)[0], frame)
                self.assertIn("no-store", headers["cache-control"])
                frames[name] = raw
                h2 = subprocess.run(
                    ["curl", "--http2-prior-knowledge", "--fail", "--silent", "--noproxy", "*",
                     "--header", "@-", "--write-out", "%{http_version}", s.origin + path],
                    input="".join(f"{key}: {value}\n" for key, value in auth.items()).encode(),
                    capture_output=True, check=True, timeout=7,
                )
                self.assertEqual(h2.stdout, raw + b"2")
                self.assertEqual(s.req("GET", path, headers=reader)[0], 401)
                self.assertEqual(s.req("GET", path, headers=invalid)[0], 403)
                self.assertEqual(s.req("GET", f"/api/v2/authoring/draft/{other}/{name}", headers=auth)[0], 404)
            self.assertEqual(s.req("GET", base + "backdrop.aeds?revision=0", headers=auth)[0], 400)
            self.assertEqual(s.req("GET", base + f"backdrop.aeds?revision={s.art_rev + 1}", headers=auth)[0], 404)

            # Hold only the rights table. A blocked SQL read must leave the
            # sole worker available to reject bad credentials and expire a
            # second request waiting for the only connection.
            with subprocess.Popen(
                s.psql_cmd(as_superuser=True) + ["-X", "-qAt", "-v", "ON_ERROR_STOP=1"],
                env=s.env, text=True, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
            ) as lock:
                assert lock.stdin and lock.stdout
                lock.stdin.write("BEGIN; LOCK public.article_revision_rights IN ACCESS EXCLUSIVE MODE; SELECT 1;\n")
                lock.stdin.flush()
                self.assertEqual(lock.stdout.readline().strip(), "1")
                blocked = http.client.HTTPConnection("127.0.0.1", s.http_port, timeout=5)
                try:
                    blocked.request("GET", base + "rights.aeds", headers=auth)
                    until = time.monotonic() + 3
                    while s.admin_sql("""SELECT EXISTS(SELECT FROM pg_stat_activity
                            WHERE wait_event_type = 'Lock' AND query LIKE '%article_revision_rights%')""") != "t":
                        self.assertLess(time.monotonic(), until, "Rights read did not reach PostgreSQL")
                        time.sleep(0.02)
                    path = base + "backdrop.aeds"
                    self.assertEqual(s.req("GET", path, headers=invalid, timeout=1)[0], 403)
                    self.assertEqual(s.req("GET", path, headers=auth, timeout=4)[0], 503)
                finally:
                    blocked.close()
                # Disconnect discards the unsynchronized socket, allowing
                # a fresh connection before the blocked SQL can finish.
                st, _, _, raw = s.req("GET", path, headers=auth, timeout=3)
                self.assertEqual((st, raw), (200, frames["backdrop.aeds"]))
            st, _, _, raw = s.req("GET", base + "rights.aeds", headers=auth)
            self.assertEqual((st, raw), (200, frames["rights.aeds"]))

    def test_04_draft_revision_metadata_comparison(self) -> None:
        s = shared_stack()
        _, _, auth = s.ensure_admin()
        _, _, reader = s.ensure_reader()
        cover = s.ensure_media_attached()
        draft = struct.pack("<iq", 0, 0) + uuid.uuid4().bytes + aeds_text("Metadata comparison fixture") + aeds_text("Draft")
        st, _, _, raw = s.req("POST", "/api/v2/authoring/save.aeds", encode_aeds(32771, draft), auth)
        self.assertEqual(st, 200)
        article_id, revision = struct.unpack_from("<iq", decode_aeds(raw)[1])
        self.assertEqual(revision, 1)

        taxonomy_path = f"/api/v2/authoring/draft/{article_id}/taxonomy.aeds"
        st, hdr, _, raw = s.req("GET", taxonomy_path, headers=auth)
        self.assertEqual((st, raw), (200, encode_aeds(32790, struct.pack("<iqii", article_id, revision, 0, 0))))
        self.assertIn("no-store", hdr["cache-control"])

        # Exercise long bodies, a missing revision, and metadata on both sides of the comparison.
        escaped_tag = 'Metadata, "quoted" {标签}\\'
        s.sql(f"""
            BEGIN;
            UPDATE public.article_revision SET body = repeat('Earlier draft body. ', 8192)
                WHERE article_id = {article_id} AND revision = 1;
            INSERT INTO public.article_revision (article_id, revision, title, body, happened_at, author_summary)
                VALUES ({article_id}, 3, 'Metadata comparison fixture', repeat('Current draft body. ', 8192), now(), '当前摘要');
            UPDATE public.article SET revision = 3, body = repeat('Current draft body. ', 8192) WHERE id = {article_id};
            INSERT INTO public.tag (id, name)
                SELECT n, CASE n WHEN 2033 THEN $tag${escaped_tag}$tag$ WHEN 2034 THEN 'NULL'
                                  ELSE 'Metadata fixture tag ' || n END
                FROM generate_series(2033, 2065) n;
            INSERT INTO public.article_revision_tag
                SELECT {article_id}, 3, n FROM generate_series(2065, 2033, -1) n;
            INSERT INTO public.article_revision_category VALUES ({article_id}, 3, {s.cat_id});
            INSERT INTO public.article_revision_media VALUES ({article_id}, 1, '{cover}');
            INSERT INTO public.article_revision_cover VALUES ({article_id}, 1, '{cover}');
            COMMIT;
        """)

        path = f"/api/v2/authoring/draft/{article_id}/revisions"
        tags = {2033: escaped_tag, 2034: "NULL"}
        expected = encode_aeds(
            33068,
            struct.pack("<iqq", article_id, 3, 1) + aeds_text("当前摘要") + struct.pack("<i", s.cat_id)
            + aeds_text("系统内核") + struct.pack("<i", 32)
            + b"".join(struct.pack("<i", tag) + aeds_text(tags.get(tag, f"Metadata fixture tag {tag}"))
                       for tag in range(2033, 2065))
            + aeds_text("") + struct.pack("<ii", 0, 0),
        )
        for query in ("?map=metadata", "?map=metadata&revision=3"):
            st, hdr, _, raw = s.req("GET", f"{path}/1.aeds{query}", headers=auth)
            self.assertEqual((st, raw), (200, expected))
            self.assertIn("no-store", hdr["cache-control"])
            self.assertEqual(hdr["x-fsus-article-cover"], "none")
            self.assertEqual(hdr["x-fsus-source-article-cover"], str(cover))

        st, _, _, raw = s.req("GET", f"{path}/1.aeds?revision=3", headers=auth)
        self.assertEqual(st, 200)
        frame_type, payload = decode_aeds(raw)
        self.assertEqual(frame_type, 32801)
        self.assertIn(b"Earlier draft body. " * 8192, payload)
        self.assertIn(b"Current draft body. " * 8192, payload)

        for source, expected_revision, status, message in (
            (3, "stale", 409, b"Draft revision changed."),
            (3, "3", 400, b"Source revision must be older than current revision."),
            (2, "3", 404, b"Source revision not found."),
        ):
            st, _, _, raw = s.req("GET", f"{path}/{source}.aeds?map=metadata&revision={expected_revision}", headers=auth)
            self.assertEqual(st, status)
            self.assertIn(message, decode_aeds(raw)[1])

        st, _, _, _ = s.req("GET", f"{path}/1.aeds?map=metadata", headers=reader)
        self.assertEqual(st, 401)
        self.assertEqual(s.req("GET", taxonomy_path, headers=reader)[0], 401)
        s.sql(f"""UPDATE public.article SET owner_id = (SELECT id FROM public.blog_user WHERE role = 'user' LIMIT 1)
                  WHERE id = {article_id}""")
        st, _, _, raw = s.req("GET", f"{path}/3.aeds?map=metadata&revision=stale", headers=auth)
        self.assertEqual(st, 404)
        self.assertIn(b"Article not found.", decode_aeds(raw)[1])
        st, _, _, raw = s.req("GET", taxonomy_path, headers=auth)
        self.assertEqual(st, 404)
        self.assertIn(b"Draft not found.", decode_aeds(raw)[1])

    def test_05_taxonomy_assignment_inherits_metadata_and_rolls_back(self) -> None:
        with isolated_stack(prefix="fsusv3_taxonomy_") as s:
            _, _, auth = s.ensure_admin()
            article_id, _ = s.ensure_articles()
            cover = s.ensure_media_attached()
            revision = s.art_rev
            next_revision = revision + 1
            holder = s.sql(f"""
                INSERT INTO public.article_revision_cover VALUES ({article_id}, {revision}, '{cover}');
                UPDATE public.article_revision_rights
                SET copyright_holder = 'Fixture author', copyright_year = 2026,
                    rights_statement = 'Fixture rights statement', max_excerpt_chars = 256, allow_code_copy = false
                WHERE article_id = {article_id} AND revision = {revision}
                RETURNING copyright_holder;
            """)
            self.assertEqual(holder, "Fixture author")
            published_sql = f"""
                SELECT concat_ws(':', a.published_revision, a.publication_count, p.revision, p.publication_id,
                    (SELECT count(*) FROM public.blog_outbox WHERE article_id = a.id))
                FROM public.article a JOIN public.article_publication p ON p.article_id = a.id
                WHERE a.id = {article_id}
            """
            published = s.sql(published_sql)
            self.assertTrue(published)

            assignment_path = "/api/v2/authoring/taxonomy/assign.aeds"
            taxonomy_path = f"/api/v2/authoring/draft/{article_id}/taxonomy.aeds"
            st, _, _, original = s.req("GET", taxonomy_path, headers=auth)
            self.assertEqual(st, 200)
            missing_tag = int(s.sql("SELECT COALESCE(max(id), 0) + 1 FROM public.tag"))
            assignment = struct.pack("<iq", article_id, revision) + uuid.uuid4().bytes
            invalid_tags = struct.pack("<iiii", s.cat_id, 2, s.tag_ids[0], missing_tag)
            st, _, _, raw = s.req("POST", assignment_path, encode_aeds(32791, assignment + invalid_tags), auth)
            self.assertEqual(st, 500, raw)
            self.assertEqual(s.sql(f"SELECT revision FROM public.article WHERE id = {article_id}"), str(revision))
            self.assertEqual(s.sql(
                f"SELECT count(*) FROM public.article_revision WHERE article_id = {article_id} AND revision = {next_revision}"
            ), "0")
            st, _, _, raw = s.req("GET", taxonomy_path, headers=auth)
            self.assertEqual((st, raw), (200, original))
            self.assertEqual(s.sql(published_sql), published)

            first_tag, second_tag = sorted(s.tag_ids[:2], reverse=True)
            new_taxonomy = struct.pack("<iiii", 0, 2, first_tag, second_tag)
            new_assignment = struct.pack("<iq", article_id, revision) + uuid.uuid4().bytes + new_taxonomy
            st, hdr, _, raw = s.req("POST", assignment_path, encode_aeds(32791, new_assignment), auth)
            coordinates = struct.pack("<iq", article_id, next_revision)
            self.assertEqual((st, raw), (200, encode_aeds(32790, coordinates + new_taxonomy)))
            self.assertIn("no-store", hdr["cache-control"])
            sorted_taxonomy = struct.pack("<iiii", 0, 2, second_tag, first_tag)
            st, _, _, raw = s.req("GET", taxonomy_path, headers=auth)
            self.assertEqual((st, raw), (200, encode_aeds(32790, coordinates + sorted_taxonomy)))
            self.assertEqual(s.sql(published_sql), published)
            self.assertEqual(s.sql(f"""
                SELECT a.revision = r.revision AND a.title = old.title AND a.body = old.body
                   AND r.title = old.title AND r.body = old.body AND r.author_summary = old.author_summary
                   AND (to_jsonb(rr) - 'revision') = (to_jsonb(old_rr) - 'revision')
                FROM public.article a
                JOIN public.article_revision r ON r.article_id = a.id AND r.revision = {next_revision}
                JOIN public.article_revision old ON old.article_id = a.id AND old.revision = {revision}
                JOIN public.article_revision_rights rr ON rr.article_id = a.id AND rr.revision = r.revision
                JOIN public.article_revision_rights old_rr ON old_rr.article_id = a.id AND old_rr.revision = old.revision
                JOIN public.article_revision_cover c ON c.article_id = a.id AND c.revision = r.revision
                WHERE a.id = {article_id} AND c.asset_id = '{cover}'
            """), "t")

    def test_06_rights_and_summary_revisions_preserve_draft_and_publication(self) -> None:
        with isolated_stack(prefix="fsusv3_rights_summary_") as s:
            _, _, auth = s.ensure_admin()
            article_id, other_id = s.ensure_articles()
            cover = s.ensure_media_attached()
            title = "Draft | 修改中的标题"
            body = "# Draft heading\n\n" + "A retained paragraph with Unicode 版权 and Markdown.\n" * 8192

            def command(revision: int) -> bytes:
                return struct.pack("<iq", article_id, revision) + uuid.uuid4().bytes

            st, _, _, raw = s.req("POST", "/api/v2/authoring/save.aeds",
                                  encode_aeds(32771, command(s.art_rev) + aeds_text(title) + aeds_text(body)), auth)
            self.assertEqual(st, 200)
            article, revision = struct.unpack_from("<iq", decode_aeds(raw)[1])
            self.assertEqual(article, article_id)
            s.sql(f"INSERT INTO public.article_revision_cover VALUES ({article_id}, {revision}, '{cover}')")

            published_path = f"/api/binary/article/{article_id}.aeds"
            st, _, _, published = s.req("GET", published_path)
            self.assertEqual(st, 200)
            publication_state = f"""
                SELECT concat_ws(':', a.published_revision, a.publication_count, p.publication_id,
                    (SELECT count(*) FROM public.blog_outbox WHERE article_id = a.id))
                FROM public.article a JOIN public.article_publication p ON p.article_id = a.id
                WHERE a.id = {article_id}
            """
            old_publication = s.sql(publication_state)
            self.assertTrue(old_publication)
            rights_path = "/api/v2/authoring/rights.aeds"
            summary_path = "/api/v2/authoring/summary.aeds"
            summary_read = f"/api/v2/authoring/summary/{article_id}.aeds"
            rights = (b"\x01" + aeds_text("AllRightsReserved") + aeds_text("作者 | copyright")
                      + struct.pack("<i", 2026) + aeds_text("限定转载") + aeds_text("{title} · {author}")
                      + aeds_text("excerpt") + struct.pack("<iBBB", 240, 0, 1, 1))
            st, hdr, _, raw = s.req("POST", rights_path, encode_aeds(32861, command(revision) + rights), auth)
            coordinates = struct.pack("<iq", article_id, revision + 1)
            self.assertEqual((st, raw), (200, encode_aeds(32860, coordinates + b"\x01" + rights)))
            self.assertIn("no-store", hdr["cache-control"])
            st, _, _, raw = s.req("GET", summary_read, headers=auth)
            self.assertEqual((st, raw), (200, encode_aeds(33017, coordinates + aeds_text(s.authored_summary))))

            for offset, summary in enumerate(("Author summary | 修订", ""), start=2):
                payload = command(revision + offset - 1) + aeds_text(summary)
                st, hdr, _, raw = s.req("POST", summary_path, encode_aeds(33016, payload), auth)
                coordinates = struct.pack("<iq", article_id, revision + offset)
                expected_draft = coordinates + aeds_text(title) + aeds_text(body) + b"\x01"
                self.assertEqual((st, raw), (200, encode_aeds(32770, expected_draft)))
                self.assertIn("no-store", hdr["cache-control"])
                st, _, _, raw = s.req("GET", summary_read, headers=auth)
                self.assertEqual((st, raw), (200, encode_aeds(33017, coordinates + aeds_text(summary))))

            st, _, _, raw = s.req("GET", f"/api/v2/authoring/draft/{article_id}/rights.aeds", headers=auth)
            self.assertEqual((st, raw), (200, encode_aeds(32860, coordinates + b"\x01" + rights)))
            for path, frame, fields in ((rights_path, 32861, rights), (summary_path, 33016, aeds_text("stale"))):
                st, _, _, raw = s.req("POST", path, encode_aeds(frame, command(revision) + fields), auth)
                self.assertEqual(st, 409)
                self.assertIn(b"Draft revision changed.", decode_aeds(raw)[1])

            latest = revision + 3
            st, _, _, _ = s.req("POST", summary_path,
                                encode_aeds(33016, command(latest) + aeds_text("x" * 513)), auth)
            self.assertEqual(st, 500)
            self.assertEqual(s.sql(f"SELECT max(revision) FROM public.article_revision WHERE article_id = {article_id}"),
                             str(latest))

            _, _, reader = s.ensure_reader()
            s.sql(f"""UPDATE public.article SET owner_id = (SELECT id FROM public.blog_user WHERE role = 'user' LIMIT 1)
                      WHERE id = {other_id}""")
            for path, frame, fields in ((rights_path, 32861, rights), (summary_path, 33016, aeds_text("denied"))):
                st, _, _, _ = s.req("POST", path, encode_aeds(frame, command(latest) + fields), reader)
                self.assertEqual(st, 401)
                foreign = struct.pack("<iq", other_id, s.art2_rev) + uuid.uuid4().bytes
                st, _, _, raw = s.req("POST", path, encode_aeds(frame, foreign + fields), auth)
                self.assertEqual(st, 404)
                self.assertIn(b"Draft not found.", decode_aeds(raw)[1])
            self.assertEqual(s.sql(f"SELECT revision FROM public.article WHERE id = {other_id}"), str(s.art2_rev))

            self.assertEqual(s.sql(f"""
                SELECT a.revision = r.revision AND a.title = old.title AND a.body = old.body
                   AND r.title = old.title AND r.body = old.body AND r.author_summary IS NULL
                   AND (SELECT ARRAY(SELECT tag_id FROM public.article_revision_tag
                        WHERE article_id = a.id AND revision = r.revision ORDER BY tag_id)) =
                       (SELECT ARRAY(SELECT tag_id FROM public.article_revision_tag
                        WHERE article_id = a.id AND revision = old.revision ORDER BY tag_id))
                   AND EXISTS (SELECT 1 FROM public.article_revision_category
                       WHERE article_id = a.id AND revision = r.revision AND category_id = {s.cat_id})
                FROM public.article a
                JOIN public.article_revision r ON r.article_id = a.id AND r.revision = {latest}
                JOIN public.article_revision old ON old.article_id = a.id AND old.revision = {revision}
                JOIN public.article_revision_cover c ON c.article_id = a.id AND c.revision = r.revision
                WHERE a.id = {article_id} AND c.asset_id = '{cover}'
            """), "t")
            self.assertEqual(s.sql(publication_state), old_publication)
            st, _, _, raw = s.req("GET", published_path)
            self.assertEqual((st, raw), (200, published))

            retained_summary = "Retain this summary after retracting."
            st, _, _, raw = s.req("POST", summary_path,
                                  encode_aeds(33016, command(latest) + aeds_text(retained_summary)), auth)
            self.assertEqual(st, 200, raw)
            latest += 1
            retract_key = uuid.uuid4()
            retract = encode_aeds(32771, struct.pack("<iq", article_id, latest) + retract_key.bytes
                                  + aeds_text("Request title") + aeds_text("Request body"))
            retract_path = "/api/v2/authoring/retract.aeds"
            next_revision = latest + 1
            coordinates = struct.pack("<iq", article_id, next_revision)
            expected_draft = encode_aeds(32770, coordinates + aeds_text(title) + aeds_text(body) + b"\x00")
            st, hdr, _, raw = s.req("POST", retract_path, retract, auth)
            self.assertEqual((st, raw), (200, expected_draft))
            self.assertIn("no-store", hdr["cache-control"])
            st, _, _, raw = s.req("POST", retract_path, retract, auth)
            self.assertEqual(st, 409)
            self.assertIn(b"Article revision changed.", decode_aeds(raw)[1])
            self.assertEqual(s.req("GET", published_path)[0], 404)

            st, _, _, raw = s.req("GET", summary_read, headers=auth)
            self.assertEqual((st, raw), (200, encode_aeds(33017, coordinates + aeds_text(retained_summary))))
            fingerprint = hashlib.sha384(f"retract|{article_id}|{latest}".encode()).hexdigest()
            self.assertEqual(s.sql(f"""
                SELECT a.revision = r.revision AND a.published_revision IS NULL
                    AND a.title = r.title AND a.body = r.body AND r.title = old.title AND r.body = old.body
                    AND receipt.title = r.title AND receipt.body = r.body AND NOT receipt.published
                    AND receipt.fingerprint = decode('{fingerprint}', 'hex')
                    AND NOT EXISTS (SELECT 1 FROM public.article_publication WHERE article_id = a.id)
                    AND EXISTS (SELECT 1 FROM public.article_revision_category
                        WHERE article_id = a.id AND revision = r.revision AND category_id = {s.cat_id})
                    AND ARRAY(SELECT tag_id FROM public.article_revision_tag
                        WHERE article_id = a.id AND revision = r.revision ORDER BY tag_id) =
                        ARRAY(SELECT tag_id FROM public.article_revision_tag
                        WHERE article_id = a.id AND revision = old.revision ORDER BY tag_id)
                    AND EXISTS (SELECT 1 FROM public.article_revision_media
                        WHERE article_id = a.id AND revision = r.revision AND asset_id = '{cover}')
                    AND EXISTS (SELECT 1 FROM public.article_revision_cover
                        WHERE article_id = a.id AND revision = r.revision AND asset_id = '{cover}')
                FROM public.article a
                JOIN public.article_revision r ON r.article_id = a.id AND r.revision = {next_revision}
                JOIN public.article_revision old ON old.article_id = a.id AND old.revision = {latest}
                JOIN public.article_command receipt ON receipt.article_id = a.id AND receipt.revision = r.revision
                    AND receipt.command_id = '{retract_key}'
                WHERE a.id = {article_id}
            """), "t")

    def test_07_cold_connection_idempotent_publish_and_media_retry(self) -> None:
        with isolated_stack(prefix="fsusv3_cold_idem_") as s:
            _, _, auth = s.ensure_admin()

            # 1. Create and publish an article with an explicit idempotency key
            save_title, save_body = aeds_text("Cold Idempotency Title"), aeds_text("Cold Idempotency Body")
            save_pay = struct.pack("<iq", 0, 0) + uuid.uuid4().bytes + save_title + save_body
            st, _, _, raw = s.req("POST", "/api/v2/authoring/save.aeds", encode_aeds(32771, save_pay), auth)
            self.assertEqual(st, 200, raw)
            art_id, rev = struct.unpack_from("<iq", decode_aeds(raw)[1])

            pub_cmd = uuid.uuid4()
            pub_pay = encode_aeds(32771, struct.pack("<iq", art_id, rev) + pub_cmd.bytes + save_title + save_body)
            st, _, _, pub_first = s.req("POST", "/api/v2/authoring/publish.aeds", pub_pay, auth)
            self.assertEqual(st, 200, pub_first)

            # 2. Upload private media with an explicit idempotency key
            media_cmd = uuid.uuid4()
            png_bytes = make_tiny_png((0x11, 0x22, 0x33, 0xFF))
            media_hdrs = {
                **auth,
                "Content-Type": "image/png",
                "X-Fsus-Client-Mutation-Id": str(media_cmd),
            }
            st, _, _, media_first = s.req("POST", "/api/v2/media/upload.aeds?name=cold.png", png_bytes, media_hdrs)
            self.assertEqual(st, 200, media_first)

            # 3. Restart server so PG prepared-statement cache is completely cold (text-format BYTEA on first query)
            s.restart_server()

            # 4. Replaying identical Publish on a cold PG connection MUST succeed with identical receipt (not 409)
            st, _, _, pub_retry = s.req("POST", "/api/v2/authoring/publish.aeds", pub_pay, auth)
            self.assertEqual((st, pub_retry), (200, pub_first))

            # 5. Replaying identical Private Media upload on a cold PG connection MUST succeed (not 409)
            st, _, _, media_retry = s.req("POST", "/api/v2/media/upload.aeds?name=cold.png", png_bytes, media_hdrs)
            self.assertEqual((st, media_retry), (200, media_first))

            # 6. Reusing either idempotency key with a DIFFERENT payload MUST still reject with 409
            diff_pub = encode_aeds(
                32771,
                struct.pack("<iq", art_id, rev) + pub_cmd.bytes + aeds_text("Tampered Title") + save_body,
            )
            self.assertEqual(s.req("POST", "/api/v2/authoring/publish.aeds", diff_pub, auth)[0], 409)
            diff_png = make_tiny_png((0xAA, 0xBB, 0xCC, 0xFF))
            self.assertEqual(s.req("POST", "/api/v2/media/upload.aeds?name=cold.png", diff_png, media_hdrs)[0], 409)


    def test_08_admin_restores_preserve_media_and_history_for_later_rollback(self) -> None:
        with isolated_stack(prefix="fsusv3_admin_restore_history_") as s:
            key, _, auth = s.ensure_admin()
            s.ensure_media_attached()
            article = s.art_id
            base = "/api/v2/admin/identity/articles"

            def edit_revision() -> int:
                return int(s.sql(f"SELECT revision FROM public.article WHERE id = {article}"))

            def publication() -> tuple[int, int]:
                coords = s.sql(f"SELECT revision || ':' || publication_id FROM public.article_publication WHERE article_id = {article}")
                rev, pub = coords.split(":")
                return int(rev), int(pub)

            def step_up(route: str, frame_type: int, fields: bytes) -> None:
                payload = encode_aeds(frame_type, fields)
                path = base + route
                st, _, _, raw = s.req("POST", path + "/step-up/begin.aeds", payload, auth)
                self.assertEqual(st, 200)
                state, _, challenge = decode_passkey_login_begin(raw)
                assertion = key.make_assertion(state, challenge, discoverable=False)
                st, _, _, raw = s.req("POST", path + "/step-up/complete.aeds", assertion, auth)
                self.assertEqual(st, 200)
                headers = {**auth, "X-Fsus-Mfa-Proof": decode_mfa_challenge_result_proof(raw)}
                st, _, _, _ = s.req("POST", path + "/execute.aeds", payload, headers)
                self.assertEqual(st, 200, route)

            def path_to_media(pub: int) -> str:
                digest = s.sql(f"SELECT encode(content_hash, 'hex') FROM public.article_publication_media "
                               f"WHERE article_id = {article} AND publication_id = {pub}")
                self.assertEqual(len(digest), 96)
                return f"/public-media/{article}/{pub}/{digest}"

            def assert_republished(predecessor: int, expected_bytes: bytes, *, rollback: bool = False) -> tuple[int, int]:
                rev, pub = publication()
                self.assertNotEqual(predecessor, pub)
                # The existing rollback receipt stores the timestamp at millisecond precision.
                expected_time = "date_trunc('milliseconds', ap.published_at)" if rollback else "ap.published_at"
                history = s.sql(f"""
                    SELECT h.supersedes_id || ':' || h.kind || ':' ||
                           (h.happened_at = {expected_time})::int || ':' || (h.xmin = m.xmin)::int
                    FROM public.article_publication_history h
                    JOIN public.article_publication ap ON (ap.article_id, ap.revision, ap.publication_id) =
                                                          (h.article_id, h.revision, h.publication_id)
                    JOIN public.article_publication_media m ON (m.article_id, m.revision, m.publication_id) =
                                                                 (h.article_id, h.revision, h.publication_id)
                    WHERE h.article_id = {article} AND h.revision = {rev} AND h.publication_id = {pub}
                """)
                self.assertEqual(history, f"{predecessor}:replace:1:1")
                st, _, _, body = s.req("GET", path_to_media(pub))
                self.assertEqual((st, body), (200, expected_bytes))
                return rev, pub

            fields = (struct.pack("<iq", article, edit_revision()) + uuid.uuid4().bytes
                      + aeds_text("Restorable media") + aeds_text("Restorable article with its attached image."))
            self.assertEqual(s.req("POST", "/api/v2/authoring/publish.aeds", encode_aeds(32771, fields), auth)[0], 200)
            source_rev, source_pub = publication()
            old_media = path_to_media(source_pub)
            st, _, _, pixels = s.req("GET", old_media)
            self.assertEqual(st, 200)
            self.assertGreater(len(pixels), 0)

            self.assertEqual(s.req("POST", f"{base}/{article}/delete.aeds", headers=auth)[0], 200)
            self.assertEqual(s.req("GET", old_media)[0], 404)
            fields = (struct.pack("<iqqq", article, edit_revision(), source_rev, source_pub) + uuid.uuid4().bytes
                      + aeds_text("Restore publication from trash"))
            step_up("/trash/publication", 33065, fields)
            live_rev, live_pub = assert_republished(source_pub, pixels)
            self.assertEqual(s.req("GET", old_media)[0], 404)
            restored_media = path_to_media(live_pub)

            fields = (struct.pack("<iqqq", article, edit_revision(), live_pub, source_rev) + uuid.uuid4().bytes
                      + aeds_text("Archive restored publication") + struct.pack("<i", 3))
            step_up("/archive", 32999, fields)
            self.assertEqual(s.req("GET", restored_media)[0], 404)
            fields = (struct.pack("<iqqq", article, edit_revision(), live_pub, live_rev) + uuid.uuid4().bytes
                      + aeds_text("Restore publication from archive") + struct.pack("<i", 2))
            step_up("/archive", 32999, fields)
            _, archived_pub = assert_republished(live_pub, pixels)
            self.assertEqual(s.req("GET", restored_media)[0], 404)

            fields = (struct.pack("<iqqq", article, edit_revision(), archived_pub, source_rev) + uuid.uuid4().bytes
                      + aeds_text("Roll back a restored publication"))
            step_up("/rollback", 32924, fields)
            assert_republished(archived_pub, pixels, rollback=True)

    def test_07_site_traffic_analytics_windows_spa_beacon_and_drilldown(self) -> None:
        s = shared_stack()
        _, _, auth = s.ensure_admin()
        s.ensure_articles()

        # 1. /admin/analytics SPA shell serves 200 with noindex
        st, hdrs, _, _ = s.req("GET", "/admin/analytics")
        self.assertEqual(st, 200)
        self.assertIn("noindex", hdrs.get("x-robots-tag", "").lower())

        # 2. Public SPA pageview beacon (human UA, no admin cookie) -> 204
        human_hdrs = {
            **s.base_mut,
            "User-Agent": "Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) Chrome/131.0.0.0 Safari/537.36",
        }
        pv_frame = encode_aeds(33085, aeds_text(f"/article/{s.art_id}"))
        st, _, _, _ = s.req("POST", "/api/v2/public/traffic/pageview.aeds", pv_frame, human_hdrs)
        self.assertEqual(st, 204)

        # 3. Admin self-visit on public SPA beacon -> 204 (excluded from public traffic)
        admin_hdrs = dict(auth, **human_hdrs)
        st, _, _, _ = s.req("POST", "/api/v2/public/traffic/pageview.aeds", encode_aeds(33085, aeds_text("/about")), admin_hdrs)
        self.assertEqual(st, 204)

        # 4. Seed verified traffic & article read depth rows directly for deterministic window & drill-down assertions
        utc_day = "(CURRENT_TIMESTAMP AT TIME ZONE 'UTC')::date"
        s.sql(f"""
            INSERT INTO public.site_traffic_daily_summary (day_utc, is_bot, views, uv_hll)
            VALUES ({utc_day}, false, 42, decode(repeat('01', 4096), 'hex')),
                   ({utc_day}, true, 9, decode(repeat('01', 4096), 'hex'))
            ON CONFLICT (day_utc, is_bot) DO UPDATE SET views = GREATEST(public.site_traffic_daily_summary.views, EXCLUDED.views);
            INSERT INTO public.site_traffic_hourly (hour_utc, is_bot, views, uv_hll)
            VALUES (date_trunc('hour', clock_timestamp(), 'UTC'), false, 15, decode(repeat('01', 4096), 'hex'))
            ON CONFLICT (hour_utc, is_bot) DO UPDATE SET views = GREATEST(public.site_traffic_hourly.views, EXCLUDED.views);
            INSERT INTO public.site_traffic_path_daily (day_utc, path, is_bot, views)
            VALUES ({utc_day}, '/article/{s.art_id}', false, 27)
            ON CONFLICT (day_utc, path, is_bot) DO UPDATE SET views = GREATEST(public.site_traffic_path_daily.views, EXCLUDED.views);
            INSERT INTO public.site_traffic_referrer_daily (day_utc, channel, domain, views)
            VALUES ({utc_day}, 1, 'google.com', 12), ({utc_day}, 3, 'rss', 5)
            ON CONFLICT (day_utc, channel, domain) DO UPDATE SET views = GREATEST(public.site_traffic_referrer_daily.views, EXCLUDED.views);
            INSERT INTO public.site_traffic_client_daily (day_utc, device, browser, is_bot, views)
            VALUES ({utc_day}, 0, 1, false, 20), ({utc_day}, 3, 5, true, 9)
            ON CONFLICT (day_utc, device, browser, is_bot) DO UPDATE SET views = GREATEST(public.site_traffic_client_daily.views, EXCLUDED.views);
            INSERT INTO public.article_read_hour (article_id, hour_utc, count)
            VALUES ({s.art_id}, date_trunc('hour', clock_timestamp(), 'UTC'), 8)
            ON CONFLICT (article_id, hour_utc) DO UPDATE SET count = GREATEST(public.article_read_hour.count, EXCLUDED.count);
            INSERT INTO public.article_read_dwell (article_id, day_utc, bucket, count)
            VALUES ({s.art_id}, {utc_day}, 2, 6), ({s.art_id}, {utc_day}, 3, 2)
            ON CONFLICT (article_id, day_utc, bucket) DO UPDATE SET count = GREATEST(public.article_read_dwell.count, EXCLUDED.count);
            INSERT INTO public.site_traffic_article_region_daily (day_utc, article_id, region, is_bot, views)
            VALUES ({utc_day}, {s.art_id}, 'CN-SH', false, 14),
                   ({utc_day}, {s.art_id}, 'SG', false, 1),
                   ({utc_day}, {s.art_id}, 'US', true, 5)
            ON CONFLICT (day_utc, article_id, region, is_bot) DO UPDATE SET views = GREATEST(public.site_traffic_article_region_daily.views, EXCLUDED.views);
        """)

        # 5. All 4 windows + bots flag decode cleanly
        for win, expected_points in (("24h", 24), ("7d", 7), ("30d", 30), ("90d", 90)):
            for bots in ("0", "1"):
                st, _, _, raw = s.req("GET", f"/api/v2/admin/identity/site-traffic.aeds?window={win}&bots={bots}", headers=auth)
                self.assertEqual(st, 200)
                ftype, pay = decode_aeds(raw)
                self.assertEqual(ftype, 33071)
                enabled, _reg_cfg, wkind, inc_bots, ret_d, hr_ret_d = struct.unpack_from("<BBiBii", pay, 0)
                self.assertEqual(enabled, 1)
                self.assertEqual(inc_bots, int(bots))
                self.assertGreaterEqual(ret_d, 30)
                self.assertGreaterEqual(hr_ret_d, 2)
                kpis = struct.unpack_from("<11q", pay, 15)
                self.assertGreater(kpis[0], 0, f"window={win} bots={bots} totalViews > 0")
                series_cnt = struct.unpack_from("<i", pay, 15 + 88)[0]
                self.assertEqual(series_cnt, expected_points, f"window={win} dense series length")

        # 6. Invalid window & bots flag rejected fail-closed with 400
        self.assertEqual(s.req("GET", "/api/v2/admin/identity/site-traffic.aeds?window=999d", headers=auth)[0], 400)
        self.assertEqual(s.req("GET", "/api/v2/admin/identity/site-traffic.aeds?bots=maybe", headers=auth)[0], 400)
        self.assertEqual(s.req("GET", f"/api/v2/admin/identity/site-traffic/article/{s.art_id}.aeds?bots=maybe", headers=auth)[0], 400)

        # 7. Single-article reading depth + verbatim per-article regional breakdown (FrameType 33086)
        def decode_article_detail_regions(pay: bytes) -> tuple[int, bool, list[tuple[str, int]]]:
            off = 0
            aid = struct.unpack_from("<i", pay, off)[0]
            off += 4
            tlen = struct.unpack_from("<i", pay, off)[0]
            off += 4 + tlen
            off += 4 + 3 * 8 + 4 * 8  # windowKind + 3 summary i64 + 4 dwell i64
            pt_cnt = struct.unpack_from("<i", pay, off)[0]
            off += 4
            for _ in range(pt_cnt):
                llen = struct.unpack_from("<i", pay, off)[0]
                off += 4 + llen + 8
            off += 24 * 8  # 24h UTC activity
            reg_cfg = bool(pay[off])
            off += 1
            rcnt = struct.unpack_from("<i", pay, off)[0]
            off += 4
            regs: list[tuple[str, int]] = []
            for _ in range(rcnt):
                rlen = struct.unpack_from("<i", pay, off)[0]
                off += 4
                rname = pay[off:off + rlen].decode("utf-8")
                off += rlen
                rviews = struct.unpack_from("<q", pay, off)[0]
                off += 8
                regs.append((rname, rviews))
            self.assertEqual(off, len(pay))
            return aid, reg_cfg, regs

        st, _, _, raw = s.req("GET", f"/api/v2/admin/identity/site-traffic/article/{s.art_id}.aeds?window=30d&bots=0", headers=auth)
        self.assertEqual(st, 200)
        ftype, pay = decode_aeds(raw)
        self.assertEqual(ftype, 33086)
        aid, reg_cfg, regs_human = decode_article_detail_regions(pay)
        self.assertEqual(aid, s.art_id)
        self.assertTrue(reg_cfg)
        self.assertIn(("SG", 1), regs_human, "Small-count region SG shown verbatim without folding")
        self.assertTrue(any(r == "CN-SH" and v >= 14 for r, v in regs_human), f"Expected CN-SH >= 14, got {regs_human}")
        self.assertFalse(any(r == "US" for r, _ in regs_human), f"Bot-only region US excluded when bots=0: {regs_human}")

        st, _, _, raw_bots = s.req("GET", f"/api/v2/admin/identity/site-traffic/article/{s.art_id}.aeds?window=30d&bots=1", headers=auth)
        self.assertEqual(st, 200)
        _, pay_bots = decode_aeds(raw_bots)
        _, _, regs_all = decode_article_detail_regions(pay_bots)
        self.assertIn(("US", 5), regs_all, f"Bot region US included when bots=1: {regs_all}")
        self.assertIn(("SG", 1), regs_all)

        # Missing article returns 404
        self.assertEqual(s.req("GET", "/api/v2/admin/identity/site-traffic/article/999999.aeds?window=30d", headers=auth)[0], 404)

    def test_08_article_read_proof_excludes_admin_and_bots(self) -> None:
        s = shared_stack()
        _, _, auth = s.ensure_admin()
        s.ensure_articles()
        pub_id = int(s.sql(f"SELECT publication_id FROM public.article_publication WHERE article_id = {s.art_id}"))
        self.assertGreater(pub_id, 0)

        challenge_url = f"/api/v2/public/articles/{s.art_id}/{pub_id}/read/challenge.aeds"
        submit_url = f"/api/v2/public/articles/{s.art_id}/{pub_id}/read/submit.aeds"
        challenge_req = encode_aeds(32976, b"")

        human_hdrs = {
            **s.base_mut,
            "User-Agent": "Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36",
        }
        admin_hdrs = dict(auth, **human_hdrs)
        bot_hdrs = {
            **s.base_mut,
            "User-Agent": "Mozilla/5.0 (compatible; Google-Agent/1.0; +https://example.invalid/crawler)",
        }

        def issue_ticket(headers: dict[str, str]) -> bytes:
            st, _, _, raw = s.req("POST", challenge_url, challenge_req, headers)
            self.assertEqual(st, 200)
            ftype, pay = decode_aeds(raw)
            self.assertEqual(ftype, 32977)
            self.assertEqual(len(pay), 60)
            min_dwell = struct.unpack_from("<i", pay, 0)[0]
            self.assertEqual(min_dwell, 8000)
            return pay[4:]

        # Issue all three tickets up front so we only wait the 8s dwell window once.
        ticket_admin = issue_ticket(admin_hdrs)
        ticket_bot = issue_ticket(bot_hdrs)
        ticket_human = issue_ticket(human_hdrs)

        def read_counts() -> tuple[int, int, int]:
            row = s.sql(
                f"SELECT COALESCE((SELECT views FROM public.article_read_total WHERE article_id = {s.art_id}), 0)::text || '|' || "
                f"COALESCE((SELECT SUM(count) FROM public.article_read_hour WHERE article_id = {s.art_id}), 0)::text || '|' || "
                f"COALESCE((SELECT SUM(count) FROM public.article_read_dwell WHERE article_id = {s.art_id}), 0)::text"
            )
            parts = row.split("|")
            return int(parts[0]), int(parts[1]), int(parts[2])

        before = read_counts()
        time.sleep(7.8)

        def submit_ticket(ticket: bytes, headers: dict[str, str], dwell_ms: int = 8500) -> int:
            frame = encode_aeds(32978, struct.pack("<i", dwell_ms) + ticket)
            st, _, _, raw = s.req("POST", submit_url, frame, headers)
            self.assertEqual(st, 200)
            ftype, pay = decode_aeds(raw)
            self.assertEqual(ftype, 32979)
            self.assertEqual(len(pay), 1)
            return pay[0]

        # 1. Active administrator session must not increment verified reads
        self.assertEqual(submit_ticket(ticket_admin, admin_hdrs), 0)
        self.assertEqual(read_counts(), before)

        # 2. Automated crawler / bot UA must not increment verified reads
        self.assertEqual(submit_ticket(ticket_bot, bot_hdrs), 0)
        self.assertEqual(read_counts(), before)

        # 3. Genuine unauthenticated human browser read increments total, hourly, and dwell counters
        self.assertEqual(submit_ticket(ticket_human, human_hdrs), 1)
        after_human = read_counts()
        self.assertEqual(after_human, (before[0] + 1, before[1] + 1, before[2] + 1))

        # 4. Replaying the same human ticket is deduplicated with receipt 0
        self.assertEqual(submit_ticket(ticket_human, human_hdrs), 0)
        self.assertEqual(read_counts(), after_human)


if __name__ == "__main__":
    unittest.main()
