# System Architecture Overview

> **Role**: Architecture specification
> **Audience**: Maintainers, contributors, and deployment engineers
> **Authority**: Authoritative entry points are `src/server_main/server_main.cpp`, `src/http_public/`, `src/pg_storage/`, `src/server_domains/`, and `src/cli_worker/`.

FsusBlogV3 is a deployment-oriented, modular-monolith content platform written in **pure C++23 Named Modules** (`import std;`) with zero external C/C++ runtime library dependencies, backed by **PostgreSQL 18**, an optional **Redis 7** L2 cache/invalidation bus, and a **Vue 3.5 / TypeScript** SPA (`web/`) consuming `@ozwasyd/fsusui@2.0.2`.

## 1. Design Philosophy & V1+V2 Fusion

FsusBlogV3 unifies three engineering goals into one coherent runtime:

1. **Zero external C/C++ runtime dependencies**: Networking (TCP PQ-TLS 1.3 `h2`/`http/1.1`/`WSS`, HTTP/1.1, WebSocket, HTTP/2 `h2c`, QUIC v1 / PQ-TLS 1.3 / QPACK HTTP/3), database access (PostgreSQL 18 v3 wire protocol with `SSLRequest` PQ-TLS 1.3 & `SCRAM-SHA-256-PLUS`, SQLite3/MySQL legacy migration readers), Redis RESP2/RESP3, Post-Quantum & classical cryptography (FIPS 202 SHA-3/SHAKE, FIPS 203 ML-KEM-768, FIPS 204 ML-DSA-65, FIPS 205 SLH-DSA-SHAKE-192s, RFC 8452 AES-256-GCM-SIV `EnvelopeV3`, SP 800-90A CTR_DRBG, AES-GCM, SHA-256/384/512, P-256, Ed25519, X25519, BLAKE2b, Argon2id, plus runtime `dlopen` PKCS#11 v3.2 HSM), compression (DEFLATE/Gzip/Zlib/ZIP), image normalization (PNG/JPEG/static VP8L WebP), Markdown analysis/HTML rendering, and embedded JS/Lua sandboxes are implemented directly in C++23 Named Modules (39 modules + ARM64/x86_64 `.S` assembly kernels).
2. **Complete V2 + V1-Fusion feature parity**: The V2 schema (`sql/01-core.sql` .. `sql/04-operations.sql`, 158 tables) carries unified identity (with per-device ML-DSA-65 Passkey binding), authoring, properties, Canvas, media/exports, 3-mode search, comments, inbox, subscriptions, ML-DSA-65 + SLH-DSA-192s integrity proofs, and pinned ML-DSA-65 signed appearance. The strictly additive V1-Fusion extension schema (`sql/05-v1-fusion.sql`, 35 tables) adds PQ ML-DSA-65 + SHA-384 timed mix-pool anonymous comments, Aho-Corasick + logistic anti-spam + regional moderation, pre-route WAF + 8 security challenge providers + persistent HMAC-SHA384 / ML-DSA-65 audit logs, cluster/RUM/OTLP/Blue-Green deployment fence, online JS+Lua plugins, theme/font/customization registries, Article Vault sync, and sandboxed AOT SSR without modifying any V2 table.
3. **Fail-closed operational isolation**: Online serving, offline DDL/break-glass administration, and untrusted plugin execution run as separate binaries with strict privilege boundaries.

## 2. Three Native Binaries

| Binary | Entrypoint | Database Role | Responsibility |
| --- | --- | --- | --- |
| `fsusblog-server` | `src/server_main/server_main.cpp` | DML-only (read-only schema admission at startup) | Serves HTTP/1.1 + WS + `h2c` + native HTTP/3, AEDS v2 & V1-Fusion APIs, SSR shells, feeds, static assets, and 5 background workers |
| `fsusblog-cli` | `src/cli_worker/cli_main.cpp` | DDL owner / break-glass operator | Schema `plan`/`apply`/`verify`, `init-secrets`, `admin-identity`, publication transparency checkpoints, deterministic `backup measure`, extension inspection, and `migrate-legacy` |
| `fsusblog-plugin-worker` | `src/cli_worker/plugin_worker_main.cpp` | None (stdin/stdout only) | OS-sandboxed deterministic JavaScript `markdown.render.before` execution invoked by `fsusblog-server` and `fsusblog-cli` |

## 3. High-Level Topology

```mermaid
flowchart TB
    Client["Browsers / AEDS Clients / Feeds"] -->|"HTTPS / H3 / H2 / WS"| Edge["Edge Proxy (Caddy / Nginx) or Direct Native H3 UDP"]
    Edge -->|"TCP H1 + WS + h2c / UDP QUIC"| Server["fsusblog-server (Multi-Reactor + UDP H3)"]

    subgraph ServerInternals["fsusblog-server Runtime"]
        Reactors["kqueue/epoll Reactors + UDP H3 Reactor"]
        WAF["Pre-Route V1 WAF Shield & GCRA Rate Limiters"]
        RCU["Wait-Free Striped RCU PublicSnapshot + HotArticlesProjection"]
        Lanes["Isolated Worker Lanes: general_work | cold_work (4) | bulk_export_work (3)"]
        Deferred["Parked Continuations: PgQueryScheduler + Cold SingleFlight"]
        Workers["BackgroundWorkers (5 jthreads): maintenance, LISTEN, snapshot, export, vault"]
        Reactors --> WAF
        WAF -->|"Inline nonblocking fast-path"| RCU
        WAF -->|"Offload"| Lanes
        Lanes --> Deferred
    end

    ServerInternals -->|"Native PG18 Wire (PQ-TLS 1.3 / SCRAM-PLUS) + Exclusive Lease"| PG["PostgreSQL 18 (195 core+fusion tables)"]
    ServerInternals -.->|"Optional RESP2/3 L2 & Pub/Sub"| Redis["Redis 7 (Optional)"]
    ServerInternals -.->|"Optional OTLP/HTTP JSON"| OTLP["OTLP Collector (Optional)"]
    ServerInternals -.->|"OS Sandbox (Seatbelt / rlimit + bwrap)"| Worker["fsusblog-plugin-worker / pdf-render.py / node SSR"]
    CLI["fsusblog-cli (Offline)"] -->|"DDL / Break-Glass / Checkpoints"| PG
```

## 4. `fsusblog-server` Startup and Shutdown Lifecycle

Defined in `src/server_main/server_main.cpp`:

1. **Memory Hardening & FIPS 140-3 Startup POST**: Calls `secure_mem::harden_process_memory()` (disabling core dumps unless `FSUSBLOG_ALLOW_CORE_DUMP=1` and locking/marking sensitive buffers non-dumpable) and runs `pqc::run_fips140_post_or_abort()` verifying deterministic KATs for SHA-384, SHAKE-256, AES-256-GCM-SIV, ML-KEM-768, ML-DSA-65, and SLH-DSA-192s before accepting traffic.
2. **CLI Flags, Keystore & Environment Parsing**: Parses `--host` / `--port` (`FSUSBLOG_BIND_HOST`, `FSUSBLOG_PORT`, `PORT`).
3. **Fail-Closed Validation Before Database Connect**: Validates `SiteCapabilities::from_environment()` (strict origins, booleans, worker bounds, search mode, hex keys, `FSUSBLOG_MASTER_KEK_*`, `FSUSBLOG_PKCS11_*`, `FSUSBLOG_INTEGRITY_KEYS_JSON`), PostgreSQL DSN (`PgConnectionConfig::parse` including `sslmode`/`sslrootcert`), pool/HTTP2/thread ranges, retired `FSUSBLOG_H2_LOOPBACK_PORT` rejection, and TLS cert/key pairing + PEM/DER ML-DSA-65/P-256/Ed25519 key load (`crypto::load_tls_identity_pem`).
4. **Exclusive Advisory Lease & Read-Only Schema Admission**: `lease.start(...)` opens a dedicated PostgreSQL connection (`application_name="fsusblog-v3-lease"`), acquires session lock `pg_try_advisory_lock(0x46535553424C4F47)`, drains any prior instance via `pg_advisory_xact_lock(HandoffClass, HandoffObject)`, verifies all expected `public` tables and constraints against embedded `fsus.resources` SQL read-only, and launches the 250 ms heartbeat monitor (1 s monotonic lease window). See [Publication Lease and Handoff](../publication-lease.md).
5. **Runtime Pools & Ephemeral Keys**: Creates `PgPool` (`FSUSBLOG_DB_POOL_SIZE`, default 32, prewarms 4 connections), `PgQueryScheduler`, `Publications` (with off-reactor RCU reaper thread), `InboxStreamHub`, random UUIDv4 `instance_id`, and 4 CSPRNG 32-byte ephemeral runtime keys (`cursor_key`, `pow_hmac_key`, `passkey_state_key`, `read_ticket_key`) alongside persistent `MasterKeyring` and `PqSigningProvider`.
6. **Initial `PublicSnapshot`**: Loads the initial consistent snapshot via `publications.rebuild_from_db(pool, DbClass::Background)` under `REPEATABLE READ READ ONLY`.
7. **Router & Pipeline Registration**: Registers public/media routes (`map_public_and_media_endpoints`), V2 + V1-Fusion domains (`map_identity_authoring_community_admin_endpoints`), pre-route WAF shield (`evaluate_v1_waf_shield`), traffic region observer (`FSUSBLOG_SITE_TRAFFIC_REGIONS`), and static `web_dist_dir` fallback. Static asset GET and HEAD resolve a regular file for each request and use its descriptor for both length and delivery. Atomic file or dist directory replacement becomes visible on subsequent requests. Darwin uses `O_NOFOLLOW_ANY` and Linux uses `openat2(RESOLVE_NO_SYMLINKS)` where supported. The fallback opens the configured root and walks relative directories with `openat` and `O_NOFOLLOW`. Runtime misses in `StaticDistCache` (strictly off the network reactor, keeping the `WaitFreeStripedRcu` hit path nonblocking and excluding `assets/sfc/*`) coalesce overlapping builds by `(path, dev, ino, size, mtime_ns)` under bounded in-flight key, waiter, and byte caps, re-validate the on-disk file identity before publication so slow older builders never overwrite newer replacements, reject impossible admissions early without copying or republishing the index on rejected new keys (while still invalidating stale entries on rejected replacements), and avoid compressing solely for retention on unretainable identity responses while preserving the 64 MiB retained-payload budget, negotiated gzip, `ETag`/`304`, `HEAD`, `Vary`, and `Cache-Control`.
8. **Background Workers**: Starts up to 5 `std::jthread` loops (section 5 below).
9. **Listeners & Graceful Teardown**: Binds TCP listener (backlog 1024, supporting native PQ-TLS 1.3 when TLS certs are configured) and optional UDP HTTP/3 socket, starts I/O reactors and worker pools, waits on `SIGINT`/`SIGTERM`, and shuts down in strict dependency order: `workers.stop()` -> `http_server.stop()` -> `query_scheduler.stop()` -> `lease.stop()`.

## 5. Background Workers (`BackgroundWorkers`)

| Thread | Schedule / Trigger | Database Connection | Responsibilities |
| --- | --- | --- | --- |
| `worker` | 2 s / 4 s / 10 s / 30 s ticks | Pooled (`DbClass::Background`) | 2 s: publish up to 5 due `article_schedule` rows + prune `scoped_pow_consumed`; 4 s: `run_author_text_rebuild_tick` (8 articles + 4 property jobs); 10 s: flush multi-dimensional `SiteTrafficAggregator` batch (HLL UV + regions/paths/referrers/clients) + refresh active admin self-exclusion digest cache + V1 cluster heartbeat/fence/OTLP tick; 30 s: refresh `HotArticlesProjection`, orphan media GC, prune daily (`180 d`) & hourly (`14 d`) traffic tables and `v1_rum_beacon` (`30 d`) |
| `listen_worker` | Blocking `poll_notification(500 ms)` | Dedicated non-pooled PG conn | `LISTEN fsus_v2_inbox` and `LISTEN fsus_inbox_wake`; fans out AEDS wake frames to `InboxStreamHub` WebSocket peers with 250 ms burst coalescing |
| `snapshot_worker` | Condition-variable coalesced wake (1 s failure backoff) | Pooled (`DbClass::PublicRead` during read phase only) | Runs asynchronous `PublicSnapshot` rebuilds triggered by scheduled publishing and automatic Vault sync without blocking DB commits |
| `export_worker` | 2 s tick (when `FSUSBLOG_DOCUMENT_EXPORTS=1`) | Pooled (brief claim & write-back tx only) | Processes up to 2 async document export tasks per tick (HTML/DOCX/EPUB/PDF); rendering & hashing run outside DB leases |
| `vault_worker` | 10 s tick (when `FSUSBLOG_VAULT_DIR` non-empty) | Pooled (after filesystem scan/parse) | Watches non-hidden `.md` files (`<= 4 MiB`, `O_NOFOLLOW`), parses YAML frontmatter, imports/updates articles, and requests background snapshot refresh |

## 6. Request Pipeline Order

Every incoming HTTP/1.1, HTTP/2, or HTTP/3 request traverses a single uniform pipeline (`src/http_public/http_engine.cpp`):

1. **Protocol Framing & Hard Budgets**: Enforces `kMaxHttpHeaderBytes = 32 KiB`, max `96` headers, `kMaxHttpBodyBytes = 24 MiB`, header/idle/write-stall timeouts, and RFC 8470 `Early-Data: 1` -> `425 Too Early` on `POST`/`PUT`/`DELETE`.
2. **Loopback Proxy Trust**: When `FSUSBLOG_TRUST_LOOPBACK_PROXY=1`, requires loopback peer (`403`), single valid `X-Forwarded-For` & `X-Forwarded-Proto` (`400`), and `X-Forwarded-Proto: https` (`403`).
3. **Pre-Route WAF Shield**: Evaluates V1 WAF read-only circuit breaker, O(log N) CIDR allow/block/challenge tables, search-engine crawler anti-spoofing, and priority custom rules (exempting health/security/admin-identity/ops paths).
4. **Canonical Single-Origin & Admin Gate**: Rejects retired `/legacy-media` (`404`); enforces `FSUSBLOG_ADMIN_ENABLED` and canonical `FSUSBLOG_PUBLIC_ORIGIN` scheme/authority on admin surfaces (`404` on mismatch).
5. **Same-Origin Mutation Guard**: Requires HTTPS or loopback peer, `Sec-Fetch-Site: same-origin` (if present), and matching `Origin` on state-changing requests (`403 csrf_origin_rejected`).
6. **Rate & Concurrency Admission**: Per-IP lock-free sharded GCRA limiter (`429`) and lock-free `ImmediateConcurrencyLimiter` per `RatePolicy` (`503`).
7. **Execution Dispatch**: Nonblocking `GET`/`HEAD` fast-path routes run inline on the reactor thread against the RCU `PublicSnapshot`; blocking or cold-miss routes offload to `general_work`, `cold_work`, `bulk_export_work`, or parked deferred continuations (`PgQueryScheduler` / SingleFlight).
8. **Response Finalization**: Applies precompressed gzip inline, including a gzip-only body when the raw representation is absent, or offloads eligible dynamic level-1 gzip from the reactor, then sets `X-Fsus-Trace-Id`, static security headers (`CSP`, `X-Content-Type-Options`, `X-Frame-Options`, `Referrer-Policy`, `Permissions-Policy`, `HSTS` on HTTPS), and `Alt-Svc` (when native HTTP/3 is active). All three transports share the default `application/octet-stream` media type without allocating a per-response string. An explicitly empty media type omits `Content-Type`.

## 7. Related Architecture Documents

- [C++23 Modules and Build System](modules-and-build.md)
- [Native HTTP/1.1, WebSocket, and HTTP/2 (`h2c`)](native-http2.md)
- [Native HTTP/3 (QUIC v1 + TLS 1.3 + QPACK)](native-http3.md)
- [Concurrency, RCU Snapshots, and Caching](concurrency-and-snapshots.md)
- [PostgreSQL 18 Wire Engine and Async Scheduler](pg-wire-and-scheduler.md)
- [AEDS v2 Binary Wire Protocol](../protocol.md)
- [Publication Lease and Handoff](../publication-lease.md)
