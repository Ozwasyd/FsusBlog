# Changelog

> **Role**: Release history and notable changes
> **Audience**: Operators, maintainers, and contributors
> **Authority**: Current readiness and remaining release-exit gates are tracked in [Release Readiness Matrix](docs/releases/readiness.md).

All notable changes to FsusBlogV3 are documented in this file.

## [Unreleased]

### Changed

- **CI runners**: Required pull-request and `main` checks now use Linux ARM64 (`ubuntu-24.04-arm`) in place of macOS ARM64. Nightly full regression and the release-candidate workflow follow the same Linux x86_64 / Linux ARM64 matrix.
- **Linux kTLS TLS_TX**: After the userspace PQ-TLS 1.3 handshake, `FSUSBLOG_KTLS_TX=auto` attaches kernel `TLS_TX` when `TCP_ULP` `tls` is available so HTTPS and HTTP/2 writes, including HTTP/1.1 `sendfile`, encrypt in the kernel. Receive, macOS, and kernels without kTLS stay on the userspace record path.
- **Reactor micro-spin and MSG_ZEROCOPY**: A reactor with in-flight handshakes, worker replies, or file reads briefly rechecks completion queues before sleeping; idle reactors still sleep immediately. Linux `FSUSBLOG_MSG_ZEROCOPY=auto` sends HTTP/1.1 memory bodies of at least 64 KiB with `MSG_ZEROCOPY` on cleartext and `TLS_TX` sockets and holds the response until error-queue completion.

## [3.0.1]

### Fixes

- **Unified admin and bot exclusion for verified article reads**: `POST /api/v2/public/articles/{id}/{publication}/read/submit.aeds` now excludes active administrator sessions (`is_active_admin_request`) and automated bots/crawlers (`classify_user_agent(...).is_bot`) before touching `article_read_total`, `article_read_hour`, or `article_read_dwell`, keeping verified reads consistent with human-only per-article regional traffic (`site_traffic_article_region_daily`). Updated `web/contracts/article-read.ts` to submit with `credentials: 'same-origin'` (matching `sendPublicTrafficPageview`) and skipped SPA read-proof timers for active admin sessions in `web/src/article-read-proof.ts`.
- **Eliminated SPA traffic beacon race and public admin-chunk waterfall**: Extracted `sendPublicTrafficPageview` into a lightweight public-only module (`web/contracts/public-traffic-pageview.ts`), skipped failed/cancelled navigations in `web/src/spaTrafficBeacon.ts`, and installed `installSpaTrafficBeacon(router)` synchronously before `app.mount('#app')` in `web/src/main.ts` so fast clicks from `/` to `/article/:id` reliably record per-article views and regions without loading admin chunks on public pages.
- **Complete China provincial traffic region labels**: Added all 31 mainland China ISO 3166-2:CN subdivisions plus `CN-HK`, `CN-MO`, and `CN-TW` (34 codes total) across `web/src/views/trafficRegionCodes.ts`, `web/src/views/trafficFormatting.ts`, and `web/src/workspace-locales.json` (`zh-CN` and `en`).

## [3.0.0]

The v3.0.0 major release aligns the Git release line with FsusBlogV3, introduces the per-article piecewise waveform backdrop system (Formula + Sculpt Studio) powered by a unified freestanding C++23 / `wasm32` kernel, unifies UTC time storage and wire semantics, upgrades the frontend to `@ozwasyd/fsusui@2.0.2`, and delivers multi-wave full-stack native, PostgreSQL 18, transport, and WebAssembly performance improvements.

### Breaking Changes & Upgrade Path

- **PostgreSQL 18 schema changes (195 core + fusion tables, 197 with optional tables)**:
  - Added `public.article_revision_backdrop` and `public.article_publication_backdrop` in `sql/02-authoring.sql`.
  - Added `backdrop_sha384` (`bytea`, 48 bytes when non-null) and expanded `canonical_version IN (2, 3, 4)` on `public.article_publication_canonical` in `sql/01-core.sql`.
  - Renamed `day` to `day_utc` across all six daily traffic tables (`site_traffic_daily`, `site_traffic_daily_summary`, `site_traffic_path_daily`, `site_traffic_referrer_daily`, `site_traffic_client_daily`, `site_traffic_article_region_daily`) in `sql/04-operations.sql`.
  - `fsusblog-server` and `fsusblog-cli verify` enforce these tables and columns fail-closed at admission time. Existing `v1.0.0` / `v1.0.1` deployments must run the offline upgrade rehearsal and apply tool (`tools/ops-upgrade-v1-to-v3.py`, documented in [docs/migration.md](docs/migration.md#5-upgrading-from-v3-v100--v101-to-v300)) while the server is stopped; V2.1.0 upgrades use `tools/ops-rehearse-v2-upgrade.py`.
- **Wire protocol changes (`contracts/wire.schema.json`)**:
  - Bumped `PrivateMediaVersion` from `1` to `2` for unified UTC timestamps; deploy matching `bin/` and `web/dist/` bundles together and reload active authoring sessions after cutover.
  - Added `ArticleDetailV6` (`0x41524436`, 124-byte record carrying backdrop metadata; web decoder remains compatible with `ArticleDetailV5`), `ArticleBackdrop` (`33087`), `ArticleBackdropCommand` (`33088`), and `FBP1` (`0x31504246`) compact backdrop packs.

### Features & Frontend

- **Piecewise Waveform Backdrops & Sculpt Studio**: Added per-article deterministic piecewise waveform backdrops (`C^-1`/`C^0`/`C^2` Formula mode and direct-canvas Sculpt Studio with `push`/`pinch`/`fold`/`slice`/`ripple`/`void` tools, mirror symmetry, optical balance calibration, and zero-reflow Darkroom editing), backed by a single freestanding C++23 kernel (`wasm/backdrop_kernel.hpp`) compiled both natively (`fsus.backdrop_kernel`) and to freestanding `wasm32 -msimd128` (`web/src/authoring/backdrop/backdrop-kernel.wasm`) with bit-for-bit SHA-384 `FBP1` parity.
- **UTC Time Unification**: Unified UTC persistence, wire timestamps, legacy V1 timestamp conversion (`fsusblog-cli migrate-legacy --source-tz-offset`), and local browser display across all domains.
- **FsusUI 2.0.2 & Markdown**: Upgraded to `@ozwasyd/fsusui@2.0.2` with inline and nested LaTeX support, bounded per-page PoW worker concurrency, coalesced wide-search storage, and SIMD128 WebAssembly accelerators for FSPK search, PoW, AEDS CRC-16, and PQC.

### Native Runtime, Cryptography, Transport & PostgreSQL 18 Performance

- **ARM64 & x86_64 Cryptography & PQC Parity**: Added and fused hand-written ARM64 and x86_64 assembly kernels plus runtime-dispatched AVX2, AVX-512, VAES/VPCLMULQDQ, BMI2/ADX, and ARMv8.2-A FEAT_SHA3/FEAT_SHA512 paths across AES-GCM, AES-GCM-SIV/POLYVAL, CTR_DRBG, SHA-2, Keccak/SHAKE, ML-KEM-768, ML-DSA-65, SLH-DSA-SHAKE-192s, Curve25519/Ed25519, NIST P-256, Argon2id, and RSA while preserving `--portable` fallback paths and explicit CPUID initialization.
- **Transport & Reactors**: Added multi-core `SO_REUSEPORT` HTTP/3 reactors, async PQ-TLS 1.3 handshake pool, RFC 9438 CUBIC, multi-stage RFC 8899 DPLPMTUD, bulk ACK decimation, coalesced UDP GSO/GRO handling, zero-try-catch HTTP/2 reactor hot paths, compact response storage, O(1) multi-tail routing, zero-syscall static directory watching, and bounded upload assembly.
- **PostgreSQL 18 Engine & Domains**: Collapsed multi-RTT authentication, authoring, session refresh, inbox, moderation, and post-publish snapshot paths to 1–2 RTTs; added MVCC `ctid`/`xmin` delta snapshots, parallel publish signing, 256 KiB binary `COPY`, outside-tx media staging, and lock-free pool/snapshot optimizations.
- **Native VMs, Codecs & Search**: Upgraded embedded Lua 5.4 and JavaScript VMs with NaN-boxing and `preserve_none`/`musttail` direct-threaded dispatch, added SIMD JSON/Gzip/JPEG/UTF-8/Markdown paths, 4-way root-skip FlatAc moderation, and accelerated LSM/WAND/FSPK search.

### Tooling, Operations & Packaging

- Added `.github/workflows/linux-glibc231.yml` for Debian 11 (glibc 2.31) compatibility candidate verification.
- Added `tools/ops-rehearse-v2-upgrade.py` (with `site_traffic_daily.day -> day_utc` mapping) and `tools/ops-upgrade-v1-to-v3.py` (bundled in release archives) for offline upgrade rehearsal, apply, and rollback verification.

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
