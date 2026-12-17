"""E2E Domain 05: Publication proofs v2, signed appearance, plugin preview, offline CLI & SQLite3 legacy migration."""
from __future__ import annotations

import hashlib
import json
import pathlib
import sqlite3
import struct
import subprocess
import sys
import tempfile
import unittest
import uuid

from tests.e2e.base import shared_stack
from tests.support.binaries import bin_path
from tests.support.pg_cluster import TempPgCluster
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
        self.assertEqual(len(log_head["signatureHex"]), 6618)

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
        self.assertTrue(cp_out["dualAnchoredSlhDsa192s"])
        self.assertGreaterEqual(cp_out["seq"], 2)

        tr_ver = s.cli_json("publication-transparency", "verify")
        self.assertTrue(tr_ver["ok"])
        self.assertTrue(tr_ver["mlDsa65HeadVerified"])
        self.assertTrue(tr_ver["slhDsa192sCheckpointVerified"])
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
        _, _, auth = s.ensure_admin()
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
        self.assertEqual(bm_out["tableCount"], 195)
        self.assertEqual(len(bm_out["manifestSha384"]), 96)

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
            CREATE TABLE Articles (Id INTEGER PRIMARY KEY, Title TEXT NOT NULL, Content TEXT NOT NULL, Summary TEXT, CategoryId INTEGER, IsPublished INTEGER, CreatedAt TEXT, UpdatedAt TEXT, PublishedAt TEXT);
            CREATE TABLE Comments (Id INTEGER PRIMARY KEY, ArticleId INTEGER NOT NULL, AuthorName TEXT, Content TEXT NOT NULL, IsApproved INTEGER, CreatedAt TEXT);
        """)
        sq.execute("INSERT INTO Categories VALUES (1, 'Systems', 'Low-level systems'), (2, 'Crypto', 'ZK and pairings')")
        sq.execute("INSERT INTO Tags VALUES (1, 'pure-std', 'Zero deps'), (2, 'sqlite-btree', 'B-tree parser')")
        sq.execute(
            "INSERT INTO Articles VALUES (10, 'Legacy V1 Short', 'Hello from V1 SQLite!', 'Short summary', 1, 1, '2024-05-01 08:30:00', '2024-05-01 09:00:00', '2024-05-01 08:45:00')"
        )
        sq.execute(
            "INSERT INTO Articles VALUES (11, 'Legacy V1 Overflow', ?, 'Long overflow summary', 2, 1, '2023-11-15T22:15:30.250-05:00', NULL, '2023-11-15T22:15:30.250-05:00')",
            (long_overflow_body,),
        )
        sq.execute(
            "INSERT INTO Comments VALUES (1, 10, 'AliceV1', 'Great V1 post!', 1, '2024-05-02 10:00:00'), (2, 11, 'BobV1', 'Overflow works!', 1, NULL)"
        )
        sq.commit()
        sq.close()

        mig_dry = s.cli_json("migrate-legacy", "sqlite", str(legacy_db), "--dry-run", "--source-tz-offset=+08:00")
        self.assertEqual(
            (mig_dry["discoveredCategories"], mig_dry["discoveredTags"], mig_dry["discoveredArticles"],
             mig_dry["discoveredComments"], mig_dry["importedArticles"], mig_dry["sourceTzOffsetSec"]),
            (2, 2, 2, 2, 0, 28800),
        )

        mig_run = s.cli_json("migrate-legacy", "sqlite", str(legacy_db), "--source-tz-offset=+08:00")
        self.assertEqual(
            (mig_run["importedCategories"], mig_run["importedTags"], mig_run["importedArticles"], mig_run["importedComments"]),
            (2, 2, 2, 2),
        )
        got_ovf = int(s.sql("SELECT length(body) FROM public.article WHERE title = 'Legacy V1 Overflow'"))
        self.assertEqual(got_ovf, len(long_overflow_body))
        # Verify naive SQLite timestamps used --source-tz-offset=+08:00 -> exact UTC instants,
        # while explicit -05:00 offset ignored --source-tz-offset and converted directly to UTC.
        self.assertEqual(
            s.sql("SELECT to_char(created_at AT TIME ZONE 'UTC', 'YYYY-MM-DD\"T\"HH24:MI:SS.MS\"Z\"') FROM public.article WHERE title = 'Legacy V1 Short'"),
            "2024-05-01T00:30:00.000Z",
        )
        self.assertEqual(
            s.sql("SELECT to_char(published_at AT TIME ZONE 'UTC', 'YYYY-MM-DD\"T\"HH24:MI:SS.MS\"Z\"') FROM public.article_publication p JOIN public.article a ON a.id = p.article_id WHERE a.title = 'Legacy V1 Short'"),
            "2024-05-01T00:45:00.000Z",
        )
        self.assertEqual(
            s.sql("SELECT to_char(created_at AT TIME ZONE 'UTC', 'YYYY-MM-DD\"T\"HH24:MI:SS.MS\"Z\"') FROM public.article WHERE title = 'Legacy V1 Overflow'"),
            "2023-11-16T03:15:30.250Z",
        )
        self.assertEqual(
            s.sql("SELECT to_char(created_at AT TIME ZONE 'UTC', 'YYYY-MM-DD\"T\"HH24:MI:SS.MS\"Z\"') FROM public.comment WHERE display_name = 'AliceV1'"),
            "2024-05-02T02:00:00.000Z",
        )

        imported = int(s.sql("SELECT id FROM public.article WHERE title = 'Legacy V1 Short'"))
        old_publication = s.sql(f"SELECT publication_id FROM public.article_publication WHERE article_id = {imported}")
        recorded = s.sql(
            "SELECT count(*) FROM public.article_publication_history h "
            "JOIN public.article_publication p USING (article_id, publication_id, revision, publication_no) "
            f"WHERE h.article_id = {imported} AND h.event_no = 1 AND h.kind = 'publish' "
            "AND h.happened_at = p.published_at AND h.xmin = p.xmin"
        )
        frame = encode_aeds(32771, struct.pack("<iq", imported, 1) + uuid.uuid4().bytes
                            + aeds_text("Legacy V1 Short") + aeds_text("Replacement legacy body."))
        st, _, _, _ = s.req("POST", "/api/v2/authoring/publish.aeds", frame, auth)
        self.assertEqual(st, 200)
        self.assertEqual(recorded, "1")
        self.assertEqual(s.sql(
            f"SELECT supersedes_id FROM public.article_publication_history WHERE article_id = {imported} AND event_no = 2"
        ), old_publication)

    def test_04_publish_saved_revision_retains_bytes_and_receipt(self) -> None:
        s = shared_stack()
        _, _, auth = s.ensure_admin()
        save_path = "/api/v2/authoring/save.aeds"
        publish_path = "/api/v2/authoring/publish.aeds"

        def command(article_id: int, revision: int, key: uuid.UUID, title: str, body: str) -> bytes:
            return encode_aeds(32771, struct.pack("<iq", article_id, revision) + key.bytes
                               + aeds_text(title) + aeds_text(body))

        def draft(revision: int, title: str, body: str, published: bool) -> bytes:
            return encode_aeds(32770, struct.pack("<iq", article_id, revision)
                               + aeds_text(title) + aeds_text(body) + bytes((published,)))

        status, _, _, reply = s.req("POST", save_path, command(0, 0, uuid.uuid4(), "Initial draft", "First body."), auth)
        self.assertEqual(status, 200, reply)
        frame_type, fields = decode_aeds(reply)
        self.assertEqual(frame_type, 32770)
        article_id, initial_revision = struct.unpack_from("<iq", fields)
        self.assertGreater(article_id, 0)

        title = "已保存的草稿 | Saved article"
        body = "## 已保存的正文 🚀\r\n\r\nText with a literal | and trailing space. \r\n"
        saved_revision = initial_revision + 1
        status, _, _, reply = s.req("POST", save_path, command(article_id, initial_revision, uuid.uuid4(), title, body), auth)
        self.assertEqual((status, reply), (200, draft(saved_revision, title, body, False)))

        for partial_title, partial_body in ((title, ""), ("", body)):
            with self.subTest(title_present=bool(partial_title)):
                frame = command(article_id, saved_revision, uuid.uuid4(), partial_title, partial_body)
                status, _, _, reply = s.req("POST", publish_path, frame, auth)
                self.assertEqual(status, 400, reply)
                self.assertEqual(decode_aeds(reply)[0], 251)

        publish_key = uuid.uuid4()
        publish_saved = command(article_id, saved_revision, publish_key, "", "")
        published_revision = saved_revision + 1
        expected_receipt = draft(published_revision, title, body, True)
        status, _, _, reply = s.req("POST", publish_path, publish_saved, auth)
        self.assertEqual((status, reply), (200, expected_receipt))

        # Replay the original command after the draft has advanced to different text.
        later_title, later_body = "A later private draft", "The next draft must stay private.\n"
        later_edit = command(article_id, published_revision, uuid.uuid4(), later_title, later_body)
        status, _, _, reply = s.req("POST", save_path, later_edit, auth)
        self.assertEqual((status, reply), (200, draft(published_revision + 1, later_title, later_body, True)))
        status, _, _, reply = s.req("POST", publish_path, publish_saved, auth)
        self.assertEqual((status, reply), (200, expected_receipt))

        for frame, message in (
            (command(article_id, saved_revision, uuid.uuid4(), "", ""), b"Article revision changed concurrently."),
            (command(article_id, saved_revision, publish_key, title, body), b"Idempotency key reused with different payload."),
        ):
            status, _, _, reply = s.req("POST", publish_path, frame, auth)
            self.assertEqual(status, 409, reply)
            error_type, error_payload = decode_aeds(reply)
            self.assertEqual(error_type, 251)
            self.assertIn(message, error_payload)

        self.assertEqual(s.sql(
            f"SELECT concat_ws(':', revision, published_revision, publication_count) FROM public.article WHERE id = {article_id}"
        ), f"{published_revision + 1}:{published_revision}:1")
        publication_id = int(s.sql(
            f"SELECT publication_id FROM public.article_publication WHERE article_id = {article_id} AND revision = {published_revision}"
        ))

        head_path = "/integrity/v2/log/head.json"
        status, _, _, original_head = s.req("GET", head_path)
        self.assertEqual(status, 200, original_head)
        current_draft_revision = published_revision + 1
        rejected_revision = current_draft_revision + 1
        rejected_key = uuid.uuid4()
        rejected_publish = command(article_id, current_draft_revision, rejected_key, "", "")
        # Alter only the new revision copy, keeping its source and previous publication intact.
        s.admin_sql(f"""
            CREATE FUNCTION public.e2e_rewrite_published_copy() RETURNS trigger LANGUAGE plpgsql AS $$
            BEGIN
                NEW.body := NEW.body || ' [rewritten publication copy]';
                RETURN NEW;
            END;
            $$;
            CREATE TRIGGER e2e_rewrite_published_copy BEFORE INSERT ON public.article_revision
            FOR EACH ROW WHEN (NEW.article_id = {article_id} AND NEW.revision = {rejected_revision})
            EXECUTE FUNCTION public.e2e_rewrite_published_copy();
        """)
        try:
            status, _, _, reply = s.req("POST", publish_path, rejected_publish, auth)
            self.assertEqual(status, 500, reply)
            self.assertEqual(decode_aeds(reply)[0], 251)
        finally:
            s.admin_sql("""
                DROP TRIGGER IF EXISTS e2e_rewrite_published_copy ON public.article_revision;
                DROP FUNCTION IF EXISTS public.e2e_rewrite_published_copy();
            """)

        status, _, _, reply = s.req("GET", f"/api/v2/authoring/draft/{article_id}.aeds", headers=auth)
        self.assertEqual((status, reply), (200, draft(current_draft_revision, later_title, later_body, True)))
        status, _, _, reply = s.req("GET", head_path)
        self.assertEqual((status, reply), (200, original_head))
        self.assertEqual(s.sql(
            f"SELECT concat_ws(':', a.published_revision, a.publication_count, p.publication_id) "
            f"FROM public.article a JOIN public.article_publication p ON p.article_id = a.id WHERE a.id = {article_id}"
        ), f"{published_revision}:1:{publication_id}")
        changed_rows = [
            f"SELECT 1 FROM public.{table} WHERE article_id = {article_id} AND revision = {rejected_revision}"
            for table in ("article_revision", "article_publication_history", "article_publication_rights",
                          "article_publication_canonical", "blog_outbox")
        ]
        changed_rows.append(f"SELECT 1 FROM public.article_command WHERE command_id = '{rejected_key}'")
        self.assertEqual(s.sql(f"SELECT EXISTS ({' UNION ALL '.join(changed_rows)})"), "f")

        status, _, _, reply = s.req("GET", f"/api/binary/article/{article_id}.aeds")
        self.assertEqual(status, 200, reply)
        frame_type, payload = decode_aeds(reply)
        self.assertEqual(frame_type, 2)
        record = struct.unpack_from("<I", payload, 12)[0]
        blob = struct.unpack_from("<I", payload, 36)[0]
        self.assertEqual(struct.unpack_from("<q", payload, record + 48)[0], published_revision)
        for offset, text in ((76, title), (84, body)):
            start, length = struct.unpack_from("<II", payload, record + offset)
            self.assertEqual(payload[blob + start : blob + start + length], text.encode("utf-8"))

        status, _, _, reply = s.req("GET", f"/integrity/v2/article/{article_id}/{publication_id}/daily-proof.json")
        self.assertEqual(status, 200, reply)
        proof = json.loads(reply)
        self.assertEqual((proof["articleId"], proof["publicationId"], proof["revision"], proof["publicationNo"]),
                         (article_id, publication_id, published_revision, 1))
        self.assertEqual(proof["keyId"], "key-v1")
        self.assertEqual(len(proof["signatureHex"]), 6618)
        canonical = s.cli_json("publication-canonical", "verify", str(publication_id))
        self.assertTrue(canonical["ok"])
        self.assertEqual((canonical["publicationCount"], canonical["canonicalVerified"], canonical["canonicalMismatched"]),
                         (1, 1, 0))

    def test_05_v1_to_v3_upgrade_and_schema_admission_guards(self) -> None:
        cli_bin = bin_path("fsusblog-cli")
        server_bin = bin_path("fsusblog-server")
        repo_root = pathlib.Path(__file__).resolve().parent.parent.parent
        upgrade_tool = repo_root / "tools" / "ops-upgrade-v1-to-v3.py"

        with TempPgCluster(prefix="fsus_v1_upg_", db_name="v1_upg", auth_mode="trust", listen_tcp=False) as pg:
            pg.apply_schema(cli_bin=cli_bin)
            db_dsn = pg.conn_uri()
            db_env = {**pg.env, "FSUSBLOG_DB": db_dsn}

            # 1. Verify schema admission fails closed when backdrop_sha384 is missing.
            pg.psql_scalar(
                "ALTER TABLE public.article_publication_canonical DROP COLUMN backdrop_sha384",
                as_superuser=True,
            )
            bad_col = subprocess.run([str(cli_bin), "verify"], env=db_env, capture_output=True, text=True)
            self.assertNotEqual(bad_col.returncode, 0)
            self.assertIn("backdrop_sha384", bad_col.stdout + bad_col.stderr)

            # 2. Construct exact v1.0.x schema shape + traffic rows and verify fail-closed admission.
            pg.psql_scalar(
                "CREATE ROLE test_dml_app LOGIN; "
                "ALTER TABLE public.article_publication_canonical "
                "  DROP CONSTRAINT article_publication_canonical_canonical_version_check, "
                "  ADD CONSTRAINT article_publication_canonical_canonical_version_check CHECK (canonical_version IN (2, 3)); "
                "DROP TABLE public.article_publication_backdrop; "
                "DROP TABLE public.article_revision_backdrop; "
                "ALTER TABLE public.site_traffic_daily RENAME COLUMN day_utc TO day; "
                "ALTER TABLE public.site_traffic_daily_summary RENAME COLUMN day_utc TO day; "
                "ALTER TABLE public.site_traffic_path_daily RENAME COLUMN day_utc TO day; "
                "ALTER TABLE public.site_traffic_referrer_daily RENAME COLUMN day_utc TO day; "
                "ALTER TABLE public.site_traffic_client_daily RENAME COLUMN day_utc TO day; "
                "ALTER TABLE public.site_traffic_article_region_daily RENAME COLUMN day_utc TO day; "
                "INSERT INTO public.site_traffic_daily (day, region, is_bot, views) VALUES ('2026-12-11', 'US', false, 42); "
                "INSERT INTO public.site_traffic_daily_summary (day, is_bot, views, uv_hll) "
                "  VALUES ('2026-12-11', false, 42, decode(repeat('00', 4096), 'hex')); "
                "INSERT INTO public.site_traffic_path_daily (day, path, is_bot, views) VALUES ('2026-12-11', '/', false, 42); "
                "INSERT INTO public.site_traffic_referrer_daily (day, channel, domain, views) VALUES ('2026-12-11', 0, 'direct', 42); "
                "INSERT INTO public.site_traffic_client_daily (day, device, browser, is_bot, views) VALUES ('2026-12-11', 1, 1, false, 42); "
                "BEGIN; "
                "SET CONSTRAINTS ALL DEFERRED; "
                "INSERT INTO public.blog_user (id, name, role, enabled, generation) "
                "  VALUES ('11111111-1111-4111-8111-111111111111', 'v1-upgrade-author', 'admin', true, 1); "
                "INSERT INTO public.article (owner_id, revision, title, body, published_revision, publication_count, deleted) "
                "  VALUES ('11111111-1111-4111-8111-111111111111', 1, 'V1.0.x Upgrade Article', 'Upgrade AEDS v2 roundtrip body', 1, 1, false); "
                "INSERT INTO public.article_revision (article_id, revision, title, body, happened_at) "
                "  SELECT id, 1, title, body, clock_timestamp() FROM public.article WHERE title = 'V1.0.x Upgrade Article'; "
                "INSERT INTO public.article_publication (article_id, revision, publication_no, published_at) "
                "  SELECT id, 1, 1, clock_timestamp() FROM public.article WHERE title = 'V1.0.x Upgrade Article'; "
                "COMMIT;",
                as_superuser=True,
            )
            bad_v1 = subprocess.run([str(cli_bin), "verify"], env=db_env, capture_output=True, text=True)
            self.assertNotEqual(bad_v1.returncode, 0)

            # 3. Export custom-format dump for isolated rehearse verification.
            with tempfile.TemporaryDirectory(prefix="fsus_v1_e2e_") as tmp_str:
                tmp_dir = pathlib.Path(tmp_str)
                dump_path = tmp_dir / "v1.dump"
                subprocess.run(
                    [str(pg.pg_bin / "pg_dump"), "--format=custom", "--no-owner", "--no-acl",
                     f"--dbname={db_dsn}", f"--file={dump_path}"],
                    env=pg.env,
                    check=True,
                    capture_output=True,
                )
                dump_sha = hashlib.sha256(dump_path.read_bytes()).hexdigest()
                mini_dist = tmp_dir / "dist"
                mini_dist.mkdir()
                (mini_dist / "index.html").write_text("<!doctype html><title>FsusBlog</title>", encoding="utf-8")

                rehearse_res = subprocess.run(
                    [
                        sys.executable, str(upgrade_tool), "rehearse", str(dump_path),
                        "--sha256", dump_sha,
                        "--cli-bin", str(cli_bin),
                        "--server-bin", str(server_bin),
                        "--web-dist", str(mini_dist),
                    ],
                    env={**pg.env, "PG_BIN": str(pg.pg_bin)},
                    capture_output=True,
                    text=True,
                    check=True,
                )
                rehearse_json = json.loads(rehearse_res.stdout)
                self.assertTrue(rehearse_json["schema"]["ok"])
                self.assertTrue(rehearse_json["canonical"]["ok"])
                self.assertEqual(rehearse_json["canonical"]["publicationCount"], 1)
                self.assertEqual(rehearse_json["http"]["publishedArticles"], 1)
                self.assertEqual(rehearse_json["http"]["publicRoutes"], 6)
                self.assertEqual(rehearse_json["preservedTables"], rehearse_json["rollbackTablesMatched"])

            # 4. Run offline apply with --app-role directly and confirm data preservation + double-apply rejection.
            apply_res = subprocess.run(
                [sys.executable, str(upgrade_tool), "apply", "--app-role", "test_dml_app", "--cli-bin", str(cli_bin)],
                env={**db_env, "PG_BIN": str(pg.pg_bin)},
                capture_output=True,
                text=True,
                check=True,
            )
            apply_json = json.loads(apply_res.stdout)
            self.assertTrue(apply_json["schema"]["ok"])
            self.assertEqual(apply_json["grantedAppRole"], "test_dml_app")
            self.assertEqual(
                pg.psql_scalar(
                    "SELECT views FROM public.site_traffic_daily WHERE day_utc = '2026-12-11' AND region = 'US'",
                    as_superuser=True,
                ),
                "42",
            )
            self.assertEqual(
                pg.psql_scalar(
                    "SELECT has_table_privilege('test_dml_app', 'public.article_publication_backdrop', 'SELECT,INSERT,UPDATE,DELETE')",
                    as_superuser=True,
                ),
                "t",
            )
            second_apply = subprocess.run(
                [sys.executable, str(upgrade_tool), "apply", "--cli-bin", str(cli_bin)],
                env={**db_env, "PG_BIN": str(pg.pg_bin)},
                capture_output=True,
                text=True,
            )
            self.assertNotEqual(second_apply.returncode, 0)
            self.assertIn("already appears to be on the v3.0.0 schema", second_apply.stderr)

            # 5. Verify schema admission also fails closed if a daily traffic table reverts day_utc -> day.
            pg.psql_scalar(
                "ALTER TABLE public.site_traffic_daily RENAME COLUMN day_utc TO day",
                as_superuser=True,
            )
            bad_day = subprocess.run([str(cli_bin), "verify"], env=db_env, capture_output=True, text=True)
            self.assertNotEqual(bad_day.returncode, 0)
            self.assertIn("day_utc", bad_day.stdout + bad_day.stderr)


if __name__ == "__main__":
    unittest.main()
