#!/usr/bin/env python3
"""Transitional wrapper (removed in Phase 3) forwarding CI bench_pg18.py to modular PG integration + EXPLAIN bench."""
from __future__ import annotations

import pathlib
import subprocess
import sys

REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent


def main() -> int:
    rc = subprocess.run(
        [sys.executable, str(REPO_ROOT / "tools" / "test.py"), "pg-int", "--tier", "fast", "--no-build"],
        cwd=str(REPO_ROOT),
    ).returncode
    if rc != 0:
        return rc
    return subprocess.run(
        [sys.executable, str(REPO_ROOT / "tests" / "bench" / "run_pg_bench.py"), *sys.argv[1:]],
        cwd=str(REPO_ROOT),
    ).returncode


if __name__ == "__main__":
    raise SystemExit(main())
