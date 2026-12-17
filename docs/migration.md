# PostgreSQL 18 Offline Operations, Backup, and Legacy V1 Migration

> **Role**: Operations and migration guide
> **Audience**: Site operators, DBAs, and maintainers
> **Authority**: Implemented in `src/cli_worker/cli_operations.cpp`, `src/cli_worker/cli_extended_commands.cpp`, `src/cli_worker/cli_legacy_migration.cpp`, `src/pg_storage/lease_and_schema.cpp`, `sql/`, and `tools/ops-backup.sh`.

FsusBlogV3 enforces strict **online vs. offline database privilege separation**: `fsusblog-server` connects with a **DML-only** PostgreSQL 18 role and refuses to start if the schema does not match embedded expectations, while all DDL, administrative break-glass operations, deterministic backup measurement, and legacy V1 database imports live exclusively in `fsusblog-cli`.

## 1. Authoritative Schema Lifecycle (`plan` / `apply` / `verify`)

In FsusBlogV3's release-candidate posture, the authoritative schema lives in `sql/01-core.sql` through `sql/05-v1-fusion.sql` (195 core + fusion tables) plus optional `sql/optional/private-media-import-origin.sql` (2 optional tables, 197 total), embedded into `fsus.resources` by `python3 tools/embed_resources.py`. Evaluate backwards compatibility before changing persisted layouts and rehearse V2-to-V3 upgrades via `python3 tools/ops-rehearse-v2-upgrade.py`.

### Standard Database Bootstrap

```sh
# Use a DDL-capable owner role ONLY for offline CLI bootstrap
export FSUSBLOG_DB="postgres://fsus_owner:PASSWORD@127.0.0.1:5432/fsusblog_v3"

# 1. Inspect target DB and compute canonical SHA-384 over embedded sql/01..05
./build/bin/fsusblog-cli plan plan.json

# 2. Apply schema atomically onto an empty public schema (advisory-locked)
./build/bin/fsusblog-cli apply plan.json

# 3. Verify read-only schema admission invariants (exit 0 on ok, 1 on errors)
./build/bin/fsusblog-cli verify

# 4. Optional: inspect table list and row counts
./build/bin/fsusblog-cli inventory --counts
```

### What `apply` and `verify` Enforce

- **`apply <PLAN.json>`**:
  1. Verifies `schemaSha384` in `<PLAN.json>` matches the bundled `sql/01..05` SHA-384 and `target.database == current_database()`.
  2. Inside one transaction, acquires `pg_try_advisory_xact_lock(4815262471654073021)` and **refuses** to run if `public` already contains any regular table (`existingTables > 0`).
  3. Executes embedded `01-core.sql` .. `05-v1-fusion.sql` (**195 tables**), inserts `(true, 1)` into `public.v2_schema`, commits, and runs `pg::verify_current_schema(...)`.
- **`verify`** (and `fsusblog-server` startup admission):
  - Opens a `REPEATABLE READ READ ONLY` transaction with `SET LOCAL search_path TO pg_catalog`.
  - Requires `session_replication_role = 'origin'`, no `fsus_legacy_candidate` namespace, every expected persistent table present (respecting `SchemaAdmission` flags), zero user triggers/rules/RLS/table inheritance, `public.v2_schema` singleton `version = 1`, `article_revision.author_summary`, `article_publication_cover.content_hash`, `article_publication_canonical.backdrop_sha384`, and `day_utc` columns across all six daily traffic tables, and inspects `private_media` WebP CHECK constraint (`format <= 3`).
- **Role separation after bootstrap**: Grant the online server role (`fsus_app`) `USAGE` on schema `public` and `SELECT, INSERT, UPDATE, DELETE` on all tables + `USAGE, SELECT` on all sequences—never `CREATE`, `ALTER`, `DROP`, or superuser privileges.

## 2. Deterministic Backup & Restore

### Creating a Verified Backup

Use [`tools/ops-backup.sh`](../tools/ops-backup.sh) (wraps `fsusblog-cli backup measure`, `pg_dump --format=custom`, and `SHA256SUMS` inside a `0700` output directory):

```sh
export FSUSBLOG_DB="postgres://fsus_owner:PASSWORD@127.0.0.1:5432/fsusblog_v3"
./tools/ops-backup.sh /srv/backups/fsusblog-$(date -u +%Y%m%dT%H%M%SZ)
```

`fsusblog-cli backup measure [--hold-snapshot]` executes inside a read-only `REPEATABLE READ` transaction and reports:
- `databaseBytes`, `tableCount`, `liveArticles`, `activePublications`, `privateMediaBytes`, `diskMediaFiles`, `diskMediaBytes`
- Per-table deterministic row count and SHA-384 (`SELECT t::text FROM public."<t>" t ORDER BY 1 ASC`) for all non-empty tables, rolled up into `manifestSha384`
- Optional `snapshotId` via `pg_export_snapshot()` when `--hold-snapshot` is passed

Always archive `FSUSBLOG_PRIVATE_MEDIA_ROOT`, `FSUSBLOG_PUBLIC_MEDIA_ROOT`, `FSUSBLOG_CHECKPOINT_ARCHIVE_PATH`, `FSUSBLOG_APPEARANCE_ROOT`, and your `0600` signing key + `init-secrets` file alongside the PostgreSQL dump (keeping secrets in a separate encrypted secret store).

### Restoring and Re-Verifying

```sh
# 1. Verify archive checksums
(cd /srv/backups/<STAMP> && shasum -a 256 -c SHA256SUMS)

# 2. Restore into a fresh empty PostgreSQL 18 database
pg_restore --no-owner --no-acl --dbname="$TARGET_FSUSBLOG_DB" /srv/backups/<STAMP>/database.pgdump

# 3. Verify schema integrity, canonical article hashes, transparency log, and public media files
export FSUSBLOG_DB="$TARGET_FSUSBLOG_DB"
./build/bin/fsusblog-cli verify
./build/bin/fsusblog-cli publication-canonical verify
./build/bin/fsusblog-cli publication-transparency verify
./build/bin/fsusblog-cli article-public-media verify   # or 'rebuild' to restore from private media
./build/bin/fsusblog-cli backup measure                # compare manifestSha384 against backup manifest.json
```

## 3. Legacy V1 Data Migration (`migrate-legacy`)

Implemented in `src/cli_worker/cli_legacy_migration.cpp` with **zero external database driver libraries** (built-in pure C++23 SQLite 3 binary file reader, MySQL protocol v10 client, and native `fsus.pg` client).

### Syntax & Workflow

```sh
# Always dry-run first (does not require FSUSBLOG_DB or modify target DB)
./build/bin/fsusblog-cli migrate-legacy sqlite /path/to/legacy-v1.db --dry-run
./build/bin/fsusblog-cli migrate-legacy sqlite /path/to/legacy-v1.db --dry-run --source-tz-offset=+08:00
./build/bin/fsusblog-cli migrate-legacy mysql  "mysql://user:pass@127.0.0.1:3306/fsusblog_v1" --dry-run
./build/bin/fsusblog-cli migrate-legacy pg     "postgres://user:pass@127.0.0.1:5432/fsusblog_v1" --dry-run

# Prerequisite before non-dry-run import: bootstrap at least one enabled admin in target V3 DB
export FSUSBLOG_DB="postgres://fsus_owner:PASSWORD@127.0.0.1:5432/fsusblog_v3"
./build/bin/fsusblog-cli admin-identity bootstrap lyuao

# Execute transactional import (naive source timestamps default to UTC unless --source-tz-offset is set)
./build/bin/fsusblog-cli migrate-legacy sqlite /path/to/legacy-v1.db --source-tz-offset=+08:00
```

### Supported Source Readers

| Source Kind | Engine | Schema & Protocol Expectations |
| --- | --- | --- |
| `sqlite <FILE_PATH>` | Built-in `PureSqliteReader` (SQLite3 file format §1.3/§1.6/§2.1) | Reads `sqlite_master` (page 1), standard rowid B-trees (`0x05`/`0x0D`, depth <= 32, overflow <= 4096 hops); case-insensitive mapping for `categories`/`category`, `tags`/`tag`, `articles`/`article`, `comments`/`comment` |
| `mysql <MYSQL_URI>` | Built-in `PureMysqlClient` (MySQL v10, `mysql_native_password`, `utf8mb4`) | Plaintext TCP (5 s timeout); executes fixed PascalCase V1 EF Core queries against `Categories`, `Tags`, `Articles`, `Comments` (forces `published = true`, `approved = true`) |
| `pg <PG_DSN>` | Native `fsus.pg::PgConnection` | Queries `public.category`, `public.tag`, and `public.article WHERE NOT deleted` (`try/catch` skips missing tables; **does not read comments, summaries, or category links**) |

### Target Tables Written (Single Transaction)

All imported articles are owned by the earliest enabled administrator in `public.blog_user`:
- `public.category` (upserted by `name`, truncated to 128 B)
- `public.tag` + `public.tag_url_name` (upserted by `name`, lowercase ASCII URL name)
- `public.article` + `public.article_revision` (`revision = 1`) + `public.article_revision_category`
- For published articles: `public.article_publication` (`publication_no = 1`) + `public.comment_public_write`
- For `sqlite`/`mysql` comments matching imported articles: `public.comment` (flat top-level comments, `parent_id = NULL`, `depth = 0`, `author_mode = 4`, default `display_name = "LegacyReader"`, `display_language = "zh-CN"`)

### Known Constraints & Limitations

- **Historical timestamps**: When present on source `Articles` / `Comments` (`created_at`/`CreatedAt`, `updated_at`/`UpdatedAt`, `published_at`/`PublishedAt`), timestamps with explicit offsets (`Z` / `±HH:MM`) or numeric Unix/tick epochs convert directly to UTC; naive timestamp strings without an offset default to UTC (`+00:00`) unless `--source-tz-offset=±HH:MM` (within `-14:00..+14:00`) is provided. Missing or `NULL` timestamp columns fall back to `unix_ms_now()`.
- **Not migrated**: User accounts, Passkeys, MFA secrets, article-to-tag links (`article_revision_tag`), nested comment threading (`parent_id`/`reply_to_id`), historical revisions, binary media files, canonical/transparency proofs, and V1 plugins/settings.
- **Non-idempotent for articles & comments**: Re-running without `--dry-run` duplicates `article` and `comment` rows (only `category` and `tag` upsert by `name`).
- **Source format limits**: SQLite reader operates on the main DB file only (checkpoint any `-wal` file before migrating; `WITHOUT ROWID` tables are unsupported); MySQL client uses plaintext TCP and `mysql_native_password` only (no TLS or `caching_sha2_password`); field truncation uses byte lengths (`std::string::substr`).

## 4. V2.1.0 Upgrade Rehearsal

Use [`tools/ops-rehearse-v2-upgrade.py`](../tools/ops-rehearse-v2-upgrade.py) to verify the V2.1.0 content and identity conversion against a trusted PostgreSQL custom-format backup. Supply the backup SHA-256 from a separately retained checksum. The repository must have the V3 production binaries and built `web/dist`, and `PG_BIN` may point to the local PostgreSQL 18 tools.

```sh
python3 tools/ops-rehearse-v2-upgrade.py /path/to/v2.dump --sha256 "$V2_DUMP_SHA256"
```

The command restores the dump to a disposable PostgreSQL 18 cluster that listens only on a private Unix socket. It initializes a separate V3 database with `plan` and `apply`, loads the supported rows under active foreign keys, and verifies transformed row contents. It runs the V3 schema and canonical checks, serves the migrated articles on loopback with a DML-only role, and restores the original dump again to verify the V2 rollback data. It reports only counts and digests and removes the temporary databases and server data on exit.

Pass `--candidate /path/to/new/private-directory` to retain `v3-candidate.dump`, `SHA256SUMS`, and the rehearsal report after verification. The HTTP smoke runs against a clone, so requests made during the smoke are absent from the candidate dump. Keep the original V2 archive with the candidate for rollback and historical verification.

- Article, revision, publication and account identifiers are retained, as are Passkey public credentials. Access and refresh sessions, login tickets, pending challenges and consumed PoW receipts expire at the upgrade boundary.
- Supported V2 command IDs retain their history and receive domain-separated closed-command fingerprints. Replays cannot match V3 request fingerprints. Empty property snapshots are checked against their original SHA-256 and converted to SHA-384 from the same payload.
- The original backup retains V2 canonical digests and audit records whose hash widths changed. V3 does not issue retroactive native proof receipts. The report distinguishes the publications used in the new Merkle calculation from actual V3 canonical rows verified.
- A populated table without a supported conversion stops the rehearsal. Examples include managed media, signed publication receipts, nonempty property snapshots, TOTP factors, recovery keys, and authoring data requiring a separate conversion. The rehearsal does not perform a live Passkey ceremony or change a production upstream. Before production cutover, verify WebAuthn and Step-Up at the canonical origin and exercise the proxy rollback before allowing user writes.

## 5. Upgrading from V3 `v1.0.0` / `v1.0.1` to `v3.0.0`

Upgrading an existing FsusBlogV3 `v1.0.0` or `v1.0.1` PostgreSQL 18 database to `v3.0.0` requires an offline schema delta:

- Add `public.article_revision_backdrop` and `public.article_publication_backdrop` (`sql/02-authoring.sql`).
- Add `public.article_publication_canonical.backdrop_sha384` and widen `canonical_version IN (2, 3, 4)` (`sql/01-core.sql`).
- Rename `day` to `day_utc` across all six daily traffic tables (`sql/04-operations.sql`).

Use [`tools/ops-upgrade-v1-to-v3.py`](../tools/ops-upgrade-v1-to-v3.py) (also bundled inside each `v3.0.0` release archive):

```sh
# 1. Rehearse offline against a verified pg_dump custom-format backup (never touches production)
python3 tools/ops-upgrade-v1-to-v3.py rehearse /srv/backups/v1.0.1/database.pgdump \
  --sha256 "$V1_DUMP_SHA256"

# 2. Stop fsusblog-server, take a fresh backup with tools/ops-backup.sh, then apply as the DDL owner role
export FSUSBLOG_DB="postgres://fsus_owner:PASSWORD@127.0.0.1:5432/fsusblog_v3"
python3 tools/ops-upgrade-v1-to-v3.py apply --app-role fsus_app
```

The `apply` command executes inside a single PostgreSQL 18 transaction holding both the server ownership lease lock and the CLI migration lock (failing closed if `fsusblog-server` is still running or if the schema is already upgraded or partially altered), grants DML privileges on the two new backdrop tables to `--app-role`, and runs `fsusblog-cli verify` and `fsusblog-cli publication-canonical verify`. Because `v3.0.0` also bumps `PrivateMediaVersion` from `1` to `2`, deploy the matching `v3.0.0` `bin/` and `web/dist/` directories together before restarting the server.

## 6. Related References

- Complete CLI command catalog: [CLI Reference](reference/cli.md)
- Complete 195-table schema catalog: [Schema Reference](reference/schema.md)
- Release and backup scripts: [Production Deployment Guide](../deploy/README.md)
