# Runtime and Deployment Configuration Reference

> **Role**: Technical reference
> **Audience**: Site operators, deployment engineers, and maintainers
> **Authority**: Authoritative parsing lives in `src/server_main/server_main.cpp`, `src/http_public/capabilities_and_snapshot.cpp`, `src/server_domains/`, `src/cli_worker/`, `src/pg_storage/pg_wire.cpp`, and `src/sys/sys.cpp`. Parity against `src/` is enforced by `python3 tools/check-docs.py`.

Every runtime `FSUSBLOG_*` variable parsed in `src/` is cataloged below. Configuration errors fail closed before `fsusblog-server` opens network listeners or connects to PostgreSQL.

## 1. Shared Parsing & Fail-Closed Rules

- **Booleans** (`parse_bool_env` / `parse_env_bool`): Unset or empty `""` uses the default. Truthy literals: `1`, `true`, `TRUE`, `yes`. Falsy literals: `0`, `false`, `FALSE`, `no`. Any other string throws `std::runtime_error` at startup.
- **Startup locality**: `FSUSBLOG_REACTOR_AFFINITY` and `FSUSBLOG_BUSY_POLL_US` default to `auto`. Unset or empty uses auto-detect. `FSUSBLOG_REACTOR_AFFINITY` also accepts the boolean literals above. `FSUSBLOG_BUSY_POLL_US=auto` probes `SO_BUSY_POLL`; integer `0` disables it.
- **Startup kTLS**: `FSUSBLOG_KTLS_TX` defaults to `auto`. Unset or empty uses auto-detect. The variable also accepts the boolean literals above. Auto and `1` probe Linux `TCP_ULP` `tls` and offload 1-RTT `TLS_TX` only when that probe succeeds. TCP receive always uses the [userspace record parser](../architecture/native-http3.md) to enforce partial-record deadlines, padded record lengths and authenticated key transitions. This setting has no effect on QUIC.
- **Startup MSG_ZEROCOPY**: `FSUSBLOG_MSG_ZEROCOPY` defaults to `auto`. Unset or empty uses auto-detect. The variable also accepts the boolean literals above. Auto and `1` probe Linux `SO_ZEROCOPY` and use `MSG_ZEROCOPY` for memory responses of at least 64 KiB on cleartext and `TLS_TX` sockets.
- **Bounded Integers** (`parse_size_env`): Unset or empty `""` uses the default. Non-empty values require exact base-10 `std::from_chars` within `[min, max]`, else fail closed. *(Exception: `FSUSBLOG_SNAPSHOT_PREWARM_WORKERS` and `FSUSBLOG_SNAPSHOT_SEARCH_WORKERS` check `getenv_opt` without ignoring empty `""`, so an empty value fails closed.)*
- **Strict Origins** (`parse_origin_strict`): Requires `http://` or `https://`, strips trailing `/`, requires non-empty authority with no `/`, `?`, `#`, or `@`, and balanced `[...]` for IPv6 literals.
- **Hex Keys** (`read_env_key32_hex` / `read_env_key48_hex`): Unset or empty `""` disables the gated feature; non-empty values must decode to the exact required byte width (32 B = 64 hex chars for AES-256 KEK / TOTP key; 48 B = 96 hex chars for SHA-384 HMAC / Argon2id pepper keys), else fail closed.

## 2. `fsusblog-server` CLI Flags

Only two command-line flags are accepted (`src/server_main/server_main.cpp`; unknown flags are ignored):

| Flag | Default / Precedence | Behavior |
| --- | --- | --- |
| `--host <ADDR>` | Overrides `FSUSBLOG_BIND_HOST` (default `"127.0.0.1"`) | Bind address for TCP listener and optional UDP HTTP/3 socket |
| `--port <0..65535>` | Precedence: `--port` > `FSUSBLOG_PORT` > `PORT` > `5080` | Bind TCP port (`0` selects an ephemeral port; invalid values fail closed) |

## 3. Core Database, Listener, Transport & Threading (`fsusblog-server`)

| Variable | Default | Allowed / Format | Binary & Fail-Closed Notes |
| --- | --- | --- | --- |
| `FSUSBLOG_DB` | **Required** | `postgres://` URI or `;`-delimited key-value DSN | Required by `fsusblog-server` (DML-only role) and `fsusblog-cli` DB commands (DDL owner role) |
| `FSUSBLOG_BIND_HOST` | `"127.0.0.1"` | IP/host string | Overridden by `--host` |
| `FSUSBLOG_PORT` | `5080` | integer `0..65535` | Overridden by `--port`; falls back to `PORT` if unset |
| `PORT` | *(fallback)* | integer `0..65535` | Used only when `--port` and `FSUSBLOG_PORT` are unset |
| `FSUSBLOG_DB_POOL_SIZE` | `32` | integer `1..128` | Pooled connections (excludes dedicated lease & `LISTEN` connections); also sizes `PgQueryScheduler` |
| `FSUSBLOG_IO_THREADS` | `0` (auto) | integer `0..32` | `0` selects `clamp(cores, 2, 8)` `kqueue`/`epoll` reactors |
| `FSUSBLOG_REACTOR_AFFINITY` | `auto` | `auto` \| bool | Startup probes Linux thread affinity. Auto enables pinning and `SO_INCOMING_CPU` only when the process has at least two affinity CPUs and those calls succeed. `1` pins whenever affinity works, including a single-CPU mask; `0` disables it. macOS and rejected syscalls keep the unbound scheduler. |
| `FSUSBLOG_BUSY_POLL_US` | `auto` | `auto` \| integer `0..1000000` | Startup probes `SO_BUSY_POLL`. Auto uses `50` microseconds only when the process has at least two affinity CPUs and the sockopt succeeds. `0` disables busy-poll. Explicit values apply when the sockopt succeeds. Best-effort `SO_PREFER_BUSY_POLL` and `SO_BUSY_POLL_BUDGET` apply when the kernel and `CAP_NET_ADMIN` allow them; `EPERM` / `ENOPROTOOPT` fall back without failing startup. |
| `FSUSBLOG_WORK_THREADS` | `0` (auto) | integer `0..128` | `0` selects `clamp(cores * 2, 8, 32)` `general_work` threads |
| `FSUSBLOG_HTTP2` | `1` | bool | Enables native shared-port `h2c` prior-knowledge detection (`0` = HTTP/1.1 + WS only) |
| `FSUSBLOG_H2_SHARED_LOOPBACK` | unset | `"1"` compatibility flag | If `"1"` while `FSUSBLOG_HTTP2=0`, fails closed with conflict error |
| `FSUSBLOG_H2_LOOPBACK_PORT` | **RETIRED** | must be unset | If present (even empty), fails closed at startup—`h2c` runs on the main port |
| `FSUSBLOG_ADAPTIVE_TRANSPORT` | `1` | bool | Enables closed-loop `ServerPressureLevel` throttling, H2/QUIC BDP auto-tuning, adaptive framing & idle timeouts |
| `FSUSBLOG_H2_MAX_STREAMS` | `64` | integer `4..64` | Concurrent stream ceiling for HTTP/2 and QUIC bidirectional streams |
| `FSUSBLOG_TLS_CERT_PATH` | unset | PEM cert chain path (`1..524,288 B`) | Must be paired with `FSUSBLOG_TLS_KEY_PATH` (setting only one fails closed before DB connect); enables full-chain native TCP PQ-TLS 1.3 (HTTPS/h2/h1/WSS) + UDP QUIC/HTTP/3 |
| `FSUSBLOG_TLS_KEY_PATH` | unset | ML-DSA-65 (RFC 9881), ECDSA P-256, or Ed25519 PEM/DER (`1..65,536 B`) | Validated via `crypto::load_tls_identity_pem` before DB connect |
| `FSUSBLOG_TLS_PQ_ONLY` | `0` | bool | When `1`, `fsus.tls` server handshakes reject classical-only key shares and require `X25519MLKEM768` (`0x11EC`) or pure `ML-KEM-768` (`0x0201`) |
| `FSUSBLOG_KTLS_TX` | `auto` | `auto` \| bool | Startup probes Linux `TCP_ULP` `tls`. Auto and `1` attach `TLS_TX` after the userspace PQ-TLS 1.3 handshake when the probe succeeds. `0` keeps userspace record encryption. macOS, kernels without `CONFIG_TLS`, and rejected sockopts fall back without failing startup. |
| `FSUSBLOG_MSG_ZEROCOPY` | `auto` | `auto` \| bool | Startup probes Linux `SO_ZEROCOPY`. Auto and `1` send memory bodies of at least 64 KiB with `MSG_ZEROCOPY` on cleartext and `TLS_TX` sockets, retaining `lifetime_guard` until `MSG_ERRQUEUE` completion. `0` keeps copying sends. macOS and rejected sockopts fall back without failing startup. |
| `FSUSBLOG_PG_SSLMODE` | `"prefer"` (or DSN `sslmode`) | `"disable" \| "prefer" \| "require" \| "verify-ca" \| "verify-full"` | Native PostgreSQL 18 `SSLRequest` PQ-TLS 1.3 mode (upgrades to `SCRAM-SHA-256-PLUS` with RFC 5929 `tls-server-end-point` channel binding whenever TLS is active) |
| `FSUSBLOG_PG_SSLROOTCERT` | unset (or DSN `sslrootcert`) | PEM CA bundle path | Trusted root CA certificate for PostgreSQL 18 `verify-ca` / `verify-full` certificate validation |
| `FSUSBLOG_PG_TLS_PQ_ONLY` | `0` | bool | When `1`, `fsus.pg` client TLS handshakes fail closed if PostgreSQL does not negotiate a post-quantum ML-KEM-768 key exchange |
| `FSUSBLOG_HTTP3` | `1` if cert+key set | bool | Explicit `1` without both TLS cert & key fails closed before DB connect |
| `FSUSBLOG_HTTP3_PORT` | `0` (auto) | integer `0..65535` | `0` binds UDP on the TCP listener port (falls back to ephemeral UDP only if TCP port is `0`) |
| `FSUSBLOG_HTTP3_REACTORS` | `1` | integer `1..4` | Separate opt-in Linux UDP reactor count, independent of `FSUSBLOG_IO_THREADS`. Unset or empty preserves one; invalid values fail closed before DB connect. Kernel setup failures retain one or fewer than requested; macOS retains one. Startup logs the requested and active counts for opt-in. |
| `FSUSBLOG_ALT_SVC` | `1` | bool | Advertises `Alt-Svc: h3=":<h3_port>"; ma=86400` on H1/H2/H3 when HTTP/3 is bound |

## 4. Origins, Proxy Trust, Paths & Directories

| Variable | Default | Allowed / Format | Binary & Fail-Closed Notes |
| --- | --- | --- | --- |
| `FSUSBLOG_PUBLIC_ORIGIN` | unset | strict `http(s)://authority` | Locks canonical origin, SEO base URL, admin origin gate, and default Passkey origin/RP ID |
| `FSUSBLOG_PASSKEY_ORIGIN` | `FSUSBLOG_PUBLIC_ORIGIN` | strict `http(s)://authority` | Overrides WebAuthn origin & RP ID (`host_only`); selects `__Host-FsusSession` on `https://` vs `fsus-v2-session` |
| `FSUSBLOG_TRUST_LOOPBACK_PROXY` | `0` | bool | Requires loopback peer (`403`), single valid `X-Forwarded-For` & `X-Forwarded-Proto` (`400`), and `https` proto (`403`) |
| `FSUSBLOG_ADMIN_ENABLED` | `1` | bool | When `0`, all admin surfaces & admin auth fail closed with `404` and admin tables are skipped in schema admission |
| `FSUSBLOG_DATA_DIR` | `"data"` | directory path | Base directory for default media, extension, and checkpoint paths (`fsusblog-server` & `fsusblog-cli`) |
| `FSUSBLOG_PRIVATE_MEDIA_ROOT` | `<data_dir>/private-media` | directory path (`0700`) | Private uploaded media storage (`fsusblog-server` & `fsusblog-cli`) |
| `FSUSBLOG_PUBLIC_MEDIA_ROOT` | `<data_dir>/public-media` | directory path | Published article media storage; non-empty enables public media serving (`fsusblog-server` & `fsusblog-cli`) |
| `FSUSBLOG_WEB_DIST_DIR` | `""` (auto-probed) | directory path | Built frontend `dist/` directory; auto-probes `{web,../web,../../web}/dist/index.html` if empty |
| `FSUSBLOG_WEB_DIST` | `""` | directory path | Fallback alias when `FSUSBLOG_WEB_DIST_DIR` is unset |
| `FSUSBLOG_PUBLIC_ARTICLE_SFC_ID` | unset (automatic) | unset, `0`, or positive int32 | Uses compatible artifacts among the newest 32 published articles by creation order. A positive article ID selects only that article. Set to `0` and restart the server to restore the original article shell. |
| `FSUSBLOG_PUBLIC_ARTICLE_EDITOR_PREWARM` | `1` | bool | Allows speculative comment editor downloads on the SFC article page after the reader is ready. Set to `0` and restart the server to disable prewarming while still loading the editor when requested. |
| `FSUSBLOG_SITE_PAGES` | `""` | directory path | Static fallback directory for `/about`, `/privacy`, `/guidelines`, `/copyright` |
| `FSUSBLOG_SITE_PAGES_DIR` | `""` | directory path | Fallback alias when `FSUSBLOG_SITE_PAGES` is unset |
| `FSUSBLOG_APPEARANCE_ROOT` | `""` | directory path | Directory scanned for `.fstheme`/`.css` and `.fsfont`/`.woff2`; non-empty enables signed appearance activation |
| `FSUSBLOG_SITE_TRAFFIC_REGIONS` | `""` | CSV file (`cidr,code`) | Optional IPv4 + IPv6 CIDR-to-region map (max 512 regions) loaded when traffic collection/display is enabled |
| `FSUSBLOG_EXTENSIONS_DIR` | `<data_dir>/extensions` | directory path | `fsusblog-cli extension` registry directory (`registry.json`) |

## 5. Secrets, Keystore, PKCS#11 HSM & Cryptographic Material

| Variable | Default | Allowed / Format | Binary & Fail-Closed Notes |
| --- | --- | --- | --- |
| `FSUSBLOG_MASTER_KEK_ID` | `"kek-v1"` | string (`1..64 B`) | Primary Key Encryption Key (KEK) identifier embedded in layered AES-256-GCM-SIV `EnvelopeV3` headers (`fsus.keystore::MasterKeyring`) |
| `FSUSBLOG_MASTER_KEK_FILE` | unset | `0600` file path (32 B raw or 64 hex) | Primary 256-bit Master KEK loaded into locked memory (`mlock` / `MADV_DONTDUMP`) for sealing TOTP seeds, signing keys, and anonymous issuer keys |
| `FSUSBLOG_MASTER_KEK_HEX` | unset | 64 hex chars (32 B) | Inline 256-bit Master KEK alternative to `FSUSBLOG_MASTER_KEK_FILE` |
| `FSUSBLOG_MASTER_KEK_PREV_HEX` | unset | comma-separated `id:hex64` list | Retired Master KEKs accepted read-only during zero-downtime key rotation (`fsusblog-cli keystore rewrap`) |
| `FSUSBLOG_ALLOW_CORE_DUMP` | `0` | bool | Production binaries fail-closed disable core dumps (`RLIMIT_CORE=0`, `PR_SET_DUMPABLE=0`, `PT_DENY_ATTACH`) unless explicitly set to `1` for local debugging |
| `FSUSBLOG_TOTP_KEY_HEX` | unset | 64 hex chars (32 B) | Fallback AEAD KEK sealing `mfa_totp` `EnvelopeV3` secrets when `FSUSBLOG_MASTER_KEK_*` is unset (generate via `fsusblog-cli init-secrets`) |
| `FSUSBLOG_RECOVERY_KEY_PEPPER_HEX` | unset | 96 hex chars (48 B; accepts 64 hex) | HMAC-SHA384 & RFC 9106 Argon2id server pepper for `site_recovery_key`; unset disables Recovery Key endpoints (`404`) |
| `FSUSBLOG_ARGON2_MEMORY_KIB` | `65536` | integer `8192..1048576` | RFC 9106 Argon2id memory parameter (KiB) for Recovery Key KDF (enforces >= 8 MiB floor fail-closed) |
| `FSUSBLOG_ARGON2_TIME_COST` | `3` | integer `1..32` | RFC 9106 Argon2id iteration count for Recovery Key KDF |
| `FSUSBLOG_SUBSCRIPTION_HMAC_KEY_HEX` | unset | 96 hex chars (48 B; accepts 64 hex) | HMAC-SHA384 key indexing `site_subscription` emails; optional in server (gates `/subscribe`), **required** by `fsusblog-cli site-subscription` |
| `FSUSBLOG_AUDIT_HMAC_KEY_HEX` | unset | 96 hex chars (48 B) | Persistent 48-byte HMAC-SHA384 key for `v1_audit_log` chain integrity (derives deterministically via HKDF-SHA384 from `MasterKeyring` if unset; never ephemeral) |
| `FSUSBLOG_INTEGRITY_KEYS_JSON` | unset | JSON array | Static `/integrity/keys.json` registry (`keyId`, `publicKey`, optional `algorithm`, `version`, `notBeforeUtc`, `notAfterUtc`, `revokedAtUtc`); invalid JSON fails closed |
| `FSUSBLOG_SIGNING_KEY_ID` | `""` | string | Active FIPS 204 **ML-DSA-65** signing key ID; non-empty activates native publication proof, transparency head, audit checkpoint, and anti-spam model signing |
| `FSUSBLOG_SIGNING_KEY_PATH` | `""` | absolute `0600` file path | ML-DSA-65 PKCS#8 DER or `EnvelopeV3`-sealed private key read via `read_file_secure_0600` (`O_NOFOLLOW`, `0600`/`0400` re-verified on sign); pre-expanded into locked `MlDsa65SigningContext` |
| `FSUSBLOG_SIGNING_PRIVATE_KEY_FILE` | `""` | absolute `0600` file path | `fsusblog-cli publication-transparency` fallback alias for `FSUSBLOG_SIGNING_KEY_PATH` |
| `FSUSBLOG_SLH_SIGNING_KEY_PATH` | `""` | absolute `0600` file path | Offline FIPS 205 **SLH-DSA-SHAKE-192s** root anchor key (`EnvelopeV3` or raw 96 B) used by `fsusblog-cli publication-transparency checkpoint-*` for dual-anchored daily Merkle checkpoints |
| `FSUSBLOG_PKCS11_MODULE` | `""` | shared library path (`.so`/`.dylib`) | Enables runtime POSIX `dlopen` PKCS#11 v3.2 HSM provider (`fsus.pkcs11`, `CKM_ML_DSA`) for `PqSigningProvider` with zero compile/link-time HSM dependencies |
| `FSUSBLOG_PKCS11_SLOT` | `0` | non-negative integer | PKCS#11 v3.2 token slot ID |
| `FSUSBLOG_PKCS11_PIN_FILE` | `""` | `0600` file path | PKCS#11 user PIN read via `read_file_secure_0600` into locked `SecretBuffer` and securely zeroed immediately after `C_Login` |
| `FSUSBLOG_PKCS11_KEY_LABEL` | `FSUSBLOG_SIGNING_KEY_ID` | string | PKCS#11 `CKA_LABEL` identifying the HSM-resident ML-DSA-65 signing key |
| `FSUSBLOG_APPEARANCE_TRUST_KEYS` | `""` | JSON array / `keyId:b64url` list | Pinned ML-DSA-65 public keys trusted to verify `.fstheme`/`.fsfont` (`signature.mldsa65`) bundles fail-closed (self-signed ZIPs are unconditionally rejected) |
| `FSUSBLOG_ANON_MIX_WINDOW_MS` | `3000` | integer `0..60000` | Maximum batching time window (ms) for the PQ ML-DSA-65 anonymous credential mix-pool (`v1_anon_mix_queue` -> `v1_anon_mix_released_ticket`) |
| `FSUSBLOG_ANON_MIX_MIN_BATCH` | `4` | integer `1..256` | Minimum shuffled batch size (padded with constant-time synthetic cover signatures when flushing on window expiry) for the PQ anonymous credential mix-pool |
| `FSUSBLOG_SIGNING_HEAD_ANCHOR` | `""` | string | Public transparency head anchor metadata exposed in integrity APIs |
| `FSUSBLOG_CHECKPOINT_ARCHIVE_PATH` | `""` (CLI: `<data_dir>/checkpoints`) | directory path | Directory storing `head.json`, `latest.json`, and `daily-YYYY-MM-DD.json`; non-empty enables `/integrity/v2/checkpoints/*` |
| `FSUSBLOG_CHECKPOINT_ARCHIVE_SHA256` | `""` | hex digest | Expected checkpoint archive digest metadata |
| `FSUSBLOG_CHECKPOINT_CURRENT_ANCHOR` | `""` | string | Current external checkpoint anchor metadata |

## 6. Feature Capabilities, Search, Snapshot Workers & SEO

| Variable | Default | Allowed / Format | Notes |
| --- | --- | --- | --- |
| `FSUSBLOG_READER_REGISTRATION` | `1` | bool | Enables public Passkey reader self-registration |
| `FSUSBLOG_SITE_PERSISTENT_REFRESH` | `1` | bool | Enables persistent 30-day/90-day refresh cookie rotation |
| `FSUSBLOG_SITE_REFRESH` | `1` | bool | Fallback alias when `FSUSBLOG_SITE_PERSISTENT_REFRESH` is unset |
| `FSUSBLOG_PUBLIC_SEARCH_MODE` | `"server"` | `"server" \| "auto" \| "local"` | Controls client/server public search mode; invalid values fail closed |
| `FSUSBLOG_LOCAL_SEARCH_CORPUS` | `1` | bool | Builds local FSPK v4 search shards (`<= 128` pages / `64 MiB`) |
| `FSUSBLOG_WIDE_SEARCH_CORPUS` | `1` | bool | Builds wide FSPK v4 search corpus (`<= 512` pages / `256 MiB`, disk-spooled > `32 MiB`) |
| `FSUSBLOG_SNAPSHOT_PREWARM_WORKERS` | `0` (auto) | integer `0..16` | CPU-only article prewarm workers (`0` = up to `min(cores/2, 16)`; `1` = serial; empty `""` throws) |
| `FSUSBLOG_SNAPSHOT_SEARCH_WORKERS` | `0` (auto) | integer `0..16` | CPU-only changed-document search analysis workers (`0..16`; empty `""` throws) |
| `FSUSBLOG_PUBLIC_HOT_ARTICLES` | `1` | bool | Enables `/api/binary/article/hot/{size}.aeds` and 30 s hot-ranking refresh |
| `FSUSBLOG_ARTICLE_READ_PROOF` | `1` | bool | Enables verified `8000 ms` dwell article read-proof endpoints |
| `FSUSBLOG_SITE_TRAFFIC` | `1` | bool | Enables cookieless multi-dimensional traffic analytics (`24h/7d/30d/90d`, daily memory-salt HLL UV, referrers, clients, regions, SPA beacon, admin self-exclusion), 10 s flush, and admin analytics endpoints |
| `FSUSBLOG_SITE_TRAFFIC_COLLECT` | `0` | bool | Gates active traffic collection flag alongside `FSUSBLOG_SITE_TRAFFIC` |
| `FSUSBLOG_SITE_TRAFFIC_RETENTION_DAYS` | `180` | integer `30..3650` | Retention period (days) for daily traffic rollup tables (`site_traffic_daily*`, `path`, `referrer`, `client`) |
| `FSUSBLOG_SITE_TRAFFIC_HOURLY_RETENTION_DAYS` | `14` | integer `2..90` | Retention period (days) for hourly traffic rollups (`site_traffic_hourly`) powering `24h` charts and comparisons |
| `FSUSBLOG_PUBLIC_COMMENT_SUBMISSIONS` | `1` | bool | Enables public root comment submissions |
| `FSUSBLOG_PUBLIC_COMMENTS` | `1` | bool | Fallback alias when `FSUSBLOG_PUBLIC_COMMENT_SUBMISSIONS` is unset |
| `FSUSBLOG_SIGNED_IN_COMMENT_REPLIES` | `1` | bool | Enables signed-in comment replies |
| `FSUSBLOG_COMMENT_REPLIES` | `1` | bool | Fallback alias when `FSUSBLOG_SIGNED_IN_COMMENT_REPLIES` is unset |
| `FSUSBLOG_PRIVATE_INBOX_WRITES` | `1` | bool | Enables reader inbox conversation creation and replies |
| `FSUSBLOG_DOCUMENT_EXPORTS` | `1` | bool | Enables async document export worker (2 s tick) and requires `author_document_export` table |
| `FSUSBLOG_PRIVATE_MEDIA_RESUMABLE` | `1` | bool | Enables chunked resumable private media uploads (`X-Fsus-Private-Media-Resumable: 1`) |
| `FSUSBLOG_SEO_TITLE` | `"FsusBlog"` | string | Baseline site title (overridden only when non-empty; runtime DB overrides take precedence) |
| `FSUSBLOG_SEO_DESCRIPTION` | `""` | string | Baseline site SEO description |
| `FSUSBLOG_SEO_AUTHOR` | `""` | string | Baseline site author name |

## 7. PDF Export, Platform Plugins & V1-Fusion Runtime Extensions

| Variable | Default | Allowed / Format | Notes |
| --- | --- | --- | --- |
| `FSUSBLOG_PDF_TOOL_ROOT` | `""` | directory path | Root containing `bin/python3` and `fonts/NotoSansCJKsc-Regular.otf` for sandboxed WeasyPrint (`data/pdf-render.py`); non-empty emits `<meta name="fsus-pdf-export" content="1">` |
| `FSUSBLOG_PDF_TOOL_SHA256` | `""` | SHA-256 hex | Expected SHA-256 digest of `NotoSansCJKsc-Regular.otf` verified inside `data/pdf-render.py` |
| `FSUSBLOG_PLATFORM_PLUGIN_ROOT` | `""` (CLI: `"data/plugins"`) | directory path | Directory holding `<pluginId>.mjs` files for `platform-plugin render` and author plugin preview |
| `FSUSBLOG_AUTHOR_PLUGIN_PREVIEW_ID` | `""` | plugin ID string | Default plugin ID for author draft preview (fallback `"fsus.markdown-preview"`); non-empty injects `<meta name="fsus-author-plugin-preview" content="1">` |
| `FSUSBLOG_PLATFORM_PLUGIN_LINUX` | `0` | bool | Parsed into `ServerCapabilities::platform_plugin_linux` *(reserved; not yet enforced in runtime dispatch)* |
| `FSUSBLOG_PLATFORM_PLUGIN_LINUX_SHA256` | `""` | SHA-256 hex | Parsed into `ServerCapabilities::platform_plugin_linux_sha256` *(reserved; not yet enforced in runtime dispatch)* |
| `FSUSBLOG_NODE_ID` | `"primary-0"` | string | Cluster heartbeat node ID (`v1_cluster_node`) |
| `FSUSBLOG_RELEASE_ID` | `"v3-main"` | string | Active release identifier reported by cluster & deployment fence endpoints |
| `FSUSBLOG_REDIS_URL` | `""` (off) | `[redis://][user:pass@\|pass@]host[:port][/db]` | Enables native RESP2/3 `TieredL2Cache` (`4096` L1 + Redis L2, prefix `fsus:v3:`) and Pub/Sub subscriber (`fsus:v3:invalidate`) |
| `FSUSBLOG_OTLP_ENDPOINT` | `""` (off) | `http://host[:port][/path]` | Plain HTTP only (`https://` disables); pushes OTLP/HTTP JSON metrics every 10 s (default port `4318`, path `/v1/metrics`) |
| `FSUSBLOG_VAULT_DIR` | `""` (off) | directory path | Enables 10 s `vault_worker` Markdown folder sync and fallback directory for `/api/binary/author/ops/vault/sync` |
| `FSUSBLOG_AOT_SSR_SCRIPT` | `""` (off) | JS file path | Script executed under sandboxed `node` (`5 s`, `256 MiB`, no network/host files) by `POST /internal/public-aot/render` (`503` if unset) |

## 8. OS, Build, Frontend Dev & Test Environment Variables

- **OS variables read by C++ runtime**:
  - `USER`: fallback PostgreSQL username in `PgConnectionConfig::parse` (`src/pg_storage/pg_wire.cpp`).
  - `TMPDIR`: directory for `FileFd::create_unlinked_temp()` disk-spooled wide search corpus (default `"/tmp"`, `src/sys/sys.cpp`).
- **Build & Tooling**:
  - `CLANGXX`, `STD_CPPM`, `LIBCXX_DIR`: override compiler/libc++ discovery in `tools/build.py`.
  - `PG_BIN`: override PostgreSQL 18 `bin/` discovery in `tests/support/pg_cluster.py` (used by `tools/test.py`).
  - `FSUSBLOG_CLI_BIN`: override `fsusblog-cli` path in `tools/ops-backup.sh`.
  - `FSUSBLOG_H3_CURL`: override HTTP/3-capable `curl` binary path in `tests/native/integration/test_http3_live.cpp`.
- **Frontend Dev (`web/vite.config.ts`) & Local Demo Launcher (`tools/dev.sh`)**:
  - `FSUS_SERVER_URL` (default `http://127.0.0.1:5080`), `FSUS_WEB_PORT` (default `5173`).
  - `FSUS_DEV_PG_PORT` (default `55432`), `FSUS_DEV_API_PORT` (default `5080`), `FSUS_DEV_WEB_PORT` (default `5173`).
- **Test Runner & Tiers**: Managed via `tools/test.py` (`--tier fast|full|soak|all`, `--filter`, `bench --suite ...`); see [Testing and Benchmarks](../development/testing-and-benchmarks.md).
