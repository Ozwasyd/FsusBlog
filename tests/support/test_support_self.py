"""Unit tests for shared tests/support infrastructure (no PG or network required)."""
from __future__ import annotations

import pathlib
import tempfile
import unittest

from tests.support.binaries import find_stale_binaries
from tests.support.pg_cluster import _validate_ident, free_tcp_port


class SupportInfrastructureTest(unittest.TestCase):
    def test_free_tcp_port_returns_valid_ephemeral_port(self) -> None:
        port = free_tcp_port()
        self.assertGreater(port, 0)
        self.assertLessEqual(port, 65535)

    def test_validate_ident_accepts_safe_identifiers_and_rejects_injection(self) -> None:
        self.assertEqual(_validate_ident("fsusblog_v3", "database"), "fsusblog_v3")
        self.assertEqual(_validate_ident("fsus_app_2", "role"), "fsus_app_2")
        for bad in ("", "1abc", "a; DROP TABLE x;", "UpperCase", "has-dash"):
            with self.assertRaises(ValueError):
                _validate_ident(bad, "database")

    def test_find_stale_binaries_reports_missing_binary(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            stale = find_stale_binaries(["nonexistent-binary-for-test"], source_roots=[pathlib.Path(tmp)])
            self.assertEqual(stale, ["nonexistent-binary-for-test"])


if __name__ == "__main__":
    unittest.main()
