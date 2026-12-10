module fsus.cli;

import std;
import fsus.types;
import fsus.resources;
import fsus.sys;
import fsus.crypto;
import fsus.json;
import fsus.js;
import fsus.contracts;
import fsus.pg;

namespace fsus::cli {

namespace {

constexpr std::int64_t kBootstrapAdvisoryLock = 4815262471654073021LL;

[[nodiscard]] std::string compute_bundled_schema_sha384() {
    crypto::Sha384 h;
    h.update(resources::sql_01_core());
    h.update("\n");
    h.update(resources::sql_02_authoring());
    h.update("\n");
    h.update(resources::sql_03_community());
    h.update("\n");
    h.update(resources::sql_04_operations());
    h.update("\n");
    h.update(resources::sql_05_v1_fusion());
    return to_lower_hex(h.finalize());
}

[[nodiscard]] pg::PgConnection connect_from_env() {
    auto db_env = sys::getenv_opt("FSUSBLOG_DB");
    if (!db_env || db_env->empty()) {
        throw std::runtime_error("Environment variable FSUSBLOG_DB is required.");
    }
    auto cfg = pg::PgConnectionConfig::parse(*db_env);
    cfg.application_name = "fsusblog-cli-v3";
    return pg::PgConnection(cfg);
}

[[nodiscard]] std::int32_t count_dictionary_terms(std::string_view content) noexcept {
    std::int32_t count = 0;
    std::size_t pos = 0;
    while (pos < content.size()) {
        auto nl = content.find('\n', pos);
        std::string_view line = (nl == std::string_view::npos) ? content.substr(pos) : content.substr(pos, nl - pos);
        while (!line.empty() && (line.front() == ' ' || line.front() == '\t' || line.front() == '\r')) line.remove_prefix(1);
        while (!line.empty() && (line.back() == ' ' || line.back() == '\t' || line.back() == '\r')) line.remove_suffix(1);
        if (!line.empty() && !line.starts_with('#')) ++count;
        if (nl == std::string_view::npos) break;
        pos = nl + 1;
    }
    return count;
}

void seed_default_filter_dictionaries(pg::PgConnection& db) {
    struct DefaultDict {
        std::string_view id;
        std::string_view kind;
        std::string_view name;
        std::string_view content;
        std::string_view note;
    };
    const std::array<DefaultDict, 2> defaults{{
        {"default-sensitive", "sensitive", "Default Sensitive Words", resources::default_sensitive_words_txt(), "Built-in default sensitive word dictionary"},
        {"default-ad", "ad", "Default Advertising Words", resources::default_ad_words_txt(), "Built-in default advertising word dictionary"},
    }};
    for (const auto& d : defaults) {
        const std::int32_t wcnt = count_dictionary_terms(d.content);
        const std::string sha = to_lower_hex(crypto::Sha384::hash(d.content));
        db.execute_args(
            "INSERT INTO public.v1_filter_dictionary (id, kind, name, enabled, current_version, updated_at) "
            "VALUES ($1, $2, $3, true, 1, pg_catalog.clock_timestamp()) "
            "ON CONFLICT (id) DO NOTHING",
            d.id, d.kind, d.name);
        db.execute_args(
            "INSERT INTO public.v1_filter_dictionary_version (dict_id, version, content_text, word_count, sha384_hex, note) "
            "VALUES ($1, 1, $2, $3, $4, $5) "
            "ON CONFLICT (dict_id, version) DO NOTHING",
            d.id, d.content, wcnt, sha, d.note);
    }
}

[[nodiscard]] bool is_valid_admin_handle(std::string_view h) noexcept {
    if (h.empty() || h.size() > 64) return false;
    if (!(h[0] >= 'a' && h[0] <= 'z')) return false;
    for (char c : h) {
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-')) {
            return false;
        }
    }
    return true;
}

void print_usage() {
    std::cerr <<
        "Usage: fsusblog-cli <command> [options]\n"
        "Commands:\n"
        "  init-secrets                        Generate hex keys for TOTP, recovery pepper, and subscriptions\n"
        "  plan [OUT_PLAN.json]                Inspect empty PostgreSQL target and emit migration plan JSON\n"
        "  apply <PLAN.json>                   Atomically apply V2/V3 PostgreSQL schema (01..04 + v2_schema=1)\n"
        "  verify                              Verify PostgreSQL schema tables and invariants\n"
        "  inventory [--counts]                List public schema tables (and row counts)\n"
        "  admin-identity bootstrap <HANDLE>   Create/enable admin principal and emit bootstrap invitation token\n"
        "  admin-identity rotate-passkey <H>    bump generation and emit fresh passkey bootstrap token\n"
        "  admin-identity revoke-all <HANDLE>  Revoke active admin sessions and invitations\n"
        "  admin-identity disable <HANDLE>     Disable admin principal and revoke sessions\n"
        "  operator [--reader] <NAME>          Ensure user (+admin unless --reader) and issue sign-in ticket\n"
        "  ticket <NAME>                       Issue one-time login ticket for reader/operator account\n"
        "  revoke <NAME>                       Increment user generation and revoke all sessions\n"
        "  media-webp schema                   Upgrade media format CHECK constraints to allow WebP (format 3)\n"
        "  publication-canonical verify [ID]   Verify canonical SHA-384 & Merkle root of active publications\n"
        "  publication-transparency <subcmd>   enable | checkpoint-release | checkpoint-daily | checkpoint-daily-auto | verify\n"
        "  extension <subcmd>                  init | status | trust | activate | deactivate | quarantine | release | inspect-fstheme\n"
        "  comment <subcmd>                    handle | policy | moderate\n"
        "  article-public-media <verify|rebuild> Verify or rebuild content-addressed public article media\n"
        "  article-responsibility record ...   Record revision responsibility snapshot\n"
        "  site-subscription issue-cancel ...  Issue one-time cancel proof token for active subscription\n"
        "  notify <USER> <SUBJECT> <BODY>      Deliver offline system notice to reader inbox\n"
        "  backup measure [--hold-snapshot]    Measure PostgreSQL database, deterministic table manifest & media footprint\n"
        "  platform-plugin [render <ID>] ...   Run sandboxed deterministic ES module plugin\n"
        "  keystore rewrap <KEY_FILE>          Re-wrap EnvelopeV3 key file under current FSUSBLOG_MASTER_KEK_*\n"
        "  migrate-legacy <sqlite|mysql|pg> <SRC> [--dry-run] Import legacy V1 SQLite3/MySQL/PG into PG 18\n";
}

int cmd_init_secrets() {
    auto k_kek = crypto::random_bytes(32);
    auto k_aud = crypto::random_bytes(48);
    auto k1 = crypto::random_bytes(32);
    auto k2 = crypto::random_bytes(48);
    auto k3 = crypto::random_bytes(48);
    std::cout << "FSUSBLOG_MASTER_KEK_ID=kek-v1\n"
              << "FSUSBLOG_MASTER_KEK_HEX=" << to_lower_hex(k_kek) << "\n"
              << "FSUSBLOG_AUDIT_HMAC_KEY_HEX=" << to_lower_hex(k_aud) << "\n"
              << "FSUSBLOG_TOTP_KEY_HEX=" << to_lower_hex(k1) << "\n"
              << "FSUSBLOG_RECOVERY_KEY_PEPPER_HEX=" << to_lower_hex(k2) << "\n"
              << "FSUSBLOG_SUBSCRIPTION_HMAC_KEY_HEX=" << to_lower_hex(k3) << "\n";
    return 0;
}

int cmd_plan(std::span<const std::string_view> rest) {
    auto db_env = sys::getenv_opt("FSUSBLOG_DB");
    if (!db_env || db_env->empty()) {
        throw std::runtime_error("Environment variable FSUSBLOG_DB is required.");
    }
    auto cfg = pg::PgConnectionConfig::parse(*db_env);
    pg::PgConnection db(cfg);

    auto db_name_cell = db.scalar("SELECT current_database()");
    std::string db_name = db_name_cell ? db_name_cell->as_str() : cfg.database;
    auto existing_cnt = db.scalar(
        "SELECT COUNT(*) FROM pg_catalog.pg_class c "
        "JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace "
        "WHERE n.nspname = 'public' AND c.relkind = 'r'");
    const std::int64_t table_count = existing_cnt ? existing_cnt->as_i64() : 0;

    json::Object target_obj;
    target_obj.emplace_back("host", cfg.unix_socket_dir.empty() ? cfg.host : cfg.unix_socket_dir);
    target_obj.emplace_back("port", static_cast<std::int64_t>(cfg.port));
    target_obj.emplace_back("database", db_name);
    target_obj.emplace_back("existingTables", table_count);

    json::Object plan_obj;
    plan_obj.emplace_back("version", std::int64_t{1});
    plan_obj.emplace_back("schemaVersion", std::int64_t{1});
    plan_obj.emplace_back("schemaSha384", compute_bundled_schema_sha384());
    plan_obj.emplace_back("target", std::move(target_obj));

    std::string serialized = json::stringify(json::Value(std::move(plan_obj))) + "\n";
    if (!rest.empty()) {
        std::ofstream ofs(std::string(rest[0]), std::ios::binary | std::ios::trunc);
        if (!ofs) throw std::runtime_error(std::format("Cannot write plan file: {}", rest[0]));
        ofs.write(serialized.data(), static_cast<std::streamsize>(serialized.size()));
    } else {
        std::cout << serialized;
    }
    return 0;
}

int cmd_apply(std::span<const std::string_view> rest) {
    if (rest.empty()) {
        throw std::runtime_error("Usage: fsusblog-cli apply <PLAN.json>");
    }
    std::ifstream ifs(std::string(rest[0]), std::ios::binary | std::ios::ate);
    if (!ifs) throw std::runtime_error(std::format("Cannot open plan file: {}", rest[0]));
    const std::streampos end_pos = ifs.tellg();
    std::string content;
    if (end_pos > 0) {
        content.resize(static_cast<std::size_t>(end_pos));
        ifs.seekg(0, std::ios::beg);
        if (!ifs.read(content.data(), static_cast<std::streamsize>(content.size()))) {
            throw std::runtime_error(std::format("Failed reading plan file: {}", rest[0]));
        }
    } else {
        ifs.seekg(0, std::ios::beg);
        std::array<char, 65536> buf{};
        while (ifs) {
            ifs.read(buf.data(), static_cast<std::streamsize>(buf.size()));
            const std::streamsize got = ifs.gcount();
            if (got > 0) content.append(buf.data(), static_cast<std::size_t>(got));
        }
    }
    auto parsed = json::parse(content);
    if (!parsed || !parsed->is_object()) {
        throw std::runtime_error("Invalid PLAN.json format.");
    }
    const auto* sha_v = parsed->find("schemaSha384");
    const std::string expected_sha = compute_bundled_schema_sha384();
    if (!sha_v || !sha_v->is_string() || sha_v->as_str() != expected_sha) {
        throw std::runtime_error("PLAN.json schemaSha384 does not match this binary's bundled SQL schema.");
    }

    auto db = connect_from_env();
    const auto* target_v = parsed->find("target");
    if (target_v && target_v->is_object()) {
        if (const auto* db_v = target_v->find("database"); db_v && db_v->is_string()) {
            auto cur_db = db.scalar("SELECT current_database()");
            if (cur_db && cur_db->as_str() != db_v->as_str()) {
                throw std::runtime_error(std::format(
                    "Target database mismatch: plan expects '{}', connected to '{}'.",
                    db_v->as_str(), cur_db->as_str()));
            }
        }
    }

    pg::PgTransaction tx(db);
    auto locked = db.scalar_args("SELECT pg_catalog.pg_try_advisory_xact_lock($1)", kBootstrapAdvisoryLock);
    if (!locked || !locked->as_bool()) {
        throw std::runtime_error("Another bootstrap/apply operation is currently holding the advisory lock.");
    }

    auto existing_cnt = db.scalar(
        "SELECT COUNT(*) FROM pg_catalog.pg_class c "
        "JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace "
        "WHERE n.nspname = 'public' AND c.relkind = 'r'");
    if (existing_cnt && existing_cnt->as_i64() > 0) {
        throw std::runtime_error("Refusing to apply schema onto a non-empty public schema.");
    }

    db.execute_batch_sql(resources::sql_01_core());
    db.execute_batch_sql(resources::sql_02_authoring());
    db.execute_batch_sql(resources::sql_03_community());
    db.execute_batch_sql(resources::sql_04_operations());
    db.execute_batch_sql(resources::sql_05_v1_fusion());
    db.execute("INSERT INTO public.v2_schema (singleton, version) VALUES (true, 1)");
    seed_default_filter_dictionaries(db);
    tx.commit();

    auto report = pg::verify_current_schema(db, {true, true, true});
    if (!report.ok) {
        for (const auto& e : report.errors) std::cerr << "Schema error: " << e << "\n";
        return 1;
    }

    std::cout << json::stringify(json::obj(
        "applied", true,
        "schemaVersion", std::int64_t{1},
        "tableCount", static_cast<std::int64_t>(report.table_count))) << "\n";
    return 0;
}

int cmd_verify() {
    auto db = connect_from_env();
    auto report = pg::verify_current_schema(db, {true, false, true});
    json::Array errs;
    for (const auto& e : report.errors) errs.emplace_back(e);

    std::cout << json::stringify(json::obj(
        "ok", report.ok,
        "tableCount", static_cast<std::int64_t>(report.table_count),
        "webpMedia", report.webp_media,
        "rootCommentPowInstalled", report.root_comment_pow_installed,
        "authorTextRebuildInstalled", report.author_text_rebuild_installed,
        "errors", std::move(errs))) << "\n";
    return report.ok ? 0 : 1;
}

int cmd_inventory(std::span<const std::string_view> rest) {
    bool with_counts = !rest.empty() && rest[0] == "--counts";
    auto db = connect_from_env();
    auto rows = db.query(
        "SELECT c.relname FROM pg_catalog.pg_class c "
        "JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace "
        "WHERE n.nspname = 'public' AND c.relkind = 'r' ORDER BY c.relname ASC");
    json::Array tables;
    tables.reserve(rows.rows.size());
    if (!with_counts) {
        for (const auto& r : rows.rows) {
            tables.emplace_back(r[0].as_str());
        }
    } else {
        // Pipeline COUNT(*) queries in batches of 32 (187 serial RTTs -> 6 pipelined RTTs!).
        constexpr std::size_t kBatchSize = 32;
        std::vector<std::string> names;
        names.reserve(rows.rows.size());
        for (const auto& r : rows.rows) names.push_back(r[0].as_str());
        std::vector<std::int64_t> counts(names.size(), 0);
        std::vector<std::string> sql_buf;
        std::vector<pg::PgPipelineItem> pipe;
        sql_buf.reserve(kBatchSize);
        pipe.reserve(kBatchSize);
        for (std::size_t base = 0; base < names.size(); base += kBatchSize) {
            const std::size_t end = std::min(base + kBatchSize, names.size());
            sql_buf.clear();
            pipe.clear();
            for (std::size_t i = base; i < end; ++i) {
                sql_buf.push_back(std::format("SELECT COUNT(*)::bigint FROM public.\"{}\"", names[i]));
            }
            for (std::size_t i = base; i < end; ++i) {
                pipe.push_back(pg::PgPipelineItem{
                    sql_buf[i - base],
                    {},
                    [&counts, i](const pg::PgRowView& rv) {
                        if (rv.size() > 0 && !rv.is_null(0)) counts[i] = rv.as_i64(0);
                    },
                    false,
                });
            }
            (void)db.execute_pipeline(pipe);
        }
        for (std::size_t i = 0; i < names.size(); ++i) {
            tables.emplace_back(json::obj("table", std::move(names[i]), "rows", counts[i]));
        }
    }
    std::cout << json::stringify(json::obj("tableCount", rows.row_count(), "tables", std::move(tables))) << "\n";
    return 0;
}

int cmd_admin_identity(std::span<const std::string_view> rest) {
    if (rest.size() < 2) {
        throw std::runtime_error("Usage: fsusblog-cli admin-identity <bootstrap|promote|demote|rotate-passkey|revoke-all|disable> <HANDLE|NAME>");
    }
    std::string_view sub = rest[0];
    std::string_view handle = rest[1];
    if (sub == "bootstrap") {
        if (!is_valid_admin_handle(handle)) {
            throw std::runtime_error("Admin handle must match ^[a-z][a-z0-9_.-]{0,63}$.");
        }
    } else if (handle.empty() || handle.size() > 64) {
        throw std::runtime_error("Account name must be 1..64 bytes.");
    }

    auto db = connect_from_env();
    pg::PgTransaction tx(db);

    auto append_retire_sessions = [](std::vector<pg::PgPipelineItem>& pipe, std::span<const pg::PgParam> dp) {
        pipe.push_back({
            "WITH retired AS (DELETE FROM public.user_session WHERE user_id = $1 RETURNING user_id, sign_in_id) "
            "UPDATE public.admin_sign_in si "
            "SET ended_at = LEAST(si.expires_at, GREATEST(si.started_at, date_trunc('milliseconds', pg_catalog.clock_timestamp()))) "
            "FROM retired WHERE retired.sign_in_id IS NOT NULL "
            "  AND si.principal_id = retired.user_id AND si.id = retired.sign_in_id AND si.ended_at IS NULL",
            dp, {}, true});
        pipe.push_back({
            "UPDATE public.admin_sign_in SET ended_at = LEAST(expires_at, GREATEST(started_at, date_trunc('milliseconds', pg_catalog.clock_timestamp()))) "
            "WHERE principal_id = $1 AND ended_at IS NULL",
            dp, {}, true});
    };

    if (sub == "bootstrap") {
        auto existing = db.query_args("SELECT id, generation FROM public.blog_user WHERE name = $1 FOR UPDATE", handle);
        Uuid pid{};
        std::int64_t next_gen = 1;
        auto [tok, dig] = crypto::generate_token_43_sha384();
        const std::int64_t exp_ms = unix_ms_now() + 10 * 60 * 1000LL;
        std::vector<pg::PgPipelineItem> pipe;
        pipe.reserve(16);
        std::array<pg::PgParam, 1> dp{};
        std::array<pg::PgParam, 2> ins_user_p{};
        std::array<pg::PgParam, 2> upd_user_p{};
        std::array<pg::PgParam, 3> ticket_p{};

        if (existing.empty()) {
            pid = crypto::make_uuid_v4();
            dp = {pg::PgParam::uuid(pid)};
            ins_user_p = {pg::PgParam::uuid(pid), pg::PgParam::text_view(handle)};
            pipe.push_back({"INSERT INTO public.blog_user (id, name, role, enabled, generation) VALUES ($1, $2, 'admin', true, 1)", ins_user_p, {}, true});
        } else {
            pid = existing[0][0].as_uuid();
            next_gen = existing[0][1].as_i64() + 1;
            dp = {pg::PgParam::uuid(pid)};
            upd_user_p = {pg::PgParam::i64(next_gen), pg::PgParam::uuid(pid)};
            pipe.push_back({"UPDATE public.blog_user SET role = 'admin', enabled = true, generation = $1, generation_changed_at = pg_catalog.clock_timestamp() WHERE id = $2", upd_user_p, {}, true});
            append_retire_sessions(pipe, dp);
            pipe.push_back({"DELETE FROM public.login_ticket WHERE user_id = $1", dp, {}, true});
            pipe.push_back({"DELETE FROM public.passkey_challenge WHERE user_id = $1", dp, {}, true});
            pipe.push_back({"DELETE FROM public.mfa_setup WHERE user_id = $1", dp, {}, true});
            pipe.push_back({"DELETE FROM public.mfa_flow WHERE user_id = $1", dp, {}, true});
            pipe.push_back({"DELETE FROM public.site_recovery_flow WHERE user_id = $1", dp, {}, true});
            pipe.push_back({"DELETE FROM public.site_recovery_rebind WHERE user_id = $1", dp, {}, true});
            pipe.push_back({"DELETE FROM public.site_recovery_key WHERE user_id = $1", dp, {}, true});
            pipe.push_back({"DELETE FROM public.passkey_credential WHERE user_id = $1", dp, {}, true});
            pipe.push_back({"DELETE FROM public.passkey_device_pq_enroll WHERE user_id = $1", dp, {}, true});
            pipe.push_back({"DELETE FROM public.passkey_device_pq_key WHERE user_id = $1", dp, {}, true});
        }
        ticket_p = {pg::PgParam::bytea_view(dig), pg::PgParam::uuid(pid), pg::PgParam::timestamptz_ms(exp_ms)};
        pipe.push_back({"INSERT INTO public.login_ticket (digest, user_id, expires_at) VALUES ($1, $2, $3)", ticket_p, {}, true});
        pipe.push_back({"INSERT INTO public.admin_identity_audit (principal_id, action, happened_at, actor) VALUES ($1, 'bootstrap', pg_catalog.clock_timestamp(), 'fsusblog-cli')", dp, {}, true});
        db.execute_pipeline_discard(pipe);
        tx.commit();

        std::cout << json::stringify(json::obj(
            "principalId", pid.to_string(),
            "handle", std::string(handle),
            "role", std::string("admin"),
            "generation", next_gen,
            "ticket", tok,
            "bootstrapToken", tok,
            "expiresAtUtc", format_iso8601_utc(exp_ms))) << "\n";
        return 0;
    }

    if (sub == "promote") {
        auto rows = db.query_args(
            "SELECT id, generation FROM public.blog_user WHERE name = $1 AND role = 'user' AND enabled FOR UPDATE",
            handle);
        if (rows.empty()) throw std::runtime_error("Enabled non-administrator account not found.");
        Uuid pid = rows[0][0].as_uuid();
        std::int64_t next_gen = rows[0][1].as_i64() + 1;
        const std::array<pg::PgParam, 1> dp = {pg::PgParam::uuid(pid)};
        const std::array<pg::PgParam, 2> upd_p = {pg::PgParam::i64(next_gen), pg::PgParam::uuid(pid)};
        std::vector<pg::PgPipelineItem> pipe;
        pipe.reserve(8);
        pipe.push_back({"UPDATE public.blog_user SET role = 'admin', generation = $1, generation_changed_at = pg_catalog.clock_timestamp() WHERE id = $2", upd_p, {}, true});
        append_retire_sessions(pipe, dp);
        pipe.push_back({"DELETE FROM public.login_ticket WHERE user_id = $1", dp, {}, true});
        pipe.push_back({"DELETE FROM public.passkey_challenge WHERE user_id = $1", dp, {}, true});
        pipe.push_back({"DELETE FROM public.mfa_setup WHERE user_id = $1", dp, {}, true});
        pipe.push_back({"DELETE FROM public.mfa_flow WHERE user_id = $1", dp, {}, true});
        pipe.push_back({"INSERT INTO public.admin_identity_audit (principal_id, action, happened_at, actor) VALUES ($1, 'promote', pg_catalog.clock_timestamp(), 'fsusblog-cli')", dp, {}, true});
        db.execute_pipeline_discard(pipe);
        tx.commit();

        std::cout << json::stringify(json::obj(
            "principalId", pid.to_string(),
            "handle", std::string(handle),
            "role", std::string("admin"),
            "enabled", true,
            "generation", next_gen)) << "\n";
        return 0;
    }

    if (sub == "demote" || sub == "rotate-passkey" || sub == "revoke-all" || sub == "disable") {
        auto rows = db.query_args(
            "SELECT id, generation FROM public.blog_user WHERE name = $1 AND role = 'admin' AND enabled FOR UPDATE",
            handle);
        if (rows.empty()) throw std::runtime_error("Enabled administrator account not found.");
        Uuid pid = rows[0][0].as_uuid();
        std::int64_t next_gen = rows[0][1].as_i64() + 1;
        const std::string next_role = (sub == "demote") ? "user" : "admin";
        const bool next_enabled = (sub != "disable");
        const std::array<pg::PgParam, 1> dp = {pg::PgParam::uuid(pid)};
        const std::array<pg::PgParam, 4> upd_p = {
            pg::PgParam::text_view(next_role), pg::PgParam::boolean(next_enabled),
            pg::PgParam::i64(next_gen), pg::PgParam::uuid(pid),
        };
        const std::array<pg::PgParam, 2> aud_p = {pg::PgParam::uuid(pid), pg::PgParam::text_view(sub)};
        std::vector<pg::PgPipelineItem> pipe;
        pipe.reserve(18);
        pipe.push_back({"UPDATE public.blog_user SET role = $1, enabled = $2, generation = $3, generation_changed_at = pg_catalog.clock_timestamp() WHERE id = $4", upd_p, {}, true});
        append_retire_sessions(pipe, dp);
        pipe.push_back({"DELETE FROM public.login_ticket WHERE user_id = $1", dp, {}, true});
        pipe.push_back({"DELETE FROM public.passkey_challenge WHERE user_id = $1", dp, {}, true});
        pipe.push_back({"DELETE FROM public.mfa_setup WHERE user_id = $1", dp, {}, true});
        pipe.push_back({"DELETE FROM public.mfa_flow WHERE user_id = $1", dp, {}, true});
        pipe.push_back({"DELETE FROM public.site_recovery_flow WHERE user_id = $1", dp, {}, true});
        if (sub == "rotate-passkey" || sub == "disable") {
            pipe.push_back({"DELETE FROM public.site_recovery_rebind WHERE user_id = $1", dp, {}, true});
            pipe.push_back({"DELETE FROM public.site_recovery_key WHERE user_id = $1", dp, {}, true});
            pipe.push_back({"DELETE FROM public.passkey_credential WHERE user_id = $1", dp, {}, true});
            pipe.push_back({"DELETE FROM public.passkey_device_pq_enroll WHERE user_id = $1", dp, {}, true});
            pipe.push_back({"DELETE FROM public.passkey_device_pq_key WHERE user_id = $1", dp, {}, true});
        }
        if (sub == "disable") {
            pipe.push_back({"DELETE FROM public.mfa_recovery_code WHERE user_id = $1", dp, {}, true});
            pipe.push_back({"DELETE FROM public.mfa_totp WHERE user_id = $1", dp, {}, true});
        }
        pipe.push_back({"INSERT INTO public.admin_identity_audit (principal_id, action, happened_at, actor) VALUES ($1, $2, pg_catalog.clock_timestamp(), 'fsusblog-cli')", aud_p, {}, true});

        if (sub == "rotate-passkey") {
            auto [tok, dig] = crypto::generate_token_43_sha384();
            const std::int64_t exp_ms = unix_ms_now() + 10 * 60 * 1000LL;
            const std::array<pg::PgParam, 3> ticket_p = {
                pg::PgParam::bytea_view(dig), pg::PgParam::uuid(pid), pg::PgParam::timestamptz_ms(exp_ms),
            };
            pipe.push_back({"INSERT INTO public.login_ticket (digest, user_id, expires_at) VALUES ($1, $2, $3)", ticket_p, {}, true});
            db.execute_pipeline_discard(pipe);
            tx.commit();
            std::cout << json::stringify(json::obj(
                "principalId", pid.to_string(),
                "handle", std::string(handle),
                "role", next_role,
                "generation", next_gen,
                "ticket", tok,
                "bootstrapToken", tok,
                "expiresAtUtc", format_iso8601_utc(exp_ms))) << "\n";
            return 0;
        }
        db.execute_pipeline_discard(pipe);
        tx.commit();
        std::cout << json::stringify(json::obj(
            "principalId", pid.to_string(),
            "handle", std::string(handle),
            "role", next_role,
            "enabled", next_enabled,
            "generation", next_gen)) << "\n";
        return 0;
    }

    throw std::runtime_error(std::format("Unknown admin-identity subcommand: {}", sub));
}

int cmd_operator_or_ticket(std::string_view name, bool ensure_admin) {
    if (name.empty() || name.size() > 64) {
        throw std::runtime_error("Account name must be 1..64 bytes.");
    }
    auto db = connect_from_env();
    pg::PgTransaction tx(db);

    std::array<pg::PgParam, 1> np = {pg::PgParam::text(name)};
    auto urows = db.query("SELECT id, generation FROM public.blog_user WHERE name = $1 FOR UPDATE", np);
    Uuid uid{};
    const std::string role = ensure_admin ? "admin" : "user";
    if (urows.empty()) {
        uid = crypto::make_uuid_v4();
        db.execute_args("INSERT INTO public.blog_user (id, name, role, enabled, generation) VALUES ($1, $2, $3, true, 1)",
            uid, name, role);
    } else {
        uid = urows[0][0].as_uuid();
        if (ensure_admin) {
            db.execute_args("UPDATE public.blog_user SET role = 'admin', enabled = true WHERE id = $1", uid);
        } else {
            db.execute_args("UPDATE public.blog_user SET enabled = true WHERE id = $1", uid);
        }
    }

    auto [ticket_tok, ticket_dig] = crypto::generate_token_43_sha384();
    const std::int64_t exp_ms = unix_ms_now() + 15 * 60 * 1000LL;
    db.execute_args("INSERT INTO public.login_ticket (digest, user_id, expires_at) VALUES ($1, $2, $3)",
        ticket_dig, uid, pg::PgTimestamptz{exp_ms});
    tx.commit();

    std::cout << json::stringify(json::obj(
        "userId", uid.to_string(),
        "name", std::string(name),
        "role", role,
        "ticket", ticket_tok,
        "expiresAtUtc", format_iso8601_utc(exp_ms))) << "\n";
    return 0;
}

int cmd_revoke(std::string_view name) {
    auto db = connect_from_env();
    pg::PgTransaction tx(db);
    auto rows = db.query_args(
        "UPDATE public.blog_user SET generation = generation + 1, generation_changed_at = pg_catalog.clock_timestamp() "
        "WHERE name = $1 RETURNING id, generation",
        name);
    if (rows.empty()) throw std::runtime_error("User not found.");
    Uuid uid = rows[0][0].as_uuid();
    std::array<pg::PgParam, 1> dp = {pg::PgParam::uuid(uid)};
    db.execute(
        "WITH retired AS (DELETE FROM public.user_session WHERE user_id = $1 RETURNING user_id, sign_in_id) "
        "UPDATE public.admin_sign_in si "
        "SET ended_at = LEAST(si.expires_at, GREATEST(si.started_at, date_trunc('milliseconds', pg_catalog.clock_timestamp()))) "
        "FROM retired WHERE retired.sign_in_id IS NOT NULL "
        "  AND si.principal_id = retired.user_id AND si.id = retired.sign_in_id AND si.ended_at IS NULL",
        dp);
    db.execute("DELETE FROM public.login_ticket WHERE user_id = $1", dp);
    tx.commit();

    std::cout << json::stringify(json::obj(
        "userId", uid.to_string(),
        "name", std::string(name),
        "generation", rows[0][1].as_i64())) << "\n";
    return 0;
}

int cmd_media_webp_schema() {
    auto db = connect_from_env();
    pg::PgTransaction tx(db);
    db.execute_batch_sql(
        "ALTER TABLE public.private_media DROP CONSTRAINT IF EXISTS private_media_format_check;\n"
        "ALTER TABLE public.private_media ADD CONSTRAINT private_media_format_check CHECK (format BETWEEN 1 AND 3);\n"
        "ALTER TABLE public.private_media_upload DROP CONSTRAINT IF EXISTS private_media_upload_format_check;\n"
        "ALTER TABLE public.private_media_upload ADD CONSTRAINT private_media_upload_format_check CHECK (format BETWEEN 1 AND 3);\n"
        "ALTER TABLE public.article_publication_media DROP CONSTRAINT IF EXISTS article_publication_media_format_check;\n"
        "ALTER TABLE public.article_publication_media ADD CONSTRAINT article_publication_media_format_check CHECK (format BETWEEN 1 AND 3);");
    tx.commit();
    std::cout << "{\"webpMediaEnabled\":true}\n";
    return 0;
}

} // namespace

int run_cli(std::span<const std::string_view> args) {
    if (args.empty() || args[0] == "--help" || args[0] == "-h" || args[0] == "help") {
        print_usage();
        return args.empty() ? 1 : 0;
    }

    try {
        std::string_view cmd = args[0];
        auto rest = args.subspan(1);

        if (cmd == "init-secrets") return cmd_init_secrets();
        if (cmd == "plan") return cmd_plan(rest);
        if (cmd == "apply") return cmd_apply(rest);
        if (cmd == "verify") return cmd_verify();
        if (cmd == "inventory") return cmd_inventory(rest);
        if (cmd == "admin-identity") return cmd_admin_identity(rest);
        if (cmd == "operator") {
            if (rest.empty()) throw std::runtime_error("Usage: fsusblog-cli operator [--reader] <NAME>");
            if (rest[0] == "--reader") {
                if (rest.size() < 2) throw std::runtime_error("Usage: fsusblog-cli operator --reader <NAME>");
                return cmd_operator_or_ticket(rest[1], false);
            }
            return cmd_operator_or_ticket(rest[0], true);
        }
        if (cmd == "ticket") {
            if (rest.empty()) throw std::runtime_error("Usage: fsusblog-cli ticket <NAME>");
            return cmd_operator_or_ticket(rest[0], false);
        }
        if (cmd == "revoke") {
            if (rest.empty()) throw std::runtime_error("Usage: fsusblog-cli revoke <NAME>");
            return cmd_revoke(rest[0]);
        }
        if (cmd == "media-webp" && !rest.empty() && rest[0] == "schema") {
            return cmd_media_webp_schema();
        }
        if (cmd == "publication-canonical" && !rest.empty() && rest[0] == "verify") {
            return cmd_publication_canonical_verify_ext(rest.subspan(1));
        }
        if (cmd == "publication-transparency") {
            return cmd_publication_transparency_ext(rest);
        }
        if (cmd == "extension") {
            return cmd_extension_ext(rest);
        }
        if (cmd == "comment") {
            return cmd_comment_ext(rest);
        }
        if (cmd == "article-public-media") {
            return cmd_article_public_media_ext(rest);
        }
        if (cmd == "article-responsibility") {
            return cmd_article_responsibility_ext(rest);
        }
        if (cmd == "site-subscription") {
            return cmd_site_subscription_ext(rest);
        }
        if (cmd == "notify") {
            return cmd_notify_ext(rest);
        }
        if (cmd == "backup" && !rest.empty() && rest[0] == "measure") {
            return cmd_backup_measure_ext(rest.subspan(1));
        }
        if (cmd == "platform-plugin") {
            return cmd_platform_plugin_render_ext(rest);
        }
        if (cmd == "keystore") {
            return cmd_keystore_ext(rest);
        }
        if (cmd == "migrate-legacy") {
            return cmd_migrate_legacy_ext(rest);
        }

        std::cerr << "Unknown command: " << cmd << "\n";
        print_usage();
        return 2;
    } catch (const std::exception& ex) {
        std::cerr << "Error: " << ex.what() << "\n";
        return 1;
    }
}

} // namespace fsus::cli
