module fsus.server.domains;

import std;
import fsus.types;
import fsus.sys;
import fsus.crypto;
import fsus.json;
import fsus.aeds;
import fsus.pg;
import fsus.http;
import fsus.js;
import fsus.lua;
import fsus.zip;
import fsus.markdown;
import fsus.server.context;

namespace fsus::server {

namespace {

[[nodiscard]] std::span<const std::uint8_t> as_bytes(std::string_view s) noexcept {
    return std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(s.data()), s.size());
}

[[nodiscard]] http::Response aeds_json_resp(const json::Value& v, wire::FrameType ft = wire::FrameType::EmptySuccess) {
    std::string s = json::stringify(v);
    auto resp = http::Response::aeds_owned(wire::Aeds::encode(ft, as_bytes(s)));
    resp.set_no_store();
    return resp;
}

[[nodiscard]] json::Value decode_json_or_aeds_body(const http::Request& req, std::size_t max_bytes = 512 * 1024) {
    if (req.body.empty()) return json::Value(json::Object{});
    if (req.body.size() > max_bytes) throw BusinessError(413, "Request payload exceeds limit.");
    if (req.body[0] == '{') {
        std::string_view sv(reinterpret_cast<const char*>(req.body.data()), req.body.size());
        auto parsed = json::parse(sv);
        if (!parsed || !parsed->is_object()) throw BusinessError(Rejection::Invalid, "Invalid JSON object.");
        return std::move(*parsed);
    }
    auto raw = req.require_aeds_body(max_bytes);
    wire::FrameType ft{};
    auto payload = wire::Aeds::decode_any(raw, ft);
    if (payload.empty()) return json::Value(json::Object{});
    auto parsed = json::parse(payload);
    if (!parsed || !parsed->is_object()) throw BusinessError(Rejection::Invalid, "Expected JSON object inside AEDS frame.");
    return std::move(*parsed);
}

[[nodiscard]] std::string to_ascii_lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return out;
}

[[nodiscard]] std::string pg_text_array_literal(const std::vector<std::string>& items) {
    std::string out = "{";
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (i > 0) out.push_back(',');
        out.push_back('"');
        for (char c : items[i]) {
            if (c == '\\' || c == '"') out.push_back('\\');
            out.push_back(c);
        }
        out.push_back('"');
    }
    out.push_back('}');
    return out;
}

[[nodiscard]] std::vector<std::string> parse_pg_text_array(std::string_view lit) {
    std::vector<std::string> out;
    if (lit.size() < 2 || lit.front() != '{' || lit.back() != '}') return out;
    std::string_view inner = lit.substr(1, lit.size() - 2);
    if (inner.empty()) return out;
    std::size_t i = 0;
    while (i < inner.size()) {
        std::string item;
        if (inner[i] == '"') {
            ++i;
            while (i < inner.size()) {
                if (inner[i] == '\\' && i + 1 < inner.size()) { item.push_back(inner[i + 1]); i += 2; }
                else if (inner[i] == '"') { ++i; break; }
                else { item.push_back(inner[i++]); }
            }
            if (i < inner.size() && inner[i] == ',') ++i;
        } else {
            auto comma = inner.find(',', i);
            if (comma == std::string_view::npos) { item = std::string(inner.substr(i)); i = inner.size(); }
            else { item = std::string(inner.substr(i, comma - i)); i = comma + 1; }
        }
        out.push_back(std::move(item));
    }
    return out;
}

[[nodiscard]] bool is_safe_theme_css(std::string_view css) {
    if (css.size() > 512 * 1024) return false;
    std::string low = to_ascii_lower(css);
    for (std::string_view bad : {"javascript:", "expression(", "behavior:", "@import", "<script", "</style", "vbscript:", "url(data:text/html"}) {
        if (low.find(bad) != std::string::npos) return false;
    }
    return true;
}

struct ParsedFrontmatter {
    std::string title;
    std::string summary;
    std::string body;
    bool publish = false;
    std::vector<std::string> tags;
};

[[nodiscard]] ParsedFrontmatter parse_markdown_frontmatter(std::string_view raw, std::string_view fallback_title) {
    ParsedFrontmatter pm;
    pm.title = std::string(fallback_title);
    if (raw.starts_with("---\n") || raw.starts_with("---\r\n")) {
        auto end = raw.find("\n---", 3);
        if (end != std::string_view::npos) {
            std::string_view hdr = raw.substr(4, end - 4);
            std::size_t body_start = end + 4;
            while (body_start < raw.size() && (raw[body_start] == '\r' || raw[body_start] == '\n')) ++body_start;
            pm.body = std::string(raw.substr(body_start));
            std::size_t pos = 0;
            while (pos < hdr.size()) {
                auto nl = hdr.find('\n', pos);
                std::string_view line = (nl == std::string_view::npos) ? hdr.substr(pos) : hdr.substr(pos, nl - pos);
                pos = (nl == std::string_view::npos) ? hdr.size() : nl + 1;
                while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.remove_suffix(1);
                auto col = line.find(':');
                if (col == std::string_view::npos) continue;
                std::string k = to_ascii_lower(line.substr(0, col));
                std::string_view v = line.substr(col + 1);
                while (!v.empty() && v.front() == ' ') v.remove_prefix(1);
                if (v.size() >= 2 && ((v.front() == '"' && v.back() == '"') || (v.front() == '\'' && v.back() == '\''))) {
                    v = v.substr(1, v.size() - 2);
                }
                if (k == "title" && !v.empty()) pm.title = std::string(v);
                else if (k == "summary" && !v.empty()) pm.summary = std::string(v);
                else if (k == "published") pm.publish = (v == "true" || v == "1" || v == "yes");
            }
            return pm;
        }
    }
    pm.body = std::string(raw);
    return pm;
}

[[nodiscard]] std::int32_t insert_imported_article(
    pg::PgConnection& db,
    const Uuid& owner_id,
    std::string_view title,
    std::string_view body,
    std::string_view summary,
    std::optional<std::int32_t> category_id,
    bool auto_publish) {
    std::string t(title.empty() ? "Untitled Import" : title);
    if (t.size() > 256) t.resize(256);
    std::string b(body.empty() ? "\n" : body);
    const std::int64_t now_ms = unix_ms_now();

    std::array<pg::PgParam, 5> ap = {
        pg::PgParam::uuid(owner_id),
        pg::PgParam::text(t),
        pg::PgParam::text(b),
        auto_publish ? pg::PgParam::i64(1) : pg::PgParam::null(pg::oid::Int8),
        pg::PgParam::i32(auto_publish ? 1 : 0),
    };
    auto aid = db.scalar(
        "INSERT INTO public.article (owner_id, revision, title, body, published_revision, publication_count, deleted) "
        "VALUES ($1, 1, $2, $3, $4, $5, false) RETURNING id", ap)->as_i32();

    std::string sum(summary);
    if (sum.size() > 512) sum.resize(512);
    std::array<pg::PgParam, 5> rp = {
        pg::PgParam::i32(aid),
        pg::PgParam::text(t),
        pg::PgParam::text(b),
        pg::PgParam::timestamptz_ms(now_ms),
        sum.empty() ? pg::PgParam::null(pg::oid::Text) : pg::PgParam::text(sum),
    };
    db.execute(
        "INSERT INTO public.article_revision (article_id, revision, title, body, happened_at, author_summary) "
        "VALUES ($1, 1, $2, $3, $4, $5)", rp);

    if (category_id && *category_id > 0) {
        std::array<pg::PgParam, 2> cp = {pg::PgParam::i32(aid), pg::PgParam::i32(*category_id)};
        db.execute("INSERT INTO public.article_revision_category (article_id, revision, category_id) VALUES ($1, 1, $2) ON CONFLICT DO NOTHING", cp);
    }
    if (auto_publish) {
        std::array<pg::PgParam, 2> pp = {pg::PgParam::i32(aid), pg::PgParam::timestamptz_ms(now_ms)};
        db.execute(
            "INSERT INTO public.article_publication (article_id, revision, publication_no, published_at) "
            "VALUES ($1, 1, 1, $2) ON CONFLICT DO NOTHING", pp);
        std::array<pg::PgParam, 1> wp = {pg::PgParam::i32(aid)};
        db.execute("INSERT INTO public.comment_public_write (article_id) VALUES ($1) ON CONFLICT DO NOTHING", wp);
    }
    return aid;
}

// Vault Watcher State (tracks mtime + size of .md files in FSUSBLOG_VAULT_DIR)
struct VaultWatcherState {
    std::mutex mu;
    std::unordered_map<std::string, std::pair<std::int64_t, std::uint64_t>> seen_files;
    std::atomic<std::int64_t> synced_count{0};
};

VaultWatcherState& vault_state() {
    static VaultWatcherState s;
    return s;
}

std::int64_t sync_vault_directory(ServerRuntimeContext& runtime, std::string_view vault_dir, bool wait_for_visibility) {
    if (vault_dir.empty()) return 0;
    auto st = sys::stat_path(vault_dir);
    if (!st.exists || !st.is_directory) return 0;

    auto dir = sys::DirFd::open_dir(vault_dir, false, false);
    auto entries = dir.list_entries();
    std::vector<std::pair<std::string, std::string>> changed;

    {
        std::lock_guard lk(vault_state().mu);
        for (const auto& name : entries) {
            if (!name.ends_with(".md") || name.starts_with('.')) continue;
            auto fi = dir.stat_no_follow(name);
            if (!fi.exists || !fi.is_regular || fi.size > 4 * 1024 * 1024) continue;
            auto it = vault_state().seen_files.find(name);
            if (it != vault_state().seen_files.end() && it->second.first == fi.mtime_unix_ms && it->second.second == fi.size) {
                continue;
            }
            auto fd = dir.open_readonly_no_follow(name);
            auto bytes = fd.read_all(4 * 1024 * 1024);
            std::string content(reinterpret_cast<const char*>(bytes.data()), bytes.size());
            vault_state().seen_files[name] = {fi.mtime_unix_ms, fi.size};
            changed.emplace_back(name, std::move(content));
        }
    }
    if (changed.empty()) return 0;

    std::int64_t imported = 0;
    bool need_refresh = false;
    auto conn = runtime.pool.acquire(pg::DbClass::Background);
    runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
        auto adm = db.scalar("SELECT id FROM public.admin_principal WHERE enabled ORDER BY generation_changed_at ASC LIMIT 1");
        if (!adm) return;
        Uuid owner = adm->as_uuid();
        for (const auto& [fname, md] : changed) {
            std::string stem = fname.substr(0, fname.size() - 3);
            auto pm = parse_markdown_frontmatter(md, stem);
            (void)insert_imported_article(db, owner, pm.title, pm.body, pm.summary, std::nullopt, pm.publish);
            ++imported;
            if (pm.publish) need_refresh = true;
        }
    });
    if (need_refresh) {
        { auto release_conn = std::move(conn); }
        if (wait_for_visibility) {
            (void)runtime.publications.refresh_coalesced(runtime.pool);
        } else {
            runtime.publications.request_background_refresh();
        }
    }
    vault_state().synced_count.fetch_add(imported, std::memory_order_relaxed);
    return imported;
}

} // namespace

void run_v1_vault_sync_tick(ServerRuntimeContext& runtime) {
    if (auto vdir = sys::getenv_opt("FSUSBLOG_VAULT_DIR"); vdir && !vdir->empty()) {
        try { (void)sync_vault_directory(runtime, *vdir, false); } catch (...) {}
    }
}

void map_v1_plugins_themes_vault_ssr_endpoints(http::Router& router, ServerRuntimeContext& runtime) {
    using http::Method;
    using http::RatePolicy;

    // =========================================================================
    // A. JS + Lua 5.4 Plugin Platform (29 V1 Hooks, 17 Capability Gates)
    // =========================================================================
    router.add(Method::Get, "/api/binary/author/plugins", [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        auto rows = conn.get().query(
            "SELECT id, runtime, name, version, hooks::text, capabilities::text, config_json, status, quarantined, error_count, updated_at "
            "FROM public.v1_plugin ORDER BY id ASC");
        json::Array arr;
        for (const auto& r : rows.rows) {
            json::Object o;
            o.emplace_back("id", r[0].as_str());
            o.emplace_back("runtime", r[1].as_str());
            o.emplace_back("name", r[2].as_str());
            o.emplace_back("version", r[3].as_str());
            json::Array h_arr; for (auto& h : parse_pg_text_array(r[4].as_str())) h_arr.emplace_back(std::move(h));
            json::Array c_arr; for (auto& c : parse_pg_text_array(r[5].as_str())) c_arr.emplace_back(std::move(c));
            o.emplace_back("hooks", std::move(h_arr));
            o.emplace_back("capabilities", std::move(c_arr));
            o.emplace_back("configJson", r[6].as_str());
            o.emplace_back("status", r[7].as_str());
            o.emplace_back("quarantined", r[8].as_bool());
            o.emplace_back("errorCount", static_cast<std::int64_t>(r[9].as_i32()));
            o.emplace_back("updatedAtUtc", format_iso8601_utc(r[10].as_unix_ms()));
            arr.emplace_back(std::move(o));
        }
        json::Array sup_hooks;
        for (auto sv : lua::v1_plugin_hooks()) sup_hooks.emplace_back(std::string(sv));
        json::Array sup_caps;
        for (auto sv : lua::v1_plugin_capabilities()) sup_caps.emplace_back(std::string(sv));
        json::Object out;
        out.emplace_back("plugins", std::move(arr));
        out.emplace_back("supportedHooks", std::move(sup_hooks));
        out.emplace_back("supportedCapabilities", std::move(sup_caps));
        return aeds_json_resp(json::Value(std::move(out)));
    }, {RatePolicy::Query, true});

    router.add(Method::Get, "/api/binary/author/plugins/{pluginId}", [&runtime](const http::Request& req) {
        std::string pid = std::string(req.route_param("pluginId").value_or(""));
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        std::array<pg::PgParam, 1> p = {pg::PgParam::text(pid)};
        auto r = conn.get().query(
            "SELECT id, runtime, name, version, source_code, hooks::text, capabilities::text, config_json, status, quarantined, error_count "
            "FROM public.v1_plugin WHERE id = $1", p);
        if (r.empty()) throw BusinessError(Rejection::NotFound, "Plugin not found.");
        json::Object o;
        o.emplace_back("id", r[0][0].as_str()); o.emplace_back("runtime", r[0][1].as_str());
        o.emplace_back("name", r[0][2].as_str()); o.emplace_back("version", r[0][3].as_str());
        o.emplace_back("sourceCode", r[0][4].as_str());
        json::Array h_arr; for (auto& h : parse_pg_text_array(r[0][5].as_str())) h_arr.emplace_back(std::move(h));
        json::Array c_arr; for (auto& c : parse_pg_text_array(r[0][6].as_str())) c_arr.emplace_back(std::move(c));
        o.emplace_back("hooks", std::move(h_arr)); o.emplace_back("capabilities", std::move(c_arr));
        o.emplace_back("configJson", r[0][7].as_str()); o.emplace_back("status", r[0][8].as_str());
        o.emplace_back("quarantined", r[0][9].as_bool()); o.emplace_back("errorCount", static_cast<std::int64_t>(r[0][10].as_i32()));
        return aeds_json_resp(json::Value(std::move(o)));
    }, {RatePolicy::Query, true});

    router.add(Method::Post, "/api/binary/author/plugins/install", [&runtime](const http::Request& req) {
        auto doc = decode_json_or_aeds_body(req, 256 * 1024);
        std::string id = doc.find("id") ? std::string(doc.find("id")->as_str()) : "";
        std::string rt = doc.find("runtime") ? to_ascii_lower(doc.find("runtime")->as_str()) : "js";
        std::string name = doc.find("name") ? std::string(doc.find("name")->as_str()) : id;
        std::string ver = doc.find("version") ? std::string(doc.find("version")->as_str()) : "1.0.0";
        std::string src = doc.find("sourceCode") ? std::string(doc.find("sourceCode")->as_str()) : "";
        std::string cfg = doc.find("config") ? json::stringify(*doc.find("config")) : "{}";
        if (id.empty() || src.empty()) throw BusinessError(Rejection::Invalid, "Plugin id and sourceCode are required.");
        if (rt != "js" && rt != "lua") throw BusinessError(Rejection::Invalid, "Plugin runtime must be 'js' or 'lua'.");
        if (src.size() > lua::MaxLuaSourceBytes) throw BusinessError(Rejection::Invalid, "Plugin source exceeds size limit.");

        std::vector<std::string> hooks, caps;
        if (auto* ha = doc.find("hooks"); ha && ha->is_array()) {
            for (const auto& it : ha->as_array()) {
                std::string hs(it.as_str());
                if (!lua::is_valid_plugin_hook(hs)) {
                    throw BusinessError(Rejection::Invalid, std::format("Unsupported V1 plugin hook: {}", hs));
                }
                hooks.push_back(std::move(hs));
            }
        }
        if (auto* ca = doc.find("capabilities"); ca && ca->is_array()) {
            for (const auto& it : ca->as_array()) {
                std::string cs(it.as_str());
                if (!lua::is_valid_plugin_capability(cs)) {
                    throw BusinessError(Rejection::Invalid, std::format("Unsupported V1 plugin capability: {}", cs));
                }
                caps.push_back(std::move(cs));
            }
        }

        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, false);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 8> p = {
                pg::PgParam::text(id), pg::PgParam::text(rt), pg::PgParam::text(name), pg::PgParam::text(ver),
                pg::PgParam::text(src), pg::PgParam::text(pg_text_array_literal(hooks)),
                pg::PgParam::text(pg_text_array_literal(caps)), pg::PgParam::text(cfg),
            };
            db.execute(
                "INSERT INTO public.v1_plugin (id, runtime, name, version, source_code, hooks, capabilities, config_json, status, quarantined, error_count, updated_at) "
                "VALUES ($1, $2, $3, $4, $5, $6::text[], $7::text[], $8, 'disabled', false, 0, pg_catalog.clock_timestamp()) "
                "ON CONFLICT (id) DO UPDATE SET runtime = EXCLUDED.runtime, name = EXCLUDED.name, version = EXCLUDED.version, "
                "source_code = EXCLUDED.source_code, hooks = EXCLUDED.hooks, capabilities = EXCLUDED.capabilities, "
                "config_json = EXCLUDED.config_json, updated_at = EXCLUDED.updated_at", p);
            record_v1_audit_event(runtime, &db, "admin", admin.handle_or_name, "admin", "plugin.install", "plugin", id, "ok");
        });
        json::Object o;
        o.emplace_back("installed", true); o.emplace_back("id", id); o.emplace_back("runtime", rt);
        return aeds_json_resp(json::Value(std::move(o)));
    }, {RatePolicy::Command, true});

    router.add(Method::Post, "/api/binary/author/plugins/{pluginId}/actions", [&runtime](const http::Request& req) {
        std::string pid = std::string(req.route_param("pluginId").value_or(""));
        auto doc = decode_json_or_aeds_body(req);
        std::string action = doc.find("action") ? std::string(doc.find("action")->as_str()) : "";
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, false);

        std::array<pg::PgParam, 1> qp = {pg::PgParam::text(pid)};
        auto rows = conn.get().query(
            "SELECT runtime, source_code, hooks::text, capabilities::text, config_json, status, quarantined, error_count "
            "FROM public.v1_plugin WHERE id = $1", qp);
        if (rows.empty()) throw BusinessError(Rejection::NotFound, "Plugin not found.");

        if (action == "test-hook") {
            std::string rt = rows[0][0].as_str();
            std::string src = rows[0][1].as_str();
            auto caps = parse_pg_text_array(rows[0][3].as_str());
            std::string cfg = rows[0][4].as_str();
            if (rows[0][6].as_bool()) throw BusinessError(Rejection::Forbidden, "Plugin is quarantined.");
            std::string hook = doc.find("hook") ? std::string(doc.find("hook")->as_str()) : "markdown.render.before";
            if (!lua::is_valid_plugin_hook(hook)) throw BusinessError(Rejection::Invalid, "Unknown hook.");
            std::string payload = doc.find("payload") ? json::stringify(*doc.find("payload")) : "{}";

            bool ok = false;
            std::string res_json;
            std::string err_msg;
            std::size_t instrs = 0;

            if (rt == "lua") {
                lua::LuaHookRequest lreq{
                    .plugin_id = pid, .source = src, .hook_name = hook,
                    .payload_json = payload, .config_json = cfg, .capabilities = caps, .timeout_ms = 100,
                };
                auto lr = lua::run_lua_plugin_hook(lreq);
                ok = lr.ok; res_json = lr.result_json; err_msg = lr.error; instrs = lr.instructions_used;
            } else {
                js::JsHookRequest jreq{
                    .plugin_id = pid, .source = src, .hook_name = hook,
                    .payload_json = payload, .config_json = cfg, .capabilities = caps, .timeout_ms = 100,
                };
                auto jr = js::run_v1_plugin_hook(jreq);
                ok = jr.ok; res_json = jr.result_json; err_msg = jr.error;
            }

            if (!ok) {
                runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
                    db.execute(
                        "UPDATE public.v1_plugin SET error_count = error_count + 1, "
                        "quarantined = (error_count + 1 >= 5), status = CASE WHEN error_count + 1 >= 5 THEN 'quarantined' ELSE status END "
                        "WHERE id = $1", qp);
                });
            }
            json::Object o;
            o.emplace_back("ok", ok);
            o.emplace_back("runtime", rt);
            o.emplace_back("hook", hook);
            o.emplace_back("resultJson", res_json);
            o.emplace_back("error", err_msg);
            o.emplace_back("instructionsUsed", static_cast<std::int64_t>(instrs));
            return aeds_json_resp(json::Value(std::move(o)));
        }

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            if (action == "enable") {
                db.execute("UPDATE public.v1_plugin SET status = 'enabled', quarantined = false, updated_at = pg_catalog.clock_timestamp() WHERE id = $1", qp);
            } else if (action == "disable") {
                db.execute("UPDATE public.v1_plugin SET status = 'disabled', updated_at = pg_catalog.clock_timestamp() WHERE id = $1", qp);
            } else if (action == "quarantine") {
                db.execute("UPDATE public.v1_plugin SET status = 'quarantined', quarantined = true, updated_at = pg_catalog.clock_timestamp() WHERE id = $1", qp);
            } else if (action == "release") {
                db.execute("UPDATE public.v1_plugin SET status = 'disabled', quarantined = false, error_count = 0, updated_at = pg_catalog.clock_timestamp() WHERE id = $1", qp);
            } else if (action == "update-config") {
                std::string cfg = doc.find("config") ? json::stringify(*doc.find("config")) : "{}";
                std::array<pg::PgParam, 2> up = {pg::PgParam::text(cfg), pg::PgParam::text(pid)};
                db.execute("UPDATE public.v1_plugin SET config_json = $1, updated_at = pg_catalog.clock_timestamp() WHERE id = $2", up);
            } else {
                throw BusinessError(Rejection::Invalid, "Unknown plugin action.");
            }
            record_v1_audit_event(runtime, &db, "admin", admin.handle_or_name, "admin", "plugin." + action, "plugin", pid, "ok");
        });
        json::Object o; o.emplace_back("ok", true); o.emplace_back("id", pid); o.emplace_back("action", action);
        return aeds_json_resp(json::Value(std::move(o)));
    }, {RatePolicy::Command, true});

    router.add(Method::Delete, "/api/binary/author/plugins/{pluginId}", [&runtime](const http::Request& req) {
        std::string pid = std::string(req.route_param("pluginId").value_or(""));
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, false);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 1> p = {pg::PgParam::text(pid)};
            db.execute("DELETE FROM public.v1_plugin WHERE id = $1", p);
            record_v1_audit_event(runtime, &db, "admin", admin.handle_or_name, "admin", "plugin.delete", "plugin", pid, "ok");
        });
        json::Object o; o.emplace_back("deleted", true); o.emplace_back("id", pid);
        return aeds_json_resp(json::Value(std::move(o)));
    }, {RatePolicy::Command, true});

    // =========================================================================
    // B. Theme Registry, Font Registry & Versioned Customization Profiles
    // =========================================================================
    router.add(Method::Get, "/api/binary/author/ops/themes/registry", [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        auto rows = conn.get().query("SELECT id, version, sha256_hex, manifest_json, status, created_at FROM public.v1_theme_registry ORDER BY created_at DESC");
        json::Array arr;
        for (const auto& r : rows.rows) {
            json::Object o;
            o.emplace_back("id", r[0].as_str()); o.emplace_back("version", r[1].as_str());
            o.emplace_back("sha256", r[2].as_str()); o.emplace_back("manifestJson", r[3].as_str());
            o.emplace_back("status", r[4].as_str()); o.emplace_back("createdAtUtc", format_iso8601_utc(r[5].as_unix_ms()));
            arr.emplace_back(std::move(o));
        }
        json::Object out; out.emplace_back("themes", std::move(arr));
        return aeds_json_resp(json::Value(std::move(out)));
    }, {RatePolicy::Query, true});

    router.add(Method::Post, "/api/binary/author/ops/themes/registry", [&runtime](const http::Request& req) {
        auto doc = decode_json_or_aeds_body(req);
        std::string id = doc.find("id") ? std::string(doc.find("id")->as_str()) : "";
        std::string ver = doc.find("version") ? std::string(doc.find("version")->as_str()) : "1.0.0";
        std::string css = doc.find("css") ? std::string(doc.find("css")->as_str()) : "";
        std::string manifest = doc.find("manifest") ? json::stringify(*doc.find("manifest")) : "{}";
        if (id.empty()) throw BusinessError(Rejection::Invalid, "Theme id required.");
        if (!is_safe_theme_css(css)) throw BusinessError(Rejection::Invalid, "Theme CSS failed safety scan.");
        std::string sha = to_lower_hex(crypto::Sha256::hash(css));
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, false);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 5> p = {
                pg::PgParam::text(id), pg::PgParam::text(ver), pg::PgParam::text(sha),
                pg::PgParam::text(manifest), pg::PgParam::text(css),
            };
            db.execute(
                "INSERT INTO public.v1_theme_registry (id, version, sha256_hex, manifest_json, css_text, status) "
                "VALUES ($1, $2, $3, $4, $5, 'installed') "
                "ON CONFLICT (id) DO UPDATE SET version = EXCLUDED.version, sha256_hex = EXCLUDED.sha256_hex, "
                "manifest_json = EXCLUDED.manifest_json, css_text = EXCLUDED.css_text", p);
            record_v1_audit_event(runtime, &db, "admin", admin.handle_or_name, "admin", "theme.register", "theme", id, "ok");
        });
        json::Object o; o.emplace_back("registered", true); o.emplace_back("id", id); o.emplace_back("sha256", sha);
        return aeds_json_resp(json::Value(std::move(o)));
    }, {RatePolicy::Command, true});

    router.add(Method::Get, "/api/binary/author/ops/themes/registry/{themeId}", [&runtime](const http::Request& req) {
        std::string tid = std::string(req.route_param("themeId").value_or(""));
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        std::array<pg::PgParam, 1> p = {pg::PgParam::text(tid)};
        auto r = conn.get().query("SELECT id, version, sha256_hex, manifest_json, css_text, status FROM public.v1_theme_registry WHERE id = $1", p);
        if (r.empty()) throw BusinessError(Rejection::NotFound, "Theme not found.");
        json::Object o;
        o.emplace_back("id", r[0][0].as_str()); o.emplace_back("version", r[0][1].as_str());
        o.emplace_back("sha256", r[0][2].as_str()); o.emplace_back("manifestJson", r[0][3].as_str());
        o.emplace_back("css", r[0][4].as_str()); o.emplace_back("status", r[0][5].as_str());
        return aeds_json_resp(json::Value(std::move(o)));
    }, {RatePolicy::Query, true});

    auto get_theme_activations = [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        auto rows = conn.get().query("SELECT id, version, sha256_hex FROM public.v1_theme_registry WHERE status = 'active'");
        json::Array arr;
        for (const auto& r : rows.rows) {
            json::Object o; o.emplace_back("id", r[0].as_str()); o.emplace_back("version", r[1].as_str()); o.emplace_back("sha256", r[2].as_str());
            arr.emplace_back(std::move(o));
        }
        json::Object out; out.emplace_back("activeThemes", std::move(arr));
        return aeds_json_resp(json::Value(std::move(out)));
    };
    router.add(Method::Get, "/api/binary/author/ops/themes/activations", get_theme_activations, {RatePolicy::Query, true});
    router.add(Method::Get, "/api/binary/author/ops/themes/activations/history", get_theme_activations, {RatePolicy::Query, true});
    router.add(Method::Get, "/api/binary/author/ops/themes/activations/{scope}", get_theme_activations, {RatePolicy::Query, true});
    router.add(Method::Post, "/api/binary/author/ops/themes/activations", [&runtime](const http::Request& req) {
        auto doc = decode_json_or_aeds_body(req);
        std::string tid = doc.find("themeId") ? std::string(doc.find("themeId")->as_str()) : "";
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, false);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            db.execute("UPDATE public.v1_theme_registry SET status = 'installed' WHERE status = 'active'");
            if (!tid.empty()) {
                std::array<pg::PgParam, 1> p = {pg::PgParam::text(tid)};
                auto r = db.query("UPDATE public.v1_theme_registry SET status = 'active' WHERE id = $1 RETURNING id", p);
                if (r.empty()) throw BusinessError(Rejection::NotFound, "Theme not found.");
            }
            record_v1_audit_event(runtime, &db, "admin", admin.handle_or_name, "admin", "theme.activate", "theme", tid, "ok");
        });
        json::Object o; o.emplace_back("activatedThemeId", tid);
        return aeds_json_resp(json::Value(std::move(o)));
    }, {RatePolicy::Command, true});

    // Font Registry
    router.add(Method::Get, "/api/binary/author/ops/fonts/registry", [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        auto rows = conn.get().query("SELECT id, version, family, sha256_hex, manifest_json, status FROM public.v1_font_registry ORDER BY created_at DESC");
        json::Array arr;
        for (const auto& r : rows.rows) {
            json::Object o;
            o.emplace_back("id", r[0].as_str()); o.emplace_back("version", r[1].as_str());
            o.emplace_back("family", r[2].as_str()); o.emplace_back("sha256", r[3].as_str());
            o.emplace_back("manifestJson", r[4].as_str()); o.emplace_back("status", r[5].as_str());
            arr.emplace_back(std::move(o));
        }
        json::Object out; out.emplace_back("fonts", std::move(arr));
        return aeds_json_resp(json::Value(std::move(out)));
    }, {RatePolicy::Query, true});
    router.add(Method::Post, "/api/binary/author/ops/fonts/registry", [&runtime](const http::Request& req) {
        auto doc = decode_json_or_aeds_body(req);
        std::string id = doc.find("id") ? std::string(doc.find("id")->as_str()) : "";
        std::string ver = doc.find("version") ? std::string(doc.find("version")->as_str()) : "1.0.0";
        std::string fam = doc.find("family") ? std::string(doc.find("family")->as_str()) : id;
        std::string manifest = doc.find("manifest") ? json::stringify(*doc.find("manifest")) : "{}";
        if (id.empty()) throw BusinessError(Rejection::Invalid, "Font id required.");
        std::string sha = to_lower_hex(crypto::Sha256::hash(manifest + ":" + fam));
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        (void)runtime.require_admin(conn.get(), req, false);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 5> p = {
                pg::PgParam::text(id), pg::PgParam::text(ver), pg::PgParam::text(fam),
                pg::PgParam::text(sha), pg::PgParam::text(manifest),
            };
            db.execute(
                "INSERT INTO public.v1_font_registry (id, version, family, sha256_hex, manifest_json, status) "
                "VALUES ($1, $2, $3, $4, $5, 'installed') "
                "ON CONFLICT (id) DO UPDATE SET version = EXCLUDED.version, family = EXCLUDED.family, "
                "sha256_hex = EXCLUDED.sha256_hex, manifest_json = EXCLUDED.manifest_json", p);
        });
        json::Object o; o.emplace_back("registered", true); o.emplace_back("id", id); o.emplace_back("sha256", sha);
        return aeds_json_resp(json::Value(std::move(o)));
    }, {RatePolicy::Command, true});
    router.add(Method::Get, "/api/binary/author/ops/fonts/registry/{fontId}", [&runtime](const http::Request& req) {
        std::string fid = std::string(req.route_param("fontId").value_or(""));
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        std::array<pg::PgParam, 1> p = {pg::PgParam::text(fid)};
        auto r = conn.get().query("SELECT id, version, family, sha256_hex, manifest_json, status FROM public.v1_font_registry WHERE id = $1", p);
        if (r.empty()) throw BusinessError(Rejection::NotFound, "Font not found.");
        json::Object o;
        o.emplace_back("id", r[0][0].as_str()); o.emplace_back("version", r[0][1].as_str());
        o.emplace_back("family", r[0][2].as_str()); o.emplace_back("sha256", r[0][3].as_str());
        o.emplace_back("manifestJson", r[0][4].as_str()); o.emplace_back("status", r[0][5].as_str());
        return aeds_json_resp(json::Value(std::move(o)));
    }, {RatePolicy::Query, true});
    router.add(Method::Get, "/api/binary/author/ops/fonts/activations", [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        auto rows = conn.get().query("SELECT id, family FROM public.v1_font_registry WHERE status = 'active'");
        json::Array arr;
        for (const auto& r : rows.rows) { json::Object o; o.emplace_back("id", r[0].as_str()); o.emplace_back("family", r[1].as_str()); arr.emplace_back(std::move(o)); }
        json::Object out; out.emplace_back("activeFonts", std::move(arr));
        return aeds_json_resp(json::Value(std::move(out)));
    }, {RatePolicy::Query, true});
    router.add(Method::Post, "/api/binary/author/ops/fonts/activations", [&runtime](const http::Request& req) {
        auto doc = decode_json_or_aeds_body(req);
        std::string fid = doc.find("fontId") ? std::string(doc.find("fontId")->as_str()) : "";
        bool enable = doc.find("active") ? doc.find("active")->as_bool(true) : true;
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        (void)runtime.require_admin(conn.get(), req, false);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 2> p = {pg::PgParam::text(enable ? "active" : "installed"), pg::PgParam::text(fid)};
            db.execute("UPDATE public.v1_font_registry SET status = $1 WHERE id = $2", p);
        });
        json::Object o; o.emplace_back("fontId", fid); o.emplace_back("active", enable);
        return aeds_json_resp(json::Value(std::move(o)));
    }, {RatePolicy::Command, true});

    // Versioned Customization Profiles
    router.add(Method::Get, "/api/binary/author/ops/customization/profiles", [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        auto rows = conn.get().query("SELECT id, name, active_version, draft_json, updated_at FROM public.v1_customization_profile ORDER BY id ASC");
        json::Array arr;
        for (const auto& r : rows.rows) {
            json::Object o;
            o.emplace_back("id", r[0].as_str()); o.emplace_back("name", r[1].as_str());
            o.emplace_back("activeVersion", static_cast<std::int64_t>(r[2].as_i32()));
            o.emplace_back("draftJson", r[3].as_str()); o.emplace_back("updatedAtUtc", format_iso8601_utc(r[4].as_unix_ms()));
            arr.emplace_back(std::move(o));
        }
        json::Object out; out.emplace_back("profiles", std::move(arr));
        return aeds_json_resp(json::Value(std::move(out)));
    }, {RatePolicy::Query, true});
    router.add(Method::Post, "/api/binary/author/ops/customization/profiles", [&runtime](const http::Request& req) {
        auto doc = decode_json_or_aeds_body(req);
        std::string id = doc.find("id") ? std::string(doc.find("id")->as_str()) : "default";
        std::string name = doc.find("name") ? std::string(doc.find("name")->as_str()) : id;
        std::string draft = doc.find("draft") ? json::stringify(*doc.find("draft")) : "{}";
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        (void)runtime.require_admin(conn.get(), req, false);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 3> p = {pg::PgParam::text(id), pg::PgParam::text(name), pg::PgParam::text(draft)};
            db.execute(
                "INSERT INTO public.v1_customization_profile (id, name, active_version, draft_json, updated_at) "
                "VALUES ($1, $2, 0, $3, pg_catalog.clock_timestamp()) "
                "ON CONFLICT (id) DO UPDATE SET name = EXCLUDED.name, draft_json = EXCLUDED.draft_json, updated_at = EXCLUDED.updated_at", p);
        });
        json::Object o; o.emplace_back("saved", true); o.emplace_back("id", id);
        return aeds_json_resp(json::Value(std::move(o)));
    }, {RatePolicy::Command, true});
    router.add(Method::Post, "/api/binary/author/ops/customization/profiles/{id}/publish", [&runtime](const http::Request& req) {
        std::string id = std::string(req.route_param("id").value_or(""));
        auto doc = decode_json_or_aeds_body(req);
        std::string changeset = doc.find("changeset") ? json::stringify(*doc.find("changeset")) : "{}";
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, false);
        std::int32_t next_ver = 1;
        std::string sha;
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 1> qp = {pg::PgParam::text(id)};
            auto r = db.query("SELECT active_version, draft_json FROM public.v1_customization_profile WHERE id = $1 FOR UPDATE", qp);
            if (r.empty()) throw BusinessError(Rejection::NotFound, "Customization profile not found.");
            next_ver = r[0][0].as_i32() + 1;
            std::string payload = r[0][1].as_str();
            sha = to_lower_hex(crypto::Sha256::hash(payload));
            std::array<pg::PgParam, 5> ip = {
                pg::PgParam::text(id), pg::PgParam::i32(next_ver), pg::PgParam::text(payload),
                pg::PgParam::text(changeset), pg::PgParam::text(sha),
            };
            db.execute(
                "INSERT INTO public.v1_customization_version (profile_id, version, payload_json, changeset_json, sha256_hex) "
                "VALUES ($1, $2, $3, $4, $5)", ip);
            std::array<pg::PgParam, 2> up = {pg::PgParam::i32(next_ver), pg::PgParam::text(id)};
            db.execute("UPDATE public.v1_customization_profile SET active_version = $1, updated_at = pg_catalog.clock_timestamp() WHERE id = $2", up);
            record_v1_audit_event(runtime, &db, "admin", admin.handle_or_name, "admin", "customization.publish", "profile", id, "ok");
        });
        json::Object o; o.emplace_back("published", true); o.emplace_back("id", id);
        o.emplace_back("version", static_cast<std::int64_t>(next_ver)); o.emplace_back("sha256", sha);
        return aeds_json_resp(json::Value(std::move(o)));
    }, {RatePolicy::Command, true});

    // =========================================================================
    // C. Bulk Content Export/Import, Templates, Pins, Prepublish, Preview & Locale
    //    (NOTE: V1 AI writing assist is intentionally excluded per specification)
    // =========================================================================
    router.add(Method::Get, "/api/binary/author/content/export", [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        auto rows = conn.get().query(
            "SELECT a.id, a.title, a.body, a.published_revision IS NOT NULL, COALESCE(ar.author_summary, '') "
            "FROM public.article a "
            "LEFT JOIN public.article_revision ar ON ar.article_id = a.id AND ar.revision = a.revision "
            "WHERE NOT a.deleted ORDER BY a.id ASC");
        std::vector<zip::ZipEntry> entries;
        json::Array manifest_arr;
        for (const auto& r : rows.rows) {
            std::int32_t aid = r[0].as_i32();
            std::string title = r[1].as_str();
            std::string body = r[2].as_str();
            bool pub = r[3].as_bool();
            std::string sum = r[4].as_str();
            std::string md = std::format("---\ntitle: \"{}\"\nsummary: \"{}\"\npublished: {}\n---\n\n{}",
                title, sum, pub ? "true" : "false", body);
            std::string path = std::format("articles/{}.md", aid);
            entries.push_back(zip::ZipEntry{path, std::vector<std::uint8_t>(md.begin(), md.end()), false});
            json::Object mi;
            mi.emplace_back("id", static_cast<std::int64_t>(aid));
            mi.emplace_back("path", path);
            mi.emplace_back("title", title);
            mi.emplace_back("published", pub);
            manifest_arr.emplace_back(std::move(mi));
        }
        json::Object mroot;
        mroot.emplace_back("exportedAtUtc", format_iso8601_utc(unix_ms_now()));
        mroot.emplace_back("articles", std::move(manifest_arr));
        std::string mjson = json::stringify(json::Value(std::move(mroot)));
        entries.push_back(zip::ZipEntry{"manifest.json", std::vector<std::uint8_t>(mjson.begin(), mjson.end()), false});
        auto zbytes = zip::build_zip_archive(entries, 1);
        auto resp = http::Response::bytes_owned(std::move(zbytes), "application/zip", 200);
        resp.set_header("Content-Disposition", "attachment; filename=\"fsusblog-export.zip\"");
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Query, true});

    router.add(Method::Get, "/api/binary/author/articles/{articleId:int}/export", [&runtime](const http::Request& req) {
        std::int32_t aid = req.route_i32("articleId").value_or(0);
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        std::array<pg::PgParam, 1> p = {pg::PgParam::i32(aid)};
        auto r = conn.get().query(
            "SELECT a.title, a.body, a.published_revision IS NOT NULL, COALESCE(ar.author_summary, '') "
            "FROM public.article a LEFT JOIN public.article_revision ar ON ar.article_id = a.id AND ar.revision = a.revision "
            "WHERE a.id = $1 AND NOT a.deleted", p);
        if (r.empty()) throw BusinessError(Rejection::NotFound, "Article not found.");
        std::string md = std::format("---\ntitle: \"{}\"\nsummary: \"{}\"\npublished: {}\n---\n\n{}",
            r[0][0].as_str(), r[0][3].as_str(), r[0][2].as_bool() ? "true" : "false", r[0][1].as_str());
        auto resp = http::Response::text(std::move(md), 200, "text/markdown; charset=utf-8");
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Query, true});

    router.add(Method::Post, "/api/binary/author/articles/import", [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, false);
        std::vector<std::int32_t> created_ids;
        bool need_refresh = false;

        if (req.body.size() >= 4 && req.body[0] == 'P' && req.body[1] == 'K' && req.body[2] == 0x03 && req.body[3] == 0x04) {
            auto entries = zip::read_zip_archive(req.body, 256, 32 * 1024 * 1024);
            if (!entries) throw BusinessError(Rejection::Invalid, "Invalid ZIP archive.");
            runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
                for (const auto& e : *entries) {
                    if (!e.path.ends_with(".md")) continue;
                    std::string_view raw(reinterpret_cast<const char*>(e.data.data()), e.data.size());
                    auto pm = parse_markdown_frontmatter(raw, e.path);
                    created_ids.push_back(insert_imported_article(db, admin.uuid, pm.title, pm.body, pm.summary, std::nullopt, pm.publish));
                    if (pm.publish) need_refresh = true;
                }
            });
        } else {
            auto doc = decode_json_or_aeds_body(req, 4 * 1024 * 1024);
            std::string title = doc.find("title") ? std::string(doc.find("title")->as_str()) : "";
            std::string body = doc.find("body") ? std::string(doc.find("body")->as_str()) : "";
            std::string summary = doc.find("summary") ? std::string(doc.find("summary")->as_str()) : "";
            bool pub = doc.find("published") ? doc.find("published")->as_bool(false) : false;
            std::optional<std::int32_t> cat_id;
            if (auto* c = doc.find("categoryId"); c && c->as_i64(0) > 0) cat_id = static_cast<std::int32_t>(c->as_i64(0));
            if (doc.find("markdown")) {
                auto pm = parse_markdown_frontmatter(doc.find("markdown")->as_str(), title.empty() ? "Imported Article" : title);
                if (title.empty()) title = pm.title;
                if (body.empty()) body = pm.body;
                if (summary.empty()) summary = pm.summary;
                if (!pub) pub = pm.publish;
            }
            if (title.empty()) throw BusinessError(Rejection::Invalid, "Missing article title.");
            runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
                created_ids.push_back(insert_imported_article(db, admin.uuid, title, body, summary, cat_id, pub));
                if (pub) need_refresh = true;
            });
        }
        { auto release_conn = std::move(conn); }
        if (need_refresh) (void)runtime.publications.refresh_coalesced(runtime.pool);
        json::Array ids;
        for (auto id : created_ids) ids.emplace_back(static_cast<std::int64_t>(id));
        json::Object o;
        o.emplace_back("importedCount", static_cast<std::int64_t>(created_ids.size()));
        o.emplace_back("articleIds", std::move(ids));
        return aeds_json_resp(json::Value(std::move(o)));
    }, {RatePolicy::Command, true});

    // Article Templates CRUD
    router.add(Method::Get, "/api/binary/author/templates", [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        auto rows = conn.get().query("SELECT id, name, description, title_template, body_template, tags::text, updated_at FROM public.v1_article_template ORDER BY updated_at DESC");
        json::Array arr;
        for (const auto& r : rows.rows) {
            json::Object o;
            o.emplace_back("id", r[0].as_str()); o.emplace_back("name", r[1].as_str());
            o.emplace_back("description", r[2].as_str()); o.emplace_back("titleTemplate", r[3].as_str());
            o.emplace_back("bodyTemplate", r[4].as_str());
            json::Array ta; for (auto& t : parse_pg_text_array(r[5].as_str())) ta.emplace_back(std::move(t));
            o.emplace_back("tags", std::move(ta));
            o.emplace_back("updatedAtUtc", format_iso8601_utc(r[6].as_unix_ms()));
            arr.emplace_back(std::move(o));
        }
        json::Object out; out.emplace_back("templates", std::move(arr));
        return aeds_json_resp(json::Value(std::move(out)));
    }, {RatePolicy::Query, true});
    router.add(Method::Post, "/api/binary/author/templates", [&runtime](const http::Request& req) {
        auto doc = decode_json_or_aeds_body(req);
        std::string id = doc.find("id") ? std::string(doc.find("id")->as_str()) : to_lower_hex(crypto::random_bytes(8));
        std::string name = doc.find("name") ? std::string(doc.find("name")->as_str()) : id;
        std::string desc = doc.find("description") ? std::string(doc.find("description")->as_str()) : "";
        std::string tt = doc.find("titleTemplate") ? std::string(doc.find("titleTemplate")->as_str()) : "";
        std::string bt = doc.find("bodyTemplate") ? std::string(doc.find("bodyTemplate")->as_str()) : "";
        std::vector<std::string> tags;
        if (auto* ta = doc.find("tags"); ta && ta->is_array()) {
            for (const auto& t : ta->as_array()) tags.emplace_back(t.as_str());
        }
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        (void)runtime.require_admin(conn.get(), req, false);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 6> p = {
                pg::PgParam::text(id), pg::PgParam::text(name), pg::PgParam::text(desc),
                pg::PgParam::text(tt), pg::PgParam::text(bt), pg::PgParam::text(pg_text_array_literal(tags)),
            };
            db.execute(
                "INSERT INTO public.v1_article_template (id, name, description, title_template, body_template, tags, updated_at) "
                "VALUES ($1, $2, $3, $4, $5, $6::text[], pg_catalog.clock_timestamp()) "
                "ON CONFLICT (id) DO UPDATE SET name = EXCLUDED.name, description = EXCLUDED.description, "
                "title_template = EXCLUDED.title_template, body_template = EXCLUDED.body_template, tags = EXCLUDED.tags, updated_at = EXCLUDED.updated_at", p);
        });
        json::Object o; o.emplace_back("saved", true); o.emplace_back("id", id);
        return aeds_json_resp(json::Value(std::move(o)));
    }, {RatePolicy::Command, true});
    router.add(Method::Delete, "/api/binary/author/templates/{id}", [&runtime](const http::Request& req) {
        std::string id = std::string(req.route_param("id").value_or(""));
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        (void)runtime.require_admin(conn.get(), req, false);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 1> p = {pg::PgParam::text(id)};
            db.execute("DELETE FROM public.v1_article_template WHERE id = $1", p);
        });
        json::Object o; o.emplace_back("deleted", true); o.emplace_back("id", id);
        return aeds_json_resp(json::Value(std::move(o)));
    }, {RatePolicy::Command, true});

    // Article Pins CRUD
    router.add(Method::Get, "/api/binary/author/pins", [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        auto rows = conn.get().query("SELECT article_id, pin_order, pinned_at FROM public.v1_article_pin ORDER BY pin_order ASC");
        json::Array arr;
        for (const auto& r : rows.rows) {
            json::Object o;
            o.emplace_back("articleId", static_cast<std::int64_t>(r[0].as_i32()));
            o.emplace_back("pinOrder", static_cast<std::int64_t>(r[1].as_i32()));
            o.emplace_back("pinnedAtUtc", format_iso8601_utc(r[2].as_unix_ms()));
            arr.emplace_back(std::move(o));
        }
        json::Object out; out.emplace_back("pins", std::move(arr));
        return aeds_json_resp(json::Value(std::move(out)));
    }, {RatePolicy::Query, true});
    router.add(Method::Get, "/api/binary/author/articles/{articleId:int}/pin", [&runtime](const http::Request& req) {
        std::int32_t aid = req.route_i32("articleId").value_or(0);
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        std::array<pg::PgParam, 1> p = {pg::PgParam::i32(aid)};
        auto r = conn.get().query("SELECT pin_order, pinned_at FROM public.v1_article_pin WHERE article_id = $1", p);
        json::Object o;
        o.emplace_back("articleId", static_cast<std::int64_t>(aid));
        o.emplace_back("pinned", !r.empty());
        o.emplace_back("pinOrder", r.empty() ? std::int64_t{0} : static_cast<std::int64_t>(r[0][0].as_i32()));
        return aeds_json_resp(json::Value(std::move(o)));
    }, {RatePolicy::Query, true});
    router.add(Method::Post, "/api/binary/author/articles/{articleId:int}/pin", [&runtime](const http::Request& req) {
        std::int32_t aid = req.route_i32("articleId").value_or(0);
        auto doc = decode_json_or_aeds_body(req);
        std::int32_t order = static_cast<std::int32_t>(std::max<std::int64_t>(1, doc.find("pinOrder") ? doc.find("pinOrder")->as_i64(1) : 1));
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        (void)runtime.require_admin(conn.get(), req, false);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 2> p = {pg::PgParam::i32(aid), pg::PgParam::i32(order)};
            db.execute(
                "INSERT INTO public.v1_article_pin (article_id, pin_order, pinned_at) VALUES ($1, $2, pg_catalog.clock_timestamp()) "
                "ON CONFLICT (article_id) DO UPDATE SET pin_order = EXCLUDED.pin_order, pinned_at = EXCLUDED.pinned_at", p);
        });
        json::Object o; o.emplace_back("pinned", true); o.emplace_back("articleId", static_cast<std::int64_t>(aid)); o.emplace_back("pinOrder", static_cast<std::int64_t>(order));
        return aeds_json_resp(json::Value(std::move(o)));
    }, {RatePolicy::Command, true});
    router.add(Method::Delete, "/api/binary/author/articles/{articleId:int}/pin", [&runtime](const http::Request& req) {
        std::int32_t aid = req.route_i32("articleId").value_or(0);
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        (void)runtime.require_admin(conn.get(), req, false);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 1> p = {pg::PgParam::i32(aid)};
            db.execute("DELETE FROM public.v1_article_pin WHERE article_id = $1", p);
        });
        json::Object o; o.emplace_back("pinned", false); o.emplace_back("articleId", static_cast<std::int64_t>(aid));
        return aeds_json_resp(json::Value(std::move(o)));
    }, {RatePolicy::Command, true});

    // Prepublish Check & Live Markdown Preview
    router.add(Method::Post, "/api/binary/author/prepublish-check", [&runtime](const http::Request& req) {
        auto doc = decode_json_or_aeds_body(req);
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        std::string title = doc.find("title") ? std::string(doc.find("title")->as_str()) : "";
        std::string body = doc.find("body") ? std::string(doc.find("body")->as_str()) : "";
        std::string summary = doc.find("summary") ? std::string(doc.find("summary")->as_str()) : "";
        json::Array issues;
        if (title.empty()) issues.emplace_back("Title is empty.");
        if (body.size() < 20) issues.emplace_back("Body is shorter than 20 bytes.");
        if (summary.size() > 512) issues.emplace_back("Summary exceeds 512 characters.");
        auto feats = markdown::analyze_markdown(body, true);
        if (feats.headings.empty()) issues.emplace_back("No headings detected (recommended for ToC).");
        auto scr = screen_comment_content(runtime, conn.get(), 0, "GLOBAL", title + "\n" + body, false);
        if (scr.blocked) issues.emplace_back("Content matched sensitive/blocked dictionary terms.");
        json::Object o;
        o.emplace_back("passed", issues.empty());
        o.emplace_back("headingCount", static_cast<std::int64_t>(feats.headings.size()));
        o.emplace_back("hasMath", feats.has_math);
        o.emplace_back("hasCodeFence", feats.has_code_fence);
        o.emplace_back("sensitiveMatches", static_cast<std::int64_t>(scr.matched_sensitive.size()));
        o.emplace_back("issues", std::move(issues));
        return aeds_json_resp(json::Value(std::move(o)));
    }, {RatePolicy::Query, true});

    router.add(Method::Post, "/api/binary/author/preview", [&runtime](const http::Request& req) {
        auto doc = decode_json_or_aeds_body(req);
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        std::string md = doc.find("markdown") ? std::string(doc.find("markdown")->as_str())
            : (doc.find("body") ? std::string(doc.find("body")->as_str()) : "");
        auto feats = markdown::analyze_markdown(md, true);
        std::string html = markdown::render_safe_html(md, {.allow_private_attachment_urls = true, .add_heading_ids = true});
        json::Array toc;
        for (const auto& h : feats.headings) {
            json::Object ho;
            ho.emplace_back("level", static_cast<std::int64_t>(h.level));
            ho.emplace_back("text", h.text);
            ho.emplace_back("slug", h.slug);
            toc.emplace_back(std::move(ho));
        }
        json::Object o;
        o.emplace_back("html", std::move(html));
        o.emplace_back("toc", std::move(toc));
        o.emplace_back("hasMath", feats.has_math);
        o.emplace_back("hasMermaid", feats.has_mermaid);
        o.emplace_back("hasCodeFence", feats.has_code_fence);
        return aeds_json_resp(json::Value(std::move(o)));
    }, {RatePolicy::Query, true});

    // Locale Preference
    router.add(Method::Get, "/api/binary/locale-preference", [](const http::Request& req) {
        std::string loc = std::string(req.cookie("fsus_locale").value_or(req.cookie("fsus-locale").value_or("zh-CN")));
        json::Object o; o.emplace_back("locale", loc);
        return aeds_json_resp(json::Value(std::move(o)));
    }, {RatePolicy::Query});
    router.add(Method::Put, "/api/binary/locale-preference", [&runtime](const http::Request& req) {
        auto doc = decode_json_or_aeds_body(req);
        std::string loc = doc.find("locale") ? std::string(doc.find("locale")->as_str()) : "zh-CN";
        if (loc != "zh-CN" && loc != "zh-TW" && loc != "en-US" && loc != "en" && loc != "ja-JP") {
            throw BusinessError(Rejection::Invalid, "Unsupported locale.");
        }
        json::Object o; o.emplace_back("locale", loc); o.emplace_back("saved", true);
        auto resp = aeds_json_resp(json::Value(std::move(o)));
        http::CookieOptions co;
        co.http_only = false;
        co.same_site = "Lax";
        co.secure = (runtime.capabilities.public_scheme == "https");
        co.max_age_seconds = 365 * 24 * 3600;
        resp.add_set_cookie("fsus_locale", loc, co);
        return resp;
    }, {RatePolicy::Command});

    // =========================================================================
    // D. Article Vault Sync, Public Navigation Snapshot & Sandboxed Node.js AOT SSR
    // =========================================================================
    router.add(Method::Post, "/api/binary/author/ops/vault/sync", [&runtime](const http::Request& req) {
        auto doc = decode_json_or_aeds_body(req);
        {
            auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
            (void)runtime.require_admin(conn.get(), req, false);
        }
        std::string vdir = doc.find("vaultDir") ? std::string(doc.find("vaultDir")->as_str())
            : sys::getenv_opt("FSUSBLOG_VAULT_DIR").value_or("");
        std::int64_t synced = vdir.empty() ? 0 : sync_vault_directory(runtime, vdir, true);
        json::Object o;
        o.emplace_back("syncedNow", synced);
        o.emplace_back("totalSynced", vault_state().synced_count.load(std::memory_order_relaxed));
        return aeds_json_resp(json::Value(std::move(o)));
    }, {RatePolicy::Command, true});

    router.add(Method::Get, "/api/public/navigation-snapshot.aeds", [&runtime](const http::Request& /*req*/) {
        auto snap = runtime.publications.current();
        json::Array cats, tags, recent;
        if (snap) {
            for (const auto& c : snap->categories) {
                json::Object co; co.emplace_back("id", static_cast<std::int64_t>(c.id)); co.emplace_back("name", c.name);
                cats.emplace_back(std::move(co));
            }
            for (std::size_t i = 0; i < std::min<std::size_t>(snap->tags.size(), 30); ++i) {
                json::Object to; to.emplace_back("id", static_cast<std::int64_t>(snap->tags[i].id)); to.emplace_back("name", snap->tags[i].name);
                tags.emplace_back(std::move(to));
            }
            for (std::size_t i = 0; i < std::min<std::size_t>(snap->articles.size(), 12); ++i) {
                json::Object ao;
                ao.emplace_back("id", static_cast<std::int64_t>(snap->articles[i].id));
                ao.emplace_back("title", snap->articles[i].title);
                recent.emplace_back(std::move(ao));
            }
        }
        json::Array pinned;
        try {
            auto pins = [&] {
                auto conn = runtime.pool.acquire(pg::DbClass::PublicRead);
                return conn->query("SELECT article_id FROM public.v1_article_pin ORDER BY pin_order ASC LIMIT 10");
            }();
            for (const auto& r : pins.rows) pinned.emplace_back(static_cast<std::int64_t>(r[0].as_i32()));
        } catch (...) {}
        json::Object o;
        o.emplace_back("generation", snap ? snap->generation : std::int64_t{0});
        o.emplace_back("categories", std::move(cats));
        o.emplace_back("tags", std::move(tags));
        o.emplace_back("pinnedArticleIds", std::move(pinned));
        o.emplace_back("recentArticles", std::move(recent));
        return aeds_json_resp(json::Value(std::move(o)));
    }, {RatePolicy::Query});

    router.add(Method::Get, "/internal/public-aot/manifest", [&runtime](const http::Request& /*req*/) {
        auto snap = runtime.publications.current();
        json::Array routes;
        routes.emplace_back("/");
        routes.emplace_back("/archive");
        if (snap) {
            for (std::size_t i = 0; i < std::min<std::size_t>(snap->articles.size(), 200); ++i) {
                routes.emplace_back(std::format("/article/{}", snap->articles[i].id));
            }
        }
        auto ssr_script = sys::getenv_opt("FSUSBLOG_AOT_SSR_SCRIPT").value_or("");
        auto vault_dir = sys::getenv_opt("FSUSBLOG_VAULT_DIR").value_or("");
        json::Object o;
        o.emplace_back("generation", snap ? snap->generation : std::int64_t{0});
        o.emplace_back("ssrScriptConfigured", !ssr_script.empty());
        o.emplace_back("vaultDirConfigured", !vault_dir.empty());
        o.emplace_back("vaultSyncedCount", vault_state().synced_count.load(std::memory_order_relaxed));
        o.emplace_back("routes", std::move(routes));
        return http::Response::text(json::stringify(json::Value(std::move(o))), 200, "application/json; charset=utf-8");
    }, {RatePolicy::Query});

    router.add(Method::Get, "/internal/public-aot/health", [&runtime](const http::Request& /*req*/) {
        auto snap = runtime.publications.current();
        json::Object o;
        o.emplace_back("ok", runtime.lease.is_current() && snap != nullptr);
        o.emplace_back("generation", snap ? snap->generation : std::int64_t{0});
        return http::Response::text(json::stringify(json::Value(std::move(o))), 200, "application/json; charset=utf-8");
    }, {RatePolicy::Query});

    router.add(Method::Post, "/internal/public-aot/render", [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        auto script = sys::getenv_opt("FSUSBLOG_AOT_SSR_SCRIPT").value_or("");
        if (script.empty() || !sys::stat_path(script).exists) {
            throw BusinessError(503, "FSUSBLOG_AOT_SSR_SCRIPT is not configured.");
        }
        sys::SandboxPolicy pol;
        pol.deny_network = true;
        pol.deny_host_files = true;
        pol.cpu_seconds = 5;
        pol.memory_bytes = 256ULL * 1024 * 1024;
        pol.allow_read_paths.push_back(script);
        std::vector<std::string> args = {script};
        auto res = sys::run_sandboxed_subprocess("node", args, {}, req.body, 5000, pol, 4 * 1024 * 1024);
        if (res.timed_out || res.exit_code != 0) {
            throw BusinessError(502, "Sandboxed Node.js AOT SSR subprocess failed.");
        }
        return http::Response::bytes_owned(std::move(res.stdout_bytes), "text/html; charset=utf-8", 200);
    }, {RatePolicy::Command, true});
}

} // namespace fsus::server
