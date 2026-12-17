module fsus.pg;

import std;
import fsus.types;
import fsus.resources;

namespace fsus::pg {

namespace {

constexpr std::int64_t kLeaseDurationNs = 1'000'000'000LL; // 1000ms monotonic validity window
constexpr int kHeartbeatIntervalMs = 250;

[[nodiscard]] std::vector<std::string> extract_expected_tables_from_sql() {
    std::vector<std::string> tables;
    tables.reserve(160);
    std::unordered_set<std::string> seen;

    auto scan_sql = [&](std::string_view sql) {
        static constexpr std::string_view kPrefix = "CREATE TABLE public.";
        std::size_t pos = 0;
        while ((pos = sql.find(kPrefix, pos)) != std::string_view::npos) {
            pos += kPrefix.size();
            std::size_t end = pos;
            while (end < sql.size() &&
                   ((sql[end] >= 'a' && sql[end] <= 'z') ||
                    (sql[end] >= '0' && sql[end] <= '9') ||
                    sql[end] == '_')) {
                ++end;
            }
            if (end > pos) {
                std::string name(sql.substr(pos, end - pos));
                if (seen.insert(name).second) {
                    tables.push_back(std::move(name));
                }
            }
            pos = end;
        }
    };

    scan_sql(resources::sql_01_core());
    scan_sql(resources::sql_02_authoring());
    scan_sql(resources::sql_03_community());
    scan_sql(resources::sql_04_operations());
    scan_sql(resources::sql_05_v1_fusion());
    return tables;
}

} // namespace

SchemaVerificationReport verify_current_schema(PgConnection& conn, SchemaAdmission admission) {
    SchemaVerificationReport rep{};
    PgTransaction tx(conn, IsolationLevel::RepeatableRead, true);

    std::string repl_role;
    bool has_legacy_ns = false;
    std::unordered_set<std::string> present_tables;
    present_tables.reserve(160);
    std::string bad_rel;
    bool has_summary_col = false;
    bool has_cover_digest_col = false;
    bool has_canonical_backdrop_col = false;
    bool has_traffic_day_utc_cols = false;
    bool webp_chk = false;

    // Pack all 7 read-only schema catalog probes into 1 single PostgreSQL v3 Pipeline RTT!
    std::array<PgPipelineItem, 7> pipe = {{
        {
            "SET LOCAL search_path TO pg_catalog",
            {},
            {},
            true,
        },
        {
            "SHOW session_replication_role",
            {},
            [&](const PgRowView& rv) { if (rv.size() > 0 && !rv.is_null(0)) repl_role = rv.as_str(0); },
            false,
        },
        {
            "SELECT EXISTS (SELECT 1 FROM pg_catalog.pg_namespace WHERE nspname = 'fsus_legacy_candidate')",
            {},
            [&](const PgRowView& rv) { if (rv.size() > 0) has_legacy_ns = rv.as_bool(0); },
            false,
        },
        {
            "SELECT c.relname "
            "FROM pg_catalog.pg_class c "
            "JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace "
            "WHERE n.nspname = 'public' AND c.relkind = 'r' AND c.relpersistence = 'p'",
            {},
            [&](const PgRowView& rv) { if (rv.size() > 0 && !rv.is_null(0)) present_tables.insert(rv.as_str(0)); },
            false,
        },
        {
            "SELECT c.relname "
            "FROM pg_catalog.pg_class c "
            "JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace "
            "WHERE n.nspname = 'public' AND c.relkind = 'r' "
            "  AND (c.relrowsecurity OR c.relhasrules "
            "       OR EXISTS (SELECT 1 FROM pg_catalog.pg_trigger tr WHERE tr.tgrelid = c.oid AND NOT tr.tgisinternal) "
            "       OR EXISTS (SELECT 1 FROM pg_catalog.pg_inherits inh WHERE c.oid IN (inh.inhrelid, inh.inhparent))) "
            "LIMIT 1",
            {},
            [&](const PgRowView& rv) { if (rv.size() > 0 && !rv.is_null(0) && bad_rel.empty()) bad_rel = rv.as_str(0); },
            false,
        },
        {
            "SELECT EXISTS ("
            "  SELECT 1 FROM pg_catalog.pg_attribute a "
            "  JOIN pg_catalog.pg_class c ON c.oid = a.attrelid "
            "  JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace "
            "  WHERE n.nspname = 'public' AND c.relname = 'article_revision' "
            "    AND a.attname = 'author_summary' AND NOT a.attisdropped), "
            "EXISTS (SELECT 1 FROM pg_catalog.pg_attribute a "
            "  WHERE a.attrelid = pg_catalog.to_regclass('public.article_publication_cover') "
            "    AND a.attname = 'content_hash' AND a.atttypid = 'pg_catalog.bytea'::regtype "
            "    AND a.attnotnull AND NOT a.attisdropped), "
            "EXISTS (SELECT 1 FROM pg_catalog.pg_attribute a "
            "  WHERE a.attrelid = pg_catalog.to_regclass('public.article_publication_canonical') "
            "    AND a.attname = 'backdrop_sha384' AND a.atttypid = 'pg_catalog.bytea'::regtype "
            "    AND NOT a.attisdropped), "
            "(SELECT count(*) = 6 FROM pg_catalog.pg_attribute a "
            "  JOIN pg_catalog.pg_class c ON c.oid = a.attrelid "
            "  JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace "
            "  WHERE n.nspname = 'public' AND c.relname IN ("
            "    'site_traffic_daily', 'site_traffic_daily_summary', 'site_traffic_path_daily', "
            "    'site_traffic_referrer_daily', 'site_traffic_client_daily', 'site_traffic_article_region_daily') "
            "    AND a.attname = 'day_utc' AND a.atttypid = 'pg_catalog.date'::regtype AND NOT a.attisdropped)",
            {},
            [&](const PgRowView& rv) {
                has_summary_col = rv.as_bool(0);
                has_cover_digest_col = rv.as_bool(1);
                has_canonical_backdrop_col = rv.as_bool(2);
                has_traffic_day_utc_cols = rv.as_bool(3);
            },
            false,
        },
        {
            "SELECT EXISTS ("
            "  SELECT 1 FROM pg_catalog.pg_constraint k "
            "  JOIN pg_catalog.pg_class c ON c.oid = k.conrelid "
            "  JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace "
            "  WHERE n.nspname = 'public' AND c.relname = 'private_media' AND k.contype = 'c' "
            "    AND pg_catalog.regexp_replace(pg_catalog.pg_get_constraintdef(k.oid, true), '[[:space:]]', '', 'g') LIKE '%<=3%')",
            {},
            [&](const PgRowView& rv) { if (rv.size() > 0) webp_chk = rv.as_bool(0); },
            false,
        },
    }};
    (void)conn.execute_pipeline(pipe);

    if (repl_role != "origin") {
        rep.errors.emplace_back("The PostgreSQL session must enforce local integrity triggers.");
        return rep;
    }
    if (has_legacy_ns) {
        rep.errors.emplace_back("The database is an isolated legacy import candidate and cannot serve.");
        return rep;
    }

    rep.table_count = static_cast<int>(present_tables.size());

    const auto expected_tables = extract_expected_tables_from_sql();
    for (const auto& tbl : expected_tables) {
        if (!present_tables.contains(tbl)) {
            if (tbl == "author_document_export" && !admission.document_exports) continue;
            if (tbl.starts_with("admin_") && !admission.admin_identity) continue;
            rep.errors.push_back(std::format("Missing required PostgreSQL relation public.{}.", tbl));
        }
    }

    if (!rep.errors.empty()) {
        return rep;
    }

    if (!bad_rel.empty()) {
        rep.errors.push_back(std::format("Relation public.{} uses disallowed triggers, rules, RLS, or inheritance.", bad_rel));
        return rep;
    }

    // Pipeline schema marker version check
    std::vector<std::int32_t> v2_vers;
    std::vector<PgPipelineItem> ver_pipe;
    ver_pipe.push_back({
        "SELECT version FROM public.v2_schema",
        {},
        [&](const PgRowView& rv) { if (rv.size() > 0) v2_vers.push_back(rv.as_i32(0)); },
        false,
    });
    (void)conn.execute_pipeline(ver_pipe);

    if (v2_vers.size() != 1 || v2_vers[0] != 1) {
        rep.errors.emplace_back("Expected a single FsusBlog V2 schema marker at version 1.");
        return rep;
    }
    if (admission.article_summary && !has_summary_col) {
        rep.errors.emplace_back("The article author summary column is missing.");
        return rep;
    }
    if (!has_cover_digest_col) {
        rep.errors.emplace_back("The publication cover requires a non-null bytea content_hash column.");
        return rep;
    }
    if (!has_canonical_backdrop_col) {
        rep.errors.emplace_back("The publication canonical table requires a bytea backdrop_sha384 column.");
        return rep;
    }
    if (!has_traffic_day_utc_cols) {
        rep.errors.emplace_back("All daily traffic tables require UTC date day_utc columns.");
        return rep;
    }

    rep.webp_media = webp_chk;
    rep.root_comment_pow_installed = present_tables.contains("root_comment_pow_policy") || present_tables.contains("admin_root_comment_pow_step_up");
    rep.author_text_rebuild_installed = present_tables.contains("author_text_rebuild") || present_tables.contains("author_text_index_state");
    rep.document_export_provider_current = present_tables.contains("author_document_export");
    rep.ok = true;

    tx.commit();
    return rep;
}

InstanceLease::InstanceLease(const PgConnectionConfig& base_cfg) : cfg_(base_cfg) {
    cfg_.application_name = "fsusblog-v3-lease";
    cfg_.command_timeout_ms = 2000;
}

InstanceLease::~InstanceLease() {
    stop();
}

SchemaVerificationReport InstanceLease::start(SchemaAdmission admission) {
    stop();
    stop_requested_.store(false, std::memory_order_release);

    owner_ = std::make_unique<PgConnection>(cfg_);
    std::array<PgParam, 1> lock_params = {PgParam::i64(locks::Ownership)};
    auto locked = owner_->scalar("SELECT pg_catalog.pg_try_advisory_lock($1)", lock_params);
    if (!locked || !locked->as_bool()) {
        owner_->close();
        throw std::runtime_error("Another FsusBlog V3/V2 instance or maintenance CLI currently holds the PostgreSQL ownership lease.");
    }

    auto ident = owner_->query(
        "SELECT pg_catalog.pg_backend_pid(), "
        "       (EXTRACT(EPOCH FROM a.backend_start) * 1000000)::bigint "
        "FROM pg_catalog.pg_stat_get_activity(pg_catalog.pg_backend_pid()) a");
    if (ident.empty()) {
        owner_->close();
        throw std::runtime_error("Could not observe PostgreSQL lease backend identity.");
    }
    owner_pid_ = ident[0][0].as_i32();
    owner_backend_start_us_ = ident[0][1].as_i64();

    report_ = verify_current_schema(*owner_, admission);
    if (!report_.ok) {
        std::string joined;
        for (const auto& e : report_.errors) {
            if (!joined.empty()) joined += " ";
            joined += e;
        }
        owner_->close();
        throw std::runtime_error(std::format("Schema verification failed: {}", joined));
    }

    // Wait for any draining previous instance's protected transactions via exclusive handoff lock,
    // and atomically advance the fenced 1-row lease epoch so late zombie writers fail closed without
    // scanning pg_locks (zero LockMgrLock partition contention on every protected transaction!).
    {
        PgTransaction drain_tx(*owner_, IsolationLevel::ReadCommitted, false);
        std::array<PgParam, 2> ho = {PgParam::i32(locks::HandoffClass), PgParam::i32(locks::HandoffObject)};
        (void)owner_->execute("SELECT pg_catalog.pg_advisory_xact_lock($1, $2)", ho);
        auto ep = owner_->scalar_args(
            "INSERT INTO public.instance_lease_state (singleton, epoch, owner_pid, owner_backend_start_us, updated_at) "
            "VALUES (true, 1, $1, $2, pg_catalog.clock_timestamp()) "
            "ON CONFLICT (singleton) DO UPDATE SET "
            "  epoch = public.instance_lease_state.epoch + 1, "
            "  owner_pid = EXCLUDED.owner_pid, "
            "  owner_backend_start_us = EXCLUDED.owner_backend_start_us, "
            "  updated_at = EXCLUDED.updated_at "
            "RETURNING epoch",
            owner_pid_, owner_backend_start_us_);
        if (!ep) {
            drain_tx.rollback();
            owner_->close();
            throw std::runtime_error("Could not establish fenced PostgreSQL lease epoch.");
        }
        owner_epoch_ = ep->as_i64();
        drain_tx.commit();
    }

    if (!verify_ownership_on(*owner_)) {
        owner_->close();
        throw std::runtime_error("Lost PostgreSQL ownership lease immediately after schema verification.");
    }

    valid_until_ns_.store(monotonic_ns() + kLeaseDurationNs, std::memory_order_release);
    monitor_thread_ = std::jthread([this]() { heartbeat_loop(); });
    return report_;
}

void InstanceLease::stop() noexcept {
    stop_requested_.store(true, std::memory_order_release);
    valid_until_ns_.store(lease_detail::kStopped, std::memory_order_release);
    if (monitor_thread_.joinable()) {
        monitor_thread_.join();
    }
    if (owner_) {
        owner_->close();
        owner_.reset();
    }
}

int InstanceLease::observe_age_ms() const {
    std::int64_t deadline = valid_until_ns_.load(std::memory_order_acquire);
    if (deadline <= 0) return 1000;
    std::int64_t rem_ns = deadline - monotonic_ns();
    if (rem_ns <= 0) return 1000;
    int rem_ms = static_cast<int>(rem_ns / 1'000'000LL);
    return std::clamp(1000 - rem_ms, 0, 1000);
}

bool InstanceLease::verify_ownership_on(PgConnection& db) {
    std::uint32_t hi = static_cast<std::uint32_t>(static_cast<std::uint64_t>(locks::Ownership) >> 32);
    std::uint32_t lo = static_cast<std::uint32_t>(static_cast<std::uint64_t>(locks::Ownership) & 0xFFFFFFFFu);
    std::array<PgParam, 4> params = {
        PgParam::i32(owner_pid_),
        PgParam::i64(owner_backend_start_us_),
        PgParam::i32(static_cast<std::int32_t>(hi)),
        PgParam::i32(static_cast<std::int32_t>(lo)),
    };
    auto ok = db.scalar(
        "SELECT EXISTS ("
        "  SELECT 1 FROM pg_catalog.pg_locks l "
        "  JOIN pg_catalog.pg_stat_get_activity($1) a ON a.pid = l.pid "
        "  WHERE l.locktype = 'advisory' AND l.granted "
        "    AND l.pid = $1 "
        "    AND (EXTRACT(EPOCH FROM a.backend_start) * 1000000)::bigint = $2 "
        "    AND l.classid = ($3::int4)::oid AND l.objid = ($4::int4)::oid AND l.objsubid = 1)",
        params);
    return ok && ok->as_bool();
}

void InstanceLease::begin_and_enter_protected_tx(PgConnection& db, IsolationLevel level) {
    std::string_view begin_sql = "BEGIN ISOLATION LEVEL READ COMMITTED";
    switch (level) {
        case IsolationLevel::ReadCommitted: begin_sql = "BEGIN ISOLATION LEVEL READ COMMITTED"; break;
        case IsolationLevel::RepeatableRead: begin_sql = "BEGIN ISOLATION LEVEL REPEATABLE READ"; break;
        case IsolationLevel::Serializable: begin_sql = "BEGIN ISOLATION LEVEL SERIALIZABLE"; break;
    }

    std::array<PgParam, 2> ho = {PgParam::i32(locks::HandoffClass), PgParam::i32(locks::HandoffObject)};
    std::array<PgParam, 3> own_p = {
        PgParam::i64(owner_epoch_),
        PgParam::i32(owner_pid_),
        PgParam::i64(owner_backend_start_us_),
    };

    bool owned = false;
    // Fuse BEGIN + pg_advisory_xact_lock_shared + zero-LockMgrLock 1-row fenced epoch & O(1) PID probe
    // into ONE strict FIFO PG v3 Pipeline RTT (zero pg_locks 16-partition LWLock scan!).
    std::array<PgPipelineItem, 3> pipe = {{
        {begin_sql, {}, {}, true},
        {"SELECT pg_catalog.pg_advisory_xact_lock_shared($1, $2)", ho, {}, true},
        {
            "SELECT EXISTS ("
            "  SELECT 1 FROM public.instance_lease_state s "
            "  CROSS JOIN LATERAL pg_catalog.pg_stat_get_activity($2) a "
            "  WHERE s.singleton AND s.epoch = $1 AND s.owner_pid = $2 "
            "    AND (EXTRACT(EPOCH FROM a.backend_start) * 1000000)::bigint = $3)",
            own_p,
            [&owned](const PgRowView& rv) { if (rv.size() > 0) owned = rv.as_bool(0); },
            false,
        },
    }};
    try {
        db.execute_pipeline_discard(pipe);
    } catch (...) {
        if (db.in_transaction()) {
            try { db.execute_batch_sql("ROLLBACK"); } catch (...) { db.close(); }
        }
        throw;
    }
    if (!owned || !is_current()) {
        if (!owned) lease_detail::mark_dead(valid_until_ns_);
        if (db.in_transaction()) {
            try { db.execute_batch_sql("ROLLBACK"); } catch (...) { db.close(); }
        }
        throw PublicUnavailableError();
    }
}

namespace {

constexpr std::string_view kProtectedBeginReadCommitted = "BEGIN ISOLATION LEVEL READ COMMITTED";
constexpr std::string_view kProtectedBeginRepeatableRead = "BEGIN ISOLATION LEVEL REPEATABLE READ";
constexpr std::string_view kProtectedBeginSerializable = "BEGIN ISOLATION LEVEL SERIALIZABLE";
constexpr std::string_view kProtectedHandoffLockSql = "SELECT pg_catalog.pg_advisory_xact_lock_shared($1, $2)";
// Fail-closed 1-RTT SQL lease guard: aborts the pipelined transaction with SQLSTATE 22012
// BEFORE any subsequent pipelined DML runs if lease ownership was revoked or handed off.
constexpr std::string_view kProtectedLeaseGuard1RttSql =
    "SELECT 1 / CASE WHEN EXISTS ("
    "  SELECT 1 FROM public.instance_lease_state s "
    "  CROSS JOIN LATERAL pg_catalog.pg_stat_get_activity($2) a "
    "  WHERE s.singleton AND s.epoch = $1 AND s.owner_pid = $2 "
    "    AND (EXTRACT(EPOCH FROM a.backend_start) * 1000000)::bigint = $3"
    ") THEN 1 ELSE 0 END";
constexpr std::string_view kProtectedCommitSql = "COMMIT";

[[nodiscard]] constexpr std::string_view begin_sql_for(IsolationLevel level) noexcept {
    switch (level) {
        case IsolationLevel::ReadCommitted: return kProtectedBeginReadCommitted;
        case IsolationLevel::RepeatableRead: return kProtectedBeginRepeatableRead;
        case IsolationLevel::Serializable: return kProtectedBeginSerializable;
    }
    return kProtectedBeginReadCommitted;
}

} // namespace

void InstanceLease::begin_and_enter_protected_tx_with_prelude(
    PgConnection& db, std::span<const PgPipelineItem> prelude, IsolationLevel level) {
    if (prelude.empty()) {
        begin_and_enter_protected_tx(db, level);
        return;
    }
    std::array<PgParam, 2> ho = {PgParam::i32(locks::HandoffClass), PgParam::i32(locks::HandoffObject)};
    std::array<PgParam, 3> own_p = {
        PgParam::i64(owner_epoch_),
        PgParam::i32(owner_pid_),
        PgParam::i64(owner_backend_start_us_),
    };

    const std::size_t n_user = prelude.size();
    const std::size_t n_total = n_user + 3;
    bool owned = false;

    auto populate_pipe = [&](PgPipelineItem* dst) {
        dst[0] = PgPipelineItem{begin_sql_for(level), {}, {}, true};
        dst[1] = PgPipelineItem{kProtectedHandoffLockSql, ho, {}, true};
        dst[2] = PgPipelineItem{
            kProtectedLeaseGuard1RttSql,
            own_p,
            [&owned](const PgRowView& rv) noexcept {
                if (rv.size() > 0 && !rv.is_null(0)) owned = true;
            },
            false,
        };
        for (std::size_t i = 0; i < n_user; ++i) {
            const auto& src = prelude[i];
            if (src.on_row) {
                dst[3 + i] = PgPipelineItem{
                    src.sql,
                    src.params,
                    [cb = &src.on_row](const PgRowView& rv) { (*cb)(rv); },
                    src.skip_describe,
                };
            } else {
                dst[3 + i] = PgPipelineItem{src.sql, src.params, {}, src.skip_describe};
            }
        }
    };

    try {
        if (n_total <= 16) {
            std::array<PgPipelineItem, 16> stack_pipe{};
            populate_pipe(stack_pipe.data());
            db.execute_pipeline_discard(std::span<const PgPipelineItem>(stack_pipe.data(), n_total));
        } else {
            std::vector<PgPipelineItem> heap_pipe(n_total);
            populate_pipe(heap_pipe.data());
            db.execute_pipeline_discard(heap_pipe);
        }
    } catch (const PgError& e) {
        const bool guard_rejected = !owned && e.sqlstate == "22012";
        if (guard_rejected) lease_detail::mark_dead(valid_until_ns_);
        if (db.in_transaction()) {
            try { db.execute_batch_sql("ROLLBACK"); } catch (...) { db.close(); }
        }
        if (guard_rejected) throw PublicUnavailableError();
        throw;
    } catch (...) {
        if (db.in_transaction()) {
            try { db.execute_batch_sql("ROLLBACK"); } catch (...) { db.close(); }
        }
        throw;
    }

    if (!owned || !is_current()) {
        if (!owned) lease_detail::mark_dead(valid_until_ns_);
        if (db.in_transaction()) {
            try { db.execute_batch_sql("ROLLBACK"); } catch (...) { db.close(); }
        }
        throw PublicUnavailableError();
    }
}

std::vector<std::int64_t> InstanceLease::run_protected_pipeline_on(
    PgConnection& db,
    std::span<const PgPipelineItem> items,
    IsolationLevel level) {
    require_current();
    if (items.empty()) return {};

    std::array<PgParam, 2> ho = {PgParam::i32(locks::HandoffClass), PgParam::i32(locks::HandoffObject)};
    std::array<PgParam, 3> own_p = {
        PgParam::i64(owner_epoch_),
        PgParam::i32(owner_pid_),
        PgParam::i64(owner_backend_start_us_),
    };

    const std::size_t n_user = items.size();
    const std::size_t n_total = n_user + 4;
    bool owned = false;

    auto populate_pipe = [&](PgPipelineItem* dst) {
        dst[0] = PgPipelineItem{begin_sql_for(level), {}, {}, true};
        dst[1] = PgPipelineItem{kProtectedHandoffLockSql, ho, {}, true};
        dst[2] = PgPipelineItem{
            kProtectedLeaseGuard1RttSql,
            own_p,
            [&owned](const PgRowView& rv) noexcept {
                if (rv.size() > 0 && !rv.is_null(0)) owned = true;
            },
            false,
        };
        for (std::size_t i = 0; i < n_user; ++i) {
            const auto& src = items[i];
            if (src.on_row) {
                dst[3 + i] = PgPipelineItem{
                    src.sql,
                    src.params,
                    [cb = &src.on_row](const PgRowView& rv) { (*cb)(rv); },
                    src.skip_describe,
                };
            } else {
                dst[3 + i] = PgPipelineItem{src.sql, src.params, {}, src.skip_describe};
            }
        }
        dst[3 + n_user] = PgPipelineItem{kProtectedCommitSql, {}, {}, true};
    };

    std::vector<std::int64_t> all_affected;
    try {
        if (n_total <= 16) {
            std::array<PgPipelineItem, 16> stack_pipe{};
            populate_pipe(stack_pipe.data());
            all_affected = db.execute_pipeline(std::span<const PgPipelineItem>(stack_pipe.data(), n_total));
        } else {
            std::vector<PgPipelineItem> heap_pipe(n_total);
            populate_pipe(heap_pipe.data());
            all_affected = db.execute_pipeline(heap_pipe);
        }
    } catch (const PgError& e) {
        const bool guard_rejected = !owned && e.sqlstate == "22012";
        if (guard_rejected) lease_detail::mark_dead(valid_until_ns_);
        if (db.in_transaction()) {
            try { db.execute_batch_sql("ROLLBACK"); } catch (...) { db.close(); }
        }
        if (guard_rejected) throw PublicUnavailableError();
        throw;
    } catch (...) {
        if (db.in_transaction()) {
            try { db.execute_batch_sql("ROLLBACK"); } catch (...) { db.close(); }
        }
        throw;
    }

    if (!owned || !is_current()) {
        if (!owned) lease_detail::mark_dead(valid_until_ns_);
        throw PublicUnavailableError();
    }
    std::vector<std::int64_t> out(n_user, 0);
    for (std::size_t i = 0; i < n_user && (3 + i) < all_affected.size(); ++i) {
        out[i] = all_affected[3 + i];
    }
    return out;
}

void InstanceLease::run_protected_pipeline_discard_on(
    PgConnection& db,
    std::span<const PgPipelineItem> items,
    IsolationLevel level) {
    require_current();
    if (items.empty()) return;

    std::array<PgParam, 2> ho = {PgParam::i32(locks::HandoffClass), PgParam::i32(locks::HandoffObject)};
    std::array<PgParam, 3> own_p = {
        PgParam::i64(owner_epoch_),
        PgParam::i32(owner_pid_),
        PgParam::i64(owner_backend_start_us_),
    };

    const std::size_t n_user = items.size();
    const std::size_t n_total = n_user + 4;
    bool owned = false;

    auto populate_pipe = [&](PgPipelineItem* dst) {
        dst[0] = PgPipelineItem{begin_sql_for(level), {}, {}, true};
        dst[1] = PgPipelineItem{kProtectedHandoffLockSql, ho, {}, true};
        dst[2] = PgPipelineItem{
            kProtectedLeaseGuard1RttSql,
            own_p,
            [&owned](const PgRowView& rv) noexcept {
                if (rv.size() > 0 && !rv.is_null(0)) owned = true;
            },
            false,
        };
        for (std::size_t i = 0; i < n_user; ++i) {
            const auto& src = items[i];
            if (src.on_row) {
                dst[3 + i] = PgPipelineItem{
                    src.sql,
                    src.params,
                    [cb = &src.on_row](const PgRowView& rv) { (*cb)(rv); },
                    src.skip_describe,
                };
            } else {
                dst[3 + i] = PgPipelineItem{src.sql, src.params, {}, src.skip_describe};
            }
        }
        dst[3 + n_user] = PgPipelineItem{kProtectedCommitSql, {}, {}, true};
    };

    try {
        if (n_total <= 16) {
            std::array<PgPipelineItem, 16> stack_pipe{};
            populate_pipe(stack_pipe.data());
            db.execute_pipeline_discard(std::span<const PgPipelineItem>(stack_pipe.data(), n_total));
        } else {
            std::vector<PgPipelineItem> heap_pipe(n_total);
            populate_pipe(heap_pipe.data());
            db.execute_pipeline_discard(heap_pipe);
        }
    } catch (const PgError& e) {
        const bool guard_rejected = !owned && e.sqlstate == "22012";
        if (guard_rejected) lease_detail::mark_dead(valid_until_ns_);
        if (db.in_transaction()) {
            try { db.execute_batch_sql("ROLLBACK"); } catch (...) { db.close(); }
        }
        if (guard_rejected) throw PublicUnavailableError();
        throw;
    } catch (...) {
        if (db.in_transaction()) {
            try { db.execute_batch_sql("ROLLBACK"); } catch (...) { db.close(); }
        }
        throw;
    }

    if (!owned || !is_current()) {
        if (!owned) lease_detail::mark_dead(valid_until_ns_);
        throw PublicUnavailableError();
    }
}

std::int64_t InstanceLease::run_protected_returning_i64_on(
    PgConnection& db, std::string_view sql, std::span<const PgParam> params) {
    require_current();
    std::array<PgParam, 2> ho = {PgParam::i32(locks::HandoffClass), PgParam::i32(locks::HandoffObject)};
    std::array<PgParam, 3> own_p = {
        PgParam::i64(owner_epoch_),
        PgParam::i32(owner_pid_),
        PgParam::i64(owner_backend_start_us_),
    };

    bool owned = false;
    std::int64_t result = 0;
    std::array<PgPipelineItem, 5> pipe = {{
        {kProtectedBeginReadCommitted, {}, {}, true},
        {kProtectedHandoffLockSql, ho, {}, true},
        {
            kProtectedLeaseGuard1RttSql,
            own_p,
            [&owned](const PgRowView& rv) noexcept {
                if (rv.size() > 0 && !rv.is_null(0)) owned = true;
            },
            false,
        },
        {
            sql,
            params,
            [&result](const PgRowView& row) noexcept {
                if (!row.is_null(0)) result = row.as_i64(0);
            },
            false,
        },
        {kProtectedCommitSql, {}, {}, true},
    }};

    try {
        db.execute_pipeline_discard(pipe);
    } catch (const PgError& e) {
        const bool guard_rejected = !owned && e.sqlstate == "22012";
        if (guard_rejected) lease_detail::mark_dead(valid_until_ns_);
        if (db.in_transaction()) {
            try { db.execute_batch_sql("ROLLBACK"); } catch (...) { db.close(); }
        }
        if (guard_rejected) throw PublicUnavailableError();
        throw;
    } catch (...) {
        if (db.in_transaction()) {
            try { db.execute_batch_sql("ROLLBACK"); } catch (...) { db.close(); }
        }
        throw;
    }

    if (!owned || !is_current()) {
        if (!owned) lease_detail::mark_dead(valid_until_ns_);
        throw PublicUnavailableError();
    }
    return result;
}

void InstanceLease::heartbeat_loop() {
    while (!stop_requested_.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(kHeartbeatIntervalMs));
        if (stop_requested_.load(std::memory_order_acquire)) break;
        auto deadline = valid_until_ns_.load(std::memory_order_acquire);
        if (deadline <= 0) break;
        const auto started_ns = monotonic_ns();
        if (!lease_detail::check_current(valid_until_ns_, deadline, [started_ns] { return started_ns; })) break;
        try {
            if (!owner_ || !owner_->is_healthy() || !verify_ownership_on(*owner_)) {
                lease_detail::mark_dead(valid_until_ns_);
                break;
            }
        } catch (...) {
            lease_detail::mark_dead(valid_until_ns_);
            break;
        }
        const auto renewed_deadline = started_ns + kLeaseDurationNs;
        if (monotonic_ns() >= renewed_deadline) {
            lease_detail::mark_dead(valid_until_ns_);
            break;
        }
        if (!lease_detail::replace_observed_deadline(valid_until_ns_, deadline, renewed_deadline)) break;
    }
}

} // namespace fsus::pg
