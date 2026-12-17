#!/usr/bin/env python3
"""Offline schema upgrade and isolated rehearsal tool for FsusBlog V3 v1.0.x -> v3.0.0."""

from __future__ import annotations

import argparse
import hashlib
import http.client
import json
import os
import pathlib
import re
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time
import urllib.parse

# Match src/pg_storage/pg.cppm (locks::Ownership) and src/cli_worker/cli_operations.cpp (kBootstrapAdvisoryLock).
OWNERSHIP_LOCK = 0x46535553424C4F47
BOOTSTRAP_LOCK = 4815262471654073021

TRAFFIC_DAILY_TABLES = (
    "site_traffic_daily",
    "site_traffic_daily_summary",
    "site_traffic_path_daily",
    "site_traffic_referrer_daily",
    "site_traffic_client_daily",
    "site_traffic_article_region_daily",
)

NEW_BACKDROP_TABLES = (
    "article_revision_backdrop",
    "article_publication_backdrop",
)

UPGRADE_DDL = """
ALTER TABLE public.article_publication_canonical
    DROP CONSTRAINT article_publication_canonical_canonical_version_check,
    ADD CONSTRAINT article_publication_canonical_canonical_version_check
        CHECK (canonical_version IN (2, 3, 4)),
    ADD COLUMN backdrop_sha384 bytea
        CONSTRAINT article_publication_canonical_backdrop_sha384_check
        CHECK (backdrop_sha384 IS NULL OR octet_length(backdrop_sha384) = 48);

CREATE TABLE public.article_revision_backdrop (
    article_id integer NOT NULL,
    revision bigint NOT NULL,
    schema_version integer NOT NULL CHECK (schema_version = 1),
    source_json jsonb NOT NULL CHECK (octet_length(source_json::text) BETWEEN 2 AND 131072),
    baked_pack bytea NOT NULL CHECK (octet_length(baked_pack) BETWEEN 18 AND 5120),
    baked_sha384 bytea NOT NULL CHECK (octet_length(baked_sha384) = 48),
    PRIMARY KEY (article_id, revision),
    FOREIGN KEY (article_id, revision) REFERENCES public.article_revision (article_id, revision)
);

CREATE TABLE public.article_publication_backdrop (
    article_id integer NOT NULL,
    publication_id bigint NOT NULL,
    revision bigint NOT NULL,
    baked_pack bytea NOT NULL CHECK (octet_length(baked_pack) BETWEEN 18 AND 5120),
    baked_sha384 bytea NOT NULL CHECK (octet_length(baked_sha384) = 48),
    PRIMARY KEY (article_id, publication_id),
    FOREIGN KEY (article_id, publication_id, revision)
        REFERENCES public.article_publication_history (article_id, publication_id, revision),
    FOREIGN KEY (article_id, revision)
        REFERENCES public.article_revision_backdrop (article_id, revision)
);

ALTER TABLE public.site_traffic_daily RENAME COLUMN day TO day_utc;
ALTER TABLE public.site_traffic_daily_summary RENAME COLUMN day TO day_utc;
ALTER TABLE public.site_traffic_path_daily RENAME COLUMN day TO day_utc;
ALTER TABLE public.site_traffic_referrer_daily RENAME COLUMN day TO day_utc;
ALTER TABLE public.site_traffic_client_daily RENAME COLUMN day TO day_utc;
ALTER TABLE public.site_traffic_article_region_daily RENAME COLUMN day TO day_utc;
""".strip()


def ident(name: str) -> str:
    if not re.fullmatch(r"[A-Za-z_][A-Za-z0-9_$-]{0,62}", name):
        raise ValueError(f"Unsupported PostgreSQL identifier: {name!r}")
    return '"' + name.replace('"', '""') + '"'


def digest_file(path: pathlib.Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


def find_pg_bin() -> pathlib.Path:
    env_bin = os.environ.get("PG_BIN", "").strip()
    if env_bin:
        p = pathlib.Path(env_bin)
        if (p / "psql").is_file():
            return p
    for candidate in (
        "/opt/homebrew/opt/postgresql@18/bin",
        "/usr/local/opt/postgresql@18/bin",
        "/usr/lib/postgresql/18/bin",
    ):
        p = pathlib.Path(candidate)
        if (p / "psql").is_file():
            return p
    found = shutil.which("psql")
    if found:
        return pathlib.Path(found).resolve().parent
    raise ValueError("Could not locate PostgreSQL 18 binaries; set PG_BIN.")


def default_root() -> pathlib.Path:
    return pathlib.Path(__file__).resolve().parent.parent


def resolve_binary(explicit: pathlib.Path | None, env_name: str, name: str) -> pathlib.Path:
    if explicit is not None:
        return explicit.resolve(strict=True)
    env_val = os.environ.get(env_name, "").strip()
    if env_val:
        return pathlib.Path(env_val).resolve(strict=True)
    root = default_root()
    for candidate in (root / "bin" / name, root / "build" / "bin" / name):
        if candidate.is_file():
            return candidate
    raise ValueError(f"Could not locate {name}; pass --{name.removeprefix('fsusblog-')}-bin or set {env_name}.")


def resolve_web_dist(explicit: pathlib.Path | None) -> pathlib.Path:
    if explicit is not None:
        p = explicit.resolve(strict=True)
    else:
        env_val = os.environ.get("FSUSBLOG_WEB_DIST_DIR", "").strip()
        p = pathlib.Path(env_val).resolve(strict=True) if env_val else (default_root() / "web" / "dist")
    if not (p / "index.html").is_file():
        raise ValueError("Built web/dist/index.html is required for HTTP rehearsal.")
    return p


def psql_query(pg_bin: pathlib.Path, dsn: str, query: str, env: dict[str, str]) -> str:
    res = subprocess.run(
        [str(pg_bin / "psql"), "-X", "-q", "-A", "-t", "-v", "ON_ERROR_STOP=1", dsn, "-c", query],
        env=env,
        capture_output=True,
        text=True,
        check=True,
    )
    return res.stdout.strip()


def build_upgrade_sql(app_role: str | None) -> str:
    traffic_list = ", ".join(f"'{t}'" for t in TRAFFIC_DAILY_TABLES)
    backdrop_list = ", ".join(f"'{t}'" for t in NEW_BACKDROP_TABLES)
    grant_block = ""
    if app_role:
        role_ident = ident(app_role)
        grant_block = (
            f"\nGRANT SELECT, INSERT, UPDATE, DELETE ON "
            f"public.article_revision_backdrop, public.article_publication_backdrop TO {role_ident};\n"
        )
    return f"""BEGIN;
SET LOCAL lock_timeout = '5s';
SET LOCAL statement_timeout = '60s';
SET LOCAL search_path TO pg_catalog, public;

DO $$
DECLARE
    v_major integer;
    v_marker integer;
    v_marker_count integer;
    v_backdrop_tables integer;
    v_has_backdrop_col boolean;
    v_old_day_cols integer;
    v_new_day_cols integer;
BEGIN
    SELECT current_setting('server_version_num')::integer / 10000 INTO v_major;
    IF v_major <> 18 THEN
        RAISE EXCEPTION 'FsusBlog v3.0.0 upgrade requires PostgreSQL 18 (found major %).', v_major;
    END IF;

    IF NOT pg_catalog.pg_try_advisory_xact_lock({OWNERSHIP_LOCK}) THEN
        RAISE EXCEPTION 'Cannot acquire FsusBlog ownership lease lock; stop fsusblog-server before upgrading.';
    END IF;
    IF NOT pg_catalog.pg_try_advisory_xact_lock({BOOTSTRAP_LOCK}) THEN
        RAISE EXCEPTION 'Cannot acquire FsusBlog maintenance advisory lock; another CLI operation is active.';
    END IF;

    SELECT count(*), min(version) INTO v_marker_count, v_marker FROM public.v2_schema;
    IF v_marker_count <> 1 OR v_marker <> 1 THEN
        RAISE EXCEPTION 'Expected a single public.v2_schema marker row at version 1.';
    END IF;

    SELECT count(*) INTO v_backdrop_tables
    FROM pg_catalog.pg_class c
    JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace
    WHERE n.nspname = 'public' AND c.relkind = 'r' AND c.relname IN ({backdrop_list});

    SELECT EXISTS (
        SELECT 1 FROM pg_catalog.pg_attribute a
        WHERE a.attrelid = pg_catalog.to_regclass('public.article_publication_canonical')
          AND a.attname = 'backdrop_sha384' AND NOT a.attisdropped
    ) INTO v_has_backdrop_col;

    SELECT count(*) INTO v_old_day_cols
    FROM pg_catalog.pg_attribute a
    JOIN pg_catalog.pg_class c ON c.oid = a.attrelid
    JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace
    WHERE n.nspname = 'public' AND c.relname IN ({traffic_list})
      AND a.attname = 'day' AND a.atttypid = 'pg_catalog.date'::regtype AND NOT a.attisdropped;

    SELECT count(*) INTO v_new_day_cols
    FROM pg_catalog.pg_attribute a
    JOIN pg_catalog.pg_class c ON c.oid = a.attrelid
    JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace
    WHERE n.nspname = 'public' AND c.relname IN ({traffic_list})
      AND a.attname = 'day_utc' AND a.atttypid = 'pg_catalog.date'::regtype AND NOT a.attisdropped;

    IF v_backdrop_tables = 2 AND v_has_backdrop_col AND v_old_day_cols = 0 AND v_new_day_cols = 6 THEN
        RAISE EXCEPTION 'Target database already appears to be on the v3.0.0 schema.';
    END IF;
    IF v_backdrop_tables <> 0 OR v_has_backdrop_col OR v_old_day_cols <> 6 OR v_new_day_cols <> 0 THEN
        RAISE EXCEPTION 'Unexpected partial schema state (backdrop_tables=%, has_backdrop_col=%, old_day_cols=%, new_day_cols=%).',
            v_backdrop_tables, v_has_backdrop_col, v_old_day_cols, v_new_day_cols;
    END IF;
END
$$;

{UPGRADE_DDL}
{grant_block}
COMMIT;
"""


def run_cli_json(cli: pathlib.Path, dsn: str, command: list[str], env: dict[str, str]) -> dict:
    output = subprocess.check_output(
        [str(cli), *command],
        env={**env, "FSUSBLOG_DB": dsn},
        stderr=subprocess.PIPE,
    )
    return json.loads(output)


def apply_upgrade(pg_bin: pathlib.Path, dsn: str, cli: pathlib.Path, app_role: str | None, env: dict[str, str]) -> dict:
    script = build_upgrade_sql(app_role)
    subprocess.run(
        [str(pg_bin / "psql"), "-X", "-q", "-v", "ON_ERROR_STOP=1", "-v", "VERBOSITY=terse", dsn],
        input=script.encode("utf-8"),
        env=env,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.PIPE,
        check=True,
    )
    return {
        "schema": run_cli_json(cli, dsn, ["verify"], env),
        "canonical": run_cli_json(cli, dsn, ["publication-canonical", "verify"], env),
    }


def crc16_aeds(data: bytes) -> int:
    crc = 0xFFFF
    for byte in data:
        crc ^= byte
        for _ in range(8):
            crc = ((crc >> 1) ^ 0xA001) if (crc & 1) else (crc >> 1)
    return crc & 0xFFFF


def decode_aeds(frame: bytes) -> tuple[int, bytes]:
    if len(frame) < 16:
        raise ValueError("Invalid AEDS header.")
    magic, version, header_size, flags, frame_type, payload_len, expected_crc = struct.unpack("<IBBHHIH", frame[:16])
    if magic != 0x53444541 or version != 2 or header_size != 16 or flags != 0:
        raise ValueError("Invalid AEDS v2 header.")
    payload = frame[16:]
    if len(payload) != payload_len:
        raise ValueError("AEDS frame length mismatch.")
    if crc16_aeds(payload) != expected_crc:
        raise ValueError("AEDS CRC-16 mismatch.")
    return frame_type, payload


def free_tcp_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return int(s.getsockname()[1])


def list_public_tables(pg_bin: pathlib.Path, dsn: str, env: dict[str, str]) -> list[str]:
    out = psql_query(
        pg_bin,
        dsn,
        "SELECT c.relname FROM pg_catalog.pg_class c "
        "JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace "
        "WHERE n.nspname = 'public' AND c.relkind = 'r' AND c.relpersistence = 'p' "
        "ORDER BY c.relname",
        env,
    )
    return [line for line in out.splitlines() if line]


def copy_table_digest(pg_bin: pathlib.Path, dsn: str, table: str, scratch_file: pathlib.Path, env: dict[str, str]) -> str:
    tbl = ident(table)
    with scratch_file.open("wb") as stream:
        subprocess.run(
            [
                str(pg_bin / "psql"),
                "-X",
                "-q",
                "-v",
                "ON_ERROR_STOP=1",
                dsn,
                "-c",
                f'COPY (SELECT * FROM public.{tbl} AS row_data ORDER BY row_data::text COLLATE "C") TO STDOUT',
            ],
            env=env,
            stdout=stream,
            stderr=subprocess.PIPE,
            check=True,
        )
    return digest_file(scratch_file)


def restore_archive(pg_bin: pathlib.Path, archive: pathlib.Path, dsn: str, env: dict[str, str]) -> None:
    subprocess.run(
        [
            str(pg_bin / "pg_restore"),
            "--schema=public",
            "--single-transaction",
            "--exit-on-error",
            "--no-owner",
            "--no-acl",
            f"--dbname={dsn}",
            str(archive),
        ],
        env=env,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.PIPE,
        check=True,
    )


def verify_http_smoke(
    pg_bin: pathlib.Path,
    socket_dir: pathlib.Path,
    port: int,
    database: str,
    server: pathlib.Path,
    web_dist: pathlib.Path,
    tmp_root: pathlib.Path,
    env: dict[str, str],
) -> dict:
    host_q = urllib.parse.quote(str(socket_dir), safe="")
    admin_dsn = f"postgresql://postgres@/{database}?host={host_q}&port={port}"
    psql_query(pg_bin, f"postgresql://postgres@/postgres?host={host_q}&port={port}", "CREATE ROLE rehearsal_app LOGIN", env)
    psql_query(
        pg_bin,
        admin_dsn,
        "GRANT USAGE ON SCHEMA public TO rehearsal_app;"
        "GRANT SELECT, INSERT, UPDATE, DELETE ON ALL TABLES IN SCHEMA public TO rehearsal_app;"
        "GRANT USAGE, SELECT ON ALL SEQUENCES IN SCHEMA public TO rehearsal_app;",
        env,
    )
    app_dsn = f"postgresql://rehearsal_app@/{database}?host={host_q}&port={port}"
    http_port = free_tcp_port()
    srv_env = env | {
        "FSUSBLOG_DB": app_dsn,
        "FSUSBLOG_WEB_DIST_DIR": str(web_dist),
        "FSUSBLOG_DATA_DIR": str(tmp_root / "rehearsal-data"),
        "FSUSBLOG_PUBLIC_ORIGIN": f"http://127.0.0.1:{http_port}",
        "FSUSBLOG_ADMIN_ENABLED": "true",
    }
    ids_raw = psql_query(pg_bin, admin_dsn, "SELECT article_id FROM public.article_publication ORDER BY article_id", env)
    published = [int(line) for line in ids_raw.splitlines() if line]

    def get(path: str) -> tuple[int, bytes]:
        conn = http.client.HTTPConnection("127.0.0.1", http_port, timeout=3)
        try:
            conn.request("GET", path)
            resp = conn.getresponse()
            return resp.status, resp.read()
        finally:
            conn.close()

    with (tmp_root / "rehearsal-server.log").open("wb") as log:
        proc = subprocess.Popen(
            [str(server), "--host", "127.0.0.1", "--port", str(http_port)],
            env=srv_env,
            stdout=log,
            stderr=subprocess.STDOUT,
        )
        try:
            for _ in range(120):
                if proc.poll() is not None:
                    raise ValueError("The upgraded v3.0.0 server exited before readiness.")
                try:
                    if get("/health/ready")[0] == 204:
                        break
                except OSError:
                    pass
                time.sleep(0.1)
            else:
                raise ValueError("The upgraded v3.0.0 server did not become ready.")
            for article_id in published:
                body = json.loads(
                    psql_query(
                        pg_bin,
                        admin_dsn,
                        f"SELECT to_json(r.body) FROM public.article_publication p "
                        f"JOIN public.article_revision r ON (p.article_id, p.revision) = (r.article_id, r.revision) "
                        f"WHERE p.article_id = {article_id}",
                        env,
                    )
                )
                status, frame = get(f"/api/binary/article/{article_id}.aeds")
                if status != 200:
                    raise ValueError(f"Public AEDS request failed for article {article_id}.")
                frame_type, payload = decode_aeds(frame)
                if frame_type != 2 or body.encode("utf-8") not in payload:
                    raise ValueError(f"Public AEDS content verification failed for article {article_id}.")
                if get(f"/article/{article_id}")[0] != 200:
                    raise ValueError(f"Public reader route failed for article {article_id}.")
            for path in ("/archive", "/search", "/about", "/login", "/feed/rss.xml", "/sitemap.xml"):
                if get(path)[0] != 200:
                    raise ValueError(f"Public route failed: {path}.")
        finally:
            if proc.poll() is None:
                proc.terminate()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
    return {"publishedArticles": len(published), "publicRoutes": 6}


def rehearse_upgrade(args: argparse.Namespace) -> dict:
    if not re.fullmatch(r"[a-f0-9]{64}", args.sha256):
        raise ValueError("--sha256 must be a lowercase SHA-256 digest.")
    archive = args.source_dump.resolve(strict=True)
    if digest_file(archive) != args.sha256:
        raise ValueError("The source dump does not match the expected SHA-256.")

    pg_bin = find_pg_bin()
    cli = resolve_binary(args.cli_bin, "FSUSBLOG_CLI_BIN", "fsusblog-cli")
    server = resolve_binary(args.server_bin, "FSUSBLOG_SERVER_BIN", "fsusblog-server")
    web_dist = resolve_web_dist(args.web_dist)

    clean_env = {k: v for k, v in os.environ.items() if not k.startswith(("PG", "FSUSBLOG_"))}
    clean_env["LC_ALL"] = "C"

    tmp_root = pathlib.Path(tempfile.mkdtemp(prefix="fsus_v1_upgrade_"))
    pgdata = tmp_root / "pgdata"
    sock_dir = tmp_root / "sock"
    sock_dir.mkdir(mode=0o700)
    pg_port = free_tcp_port()
    started = False
    try:
        subprocess.run(
            [str(pg_bin / "initdb"), "-D", str(pgdata), "-U", "postgres", "--auth=trust", "--encoding=UTF8", "--no-locale"],
            env=clean_env,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.PIPE,
            check=True,
        )
        pg_opts = f"-c listen_addresses='' -c unix_socket_directories='{sock_dir}' -c port={pg_port} -c fsync=off"
        subprocess.run(
            [str(pg_bin / "pg_ctl"), "-D", str(pgdata), "-l", str(tmp_root / "pg.log"), "-o", pg_opts, "-w", "start"],
            env=clean_env,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.PIPE,
            check=True,
        )
        started = True
        host_q = urllib.parse.quote(str(sock_dir), safe="")
        postgres_dsn = f"postgresql://postgres@/postgres?host={host_q}&port={pg_port}"
        if int(psql_query(pg_bin, postgres_dsn, "SHOW server_version_num", clean_env)) // 10000 != 18:
            raise ValueError("The rehearsal requires PostgreSQL 18.")

        psql_query(pg_bin, postgres_dsn, "CREATE DATABASE v1_source", clean_env)
        psql_query(pg_bin, postgres_dsn, "CREATE DATABASE v3_candidate", clean_env)
        psql_query(pg_bin, postgres_dsn, "CREATE DATABASE v1_rollback", clean_env)

        source_dsn = f"postgresql://postgres@/v1_source?host={host_q}&port={pg_port}"
        candidate_dsn = f"postgresql://postgres@/v3_candidate?host={host_q}&port={pg_port}"
        rollback_dsn = f"postgresql://postgres@/v1_rollback?host={host_q}&port={pg_port}"

        restore_archive(pg_bin, archive, source_dsn, clean_env)
        restore_archive(pg_bin, archive, candidate_dsn, clean_env)

        scratch = tmp_root / "rows.copy"
        source_tables = list_public_tables(pg_bin, source_dsn, clean_env)
        before_digests = {t: copy_table_digest(pg_bin, source_dsn, t, scratch, clean_env) for t in source_tables}

        upgrade_result = apply_upgrade(pg_bin, candidate_dsn, cli, None, clean_env)

        for t, expected_digest in before_digests.items():
            if copy_table_digest(pg_bin, candidate_dsn, t, scratch, clean_env) != expected_digest:
                raise ValueError(f"Row content changed unexpectedly during upgrade on table {t}.")

        psql_query(pg_bin, postgres_dsn, "CREATE DATABASE v3_http_rehearsal TEMPLATE v3_candidate", clean_env)
        http_result = verify_http_smoke(pg_bin, sock_dir, pg_port, "v3_http_rehearsal", server, web_dist, tmp_root, clean_env)

        restore_archive(pg_bin, archive, rollback_dsn, clean_env)
        if list_public_tables(pg_bin, rollback_dsn, clean_env) != source_tables:
            raise ValueError("The second v1.0.x rollback restore produced a different table list.")
        for t, expected_digest in before_digests.items():
            if copy_table_digest(pg_bin, rollback_dsn, t, scratch, clean_env) != expected_digest:
                raise ValueError(f"Rollback restore verification failed on table {t}.")

        if digest_file(archive) != args.sha256:
            raise ValueError("The source archive changed during rehearsal.")

        report = {
            "sourceSha256": args.sha256,
            "preservedTables": len(before_digests),
            "addedTables": list(NEW_BACKDROP_TABLES),
            "renamedTrafficDayTables": list(TRAFFIC_DAILY_TABLES),
            **upgrade_result,
            "http": http_result,
            "rollbackTablesMatched": len(before_digests),
        }
        if args.candidate:
            out_dir = args.candidate
            out_dir.mkdir(mode=0o700)
            try:
                out_dump = out_dir / "v3-candidate.dump"
                subprocess.run(
                    [
                        str(pg_bin / "pg_dump"),
                        "--format=custom",
                        "--no-owner",
                        "--no-acl",
                        f"--dbname={candidate_dsn}",
                        f"--file={out_dump}",
                    ],
                    env=clean_env,
                    stdout=subprocess.DEVNULL,
                    stderr=subprocess.PIPE,
                    check=True,
                )
                (out_dir / "SHA256SUMS").write_text(f"{digest_file(out_dump)}  {out_dump.name}\n", encoding="ascii")
                (out_dir / "rehearsal.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
            except BaseException:
                shutil.rmtree(out_dir, ignore_errors=True)
                raise
        return report
    finally:
        if started:
            subprocess.run(
                [str(pg_bin / "pg_ctl"), "-D", str(pgdata), "-m", "immediate", "stop"],
                env=clean_env,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
                check=False,
            )
        shutil.rmtree(tmp_root, ignore_errors=True)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="mode", required=True)

    p_rehearse = sub.add_parser("rehearse", help="Rehearse a v1.0.x -> v3.0.0 upgrade on an isolated PG 18 cluster")
    p_rehearse.add_argument("source_dump", type=pathlib.Path, help="Trusted v1.0.0/v1.0.1 pg_dump custom-format archive")
    p_rehearse.add_argument("--sha256", required=True, help="Expected lowercase SHA-256 of source_dump")
    p_rehearse.add_argument("--candidate", type=pathlib.Path, help="New private directory for a verified v3.0.0 dump")
    p_rehearse.add_argument("--cli-bin", type=pathlib.Path, help="Path to fsusblog-cli")
    p_rehearse.add_argument("--server-bin", type=pathlib.Path, help="Path to fsusblog-server")
    p_rehearse.add_argument("--web-dist", type=pathlib.Path, help="Path to built web/dist")

    p_apply = sub.add_parser("apply", help="Apply the offline v1.0.x -> v3.0.0 schema upgrade to FSUSBLOG_DB")
    p_apply.add_argument("--app-role", help="Optional DML-only PostgreSQL role to grant privileges on the 2 new tables")
    p_apply.add_argument("--cli-bin", type=pathlib.Path, help="Path to fsusblog-cli")

    args = parser.parse_args()
    os.umask(0o077)
    try:
        if args.mode == "rehearse":
            report = rehearse_upgrade(args)
        else:
            dsn = os.environ.get("FSUSBLOG_DB", "").strip()
            if not dsn:
                raise ValueError("Set FSUSBLOG_DB to the DDL owner PostgreSQL 18 URI before running apply.")
            pg_bin = find_pg_bin()
            cli = resolve_binary(args.cli_bin, "FSUSBLOG_CLI_BIN", "fsusblog-cli")
            report = {
                "mode": "apply",
                "addedTables": list(NEW_BACKDROP_TABLES),
                "renamedTrafficDayTables": list(TRAFFIC_DAILY_TABLES),
                "grantedAppRole": args.app_role,
                **apply_upgrade(pg_bin, dsn, cli, args.app_role, dict(os.environ)),
            }
        print(json.dumps(report, indent=2))
        return 0
    except (ValueError, OSError, subprocess.CalledProcessError) as error:
        if isinstance(error, subprocess.CalledProcessError):
            detail = (error.stderr or b"").decode("utf-8", errors="replace").strip().splitlines()
            summary = detail[-1] if detail else f"exit {error.returncode}"
            print(f"Upgrade failed in {pathlib.Path(error.cmd[0]).name}: {summary}", file=sys.stderr)
        else:
            print(f"Upgrade failed: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
