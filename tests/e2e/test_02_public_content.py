"""E2E Domain 02: Public content, feeds/sitemap parity, Gzip, integrated HTTP/2 (h2c), and search LSM."""
from __future__ import annotations

import datetime
import email.utils
import gzip
import hashlib
import socket
import struct
import subprocess
import unittest
import urllib.parse
import uuid
import xml.etree.ElementTree as ET

from tests.e2e.base import isolated_stack, shared_stack
from tests.support.aeds_client import aeds_text, decode_aeds, encode_aeds


class PublicContentAndHttp2E2ETest(unittest.TestCase):
    def test_01_feeds_sitemap_robots_and_article_gzip(self) -> None:
        s = shared_stack()
        art_id, _ = s.ensure_articles()

        rss = atom = sitemap = None
        for path in ("/feed/rss.xml", "/feed/atom.xml", "/feed/feed.json", "/sitemap.xml", "/robots.txt", "/about", "/admin"):
            st, _, _, body = s.req("GET", path)
            self.assertEqual(st, 200, f"Public/Feed route {path} failed")
            self.assertGreater(len(body), 0)
            if path == "/feed/rss.xml":
                rss = ET.fromstring(body)
            elif path == "/feed/atom.xml":
                atom = ET.fromstring(body)
            elif path == "/sitemap.xml":
                sitemap = ET.fromstring(body)

        assert rss is not None and atom is not None and sitemap is not None
        atom_ns = {"a": "http://www.w3.org/2005/Atom"}
        article_path = f"/article/{art_id}"
        rss_item = next(item for item in rss.findall("./channel/item") if item.findtext("link", "").endswith(article_path))
        atom_entry = next(
            entry for entry in atom.findall("a:entry", atom_ns)
            if entry.findtext("a:id", "", atom_ns).endswith(article_path)
        )

        def rss_time(iso: str) -> str:
            self.assertTrue(iso.endswith("Z"), iso)
            stamp = datetime.datetime.fromisoformat(iso[:-1] + "+00:00")
            return email.utils.format_datetime(stamp.replace(microsecond=0))

        self.assertEqual(rss_item.findtext("pubDate"), rss_time(atom_entry.findtext("a:published", "", atom_ns)))
        self.assertEqual(rss.findtext("channel/lastBuildDate"), rss_time(atom.findtext("a:updated", "", atom_ns)))

        sm_ns = {"s": "http://www.sitemaps.org/schemas/sitemap/0.9"}
        sm_article = next(
            url for url in sitemap.findall("s:url", sm_ns)
            if url.findtext("s:loc", "", sm_ns).endswith(article_path)
        )
        self.assertEqual(
            sm_article.findtext("s:lastmod", "", sm_ns),
            max(atom_entry.findtext("a:published", "", atom_ns), atom_entry.findtext("a:updated", "", atom_ns))[:10],
        )

        st, _, _, raw_det = s.req("GET", f"/api/binary/article/{art_id}.aeds")
        self.assertEqual(st, 200)
        self.assertEqual(decode_aeds(raw_det)[0], 2)
        st, gz_hdrs, _, gz_det = s.req("GET", f"/api/binary/article/{art_id}.aeds", headers={"Accept-Encoding": "gzip"})
        self.assertEqual(st, 200)
        self.assertEqual(gz_hdrs.get("content-encoding"), "gzip")
        self.assertIn("accept-encoding", gz_hdrs.get("vary", "").lower())
        self.assertEqual(gzip.decompress(gz_det), raw_det)

    def test_compact_corpus_rejects_generation_after_older_article_retraction(self) -> None:
        with isolated_stack(extra_env={"FSUSBLOG_LOCAL_SEARCH_CORPUS": "1"}) as s:
            older, newer = s.ensure_articles()
            _, _, auth = s.ensure_admin()
            route = "/api/v2/public/search-corpus"
            generation_header = "x-fsus-search-index-generation"
            st, headers, _, body = s.req("GET", route)
            self.assertEqual(st, 200)
            generation = headers[generation_header]
            etag = headers["etag"]
            old_url = f"{route}?generation={generation}&page=1"
            s.restart_server()
            st, stable, _, cached = s.req("GET", old_url, headers={"If-None-Match": etag})
            self.assertEqual((st, stable[generation_header], cached), (304, generation, b""))

            high_water = s.sql("SELECT max(publication_id) FROM public.article_publication")
            self.assertEqual(high_water, s.sql(
                f"SELECT publication_id FROM public.article_publication WHERE article_id={newer}"))
            command = struct.pack("<iq", older, s.art_rev) + uuid.uuid4().bytes
            command += aeds_text(s.art_title) + aeds_text(s.art_body)
            st, _, _, _ = s.req("POST", "/api/v2/authoring/retract.aeds", encode_aeds(32771, command), auth)
            self.assertEqual(st, 200)
            self.assertEqual(s.sql("SELECT max(publication_id) FROM public.article_publication"), high_water)

            self.assertEqual(s.req("HEAD", old_url)[0], 409)
            self.assertEqual(s.req("GET", old_url, headers={"If-None-Match": etag})[0], 409)
            st, updated, _, new_body = s.req("GET", route)
            self.assertEqual(st, 200)
            self.assertNotEqual(updated[generation_header], generation)
            self.assertNotEqual(new_body, body)
            new_url = f"{route}?generation={updated[generation_header]}&page=1"
            self.assertEqual(s.req("HEAD", new_url)[0], 204)
            self.assertEqual(s.req("GET", f"/article/{older}")[0], 404)

    def test_02_integrated_http2_preface_gzip_and_multiplex(self) -> None:
        s = shared_stack()
        art_id, _ = s.ensure_articles()

        # Fragmented HTTP/2 preface must not emit early output and must reply with server SETTINGS
        with socket.create_connection(("127.0.0.1", s.h2_port), timeout=2) as peer:
            peer.sendall(b"PRI * HTTP/")
            peer.settimeout(0.1)
            with self.assertRaises(socket.timeout):
                early = peer.recv(1)
                self.fail(f"partial HTTP/2 preface produced output: {early!r}")
            peer.settimeout(2)
            peer.sendall(b"2.0\r\n\r\nSM\r\n\r\n" + b"\x00\x00\x00\x04\x00\x00\x00\x00\x00")
            frame = b""
            while len(frame) < 9:
                part = peer.recv(9 - len(frame))
                self.assertTrue(part, "shared listener closed before server SETTINGS")
                frame += part
            self.assertEqual(frame[3:], b"\x04\x00\x00\x00\x00\x00")

        output = s.tmpdir / "h2-body.bin"
        for path in ("/feed/rss.xml", f"/api/binary/article/{art_id}.aeds"):
            st, _, _, expected = s.req("GET", path)
            res = subprocess.run(
                ["curl", "--http2-prior-knowledge", "--fail", "--silent", "--show-error",
                 "--noproxy", "*", "--max-time", "5", "--output", str(output),
                 "--write-out", "%{http_version}", f"http://127.0.0.1:{s.h2_port}{path}"],
                capture_output=True, text=True, check=True, timeout=7,
            )
            self.assertEqual(st, 200)
            self.assertEqual(res.stdout, "2")
            self.assertEqual(output.read_bytes(), expected)

        st, _, _, raw_det = s.req("GET", f"/api/binary/article/{art_id}.aeds")
        self.assertEqual(st, 200)
        gz_out = s.tmpdir / "h2-gz.bin"
        res = subprocess.run(
            ["curl", "--http2-prior-knowledge", "--fail", "--silent", "--show-error",
             "--noproxy", "*", "--max-time", "5", "-H", "Accept-Encoding: gzip",
             "--output", str(gz_out), "--write-out", "%{http_version}",
             f"http://127.0.0.1:{s.h2_port}/api/binary/article/{art_id}.aeds"],
            capture_output=True, text=True, check=True, timeout=7,
        )
        self.assertEqual(res.stdout, "2")
        self.assertEqual(gzip.decompress(gz_out.read_bytes()), raw_det)

        par_cmd = [
            "curl", "--http2-prior-knowledge", "--fail", "--silent", "--show-error",
            "--noproxy", "*", "--max-time", "5", "--parallel", "--parallel-max", "8",
            "--write-out", "%{http_version} %{http_code} %{num_connects}\n",
        ]
        for path in ("/feed/rss.xml", "/feed/atom.xml", "/sitemap.xml", f"/api/binary/article/{art_id}.aeds") * 2:
            par_cmd += ["--url", f"http://127.0.0.1:{s.h2_port}{path}", "--output", "/dev/null"]
        par_res = subprocess.run(par_cmd, capture_output=True, text=True, check=True, timeout=10)
        par_rows = [line.split() for line in par_res.stdout.splitlines()]
        self.assertEqual(len(par_rows), 8)
        self.assertTrue(all(r[0] == "2" and r[1] == "200" for r in par_rows), par_rows)
        self.assertEqual(sum(int(r[2]) for r in par_rows), 1, par_rows)

    def test_03_search_corpus_lsm_and_warm_summary_retention(self) -> None:
        s = shared_stack()
        _, _, auth = s.ensure_admin()
        art_id, art2_id = s.ensure_articles()

        st, corp1_hdrs, _, corp1 = s.req("GET", "/api/v2/public/search-corpus")
        self.assertEqual(st, 200)
        self.assertIn("etag", corp1_hdrs)
        self.assertGreater(len(corp1), 64)
        etag1 = corp1_hdrs["etag"]
        st, _, _, _ = s.req("GET", "/api/v2/public/search-corpus", headers={"If-None-Match": etag1})
        self.assertEqual(st, 304)

        def assert_snapshot_text() -> None:
            for article_id, title, expected_summary in (
                (art_id, s.art_title, s.authored_summary),
                (art2_id, s.art2_title, "通过 64-doc"),
            ):
                code, _, _, detail = s.req("GET", f"/api/binary/article/{article_id}.aeds")
                self.assertEqual(code, 200)
                ftype, payload = decode_aeds(detail)
                self.assertEqual(ftype, 2)
                record = struct.unpack_from("<I", payload, 12)[0]
                blob = struct.unpack_from("<I", payload, 36)[0]
                t_off, t_len = struct.unpack_from("<II", payload, record + 76)
                s_off, s_len = struct.unpack_from("<II", payload, record + 92)
                self.assertEqual(payload[blob + t_off : blob + t_off + t_len].decode("utf-8"), title)
                summary = payload[blob + s_off : blob + s_off + s_len].decode("utf-8")
                if article_id == art_id:
                    self.assertEqual(summary, expected_summary)
                else:
                    self.assertIn(expected_summary, summary)

        assert_snapshot_text()

        # Draft edit must NOT replace published text even across a taxonomy warm refresh
        cur_rev2 = int(s.sql(f"SELECT revision FROM public.article WHERE id = {art2_id}"))
        edited = struct.pack("<iq", art2_id, cur_rev2) + uuid.uuid4().bytes + aeds_text("Unpublished title must stay private") + aeds_text(s.art2_body)
        st, _, _, _ = s.req("POST", "/api/v2/authoring/save.aeds", encode_aeds(32771, edited), auth)
        self.assertEqual(st, 200)

        refresh_tag = struct.pack("<iq", 0, 0) + uuid.uuid4().bytes + aeds_text(f"WarmRefresh-{uuid.uuid4().hex[:6]}") + aeds_text("")
        st, _, _, _ = s.req("POST", "/api/v2/admin/identity/taxonomy/tags/create.aeds", encode_aeds(33060, refresh_tag), auth)
        self.assertEqual(st, 200)
        assert_snapshot_text()

        # Unpublished draft edit + unrelated tag must not mutate the public search corpus
        st, corp_same_hdrs, _, _ = s.req("GET", "/api/v2/public/search-corpus")
        self.assertEqual(st, 200)
        self.assertEqual(corp_same_hdrs["etag"], etag1)

        # Publishing a new article must incrementally rebuild the search corpus and advance its ETag
        inc_title = "LSM Incremental Corpus Article"
        inc_body = "## Incremental\n\nNew published document invalidates search corpus ETag.\n"
        inc_save = struct.pack("<iq", 0, 0) + uuid.uuid4().bytes + aeds_text(inc_title) + aeds_text(inc_body)
        st, _, _, raw = s.req("POST", "/api/v2/authoring/save.aeds", encode_aeds(32771, inc_save), auth)
        self.assertEqual(st, 200)
        inc_id, inc_rev = struct.unpack_from("<iq", decode_aeds(raw)[1], 0)
        inc_pub = struct.pack("<iq", inc_id, inc_rev) + uuid.uuid4().bytes + aeds_text(inc_title) + aeds_text(inc_body)
        st, _, _, _ = s.req("POST", "/api/v2/authoring/publish.aeds", encode_aeds(32771, inc_pub), auth)
        self.assertEqual(st, 200)

        st, corp2_hdrs, _, _ = s.req("GET", "/api/v2/public/search-corpus", headers={"If-None-Match": etag1})
        self.assertEqual(st, 200)
        self.assertNotEqual(corp2_hdrs["etag"], etag1)
        st, _, _, _ = s.req("GET", "/api/v2/public/search-corpus", headers={"If-None-Match": corp2_hdrs["etag"]})
        self.assertEqual(st, 304)

        for keyword, total in ((inc_title, 1), ("Unpublished title must stay private", 0)):
            query = urllib.parse.quote(keyword)
            st, _, _, raw = s.req("GET", f"/api/binary/article/list/archive/1/10.aeds?keyword={query}")
            self.assertEqual(st, 200)
            frame_type, payload = decode_aeds(raw)
            self.assertEqual(frame_type, 1)
            self.assertEqual(struct.unpack_from("<i", payload, 9)[0], total)
            if total:
                self.assertIn(inc_title.encode(), payload)

        for path, expected_ftype in (
            ("/api/binary/article/list/home/1/10.aeds", 1),
            ("/api/binary/article/list/archive/1/10.aeds", 1),
            ("/api/binary/article/hot/5.aeds", 3),
            ("/api/binary/article/hot/10.aeds", 3),
            (f"/api/binary/article/{art_id}/related.aeds", 27),
            ("/api/binary/category", 9),
            ("/api/binary/tag", 10),
        ):
            st, _, _, raw = s.req("GET", path)
            self.assertEqual(st, 200, path)
            self.assertEqual(decode_aeds(raw)[0], expected_ftype, path)

        q_enc = urllib.parse.quote("引擎")
        st, _, _, raw = s.req("GET", f"/api/v2/public/search.aeds?q={q_enc}")
        self.assertEqual(st, 200)
        self.assertEqual(decode_aeds(raw)[0], 33081)

    def test_draft_rollback_copies_stored_revision_atomically(self) -> None:
        from concurrent.futures import ThreadPoolExecutor

        with isolated_stack() as s:
            _, _, auth = s.ensure_admin()
            published_id, _ = s.ensure_articles()
            title = "Stored rollback source | 中文"
            body = "源😀\n" + "0123456789abcdef" * (16 * 1024)

            def save(article_id: int, rev: int, text: str) -> tuple[int, int]:
                payload = struct.pack("<iq", article_id, rev) + uuid.uuid4().bytes
                payload += aeds_text(title) + aeds_text(text)
                st, _, _, reply = s.req("POST", "/api/v2/authoring/save.aeds", encode_aeds(32771, payload), auth)
                self.assertEqual(st, 200, reply)
                return struct.unpack_from("<iq", decode_aeds(reply)[1])

            def rollback(article_id: int, expected: int, source: int) -> tuple[int, bytes]:
                payload = struct.pack("<iqq", article_id, expected, source) + uuid.uuid4().bytes
                payload += aeds_text("Restore previous draft")
                st, _, _, reply = s.req("POST", "/api/v2/authoring/rollback.aeds", encode_aeds(32802, payload), auth)
                return st, reply

            article_id, initial_rev = save(0, 0, body)
            self.assertEqual(initial_rev, 1)
            summary = "Stored rollback summary"
            tag_ids = sorted(s.tag_ids[:2])
            # The source revision contains metadata that differs from the current draft.
            s.admin_sql(f"UPDATE public.article_revision SET author_summary = '{summary}' "
                        f"WHERE article_id = {article_id} AND revision = 1")
            s.admin_sql(f"INSERT INTO public.article_revision_category VALUES ({article_id}, 1, {s.cat_id})")
            s.admin_sql("INSERT INTO public.article_revision_tag VALUES " +
                        ", ".join(f"({article_id}, 1, {tag})" for tag in tag_ids))
            _, second_rev = save(article_id, 1, "Current draft")
            self.assertEqual(second_rev, 2)
            # Create a legitimate sparse revision history in the isolated fixture.
            s.admin_sql(f"INSERT INTO public.article_revision (article_id, revision, title, body, happened_at) "
                        f"SELECT article_id, 4, title, body, clock_timestamp() FROM public.article_revision "
                        f"WHERE article_id = {article_id} AND revision = 2; "
                        f"UPDATE public.article SET revision = 4 WHERE id = {article_id}")

            for expected, source, status, message in (
                (3, 1, 409, b"Draft revision changed."),
                (4, 3, 404, b"Source revision not found."),
            ):
                st, reply = rollback(article_id, expected, source)
                self.assertEqual(st, status, reply)
                self.assertIn(message, decode_aeds(reply)[1])

            owner = s.sql(f"SELECT owner_id FROM public.article WHERE id = {article_id}")
            foreign = uuid.uuid4()
            s.admin_sql(f"INSERT INTO public.blog_user (id, name, role, enabled, generation) "
                        f"VALUES ('{foreign}', 'rollback-foreign-owner', 'user', true, 1); "
                        f"UPDATE public.article SET owner_id = '{foreign}' WHERE id = {article_id}")
            st, reply = rollback(article_id, 4, 1)
            self.assertEqual(st, 404, reply)
            self.assertIn(b"Draft not found.", decode_aeds(reply)[1])
            s.admin_sql(f"UPDATE public.article SET owner_id = '{owner}', deleted = true WHERE id = {article_id}")
            st, reply = rollback(article_id, 4, 1)
            self.assertEqual(st, 404, reply)
            s.admin_sql(f"UPDATE public.article SET deleted = false WHERE id = {article_id}")

            constraint = "e2e_reject_rollback_category"
            s.admin_sql(f"ALTER TABLE public.article_revision_category ADD CONSTRAINT {constraint} "
                        f"CHECK (article_id <> {article_id} OR revision <> 5)")
            try:
                st, reply = rollback(article_id, 4, 1)
                self.assertEqual(st, 500, reply)
                self.assertEqual(s.sql(f"SELECT revision FROM public.article WHERE id = {article_id}"), "4")
                self.assertEqual(s.sql(f"SELECT count(*) FROM public.article_revision "
                                       f"WHERE article_id = {article_id} AND revision = 5"), "0")
            finally:
                s.admin_sql(f"ALTER TABLE public.article_revision_category DROP CONSTRAINT {constraint}")

            # The existing FOR UPDATE/expected-revision contract permits one winner.
            with ThreadPoolExecutor(max_workers=2) as executor:
                replies = list(executor.map(lambda _: rollback(article_id, 4, 1), range(2)))
            self.assertEqual(sorted(st for st, _ in replies), [200, 409], replies)
            expected_reply = encode_aeds(32770, struct.pack("<iq", article_id, 5)
                                         + aeds_text(title) + aeds_text(body) + b"\0")
            self.assertEqual(next(reply for st, reply in replies if st == 200), expected_reply)
            self.assertEqual(s.sql(
                f"SELECT a.revision = 5 AND a.title = r.title AND a.body = r.body "
                f"AND r.title = src.title AND r.body = src.body "
                f"AND r.author_summary = src.author_summary AND r.happened_at <= a.updated_at "
                f"FROM public.article a JOIN public.article_revision r ON (r.article_id, r.revision) = (a.id, a.revision) "
                f"JOIN public.article_revision src ON src.article_id = a.id AND src.revision = 1 WHERE a.id = {article_id}"
            ), "t")
            self.assertEqual(s.sql(f"SELECT category_id FROM public.article_revision_category "
                                   f"WHERE article_id = {article_id} AND revision = 5"), str(s.cat_id))
            self.assertEqual(s.sql(f"SELECT string_agg(tag_id::text, ',' ORDER BY tag_id) FROM public.article_revision_tag "
                                   f"WHERE article_id = {article_id} AND revision = 5"), ",".join(map(str, tag_ids)))

            # Rolling back a private draft never withdraws the existing publication.
            prior_publication = s.sql(f"SELECT publication_id FROM public.article_publication WHERE article_id = {published_id}")
            source = s.art_rev
            _, current = save(published_id, source, "Private edit after publication")
            st, reply = rollback(published_id, current, source)
            self.assertEqual(st, 200, reply)
            self.assertEqual(reply, encode_aeds(32770, struct.pack("<iq", published_id, current + 1)
                                                + aeds_text(s.art_title) + aeds_text(s.art_body) + b"\1"))
            self.assertEqual(s.sql(f"SELECT publication_id FROM public.article_publication WHERE article_id = {published_id}"),
                             prior_publication)

            # The epoch is the durable fence; no mutation is permitted after it advances.
            s.admin_sql("UPDATE public.instance_lease_state SET epoch = epoch + 1 WHERE singleton")
            st, reply = rollback(article_id, 5, 1)
            self.assertEqual(st, 503, reply)
            self.assertEqual(s.sql(f"SELECT revision FROM public.article WHERE id = {article_id}"), "5")

    def test_04_draft_save_receipts_metadata_and_body_edit_chain(self) -> None:
        s = shared_stack()
        _, _, auth = s.ensure_admin()
        s.ensure_articles()
        save_path = "/api/v2/authoring/save.aeds"
        title = "草稿 | Draft save regression"

        def command(article_id: int, revision: int, key: uuid.UUID, body: str) -> bytes:
            return struct.pack("<iq", article_id, revision) + key.bytes + aeds_text(title) + aeds_text(body)

        def receipt(article_id: int, revision: int, body: str) -> bytes:
            return encode_aeds(32770, struct.pack("<iq", article_id, revision) + aeds_text(title) + aeds_text(body) + b"\0")

        def save(frame: bytes) -> bytes:
            status, _, _, reply = s.req("POST", save_path, frame, auth)
            self.assertEqual(status, 200, reply)
            return reply

        initial_body = "The original draft.\n"
        create = encode_aeds(32771, command(0, 0, uuid.uuid4(), initial_body))
        created = save(create)
        article_id, = struct.unpack_from("<i", decode_aeds(created)[1])
        self.assertGreater(article_id, 0)
        self.assertEqual(created, receipt(article_id, 1, initial_body))

        other_body = "Draft save receipt rollback fixture."
        other_create = encode_aeds(32771, command(0, 0, uuid.uuid4(), other_body))
        constraint = "e2e_reject_draft_save_receipt"
        s.admin_sql(f"ALTER TABLE public.article_command ADD CONSTRAINT {constraint} CHECK (body <> '{other_body}')")
        try:
            status, _, _, reply = s.req("POST", save_path, other_create, auth)
            self.assertEqual(status, 500, reply)
            self.assertEqual(s.sql(
                f"SELECT EXISTS (SELECT 1 FROM public.article WHERE body = '{other_body}' "
                f"UNION ALL SELECT 1 FROM public.article_revision WHERE body = '{other_body}' "
                f"UNION ALL SELECT 1 FROM public.article_command WHERE body = '{other_body}')"
            ), "f")
        finally:
            s.admin_sql(f"ALTER TABLE public.article_command DROP CONSTRAINT IF EXISTS {constraint}")
        other = save(other_create)
        other_id, = struct.unpack_from("<i", decode_aeds(other)[1])
        self.assertGreater(other_id, 0)
        self.assertNotEqual(other_id, article_id)
        self.assertEqual(other, receipt(other_id, 1, other_body))

        tag_ids = sorted(s.tag_ids[:2])
        taxonomy = struct.pack("<iiii", s.cat_id, 2, *tag_ids)
        assignment = (struct.pack("<iq", article_id, 1) + uuid.uuid4().bytes
                      + struct.pack("<iiii", s.cat_id, 2, *reversed(tag_ids)))
        status, _, _, reply = s.req("POST", "/api/v2/authoring/taxonomy/assign.aeds", encode_aeds(32791, assignment), auth)
        self.assertEqual(status, 200, reply)
        summary = "Preserve this authored summary."
        summary_edit = struct.pack("<iq", article_id, 2) + uuid.uuid4().bytes + aeds_text(summary)
        status, _, _, reply = s.req("POST", "/api/v2/authoring/summary.aeds", encode_aeds(33016, summary_edit), auth)
        self.assertEqual(status, 200, reply)

        prefix, old, new, suffix = "前😀", "旧🐈", "新🚀", "后 |。\n"
        full_body = prefix + old + suffix
        full_key = uuid.uuid4()
        full_save = encode_aeds(32771, command(article_id, 3, full_key, full_body))
        full_reply = save(full_save)
        self.assertEqual(full_reply, receipt(article_id, 4, full_body))
        self.assertEqual(
            s.sql(f"SELECT encode(fingerprint, 'hex') FROM public.article_command WHERE command_id = '{full_key}'"),
            hashlib.sha384(f"save|{article_id}|3|{title}|{full_body}".encode("utf-8")).hexdigest(),
        )

        changed = encode_aeds(32771, command(article_id, 3, full_key, full_body + "Different text.\n"))
        status, _, _, reply = s.req("POST", save_path, changed, auth)
        self.assertEqual(status, 409, reply)
        self.assertIn(b"Idempotency key reused with different payload.", decode_aeds(reply)[1])

        # Both the offset and removal length count UTF-16 code units, not code points.
        edits = struct.pack("<iii", 1, len(prefix.encode("utf-16-le")) // 2, len(old.encode("utf-16-le")) // 2) + aeds_text(new)
        mapped_body = prefix + new + suffix
        mapped_save = encode_aeds(33042, command(article_id, 4, uuid.uuid4(), mapped_body) + edits)
        mapped_reply = save(mapped_save)
        self.assertEqual(mapped_reply, receipt(article_id, 5, mapped_body))

        self.assertEqual(save(create), created)
        self.assertEqual(save(full_save), full_reply)
        self.assertEqual(save(mapped_save), mapped_reply)
        stale = encode_aeds(32771, command(article_id, 4, uuid.uuid4(), full_body))
        status, _, _, reply = s.req("POST", save_path, stale, auth)
        self.assertEqual(status, 409, reply)
        self.assertIn(b"Draft revision changed concurrently.", decode_aeds(reply)[1])

        for path, expected in (
            (f"/api/v2/authoring/draft/{article_id}/taxonomy.aeds", encode_aeds(32790, struct.pack("<iq", article_id, 5) + taxonomy)),
            (f"/api/v2/authoring/summary/{article_id}.aeds", encode_aeds(33017, struct.pack("<iq", article_id, 5) + aeds_text(summary))),
        ):
            status, _, _, reply = s.req("GET", path, headers=auth)
            self.assertEqual(status, 200, reply)
            self.assertEqual(reply, expected)

        status, _, _, reply = s.req(
            "GET", f"/api/v2/authoring/draft/{article_id}/revisions/4.aeds?revision=5&map=body-edit", headers=auth,
        )
        self.assertEqual(status, 200, reply)
        digests = aeds_text(hashlib.sha384(full_body.encode()).hexdigest()) + aeds_text(hashlib.sha384(mapped_body.encode()).hexdigest())
        chain = struct.pack("<iqq?", article_id, 5, 4, True) + aeds_text(full_body) + aeds_text(mapped_body)
        self.assertEqual(reply, encode_aeds(33043, chain + struct.pack("<i", 1) + digests + edits))

        inserted = "插🦉"
        inserted_body = prefix + inserted + new + suffix
        span = struct.pack("<ii", len(prefix.encode("utf-16-le")) // 2, len(inserted.encode("utf-16-le")) // 2)
        insertion_payload = command(article_id, 5, uuid.uuid4(), inserted_body)
        insertion = encode_aeds(33032, insertion_payload + span)
        bad_crc = bytearray(insertion)
        bad_crc[14] ^= 1
        # The maximum title and body plus one trailing byte exceed this type's cap but fit the Save route cap.
        oversized = (struct.pack("<iq", article_id, 5) + uuid.uuid4().bytes
                     + aeds_text("T" * 256) + aeds_text("B" * (1 << 20)) + b"\0")
        for frame, message in (
            (bytes(bad_crc), b"Invalid AEDS type, length, or checksum"),
            (encode_aeds(32771, oversized), b"AEDS frame exceeds maximum byte budget"),
            (encode_aeds(33032, insertion_payload + span + b"\0"), b"Trailing AEDS payload data"),
            (encode_aeds(32771, command(article_id, 0, uuid.uuid4(), full_body)), b"Invalid article command."),
            (encode_aeds(32771, command(article_id, 5, uuid.uuid4(), "Text\0here")), b"AEDS text must not contain NUL bytes."),
            (encode_aeds(33032, insertion_payload + struct.pack("<ii", -1, 1)), b"Invalid body insertion command."),
        ):
            with self.subTest(message=message):
                status, _, _, reply = s.req("POST", save_path, frame, auth)
                self.assertEqual(status, 400, reply)
                frame_type, error = decode_aeds(reply)
                self.assertEqual(frame_type, 251)
                self.assertEqual(error[8:].split(b"\0", 1)[0], message)

        self.assertEqual(save(insertion), receipt(article_id, 6, inserted_body))
        status, _, _, reply = s.req(
            "GET", f"/api/v2/authoring/draft/{article_id}/revisions/5.aeds?revision=6&map=body-insertion", headers=auth,
        )
        self.assertEqual(status, 200, reply)
        digests = aeds_text(hashlib.sha384(mapped_body.encode()).hexdigest()) + aeds_text(hashlib.sha384(inserted_body.encode()).hexdigest())
        coords = struct.pack("<iqq?", article_id, 6, 5, True)
        self.assertEqual(reply, encode_aeds(33033, coords + span + digests + aeds_text(mapped_body) + aeds_text(inserted_body)))


if __name__ == "__main__":
    unittest.main()
