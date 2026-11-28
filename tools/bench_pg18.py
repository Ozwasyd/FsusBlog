#!/usr/bin/env python3
"""Isolated 100% Vanilla PostgreSQL 18 EXPLAIN (ANALYZE, BUFFERS) & Wire-Engine Benchmark Runner."""
from __future__ import annotations

import argparse
import os
import pathlib
import shutil
import socket
import subprocess
import sys
import tempfile
import urllib.parse

REPO = pathlib.Path(__file__).resolve().parent.parent
BIN_DIR = REPO / "build" / "bin"


def find_pg_bin() -> pathlib.Path:
    env_bin = os.environ.get("PG_BIN")
    if env_bin and (pathlib.Path(env_bin) / "postgres").exists():
        return pathlib.Path(env_bin)
    for cand in [
        "/opt/homebrew/opt/postgresql@18/bin",
        "/usr/local/opt/postgresql@18/bin",
        "/usr/lib/postgresql/18/bin",
    ]:
        if (pathlib.Path(cand) / "postgres").exists():
            return pathlib.Path(cand)
    pg = shutil.which("postgres")
    if pg:
        return pathlib.Path(pg).parent
    raise RuntimeError("PostgreSQL 18 binaries not found; set PG_BIN.")


def free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def run_checked(cmd: list[str], env: dict[str, str] | None = None, desc: str = ""):
    res = subprocess.run(cmd, env=env)
    if res.returncode != 0:
        raise RuntimeError(f"Command failed ({desc or cmd[0]}): rc={res.returncode}")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--tcp", action="store_true", help="Benchmark over loopback TCP instead of Unix domain socket")
    args = ap.parse_args()

    pg_bin = find_pg_bin()
    cli_bin = BIN_DIR / "fsusblog-cli"
    bench_bin = BIN_DIR / "fsusblog-pgbench"
    if not cli_bin.exists() or not bench_bin.exists():
        print("Building fsusblog-cli and fsusblog-pgbench...")
        run_checked([sys.executable, str(REPO / "tools" / "build.py"), "--pg-bench"], desc="build --pg-bench")

    pg_port = free_port()
    tmp_root = pathlib.Path(tempfile.mkdtemp(prefix="fsuspgb_", dir="/tmp"))
    pg_data = tmp_root / "pgdata"
    pg_log = tmp_root / "postgres.log"
    pg_user = "postgres"
    pg_env = os.environ.copy()
    pg_env["LC_ALL"] = "C"

    pg_started = False
    try:
        initdb_cmd = [
            str(pg_bin / "initdb"),
            "-D", str(pg_data),
            "-U", pg_user,
            "-A", "trust",
            "--encoding=UTF8",
            "--locale=C",
            "--no-instructions",
        ]
        subprocess.run(initdb_cmd, env=pg_env, check=True, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)

        # Tune vanilla PG 18 shared_buffers/max_connections via standard postgresql.conf (ZERO extensions!)
        with (pg_data / "postgresql.conf").open("a", encoding="utf-8") as f:
            f.write(
                "\n# Vanilla PG 18 isolated benchmark settings (zero extensions, synchronous_commit=on)\n"
                f"listen_addresses = '127.0.0.1'\n"
                f"port = {pg_port}\n"
                f"unix_socket_directories = '{tmp_root}'\n"
                "max_connections = 64\n"
                "shared_buffers = 128MB\n"
                "effective_cache_size = 1GB\n"
                "synchronous_commit = on\n"
                "logging_collector = off\n"
            )

        res = subprocess.run(
            [str(pg_bin / "pg_ctl"), "-D", str(pg_data), "-l", str(pg_log), "-w", "start"],
            env=pg_env,
            capture_output=True,
            text=True,
        )
        if res.returncode != 0:
            log_txt = pg_log.read_text(encoding="utf-8", errors="replace") if pg_log.exists() else ""
            raise RuntimeError(f"pg_ctl start failed: {res.stderr}\n{log_txt}")
        pg_started = True

        subprocess.run(
            [str(pg_bin / "createdb"), "-h", str(tmp_root), "-p", str(pg_port), "-U", pg_user, "fsusbench"],
            env=pg_env,
            check=True,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.PIPE,
        )

        if args.tcp:
            conn_str = f"postgresql://{pg_user}@127.0.0.1:{pg_port}/fsusbench"
            print(f"Transport: Loopback TCP 127.0.0.1:{pg_port}")
        else:
            enc_sock = urllib.parse.quote(str(tmp_root), safe="")
            conn_str = f"postgresql://{pg_user}@/fsusbench?host={enc_sock}&port={pg_port}"
            print(f"Transport: Unix Domain Socket {tmp_root}/.s.PGSQL.{pg_port}")

        # Apply full vanilla FsusBlogV3 schema via fsusblog-cli plan + apply
        cli_env = pg_env.copy()
        cli_env["FSUSBLOG_DB"] = conn_str
        plan_path = tmp_root / "plan.json"
        subprocess.run([str(cli_bin), "plan", str(plan_path)], env=cli_env, check=True, stdout=subprocess.DEVNULL)
        subprocess.run([str(cli_bin), "apply", str(plan_path)], env=cli_env, check=True, stdout=subprocess.DEVNULL)

        # Run native C++23 PG 18 EXPLAIN + benchmark proof binary
        run_checked([str(bench_bin), conn_str], env=pg_env, desc="fsusblog-pgbench")
        return 0
    finally:
        if pg_started:
            subprocess.run(
                [str(pg_bin / "pg_ctl"), "-D", str(pg_data), "-m", "immediate", "stop"],
                env=pg_env,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
            )
        shutil.rmtree(tmp_root, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
