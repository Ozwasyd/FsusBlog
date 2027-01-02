"""Local-only process and PostgreSQL measurements for the arrival driver."""
from __future__ import annotations

import contextlib
import json
import os
import pathlib
import platform
import subprocess
import threading

from tests.e2e.base import E2EStack


def machine() -> dict:
    cpu = platform.processor()
    if platform.system() == "Darwin":
        cpu = subprocess.check_output(["sysctl", "-n", "machdep.cpu.brand_string"], text=True).strip()
    elif pathlib.Path("/proc/cpuinfo").exists():
        lines = pathlib.Path("/proc/cpuinfo").read_text().splitlines()
        cpu = next((line.split(":", 1)[1].strip() for line in lines if line.startswith("model name")), cpu)
    limits = {}
    for key in ("cpu.max", "memory.max"):
        path = pathlib.Path("/sys/fs/cgroup") / key
        if path.exists():
            limits[key] = path.read_text().strip()
    return dict(cpu=cpu, architecture=platform.machine(), logical_cpus=os.cpu_count(),
                os=platform.platform(), python=platform.python_version(), cgroup_v2=limits)


def database(stack: E2EStack) -> dict:
    return json.loads(stack.sql("""
        SELECT json_object('version' VALUE current_setting('server_version'),
            'fsync' VALUE current_setting('fsync'), 'full_page_writes' VALUE current_setting('full_page_writes'),
            'synchronous_commit' VALUE current_setting('synchronous_commit'),
            'shared_buffers' VALUE current_setting('shared_buffers'),
            'max_connections' VALUE current_setting('max_connections'))
    """))


def counters(stack: E2EStack) -> dict:
    return json.loads(stack.sql("""
        SELECT row_to_json(d) FROM (
            SELECT xact_commit, xact_rollback, blks_read, blks_hit, temp_bytes, deadlocks
            FROM pg_stat_database WHERE datname = current_database()
        ) AS d
    """))


def sample(pid: int) -> tuple[float, int]:
    if platform.system() == "Linux":
        # Skip pid and comm (which may contain spaces) before indexing fields 14, 15 and 24.
        stat = pathlib.Path(f"/proc/{pid}/stat").read_text().rsplit(")", 1)[1].split()
        cpu = (int(stat[11]) + int(stat[12])) / os.sysconf("SC_CLK_TCK")
        return cpu, int(stat[21]) * os.sysconf("SC_PAGE_SIZE") // 1024
    raw = subprocess.check_output(["ps", "-p", str(pid), "-o", "time=,rss="], text=True, timeout=2)
    clock, rss = raw.split()
    cpu = 0.0
    for unit in clock.split(":"):
        cpu = 60 * cpu + float(unit)
    return cpu, int(rss)


@contextlib.contextmanager
def resources(stack: E2EStack):
    """Bracket dispatch through drain with process counters, excluding fixture setup."""
    proc = stack.server.proc
    assert proc is not None
    baseline = counters(stack)
    result = dict(server_cpu_s=None, server_peak_rss_kib=None, samples=0)
    stopped = threading.Event()

    def read():
        try:
            cpu, rss = sample(proc.pid)
            result["server_peak_rss_kib"] = max(result["server_peak_rss_kib"] or 0, rss)
            result["samples"] += 1
            return cpu
        except (OSError, ValueError, IndexError, subprocess.SubprocessError):
            result["sampling"] = "incomplete: process counters unavailable"
            return None

    def monitor():
        while not stopped.wait(0.25):
            read()

    thread = threading.Thread(target=monitor)
    start = read()
    thread.start()
    try:
        yield result
    finally:
        stopped.set()
        thread.join()
    end = read()
    if proc.poll() is not None:
        raise RuntimeError("Server exited during measurement")
    if start is not None and end is not None:
        result["server_cpu_s"] = round(end - start, 4)
    result["pg_stat_database_delta"] = {k: v - baseline[k] for k, v in counters(stack).items()}
