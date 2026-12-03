"""E2E Domain 02: Public content, feeds/sitemap parity, Gzip, integrated HTTP/2 (h2c), and search LSM."""
from __future__ import annotations

import datetime
import email.utils
import gzip
import socket
import struct
import subprocess
import unittest
import urllib.parse
import uuid
import xml.etree.ElementTree as ET

from tests.e2e.base import shared_stack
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


if __name__ == "__main__":
    unittest.main()
