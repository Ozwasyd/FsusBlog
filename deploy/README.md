# FsusBlogV3 Production Deployment Guide

FsusBlogV3 ships as three zero-dependency native C++23 binaries:

- `fsusblog-server`: Online HTTP/1.1 + HTTP/2 (h2c prior knowledge) + Native HTTP/3 (QUIC v1 / TLS 1.3 / QPACK) + WebSocket + AEDS v2 + V1/V2 fused server (DML-only PostgreSQL 18 role).
- `fsusblog-cli`: Offline DDL schema bootstrap (`plan`/`apply`/`verify`), secret generation, break-glass `admin-identity`, publication transparency checkpoints, deterministic backup measurement, and legacy SQLite3/MySQL/PG migration (`migrate-legacy`).
- `fsusblog-plugin-worker`: Sandboxed pure-JS deterministic plugin runner invoked inside OS-level isolation (`sandbox-exec` on macOS, `rlimit` + `PR_SET_NO_NEW_PRIVS` on Linux).

## Files in `deploy/`

| File | Purpose |
| --- | --- |
| `Caddyfile` | Unified single-origin HTTPS reverse proxy with strict security headers and WebSocket streaming |
| `Caddyfile.admin` | Optional split-origin dedicated admin proxy (`FSUSBLOG_ADMIN_ORIGIN`) |
| `nginx.conf.example` | Production Nginx 1.25+ HTTP/3 + HTTP/2 reverse proxy template with `Alt-Svc`, `Early-Data`, and WebSocket upgrade |
| `native-http2.md` | Native HTTP/2 (`h2c`) protocol boundaries, adaptive transport, and proxy guide |
| `native-http3.md` | Native zero-dependency QUIC v1 / TLS 1.3 / QPACK / HTTP/3 architecture, TLS setup, and interop guide |
| `fsusblog-daily-checkpoint.service` / `.timer` | Hardened systemd unit + daily UTC timer for transparency log checkpoints |
| `docker-compose.zero-downtime.yml` | Blue/Green dual-slot deployment stack with PostgreSQL 18 and optional Redis L2 |

## Quick Bootstrap

```bash
# 1. Generate runtime secrets
./build/bin/fsusblog-cli init-secrets

# 2. Plan & apply 187-table PostgreSQL 18 schema (01..05)
export FSUSBLOG_DB="postgres://fsus_owner:PASSWORD@127.0.0.1:5432/fsusblog_v3"
./build/bin/fsusblog-cli plan plan.json
./build/bin/fsusblog-cli apply plan.json
./build/bin/fsusblog-cli verify

# 3. Bootstrap first admin principal (offline break-glass)
./build/bin/fsusblog-cli admin-identity bootstrap lyuao

# 4. Optional: Migrate legacy V1 SQLite3 / MySQL / PostgreSQL data
./build/bin/fsusblog-cli migrate-legacy sqlite /path/to/legacy-v1.db --dry-run
./build/bin/fsusblog-cli migrate-legacy sqlite /path/to/legacy-v1.db

# 5. Start online server (DML-only role)
export FSUSBLOG_DB="postgres://fsus_app:PASSWORD@127.0.0.1:5432/fsusblog_v3"
export FSUSBLOG_PUBLIC_ORIGIN="https://blog.example.com"
./build/bin/fsusblog-server --host 127.0.0.1 --port 5080
```

## Snapshot prewarm concurrency

`FSUSBLOG_SNAPSHOT_PREWARM_WORKERS` controls CPU-only article prewarming after the snapshot database read. The default (`0`) uses up to half the reported hardware threads, capped at four total participants including the rebuild thread. Small batches remain serial. Set `1` for a single-vCPU deployment or for a serial performance baseline; set `2`–`4` to bound the work for the allotted CPU. Readers keep using the previous snapshot while a refresh runs; the candidate is published only once complete.

`FSUSBLOG_SNAPSHOT_SEARCH_WORKERS` uses the same range for analysis of changed search documents. Fingerprinting, reuse decisions, and final assembly remain ordered. Search and article prewarming use the CPU budget in separate phases rather than stacking worker pools.

## Native HTTP/1.1 & HTTP/2 (`h2c`) adaptive transport

`fsusblog-server` natively speaks both HTTP/1.1 (including RFC 6455 WebSocket upgrade on `/api/v2/inbox/stream`) and cleartext HTTP/2 prior knowledge (`h2c`) on its main listener port, sharing the same multi-reactor `kqueue`/`epoll` loops, worker lanes, deferred SQL scheduler, file streaming, rate limits, and origin gates.

- **Closed-loop adaptive transport (enabled by default, `FSUSBLOG_ADAPTIVE_TRANSPORT=1`)**:
  - **HTTP/2 BDP receive-window auto-tuning**: Opportunistic `PING` RTT/BDP probes smoothly grow active upload receive windows from `256 KiB` / `1 MiB` up to `4 MiB` (stream) / `8 MiB` (connection), clamped immediately under high pressure.
  - **HTTP/2 adaptive outbound DATA framing**: Coalesces single-stream downloads up to `64 KiB` frames when the peer permits (`SETTINGS_MAX_FRAME_SIZE`), and dynamically steps down to `16 KiB` / `8 KiB` / `4 KiB` as concurrent ready streams scale up to prevent head-of-line jitter.
  - **Live server pressure feedback (`Normal` / `Elevated` / `High`)**: Continuously evaluates worker queue depth, shared bulk-export RAM budget, and query/command concurrency limiters with hysteresis; dynamically adjusts HTTP/2 `SETTINGS_MAX_CONCURRENT_STREAMS` (`64` → `32` → `16` with RFC 9113 `SETTINGS ACK` FIFO fencing and recovery cooldown) and tightens idle keep-alive deadlines for both HTTP/1.1 and HTTP/2.
  - **Adaptive HTTP/1.1 & HTTP/2 I/O buffering**: Progressive bounded pre-reservation (safe against spoofed large `Content-Length`), direct 64 KiB chunk reads into `in_buf` for large HTTP/1.1 bodies, 32 KiB adaptive recv quantum for active HTTP/2 uploads, and automatic post-request buffer reclamation on persistent keep-alive connections.
- **Optional environment controls**:
  - `FSUSBLOG_HTTP2=1` (default) / `0` to disable HTTP/2 prior-knowledge detection (HTTP/1.1 only).
  - `FSUSBLOG_ADAPTIVE_TRANSPORT=1` (default) / `0` to disable BDP probing, dynamic `SETTINGS` throttling, and adaptive keep-alive tightening.
  - `FSUSBLOG_H2_MAX_STREAMS=64` (default; integer `4`–`64`) to cap the HTTP/2 per-connection concurrency ceiling.
  - `FSUSBLOG_IO_THREADS=0` (default `0` = auto `clamp(cores, 2, 8)`; allowed `0`–`32`) and `FSUSBLOG_WORK_THREADS=0` (default `0` = auto `clamp(cores*2, 8, 32)`; allowed `0`–`128`) for explicit reactor/worker sizing.
- **Native HTTP/3 (`QUIC v1 + TLS 1.3 + QPACK`, zero external dependencies)**:
  - Set `FSUSBLOG_TLS_CERT_PATH` and `FSUSBLOG_TLS_KEY_PATH` (ECDSA P-256 or Ed25519 PEM/DER) to serve native HTTP/3 directly over UDP (`FSUSBLOG_HTTP3=1` auto-enabled when both paths are set; optional `FSUSBLOG_HTTP3_PORT` defaults to matching the TCP port; `FSUSBLOG_ALT_SVC=1` advertises `Alt-Svc: h3=":PORT"; ma=86400` on H1/H2/H3).
  - Enforces RFC 8470 (`Early-Data: 1` on `POST`/`PUT`/`DELETE` → `425 Too Early`) uniformly across HTTP/1.1, HTTP/2, and HTTP/3.
  - See `deploy/native-http3.md` for architecture, TLS requirements, and real `curl --http3-only` (`ngtcp2`/`nghttp3`) interop notes.
- Edge TLS termination remains fully supported (`Caddyfile`, `nginx.conf.example`); see `deploy/native-http2.md` for `h2c` boundaries, limits, and proxy notes.

## PostgreSQL connection budget

`FSUSBLOG_DB_POOL_SIZE` sets the application connection pool size (default `32`, allowed `1`–`128`). This does not include dedicated connections, such as the instance lease and inbox listener. Choose a budget that leaves space for operational connections in PostgreSQL.

## Operations Scripts (`tools/`)

- `tools/ops-backup.sh <OUT_DIR>`: Takes a deterministic `fsusblog-cli backup measure` manifest alongside a `pg_dump` custom-format archive and SHA-256 checksums.
- `tools/ops-zero-downtime-switch.sh <TARGET_PORT> <RELEASE_ID>`: Verifies `/ready` on the candidate slot, activates the release via the deployment fence API, and drains the previous slot.
- `tools/ops-verify-release.sh`: Runs clean ThinLTO build, C++23 module self-tests, and isolated PostgreSQL 18 E2E verification.
