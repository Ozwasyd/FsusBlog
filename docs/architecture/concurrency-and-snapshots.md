# Concurrency, RCU Snapshots, and Caching Architecture

> **Role**: Architecture specification
> **Audience**: Maintainers and performance engineers
> **Authority**: Implemented in `src/base/types.cppm`, `src/sys/sys.cpp{,m}`, `src/http_public/http_engine.cpp`, `src/http_public/server_context.cppm`, and `src/http_public/capabilities_and_snapshot.cpp`.

FsusBlogV3 achieves zero-database-hit public hot reads and strict tail-latency isolation by separating lock-free reactor read paths from bounded, lane-isolated worker pools and off-reactor memory reclamation.

## 1. Reactor & Worker Lane Isolation

### 1.1 I/O Reactors (`src/http_public/http_engine.cpp`)

- **TCP Reactors** (`FSUSBLOG_IO_THREADS`, default `clamp(cores, 2, 8)`):
  - Each reactor owns a `sys::EventPoller` (`kqueue` with batched change registration on macOS; `epoll_create1` on Linux), a flat direct-indexed `FlatConnTable` (vector up to `fd < 65536` + overflow map + dense `active_fds`), Vyukov `LockFreeMpscQueue`s for `incoming_clients`, `completed` and `completed_file_reads`, and a `paced_heap` min-heap for paced `sendfile` timers.
  - The reactor consumes queue payloads in place. A callback owns the node until return or unwind, including during a nested drain. A preempted producer between the head exchange and link never makes the live reactor spin. Only shutdown waits for unfinished links.
  - Poller wake mode is immutable. TCP, QUIC and the PostgreSQL scheduler arm one atomic flag before the last queue check. Publishing either joins the release sequence observed by the check or consumes the arm and signals the kernel once. An unconditional poller rearms only after the corresponding kernel event is consumed.
  - On Linux with `io_threads > 1`, each reactor binds its own `SO_REUSEPORT` listener; on macOS with `io_threads > 1`, an acceptor thread round-robins sockets into `incoming_clients`; with `io_threads == 1`, reactor 0 accepts directly.
- **UDP HTTP/3 Reactor**: 1 dedicated thread with `LockFreeMpscQueue<CompletedH3Resp>` handling up to `4096` QUIC connections.
- **File workers**: Four dedicated workers serve HTTP/1.1 over TLS, HTTP/2 and HTTP/3 through the same bounded read queue. A shared semaphore limits outstanding and buffered payloads to 128 slots of 64 KiB. The worker holds the descriptor through the read, including cancellation. Only the owning reactor consumes the result, after checking the connection and read identity. TCP completions use stream ID zero for HTTP/1.1 and a nonzero stream ID for HTTP/2.
- **Inline Nonblocking Fast Path**: `GET`/`HEAD` requests matching routes with `RouteMetadata::nonblocking_fast_path == true` execute directly on the reactor thread (`req.on_reactor_thread = true`). If a handler encounters a cold cache miss, bulk export, or any eligible dynamic gzip payload, it returns `Response::defer_to_work_pool(lane)` without touching blocking locks or PostgreSQL. Precompressed gzip still serves inline on the reactor. Routes that also set `noexcept_fast_path` return HTTP/AEDS errors directly on the reactor and skip the handler `try`/`catch` landing pad. Worker continuations still translate exceptions.

### 1.2 Isolated Worker Lanes & Parked Continuations

| Execution Path | Thread Count | Queue Capacity | Shutdown Policy | Purpose |
| --- | --- | --- | --- | --- |
| `general_work` (`WorkerLane::General`) | `FSUSBLOG_WORK_THREADS` (auto `clamp(cores*2, 8, 32)`) | `4096` | Drain (`close(true)`) | Authenticated queries, mutations, DB-backed reads, eligible dynamic gzip, resumed deferred continuations |
| `cold_work` (`WorkerLane::ColdArticle`) | Fixed `4` | `clamp(query_permits, 1, 4096)` (default `256`) | Drop (`close(false)`) | Cold article AEDS/HTML misses (1:1 with `ColdArticleCache::render_sem_{4}`) so slow renders cannot starve general workers |
| `bulk_export_work` (`WorkerLane::BulkExport`) | Fixed `3` | `6` (`prune_cancelled = true`) | Drop (`close(false)`) | Bulk ZIP exports (`/api/binary/author/content/export`), guarded by shared `BulkSendBudget` (`256 MiB`) |
| `deferred_work` (parked) | `0` workers while waiting | `PgPool` async cap `256` | Cancel on disconnect/stop | Parks HTTP/1.1 & HTTP/2 private media list requests on `PgPool::acquire_idle_async` + `PgQueryScheduler`, holding only `HeldAdmission` permit |
| `deferred_registration` (parked) | `0` workers while waiting | Bounded by `query_permits` | Cancel on disconnect/stop | Parks cold-article SingleFlight followers on `InFlight::waiters`; leader resumes followers via reactor connection/stream fence |

The `fsus.http.work` module keeps the six-entry bulk queue separate so only exports take a mutex to compact cancelled entries. General, cold and file queues use bounded MPMC rings. Each 256-byte slot includes a sequence number and space for a 224-byte callable. Construction and movement must be nonthrowing. Producers construct directly in reserved slots, then publish the slot and advance a wake generation. Workers sample the generation before a final queue check and wait only while it remains unchanged. The generation uses the native wait type of the supported libc++ builds (signed 32-bit on Linux and signed 64-bit on macOS). This allows a single notification to address one parked worker directly. Lifecycle flags occupy a separate cache line from the counter.

A producer that publishes behind a missing earlier slot can wake a worker too soon. The producer filling the gap checks the reservation tail after acquiring prior publications and wakes all waiters if it may have unblocked multiple tasks. Shutdown closes the producer gate, waits for admitted publications and then drains or discards queued work. Handler exceptions remain contained at the worker boundary.

All HTTP versions use the same worker dispatch and lease checks. Immediate replies transfer the request directly to the owning reactor. A parked request keeps its admission permit and a reference to the running server. Its completion can be claimed once. Stopping the listener permanently closes that run's callback gate before joining workers or destroying reactor queues. A new listener receives a fresh gate, so a late reply cannot post work to the new pool.

## 2. Wait-Free Striped RCU & Off-Reactor Reclamation

Defined in `src/base/types.cppm` (`WaitFreeStripedRcu<T, NumStripes, NumSlots>`):

- **Hot Read Paths**: `Publications::snap_rcu_` and `hot_rcu_` use `64` cacheline-aligned stripes and `128` slots (`FilteredListFrameCache`, `proof_key_fingerprint_rcu`, WAF compiled rules, and Aho-Corasick filter snapshots use the same primitive with `16×16`).
- **Wait-Free O(1) Readers**: Each thread hashes onto a stripe, performs one `fetch_add(1, acquire)` on `stripe.head` (top 8 bits = active slot index, low 56 bits = entry count), loads `slots[idx].ptr`, and completes with one `fetch_add(1, release)` on `stripes[st].exits[idx]`. Zero locks, zero CAS loops.
- **Off-Reactor `reaper_thread_`**: Runs every `25 ms` (and on shutdown) inside `Publications`, calls `try_reclaim_retired()` on both RCUs, transfers displaced `shared_ptr<const void>` into `retired_objects_`, and destroys entries outside locks only when `use_count() <= 1`. Large `PublicSnapshot` teardowns therefore never stall network reactors.
- Public media transfers hold a weak snapshot owner and its address. At each existing revocation check, the reactor checks the lease, compares the owner and address with the guarded snapshot, and confirms the current publication address. The guard keeps the owner comparison safe during a concurrent snapshot swap.

## 3. Immutable `PublicSnapshot` Lifecycle & Incremental Loading

### 3.1 Generation Formula & Coalesced Refresh

- The public generation is a positive, opaque 53-bit identity derived from the ordered visible article IDs, revisions, and publication IDs, plus taxonomy, configuration, and site-page revision inputs. It is compared for equality, not order. Removing an older publication changes this identity even when the maximum publication ID is unchanged. A refresh with the same inputs may retain the identity.
- **Coalesced Refresh (`Publications`)**:
  - Interactive writes (`publish`, `retract`, manual Vault sync, site config/page publish) call `refresh_coalesced(pool)`: atomically bumps `requested_epoch_` and coalesces concurrent callers onto a single in-flight or follow-up candidate build.
  - Background triggers (scheduled publishing, automatic 10 s Vault sync) call `request_background_refresh()` to wake `snapshot_worker` asynchronously without holding up background commits (1 s backoff on failure while retaining pending epoch).
  - Readers continue serving the previous immutable `PublicSnapshot` throughout candidate construction; a candidate is swapped into `snap_rcu_` only after a final `lease_.require_current()` fence.

### 3.2 Pipelined Repeatable Read & Incremental Body Loading

Inside `load_snapshot_inputs()` (`src/http_public/capabilities_and_snapshot.cpp`):

1. Acquires a pooled DB connection (`DbClass::Background` at startup, `DbClass::PublicRead` on refresh) and checks optional table existence through cached `table_flags_bits_`.
2. Pipelines `BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY` with the metadata queries using streaming row views. A warm article manifest omits `JOIN public.article_revision` and the title, body, and author summary. It shares an immutable text owner for the title, Markdown, and final summary when `(id, revision, published_generation)` still matches. The manifest reads the SHA-384 cover digest directly from the current publication's cover row. Fresh fallback summaries are derived after returning the database connection and before the text is shared.
3. The same pipeline takes up to eight recent publication IDs above the previous snapshot's raw publication watermark using the publication ID index, then loads the visible revision bodies in that window. Each body must match a missing manifest entry's article ID, revision, and publication ID. Remaining entries are loaded via `unnest($1::int4[]) WITH ORDINALITY` in batches of 1,024 inside the same repeatable-read transaction. An ordinary single publication can complete the snapshot read in two wire round trips, including commit.
4. The PostgreSQL connection returns to `PgPool` after commit and before `assemble_snapshot()` performs Markdown rendering, article prewarming, feeds, sitemap, and search indexing. The tag edge query streams two signed IDs packed into one binary integer. Assembly groups these edges by visible article slot after releasing the connection, then resolves tags from the same database snapshot. Article records carry tag IDs and names in tag ID order. Exact tag metadata responses read descriptions from the snapshot's tag dictionary.
5. Global literal list filters scan a contiguous array of borrowed title and summary views in article slot order or popularity order. The snapshot owns the immutable text for every view and only resolves full article records for matches.
6. The popularity order sorts descending by views and then descending by article ID. An unchanged article and view sequence reuses the prior order. For large lists with sparse changes, assembly merges a bounded set of new ranking keys into the prior order after checking all article IDs against the preceding snapshot. A single leading article can shift the previous slots by one. Small lists with changed inputs, denser updates, and other membership or slot changes use the packed full sort.

> **Operational invariant**: Warm builds reuse revision text by `(article_id, revision, published_generation)`. In-place maintenance edits to a published title, Markdown body, or author summary must create a new revision or restart `fsusblog-server`.

## 4. Multi-Tier Caching & Deduplication

The snapshot owns one raw representation and, when compression is beneficial, one gzip representation of each feed, sitemap, public site-page frame, and taxonomy exact-metadata frame. Category and tag metadata routes borrow those frames from the current snapshot. Generations share the immutable site-page projection when the page inputs and shell match. The projection includes AEDS, both HTML locales, and configured state, and requests borrow its bytes through the current snapshot.

Sitemap assembly writes site routes, articles and taxonomy URLs directly into pages of up to 45,000 entries, preserving the snapshot order of articles and taxonomy entries. Fixed pages with a content frame appear in the declared order of about, privacy, guidelines, and copyright across snapshot rebuilds. A single page is served at `/sitemap.xml`. Larger sets expose a sitemap index and numbered pages. Generations share the immutable sitemap bytes when the origin, ordered URLs, and rendered UTC dates match. In a numbered sitemap, matching route group sizes also let generations share individual unchanged pages when another page changes.

| Cache Layer | Structure & Budget | Concurrency & Behavior |
| --- | --- | --- |
| **Tier-1 `prewarmed_articles`** | Newest `kArticlePrewarmLimit = 1200` published articles per snapshot | Built in parallel via `sys::run_bounded_cpu_batch` (`FSUSBLOG_SNAPSHOT_PREWARM_WORKERS`, max 16, adaptive chunking). Reuses `PublishedArticleArtifact` across generations when the template, appearance, SEO, cover, and metadata match and the Markdown bodies are equal. Markdown in a shared revision owner compares by storage identity. Markdown in distinct owners compares by contents. Top 20 also cache rendered `body_html`. |
| **Tier-2 `ColdArticleCache`** | 64-shard LRU; cgroup-aware cap `clamp(avail_mem / 8, 8 MiB, 96 MiB)` (min `64 KiB`/shard) | Keyed by `(article_id << 1) \| format`. Reactor probes a wait-free hashed shard index (open addressing, load factor ≤ 0.5) and borrows a hit through the shard RCU pin. Misses offload to `cold_work` and use per-key SingleFlight with `counting_semaphore<4>`. A successor snapshot can share ordinary HTML for a still-published cold article when its revision text, publication time, prepared body, cover, and shell match. It can share raw and gzip AEDS when the revision text, binary metadata including views, and media marker match. The detail response uses the current snapshot's generation header. Each successor shard accounts for the shared bytes within its own budget. Evictions destroy outside shard lock. |
| **`HotArticlesProjection`** | Separate RCU storing sizes `1..100` + SHA-256 ETags + gzip | Every `30 s`, reads `(id, views)` from PostgreSQL and returns the database connection before assembling the ranking. Identical ordered IDs and views retain the current projection when it belongs to the same immutable snapshot. Changes rebuild the frames and swap through `store_hot_if_current()`, which checks snapshot identity even when numeric generations match. |
| **`RelatedReadingLru`** | 256 entries per snapshot, up to 121 candidates per shared category or tag | The reactor serves cached AEDS and gzip frames by borrowing the blob through the table RCU pin. On a miss, a worker scores the first 121 positions from each matching taxonomy list. The snapshot uses the same lists for pagination and taxonomy counts. The worker borrows reasons from the immutable snapshot, and selects the best six by descending score, then descending article ID. The last matching tag supplies the reason. Neighbor-only requests borrow a snapshot-preencoded chronological frame on the reactor and bypass the LRU. Writers publish a 64-slot pointer table, copy only the mutated 4-way bucket, and free a replaced bucket after every table that still points at it leaves the RCU grace period. |
| **`FilteredListFrameCache`** | 64-slot `WaitFreeStripedRcu<Table, 16, 8>`, max `32 KiB`/frame | Hot filtered home/archive/taxonomy AEDS pages use lock-free lookups and second-observation admission. A worker prepares gzip once per cached frame. The reactor serves identity and prepared-gzip hits by borrowing the cached frames through the table RCU pin, and defers the first gzip miss. After a reactor admission, the same borrow path serves the newly cached identity frame. Uncached latest/oldest taxonomy pages without keywords slice snapshot postings directly. On large snapshots the reactor encodes only bounded indexed pages, leaving scans and larger frames to workers. |
| **`SessionProjection`** | 16-shard LRU, max `65,536` entries | Positive TTL: `15 s` reader, `5 s` admin; negative TTL: `2 s`. Bypassed when `require_permission_header=true` or on explicit invalidation. |
| **`BoundedSearchFrameCache`** | 512 entries / `8 MiB` max per `PublicSearchEngine` (32 entries / `512 KiB` per shard) | SingleFlight coalesces raw `PublicSearchV2` frames. The reactor borrows a cached hit through the shard RCU pin and defers the first gzip miss. Gzip-capable worker GETs evaluate eligible cached frames once. Retained raw and gzip buffer capacities share the shard budget. |
| **Optional Redis L2 (`TieredL2Cache`)** | 4096-entry L1 + Redis RESP2/3 (`FSUSBLOG_REDIS_URL`, prefix `fsus:v3:`) | Read-through repopulating L1 for `60 s`; Pub/Sub invalidation subscriber on `fsus:v3:invalidate`. |

When a snapshot prewarms an ArticleDetail AEDS frame from 256 KiB through 4 MiB, it performs one level-1 LZ77 search. The encoder selects the lower bit cost of fixed and dynamic Huffman coding for each block, including the dynamic header, and buffers at most 128 KiB of tokens per active encode. The LZ77 window continues across blocks. An admitted gzip member is stored alongside the raw frame and reused with the artifact. Cold article rendering uses the ordinary level-1 encoder and decodes to the same AEDS frame as prewarmed responses.

When only the view count changes on a large prewarmed ArticleDetail with admitted gzip, matching revision text, metadata, and shell inputs allow the refresh to copy the existing HTML and patch the AEDS frame. The first such refresh can place the view count and AEDS checksum in an initial stored DEFLATE block. Later refreshes copy the gzip member, update the stored prefix and trailer checksum, and reuse the encoded suffix. A prefix that fails gzip admission leaves the whole-frame encoder selected for subsequent view changes to the same article artifact. Changed publication, revision, or rendering inputs build a fresh artifact under the usual snapshot publication fence.

The [public article SFC renderer](vue-sfc-artifacts.md#public-article-route) uses at most 32 of the existing Tier-1 slots by default and adds no cold rendering work. An explicit article ID can replace that selection with a single slot beyond the Tier-1 limit. Reuse checks include the article's SFC selection so a newly published or withdrawn article can move unchanged articles into or out of the default window.

## 5. Lock-Free Rate Limiting & Admission Control

- **Per-IP GCRA (`ShardedGcraLimiter`)**: `16,384` buckets × `8` ways (`131,072` slots) with a 16-slot thread-local batch lease (`10 ms` window) avoiding atomic contention on hot client IPs. Burst = `max(4, rate_per_sec)`. Excess requests return `429` + `Retry-After: 1`.
- **Concurrency Bulkheads (`ImmediateConcurrencyLimiter`)**: Lock-free CAS permit counters returning `503` + `Retry-After: 1` when saturated:
  - `RatePolicy::Query`: `400 req/s`, `256` permits (on reactor thread, skips atomic acquire while `active_approx < limit - 16`).
  - `RatePolicy::PublicMedia`: `400 req/s`, shares `256` query permits.
  - `RatePolicy::Command`: `60 req/s`, `64` permits.
  - `RatePolicy::PdfExport`: `6 req/s`, `2` permits.
  - `RatePolicy::None`: bypasses rate/concurrency gates (used for health/probes).

## 6. Verification Probes

Full concurrency and fault-injection suites live in `tests/native/integration/test_reactor_tail.cpp` (`reactor.cold_flight_contention`, `reactor.cold_render_isolation`), `tests/native/pg/test_pg_pool_lease.cpp` (`pg.snapshot_lease_release`, `pg.background_refresh_coalesce`, `pg.pool_async_wait_and_cancel`, `pg.pool_wait_worker_contention`), and `tests/e2e/test_09_concurrency_faults.py` (1-slot PG pool contention, paused PDF export cancellation, background refresh & Vault isolation), all executed via `python3 tools/test.py full`. See [Testing and Benchmarks](../development/testing-and-benchmarks.md).
