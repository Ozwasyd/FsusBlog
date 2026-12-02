#!/usr/bin/env python3
"""Isolated full-stack HTTP protocol and fixed-arrival benchmark runner."""
from __future__ import annotations

import argparse
import json
import pathlib
import struct
import subprocess
import sys
import uuid

REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent.parent
if str(REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(REPO_ROOT))

from tests.bench.bench_http_arrivals import Request, run as run_arrivals
from tests.e2e.base import isolated_stack
from tests.support.aeds_client import aeds_text, decode_aeds, encode_aeds
from tests.support.binaries import ensure_binaries


def run_http_protocols(args: argparse.Namespace) -> int:
    with isolated_stack(prefix="fsusv3_bench_h2_") as s:
        art_id, _ = s.ensure_articles()
        cmd = [
            sys.executable,
            str(REPO_ROOT / "tests" / "bench" / "bench_http_protocols.py"),
            f"http://127.0.0.1:{s.http_port}",
            f"http://127.0.0.1:{s.h2_port}",
            f"/api/binary/article/{art_id}.aeds",
            "--count", str(args.count),
            "--pairs", str(args.pairs),
            "--parallel", str(args.parallel),
        ]
        res = subprocess.run(cmd, cwd=str(REPO_ROOT))
        return res.returncode


def run_mixed_arrivals(args: argparse.Namespace) -> int:
    with isolated_stack(prefix="fsusv3_bench_arr_") as s:
        _, _, auth = s.ensure_admin()
        art_id, _ = s.ensure_articles()

        reads = [
            Request("rss", "/feed/rss.xml"),
            Request("article", f"/api/binary/article/{art_id}.aeds"),
            Request("private-media", "/api/v2/media/list.aeds", headers=auth),
        ]
        export = Request("export", "/api/binary/author/content/export", headers=auth)
        workload: list[Request] = []
        for index in range(args.drafts):
            title = aeds_text(f"Mixed arrival draft {index}")
            body = aeds_text("# Fixture\n\n" + "Isolated mixed-load test.\n" * 24)
            draft = struct.pack("<iq", 0, 0) + uuid.uuid4().bytes + title + body
            st, _, _, raw = s.req("POST", "/api/v2/authoring/save.aeds", encode_aeds(32771, draft), auth)
            if st != 200:
                raise RuntimeError(f"Mixed arrival draft creation failed: HTTP {st}")
            new_id, revision = struct.unpack_from("<iq", decode_aeds(raw)[1])
            publish = struct.pack("<iq", new_id, revision) + uuid.uuid4().bytes + title + body
            workload.extend(reads * 9)
            workload.extend((
                Request(
                    "publish",
                    "/api/v2/authoring/publish.aeds",
                    method="POST",
                    body=encode_aeds(32771, publish),
                    headers=auth,
                ),
                export,
                reads[0],
            ))

        result = run_arrivals(
            s.origin,
            workload,
            rps=args.rps,
            seconds=len(workload) / args.rps,
            workers=args.workers,
            backlog=args.backlog,
        )
        print("Mixed fixed arrivals: " + json.dumps(result, sort_keys=True), flush=True)
        if result["total"]["scheduled"] != len(workload) or result["total"]["ok"] != len(workload):
            sys.stderr.write("Unexpected responses in fixed-arrival benchmark run\n")
            return 1
        return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--mode", choices=("http-protocols", "mixed-arrivals"), required=True)
    ap.add_argument("--no-build", action="store_true")
    ap.add_argument("--count", type=int, default=96)
    ap.add_argument("--pairs", type=int, default=3)
    ap.add_argument("--parallel", type=int, default=8)
    ap.add_argument("--drafts", type=int, default=5)
    ap.add_argument("--rps", type=float, default=50.0)
    ap.add_argument("--workers", type=int, default=16)
    ap.add_argument("--backlog", type=int, default=32)
    args = ap.parse_args()

    ensure_binaries(
        ["fsusblog-server", "fsusblog-cli", "fsusblog-plugin-worker"],
        targets=["prod"],
        no_build=args.no_build,
        source_roots=[REPO_ROOT / "src"],
    )
    if args.mode == "http-protocols":
        return run_http_protocols(args)
    return run_mixed_arrivals(args)


if __name__ == "__main__":
    raise SystemExit(main())
