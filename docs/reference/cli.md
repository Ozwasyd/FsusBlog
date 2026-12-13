# CLI and Plugin Worker Reference

> **Role**: Technical reference
> **Audience**: Site operators, DBAs, and maintainers
> **Authority**: Implemented in `src/cli_worker/cli_main.cpp`, `src/cli_worker/cli_operations.cpp`, `src/cli_worker/cli_extended_commands.cpp`, `src/cli_worker/cli_legacy_migration.cpp`, and `src/cli_worker/plugin_worker_main.cpp`. Top-level command parity is enforced by `python3 tools/check-docs.py`.

`fsusblog-cli` exposes **22 top-level commands** for offline schema bootstrap, secret generation, keystore & ML-DSA-65 operations, break-glass administrator identity management, dual-anchored transparency checkpoints, deterministic backup measurement, media/extension verification, and legacy V1 database migration.

## 1. Global Exit & Error Semantics

- No arguments: prints usage to `stderr`, exits `1`.
- `--help` | `-h` | `help`: prints usage to `stderr`, exits `0`.
- Unknown top-level command (or missing required fixed subcommand for `media-webp schema`, `publication-canonical verify`, `backup measure`): prints `Unknown command: <cmd>` + usage to `stderr`, exits `2`.
- Uncaught runtime/database error: prints `Error: <message>` to `stderr`, exits `1`.
- PostgreSQL `application_name`: `"fsusblog-cli-v3"` (`plan` uses `"fsusblog-v3"`, `migrate-legacy` uses `"fsusblog-cli-migrate"`).

## 2. All 22 Top-Level Commands of `fsusblog-cli`

### 2.1 Bootstrap, Keystore & Schema Operations

| Command | Syntax | Required Env | Behavior, Tables/Files & Output |
| --- | --- | --- | --- |
| `init-secrets` | `fsusblog-cli init-secrets` | None | Generates CSPRNG hex keys (`FSUSBLOG_MASTER_KEK_HEX` 32 B, `FSUSBLOG_TOTP_KEY_HEX` 32 B, `FSUSBLOG_RECOVERY_KEY_PEPPER_HEX` 48 B, `FSUSBLOG_SUBSCRIPTION_HMAC_KEY_HEX` 48 B, `FSUSBLOG_AUDIT_HMAC_KEY_HEX` 48 B) to `stdout`. Exit `0`. |
| `keystore` | `fsusblog-cli keystore <rewrap\|mldsa65-keygen\|mldsa65-sign> <KEY_FILE> [options]` | Opt: `FSUSBLOG_MASTER_KEK_*` | Offline PQC keystore management: `rewrap` re-seals an `EnvelopeV3` (or raw PKCS#8) key file under the active `FSUSBLOG_MASTER_KEK_*` (`--aad`); `mldsa65-keygen` generates a `0600` ML-DSA-65 keypair (sealed if KEK is configured); `mldsa65-sign` signs `--msg`/`--msg-hex` with optional `--ctx` and verify-after-sign fault defense. Exit `0`. |
| `plan` | `fsusblog-cli plan [OUT_PLAN.json]` | `FSUSBLOG_DB` | Read-only query of `current_database()` and `public` regular table count; computes SHA-384 (`schemaSha384`) over embedded `sql/01..05`. Writes JSON plan to file or `stdout`. Exit `0`. |
| `apply` | `fsusblog-cli apply <PLAN.json>` | `FSUSBLOG_DB` | Verifies plan `schemaSha384` and target DB name; acquires `pg_try_advisory_xact_lock(4815262471654073021)`; refuses non-empty `public` schema; applies embedded `sql/01..05` (**195 tables**), inserts `public.v2_schema (true, 1)`, seeds built-in `default-sensitive` and `default-ad` moderation dictionaries into `v1_filter_dictionary` / `v1_filter_dictionary_version`, commits, and runs `verify_current_schema`. Prints `{"applied":true,"schemaVersion":1,"tableCount":<n>}`. Exit `0` (or `1` on schema error). |
| `verify` | `fsusblog-cli verify` | `FSUSBLOG_DB` | Read-only `REPEATABLE READ` `verify_current_schema(article_summary=true, document_exports=false, admin_identity=true)`. Prints `{"ok","tableCount","webpMedia","rootCommentPowInstalled","authorTextRebuildInstalled","errors"}`. Exit `0` if `ok`, else `1`. |
| `inventory` | `fsusblog-cli inventory [--counts]` | `FSUSBLOG_DB` | Lists all `public` regular tables alphabetically; with `--counts` executes `SELECT COUNT(*)` per table. Prints JSON. Exit `0`. |
| `media-webp` | `fsusblog-cli media-webp schema` | `FSUSBLOG_DB` | Alters CHECK constraints on `private_media`, `private_media_upload`, and `article_publication_media` to `CHECK (format BETWEEN 1 AND 3)`. Prints `{"webpMediaEnabled":true}`. Exit `0`. |

### 2.2 Offline Identity & Break-Glass Administration

| Command | Syntax | Required Env | Behavior, Tables/Files & Output |
| --- | --- | --- | --- |
| `admin-identity` | `fsusblog-cli admin-identity <bootstrap\|promote\|demote\|rotate-passkey\|revoke-all\|disable> <HANDLE\|NAME>` | `FSUSBLOG_DB` | Transactional unified-account admin lifecycle touching `blog_user`, `user_session`, `admin_sign_in`, `login_ticket`, `passkey_*`, `mfa_*`, `site_recovery_*`, and `admin_identity_audit`. See detailed subcommand table below. |
| `operator` | `fsusblog-cli operator [--reader] <NAME>` | `FSUSBLOG_DB` | Upserts `blog_user` (`role='admin'` default, or `'user'` with `--reader`; `1..64 B`) and creates a 15-minute 43-char base64url `login_ticket`. Prints `{"userId","name","role","ticket","expiresAtUtc"}`. |
| `ticket` | `fsusblog-cli ticket <NAME>` | `FSUSBLOG_DB` | Equivalent to `operator --reader <NAME>`: ensures enabled user (`role='user'` if new) and issues a 15-minute `login_ticket`. |
| `revoke` | `fsusblog-cli revoke <NAME>` | `FSUSBLOG_DB` | Increments `blog_user.generation`, deletes all `user_session` (stamping `admin_sign_in.ended_at`) and `login_ticket` rows. Prints `{"userId","name","generation"}`. |

#### `admin-identity` Subcommands (All 6 Transactional)

- **`bootstrap <HANDLE>`** (`^[a-z][a-z0-9_.-]{0,63}$`): Upserts `blog_user` (`role='admin', enabled=true`), bumps `generation` if existing, clears all existing sessions/tickets/Passkeys/device PQ keys/MFA/recovery state, issues a **10-minute** `login_ticket` (`bootstrapToken`), audits `'bootstrap'`.
- **`promote <NAME>`** (`1..64 B`): Promotes existing enabled `role='user'` to `role='admin'`, bumps `generation`, retires active sessions/challenges/MFA flows, audits `'promote'`.
- **`demote <NAME>`**: Demotes existing enabled `role='admin'` to `role='user'`, bumps `generation`, retires sessions/challenges/MFA/recovery flows, audits `'demote'`.
- **`revoke-all <HANDLE>`**: Keeps `role='admin', enabled=true`, bumps `generation`, retires all active sessions/challenges/MFA/recovery flows, audits `'revoke-all'`.
- **`rotate-passkey <HANDLE>`**: Performs `revoke-all` plus deletes `passkey_credential`, `passkey_device_pq_*`, and `site_recovery_*`, issues a fresh **10-minute** `login_ticket`, audits `'rotate-passkey'`.
- **`disable <HANDLE>`**: Sets `enabled=false` (retaining `role='admin'`), bumps `generation`, deletes sessions, Passkeys, `passkey_device_pq_*`, TOTP MFA, recovery codes/keys, and flows, audits `'disable'`.

### 2.3 Content Integrity, Publication Proofs & Transparency Log

| Command | Syntax | Required / Optional Env | Behavior & Output |
| --- | --- | --- | --- |
| `publication-canonical` | `fsusblog-cli publication-canonical verify [PUBLICATION_ID]` | Req: `FSUSBLOG_DB` | Read-only recomputation of canonical SHA-384 across `article_publication` / `article_revision` / taxonomy vs. `article_publication_canonical` plus SHA-384 Merkle root. Prints JSON; exit `0` if `canonicalMismatched == 0`, else `1`. |
| `publication-transparency` | `fsusblog-cli publication-transparency <enable\|checkpoint-release\|checkpoint-daily\|checkpoint-daily-auto\|verify> [args...]` | See subcommands | Manages FIPS 204 ML-DSA-65 + offline FIPS 205 SLH-DSA-SHAKE-192s signing keys, append-only SHA-384 log verification, and dual-anchored daily Merkle checkpoints. See subcommand breakdown below. |
| `article-responsibility` | `fsusblog-cli article-responsibility record <ARTICLE_ID> <REVISION> <PARTY> <BASIS> <REFERENCE>` | Req: `FSUSBLOG_DB` | Upserts `article_revision_responsibility` (`recorded_by='fsusblog-cli'`) and, if published, `article_publication_responsibility`. Prints `{"snapshotId","articleId","revision","responsibleParty"}`. |

#### `publication-transparency` Subcommands

- **`enable [KEY_ID] [--key-out <PATH> | -o <PATH>] [--slh-key-out <PATH>]`**: Generates FIPS 204 **ML-DSA-65** keypair (default `KEY_ID = "key-v1"`) and optional FIPS 205 **SLH-DSA-SHAKE-192s** offline root anchor keypair. Optional `FSUSBLOG_DB` upserts `public.publication_proof_key` (`algorithm='ML_DSA_65'`, `spki_sha384`, `version=1`, 10-year validity); optional `--key-out` / `--slh-key-out` atomically writes `0600` key files (sealed in `EnvelopeV3` when `FSUSBLOG_MASTER_KEK_*` is set). Prints `integrityKeysJson` and key metadata.
- **`checkpoint-release | checkpoint-daily | checkpoint-daily-auto [ARCHIVE_DIR] [KEY_FILE]`**: Requires `FSUSBLOG_DB`; optional `FSUSBLOG_CHECKPOINT_ARCHIVE_PATH` (fallback `${FSUSBLOG_DATA_DIR:-data}/checkpoints`), `FSUSBLOG_SIGNING_KEY_PATH` (fallback `FSUSBLOG_SIGNING_PRIVATE_KEY_FILE`), `FSUSBLOG_PKCS11_*`, and `FSUSBLOG_SLH_SIGNING_KEY_PATH`. Computes SHA-384 Merkle root of `article_publication_transparency` up to `publication_transparency_head`; signs with ML-DSA-65 (via `PqSigningProvider`, supporting `0600` local key / `EnvelopeV3` / PKCS#11 v3.2 HSM) and, when `FSUSBLOG_SLH_SIGNING_KEY_PATH` is present, dual-anchors with SLH-DSA-SHAKE-192s. Atomically writes `head.json`, `latest.json`, and (for `checkpoint-daily*`) `daily-YYYY-MM-DD.json`. If no transparency entries exist, `checkpoint-daily-auto` prints `{"skipped":true,"reason":"no_transparency_entries"}` and exits `0` (the other two exit `1`).
- **`verify`**: Requires `FSUSBLOG_DB`. Walks `article_publication_transparency` verifying contiguous `seq` from `1`, `prev_sha384` chaining from 48 zero bytes, `entry_sha384` (`fsusblog:transparency-entry:v3`), and match with `publication_transparency_head`. Exit `0` if valid, else `1`.

### 2.4 Media, Community, Subscriptions, Extensions, Backup, Plugins & Migration

| Command | Syntax | Required / Optional Env | Behavior & Output |
| --- | --- | --- | --- |
| `article-public-media` | `fsusblog-cli article-public-media <verify\|rebuild>` | Req: `FSUSBLOG_DB`; Opt: `FSUSBLOG_DATA_DIR`, `FSUSBLOG_PRIVATE_MEDIA_ROOT`, `FSUSBLOG_PUBLIC_MEDIA_ROOT` | Verifies SHA-384 of every published file in `public-media` (`<= 32 MiB`, `O_NOFOLLOW`). `rebuild` restores missing/corrupt files from `private-media/<asset_id><ext>` after SHA-384 check. Exit `0` if clean or rebuilt, else `1`. |
| `comment` | `fsusblog-cli comment <handle\|policy\|moderate> [args...]` | Req: `FSUSBLOG_DB` | `handle <USER> <DISPLAY_NAME>` upserts `comment_public_handle`; `policy <ARTICLE_ID> <open\|closed>` toggles `comment_public_write`; `moderate <ARTICLE_ID> <COMMENT_ID> <approve\|reject\|hide> <REASON>` updates `comment.moderation_status` & appends `comment_moderation_log`. |
| `site-subscription` | `fsusblog-cli site-subscription issue-cancel <EMAIL> <CHANNEL:1\|2>` | Req: `FSUSBLOG_DB`, `FSUSBLOG_SUBSCRIPTION_HMAC_KEY_HEX` | Issues a 24-hour 96-hex cancel proof for the HMAC-SHA384-indexed active subscription (`1=RSS`, `2=Email`). |
| `notify` | `fsusblog-cli notify <ACCOUNT_UUID_OR_NAME> <SUBJECT> <BODY>` | Req: `FSUSBLOG_DB` | Creates a system `inbox_conversation` + `inbox_message` (`sender=2`), appends `inbox_event (kind=12)`, and emits `pg_notify('fsus_v2_inbox', account_id)`. |
| `extension` | `fsusblog-cli extension <init\|status\|trust\|activate\|deactivate\|quarantine\|release\|inspect-fstheme> [args...]` | Opt: `FSUSBLOG_EXTENSIONS_DIR` (fallback `${FSUSBLOG_DATA_DIR:-data}/extensions`), `FSUSBLOG_APPEARANCE_TRUST_KEYS`; no DB | Manages `<root>/registry.json` (`<= 4 MiB`, atomic write) and inspects `.fstheme`/`.fsfont` ZIP packages (`<= 128` entries, `16 MiB`), verifying bundled `signature.mldsa65` against the pinned ML-DSA-65 trust store (`fsus:appearance:v3`). |
| `backup` | `fsusblog-cli backup measure [--hold-snapshot]` | Req: `FSUSBLOG_DB`; Opt: `FSUSBLOG_DATA_DIR`, `FSUSBLOG_PRIVATE_MEDIA_ROOT` | Read-only `REPEATABLE READ` deterministic per-table row count & SHA-384 measurement + `manifestSha384` + private media file/byte stats + optional `pg_export_snapshot()` ID. |
| `platform-plugin` | `fsusblog-cli platform-plugin [render <ID> [MARKDOWN_FILE] \| <REQUEST.json>]` | Opt: `FSUSBLOG_PLATFORM_PLUGIN_ROOT` (default `"data/plugins"`) | Runs deterministic JS `markdown.render.before` via OS-sandboxed `build/bin/fsusblog-plugin-worker` (fallback: in-process `js::execute_pure_plugin_stdio`). Writes raw transformed Markdown to `stdout`. Exit `0` ok, `2` plugin reject, `1` error. |
| `migrate-legacy` | `fsusblog-cli migrate-legacy <sqlite\|mysql\|pg> <SOURCE> [--dry-run] [--source-tz-offset=±HH:MM]` | Req: `FSUSBLOG_DB` (except `--dry-run`) | Zero-dependency legacy V1 importer (built-in SQLite3 reader, MySQL v10 client, native PG client) preserving historical UTC timestamps (`--source-tz-offset` defaults to `+00:00` for naive timestamps). See [PostgreSQL Operations and Legacy Migration](../migration.md). |

## 3. `fsusblog-plugin-worker` Stdio & OS Sandbox Contract

Entrypoint: `src/cli_worker/plugin_worker_main.cpp`.

- **Invocation**: Launched by `fsusblog-cli platform-plugin` and `fsusblog-server` (`POST /api/v2/authoring/draft/{id}/plugin-preview.md`) from `build/bin/fsusblog-plugin-worker` with zero CLI arguments and an empty environment (`env = {}`). If absent, timed out, or non-zero exit, callers fall back to in-process `fsus::js::execute_pure_plugin_stdio`.
- **Input (`stdin`)**: Raw unframed UTF-8 JSON object (`<= 2,232,320 B` in worker), `max_depth = 4`, duplicate keys rejected, requiring **exactly 4 keys**: `id` (`1..128 B`), `source` (`<= 64 KiB`), `markdown` (`<= 1 MiB`), and `timeoutMs` (`1..250 ms`, callers pass `200`).
- **Output (`stdout`)**: Raw unframed UTF-8 transformed Markdown (`<= 1 MiB`, valid UTF-8, no NUL bytes; subprocess host caps stdout at `2 MiB`; HTTP preview additionally truncates safely to `16,384 B`).
- **Exit Codes**: `0` success; `1` stdin cap exceeded; `2` JSON/schema/contract/runtime/timeout rejection.
- **OS Sandbox (`sys::run_sandboxed_subprocess`)**:
  - Limits: `deny_network = true`, `deny_host_files = true`, `RLIMIT_CPU = 3 s`, `RLIMIT_FSIZE = 32 MiB`, `RLIMIT_NOFILE = 64`, `RLIMIT_AS = 128 MiB` (Linux), wall timeout `4000 ms` (`SIGKILL`).
  - **macOS**: `/usr/bin/sandbox-exec` Seatbelt profile denying all network, all host writes except `/dev/null`, and sensitive `/etc` reads.
  - **Linux**: `setrlimit` + `prctl(PR_SET_NO_NEW_PRIVS, 1)` + `/usr/bin/bwrap --unshare-net --die-with-parent --new-session` when `bwrap` is present.
