# Cluster Ops, Redis L2, Observability, Deployment Fence, Vault, and AOT SSR

> **Role**: Functional contract
> **Audience**: SREs, site operators, and maintainers
> **Authority**: Implemented in `sql/05-v1-fusion.sql`, `src/core/redis_resp.cpp{,m}`, `src/server_domains/v1_cluster_ops_telemetry_endpoints.cpp`, `src/server_domains/v1_plugins_themes_vault_ssr_endpoints.cpp`, and `web/src/Contracts/v3-{ops,extensions}.ts`.

## 1. Scope & Boundaries

Covers V1-Fusion operational telemetry, multi-slot deployment fencing, Redis L2 caching, self-healing integrity diagnostics, automated Markdown Article Vault synchronization, and sandboxed AOT SSR rendering.

## 2. Prerequisites & Configuration

| Variable | Default | Effect |
| --- | --- | --- |
| `FSUSBLOG_NODE_ID` | `"primary-0"` | Node identity recorded in `v1_cluster_node` heartbeats |
| `FSUSBLOG_RELEASE_ID` | `"v3-main"` | Release identifier reported by deployment fence & cluster endpoints |
| `FSUSBLOG_REDIS_URL` | `""` (off) | `[redis://][user:pass@\|pass@]host[:port][/db]` (default port `6379`); activates `TieredL2Cache` (`fsus:v3:`) and Pub/Sub subscriber |
| `FSUSBLOG_OTLP_ENDPOINT` | `""` (off) | Plain `http://host[:port][/path]` (`https://` disables; default port `4318`, path `/v1/metrics`); pushed every `10 s` |
| `FSUSBLOG_VAULT_DIR` | `""` (off) | Enables 10 s `vault_worker` Markdown folder sync and manual sync fallback |
| `FSUSBLOG_AOT_SSR_SCRIPT` | `""` (off) | JS file executed under sandboxed `node` by `POST /internal/public-aot/render` (`503` if unset) |

## 3. Behavior Contract

### 3.1 Cluster Heartbeats, Deployment Fence & Blue/Green Cutover

- **10-Second Background Tick (`run_v1_cluster_and_telemetry_tick`)**: Upserts `v1_cluster_node` heartbeat, polls `v1_deployment_fence.read_only_mode` to synchronize the in-process WAF read-only circuit breaker, and pushes OTLP metrics.
- **Cluster Routes**: `GET /api/binary/author/ops/cluster/{nodes,status}`, `POST .../cluster/drain` (marks node `'draining'`).
- **Deployment Fence State Machine (`v1_deployment_release` & singleton `v1_deployment_fence`)**:
  - `GET /api/ops/deployment/{status,fence/status}`
  - `POST /api/ops/deployment/activate`: Retires prior `'active'` release, upserts target release as `'active'`, increments `fence_epoch`.
  - `POST /api/ops/deployment/drain`: Marks release `'draining'`.
  - `POST /api/ops/deployment/fence/toggle-readonly`: Flips `read_only_mode`, increments `fence_epoch`, and immediately toggles the WAF read-only circuit breaker (`503 READ_ONLY_CIRCUIT_BREAKER_ACTIVE` on mutations).

### 3.2 Native Redis L2 Cache & Cache Diagnostics (`fsus.redis`)

- Pure-C++23 RESP2/RESP3 client (`HELLO 3` with RESP2 `AUTH` + `SELECT` fallback, pooled connections, auto-reconnect, dedicated `std::jthread` Pub/Sub listener).
- `TieredL2Cache` pairs an in-process 4,096-entry `ShardedLruCache` L1 with Redis L2 (`fsus:v3:` prefix, 60 s L1 repopulation on L2 hit).
- **Admin Cache Routes**: `GET /api/binary/author/cache/diagnostics`, `POST /api/binary/author/cache/actions` (`warm`/`refresh`, `clear`/`invalidate-all`, `evict`).
- **Known Channel Divergence**: Currently `ClusterTelemetryState` subscribes to and broadcasts `"*"` cache clears on Pub/Sub channel `"fsus:v3:invalidate"`, whereas `TieredL2Cache::invalidate()` publishes single-key invalidations on `"fsus:v3:cache:inv"`. Tracked in [Release Readiness Matrix](../releases/readiness.md).

### 3.3 RUM Web Vitals, OTLP Metrics, Stats & Integrity Self-Healing

- **RUM Ingestion**: `POST /api/binary/telemetry/rum` (`<= 16 KiB`) persists `route`, `lcpMs`, `inpMs`, `cls` (stored as `cls_x1000`), `ttfbMs`, `uaFamily`, and `region` into `v1_rum_beacon`.
- **OTLP/HTTP JSON Export (No Prometheus Scrape Endpoint)**: FsusBlogV3 does **not** expose a `/metrics` Prometheus scrape endpoint. Instead, when `FSUSBLOG_OTLP_ENDPOINT` is configured (plain HTTP only), `fsusblog-server` pushes OTLP/HTTP JSON gauges every `10 s`: `fsus.articles.published`, `fsus.cache.l1_hits`, and `fsus.rum.beacons`.
- **Public Stats & Admin Diagnostics**:
  - Public: `GET /api/binary/stats`, `GET /api/binary/stats/recent-comments` (filters `comment_blocked_region`), `GET /api/binary/stats/regions` (unions `site_traffic_daily` + `v1_rum_beacon`).
  - Admin: `GET /api/ops/health/ready-detail` (alias `/api/binary/author/ops/health`), `GET /api/binary/author/ops/{backup,dangerous-operations/policy}`, `GET /api/binary/author/analytics`.
- **Integrity Check & Repair**: `GET /api/binary/author/integrity`, `GET .../integrity/fix-preview`, `POST .../integrity/fix` (purges expired `v1_security_challenge`, `scoped_pow_consumed`, and `user_session` rows; marks `v1_cluster_node` entries stale `> 10 min` as `'offline'`; releases DB lease before refreshing `PublicSnapshot`).

### 3.4 Article Vault Watcher (`FSUSBLOG_VAULT_DIR`)

- Dedicated `vault_worker` (`10 s` tick) plus manual `POST /api/binary/author/ops/vault/sync`.
- Scans non-hidden `.md` files (`<= 4 MiB`, opened with `O_NOFOLLOW`) outside any DB lease, tracks `(mtime_unix_ms, size)`, parses `---` YAML frontmatter (`title`, `summary`, `published`), and imports/updates articles owned by the earliest enabled admin.
- Automatic Vault ticks trigger `publications.request_background_refresh()`; manual sync waits via `publications.refresh_coalesced()`.

### 3.5 Sandboxed AOT SSR (`/internal/public-aot/*`)

- `GET /internal/public-aot/manifest` (`application/json`) and `GET /internal/public-aot/health` (`application/json`) expose snapshot generation, `FSUSBLOG_VAULT_DIR`, and `FSUSBLOG_AOT_SSR_SCRIPT` readiness.
- `POST /internal/public-aot/render` (admin auth, `text/html`): Returns `503` if `FSUSBLOG_AOT_SSR_SCRIPT` is unset or missing; otherwise executes `node <FSUSBLOG_AOT_SSR_SCRIPT>` via `sys::run_sandboxed_subprocess` (`deny_network=true`, `deny_host_files=true`, `RLIMIT_CPU=5 s`, `RLIMIT_AS=256 MiB`, wall timeout `5000 ms`, max stdout `4 MiB`, read-only access restricted solely to the script path).

## 4. Security & Privacy Boundaries

- All `/api/binary/author/ops/*`, `/api/ops/deployment/*`, and `POST /internal/public-aot/render` routes require admin authentication on canonical `FSUSBLOG_PUBLIC_ORIGIN`.
- Vault scanning reads files with `O_NOFOLLOW` and ignores dotfiles (`.*`), preventing symlink escapes.
- AOT SSR runs under OS network/filesystem isolation (`sandbox-exec` / `rlimit` + `bwrap --unshare-net`) so untrusted render templates cannot exfiltrate data or access host files.

## 5. Verification Entry Points

- `python3 tools/test.py native --filter 'engines.v1_crypto_redis_js_lua'`
- `python3 tools/test.py e2e --tier full --filter test_08_v1_ops_plugins --filter test_09_concurrency_faults` (covers cluster heartbeats, deployment fence activate/drain/readonly, RUM beacons, stats, integrity fix, Vault sync & isolation, 1-slot PG pool contention, and AOT SSR manifest/health)
