# AGENTS.md: FsusBlogV3

FsusBlogV3 is a zero-dependency, deployment-oriented content platform built on **pure C++23 Named Modules** (`import std;`, Clang 19 Linux / Clang 20+ macOS + `libc++`), hand-written ARM64/x86_64 assembly, freestanding `wasm32 -msimd128` kernels, native **PostgreSQL 18** v3 wire storage, and a **Vue 3 / TypeScript** frontend (`web/`) consuming `@ozwasyd/fsusui@2.0.2`. It fuses V2 (`sql/01..04`) and V1-Fusion (`sql/05-v1-fusion.sql`) into three binaries (`fsusblog-server`, `fsusblog-cli`, `fsusblog-plugin-worker`). Prefer Chinese in conversation with the user; keep all repository documentation, code identifiers, paths, and commands in English.

## Scope, RC Posture, and Git Workflow

- Check `git status` before editing. Respect existing working-tree changes; never overwrite, revert, reformat, or commit unrelated files. Review or planning requests do not automatically authorize implementation.
- Close the loop within the requested scope: implement, verify, fix regressions introduced here, and update matching active docs. Do not invent process for small edits. Treat sibling `../FsusBlogV1`, `../FsusBlogV2`, and `../FsusUI` strictly as read-only references.
- **Release Candidate compatibility posture**: Treat `sql/01..05*.sql`, `sql/optional/`, and persisted/wire contracts (`AEDS v2`, `EnvelopeV3`, `FSPK`, `FBP1`) as release-candidate frozen contracts. Evaluate backwards compatibility before altering persisted schemas or wire layouts, never break existing database layouts casually, refresh embedded resources (`python3 tools/embed_resources.py`), and verify upgrades via `python3 tools/ops-rehearse-v2-upgrade.py` plus `fsusblog-cli plan`/`apply`/`verify`. Retain `fsusblog-cli migrate-legacy` strictly for historical V1 SQLite3/MySQL/PostgreSQL imports.
- **Autonomous branch-and-PR workflow**: Never commit or push directly to `main`. Sync with `origin/main` and branch (`fix/...`, `feat/...`, `perf/...`, `docs/...`, `chore/...`), create atomic verified commits, push to `origin`, and open a PR via `gh`. Wait until all four required CI checks (`static`, `web`, `linux-x86_64`, `macos-arm64`) pass green before squash-merging, deleting the branch, and fast-forwarding local `main`. Never force-push, rewrite published history, or merge with failing/incomplete checks.

## Load Context on Demand

Read only the entry points, sources, and tests relevant to the current task. Do not reread unchanged context or scan sibling repositories unless explicitly needed.

| Task involves | Entry point |
| --- | --- |
| Build, C++23 modules, ASM, `wasm32` kernels | [`README.md`](README.md), [`docs/architecture/modules-and-build.md`](docs/architecture/modules-and-build.md), [`tools/build.py`](tools/build.py), [`tools/build_wasm.py`](tools/build_wasm.py) |
| Architecture, background workers, startup, config | [`docs/architecture/overview.md`](docs/architecture/overview.md), [`docs/reference/configuration.md`](docs/reference/configuration.md) |
| Native PQ-TLS 1.3, HTTP/1.1, WS, HTTP/2, HTTP/3/QUIC | [`docs/architecture/native-http2.md`](docs/architecture/native-http2.md), [`docs/architecture/native-http3.md`](docs/architecture/native-http3.md) |
| Concurrency, RCU `PublicSnapshot`, `ColdArticleCache` | [`docs/architecture/concurrency-and-snapshots.md`](docs/architecture/concurrency-and-snapshots.md) |
| PostgreSQL 18 wire engine, pool, lease, scheduler | [`docs/architecture/pg-wire-and-scheduler.md`](docs/architecture/pg-wire-and-scheduler.md), [`docs/publication-lease.md`](docs/publication-lease.md) |
| AEDS v2 wire protocol, POD, code generation | [`docs/protocol.md`](docs/protocol.md), [`contracts/wire.schema.json`](contracts/wire.schema.json), [`tools/generate_wire.py`](tools/generate_wire.py) |
| PostgreSQL schema, `fsusblog-cli`, backup, upgrades | [`docs/migration.md`](docs/migration.md), [`docs/reference/cli.md`](docs/reference/cli.md), [`docs/reference/schema.md`](docs/reference/schema.md) |
| Routes, headers, product contracts, search | [`docs/reference/api-and-routes.md`](docs/reference/api-and-routes.md), [`docs/index.md`](docs/index.md), [`docs/product/search-engine.md`](docs/product/search-engine.md) |
| Web frontend, `@ozwasyd/fsusui`, Wasm, SFC AOT | [`docs/fsusui.md`](docs/fsusui.md), [`docs/web-validation.md`](docs/web-validation.md), [`docs/architecture/vue-sfc-artifacts.md`](docs/architecture/vue-sfc-artifacts.md) |
| Deployment, CI, release readiness, tests, docs policy | [`deploy/README.md`](deploy/README.md), [`docs/development/ci.md`](docs/development/ci.md), [`docs/releases/readiness.md`](docs/releases/readiness.md), [`docs/development/testing-and-benchmarks.md`](docs/development/testing-and-benchmarks.md), [`docs/development/documentation-policy.md`](docs/development/documentation-policy.md) |

## Technical Boundaries That Must Not Be Bypassed

- **Zero external C/C++ runtime deps & portable native ASM**: `src/` compiles strictly as C++23 Named Modules (`import std;`), OS syscalls, and `src/core/asm/{arm64,x86_64}/*.S` (never link OpenSSL, BoringSSL, libpq, ngtcp2, hiredis, sqlite3, mysqlclient, zlib, QuickJS, or C Lua). Preserve `--portable` fallback paths, never clobber Apple-reserved `x18`, keep `.note.GNU-stack` on Linux ELF, and maintain zero warnings across Clang 19 (Linux) and Clang 20+ (macOS).
- **Never hand-edit generated outputs**: Regenerate C++ wire via `contracts/wire.schema.json` -> `python3 tools/generate_wire.py` (keeping domain-split `web/contracts/wire-*.generated.ts` and `wire.generated.ts` aligned); embedded assets via `python3 tools/embed_resources.py`; freestanding `wasm32` PQC/Backdrop kernels (sharing `wasm/backdrop_kernel.hpp` with native `src/core/backdrop_kernel.cpp`) via `python3 tools/build_wasm.py`; SIMD128 Wasm accelerators via `python3 tools/generate_web_wasm.py`; and Vue SFC AOT artifacts via `pnpm --dir web run build:sfc` (`check:sfc`).
- **AEDS v2 binary protocol**: Business endpoints use AEDS v2 frames (`application/octet-stream`); V1-Fusion endpoints wrap strict JSON inside AEDS `FrameType::EmptySuccess` envelopes ([`docs/protocol.md`](docs/protocol.md)). Never add unframed JSON fallbacks on V2 AEDS routes.
- **Online Server vs. Offline CLI isolation**: `fsusblog-server` assumes a DML-only PG 18 role and runs fail-closed read-only schema admission (`pg::verify_current_schema`) at startup; never mutate schema or grant break-glass roles over HTTP. All DDL (`plan`/`apply`/`verify`), secrets, `admin-identity`, checkpoints, backups, and `migrate-legacy` stay strictly in `src/cli_worker/`.
- **Full-chain PQC & bank-grade security invariants**: Preserve FIPS 203/204/205, `EnvelopeV3`, FIPS 140-3 POST, constant-time/no-secret-branch (`dudect`) and `sec::secure_zero` hygiene, `dlopen` PKCS#11 v3.2, PQ-TLS 1.3 (`X25519MLKEM768` + PG18 `SCRAM-SHA-256-PLUS`), single-origin `FSUSBLOG_PUBLIC_ORIGIN` (`FSUSBLOG_ADMIN_ENABLED=false` -> `404`), strict CSP, RFC 8470 `Early-Data: 1` (`425` on mutations), unified Passkey/session + `X-Fsus-Admin-Permission-Session`, 15-action 45 s Step-Up, Scoped PoW, dual-control appeals, ZK anonymous credential rejection (`400`), and OS-sandboxed subprocesses (`sandbox-exec`/`bwrap`). Never weaken security for tests.
- **Low-latency & bit-exact performance guardrails**: Never put blocking I/O, mutex contention, heavy hashing, or `try-catch` on Reactor I/O or hot public routes (use RCU snapshots, lock-free rings, and `work::Pool`/`tls_handshake_work`). Preserve bit-exact deterministic hashes (`Gzip`/`FSPK` SHA-256, `FBP1` SHA-384) and validate performance edits with before/after benchmarks showing no regression.
- **Frontend `@ozwasyd/fsusui@2.0.2` & visual acceptance**: Consume `@ozwasyd/fsusui` solely via documented ESM exports and `--fsus-*` tokens; never mask upstream defects with private overrides or forged tokens. Observable UI changes require real 4-quadrant Playwright visual review ([`docs/web-validation.md`](docs/web-validation.md)).
- **Active documentation parity**: Keep all repo docs in English under [`docs/development/documentation-policy.md`](docs/development/documentation-policy.md); sync active docs and pass `python3 tools/check-docs.py` on env/module/CLI/SQL/route/contract changes. Never commit `.DS_Store`, link `build/` or `artifacts/`, or dump benchmark diaries into active docs.

## Risk-Tiered Verification and Delivery

Run checks proportional to blast radius before committing; always use isolated disposable PostgreSQL 18 clusters and directories with guaranteed cleanup (never target V1 or production data). Never weaken tests or thresholds, and never cite static/compile checks as runtime or visual acceptance.

- **C++23 / ASM / `contracts/` / `sql/`**: Regenerate affected outputs -> local loop `python3 tools/test.py fast` (or `--filter`) -> pre-PR gate `python3 tools/test.py ci --clean` (widen to `full --clean` for concurrency, HTTP/2, HTTP/3, exports, or PG scheduling; run `python3 tools/ops-rehearse-v2-upgrade.py` for schema/upgrade compatibility; run `./tools/ops-verify-release.sh` for frozen RC verification; run `python3 tools/test.py bench --suite micro,pg-explain,http-protocols,mixed-arrivals` for perf edits).
- **`wasm/` / `web/`**: Regenerate Wasm/SFC outputs when touched -> `python3 tools/test.py web` (`vue-tsc`, Vite + SFC build, 4-quadrant Playwright smoke) + visual review per [`docs/web-validation.md`](docs/web-validation.md).
- **Docs / config / CI / governance**: `python3 tools/test.py static` (docs, wire, resources, Wasm parity + `tests/support` unit tests).

On delivery, concisely report what changed, exact verification commands and results, any environment-gated/un-run checks, and (for PRs) the PR URL, CI status, and merged commit SHA.

## Maintaining This File

Add only durable technical or workflow decision boundaries that code and tooling cannot express directly, paired with a link to the authoritative document. Do not copy command catalogs, table lists, numeric tuning tables, or temporary task state into this file.
