"""Compare scheduled arrivals on exact local revisions in fresh loopback stacks."""
from __future__ import annotations

import argparse
import contextlib
import json
import os
import pathlib
import signal
import statistics
import subprocess

from tests.bench.bench_http_arrivals import run
from tests.bench.comparison_build import digest, native_build, revision
from tests.bench.measurement import database, machine, resources
from tests.bench.mixed_workload import mixed
from tests.e2e.base import isolated_stack
from tests.support import REPO_ROOT


def configure(parser: argparse.ArgumentParser) -> None:
    parser.add_argument("--baseline", required=True, type=revision, help="Full trusted local commit SHA")
    parser.add_argument("--candidate", type=revision, help="Full trusted local SHA. Omit for A/A only")
    parser.add_argument("--output", type=pathlib.Path, required=True, help="New JSON Lines file")
    parser.add_argument("--profile", choices=("mixed", "tls", "browser"), default="mixed")
    parser.add_argument("--rate", type=int, action="append", help="Operations per second (repeatable, default 25)")
    parser.add_argument("--seconds", type=int, default=60)
    parser.add_argument("--pairs", type=int, default=3, help="Interleaved pairs per level after A/A")
    parser.add_argument("--soak-seconds", type=int, help="Per build at first rate (default 900 with candidate, 0 without)")
    parser.add_argument("--workers", type=int, default=16)
    parser.add_argument("--backlog", type=int, default=32)
    parser.add_argument("--timeout", type=float, default=5)
    parser.add_argument("--kind", default="total", help="Operation kind for p99 comparisons (default total)")
    parser.add_argument("--noise-pct", type=float, default=15, help="Maximum absolute A/A p99 shift")
    parser.add_argument("--regression-pct", type=float, default=5, help="Maximum median paired p99 increase")
    parser.add_argument("--gain-pct", type=float, default=10, help="Minimum consistent p99 reduction of interest")
    parser.add_argument("-j", "--jobs", type=int, default=2)


def schedule(args: argparse.Namespace) -> list[dict]:
    if args.profile == "browser" and (args.workers != 1 or args.timeout < 0.001):
        raise SystemExit("Use --workers 1 and a timeout of at least 1 ms for serial browser navigations.")
    rates = args.rate or ([1] if args.profile == "browser" else [25])
    soak = args.soak_seconds if args.soak_seconds is not None else (900 if args.candidate else 0)
    if not (1 <= len(rates) <= 16 and len(set(rates)) == len(rates)
            and all(1 <= rate <= 10000 for rate in rates)
            and 1 <= args.seconds <= 86400 and 0 <= soak <= 86400 and 2 <= args.pairs <= 20
            and max(max(rates) * args.seconds, rates[0] * soak) <= 1_000_000
            and 1 <= args.workers <= 128 and 0 <= args.backlog <= 4096 and 0 < args.timeout <= 60
            and 0 <= args.noise_pct <= 100 and 0 <= args.regression_pct <= 100
            and 0 < args.gain_pct <= 100 and 1 <= args.jobs <= 128):
        raise SystemExit("Invalid timing, capacity or tolerance.")
    plan = []
    for rate in rates:
        plan.append(dict(phase="AA", pair=0, order="AA", rate=rate, seconds=args.seconds))
        if args.candidate:
            for pair in range(1, args.pairs + 1):
                plan.append(dict(phase="comparison", pair=pair, order="AB" if pair % 2 else "BA",
                                 rate=rate, seconds=args.seconds))
    if soak:
        plan.append(dict(phase="soak", pair=0, order="AB" if args.candidate else "A", rate=rates[0], seconds=soak))
    return plan


def measure(binaries: pathlib.Path, args: argparse.Namespace, rate: int, seconds: int,
            curl: str, web: pathlib.Path | None) -> dict:
    extra = {"FSUSBLOG_WEB_DIST_DIR": str(web / "dist")} if web else {}
    with contextlib.ExitStack() as clients:
        stack = clients.enter_context(isolated_stack(bin_dir=binaries, extra_env=extra, prefix="fsus_compare_"))
        if args.profile == "tls":
            from tests.bench.tls_workload import tls
            workload, coverage = tls(stack, curl, args.timeout)
        elif args.profile == "browser":
            from tests.bench.browser_workload import browser
            workload, coverage = clients.enter_context(browser(stack, web, args.timeout))
        else:
            workload = mixed(stack, rate * seconds, args.timeout)
            coverage = dict(skipped=[])
        planned = {item.kind for item in workload[:rate * seconds]}
        coverage["skipped"].extend(sorted({item.kind for item in workload} - planned))
        if args.kind != "total" and args.kind not in planned:
            raise ValueError("Selected operation is absent from this schedule")
        db = database(stack)
        if not db["version"].startswith("18.") or any(
                db[key] != "on" for key in ("fsync", "full_page_writes", "synchronous_commit")):
            raise RuntimeError("Expected PostgreSQL 18 with durable settings")
        with resources(stack) as metrics:
            result = run(stack.origin, workload, rps=rate, seconds=seconds, workers=args.workers,
                         backlog=args.backlog, timeout=args.timeout)
        return dict(database=db, resources=metrics, coverage=coverage, **result)


def delta(a, b):
    if not a or b is None:
        return None
    return round(100 * (b - a) / a, 6)


def evaluate(rows: list[dict], args: argparse.Namespace) -> dict:
    selected = [row["total"] if args.kind == "total" else row["by_kind"][args.kind] for row in rows]
    complete = all(row["total"]["ok"] == row["total"]["scheduled"] for row in rows)
    p99 = [row["latency_ms"]["p99"] for row in selected]
    noise = delta(*p99[:2])
    stable = (all(row["total"]["ok"] == row["total"]["scheduled"] for row in rows[:2])
              and noise is not None and abs(noise) <= args.noise_pct)
    result = dict(aa_p99_ms=p99[:2], p99_shift_pct=noise, within_noise=stable, all_ok=complete,
                  min_successes=min(row["ok"] for row in selected))
    if len(rows) > 2:
        # Rows after calibration have already been put back in A,B order within each pair.
        metrics = {k: [row["latency_ms"][k] for row in selected] for k in selected[0]["latency_ms"]}
        for key in ("server_cpu_s", "server_peak_rss_kib"):
            metrics[key] = [row["resources"][key] for row in rows]
        changes = {key: [delta(a, b) for a, b in zip(values[2::2], values[3::2])]
                   for key, values in metrics.items()}
        medians = {key: statistics.median(values) if None not in values else None
                   for key, values in changes.items()}
        median = medians["p99"]
        comparable = stable and complete and median is not None and result["min_successes"] >= 100
        result.update(pair_deltas_pct=changes, median_delta_pct=medians,
                      within_regression=comparable and median <= args.regression_pct,
                      consistent_p99_gain=(comparable and args.seconds >= 60 and args.baseline != args.candidate
                                           and median <= -args.gain_pct and max(changes["p99"]) < -abs(noise)))
    return result


@contextlib.contextmanager
def isolated_environment():
    # Discard inherited server settings, including database, data paths and credentials.
    inherited = {k: v for k, v in os.environ.items()
                 if k.startswith("FSUSBLOG_") or k.startswith("PG") and k != "PG_BIN"}

    def cancel(*_):
        raise KeyboardInterrupt

    previous = signal.signal(signal.SIGTERM, cancel)
    try:
        for key in inherited:
            del os.environ[key]
        yield
    finally:
        signal.signal(signal.SIGTERM, previous)
        os.environ.update(inherited)


def main(args: argparse.Namespace) -> int:
    if not __debug__:
        raise SystemExit("Fixture checks require Python assertions.")
    plan = schedule(args)
    curl = os.getenv("FSUSBLOG_H3_CURL", "curl")
    args.output.parent.mkdir(parents=True, exist_ok=True)
    with args.output.open("x", encoding="utf-8") as stream, isolated_environment(), contextlib.ExitStack() as assets:
        def record(event, **data):
            print(json.dumps(dict(event=event, **data), sort_keys=True, allow_nan=False), file=stream, flush=True)

        builds = {"A": native_build(args.baseline, args.jobs)}
        if args.candidate:
            builds["B"] = native_build(args.candidate, args.jobs)
            for key in ("flags", "target", "compiler"):
                if builds["A"][1][key] != builds["B"][1][key]:
                    raise ValueError(f"Build mismatch: {key}")
        web = {}
        if args.profile == "browser":
            from tests.bench.browser_workload import web_build
            for key, (_, info) in builds.items():
                try:
                    web[key], info["web"] = assets.enter_context(web_build(info["sha"]))
                except (OSError, subprocess.CalledProcessError) as exc:
                    action = exc.cmd[1] if isinstance(exc, subprocess.CalledProcessError) else "tool or bundle"
                    record("blocked", profile=args.profile, sha=info["sha"], step=action, machine=machine())
                    print(f"Browser setup blocked during {action}. Check the locked offline packages and tools.")
                    return 2
        settings = {k: v for k, v in vars(args).items() if k != "output"}
        sources = [*sorted((REPO_ROOT / "tests/bench").glob("*.py")), REPO_ROOT / "tests/e2e/base.py",
                   *sorted((REPO_ROOT / "tests/support").glob("*.py")), REPO_ROOT / "tools/test.py",
                   REPO_ROOT / "tools/build.py", REPO_ROOT / "tests/e2e/test_10_pqc_tls_pg.py",
                   REPO_ROOT / "tests/bench/navigate.mjs"]
        record("plan", machine=machine(), builds={key: info for key, (_, info) in builds.items()},
               settings=settings, schedule=plan,
               sources={str(p.relative_to(REPO_ROOT)): digest(p) for p in sources},
               scope="One-host loopback, scheduled operations, fresh PG18 per arm",
               short_levels=args.seconds < 60, full_soak=plan[-1]["phase"] == "soak" and plan[-1]["seconds"] >= 900,
               skipped=["allocations", "kernel packet counters",
                        *[name for name in ("mixed", "tls", "browser") if name != args.profile]])
        ok = True
        levels = {}
        reference_db = None
        for stage in plan:
            rows = []
            for position, variant in enumerate(stage["order"], 1):
                binaries, info = builds[variant]
                try:
                    for name, expected in info["sha256"].items():
                        if digest(binaries / name) != expected:
                            raise ValueError("Binary changed during comparison")
                    result = measure(binaries, args, stage["rate"], stage["seconds"], curl, web.get(variant))
                    if reference_db is None:
                        reference_db = result["database"]
                    elif result["database"] != reference_db:
                        raise ValueError("PostgreSQL configuration changed between runs")
                except Exception as exc:
                    record("blocked", **stage, variant=variant, position=position, error=type(exc).__name__)
                    raise
                record("run", **stage, position=position, variant=variant, sha=info["sha"], **result)
                rows.append(result)
                total = result["total"]
                ok &= total["ok"] == total["scheduled"]
                print(f"{stage['phase']} {variant} at {stage['rate']}/s: {total['ok']}/{total['scheduled']} OK, "
                      f"total p99 {total['latency_ms']['p99']} ms", flush=True)
            if stage["phase"] == "soak":
                continue
            rate = stage["rate"]
            levels.setdefault(rate, []).extend(rows[::-1] if stage["order"] == "BA" else rows)
            if not args.candidate or stage["pair"] == args.pairs:
                outcome = evaluate(levels[rate], args)
                record("comparison" if args.candidate else "calibration", rate=rate, **outcome)
                ok &= outcome["within_noise"] and outcome.get("within_regression", True)
        print(f"Results in {args.output}")
        return 0 if ok else 1
