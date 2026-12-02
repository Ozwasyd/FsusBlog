"""E2E Domain 05: Publication proofs v2, signed appearance, plugin preview, offline CLI & SQLite3 legacy migration."""
from __future__ import annotations

import json
import sqlite3
import struct
import unittest

from tests.e2e.base import shared_stack
from tests.support.aeds_client import (
    aeds_text,
    decode_aeds,
    decode_mfa_challenge_result_proof,
    decode_passkey_login_begin,
    encode_aeds,
    solve_pow_challenge,
)


class IntegrityThemeAndCliE2ETest(unittest.TestCase):
    def test_01_publication_proofs_v2_and_daily_checkpoints(self) -> None:
        s = shared_stack()
        art_id, _ = s.ensure_articles()

        st, _, _, raw = s.req("GET", "/integrity/v2/keys.json")
        self.assertEqual(st, 200)
        self.assertEqual(json.loads(raw)["keys"][0]["keyId"], "key-v1")

        st, _, _, raw = s.req("GET", "/integrity/v2/log/head.json")
        self.assertEqual(st, 200)
        log_head = json.loads(raw)
        self.assertGreaterEqual(log_head["seq"], 2)
        self.assertEqual(len(log_head["signatureHex"]), 128)

        st, _, _, raw = s.req("GET", f"/integrity/v2/article/{art_id}/{s.pub_id}/daily-proof.json")
        self.assertEqual(st, 200)
        self.assertEqual(json.loads(raw)["keyId"], "key-v1")

        st, _, _, raw = s.req("GET", f"/integrity/v2/article/{art_id}/{s.pub_id}/rights.json")
        self.assertEqual(st, 200)
        self.assertEqual(json.loads(raw)["articleId"], art_id)

        can_out = s.cli_json("publication-canonical", "verify")
        self.assertTrue(can_out["ok"])
        self.assertGreaterEqual(can_out["canonicalVerified"], 2)
        self.assertEqual(can_out["canonicalMismatched"], 0)

        cp_out = s.cli_json("publication-transparency", "checkpoint-daily")
        self.assertTrue(cp_out["ok"])
        self.assertGreaterEqual(cp_out["seq"], 2)

        tr_ver = s.cli_json("publication-transparency", "verify")
        self.assertTrue(tr_ver["ok"])
        self.assertGreaterEqual(tr_ver["entryCount"], 2)

        st, _, _, raw = s.req("GET", "/integrity/v2/checkpoints/head.json")
        self.assertEqual(st, 200)
        self.assertEqual(json.loads(raw)["seq"], cp_out["seq"])

    def test_02_signed_appearance_and_sandboxed_plugin_preview(self) -> None:
        s = shared_stack()
        admin_key, _, auth = s.ensure_admin()
        art_id, _ = s.ensure_articles()

        st, _, _, raw = s.req("GET", "/api/v2/admin/identity/appearance.aeds", headers=auth)
        self.assertEqual((st, decode_aeds(raw)[0]), (200, 32936))
        st, _, _, raw = s.req("GET", "/api/v2/admin/identity/appearance/catalog.aeds", headers=auth)
        self.assertEqual((st, decode_aeds(raw)[0]), (200, 32937))
        self.assertIn(s.theme_digest.encode(), raw)

        app_cmd = encode_aeds(
            32938,
            struct.pack("<q", 0) + aeds_text("") + aeds_text("") + aeds_text(s.theme_digest) + aeds_text("") + b"\x00",
        )
        st, _, _, raw = s.req(
            "POST", "/api/v2/admin/identity/appearance/pow.aeds", b"",
            {**auth, "X-Fsus-Pow-Client-Nonce": "0123456789abcdef0123456789abcdef"},
        )
        self.assertEqual(st, 200)
        app_pow = solve_pow_challenge(raw)

        st, _, _, raw = s.req("POST", "/api/v2/admin/identity/appearance/step-up/begin.aeds", app_cmd, auth)
        self.assertEqual(st, 200)
        su_s, _, su_c = decode_passkey_login_begin(raw)
        st, _, _, raw = s.req(
            "POST", "/api/v2/admin/identity/appearance/step-up/complete.aeds",
            admin_key.make_assertion(su_s, su_c, discoverable=False), auth,
        )
        self.assertEqual(st, 200)
        app_mfa = decode_mfa_challenge_result_proof(raw)
        st, _, _, raw = s.req(
            "POST", "/api/v2/admin/identity/appearance/apply.aeds", app_cmd,
            {**auth, "X-Fsus-Pow-Proof": app_pow, "X-Fsus-Mfa-Proof": app_mfa},
        )
        self.assertEqual((st, decode_aeds(raw)[0]), (200, 240))

        st, _, _, css_body = s.req("GET", "/site-appearance/current.css")
        self.assertEqual(st, 200)
        self.assertIn(b"--fsus-accent: #1a56db", css_body)

        # Sandboxed Plugin Preview (ad-hoc JS + V2 3-phase consent)
        cur_rev = int(s.sql(f"SELECT revision FROM public.article WHERE id = {art_id}"))
        plugin_src = b'export default { id: "preview", hooks: { "markdown.render.before": (ctx) => ctx.payload + "\\n\\n<!-- plugin-ok -->" } };'
        st, _, _, preview_md = s.req(
            "POST", f"/api/v2/authoring/draft/{art_id}/plugin-preview.md?pluginId=preview",
            plugin_src, {**auth, "Content-Type": "text/javascript"},
        )
        self.assertEqual(st, 200)
        self.assertIn(b"<!-- plugin-ok -->", preview_md)

        st, chdrs, _, _ = s.req("POST", f"/api/v2/authoring/draft/{art_id}/plugin-preview.md?revision={cur_rev}&consent=1", b"", auth)
        self.assertEqual(st, 204)
        self.assertEqual(len(chdrs.get("x-fsus-plugin-consent", "")), 64)
        st, phdrs, _, pbody = s.req(
            "POST", f"/api/v2/authoring/draft/{art_id}/plugin-preview.md?revision={cur_rev}", b"",
            {**auth, "X-Fsus-Plugin-Consent": chdrs["x-fsus-plugin-consent"]},
        )
        self.assertEqual(st, 200)
        self.assertIn("text/plain", phdrs.get("content-type", ""))
        self.assertGreater(len(pbody), 0)

    def test_03_offline_cli_operations_and_sqlite_legacy_migration(self) -> None:
        s = shared_stack()
        s.ensure_admin()
        art_id, _ = s.ensure_articles()
        sub_frame = s.ensure_subscription()

        can_tok = s.cli_json("site-subscription", "issue-cancel", "reader@example.com", "2")["cancelProof"]
        st, _, _, _ = s.req(
            "POST", "/api/v2/subscription/cancel.aeds", sub_frame, {**s.base_mut, "X-Fsus-Subscription-Proof": can_tok}
        )
        self.assertEqual(st, 200)
        self.assertEqual(s.sql("SELECT COUNT(*) FROM public.site_subscription WHERE enabled"), "0")

        pub_rev = int(s.sql(f"SELECT published_revision FROM public.article WHERE id = {art_id}"))
        resp_cli = s.cli_json("article-responsibility", "record", str(art_id), str(pub_rev), "Editorial", "Primary review", "REF-001")
        self.assertGreater(resp_cli["snapshotId"], 0)
        st, _, _, raw = s.req("GET", f"/integrity/article/{art_id}/responsibility.json")
        self.assertEqual(st, 200)
        self.assertEqual(json.loads(raw)["responsibleParty"], "Editorial")

        bm_out = s.cli_json("backup", "measure")
        self.assertEqual(bm_out["tableCount"], 182)
        self.assertEqual(len(bm_out["manifestSha256"]), 64)

        self.assertTrue(s.cli_json("article-public-media", "verify")["ok"])
        self.assertTrue(s.cli_json("extension", "init")["initialized"])
        self.assertGreaterEqual(s.cli_json("notify", s.admin_handle, "System Check", "All systems nominal")["sequence"], 1)

        # Pure-Std SQLite3 Binary B-Tree Legacy Migrator CLI (including >5KB overflow page payload)
        legacy_db = s.tmpdir / "legacy_v1.sqlite3"
        long_overflow_body = "# Overflow Test\n" + ("Pure-std SQLite3 B-tree overflow page reconstruction! " * 140)
        sq = sqlite3.connect(str(legacy_db))
        sq.executescript("""
            CREATE TABLE Categories (Id INTEGER PRIMARY KEY, Name TEXT NOT NULL, Description TEXT);
            CREATE TABLE Tags (Id INTEGER PRIMARY KEY, Name TEXT NOT NULL, Description TEXT);
            CREATE TABLE Articles (Id INTEGER PRIMARY KEY, Title TEXT NOT NULL, Content TEXT NOT NULL, Summary TEXT, CategoryId INTEGER, IsPublished INTEGER);
            CREATE TABLE Comments (Id INTEGER PRIMARY KEY, ArticleId INTEGER NOT NULL, AuthorName TEXT, Content TEXT NOT NULL, IsApproved INTEGER);
        """)
        sq.execute("INSERT INTO Categories VALUES (1, 'Systems', 'Low-level systems'), (2, 'Crypto', 'ZK and pairings')")
        sq.execute("INSERT INTO Tags VALUES (1, 'pure-std', 'Zero deps'), (2, 'sqlite-btree', 'B-tree parser')")
        sq.execute("INSERT INTO Articles VALUES (10, 'Legacy V1 Short', 'Hello from V1 SQLite!', 'Short summary', 1, 1)")
        sq.execute("INSERT INTO Articles VALUES (11, 'Legacy V1 Overflow', ?, 'Long overflow summary', 2, 1)", (long_overflow_body,))
        sq.execute("INSERT INTO Comments VALUES (1, 10, 'AliceV1', 'Great V1 post!', 1), (2, 11, 'BobV1', 'Overflow works!', 1)")
        sq.commit()
        sq.close()

        mig_dry = s.cli_json("migrate-legacy", "sqlite", str(legacy_db), "--dry-run")
        self.assertEqual(
            (mig_dry["discoveredCategories"], mig_dry["discoveredTags"], mig_dry["discoveredArticles"],
             mig_dry["discoveredComments"], mig_dry["importedArticles"]),
            (2, 2, 2, 2, 0),
        )

        mig_run = s.cli_json("migrate-legacy", "sqlite", str(legacy_db))
        self.assertEqual(
            (mig_run["importedCategories"], mig_run["importedTags"], mig_run["importedArticles"], mig_run["importedComments"]),
            (2, 2, 2, 2),
        )
        got_ovf = int(s.sql("SELECT length(body) FROM public.article WHERE title = 'Legacy V1 Overflow'"))
        self.assertEqual(got_ovf, len(long_overflow_body))


if __name__ == "__main__":
    unittest.main()
