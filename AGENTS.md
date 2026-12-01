# AGENTS.md: FsusBlogV3

FsusBlogV3 is a zero-dependency, deployment-oriented content platform built on **pure C++23 Named Modules** (`import std;`, Clang 19/20 + `libc++`), **PostgreSQL 18** (native v3 wire engine), and a **Vue 3 / TypeScript** frontend (`web/`) consuming `@ozwasyd/fsusui@2.0.0`. It fuses FsusBlog V2 (`sql/01..04`) and FsusBlog V1-Fusion (`sql/05-v1-fusion.sql`) into three native binaries (`fsusblog-server`, `fsusblog-cli`, `fsusblog-plugin-worker`). Prefer Chinese in conversation with the user; keep all repository documentation, code identifiers, paths, and commands in English.

## Scope, Development Posture, and Git Workflow

- Check `git status` before editing. Respect existing working-tree changes; never overwrite, revert, reformat, or commit unrelated files. Review or planning requests do not automatically authorize implementation.
- Close the loop within the requested scope: implement, verify, fix regressions introduced here, and update matching active documents. Do not invent process for small edits.
- **Pre-release development posture**: FsusBlogV3 is in pre-release rapid iteration with no online production schema-migration obligation. Evolve the authoritative schema directly in `sql/01..05*.sql` and `sql/optional/`, refresh embedded resources with `python3 tools/embed_resources.py`, and rebuild disposable databases via `fsusblog-cli plan` and `apply`. Retain `fsusblog-cli migrate-legacy` strictly for importing historical V1 SQLite3/MySQL/PostgreSQL data; do not add dev-era incremental single-table SQL patch commands. Treat sibling `../FsusBlog`, `../FsusBlogV1`, and `../FsusUI` strictly as read-only references.
- **Branch-and-PR delivery workflow**: Never commit or push directly to `main`. Before editing on a clean tree, sync with `origin/main` and create a task-scoped branch (`fix/...`, `feat/...`, `docs/...`, `chore/...`). After completing and verifying each distinct phase, stage only task files, create atomic commits (every commit builds and passes its verification tier), push to `origin`, and open a Pull Request against `main` (prefer `gh`). Wait until all required GitHub Actions CI checks (`linux-x86_64`, `macos-arm64`, `docs`) pass green before merging, deleting the merged branch, and fast-forwarding local `main`. Never force-push, rewrite published history, or merge with failing/incomplete CI checks.

## Load Context on Demand

Read only the entry points, source files, and tests relevant to the current task. Do not reread unchanged context or scan sibling repositories unless explicitly needed.

| Task involves | Entry point |
| --- | --- |
| Build, C++23 module DAG, zero-dep engines | [`README.md`](README.md), [`docs/architecture/modules-and-build.md`](docs/architecture/modules-and-build.md), [`tools/build.py`](tools/build.py) |
| Architecture, background workers, startup | [`docs/architecture/overview.md`](docs/architecture/overview.md), [`docs/reference/configuration.md`](docs/reference/configuration.md) |
| Native HTTP/1.1, WS, HTTP/2 (`h2c`), HTTP/3/QUIC | [`docs/architecture/native-http2.md`](docs/architecture/native-http2.md), [`docs/architecture/native-http3.md`](docs/architecture/native-http3.md) |
| Concurrency, RCU `PublicSnapshot`, `ColdArticleCache` | [`docs/architecture/concurrency-and-snapshots.md`](docs/architecture/concurrency-and-snapshots.md) |
| PostgreSQL 18 wire engine, pool, lease, scheduler | [`docs/architecture/pg-wire-and-scheduler.md`](docs/architecture/pg-wire-and-scheduler.md), [`docs/publication-lease.md`](docs/publication-lease.md) |
| AEDS v2 wire protocol, POD, code generation | [`docs/protocol.md`](docs/protocol.md), [`contracts/wire.schema.json`](contracts/wire.schema.json), [`tools/generate_wire.py`](tools/generate_wire.py) |
| PostgreSQL schema, `fsusblog-cli`, backup, V1 migration | [`docs/migration.md`](docs/migration.md), [`docs/reference/cli.md`](docs/reference/cli.md), [`docs/reference/schema.md`](docs/reference/schema.md) |
| Routes, headers, product domain contracts | [`docs/reference/api-and-routes.md`](docs/reference/api-and-routes.md), [`docs/index.md`](docs/index.md) |
| Web frontend, `@ozwasyd/fsusui`, `v3-*.ts` | [`docs/fsusui.md`](docs/fsusui.md), [`docs/web-validation.md`](docs/web-validation.md), [`web/src/Web/package.json`](web/src/Web/package.json) |
| Deployment, CI, tests, documentation policy | [`deploy/README.md`](deploy/README.md), [`docs/development/ci.md`](docs/development/ci.md), [`docs/development/testing-and-benchmarks.md`](docs/development/testing-and-benchmarks.md), [`docs/development/documentation-policy.md`](docs/development/documentation-policy.md) |

## Technical Boundaries That Must Not Be Bypassed

- **Zero external C/C++ runtime dependencies**: `src/` compiles strictly as C++23 Named Modules against `import std;` and OS POSIX/BSD/Linux syscalls. Do not link OpenSSL, BoringSSL, libpq, ngtcp2, hiredis, libsqlite3, libmysqlclient, zlib, QuickJS, or C Lua into `fsusblog-server`, `fsusblog-cli`, or `fsusblog-plugin-worker`.
- **Generated sources are never hand-edited**:
  - Wire schema edits go through `contracts/wire.schema.json` and `python3 tools/generate_wire.py` (producing `src/wire/wire_generated.cppm`); keep `web/src/Contracts/wire.schema.json` and `web/src/Contracts/wire.generated.ts` synchronized when wire contracts change.
  - Embedded SQL/JSON/Unicode/script assets go through `sql/`, `contracts/`, `data/` and `python3 tools/embed_resources.py` (producing `src/base/resources.cppm` and `src/base/resources.cpp`).
- **AEDS v2 binary protocol**: Business endpoints use AEDS v2 frames (`application/octet-stream`); V1-Fusion endpoints wrap strict JSON inside AEDS `FrameType::EmptySuccess` envelopes (see [`docs/protocol.md`](docs/protocol.md)). Never introduce unframed JSON fallbacks on V2 AEDS endpoints.
- **Online Server vs. Offline CLI isolation**: `fsusblog-server` assumes a DML-only PostgreSQL 18 role and runs read-only schema admission (`pg::verify_current_schema`) fail-closed at startup; it must never mutate schema on startup or expose break-glass role grants over HTTP. DDL (`plan`/`apply`/`verify`), secret generation (`init-secrets`), admin break-glass (`admin-identity`), daily Merkle checkpoints, backup measurement, and `migrate-legacy` stay strictly in `src/cli_worker/`.
- **Fail-closed security invariants**: Preserve single-origin canonical enforcement (`FSUSBLOG_PUBLIC_ORIGIN`, with `FSUSBLOG_ADMIN_ENABLED=false` returning `404`), strict CSP and RFC 8470 `Early-Data: 1` rejection (`425 Too Early` on mutations), unified account/Passkey/session architecture (`blog_user.role`, `passkey_credential`, `user_session`, `__Host-FsusSession` / `fsus-v2-session`), `X-Fsus-Admin-Permission-Session` binding, 15-action one-time Passkey Step-Up (45 s proof), Scoped PoW (with admin exemption and frozen `author`/`admin` badges), dual-control comment appeal enforcement, credential rejection (`Cookie`/`Authorization` -> `400`) on ZK anonymous comment routes, and OS-sandboxed subprocess boundaries (`sandbox-exec` / `rlimit` + `PR_SET_NO_NEW_PRIVS` + `bwrap`). Never weaken security checks for test convenience.
- **Active documentation parity**: Repository documentation is written in English under the 3-tier structure in [`docs/development/documentation-policy.md`](docs/development/documentation-policy.md). Whenever environment variables, C++23 modules, CLI commands, SQL files, routes, or public contracts change, update the matching active documents and run `python3 tools/check-docs.py`. Never commit `.DS_Store`, link gitignored `build/` or `artifacts/` paths, or dump chronological benchmark/optimization logs into active contract docs.

## Risk-Tiered Verification and Delivery

Run checks proportional to the blast radius before committing:

- **C++23 / `src/` / `contracts/` / `sql/` changes**:
  - Regenerate when applicable: `python3 tools/generate_wire.py` and `python3 tools/embed_resources.py`.
  - Clean or incremental release build + 42 native self-tests: `python3 tools/build.py --run-selftest --pg-bench` (use `--clean` before release/PR submission).
  - Isolated vanilla PostgreSQL 18 EXPLAIN & wire benchmark: `python3 tools/bench_pg18.py`.
  - Isolated PostgreSQL 18 full V1+V2+V3 E2E suite: `python3 tools/verify_pg18_e2e.py` (widen with opt-in `FSUSBLOG_E2E_*` / `FSUSBLOG_PGBENCH_*` probes when touching concurrency, HTTP/2, HTTP/3, exports, or PG scheduling).
- **Frontend / `web/` changes**: `pnpm --dir web/src/Web typecheck && pnpm --dir web/src/Web build`, plus real rendered browser verification across desktop + mobile and light + dark themes per [`docs/web-validation.md`](docs/web-validation.md).
- **Docs / configuration / CI / governance changes**: `python3 tools/check-docs.py`.

Always run PostgreSQL and browser checks against isolated, disposable databases and directories with guaranteed cleanup; never target V1 or production data. Never weaken tests or thresholds to force a pass, and never claim compilation or static checks as runtime/E2E acceptance.

On delivery, concisely state what changed, exact local verification commands and results, any environment-gated or un-run checks, and (for PR workflows) the PR URL, CI status, and merged commit SHA.

## Maintaining This File

Add only durable technical or workflow decision boundaries that code and tooling cannot express directly, paired with a link to the authoritative document. Do not copy command catalogs, table lists, numeric tuning tables, or temporary task state into this file.
