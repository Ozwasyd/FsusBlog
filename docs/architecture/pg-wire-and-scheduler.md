# PostgreSQL 18 Wire Engine and Async Scheduler

> **Role**: Architecture specification
> **Audience**: Maintainers, database engineers, and performance engineers
> **Authority**: Implemented in `src/pg_storage/pg.cppm`, `src/pg_storage/pg_wire.cpp`, `src/pg_storage/pg_scheduler.cpp`, and `src/pg_storage/lease_and_schema.cpp`.

FsusBlogV3 implements a **zero-dependency native PostgreSQL 18 v3 wire protocol engine** directly in C++23 (`export module fsus.pg`), eliminating `libpq` while supporting `SSLRequest` PQ-TLS 1.3 (`sslmode=verify-full`), `SCRAM-SHA-256-PLUS` (RFC 5929 `tls-server-end-point` channel binding), binary results, full-duplex pipelining, bulk binary `COPY`, `LISTEN`/`NOTIFY`, 4-class bulkhead pooling, exclusive advisory leases, and lock-free stepped asynchronous SQL scheduling.

## 1. Native Wire Protocol v3 (`pg_wire.cpp`)

### 1.1 Transport, DSN Parsing & Zero-RTT Startup

- **Connection Formats**: Accepts standard `postgres://` / `postgresql://` URIs and semicolon-delimited Npgsql/libpq key-value connection strings via `PgConnectionConfig::parse()`.
- **TCP & Unix Domain Sockets**: Automatically uses a Unix domain socket when `host` begins with `'/'` (appending `/.s.PGSQL.<port>` if not already present); otherwise dials TCP (`default host = "127.0.0.1"`, `port = 5432`, `username = $USER`, `connect_timeout_ms = 5000`, `command_timeout_ms = 15000`, `application_name = "fsusblog-v3"`).
- **Zero-RTT Vanilla PostgreSQL 18 Tuning**: `StartupMessage` v3.0 (`196608`) embeds `PGC_USERSET` parameters directly in the startup packet (zero extra `SET` round trips):
  - `client_encoding = UTF8`
  - `TimeZone = UTC`
  - `DateStyle = ISO, MDY`
  - `jit = off`
  - `random_page_cost = 1.1`
  - `work_mem = 16MB`
  - `application_name = <role-specific name>`
- **Transport Encryption & Authentication**: Supports PostgreSQL `SSLRequest` (`80877103`) upgrading seamlessly to native `fsus.tls` PQ-TLS 1.3 (`X25519MLKEM768` / `ML-KEM-768`, `TLS_AES_256_GCM_SHA384`) controlled by `FSUSBLOG_PG_SSLMODE` / DSN `sslmode` (`disable|prefer|require|verify-ca|verify-full`), `FSUSBLOG_PG_SSLROOTCERT` / `sslrootcert`, and `FSUSBLOG_PG_TLS_PQ_ONLY`. Supports `AuthenticationOk` (`0`), cleartext (`3`), MD5 (`5`), **SCRAM-SHA-256**, and **SCRAM-SHA-256-PLUS** (`10`/`11`/`12`, binding RFC 5929 `tls-server-end-point` whenever TLS is active) with PBKDF2-HMAC-SHA256 and server-signature verification.

### 1.2 SBO Values, Prepared Binary Results & Zero-Copy Row Views

- **Small-Buffer Optimization**: Both `PgParam` and `PgCell` store values up to `32` bytes (`InlineCap = 32`) inline without heap allocation.
- **Prepared Statement Binary Cache**: Each `PgConnection` caches up to `kMaxPreparedCache = 2048` prepared statements (`s1`, `s2`, ...) keyed by `sql + '\0' + param_oids` alongside their `RowDescription`, requesting binary wire format (`fmt = 1`) for `Bool`, `Int2`, `Int4`, `Int8`, `Oid`, `Float4`, `Float8`, `Bytea`, `Uuid`, `Timestamp`, `Timestamptz`, `Int4Array`, and `Int8Array`. Cached plans auto-evict on SQLSTATE `0A000` (cached plan change).
- **Resumable Message Framer (`wire_detail::MessageReader`)**:
  - Uses a `64 KiB` fixed receive buffer (`BufferCapacity = 65,536`) and reusable overflow storage. The overflow allocation is writable without a zero-fill pass and a message is exposed after all of its bytes are committed. Wire lengths above `256 MiB` throw `PgError`.
  - `take()` returns zero-copy `MessageView` slices directly into the RX buffer; `dispatch_data_row_view` decodes up to `32` columns into stack-allocated `CellSlice` arrays without copying cell bytes.

### 1.3 Full-Duplex Pipelining, Binary `COPY`, and `LISTEN`/`NOTIFY`

- **Full-Duplex Pipeline (`PgConnection::execute_pipeline`)**:
  - Packs `N` extended-protocol commands (`Parse` for uncached SQL, deduplicated within the batch, `Bind`, optional `Describe`, `Execute`) terminated by one `Sync` (`'S'`) into `reusable_pkt`. The same outbound buffer serves synchronous and stepped queries. Each encoder writes its new bytes into the reserved suffix without a zero-fill pass.
  - Payloads `<= 16 KiB` write in one `write_all`; payloads `> 16 KiB` switch to **full-duplex nonblocking I/O** (`BlockingSocket::read_with_pending_write` using `poll(POLLIN | POLLOUT)` and `MSG_DONTWAIT` up to `64 KiB` write slices while draining incoming `DataRow` frames), preventing TCP window deadlock on large parameter/result batches.
  - An RAII `PipelineSync` guard closes and marks the connection unhealthy if `ReadyForQuery` (`'Z'`) is not reached, guaranteeing protocol synchronization on every returned connection.
  - `PgTransaction::commit_with_pipeline` batches commands with `COMMIT` when there are no application row callbacks. When a callback is present, it runs and the pipeline drains before the client sends `COMMIT`, so a callback exception leaves the transaction eligible for rollback. Telemetry keeps the single-round-trip commit through an internal nonthrowing reader for `RETURNING id`.
  - Author retraction locks the current article coordinates first. One pipeline copies its draft revision and metadata, removes the live publication, and writes the command receipt. PostgreSQL copies the current title and body into the revision and receipt, then returns them once for the draft response before the transaction commits.
  - On public comment root pages, PostgreSQL omits the body of deleted comments and the fourth direct reply used to signal more replies. The query still returns each row's cursor and preview metadata.
- **Bulk Binary `COPY`**: `PgBinaryCopyWriter` + `copy_in_binary()` writes `PGCOPY` binary payloads in `64 KiB` `CopyData` (`'d'`) chunks via `writev_all` followed by `CopyDone` (`'c'`).
- **Asynchronous Notifications**: `listen(channel)` and `poll_notification(timeout_ms)` handle backend `'A'` (`NotificationResponse`) frames on dedicated connections (`listen_worker` subscribes to `fsus_v2_inbox` and `fsus_inbox_wake`).

## 2. Four-Class Connection Pool Bulkheads (`PgPool`)

Configured via `FSUSBLOG_DB_POOL_SIZE` (default `32`, allowed `1..128`; `server_main.cpp` prewarms `4` connections at startup). Dedicated connections (instance lease and `LISTEN` subscriber) are opened via `open_dedicated()` outside this budget.

| `DbClass` | Concurrency Cap | Typical Workloads |
| --- | --- | --- |
| `DbClass::PublicRead` (`0`) | `100%` (`max_size`) | Live comment reads, public stats, snapshot refresh read phase |
| `DbClass::AuthSession` (`1`) | `max(1, max_size * 3 / 4)` (`75%`) | Session/Passkey/MFA/Recovery/Step-Up verification and authentication |
| `DbClass::Mutation` (`2`) | `max(1, max_size * 5 / 8)` (`62.5%`) | Article saves/publishes, comment submissions, moderation, admin writes, audit appends |
| `DbClass::Background` (`3`) | `max(1, max_size / 4)` (`25%`) | Startup snapshot load, scheduled publishing, author text rebuild, traffic flush, hot refresh, exports, Vault sync |

### Pool Acquisition Modes & Telemetry

- **`acquire(cls)`**: Blocking acquisition popping LIFO healthy idle connections or dialing up to `max_size`. Records 64-sample per-class `LatencyRing` metrics for both `p99_slot_wait_us` and `p99_lease_us` plus `waiting_for_slot`.
- **`try_acquire_available(cls)`**: Non-waiting attempt; yields idle connections to already-queued eligible async waiters first.
- **`acquire_idle_async(cls, deadline, cancel, reply)`**: Bounded FIFO wait queue (`AsyncWaitCap = 256`) driven by a lazily spawned `async_worker_` thread. Skips waiters whose `DbClass` is at cap so ineligible classes never head-of-line block eligible classes. Invokes `reply(Granted | TimedOut | Cancelled)` outside `mu_`.

## 3. Stepped Nonblocking SQL & Lock-Free `PgQueryScheduler`

Implemented in `pg_wire.cpp` (`start_query`/`advance_query`/`cancel_query`) and `pg_scheduler.cpp` (`PgQueryScheduler`):

- **Stepped Connection State Machine**:
  - `start_query()` accepts a healthy, idle, non-transaction `PgConnection` and builds an unnamed `Parse + Bind + Describe + Execute + Sync` packet (optional all-binary results).
  - `advance_query()` performs up to **32** nonblocking `64 KiB` `try_write`/`try_read` steps per slice, returning `NeedRead`, `NeedReadWrite`, `Yield` (reschedule promptly), or `Complete` (only after all bytes are flushed and `'Z'` `ReadyForQuery` is received). `COPY` responses (`'G'/'H'/'W'`) are rejected. Any transport error, deadline expiry, or cancellation calls `close()` so an unsynchronized socket can never re-enter `PgPool`.
- **Lock-Free Readiness Driver (`PgQueryScheduler`)**:
  - Single-threaded `sys::EventPoller` readiness loop instantiated with `capacity = clamp(pool_size, 1, 128)`.
  - The producer elected to signal the poller retries an interrupted wake write before returning.
  - **Lock-free admission**: One 64-bit atomic `state_` (bit 63 = `kClosedBit`, bits `0..62` = active+reserved count) paired with a wait-free `LockFreeMpscQueue<std::unique_ptr<Job>> pending_`.
  - `submit()` CAS-reserves capacity, invokes `lease->start_query(...)` outside locks, pushes to `pending_`, hooks `std::stop_callback` to wake the poller, and returns immediately.
  - On completion, error, timeout, or cancellation, the scheduler **returns the `PgPool::Lease` before invoking the `done(error)` callback**, preventing lease leaks and re-entrancy deadlocks. On `stop()`, sets `kClosedBit` and drains all active/pending jobs to zero.
  - **Production routes** include private media listing and the draft rights and backdrop reads. The two editor routes use the existing query admission permit and the `AuthSession` pool class. Each selects the owner-scoped article and its optional revision metadata in one statement. A missing article and an absent metadata row have different wire responses.
  - **Draft metadata lifecycle**. HTTP/1.1, HTTP/2 and HTTP/3 park for up to two seconds of pool admission. After a grant, a short inline post under the HTTP lifetime gate checks the lease and session cache and submits the nonblocking query with the configured command deadline. Holding a granted connection in a worker queue could stall other workers waiting for that connection. A cache miss returns the slot before normal worker authentication and synchronous lookup. The scheduler releases the slot before response framing on a worker. Non-deferred dispatch uses the same SQL, decoding and framing.

## 4. Exclusive Lease, Protected Transactions & Verification

- For advisory lock keys (`0x46535553424C4F47`, `HandoffClass`/`HandoffObject`), 1-RTT protected transaction fencing, and read-only schema admission, see [Publication Lease and Handoff](../publication-lease.md).
- For vanilla PostgreSQL 18 `EXPLAIN (ANALYZE, BUFFERS)` verification (`python3 tools/test.py bench --suite pg-explain`) and native wire/scheduler integration tests (`python3 tools/test.py pg-int --tier full --filter 'pg.pipeline_duplex' --filter 'pg.stepped_query' --filter 'pg.query_scheduler'`), see [Testing and Benchmarks](../development/testing-and-benchmarks.md).
