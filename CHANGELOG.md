# Changelog

> **Role**: Release history and notable changes
> **Audience**: Operators, maintainers, and contributors
> **Authority**: Current readiness and remaining release-exit gates are tracked in [Release Readiness Matrix](docs/releases/readiness.md).

All notable changes to FsusBlogV3 are documented in this file. The repository is currently in pre-release development (`Unreleased`).

## [Unreleased]

### Architecture & Native C++23 Runtime

- Built FsusBlogV3 as 32 zero-dependency C++23 Named Modules (`import std;`) compiled via `tools/build.py` (Clang 19/20 + `libc++` + ThinLTO + optional PGO) producing `fsusblog-server`, `fsusblog-cli`, and `fsusblog-plugin-worker`.
- Implemented native, zero-dependency cryptography (`fsus.crypto`, `fsus.v1_crypto`), deterministic JS (`fsus.js`) and Lua 5.4 subset (`fsus.lua`) sandboxes, strict RFC 8259 JSON (`fsus.json`), DEFLATE/Gzip/Zlib/ZIP (`fsus.zip`), PNG/JPEG/static-VP8L-WebP image normalization (`fsus.image`), Markdown analyzer/renderer (`fsus.markdown`), and RESP2/RESP3 Redis client + L1/L2 cache (`fsus.redis`).
- Embedded 14 SQL, contract JSON, Unicode 17 `CaseFolding.txt`, and PDF helper assets into `fsus.resources` (`tools/embed_resources.py`).

### Native Network Transport (HTTP/1.1, WebSocket, HTTP/2, HTTP/3)

- Integrated shared-port HTTP/1.1 + RFC 6455 WebSocket + native `h2c` prior knowledge directly into multi-reactor `kqueue`/`epoll` loops with HPACK, CVE-2023-44487 rapid-reset & control-flood hardening, and paced revocable `sendfile` streaming (retiring `FSUSBLOG_H2_LOOPBACK_PORT` fail-closed).
- Added closed-loop adaptive transport (`FSUSBLOG_ADAPTIVE_TRANSPORT=1`) driven by `ServerPressureLevel` (`Normal`/`Elevated`/`High`) with hysteresis, HTTP/2 BDP receive-window auto-tuning, dynamic outbound DATA framing, ACK-fenced `SETTINGS_MAX_CONCURRENT_STREAMS` throttling, and adaptive keep-alive deadlines.
- Implemented a zero-dependency native HTTP/3 engine (`QUIC v1` RFC 9000/9001/9002 + `TLS 1.3` ECDSA P-256/Ed25519 + X25519/P-256 ECDHE + `HelloRetryRequest` for PQ ClientHellos + stateless `QPACK` RFC 9204), dedicated UDP reactor, `Alt-Svc` advertisement, uniform RFC 8470 `Early-Data: 1` -> `425 Too Early` rejection, and `ngtcp2`/`nghttp3` `curl --http3-only` interop tests.

### Concurrency, Snapshots, and PostgreSQL 18 Engine

- Built wait-free striped RCU (`WaitFreeStripedRcu<T, 64, 128>`) with off-reactor reclamation for immutable `PublicSnapshot` and `HotArticlesProjection`, Vyukov wait-free MPSC reactor queues, three isolated worker lanes (`general_work`, `cold_work`, `bulk_export_work`), and parked deferred continuations.
- Implemented incremental snapshot body loading (omitting unchanged bodies within `REPEATABLE READ` pipelines), Tier-1 article prewarm (1,200 newest) + Tier-2 16-shard `ColdArticleCache` SingleFlight, and coalesced background snapshot refreshes.
- Built a native PostgreSQL 18 v3 wire protocol client with `SCRAM-SHA-256`, zero-RTT `PGC_USERSET` startup, 32 B SBO values, prepared binary results, full-duplex pipelining (> 16 KiB), binary `COPY`, `LISTEN`/`NOTIFY`, 4-class `PgPool` bulkheads, exclusive advisory lease with 1-RTT protected transaction fencing, and lock-free stepped async SQL (`PgQueryScheduler`).

### V2 + V1-Fusion Domains & Unified Identity

- Consolidated unified account/Passkey/session architecture in `sql/01-core.sql` (`blog_user.role`, `passkey_credential`, `user_session`, `admin_sign_in`, single session cookie `__Host-FsusSession` / `fsus-v2-session`, `X-Fsus-Admin-Permission-Session`, 15-action 45 s Passkey Step-Up across 11 tables, TOTP MFA, Recovery Key, persistent session refresh, and offline `admin-identity bootstrap|promote|demote|rotate-passkey|revoke-all|disable`).
- Delivered full V2 authoring, 8-type properties, saved views, 10k-node Canvas, private/public media, multi-format exports (including sandboxed WeasyPrint PDF + fallback generator), 3-mode search (server BM25+WAND, local FSPK v4 + FSPT v4 deltas, disk-spooled wide corpus), comments + dual-control appeals + inbox/WebSocket wake, subscriptions, ECDSA P-256 publication proofs & daily Merkle checkpoints, and signed `.fstheme`/`.fsfont` appearance.
- Added strictly additive V1-Fusion extensions (`sql/05-v1-fusion.sql`, 33 tables): ZK anonymous comments (`comment_v5` BN254 Groth16 + RFC 9474 Blind RSA + Ed25519 self-management), Aho-Corasick + logistic anti-spam + regional legal moderation, pre-route WAF shield + 8 security challenge providers + hash-chained audit logs, cluster/Redis L2/RUM/OTLP/Blue-Green deployment fence, online JS+Lua plugins (29 hooks, 17 capabilities), theme/font/customization registries, Article Vault watcher, and sandboxed AOT SSR.
- Implemented offline `fsusblog-cli` (21 commands) including zero-dependency `migrate-legacy` for SQLite3, MySQL, and PostgreSQL sources.

### Web Frontend & Documentation System

- Added Vue 3.5 / TypeScript frontend (`web/src/Web/`) consuming `@ozwasyd/fsusui@2.0.0` (bundled native Wasm verified fail-closed in `vite.config.ts`) and TypeScript contracts (`web/src/Contracts/`, including 6 `v3-*.ts` V1-Fusion modules).
- Established the English 3-tier documentation system under `docs/`, calibrated `deploy/README.md`, retired chronological logs from `deploy/`, implemented automated parity checking (`tools/check-docs.py`), and integrated the documentation gate into `.github/workflows/ci.yml`.
