# Testing, Concurrency Probes, and Benchmarks

> **Role**: Testing and benchmarking guide
> **Audience**: Contributors, performance engineers, and release verifiers
> **Authority**: Implemented in `tests/selftest.cpp`, `tests/pg_bench.cpp`, `tools/bench_pg18.py`, `tools/verify_pg18_e2e.py`, `tools/bench_http_protocols.py`, `tools/bench_http_arrivals.py`, and `tools/ops-verify-release.sh`.

FsusBlogV3 validates correctness and concurrency invariants across four isolated verification layers—every database test uses a disposable temporary PostgreSQL 18 cluster with guaranteed cleanup.

## 1. Native C++23 Self-Test Suite (`build/bin/fsusblog-selftest`)

Built and executed via `python3 tools/build.py --run-selftest` (runs **42** test suites covering every native module):

- **AEDS, Wire & Checksums**: `test_aeds_and_wire`, `test_aeds_crc16_fold_boundaries`, `test_utf8_ascii_prefix_boundaries`, `test_fixed_huffman_packing_parity`.
- **Cryptography & V1 Primitives**: `test_p256_rfc6979_vectors`, `test_low_level_primitives_and_crypto`, `test_zip_and_image_and_js`, `test_v1_crypto_redis_js_lua`.
- **QUIC v1 / TLS 1.3 / QPACK / HTTP/3**: `test_quic_tls_crypto_and_udp_primitives`, `test_quic_wire_and_packet_crypto`, `test_quic_tls13_handshake`, `test_quic_connection_and_recovery`, `test_http3_qpack_and_connection`, `test_http3_integrated_pipeline` (auto-runs external `curl --http3-only` `ngtcp2`/`nghttp3` interop when available via `FSUSBLOG_H3_CURL`, `/opt/homebrew/opt/curl/bin/curl`, or `PATH`).
- **HTTP/1.1 & HTTP/2 (`h2c`)**: `test_http2_frame_codec`, `test_http2_hpack`, `test_http2_connection_ingress`, `test_http2_request_and_response_fields`, `test_http2_data_windows`, `test_http2_protocol_hardening`, `test_http2_adaptive_transport`, `test_http2_late_completion`, `test_http2_short_write_queue`, `test_http2_inline_control_frames`, `test_http2_output_gather_batch`, `test_http2_interleaved_output_owners`, `test_http1_fragmented_body_pipeline`, `test_http2_integrated_pipeline`, `test_http_pipeline_router_gzip_and_live_reactor`.
- **Markdown, Search & Snapshots**: `test_public_article_timestamp_rendering`, `test_public_article_shell_splice`, `test_markdown_summary_prefix`, `test_markdown_inline_run_boundaries`, `test_wand_lsm_fspt_and_disk_spooled_wide_search`, `test_filtered_list_frame_cache`, `test_tiered_caches_and_projections`.
- **Concurrency & PG Wire**: `test_publication_reaper_lifetimes`, `test_wait_free_striped_rcu`, `test_adversarial_tail_latency_and_reactor_isolation`, `test_pg_incremental_message_reader`, `test_pg_wire_sbo_binary_arrays_and_rowview`, `test_lock_free_primitives_and_hot_paths`.

### Opt-In Selftest Probes

| Environment Variable | Purpose |
| --- | --- |
| `FSUSBLOG_H3_CURL=/path/to/curl` | Forces a specific HTTP/3-capable `curl` binary for live QUIC/HTTP/3 interop |
| `FSUSBLOG_COLD_FIRST_HIT_PROBE=1` | Measures P50/P95 cold HTML/AEDS generation vs. loopback HTTP (`q=1` & `q=8`) |
| `FSUSBLOG_COLD_FLIGHT_CONTENTION_PROBE=1` | Verifies SingleFlight deferred follower frees worker slots without starving unrelated routes |
| `FSUSBLOG_COLD_LANE_PROBE=1` | Verifies isolated 4-worker `cold_work` lane and `503` overflow bound |
| `FSUSBLOG_SEARCH_BENCH_COMPARE=1` | Compares 1-worker vs. 4-worker cold synthetic search index rebuild medians |
| `FSUSBLOG_SEARCH_OVER_CAP_SELFTEST=1` | Exercises over-cap disk-spooled search corpus edge conditions |

## 2. Isolated Vanilla PostgreSQL 18 Benchmark & Wire Probes (`tools/bench_pg18.py`)

Requires `build/bin/fsusblog-pgbench` (`python3 tools/build.py --pg-bench`) and PostgreSQL 18 (`PG_BIN` optional). Spins up a clean vanilla PostgreSQL 18 cluster (Unix socket by default, or TCP with `--tcp`), verifies `EXPLAIN (ANALYZE, BUFFERS)` query plans, and runs native wire/scheduler tests:

```sh
python3 tools/bench_pg18.py
python3 tools/bench_pg18.py --tcp
```

### Opt-In `FSUSBLOG_PGBENCH_*` Probes (`tests/pg_bench.cpp`)

| Environment Variable | What It Verifies |
| --- | --- |
| `FSUSBLOG_PGBENCH_COMPARE_PREWARM=1` | Serial vs. 4-worker snapshot prewarm byte-for-byte parity & timing |
| `FSUSBLOG_PGBENCH_SNAPSHOT_10K=1` | 10,000-article incremental body loading (~20 MiB corpus) + rights-only & category-rename parity |
| `FSUSBLOG_PGBENCH_MIXED_SUMMARIES=1` | Authored vs. generated summary reuse provenance across warm rebuilds |
| `FSUSBLOG_PGBENCH_PROBE_SNAPSHOT_READ=1` | Measures `body_rows_read` / `body_bytes_read` and lease hold time on warm vs. changed rebuilds |
| `FSUSBLOG_PGBENCH_PROBE_SNAPSHOT_LEASE=1` | Confirms DB lease is released before snapshot CPU assembly on a 1-slot pool |
| `FSUSBLOG_PGBENCH_PROBE_BACKGROUND_REFRESH=1` | Holds sole PG slot while issuing 16 background refreshes, verifying coalesced publish |
| `FSUSBLOG_PGBENCH_PROBE_POOL_WAIT=1` | Measures contended slot wait vs. lease hold and async admission on a 1-slot pool |
| `FSUSBLOG_PGBENCH_PROBE_PUBLIC_MEDIA=1` | Pins sole PG connection and verifies zero-DB, zero-handoff public media manifests |
| `FSUSBLOG_PGBENCH_PROBE_HOT_REFRESH=1` | Verifies hot ranking refresh parity & stale-snapshot generation rejection |
| `FSUSBLOG_PGBENCH_PROBE_COLD_FORMAT=1` | Verifies cold HTML/AEDS byte-for-byte parity against prewarmed output |
| `FSUSBLOG_PGBENCH_PROBE_AUDIT_ORDER=1` | Verifies cross-transaction advisory lock ordering & rollback integrity for `v1_audit_log` |
| `FSUSBLOG_PGBENCH_PROBE_PIPELINE_DUPLEX=1` | Exercises 24-command 1.1 MiB / 2.3 MiB full-duplex TCP PG pipeline (`--tcp`) |
| `FSUSBLOG_PGBENCH_PROBE_STEPPED_QUERY=1` | Exercises nonblocking stepped SQL state machine behind a transaction lock (`--tcp`) |
| `FSUSBLOG_PGBENCH_PROBE_QUERY_SCHEDULER=1` | Exercises `PgQueryScheduler` capacity, cancellation, deadline expiry & shutdown (`--tcp`) |

## 3. Isolated PostgreSQL 18 Full E2E Suite (`tools/verify_pg18_e2e.py`)

Runs full end-to-end verification across `fsusblog-cli`, `fsusblog-server`, `fsusblog-plugin-worker`, and PostgreSQL 18 covering schema `plan`/`apply`/`verify`, unified `admin-identity`, Passkey/MFA/Recovery/Refresh/Step-Up, authoring/Canvas/properties/media/exports, comments/appeals/inbox/WebSockets/subscriptions, integrity proofs/checkpoints/appearance, and all 5 V1-Fusion domains over integrated HTTP/1.1 + HTTP/2 (`h2c`):

```sh
python3 tools/verify_pg18_e2e.py
```

### Opt-In `FSUSBLOG_E2E_*` Probes

| Environment Variable | What It Verifies |
| --- | --- |
| `FSUSBLOG_E2E_H2_BENCH=1` | Same-port paired HTTP/1.1 vs. integrated HTTP/2 (`h2c`) loopback comparison |
| `FSUSBLOG_E2E_H2_BULK_QUEUE=1` | Exercises HTTP/2 bulk ZIP export queueing & `RST_STREAM` cancellation |
| `FSUSBLOG_E2E_MEDIA_POOL_CONTENTION=1` | 1-slot pool contention verifying parked async private media listing + `503` timeout while RSS stays live |
| `FSUSBLOG_E2E_SINGLE_PG_SLOT=1` | Restarts server with `FSUSBLOG_DB_POOL_SIZE=1` and exercises cache warm, integrity fix & published import |
| `FSUSBLOG_E2E_BACKGROUND_REFRESH=1` | Verifies scheduled revision and automatic Vault import reach public routes without manual refresh |
| `FSUSBLOG_E2E_PAUSE_EXPORT=1` | Pauses local export fixture to verify maintenance progress, running cancellation & fenced write-back rejection |
| `FSUSBLOG_E2E_PUBLISH_CONTENTION=1` | 8 concurrent barrier-synchronized draft publishes verifying gap-free transparency chain & rollback |
| `FSUSBLOG_E2E_SCHEDULED_HEAD_BATCH=1` | 5 due scheduled drafts verifying coalesced batch transparency head & fault rollback |
| `FSUSBLOG_E2E_AUTHOR_TEXT_BATCH=1` / `FSUSBLOG_E2E_PROPERTY_TEXT_BATCH=1` | Multi-batch author text & property posting index rebuild verification |
| `FSUSBLOG_E2E_VAULT_ISOLATION=1` | Pauses automatic Vault import and confirms scheduled articles still publish independently |
| `FSUSBLOG_E2E_MIXED_ARRIVALS=1` | Fixed-arrival 50 req/s mixed workload smoke (`tools/bench_http_arrivals.py`) covering RSS, articles, private media, publishes & ZIP exports |

## 4. Standalone Protocol & Arrival Benchmarks

- **Paired HTTP/1.1 vs. HTTP/2 (`h2c`) vs. HTTP/3 (`tools/bench_http_protocols.py`)**:
  ```sh
  python3 tools/bench_http_protocols.py http://127.0.0.1:5080 /feed/rss.xml \
    --h3 https://127.0.0.1:5080 --cacert /path/to/cert.pem
  ```
  Verifies byte-for-byte response equality first, then alternates 96-request batches across protocols at `q=1` and `q=8`.
- **Fixed-Arrival Workload (`tools/bench_http_arrivals.py`)**: Separates client scheduling/queue delay from server response duration and reports HTTP errors, timeouts, and drops separately (local diagnostic tool, not a CI latency gate).
