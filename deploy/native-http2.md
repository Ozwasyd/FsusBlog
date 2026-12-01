# Native HTTP/2 transport for FsusBlog V3

The initial frame codec is not a listener. The default server still speaks
HTTP/1.1 and keeps its existing WebSocket path. No protocol or library is
enabled by linking the frame codec.

- Frame input is a borrowed span into the receive buffer. The codec reads two
  unaligned, endian-correct 32-bit words and does not touch the payload; callers
  cannot retain the view after the buffer moves or is reused. Output writes
  the nine-byte header into caller-owned storage, suitable for a gather write.
- The next layers need bounded HPACK and a reactor-owned connection/stream
  state machine. Reuse the current request validation, router, execution
  lanes, and response owners; do not serialize requests to HTTP/1.1 internally.
- Keep separate per-stream flow control and fair output scheduling. Worker
  completions for HTTP/2 must be fenced by both connection identity and
  stream identity. The existing HTTP/1.1 single-request state is not an
  HTTP/2 stream model.
- First interoperability target: cleartext HTTP/2 prior knowledge between
  a standard client and an explicitly enabled local test listener. Require
  real routes, concurrent streams, bounded memory under backpressure, and
  graceful shutdown before considering enabling it. Preserve the HTTP/1.1
  path and measure both transports before changing defaults.
- No TLS, QUIC, HTTP/3, or HTTP/2 WebSocket extension comes with the frame
  codec. Public HTTPS continues to require the current edge configuration.

In the isolated native frame-header benchmark (4,096 mixed-length frames,
seven alternating CPU-time samples), the scalar byte-assembly reference and
the word-load implementation measured 9.00/8.77 ns per frame on the MacBook
ARM64, and 16.59/12.34 ns on the Xeon x64 VPS. This includes advancing the
receive span, not touching frame payload bytes, handling HPACK, dispatching
requests, or writing network responses. It is not a QPS claim.

The incoming HPACK decoder is implemented and tested against RFC 7541
Appendix C request and response sequences, including dynamic-table eviction.
Its budgets are 32 KiB compressed block, 32 KiB decoded header list (including
the 32-octet per-field charge), 96 fields, and 4 KiB dynamic table per
connection. A failed decoder cannot be reused; the eventual connection layer
must handle that as terminal. It has no HTTP message validation or listener.

The nibble Huffman state table avoids a branch and transition per bit. Against
a bit-at-a-time reference, ARM64 took 55–328 ns instead of 100–583 ns for
15/93/96-byte sample values; Xeon x64 took 122–1,012 ns instead of 922–4,845 ns.
Both tests checked all byte values in 256 rotations. These are value-decode
microbenchmarks, not complete compressed blocks or request throughput.

The ingress state now accepts initial non-ACK SETTINGS, subsequent SETTINGS
and PING events, and ordered HEADERS/CONTINUATION sequences. Complete single
frames borrow their HPACK bytes without allocation. Fragmented blocks
retain END_STREAM from HEADERS and use one connection buffer bounded to
32 KiB and 64 total fragments per block. Padding and deprecated priority
metadata never enter the decoder. Interleaving or wrong-stream continuation
is terminal. Tests decode the same request from borrowed and fragmented input.

Ingress only emits control events: it does not write SETTINGS/PING ACKs,
apply peer window changes to streams, validate HTTP request semantics, or
schedule DATA. It is not attached to a socket. Remaining work before a
standard-client route test is the transport adapter, response encoding, and
reactor-owned stream lifecycle and output flow control.

The cleartext request adapter now builds the existing Request object directly
from decoded fields. It shares method, path, query, and cookie handling with
HTTP/1.1, enforces pseudo-field ordering and authority consistency, and joins
split cookies before routing. Only the transport can provide peer identity;
the adapter does not accept an HTTPS claim on cleartext. It returns declared
Content-Length for the DATA layer and does not dispatch an incomplete body.
CONNECT and asterisk-form OPTIONS are not implemented in this adapter.

The response HPACK encoder uses indexed common statuses, a compile-time
static-name lookup, and stateless literals. It does not grow a dynamic encoder
table. Cookies and authentication fields are marked never indexed; forbidden
connection-specific fields are rejected. The encoder is not yet the
Response-to-frame writer. That writer must preserve content length, HEAD and
status-specific body rules, trace/security headers, and response ownership.

The experimental connection driver now emits SETTINGS/PING acknowledgments,
tracks stream and connection send credit independently, ingests bounded
request DATA, and rotates across response streams. The DATA sink consumes
two borrowed spans (a nine-byte header and a view into the response owner).
Request and pending response bytes are each capped at 4 MiB per connection;
the driver admits at most 16 streams.

Opt-in test: `FSUSBLOG_H2_LOOPBACK_PROBE=1 ./build/bin/fsusblog-selftest`.
The harness listens only on 127.0.0.1 and uses the system curl in prior-knowledge
mode. It verifies a GET with a query string through the V3 router, HEAD without
DATA, a 110,000-byte download, and a 70,000-byte POST echo. The default
in-memory suite separately verifies actual two-stream fairness and independent
stream/connection window exhaustion and resumption.

This is a synchronous test harness, not a production listener or a throughput
measurement. The default server and HTTP/1.1/WebSocket paths are unchanged.
Before production use, the main reactor needs per-stream worker completions,
write-ready scheduling with partial writes, receive-credit batching, bounded
idle/shutdown handling, and support for paced files/deferred responses. The
prototype does not support HTTP trailers, CONNECT, TLS, or HTTP/3.

The experimental transport is integrated in the V3 executable as a separate,
default-off listener. Set `FSUSBLOG_H2_LOOPBACK_PORT=5081` to enable it on
127.0.0.1; zero requests an ephemeral port. The ordinary HTTP/1.1 bind
configuration is unchanged. Cleartext prior knowledge is required
(`curl --http2-prior-knowledge http://127.0.0.1:5081/feed/rss.xml`).

A dedicated event loop uses nonblocking gather writes. Queue cursors survive
short writes and EAGAIN, and borrowed DATA holds its response owner until the
last queued reference drains. The queue is bounded by 128 frames, 512 KiB
of queued wire bytes and 8 MiB of referenced response data (excluding shared
snapshot internals); per-connection active response and inbound request
budgets are separate. Read and generation interest pause when queue space
cannot accept a complete frame batch. The test mode now drives this same
listener; `FSUSBLOG_E2E_H2=1` additionally exercises the actual V3 executable
with PostgreSQL and compares ordinary RSS and article AEDS against HTTP/1.1.

The local listener now moves application requests to two bounded dispatch
workers. At most 16 dispatches can be queued, running, or waiting for I/O
completion, and queued/running request bodies are capped at 8 MiB total.
Completions are handed back to the reactor by peer identity and HTTP/2 stream
ID. Cancellation or disconnect cannot revive the stream, although it does not
cancel application code that already started. A gated test verifies that one
blocked route does not prevent another curl client from completing.

This remains experimental: the workers are not the common server worker
lanes, sendfile/deferred replies are not supported, and no fair production
1.1/2 benchmark has been established. It does not expose HTTPS or HTTP/3.

## Paired loopback comparison

Run `FSUSBLOG_E2E_H2=1 FSUSBLOG_E2E_H2_BENCH=1 python3 tools/verify_pg18_e2e.py`
on a local build, or point `tools/bench_http_protocols.py` at the two
127.0.0.1 listeners and a read-only path. The script verifies exact response
bytes first, then checks version, status, response size and new TCP connection
counts for every batch. It alternates the order within five pairs of 96
requests and compares sequential with eight concurrent transfers.

One MacBook run, same warm PostgreSQL fixture and 1,676-byte article AEDS:

| Client workload | HTTP/1.1 | HTTP/2 |
| --- | --- | --- |
| Sequential, one TCP connection each | 3,132 req/s; p95 0.221 ms | 2,764 req/s; p95 0.248 ms |
| Eight concurrent transfers | 4,457 req/s; p95 0.977 ms; eight TCP connections | 3,246 req/s; p95 1.151 ms; one TCP connection |

Batch throughput includes the curl process; latency is the median of the
per-batch client-side percentiles. At eight-way concurrency the throughput
ranges overlapped (2,513–5,020 for HTTP/1.1 and 2,295–4,284 for HTTP/2).
This compares the current implementations, not the protocols in isolation:
the ordinary listener can serve this hot route on an I/O lane, while the
experimental listener goes through a worker handoff. There is no WAN/TLS or
HTTP/3 measurement. Keep HTTP/1.1 as the default for now.

Hot GET/HEAD requests whose routes are explicitly nonblocking now use the
shared admission path on the HTTP/2 reactor. A cooperative cold miss keeps
its already-admitted route match and resumes on a worker, so shield and
rate checks are not repeated. Mutations, bodies and other routes remain on
workers. The loopback probe verifies both the inline path and one-time cold
admission.

After this change, a repeat of the paired warm article run measured 3,239
vs 2,946 req/s (HTTP/1.1 vs HTTP/2) sequentially, and 4,660 vs 5,093 req/s
at eight concurrent requests. The latter p95 was 0.863 vs 0.739 ms, with
eight vs one TCP connection. The samples varied widely and these results
do not justify changing the default. Use them as an implementation
baseline, not a protocol ranking.

## Shared cleartext loopback port

With `FSUSBLOG_H2_SHARED_LOOPBACK=1` and a 127.0.0.1 bind, the ordinary
TCP listener checks only the first bytes of each new connection. An exact
HTTP/2 prior-knowledge preface transfers the socket and its already-read
bytes to the HTTP/2 reactor. All other prefixes stay on the existing
HTTP/1.1 parser. A partial matching prefix waits for more bytes rather than
being mistaken for an HTTP/1.1 request. The mode is default-off and cannot
be combined with `FSUSBLOG_H2_LOOPBACK_PORT`.

Use `curl --http1.1` and `curl --http2-prior-knowledge` against the same
local origin to select each path in a test. This is connection detection,
not a decision based on measured per-request latency. It provides neither
TLS ALPN nor QUIC/HTTP/3. Reproduce the actual V3 and fragmented-preface
checks with `FSUSBLOG_E2E_H2_SHARED=1 python3 tools/verify_pg18_e2e.py`.

## Transport I/O reductions

HTTP/1.1 remembers its delimiter scan offset while a header is fragmented.
Once it knows the total request size, it only compares byte counts while
waiting for the remainder, rather than re-parsing the header after every
recv. It decodes into the reactor's shared Request once more when ready;
no extra per-connection Request allocation is needed. The native probe
exercises a split delimiter, a split body, and a pipelined next request.

On the MacBook, an isolated before/after using the actual parser and
seven alternating medians measured 411→409 ns for a contiguous 896-byte
GET, 2,762→931 ns in 16-byte header chunks, and 29,585→1,174 ns for a
5,015-byte POST in 64-byte chunks. These measurements include feeding
chunks, not sockets or handler execution.

HTTP/2 batches adjacent queued frames into up to 16 gather-write spans
while preserving on-wire order and response ownership. The native tests
exercise EAGAIN and a short write crossing frame boundaries. A fixture
with 32 one-byte DATA frames uses four gather calls instead of 32.
The shared syscall wrapper initializes only the iovec prefix it submits.

After protocol selection, the HTTP/2 reactor receives directly into its
bounded per-peer buffer. The ordinary path has no stack-to-heap copy.
Incomplete frame bytes are moved only when the remaining tail cannot fit
the next read. The shared-port handoff still copies its already-read
prefix once; the read quantum and receive-buffer cap are unchanged.
On MacBook arm64, a local stream socket-pair microbenchmark (median of
nine alternating runs) measured send, receive and buffer handling at
821→801 ns for 512 B and 1,834→1,525 ns for 16 KiB. It does not measure
routing or end-to-end request latency. A 190,001-byte patterned binary
POST also round-trips through the native HTTP/2 listener.

Queued DATA frames for one response now share one reference and one
memory charge. Adjacent frames reuse the same charge without a hash
lookup; completion releases it only after the last frame, even when
streams' frames are interleaved. A MacBook arm64 queue-only microbenchmark
(measuring enqueue and drain with a simulated writer, seven alternating
runs) measured 61.0→55.7 ns/frame for single frames, 34.2→15.9 ns/frame
for 32 consecutive frames of one response, and 39.5→30.9 ns/frame with
eight interleaved owners. This excludes system calls and routing.
The same fixture on a pinned x64 VPS core measured 250→238, 176→68,
and 214→180 ns/frame, respectively. Compare each host only to itself.

The shared request-target parser scans plain ASCII paths eight bytes at a
time. Query markers, percent escapes, dots, and non-ASCII bytes retain the
original decoding and validation path. On MacBook arm64, seven alternating
runs of the native parser reduced a contiguous 35-byte request from
88.2 to 82.6 ns and a 140-byte request from 223.4 to 208.0 ns. A fragmented
request and a query-bearing request stayed within about 1%. These are
parser timings, not network or handler timings.

HTTP/2 DATA scheduling keeps a 16-bit mask of responses with positive
stream credit. A sweep visits only set bits in the previous round-robin
order. SETTINGS and WINDOW_UPDATE refresh eligibility; the global window
still stops the sweep independently. In a seven-run synthetic sweep
microbenchmark, MacBook arm64 measured 13.8→2.3 ns with no eligible streams
and 15.9→6.5 ns with one; the x64 VPS measured 45.9→8.7 and 112.6→23.0 ns.
With all 16 ready and only four frames fitting the connection window, the
same fixture was slower (27.8→30.6 ns arm64, 124→131 ns x64). It uses a
stub sink and does not model network or handler performance.

On ARM64 the sweep now carries one local connection-credit counter and
writes it back on exit, without changing per-stream accounting. In the
same synthetic 16-ready-slot fixture, this took 29.1 ns versus 31.5 ns for
the mask-only implementation and 31.1 ns for the original scan. The
single-stream result stayed near 6.3 ns. The x64 version keeps the
mask-only accounting because the local-counter variant did not show a
consistent gain there. A connection-state test checks that refilling an
exhausted window resumes at the fifth stream after four streams send.

HTTP/2 stream lookup keeps the 16 stream IDs contiguous, separately from
large request objects. ARM64 and x64 compare four IDs at a time after the
slot-zero fast path; non-SIMD builds search the same compact array. The
first free slot still wins, and clearing an ID releases exactly that slot.
A lookup-only fixture spanning all 16 slots took 4.46→2.87 ns on arm64
and 9.95→5.46 ns on the x64 VPS; slot-zero-heavy arm64 stayed near 2 ns.
These numbers do not include frame processing or network latency.

Unowned control payloads of up to eight bytes are stored inline next to
the nine-byte frame header. Each such frame now consumes one gather span
and no separate payload allocation. An isolated queue test verified that
16 PING/WINDOW_UPDATE frames fit in one gather call with exact bytes.
The queue-only fixture with 16 eight-byte frames measured 36.2→11.2
ns/frame on arm64 and 191.7→48.1 ns/frame on x64. The 32-byte copied and
512-byte borrowed cases did not slow down in the same fixture. It uses
a simulated writer, not a real socket.

HPACK response encoding uses a fixed-cost fingerprint to select the
static-name slot. Full comparison still decides matches; names that miss
the static table keep explicit token validation. In five-header encoder
fixtures, a static-name-heavy response took 233→148 ns on arm64 and
1,447→807 ns on x64. Mixed and custom-only fixtures also improved.
A before/after comparison checked emitted bytes and acceptance for every
static name and all single-byte substitutions in it. This is encoder
CPU time, not request latency.

HPACK response value validation checks 16 bytes at a time with NEON or
SSE2, then checks the scalar tail. It still rejects the same C0 controls
and DEL, allows interior tabs and high bytes, and rejects edge whitespace.
Differential fixtures compared acceptance and encoded bytes for every
byte value at every offset in strings up to 80 bytes. A five-field block
with a 1 KiB value encoded in 1,249→481 ns on arm64 and 5,877→1,804 ns
on x64; the short-field fixture did not regress. This is encoder CPU
time, not network latency.

HPACK Huffman decode writes directly to a string buffer bounded by both
the header budget and the five-bit minimum code length. The same nibble
state machine still enforces padding and EOS. Differential checks covered
every two-byte Huffman input and header-list boundary cases. For 8-byte
decoded fields, the isolated decoder measured 35.7→27.0 ns on arm64 and
142→111 ns on x64; for 1,024-byte fields, 2.77→2.48 µs and 9.60→9.38 µs.
These fixtures do not measure end-to-end request latency.

HPACK Huffman decode fuses two nibble transitions for the 31 shallow
states, with a 31 KiB read-only table. Deep states and the output-boundary
path still use the nibble decoder. Differential checks covered all
two-byte Huffman inputs, every decoded byte value, and the header budget.
A 128-byte browser-style header value decoded in 450→370 ns on arm64 and
871→573 ns on x64. On arm64, a 1 KiB full-byte-range fixture was about
4% slower. These are decoder-only measurements.

## Production pipeline integration

Cleartext HTTP/2 prior knowledge (`h2c`) is now integrated directly into
`HttpServer`'s main multi-reactor event loops and shared worker lanes on the
primary listener port, replacing the experimental `LoopbackListener` sidecar
and `FSUSBLOG_H2_LOOPBACK_PORT`.

- **Shared-port protocol selection**: Every accepted socket probes the initial
  bytes in place on its owning `kqueue`/`epoll` reactor with no cross-thread
  handoff. An exact HTTP/2 prior-knowledge preface upgrades the connection in
  place; all other prefixes proceed on the HTTP/1.1 + WebSocket parser.
  Enabled by default (`FSUSBLOG_HTTP2=1`); set `FSUSBLOG_HTTP2=0` to disable
  HTTP/2 detection and serve HTTP/1.1 only.
- **Full execution-lane parity**: HTTP/2 shares the exact inline fast-path
  reactor execution, `general_work`, `cold_work` (including SingleFlight
  `deferred_registration` followers), `bulk_export_work` (including the shared
  `BulkSendBudget` and per-stream `RST_STREAM` cancellation), and `deferred_work`
  (`PgPool::acquire_idle_async` + `PgQueryScheduler` for private media lists).
  Responses flush immediately via nonblocking gather writes (`writev`) in the
  same reactor turn rather than waiting for an extra writable event round-trip.
- **File streaming (`sendfile_fd`), pacing, and revocation**: Public media,
  private media (`/api/v2/media/raw/{id}`), and `web_dist_dir` static assets
  stream directly from `FileFd` via `pread` in bounded DATA frames without
  buffering the file in RAM, honoring `sendfile_burst_bytes`,
  `sendfile_pace_bytes_per_sec` on the reactor's shared `paced_heap`, and
  mid-stream `sendfile_still_valid` revocation (`RST_STREAM(CANCEL)`).
- **Budgets, flow control, and DoS hardening**:
  - Up to 64 concurrent streams per connection (`SETTINGS_MAX_CONCURRENT_STREAMS`),
    `256 KiB` stream / `1 MiB` connection receive windows with half-window
    batched `WINDOW_UPDATE`s and strict `FLOW_CONTROL_ERROR` enforcement.
  - Request bodies share HTTP/1.1's `24 MiB` cap (`kMaxHttpBodyBytes`);
    oversized `Content-Length` responds with HTTP `413` + `RST_STREAM(NO_ERROR)`.
  - Concurrent owned response buffering is capped at `8 MiB` per connection
    (`16 MiB` in `OutputQueue`), while immutable `PublicSnapshot` `shared_body`
    responses incur zero per-connection heap charge and a single large owned
    response (such as a bulk ZIP export) may drain alone up to
    `BulkExportSendBudgetBytes`.
  - Pre-encoded stateless HPACK static security headers match HTTP/1.1 byte-for-byte
    with override, `X-Fsus-Trace-Id`, and HSTS parity; hop-by-hop headers are stripped.
  - Supports RFC 9113 request trailers, `PRIORITY` frame validation, rapid-reset
    (CVE-2023-44487) and control-frame flood cutoffs (`GOAWAY(ENHANCE_YOUR_CALM)`),
    Slowloris/stalled-window eviction, and graceful `GOAWAY(NO_ERROR)` on idle
    close and `HttpServer::stop()`.
- **Explicit boundaries**: Public TLS termination remains at the reverse proxy
  (`deploy/Caddyfile`, `deploy/nginx.conf.example`). QUIC/HTTP/3 and RFC 8441
  HTTP/2 WebSockets are not implemented; `/api/v2/inbox/stream` remains HTTP/1.1
  WebSocket Upgrade on the same backend port.

## Closed-loop adaptive HTTP/1.1 & HTTP/2 optimization

Both HTTP/1.1 and HTTP/2 now continuously adapt their framing, flow control,
concurrency limits, buffer sizing, and idle timeouts to live runtime load
(`FSUSBLOG_ADAPTIVE_TRANSPORT=1`, enabled by default):

- **HTTP/2 BDP receive-window auto-tuning**: On sustained uploads under
  `Normal` pressure, half-window `WINDOW_UPDATE` refills opportunistically send
  a tagged `PING` (`"FSUS"+seq`) to measure RTT (EWMA `srtt_ns`). When inbound
  transfer fills at least half of the current stream window within one RTT, the
  server smoothly doubles receive windows up to `4 MiB` (stream, via
  `SETTINGS_INITIAL_WINDOW_SIZE`) and `8 MiB` (connection, via `WINDOW_UPDATE`),
  and clamps targets back to `256 KiB` / `1 MiB` if server pressure enters
  `High`. Unsolicited `PING ACK` frames remain charged against the control-flood
  budget.
- **HTTP/2 adaptive outbound DATA framing**: `Connection::recommended_data_frame_cap()`
  adapts outbound DATA frame payload size dynamically to the count of
  concurrently ready streams and the peer's `SETTINGS_MAX_FRAME_SIZE`:
  - `1` ready stream: up to `64 KiB` (4× fewer frames and headers on large
    single-stream downloads when the peer advertises larger frames).
  - `2–8` ready streams: up to `16 KiB`.
  - `9–23` ready streams: up to `8 KiB`.
  - `>= 24` ready streams: up to `4 KiB` to minimize head-of-line jitter.
- **Closed-loop `ServerPressureLevel` (`Normal` / `Elevated` / `High`)**:
  Evaluated lock-free on periodic reactor sweeps from `general_work` /
  `cold_work` queue depths, shared `BulkExportSendBudgetBytes` RAM usage, and
  `query_limiter` / `command_limiter` occupancy with hysteresis (`bulk_export_work`
  stays lane-isolated).
  - Escalates immediately to tighten HTTP/2 `SETTINGS_MAX_CONCURRENT_STREAMS`
    (`ceiling` → `ceiling/2` → `ceiling/4`, default `64` → `32` → `16`), and
    recovers only after a 2-second cooldown to prevent `SETTINGS` chatter.
  - Enforces RFC 9113 `SETTINGS ACK` FIFO fencing: streams opened while a
    tightened `SETTINGS` frame is still in flight are admitted up to the
    previous limit so peers never suffer spurious `REFUSED_STREAM` errors.
  - Tightens idle keep-alive deadlines for both HTTP/1.1 and HTTP/2 (`1x` →
    `1/2x` → `1/4x`, floored at `1s` and never exceeding the configured timeout).
- **Adaptive HTTP/1.1 & HTTP/2 socket I/O buffering**:
  - HTTP/1.1 keeps stack-buffered `16 KiB` reads for small requests/headers
    (preserving zero per-connection heap overhead at 100k+ req/s) and switches
    to progressive bounded pre-reservation + direct `64 KiB` chunk reads into
    `cs.in_buf` (up to `256 KiB` per reactor turn) once a large `Content-Length`
    body is in flight, then reclaims `in_buf` (`> 64 KiB`) and
    `resp_header_bytes` (`> 8 KiB`) on completion so keep-alive connections
    never retain multi-MB buffers.
  - HTTP/2 uses a `64 KiB` bounded per-connection input buffer with an adaptive
    `32 KiB` recv quantum during active uploads and progressive bounded body
    pre-reservation (blocking spoofed `Content-Length` memory bombs).
- **Operator controls & telemetry**: `FSUSBLOG_ADAPTIVE_TRANSPORT` (`1`/`0`),
  `FSUSBLOG_H2_MAX_STREAMS` (`4`–`64`), `FSUSBLOG_IO_THREADS` (`0`–`32`), and
  `FSUSBLOG_WORK_THREADS` (`0`–`128`) are validated fail-closed before database
  connection setup; `HttpServerStats` exposes `h2_bdp_window_grows_total`,
  `h2_settings_adjustments_total`, and live `pressure_level`.

### Same-port paired comparison (integrated adaptive pipeline)

On the MacBook ARM64 against the warm PostgreSQL 18 E2E fixture (`1,495`-byte
article AEDS, `FSUSBLOG_E2E_H2_BENCH=1 python3 tools/verify_pg18_e2e.py`, five
alternating pairs of 96 requests on the same server port):

| Client workload | HTTP/1.1 | Integrated HTTP/2 (`h2c`) |
| --- | --- | --- |
| Sequential (`q=1`, 1 TCP connection) | 3,531 req/s; p50/p95 0.108/0.152 ms | 3,332 req/s; p50/p95 0.118/0.181 ms |
| Eight concurrent (`q=8`) | 5,164 req/s; p50/p95 0.194/0.911 ms; 8 TCP connections | 5,215 req/s; p50/p95 0.181/0.758 ms; 1 TCP connection |

Batch timings include curl process overhead and reflect local loopback only,
not WAN or TLS edge latency. Default `fsusblog-selftest` and `verify_pg18_e2e.py`
now exercise the integrated HTTP/2 transport unconditionally.
