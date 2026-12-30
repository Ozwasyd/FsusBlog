# FsusBlogV3 Production Deployment Guide

> **Role**: Production deployment runbook
> **Audience**: Site operators and infrastructure engineers
> **Authority**: Runtime environment validation lives in `src/server_main/server_main.cpp` and `src/http_public/capabilities_and_snapshot.cpp`; complete variable and CLI catalogs live in [Configuration Reference](../docs/reference/configuration.md) and [CLI Reference](../docs/reference/cli.md).

FsusBlogV3 ships as three zero-dependency native C++23 binaries compiled into `build/bin/`:

- `fsusblog-server`: Online TCP PQ-TLS 1.3 (`h2`/`http/1.1`/`WSS`) + HTTP/1.1 + WebSocket (RFC 6455) + HTTP/2 (`h2c` prior knowledge) + native HTTP/3 (`QUIC v1` / `PQ-TLS 1.3` / `QPACK`) + AEDS v2 server running under a **DML-only** PostgreSQL 18 role (`SSLRequest` PQ-TLS 1.3 + `SCRAM-SHA-256-PLUS`).
- `fsusblog-cli`: Offline DDL bootstrap (`plan`/`apply`/`verify`), secret generation (`init-secrets`), EnvelopeV3 KEK rotation & ML-DSA-65 utilities (`keystore`), break-glass `admin-identity`, dual-anchored ML-DSA-65 + SLH-DSA-192s publication transparency checkpoints, deterministic SHA-384 backup measurement (`backup measure`), extension/appearance inspection, and legacy V1 SQLite3/MySQL/PostgreSQL import (`migrate-legacy`).
- `fsusblog-plugin-worker`: OS-sandboxed deterministic JavaScript pure-Markdown plugin worker (`sandbox-exec` on macOS; `rlimit` + `PR_SET_NO_NEW_PRIVS` + optional `bwrap --unshare-net` on Linux).

## 1. Deployment Artifacts in `deploy/`

| File | Purpose |
| --- | --- |
| [`Caddyfile`](Caddyfile) | Single-origin HTTPS reverse proxy with `h2c` upstream transport, immutable static caching, strict security headers, and WebSocket proxy rule |
| [`Caddyfile.admin`](Caddyfile.admin) | Reference split-origin proxy template with stricter admin headers (note: current `fsusblog-server` enforces a single canonical `FSUSBLOG_PUBLIC_ORIGIN` with `FSUSBLOG_ADMIN_ENABLED`) |
| [`nginx.conf.example`](nginx.conf.example) | Nginx 1.25+ HTTP/3 (`quic reuseport`) + HTTP/2 reverse proxy template with `Alt-Svc`, `ssl_early_data`, single-hop `X-Forwarded-For $remote_addr`, and WebSocket upgrade |
| [`docker-compose.zero-downtime.yml`](docker-compose.zero-downtime.yml) | Blue/Green dual-slot stack (`fsusblog-blue` on `127.0.0.1:5081`, standby `fsusblog-green` on `127.0.0.1:5082`) with PostgreSQL 18 and optional Redis 7 L2 cache |
| [`fsusblog-daily-checkpoint.service`](fsusblog-daily-checkpoint.service) / [`.timer`](fsusblog-daily-checkpoint.timer) | Hardened `systemd` oneshot unit (`NoNewPrivileges`, `ProtectSystem=strict`, `MemoryMax=256M`, empty `CapabilityBoundingSet`) and daily `00:15 UTC` timer running `fsusblog-cli publication-transparency checkpoint-daily-auto` |

> **WebSocket routes**: The proxy templates forward `/api/v2/notifications/inbox/wake`, `/api/v2/admin/identity/inbox/wake`, and `/api/v2/admin/identity/inbox/{id}/wake` as HTTP/1.1 upgrades with subprotocol `fsus-inbox-wake.v2`.

### Install a release bundle

Choose the archive for the host OS and architecture. Verify its companion `.sha384` file with `shasum -a 384 -c` before extraction. `RELEASE.json` carries the source commit and the SHA-384 of each installed file. The archive includes the three executables in `bin/`, the built frontend in `web/dist/`, and PDF renderer support files in `data/`.

Run from the extracted directory with `FSUSBLOG_WEB_DIST_DIR` set to its `web/dist`. In the examples below, use `./bin/` for an extracted release or `./build/bin/` for a source build. Set `FSUSBLOG_CLI_BIN` to the absolute `bin/fsusblog-cli` path when using the bundled backup script. Linux archives target the Ubuntu 24.04 glibc and libc++ runtime. PostgreSQL 18 runs separately.

## 2. Quick Production Bootstrap

```sh
# 1. Generate CSPRNG runtime keys including MASTER_KEK, TOTP, recovery pepper & audit HMAC (save into a 0600 secrets env file)
./build/bin/fsusblog-cli init-secrets

# 2. Plan, apply, and verify the 195-table PostgreSQL 18 schema (sql/01..05) using a DDL owner role
export FSUSBLOG_DB="postgres://fsus_owner:PASSWORD@127.0.0.1:5432/fsusblog_v3"
./build/bin/fsusblog-cli plan plan.json
./build/bin/fsusblog-cli apply plan.json
./build/bin/fsusblog-cli verify

# 3. Bootstrap the first administrator account (offline break-glass; outputs 10-min Passkey ticket)
./build/bin/fsusblog-cli admin-identity bootstrap lyuao

# 4. Optional: Dry-run and import legacy V1 SQLite3 / MySQL / PostgreSQL data
./build/bin/fsusblog-cli migrate-legacy sqlite /path/to/legacy-v1.db --dry-run
./build/bin/fsusblog-cli migrate-legacy sqlite /path/to/legacy-v1.db

# 5. Start the online server under a DML-only PostgreSQL 18 role
export FSUSBLOG_DB="postgres://fsus_app:PASSWORD@127.0.0.1:5432/fsusblog_v3"
export FSUSBLOG_PUBLIC_ORIGIN="https://blog.example.com"
export FSUSBLOG_TRUST_LOOPBACK_PROXY=1
export FSUSBLOG_WEB_DIST_DIR="/srv/fsusblog/web/dist"
./build/bin/fsusblog-server --host 127.0.0.1 --port 5080
```

If deploying offline import provenance tracking, apply the 2 optional tables in [`sql/optional/private-media-import-origin.sql`](../sql/optional/private-media-import-origin.sql) (total 197 tables across all SQL files).

## 3. Edge Proxy vs. Native PQ-TLS 1.3 / HTTP/3 Topology

Two production network topologies are supported:

1. **Edge Reverse Proxy (Recommended for shared hosts / ACME management)**:
   - Terminate public HTTPS/HTTP/3 at Caddy (`deploy/Caddyfile`) or Nginx 1.25+ (`deploy/nginx.conf.example`) and proxy to `127.0.0.1:5080` over `h2c` (Caddy) or HTTP/1.1 keep-alive (Nginx), keeping WebSocket wake paths on HTTP/1.1.
   - Set `FSUSBLOG_TRUST_LOOPBACK_PROXY=1` so `fsusblog-server` enforces loopback peer origin, single valid `X-Forwarded-For` (`$remote_addr`), and `X-Forwarded-Proto: https` fail-closed.
2. **Direct Native PQ-TLS 1.3 (TCP `h2`/`http/1.1`/`WSS`) + HTTP/3 (QUIC v1 + PQ-TLS 1.3 + QPACK, zero external TLS libraries)**:
   - Set both `FSUSBLOG_TLS_CERT_PATH` (PEM chain, `<= 512 KiB`) and `FSUSBLOG_TLS_KEY_PATH` (ML-DSA-65 RFC 9881, ECDSA P-256, or Ed25519 PEM/DER, `<= 64 KiB`). Optionally set `FSUSBLOG_TLS_PQ_ONLY=1` to require `X25519MLKEM768` (`0x11EC`) or pure `ML-KEM-768` (`0x0201`). Linux hosts auto-detect `FSUSBLOG_KTLS_TX` and offload 1-RTT `TLS_TX` after the userspace handshake when `TCP_ULP` `tls` is available; set `FSUSBLOG_KTLS_TX=0` to keep userspace record encryption.
   - For PostgreSQL 18 transport encryption, configure `FSUSBLOG_PG_SSLMODE=verify-full` and `FSUSBLOG_PG_SSLROOTCERT=/path/to/pg-ca.pem` (enabling `SSLRequest` PQ-TLS 1.3 and `SCRAM-SHA-256-PLUS` channel binding).
   - For at-rest secret sealing and HSM custody, configure `FSUSBLOG_MASTER_KEK_FILE` (or `FSUSBLOG_MASTER_KEK_HEX`), `FSUSBLOG_SLH_SIGNING_KEY_PATH`, and optionally `FSUSBLOG_PKCS11_MODULE` / `FSUSBLOG_PKCS11_SLOT` / `FSUSBLOG_PKCS11_PIN_FILE` / `FSUSBLOG_PKCS11_KEY_LABEL`.
   - `FSUSBLOG_HTTP3` auto-enables (`1`) when both TLS paths are provided (fail-closed if explicitly `1` without certs); `FSUSBLOG_HTTP3_PORT` defaults to the TCP listener port; `FSUSBLOG_ALT_SVC=1` advertises `Alt-Svc: h3=":<port>"; ma=86400`.
   - `FSUSBLOG_HTTP3_REACTORS=1` preserves a single UDP reactor on all hosts. Linux operators may explicitly choose `2` through `4` after measuring throughput, tail latency and CPU on the deployment workload. The requested count is independent of TCP I/O threads; unavailable reuseport groups fall back safely and macOS remains single-reactor.
   - RFC 8470 (`Early-Data: 1` on `POST`/`PUT`/`DELETE` -> `425 Too Early`) is enforced uniformly across HTTP/1.1, HTTP/2, and HTTP/3.

For protocol internals, budgets, and tuning details, see:
- [Native HTTP/1.1, WebSocket, and HTTP/2 (`h2c`) Architecture](../docs/architecture/native-http2.md)
- [Native HTTP/3 (QUIC v1 + TLS 1.3 + QPACK) Architecture](../docs/architecture/native-http3.md)
- [Concurrency, RCU Snapshots, and Caching Architecture](../docs/architecture/concurrency-and-snapshots.md)

## 4. Key Runtime Capacity & Concurrency Controls

| Variable | Default | Allowed Range | Operational Guidance |
| --- | --- | --- | --- |
| `FSUSBLOG_DB_POOL_SIZE` | `32` | `1..128` | Pooled app connections (excludes dedicated lease and `LISTEN` connections); reserve headroom in PostgreSQL `max_connections` |
| `FSUSBLOG_IO_THREADS` | `0` (auto) | `0..32` | Auto selects `clamp(cores, 2, 8)` `kqueue`/`epoll` reactors |
| `FSUSBLOG_REACTOR_AFFINITY` | `auto` | `auto` \| bool | Startup enables Linux reactor pinning only when affinity probes succeed on a multi-CPU mask. Set `0` to keep the unbound scheduler. |
| `FSUSBLOG_BUSY_POLL_US` | `auto` | `auto` \| `0..1000000` | Startup enables 50 µs NAPI busy-poll only when `SO_BUSY_POLL` succeeds on a multi-CPU mask. Set `0` to keep interrupt-driven `epoll`. Prefer/budget knobs are best-effort and never fail startup. |
| `FSUSBLOG_MSG_ZEROCOPY` | `auto` | `auto` \| bool | Startup enables Linux `MSG_ZEROCOPY` for HTTP/1.1 memory bodies of at least 64 KiB when `SO_ZEROCOPY` succeeds. Set `0` to keep copying sends. |
| `FSUSBLOG_WORK_THREADS` | `0` (auto) | `0..128` | Auto selects `clamp(cores * 2, 8, 32)` `general_work` threads (excludes fixed 4 `cold_work` + 3 `bulk_export_work` lanes) |
| `FSUSBLOG_HTTP2` | `1` | bool | Shared-port `h2c` detection (`0` serves HTTP/1.1 + WS only) |
| `FSUSBLOG_ADAPTIVE_TRANSPORT` | `1` | bool | Closed-loop `ServerPressureLevel` throttling, H2/QUIC BDP window auto-tuning, adaptive framing & idle timeouts |
| `FSUSBLOG_H2_MAX_STREAMS` | `64` | `4..64` | Per-connection concurrent stream ceiling for HTTP/2 and QUIC bidirectional streams |
| `FSUSBLOG_SNAPSHOT_PREWARM_WORKERS` | `0` (auto) | `0..4` | CPU-only article prewarm workers (`1` for single-vCPU / serial baseline; `0` uses up to `min(cores/2, 4)`) |
| `FSUSBLOG_SNAPSHOT_SEARCH_WORKERS` | `0` (auto) | `0..4` | CPU-only parallel analyzer workers for changed search documents during snapshot rebuilds |

Every runtime environment variable is documented in [Configuration Reference](../docs/reference/configuration.md).

## 5. Operations Scripts (`tools/`)

- [`tools/ops-backup.sh`](../tools/ops-backup.sh) `<OUT_DIR>`: Captures deterministic `fsusblog-cli backup measure` manifest JSON, custom-format `pg_dump`, and `SHA256SUMS` inside a `0700` directory.
- [`tools/ops-zero-downtime-switch.sh`](../tools/ops-zero-downtime-switch.sh) `<CANDIDATE_URL> <ACTIVE_ADMIN_URL> <RELEASE_ID>`: Polls `/readyz`, checks `/healthz`, then prints the reverse-proxy switch and `/api/ops/deployment/{activate,drain}` sequence.
  A candidate sharing the active slot's PostgreSQL database can pass `/readyz` once it acquires the exclusive publication lease and loads a current snapshot. Follow the [publication lease cutover procedure](../docs/publication-lease.md#5-interaction-with-bluegreen-deployments--read-endpoints) before polling that candidate.
- [`tools/ops-upgrade-v1-to-v3.py`](../tools/ops-upgrade-v1-to-v3.py) `{rehearse|apply}`: Rehearses or applies the transactional offline PostgreSQL 18 schema upgrade from V3 `v1.0.0`/`v1.0.1` to `v3.0.0` (bundled inside release archives; see [docs/migration.md](../docs/migration.md#5-upgrading-from-v3-v100--v101-to-v300)).
- [`tools/ops-verify-release.sh`](../tools/ops-verify-release.sh): Executes the portable clean ThinLTO build plus full static, native C++23, PostgreSQL 18 integration, EXPLAIN, and V1+V2+V3 E2E verification suites.

### External timestamp receipts

Install [`ops-anchor-checkpoint.py`](../tools/ops-anchor-checkpoint.py) under `/usr/local/libexec/fsusblog/` on the offline checkpoint host. Install the [RFC 3161 systemd drop-in](fsusblog-daily-checkpoint.service.d/20-rfc3161.conf) under `/etc/systemd/system/fsusblog-daily-checkpoint.service.d/` and set the independently obtained trust chain in `/etc/fsusblog/checkpoint-tsa.env`.

```ini
FSUSBLOG_CHECKPOINT_TSA_URL=https://tsa.example.net/tsr
FSUSBLOG_CHECKPOINT_TSA_CA_FILE=/etc/fsusblog/tsa-root.pem
FSUSBLOG_CHECKPOINT_TSA_CHAIN_FILE=/etc/fsusblog/tsa-chain.pem
```

The chain file is optional if the authority bundles the necessary certificates in its response. The daily service sends a timestamp request containing the SHA-384 imprint of the checkpoint and a nonce. It verifies the response against the configured trust chain and saves the exact checkpoint bytes and receipt using digest-specific names. Keep the receipt, checkpoint snapshot, and trust chain in the backup archive. Use `openssl ts -verify -data <snapshot.json> -in <receipt.tsr> -CAfile <tsa-root.pem>` for independent verification, adding `-untrusted <tsa-chain.pem>` when needed.

Use `python3 tools/ops-anchor-checkpoint.py <daily-YYYY-MM-DD.json>` for an explicit checkpoint. With no argument, the timer uses the current UTC day and the checkpoint archive configured for `fsusblog-cli`. The archive directory must be writable by the checkpoint service. The application continues to serve the daily JSON through its integrity endpoint.
