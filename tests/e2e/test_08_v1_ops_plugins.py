"""E2E Domain 08: Cluster/fence/circuit breaker, RUM/stats, JS+Lua plugins, themes, bulk ZIP, Vault, AOT, SPA shells & burst."""
from __future__ import annotations

import concurrent.futures
import gzip
import io
import json
import struct
import subprocess
import time
import unittest
import urllib.parse
import uuid
import zipfile

from tests.e2e.base import isolated_stack, shared_stack
from tests.support.aeds_client import aeds_text, decode_aeds, encode_aeds


class V1OpsPluginsAndShellsE2ETest(unittest.TestCase):
    def test_01_cluster_circuit_breaker_rum_and_stats(self) -> None:
        s = shared_stack()
        _, _, auth = s.ensure_admin()
        art_id, _ = s.ensure_articles()

        st, _, _, raw = s.req("GET", "/api/binary/author/ops/cluster/nodes", headers=auth)
        self.assertEqual(st, 200)
        self.assertGreaterEqual(len(json.loads(decode_aeds(raw)[1])["nodes"]), 1)

        st, _, _, raw = s.req("GET", "/api/binary/author/ops/cluster/status", headers=auth)
        self.assertEqual(st, 200)
        self.assertTrue(json.loads(decode_aeds(raw)[1])["leaseCurrent"])

        st, _, _, raw = s.req(
            "POST", "/api/ops/deployment/activate",
            encode_aeds(240, json.dumps({"releaseId": "v3-rel-2", "version": "3.0.0"}).encode()), auth,
        )
        self.assertEqual(st, 200)
        self.assertTrue(json.loads(decode_aeds(raw)[1])["activated"])

        # Read-only circuit breaker blocks public POST with 503 then restores 200
        rum_payload = json.dumps({"route": f"/article/{art_id}", "lcpMs": 420.5, "inpMs": 18.0, "cls": 0.012, "ttfbMs": 32.0, "region": "CN"}).encode()
        st, _, _, raw = s.req("POST", "/api/ops/deployment/fence/toggle-readonly", encode_aeds(240, json.dumps({"readOnly": True}).encode()), auth)
        self.assertEqual(st, 200)
        self.assertTrue(json.loads(decode_aeds(raw)[1])["circuitBreakerActive"])
        try:
            st, _, _, _ = s.req("POST", "/api/binary/telemetry/rum", rum_payload, {**s.base_mut, "Content-Type": "application/json"})
            self.assertEqual(st, 503)
        finally:
            st, _, _, raw = s.req("POST", "/api/ops/deployment/fence/toggle-readonly", encode_aeds(240, json.dumps({"readOnly": False}).encode()), auth)
            self.assertEqual(st, 200)
            self.assertFalse(json.loads(decode_aeds(raw)[1])["circuitBreakerActive"])

        st, _, _, raw = s.req("POST", "/api/binary/telemetry/rum", rum_payload, {**s.base_mut, "Content-Type": "application/json"})
        self.assertEqual(st, 200)
        beacon = json.loads(decode_aeds(raw)[1])
        self.assertTrue(beacon["accepted"])
        beacon_id = beacon["beaconId"]
        self.assertIs(type(beacon_id), int)
        self.assertGreater(beacon_id, 0)
        self.assertEqual(s.sql(f"SELECT route FROM public.v1_rum_beacon WHERE id = {beacon_id}"), f"/article/{art_id}")

        # Phase 44: Concurrent RUM beacon burst exercises synchronous RumGroupCommitter (distinct durable IDs)
        def post_rum_burst(idx: int) -> int:
            payload = json.dumps({
                "route": f"/article/{art_id}",
                "lcpMs": 120.0 + idx,
                "inpMs": 10.0 + idx,
                "cls": 0.01,
                "ttfbMs": 20.0 + idx,
                "region": "CN",
            }).encode()
            bst, _, _, braw = s.req("POST", "/api/binary/telemetry/rum", payload, {**s.base_mut, "Content-Type": "application/json"})
            self.assertEqual(bst, 200)
            bdoc = json.loads(decode_aeds(braw)[1])
            self.assertTrue(bdoc["accepted"])
            bid = bdoc["beaconId"]
            self.assertIs(type(bid), int)
            return bid

        with concurrent.futures.ThreadPoolExecutor(max_workers=6) as pool:
            burst_ids = list(pool.map(post_rum_burst, range(6)))
        self.assertEqual(len(set(burst_ids)), 6)
        id_csv = ",".join(str(bid) for bid in burst_ids)
        self.assertEqual(int(s.sql(f"SELECT COUNT(*) FROM public.v1_rum_beacon WHERE id IN ({id_csv})")), 6)
        time.sleep(0.3)  # Allow GCRA RatePolicy::Command bucket to replenish before subsequent tests

        # Ensure at least one visible and one hidden/blocked comment exist so this test works standalone too
        s.sql(f"""
            INSERT INTO public.comment
              (article_id, id, parent_id, root_id, depth, moderation_status, deleted, body, author_mode, display_name, display_language, created_at)
            VALUES
              ({art_id}, 9101, NULL, 9101, 0, 1, false, 'Ops visible comment', 3, 'Ops', 'zh-CN', clock_timestamp()),
              ({art_id}, 9102, NULL, 9102, 0, 1, true, 'Ops deleted comment', 3, 'Ops', 'zh-CN', clock_timestamp()),
              ({art_id}, 9103, NULL, 9103, 0, 1, false, 'Ops blocked comment', 3, 'Ops', 'zh-CN', clock_timestamp())
            ON CONFLICT (article_id, id) DO UPDATE SET created_at = clock_timestamp();
            INSERT INTO public.comment_blocked_region (article_id, comment_id, region_code)
              VALUES ({art_id}, 9103, 'ZZ') ON CONFLICT DO NOTHING;
        """)

        st, hdrs, _, raw = s.req("GET", "/api/binary/stats")
        stats = json.loads(decode_aeds(raw)[1])
        self.assertEqual(st, 200)
        self.assertGreaterEqual(stats["publishedArticles"], 1)
        self.assertIn("no-store", hdrs["cache-control"])
        self.assertEqual(stats["totalReads"], int(s.sql("SELECT COALESCE(SUM(views), 0) FROM public.article_read_total")))
        self.assertEqual(stats["approvedComments"], int(s.sql("SELECT COUNT(*) FROM public.comment WHERE moderation_status=1 AND NOT deleted")))

        st, hdrs, _, raw = s.req("GET", "/api/binary/stats/recent-comments")
        recent = json.loads(decode_aeds(raw)[1])["comments"]
        self.assertEqual(st, 200)
        self.assertIn("no-store", hdrs["cache-control"])
        self.assertTrue(recent)
        expected_ids = s.sql(
            "SELECT c.article_id, c.id FROM public.comment c JOIN public.article a ON a.id=c.article_id "
            "WHERE c.moderation_status=1 AND NOT c.deleted AND NOT a.deleted AND a.published_revision IS NOT NULL "
            "AND NOT EXISTS (SELECT 1 FROM public.comment_blocked_region br WHERE br.article_id=c.article_id AND br.comment_id=c.id) "
            "ORDER BY c.created_at DESC, c.id DESC LIMIT 20"
        )
        recent_keys = [(entry["articleId"], entry["commentId"]) for entry in recent]
        self.assertEqual(recent_keys, [tuple(map(int, row.split("|"))) for row in expected_ids.splitlines()])
        self.assertTrue(set(recent_keys).isdisjoint({(art_id, 102), (art_id, 103), (art_id, 200), (art_id, 9102), (art_id, 9103)}))

        st, hdrs, _, raw = s.req("GET", "/api/binary/stats/regions")
        regions = json.loads(decode_aeds(raw)[1])["regions"]
        self.assertEqual(st, 200)
        self.assertIn("no-store", hdrs["cache-control"])
        self.assertTrue(any(r["region"] == "CN" and r["hits"] >= 1 for r in regions))

        st, _, _, raw = s.req("GET", "/api/binary/author/analytics", headers=auth)
        an = json.loads(decode_aeds(raw)[1])
        self.assertEqual(st, 200)
        self.assertGreaterEqual(an["rum"]["beacons"], 1)
        self.assertGreater(an["rum"]["avgLcpMs"], 100.0)

        for method, path, body, check_key, check_val in (
            ("GET", "/api/binary/author/cache/diagnostics", None, "publishedArticles", None),
            ("POST", "/api/binary/author/cache/actions", encode_aeds(240, json.dumps({"action": "warm"}).encode()), "ok", True),
            ("GET", "/api/ops/health/ready-detail", None, "ok", True),
            ("GET", "/api/binary/author/ops/backup", None, "tableCount", 187),
            ("GET", "/api/binary/author/ops/dangerous-operations/policy", None, "requirePasskeyStepUp", True),
            ("POST", "/api/binary/author/integrity/fix", encode_aeds(240, b"{}"), "healthy", True),
        ):
            st, _, _, raw = s.req(method, path, body, auth)
            self.assertEqual(st, 200, path)
            parsed = json.loads(decode_aeds(raw)[1])
            if check_val is None:
                self.assertGreaterEqual(parsed[check_key], 1)
            else:
                self.assertEqual(parsed[check_key], check_val)

    def test_02_js_lua_plugins_themes_fonts_and_customization(self) -> None:
        s = shared_stack()
        _, _, auth = s.ensure_admin()

        # V1 AI Assist remains excluded (404)
        st, _, _, _ = s.req("POST", "/api/binary/author/ai-assist", encode_aeds(240, b"{}"), auth)
        self.assertEqual(st, 404)

        bad_hook = encode_aeds(240, json.dumps({"id": "bad", "runtime": "lua", "sourceCode": "return {}", "hooks": ["not.a.hook"]}).encode())
        st, _, _, _ = s.req("POST", "/api/binary/author/plugins/install", bad_hook, auth)
        self.assertEqual(st, 400)

        js_src = 'export default { hooks: { "markdown.render.before": function(ctx) { return { transformed: (ctx.payload.text || "") + " [JS-OK]" }; } } };'
        st, _, _, raw = s.req(
            "POST", "/api/binary/author/plugins/install",
            encode_aeds(240, json.dumps({
                "id": "demo-js", "runtime": "js", "name": "Demo JS", "sourceCode": js_src,
                "hooks": ["markdown.render.before"], "capabilities": ["markdown.transform"],
            }).encode()), auth,
        )
        self.assertEqual(st, 200)
        self.assertTrue(json.loads(decode_aeds(raw)[1])["installed"])
        st, _, _, raw = s.req(
            "POST", "/api/binary/author/plugins/demo-js/actions",
            encode_aeds(240, json.dumps({"action": "test-hook", "hook": "markdown.render.before", "payload": {"text": "Hello"}}).encode()), auth,
        )
        self.assertEqual(st, 200)
        js_res = json.loads(decode_aeds(raw)[1])
        self.assertTrue(js_res["ok"])
        self.assertIn("[JS-OK]", js_res["resultJson"])

        lua_src = 'function on_hook(ctx) return { verdict = "ok", len = string.len(ctx.payload.body or "") } end'
        st, _, _, raw = s.req(
            "POST", "/api/binary/author/plugins/install",
            encode_aeds(240, json.dumps({
                "id": "demo-lua", "runtime": "lua", "name": "Demo Lua 5.4", "sourceCode": lua_src,
                "hooks": ["comment.submit.before"], "capabilities": ["comment.read"],
            }).encode()), auth,
        )
        self.assertEqual(st, 200)
        self.assertTrue(json.loads(decode_aeds(raw)[1])["installed"])
        st, _, _, raw = s.req(
            "POST", "/api/binary/author/plugins/demo-lua/actions",
            encode_aeds(240, json.dumps({"action": "test-hook", "hook": "comment.submit.before", "payload": {"body": "Lua54Works"}}).encode()), auth,
        )
        self.assertEqual(st, 200)
        lua_res = json.loads(decode_aeds(raw)[1])
        self.assertTrue(lua_res["ok"])
        self.assertGreater(lua_res["instructionsUsed"], 0)
        self.assertIn("10", lua_res["resultJson"])

        # Theme Registry (XSS CSS scan) + Font Registry + Customization Profiles
        st, _, _, _ = s.req(
            "POST", "/api/binary/author/ops/themes/registry",
            encode_aeds(240, json.dumps({"id": "evil-theme", "css": "body { background: url(javascript:alert(1)); }"}).encode()), auth,
        )
        self.assertEqual(st, 400)

        st, _, _, raw = s.req(
            "POST", "/api/binary/author/ops/themes/registry",
            encode_aeds(240, json.dumps({"id": "scholar-dark", "version": "1.0.0", "css": ":root { --fsus-accent: #1d4ed8; }"}).encode()), auth,
        )
        self.assertEqual(st, 200)
        self.assertEqual(len(json.loads(decode_aeds(raw)[1])["sha384"]), 96)

        st, _, _, raw = s.req(
            "POST", "/api/binary/author/ops/themes/activations",
            encode_aeds(240, json.dumps({"themeId": "scholar-dark"}).encode()), auth,
        )
        self.assertEqual(st, 200)
        self.assertEqual(json.loads(decode_aeds(raw)[1])["activatedThemeId"], "scholar-dark")

        st, _, _, _ = s.req("POST", "/api/binary/author/ops/fonts/registry", encode_aeds(240, json.dumps({"id": "inter-v4", "family": "Inter"}).encode()), auth)
        self.assertEqual(st, 200)
        st, _, _, _ = s.req(
            "POST", "/api/binary/author/ops/customization/profiles",
            encode_aeds(240, json.dumps({"id": "main-site", "name": "Main", "draft": {"density": "compact"}}).encode()), auth,
        )
        self.assertEqual(st, 200)
        st, _, _, raw = s.req(
            "POST", "/api/binary/author/ops/customization/profiles/main-site/publish",
            encode_aeds(240, json.dumps({"changeset": {"density": "compact"}}).encode()), auth,
        )
        self.assertEqual(st, 200)
        self.assertEqual(json.loads(decode_aeds(raw)[1])["version"], 1)

    def test_03_bulk_zip_h2_parity_import_vault_aot_shells_and_burst(self) -> None:
        s = shared_stack()
        _, _, auth = s.ensure_admin()
        art_id, _ = s.ensure_articles()
        s.ensure_sensitive_dict()

        bulk_export = "/api/binary/author/content/export"
        st, _, _, _ = s.req("GET", bulk_export)
        self.assertEqual(st, 401)

        st, headers, _, zraw = s.req("GET", bulk_export, headers=auth)
        self.assertEqual(st, 200)
        self.assertEqual(zraw[:4], b"PK\x03\x04")
        self.assertEqual(headers["content-type"], "application/zip")
        self.assertIn("no-store", headers["cache-control"])
        self.assertEqual(headers["content-disposition"], 'attachment; filename="fsusblog-export.zip"')

        with zipfile.ZipFile(io.BytesIO(zraw)) as zf:
            names = zf.namelist()
            manifest = json.loads(zf.read("manifest.json"))
            articles = manifest["articles"]
            self.assertEqual([a["id"] for a in articles], sorted({a["id"] for a in articles}))
            self.assertEqual(names, [a["path"] for a in articles] + ["manifest.json"])
            self.assertTrue(any(a["id"] == art_id for a in articles))
            for exported in articles:
                article_id = exported["id"]
                self.assertEqual(exported["path"], f"articles/{article_id}.md")
                st, _, _, individual = s.req("GET", f"/api/binary/author/articles/{article_id}/export", headers=auth)
                self.assertEqual(st, 200)
                self.assertEqual(zf.read(exported["path"]), individual)
                self.assertIn(f'title: "{exported["title"]}"'.encode("utf-8"), individual)
                self.assertIn(b"published: true" if exported["published"] else b"published: false", individual)

        # HTTP/2 bulk ZIP parity + anonymous 401
        output = s.tmpdir / "h2-export.zip"
        for request_headers, expected_status in (({}, 401), (auth, 200)):
            curl_headers = [arg for item in request_headers.items() for arg in ("-H", f"{item[0]}: {item[1]}")]
            res = subprocess.run(
                ["curl", "--http2-prior-knowledge", "--silent", "--show-error", "--noproxy", "*",
                 "--max-time", "5", "--output", str(output), "--write-out", "%{http_version} %{http_code}",
                 *curl_headers, f"http://127.0.0.1:{s.h2_port}{bulk_export}"],
                capture_output=True, text=True, check=True, timeout=7,
            )
            self.assertEqual(res.stdout, f"2 {expected_status}")
            if expected_status == 200:
                with zipfile.ZipFile(output) as zf, zipfile.ZipFile(io.BytesIO(zraw)) as h1:
                    self.assertEqual(zf.namelist(), names)
                    self.assertIsNone(zf.testzip())
                    self.assertTrue(all(zf.read(n) == h1.read(n) for n in names if n != "manifest.json"))
                    self.assertEqual(json.loads(zf.read("manifest.json"))["articles"], articles)

        # Import, Templates, Pin/Unpin, Prepublish Check, Preview, Locale, Vault Sync, AOT
        st, _, _, raw = s.req(
            "POST", "/api/binary/author/articles/import",
            encode_aeds(240, json.dumps({
                "markdown": "---\ntitle: \"Imported Frontmatter\"\nsummary: \"From E2E\"\npublished: true\n---\n\n# Heading 1\nBody text here.",
            }).encode()), auth,
        )
        self.assertEqual(st, 200)
        self.assertEqual(json.loads(decode_aeds(raw)[1])["importedCount"], 1)

        st, _, _, raw = s.req(
            "POST", "/api/binary/author/templates",
            encode_aeds(240, json.dumps({"id": "tpl-tech", "name": "Tech Note", "titleTemplate": "[Note] ", "bodyTemplate": "# Overview\n", "tags": ["cpp23"]}).encode()),
            auth,
        )
        self.assertEqual(st, 200)
        self.assertTrue(json.loads(decode_aeds(raw)[1])["saved"])

        st, _, _, raw = s.req("POST", f"/api/binary/author/articles/{art_id}/pin", encode_aeds(240, json.dumps({"pinOrder": 1}).encode()), auth)
        self.assertEqual(st, 200)
        self.assertTrue(json.loads(decode_aeds(raw)[1])["pinned"])
        st, _, _, raw = s.req("GET", "/api/public/navigation-snapshot.aeds")
        self.assertEqual(st, 200)
        self.assertIn(art_id, json.loads(decode_aeds(raw)[1])["pinnedArticleIds"])
        st, _, _, _ = s.req("DELETE", f"/api/binary/author/articles/{art_id}/pin", headers=auth)
        self.assertEqual(st, 200)
        st, _, _, raw = s.req("GET", "/api/public/navigation-snapshot.aeds")
        self.assertEqual(st, 200)
        self.assertNotIn(art_id, json.loads(decode_aeds(raw)[1])["pinnedArticleIds"])

        st, _, _, raw = s.req(
            "POST", "/api/binary/author/prepublish-check",
            encode_aeds(240, json.dumps({"title": "Clean Post", "body": "# Intro\nThis is a clean well-structured technical article body."}).encode()), auth,
        )
        self.assertEqual(st, 200)
        self.assertTrue(json.loads(decode_aeds(raw)[1])["passed"])
        st, _, _, raw = s.req(
            "POST", "/api/binary/author/prepublish-check",
            encode_aeds(240, json.dumps({"title": "Bad Post", "body": "# Intro\n這裡有違禁詞必須被攔截。"}).encode()), auth,
        )
        self.assertEqual(st, 200)
        bad_chk = json.loads(decode_aeds(raw)[1])
        self.assertFalse(bad_chk["passed"])
        self.assertGreaterEqual(bad_chk["sensitiveMatches"], 1)

        st, _, _, raw = s.req("POST", "/api/binary/author/preview", encode_aeds(240, json.dumps({"markdown": "# Title\nHello **V3**!"}).encode()), auth)
        self.assertEqual(st, 200)
        self.assertIn("<strong>V3</strong>", json.loads(decode_aeds(raw)[1])["html"])

        st, _, sc_loc, _ = s.req("PUT", "/api/binary/locale-preference", encode_aeds(240, json.dumps({"locale": "en-US"}).encode()), s.base_mut)
        self.assertEqual(st, 200)
        self.assertTrue(any("fsus_locale=en-US" in c for c in sc_loc))

        vault_dir = s.tmpdir / "vault"
        vault_dir.mkdir(exist_ok=True)
        (vault_dir / "vault-note.md").write_text("---\ntitle: \"Vault Synced Note\"\npublished: true\n---\n\n# Vault\nSynced from disk!", encoding="utf-8")
        st, _, _, raw = s.req("POST", "/api/binary/author/ops/vault/sync", encode_aeds(240, json.dumps({"vaultDir": str(vault_dir)}).encode()), auth)
        self.assertEqual(st, 200)
        self.assertEqual(json.loads(decode_aeds(raw)[1])["syncedNow"], 1)

        st, _, _, raw = s.req("GET", "/internal/public-aot/manifest")
        self.assertEqual(st, 200)
        self.assertGreaterEqual(len(json.loads(raw)["routes"]), 2)
        st, _, _, raw = s.req("GET", "/internal/public-aot/health")
        self.assertEqual(st, 200)
        self.assertTrue(json.loads(raw)["ok"])

        # V2.1.0 Default Favicon/PWA Shell + V3 Admin SPA Shells
        st, _, _, home_html = s.req("GET", "/")
        self.assertEqual(st, 200)
        self.assertIn(b"favicon.svg", home_html)
        self.assertNotIn(b"fsus-public-origin", home_html)
        st, _, _, ico_bytes = s.req("GET", "/favicon.ico")
        self.assertEqual(st, 200)
        self.assertGreater(len(ico_bytes), 100)
        st, _, _, manifest_bytes = s.req("GET", "/manifest.webmanifest")
        self.assertEqual(st, 200)
        self.assertIn(b"android-chrome-192x192.png", manifest_bytes)
        st, _, _, svg_bytes = s.req("GET", "/assets/favicon/favicon.svg")
        self.assertEqual(st, 200)
        self.assertIn(b"<svg", svg_bytes)
        for admin_spa in ("/admin/shield", "/admin/ops"):
            st, spa_hdrs, _, spa_html = s.req("GET", admin_spa)
            self.assertEqual(st, 200, admin_spa)
            self.assertIn(b"<!doctype html>", spa_html.lower())
            self.assertIn(b'id="app"', spa_html)
            self.assertIn("noindex", spa_hdrs.get("x-robots-tag", ""))

        # 8-thread concurrent read burst with gzip + AEDS validation
        q_enc = urllib.parse.quote("引擎")

        def burst_worker(i: int) -> None:
            p = f"/api/binary/article/{art_id}.aeds" if (i % 3 == 0) else (
                "/api/binary/article/hot/10.aeds" if (i % 3 == 1) else f"/api/v2/public/search.aeds?q={q_enc}"
            )
            code, h, _, body = s.req("GET", p, headers={"Accept-Encoding": "gzip"})
            assert code == 200
            dec = gzip.decompress(body) if h.get("content-encoding") == "gzip" else body
            decode_aeds(dec)

        with concurrent.futures.ThreadPoolExecutor(max_workers=8) as ex:
            list(ex.map(burst_worker, range(32)))



    def test_04_published_imports_can_be_republished(self) -> None:
        with isolated_stack(prefix="fsusv3_import_history_") as s:
            _, _, auth = s.ensure_admin()
            route = "/api/binary/author/articles/import"

            st, _, _, raw = s.req("POST", route, encode_aeds(240, json.dumps({
                "title": "Single publication", "body": "Imported directly.", "published": True,
            }).encode()), auth)
            self.assertEqual(st, 200)
            single, = json.loads(decode_aeds(raw)[1])["articleIds"]

            zipped = io.BytesIO()
            with zipfile.ZipFile(zipped, "w") as archive:
                archive.writestr("published.md", "---\ntitle: ZIP publication\npublished: true\n---\nZIP body.")
                archive.writestr("draft.md", "---\ntitle: ZIP draft\n---\nDraft body.")
            st, _, _, raw = s.req("POST", route, zipped.getvalue(), auth)
            self.assertEqual(st, 200)
            zipped_public, draft = json.loads(decode_aeds(raw)[1])["articleIds"]

            vault_dir = s.tmpdir / "import-history-vault"
            vault_dir.mkdir()
            (vault_dir / "note.md").write_text(
                "---\ntitle: Vault publication\npublished: true\n---\nVault body.", encoding="utf-8")
            payload = encode_aeds(240, json.dumps({"vaultDir": str(vault_dir)}).encode())
            st, _, _, raw = s.req("POST", "/api/binary/author/ops/vault/sync", payload, auth)
            self.assertEqual(st, 200)
            self.assertEqual(json.loads(decode_aeds(raw)[1])["syncedNow"], 1)
            vault = int(s.sql("SELECT id FROM public.article WHERE title = 'Vault publication'"))

            for article in (single, zipped_public, vault):
                with self.subTest(article=article):
                    self.assertEqual(s.req("GET", f"/article/{article}")[0], 200)
                    old = int(s.sql(f"SELECT publication_id FROM public.article_publication WHERE article_id = {article}"))
                    recorded = s.sql(
                        "SELECT count(*) FROM public.article_publication_history h "
                        "JOIN public.article_publication p USING (article_id, publication_id, revision, publication_no) "
                        f"WHERE h.article_id = {article} AND h.event_no = 1 AND h.kind = 'publish' "
                        "AND h.happened_at = p.published_at AND h.xmin = p.xmin"
                    )
                    publish = struct.pack("<iq", article, 1) + uuid.uuid4().bytes + aeds_text("Republished import")
                    publish += aeds_text("Replacement body.")
                    st, _, _, _ = s.req("POST", "/api/v2/authoring/publish.aeds", encode_aeds(32771, publish), auth)
                    self.assertEqual(st, 200, "An imported publication must support normal replacement")
                    self.assertEqual(recorded, "1", "Initial history and publication must be committed together")
                    self.assertEqual(s.sql(
                        f"SELECT supersedes_id FROM public.article_publication_history WHERE article_id = {article} AND event_no = 2"
                    ), str(old))

            self.assertEqual(s.req("GET", f"/article/{draft}")[0], 404)
            self.assertEqual(s.sql(f"SELECT count(*) FROM public.article_publication_history WHERE article_id = {draft}"), "0")


if __name__ == "__main__":
    unittest.main()
