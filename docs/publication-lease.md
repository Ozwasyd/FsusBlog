# Single-Instance Publication Lease and Handoff

> **Role**: Architecture and consistency contract
> **Audience**: Maintainers, SREs, and deployment engineers
> **Authority**: Implemented in `src/pg_storage/lease_and_schema.cpp`, `src/pg_storage/pg.cppm`, and consumed by `src/server_main/server_main.cpp`, `src/http_public/capabilities_and_snapshot.cpp`, and all mutation endpoints.

FsusBlogV3 guards its in-memory `PublicSnapshot` and database write consistency with an **exclusive PostgreSQL 18 advisory lease** (`fsus::pg::InstanceLease`). Only the single server process holding the active session advisory lock may serve ready traffic or commit protected transactions; any lease loss or failover immediately fails closed with HTTP `503`.

## 1. Advisory Lock Keys

Defined in `fsus::pg::locks` (`src/pg_storage/pg.cppm`, `src/pg_storage/lease_and_schema.cpp`):

| Constant | Value | PostgreSQL Lock Type | Purpose |
| --- | --- | --- | --- |
| `locks::Ownership` | `0x46535553424C4F47LL` (`"FSUSBLOG"`) | 64-bit session advisory lock (`classid = 0x46535553`, `objid = 0x424C4F47`, `objsubid = 1`) | Exclusive single-instance ownership held on dedicated connection `owner_` |
| `locks::HandoffClass` / `locks::HandoffObject` | `0x46535553` (`"FSUS"`) / `0x484E4446` (`"HNDF"`) | 2×32-bit transaction advisory lock | Shared (`pg_advisory_xact_lock_shared`) by every protected transaction; exclusive (`pg_advisory_xact_lock`) by a new owner during startup handoff |

## 2. Acquisition, Drain Handoff, and Startup Admission

`InstanceLease::start(SchemaAdmission)` executes before `fsusblog-server` opens its network listeners:

1. Opens a dedicated non-pooled PostgreSQL connection (`application_name = "fsusblog-v3-lease"`, `command_timeout_ms = 2000`).
2. Attempts nonblocking `pg_try_advisory_lock(locks::Ownership)`. If another live instance holds the lock, startup aborts fail-closed.
3. Queries `pg_catalog.pg_stat_get_activity(pg_catalog.pg_backend_pid())` on `owner_` to record `(owner_pid_, owner_backend_start_us_)`.
4. **Read-Only Schema Admission**: Executes `verify_current_schema` (`REPEATABLE READ READ ONLY`, `SET LOCAL search_path TO pg_catalog`) checking `session_replication_role = 'origin'`, no `fsus_legacy_candidate` namespace, all expected persistent tables from embedded `sql/01..05` (with `article_summary = true`, `document_exports = caps.document_export_tasks`, `admin_identity = caps.admin_enabled`), zero user triggers/rules/RLS/inheritance, `public.v2_schema` singleton `version = 1`, `article_revision.author_summary`, and `private_media` WebP constraint `<= 3`.
5. **Handoff Drain Fence & Epoch Bump**: Runs an exclusive transaction lock `pg_advisory_xact_lock(HandoffClass, HandoffObject)` so the new instance waits until every in-flight protected transaction of a draining previous owner has committed or rolled back, and atomically increments `public.instance_lease_state.epoch` (`owner_pid`, `owner_backend_start_us`).
6. Re-verifies ownership (`pg_locks` joined with `pg_catalog.pg_stat_get_activity($1)` on `pid`, `backend_start`, `classid`, `objid`, `objsubid = 1`), sets `valid_until_ns_ = monotonic_ns() + 1,000,000,000` (`kLeaseDurationNs = 1 s`), and spawns `monitor_thread_`.

```mermaid
sequenceDiagram
    participant Old as Draining Instance
    participant PG as PostgreSQL 18
    participant New as Starting Instance

    Old->>PG: Close owner_ connection (releases Ownership lock)
    Note over Old: In-flight tx still holds shared Handoff lock
    New->>PG: pg_try_advisory_lock(Ownership) -> true
    New->>PG: BEGIN; pg_advisory_xact_lock(HandoffClass, HandoffObject)
    Old->>PG: COMMIT (releases shared Handoff lock)
    PG-->>New: Exclusive Handoff lock granted (zero prior writers active)
    New->>PG: verify_current_schema (REPEATABLE READ READ ONLY)
    New->>PG: Re-verify Ownership -> valid_until_ns = now + 1s
```

## 3. Monotonic Heartbeat and Fail-Closed Expiry

- **`monitor_thread_`** checks the monotonic deadline every 250 ms before probing PostgreSQL ownership. An expired deadline is latched without starting a probe. A successful probe uses one compare-and-exchange to replace the observed positive deadline with the probe start time plus 1 second. A probe that takes at least 1 second latches expiry.
- **Latched death (`-2`)** follows a failed ownership probe or an observed expiry. A hard ownership failure can latch any current positive deadline. Expiry can latch only the deadline it observed and honors a concurrent renewal that is still current.
- **Stopped (`-1`)** is set before joining the monitor and releasing its PostgreSQL owner connection. Neither an in-flight renewal nor a hard ownership failure can change a negative state. A fresh start acquires and verifies ownership before publishing a positive deadline.
- **Zero-Syscall Read Checks**: `is_current()` performs an atomic load against `monotonic_ns()`, enabling lock-free lease validation on every hot read, paced `sendfile` chunk (`sendfile_still_valid`), `/health/ready`, and `/readyz`.

## 4. 1-RTT Protected Transaction Fencing (`run_protected`)

Every authoritative state mutation executes through `lease.run_protected(...)` or `lease.run_protected_on(conn, ...)`:

1. Pre-check `require_current()` (throws `PublicUnavailableError` / HTTP `503` if expired).
2. **`begin_and_enter_protected_tx()` (1-RTT 3-item PG pipeline)**:
   - `BEGIN ISOLATION LEVEL <level>`
   - `SELECT pg_catalog.pg_advisory_xact_lock_shared(HandoffClass, HandoffObject)`
   - `SELECT EXISTS(...)` verifying `public.instance_lease_state` (`epoch = owner_epoch_`, `owner_pid = owner_pid_`) joined with O(1) `pg_catalog.pg_stat_get_activity(owner_pid_)` (`backend_start = owner_backend_start_us_`), eliminating `pg_locks` 16-partition `LockMgrLock` contention on every transaction while `monitor_thread_` validates the full `pg_locks` ownership lock every 250 ms.
3. If the deadline is no longer current or ownership verification fails, rolls back immediately and throws HTTP `503`. A failed ownership check latches any still-positive deadline.
4. Executes caller transaction body `fn(db)`.
5. Re-checks `require_current()` immediately before `COMMIT` and again after `COMMIT`.

A signed publication from a saved revision holds a share lock on the source revision until commit. The proof query returns the new revision's summary and taxonomy only when its title and body match the source byte for byte. The signer uses the validated source text with that metadata for the canonical digest. A failed comparison aborts the transaction.

Missing immutable public media blobs are streamed, SHA-384 verified, and `fsync`'d into `FSUSBLOG_PUBLIC_MEDIA_ROOT/.staging/` outside both `PgPool` and `run_protected`. Inside the protected transaction, `materialize_publication_media()` performs only O(1) `stat_no_follow` checks, atomic `linkat` (or `renameat` fallback) from `.staging/`, and at most one `fsync_dir()` before inserting `article_publication_media` and `article_publication_cover`; database rollback intentionally leaves finalized content-addressed `<hex96>` files intact so concurrent publishers and uncertain commits never lose referenced bytes.

## 5. Interaction with Blue/Green Deployments & Read Endpoints

- **Readiness Probes**: `/health/ready` (`204`/`503`) and `/readyz` (`200`/`503`) reflect `lease.is_current() && publications.current() != nullptr`. `/healthz` (`200 "ok"`) reports process liveness only.
- **Blue/Green Cutover**: Because `Ownership` is an exclusive database-level advisory lock, two `fsusblog-server` instances cannot concurrently own the same PostgreSQL database. In Blue/Green deployments (`deploy/docker-compose.zero-downtime.yml`), use the V1 deployment fence (`/api/ops/deployment/drain` / `toggle-readonly`) and release ownership during cutover, or pair standby slots with distinct read replicas/promotion workflows.
- **Snapshot Publication Fence**: `Publications::store_snapshot()` verifies `lease_.require_current()` before swapping a newly built `PublicSnapshot` into `snap_rcu_`, and paced public media `sendfile` streams abort mid-transfer (`RST_STREAM(CANCEL)` on HTTP/2/3 or socket close on HTTP/1.1) if the lease drops.
