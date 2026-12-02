#!/usr/bin/env python3
"""Unified test and benchmark runner for FsusBlogV3 (stdlib only)."""
from __future__ import annotations

import argparse
import os
import pathlib
import subprocess
import sys

REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent
if str(REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(REPO_ROOT))

from tests.support.binaries import bin_path, build_targets, ensure_binaries
from tests.support.pg_cluster import TempPgCluster


def _run(cmd: list[str], *, cwd: pathlib.Path = REPO_ROOT, env: dict[str, str] | None = None, label: str = "") -> int:
    if label:
        print(f"\n==> {label}", flush=True)
    res = subprocess.run(cmd, cwd=str(cwd), env=env)
    if res.returncode != 0:
        sys.stderr.write(f"FAILED ({res.returncode}): {' '.join(cmd)}\n")
    return res.returncode


def _has_dir_files(rel: str, pattern: str) -> bool:
    p = REPO_ROOT / rel
    return p.exists() and any(p.glob(pattern))


def _effective_no_lto(args: argparse.Namespace, *, default_fast_link: bool) -> bool:
    if getattr(args, "lto", False) or getattr(args, "clean", False):
        return False
    if getattr(args, "no_lto", False):
        return True
    return default_fast_link


def cmd_static(args: argparse.Namespace) -> int:
    steps: list[tuple[str, list[str]]] = [
        ("Documentation & code parity", [sys.executable, str(REPO_ROOT / "tools" / "check-docs.py")]),
        ("Wire schema & C++ generation parity", [sys.executable, str(REPO_ROOT / "tools" / "generate_wire.py"), "--check"]),
        ("Embedded resources parity", [sys.executable, str(REPO_ROOT / "tools" / "embed_resources.py"), "--check"]),
        (
            "Test support unit tests",
            [sys.executable, "-m", "unittest", "discover", "-s", "tests/support", "-p", "test_*.py", "-v"],
        ),
    ]
    if getattr(args, "with_web", False):
        steps.append(("Web TypeScript typecheck", ["pnpm", "--dir", "web/src/Web", "typecheck"]))

    for label, cmd in steps:
        rc = _run(cmd, label=label)
        if rc != 0:
            return rc
    return 0


def cmd_native(args: argparse.Namespace, *, tier_override: str | None = None, default_fast_link: bool = True) -> int:
    tier = tier_override or getattr(args, "tier", "fast")
    no_lto = _effective_no_lto(args, default_fast_link=default_fast_link)
    junit_dir = pathlib.Path(args.junit) if getattr(args, "junit", None) else None

    targets: list[str] = []
    if _has_dir_files("tests/native/unit", "*.cpp") or _has_dir_files("tests/native/integration", "*.cpp"):
        targets.append("native-tests")
    has_legacy = (REPO_ROOT / "tests" / "selftest.cpp").exists()
    if has_legacy and getattr(args, "include_legacy", True) and not getattr(args, "filter", None):
        targets.append("legacy-selftest")

    if not getattr(args, "no_build", False) and targets:
        build_targets(targets, clean=getattr(args, "clean", False), no_lto=no_lto, jobs=getattr(args, "jobs", None))

    if "native-tests" in targets:
        native_bin = bin_path("fsusblog-test-native")
        cmd = [str(native_bin), "--tier", tier]
        for pat in getattr(args, "filter", []) or []:
            cmd.extend(["--filter", pat])
        if getattr(args, "fail_fast", False):
            cmd.append("--fail-fast")
        if getattr(args, "strict_skip", False):
            cmd.append("--strict-skip")
        if getattr(args, "require_h3_interop", False):
            cmd.append("--require-h3-interop")
        if junit_dir is not None:
            cmd.extend(["--junit", str(junit_dir / "native-tests.xml")])
        rc = _run(cmd, label=f"Native C++23 tests (tier={tier})")
        if rc != 0:
            return rc

    if "legacy-selftest" in targets:
        rc = _run([str(bin_path("fsusblog-selftest"))], label="Legacy C++23 selftest suite")
        if rc != 0:
            return rc

    return 0


def cmd_pg_int(args: argparse.Namespace, *, tier_override: str | None = None, default_fast_link: bool = True) -> int:
    tier = tier_override or getattr(args, "tier", "fast")
    no_lto = _effective_no_lto(args, default_fast_link=default_fast_link)
    junit_dir = pathlib.Path(args.junit) if getattr(args, "junit", None) else None

    if not _has_dir_files("tests/native/pg", "*.cpp"):
        print("\n==> PG 18 native integration suite: no tests registered yet under tests/native/pg/ (pending Phase 2).")
        return 0

    ensure_binaries(
        ["fsusblog-cli", "fsusblog-test-pg"],
        targets=["prod", "pg-tests"],
        no_build=getattr(args, "no_build", False),
        clean=getattr(args, "clean", False),
        no_lto=no_lto,
        jobs=getattr(args, "jobs", None),
        source_roots=[REPO_ROOT / "src", REPO_ROOT / "tests" / "native"],
    )

    with TempPgCluster(prefix="fsus_pgint_", db_name="fsus_pgint", auth_mode="trust") as pg:
        pg.apply_schema()
        dsn = pg.conn_uri(tcp=getattr(args, "tcp", False))
        cmd = [str(bin_path("fsusblog-test-pg")), "--tier", tier, "--pg-conn", dsn]
        for pat in getattr(args, "filter", []) or []:
            cmd.extend(["--filter", pat])
        if getattr(args, "fail_fast", False):
            cmd.append("--fail-fast")
        if getattr(args, "strict_skip", False):
            cmd.append("--strict-skip")
        if junit_dir is not None:
            cmd.extend(["--junit", str(junit_dir / "pg-integration.xml")])
        return _run(cmd, label=f"PG 18 native integration tests (tier={tier})")


def cmd_e2e(args: argparse.Namespace, *, tier_override: str | None = None, default_fast_link: bool = True) -> int:
    tier = tier_override or getattr(args, "tier", "fast")
    no_lto = _effective_no_lto(args, default_fast_link=default_fast_link)

    ensure_binaries(
        ["fsusblog-server", "fsusblog-cli", "fsusblog-plugin-worker"],
        targets=["prod"],
        no_build=getattr(args, "no_build", False),
        clean=getattr(args, "clean", False),
        no_lto=no_lto,
        jobs=getattr(args, "jobs", None),
        source_roots=[REPO_ROOT / "src"],
    )

    if _has_dir_files("tests/e2e", "test_*.py"):
        env = os.environ.copy()
        env["FSUSBLOG_TEST_TIER"] = tier
        cmd = [sys.executable, "-m", "unittest", "discover", "-s", "tests/e2e", "-p", "test_*.py", "-v"]
        if getattr(args, "fail_fast", False):
            cmd.append("-f")
        patterns = getattr(args, "filter", []) or []
        if patterns:
            cmd = [sys.executable, "-m", "unittest", "-v"]
            if getattr(args, "fail_fast", False):
                cmd.append("-f")
            for pat in patterns:
                cmd.extend(["-k", pat])
            cmd.extend(sorted(str(p.relative_to(REPO_ROOT)) for p in (REPO_ROOT / "tests" / "e2e").glob("test_*.py")))
        return _run(cmd, env=env, label=f"PG 18 E2E suite (tier={tier})")

    legacy_e2e = REPO_ROOT / "tools" / "verify_pg18_e2e.py"
    if legacy_e2e.exists():
        return _run([sys.executable, str(legacy_e2e)], label="Legacy PG 18 E2E suite (tools/verify_pg18_e2e.py)")

    sys.stderr.write("No E2E test suite found under tests/e2e/ or tools/verify_pg18_e2e.py\n")
    return 1


def cmd_bench(args: argparse.Namespace) -> int:
    suites = [s.strip() for s in args.suite.split(",") if s.strip()]
    no_lto = _effective_no_lto(args, default_fast_link=False)

    for suite in suites:
        if suite == "micro":
            if (REPO_ROOT / "tests" / "bench" / "native_microbench.cpp").exists():
                ensure_binaries(
                    ["fsusblog-bench-native"],
                    targets=["bench"],
                    no_build=args.no_build,
                    clean=args.clean,
                    no_lto=no_lto,
                    jobs=args.jobs,
                    source_roots=[REPO_ROOT / "src", REPO_ROOT / "tests" / "bench"],
                )
                rc = _run([str(bin_path("fsusblog-bench-native"))], label="Native C++23 microbenchmarks")
                if rc != 0:
                    return rc
            else:
                print("\n==> micro benchmark is currently embedded in legacy tests/selftest.cpp (splits in Phase 2).")
        elif suite == "pg-explain":
            new_runner = REPO_ROOT / "tests" / "bench" / "run_pg_bench.py"
            if new_runner.exists():
                cmd = [sys.executable, str(new_runner)]
                if args.tcp:
                    cmd.append("--tcp")
                if args.no_build:
                    cmd.append("--no-build")
                rc = _run(cmd, label="PostgreSQL 18 EXPLAIN & wire benchmark")
                if rc != 0:
                    return rc
            else:
                ensure_binaries(
                    ["fsusblog-cli", "fsusblog-pgbench"],
                    targets=["prod", "legacy-pgbench"],
                    no_build=args.no_build,
                    clean=args.clean,
                    no_lto=no_lto,
                    jobs=args.jobs,
                    source_roots=[REPO_ROOT / "src", REPO_ROOT / "tests" / "pg_bench.cpp"],
                )
                cmd = [sys.executable, str(REPO_ROOT / "tools" / "bench_pg18.py")]
                if args.tcp:
                    cmd.append("--tcp")
                rc = _run(cmd, label="Legacy PostgreSQL 18 EXPLAIN & wire benchmark")
                if rc != 0:
                    return rc
        else:
            sys.stderr.write(f"Unknown benchmark suite: {suite!r} (supported: micro, pg-explain)\n")
            return 2
    return 0


def cmd_web(args: argparse.Namespace) -> int:
    for label, cmd in (
        ("Web TypeScript typecheck", ["pnpm", "--dir", "web/src/Web", "typecheck"]),
        ("Web production Vite build", ["pnpm", "--dir", "web/src/Web", "build"]),
    ):
        rc = _run(cmd, label=label)
        if rc != 0:
            return rc
    pw_cfg = REPO_ROOT / "tests" / "web" / "playwright.config.ts"
    if pw_cfg.exists() and not getattr(args, "skip_playwright", False):
        return _run(["pnpm", "--dir", "web/src/Web", "run", "test:e2e"], label="Web Playwright smoke suite")
    return 0


def cmd_list(args: argparse.Namespace) -> int:
    print("Static checks: check-docs, generate_wire --check, embed_resources --check, tests/support")
    native_bin = bin_path("fsusblog-test-native")
    if not native_bin.exists() and not args.no_build:
        build_targets(["native-tests"], no_lto=True, jobs=args.jobs)
    if native_bin.exists():
        print("\nNative C++23 tests:")
        rc = _run([str(native_bin), "--list", "--tier", args.tier])
        if rc != 0:
            return rc
    pg_bin = bin_path("fsusblog-test-pg")
    if _has_dir_files("tests/native/pg", "*.cpp"):
        if not pg_bin.exists() and not args.no_build:
            build_targets(["pg-tests"], no_lto=True, jobs=args.jobs)
        if pg_bin.exists():
            print("\nPG 18 native integration tests:")
            rc = _run([str(pg_bin), "--list", "--tier", args.tier])
            if rc != 0:
                return rc
    if _has_dir_files("tests/e2e", "test_*.py"):
        print("\nPG 18 E2E modules:")
        for p in sorted((REPO_ROOT / "tests" / "e2e").glob("test_*.py")):
            print(f"  {p.relative_to(REPO_ROOT)}")
    elif (REPO_ROOT / "tools" / "verify_pg18_e2e.py").exists():
        print("\nPG 18 E2E: legacy tools/verify_pg18_e2e.py")
    return 0


def cmd_aggregate(args: argparse.Namespace, *, mode: str) -> int:
    # mode: "fast", "full", or "ci"
    tier = "full" if mode == "full" else "fast"
    default_fast_link = mode == "fast"
    no_lto = _effective_no_lto(args, default_fast_link=default_fast_link)

    rc = cmd_static(args)
    if rc != 0:
        return rc

    # Build once upfront so subsequent phases reuse fresh binaries without redundant links.
    if not args.no_build:
        targets = ["prod", "native-tests"]
        if _has_dir_files("tests/native/pg", "*.cpp"):
            targets.append("pg-tests")
        if (REPO_ROOT / "tests" / "selftest.cpp").exists():
            targets.append("legacy-selftest")
        if mode in ("full", "ci"):
            if (REPO_ROOT / "tests" / "bench" / "pg_explain_bench.cpp").exists():
                targets.append("bench")
            elif (REPO_ROOT / "tests" / "pg_bench.cpp").exists():
                targets.append("legacy-pgbench")
        build_targets(targets, clean=args.clean, no_lto=no_lto, jobs=args.jobs)

    # Reuse built binaries across all subsequent steps
    run_args = argparse.Namespace(**vars(args))
    run_args.no_build = True
    run_args.clean = False

    rc = cmd_native(run_args, tier_override=tier, default_fast_link=default_fast_link)
    if rc != 0:
        return rc
    rc = cmd_pg_int(run_args, tier_override=tier, default_fast_link=default_fast_link)
    if rc != 0:
        return rc
    if mode in ("full", "ci"):
        bench_args = argparse.Namespace(
            suite="pg-explain",
            tcp=getattr(args, "tcp", False),
            no_build=True,
            clean=False,
            no_lto=no_lto,
            lto=not no_lto,
            jobs=args.jobs,
        )
        rc = cmd_bench(bench_args)
        if rc != 0:
            return rc
    rc = cmd_e2e(run_args, tier_override=tier, default_fast_link=default_fast_link)
    if rc != 0:
        return rc
    return 0


def add_common_build_flags(p: argparse.ArgumentParser) -> None:
    p.add_argument("--clean", action="store_true", help="Clean build/ before compiling (implies ThinLTO)")
    p.add_argument("--no-build", action="store_true", help="Do not invoke tools/build.py; fail if binaries are missing")
    p.add_argument("--no-lto", action="store_true", help="Disable ThinLTO for faster incremental builds")
    p.add_argument("--lto", action="store_true", help="Force ThinLTO even in local fast mode")
    p.add_argument("-j", "--jobs", type=int, default=None, help="Parallel build jobs")


def add_common_filter_flags(p: argparse.ArgumentParser) -> None:
    p.add_argument("--tier", choices=("fast", "full", "soak", "all"), default="fast", help="Test tier to execute")
    p.add_argument("--filter", action="append", default=[], help="Glob filter (repeatable), e.g. --filter 'http2.*'")
    p.add_argument("--fail-fast", action="store_true", help="Stop on first failing test")
    p.add_argument("--strict-skip", action="store_true", help="Treat skipped tests as failures")
    p.add_argument("--require-h3-interop", action="store_true", help="Fail if external HTTP/3 curl interop is unavailable")
    p.add_argument("--junit", type=str, default=None, help="Directory for JUnit XML test reports")


def build_parser() -> argparse.ArgumentParser:
    ap = argparse.ArgumentParser(description=__doc__)
    sub = ap.add_subparsers(dest="command", required=True)

    p_list = sub.add_parser("list", help="List available test suites and cases")
    p_list.add_argument("--tier", choices=("fast", "full", "soak", "all"), default="all")
    p_list.add_argument("--no-build", action="store_true")
    p_list.add_argument("-j", "--jobs", type=int, default=None)

    p_static = sub.add_parser("static", help="Run docs, wire/resource generation parity, and support unit checks")
    p_static.add_argument("--with-web", action="store_true", help="Also run pnpm --dir web/src/Web typecheck")

    p_native = sub.add_parser("native", help="Build and run native C++23 unit & loopback integration tests")
    add_common_build_flags(p_native)
    add_common_filter_flags(p_native)

    p_pg = sub.add_parser("pg-int", help="Run C++ PostgreSQL 18 integration tests against an isolated cluster")
    add_common_build_flags(p_pg)
    add_common_filter_flags(p_pg)
    p_pg.add_argument("--tcp", action="store_true", help="Use loopback TCP instead of Unix domain socket")

    p_e2e = sub.add_parser("e2e", help="Run full-stack PostgreSQL 18 E2E suite")
    add_common_build_flags(p_e2e)
    add_common_filter_flags(p_e2e)

    p_bench = sub.add_parser("bench", help="Run standalone performance benchmarks")
    add_common_build_flags(p_bench)
    p_bench.add_argument("--suite", default="micro,pg-explain", help="Comma-separated suites: micro,pg-explain")
    p_bench.add_argument("--tcp", action="store_true", help="Use loopback TCP for PG benchmarks")

    p_web = sub.add_parser("web", help="Run frontend typecheck, Vite build, and Playwright smoke tests")
    p_web.add_argument("--skip-playwright", action="store_true", help="Only run typecheck and Vite build")

    for mode, help_txt in (
        ("fast", "Run fast local gate (static + native + pg-int + e2e)"),
        ("full", "Run full regression gate including concurrency & fault-injection suites"),
        ("ci", "Run CI gate with ThinLTO (static + native + pg-int + pg-explain + e2e)"),
    ):
        p_agg = sub.add_parser(mode, help=help_txt)
        add_common_build_flags(p_agg)
        add_common_filter_flags(p_agg)
        p_agg.add_argument("--tcp", action="store_true")
        p_agg.add_argument("--with-web", action="store_true")

    return ap


def main() -> int:
    ap = build_parser()
    args = ap.parse_args()
    if args.command == "list":
        return cmd_list(args)
    if args.command == "static":
        return cmd_static(args)
    if args.command == "native":
        return cmd_native(args)
    if args.command == "pg-int":
        return cmd_pg_int(args)
    if args.command == "e2e":
        return cmd_e2e(args)
    if args.command == "bench":
        return cmd_bench(args)
    if args.command == "web":
        return cmd_web(args)
    if args.command in ("fast", "full", "ci"):
        return cmd_aggregate(args, mode=args.command)
    return 2


if __name__ == "__main__":
    raise SystemExit(main())
