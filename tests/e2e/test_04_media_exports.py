"""E2E Domain 04: Private media, HTTP/2 sendfile, Canvas, DOCX/EPUB exports, governance & permanent trash purge."""
from __future__ import annotations

import io
import json
import struct
import subprocess
import time
import unittest
import uuid
import zipfile

from tests.e2e.base import shared_stack
from tests.support.aeds_client import (
    aeds_text,
    decode_aeds,
    decode_mfa_challenge_result_proof,
    decode_passkey_login_begin,
    encode_aeds,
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
        st, _, _, older = s.req("GET", f"/api/v2/media/list.aeds?before={before}&beforeId={media_uuid}", headers=auth)
        self.assertEqual(st, 200)
        self.assertEqual(struct.unpack_from("<i", decode_aeds(older)[1], 5)[0], 0)

        # EnsureUnreferenced blocks PrivateMediaRemove with 409
        st, _, _, _ = s.req("POST", f"/api/v2/media/{media_uuid}/remove.aeds", b"", auth)
        self.assertEqual(st, 409)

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


if __name__ == "__main__":
    unittest.main()
