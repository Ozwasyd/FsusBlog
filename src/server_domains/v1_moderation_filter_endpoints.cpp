module fsus.server.domains;

import std;
import fsus.types;
import fsus.resources;
import fsus.sys;
import fsus.crypto;
import fsus.json;
import fsus.aeds;
import fsus.contracts;
import fsus.pg;
import fsus.http;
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

[[nodiscard]] json::Value decode_aeds_json_body(const http::Request& req, std::size_t max_bytes = 262144) {
    if (req.body.empty()) return json::Value(json::Object{});
    auto raw = req.require_aeds_body(max_bytes);
    wire::FrameType ft{};
    auto payload = wire::Aeds::decode_any(raw, ft);
    if (payload.empty()) return json::Value(json::Object{});
    auto parsed = json::parse(payload);
    if (!parsed || !parsed->is_object()) throw BusinessError(Rejection::Invalid, "Expected JSON object inside AEDS frame.");
    return std::move(*parsed);
}

// =============================================================================
// BMP Traditional->Simplified Chinese + ASCII Lowercase Folding Table
// =============================================================================
struct TcScNormalizer {
    std::array<char32_t, 65536> bmp_map{};

    TcScNormalizer() {
        for (std::uint32_t i = 0; i < 65536; ++i) bmp_map[i] = static_cast<char32_t>(i);
        for (char32_t c = 'A'; c <= 'Z'; ++c) bmp_map[c] = c - 'A' + 'a';
        if (auto doc = json::parse(resources::search_sc_tc_map_json()); doc && doc->is_object()) {
            const json::Value* map_v = doc->find("traditionalToSimplified");
            if (!map_v || !map_v->is_object()) map_v = &(*doc);
            for (const auto& [k, v] : map_v->as_object()) {
                auto decode_first = [](std::string_view sv) -> char32_t {
                    if (sv.empty()) return 0;
                    unsigned char b0 = static_cast<unsigned char>(sv[0]);
                    if (b0 < 0x80) return b0;
                    if ((b0 & 0xE0) == 0xC0 && sv.size() >= 2)
                        return ((b0 & 0x1Fu) << 6) | (static_cast<unsigned char>(sv[1]) & 0x3Fu);
                    if ((b0 & 0xF0) == 0xE0 && sv.size() >= 3)
                        return ((b0 & 0x0Fu) << 12) | ((static_cast<unsigned char>(sv[1]) & 0x3Fu) << 6) | (static_cast<unsigned char>(sv[2]) & 0x3Fu);
                    return 0;
                };
                char32_t from = decode_first(k);
                char32_t to = decode_first(v.as_str());
                if (from > 0 && from < 65536 && to > 0 && to < 65536) bmp_map[from] = to;
            }
        }
    }

    [[nodiscard]] std::string normalize(std::string_view input) const {
        std::string out;
        out.reserve(input.size());
        std::size_t i = 0;
        while (i < input.size()) {
            unsigned char b0 = static_cast<unsigned char>(input[i]);
            char32_t cp = b0;
            std::size_t adv = 1;
            if (b0 < 0x80) {
                cp = b0;
            } else if ((b0 & 0xE0) == 0xC0 && i + 1 < input.size()) {
                cp = ((b0 & 0x1Fu) << 6) | (static_cast<unsigned char>(input[i + 1]) & 0x3Fu);
                adv = 2;
            } else if ((b0 & 0xF0) == 0xE0 && i + 2 < input.size()) {
                cp = ((b0 & 0x0Fu) << 12) | ((static_cast<unsigned char>(input[i + 1]) & 0x3Fu) << 6) |
                     (static_cast<unsigned char>(input[i + 2]) & 0x3Fu);
                adv = 3;
            } else if ((b0 & 0xF8) == 0xF0 && i + 3 < input.size()) {
                out.append(input.substr(i, 4));
                i += 4;
                continue;
            }
            i += adv;
            if (cp < 65536) cp = bmp_map[cp];
            // Strip zero-width & obfuscation punctuation between chars
            if (cp == 0x200B || cp == 0x200C || cp == 0x200D || cp == 0xFEFF) continue;
            if (cp < 0x80) {
                out.push_back(static_cast<char>(cp));
            } else if (cp < 0x800) {
                out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
                out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
            } else {
                out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
                out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
            }
        }
        return out;
    }
};

const TcScNormalizer& tc_sc_normalizer() {
    static const TcScNormalizer norm;
    return norm;
}

// =============================================================================
// Compiled In-Memory Content Filter + Signed Token-Weight Anti-Spam Engine
// =============================================================================
struct CompiledFilterSnapshot {
    std::int64_t generation = 1;
    std::vector<std::string> sensitive_words;
    std::vector<std::string> ad_words;
    std::unordered_set<std::string> allow_words;
    FlatAcAutomaton sensitive_ac;
    FlatAcAutomaton ad_ac;

    // Anti-spam signed token-weight scoring model
    std::string model_id = "builtin-v1";
    int model_version = 1;
    double bias = -2.2;
    double threshold = 0.75;
    std::unordered_map<std::string, double> token_weights;
    double url_weight = 1.4;
    double repeat_char_weight = 1.6;
    double upper_ratio_weight = 0.9;

    // Global runtime override
    bool global_comments_enabled = true;
    bool global_anonymous_enabled = true;
    bool global_pre_moderation = true;
};

struct FilterEngineState {
    std::mutex mu;
    std::shared_ptr<const CompiledFilterSnapshot> current;
    bool loaded_from_db = false;

    FilterEngineState() {
        auto init = std::make_shared<CompiledFilterSnapshot>();
        init->token_weights = {
            {"casino", 2.4}, {"crypto", 1.8}, {"viagra", 3.0}, {"free-money", 2.8},
            {"telegram", 1.2}, {"whatsapp", 1.2}, {"加微", 2.5}, {"代开发票", 3.2},
            {"博彩", 3.0}, {"兼职刷单", 3.2}, {"点击链接", 2.0}, {"vx", 1.5},
        };
        current = std::move(init);
    }

    std::shared_ptr<const CompiledFilterSnapshot> snapshot() {
        std::lock_guard lk(mu);
        return current;
    }

    std::shared_ptr<const CompiledFilterSnapshot> reload_from_db(pg::PgConnection& db) {
        auto prev = snapshot();
        auto next = std::make_shared<CompiledFilterSnapshot>();
        next->generation = prev->generation + 1;
        next->global_comments_enabled = prev->global_comments_enabled;
        next->global_anonymous_enabled = prev->global_anonymous_enabled;
        next->global_pre_moderation = prev->global_pre_moderation;
        next->token_weights = prev->token_weights;

        const auto& norm = tc_sc_normalizer();
        auto drows = db.query(
            "SELECT d.kind, v.content_text FROM public.v1_filter_dictionary d "
            "JOIN public.v1_filter_dictionary_version v ON v.dict_id = d.id AND v.version = d.current_version "
            "WHERE d.enabled");
        for (const auto& r : drows.rows) {
            std::string kind = r[0].as_str();
            std::string text = r[1].as_str();
            std::size_t pos = 0;
            while (pos < text.size()) {
                auto nl = text.find('\n', pos);
                std::string_view line = (nl == std::string_view::npos) ? std::string_view(text).substr(pos) : std::string_view(text).substr(pos, nl - pos);
                while (!line.empty() && (line.front() == ' ' || line.front() == '\t' || line.front() == '\r')) line.remove_prefix(1);
                while (!line.empty() && (line.back() == ' ' || line.back() == '\t' || line.back() == '\r')) line.remove_suffix(1);
                if (!line.empty() && !line.starts_with('#')) {
                    std::string nw = norm.normalize(line);
                    if (!nw.empty()) {
                        if (kind == "sensitive") next->sensitive_words.push_back(std::move(nw));
                        else if (kind == "ad") next->ad_words.push_back(std::move(nw));
                        else if (kind == "allow") next->allow_words.insert(std::move(nw));
                    }
                }
                if (nl == std::string_view::npos) break;
                pos = nl + 1;
            }
        }
        std::vector<std::string_view> sens_views, ad_views;
        sens_views.reserve(next->sensitive_words.size());
        for (const auto& w : next->sensitive_words) sens_views.push_back(w);
        ad_views.reserve(next->ad_words.size());
        for (const auto& w : next->ad_words) ad_views.push_back(w);
        next->sensitive_ac.build(sens_views, true);
        next->ad_ac.build(ad_views, true);

        auto mrows = db.query(
            "SELECT id, version, threshold, weights_json FROM public.v1_antispam_model WHERE active ORDER BY version DESC LIMIT 1");
        if (!mrows.empty()) {
            next->model_id = mrows[0][0].as_str();
            next->model_version = mrows[0][1].as_i32();
            next->threshold = mrows[0][2].as_f64(0.75);
            if (auto wdoc = json::parse(mrows[0][3].as_str()); wdoc && wdoc->is_object()) {
                if (auto* b = wdoc->find("bias")) next->bias = b->as_f64(-2.2);
                if (auto* uw = wdoc->find("urlWeight")) next->url_weight = uw->as_f64(1.4);
                if (auto* tw = wdoc->find("tokens"); tw && tw->is_object()) {
                    next->token_weights.clear();
                    for (const auto& [tk, tv] : tw->as_object()) {
                        next->token_weights[norm.normalize(tk)] = tv.as_f64(0.0);
                    }
                }
            }
        }

        std::lock_guard lk(mu);
        current = next;
        loaded_from_db = true;
        return next;
    }
};

FilterEngineState& filter_engine() {
    static FilterEngineState eng;
    return eng;
}

[[nodiscard]] double score_antispam(const CompiledFilterSnapshot& snap, std::string_view raw, std::string_view norm) {
    double z = snap.bias;
    // URL density signal
    std::size_t urls = 0;
    for (std::size_t p = 0; (p = norm.find("http", p)) != std::string_view::npos; p += 4) ++urls;
    if (urls > 0) z += snap.url_weight * static_cast<double>(std::min<std::size_t>(urls, 4));

    // Repeated char bursts (e.g. "aaaaaaa" / "!!!!!!")
    std::size_t max_run = 1, cur_run = 1;
    for (std::size_t i = 1; i < norm.size(); ++i) {
        if (norm[i] == norm[i - 1]) { ++cur_run; max_run = std::max(max_run, cur_run); }
        else cur_run = 1;
    }
    if (max_run >= 6) z += snap.repeat_char_weight;

    // Uppercase shout ratio
    std::size_t alpha = 0, upper = 0;
    for (char c : raw) {
        if (c >= 'A' && c <= 'Z') { ++alpha; ++upper; }
        else if (c >= 'a' && c <= 'z') ++alpha;
    }
    if (alpha >= 16 && static_cast<double>(upper) / static_cast<double>(alpha) > 0.75) {
        z += snap.upper_ratio_weight;
    }

    // Token-weight lookup
    for (const auto& [tok, weight] : snap.token_weights) {
        if (!tok.empty() && norm.find(tok) != std::string_view::npos) z += weight;
    }
    return 1.0 / (1.0 + std::exp(-z));
}

} // namespace

ContentScreeningDecision screen_comment_content(
    ServerRuntimeContext&,
    pg::PgConnection& db,
    std::int32_t article_id,
    std::string_view region_code,
    std::string_view body,
    bool is_anonymous) {
    auto& eng = filter_engine();
    auto snap = eng.snapshot();
    if (!eng.loaded_from_db) {
        try { snap = eng.reload_from_db(db); } catch (...) {}
    }

    ContentScreeningDecision dec{};
    dec.requires_moderation = snap->global_pre_moderation;

    if (!snap->global_comments_enabled) {
        dec.blocked = true;
        dec.reason = "Comments are globally paused by moderation policy.";
        return dec;
    }
    if (is_anonymous && !snap->global_anonymous_enabled) {
        dec.blocked = true;
        dec.reason = "Anonymous comments are disabled by global policy.";
        return dec;
    }

    // Check per-article comment policy
    std::array<pg::PgParam, 1> ap = {pg::PgParam::i32(article_id)};
    auto arow = db.query("SELECT comment_mode, allow_anonymous, require_pre_moderation FROM public.v1_article_comment_policy WHERE article_id = $1", ap);
    if (!arow.empty()) {
        std::string mode = arow[0][0].as_str();
        if (mode == "disabled" || mode == "readonly") {
            dec.blocked = true;
            dec.reason = "Comments are closed for this article.";
            return dec;
        }
        if (is_anonymous && !arow[0][1].as_bool()) {
            dec.blocked = true;
            dec.reason = "Anonymous comments are disabled for this article.";
            return dec;
        }
        dec.requires_moderation = dec.requires_moderation || arow[0][2].as_bool();
    }

    // Check regional legal policy
    bool auto_block_kw = true;
    if (!region_code.empty()) {
        std::array<pg::PgParam, 1> rp = {pg::PgParam::text(region_code)};
        auto rrow = db.query("SELECT comment_mode, require_pre_moderation, allow_anonymous, auto_block_keywords FROM public.v1_region_legal_policy WHERE region_code = $1", rp);
        if (!rrow.empty()) {
            std::string rmode = rrow[0][0].as_str();
            if (rmode == "disabled" || rmode == "readonly") {
                dec.blocked = true;
                dec.reason = "Comments are restricted in this legal jurisdiction.";
                return dec;
            }
            if (is_anonymous && !rrow[0][2].as_bool()) {
                dec.blocked = true;
                dec.reason = "Anonymous comments are restricted in this legal jurisdiction.";
                return dec;
            }
            dec.requires_moderation = dec.requires_moderation || rrow[0][1].as_bool();
            auto_block_kw = rrow[0][3].as_bool();
        }
    }

    std::string norm = tc_sc_normalizer().normalize(body);

    // DFA Aho-Corasick multi-pattern scan (zero heap allocations during scan!)
    snap->sensitive_ac.scan(norm, [&](const FlatAcAutomaton::Match& m) {
        if (m.pattern_id < snap->sensitive_words.size()) {
            const auto& w = snap->sensitive_words[m.pattern_id];
            if (!snap->allow_words.contains(w)) dec.matched_sensitive.push_back(w);
        }
        return dec.matched_sensitive.size() < 8;
    });
    snap->ad_ac.scan(norm, [&](const FlatAcAutomaton::Match& m) {
        if (m.pattern_id < snap->ad_words.size()) {
            const auto& w = snap->ad_words[m.pattern_id];
            if (!snap->allow_words.contains(w)) dec.matched_ad.push_back(w);
        }
        return dec.matched_ad.size() < 8;
    });

    dec.spam_score = score_antispam(*snap, body, norm);
    if (!dec.matched_sensitive.empty() && auto_block_kw) {
        dec.blocked = true;
        dec.reason = "Comment rejected by sensitive content filter.";
        return dec;
    }
    if (!dec.matched_ad.empty() || dec.spam_score >= snap->threshold) {
        dec.requires_moderation = true;
        if (dec.spam_score >= 0.96) {
            dec.blocked = true;
            dec.reason = "Comment rejected by anti-spam model.";
        }
    }
    return dec;
}

void map_v1_moderation_filter_endpoints(http::Router& router, ServerRuntimeContext& runtime) {
    using http::Method;
    using http::RatePolicy;

    // 1. Public Comment Policy
    router.add(Method::Get, "/api/binary/comment/policy", [&runtime](const http::Request& req) {
        auto region = std::string(req.header("X-Fsus-Region").value_or("default"));
        auto art_q = req.query_bounded("articleId", 12);
        auto conn = runtime.pool.acquire(pg::DbClass::PublicRead);
        auto snap = filter_engine().snapshot();
        json::Object out;
        out.emplace_back("globalEnabled", snap->global_comments_enabled);
        out.emplace_back("allowAnonymous", snap->global_anonymous_enabled);
        out.emplace_back("requirePreModeration", snap->global_pre_moderation);
        out.emplace_back("region", region);
        if (art_q && !art_q->empty()) {
            std::int32_t aid = 0;
            std::from_chars(art_q->data(), art_q->data() + art_q->size(), aid);
            std::array<pg::PgParam, 1> p = {pg::PgParam::i32(aid)};
            auto r = conn.get().query("SELECT comment_mode, allow_anonymous, require_pre_moderation, max_depth FROM public.v1_article_comment_policy WHERE article_id = $1", p);
            if (!r.empty()) {
                out.emplace_back("articleMode", r[0][0].as_str());
                out.emplace_back("articleAllowAnonymous", r[0][1].as_bool());
                out.emplace_back("articlePreModeration", r[0][2].as_bool());
                out.emplace_back("maxDepth", static_cast<std::int64_t>(r[0][3].as_i32()));
            }
        }
        return aeds_json_resp(json::Value(std::move(out)));
    }, {RatePolicy::Query});

    // 2. Moderation Overview & Runtime Status
    router.add(Method::Get, "/api/binary/author/moderation/overview", [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        auto pending = conn.get().scalar("SELECT COUNT(*) FROM public.comment WHERE moderation_status = 0 AND NOT deleted")->as_i64(0);
        auto dicts = conn.get().scalar("SELECT COUNT(*) FROM public.v1_filter_dictionary WHERE enabled")->as_i64(0);
        auto regions = conn.get().scalar("SELECT COUNT(*) FROM public.v1_region_legal_policy")->as_i64(0);
        auto snap = filter_engine().snapshot();
        json::Object o;
        o.emplace_back("pendingComments", pending);
        o.emplace_back("enabledDictionaries", dicts);
        o.emplace_back("sensitiveWordCount", static_cast<std::int64_t>(snap->sensitive_words.size()));
        o.emplace_back("adWordCount", static_cast<std::int64_t>(snap->ad_words.size()));
        o.emplace_back("regionPolicyCount", regions);
        o.emplace_back("modelId", snap->model_id);
        o.emplace_back("modelThreshold", snap->threshold);
        o.emplace_back("generation", snap->generation);
        return aeds_json_resp(json::Value(std::move(o)));
    }, {RatePolicy::Query, true});

    router.add(Method::Get, "/api/binary/author/moderation/runtime/status", [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        auto snap = filter_engine().snapshot();
        json::Object o;
        o.emplace_back("globalCommentsEnabled", snap->global_comments_enabled);
        o.emplace_back("globalAnonymousEnabled", snap->global_anonymous_enabled);
        o.emplace_back("globalPreModeration", snap->global_pre_moderation);
        o.emplace_back("filterGeneration", snap->generation);
        o.emplace_back("sensitiveTerms", static_cast<std::int64_t>(snap->sensitive_words.size()));
        o.emplace_back("adTerms", static_cast<std::int64_t>(snap->ad_words.size()));
        return aeds_json_resp(json::Value(std::move(o)));
    }, {RatePolicy::Query, true});

    router.add(Method::Post, "/api/binary/author/moderation/runtime/global-state", [&runtime](const http::Request& req) {
        auto doc = decode_aeds_json_body(req);
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        auto& eng = filter_engine();
        std::lock_guard lk(eng.mu);
        auto next = std::make_shared<CompiledFilterSnapshot>(*eng.current);
        next->generation += 1;
        if (auto* v = doc.find("globalCommentsEnabled")) next->global_comments_enabled = v->as_bool(true);
        if (auto* v = doc.find("globalAnonymousEnabled")) next->global_anonymous_enabled = v->as_bool(true);
        if (auto* v = doc.find("globalPreModeration")) next->global_pre_moderation = v->as_bool(true);
        eng.current = next;
        json::Object o;
        o.emplace_back("updated", true);
        o.emplace_back("generation", next->generation);
        return aeds_json_resp(json::Value(std::move(o)));
    }, {RatePolicy::Command, true});

    router.add(Method::Post, "/api/binary/author/moderation/runtime/region-state", [&runtime](const http::Request& req) {
        auto doc = decode_aeds_json_body(req);
        std::string rcode = doc.find("regionCode") ? std::string(doc.find("regionCode")->as_str()) : "";
        if (rcode.empty() || rcode.size() > 16) throw BusinessError(Rejection::Invalid, "Invalid regionCode.");
        std::string mode = doc.find("commentMode") ? std::string(doc.find("commentMode")->as_str()) : "moderated";
        bool pre_mod = doc.find("requirePreModeration") ? doc.find("requirePreModeration")->as_bool(true) : true;
        bool allow_anon = doc.find("allowAnonymous") ? doc.find("allowAnonymous")->as_bool(true) : true;
        bool auto_kw = doc.find("autoBlockKeywords") ? doc.find("autoBlockKeywords")->as_bool(true) : true;

        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        (void)runtime.require_admin(conn.get(), req, false);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 6> p = {
                pg::PgParam::text(rcode), pg::PgParam::text(mode), pg::PgParam::boolean(pre_mod),
                pg::PgParam::boolean(allow_anon), pg::PgParam::boolean(auto_kw), pg::PgParam::text(json::stringify(doc)),
            };
            db.execute(
                "INSERT INTO public.v1_region_legal_policy "
                "(region_code, comment_mode, require_pre_moderation, allow_anonymous, auto_block_keywords, policy_json, updated_at) "
                "VALUES ($1, $2, $3, $4, $5, $6, pg_catalog.clock_timestamp()) "
                "ON CONFLICT (region_code) DO UPDATE SET comment_mode = EXCLUDED.comment_mode, "
                "require_pre_moderation = EXCLUDED.require_pre_moderation, allow_anonymous = EXCLUDED.allow_anonymous, "
                "auto_block_keywords = EXCLUDED.auto_block_keywords, policy_json = EXCLUDED.policy_json, updated_at = EXCLUDED.updated_at", p);
        });
        json::Object o;
        o.emplace_back("regionCode", rcode);
        o.emplace_back("commentMode", mode);
        o.emplace_back("updated", true);
        return aeds_json_resp(json::Value(std::move(o)));
    }, {RatePolicy::Command, true});

    // 3. Content Filter Dictionaries (List, Upsert+Reload, Enable, Disable, Rollback)
    router.add(Method::Get, "/api/binary/author/moderation/dictionaries", [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        auto rows = conn.get().query(
            "SELECT d.id, d.kind, d.name, d.enabled, d.current_version, COALESCE(v.word_count, 0), COALESCE(v.sha256_hex, '') "
            "FROM public.v1_filter_dictionary d "
            "LEFT JOIN public.v1_filter_dictionary_version v ON v.dict_id = d.id AND v.version = d.current_version "
            "ORDER BY d.id ASC");
        json::Array arr;
        for (const auto& r : rows.rows) {
            json::Object d;
            d.emplace_back("id", r[0].as_str());
            d.emplace_back("kind", r[1].as_str());
            d.emplace_back("name", r[2].as_str());
            d.emplace_back("enabled", r[3].as_bool());
            d.emplace_back("currentVersion", static_cast<std::int64_t>(r[4].as_i32()));
            d.emplace_back("wordCount", static_cast<std::int64_t>(r[5].as_i32()));
            d.emplace_back("sha256", r[6].as_str());
            arr.emplace_back(std::move(d));
        }
        json::Object out;
        out.emplace_back("dictionaries", std::move(arr));
        out.emplace_back("generation", filter_engine().snapshot()->generation);
        return aeds_json_resp(json::Value(std::move(out)));
    }, {RatePolicy::Query, true});

    router.add(Method::Post, "/api/binary/author/moderation/dictionaries/reload", [&runtime](const http::Request& req) {
        auto doc = decode_aeds_json_body(req, 2 * 1024 * 1024);
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        (void)runtime.require_admin(conn.get(), req, false);
        std::shared_ptr<const CompiledFilterSnapshot> compiled;
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            // Optional inline dictionary upsert before hot-reloading FlatAcAutomaton
            if (doc.find("id") && doc.find("content")) {
                std::string id = std::string(doc.find("id")->as_str());
                std::string kind = doc.find("kind") ? std::string(doc.find("kind")->as_str()) : "sensitive";
                std::string name = doc.find("name") ? std::string(doc.find("name")->as_str()) : id;
                std::string content = std::string(doc.find("content")->as_str());
                std::string note = doc.find("note") ? std::string(doc.find("note")->as_str()) : "";
                std::int32_t wcnt = 0;
                for (std::size_t pos = 0; pos < content.size();) {
                    auto nl = content.find('\n', pos);
                    if (nl == std::string::npos) { if (pos < content.size()) ++wcnt; break; }
                    if (nl > pos) ++wcnt;
                    pos = nl + 1;
                }
                std::string sha = to_lower_hex(crypto::Sha256::hash(content));
                std::array<pg::PgParam, 1> qp = {pg::PgParam::text(id)};
                auto cur = db.scalar("SELECT current_version FROM public.v1_filter_dictionary WHERE id = $1 FOR UPDATE", qp);
                std::int32_t next_ver = cur ? (cur->as_i32() + 1) : 1;
                std::array<pg::PgParam, 4> dp = {pg::PgParam::text(id), pg::PgParam::text(kind), pg::PgParam::text(name), pg::PgParam::i32(next_ver)};
                db.execute(
                    "INSERT INTO public.v1_filter_dictionary (id, kind, name, enabled, current_version, updated_at) "
                    "VALUES ($1, $2, $3, true, $4, pg_catalog.clock_timestamp()) "
                    "ON CONFLICT (id) DO UPDATE SET kind = EXCLUDED.kind, name = EXCLUDED.name, current_version = EXCLUDED.current_version, updated_at = EXCLUDED.updated_at", dp);
                std::array<pg::PgParam, 6> vp = {
                    pg::PgParam::text(id), pg::PgParam::i32(next_ver), pg::PgParam::text(content),
                    pg::PgParam::i32(wcnt), pg::PgParam::text(sha), pg::PgParam::text(note),
                };
                db.execute(
                    "INSERT INTO public.v1_filter_dictionary_version (dict_id, version, content_text, word_count, sha256_hex, note) "
                    "VALUES ($1, $2, $3, $4, $5, $6)", vp);
            }
            compiled = filter_engine().reload_from_db(db);
        });
        json::Object out;
        out.emplace_back("reloaded", true);
        out.emplace_back("generation", compiled->generation);
        out.emplace_back("sensitiveTerms", static_cast<std::int64_t>(compiled->sensitive_words.size()));
        out.emplace_back("adTerms", static_cast<std::int64_t>(compiled->ad_words.size()));
        return aeds_json_resp(json::Value(std::move(out)));
    }, {RatePolicy::Command, true});

    auto toggle_dict = [&runtime](const http::Request& req, bool enable) {
        std::string did = std::string(req.route_param("dictionaryId").value_or(""));
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        (void)runtime.require_admin(conn.get(), req, false);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 2> p = {pg::PgParam::boolean(enable), pg::PgParam::text(did)};
            if (db.execute("UPDATE public.v1_filter_dictionary SET enabled = $1, updated_at = pg_catalog.clock_timestamp() WHERE id = $2", p) == 0) {
                throw BusinessError(Rejection::NotFound, "Dictionary not found.");
            }
            (void)filter_engine().reload_from_db(db);
        });
        json::Object o;
        o.emplace_back("id", did);
        o.emplace_back("enabled", enable);
        return aeds_json_resp(json::Value(std::move(o)));
    };
    router.add(Method::Post, "/api/binary/author/moderation/dictionaries/{dictionaryId}/enable", [toggle_dict](const http::Request& req) { return toggle_dict(req, true); }, {RatePolicy::Command, true});
    router.add(Method::Post, "/api/binary/author/moderation/dictionaries/{dictionaryId}/disable", [toggle_dict](const http::Request& req) { return toggle_dict(req, false); }, {RatePolicy::Command, true});

    router.add(Method::Post, "/api/binary/author/moderation/dictionaries/rollback", [&runtime](const http::Request& req) {
        auto doc = decode_aeds_json_body(req);
        std::string did = doc.find("id") ? std::string(doc.find("id")->as_str()) : "";
        std::int32_t ver = doc.find("version") ? static_cast<std::int32_t>(doc.find("version")->as_i64(0)) : 0;
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        (void)runtime.require_admin(conn.get(), req, false);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 2> vp = {pg::PgParam::text(did), pg::PgParam::i32(ver)};
            if (!db.scalar("SELECT 1 FROM public.v1_filter_dictionary_version WHERE dict_id = $1 AND version = $2", vp)) {
                throw BusinessError(Rejection::NotFound, "Target dictionary version not found.");
            }
            db.execute("UPDATE public.v1_filter_dictionary SET current_version = $2, updated_at = pg_catalog.clock_timestamp() WHERE id = $1", vp);
            (void)filter_engine().reload_from_db(db);
        });
        json::Object o;
        o.emplace_back("id", did);
        o.emplace_back("rolledBackTo", static_cast<std::int64_t>(ver));
        return aeds_json_resp(json::Value(std::move(o)));
    }, {RatePolicy::Command, true});

    // 4. Signed Token-Weight Anti-Spam Model (Status, Reload/Install, Rollback, Runtime Score, Replay Preview)
    router.add(Method::Get, "/api/binary/author/moderation/model/status", [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        auto snap = filter_engine().snapshot();
        json::Object o;
        o.emplace_back("modelId", snap->model_id);
        o.emplace_back("version", static_cast<std::int64_t>(snap->model_version));
        o.emplace_back("threshold", snap->threshold);
        o.emplace_back("bias", snap->bias);
        o.emplace_back("tokenCount", static_cast<std::int64_t>(snap->token_weights.size()));
        return aeds_json_resp(json::Value(std::move(o)));
    }, {RatePolicy::Query, true});

    router.add(Method::Post, "/api/binary/author/moderation/model/reload", [&runtime](const http::Request& req) {
        auto doc = decode_aeds_json_body(req);
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        (void)runtime.require_admin(conn.get(), req, false);
        std::shared_ptr<const CompiledFilterSnapshot> compiled;
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            if (doc.find("id") && doc.find("weights")) {
                std::string mid = std::string(doc.find("id")->as_str());
                std::int32_t ver = doc.find("version") ? static_cast<std::int32_t>(doc.find("version")->as_i64(1)) : 1;
                double thr = doc.find("threshold") ? doc.find("threshold")->as_f64(0.75) : 0.75;
                std::string wjson = json::stringify(*doc.find("weights"));
                std::string sig = doc.find("signatureHex") ? std::string(doc.find("signatureHex")->as_str()) : to_lower_hex(crypto::hmac_sha256(runtime.cursor_key, as_bytes(wjson)));
                db.execute("UPDATE public.v1_antispam_model SET active = false WHERE active");
                std::array<pg::PgParam, 5> mp = {
                    pg::PgParam::text(mid), pg::PgParam::i32(ver), pg::PgParam::text(std::to_string(thr)),
                    pg::PgParam::text(wjson), pg::PgParam::text(sig),
                };
                db.execute(
                    "INSERT INTO public.v1_antispam_model (id, version, threshold, weights_json, signature_hex, active) "
                    "VALUES ($1, $2, $3::double precision, $4, $5, true) "
                    "ON CONFLICT (id) DO UPDATE SET version = EXCLUDED.version, threshold = EXCLUDED.threshold, "
                    "weights_json = EXCLUDED.weights_json, signature_hex = EXCLUDED.signature_hex, active = true", mp);
            }
            compiled = filter_engine().reload_from_db(db);
        });
        json::Object o;
        o.emplace_back("reloaded", true);
        o.emplace_back("modelId", compiled->model_id);
        o.emplace_back("threshold", compiled->threshold);
        return aeds_json_resp(json::Value(std::move(o)));
    }, {RatePolicy::Command, true});

    router.add(Method::Post, "/api/binary/author/moderation/model/rollback", [&runtime](const http::Request& req) {
        auto doc = decode_aeds_json_body(req);
        std::string mid = doc.find("id") ? std::string(doc.find("id")->as_str()) : "";
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        (void)runtime.require_admin(conn.get(), req, false);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 1> p = {pg::PgParam::text(mid)};
            if (!db.scalar("SELECT 1 FROM public.v1_antispam_model WHERE id = $1", p)) {
                throw BusinessError(Rejection::NotFound, "Anti-spam model not found.");
            }
            db.execute("UPDATE public.v1_antispam_model SET active = false");
            db.execute("UPDATE public.v1_antispam_model SET active = true WHERE id = $1", p);
            (void)filter_engine().reload_from_db(db);
        });
        json::Object o;
        o.emplace_back("rolledBackTo", mid);
        return aeds_json_resp(json::Value(std::move(o)));
    }, {RatePolicy::Command, true});

    auto preview_score = [&runtime](const http::Request& req) {
        auto doc = decode_aeds_json_body(req);
        std::string text = doc.find("text") ? std::string(doc.find("text")->as_str()) : "";
        std::string region = doc.find("regionCode") ? std::string(doc.find("regionCode")->as_str()) : "";
        std::int32_t aid = doc.find("articleId") ? static_cast<std::int32_t>(doc.find("articleId")->as_i64(0)) : 0;
        bool is_anon = doc.find("anonymous") ? doc.find("anonymous")->as_bool(false) : false;

        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        auto dec = screen_comment_content(runtime, conn.get(), aid, region, text, is_anon);

        json::Array sens, ads;
        for (const auto& w : dec.matched_sensitive) sens.emplace_back(w);
        for (const auto& w : dec.matched_ad) ads.emplace_back(w);
        json::Object o;
        o.emplace_back("blocked", dec.blocked);
        o.emplace_back("requiresModeration", dec.requires_moderation);
        o.emplace_back("spamScore", dec.spam_score);
        o.emplace_back("reason", dec.reason);
        o.emplace_back("matchedSensitive", std::move(sens));
        o.emplace_back("matchedAd", std::move(ads));
        return aeds_json_resp(json::Value(std::move(o)));
    };
    router.add(Method::Post, "/api/binary/author/moderation/model/runtime", preview_score, {RatePolicy::Query, true});
    router.add(Method::Post, "/api/binary/author/moderation/replay/preview", preview_score, {RatePolicy::Query, true});

    // 5. Multi-Region Legal Policies, Groups, Templates, Effective Policy, Article/Thread/Anonymous Policies
    router.add(Method::Get, "/api/binary/author/moderation/policies", [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        auto rows = conn.get().query("SELECT region_code, comment_mode, require_pre_moderation, allow_anonymous, auto_block_keywords FROM public.v1_region_legal_policy ORDER BY region_code ASC");
        json::Array arr;
        for (const auto& r : rows.rows) {
            json::Object o;
            o.emplace_back("regionCode", r[0].as_str());
            o.emplace_back("commentMode", r[1].as_str());
            o.emplace_back("requirePreModeration", r[2].as_bool());
            o.emplace_back("allowAnonymous", r[3].as_bool());
            o.emplace_back("autoBlockKeywords", r[4].as_bool());
            arr.emplace_back(std::move(o));
        }
        json::Object out;
        out.emplace_back("policies", std::move(arr));
        return aeds_json_resp(json::Value(std::move(out)));
    }, {RatePolicy::Query, true});

    router.add(Method::Get, "/api/binary/author/moderation/regions", [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        auto rows = conn.get().query("SELECT region_code, comment_mode FROM public.v1_region_legal_policy ORDER BY region_code ASC");
        json::Array arr;
        for (const auto& r : rows.rows) {
            json::Object o;
            o.emplace_back("regionCode", r[0].as_str());
            o.emplace_back("commentMode", r[1].as_str());
            arr.emplace_back(std::move(o));
        }
        json::Object out;
        out.emplace_back("regions", std::move(arr));
        return aeds_json_resp(json::Value(std::move(out)));
    }, {RatePolicy::Query, true});

    router.add(Method::Get, "/api/binary/author/moderation/region-groups", [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        auto rows = conn.get().query("SELECT id, name, description FROM public.v1_region_policy_group ORDER BY id ASC");
        json::Array arr;
        for (const auto& r : rows.rows) {
            json::Object o;
            o.emplace_back("id", r[0].as_str());
            o.emplace_back("name", r[1].as_str());
            o.emplace_back("description", r[2].as_str());
            arr.emplace_back(std::move(o));
        }
        json::Object out;
        out.emplace_back("groups", std::move(arr));
        return aeds_json_resp(json::Value(std::move(out)));
    }, {RatePolicy::Query, true});

    router.add(Method::Get, "/api/binary/author/moderation/policy-templates", [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        auto rows = conn.get().query("SELECT id, name, policy_json FROM public.v1_region_policy_template ORDER BY id ASC");
        json::Array arr;
        for (const auto& r : rows.rows) {
            json::Object o;
            o.emplace_back("id", r[0].as_str());
            o.emplace_back("name", r[1].as_str());
            o.emplace_back("policyJson", r[2].as_str());
            arr.emplace_back(std::move(o));
        }
        json::Object out;
        out.emplace_back("templates", std::move(arr));
        return aeds_json_resp(json::Value(std::move(out)));
    }, {RatePolicy::Query, true});

    auto resolve_effective = [](pg::PgConnection& db, std::string_view rcode) {
        auto snap = filter_engine().snapshot();
        json::Object o;
        o.emplace_back("regionCode", std::string(rcode));
        std::string mode = snap->global_comments_enabled ? "moderated" : "disabled";
        bool pre_mod = snap->global_pre_moderation;
        bool allow_anon = snap->global_anonymous_enabled;
        bool auto_kw = true;
        std::array<pg::PgParam, 1> p = {pg::PgParam::text(rcode)};
        auto r = db.query("SELECT comment_mode, require_pre_moderation, allow_anonymous, auto_block_keywords FROM public.v1_region_legal_policy WHERE region_code = $1", p);
        if (!r.empty()) {
            mode = r[0][0].as_str();
            pre_mod = pre_mod || r[0][1].as_bool();
            allow_anon = allow_anon && r[0][2].as_bool();
            auto_kw = r[0][3].as_bool();
        }
        o.emplace_back("commentMode", mode);
        o.emplace_back("requirePreModeration", pre_mod);
        o.emplace_back("allowAnonymous", allow_anon);
        o.emplace_back("autoBlockKeywords", auto_kw);
        return json::Value(std::move(o));
    };

    router.add(Method::Get, "/api/binary/author/moderation/effective-policy/{regionCode}", [&runtime, resolve_effective](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        return aeds_json_resp(resolve_effective(conn.get(), req.route_param("regionCode").value_or("default")));
    }, {RatePolicy::Query, true});

    router.add(Method::Post, "/api/binary/author/moderation/effective-policy/preview", [&runtime, resolve_effective](const http::Request& req) {
        auto doc = decode_aeds_json_body(req);
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        std::string rcode = doc.find("regionCode") ? std::string(doc.find("regionCode")->as_str()) : "default";
        return aeds_json_resp(resolve_effective(conn.get(), rcode));
    }, {RatePolicy::Query, true});

    router.add(Method::Get, "/api/binary/author/moderation/anonymous-comment-policy", [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        auto snap = filter_engine().snapshot();
        json::Object o;
        o.emplace_back("enabled", snap->global_anonymous_enabled);
        o.emplace_back("requirePreModeration", snap->global_pre_moderation);
        return aeds_json_resp(json::Value(std::move(o)));
    }, {RatePolicy::Query, true});

    router.add(Method::Put, "/api/binary/author/moderation/anonymous-comment-policy", [&runtime](const http::Request& req) {
        auto doc = decode_aeds_json_body(req);
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        auto& eng = filter_engine();
        std::lock_guard lk(eng.mu);
        auto next = std::make_shared<CompiledFilterSnapshot>(*eng.current);
        if (auto* v = doc.find("enabled")) next->global_anonymous_enabled = v->as_bool(true);
        if (auto* v = doc.find("requirePreModeration")) next->global_pre_moderation = v->as_bool(true);
        eng.current = next;
        json::Object o;
        o.emplace_back("enabled", next->global_anonymous_enabled);
        o.emplace_back("requirePreModeration", next->global_pre_moderation);
        return aeds_json_resp(json::Value(std::move(o)));
    }, {RatePolicy::Command, true});

    router.add(Method::Get, "/api/binary/author/moderation/articles/{articleId:int}/comment-policy", [&runtime](const http::Request& req) {
        std::int32_t aid = req.route_i32("articleId").value_or(0);
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        std::array<pg::PgParam, 1> p = {pg::PgParam::i32(aid)};
        auto r = conn.get().query("SELECT comment_mode, allow_anonymous, require_pre_moderation, max_depth FROM public.v1_article_comment_policy WHERE article_id = $1", p);
        json::Object o;
        o.emplace_back("articleId", static_cast<std::int64_t>(aid));
        o.emplace_back("commentMode", r.empty() ? "open" : r[0][0].as_str());
        o.emplace_back("allowAnonymous", r.empty() ? true : r[0][1].as_bool());
        o.emplace_back("requirePreModeration", r.empty() ? true : r[0][2].as_bool());
        o.emplace_back("maxDepth", static_cast<std::int64_t>(r.empty() ? 32 : r[0][3].as_i32()));
        return aeds_json_resp(json::Value(std::move(o)));
    }, {RatePolicy::Query, true});

    router.add(Method::Put, "/api/binary/author/moderation/articles/{articleId:int}/comment-policy", [&runtime](const http::Request& req) {
        std::int32_t aid = req.route_i32("articleId").value_or(0);
        auto doc = decode_aeds_json_body(req);
        std::string mode = doc.find("commentMode") ? std::string(doc.find("commentMode")->as_str()) : "open";
        bool allow_anon = doc.find("allowAnonymous") ? doc.find("allowAnonymous")->as_bool(true) : true;
        bool pre_mod = doc.find("requirePreModeration") ? doc.find("requirePreModeration")->as_bool(true) : true;
        std::int32_t max_d = doc.find("maxDepth") ? static_cast<std::int32_t>(std::clamp<std::int64_t>(doc.find("maxDepth")->as_i64(32), 1, 64)) : 32;
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        (void)runtime.require_admin(conn.get(), req, false);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 5> p = {
                pg::PgParam::i32(aid), pg::PgParam::text(mode), pg::PgParam::boolean(allow_anon),
                pg::PgParam::boolean(pre_mod), pg::PgParam::i32(max_d),
            };
            db.execute(
                "INSERT INTO public.v1_article_comment_policy (article_id, comment_mode, allow_anonymous, require_pre_moderation, max_depth, updated_at) "
                "VALUES ($1, $2, $3, $4, $5, pg_catalog.clock_timestamp()) "
                "ON CONFLICT (article_id) DO UPDATE SET comment_mode = EXCLUDED.comment_mode, "
                "allow_anonymous = EXCLUDED.allow_anonymous, require_pre_moderation = EXCLUDED.require_pre_moderation, "
                "max_depth = EXCLUDED.max_depth, updated_at = EXCLUDED.updated_at", p);
        });
        json::Object o;
        o.emplace_back("articleId", static_cast<std::int64_t>(aid));
        o.emplace_back("commentMode", mode);
        o.emplace_back("updated", true);
        return aeds_json_resp(json::Value(std::move(o)));
    }, {RatePolicy::Command, true});

    router.add(Method::Put, "/api/binary/author/moderation/articles/{articleId:int}/comment-threads/{rootId:long}", [&runtime](const http::Request& req) {
        std::int32_t aid = req.route_i32("articleId").value_or(0);
        std::int64_t rid = 0;
        if (auto rsv = req.route_param("rootId")) std::from_chars(rsv->data(), rsv->data() + rsv->size(), rid);
        auto doc = decode_aeds_json_body(req);
        bool locked = doc.find("locked") ? doc.find("locked")->as_bool(false) : false;
        std::int32_t slow = doc.find("slowModeSeconds") ? static_cast<std::int32_t>(std::max<std::int64_t>(0, doc.find("slowModeSeconds")->as_i64(0))) : 0;
        std::string reason = doc.find("reason") ? std::string(doc.find("reason")->as_str()) : "";
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        (void)runtime.require_admin(conn.get(), req, false);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 5> p = {
                pg::PgParam::i32(aid), pg::PgParam::i64(rid), pg::PgParam::boolean(locked), pg::PgParam::i32(slow), pg::PgParam::text(reason),
            };
            db.execute(
                "INSERT INTO public.v1_thread_comment_policy (article_id, root_comment_id, locked, slow_mode_seconds, reason, updated_at) "
                "VALUES ($1, $2, $3, $4, $5, pg_catalog.clock_timestamp()) "
                "ON CONFLICT (article_id, root_comment_id) DO UPDATE SET locked = EXCLUDED.locked, "
                "slow_mode_seconds = EXCLUDED.slow_mode_seconds, reason = EXCLUDED.reason, updated_at = EXCLUDED.updated_at", p);
        });
        json::Object o;
        o.emplace_back("articleId", static_cast<std::int64_t>(aid));
        o.emplace_back("rootCommentId", rid);
        o.emplace_back("locked", locked);
        return aeds_json_resp(json::Value(std::move(o)));
    }, {RatePolicy::Command, true});
}

} // namespace fsus::server
