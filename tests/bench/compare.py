"""Compare scheduled arrivals on exact local revisions in fresh loopback stacks."""
from __future__ import annotations

import argparse
import json
import os
import pathlib

from tests.bench.bench_http_arrivals import run
from tests.bench.comparison_build import digest, native_build, revision
from tests.bench.measurement import database, machine, resources
from tests.bench.mixed_workload import mixed
from tests.e2e.base import isolated_stack
from tests.support import REPO_ROOT


def configure(parser: argparse.ArgumentParser) -> None:
    parser.add_argument("--baseline", required=True, type=revision, help="Full trusted local commit SHA")
    parser.add_argument("--output", type=pathlib.Path, required=True, help="New JSON Lines file")
    parser.add_argument("--rate", type=int, default=25, help="Scheduled operations per second")
    parser.add_argument("--seconds", type=int, default=60)
    parser.add_argument("--workers", type=int, default=16)
    parser.add_argument("--backlog", type=int, default=32)
    parser.add_argument("--timeout", type=float, default=5)
    parser.add_argument("--noise-pct", type=float, default=15, help="Maximum absolute A/A p99 shift")
    parser.add_argument("-j", "--jobs", type=int, default=2)


def measure(binaries: pathlib.Path, args: argparse.Namespace) -> dict:
    with isolated_stack(bin_dir=binaries, prefix="fsus_compare_") as stack:
        workload = mixed(stack, args.rate * args.seconds, args.timeout)
        db = database(stack)
        with resources(stack) as metrics:
            result = run(stack.origin, workload, rps=args.rate, seconds=args.seconds, workers=args.workers,
                         backlog=args.backlog, timeout=args.timeout)
        return dict(database=db, resources=metrics, **result)


def main(args: argparse.Namespace) -> int:
    if not (1 <= args.rate <= 10000 and 1 <= args.seconds <= 86400
            and args.rate * args.seconds <= 1_000_000 and 1 <= args.workers <= 128
            and 0 <= args.backlog <= 4096 and 0 < args.timeout <= 60
            and 0 <= args.noise_pct <= 100 and 1 <= args.jobs <= 128):
        raise SystemExit("Invalid timing, capacity or tolerance.")
    if not __debug__:
        raise SystemExit("Fixture checks require Python assertions.")
    # Discard inherited server settings, including database, data paths and credentials.
    for key in list(os.environ):
        if key.startswith("FSUSBLOG_"):
            del os.environ[key]
    binaries, info = native_build(args.baseline, args.jobs)
    settings = {k: v for k, v in vars(args).items() if k != "output"}
    sources = [*sorted((REPO_ROOT / "tests/bench").glob("*.py")), REPO_ROOT / "tests/e2e/base.py",
               *sorted((REPO_ROOT / "tests/support").glob("*.py"))]
    args.output.parent.mkdir(parents=True, exist_ok=True)
    with args.output.open("x", encoding="utf-8") as stream:
        def record(event, **data):
            print(json.dumps(dict(event=event, **data), sort_keys=True, allow_nan=False), file=stream, flush=True)

        record("plan", machine=machine(), build=info, settings=settings,
               sources={str(p.relative_to(REPO_ROOT)): digest(p) for p in sources},
               scope="One-host loopback HTTP/1.1, scheduled operations, fresh PG18 per arm",
               skipped=["allocations", "packet counters", "TLS/H2/H3", "packet loss", "browser"])
        runs = []
        for position in (1, 2):
            result = measure(binaries, args)
            record("run", phase="AA", position=position, sha=args.baseline, **result)
            runs.append(result["total"])
        a, b = (row["latency_ms"]["p99"] for row in runs)
        shift = 100 * (b / a - 1) if a and b is not None else None
        complete = all(row["ok"] == row["scheduled"] for row in runs)
        stable = complete and shift is not None and abs(shift) <= args.noise_pct
        record("calibration", p99_shift_pct=shift, within_noise=stable, all_ok=complete)
        print(f"A/A p99 {a} / {b} ms, within tolerance: {stable}. Results in {args.output}")
        return 0 if stable else 1
