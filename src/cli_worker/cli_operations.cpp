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

[[nodiscard]] std::string compute_bundled_schema_sha256() {
    crypto::Sha256 h;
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

[[nodiscard]] Uuid make_uuid_v4() {
    Uuid u{};
    crypto::fill_random(u.bytes);
    u.bytes[6] = static_cast<std::uint8_t>((u.bytes[6] & 0x0Fu) | 0x40u);
    u.bytes[8] = static_cast<std::uint8_t>((u.bytes[8] & 0x3Fu) | 0x80u);
    return u;
}

[[nodiscard]] std::pair<std::string, std::array<std::uint8_t, 32>> make_secret_token() {
    auto raw = crypto::random_bytes(32);
    return {base64url_encode(raw), crypto::Sha256::hash(raw)};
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
        "  publication-canonical verify [ID]   Verify canonical SHA-256 & Merkle root of active publications\n"
        "  publication-transparency <subcmd>   enable | checkpoint-release | checkpoint-daily | checkpoint-daily-auto | verify\n"
        "  extension <subcmd>                  init | status | trust | activate | deactivate | quarantine | release | inspect-fstheme\n"
        "  comment <subcmd>                    handle | policy | moderate\n"
        "  article-public-media <verify|rebuild> Verify or rebuild content-addressed public article media\n"
        "  article-responsibility record ...   Record revision responsibility snapshot\n"
        "  site-subscription issue-cancel ...  Issue one-time cancel proof token for active subscription\n"
        "  notify <USER> <SUBJECT> <BODY>      Deliver offline system notice to reader inbox\n"
        "  backup measure [--hold-snapshot]    Measure PostgreSQL database, deterministic table manifest & media footprint\n"
        "  platform-plugin [render <ID>] ...   Run sandboxed deterministic ES module plugin\n"
        "  migrate-legacy <sqlite|mysql|pg> <SRC> [--dry-run] Import legacy V1 SQLite3/MySQL/PG into PG 18\n";
}

int cmd_init_secrets() {
    auto k1 = crypto::random_bytes(32);
    auto k2 = crypto::random_bytes(32);
    auto k3 = crypto::random_bytes(32);
    std::cout << "FSUSBLOG_TOTP_KEY_HEX=" << to_lower_hex(k1) << "\n"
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
    plan_obj.emplace_back("schemaSha256", compute_bundled_schema_sha256());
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
    std::ifstream ifs(std::string(rest[0]), std::ios::binary);
    if (!ifs) throw std::runtime_error(std::format("Cannot open plan file: {}", rest[0]));
    std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    auto parsed = json::parse(content);
    if (!parsed || !parsed->is_object()) {
        throw std::runtime_error("Invalid PLAN.json format.");
    }
    const auto* sha_v = parsed->find("schemaSha256");
    const std::string expected_sha = compute_bundled_schema_sha256();
    if (!sha_v || !sha_v->is_string() || sha_v->as_str() != expected_sha) {
        throw std::runtime_error("PLAN.json schemaSha256 does not match this binary's bundled SQL schema.");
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
    std::array<pg::PgParam, 1> lp = {pg::PgParam::i64(kBootstrapAdvisoryLock)};
    auto locked = db.scalar("SELECT pg_catalog.pg_try_advisory_xact_lock($1)", lp);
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
    tx.commit();

    auto report = pg::verify_current_schema(db, {true, true, true});
    if (!report.ok) {
        for (const auto& e : report.errors) std::cerr << "Schema error: " << e << "\n";
        return 1;
    }

    json::Object out;
    out.emplace_back("applied", true);
    out.emplace_back("schemaVersion", std::int64_t{1});
    out.emplace_back("tableCount", static_cast<std::int64_t>(report.table_count));
    std::cout << json::stringify(json::Value(std::move(out))) << "\n";
    return 0;
}

int cmd_verify() {
    auto db = connect_from_env();
    auto report = pg::verify_current_schema(db, {true, false, true});
    json::Array errs;
    for (const auto& e : report.errors) errs.emplace_back(e);

    json::Object out;
    out.emplace_back("ok", report.ok);
    out.emplace_back("tableCount", static_cast<std::int64_t>(report.table_count));
    out.emplace_back("webpMedia", report.webp_media);
    out.emplace_back("rootCommentPowInstalled", report.root_comment_pow_installed);
    out.emplace_back("authorTextRebuildInstalled", report.author_text_rebuild_installed);
    out.emplace_back("errors", std::move(errs));
    std::cout << json::stringify(json::Value(std::move(out))) << "\n";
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
    for (const auto& r : rows.rows) {
        std::string tname = r[0].as_str();
        if (with_counts) {
            auto cnt = db.scalar(std::format("SELECT COUNT(*) FROM public.\"{}\"", tname));
            json::Object item;
            item.emplace_back("table", tname);
            item.emplace_back("rows", cnt ? cnt->as_i64() : 0);
            tables.emplace_back(std::move(item));
        } else {
            tables.emplace_back(tname);
        }
    }
    json::Object root;
    root.emplace_back("tableCount", static_cast<std::int64_t>(rows.row_count()));
    root.emplace_back("tables", std::move(tables));
    std::cout << json::stringify(json::Value(std::move(root))) << "\n";
    return 0;
}

int cmd_admin_identity(std::span<const std::string_view> rest) {
    if (rest.size() < 2) {
        throw std::runtime_error("Usage: fsusblog-cli admin-identity <bootstrap|rotate-passkey|revoke-all|disable> <HANDLE>");
    }
    std::string_view sub = rest[0];
    std::string_view handle = rest[1];
    if (!is_valid_admin_handle(handle)) {
        throw std::runtime_error("Admin handle must match ^[a-z][a-z0-9_.-]{0,63}$.");
    }

    auto db = connect_from_env();
    pg::PgTransaction tx(db);

    if (sub == "bootstrap" || sub == "rotate-passkey") {
        std::array<pg::PgParam, 1> hp = {pg::PgParam::text(handle)};
        auto existing = db.query("SELECT id, generation FROM public.admin_principal WHERE handle = $1 FOR UPDATE", hp);
        Uuid pid{};
        std::int64_t next_gen = 1;
        if (existing.empty()) {
            pid = make_uuid_v4();
            auto uh = crypto::random_bytes(32);
            std::array<pg::PgParam, 3> ip = {
                pg::PgParam::uuid(pid),
                pg::PgParam::text(handle),
                pg::PgParam::bytea(uh),
            };
            db.execute(
                "INSERT INTO public.admin_principal (id, handle, user_handle, enabled, generation) "
                "VALUES ($1, $2, $3, true, 1)",
                ip);
        } else {
            pid = existing[0][0].as_uuid();
            next_gen = existing[0][1].as_i64() + 1;
            std::array<pg::PgParam, 2> up = {pg::PgParam::i64(next_gen), pg::PgParam::uuid(pid)};
            db.execute(
                "UPDATE public.admin_principal SET enabled = true, generation = $1, "
                "generation_changed_at = pg_catalog.clock_timestamp() WHERE id = $2",
                up);
            std::array<pg::PgParam, 1> dp = {pg::PgParam::uuid(pid)};
            db.execute(
                "UPDATE public.admin_sign_in SET ended_at = LEAST(pg_catalog.clock_timestamp(), expires_at) "
                "WHERE principal_id = $1 AND ended_at IS NULL", dp);
            db.execute("DELETE FROM public.admin_session WHERE principal_id = $1", dp);
            db.execute("DELETE FROM public.admin_passkey_credential WHERE principal_id = $1", dp);
        }

        auto [tok, dig] = make_secret_token();
        const std::int64_t exp_ms = unix_ms_now() + 30 * 60 * 1000LL;
        std::array<pg::PgParam, 4> inv_p = {
            pg::PgParam::bytea(dig),
            pg::PgParam::uuid(pid),
            pg::PgParam::i64(next_gen),
            pg::PgParam::timestamptz_ms(exp_ms),
        };
        db.execute(
            "INSERT INTO public.admin_invitation (digest, principal_id, generation, expires_at) "
            "VALUES ($1, $2, $3, $4) "
            "ON CONFLICT (principal_id) DO UPDATE SET digest = EXCLUDED.digest, "
            "generation = EXCLUDED.generation, expires_at = EXCLUDED.expires_at",
            inv_p);

        std::array<pg::PgParam, 2> aud_p = {pg::PgParam::uuid(pid), pg::PgParam::text(sub)};
        db.execute(
            "INSERT INTO public.admin_identity_audit (principal_id, action, happened_at, actor) "
            "VALUES ($1, $2, pg_catalog.clock_timestamp(), 'fsusblog-cli')",
            aud_p);
        tx.commit();

        json::Object out;
        out.emplace_back("principalId", pid.to_string());
        out.emplace_back("handle", std::string(handle));
        out.emplace_back("generation", next_gen);
        out.emplace_back("bootstrapToken", tok);
        out.emplace_back("expiresAtUtc", format_iso8601_utc(exp_ms));
        std::cout << json::stringify(json::Value(std::move(out))) << "\n";
        return 0;
    }

    if (sub == "revoke-all" || sub == "disable") {
        bool disable_flag = (sub == "disable");
        std::array<pg::PgParam, 1> hp = {pg::PgParam::text(handle)};
        auto rows = db.query("SELECT id, generation FROM public.admin_principal WHERE handle = $1 FOR UPDATE", hp);
        if (rows.empty()) throw std::runtime_error("Admin principal not found.");
        Uuid pid = rows[0][0].as_uuid();
        std::int64_t next_gen = rows[0][1].as_i64() + 1;
        std::array<pg::PgParam, 3> up = {
            pg::PgParam::boolean(!disable_flag),
            pg::PgParam::i64(next_gen),
            pg::PgParam::uuid(pid),
        };
        db.execute(
            "UPDATE public.admin_principal SET enabled = $1, generation = $2, "
            "generation_changed_at = pg_catalog.clock_timestamp() WHERE id = $3",
            up);
        std::array<pg::PgParam, 1> dp = {pg::PgParam::uuid(pid)};
        db.execute(
            "UPDATE public.admin_sign_in SET ended_at = LEAST(pg_catalog.clock_timestamp(), expires_at) "
            "WHERE principal_id = $1 AND ended_at IS NULL", dp);
        db.execute("DELETE FROM public.admin_session WHERE principal_id = $1", dp);
        db.execute("DELETE FROM public.admin_invitation WHERE principal_id = $1", dp);
        tx.commit();

        json::Object out;
        out.emplace_back("principalId", pid.to_string());
        out.emplace_back("handle", std::string(handle));
        out.emplace_back("enabled", !disable_flag);
        out.emplace_back("generation", next_gen);
        std::cout << json::stringify(json::Value(std::move(out))) << "\n";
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
    if (urows.empty()) {
        uid = make_uuid_v4();
        std::array<pg::PgParam, 2> ip = {pg::PgParam::uuid(uid), pg::PgParam::text(name)};
        db.execute("INSERT INTO public.blog_user (id, name, enabled, generation) VALUES ($1, $2, true, 1)", ip);
    } else {
        uid = urows[0][0].as_uuid();
        std::array<pg::PgParam, 1> ep = {pg::PgParam::uuid(uid)};
        db.execute("UPDATE public.blog_user SET enabled = true WHERE id = $1", ep);
    }

    if (ensure_admin && is_valid_admin_handle(name)) {
        auto arows = db.query("SELECT id FROM public.admin_principal WHERE handle = $1", np);
        if (arows.empty()) {
            Uuid pid = make_uuid_v4();
            auto uh = crypto::random_bytes(32);
            std::array<pg::PgParam, 3> ap = {
                pg::PgParam::uuid(pid), pg::PgParam::text(name), pg::PgParam::bytea(uh),
            };
            db.execute(
                "INSERT INTO public.admin_principal (id, handle, user_handle, enabled, generation) "
                "VALUES ($1, $2, $3, true, 1)",
                ap);
        }
    }

    auto [ticket_tok, ticket_dig] = make_secret_token();
    const std::int64_t exp_ms = unix_ms_now() + 15 * 60 * 1000LL;
    std::array<pg::PgParam, 3> tp = {
        pg::PgParam::bytea(ticket_dig),
        pg::PgParam::uuid(uid),
        pg::PgParam::timestamptz_ms(exp_ms),
    };
    db.execute("INSERT INTO public.login_ticket (digest, user_id, expires_at) VALUES ($1, $2, $3)", tp);
    tx.commit();

    json::Object out;
    out.emplace_back("userId", uid.to_string());
    out.emplace_back("name", std::string(name));
    out.emplace_back("ticket", ticket_tok);
    out.emplace_back("expiresAtUtc", format_iso8601_utc(exp_ms));
    std::cout << json::stringify(json::Value(std::move(out))) << "\n";
    return 0;
}

int cmd_revoke(std::string_view name) {
    auto db = connect_from_env();
    pg::PgTransaction tx(db);
    std::array<pg::PgParam, 1> p = {pg::PgParam::text(name)};
    auto rows = db.query(
        "UPDATE public.blog_user SET generation = generation + 1 WHERE name = $1 RETURNING id, generation", p);
    if (rows.empty()) throw std::runtime_error("User not found.");
    Uuid uid = rows[0][0].as_uuid();
    std::array<pg::PgParam, 1> dp = {pg::PgParam::uuid(uid)};
    db.execute("DELETE FROM public.user_session WHERE user_id = $1", dp);
    db.execute("DELETE FROM public.login_ticket WHERE user_id = $1", dp);
    tx.commit();

    json::Object out;
    out.emplace_back("userId", uid.to_string());
    out.emplace_back("name", std::string(name));
    out.emplace_back("generation", rows[0][1].as_i64());
    std::cout << json::stringify(json::Value(std::move(out))) << "\n";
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
