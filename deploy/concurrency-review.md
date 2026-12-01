# Concurrency review

Baseline: FsusBlog V3 `f0dd732`. The goal is to remove avoidable waiting, not to remove synchronization required for correctness.

| Path | Current behavior and next decision |
| --- | --- |
| HTTP and WebSocket | Multiple kqueue/epoll reactors serve memory hits; one bounded pool handles general blocking work, and a separate bounded four-worker lane handles cold article renders. Reactors synchronize only with the queue they enqueue into. Measure time to enqueue and queue residence during mixed traffic before sharding queues. |
| Cold article misses | Cache deduplicates the same article and caps renders at four. The cold cache keys flights by article and representation. An AEDS miss builds no HTML, and an HTML miss builds no AEDS; unrelated representations do not wait on each other's flight. Cold entries do not compute the cross-generation fingerprint used only by prewarming. Cache insertion is best effort under allocation pressure, and evicted buffers are released outside the shard lock after followers are notified. Same-representation HTTP followers now register a completion and return their worker slot. They hold the original query admission permit through completion, recheck snapshot identity and instance lease, and return through the reactor’s existing connection-ID fence. Direct synchronous dispatch can still wait. Distinct live cold keys queue on the isolated lane instead of occupying general workers while waiting. The lane has four workers per HTTP server across snapshot generations and at most the configured query permits worth of queued reads (clamped to 1–4096 slots); overflow is a 503. The original query admission and per-snapshot cap still apply. |
| Public article media lists | Read ordered attachment metadata from the same immutable publication snapshot as the article, rather than acquiring a connection on each GET. Existing media rows feed both the file index and the manifest; encoding runs after returning the snapshot-read lease. Responses still use the publication ID check, ordered AEDS format and no-store. |
| Comment roots | Keep live moderation visibility instead of snapshotting comments. One bounded SELECT fetches the root page and at most four visible children per displayed root via the parent/index order; return the read lease before response shaping. Preserve cursor, deleted bodies, block filters and statement timeout. |
| Comment context and replies | Keep the live SQL visibility rules. Context fetches both sibling directions in one bounded SELECT; children fetch parent and page together, distinguishing absent parent from an empty list. Context, children and thread all return their connection before shaping the wire frame. |
| Public stats and navigation | Totals share one live SELECT rather than two. Recent comments, regions and navigation pins keep current lookups but release their database lease before formatting response data. No new cache or freshness window. Recent comments apply the public block filter before choosing the latest 20; aggregate counts are unchanged. |
| Publication and snapshots | Read a coherent database snapshot using one repeatable-read transaction and pipeline. Article prewarming now runs on bounded parallel lanes after the read transaction; readers retain the prior snapshot and no partially built candidate is published. The pooled lease now ends after the committed read phase, before candidate CPU work. The assembly helper takes only owned input and cannot use the database socket. Scheduled publishing and automatic vault sync signal a dedicated coalesced refresh worker after commit instead of waiting. Interactive publish and manual vault sync still wait for visibility. Requests that arrive during a build remain pending for the next candidate; failed background refreshes back off before retrying. Keep candidate publication and lease checks ordered. |
| Snapshot shutdown | After callers stop using the publisher, shutdown drops its queue ownership without waiting for outside shared snapshot owners. Live reclamation still occurs off the network reactor. Outside owners may safely retain immutable snapshots and projections after shutdown. |
| Hot ranking | The refresh copies only IDs and view counts from PostgreSQL, returns the connection, then joins titles and encodes responses in memory. Only publication writers lock during the final identity check/swap; a ranking that finished late cannot overwrite the next snapshot's ranking, even if their numeric generations match. |
| Search | Incremental construction fingerprints and classifies documents in order, reuses immutable unchanged documents, and now analyzes changed documents on bounded parallel lanes. Ranking inputs, LSM merge and corpus page numbering remain deterministic. Search and prewarming reuse one bounded batch implementation and never run nested pools. |
| PostgreSQL | Multiple connections and the wire pipeline already allow concurrency, but waiting for a pool slot occupies a worker. Contended slot wait and lease hold are now measured separately by class. A one-slot control confirms the wait can stall unrelated work when it occupies every general worker. These measurements do not include connection establishment or the initial pool mutex acquisition. Cache warm, integrity repair and published imports release their request connection before waiting for snapshot visibility. Do not parallelize a single transactional protocol stream or remove locks from dependent writes. |
| Audit | The hash chain is ordered by a PostgreSQL transaction lock, held until commit or rollback. An append on an existing transaction reuses it; standalone appends obtain their connection before the audit fence. The options endpoint drops its engine writer lock before auditing and reuses its connection. Only fallback file writes take a process-local audit mutex. |
| Background jobs and exports | Document exports run on their own bounded worker (one renderer at a time, at most two jobs per tick). Claim and write-back are brief protected transactions; file reads, rendering and hashing do not hold a pooled connection or handoff lock. Each write-back is fenced by the exact attempt timestamp, running state and expiry. Before claiming new work, the sole export worker of the current lease owner can requeue abandoned running rows. The main maintenance loop still serializes publishing, author-text, telemetry and cleanup. Automatic Vault sync has one optional independent ten-second worker; filesystem reads and Markdown parsing precede its DB lease, and manual sync still waits for publication visibility. Article and property text posting inserts share one wire sync per group of up to 64 within the existing transactions. |

## Verification

- Existing local PostgreSQL 18 benchmark: `python3 tools/build.py --selftest --pg-bench`, then `FSUSBLOG_PGBENCH_COMPARE_PREWARM=1 python3 tools/bench_pg18.py`.
- The opt-in comparison uses three serial/four-worker pairs in alternating order on the same isolated database. Each run creates a fresh in-memory publication snapshot (not a cold PostgreSQL cache). It checks every prewarmed article's fingerprint, cover flag, raw AEDS/HTML, and gzip bytes. Timing reports the whole snapshot rebuild, not HTTP latency or a CI performance gate.
- To test production impact, compare time to visible publication and reader P99 against a serial run at the same resources and mixed request load. Keep output/error parity, CPU/memory, and queue depth in the record. A faster isolated rebuild does not prove faster user-facing requests.

- Export regression: `python3 tools/verify_pg18_e2e.py` includes DOCX output, recovery of an abandoned claim, and expiry. On a local toolchain with `cc` and an available renderer sandbox, `FSUSBLOG_E2E_PAUSE_EXPORT=1 python3 tools/verify_pg18_e2e.py` additionally controls a local fixture to check maintenance progress, a running export cancellation, and rejection of output returned by the cancelled attempt. It does not benchmark real PDF rendering.

- Search regression: the native selftest compares 1 and 4 workers for full and incremental rebuilds, checking ranked query frames, local and wide corpus bytes, manifests and delta behavior. `FSUSBLOG_SEARCH_BENCH_COMPARE=1 ./build/bin/fsusblog-selftest` also prints same-host medians for three interleaved pairs of cold synthetic search-index rebuilds.

- Connection occupancy: run `FSUSBLOG_PGBENCH_PROBE_SNAPSHOT_LEASE=1 python3 tools/bench_pg18.py`. It reports how long the snapshot read holds its lease and whether a separate query on a one-slot pool completes while the previous snapshot is still current. Connection timing is an observation, not a threshold gate.

- Background refresh: `FSUSBLOG_PGBENCH_PROBE_BACKGROUND_REFRESH=1 python3 tools/bench_pg18.py` holds the sole PostgreSQL connection while issuing 16 background requests, then verifies the worker publishes a complete snapshot after release without any synchronous refresh call.
- Background route regression: `FSUSBLOG_E2E_BACKGROUND_REFRESH=1 python3 tools/verify_pg18_e2e.py` checks a scheduled revision and an automatically imported Markdown file become visible through public routes without an interactive refresh call.

- Single-slot operations regression: `FSUSBLOG_E2E_SINGLE_PG_SLOT=1 python3 tools/verify_pg18_e2e.py` restarts the local test server with one pooled connection and exercises cache warm, integrity repair and a published import. It also checks authentication, auditing, and that the imported article is visible on the next read.

- Audit ordering: `FSUSBLOG_PGBENCH_PROBE_AUDIT_ORDER=1 python3 tools/bench_pg18.py` holds one append open in a local transaction, checks the second append waits until commit, and checks that rollback leaves the next hash link intact. The one-slot HTTP probe additionally verifies an options update appends its audit entry without requesting a second connection.

- Hot ranking regression: `FSUSBLOG_PGBENCH_PROBE_HOT_REFRESH=1 python3 tools/bench_pg18.py` checks exact top-article bytes after updating its score against a one-slot pool. The native test also rejects a ranking from an older snapshot with the same numeric generation.

- Cold representation regression: `FSUSBLOG_PGBENCH_PROBE_COLD_FORMAT=1 python3 tools/bench_pg18.py` compares cold HTML/AEDS against the prewarmed version byte for byte. Native tests also verify the HTML route works after AEDS warming and that one representation can finish while the other is still in flight.

- First-hit sizing: `FSUSBLOG_COLD_FIRST_HIT_PROBE=1 ./build/bin/fsusblog-selftest` reports P50/P95 separately for HTML and AEDS (48 distinct IDs per representation per mode), for direct generation and loopback HTTP with 1 and 8 clients. The HTTP results include dispatch, scheduling and transfer. The direct-vs-HTTP difference is not a measurement of queue time alone; there is no performance threshold.

- Shared worker contention: `FSUSBLOG_COLD_FLIGHT_CONTENTION_PROBE=1 ./build/bin/fsusblog-selftest` inserts a gate in a local cold-cache render and sends two requests for the same key over HTTP. With the same two-worker budget, the blocking control delays the independent worker route until the gate opens; the deferred follower leaves a worker available and lets the route start before release. Tests also cover shared failure, original query permit accounting, and ordered responses on a pipelined socket. This probes scheduling and isolation, not real article latency or peak production concurrency.

- Distinct cold renders: `FSUSBLOG_COLD_LANE_PROBE=1 ./build/bin/fsusblog-selftest` pauses four different renders and queues a fifth. With five general workers, the shared-pool control parks the fifth worker and delays unrelated work. With the dedicated lane, unrelated work starts before release, render concurrency stays four, the queued fifth receives the right response, and a test-only one-slot queue rejects overflow with 503. The normal native test checks both real article routes select this lane.


- PostgreSQL slot contention: `FSUSBLOG_PGBENCH_PROBE_POOL_WAIT=1 python3 tools/bench_pg18.py` holds a single prewarmed connection while two loopback HTTP queries wait for it. The inline route stays responsive. A DB-free worker route starts after release with two workers, and before release with a third worker. The probe reports recent contended wait and subsequent lease hold by class; the artificial hold is not a production latency estimate or a performance threshold.


- Public media manifests: `FSUSBLOG_PGBENCH_PROBE_PUBLIC_MEDIA=1 python3 tools/bench_pg18.py` pins the only connection in the HTTP server's pool and requests the actual public media list route. Populated and empty response frames match the previous ordered SQL result byte for byte; stale IDs still return 404, and all requests stay on the reactor with zero worker handoffs.

- Author text batching: `FSUSBLOG_E2E_AUTHOR_TEXT_BATCH=1 python3 tools/verify_pg18_e2e.py` lets the real background worker index a draft across multiple batches. It checks all term bytes, ordinals, UTF-8/UTF-16 offsets and heading segments. There is no wall-time threshold.


- Property text batching: `FSUSBLOG_E2E_PROPERTY_TEXT_BATCH=1 python3 tools/verify_pg18_e2e.py` verifies multi-batch term bytes, ordinal and UTF offsets, committed revisions and source digest, then rebuilds a shortened value and checks obsolete terms were removed.


- Vault isolation: `FSUSBLOG_E2E_VAULT_ISOLATION=1 python3 tools/verify_pg18_e2e.py` temporarily pauses one automatic import inside the disposable database and verifies that a scheduled article reaches the public snapshot before the import is released. The released Vault import must reach the snapshot too.

## Machine-code checks

- UTF-8 validation retains scalar RFC 3629 rules for constant evaluation, other architectures and the first block containing non-ASCII. On ARM64 Clang, the ASCII scan consumes 32 bytes per iteration. Disassembly of the native module benchmark shows a paired vector load (`ldp q0, q1`), vector OR and `umaxv`; no handwritten assembly is used.
- MacBook ARM64, Clang `-O3` with the standard ARMv8 build flags: seven alternating samples per input, comparing the native module's unchanged scalar validator and optimized entry point. Median ASCII costs for 32 B, 128 B, 1 KiB and 16 KiB were 4.17→1.94 ns, 8.01→3.98 ns, 52.48→15.15 ns and 675.26→181.90 ns. A mixed fixture (one Chinese character every eight bytes) was approximately even beyond 32 B. These are buffer-validation microbenchmarks, not site throughput. Native tests compare the output against scalar at unaligned boundaries with valid sequences, overlongs, surrogates and truncated input.
- AEDS CRC-16 retains the reflected 0xA001 polynomial and 0xFFFF initial state. On little-endian ARM64 Clang builds with PMULL, frames of at least 64 bytes use four independent polynomial accumulators with 64-byte stride. The final fold joins the lanes in wire order; the unchanged scalar routine reduces the remainder and reads the tail. Disassembly shows the `pmull` / `pmull2` instructions. Short frames and other build targets use the original slice-by-eight table.
- Same MacBook, actual module entry point vs scalar, seven alternating medians: 64 B 22.02→11.36 ns, 1 KiB 598.01→44.80 ns, 4 KiB 2488.51→164.16 ns and 16 KiB 9726.25→666.11 ns. Short-frame dispatch added 0.05–0.30 ns at the measured 8/16/32/63-byte points. These numbers cover checksum computation only. The native test verifies the standard check value and bitwise-reference parity for all lengths 0–260 plus larger boundaries across 16 input offsets.
- ZIP CRC-32 (IEEE polynomial) is tuned separately by ISA. ARM64 uses 64/128/256-byte residual stripes with four hardware CRC chains, and XORs carryless products before one hardware reduction. It keeps a short-input scalar-instruction entry and the existing main stripe sizes. x64 uses three independent `pclmulqdq` combines only for 64–511-byte inputs, and retains the original chained merge for larger inputs. Both preserve seed and incremental checksum behavior.
- MacBook ARM64 actual module: 128 B 7.42→5.37 ns, 256 B 15.42→10.65 ns, 511 B 44.07→23.95 ns; 1 MiB approximately flat. Native Linux x64 on Xeon Gold 6230, isolated kernel compiled with the project's ISA flags: pinned-CPU medians: 64 B 28.77→23.28 ns, 128 B 32.59→27.52 ns, 511 B 87.52→81.20 ns. Large x64 samples varied; the medium optimization is not applied there. The before/after fixtures check exact seeded results across 16 alignments and lengths up to 8191. These are checksum timings only, not site throughput.
- Adler-32 keeps the inter-block prefix sums in vector registers instead of horizontally reducing each block. ARM64 accumulates each byte position, then computes weighting once per batch; 255 blocks bound each 16-bit column at `255*255`. Native x64 with SSSE3 uses `pmaddubsw` and `pmaddwd` for byte weights, with an exact single-vector path at 16 bytes and the existing SSE2 fallback. Native benchmark and disassembly confirm widening adds on ARM64 and the intended multiply-add instructions on x64.
- Same-host old/new medians, checksum only: MacBook ARM64 actual module, 4 KiB 376.83→207.48 ns and 64 KiB 6298.46→3305.94 ns; 8 B 3.56→4.17 ns. Native Xeon x64 isolated final kernel, 16 B 19.10→13.25 ns, 4 KiB 528.10→280.48 ns and 64 KiB 8832.49→4647.29 ns. Both benchmark fixtures compare every size through 8191 at 16 offsets with pseudorandom and all-255 data; native tests also cover bounds and long maximal sums.
- Cold article DEFLATE: a compile-time table stores the already-packed length code and its bit width; length and distance fit in one bit-writer append. Match search, cutoff and tie order are unchanged. Comparing seven alternating samples of level-1 gzip on six generated HTML/AEDS files from the real cold snapshot renderer, ARM64 extracted compressor medians improved 3–9%. Native Xeon x64 pinned thread-CPU medians ranged from flat to 8.9% faster (wall samples there were noisy). Removed-copy candidates did not reliably improve the same inputs and were not adopted.
- Compressed bytes match the old implementation across all six files at levels 0, 1 and 6 for gzip, zlib and raw DEFLATE. Full local PostgreSQL 18, first-hit/HTTP and cold-vs-prewarm format checks passed. These figures are for compression, not HTTP speedup. Warm requests already serve compressed bytes without invoking this path.
- DEFLATE dictionary buckets keep the generation and last position in one 64-bit slot, so a hash probe touches one bucket instead of two arrays. The hash still consumes exactly three bytes, using an unaligned two-byte read and one byte, including at the end of input. Native ARM64 disassembly shows the combined bucket load/store. Doubling the match comparison width with two scalar words or SIMD regressed several cold-render samples and was not adopted.
- Seven alternating level-1 gzip samples on the same six HTML/AEDS fixtures: the actual MacBook ARM64 module ranged from 1.2% slower on one AEDS input to 6.8% less CPU time on the largest HTML input (106.39→99.13 µs), with four other fixtures 2–4% faster. Native Xeon x64 isolated compressor used 0.5–12% less pinned thread-CPU time. The old/new gzip, zlib and raw bytes agree on all six fixtures at levels 0, 1 and 6; an additional 300 generated inputs preserve raw bytes at four levels on both architectures.
- ARM64 DEFLATE emits 64-bit output words directly into the grown vector, carrying the high bits of a token that crosses the word boundary. The byte-alignment path is unchanged. In the native module, two alternating seven-pair runs on the same six level-1 fixtures used 13–25% less compression CPU time (the second run: 13–18%). The longest HTML took 95.46→82.77 µs in that repeat. Isolated native Xeon x64 results were mixed on AEDS, so x64 and other targets retain the original 32-bit writer. All six gzip/zlib/raw byte comparisons at levels 0, 1 and 6 and 300 raw fixtures across four levels agreed with the former implementation; ARM64 also passed the comparison under UBSan. These are compression timings, not end-to-end latency.
- ARM64 fixed-Huffman distance encoding now precomputes the complete token and width for distances 1–256 in a 512-byte table. Longer matches retain the previous distance-code formula; x64 keeps the original writer for both ranges because the tested table variants regressed multiple x64 fixtures. MacBook actual-module rerun (level 1, seven alternating pairs) used 1.4–3.4% less compression CPU across six cold HTML/AEDS inputs; this is not an HTTP timing. The new and original match encoders produced identical bytes for all 32,768 distances at four representative lengths under UBSan. Whole-stream before/after checks used 300 raw fixtures and the six renderer fixtures for gzip, zlib and raw DEFLATE.
- Markdown inline rendering copies ordinary text in runs. A 16-byte NEON/SSSE3 nibble-table scan only finds the next parser or HTML-escaping byte; the existing syntax and escaping paths still handle it. Other targets use the same byte classification in a scalar loop. On the MacBook, six synthetic multilingual articles using the actual renderer (eight to 190 sections, 896–37,970 input bytes) used 21–61% less Markdown CPU time. Comparing the full cold HTML artifact (including template and gzip) with only the Markdown object swapped, small fixtures were flat and the two largest used 13–18% less CPU. All six complete HTML and gzip artifacts matched exactly. Native Xeon x64 isolated-renderer medians used 44–72% less CPU on the same inputs; that run does not measure x64 request latency. Checks cover all 256 byte values across 16 starting alignments and 64 byte positions (ARM64 ASan/UBSan and x64 with and without SSSE3), plus exact inline syntax and escaping tests in the native suite.
- Public UTC dates use fixed ASCII output at the existing millisecond precision for years 0000–9999, and the generic formatter outside that range. Article HTML reuses one date string for both the time attribute and the displayed value. The isolated formatter matched 30,000 sampled dates plus explicit epoch, leap-day, precision and year-range boundaries on native ARM64 and x64. Seven alternating medians measured 302.94 µs→41.90 ns with the MacBook's Clang/libc++ and 456.20→57.47 ns with the VPS's Clang/libstdc++. The large MacBook overhead was toolchain-specific and should not be extrapolated to Linux.
- Swapping only the public renderer object in the actual MacBook cold-artifact benchmark kept Markdown CPU within 1.4% and reduced complete uncached HTML artifact CPU by 74–98% across the same six articles, including the template and gzip work. The smallest case was 643.34→10.32 µs and the largest was 871.60→225.48 µs. Each HTML and gzip file matched byte for byte. These are direct generation timings, not HTTP or x64 end-to-end performance.
- HTML shell assembly replaces each first marker in place, appends the existing escaped SEO attributes directly to one head buffer, and borrows the immutable rendered article body when present. The replacement order, escaping and metadata flags are unchanged. Old/new standalone shell comparisons covered public, admin and no-index modes, templates up to 128 KiB, content up to 32 KiB, duplicate content markers and missing head markers. With the smallest and 8 KiB templates, ARM64 shell CPU fell about 17–47%; native Xeon x64 shell measurements ranged from flat to 48% less. Large synthetic x64 templates were allocator-sensitive and are not used for the estimate. Actual MacBook uncached HTML artifact comparisons matched all raw and gzip bytes: the two short articles used 7–9% less CPU, and larger articles were within 2%. These are not HTTP latency measurements.
- RSS dates use a fixed English weekday/month table and UTC seconds, preserving the original millisecond-to-second floor and `+0000` suffix. Years outside 0000–9999 still use the generic formatter. Native ARM64 and x64 standalone tests matched 30,000 sampled dates and explicit epoch, leap-day and year boundaries. The x64 formatter median was 531.98→71.16 ns; the MacBook standalone formatter result was toolchain-sensitive (390.57 µs→44.45 ns), and is not a rebuild estimate. On the MacBook, seven alternating pairs over the same seeded PostgreSQL 18 database (2,000 published articles) changed the cold snapshot median from 42.07 to 39.61 ms and the incremental median from 14.05 to 14.27 ms (approximately flat). All 50 item dates, the build date, the 16,352-byte RSS and the 1,423-byte gzip were identical. The HTTP E2E suite also compares RSS date text to independent formatting of the matching Atom timestamps.
- Sitemap lastmod emits only the UTC day and reuses the most recently rendered day within the snapshot. Entries without a positive timestamp are still omitted; dates outside the four-digit range still use the previous formatting. For isolated sets of 2,000 dates, native ARM64 used 10–26 µs instead of 88–95 µs; native x64 used 13–95 µs instead of 223–287 µs. Both matched 30,000 sampled dates and boundary cases. The MacBook's paired PostgreSQL 18 snapshot measurements were 38.52→38.26 ms cold and 14.68→13.85 ms incremental; only the date kernel's speedup is isolated. All 2,072 dates, the 164,594-byte sitemap XML and 9,411-byte gzip were identical. The HTTP E2E suite also checks the article sitemap date against the matching Atom entry.

## Database optimization baseline

Run these opt-in probes against the temporary, locally seeded PostgreSQL 18
instance. They are neither CI thresholds nor production benchmarks:

```sh
python3 tools/build.py --pg-bench
FSUSBLOG_PGBENCH_PROBE_POOL_WAIT=1 \
FSUSBLOG_PGBENCH_PROBE_SNAPSHOT_READ=1 python3 tools/bench_pg18.py
```

The snapshot probe runs three pairs: an unchanged rebuild followed by a
rebuild after one fresh publication revision. It verifies body and version
changes, logs logical body bytes in the resulting corpus and changed bodies,
and records rebuild time, database lease hold, and time outside that lease.
The current full-read query returns all projected article bodies. The
reported bytes describe that body payload, not complete PostgreSQL traffic,
disk reads, or a future incremental loader's measured traffic. Lease hold
includes query processing, transfer, and row decoding; time outside it is
wall time, not an isolated CPU sample.

MacBook, Unix socket, 2,000 seeded articles: the one-change rebuilds
loaded about 225 KB of logical body payload for 128–158 bytes of changed
body data. Median rebuild time was 19.41 ms (15.09 ms lease hold); an
unchanged rebuild took 18.65 ms (14.98 ms lease hold). The separate
one-slot pool probe confirmed that two database waiters stall a DB-free
general-worker route when only two workers are available. A third worker
lets it start before the lease is returned. The artificial hold duration
does not predict production latency.

Use the same cases to judge the first manifest-based loader and the first
asynchronous pool admission change. The larger 10,000-article fixture,
fixed-arrival mixed workload (hot and distinct cold reads, publishing, and
export), and production-like network and storage measurements remain separate
acceptance work.

### Incremental body reads

A cold build still fetches the full projection in its original pipeline.
A warm build omits bodies from the first projection, then fetches only
missing or changed publication bodies in batches within that same
repeatable-read transaction. Body reuse requires the article ID, revision
and publication ID to match an entry of the immediately previous
snapshot. Revision bodies are immutable on application write paths;
in-place maintenance rewrites of published bodies must restart the
process or use a new revision. Titles, summaries, taxonomy, rights and
media are read afresh, and articles not in the projection are removed.

After returning the database lease, the candidate shares immutable
publication bodies with the prior snapshot instead of copying their bytes.
Changed revisions own separate bytes, and either snapshot can outlive the other.
In three interleaved MacBook PostgreSQL 18 runs per variant with 10,000
articles and about 20.4 MB of body payload, warm rebuild medians went from
56.7 to 52.5 ms unchanged and 57.6 to 54.7 ms with one edit. The cold-build
medians were 195.8 and 197.6 ms. The ~20.4 MB is deduplicated body payload
between adjacent unchanged snapshots, not a measured RSS reduction.
The probe now reports actual article body columns returned by PostgreSQL
(`body_rows_read`, `body_bytes_read`); metadata and wire overhead are
not included. A changed batch adds a query round trip, so fewer body
bytes do not imply lower latency on every data set or network.

On the 2,000-article local fixture, unchanged rebuilds returned zero
article bodies, and one changed revision returned one body (128–158 B
rather than about 225 KB). The changed-revision median was 22.05 ms total
and 17.31 ms with a lease in this run, versus 19.41 and 15.09 ms in the
earlier full-read run. These were separate runs, so they establish read
reduction, not a latency win. Category rename and deletion remained
visible with zero retained bodies refetched. The public media projection
probe and PostgreSQL E2E with HTTP/1.1 and HTTP/2 on one port passed.

### 10,000-article acceptance

```sh
FSUSBLOG_PGBENCH_SNAPSHOT_10K=1 python3 tools/bench_pg18.py
```

This option scales the isolated fixture to 10,000 articles with roughly
2 KiB each and automatically runs the snapshot probe. It checks the
rights-only change on a different article from the category rename, so
the category change cannot mask stale cached rights. It also compares
home, RSS and prewarmed article HTML/AEDS bytes against a full rebuild
from the same database state. The fixture checks logical reads and
output parity, not a fixed latency threshold.

The MacBook run returned one 2,080–2,110 B body for one edit in a
20.42 MB logical body corpus; unchanged rebuilds returned zero bodies.
The one-edit median was 82.58 ms total and 51.62 ms of lease hold. The
full rebuild after the fixture's deletion transferred 20.41 MB of
article bodies and matched home, RSS and all 1,200 prewarmed artifacts.
The rights-only test verifies that changed copy permission and excerpt
limits are reflected in AEDS without rereading the body.

### Asynchronous admission, first slice

The PostgreSQL pool can now queue an asynchronous request for an already
open connection. The queue is bounded at 256 requests and one scheduler
wakes on connection release, prewarm, deadline or cancellation. It honors
the existing per-class caps and skips an ineligible class rather than
blocking the next class behind it. It does not connect or run SQL on the
scheduler; callers must post resumed work to an executor and drain lease
holders before pool destruction. Synchronous acquisition is unchanged.

The pool-wait probe also exercises the actual HTTP server with two fixture
routes that defer and later execute real PostgreSQL queries. It holds the
only connection, checks that both waiters are parked and that an unrelated
worker route answers before release, then verifies both SQL results. It
checks deadline expiry and explicit cancellation while the connection
is still pinned. Production endpoints are not switched yet: the next
slice needs connection-close cancellation and a shutdown-safe resume
handle for the HTTP worker queue. SQL execution remains synchronous.

### HTTP/1.1 private media read pilot

The private media list keeps its original cursor validation, authorization,
owner filter and no-store AEDS response. A ready pool slot is acquired on
the existing worker without a scheduler hop. Under slot contention, the
request holds its original admission permit, parks with a two-second
deadline and resumes on the existing bounded work queue when a connection
becomes ready. It rechecks instance ownership before resumed work.
Connection establishment and SQL are still synchronous once scheduled.
The HTTP/2 and direct-call paths keep the original synchronous behavior.

The opted-in connections observe socket input while parked so EOF,
disconnect and server shutdown cancel ungranted waits. Buffered pipelined
input is bounded; if its cap is reached, the admission deadline still
bounds waiting. A client that half-closes its write side while parked is
treated as disconnected. No other routes opt into this behavior.

To verify the actual authenticated HTTP route under contention, run:

```sh
FSUSBLOG_E2E_MEDIA_POOL_CONTENTION=1 FSUSBLOG_E2E_H2_SHARED=1 \
  python3 tools/verify_pg18_e2e.py
```

The opt-in fixture uses a one-slot pool and locks its temporary media
table. It observes the first authorized query waiting inside PostgreSQL
before sending the second request. The second returns a retryable AEDS
503 before the lock is released, RSS remains readable, and both the
first and a subsequent authenticated request return the original AEDS
bytes after release.

### Duplex PostgreSQL pipeline

Large extended-protocol batches now advance outgoing bytes while draining
incoming rows, rather than writing the entire batch before reading. This
uses readiness polling and nonblocking syscalls on the existing socket;
small batches retain the one-shot send path. Ordering, callback delivery,
one final Sync and draining through ReadyForQuery are unchanged. Errors
that leave the exchange unsynchronized now discard that connection.

```sh
python3 tools/build.py --pg-bench
FSUSBLOG_PGBENCH_PROBE_PIPELINE_DUPLEX=1 python3 tools/bench_pg18.py --tcp
```

The probe sends 24 commands with 1,152 KiB of bound input and reads 2,304 KiB
of rows. It checks order and contents, then makes one callback fail and
verifies that the same connection accepts a follow-up SQL query after the
pipeline drains. This prevents socket backpressure from forcing the two
peers to wait on each other; it is **not** asynchronous SQL on the HTTP
executor. The thread that calls the database still waits for readiness.

### Resumable PostgreSQL message framing

The message framer now separates parsing from transport. It first tries to
borrow a complete message from the 64 KiB receive buffer; otherwise it
retains the partial header or payload and exposes only the writable tail.
Large messages resume directly in a bounded overflow buffer. The existing
blocking and duplex drivers both use this framer; a future readiness
driver can use the same parser without blocking for the rest of a message.
Native tests cover split headers and bodies, coalesced messages, zero-copy
views, and payloads at and above 64 KiB.

### Stepped SQL transport

An already authenticated, idle PostgreSQL connection can now start one
ordinary parameterized query and advance it with nonblocking per-call
sends/receives. The owner waits for the returned socket interests or
reschedules a bounded work slice, and wakes at the query deadline. A
connection with an unfinished exchange is not reusable; cancellation
or transport failure closes it. SQL and callback errors are reported
after draining to ReadyForQuery. This first path uses unnamed statements
and does not yet support COPY, integration with HTTP scheduling, or
nonblocking connection establishment.

```sh
FSUSBLOG_PGBENCH_PROBE_STEPPED_QUERY=1 python3 tools/bench_pg18.py --tcp
```

The probe holds one SQL statement behind a transaction lock, completes a
separate 150 KiB query on the same driving thread before releasing it,
then resumes the first query. It checks overlap rejection, callback
recovery, deadline and cancellation as well.

### Shared SQL readiness driver

A bounded scheduler can now take ownership of already-acquired leases
and drive their stepped queries on one readiness thread. It handles
socket interest, bounded work slices, query deadlines and stop-token
wakes. It returns a synchronized lease before signaling completion,
and discards a cancelled, timed-out or unsynchronized connection.
Callers must drain it before destroying the source pool and must keep
row and completion callbacks short. The scheduler is not yet installed
in any production HTTP route.

```sh
FSUSBLOG_PGBENCH_PROBE_QUERY_SCHEDULER=1 python3 tools/bench_pg18.py --tcp
```

The fixture asserts the scheduler capacity bound, completes an
independent 150 KiB query while another remains locked in PostgreSQL,
and verifies cancellation, expiry without readability, shutdown and
full pool-capacity recovery.

### Media list scheduled SQL

HTTP/1.1 private media lists now use the shared SQL readiness driver
after their normal administrator authentication. Authentication (a
cached lookup or a synchronous query on a worker) is unchanged.
Acquiring a new database connection can still block; waiting for a
busy pool slot and waiting for the media SELECT do not occupy a
general worker. The media query preserves the owner filter, cursor
and binary PostgreSQL result types. HTTP/2 and direct invocations
retain their synchronous path.

The actual-route contention test still holds the only connection
inside PostgreSQL and checks that RSS can respond and a competing
authenticated media request receives the configured admission timeout.
The populated list is also compared byte-for-byte with the synchronous
upload result, including the timestamp, and its pagination is checked.

### Fixed-arrival mixed-load smoke

Run locally (not as a CI latency or throughput gate):

```sh
FSUSBLOG_E2E_MIXED_ARRIVALS=1 python3 tools/verify_pg18_e2e.py
```

The E2E fixture starts a fresh PostgreSQL cluster and a loopback server,
then schedules 150 requests at 50 requests per second, covering RSS,
article reads, authenticated private media reads, five real publishes
and five ZIP exports. It only asserts successful responses, not latency.
The benchmark reports latency by request type, separating scheduled-to-send
delay (client pacing and queueing) from request/response duration; HTTP
errors, timeouts, I/O errors and load-generator drops are separate counters.
The article workload is hot and the sample is intentionally small:
this is a wiring check, not a cold-cache or production performance claim.

### P-256 publication fingerprint reuse

On the MacBook with PostgreSQL 18, a disposable timing build measured
roughly 41–57 ms for reading the configured key and deriving its public
fingerprint, 37–42 ms for each of the two signatures and under 1 ms per
measured proof SQL stage in the 50-request/s fixture. The server now
keeps one public fingerprint keyed by the file's SHA-256 digest. The
file is secured and read on every use; no private scalar is cached and
each signature is still calculated from the current file. Warming the
cache does not let a subsequent permission change bypass the file check;
the fixture verifies that the failed publish does not advance the log
and that the identical command can succeed after permissions are restored.

Three alternating runs per variant against `1cc8f3c`, 150 requests each,
all succeeded. Median of each run's publish p50 was 156.1 ms before and
109.3 ms after (30% lower). The median of run p95s was 165.4 vs 116.9 ms,
but one candidate run reached 232.2 ms. Five publishes per run are enough
to spot this repeated CPU saving, not to certify tail latency or x64
performance. The deterministic signing self-test uses the
[RFC 6979 P-256 vectors](https://www.rfc-editor.org/rfc/rfc6979.html#appendix-A.2.5)
with the server's existing low-S normalization.

### Concurrent publication and transparency-chain probe

For a local semantic regression check rather than a CI performance gate:

```sh
FSUSBLOG_E2E_PUBLISH_CONTENTION=1 python3 tools/verify_pg18_e2e.py
```

The isolated PostgreSQL fixture starts eight different draft publishes
at one barrier. It verifies overlap, gap-free transparency sequences,
entry-digest linkage, the same public head as the last entry, visibility,
and that a stale revision and command replay don't advance that head.
The reported wall time covers the whole burst. Receipt signing and
head signing are separate, and the head signature is calculated while
holding the shared row lock. A whole-request measurement alone cannot
attribute the elapsed time to that lock.

The proof, digest entry and singleton-head writes now use one ordered
PostgreSQL pipeline while still holding the same row lock and transaction.
This removes two protocol round trips, not database ordering or foreign
key checks. The opt-in probe also rejects the final head write inside
the test database and verifies that both earlier writes roll back,
with an identical command succeeding once the fault is removed.

### Scheduled publication batch probe

```sh
FSUSBLOG_E2E_SCHEDULED_HEAD_BATCH=1 python3 tools/verify_pg18_e2e.py
```

On a disposable PostgreSQL 18 database this makes five ordinary scheduled
drafts ready atomically, lets the real worker claim them, and records head
updates and transaction identities with a fixture-only trigger. It checks
that receipts and the final head verify independently, all five entries
continue the digest chain, intermediate heads aren't externally visible,
the articles reach the public snapshot and replay doesn't advance the head.
Its reported ready-to-observed time includes the worker's polling interval
and does not isolate signing or lock duration.

For an established transparency chain the worker now appends signed
receipts as before but signs and writes the final batch head once.
The same singleton row lock protects append order through commit.
A fresh chain and a single scheduled entry keep the immediate path.
The opt-in fixture faults the final head update and checks that all
five scheduled jobs remain available to retry with neither receipts
nor a head committed. Signing and public snapshot semantics are unchanged.

On established chains, multi-article batches now prepare and sign
receipts before acquiring that singleton row lock. The ordered append and
the single final head signature stay under the lock, in the same database
transaction as the article writes. The probe gates the worker on both
sides of lock acquisition: manual publish can append first while the
worker is still preparing, and waits once the worker holds the head.
It recomputes the chain across both transactions in both orders.

In one matched MacBook/PostgreSQL 18 diagnostic comparison of an ordinary
five-article batch, the interval from the head-lock query returning to
the commit returning fell from 214.8 ms to 39.5 ms. Claim to commit was
277.5 ms versus 272.4 ms. This is an application-side estimate, excluding
worker polling; it shows less time blocking other publishers, not a
production tail-latency claim.

For five signed receipts on an established chain the deferred append now
sends all five proof/entry pairs and the final head in one ordered
pipeline, rather than six synchronized database exchanges. Lock order,
same-transaction rollback and the signing algorithm are unchanged. The
empty-chain and immediate manual paths retain their existing behavior.

In two alternating MacBook/PostgreSQL 18 diagnostic runs per version,
direct loopback was effectively flat (median lock-query-return to
commit-return 42.2 ms before and 41.5 ms after).
An isolated loopback relay that added 8 ms to each PostgreSQL
ReadyForQuery response measured 136.1 ms versus 79.2 ms for the
same interval. Measurements exclude scheduled-worker polling and ignore
the deliberately gated manual-overlap case. This is a synchronization
cost test, not a WAN simulation or production latency guarantee.

### Reuse of generated article summaries

Warm refreshes reuse a generated summary only when the immutable body
itself was reused and the database still provides no authored summary.
An internal provenance bit distinguishes generated from authored summaries
and remembers an empty generated result. An authored summary always wins;
a changed revision computes any needed fallback from the new body.
No SQL, schema, response format, or Markdown parsing rules changed.

```sh
FSUSBLOG_PGBENCH_SNAPSHOT_10K=1 FSUSBLOG_PGBENCH_MIXED_SUMMARIES=1 python3 tools/bench_pg18.py
```

This opt-in fixture starts with 5,000 authored and 5,000 absent summaries.
It checks the genuinely empty result of an unclosed code fence, a changed
article, an authored override and its removal, every warm/full summary,
and the existing home, RSS, and prewarmed AEDS/HTML byte parity.

On the MacBook with local PostgreSQL 18, two alternating runs per
variant (three one-edit refreshes per run) gave median one-edit refresh
125.3 → 80.7 ms, of which the interval outside the DB lease was
74.0 → 30.8 ms. The DB lease was approximately flat (51.4 → 50.6 ms).
The unchanged-refresh median was 123.4 → 80.5 ms. These are isolated
snapshot rebuilds on the stated cohort, not request latency or a claim
for sites with only authored summaries.

For new bodies, the automatic summary uses the same Markdown block
parser but collects only the first 241 output bytes (including one byte
of UTF-8 boundary lookahead). It can stop once that prefix is known.
A code fence contributes only when closed; a long open fence may still
have to be scanned, but it does not allocate a full extracted code
block on the summary path. Search still extracts the complete text,
headings and code blocks.

In the same half-authored fixture, two control/candidate cold rebuilds
in ABBA order (9,999 articles after the deletion check) measured
302.5 and 302.2 ms without the bounded extractor, versus 275.4 and
267.6 ms with it. The median was 302.4 → 271.5 ms. These times include
the local database and assembly, are not a latency gate, and do not
measure HTTP performance. Native tests cover the UTF-8 boundary,
long lines, CRLF, fences and complete search extraction.
### Reuse of unchanged analyzed search documents

Warm classification now compares the exact indexed fields and Markdown
bytes against the retained analyzed document. Only new or changed inputs
need the length-prefixed SHA-256 page-cache fingerprint and reanalysis.
Corpus encoding and generation-dependent manifests and patches are unchanged.

On the MacBook in the opt-in PostgreSQL 18, 10,000-article mixed-summary
fixture (local corpus only), two interleaved baseline and candidate runs
gave a warm median of 80.8 to 71.2 ms without a change and 82.9 to 72.8 ms
with one edited revision (six samples per variant per case). For the edit,
time outside the database lease went from 31.6 to 20.6 ms. These are
snapshot rebuild timings, not production request latencies.

### Parallel encoding of uncached search shards

Shard boundaries and reuse checks are still computed in document order.
Only uncached shards enter the existing bounded search worker batch.
The coordinator then assigns file offsets, computes the concatenated
local SHA-256, emits manifests and patches, and writes the wide spool in
page order. Parallel work does not change artifact bytes.

On the MacBook, two interleaved baseline and candidate runs of the opt-in
PostgreSQL 18 mixed-summary fixture measured the cold ~10,000-article
rebuild median at 260.1 to 211.6 ms with local corpus only, and 256.2 to
219.5 ms with local plus wide corpus. Warm rebuild work outside the
database lease and fixture peak RSS were comparable to baseline. These
are local rebuild measurements, not production request latencies.

### Reuse of the ordered local-corpus ETag prefix

The local corpus ETag still hashes the concatenation of all raw pages,
in order. Each immutable generation stores its bounded, unfinalized
SHA-256 state after each page. Rebuilds reuse only a contiguous prefix
whose pages share the identical immutable byte buffers at the same
positions, and hash the remaining suffix. Exact equality of every page
also permits reuse of the final ETag.

In two interleaved runs each of the 10,000-article PostgreSQL 18 fixture
on the MacBook, warm median rebuild time fell from 74.1 to 66.8 ms
without edits and from 75.6 to 69.8 ms with one edit. Outside the database
lease, the corresponding medians were 20.5 to 14.0 ms and 23.2 to 16.2 ms.
Cold medians and fixture peak RSS stayed roughly flat. These are local
snapshot timings, not production request latencies.

### Reuse the category dictionary in snapshot reads

The article projection retains the optional category ID but does not join
or transmit the category name for each article. After the lease, names
come from the category dictionary read in the same repeatable-read
transaction. Missing category links still produce the existing empty
category, and the category list's validation is unchanged.

Three alternating MacBook PostgreSQL 18 runs per variant in the same
mixed-summary 10,000-article fixture measured median warm rebuilds at
53.4 to 51.2 ms unchanged and 55.7 to 53.2 ms with one edit. The respective
database lease medians were 43.2 to 40.9 ms and 43.8 to 41.4 ms; cold
rebuilds were about 196 ms in both variants.

### Compact tag edges in snapshot reads

The repeatable-read transaction streams only article and tag IDs for
each link. After returning the connection, the builder hydrates and
sorts article tags using the dictionary read in that same transaction.
Tag descriptions, link order, and taxonomy counts retain their semantics.

Two interleaved runs per variant of the mixed-summary 10,000-article
PostgreSQL 18 fixture on the MacBook measured median warm rebuild time
at 61.5 to 55.7 ms without edits and 64.4 to 59.2 ms with one edited
revision. The corresponding database lease medians were 48.9 to
41.4 ms and 50.1 to 42.0 ms. These are local fixture measurements.

### Canonical positions for rebuilt search shards

Sort and deduplicate retained position lists once, at analysis time.
Rebuilding a shard then borrows immutable positions without allocating
or sorting a copy for each posting. The original positional limit,
page-size estimate and serialized bytes are preserved.

In two interleaved MacBook runs per version, the native 8,000-document
fixture with all 40 shards dirty and only 40 documents reanalyzed
took about 12.7 to 10.5 ms. A separate PostgreSQL 18 test with roughly
10,000 articles and a tag rename and unlink that dirtied all 50 shards
took 84.5 to 80.8 ms. Ordinary warm and cold rebuilds stayed broadly
flat. These measurements describe bulk shard invalidation, not
online search latency.

### Reuse unchanged disk-backed wide search shards

When a rebuild crosses the wide search RAM budget and produces an
identical ordered manifest digest, it shares the previous snapshot's
unlinked spool file. The generation-specific manifest is still rebuilt.
Changed content goes to a distinct file; readers of an older snapshot
retain access until the last owner releases it.

On the MacBook, an 8,000-article fixture with both local and wide corpora
enabled and the default 32 MiB wide RAM cap spooled 63,790,608 bytes.
Across two interleaved runs per version (five warm rebuilds in each
run), the pooled median unchanged rebuild fell from 24.7 to 10.2 ms,
and the rebuild skipped writing the ~61 MiB file. This measures the
native search rebuild, not a PostgreSQL transaction or online request.


### Skip encoding when an unchanged wide-only corpus remains on disk

If local search artifacts are disabled, the previous file still exceeds
the current wide RAM budget, and every ordered page key matches, reuse
the already encoded pages. The manifest still goes through its usual
generation-specific builder. Changes, deletion, an increased RAM cap
or re-enabling local artifacts use the normal build path as needed.

In a separate interleaved MacBook A/B test using the same 8,000 articles
and 63,790,608-byte corpus with local artifacts disabled, the pooled
median of ten unchanged rebuilds per version fell from 114.9 to 9.8 ms.
Both versions reused the spool file; the new path also avoided shard
encoding, compression and hashing. This measures the native search
rebuild, not overall publishing or online latency.

The same shortcut now applies with both corpora enabled when the
unchanged artifact still cannot fit the existing local page or byte
limit. A smaller corpus still builds the local artifact normally.
In two interleaved MacBook runs per variant with both enabled, a
9,000-article corpus of 71,764,448 bytes exceeded the 64 MiB local cap.
The pooled median of ten unchanged rebuilds per variant was 130.0 to
13.1 ms; this is native index rebuild time, not publishing latency.
Set `FSUSBLOG_SEARCH_OVER_CAP_SELFTEST=1` when running the native
self-test to verify actual-size spool reuse and the return below the cap.

### Parallelize cold search fingerprints within the existing budget

Hash newly analyzed documents in their existing bounded analysis jobs
instead of hashing all pending documents on the classification thread.
Fingerprint inputs, worker limits and the ordered reduction are unchanged.

Two interleaved MacBook runs per variant measured the 9,999-article
PostgreSQL 18 fixture's cold snapshot at 205.6 to 193.6 ms (median);
warm and one-edit runs were broadly flat. The cold runs are synthetic
snapshot builds, not service startup or request latency.

### Pipeline publication proof setup before entering the head lock

Send key registration and the canonical revision read as two ordered
statements in one PostgreSQL pipeline synchronization. Compute the same
canonical digest from the borrowed result row. Key-file validation, SQL
order, transaction, transparency locking, and signing stay unchanged.

In two interleaved pairs on the MacBook with a disposable PostgreSQL 18,
delaying every ReadyForQuery response by 8 ms reduced the measured setup
stage median from 20.6–20.8 ms to 10.4–10.5 ms (34 samples per run).
The loopback stage changed from 0.29–0.30 ms to 0.19–0.21 ms. The
end-to-end publish timings did not show a consistent improvement in
these fixtures; this removes one synchronization, not one signature or
one database statement.

### Three-direction lock-free data plane, reactor handoff, and write-lock compression

1. **User-space lock-free read data plane**:
   - `SiteTrafficAggregator` replaces its single global `std::mutex`, `std::format`, and per-hit string allocations with pre-registered / lock-free region slots (slot `0` = `"unknown"`) and 16 cache-line-aligned thread stripes × 2 UTC-day parity buckets. Hot-path `record_hit_indexed()` executes wait-free `O(1)` atomic increments with zero heap allocations; ISO date formatting runs once per distinct day during the 10-second `flush_to_db` unnest upsert.
   - `ShardedGcraLimiter` replaces its 64 mutex-locked LRU shards with a lock-free 16,384 × 8-way (131,072-slot) 64-bit atomic TAT table (`is_always_lock_free`) plus a 16-slot `thread_local` batch lease cache, preserving exact GCRA burst/rate bounds with zero mutexes and zero per-IP heap allocations.
   - `WaitFreeStripedRcu<T, NumStripes, NumSlots>` now supports compact footprints (e.g. `16 × 16`). `FilteredListFrameCache::lookup()`, `FilterEngineState::snapshot()`, `CachedPublicMediaDir::get()`, and `ServerRuntimeContext::proof_key_fingerprint_rcu` read wait-free via RCU; `Publications::table_flags_bits_` uses a single `std::atomic<std::uint32_t>` bitmask; `ReadTicketDedup` uses a wait-free 16,384 × 4-way atomic fingerprint table backed by PostgreSQL `ON CONFLICT DO NOTHING`.

2. **Reactor shared-nothing accept & lock-free cross-thread queues**:
   - Added `LockFreeMpscQueue<T>` (Vyukov wait-free producer, single-consumer FIFO queue) in `src/base/types.cppm`.
   - TCP reactors (`WorkerCtx`) and the UDP HTTP/3 reactor (`H3ReactorCtx`) replace `incoming_mu` / `completed_mu` with `LockFreeMpscQueue`, and assign connection IDs from thread-private reactor counters instead of a shared atomic counter. Single-reactor mode (`io_threads == 1`) accepts directly on the reactor; Linux multi-reactor mode (`io_threads > 1`) binds per-reactor `SO_REUSEPORT` listeners (falling back to the lock-free MPSC acceptor on macOS or bind restriction).
   - `PgQueryScheduler` removes its `std::mutex`, combining `closed` and `outstanding` into one 64-bit atomic state word, submitting jobs via `LockFreeMpscQueue`, running `lease->start_query()` completely outside locks, and draining reserved in-flight slots cleanly on shutdown.

3. **Write-path optimistic CAS & lock-critical-section RTT compression**:
   - `AuthoringWorkspace`, `AuthoringWorkspaceLayout`, and `AuthoringWorkspaceGroups` replace `SELECT revision ... FOR UPDATE` + upsert (2 RTTs) with single-statement optimistic CAS (`INSERT ... ON CONFLICT DO NOTHING RETURNING updated_at` for `expected_revision == 0`; `UPDATE ... WHERE user_id = $1 AND revision = $N RETURNING updated_at` for `expected_revision > 0`), eliminating explicit `FOR UPDATE` while keeping exact conflict semantics.
   - `record_v1_audit_event` formats its canonical audit payload before acquiring the connection/transaction and fuses `pg_advisory_xact_lock` + `SELECT entry_sha256 ... ORDER BY seq DESC LIMIT 1` into one strict-FIFO PG v3 pipeline RTT.
   - `Publish`, `Draft Save`, `AdminArticleDelete`, `AdminSiteConfig`, `AdminSitePagePublish`, `AdminLegacySitePageUpdate`, `CommentAuthorEdit`, and `CommentAuthorDelete` move request-side SHA-256 hashing outside the row lock and pipeline dependent write batches inside existing transactions while preserving all security locks, foreign-key ordering, and rollback atomicity.

Verification:
- `python3 tools/build.py --run-selftest --pg-bench` (includes 8-producer 400K-item MPSC FIFO stress test, compact RCU reclamation test, 8-thread `SiteTrafficAggregator` test, concurrent `FilteredListFrameCache` test, multi-thread/multi-IP lock-free GCRA test, HTTP/1.1 + HTTP/2 + HTTP/3 pipelines, and adversarial tail-latency suite).
- `FSUSBLOG_COLD_FLIGHT_CONTENTION_PROBE=1 FSUSBLOG_COLD_LANE_PROBE=1 ./build/bin/fsusblog-selftest`.
- `PG_BIN="$(brew --prefix postgresql@18)/bin" FSUSBLOG_PGBENCH_PROBE_QUERY_SCHEDULER=1 FSUSBLOG_PGBENCH_PROBE_AUDIT_ORDER=1 FSUSBLOG_PGBENCH_PROBE_POOL_WAIT=1 FSUSBLOG_PGBENCH_PROBE_SNAPSHOT_LEASE=1 FSUSBLOG_PGBENCH_PROBE_HOT_REFRESH=1 FSUSBLOG_PGBENCH_PROBE_PUBLIC_MEDIA=1 FSUSBLOG_PGBENCH_PROBE_COLD_FORMAT=1 python3 tools/bench_pg18.py --tcp`.
- Isolated PostgreSQL 18 E2E runs (`verify_pg18_e2e.py`):
  - `FSUSBLOG_E2E_PUBLISH_CONTENTION=1 FSUSBLOG_E2E_SCHEDULED_HEAD_BATCH=1 FSUSBLOG_E2E_H2_SHARED=1`
  - `FSUSBLOG_E2E_MEDIA_POOL_CONTENTION=1 FSUSBLOG_E2E_H2_SHARED=1`
  - `FSUSBLOG_E2E_SINGLE_PG_SLOT=1`
  (Note: `FSUSBLOG_E2E_MEDIA_POOL_CONTENTION=1` and `FSUSBLOG_E2E_SINGLE_PG_SLOT=1` restrict `FSUSBLOG_DB_POOL_SIZE=1` and must be run separately from `FSUSBLOG_E2E_SCHEDULED_HEAD_BATCH=1`, which interleaves two concurrent publishing transactions.)
