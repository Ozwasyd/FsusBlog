"""Isolated disposable vanilla PostgreSQL 18 cluster fixture (stdlib only)."""
from __future__ import annotations

import json
import os
import pathlib
import re
import shutil
import socket
import subprocess
import tempfile
import urllib.parse

from .binaries import bin_path

DEFAULT_PG_CANDIDATES = (
    "/opt/homebrew/opt/postgresql@18/bin",
    "/usr/local/opt/postgresql@18/bin",
    "/usr/lib/postgresql/18/bin",
)

_IDENT_RE = re.compile(r"^[a-z][a-z0-9_]{0,62}$")


def find_pg_bin() -> pathlib.Path:
    env_bin = os.environ.get("PG_BIN")
    if env_bin:
        cand = pathlib.Path(env_bin)
        if (cand / "postgres").exists():
            return cand
        raise RuntimeError(f"PG_BIN={env_bin} does not contain a postgres binary")
    for raw in DEFAULT_PG_CANDIDATES:
        cand = pathlib.Path(raw)
        if (cand / "postgres").exists():
            return cand
    found = shutil.which("postgres")
    if found:
        return pathlib.Path(found).parent
    raise RuntimeError("PostgreSQL 18 binaries not found; install postgresql@18 or set PG_BIN.")


def free_tcp_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return int(s.getsockname()[1])


def _validate_ident(name: str, kind: str) -> str:
    if not _IDENT_RE.match(name):
        raise ValueError(f"Invalid SQL {kind} identifier: {name!r}")
    return name


class TempPgCluster:
    """Spawns a disposable local PostgreSQL 18 cluster with guaranteed teardown."""

    def __init__(
        self,
        *,
        prefix: str = "fsusv3_pg_",
        db_name: str = "fsusblog_v3",
        auth_mode: str = "scram",  # "scram" (TCP SCRAM-SHA-256 + app_role) or "trust" (UDS/TCP superuser)
        app_role: str = "fsus_app",
        app_password: str = "Scram#V3!Secret99",
        shared_buffers: str = "128MB",
        max_connections: int = 64,
        enable_ssl: bool = False,
        pg_bin: pathlib.Path | None = None,
        listen_tcp: bool = True,
    ) -> None:
        if auth_mode not in ("scram", "trust"):
            raise ValueError(f"Unsupported auth_mode: {auth_mode}")
        self.prefix = prefix
        self.db_name = _validate_ident(db_name, "database")
        self.auth_mode = auth_mode
        self.app_role = _validate_ident(app_role, "role")
        self.app_password = app_password
        self.shared_buffers = shared_buffers
        self.max_connections = max_connections
        self.enable_ssl = enable_ssl
        self.pg_bin = pg_bin or find_pg_bin()
        self.listen_tcp = listen_tcp

        self.tmp_root: pathlib.Path | None = None
        self.pg_data: pathlib.Path | None = None
        self.pg_log: pathlib.Path | None = None
        self.ssl_cert_path: pathlib.Path | None = None
        self.ssl_key_path: pathlib.Path | None = None
        self.port: int = 0
        self.started: bool = False
        self.env: dict[str, str] = os.environ.copy()
        self.env["LC_ALL"] = "C"

    def __enter__(self) -> TempPgCluster:
        try:
            self.start()
        except BaseException:
            self.stop()
            raise
        return self

    def __exit__(self, exc_type, exc, tb) -> None:
        self.stop()

    def start(self) -> None:
        self.port = free_tcp_port()
        self.tmp_root = pathlib.Path(tempfile.mkdtemp(prefix=self.prefix, dir="/tmp"))
        self.pg_data = self.tmp_root / "pgdata"
        self.pg_log = self.tmp_root / "postgres.log"

        subprocess.run(
            [
                str(self.pg_bin / "initdb"),
                "-D", str(self.pg_data),
                "-U", "postgres",
                "-A", "trust",
                "--encoding=UTF8",
                "--locale=C",
                "--no-instructions",
            ],
            env=self.env,
            check=True,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.PIPE,
        )

        conf_lines = [
            "",
            "# FsusBlogV3 isolated test cluster (vanilla PG 18, zero extensions)",
            f"listen_addresses = '{'127.0.0.1' if self.listen_tcp else ''}'",
            f"port = {self.port}",
            f"unix_socket_directories = '{self.tmp_root}'",
            f"max_connections = {self.max_connections}",
            f"shared_buffers = {self.shared_buffers}",
            "effective_cache_size = 1GB",
            "synchronous_commit = on",
            "logging_collector = off",
        ]
        if self.auth_mode == "scram":
            conf_lines.append("password_encryption = 'scram-sha-256'")
        if self.enable_ssl:
            cert_p = self.pg_data / "server.crt"
            key_p = self.pg_data / "server.key"
            openssl_bin = "/opt/homebrew/opt/openssl@3/bin/openssl"
            if not pathlib.Path(openssl_bin).exists():
                openssl_bin = shutil.which("openssl") or "openssl"
            subprocess.run(
                [
                    openssl_bin, "req", "-x509", "-newkey", "ec",
                    "-pkeyopt", "ec_paramgen_curve:prime256v1",
                    "-nodes", "-days", "1",
                    "-subj", "/CN=127.0.0.1",
                    "-addext", "basicConstraints=critical,CA:TRUE",
                    "-addext", "keyUsage=critical,digitalSignature,keyCertSign",
                    "-addext", "subjectAltName=IP:127.0.0.1,DNS:localhost",
                    "-keyout", str(key_p),
                    "-out", str(cert_p),
                ],
                env=self.env,
                check=True,
                capture_output=True,
            )
            os.chmod(key_p, 0o600)
            self.ssl_cert_path = cert_p
            self.ssl_key_path = key_p
            conf_lines.extend([
                "ssl = on",
                "ssl_cert_file = 'server.crt'",
                "ssl_key_file = 'server.key'",
                "ssl_min_protocol_version = 'TLSv1.3'",
            ])
        with (self.pg_data / "postgresql.conf").open("a", encoding="utf-8") as f:
            f.write("\n".join(conf_lines) + "\n")

        res = subprocess.run(
            [str(self.pg_bin / "pg_ctl"), "-D", str(self.pg_data), "-l", str(self.pg_log), "-w", "start"],
            env=self.env,
            capture_output=True,
            text=True,
        )
        if res.returncode != 0:
            log_txt = self.pg_log.read_text(encoding="utf-8", errors="replace") if self.pg_log.exists() else ""
            self.stop()
            raise RuntimeError(f"pg_ctl start failed: {res.stderr}\n{log_txt}")
        self.started = True

        if self.auth_mode == "scram":
            escaped_pw = self.app_password.replace("'", "''")
            subprocess.run(
                [
                    str(self.pg_bin / "psql"),
                    "-h", str(self.tmp_root),
                    "-p", str(self.port),
                    "-U", "postgres",
                    "-d", "postgres",
                    "-v", "ON_ERROR_STOP=1",
                    "-c", f"CREATE ROLE {self.app_role} WITH LOGIN PASSWORD '{escaped_pw}';",
                    "-c", f"CREATE DATABASE {self.db_name} OWNER {self.app_role};",
                ],
                env=self.env,
                check=True,
                capture_output=True,
            )
            hba_host_rule = "hostssl" if self.enable_ssl else "host"
            (self.pg_data / "pg_hba.conf").write_text(
                f"local all all trust\n{hba_host_rule} all all 127.0.0.1/32 scram-sha-256\n",
                encoding="utf-8",
            )
            subprocess.run(
                [str(self.pg_bin / "pg_ctl"), "-D", str(self.pg_data), "reload"],
                env=self.env,
                check=True,
                capture_output=True,
            )
        else:
            subprocess.run(
                [
                    str(self.pg_bin / "createdb"),
                    "-h", str(self.tmp_root),
                    "-p", str(self.port),
                    "-U", "postgres",
                    self.db_name,
                ],
                env=self.env,
                check=True,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.PIPE,
            )

    def stop(self) -> None:
        if self.started and self.pg_data is not None:
            subprocess.run(
                [str(self.pg_bin / "pg_ctl"), "-D", str(self.pg_data), "-m", "immediate", "stop"],
                env=self.env,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
            )
            self.started = False
        if self.tmp_root is not None:
            shutil.rmtree(self.tmp_root, ignore_errors=True)
            self.tmp_root = None

    def conn_uri(self, *, tcp: bool = False, db_name: str | None = None) -> str:
        target_db = _validate_ident(db_name or self.db_name, "database")
        if self.enable_ssl:
            assert self.ssl_cert_path is not None
            enc_ca = urllib.parse.quote(str(self.ssl_cert_path), safe="")
            ssl_q = f"sslmode=verify-full&sslrootcert={enc_ca}"
        else:
            ssl_q = "sslmode=disable"
        if self.auth_mode == "scram":
            pw = urllib.parse.quote(self.app_password, safe="")
            return f"postgresql://{self.app_role}:{pw}@127.0.0.1:{self.port}/{target_db}?{ssl_q}"
        if tcp:
            return f"postgresql://postgres@127.0.0.1:{self.port}/{target_db}?{ssl_q}"
        assert self.tmp_root is not None
        enc_sock = urllib.parse.quote(str(self.tmp_root), safe="")
        return f"postgresql://postgres@/{target_db}?host={enc_sock}&port={self.port}"

    def kv_conn_string(self, *, db_name: str | None = None) -> str:
        target_db = _validate_ident(db_name or self.db_name, "database")
        if self.enable_ssl:
            assert self.ssl_cert_path is not None
            ssl_kv = f";SSL Mode=Verify-Full;Root Certificate={self.ssl_cert_path}"
        else:
            ssl_kv = ";SSL Mode=Disable"
        if self.auth_mode == "scram":
            return (
                f"Host=127.0.0.1;Port={self.port};Database={target_db};"
                f"Username={self.app_role};Password={self.app_password}{ssl_kv}"
            )
        return f"Host=127.0.0.1;Port={self.port};Database={target_db};Username=postgres{ssl_kv}"

    def psql_cmd(self, *, as_superuser: bool = False, db_name: str | None = None) -> list[str]:
        assert self.tmp_root is not None
        target_db = _validate_ident(db_name or self.db_name, "database")
        user = "postgres" if (as_superuser or self.auth_mode == "trust") else self.app_role
        return [
            str(self.pg_bin / "psql"),
            "-h", str(self.tmp_root),
            "-p", str(self.port),
            "-U", user,
            "-d", target_db,
        ]

    def psql_scalar(self, sql: str, *, as_superuser: bool = False, db_name: str | None = None) -> str:
        cmd = self.psql_cmd(as_superuser=as_superuser, db_name=db_name) + ["-X", "-qAt", "-v", "ON_ERROR_STOP=1", "-c", sql]
        res = subprocess.run(cmd, env=self.env, check=True, capture_output=True, text=True)
        return res.stdout.strip()

    def apply_schema(self, *, cli_bin: pathlib.Path | None = None, db_name: str | None = None) -> dict:
        assert self.tmp_root is not None
        cli = cli_bin or bin_path("fsusblog-cli")
        cli_env = self.env.copy()
        cli_env["FSUSBLOG_DB"] = self.kv_conn_string(db_name=db_name) if self.auth_mode == "scram" else self.conn_uri(db_name=db_name)
        plan_path = self.tmp_root / f"plan_{db_name or self.db_name}.json"
        subprocess.run([str(cli), "plan", str(plan_path)], env=cli_env, check=True, capture_output=True, text=True)
        apply_res = subprocess.run([str(cli), "apply", str(plan_path)], env=cli_env, check=True, capture_output=True, text=True)
        return json.loads(apply_res.stdout)

    def clone_database(self, new_db: str, *, template_db: str | None = None) -> str:
        """Clone an existing idle database cleanly for isolated fault/contention tests."""
        dst = _validate_ident(new_db, "database")
        src = _validate_ident(template_db or self.db_name, "database")
        owner = self.app_role if self.auth_mode == "scram" else "postgres"
        cmd = self.psql_cmd(as_superuser=True, db_name="postgres") + [
            "-X", "-qAt", "-v", "ON_ERROR_STOP=1",
            "-c", f"CREATE DATABASE {dst} TEMPLATE {src} OWNER {owner};",
        ]
        subprocess.run(cmd, env=self.env, check=True, capture_output=True, text=True)
        return dst
