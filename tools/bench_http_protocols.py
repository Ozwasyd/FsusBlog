#!/usr/bin/env python3
"""Compare the two V3 cleartext listeners on the same read-only loopback URL."""
from __future__ import annotations

import argparse
import hashlib
import math
import statistics
import subprocess
import time
import urllib.parse


def loopback_origin(value: str) -> str:
    url = urllib.parse.urlsplit(value)
    if (url.scheme != "http" or url.hostname != "127.0.0.1" or url.port is None
            or url.username is not None or url.password is not None
            or url.path or url.query or url.fragment):
        raise argparse.ArgumentTypeError("expected http://127.0.0.1:PORT")
    return value


def percentile(samples: list[float], p: float) -> float:
    return sorted(samples)[math.ceil(p * len(samples)) - 1]


def curl_options(curl: str, version: str) -> list[str]:
    return [curl, "-q", "--silent", "--show-error", "--fail", "--noproxy", "*",
            "--globoff", "--proto", "=http", "--max-time", "5",
            "--http1.1" if version == "1.1" else "--http2-prior-knowledge"]


def fetch(curl: str, version: str, url: str) -> bytes:
    return subprocess.run(curl_options(curl, version) + ["--url", url],
                          capture_output=True, check=True, timeout=8).stdout


def batch(curl: str, version: str, url: str, count: int, concurrency: int, size: int) -> dict:
    command = curl_options(curl, version)
    command += ["--write-out", "%{http_version} %{http_code} %{num_connects} %{size_download} %{time_total}\\n"]
    if concurrency > 1:
        command += ["--parallel", "--parallel-max", str(concurrency)]
    command += ["--url", url, "--output", "/dev/null"] * count
    start = time.perf_counter()
    result = subprocess.run(command, capture_output=True, text=True, timeout=25, check=True)
    seconds = time.perf_counter() - start
    rows = [line.split() for line in result.stdout.splitlines()]
    if len(rows) != count or any(
        len(row) != 5 or row[0] != version or row[1] != "200"
        or not row[2].isdigit() or int(row[3]) != size
        for row in rows
    ):
        raise RuntimeError(f"unexpected curl samples for HTTP/{version}: {rows[:3]}")
    latencies = [1000 * float(row[4]) for row in rows]
    return {"rps": count / seconds, "p50": statistics.median(latencies),
            "p95": percentile(latencies, .95), "connections": sum(int(row[2]) for row in rows)}


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("h1", type=loopback_origin)
    parser.add_argument("h2", type=loopback_origin)
    parser.add_argument("route", help="a read-only path served by both listeners")
    parser.add_argument("--curl", default="curl")
    parser.add_argument("--count", type=int, default=96)
    parser.add_argument("--pairs", type=int, default=5)
    parser.add_argument("--parallel", type=int, default=8)
    args = parser.parse_args()
    if not 1 <= args.count <= 256 or not 1 <= args.pairs <= 9 or not 2 <= args.parallel <= 16:
        parser.error("count must be 1–256, pairs 1–9, parallel 2–16")
    if not args.route.startswith("/") or args.route.startswith("//") or any(c.isspace() for c in args.route):
        parser.error("route must start with one slash and contain no whitespace")
    if args.h1 == args.h2:
        parser.error("use the distinct HTTP/1.1 and HTTP/2 listener origins")

    origins = {"1.1": args.h1, "2": args.h2}
    urls = {v: origin + args.route for v, origin in origins.items()}
    raw = fetch(args.curl, "1.1", urls["1.1"])
    candidate = fetch(args.curl, "2", urls["2"])
    if not raw or raw != candidate:
        raise RuntimeError("response bodies are not byte-identical")
    print(f"{args.route}: {len(raw)} identical bytes, SHA-256 {hashlib.sha256(raw).hexdigest()[:16]}", flush=True)
    for concurrence in (1, args.parallel):
        samples: dict[str, list[dict]] = {"1.1": [], "2": []}
        for index in range(args.pairs):
            for version in (("1.1", "2") if index % 2 == 0 else ("2", "1.1")):
                # Refill V3's per-IP rate budget between measured batches.
                time.sleep(.45)
                row = batch(args.curl, version, urls[version], args.count, concurrence, len(raw))
                samples[version].append(row)
                print(f"q={concurrence} pair={index+1} HTTP/{version} "
                      f"{row['rps']:.0f} req/s p50={row['p50']:.3f} ms "
                      f"p95={row['p95']:.3f} ms connections={row['connections']}", flush=True)
        for version, rows in samples.items():
            rps = [row["rps"] for row in rows]
            c = [row["connections"] for row in rows]
            print(f"median q={concurrence} HTTP/{version}: "
                  f"{statistics.median(rps):.0f} req/s [{min(rps):.0f}–{max(rps):.0f}], "
                  f"p50/p95 {statistics.median(r['p50'] for r in rows):.3f}/"
                  f"{statistics.median(r['p95'] for r in rows):.3f} ms; connections {min(c)}–{max(c)}",
                  flush=True)


if __name__ == "__main__":
    main()
