from __future__ import annotations

import importlib.util
import pathlib
import sys
import unittest

from tests.support.aeds_client import encode_aeds

ROOT = pathlib.Path(__file__).resolve().parent.parent.parent


def _load_tool_module(name: str, filename: str):
    path = ROOT / "tools" / filename
    spec = importlib.util.spec_from_file_location(name, path)
    assert spec is not None and spec.loader is not None
    mod = importlib.util.module_from_spec(spec)
    sys.modules[name] = mod
    spec.loader.exec_module(mod)
    return mod


class UpgradeToolsUnitTest(unittest.TestCase):
    def test_v2_rehearsal_maps_site_traffic_daily_day_to_day_utc(self) -> None:
        v2_mod = _load_tool_module("ops_rehearse_v2_upgrade", "ops-rehearse-v2-upgrade.py")
        self.assertEqual(v2_mod.target_column_name("site_traffic_daily", "day"), "day_utc")
        self.assertEqual(v2_mod.target_column_name("site_traffic_daily", "region"), "region")
        self.assertEqual(v2_mod.target_column_name("article", "id"), "id")

    def test_v1_to_v3_upgrade_sql_contains_locks_tables_and_optional_grants(self) -> None:
        v1_mod = _load_tool_module("ops_upgrade_v1_to_v3", "ops-upgrade-v1-to-v3.py")
        sql_no_grant = v1_mod.build_upgrade_sql(None)
        self.assertIn(str(v1_mod.OWNERSHIP_LOCK), sql_no_grant)
        self.assertIn(str(v1_mod.BOOTSTRAP_LOCK), sql_no_grant)
        self.assertNotIn("GRANT SELECT", sql_no_grant)
        for tbl in v1_mod.NEW_BACKDROP_TABLES:
            self.assertIn(f"CREATE TABLE public.{tbl}", sql_no_grant)
        for tbl in v1_mod.TRAFFIC_DAILY_TABLES:
            self.assertIn(f"ALTER TABLE public.{tbl} RENAME COLUMN day TO day_utc;", sql_no_grant)

        sql_with_grant = v1_mod.build_upgrade_sql("fsus_app")
        self.assertIn(
            'GRANT SELECT, INSERT, UPDATE, DELETE ON public.article_revision_backdrop, '
            'public.article_publication_backdrop TO "fsus_app";',
            sql_with_grant,
        )
        with self.assertRaises(ValueError):
            v1_mod.build_upgrade_sql("fsus_app; DROP TABLE article;")

    def test_v1_to_v3_upgrade_ddl_matches_authoritative_sql_files(self) -> None:
        v1_mod = _load_tool_module("ops_upgrade_v1_to_v3", "ops-upgrade-v1-to-v3.py")
        sql_01 = (ROOT / "sql" / "01-core.sql").read_text(encoding="utf-8")
        sql_02 = (ROOT / "sql" / "02-authoring.sql").read_text(encoding="utf-8")
        sql_04 = (ROOT / "sql" / "04-operations.sql").read_text(encoding="utf-8")
        self.assertIn("backdrop_sha384 bytea CONSTRAINT article_publication_canonical_backdrop_sha384_check", sql_01)
        self.assertIn("CHECK (canonical_version IN (2, 3, 4))", sql_01)
        for tbl in v1_mod.NEW_BACKDROP_TABLES:
            self.assertIn(f"CREATE TABLE public.{tbl}", sql_02)
        for tbl in v1_mod.TRAFFIC_DAILY_TABLES:
            self.assertIn(f"CREATE TABLE public.{tbl}", sql_04)
            self.assertIn("day_utc date NOT NULL CHECK (isfinite(day_utc))", sql_04)

    def test_v1_to_v3_decode_aeds_validates_16_byte_header_and_crc16(self) -> None:
        v1_mod = _load_tool_module("ops_upgrade_v1_to_v3", "ops-upgrade-v1-to-v3.py")
        payload = b"hello v3.0.0 article detail body"
        frame = encode_aeds(2, payload)
        self.assertEqual(v1_mod.decode_aeds(frame), (2, payload))
        with self.assertRaises(ValueError):
            v1_mod.decode_aeds(frame[:15])
        with self.assertRaises(ValueError):
            v1_mod.decode_aeds(b"NOPE" + frame[4:])
        corrupted = bytearray(frame)
        corrupted[-1] ^= 0xFF
        with self.assertRaises(ValueError):
            v1_mod.decode_aeds(bytes(corrupted))
        with self.assertRaises(ValueError):
            v1_mod.decode_aeds(frame + b"\x00")


if __name__ == "__main__":
    unittest.main()
