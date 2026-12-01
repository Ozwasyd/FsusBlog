#!/usr/bin/env python3
"""Compare V3 native HTTP/1.1, HTTP/2 (h2c), and optional HTTP/3 (QUIC/TLS 1.3) on the same loopback URL."""
from __future__ import annotations

import argparse
import hashlib
import math
import statistics
import subprocess
import time
import urllib.parse


def loopback_origin(value: str, allowed_schemes: tuple[str, ...] = ("http",)) -> str:
    url = urllib.parse.urlsplit(value)
    if (url.scheme not in allowed_schemes or url.hostname != "127.0.0.1" or url.port is None
            or url.username is not None or url.password is not None
            or url.path or url.query or url.fragment):
        schemes = "/".join(allowed_schemes)
        raise argparse.ArgumentTypeError(f"expected {schemes}://127.0.0.1:PORT")
    return value


def loopback_https_origin(value: str) -> str:
    return loopback_origin(value, ("https",))


def percentile(samples: list[float], p: float) -> float:
    return sorted(samples)[math.ceil(p * len(samples)) - 1]


def curl_options(curl: str, version: str, cacert: str | None = None) -> list[str]:
    base = [curl, "-q", "--silent", "--show-error", "--fail", "--noproxy", "*",
            "--globoff", "--max-time", "10"]
    if version == "1.1":
        return base + ["--proto", "=http", "--http1.1"]
    if version == "2":
        return base + ["--proto", "=http", "--http2-prior-knowledge"]
    opts = base + ["--proto", "=https", "--http3-only"]
    if cacert:
        opts += ["--cacert", cacert]
    return opts


def fetch(curl: str, version: str, url: str, cacert: str | None = None) -> bytes:
    return subprocess.run(curl_options(curl, version, cacert) + ["--url", url],
                          capture_output=True, check=True, timeout=10).stdout


def batch(curl: str, version: str, url: str, count: int, concurrency: int, size: int,
          cacert: str | None = None) -> dict:
    command = curl_options(curl, version, cacert)
    command += ["--write-out", "%{http_version} %{http_code} %{num_connects} %{size_download} %{time_total}\\n"]
    if concurrency > 1:
        command += ["--parallel", "--parallel-max", str(concurrency)]
    command += ["--url", url, "--output", "/dev/null"] * count
    start = time.perf_counter()
    result = subprocess.run(command, capture_output=True, text=True, timeout=30, check=True)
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
    parser.add_argument("route", help="a read-only path served by all listeners")
    parser.add_argument("--h3", type=loopback_https_origin, default=None,
                        help="optional https://127.0.0.1:PORT native HTTP/3 endpoint")
    parser.add_argument("--cacert", default=None, help="PEM CA cert for --h3 verification")
    parser.add_argument("--curl", default="curl")
    parser.add_argument("--count", type=int, default=96)
    parser.add_argument("--pairs", type=int, default=5)
    parser.add_argument("--parallel", type=int, default=8)
    args = parser.parse_args()
    if not 1 <= args.count <= 256 or not 1 <= args.pairs <= 9 or not 2 <= args.parallel <= 16:
        parser.error("count must be 1–256, pairs 1–9, parallel 2–16")
    if not args.route.startswith("/") or args.route.startswith("//") or any(c.isspace() for c in args.route):
        parser.error("route must start with one slash and contain no whitespace")

    versions = ["1.1", "2"]
    origins = {"1.1": args.h1, "2": args.h2}
    if args.h3:
        versions.append("3")
        origins["3"] = args.h3
    urls = {v: origin + args.route for v, origin in origins.items()}

    raw = fetch(args.curl, "1.1", urls["1.1"])
    for v in versions[1:]:
        candidate = fetch(args.curl, v, urls[v], args.cacert)
        if not raw or raw != candidate:
            raise RuntimeError(f"HTTP/{v} response body is not byte-identical to HTTP/1.1")
    print(f"{args.route}: {len(raw)} identical bytes across HTTP/{'+'.join(versions)}, "
          f"SHA-256 {hashlib.sha256(raw).hexdigest()[:16]}", flush=True)

    for concurrence in (1, args.parallel):
        samples: dict[str, list[dict]] = {v: [] for v in versions}
        for index in range(args.pairs):
            order = versions[index % len(versions):] + versions[:index % len(versions)]
            for version in order:
                # Refill V3's per-IP rate budget between measured batches.
                time.sleep(.45)
                row = batch(args.curl, version, urls[version], args.count, concurrence, len(raw), args.cacert)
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
