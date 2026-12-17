#!/usr/bin/env python3
"""Rehearse a V2.1.0 database upgrade without connecting to a live database."""

from __future__ import annotations

import argparse
import hashlib
import http.client
import json
import os
import pathlib
import re
import shutil
import subprocess
import sys
import time
from dataclasses import dataclass

ROOT = pathlib.Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT))

from tests.support.pg_cluster import TempPgCluster, free_tcp_port
from tests.support.aeds_client import decode_aeds


# These tables preserve their business coordinates and data in the V3 schema.
COPY_TABLES = frozenset("""
    admin_identity_audit admin_sign_in
    article article_publication article_publication_history article_publication_responsibility
    article_publication_rights article_read_dwell article_read_hour article_read_total
    article_revision article_revision_category article_revision_property_snapshot
    article_revision_responsibility article_revision_rights article_revision_tag
    blog_outbox blog_user category comment comment_account_owner comment_blocked_region
    comment_moderation_log comment_public_handle comment_public_write comment_reply_notice
    comment_report passkey_credential passkey_subject site_page_content site_passkey_name
    tag tag_url_name
""".split())
SEEDED_TABLES = frozenset("""
    appearance_activation article_read_epoch authoring_recovery_site root_comment_pow_policy
    site_config_override site_page_content taxonomy_epoch
""".split())
COMMAND_TABLES = frozenset({"article_command", "admin_article_trash_restore", "admin_article_trash_purge"})
# The source dump remains the archive for these V2-format facts.
ARCHIVED_TABLES = frozenset({"article_publication_canonical", "site_config_audit", "site_page_publish_audit"})
EXPIRED_TABLES = frozenset("""
    login_ticket passkey_challenge scoped_pow_consumed site_session_refresh
    site_session_refresh_tombstone user_session
""".split())
RENAMED_COLUMNS: dict[tuple[str, str], str] = {
    ("site_traffic_daily", "day"): "day_utc",
}
SOURCE_DB = "v2_backup"
TARGET_DB = "v3_candidate"


def target_column_name(table: str, source_column: str) -> str:
    return RENAMED_COLUMNS.get((table, source_column), source_column)


@dataclass(frozen=True)
class Column:
    name: str
    sql_type: str
    identity: bool


def ident(name: str) -> str:
    if not re.fullmatch(r"[a-z][a-z0-9_]*", name):
        raise ValueError("Unsupported PostgreSQL identifier in migration catalog.")
    return f'"{name}"'


def table_ref(table: str) -> str:
    return f"public.{ident(table)}"


def digest_file(path: pathlib.Path) -> str:
    with path.open("rb") as stream:
        digest = hashlib.sha256()
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def sql(pg: TempPgCluster, database: str, statement: str) -> str:
    return pg.psql_scalar(statement, as_superuser=True, db_name=database)


def catalog(pg: TempPgCluster, database: str) -> dict[str, list[Column]]:
    rows = sql(pg, database, """SELECT COALESCE(json_agg(json_build_array(c.relname, a.attname,
                           format_type(a.atttypid, a.atttypmod), a.attidentity <> '')
                           ORDER BY c.relname, a.attnum), '[]')
                       FROM pg_class c JOIN pg_namespace n ON n.oid = c.relnamespace
                       JOIN pg_attribute a ON a.attrelid = c.oid
                       WHERE n.nspname = 'public' AND c.relkind IN ('r', 'p')
                         AND a.attnum > 0 AND NOT a.attisdropped""")
    result: dict[str, list[Column]] = {}
    for table, name, sql_type, identity in json.loads(rows):
        ident(table)
        ident(name)
        result.setdefault(table, []).append(Column(name, sql_type, identity))
    return result


def row_counts(pg: TempPgCluster, database: str, tables) -> dict[str, int]:
    counts = sql(pg, database, " UNION ALL ".join(
        f"SELECT '{name}', count(*) FROM {table_ref(name)}" for name in tables
    ))
    return {table: int(count) for table, count in (row.split("|") for row in counts.splitlines())}


def load_order(pg: TempPgCluster, tables: set[str]) -> list[str]:
    foreign_keys = sql(pg, TARGET_DB, """SELECT c.relname, p.relname FROM pg_constraint f
        JOIN pg_class c ON c.oid = f.conrelid
        JOIN pg_class p ON p.oid = f.confrelid
        WHERE f.contype = 'f' AND NOT f.condeferrable
          AND c.relnamespace = 'public'::regnamespace
          AND p.relnamespace = 'public'::regnamespace""")
    dependencies: dict[str, set[str]] = {table: set() for table in tables}
    for child, parent in (row.split("|") for row in foreign_keys.splitlines()):
        if child in tables and parent in tables and child != parent:
            dependencies[child].add(parent)
    ordered: list[str] = []
    while dependencies:
        ready = sorted(table for table, parents in dependencies.items() if not parents)
        if not ready:
            raise ValueError(f"Unresolved immediate foreign keys for {', '.join(sorted(dependencies))}.")
        ordered.extend(ready)
        for table in ready:
            del dependencies[table]
        for parents in dependencies.values():
            parents.difference_update(ready)
    return ordered


def copy_rows(pg: TempPgCluster, database: str, select: str, destination: pathlib.Path) -> str:
    command = pg.psql_cmd(as_superuser=True, db_name=database)
    with destination.open("wb") as stream:
        subprocess.run(command + [
            "-X", "-q", "-v", "ON_ERROR_STOP=1", "-c",
            f'COPY (SELECT * FROM ({select}) AS row_data ORDER BY row_data::text COLLATE "C") TO STDOUT'
        ], env=pg.env, stdout=stream, stderr=subprocess.PIPE, check=True)
    return digest_file(destination)


def property_payload() -> str:
    return """convert_to(jsonb_build_array('article-property-snapshot/v1',
        t.article_id, a.owner_id, t.schema_revision, t.value_revision, t.field_digests)::text, 'UTF8')"""


def projection(table: str, fields: list[Column]) -> str:
    def field(column: Column) -> str:
        if table in COMMAND_TABLES and column.name == "fingerprint":
            # A V2 command ID remains occupied, but its receipt cannot replay as a V3 command.
            return f"sha384(convert_to('fsusblog:v2-closed-command:{table}', 'UTF8') || t.fingerprint)"
        if table == "article_property_snapshot" and column.name == "digest":
            return f"encode(sha384({property_payload()}), 'hex')"
        return f"t.{ident(column.name)}"

    join = " JOIN public.article a ON a.id = t.article_id" if table == "article_property_snapshot" else ""
    return f"SELECT {', '.join(field(column) for column in fields)} FROM {table_ref(table)} t{join}"


def sequence_statements(pg: TempPgCluster, table: str, fields: list[Column]) -> list[str]:
    statements = []
    for column in fields:
        if not column.identity:
            continue
        name = column.name
        dst_name = target_column_name(table, name)
        source = sql(pg, SOURCE_DB, f"SELECT pg_get_serial_sequence('public.{table}', '{name}')")
        target = sql(pg, TARGET_DB, f"SELECT pg_get_serial_sequence('public.{table}', '{dst_name}')")
        for sequence in (source, target):
            schema, _, sequence_name = sequence.partition(".")
            if schema != "public" or not sequence_name:
                raise ValueError(f"Unexpected identity sequence on {table}.{name}.")
            ident(sequence_name)
        last, called = sql(pg, SOURCE_DB, f"SELECT last_value, is_called FROM {source}").split("|")
        last_number = int(last)
        was_called = "true" if called == "t" else "false"
        maximum = f"max({ident(dst_name)})"
        statements.append(
            f"SELECT setval('{target}', greatest({last_number}, {maximum}), "
            f"{was_called} OR coalesce({maximum} >= {last_number}, false)) FROM {table_ref(table)};"
        )
    return statements


def migrate(pg: TempPgCluster) -> dict:
    source, target = catalog(pg, SOURCE_DB), catalog(pg, TARGET_DB)
    if sql(pg, SOURCE_DB, "SELECT version FROM public.v2_schema WHERE singleton") != "1":
        raise ValueError("Expected the V2.1.0 source schema marker.")
    counts = row_counts(pg, SOURCE_DB, source)
    transferable = COPY_TABLES | SEEDED_TABLES | COMMAND_TABLES | {"article_property_snapshot", "site_traffic_daily"}
    supported = transferable | ARCHIVED_TABLES | EXPIRED_TABLES | {"v2_schema"}
    blocked = {table: count for table, count in counts.items() if count and table not in supported}
    if blocked:
        raise ValueError("No conversion for populated V2 tables: " + json.dumps(blocked, sort_keys=True))
    if counts.get("article_property_snapshot") and sql(pg, SOURCE_DB, f"""
        SELECT count(*) FROM public.article_property_snapshot t
        JOIN public.article a ON a.id = t.article_id
        WHERE cardinality(t.field_digests) <> 0
           OR t.digest <> encode(sha256({property_payload()}), 'hex')
    """) != "0":
        raise ValueError("Nonempty property snapshots or invalid V2 snapshot digests require a separate conversion.")
    selected = {table for table in transferable if counts.get(table)}
    expected: dict[str, str] = {}
    assert pg.tmp_root is not None
    row_file = pg.tmp_root / "rows.copy"
    with (pg.tmp_root / "upgrade.sql").open("w+b") as script:
        script.write(b"BEGIN;\nSET CONSTRAINTS ALL DEFERRED;\n")
        for table in load_order(pg, selected):
            fields = source[table]
            target_fields = {column.name: column for column in target[table]}
            mapped_columns: list[str] = []
            for column in fields:
                dst_name = target_column_name(table, column.name)
                expected_target = Column(dst_name, column.sql_type, column.identity)
                if target_fields.get(dst_name) != expected_target:
                    raise ValueError(f"Column or identity shape drift on {table}.")
                mapped_columns.append(dst_name)
            columns = ", ".join(ident(name) for name in mapped_columns)
            expected[table] = copy_rows(pg, SOURCE_DB, projection(table, fields), row_file)
            if table in SEEDED_TABLES:
                script.write(f"DELETE FROM {table_ref(table)};\n".encode())
            script.write(f"COPY {table_ref(table)} ({columns}) FROM STDIN;\n".encode())
            with row_file.open("rb") as rows:
                shutil.copyfileobj(rows, script)
            script.write(b"\\.\n")
            script.write(("\n".join(sequence_statements(pg, table, fields)) + "\n").encode())
        script.write(b"COMMIT;\n")
        script.seek(0)
        subprocess.run(pg.psql_cmd(as_superuser=True, db_name=TARGET_DB) + [
            "-X", "-q", "-v", "ON_ERROR_STOP=1", "-v", "VERBOSITY=sqlstate"
        ], env=pg.env, stdin=script, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, check=True)
    for table, checksum in expected.items():
        fields = ", ".join(ident(target_column_name(table, column.name)) for column in source[table])
        if copy_rows(pg, TARGET_DB, f"SELECT {fields} FROM {table_ref(table)}", row_file) != checksum:
            raise ValueError(f"Source-to-candidate row comparison failed for {table}.")
    return {
        "copied": {table: counts[table] for table in sorted(selected)},
        "preservedInSourceArchive": {table: counts[table] for table in sorted(ARCHIVED_TABLES) if counts.get(table)},
        "sessionsOrChallengesExpired": {table: counts[table] for table in sorted(EXPIRED_TABLES) if counts.get(table)},
    }


def cli_check(pg: TempPgCluster, cli: pathlib.Path, command: list[str]) -> dict:
    output = subprocess.check_output([str(cli), *command],
        env={**pg.env, "FSUSBLOG_DB": pg.conn_uri(db_name=TARGET_DB)}, stderr=subprocess.PIPE)
    return json.loads(output)


def verify_http(pg: TempPgCluster, server: pathlib.Path, web_dist: pathlib.Path) -> dict:
    if not (web_dist / "index.html").is_file():
        raise ValueError("Build web/dist before the HTTP rehearsal.")
    assert pg.tmp_root is not None
    database = pg.clone_database("v3_http_rehearsal", template_db=TARGET_DB)
    sql(pg, "postgres", "CREATE ROLE rehearsal_app LOGIN")
    sql(pg, database, """
        GRANT USAGE ON SCHEMA public TO rehearsal_app;
        GRANT SELECT, INSERT, UPDATE, DELETE ON ALL TABLES IN SCHEMA public TO rehearsal_app;
        GRANT USAGE, SELECT ON ALL SEQUENCES IN SCHEMA public TO rehearsal_app;
    """)
    uri = pg.conn_uri(db_name=database).replace("postgres@", "rehearsal_app@", 1)
    port = free_tcp_port()
    env = pg.env | {
        "FSUSBLOG_DB": uri,
        "FSUSBLOG_WEB_DIST_DIR": str(web_dist),
        "FSUSBLOG_DATA_DIR": str(pg.tmp_root / "rehearsal-data"),
        "FSUSBLOG_PUBLIC_ORIGIN": f"http://127.0.0.1:{port}",
        "FSUSBLOG_ADMIN_ENABLED": "true",
    }
    ids = sql(pg, database, "SELECT article_id FROM public.article_publication ORDER BY article_id")
    published = [int(article_id) for article_id in ids.splitlines()]

    def get(path: str) -> tuple[int, bytes]:
        connection = http.client.HTTPConnection("127.0.0.1", port, timeout=3)
        try:
            connection.request("GET", path)
            response = connection.getresponse()
            return response.status, response.read()
        finally:
            connection.close()

    with (pg.tmp_root / "rehearsal-server.log").open("wb") as log:
        process = subprocess.Popen([str(server), "--host", "127.0.0.1", "--port", str(port)],
                                   env=env, stdout=log, stderr=subprocess.STDOUT)
        try:
            for _ in range(120):
                if process.poll() is not None:
                    raise ValueError("The V3 server exited before readiness.")
                try:
                    if get("/health/ready")[0] == 204:
                        break
                except OSError:
                    pass
                time.sleep(0.1)
            else:
                raise ValueError("The V3 server did not become ready.")
            for article_id in published:
                body = json.loads(sql(pg, database, f"""SELECT to_json(r.body)
                    FROM public.article_publication p JOIN public.article_revision r
                    ON (p.article_id, p.revision) = (r.article_id, r.revision)
                    WHERE p.article_id = {article_id}"""))
                status, frame = get(f"/api/binary/article/{article_id}.aeds")
                if status != 200:
                    raise ValueError(f"Public AEDS request failed for article {article_id}.")
                frame_type, payload = decode_aeds(frame)
                if frame_type != 2 or body.encode() not in payload:
                    raise ValueError(f"Public AEDS content failed verification for article {article_id}.")
                if get(f"/article/{article_id}")[0] != 200:
                    raise ValueError(f"Public reader route failed for article {article_id}.")
            for path in ("/archive", "/search", "/about", "/login", "/feed/rss.xml", "/sitemap.xml"):
                if get(path)[0] != 200:
                    raise ValueError(f"Public route failed: {path}.")
        finally:
            if process.poll() is None:
                process.terminate()
            try:
                process.wait(timeout=5)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()
    return {"publishedArticles": len(published), "publicRoutes": 6}


def restore(pg: TempPgCluster, archive: pathlib.Path, database: str) -> None:
    subprocess.run([
        str(pg.pg_bin / "pg_restore"), "--schema=public", "--single-transaction", "--exit-on-error",
        "--no-owner", "--no-acl", f"--dbname={pg.conn_uri(db_name=database)}", str(archive)
    ], env=pg.env, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, check=True)


def verify_rollback_restore(pg: TempPgCluster, archive: pathlib.Path) -> dict:
    database = "v2_rollback"
    sql(pg, "postgres", f"CREATE DATABASE {database}")
    restore(pg, archive, database)
    tables = catalog(pg, SOURCE_DB)
    if tables != catalog(pg, database):
        raise ValueError("The second V2 restore produced a different schema.")
    assert pg.tmp_root is not None
    row_file = pg.tmp_root / "rollback.copy"
    for table in tables:
        select = f"SELECT * FROM {table_ref(table)}"
        if copy_rows(pg, SOURCE_DB, select, row_file) != copy_rows(pg, database, select, row_file):
            raise ValueError(f"The second V2 restore produced different rows for {table}.")
    return {"sourceTablesMatched": len(tables)}


def export_candidate(pg: TempPgCluster, output: pathlib.Path, report: dict) -> None:
    output.mkdir(mode=0o700)
    try:
        candidate = output / "v3-candidate.dump"
        subprocess.run([
            str(pg.pg_bin / "pg_dump"), "--format=custom", "--no-owner", "--no-acl",
            f"--dbname={pg.conn_uri(db_name=TARGET_DB)}", f"--file={candidate}",
        ], env=pg.env, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, check=True)
        (output / "SHA256SUMS").write_text(f"{digest_file(candidate)}  {candidate.name}\n", encoding="ascii")
        (output / "rehearsal.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    except BaseException:
        shutil.rmtree(output)
        raise


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source_dump", type=pathlib.Path, help="Trusted V2.1.0 pg_dump custom-format archive")
    parser.add_argument("--sha256", required=True, help="Expected SHA-256 of the source archive")
    parser.add_argument("--candidate", type=pathlib.Path, help="New private directory for a verified V3 dump")
    args = parser.parse_args()
    if not re.fullmatch(r"[a-f0-9]{64}", args.sha256):
        parser.error("--sha256 must be a lowercase SHA-256 digest")
    os.umask(0o077)
    try:
        archive = args.source_dump.resolve(strict=True)
        if digest_file(archive) != args.sha256:
            raise ValueError("The source dump does not match the expected SHA-256.")
        binaries = ROOT / "build/bin"
        cli = binaries / "fsusblog-cli"
        cluster = TempPgCluster(db_name=SOURCE_DB, auth_mode="trust", listen_tcp=False)
        cluster.env = {name: value for name, value in cluster.env.items()
                       if not name.startswith(("PG", "FSUSBLOG_"))}
        with cluster as pg:
            if int(sql(pg, "postgres", "SHOW server_version_num")) // 10000 != 18:
                raise ValueError("The rehearsal requires PostgreSQL 18.")
            restore(pg, archive, SOURCE_DB)
            sql(pg, "postgres", f"CREATE DATABASE {TARGET_DB}")
            pg.apply_schema(cli_bin=cli, db_name=TARGET_DB)
            report = {"sourceSha256": args.sha256, **migrate(pg)}
            report["schema"] = cli_check(pg, cli, ["verify"])
            report["canonical"] = cli_check(pg, cli, ["publication-canonical", "verify"])
            report["http"] = verify_http(pg, binaries / "fsusblog-server", ROOT / "web/dist")
            report["rollbackRestore"] = verify_rollback_restore(pg, archive)
            if digest_file(archive) != args.sha256:
                raise ValueError("The source archive changed during the rehearsal.")
            if args.candidate:
                export_candidate(pg, args.candidate, report)
        print(json.dumps(report, indent=2))
        return 0
    except (ValueError, OSError, subprocess.CalledProcessError) as error:
        # Subprocess failures must not echo database rows or credentials.
        if isinstance(error, subprocess.CalledProcessError):
            print(f"Upgrade rehearsal failed in {pathlib.Path(error.cmd[0]).name} (exit {error.returncode}).",
                  file=sys.stderr)
        else:
            print(f"Upgrade rehearsal failed: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
