#!/usr/bin/env python3
"""Isolated 100% Vanilla PostgreSQL 18 EXPLAIN (ANALYZE, BUFFERS) & Wire-Engine Benchmark Runner."""
from __future__ import annotations

import argparse
import pathlib
import subprocess
import sys

REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent.parent
if str(REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(REPO_ROOT))

from tests.support.binaries import bin_path, ensure_binaries
from tests.support.pg_cluster import TempPgCluster


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--tcp", action="store_true", help="Benchmark over loopback TCP instead of Unix domain socket")
    ap.add_argument("--no-build", action="store_true", help="Skip automatic build check")
    args = ap.parse_args()

    ensure_binaries(
        ["fsusblog-cli", "fsusblog-bench-pg"],
        targets=["prod", "bench"],
        no_build=args.no_build,
        source_roots=[REPO_ROOT / "src", REPO_ROOT / "tests" / "bench", REPO_ROOT / "tests" / "native" / "pg"],
    )

    with TempPgCluster(prefix="fsuspgb_", db_name="fsusbench", auth_mode="trust") as pg:
        pg.apply_schema()
        dsn = pg.conn_uri(tcp=args.tcp)
        print(f"Transport: {'Loopback TCP' if args.tcp else 'Unix Domain Socket'} ({dsn})")
        res = subprocess.run([str(bin_path("fsusblog-bench-pg")), dsn], env=pg.env)
        return res.returncode


if __name__ == "__main__":
    raise SystemExit(main())
