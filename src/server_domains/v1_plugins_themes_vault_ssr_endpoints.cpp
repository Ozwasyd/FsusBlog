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

    auto aid = db.scalar_args("INSERT INTO public.article (owner_id, revision, title, body, published_revision, publication_count, deleted) "
        "VALUES ($1, 1, $2, $3, $4, $5, false) RETURNING id",
        owner_id, t, b, auto_publish ? pg::PgParam::i64(1) : pg::PgParam::null(pg::oid::Int8), auto_publish ? 1 : 0)->as_i32();

    std::string sum(summary);
    if (sum.size() > 512) sum.resize(512);
    db.execute_args("INSERT INTO public.article_revision (article_id, revision, title, body, happened_at, author_summary) "
        "VALUES ($1, 1, $2, $3, $4, $5)",
        aid, t, b, pg::PgTimestamptz{now_ms}, sum.empty() ? pg::PgParam::null(pg::oid::Text) : pg::PgParam::text(sum));

    if (category_id && *category_id > 0) {
        db.execute_args("INSERT INTO public.article_revision_category (article_id, revision, category_id) VALUES ($1, 1, $2) ON CONFLICT DO NOTHING",
            aid, *category_id);
    }
    if (auto_publish) {
        db.execute_args(
            "WITH ins_pub AS ("
            "  INSERT INTO public.article_publication (article_id, revision, publication_no, published_at) "
            "  VALUES ($1, 1, 1, $2) RETURNING article_id, revision, publication_no, publication_id, published_at"
            "), ins_history AS ("
            "  INSERT INTO public.article_publication_history "
            "    (article_id, event_no, revision, publication_no, publication_id, kind, reason, happened_at) "
            "  SELECT article_id, 1, revision, publication_no, publication_id, 'publish', 'markdown-import', published_at "
            "  FROM ins_pub"
            ") INSERT INTO public.comment_public_write (article_id) "
            "SELECT article_id FROM ins_pub ON CONFLICT DO NOTHING",
            aid, pg::PgTimestamptz{now_ms});
    }
    return aid;
}

[[nodiscard]] std::vector<std::int32_t> insert_imported_articles_batch(
    pg::PgConnection& db,
    const Uuid& owner_id,
    std::span<const ParsedFrontmatter> batch) {
    std::vector<std::int32_t> created;
    if (batch.empty()) return created;
    created.reserve(batch.size());
    const std::int64_t now_ms = unix_ms_now();
    constexpr std::size_t kChunk = 256;
    for (std::size_t base = 0; base < batch.size(); base += kChunk) {
        const std::size_t n = std::min(kChunk, batch.size() - base);
        std::vector<std::string> titles, bodies, summaries;
        std::vector<std::int32_t> pub_flags;
        titles.reserve(n);
        bodies.reserve(n);
        summaries.reserve(n);
        pub_flags.reserve(n);
        for (std::size_t i = 0; i < n; ++i) {
            const auto& pm = batch[base + i];
            std::string t(pm.title.empty() ? "Untitled Import" : pm.title);
            if (t.size() > 256) t.resize(256);
            std::string b(pm.body.empty() ? "\n" : pm.body);
            std::string s(pm.summary);
            if (s.size() > 512) s.resize(512);
            titles.push_back(std::move(t));
            bodies.push_back(std::move(b));
            summaries.push_back(std::move(s));
            pub_flags.push_back(pm.publish ? 1 : 0);
        }
        // Insert articles, revisions, publications, history, and comment permissions in one round trip.
        auto rows = db.query_args(
            "WITH inp AS ("
            "  SELECT ord, title, body, NULLIF(summary, '') AS summary, (pub_flag <> 0) AS is_pub "
            "  FROM unnest($2::text[], $3::text[], $4::text[], $5::int4[]) WITH ORDINALITY AS u(title, body, summary, pub_flag, ord)"
            "), ins_art AS ("
            "  INSERT INTO public.article (owner_id, revision, title, body, published_revision, publication_count, deleted) "
            "  SELECT $1, 1, title, body, CASE WHEN is_pub THEN 1 ELSE NULL END, CASE WHEN is_pub THEN 1 ELSE 0 END, false "
            "  FROM inp ORDER BY ord "
            "  RETURNING id, title, body, (published_revision IS NOT NULL) AS is_pub"
            "), numbered AS ("
            "  SELECT id, title, body, is_pub, ROW_NUMBER() OVER (ORDER BY id) AS rn FROM ins_art"
            "), ins_rev AS ("
            "  INSERT INTO public.article_revision (article_id, revision, title, body, happened_at, author_summary) "
            "  SELECT n.id, 1, n.title, n.body, $6, i.summary "
            "  FROM numbered n JOIN inp i ON i.ord = n.rn"
            "), ins_pub AS ("
            "  INSERT INTO public.article_publication (article_id, revision, publication_no, published_at) "
            "  SELECT id, 1, 1, $6 FROM ins_art WHERE is_pub "
            "  RETURNING article_id, revision, publication_no, publication_id, published_at"
            "), ins_history AS ("
            "  INSERT INTO public.article_publication_history "
            "    (article_id, event_no, revision, publication_no, publication_id, kind, reason, happened_at) "
            "  SELECT article_id, 1, revision, publication_no, publication_id, 'publish', 'markdown-import', published_at "
            "  FROM ins_pub"
            "), ins_cw AS ("
            "  INSERT INTO public.comment_public_write (article_id) "
            "  SELECT article_id FROM ins_pub ON CONFLICT DO NOTHING"
            ") "
            "SELECT id FROM ins_art ORDER BY id ASC",
            owner_id, titles, bodies, summaries, pub_flags, pg::PgTimestamptz{now_ms});
        for (const auto& r : rows.rows) created.push_back(r[0].as_i32());
    }
    return created;
}

// Vault Watcher State (tracks mtime + size of .md files in FSUSBLOG_VAULT_DIR)
struct VaultWatcherState {
    std::mutex mu;
    std::unordered_map<std::string, std::pair<std::int64_t, std::uint64_t>> seen_files;
    std::atomic<std::int64_t> synced_count{0};
};

struct NavSnapshotEntry {
    std::int64_t cached_gen = -1;
    std::uint64_t cached_pin_epoch = 0;
    std::shared_ptr<const std::vector<std::uint8_t>> frame;
};

struct NavSnapshotCache {
    std::mutex writer_mu; // Writer-only; reactor fast-path reads via WaitFreeStripedRcu!
    std::atomic<std::uint64_t> pin_epoch{1};
    WaitFreeStripedRcu<NavSnapshotEntry, 32, 16> rcu;
};

NavSnapshotCache& nav_snapshot_cache() {
    static NavSnapshotCache c;
    return c;
}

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
    std::unordered_map<std::string, std::pair<std::int64_t, std::uint64_t>> seen_snapshot;
    {
        std::lock_guard lk(vault_state().mu);
        seen_snapshot = vault_state().seen_files;
    }

    std::vector<ParsedFrontmatter> changed;
    std::vector<std::pair<std::string, std::pair<std::int64_t, std::uint64_t>>> updated_seen;
    for (const auto& name : entries) {
        if (!name.ends_with(".md") || name.starts_with('.')) continue;
        auto fi = dir.stat_no_follow(name);
        if (!fi.exists || !fi.is_regular || fi.size > 4 * 1024 * 1024) continue;
        auto it = seen_snapshot.find(name);
        if (it != seen_snapshot.end() && it->second.first == fi.mtime_unix_ms && it->second.second == fi.size) {
            continue;
        }
        auto fd_opt = dir.try_open_readonly_no_follow(name);
        if (!fd_opt) continue;
        auto bytes = fd_opt->read_all(4 * 1024 * 1024);
        const std::string_view content(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        changed.push_back(parse_markdown_frontmatter(content, std::string_view(name).substr(0, name.size() - 3)));
        updated_seen.emplace_back(name, std::pair<std::int64_t, std::uint64_t>{fi.mtime_unix_ms, fi.size});
    }
    if (!updated_seen.empty()) {
        std::lock_guard lk(vault_state().mu);
        for (auto& [k, v] : updated_seen) {
            vault_state().seen_files[std::move(k)] = v;
        }
    }
    if (changed.empty()) return 0;

    std::int64_t imported = 0;
    bool need_refresh = false;
    auto conn = runtime.pool.acquire(pg::DbClass::Background);
    runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
        auto adm = db.scalar("SELECT id FROM public.blog_user WHERE role = 'admin' AND enabled ORDER BY generation_changed_at ASC LIMIT 1");
        if (!adm) return;
        Uuid owner = adm->as_uuid();
        auto ids = insert_imported_articles_batch(db, owner, changed);
        imported = static_cast<std::int64_t>(ids.size());
        for (const auto& pm : changed) {
            if (pm.publish) { need_refresh = true; break; }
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
    add_admin_route(router, runtime, Method::Get, "/api/binary/author/plugins", [](pg::PgConnection& db, const AuthenticatedActor&, const http::Request&) {
        json::Array arr;
        (void)db.query_each(
            "SELECT id, runtime, name, version, hooks::text, capabilities::text, config_json, status, quarantined, error_count, updated_at "
            "FROM public.v1_plugin ORDER BY id ASC",
            {},
            [&](const pg::PgRowView& r) {
                json::Object o;
                o.emplace_back("id", r.as_str(0));
                o.emplace_back("runtime", r.as_str(1));
                o.emplace_back("name", r.as_str(2));
                o.emplace_back("version", r.as_str(3));
                json::Array h_arr; for (auto& h : parse_pg_text_array(r.as_str_view(4))) h_arr.emplace_back(std::move(h));
                json::Array c_arr; for (auto& c : parse_pg_text_array(r.as_str_view(5))) c_arr.emplace_back(std::move(c));
                o.emplace_back("hooks", std::move(h_arr));
                o.emplace_back("capabilities", std::move(c_arr));
                o.emplace_back("configJson", r.as_str(6));
                o.emplace_back("status", r.as_str(7));
                o.emplace_back("quarantined", r.as_bool(8));
                o.emplace_back("errorCount", static_cast<std::int64_t>(r.as_i32(9)));
                o.emplace_back("updatedAtUtc", format_iso8601_utc(r.as_unix_ms(10)));
                arr.emplace_back(std::move(o));
            });
        json::Array sup_hooks;
        for (auto sv : lua::v1_plugin_hooks()) sup_hooks.emplace_back(std::string(sv));
        json::Array sup_caps;
        for (auto sv : lua::v1_plugin_capabilities()) sup_caps.emplace_back(std::string(sv));
        return json::obj(
            "plugins", std::move(arr),
            "supportedHooks", std::move(sup_hooks),
            "supportedCapabilities", std::move(sup_caps));
    });

    router.add(Method::Get, "/api/binary/author/plugins/{pluginId}", [&runtime](const http::Request& req) {
        std::string pid = std::string(req.route_param("pluginId").value_or(""));
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        auto r = conn.get().query_args("SELECT id, runtime, name, version, source_code, hooks::text, capabilities::text, config_json, status, quarantined, error_count "
            "FROM public.v1_plugin WHERE id = $1",
            pid);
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
        std::string id = std::string(doc.str_or("id"));
        std::string rt = doc.find("runtime") ? to_ascii_lower(doc.find("runtime")->as_str()) : "js";
        std::string name = std::string(doc.str_or("name", id));
        std::string ver = std::string(doc.str_or("version", "1.0.0"));
        std::string src = std::string(doc.str_or("sourceCode"));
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
            db.execute_args("INSERT INTO public.v1_plugin (id, runtime, name, version, source_code, hooks, capabilities, config_json, status, quarantined, error_count, updated_at) "
                "VALUES ($1, $2, $3, $4, $5, $6::text[], $7::text[], $8, 'disabled', false, 0, pg_catalog.clock_timestamp()) "
                "ON CONFLICT (id) DO UPDATE SET runtime = EXCLUDED.runtime, name = EXCLUDED.name, version = EXCLUDED.version, "
                "source_code = EXCLUDED.source_code, hooks = EXCLUDED.hooks, capabilities = EXCLUDED.capabilities, "
                "config_json = EXCLUDED.config_json, updated_at = EXCLUDED.updated_at",
                id, rt, name, ver, src, pg_text_array_literal(hooks), pg_text_array_literal(caps), cfg);
            record_v1_audit_event(runtime, &db, "admin", admin.handle_or_name, "admin", "plugin.install", "plugin", id, "ok");
        });
        return aeds_json_resp(json::obj("installed", true, "id", id, "runtime", rt));
    }, {RatePolicy::Command, true});

    router.add(Method::Post, "/api/binary/author/plugins/{pluginId}/actions", [&runtime](const http::Request& req) {
        std::string pid = std::string(req.route_param("pluginId").value_or(""));
        auto doc = decode_json_or_aeds_body(req);
        std::string action = std::string(doc.str_or("action"));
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
            // Release DB connection BEFORE running Lua/JS sandbox VM (up to 100ms timeout)!
            { auto release_conn = std::move(conn); }
            std::string hook = std::string(doc.str_or("hook", "markdown.render.before"));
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
                auto err_conn = runtime.pool.acquire(pg::DbClass::Mutation);
                runtime.lease.run_protected_on(err_conn.get(), [&](pg::PgConnection& db) {
                    db.execute(
                        "UPDATE public.v1_plugin SET error_count = error_count + 1, "
                        "quarantined = (error_count + 1 >= 5), status = CASE WHEN error_count + 1 >= 5 THEN 'quarantined' ELSE status END "
                        "WHERE id = $1", qp);
                });
            }
            return aeds_json_resp(json::obj(
                "ok", ok,
                "runtime", rt,
                "hook", hook,
                "resultJson", res_json,
                "error", err_msg,
                "instructionsUsed", static_cast<std::int64_t>(instrs)));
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
                db.execute_args("UPDATE public.v1_plugin SET config_json = $1, updated_at = pg_catalog.clock_timestamp() WHERE id = $2",
                    cfg, pid);
            } else {
                throw BusinessError(Rejection::Invalid, "Unknown plugin action.");
            }
            record_v1_audit_event(runtime, &db, "admin", admin.handle_or_name, "admin", "plugin." + action, "plugin", pid, "ok");
        });
        return aeds_json_resp(json::obj("ok", true, "id", pid, "action", action));
    }, {RatePolicy::Command, true});

    router.add(Method::Delete, "/api/binary/author/plugins/{pluginId}", [&runtime](const http::Request& req) {
        std::string pid = std::string(req.route_param("pluginId").value_or(""));
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, false);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            db.execute_args("DELETE FROM public.v1_plugin WHERE id = $1", pid);
            record_v1_audit_event(runtime, &db, "admin", admin.handle_or_name, "admin", "plugin.delete", "plugin", pid, "ok");
        });
        return aeds_json_resp(json::obj("deleted", true, "id", pid));
    }, {RatePolicy::Command, true});

    // =========================================================================
    // B. Theme Registry, Font Registry & Versioned Customization Profiles
    // =========================================================================
    add_admin_route(router, runtime, Method::Get, "/api/binary/author/ops/themes/registry", [](pg::PgConnection& db, const AuthenticatedActor&, const http::Request&) {
        auto rows = db.query("SELECT id, version, sha384_hex, manifest_json, status, created_at FROM public.v1_theme_registry ORDER BY created_at DESC");
        json::Array arr;
        for (const auto& r : rows.rows) {
            arr.emplace_back(json::obj(
                "id", r[0].as_str(),
                "version", r[1].as_str(),
                "sha384", r[2].as_str(),
                "manifestJson", r[3].as_str(),
                "status", r[4].as_str(),
                "createdAtUtc", format_iso8601_utc(r[5].as_unix_ms())));
        }
        return json::obj("themes", std::move(arr));
    });

    router.add(Method::Post, "/api/binary/author/ops/themes/registry", [&runtime](const http::Request& req) {
        auto doc = decode_json_or_aeds_body(req);
        std::string id = std::string(doc.str_or("id"));
        std::string ver = std::string(doc.str_or("version", "1.0.0"));
        std::string css = std::string(doc.str_or("css"));
        std::string manifest = doc.find("manifest") ? json::stringify(*doc.find("manifest")) : "{}";
        if (id.empty()) throw BusinessError(Rejection::Invalid, "Theme id required.");
        if (!is_safe_theme_css(css)) throw BusinessError(Rejection::Invalid, "Theme CSS failed safety scan.");
        std::string sha = to_lower_hex(crypto::Sha384::hash(css));
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, false);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            db.execute_args("INSERT INTO public.v1_theme_registry (id, version, sha384_hex, manifest_json, css_text, status) "
                "VALUES ($1, $2, $3, $4, $5, 'installed') "
                "ON CONFLICT (id) DO UPDATE SET version = EXCLUDED.version, sha384_hex = EXCLUDED.sha384_hex, "
                "manifest_json = EXCLUDED.manifest_json, css_text = EXCLUDED.css_text",
                id, ver, sha, manifest, css);
            record_v1_audit_event(runtime, &db, "admin", admin.handle_or_name, "admin", "theme.register", "theme", id, "ok");
        });
        return aeds_json_resp(json::obj("registered", true, "id", id, "sha384", sha));
    }, {RatePolicy::Command, true});

    router.add(Method::Get, "/api/binary/author/ops/themes/registry/{themeId}", [&runtime](const http::Request& req) {
        std::string tid = std::string(req.route_param("themeId").value_or(""));
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        auto r = conn.get().query_args("SELECT id, version, sha384_hex, manifest_json, css_text, status FROM public.v1_theme_registry WHERE id = $1",
            tid);
        if (r.empty()) throw BusinessError(Rejection::NotFound, "Theme not found.");
        return aeds_json_resp(json::obj(
            "id", r[0][0].as_str(),
            "version", r[0][1].as_str(),
            "sha384", r[0][2].as_str(),
            "manifestJson", r[0][3].as_str(),
            "css", r[0][4].as_str(),
            "status", r[0][5].as_str()));
    }, {RatePolicy::Query, true});

    auto get_theme_activations = [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        auto rows = conn.get().query("SELECT id, version, sha384_hex FROM public.v1_theme_registry WHERE status = 'active'");
        json::Array arr;
        for (const auto& r : rows.rows) {
            arr.emplace_back(json::obj("id", r[0].as_str(), "version", r[1].as_str(), "sha384", r[2].as_str()));
        }
        return aeds_json_resp(json::obj("activeThemes", std::move(arr)));
    };
    router.add(Method::Get, "/api/binary/author/ops/themes/activations", get_theme_activations, {RatePolicy::Query, true});
    router.add(Method::Get, "/api/binary/author/ops/themes/activations/history", get_theme_activations, {RatePolicy::Query, true});
    router.add(Method::Get, "/api/binary/author/ops/themes/activations/{scope}", get_theme_activations, {RatePolicy::Query, true});
    router.add(Method::Post, "/api/binary/author/ops/themes/activations", [&runtime](const http::Request& req) {
        auto doc = decode_json_or_aeds_body(req);
        std::string tid = std::string(doc.str_or("themeId"));
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, false);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            db.execute("UPDATE public.v1_theme_registry SET status = 'installed' WHERE status = 'active'");
            if (!tid.empty()) {
                auto r = db.query_args("UPDATE public.v1_theme_registry SET status = 'active' WHERE id = $1 RETURNING id", tid);
                if (r.empty()) throw BusinessError(Rejection::NotFound, "Theme not found.");
            }
            record_v1_audit_event(runtime, &db, "admin", admin.handle_or_name, "admin", "theme.activate", "theme", tid, "ok");
        });
        return aeds_json_resp(json::obj("activatedThemeId", tid));
    }, {RatePolicy::Command, true});

    // Font Registry
    add_admin_route(router, runtime, Method::Get, "/api/binary/author/ops/fonts/registry", [](pg::PgConnection& db, const AuthenticatedActor&, const http::Request&) {
        auto rows = db.query("SELECT id, version, family, sha384_hex, manifest_json, status FROM public.v1_font_registry ORDER BY created_at DESC");
        json::Array arr;
        for (const auto& r : rows.rows) {
            arr.emplace_back(json::obj(
                "id", r[0].as_str(),
                "version", r[1].as_str(),
                "family", r[2].as_str(),
                "sha384", r[3].as_str(),
                "manifestJson", r[4].as_str(),
                "status", r[5].as_str()));
        }
        return json::obj("fonts", std::move(arr));
    });
    router.add(Method::Post, "/api/binary/author/ops/fonts/registry", [&runtime](const http::Request& req) {
        auto doc = decode_json_or_aeds_body(req);
        std::string id = std::string(doc.str_or("id"));
        std::string ver = std::string(doc.str_or("version", "1.0.0"));
        std::string fam = std::string(doc.str_or("family", id));
        std::string manifest = doc.find("manifest") ? json::stringify(*doc.find("manifest")) : "{}";
        if (id.empty()) throw BusinessError(Rejection::Invalid, "Font id required.");
        std::string sha = to_lower_hex(crypto::Sha384::hash(manifest + ":" + fam));
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        (void)runtime.require_admin(conn.get(), req, false);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            db.execute_args("INSERT INTO public.v1_font_registry (id, version, family, sha384_hex, manifest_json, status) "
                "VALUES ($1, $2, $3, $4, $5, 'installed') "
                "ON CONFLICT (id) DO UPDATE SET version = EXCLUDED.version, family = EXCLUDED.family, "
                "sha384_hex = EXCLUDED.sha384_hex, manifest_json = EXCLUDED.manifest_json",
                id, ver, fam, sha, manifest);
        });
        return aeds_json_resp(json::obj("registered", true, "id", id, "sha384", sha));
    }, {RatePolicy::Command, true});
    router.add(Method::Get, "/api/binary/author/ops/fonts/registry/{fontId}", [&runtime](const http::Request& req) {
        std::string fid = std::string(req.route_param("fontId").value_or(""));
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        auto r = conn.get().query_args("SELECT id, version, family, sha384_hex, manifest_json, status FROM public.v1_font_registry WHERE id = $1",
            fid);
        if (r.empty()) throw BusinessError(Rejection::NotFound, "Font not found.");
        return aeds_json_resp(json::obj(
            "id", r[0][0].as_str(),
            "version", r[0][1].as_str(),
            "family", r[0][2].as_str(),
            "sha384", r[0][3].as_str(),
            "manifestJson", r[0][4].as_str(),
            "status", r[0][5].as_str()));
    }, {RatePolicy::Query, true});
    add_admin_route(router, runtime, Method::Get, "/api/binary/author/ops/fonts/activations", [](pg::PgConnection& db, const AuthenticatedActor&, const http::Request&) {
        auto rows = db.query("SELECT id, family FROM public.v1_font_registry WHERE status = 'active'");
        json::Array arr;
        for (const auto& r : rows.rows) { json::Object o; o.emplace_back("id", r[0].as_str()); o.emplace_back("family", r[1].as_str()); arr.emplace_back(std::move(o)); }
        return json::obj("activeFonts", std::move(arr));
    });
    router.add(Method::Post, "/api/binary/author/ops/fonts/activations", [&runtime](const http::Request& req) {
        auto doc = decode_json_or_aeds_body(req);
        std::string fid = std::string(doc.str_or("fontId"));
        bool enable = doc.bool_or("active", true);
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        (void)runtime.require_admin(conn.get(), req, false);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            db.execute_args("UPDATE public.v1_font_registry SET status = $1 WHERE id = $2", enable ? "active" : "installed", fid);
        });
        return aeds_json_resp(json::obj("fontId", fid, "active", enable));
    }, {RatePolicy::Command, true});

    // Versioned Customization Profiles
    add_admin_route(router, runtime, Method::Get, "/api/binary/author/ops/customization/profiles", [](pg::PgConnection& db, const AuthenticatedActor&, const http::Request&) {
        auto rows = db.query("SELECT id, name, active_version, draft_json, updated_at FROM public.v1_customization_profile ORDER BY id ASC");
        json::Array arr;
        for (const auto& r : rows.rows) {
            arr.emplace_back(json::obj(
                "id", r[0].as_str(),
                "name", r[1].as_str(),
                "activeVersion", static_cast<std::int64_t>(r[2].as_i32()),
                "draftJson", r[3].as_str(),
                "updatedAtUtc", format_iso8601_utc(r[4].as_unix_ms())));
        }
        return json::obj("profiles", std::move(arr));
    });
    router.add(Method::Post, "/api/binary/author/ops/customization/profiles", [&runtime](const http::Request& req) {
        auto doc = decode_json_or_aeds_body(req);
        std::string id = std::string(doc.str_or("id", "default"));
        std::string name = std::string(doc.str_or("name", id));
        std::string draft = doc.find("draft") ? json::stringify(*doc.find("draft")) : "{}";
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        (void)runtime.require_admin(conn.get(), req, false);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            db.execute_args("INSERT INTO public.v1_customization_profile (id, name, active_version, draft_json, updated_at) "
                "VALUES ($1, $2, 0, $3, pg_catalog.clock_timestamp()) "
                "ON CONFLICT (id) DO UPDATE SET name = EXCLUDED.name, draft_json = EXCLUDED.draft_json, updated_at = EXCLUDED.updated_at",
                id, name, draft);
        });
        return aeds_json_resp(json::obj("saved", true, "id", id));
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
            auto r = db.query_args("SELECT active_version, draft_json FROM public.v1_customization_profile WHERE id = $1 FOR UPDATE",
                id);
            if (r.empty()) throw BusinessError(Rejection::NotFound, "Customization profile not found.");
            next_ver = r[0][0].as_i32() + 1;
            std::string payload = r[0][1].as_str();
            sha = to_lower_hex(crypto::Sha384::hash(payload));
            db.execute_args("INSERT INTO public.v1_customization_version (profile_id, version, payload_json, changeset_json, sha384_hex) "
                "VALUES ($1, $2, $3, $4, $5)",
                id, next_ver, payload, changeset, sha);
            db.execute_args("UPDATE public.v1_customization_profile SET active_version = $1, updated_at = pg_catalog.clock_timestamp() WHERE id = $2",
                next_ver, id);
            record_v1_audit_event(runtime, &db, "admin", admin.handle_or_name, "admin", "customization.publish", "profile", id, "ok");
        });
        return aeds_json_resp(json::obj(
            "published", true,
            "id", id,
            "version", static_cast<std::int64_t>(next_ver),
            "sha384", sha));
    }, {RatePolicy::Command, true});

    // =========================================================================
    // C. Bulk Content Export/Import, Templates, Pins, Prepublish, Preview & Locale
    //    (NOTE: V1 AI writing assist is intentionally excluded per specification)
    // =========================================================================
    router.add(Method::Get, "/api/binary/author/content/export", [&runtime](const http::Request& req) {
        if (req.on_reactor_thread) return http::Response::defer_to_work_pool(http::WorkerLane::BulkExport);
        struct ExportRow {
            std::int32_t id;
            bool published;
            std::string_view title;
            std::string_view body;
            std::string_view summary;
        };
        // Copy borrowed wire text into request-owned storage. The connection is
        // returned before any manifest formatting or archive assembly.
        std::pmr::monotonic_buffer_resource text;
        std::vector<ExportRow> rows;
        {
            auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
            (void)runtime.require_admin(conn.get(), req, false);
            (void)conn->query_each(
                "SELECT a.id, a.title, a.body, a.published_revision IS NOT NULL, COALESCE(ar.author_summary, '') "
                "FROM public.article a "
                "LEFT JOIN public.article_revision ar ON ar.article_id = a.id AND ar.revision = a.revision "
                "WHERE NOT a.deleted ORDER BY a.id ASC", {},
                [&](const pg::PgRowView& row) {
                    const auto title = row.as_str_view(1);
                    const auto body = row.as_str_view(2);
                    const auto summary = row.as_str_view(4);
                    // Wire lengths are bounded by one validated PostgreSQL DataRow.
                    const auto total = title.size() + body.size() + summary.size();
                    char* dst = total ? static_cast<char*>(text.allocate(total, alignof(char))) : nullptr;
                    const auto copy_text = [&](std::string_view view) -> std::string_view {
                        if (view.empty()) return {};
                        auto* begin = dst;
                        std::memcpy(begin, view.data(), view.size());
                        dst += view.size();
                        return {begin, view.size()};
                    };
                    rows.push_back({row.as_i32(0), row.as_bool(3),
                        copy_text(title), copy_text(body), copy_text(summary)});
                });
        }
        if (req.bulk_export_stop.stop_requested()) return http::Response::text("Export cancelled.", 503);
        std::vector<std::string> paths;
        paths.reserve(rows.size() + 1);
        constexpr std::size_t max_reserve = 128 * 1024 * 1024;
        std::size_t max_archive_size = 22 + 76 + 2 * std::string_view("manifest.json").size();
        const auto add_to_hint = [&](std::size_t bytes) {
            if (max_archive_size > max_reserve || bytes > max_reserve - max_archive_size) {
                max_archive_size = max_reserve + 1;
            } else {
                max_archive_size += bytes;
            }
        };
        std::string mjson;
        mjson.reserve(128 + rows.size() * 96);
        mjson.append("{\"exportedAtUtc\":");
        json::append_quoted_string(mjson, format_iso8601_utc(unix_ms_now()));
        mjson.append(",\"articles\":[");
        for (const auto& r : rows) {
            if (req.bulk_export_stop.stop_requested()) return http::Response::text("Export cancelled.", 503);
            if (!paths.empty()) mjson.push_back(',');
            const auto aid = r.id;
            char id_buf[16];
            auto [id_end, id_ec] = std::to_chars(id_buf, id_buf + sizeof(id_buf), aid);
            (void)id_ec;
            const std::string_view id_sv(id_buf, static_cast<std::size_t>(id_end - id_buf));
            std::string path_s;
            path_s.reserve(12 + id_sv.size());
            path_s.append("articles/", 9);
            path_s.append(id_sv);
            path_s.append(".md", 3);
            const auto& path = paths.emplace_back(std::move(path_s));
            if (max_archive_size <= max_reserve) {
                // Local/central ZIP headers, both paths, Markdown metadata, and raw body.
                add_to_hint(76 + 2 * path.size() + 64);
                add_to_hint(r.title.size());
                add_to_hint(r.body.size());
                add_to_hint(r.summary.size());
            }
            mjson.append("{\"id\":", 6);
            mjson.append(id_sv);
            mjson.append(",\"path\":", 8);
            json::append_quoted_string(mjson, path);
            mjson.append(",\"title\":", 9);
            json::append_quoted_string(mjson, r.title);
            mjson.append(r.published ? ",\"published\":true}" : ",\"published\":false}");
        }
        mjson.append("]}", 2);
        paths.emplace_back("manifest.json");
        add_to_hint(mjson.size());
        // Keep one reusable plaintext entry instead of retaining every Markdown copy.
        std::function<bool(std::size_t)> fits;
        if (const auto* used = req.bulk_export_send_used) {
            fits = [used](std::size_t bytes) {
                return http::bulk_export_send_fits(used->load(std::memory_order_relaxed), bytes);
            };
        }
        auto zbytes = zip::build_zip_archive_generated(paths, [&](std::size_t i, std::vector<std::uint8_t>& data)
            -> std::span<const std::uint8_t> {
            if (i == rows.size()) return as_bytes(mjson);
            const auto& r = rows[i];
            static constexpr std::string_view kP0 = "---\ntitle: \"";
            static constexpr std::string_view kP1 = "\"\nsummary: \"";
            static constexpr std::string_view kP2 = "\"\npublished: ";
            static constexpr std::string_view kP3 = "\n---\n\n";
            const std::string_view pub_sv = r.published ? std::string_view("true", 4) : std::string_view("false", 5);
            const std::size_t total_sz = kP0.size() + r.title.size() + kP1.size() + r.summary.size() +
                kP2.size() + pub_sv.size() + kP3.size() + r.body.size();
            data.resize(total_sz);
            std::uint8_t* w = data.data();
            auto put = [&w](std::string_view sv) noexcept {
                if (!sv.empty()) { std::memcpy(w, sv.data(), sv.size()); w += sv.size(); }
            };
            put(kP0);
            put(r.title);
            put(kP1);
            put(r.summary);
            put(kP2);
            put(pub_sv);
            put(kP3);
            put(r.body);
            return data;
        }, 1, max_archive_size, req.bulk_export_stop, fits);
        if (zbytes.empty()) {
            if (req.bulk_export_stop.stop_requested()) return http::Response::text("Export cancelled.", 503);
            throw PublicUnavailableError("Bulk export sending capacity busy.");
        }
        auto resp = http::Response::bytes_owned(std::move(zbytes), "application/zip", 200);
        resp.set_header("Content-Disposition", "attachment; filename=\"fsusblog-export.zip\"");
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Query, true, false, true});

    router.add(Method::Get, "/api/binary/author/articles/{articleId:int}/export", [&runtime](const http::Request& req) {
        std::int32_t aid = req.route_i32("articleId").value_or(0);
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        auto r = conn.get().query_args("SELECT a.title, a.body, a.published_revision IS NOT NULL, COALESCE(ar.author_summary, '') "
            "FROM public.article a LEFT JOIN public.article_revision ar ON ar.article_id = a.id AND ar.revision = a.revision "
            "WHERE a.id = $1 AND NOT a.deleted",
            aid);
        if (r.empty()) throw BusinessError(Rejection::NotFound, "Article not found.");
        std::string md = std::format("---\ntitle: \"{}\"\nsummary: \"{}\"\npublished: {}\n---\n\n{}",
            r[0][0].as_str(), r[0][3].as_str(), r[0][2].as_bool() ? "true" : "false", r[0][1].as_str());
        auto resp = http::Response::text(std::move(md), 200, "text/markdown; charset=utf-8");
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Query, true});

    router.add(Method::Post, "/api/binary/author/articles/import", [&runtime](const http::Request& req) {
        Uuid admin_uuid{};
        {
            auto auth_conn = runtime.pool.acquire(pg::DbClass::AuthSession);
            admin_uuid = runtime.require_admin(auth_conn.get(), req, false).uuid;
        } // Release DB connection BEFORE up-to-32MiB ZIP decompression & Markdown frontmatter parsing!
        std::vector<std::int32_t> created_ids;
        bool need_refresh = false;

        if (req.body.size() >= 4 && req.body[0] == 'P' && req.body[1] == 'K' && req.body[2] == 0x03 && req.body[3] == 0x04) {
            auto entries = zip::read_zip_archive(req.body, 256, 32 * 1024 * 1024);
            if (!entries) throw BusinessError(Rejection::Invalid, "Invalid ZIP archive.");
            // Parse all markdown frontmatter out-of-transaction before acquiring DB write lock!
            std::vector<ParsedFrontmatter> parsed_batch;
            parsed_batch.reserve(entries->size());
            for (const auto& e : *entries) {
                if (!e.path.ends_with(".md")) continue;
                std::string_view raw(reinterpret_cast<const char*>(e.data.data()), e.data.size());
                auto pm = parse_markdown_frontmatter(raw, e.path);
                if (pm.publish) need_refresh = true;
                parsed_batch.push_back(std::move(pm));
            }
            if (!parsed_batch.empty()) {
                auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
                runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
                    created_ids = insert_imported_articles_batch(db, admin_uuid, parsed_batch);
                });
            }
        } else {
            auto doc = decode_json_or_aeds_body(req, 4 * 1024 * 1024);
            std::string title = std::string(doc.str_or("title"));
            std::string body = std::string(doc.str_or("body"));
            std::string summary = std::string(doc.str_or("summary"));
            bool pub = doc.bool_or("published", false);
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
            auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
            runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
                created_ids.push_back(insert_imported_article(db, admin_uuid, title, body, summary, cat_id, pub));
                if (pub) need_refresh = true;
            });
        }
        if (need_refresh) (void)runtime.publications.refresh_coalesced(runtime.pool);
        json::Array ids;
        for (auto id : created_ids) ids.emplace_back(static_cast<std::int64_t>(id));
        return aeds_json_resp(json::obj("importedCount", created_ids.size(), "articleIds", std::move(ids)));
    }, {RatePolicy::Command, true});

    // Article Templates CRUD
    add_admin_route(router, runtime, Method::Get, "/api/binary/author/templates", [](pg::PgConnection& db, const AuthenticatedActor&, const http::Request&) {
        auto rows = db.query("SELECT id, name, description, title_template, body_template, tags::text, updated_at FROM public.v1_article_template ORDER BY updated_at DESC");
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
        return json::obj("templates", std::move(arr));
    });
    router.add(Method::Post, "/api/binary/author/templates", [&runtime](const http::Request& req) {
        auto doc = decode_json_or_aeds_body(req);
        std::string id = doc.find("id") ? std::string(doc.find("id")->as_str()) : to_lower_hex(crypto::random_bytes(8));
        std::string name = std::string(doc.str_or("name", id));
        std::string desc = std::string(doc.str_or("description"));
        std::string tt = std::string(doc.str_or("titleTemplate"));
        std::string bt = std::string(doc.str_or("bodyTemplate"));
        std::vector<std::string> tags;
        if (auto* ta = doc.find("tags"); ta && ta->is_array()) {
            for (const auto& t : ta->as_array()) tags.emplace_back(t.as_str());
        }
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        (void)runtime.require_admin(conn.get(), req, false);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            db.execute_args("INSERT INTO public.v1_article_template (id, name, description, title_template, body_template, tags, updated_at) "
                "VALUES ($1, $2, $3, $4, $5, $6::text[], pg_catalog.clock_timestamp()) "
                "ON CONFLICT (id) DO UPDATE SET name = EXCLUDED.name, description = EXCLUDED.description, "
                "title_template = EXCLUDED.title_template, body_template = EXCLUDED.body_template, tags = EXCLUDED.tags, updated_at = EXCLUDED.updated_at",
                id, name, desc, tt, bt, pg_text_array_literal(tags));
        });
        return aeds_json_resp(json::obj("saved", true, "id", id));
    }, {RatePolicy::Command, true});
    router.add(Method::Delete, "/api/binary/author/templates/{id}", [&runtime](const http::Request& req) {
        std::string id = std::string(req.route_param("id").value_or(""));
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        (void)runtime.require_admin(conn.get(), req, false);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            db.execute_args("DELETE FROM public.v1_article_template WHERE id = $1", id);
        });
        return aeds_json_resp(json::obj("deleted", true, "id", id));
    }, {RatePolicy::Command, true});

    // Article Pins CRUD
    add_admin_route(router, runtime, Method::Get, "/api/binary/author/pins", [](pg::PgConnection& db, const AuthenticatedActor&, const http::Request&) {
        auto rows = db.query("SELECT article_id, pin_order, pinned_at FROM public.v1_article_pin ORDER BY pin_order ASC");
        json::Array arr;
        for (const auto& r : rows.rows) {
            arr.emplace_back(json::obj(
                "articleId", static_cast<std::int64_t>(r[0].as_i32()),
                "pinOrder", static_cast<std::int64_t>(r[1].as_i32()),
                "pinnedAtUtc", format_iso8601_utc(r[2].as_unix_ms())));
        }
        return json::obj("pins", std::move(arr));
    });
    router.add(Method::Get, "/api/binary/author/articles/{articleId:int}/pin", [&runtime](const http::Request& req) {
        std::int32_t aid = req.route_i32("articleId").value_or(0);
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        auto r = conn.get().query_args("SELECT pin_order, pinned_at FROM public.v1_article_pin WHERE article_id = $1", aid);
        return aeds_json_resp(json::obj(
            "articleId", static_cast<std::int64_t>(aid),
            "pinned", !r.empty(),
            "pinOrder", r.empty() ? std::int64_t{0} : static_cast<std::int64_t>(r[0][0].as_i32())));
    }, {RatePolicy::Query, true});
    router.add(Method::Post, "/api/binary/author/articles/{articleId:int}/pin", [&runtime](const http::Request& req) {
        std::int32_t aid = req.route_i32("articleId").value_or(0);
        auto doc = decode_json_or_aeds_body(req);
        std::int32_t order = static_cast<std::int32_t>(std::max<std::int64_t>(1, doc.i64_or("pinOrder", 1)));
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        (void)runtime.require_admin(conn.get(), req, false);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            db.execute_args("INSERT INTO public.v1_article_pin (article_id, pin_order, pinned_at) VALUES ($1, $2, pg_catalog.clock_timestamp()) "
                "ON CONFLICT (article_id) DO UPDATE SET pin_order = EXCLUDED.pin_order, pinned_at = EXCLUDED.pinned_at",
                aid, order);
        });
        nav_snapshot_cache().pin_epoch.fetch_add(1, std::memory_order_release);
        return aeds_json_resp(json::obj(
            "pinned", true,
            "articleId", static_cast<std::int64_t>(aid),
            "pinOrder", static_cast<std::int64_t>(order)));
    }, {RatePolicy::Command, true});
    router.add(Method::Delete, "/api/binary/author/articles/{articleId:int}/pin", [&runtime](const http::Request& req) {
        std::int32_t aid = req.route_i32("articleId").value_or(0);
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        (void)runtime.require_admin(conn.get(), req, false);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            db.execute_args("DELETE FROM public.v1_article_pin WHERE article_id = $1", aid);
        });
        nav_snapshot_cache().pin_epoch.fetch_add(1, std::memory_order_release);
        return aeds_json_resp(json::obj("pinned", false, "articleId", static_cast<std::int64_t>(aid)));
    }, {RatePolicy::Command, true});

    // Prepublish Check & Live Markdown Preview
    router.add(Method::Post, "/api/binary/author/prepublish-check", [&runtime](const http::Request& req) {
        auto doc = decode_json_or_aeds_body(req);
        std::string title = std::string(doc.str_or("title"));
        std::string body = std::string(doc.str_or("body"));
        std::string summary = std::string(doc.str_or("summary"));
        ContentScreeningDecision scr{};
        {
            auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
            (void)runtime.require_admin(conn.get(), req, false);
            scr = screen_comment_content(runtime, conn.get(), 0, "GLOBAL", title + "\n" + body, false);
        } // Release DB connection BEFORE CPU-heavy markdown analysis!
        json::Array issues;
        if (title.empty()) issues.emplace_back("Title is empty.");
        if (body.size() < 20) issues.emplace_back("Body is shorter than 20 bytes.");
        if (summary.size() > 512) issues.emplace_back("Summary exceeds 512 characters.");
        auto feats = markdown::analyze_markdown(body, true);
        if (feats.headings.empty()) issues.emplace_back("No headings detected (recommended for ToC).");
        if (scr.blocked) issues.emplace_back("Content matched sensitive/blocked dictionary terms.");
        return aeds_json_resp(json::obj(
            "passed", issues.empty(),
            "headingCount", feats.headings.size(),
            "hasMath", feats.has_math,
            "hasCodeFence", feats.has_code_fence,
            "sensitiveMatches", scr.matched_sensitive.size(),
            "issues", std::move(issues)));
    }, {RatePolicy::Query, true});

    router.add(Method::Post, "/api/binary/author/preview", [&runtime](const http::Request& req) {
        auto doc = decode_json_or_aeds_body(req);
        {
            auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
            (void)runtime.require_admin(conn.get(), req, false);
        } // Release DB connection BEFORE CPU-heavy markdown analysis & HTML rendering!
        std::string md = doc.find("markdown") ? std::string(doc.find("markdown")->as_str())
            : (std::string(doc.str_or("body")));
        auto feats = markdown::analyze_markdown(md, true);
        std::string html = markdown::render_safe_html(md, {.allow_private_attachment_urls = true, .add_heading_ids = true});
        json::Array toc;
        for (const auto& h : feats.headings) {
            toc.emplace_back(json::obj("level", static_cast<std::int64_t>(h.level), "text", h.text, "slug", h.slug));
        }
        return aeds_json_resp(json::obj(
            "html", std::move(html),
            "toc", std::move(toc),
            "hasMath", feats.has_math,
            "hasMermaid", feats.has_mermaid,
            "hasCodeFence", feats.has_code_fence));
    }, {RatePolicy::Query, true});

    // Locale Preference
    router.add(Method::Get, "/api/binary/locale-preference", [](const http::Request& req) {
        std::string loc = std::string(req.cookie("fsus_locale").value_or(req.cookie("fsus-locale").value_or("zh-CN")));
        return aeds_json_resp(json::obj("locale", loc));
    }, {RatePolicy::Query});
    router.add(Method::Put, "/api/binary/locale-preference", [&runtime](const http::Request& req) {
        auto doc = decode_json_or_aeds_body(req);
        std::string loc = std::string(doc.str_or("locale", "zh-CN"));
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
        return aeds_json_resp(json::obj(
            "syncedNow", synced,
            "totalSynced", vault_state().synced_count.load(std::memory_order_relaxed)));
    }, {RatePolicy::Command, true});

    router.add(Method::Get, "/api/public/navigation-snapshot.aeds", [&runtime](const http::Request& req) {
        auto snap_guard = runtime.publications.current_guard();
        const std::int64_t cur_gen = snap_guard ? snap_guard.get()->generation : std::int64_t{0};
        auto& ncache = nav_snapshot_cache();
        const std::uint64_t cur_pe = ncache.pin_epoch.load(std::memory_order_acquire);
        if (auto ng = ncache.rcu.read_guard(); ng && ng.get()->frame &&
            ng.get()->cached_gen == cur_gen && ng.get()->cached_pin_epoch == cur_pe) {
            if (req.on_reactor_thread) {
                http::Response r;
                r.status = 200;
                r.set_content_type("application/octet-stream");
                r.shared_body = *ng.get()->frame;
                r.rcu_pin = ng.detach_pin();
                r.set_no_store();
                return r;
            }
            auto r = http::Response::aeds_shared(ng.get()->frame, *ng.get()->frame);
            r.set_no_store();
            return r;
        }
        if (req.on_reactor_thread) return http::Response::defer_to_work_pool(http::WorkerLane::General);

        auto snap = runtime.publications.current();
        const std::int64_t build_gen = snap ? snap->generation : std::int64_t{0};
        json::Array cats, tags, recent;
        if (snap) {
            for (const auto& c : snap->categories) {
                cats.emplace_back(json::obj("id", static_cast<std::int64_t>(c.id), "name", c.name));
            }
            for (std::size_t i = 0; i < std::min<std::size_t>(snap->tags.size(), 30); ++i) {
                tags.emplace_back(json::obj("id", static_cast<std::int64_t>(snap->tags[i].id), "name", snap->tags[i].name));
            }
            for (std::size_t i = 0; i < std::min<std::size_t>(snap->articles.size(), 12); ++i) {
                recent.emplace_back(json::obj(
                    "id", static_cast<std::int64_t>(snap->articles[i].id),
                    "title", snap->articles[i].title()));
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
        const std::string body_str = json::stringify(json::obj(
            "generation", build_gen,
            "categories", std::move(cats),
            "tags", std::move(tags),
            "pinnedArticleIds", std::move(pinned),
            "recentArticles", std::move(recent)));
        auto encoded = std::make_shared<std::vector<std::uint8_t>>(
            wire::Aeds::encode(wire::FrameType::EmptySuccess, as_bytes(body_str)));
        {
            std::lock_guard wlk(ncache.writer_mu);
            if (ncache.pin_epoch.load(std::memory_order_acquire) == cur_pe) {
                ncache.rcu.store(std::make_shared<NavSnapshotEntry>(NavSnapshotEntry{build_gen, cur_pe, encoded}));
            }
        }
        auto r = http::Response::aeds_shared(encoded, *encoded);
        r.set_no_store();
        return r;
    }, http::RouteMetadata{.rate_policy = RatePolicy::Query, .nonblocking_fast_path = true, .noexcept_fast_path = true});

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

    add_admin_cached_route(router, runtime, Method::Post, "/internal/public-aot/render", [](const AuthenticatedActor&, const http::Request& req) {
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
    }, RatePolicy::Command);
}

} // namespace fsus::server
