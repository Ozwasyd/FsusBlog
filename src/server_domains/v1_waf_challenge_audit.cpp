module fsus.server.domains;

import std;
import fsus.types;
import fsus.sys;
import fsus.crypto;
import fsus.v1_crypto;
import fsus.json;
import fsus.aeds;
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

[[nodiscard]] json::Value decode_aeds_json_body(const http::Request& req, std::size_t max_bytes = 65536) {
    if (req.body.empty()) return json::Value(json::Object{});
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

[[nodiscard]] bool icase_contains(std::string_view haystack, std::string_view needle_lower) noexcept {
    if (needle_lower.empty()) return true;
    if (needle_lower.size() > haystack.size()) return false;
    const std::size_t limit = haystack.size() - needle_lower.size();
    for (std::size_t i = 0; i <= limit; ++i) {
        bool match = true;
        for (std::size_t j = 0; j < needle_lower.size(); ++j) {
            char c = haystack[i + j];
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
            if (c != needle_lower[j]) { match = false; break; }
        }
        if (match) return true;
    }
    return false;
}

// =============================================================================
// 1. Compiled 64-Slot Replicated Lock-Free WAF Shield + Adaptive PoW Governor
// =============================================================================
struct WafRuleCompiled {
    std::string id;
    std::string name;
    int priority = 100;
    std::string action; // allow, log, challenge, rate_limit, block
    std::string path_prefix;
    std::string ua_contains;
    std::string method_filter;
};

struct WafCompiledSnapshot {
    std::int64_t generation = 1;
    bool enabled = true;
    bool block_spoofed_crawlers = true;
    int base_pow_difficulty = 16;
    int max_pow_difficulty = 22;
    int risk_block_threshold = 90;
    int risk_challenge_threshold = 60;
    bool perception_v2_enabled = true;

    IpCidrTable allow_cidrs;
    IpCidrTable block_cidrs;
    IpCidrTable challenge_cidrs;
    IpCidrTable verified_crawlers;
    std::vector<WafRuleCompiled> rules;
};

struct WafEngineState {
    std::mutex writer_mu; // ONLY acquired by rare admin WAF rule/option writes, NEVER on HTTP hot path!
    std::shared_ptr<const WafCompiledSnapshot> canonical_snap = std::make_shared<WafCompiledSnapshot>();
    WaitFreeStripedRcu<WafCompiledSnapshot> rcu_;
    std::atomic<bool> has_ip_or_rule_filters{false};
    std::atomic<bool> read_only_breaker{false};
    StripedCounter requests_inspected;
    StripedCounter requests_blocked;
    StripedCounter requests_challenged;
    StripedCounter crawler_spoofs_blocked;
    std::atomic<std::int64_t> window_start_ms{0};
    std::atomic<std::uint64_t> window_requests{0};

    WafEngineState() {
        publish_locked(canonical_snap);
    }

    // Strictly wait-free O(1) zero-refcount borrow guard (zero loops, zero spinlocks, zero CAS!)
    [[nodiscard]] WaitFreeStripedRcu<WafCompiledSnapshot>::ReadGuard read_guard() const noexcept {
        return rcu_.read_guard();
    }

    [[nodiscard]] std::shared_ptr<const WafCompiledSnapshot> current() const noexcept {
        return rcu_.load();
    }

    void publish_locked(std::shared_ptr<const WafCompiledSnapshot> next) noexcept {
        canonical_snap = next;
        const bool active_filters = next->enabled &&
            (next->block_cidrs.interval_count() > 0 || next->challenge_cidrs.interval_count() > 0 ||
             !next->rules.empty() || next->block_spoofed_crawlers);
        has_ip_or_rule_filters.store(active_filters, std::memory_order_release);
        rcu_.store(std::move(next));
    }

    int adaptive_pow_difficulty() {
        auto s = read_guard();
        if (!s) return 16;
        std::int64_t now = unix_ms_now();
        std::int64_t ws = window_start_ms.load(std::memory_order_relaxed);
        if (now - ws > 60000) {
            window_start_ms.store(now, std::memory_order_relaxed);
            window_requests.store(1, std::memory_order_relaxed);
            return s->base_pow_difficulty;
        }
        std::uint64_t reqs = window_requests.fetch_add(1, std::memory_order_relaxed);
        int extra = 0;
        if (reqs > 2000) extra = 4;
        else if (reqs > 1000) extra = 3;
        else if (reqs > 400) extra = 2;
        else if (reqs > 150) extra = 1;
        return std::clamp(s->base_pow_difficulty + extra, 12, s->max_pow_difficulty);
    }

    std::shared_ptr<const WafCompiledSnapshot> reload_from_db(pg::PgConnection& db) {
        std::lock_guard lk(writer_mu);
        auto prev = canonical_snap;
        auto next = std::make_shared<WafCompiledSnapshot>();
        next->generation = prev->generation + 1;
        next->enabled = prev->enabled;
        next->block_spoofed_crawlers = prev->block_spoofed_crawlers;
        next->base_pow_difficulty = prev->base_pow_difficulty;
        next->max_pow_difficulty = prev->max_pow_difficulty;
        next->risk_block_threshold = prev->risk_block_threshold;
        next->risk_challenge_threshold = prev->risk_challenge_threshold;
        next->perception_v2_enabled = prev->perception_v2_enabled;

        auto ips = db.query("SELECT cidr, list_kind FROM public.v1_waf_ip_list WHERE expires_at IS NULL OR expires_at > pg_catalog.clock_timestamp()");
        for (const auto& r : ips.rows) {
            std::string cidr = r[0].as_str();
            if (cidr.find('/') == std::string::npos) cidr += "/32";
            std::string kind = r[1].as_str();
            if (kind == "allow") (void)next->allow_cidrs.add_cidr_v4(cidr);
            else if (kind == "block") (void)next->block_cidrs.add_cidr_v4(cidr);
            else if (kind == "challenge") (void)next->challenge_cidrs.add_cidr_v4(cidr);
        }
        next->allow_cidrs.finalize();
        next->block_cidrs.finalize();
        next->challenge_cidrs.finalize();

        auto crawlers = db.query("SELECT cidr FROM public.v1_waf_crawler_cidr WHERE verified");
        for (const auto& r : crawlers.rows) (void)next->verified_crawlers.add_cidr_v4(r[0].as_str());
        next->verified_crawlers.finalize();

        auto rules = db.query("SELECT id, name, priority, action, match_json FROM public.v1_waf_rule WHERE enabled ORDER BY priority ASC, id ASC");
        for (const auto& r : rules.rows) {
            WafRuleCompiled rc;
            rc.id = r[0].as_str();
            rc.name = r[1].as_str();
            rc.priority = r[2].as_i32();
            rc.action = r[3].as_str();
            if (auto doc = json::parse(r[4].as_str()); doc && doc->is_object()) {
                if (auto* p = doc->find("pathPrefix")) rc.path_prefix = std::string(p->as_str());
                if (auto* u = doc->find("uaContains")) rc.ua_contains = to_ascii_lower(u->as_str());
                if (auto* m = doc->find("method")) rc.method_filter = to_ascii_lower(m->as_str());
            }
            next->rules.push_back(std::move(rc));
        }

        publish_locked(next);
        return next;
    }
};

WafEngineState& waf_engine() {
    static WafEngineState eng;
    return eng;
}

[[nodiscard]] bool is_waf_exempt_path(std::string_view p) noexcept {
    return p.starts_with("/health") || p.starts_with("/ready") ||
           p.starts_with("/api/binary/security/") || p.starts_with("/api/binary/admin/security/") ||
           p.starts_with("/api/v2/admin/identity/") || p.starts_with("/api/ops/") ||
           p == "/api/security/csp-report";
}

// Pure-std SVG + PCM WAV generators for Perception Challenges v2/v3
[[nodiscard]] std::string render_localization_svg(int target_x, int target_y, int radius, std::string_view label) {
    return std::format(
        "<svg xmlns='http://www.w3.org/2000/svg' width='320' height='180' viewBox='0 0 320 180'>"
        "<rect width='320' height='180' fill='#f8fafc'/>"
        "<line x1='0' y1='45' x2='320' y2='135' stroke='#e2e8f0' stroke-width='2'/>"
        "<circle cx='{}' cy='{}' r='{}' fill='#2563eb' opacity='0.85'/>"
        "<text x='12' y='22' font-family='sans-serif' font-size='13' fill='#0f172a'>Click target: {}</text>"
        "</svg>",
        target_x, target_y, radius, label);
}

[[nodiscard]] std::string render_character_svg(std::string_view code) {
    std::string out = "<svg xmlns='http://www.w3.org/2000/svg' width='200' height='64' viewBox='0 0 200 64'>"
                      "<rect width='200' height='64' fill='#f1f5f9'/>";
    for (std::size_t i = 0; i < code.size(); ++i) {
        int x = 22 + static_cast<int>(i) * 28;
        int y = 40 + ((i % 2 == 0) ? -4 : 5);
        int rot = (i % 2 == 0) ? -12 : 11;
        out += std::format(
            "<text x='{}' y='{}' transform='rotate({} {} {})' font-family='monospace' font-size='28' font-weight='bold' fill='#1e293b'>{}</text>",
            x, y, rot, x, y, code[i]);
    }
    out += "<path d='M8 32 Q100 10 192 38' stroke='#94a3b8' stroke-width='2' fill='none'/></svg>";
    return out;
}

[[nodiscard]] std::string render_audio_wav_b64(std::string_view code) {
    // 8kHz 8-bit mono PCM beep-encoded audio cue (pure-std WAV header + sine tones)
    constexpr std::uint32_t sr = 8000;
    const std::uint32_t samples_per_ch = 800; // 100ms per char
    const std::uint32_t total_samples = static_cast<std::uint32_t>(code.size()) * samples_per_ch;
    std::vector<std::uint8_t> wav(44 + total_samples, 0);
    auto put32 = [&](std::size_t off, std::uint32_t v) {
        wav[off] = v & 0xFF; wav[off + 1] = (v >> 8) & 0xFF; wav[off + 2] = (v >> 16) & 0xFF; wav[off + 3] = (v >> 24) & 0xFF;
    };
    auto put16 = [&](std::size_t off, std::uint16_t v) { wav[off] = v & 0xFF; wav[off + 1] = (v >> 8) & 0xFF; };
    std::memcpy(wav.data(), "RIFF", 4); put32(4, 36 + total_samples);
    std::memcpy(wav.data() + 8, "WAVEfmt ", 8); put32(16, 16); put16(20, 1); put16(22, 1);
    put32(24, sr); put32(28, sr); put16(32, 1); put16(34, 8);
    std::memcpy(wav.data() + 36, "data", 4); put32(40, total_samples);
    for (std::size_t ci = 0; ci < code.size(); ++ci) {
        double freq = 440.0 + static_cast<double>(static_cast<unsigned char>(code[ci]) % 26) * 24.0;
        for (std::uint32_t s = 0; s < samples_per_ch; ++s) {
            double v = 128.0 + 48.0 * std::sin(2.0 * 3.1415926535 * freq * static_cast<double>(s) / static_cast<double>(sr));
            wav[44 + ci * samples_per_ch + s] = static_cast<std::uint8_t>(std::clamp(v, 0.0, 255.0));
        }
    }
    return base64_encode(wav);
}

std::mutex g_audit_spill_mu;

} // namespace

void set_v1_read_only_circuit_breaker(bool enabled) noexcept {
    waf_engine().read_only_breaker.store(enabled, std::memory_order_release);
}

bool is_v1_read_only_circuit_breaker() noexcept {
    return waf_engine().read_only_breaker.load(std::memory_order_acquire);
}

std::optional<http::Response> evaluate_v1_waf_shield(const http::Request& req) {
    auto& eng = waf_engine();
    eng.requests_inspected.add();
    if (is_waf_exempt_path(req.path)) return std::nullopt;

    // 1. Global Read-Only Load Circuit-Breaker
    if (eng.read_only_breaker.load(std::memory_order_acquire) &&
        req.method != http::Method::Get && req.method != http::Method::Head) {
        eng.requests_blocked.add();
        if (req.path.starts_with("/api/")) {
            return http::Response::aeds_error(503, "READ_ONLY_CIRCUIT_BREAKER_ACTIVE", {}, req.trace_id);
        }
        return http::Response::text("Service temporarily in read-only protection mode.", 503);
    }

    if (!eng.has_ip_or_rule_filters.load(std::memory_order_acquire)) return std::nullopt;
    auto s = eng.read_guard();
    if (!s || !s->enabled) return std::nullopt;

    const bool has_ip_lists = (s->allow_cidrs.interval_count() > 0 || s->block_cidrs.interval_count() > 0 ||
                               s->challenge_cidrs.interval_count() > 0 || s->verified_crawlers.interval_count() > 0);
    std::optional<std::uint32_t> ip4 = has_ip_lists ? IpCidrTable::parse_ipv4(req.remote_ip) : std::nullopt;
    if (ip4 && s->allow_cidrs.contains_v4(*ip4)) return std::nullopt;

    auto make_action_resp = [&](std::string_view action, std::string_view rule_id) -> std::optional<http::Response> {
        if (action == "allow" || action == "log") return std::nullopt;
        if (action == "challenge") {
            eng.requests_challenged.add();
            auto r = req.path.starts_with("/api/")
                ? http::Response::aeds_error(428, "SECURITY_CHALLENGE_REQUIRED", {}, req.trace_id)
                : http::Response::text("Security challenge required.", 428);
            r.set_header("X-Fsus-Waf-Rule", rule_id);
            return r;
        }
        if (action == "rate_limit") {
            eng.requests_blocked.add();
            auto r = req.path.starts_with("/api/")
                ? http::Response::aeds_error(429, "WAF_RATE_LIMITED", {}, req.trace_id)
                : http::Response::text("Too many requests.", 429);
            r.set_header("Retry-After", "30");
            return r;
        }
        eng.requests_blocked.add();
        auto r = req.path.starts_with("/api/")
            ? http::Response::aeds_error(403, "WAF_BLOCKED", {}, req.trace_id)
            : http::Response::text("Access denied by WAF.", 403);
        r.set_header("X-Fsus-Waf-Rule", rule_id);
        return r;
    };

    if (ip4 && s->block_cidrs.contains_v4(*ip4)) return make_action_resp("block", "ip_blocklist");
    if (ip4 && s->challenge_cidrs.contains_v4(*ip4)) return make_action_resp("challenge", "ip_challengelist");

    // 2. Zero-alloc Verified Search-Engine Crawler Anti-Spoofing Check
    std::string_view ua = req.header("User-Agent").value_or("");
    if (s->block_spoofed_crawlers && !ua.empty()) {
        bool claims_crawler = icase_contains(ua, "googlebot") ||
                              icase_contains(ua, "bingbot") ||
                              icase_contains(ua, "baiduspider");
        if (claims_crawler) {
            if (!ip4) ip4 = IpCidrTable::parse_ipv4(req.remote_ip);
            if (ip4 && s->verified_crawlers.contains_v4(*ip4)) return std::nullopt; // verified crawler
            if (!req.peer_is_loopback || s->verified_crawlers.interval_count() > 0) {
                eng.crawler_spoofs_blocked.add();
                return make_action_resp("block", "spoofed_search_crawler");
            }
        }
    }

    // 3. Zero-alloc Priority-Ordered Custom WAF Rules
    if (s->rules.empty()) return std::nullopt;
    std::string_view meth_low = (req.method == http::Method::Get) ? "get"
        : (req.method == http::Method::Post) ? "post"
        : (req.method == http::Method::Put) ? "put"
        : (req.method == http::Method::Delete) ? "delete" : "other";
    for (const auto& rule : s->rules) {
        if (!rule.path_prefix.empty() && !req.path.starts_with(rule.path_prefix)) continue;
        if (!rule.ua_contains.empty() && !icase_contains(ua, rule.ua_contains)) continue;
        if (!rule.method_filter.empty() && rule.method_filter != meth_low) continue;
        return make_action_resp(rule.action, rule.id);
    }
    return std::nullopt;
}

void record_v1_audit_event(
    ServerRuntimeContext& runtime,
    pg::PgConnection* db_opt,
    std::string_view stream,
    std::string_view actor_id,
    std::string_view actor_role,
    std::string_view action,
    std::string_view target_type,
    std::string_view target_id,
    std::string_view outcome,
    std::string_view detail_json) {
    auto write_to = [&](pg::PgConnection& db) {
        // PostgreSQL holds this ordering fence until commit/rollback, including
        // when an append belongs to the caller's existing protected transaction.
        constexpr std::int32_t audit_lock_domain = 0x46535553;
        constexpr std::int32_t audit_lock_key = 0x41554454;
        const std::array lock_params = {pg::PgParam::i32(audit_lock_domain), pg::PgParam::i32(audit_lock_key)};
        (void)db.execute("SELECT pg_catalog.pg_advisory_xact_lock($1, $2)", lock_params);
        auto prev_r = db.scalar("SELECT entry_sha256 FROM public.v1_audit_log ORDER BY seq DESC LIMIT 1");
        std::array<std::uint8_t, 32> prev_sha{};
        if (prev_r) {
            auto pb = prev_r->as_bytes();
            if (pb.size() == 32) std::memcpy(prev_sha.data(), pb.data(), 32);
        }
        std::string canonical = std::format("fsus:audit:v1|{}|{}|{}|{}|{}|{}|{}|{}",
            stream, actor_id, actor_role, action, target_type, target_id, outcome, detail_json);
        crypto::Sha256 h;
        h.update(prev_sha);
        h.update(canonical);
        auto entry_sha = h.finalize();
        auto hmac = crypto::hmac_sha256(runtime.cursor_key, entry_sha);

        std::array<pg::PgParam, 11> p = {
            pg::PgParam::text(stream), pg::PgParam::text(actor_id), pg::PgParam::text(actor_role),
            pg::PgParam::text(action), pg::PgParam::text(target_type), pg::PgParam::text(target_id),
            pg::PgParam::text(outcome), pg::PgParam::text(detail_json),
            pg::PgParam::bytea(prev_sha), pg::PgParam::bytea(entry_sha), pg::PgParam::bytea(hmac),
        };
        db.execute(
            "INSERT INTO public.v1_audit_log "
            "(stream, actor_id, actor_role, action, target_type, target_id, outcome, detail_json, prev_sha256, entry_sha256, hmac_sha256) "
            "VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10, $11)", p);
    };

    try {
        if (db_opt) {
            if (db_opt->in_transaction()) {
                write_to(*db_opt);
            } else {
                runtime.lease.run_protected_on(*db_opt, write_to);
            }
        } else {
            auto conn = runtime.pool.acquire(pg::DbClass::Background);
            runtime.lease.run_protected_on(conn.get(), write_to);
        }
    } catch (...) {
        // Serialize only the file append, never database acquisition or a transaction.
        try {
            std::lock_guard lk(g_audit_spill_mu);
            if (!runtime.capabilities.data_dir.empty()) {
                std::ofstream ofs(runtime.capabilities.data_dir + "/audit-spill.jsonl", std::ios::app | std::ios::binary);
                if (ofs) {
                    json::Object o;
                    o.emplace_back("stream", std::string(stream));
                    o.emplace_back("actorId", std::string(actor_id));
                    o.emplace_back("action", std::string(action));
                    o.emplace_back("targetId", std::string(target_id));
                    o.emplace_back("outcome", std::string(outcome));
                    o.emplace_back("tsUtc", format_iso8601_utc(unix_ms_now()));
                    ofs << json::stringify(json::Value(std::move(o))) << "\n";
                }
            }
        } catch (...) {}
    }
}

void map_v1_waf_challenge_audit_endpoints(http::Router& router, ServerRuntimeContext& runtime) {
    using http::Method;
    using http::RatePolicy;

    // =========================================================================
    // A. 8-Provider Security Challenge Orchestrator (3 routes)
    // =========================================================================
    router.add(Method::Post, "/api/binary/security/challenge", [&runtime](const http::Request& req) {
        auto doc = decode_aeds_json_body(req);
        std::string provider = doc.find("provider") ? std::string(doc.find("provider")->as_str()) : "pow_sha256";
        std::string scope = doc.find("scope") ? std::string(doc.find("scope")->as_str()) : "default";
        std::string cid = to_lower_hex(crypto::random_bytes(16));
        std::string salt = to_lower_hex(crypto::random_bytes(16));
        const std::int64_t exp_ms = unix_ms_now() + 5 * 60 * 1000LL;
        int diff = waf_engine().adaptive_pow_difficulty();
        if (auto* d = doc.find("difficulty")) diff = static_cast<int>(std::clamp<std::int64_t>(d->as_i64(diff), 4, 24));

        json::Object cobj;
        cobj.emplace_back("challengeId", cid);
        cobj.emplace_back("provider", provider);
        cobj.emplace_back("scope", scope);
        cobj.emplace_back("salt", salt);
        cobj.emplace_back("expiresAtUtc", format_iso8601_utc(exp_ms));
        std::array<std::uint8_t, 32> ans_hash{};

        if (provider == "pow_sha256") {
            cobj.emplace_back("difficulty", static_cast<std::int64_t>(diff));
            ans_hash = crypto::Sha256::hash(salt);
        } else if (provider == "pospace_argon2id_v1") {
            int mem_kib = 32;
            int time_cost = 2;
            int bits = std::min(diff, 12);
            cobj.emplace_back("memoryKiB", static_cast<std::int64_t>(mem_kib));
            cobj.emplace_back("timeCost", static_cast<std::int64_t>(time_cost));
            cobj.emplace_back("parallelism", std::int64_t{1});
            cobj.emplace_back("difficultyBits", static_cast<std::int64_t>(bits));
            diff = bits;
            ans_hash = crypto::Sha256::hash("argon2id:" + salt);
        } else if (provider == "human_read_proof_v1") {
            cobj.emplace_back("minDwellMs", std::int64_t{800});
            cobj.emplace_back("minScrollRatio", 0.25);
            ans_hash = crypto::Sha256::hash("human-read:" + salt);
        } else if (provider == "passkey_step_up_v1" || provider == "admin_passkey_step_up_v1") {
            cobj.emplace_back("requiresWebAuthn", true);
            ans_hash = crypto::Sha256::hash(provider + ":" + salt);
        } else if (provider == "perception_localization_v2") {
            auto rnd = crypto::random_bytes(2);
            int tx = 60 + (rnd[0] % 200);
            int ty = 45 + (rnd[1] % 95);
            int rad = 22;
            cobj.emplace_back("svg", render_localization_svg(tx, ty, rad, "blue circle"));
            cobj.emplace_back("radius", static_cast<std::int64_t>(rad));
            // Store target coordinates in answer_hash? Store in challenge_json & hash canonical target
            cobj.emplace_back("_targetX", static_cast<std::int64_t>(tx));
            cobj.emplace_back("_targetY", static_cast<std::int64_t>(ty));
            ans_hash = crypto::Sha256::hash(std::format("{}:{}:{}", tx, ty, rad));
        } else if (provider == "perception_micro_interaction_v2") {
            auto rnd = crypto::random_bytes(1);
            int target_dx = 90 + (rnd[0] % 140);
            cobj.emplace_back("trackWidth", std::int64_t{280});
            cobj.emplace_back("targetOffsetPx", static_cast<std::int64_t>(target_dx));
            cobj.emplace_back("tolerancePx", std::int64_t{12});
            ans_hash = crypto::Sha256::hash(std::format("slide:{}", target_dx));
        } else if (provider == "perception_character_v3") {
            static constexpr std::string_view kAlpha = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789";
            auto rnd = crypto::random_bytes(5);
            std::string code;
            for (auto b : rnd) code.push_back(kAlpha[b % kAlpha.size()]);
            cobj.emplace_back("svg", render_character_svg(code));
            cobj.emplace_back("audioWavBase64", render_audio_wav_b64(code));
            ans_hash = crypto::Sha256::hash(to_ascii_lower(code));
        } else {
            throw BusinessError(Rejection::Invalid, "Unknown security challenge provider.");
        }

        std::string stored_json = json::stringify(json::Value(cobj));
        auto ip_h = crypto::Sha256::hash(req.remote_ip);
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 8> p = {
                pg::PgParam::text(cid), pg::PgParam::text(provider), pg::PgParam::text(scope),
                pg::PgParam::text(stored_json), pg::PgParam::bytea(ans_hash), pg::PgParam::i32(diff),
                pg::PgParam::bytea(ip_h), pg::PgParam::timestamptz_ms(exp_ms),
            };
            db.execute(
                "INSERT INTO public.v1_security_challenge "
                "(id, provider, scope, challenge_json, answer_hash, difficulty, status, ip_hash, expires_at) "
                "VALUES ($1, $2, $3, $4, $5, $6, 'pending', $7, $8)", p);
        });

        // Strip private _targetX/_targetY before returning to client
        json::Object client_obj;
        for (const auto& [k, v] : cobj) {
            if (!k.starts_with('_')) client_obj.emplace_back(k, v);
        }
        return aeds_json_resp(json::Value(std::move(client_obj)));
    }, {RatePolicy::Command});

    router.add(Method::Post, "/api/binary/security/challenge/verify", [&runtime](const http::Request& req) {
        auto doc = decode_aeds_json_body(req);
        std::string cid = doc.find("challengeId") ? std::string(doc.find("challengeId")->as_str()) : "";
        if (cid.empty()) throw BusinessError(Rejection::Invalid, "Missing challengeId.");

        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        std::string pass_token;
        std::string provider;

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 1> p = {pg::PgParam::text(cid)};
            auto rows = db.query(
                "SELECT provider, scope, challenge_json, answer_hash, difficulty, status "
                "FROM public.v1_security_challenge WHERE id = $1 AND expires_at > pg_catalog.clock_timestamp() FOR UPDATE", p);
            if (rows.empty() || rows[0][5].as_str() != "pending") {
                throw BusinessError(Rejection::Conflict, "Challenge expired, missing, or already consumed.");
            }
            provider = rows[0][0].as_str();
            std::string scope = rows[0][1].as_str();
            auto cdoc = json::parse(rows[0][2].as_str());
            auto ans_hash = rows[0][3].as_bytes();
            int diff = rows[0][4].as_i32();
            std::string salt = (cdoc && cdoc->find("salt")) ? std::string(cdoc->find("salt")->as_str()) : "";

            bool ok = false;
            if (provider == "pow_sha256") {
                std::string nonce = doc.find("nonce") ? std::string(doc.find("nonce")->as_str()) : "";
                auto h = crypto::Sha256::hash(salt + ":" + nonce);
                ok = crypto::verify_leading_zero_bits(h, static_cast<std::uint32_t>(diff));
            } else if (provider == "pospace_argon2id_v1") {
                std::string nonce = doc.find("nonce") ? std::string(doc.find("nonce")->as_str()) : "";
                v1_crypto::Argon2Params ap{.time_cost = 2, .memory_kib = 32, .parallelism = 1, .tag_len = 32};
                auto tag = v1_crypto::argon2id_hash(as_bytes(salt + ":" + nonce), as_bytes(salt), ap);
                std::array<std::uint8_t, 32> dig{};
                std::memcpy(dig.data(), tag.data(), 32);
                ok = crypto::verify_leading_zero_bits(dig, static_cast<std::uint32_t>(diff));
            } else if (provider == "human_read_proof_v1") {
                std::int64_t dwell = doc.find("dwellMs") ? doc.find("dwellMs")->as_i64(0) : 0;
                double scroll = doc.find("scrollRatio") ? doc.find("scrollRatio")->as_f64(0.0) : 0.0;
                ok = (dwell >= 800 && scroll >= 0.25);
            } else if (provider == "passkey_step_up_v1") {
                ok = runtime.optional_reader(db, req).has_value();
            } else if (provider == "admin_passkey_step_up_v1") {
                try { (void)runtime.require_admin(db, req, false); ok = true; } catch (...) { ok = false; }
            } else if (provider == "perception_localization_v2" && cdoc) {
                std::int64_t cx = doc.find("x") ? doc.find("x")->as_i64(-1000) : -1000;
                std::int64_t cy = doc.find("y") ? doc.find("y")->as_i64(-1000) : -1000;
                std::int64_t tx = cdoc->find("_targetX") ? cdoc->find("_targetX")->as_i64(0) : 0;
                std::int64_t ty = cdoc->find("_targetY") ? cdoc->find("_targetY")->as_i64(0) : 0;
                std::int64_t rad = cdoc->find("radius") ? cdoc->find("radius")->as_i64(22) : 22;
                std::int64_t dx = cx - tx, dy = cy - ty;
                ok = (dx * dx + dy * dy) <= (rad * rad);
            } else if (provider == "perception_micro_interaction_v2" && cdoc) {
                std::int64_t off = doc.find("offsetPx") ? doc.find("offsetPx")->as_i64(-999) : -999;
                std::int64_t dur = doc.find("durationMs") ? doc.find("durationMs")->as_i64(0) : 0;
                std::int64_t tgt = cdoc->find("targetOffsetPx") ? cdoc->find("targetOffsetPx")->as_i64(0) : 0;
                std::int64_t tol = cdoc->find("tolerancePx") ? cdoc->find("tolerancePx")->as_i64(12) : 12;
                ok = (std::abs(off - tgt) <= tol && dur >= 120);
            } else if (provider == "perception_character_v3") {
                std::string ans = doc.find("answer") ? to_ascii_lower(doc.find("answer")->as_str()) : "";
                auto h = crypto::Sha256::hash(ans);
                ok = crypto::fixed_time_equals(h, ans_hash);
            }

            if (!ok) throw BusinessError(Rejection::Unauthorized, "Security challenge solution rejected.");
            db.execute("UPDATE public.v1_security_challenge SET status = 'verified' WHERE id = $1", p);

            std::string tok_msg = std::format("chal-pass|{}|{}|{}|{}", cid, provider, scope, unix_ms_now() + 300000LL);
            pass_token = base64url_encode(as_bytes(tok_msg)) + "." + to_lower_hex(crypto::hmac_sha256(runtime.pow_hmac_key, as_bytes(tok_msg)));
        });

        json::Object o;
        o.emplace_back("verified", true);
        o.emplace_back("provider", provider);
        o.emplace_back("passToken", pass_token);
        return aeds_json_resp(json::Value(std::move(o)));
    }, {RatePolicy::Command});

    router.add(Method::Post, "/api/binary/security/challenge/cancel", [&runtime](const http::Request& req) {
        auto doc = decode_aeds_json_body(req);
        std::string cid = doc.find("challengeId") ? std::string(doc.find("challengeId")->as_str()) : "";
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 1> p = {pg::PgParam::text(cid)};
            db.execute("UPDATE public.v1_security_challenge SET status = 'cancelled' WHERE id = $1 AND status = 'pending'", p);
        });
        json::Object o;
        o.emplace_back("cancelled", true);
        o.emplace_back("challengeId", cid);
        return aeds_json_resp(json::Value(std::move(o)));
    }, {RatePolicy::Command});

    // CSP Violation Report Ingestion
    router.add(Method::Post, "/api/security/csp-report", [&runtime](const http::Request& req) {
        std::string detail(reinterpret_cast<const char*>(req.body.data()), std::min<std::size_t>(req.body.size(), 4096));
        try {
            auto conn = runtime.pool.acquire(pg::DbClass::Background);
            runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
                std::array<pg::PgParam, 2> p = {pg::PgParam::text(req.remote_ip), pg::PgParam::text(detail)};
                db.execute("INSERT INTO public.v1_waf_risk_event (ip_text, path, action, rule_id, score, detail_json) VALUES ($1, '/api/security/csp-report', 'log', 'csp_report', 5, $2)", p);
            });
        } catch (...) {}
        http::Response r;
        r.status = 204;
        r.content_type.clear();
        return r;
    }, {RatePolicy::Command});

    // =========================================================================
    // B. Admin Security / WAF / Anti-Crawler / PoW / Risk Control Endpoints
    // =========================================================================
    auto build_sec_overview = [](pg::PgConnection& db) {
        auto& eng = waf_engine();
        auto s = eng.current();
        auto rules_cnt = db.scalar("SELECT COUNT(*) FROM public.v1_waf_rule WHERE enabled")->as_i64(0);
        auto ip_cnt = db.scalar("SELECT COUNT(*) FROM public.v1_waf_ip_list")->as_i64(0);
        auto ev_cnt = db.scalar("SELECT COUNT(*) FROM public.v1_waf_risk_event")->as_i64(0);
        json::Object o;
        o.emplace_back("wafEnabled", s->enabled);
        o.emplace_back("readOnlyCircuitBreaker", is_v1_read_only_circuit_breaker());
        o.emplace_back("wafGeneration", s->generation);
        o.emplace_back("activeRules", rules_cnt);
        o.emplace_back("ipListEntries", ip_cnt);
        o.emplace_back("riskEvents", ev_cnt);
        o.emplace_back("requestsInspected", static_cast<std::int64_t>(eng.requests_inspected.sum()));
        o.emplace_back("requestsBlocked", static_cast<std::int64_t>(eng.requests_blocked.sum()));
        o.emplace_back("requestsChallenged", static_cast<std::int64_t>(eng.requests_challenged.sum()));
        o.emplace_back("crawlerSpoofsBlocked", static_cast<std::int64_t>(eng.crawler_spoofs_blocked.sum()));
        o.emplace_back("adaptivePowDifficulty", static_cast<std::int64_t>(eng.adaptive_pow_difficulty()));
        o.emplace_back("basePowDifficulty", static_cast<std::int64_t>(s->base_pow_difficulty));
        o.emplace_back("perceptionV2Enabled", s->perception_v2_enabled);
        return json::Value(std::move(o));
    };

    for (std::string_view p : {
             "/api/binary/admin/security/overview",
             "/api/binary/admin/security/policies/overview",
             "/api/binary/admin/security/challenges/overview",
             "/api/binary/admin/security/anti-crawler/overview",
             "/api/binary/admin/security/pow/overview",
             "/api/binary/admin/security/risk-control/overview",
             "/api/binary/admin/security/perception-v2/overview",
             "/api/binary/admin/security/risk/snapshots"}) {
        router.add(Method::Get, p, [&runtime, build_sec_overview](const http::Request& req) {
            auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
            (void)runtime.require_admin(conn.get(), req, false);
            return aeds_json_resp(build_sec_overview(conn.get()));
        }, {RatePolicy::Query, true});
    }

    auto get_opts = [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        auto s = waf_engine().current();
        json::Object o;
        o.emplace_back("enabled", s->enabled);
        o.emplace_back("blockSpoofedCrawlers", s->block_spoofed_crawlers);
        o.emplace_back("basePowDifficulty", static_cast<std::int64_t>(s->base_pow_difficulty));
        o.emplace_back("maxPowDifficulty", static_cast<std::int64_t>(s->max_pow_difficulty));
        o.emplace_back("riskBlockThreshold", static_cast<std::int64_t>(s->risk_block_threshold));
        o.emplace_back("riskChallengeThreshold", static_cast<std::int64_t>(s->risk_challenge_threshold));
        o.emplace_back("perceptionV2Enabled", s->perception_v2_enabled);
        o.emplace_back("readOnlyCircuitBreaker", is_v1_read_only_circuit_breaker());
        return aeds_json_resp(json::Value(std::move(o)));
    };
    auto put_opts = [&runtime](const http::Request& req) {
        auto doc = decode_aeds_json_body(req);
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        auto& eng = waf_engine();
        const auto generation = [&] {
            std::lock_guard lk(eng.writer_mu);
            auto next = std::make_shared<WafCompiledSnapshot>(*eng.canonical_snap);
            next->generation += 1;
            if (auto* v = doc.find("enabled")) next->enabled = v->as_bool(true);
            if (auto* v = doc.find("blockSpoofedCrawlers")) next->block_spoofed_crawlers = v->as_bool(true);
            if (auto* v = doc.find("basePowDifficulty")) next->base_pow_difficulty = static_cast<int>(std::clamp<std::int64_t>(v->as_i64(16), 8, 22));
            if (auto* v = doc.find("maxPowDifficulty")) next->max_pow_difficulty = static_cast<int>(std::clamp<std::int64_t>(v->as_i64(22), 12, 24));
            if (auto* v = doc.find("riskBlockThreshold")) next->risk_block_threshold = static_cast<int>(v->as_i64(90));
            if (auto* v = doc.find("riskChallengeThreshold")) next->risk_challenge_threshold = static_cast<int>(v->as_i64(60));
            if (auto* v = doc.find("perceptionV2Enabled")) next->perception_v2_enabled = v->as_bool(true);
            if (auto* v = doc.find("readOnlyCircuitBreaker")) set_v1_read_only_circuit_breaker(v->as_bool(false));
            eng.publish_locked(next);
            return next->generation;
        }();
        record_v1_audit_event(runtime, &conn.get(), "security", admin.handle_or_name, "admin", "waf.options.update", "waf", "global", "ok", json::stringify(doc));
        json::Object o;
        o.emplace_back("updated", true);
        o.emplace_back("generation", generation);
        return aeds_json_resp(json::Value(std::move(o)));
    };
    for (std::string_view p : {
             "/api/binary/admin/security/anti-crawler/options",
             "/api/binary/admin/security/pow/options",
             "/api/binary/admin/security/risk-control/options",
             "/api/binary/admin/security/perception-v2/options"}) {
        router.add(Method::Get, p, get_opts, {RatePolicy::Query, true});
        router.add(Method::Put, p, put_opts, {RatePolicy::Command, true});
    }
    for (std::string_view p : {
             "/api/binary/admin/security/anti-crawler/options/rollback",
             "/api/binary/admin/security/pow/options/rollback",
             "/api/binary/admin/security/risk-control/options/rollback",
             "/api/binary/admin/security/perception-v2/options/rollback"}) {
        router.add(Method::Post, p, [&runtime](const http::Request& req) {
            auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
            (void)runtime.require_admin(conn.get(), req, false);
            auto& eng = waf_engine();
            std::lock_guard lk(eng.writer_mu);
            auto next = std::make_shared<WafCompiledSnapshot>(*eng.canonical_snap);
            next->enabled = true; next->base_pow_difficulty = 16; next->max_pow_difficulty = 22; next->generation += 1;
            eng.publish_locked(next);
            set_v1_read_only_circuit_breaker(false);
            json::Object o; o.emplace_back("rolledBack", true); o.emplace_back("generation", next->generation);
            return aeds_json_resp(json::Value(std::move(o)));
        }, {RatePolicy::Command, true});
    }

    // WAF Custom Rules CRUD
    router.add(Method::Get, "/api/binary/admin/security/anti-crawler/rules", [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        auto rows = conn.get().query("SELECT id, name, priority, action, enabled, match_json, revision FROM public.v1_waf_rule ORDER BY priority ASC, id ASC");
        json::Array arr;
        for (const auto& r : rows.rows) {
            json::Object o;
            o.emplace_back("id", r[0].as_str()); o.emplace_back("name", r[1].as_str());
            o.emplace_back("priority", static_cast<std::int64_t>(r[2].as_i32())); o.emplace_back("action", r[3].as_str());
            o.emplace_back("enabled", r[4].as_bool()); o.emplace_back("matchJson", r[5].as_str());
            o.emplace_back("revision", static_cast<std::int64_t>(r[6].as_i32()));
            arr.emplace_back(std::move(o));
        }
        json::Object out; out.emplace_back("rules", std::move(arr));
        return aeds_json_resp(json::Value(std::move(out)));
    }, {RatePolicy::Query, true});

    auto upsert_rule = [&runtime](const http::Request& req, std::string forced_id) {
        auto doc = decode_aeds_json_body(req);
        std::string id = forced_id.empty() ? (doc.find("id") ? std::string(doc.find("id")->as_str()) : to_lower_hex(crypto::random_bytes(8))) : forced_id;
        std::string name = doc.find("name") ? std::string(doc.find("name")->as_str()) : id;
        std::int32_t prio = doc.find("priority") ? static_cast<std::int32_t>(doc.find("priority")->as_i64(100)) : 100;
        std::string action = doc.find("action") ? std::string(doc.find("action")->as_str()) : "block";
        bool enabled = doc.find("enabled") ? doc.find("enabled")->as_bool(true) : true;
        std::string match_json = doc.find("match") ? json::stringify(*doc.find("match")) : json::stringify(doc);

        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, false);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 6> p = {
                pg::PgParam::text(id), pg::PgParam::text(name), pg::PgParam::i32(prio),
                pg::PgParam::text(action), pg::PgParam::boolean(enabled), pg::PgParam::text(match_json),
            };
            auto rev = db.scalar(
                "INSERT INTO public.v1_waf_rule (id, name, priority, action, enabled, match_json, revision, updated_at) "
                "VALUES ($1, $2, $3, $4, $5, $6, 1, pg_catalog.clock_timestamp()) "
                "ON CONFLICT (id) DO UPDATE SET name = EXCLUDED.name, priority = EXCLUDED.priority, action = EXCLUDED.action, "
                "enabled = EXCLUDED.enabled, match_json = EXCLUDED.match_json, revision = public.v1_waf_rule.revision + 1, updated_at = EXCLUDED.updated_at "
                "RETURNING revision", p)->as_i32();
            std::array<pg::PgParam, 4> rp = {pg::PgParam::text(id), pg::PgParam::i32(rev), pg::PgParam::text(match_json), pg::PgParam::text(action)};
            db.execute("INSERT INTO public.v1_waf_rule_revision (rule_id, revision, match_json, action) VALUES ($1, $2, $3, $4)", rp);
            (void)waf_engine().reload_from_db(db);
            record_v1_audit_event(runtime, &db, "security", admin.handle_or_name, "admin", "waf.rule.upsert", "waf_rule", id, "ok", match_json);
        });
        json::Object o; o.emplace_back("id", id); o.emplace_back("action", action); o.emplace_back("saved", true);
        return aeds_json_resp(json::Value(std::move(o)));
    };
    router.add(Method::Post, "/api/binary/admin/security/anti-crawler/rules", [upsert_rule](const http::Request& req) { return upsert_rule(req, ""); }, {RatePolicy::Command, true});
    router.add(Method::Put, "/api/binary/admin/security/anti-crawler/rules/{id}", [upsert_rule](const http::Request& req) { return upsert_rule(req, std::string(req.route_param("id").value_or(""))); }, {RatePolicy::Command, true});
    router.add(Method::Delete, "/api/binary/admin/security/anti-crawler/rules/{id}", [&runtime](const http::Request& req) {
        std::string id = std::string(req.route_param("id").value_or(""));
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, false);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 1> p = {pg::PgParam::text(id)};
            db.execute("DELETE FROM public.v1_waf_rule WHERE id = $1", p);
            (void)waf_engine().reload_from_db(db);
            record_v1_audit_event(runtime, &db, "security", admin.handle_or_name, "admin", "waf.rule.delete", "waf_rule", id, "ok");
        });
        json::Object o; o.emplace_back("deleted", true); o.emplace_back("id", id);
        return aeds_json_resp(json::Value(std::move(o)));
    }, {RatePolicy::Command, true});

    // IP Allowlist & Blocklist CRUD
    auto list_ip_kind = [&runtime](const http::Request& req, std::string_view kind) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        std::array<pg::PgParam, 1> p = {pg::PgParam::text(kind)};
        auto rows = conn.get().query("SELECT cidr, reason FROM public.v1_waf_ip_list WHERE list_kind = $1 ORDER BY created_at DESC", p);
        json::Array arr;
        for (const auto& r : rows.rows) {
            json::Object o; o.emplace_back("id", r[0].as_str()); o.emplace_back("cidr", r[0].as_str()); o.emplace_back("reason", r[1].as_str());
            arr.emplace_back(std::move(o));
        }
        json::Object out; out.emplace_back("entries", std::move(arr));
        return aeds_json_resp(json::Value(std::move(out)));
    };
    auto add_ip_kind = [&runtime](const http::Request& req, std::string_view kind) {
        auto doc = decode_aeds_json_body(req);
        std::string cidr = doc.find("cidr") ? std::string(doc.find("cidr")->as_str()) : "";
        std::string reason = doc.find("reason") ? std::string(doc.find("reason")->as_str()) : "";
        if (cidr.empty()) throw BusinessError(Rejection::Invalid, "Missing cidr.");
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, false);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 3> p = {pg::PgParam::text(cidr), pg::PgParam::text(kind), pg::PgParam::text(reason)};
            db.execute("INSERT INTO public.v1_waf_ip_list (cidr, list_kind, reason) VALUES ($1, $2, $3) ON CONFLICT (cidr) DO UPDATE SET list_kind = EXCLUDED.list_kind, reason = EXCLUDED.reason", p);
            (void)waf_engine().reload_from_db(db);
            record_v1_audit_event(runtime, &db, "security", admin.handle_or_name, "admin", "waf.ip.upsert", "waf_ip", cidr, "ok");
        });
        json::Object o; o.emplace_back("cidr", cidr); o.emplace_back("listKind", std::string(kind)); o.emplace_back("saved", true);
        return aeds_json_resp(json::Value(std::move(o)));
    };
    auto del_ip_kind = [&runtime](const http::Request& req) {
        std::string cidr = std::string(req.route_param("id").value_or(""));
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        (void)runtime.require_admin(conn.get(), req, false);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 1> p = {pg::PgParam::text(cidr)};
            db.execute("DELETE FROM public.v1_waf_ip_list WHERE cidr = $1", p);
            (void)waf_engine().reload_from_db(db);
        });
        json::Object o; o.emplace_back("deleted", true); o.emplace_back("cidr", cidr);
        return aeds_json_resp(json::Value(std::move(o)));
    };
    router.add(Method::Get, "/api/binary/admin/security/anti-crawler/allowlist", [list_ip_kind](const http::Request& req) { return list_ip_kind(req, "allow"); }, {RatePolicy::Query, true});
    router.add(Method::Post, "/api/binary/admin/security/anti-crawler/allowlist", [add_ip_kind](const http::Request& req) { return add_ip_kind(req, "allow"); }, {RatePolicy::Command, true});
    router.add(Method::Delete, "/api/binary/admin/security/anti-crawler/allowlist/{id}", del_ip_kind, {RatePolicy::Command, true});
    router.add(Method::Get, "/api/binary/admin/security/anti-crawler/blocklist", [list_ip_kind](const http::Request& req) { return list_ip_kind(req, "block"); }, {RatePolicy::Query, true});
    router.add(Method::Post, "/api/binary/admin/security/anti-crawler/blocklist", [add_ip_kind](const http::Request& req) { return add_ip_kind(req, "block"); }, {RatePolicy::Command, true});
    router.add(Method::Delete, "/api/binary/admin/security/anti-crawler/blocklist/{id}", del_ip_kind, {RatePolicy::Command, true});

    // Verified Search-Crawler Ranges Sync & Status
    router.add(Method::Get, "/api/binary/admin/security/anti-crawler/crawler-ranges/status", [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        auto cnt = conn.get().scalar("SELECT COUNT(*) FROM public.v1_waf_crawler_cidr WHERE verified")->as_i64(0);
        json::Object o; o.emplace_back("verifiedCidrCount", cnt);
        return aeds_json_resp(json::Value(std::move(o)));
    }, {RatePolicy::Query, true});

    router.add(Method::Post, "/api/binary/admin/security/anti-crawler/crawler-ranges/sync", [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        (void)runtime.require_admin(conn.get(), req, false);
        // Official published IPv4 ranges for Googlebot & Bingbot
        static constexpr std::array<std::pair<std::string_view, std::string_view>, 5> kDefaults = {{
            {"googlebot", "66.249.64.0/19"}, {"googlebot", "64.233.160.0/19"},
            {"bingbot", "40.77.167.0/24"}, {"bingbot", "157.55.39.0/24"},
            {"applebot", "17.58.96.0/19"},
        }};
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            for (const auto& [prov, cidr] : kDefaults) {
                std::array<pg::PgParam, 2> p = {pg::PgParam::text(prov), pg::PgParam::text(cidr)};
                db.execute("INSERT INTO public.v1_waf_crawler_cidr (provider, cidr, verified, synced_at) VALUES ($1, $2, true, pg_catalog.clock_timestamp()) ON CONFLICT (provider, cidr) DO UPDATE SET synced_at = EXCLUDED.synced_at", p);
            }
            (void)waf_engine().reload_from_db(db);
        });
        json::Object o; o.emplace_back("synced", true); o.emplace_back("count", std::int64_t{5});
        return aeds_json_resp(json::Value(std::move(o)));
    }, {RatePolicy::Command, true});

    // Simulation & Risk Event Queries
    auto sim_handler = [&runtime](const http::Request& req) {
        auto doc = decode_aeds_json_body(req);
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        http::Request fake;
        fake.method = http::Method::Get;
        fake.path = doc.find("path") ? std::string(doc.find("path")->as_str()) : "/";
        fake.remote_ip = doc.find("ip") ? std::string(doc.find("ip")->as_str()) : "203.0.113.10";
        if (auto* ua = doc.find("userAgent")) fake.headers.push_back({"User-Agent", std::string(ua->as_str())});
        auto decision = evaluate_v1_waf_shield(fake);
        json::Object o;
        o.emplace_back("blocked", decision.has_value());
        o.emplace_back("status", static_cast<std::int64_t>(decision ? decision->status : 200));
        o.emplace_back("recommendedPowDifficulty", static_cast<std::int64_t>(waf_engine().adaptive_pow_difficulty()));
        return aeds_json_resp(json::Value(std::move(o)));
    };
    router.add(Method::Post, "/api/binary/admin/security/anti-crawler/simulate", sim_handler, {RatePolicy::Query, true});
    router.add(Method::Post, "/api/binary/admin/security/pow/simulate", sim_handler, {RatePolicy::Query, true});
    router.add(Method::Post, "/api/binary/admin/security/risk-control/simulate", sim_handler, {RatePolicy::Query, true});

    auto list_risk_events = [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        auto rows = conn.get().query("SELECT id, ip_text, path, action, COALESCE(rule_id, ''), score, occurred_at FROM public.v1_waf_risk_event ORDER BY id DESC LIMIT 100");
        json::Array arr;
        for (const auto& r : rows.rows) {
            json::Object o;
            o.emplace_back("id", r[0].as_i64()); o.emplace_back("ip", r[1].as_str()); o.emplace_back("path", r[2].as_str());
            o.emplace_back("action", r[3].as_str()); o.emplace_back("ruleId", r[4].as_str());
            o.emplace_back("score", static_cast<std::int64_t>(r[5].as_i32()));
            o.emplace_back("occurredAtUtc", format_iso8601_utc(r[6].as_unix_ms()));
            arr.emplace_back(std::move(o));
        }
        json::Object out; out.emplace_back("events", std::move(arr));
        return aeds_json_resp(json::Value(std::move(out)));
    };
    router.add(Method::Get, "/api/binary/admin/security/anti-crawler/events", list_risk_events, {RatePolicy::Query, true});
    router.add(Method::Get, "/api/binary/admin/security/anti-crawler/risk-events", list_risk_events, {RatePolicy::Query, true});
    router.add(Method::Get, "/api/binary/admin/security/pow/events", list_risk_events, {RatePolicy::Query, true});
    router.add(Method::Get, "/api/binary/admin/security/risk/events", list_risk_events, {RatePolicy::Query, true});

    router.add(Method::Post, "/api/binary/admin/security/risk/{dimension}/reset", [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        (void)runtime.require_admin(conn.get(), req, false);
        waf_engine().window_requests.store(0, std::memory_order_relaxed);
        json::Object o; o.emplace_back("reset", true); o.emplace_back("dimension", std::string(req.route_param("dimension").value_or("all")));
        return aeds_json_resp(json::Value(std::move(o)));
    }, {RatePolicy::Command, true});

    // =========================================================================
    // C. Tamper-Evident Hash-Chained + HMAC Audit Log Endpoints (6 routes)
    // =========================================================================
    router.add(Method::Get, "/api/binary/author/audit", [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        auto stream_q = req.query_bounded("stream", 32).value_or("");
        pg::PgResult rows;
        if (!stream_q.empty()) {
            std::array<pg::PgParam, 1> p = {pg::PgParam::text(stream_q)};
            rows = conn.get().query(
                "SELECT seq, stream, actor_id, actor_role, action, target_type, target_id, outcome, detail_json, "
                "       encode(entry_sha256, 'hex'), occurred_at FROM public.v1_audit_log WHERE stream = $1 ORDER BY seq DESC LIMIT 100", p);
        } else {
            rows = conn.get().query(
                "SELECT seq, stream, actor_id, actor_role, action, target_type, target_id, outcome, detail_json, "
                "       encode(entry_sha256, 'hex'), occurred_at FROM public.v1_audit_log ORDER BY seq DESC LIMIT 100");
        }
        json::Array arr;
        for (const auto& r : rows.rows) {
            json::Object o;
            o.emplace_back("seq", r[0].as_i64()); o.emplace_back("stream", r[1].as_str());
            o.emplace_back("actorId", r[2].as_str()); o.emplace_back("actorRole", r[3].as_str());
            o.emplace_back("action", r[4].as_str()); o.emplace_back("targetType", r[5].as_str());
            o.emplace_back("targetId", r[6].as_str()); o.emplace_back("outcome", r[7].as_str());
            o.emplace_back("detailJson", r[8].as_str()); o.emplace_back("entrySha256", r[9].as_str());
            o.emplace_back("occurredAtUtc", format_iso8601_utc(r[10].as_unix_ms()));
            arr.emplace_back(std::move(o));
        }
        json::Object out; out.emplace_back("entries", std::move(arr));
        return aeds_json_resp(json::Value(std::move(out)));
    }, {RatePolicy::Query, true});

    router.add(Method::Get, "/api/binary/author/audit/summary", [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        auto total = conn.get().scalar("SELECT COUNT(*) FROM public.v1_audit_log")->as_i64(0);
        auto tip = conn.get().query("SELECT seq, encode(entry_sha256, 'hex') FROM public.v1_audit_log ORDER BY seq DESC LIMIT 1");
        auto cp = conn.get().query("SELECT id, seq_to, encode(tip_sha256, 'hex') FROM public.v1_audit_checkpoint ORDER BY id DESC LIMIT 1");
        json::Object o;
        o.emplace_back("totalEntries", total);
        o.emplace_back("latestSeq", tip.empty() ? std::int64_t{0} : tip[0][0].as_i64());
        o.emplace_back("tipSha256", tip.empty() ? "" : tip[0][1].as_str());
        o.emplace_back("latestCheckpointId", cp.empty() ? std::int64_t{0} : cp[0][0].as_i64());
        return aeds_json_resp(json::Value(std::move(o)));
    }, {RatePolicy::Query, true});

    router.add(Method::Get, "/api/binary/author/audit/{id:long}", [&runtime](const http::Request& req) {
        std::int64_t seq = 0;
        if (auto sv = req.route_param("id")) std::from_chars(sv->data(), sv->data() + sv->size(), seq);
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        std::array<pg::PgParam, 1> p = {pg::PgParam::i64(seq)};
        auto r = conn.get().query(
            "SELECT seq, stream, actor_id, actor_role, action, target_type, target_id, outcome, detail_json, "
            "       encode(prev_sha256, 'hex'), encode(entry_sha256, 'hex'), encode(hmac_sha256, 'hex'), occurred_at "
            "FROM public.v1_audit_log WHERE seq = $1", p);
        if (r.empty()) throw BusinessError(Rejection::NotFound, "Audit log entry not found.");
        json::Object o;
        o.emplace_back("seq", r[0][0].as_i64()); o.emplace_back("stream", r[0][1].as_str());
        o.emplace_back("actorId", r[0][2].as_str()); o.emplace_back("actorRole", r[0][3].as_str());
        o.emplace_back("action", r[0][4].as_str()); o.emplace_back("targetType", r[0][5].as_str());
        o.emplace_back("targetId", r[0][6].as_str()); o.emplace_back("outcome", r[0][7].as_str());
        o.emplace_back("detailJson", r[0][8].as_str()); o.emplace_back("prevSha256", r[0][9].as_str());
        o.emplace_back("entrySha256", r[0][10].as_str()); o.emplace_back("hmacSha256", r[0][11].as_str());
        o.emplace_back("occurredAtUtc", format_iso8601_utc(r[0][12].as_unix_ms()));
        return aeds_json_resp(json::Value(std::move(o)));
    }, {RatePolicy::Query, true});

    router.add(Method::Get, "/api/binary/author/audit/{id:long}/verify", [&runtime](const http::Request& req) {
        std::int64_t target_seq = 0;
        if (auto sv = req.route_param("id")) std::from_chars(sv->data(), sv->data() + sv->size(), target_seq);
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        std::array<pg::PgParam, 1> p = {pg::PgParam::i64(target_seq)};
        auto rows = conn.get().query(
            "SELECT seq, stream, actor_id, actor_role, action, target_type, target_id, outcome, detail_json, "
            "       prev_sha256, entry_sha256, hmac_sha256 FROM public.v1_audit_log WHERE seq <= $1 ORDER BY seq ASC", p);
        if (rows.empty()) throw BusinessError(Rejection::NotFound, "Audit log entry not found.");
        std::array<std::uint8_t, 32> expected_prev{};
        bool chain_ok = true;
        bool hmac_ok = true;
        std::int64_t broken_at = 0;

        for (const auto& r : rows.rows) {
            auto prev = r[9].as_bytes();
            auto ent = r[10].as_bytes();
            auto mac = r[11].as_bytes();
            if (!crypto::fixed_time_equals(prev, expected_prev)) { chain_ok = false; broken_at = r[0].as_i64(); break; }
            std::string canonical = std::format("fsus:audit:v1|{}|{}|{}|{}|{}|{}|{}|{}",
                r[1].as_str(), r[2].as_str(), r[3].as_str(), r[4].as_str(),
                r[5].as_str(), r[6].as_str(), r[7].as_str(), r[8].as_str());
            crypto::Sha256 h; h.update(prev); h.update(canonical);
            auto calc = h.finalize();
            if (!crypto::fixed_time_equals(calc, ent)) { chain_ok = false; broken_at = r[0].as_i64(); break; }
            auto calc_mac = crypto::hmac_sha256(runtime.cursor_key, calc);
            if (!crypto::fixed_time_equals(calc_mac, mac)) hmac_ok = false;
            std::memcpy(expected_prev.data(), ent.data(), 32);
        }

        json::Object o;
        o.emplace_back("verified", chain_ok && hmac_ok);
        o.emplace_back("chainValid", chain_ok);
        o.emplace_back("hmacValid", hmac_ok);
        o.emplace_back("checkedCount", static_cast<std::int64_t>(rows.row_count()));
        o.emplace_back("brokenAtSeq", broken_at);
        o.emplace_back("tipSha256", to_lower_hex(expected_prev));
        return aeds_json_resp(json::Value(std::move(o)));
    }, {RatePolicy::Query, true});

    router.add(Method::Post, "/api/binary/author/audit/checkpoint", [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        (void)runtime.require_admin(conn.get(), req, false);
        std::int64_t cp_id = 0, seq_to = 0;
        std::string tip_hex;
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            auto tip = db.query("SELECT seq, entry_sha256 FROM public.v1_audit_log ORDER BY seq DESC LIMIT 1");
            if (tip.empty()) throw BusinessError(Rejection::Conflict, "No audit entries to checkpoint.");
            seq_to = tip[0][0].as_i64();
            auto tip_b = tip[0][1].as_bytes();
            tip_hex = to_lower_hex(tip_b);
            auto prev_to = db.scalar("SELECT COALESCE(MAX(seq_to), 0) FROM public.v1_audit_checkpoint")->as_i64(0);
            std::string sig_hex = to_lower_hex(crypto::hmac_sha256(runtime.cursor_key, tip_b));
            std::string kid = runtime.capabilities.current_signing_key_id.empty() ? "hmac-v1" : runtime.capabilities.current_signing_key_id;
            std::array<pg::PgParam, 5> ip = {
                pg::PgParam::i64(prev_to), pg::PgParam::i64(seq_to), pg::PgParam::bytea(tip_b),
                pg::PgParam::text(sig_hex), pg::PgParam::text(kid),
            };
            cp_id = db.scalar(
                "INSERT INTO public.v1_audit_checkpoint (seq_from, seq_to, tip_sha256, signature_hex, key_id) "
                "VALUES ($1, $2, $3, $4, $5) RETURNING id", ip)->as_i64();
        });
        json::Object o;
        o.emplace_back("checkpointId", cp_id); o.emplace_back("seqTo", seq_to); o.emplace_back("tipSha256", tip_hex);
        return aeds_json_resp(json::Value(std::move(o)));
    }, {RatePolicy::Command, true});
}

} // namespace fsus::server
