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
            "    AND a.attname = 'author_summary' AND NOT a.attisdropped)",
            {},
            [&](const PgRowView& rv) { if (rv.size() > 0) has_summary_col = rv.as_bool(0); },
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
            if (tbl.starts_with("admin_") && !admission.admin_identity && tbl != "admin_principal" && tbl != "admin_identity_schema") continue;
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

    // Pipeline schema marker version checks (2 RTTs -> 1 RTT)
    std::vector<std::int32_t> v2_vers;
    std::vector<std::int32_t> adm_vers;
    std::vector<PgPipelineItem> ver_pipe;
    ver_pipe.push_back({
        "SELECT version FROM public.v2_schema",
        {},
        [&](const PgRowView& rv) { if (rv.size() > 0) v2_vers.push_back(rv.as_i32(0)); },
        false,
    });
    const bool check_adm = present_tables.contains("admin_identity_schema");
    if (check_adm) {
        ver_pipe.push_back({
            "SELECT version FROM public.admin_identity_schema",
            {},
            [&](const PgRowView& rv) { if (rv.size() > 0) adm_vers.push_back(rv.as_i32(0)); },
            false,
        });
    }
    (void)conn.execute_pipeline(ver_pipe);

    if (v2_vers.size() != 1 || v2_vers[0] != 1) {
        rep.errors.emplace_back("Expected a single FsusBlog V2 schema marker at version 1.");
        return rep;
    }
    if (check_adm && (adm_vers.size() != 1 || adm_vers[0] != 8)) {
        rep.errors.emplace_back("Expected admin_identity_schema marker at version 8.");
        return rep;
    }
    if (admission.article_summary && !has_summary_col) {
        rep.errors.emplace_back("The article author summary column is missing.");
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
        "       (EXTRACT(EPOCH FROM backend_start) * 1000000)::bigint "
        "FROM pg_catalog.pg_stat_activity "
        "WHERE pid = pg_catalog.pg_backend_pid()");
    if (ident.empty()) {
        owner_->close();
        throw std::runtime_error("Could not observe PostgreSQL lease backend identity.");
    }
    owner_pid_ = ident[0][0].as_i32();
    owner_backend_start_us_ = ident[0][1].as_i64();

    // Wait for any draining previous instance's protected transactions via exclusive handoff lock
    {
        PgTransaction drain_tx(*owner_, IsolationLevel::ReadCommitted, false);
        std::array<PgParam, 2> ho = {PgParam::i32(locks::HandoffClass), PgParam::i32(locks::HandoffObject)};
        (void)owner_->execute("SELECT pg_catalog.pg_advisory_xact_lock($1, $2)", ho);
        drain_tx.commit();
    }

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
    valid_until_ns_.store(-1, std::memory_order_release);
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
        "  JOIN pg_catalog.pg_stat_activity a ON a.pid = l.pid "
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

    std::uint32_t hi = static_cast<std::uint32_t>(static_cast<std::uint64_t>(locks::Ownership) >> 32);
    std::uint32_t lo = static_cast<std::uint32_t>(static_cast<std::uint64_t>(locks::Ownership) & 0xFFFFFFFFu);
    std::array<PgParam, 2> ho = {PgParam::i32(locks::HandoffClass), PgParam::i32(locks::HandoffObject)};
    std::array<PgParam, 4> own_p = {
        PgParam::i32(owner_pid_),
        PgParam::i64(owner_backend_start_us_),
        PgParam::i32(static_cast<std::int32_t>(hi)),
        PgParam::i32(static_cast<std::int32_t>(lo)),
    };

    bool owned = false;
    // Fuse BEGIN + pg_advisory_xact_lock_shared + ownership check into ONE strict FIFO PG v3 Pipeline RTT (3 RTTs -> 1 RTT!)
    std::array<PgPipelineItem, 3> pipe = {{
        {begin_sql, {}, {}, true},
        {"SELECT pg_catalog.pg_advisory_xact_lock_shared($1, $2)", ho, {}, true},
        {
            "SELECT EXISTS ("
            "  SELECT 1 FROM pg_catalog.pg_locks l "
            "  JOIN pg_catalog.pg_stat_activity a ON a.pid = l.pid "
            "  WHERE l.locktype = 'advisory' AND l.granted "
            "    AND l.pid = $1 "
            "    AND (EXTRACT(EPOCH FROM a.backend_start) * 1000000)::bigint = $2 "
            "    AND l.classid = ($3::int4)::oid AND l.objid = ($4::int4)::oid AND l.objsubid = 1)",
            own_p,
            [&owned](const PgRowView& rv) { if (rv.size() > 0) owned = rv.as_bool(0); },
            false,
        },
    }};
    try {
        (void)db.execute_pipeline(pipe);
    } catch (...) {
        if (db.in_transaction()) {
            try { db.execute_batch_sql("ROLLBACK"); } catch (...) { db.close(); }
        }
        throw;
    }
    if (!is_current() || !owned) {
        if (db.in_transaction()) {
            try { db.execute_batch_sql("ROLLBACK"); } catch (...) { db.close(); }
        }
        valid_until_ns_.store(-2, std::memory_order_release);
        throw PublicUnavailableError();
    }
}

void InstanceLease::heartbeat_loop() {
    while (!stop_requested_.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(kHeartbeatIntervalMs));
        if (stop_requested_.load(std::memory_order_acquire)) break;
        try {
            std::int64_t started_ns = monotonic_ns();
            if (owner_ && owner_->is_healthy() && verify_ownership_on(*owner_)) {
                std::int64_t prev = valid_until_ns_.load(std::memory_order_acquire);
                if (prev > 0) {
                    valid_until_ns_.store(started_ns + kLeaseDurationNs, std::memory_order_release);
                }
            } else {
                valid_until_ns_.store(-2, std::memory_order_release);
                break;
            }
        } catch (...) {
            valid_until_ns_.store(-2, std::memory_order_release);
            break;
        }
    }
}

} // namespace fsus::pg
