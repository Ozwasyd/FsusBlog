# Changelog

> **Role**: Release history and notable changes
> **Audience**: Operators, maintainers, and contributors
> **Authority**: Current readiness and remaining release-exit gates are tracked in [Release Readiness Matrix](docs/releases/readiness.md).

All notable changes to FsusBlogV3 are documented in this file.

## [Unreleased]

## [1.0.1]

- Bundled the production web frontend built with the stable `@ozwasyd/fsusui@2.0.1` release, including its native Markdown WebAssembly assets.

## [1.0.0]

The first stable FsusBlogV3 release brings the V2 publishing platform and V1-Fusion extensions together in a native PostgreSQL 18 deployment. See the [deployment guide](deploy/README.md) for setup and the [migration guide](docs/migration.md) for importing historical V1 data.

The Ubuntu 24.04 archives use the distribution's C++ runtime packages `libc++1-19`, `libc++abi1-19`, and `libunwind-19`.

### Architecture & Native C++23 Runtime

- Built FsusBlogV3 with zero third-party C++ dependencies using C++23 Named Modules (`import std;`), Clang and `libc++`. The build produces `fsusblog-server`, `fsusblog-cli`, and `fsusblog-plugin-worker`.
- Implemented native, zero-dependency cryptography (`fsus.crypto`, `fsus.v1_crypto`), deterministic JS (`fsus.js`) and Lua 5.4 subset (`fsus.lua`) sandboxes, strict RFC 8259 JSON (`fsus.json`), DEFLATE/Gzip/Zlib/ZIP (`fsus.zip`), PNG/JPEG/static-VP8L-WebP image normalization (`fsus.image`), Markdown analyzer/renderer (`fsus.markdown`), and RESP2/RESP3 Redis client + L1/L2 cache (`fsus.redis`).
- Embedded the SQL schema, JSON contracts, Unicode case-folding data, and PDF helper assets into `fsus.resources`.

### Native Network Transport (HTTP/1.1, WebSocket, HTTP/2, HTTP/3)

- Integrated shared-port HTTP/1.1 + RFC 6455 WebSocket + native `h2c` prior knowledge directly into multi-reactor `kqueue`/`epoll` loops with HPACK, CVE-2023-44487 rapid-reset & control-flood hardening, and paced revocable `sendfile` streaming (retiring `FSUSBLOG_H2_LOOPBACK_PORT` fail-closed).
- Added closed-loop adaptive transport (`FSUSBLOG_ADAPTIVE_TRANSPORT=1`) driven by `ServerPressureLevel` (`Normal`/`Elevated`/`High`) with hysteresis, HTTP/2 BDP receive-window auto-tuning, dynamic outbound DATA framing, ACK-fenced `SETTINGS_MAX_CONCURRENT_STREAMS` throttling, and adaptive keep-alive deadlines.
- Implemented native HTTP/3 with QUIC v1, TLS 1.3 and QPACK. The native TLS engines support hybrid `X25519MLKEM768`, pure `ML-KEM-768` and ML-DSA-65 certificates. Mutating requests carrying `Early-Data: 1` receive `425 Too Early`.

### Concurrency, Snapshots, and PostgreSQL 18 Engine

- Built wait-free striped RCU (`WaitFreeStripedRcu<T, 64, 128>`) with off-reactor reclamation for immutable `PublicSnapshot` and `HotArticlesProjection`, Vyukov wait-free MPSC reactor queues, three isolated worker lanes (`general_work`, `cold_work`, `bulk_export_work`), and parked deferred continuations.
- Implemented incremental snapshot body loading (omitting unchanged bodies within `REPEATABLE READ` pipelines), Tier-1 article prewarm (1,200 newest) + Tier-2 16-shard `ColdArticleCache` SingleFlight, and coalesced background snapshot refreshes.
- Built a native PostgreSQL 18 wire client with PQ-TLS 1.3 and `SCRAM-SHA-256-PLUS`, prepared binary results, full-duplex pipelining, binary `COPY`, and `LISTEN`/`NOTIFY`. The server uses a four-class connection pool, an exclusive advisory lease, and fenced publication transactions.

### V2 + V1-Fusion Domains & Unified Identity

- Consolidated unified account/Passkey/session architecture in `sql/01-core.sql` (`blog_user.role`, `passkey_credential`, `user_session`, `admin_sign_in`, single session cookie `__Host-FsusSession` / `fsus-v2-session`, `X-Fsus-Admin-Permission-Session`, 15-action 45 s Passkey Step-Up across 11 tables, TOTP MFA, Recovery Key, persistent session refresh, and offline `admin-identity bootstrap|promote|demote|rotate-passkey|revoke-all|disable`).
- Delivered V2 authoring, properties, saved views, Canvas, private and public media, exports including sandboxed WeasyPrint PDF, three search modes, comments with dual-control appeals, inbox WebSocket wake, and subscriptions. Publication proofs use ML-DSA-65 and daily Merkle checkpoints support an additional SLH-DSA-SHAKE-192s signature.
- Added post-quantum anonymous comments with ML-DSA-65 and a timed mix pool, regional moderation, pre-route WAF and challenge providers, signed audit logs, Redis invalidation, RUM and OTLP observability, a deployment fence, sandboxed JS and Lua plugins, signed appearance packages, Article Vault, and sandboxed ahead-of-time rendering.
- Added offline schema administration, backup measurement, and historical V1 import from SQLite3, MySQL, and PostgreSQL to `fsusblog-cli`.

### Web Frontend & Documentation System

- Added the Vue 3.5 and TypeScript frontend under `web/` with `@ozwasyd/fsusui@2.0.1-preview.2`, AEDS v2 contracts, and a freestanding post-quantum Wasm module.
- Established the English 3-tier documentation system under `docs/`, calibrated `deploy/README.md`, retired chronological logs from `deploy/`, implemented automated parity checking (`tools/check-docs.py`), and integrated the documentation gate into `.github/workflows/ci.yml`.
