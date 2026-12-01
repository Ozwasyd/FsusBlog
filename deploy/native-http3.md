# Native HTTP/3 (QUIC v1 + TLS 1.3 + QPACK) Engine

`fsusblog-server` includes a complete, **zero-dependency**, RFC-compliant native **HTTP/3 / QUIC v1 / TLS 1.3** engine written directly in C++23 Named Modules (`fsus.crypto`, `fsus.quic.wire`, `fsus.quic.crypto`, `fsus.quic.tls`, `fsus.quic.connection`, `fsus.http3.qpack`, `fsus.http3.connection`). It requires no OpenSSL, BoringSSL, ngtcp2, nghttp3, or quiche runtime dependencies.

## Architecture & Protocol Coverage

- **Cryptography (`fsus.crypto`)**:
  - Pre-expanded, zero-allocation hardware-accelerated **AES-128-GCM** & **AES-256-GCM** (ARM64 Crypto Extensions `AES+PMULL` / x86_64 `AES-NI+PCLMULQDQ` + constant-time scalar fallback).
  - **SHA-256** (HW/SW), **SHA-384** (FIPS 180-4), **HMAC-SHA256/384**, and TLS 1.3 **HKDF-Extract / Expand / Expand-Label**.
  - Constant-time radix-$2^{51}$ **X25519** (RFC 7748, low-order public key rejection) and **P-256 ECDHE** key exchange.
  - **ECDSA P-256** (RFC 6979) and **Ed25519** TLS 1.3 `CertificateVerify` signing, PEM/DER X.509 chain & private key loaders, plus RFC 5280 self-signed X.509 v3 generator for isolated testing.
- **QUIC v1 Transport (`fsus.quic.*`, RFC 9000 / 9001 / 9002)**:
  - Long Header (Initial / Handshake / Version Negotiation) and 1-RTT Short Header packet protection, Header Protection (`AES-ECB` mask), Packet Number reconstruction, coalesced datagrams, and 1-RTT Key Phase rotation.
  - Complete **TLS 1.3 over QUIC CRYPTO frames** (RFC 8446 / RFC 9001): `TLS_AES_128_GCM_SHA256` & `TLS_AES_256_GCM_SHA384`, `X25519` / `secp256r1`, `HelloRetryRequest` fallback (seamlessly interoperates with OpenSSL 3.6+ post-quantum `X25519MLKEM768` ClientHellos), strict `h3` ALPN negotiation, and QUIC Transport Parameters (`0x0039`).
  - **RFC 9002 Loss Recovery, Congestion Control & Pacing**: live RTT/minRTT/RTTVAR estimator, packet-threshold + time-threshold loss detection, PTO probe recovery, NewReno congestion control, token-bucket pacing (`1.25 * cwnd / srtt`), strict `3x` anti-amplification before address validation, and RTT-paced adaptive BDP receive-window auto-tuning (`256 KiB` → `4 MiB` stream, `1 MiB` → `8 MiB` connection) clamped under `ServerPressureLevel::High`.
- **QPACK & HTTP/3 (`fsus.http3.*`, RFC 9204 / RFC 9114)**:
  - Full 99-entry RFC 9204 Appendix A static table, shared compile-time byte-at-a-time RFC 7541 Huffman decoder, zero dynamic table (`SETTINGS_QPACK_MAX_TABLE_CAPACITY = 0`, `SETTINGS_QPACK_BLOCKED_STREAMS = 0`) for **zero cross-stream head-of-line blocking**, and one-shot pre-encoded FsusBlog security headers.
  - Unidirectional Control / QPACK Encoder / QPACK Decoder streams, RFC 9114 GREASE frame & stream tolerance, concurrent bidirectional multiplexing, trailing `HEADERS`, early HTTP `413` rejection, burst+paced revocable `sendfile_fd` streaming, async `WorkPool` offload with `RESET_STREAM` cancellation, and graceful `GOAWAY`.
- **Dedicated UDP Reactor & Security Parity**:
  - Runs on a dedicated non-blocking UDP reactor (`recvmmsg` batched ingress on Linux, non-blocking batch on macOS) sharing the same `Router`, inline snapshot fast-path, `general_work`/`cold_work`/`bulk_export_work` pools, GCRA rate limiters, WAF shield, canonical origin gates, and `ServerPressureLevel` feedback.
  - Enforces **RFC 8470** (`Early-Data: 1` on `POST`/`PUT`/`DELETE` → `425 Too Early`) uniformly across HTTP/1.1, HTTP/2, and HTTP/3.
  - Automatically advertises `Alt-Svc: h3=":<port>"; ma=86400` on HTTP/1.1, HTTP/2, and HTTP/3 responses when active.

## Configuration

Enable native HTTP/3 by providing a PEM certificate chain and an **ECDSA P-256** or **Ed25519** private key (PEM or DER):

```bash
export FSUSBLOG_TLS_CERT_PATH="/etc/ssl/certs/blog.example.com.pem"
export FSUSBLOG_TLS_KEY_PATH="/etc/ssl/private/blog.example.com.key"
export FSUSBLOG_HTTP3=1          # defaults to 1 when both TLS paths are set; fail-closed if 1 without certs
export FSUSBLOG_HTTP3_PORT=443   # optional; defaults to matching the TCP port (--port / FSUSBLOG_PORT)
export FSUSBLOG_ALT_SVC=1        # optional; defaults to 1 (emits Alt-Svc: h3=":PORT"; ma=86400)
```

Startup logs confirm the active protocols and UDP binding:

```text
[fsusblog-server] Listening on 0.0.0.0:443 (protocols=http/1.1+ws+h2c+h3, h3=udp:443, adaptive=on, ...)
```

## Interoperability & Verification

- Native in-process and loopback UDP tests run unconditionally in `fsusblog-selftest` (both Linux x86_64 and macOS ARM64 CI).
- When an HTTP/3-capable `curl` (`ngtcp2` + `nghttp3` + OpenSSL 3.x) is installed (auto-detected via `FSUSBLOG_H3_CURL`, `/opt/homebrew/opt/curl/bin/curl`, or `curl`), `fsusblog-selftest` automatically runs strict `--cacert` end-to-end interop verifying `GET`, `HEAD`, `--compressed` dynamic gzip, 128 KiB paced `sendfile_fd`, 2 MiB binary `POST` echo, 16 parallel streams multiplexed over 1 QUIC connection, and RFC 8470 `Early-Data: 1` → `425 Too Early`.
- Use `tools/bench_http_protocols.py` with `--h3 https://127.0.0.1:PORT --cacert <cert.pem>` to run paired HTTP/1.1 vs HTTP/2 vs HTTP/3 latency and throughput comparisons against a live server.

## Measured Loopback Parity (Apple Silicon, PG 18 `/feed/rss.xml`, `curl 8.20.0` / `ngtcp2` / `nghttp3`)

Paired 96-request batches against one live `fsusblog-server` process (`protocols=http/1.1+ws+h2c+h3`):

| Concurrency | Protocol | Connections | Median P50 | Notes |
| --- | --- | --- | --- | --- |
| `q=1` | HTTP/1.1 (cleartext) | 1 | `0.121 ms` | Baseline keep-alive |
| `q=1` | HTTP/2 (`h2c`, cleartext) | 1 | `0.132 ms` | Single multiplexed TCP stream |
| `q=1` | **HTTP/3 (native QUIC v1 + TLS 1.3)** | **1** | **`0.145 ms`** | Full hardware AES-GCM + QPACK + piggybacked ACK (`+24 µs` vs cleartext H1) |
| `q=8` | HTTP/1.1 (cleartext) | 8–9 | `0.278 ms` | Requires 8–9 parallel TCP sockets |
| `q=8` | HTTP/2 (`h2c`, cleartext) | 1 | `0.169 ms` | 1 TCP connection |
| `q=8` | **HTTP/3 (native QUIC v1 + TLS 1.3)** | **1** | **`0.246 ms`** | 1 QUIC connection with live `MAX_STREAMS_BIDI` replenishment (`< H1 P50` even with TLS 1.3 encryption) |

