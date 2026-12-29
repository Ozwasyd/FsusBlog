"""Fixed-arrival loopback HTTP benchmark for isolated FsusBlog development fixtures."""
from __future__ import annotations

import argparse
import dataclasses
import http.client
import ipaddress
import json
import math
import socket
import threading
from collections import defaultdict
import time
from concurrent.futures import ThreadPoolExecutor
from urllib.parse import urlsplit


@dataclasses.dataclass(frozen=True)
class Request:
    kind: str
    path: str
    status: int = 200
    method: str = "GET"
    body: bytes | None = None
    headers: dict[str, str] = dataclasses.field(default_factory=dict)


@dataclasses.dataclass(frozen=True)
class Result:
    kind: str
    outcome: str
    latency_ms: float | None
    queue_ms: float | None
    service_ms: float | None
    status: int | None
    size: int


def percentile(values: list[float], fraction: float) -> float | None:
    if not values:
        return None
    return round(values[min(len(values) - 1, math.ceil(fraction * len(values)) - 1)], 3)


def summarize(results: list[Result], scheduled_seconds: float, wall_seconds: float) -> dict:
    def stats(rows: list[Result]) -> dict:
        successful = [r for r in rows if r.outcome == "ok"]
        fields = {"scheduled": len(rows), "ok": len(successful)}
        for label in ("dropped", "timeout", "http_error", "io_error"):
            fields[label] = sum(r.outcome == label for r in rows)
        fields["unexpected_statuses"] = {
            str(status): sum(r.status == status and r.outcome == "http_error" for r in rows)
            for status in sorted({r.status for r in rows if r.outcome == "http_error"})
        }
        fields["response_bytes"] = sum(r.size for r in successful)
        for field in ("latency_ms", "queue_ms", "service_ms"):
            values = sorted(getattr(r, field) for r in successful)
            fields[field] = {f"p{p}": percentile(values, p / 100) for p in (50, 95, 99)}
        return fields

    groups = defaultdict(list)
    for result in results:
        groups[result.kind].append(result)
    return {
        "scheduled_seconds": scheduled_seconds,
        "wall_seconds": round(wall_seconds, 3),
        "offered_rps": round(len(results) / scheduled_seconds, 2),
        "completed_rps": round(sum(r.outcome == "ok" for r in results) / wall_seconds, 2),
        "total": stats(results),
        "by_kind": {kind: stats(rows) for kind, rows in sorted(groups.items())},
    }


def _wait_until(due: float) -> None:
    # A busy wait holds the Python GIL and delays request workers even
    # when the producer and service are assigned separate physical cores.
    # Keep the original absolute deadline, including any late arrival.
    while (delay := due - time.perf_counter()) > 0:
        time.sleep(delay)


def run(origin: str, workload: list[Request], *, rps: float, seconds: float,
        workers: int = 16, backlog: int = 32, timeout: float = 3.0) -> dict:
    target = urlsplit(origin)
    try:
        loopback = bool(target.hostname and ipaddress.ip_address(target.hostname).is_loopback)
    except ValueError:
        loopback = False
    if (target.scheme != "http" or not loopback or target.port is None
            or target.path not in ("", "/") or target.query or target.fragment
            or target.username is not None or target.password is not None):
        raise ValueError("Use an explicit HTTP loopback origin for isolated benchmarking.")
    if (not workload or any(not math.isfinite(v) or v <= 0 for v in (rps, seconds, timeout))
            or not 0 < workers <= 128 or not 0 <= backlog <= 4096
            or not 0 < rps * seconds <= 1_000_000):
        raise ValueError("Invalid workload or timing limits.")
    count = math.ceil(rps * seconds)
    if any(not r.path.startswith("/") or r.path.startswith("//") for r in workload):
        raise ValueError("Only relative request paths are supported.")

    capacity = threading.BoundedSemaphore(workers + backlog)
    local = threading.local()
    connections: list[http.client.HTTPConnection] = []
    started = time.perf_counter()

    def send(request: Request, due: float) -> Result:
        begin = time.perf_counter()
        outcome, size, status = "ok", 0, None
        try:
            conn = getattr(local, "conn", None)
            if conn is None:
                conn = local.conn = http.client.HTTPConnection(target.hostname, target.port, timeout=timeout)
                connections.append(conn)
            conn.request(request.method, request.path, body=request.body, headers=request.headers)
            response = conn.getresponse()
            status = response.status
            while chunk := response.read(64 * 1024):
                size += len(chunk)
            if status != request.status:
                outcome = "http_error"
        except (socket.timeout, TimeoutError):
            outcome = "timeout"
        except (OSError, http.client.HTTPException):
            outcome = "io_error"
        finally:
            if outcome in ("timeout", "io_error") and getattr(local, "conn", None):
                local.conn.close()
            end = time.perf_counter()
            capacity.release()
        return Result(request.kind, outcome, (end - due) * 1000, (begin - due) * 1000,
                      (end - begin) * 1000, status, size)

    submitted = []
    dropped = []
    try:
        with ThreadPoolExecutor(max_workers=workers) as executor:
            for i in range(count):
                request = workload[i % len(workload)]
                due = started + i / rps
                _wait_until(due)
                if not capacity.acquire(blocking=False):
                    dropped.append(Result(request.kind, "dropped", None, None, None, None, 0))
                    continue
                submitted.append(executor.submit(send, request, due))
            results = dropped + [f.result() for f in submitted]
    finally:
        for conn in connections:
            conn.close()
    return summarize(results, seconds, max(seconds, time.perf_counter() - started))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("origin", help="Isolated loopback origin, e.g. http://127.0.0.1:52020")
    parser.add_argument("--request", required=True, action="append", metavar="KIND=/relative/path")
    parser.add_argument("--rps", type=float, required=True)
    parser.add_argument("--seconds", type=float, default=5)
    parser.add_argument("--workers", type=int, default=16)
    parser.add_argument("--backlog", type=int, default=32)
    parser.add_argument("--timeout", type=float, default=3)
    args = parser.parse_args()
    requests = [Request(*v.split("=", 1)) for v in args.request]
    print(json.dumps(run(args.origin, requests, rps=args.rps, seconds=args.seconds,
                         workers=args.workers, backlog=args.backlog, timeout=args.timeout), indent=2))


if __name__ == "__main__":
    main()
