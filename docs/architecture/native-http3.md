# Native HTTP/3 (QUIC v1 + TLS 1.3 + QPACK) Architecture

> **Role**: Architecture specification
> **Audience**: Maintainers, security engineers, and site operators
> **Authority**: Implemented in `src/core/crypto.cpp{,m}`, `src/http_public/quic_*.cpp{,m}`, `src/http_public/http3_*.cpp{,m}`, `src/http_public/http_engine.cpp`, and `src/server_main/server_main.cpp`.

`fsusblog-server` ships a complete, **zero-dependency**, RFC-compliant native **HTTP/3 / QUIC v1 / TLS 1.3** engine written in C++23 Named Modules (`fsus.crypto`, `fsus.quic.wire`, `fsus.quic.crypto`, `fsus.quic.tls`, `fsus.quic.connection`, `fsus.http3.qpack`, `fsus.http3.connection`). It requires no OpenSSL, BoringSSL, ngtcp2, nghttp3, or quiche libraries.

## 1. Protocol & Cryptographic Coverage

### 1.1 Cryptography (`fsus.crypto`, `fsus.quic.crypto`)

- **Authenticated Encryption**: Hardware-accelerated **AES-128-GCM** and **AES-256-GCM** (ARM64 Crypto Extensions 4-block stitched CTR + 4-way Karatsuba PMULL; x86_64 AES-NI + PCLMULQDQ; constant-time scalar fallback) plus single-block **AES-ECB** for QUIC Header Protection masks.
- **Hashes & Key Derivation**: Hardware-accelerated **SHA-256**, **SHA-384** (FIPS 180-4), **HMAC-SHA256/384**, and RFC 8446 / RFC 9001 **HKDF-Extract / Expand / Expand-Label**.
- **Key Exchange & Signatures**:
  - Constant-time radix-$2^{51}$ **X25519** (RFC 7748, rejecting low-order points) and **P-256 (`secp256r1`) ECDHE**.
  - **ECDSA P-256** (deterministic RFC 6979) and **Ed25519** (RFC 8032) for TLS 1.3 `CertificateVerify`.
  - PEM/DER X.509 certificate chain and private key loaders (`crypto::load_tls_identity_pem`), plus an RFC 5280 self-signed P-256 X.509 v3 generator for isolated loopback tests.

### 1.2 QUIC v1 Transport & TLS 1.3 Handshake (`fsus.quic.*`)

- **Packet & Wire Codec (RFC 9000 / RFC 9001)**:
  - Long Header (`Initial`, `Handshake`, `Version Negotiation`) and 1-RTT Short Header packet protection, packet number reconstruction, coalesced datagrams, and 1-RTT Key Phase rotation.
  - Local Connection ID length `kLocalCidLen = 8` bytes; `max_datagram_size = 1200` bytes.
- **Native TLS 1.3 over QUIC CRYPTO Frames (RFC 8446 / RFC 9001)**:
  - Cipher suites: `TLS_AES_128_GCM_SHA256` and `TLS_AES_256_GCM_SHA384`.
  - Groups: `X25519` and `secp256r1`, with full **`HelloRetryRequest` (HRR)** fallback—allowing seamless interop with clients (such as OpenSSL 3.6+ `curl`) offering post-quantum `X25519MLKEM768` initial key shares.
  - Enforces strict `h3` ALPN negotiation and QUIC Transport Parameters extension (`0x0039`).
  - The server retires the Handshake packet number space when TLS confirms the handshake. Subsequent recovery uses the application space, including retransmission of `HANDSHAKE_DONE`.
- **Loss Recovery, Congestion Control & Pacing (RFC 9002)**:
  - Live `srtt` / `min_rtt` / `rttvar` estimator, packet-threshold and time-threshold loss detection, and PTO probe recovery.
  - NewReno congestion control (initial `cwnd = 14,720` bytes) with token-bucket pacing (`1.25 * cwnd / srtt`).
  - Strict **3x anti-amplification** ceiling prior to client address validation.
  - Adaptive BDP receive-window auto-tuning: under `ServerPressureLevel::Normal`, doubles stream receive window from `256 KiB` up to `4 MiB` and connection window from `1 MiB` up to `8 MiB` when `>= 50%` of the window arrives within `max(2 * srtt, 10 ms)` (cooldown `max(srtt, 2 ms)`).

### 1.3 QPACK & HTTP/3 Framing (`fsus.http3.*`)

- **Stateless QPACK (RFC 9204)**:
  - Full 99-entry RFC 9204 Appendix A static table, shared compile-time Huffman decoder from `fsus.http2.hpack`, and **zero dynamic table** (`SETTINGS_QPACK_MAX_TABLE_CAPACITY = 0`, `SETTINGS_QPACK_BLOCKED_STREAMS = 0`) for **zero cross-stream head-of-line blocking**.
  - Bounds: `MaxBlockBytes = 32 KiB`, `MaxHeaderListBytes = 32 KiB`, `MaxFields = 96`.
  - Pre-encoded static FsusBlog security header block matching HTTP/1.1 and HTTP/2 parity.
- **HTTP/3 Connection Layer (RFC 9114)**:
  - Unidirectional Control, QPACK Encoder, and QPACK Decoder streams; tolerates RFC 9114 GREASE frames and unidirectional stream types.
  - Concurrent bidirectional stream multiplexing (capped by `FSUSBLOG_H2_MAX_STREAMS`, default `64`), trailing `HEADERS`, early HTTP `413` body-cap rejection (`24 MiB`), burst+paced revocable `sendfile_fd` streaming (`OutboundDataFrameChunk = 64 KiB`, `StreamSendHighWater = 256 KiB`, `MaxStreamSendBuffer = 8 MiB`, `MaxBufferedResponseBytes = 8 MiB`), async `WorkPool` offload with `RESET_STREAM` cancellation, and graceful `GOAWAY`.
  - A complete small request can take ownership of the QUIC receive buffer when it drains the whole buffer at FIN, the buffer capacity is at most `MaxUdpDatagramBytes`, and the HTTP/3 parser has no allocation yet. The drain ends when QUIC reports FIN or returns a short read.
  - Async file reads can group up to 256 KiB within the first MiB of an unpaced send, bounded by available send space and shared 64 KiB file I/O slots. DATA frames retain the 64 KiB limit and each frame checks revocation and pacing. A peer cancelling the response cancels its pending file read and releases the window.

## 2. Dedicated UDP Reactor & Security Parity

- Runs on a dedicated nonblocking UDP reactor thread inside `HttpServer`:
  - Up to `kMaxQuicConnections = 4096` concurrent QUIC connections.
  - Batched datagram ingress (`sys::udp_recv_batch`, `recvmmsg` on Linux, nonblocking loop on macOS) reading batches of `64 × 2048 B` datagrams (up to 4 batch rounds per reactor turn).
  - Linux egress can send consecutive equal-size datagrams to one endpoint as a segmented `sendmmsg` entry. It preserves original packet boundaries and reports the accepted original prefix, with ordinary sends available for unaccepted datagrams when a group is rejected.
  - Lock-free `LockFreeMpscQueue<CompletedH3Resp>` for worker-lane completions.
- **Full Pipeline & Security Parity**:
  - Shares the identical `Router`, inline `PublicSnapshot` fast path (`GET`/`HEAD` with empty body), `general_work` / `cold_work` / `bulk_export_work` pools, GCRA per-IP rate limiters, `ImmediateConcurrencyLimiter`, pre-route V1 WAF shield, and canonical origin checks.
  - Enforces `:scheme == "https"` and marks `req.is_https = true` (`prepare_h3_request`).
  - Uniformly enforces **RFC 8470**: `Early-Data: 1` on `POST`/`PUT`/`DELETE` fails closed with `425 Too Early`.
  - Receives `ServerPressureLevel` feedback every `100 ms`: under `High` pressure, clamps BDP receive windows back to `256 KiB` / `1 MiB`, throttles bidirectional stream replenishment headroom (`Normal: base`, `Elevated: max(8, base/2)`, `High: max(4, base/4)`), and tightens idle timeout while honoring the RFC 9000 `>= 3 * PTO` floor.
  - When active and `FSUSBLOG_ALT_SVC=1` (default), advertises `Alt-Svc: h3=":<local_h3_port>"; ma=86400` on HTTP/1.1, HTTP/2, and HTTP/3 responses.

## 3. Configuration & Fail-Closed Startup Rules

All TLS and HTTP/3 settings are validated **before** connecting to PostgreSQL (`src/server_main/server_main.cpp`):

| Variable | Default | Allowed / Constraints | Behavior |
| --- | --- | --- | --- |
| `FSUSBLOG_TLS_CERT_PATH` | unset | PEM cert chain file, `1..524,288 B` | Must be paired with `FSUSBLOG_TLS_KEY_PATH` (setting only one fails closed) |
| `FSUSBLOG_TLS_KEY_PATH` | unset | ECDSA P-256 or Ed25519 PEM/DER, `1..65,536 B` | Validated at startup via `crypto::load_tls_identity_pem` |
| `FSUSBLOG_HTTP3` | `1` if cert+key set, else `0` | bool | Explicitly setting `1` without both TLS paths fails closed |
| `FSUSBLOG_HTTP3_PORT` | `0` (auto) | `0..65535` | `0` binds UDP on the TCP listener port (falling back to ephemeral UDP only when TCP port is also `0`); explicit port bind failure aborts startup |
| `FSUSBLOG_ALT_SVC` | `1` | bool | Emits `Alt-Svc: h3=":<port>"; ma=86400` on H1/H2/H3 when HTTP/3 is bound |
| `FSUSBLOG_H2_MAX_STREAMS` | `64` | `4..64` | Sets initial QUIC `max_concurrent_bidi_streams` ceiling |

Example startup:

```sh
export FSUSBLOG_TLS_CERT_PATH="/etc/ssl/certs/blog.example.com.pem"
export FSUSBLOG_TLS_KEY_PATH="/etc/ssl/private/blog.example.com.key"
export FSUSBLOG_HTTP3=1
export FSUSBLOG_HTTP3_PORT=443
export FSUSBLOG_ALT_SVC=1
./build/bin/fsusblog-server --host 0.0.0.0 --port 443
```

Startup banner confirms active protocols:
`[fsusblog-server] Listening on 0.0.0.0:443 (protocols=http/1.1+ws+h2c+h3, h3=udp:443, ...)`

## 4. Interoperability & Verification

- **Unconditional CI Coverage**: `python3 tools/test.py native --filter 'quic.*' --filter 'http3.*'` (`fsusblog-test-native`) runs 6 native QUIC/TLS 1.3/QPACK/HTTP/3 test cases (`quic.tls_crypto_udp_primitives` through `http3.integrated_pipeline`) on both Linux x86_64 and macOS ARM64.
- **External `ngtcp2`/`nghttp3` Interop**: `http3.curl_interop` detects an HTTP/3-capable `curl` (via `FSUSBLOG_H3_CURL`, `/opt/homebrew/opt/curl/bin/curl`, or `PATH`) and runs strict `--cacert --http3-only` end-to-end checks verifying `GET`, `HEAD`, `--compressed` dynamic gzip, 128 KiB paced `sendfile_fd`, 2 MiB binary `POST` echo, 16 multiplexed streams over 1 QUIC connection, and RFC 8470 `Early-Data: 1` -> `425 Too Early` (reports explicit `SKIP` when unavailable unless `--require-h3-interop` is passed).
- **Paired Protocol Benchmark**: Run `python3 tests/bench/bench_http_protocols.py http://127.0.0.1:<H1> http://127.0.0.1:<H2> /feed/rss.xml --h3 https://127.0.0.1:<H3> --cacert <CERT.pem>` to compare HTTP/1.1, HTTP/2 (`h2c`), and HTTP/3 against a live loopback server.
