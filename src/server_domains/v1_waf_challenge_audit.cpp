module fsus.server.domains;

import std;
import fsus.types;
import fsus.sys;
import fsus.crypto;
import fsus.pqc;
import fsus.keystore;
import fsus.v1_crypto;
import fsus.json;
import fsus.aeds;
import fsus.pg;
import fsus.http;
import fsus.server.context;

namespace fsus::server {

namespace {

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

[[nodiscard]] bool icase_prefix_eq(const char* p, std::string_view lower_lit) noexcept {
    for (std::size_t j = 0; j < lower_lit.size(); ++j) {
        unsigned char c = static_cast<unsigned char>(p[j]);
        if (c >= 'A' && c <= 'Z') c = static_cast<unsigned char>(c + 32u);
        if (static_cast<char>(c) != lower_lit[j]) return false;
    }
    return true;
}

// Single-pass SWAR-accelerated scan for "googlebot", "bingbot", or "baiduspider"
// (skips 8 bytes per cycle on normal User-Agent headers with zero false negatives).
[[nodiscard]] bool ua_claims_search_crawler(std::string_view ua) noexcept {
    const std::size_t n = ua.size();
    if (n < 7) return false;
    const char* const p = ua.data();
    const std::size_t limit = n - 6; // valid start indices are [0, limit)
    std::size_t i = 0;
    auto check_at = [&](std::size_t idx) noexcept -> bool {
        const char ch = p[idx];
        if (ch == 'b' || ch == 'B') {
            if (icase_prefix_eq(p + idx + 1, "ingbot")) return true;
            if (idx + 11 <= n && icase_prefix_eq(p + idx + 1, "aiduspider")) return true;
        } else if (ch == 'g' || ch == 'G') {
            if (idx + 9 <= n && icase_prefix_eq(p + idx + 1, "ooglebot")) return true;
        }
        return false;
    };
    if constexpr (std::endian::native == std::endian::little) {
        constexpr std::uint64_t kOnes = 0x0101010101010101ULL;
        constexpr std::uint64_t kHigh = 0x8080808080808080ULL;
        constexpr std::uint64_t kLowBit = 0x2020202020202020ULL;
        constexpr std::uint64_t kB = 0x6262626262626262ULL;
        constexpr std::uint64_t kG = 0x6767676767676767ULL;
        while (i + 8 <= limit) {
            std::uint64_t w;
            std::memcpy(&w, p + i, 8);
            const std::uint64_t lw = w | kLowBit;
            const std::uint64_t xb = lw ^ kB;
            const std::uint64_t xg = lw ^ kG;
            std::uint64_t mask = (((xb - kOnes) & ~xb) | ((xg - kOnes) & ~xg)) & kHigh;
            while (mask != 0) {
                const std::size_t off = static_cast<std::size_t>(std::countr_zero(mask)) >> 3;
                if (check_at(i + off)) [[unlikely]] return true;
                mask &= (mask - 1);
            }
            i += 8;
        }
    }
    for (; i < limit; ++i) {
        if (check_at(i)) [[unlikely]] return true;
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
    FlatAcAutomaton ua_rules_ac;
    bool has_ua_ac = false;
};

struct SecurityRetention {
    std::atomic<std::int64_t> last_success_ms{}, last_failure_ms{}, failures{}, runs{};
    std::atomic<std::int64_t> challenges_removed{}, events_removed{}, challenge_rejections{}, event_rejections{};
    std::atomic<std::int64_t> next_csp_ms{}, csp_sampled_out{}, csp_failures{};
};

struct WafEngineState {
    SecurityRetention retention;
    static constexpr std::uint8_t kModeReadOnly = 1u << 0;
    static constexpr std::uint8_t kModeIpOrRules = 1u << 1;
    static constexpr std::uint8_t kModeCrawlerSpoof = 1u << 2;

    std::mutex writer_mu; // ONLY acquired by rare admin WAF rule/option writes, NEVER on HTTP hot path!
    std::shared_ptr<const WafCompiledSnapshot> canonical_snap = std::make_shared<WafCompiledSnapshot>();
    WaitFreeStripedRcu<WafCompiledSnapshot> rcu_;
    alignas(kCacheLine) std::atomic<std::uint8_t> fast_mode{0};
    StripedCounter requests_inspected;
    StripedCounter requests_blocked;
    StripedCounter requests_challenged;
    StripedCounter crawler_spoofs_blocked;
    alignas(kCacheLine) std::atomic<std::int64_t> window_start_ms{0};
    alignas(kCacheLine) std::atomic<std::uint64_t> window_baseline{0};
    StripedCounter window_requests;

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
        std::uint8_t snap_bits = 0;
        if (next->enabled) {
            if (next->block_cidrs.interval_count() > 0 || next->challenge_cidrs.interval_count() > 0 ||
                !next->rules.empty()) {
                snap_bits |= kModeIpOrRules;
            }
            if (next->block_spoofed_crawlers) {
                snap_bits |= kModeCrawlerSpoof;
            }
        }
        rcu_.store(std::move(next));
        std::uint8_t cur = fast_mode.load(std::memory_order_relaxed);
        while (!fast_mode.compare_exchange_weak(
            cur, static_cast<std::uint8_t>((cur & kModeReadOnly) | snap_bits),
            std::memory_order_release, std::memory_order_relaxed)) {}
    }

    int adaptive_pow_difficulty() {
        auto s = read_guard();
        if (!s) return 16;
        const std::int64_t now = unix_ms_now();
        std::int64_t ws = window_start_ms.load(std::memory_order_relaxed);
        window_requests.add();
        const std::uint64_t total = window_requests.sum();
        if (now - ws > 60000) {
            if (window_start_ms.compare_exchange_strong(ws, now, std::memory_order_acq_rel, std::memory_order_relaxed)) {
                window_baseline.store(total, std::memory_order_release);
                return s->base_pow_difficulty;
            }
        }
        const std::uint64_t base = window_baseline.load(std::memory_order_acquire);
        const std::uint64_t reqs = (total >= base) ? (total - base) : 0;
        int extra = 0;
        if (reqs > 2000) extra = 4;
        else if (reqs > 1000) extra = 3;
        else if (reqs > 400) extra = 2;
        else if (reqs > 150) extra = 1;
        return std::clamp(s->base_pow_difficulty + extra, 12, s->max_pow_difficulty);
    }

    std::shared_ptr<const WafCompiledSnapshot> reload_from_db(pg::PgConnection& db) {
        // Fetch and compile all 3 WAF tables in ONE pipelined RTT outside writer_mu!
        auto next = std::make_shared<WafCompiledSnapshot>();
        const std::array<pg::PgPipelineItem, 3> pipe = {{
            {
                "SELECT cidr, list_kind FROM public.v1_waf_ip_list WHERE expires_at IS NULL OR expires_at > pg_catalog.clock_timestamp()",
                {},
                [&](const pg::PgRowView& rv) {
                    std::string cidr = rv.as_str(0);
                    if (cidr.find('/') == std::string::npos) cidr += "/32";
                    std::string kind = rv.as_str(1);
                    if (kind == "allow") (void)next->allow_cidrs.add_cidr_v4(cidr);
                    else if (kind == "block") (void)next->block_cidrs.add_cidr_v4(cidr);
                    else if (kind == "challenge") (void)next->challenge_cidrs.add_cidr_v4(cidr);
                },
                false,
            },
            {
                "SELECT cidr FROM public.v1_waf_crawler_cidr WHERE verified",
                {},
                [&](const pg::PgRowView& rv) {
                    (void)next->verified_crawlers.add_cidr_v4(rv.as_str(0));
                },
                false,
            },
            {
                "SELECT id, name, priority, action, match_json FROM public.v1_waf_rule WHERE enabled ORDER BY priority ASC, id ASC",
                {},
                [&](const pg::PgRowView& rv) {
                    WafRuleCompiled rc;
                    rc.id = rv.as_str(0);
                    rc.name = rv.as_str(1);
                    rc.priority = rv.as_i32(2);
                    rc.action = rv.as_str(3);
                    if (auto doc = json::parse(rv.as_str(4)); doc && doc->is_object()) {
                        if (auto* p = doc->find("pathPrefix")) rc.path_prefix = std::string(p->as_str());
                        if (auto* u = doc->find("uaContains")) rc.ua_contains = to_ascii_lower(u->as_str());
                        if (auto* m = doc->find("method")) rc.method_filter = to_ascii_lower(m->as_str());
                    }
                    next->rules.push_back(std::move(rc));
                },
                false,
            },
        }};
        (void)db.execute_pipeline(pipe);
        next->allow_cidrs.finalize();
        next->block_cidrs.finalize();
        next->challenge_cidrs.finalize();
        next->verified_crawlers.finalize();
        std::vector<std::string_view> ua_pats;
        ua_pats.reserve(next->rules.size());
        for (const auto& r : next->rules) {
            if (!r.ua_contains.empty()) ua_pats.push_back(r.ua_contains);
        }
        if (!ua_pats.empty()) {
            next->ua_rules_ac.build(ua_pats, /*ascii_case_insensitive=*/true);
            next->has_ua_ac = true;
        }

        std::lock_guard lk(writer_mu);
        auto prev = canonical_snap;
        next->generation = prev->generation + 1;
        next->enabled = prev->enabled;
        next->block_spoofed_crawlers = prev->block_spoofed_crawlers;
        next->base_pow_difficulty = prev->base_pow_difficulty;
        next->max_pow_difficulty = prev->max_pow_difficulty;
        next->risk_block_threshold = prev->risk_block_threshold;
        next->risk_challenge_threshold = prev->risk_challenge_threshold;
        next->perception_v2_enabled = prev->perception_v2_enabled;
        publish_locked(next);
        return next;
    }
};

WafEngineState& waf_engine() {
    static WafEngineState eng;
    return eng;
}

[[nodiscard]] inline bool is_waf_exempt_path(std::string_view p) noexcept {
    if (p.size() < 6 || p[0] != '/') return false;
    switch (p[1]) {
        case 'h': return p.starts_with("/health");
        case 'r': return p.starts_with("/ready");
        case 'a':
            if (p.size() < 9 || p[2] != 'p' || p[3] != 'i' || p[4] != '/') return false;
            switch (p[5]) {
                case 'b':
                    if (p.size() < 21) return false;
                    return p.starts_with("/api/binary/security/") || p.starts_with("/api/binary/admin/security/");
                case 'v': return p.starts_with("/api/v2/admin/identity/");
                case 'o': return p.starts_with("/api/ops/");
                case 's': return p == "/api/security/csp-report";
                default: return false;
            }
        default: return false;
    }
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
    if (enabled) {
        waf_engine().fast_mode.fetch_or(WafEngineState::kModeReadOnly, std::memory_order_release);
    } else {
        waf_engine().fast_mode.fetch_and(static_cast<std::uint8_t>(~WafEngineState::kModeReadOnly), std::memory_order_release);
    }
}

bool is_v1_read_only_circuit_breaker() noexcept {
    return (waf_engine().fast_mode.load(std::memory_order_acquire) & WafEngineState::kModeReadOnly) != 0;
}

namespace {

template <bool EmitResponse, bool CountRequest = true>
auto evaluate_waf_path(const http::Request& req, std::string_view path, std::int8_t known_crawler = -1)
    -> std::conditional_t<EmitResponse, std::optional<http::Response>, bool> {
    using Result = std::conditional_t<EmitResponse, std::optional<http::Response>, bool>;
    auto& eng = waf_engine();
    if constexpr (EmitResponse && CountRequest) eng.requests_inspected.add();

    // Single atomic load covers circuit breaker + IP/rule filters + crawler anti-spoof!
    const std::uint8_t mode = eng.fast_mode.load(std::memory_order_acquire);
    if (mode == 0) [[likely]] return {};
    if (is_waf_exempt_path(path)) return {};

    // 1. Global Read-Only Load Circuit-Breaker
    if ((mode & WafEngineState::kModeReadOnly) != 0 &&
        req.method != http::Method::Get && req.method != http::Method::Head) {
        if constexpr (EmitResponse) {
            eng.requests_blocked.add();
            if (path.starts_with("/api/")) {
                return http::Response::aeds_error(503, "READ_ONLY_CIRCUIT_BREAKER_ACTIVE", {}, req.trace_id);
            }
            return http::Response::text("Service temporarily in read-only protection mode.", 503);
        } else {
            return true;
        }
    }

    const std::uint8_t filter_bits = static_cast<std::uint8_t>(mode & (WafEngineState::kModeIpOrRules | WafEngineState::kModeCrawlerSpoof));
    if (filter_bits == 0) return {};

    // Zero-RCU fast path: when no IP lists or custom rules are active, only crawler anti-spoof applies.
    // Non-crawler requests bypass the WaitFreeStripedRcu guard entirely with 100% identical security semantics!
    std::string_view ua = req.header("User-Agent").value_or("");
    auto is_crawler_ua = [&]() noexcept -> bool {
        if (known_crawler < 0) known_crawler = (!ua.empty() && ua_claims_search_crawler(ua)) ? 1 : 0;
        return known_crawler != 0;
    };
    if (filter_bits == WafEngineState::kModeCrawlerSpoof) [[likely]] {
        if (!is_crawler_ua()) [[likely]] {
            return {};
        }
    }

    auto s = eng.read_guard();
    if (!s || !s->enabled) return {};

    const bool has_ip_lists = (s->allow_cidrs.interval_count() > 0 || s->block_cidrs.interval_count() > 0 ||
                               s->challenge_cidrs.interval_count() > 0 || s->verified_crawlers.interval_count() > 0);
    std::optional<std::uint32_t> ip4 = has_ip_lists
        ? (req.has_remote_ipv4 ? std::optional<std::uint32_t>(req.remote_ipv4) : IpCidrTable::parse_ipv4(req.remote_ip))
        : std::nullopt;
    if (ip4 && s->allow_cidrs.contains_v4(*ip4)) return {};

    auto make_action_resp = [&](std::string_view action, std::string_view rule_id) -> Result {
        if (action == "allow" || action == "log") return {};
        if constexpr (EmitResponse) {
            if (action == "challenge") {
                eng.requests_challenged.add();
                auto r = path.starts_with("/api/")
                    ? http::Response::aeds_error(428, "SECURITY_CHALLENGE_REQUIRED", {}, req.trace_id)
                    : http::Response::text("Security challenge required.", 428);
                r.set_header("X-Fsus-Waf-Rule", rule_id);
                return r;
            }
            eng.requests_blocked.add();
            if (action == "rate_limit") {
                auto r = path.starts_with("/api/")
                    ? http::Response::aeds_error(429, "WAF_RATE_LIMITED", {}, req.trace_id)
                    : http::Response::text("Too many requests.", 429);
                r.set_header("Retry-After", "30");
                return r;
            }
            auto r = path.starts_with("/api/")
                ? http::Response::aeds_error(403, "WAF_BLOCKED", {}, req.trace_id)
                : http::Response::text("Access denied by WAF.", 403);
            r.set_header("X-Fsus-Waf-Rule", rule_id);
            return r;
        } else {
            return true;
        }
    };

    if (ip4 && s->block_cidrs.contains_v4(*ip4)) return make_action_resp("block", "ip_blocklist");
    if (ip4 && s->challenge_cidrs.contains_v4(*ip4)) return make_action_resp("challenge", "ip_challengelist");

    // 2. Zero-alloc Verified Search-Engine Crawler Anti-Spoofing Check (cached single-pass UA scan)
    if (s->block_spoofed_crawlers && !ua.empty()) {
        if (is_crawler_ua()) [[unlikely]] {
            if (!ip4) ip4 = req.has_remote_ipv4 ? std::optional<std::uint32_t>(req.remote_ipv4) : IpCidrTable::parse_ipv4(req.remote_ip);
            if (ip4 && s->verified_crawlers.contains_v4(*ip4)) return {}; // verified crawler
            if (!req.peer_is_loopback || s->verified_crawlers.interval_count() > 0) {
                if constexpr (EmitResponse) eng.crawler_spoofs_blocked.add();
                return make_action_resp("block", "spoofed_search_crawler");
            }
        }
    }

    // 3. Zero-alloc Priority-Ordered Custom WAF Rules (O(|UA|) FlatAcAutomaton pre-filter!)
    if (s->rules.empty()) return {};
    const bool any_ua_rule_match = s->has_ua_ac && !ua.empty() && s->ua_rules_ac.contains_any(ua);
    std::string_view meth_low = (req.method == http::Method::Get) ? "get"
        : (req.method == http::Method::Post) ? "post"
        : (req.method == http::Method::Put) ? "put"
        : (req.method == http::Method::Delete) ? "delete" : "other";
    const auto first_rule = [&](std::string_view path) -> const WafRuleCompiled* {
        for (const auto& rule : s->rules) {
            if (!rule.path_prefix.empty() && !path.starts_with(rule.path_prefix)) continue;
            if (!rule.ua_contains.empty() && (!any_ua_rule_match || !icase_contains(ua, rule.ua_contains))) continue;
            if (!rule.method_filter.empty() && rule.method_filter != meth_low) continue;
            return &rule;
        }
        return nullptr;
    };
    const auto* direct = first_rule(path);
    if (path != wire::routes::SiteRefreshAuthority) {
        return direct ? make_action_resp(direct->action, direct->id) : Result{};
    }
    if (direct) {
        if (auto response = make_action_resp(direct->action, direct->id)) return response;
    }
    // The authority probe exposes the same access-session data as the existing session route.
    if (const auto* session = first_rule(wire::routes::Session)) return make_action_resp(session->action, session->id);
    return {};
}

} // namespace

std::optional<http::Response> evaluate_v1_waf_shield(const http::Request& req) {
    return evaluate_waf_path<true>(req, req.path);
}

bool evaluate_v1_waf_shield_into(const http::Request& req, std::optional<http::Response>& out_blocked) {
    auto& eng = waf_engine();
    eng.requests_inspected.add();
    const std::uint8_t mode = eng.fast_mode.load(std::memory_order_acquire);
    if (mode == 0) [[likely]] return false;
    if (is_waf_exempt_path(req.path)) return false;
    // Fast inline check for crawler-only mode (default production config when block_spoofed_crawlers=true):
    std::int8_t known_crawler = -1;
    if (mode == WafEngineState::kModeCrawlerSpoof) [[likely]] {
        auto ua = req.header("User-Agent");
        if (!ua || ua->empty() || !ua_claims_search_crawler(*ua)) [[likely]] {
            return false;
        }
        known_crawler = 1;
    }
    // Slow path (active rules/blocklists/crawler match/read-only): evaluate full policy without double-counting.
    out_blocked = evaluate_waf_path<true, false>(req, req.path, known_crawler);
    return out_blocked.has_value();
}

bool v1_waf_allows_passkey_availability(const http::Request& req) {
    // A denied alias leaves the dedicated GET responsible for the denial response and telemetry.
    return req.method == http::Method::Get && !evaluate_waf_path<false>(req, wire::routes::PasskeyAvailability);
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
    // Format canonical audit payload BEFORE acquiring DB connection or global audit lock.
    const std::string canonical = std::format("fsus:audit:v1|{}|{}|{}|{}|{}|{}|{}|{}",
        stream, actor_id, actor_role, action, target_type, target_id, outcome, detail_json);

    auto write_to = [&](pg::PgConnection& db, pg::PgTransaction* tx_to_commit) {
        // PostgreSQL holds this ordering fence until commit/rollback, including
        // when an append belongs to the caller's existing protected transaction.
        // Fuse advisory_xact_lock + head hash lookup into 1 strict-FIFO PG v3 pipeline RTT.
        constexpr std::int32_t audit_lock_domain = 0x46535553;
        constexpr std::int32_t audit_lock_key = 0x41554454;
        const std::array lock_params = {pg::PgParam::i32(audit_lock_domain), pg::PgParam::i32(audit_lock_key)};
        std::array<std::uint8_t, 48> prev_sha{};
        const std::array<pg::PgPipelineItem, 2> lock_and_head = {{
            {"SELECT pg_catalog.pg_advisory_xact_lock($1, $2)", lock_params, {}, true},
            {
                "SELECT entry_sha384 FROM public.v1_audit_log ORDER BY seq DESC LIMIT 1",
                {},
                [&prev_sha](const pg::PgRowView& rv) {
                    if (rv.size() > 0 && !rv.is_null(0)) {
                        if (auto bv = rv.as_bytes_view(0); bv.size() == 48) {
                            std::memcpy(prev_sha.data(), bv.data(), 48);
                        } else if (auto pb = rv.as_bytes(0); pb.size() == 48) {
                            std::memcpy(prev_sha.data(), pb.data(), 48);
                        }
                    }
                },
                false,
            },
        }};
        db.execute_pipeline_discard(lock_and_head);

        crypto::Sha384 h;
        h.update(prev_sha);
        h.update(canonical);
        auto entry_sha = h.finalize();
        // Persistent KEK-derived 48-byte audit key -> full 48-byte HMAC-SHA384 (no truncation!)
        auto hmac = crypto::hmac_sha384(runtime.audit_hmac_key(), entry_sha);

        static constexpr std::string_view kInsertAuditSql =
            "INSERT INTO public.v1_audit_log "
            "(stream, actor_id, actor_role, action, target_type, target_id, outcome, detail_json, prev_sha384, entry_sha384, hmac_sha384) "
            "VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10, $11)";
        if (tx_to_commit) {
            runtime.lease.require_current();
            const std::array<pg::PgParam, 11> ins_p = {
                pg::PgParam::text_view(stream),
                pg::PgParam::text_view(actor_id),
                pg::PgParam::text_view(actor_role),
                pg::PgParam::text_view(action),
                pg::PgParam::text_view(target_type),
                pg::PgParam::text_view(target_id),
                pg::PgParam::text_view(outcome),
                pg::PgParam::text_view(detail_json),
                pg::PgParam::bytea_view(prev_sha),
                pg::PgParam::bytea_view(entry_sha),
                pg::PgParam::bytea_view(hmac),
            };
            const std::array<pg::PgPipelineItem, 1> ins_pipe = {{
                {kInsertAuditSql, ins_p, {}, true},
            }};
            tx_to_commit->commit_fused_discard(ins_pipe);
        } else {
            db.execute_args(kInsertAuditSql,
                stream, actor_id, actor_role, action, target_type, target_id, outcome, detail_json, prev_sha, entry_sha, hmac);
        }
    };

    try {
        if (db_opt) {
            if (db_opt->in_transaction()) {
                write_to(*db_opt, nullptr);
            } else {
                runtime.lease.run_protected_tx_on(*db_opt, [&](pg::PgConnection& db, pg::PgTransaction& tx) {
                    write_to(db, &tx);
                });
            }
        } else {
            auto conn = runtime.pool.acquire(pg::DbClass::Background);
            runtime.lease.run_protected_tx_on(conn.get(), [&](pg::PgConnection& db, pg::PgTransaction& tx) {
                write_to(db, &tx);
            });
        }
    } catch (...) {
        // Serialize only the file append, never database acquisition or a transaction.
        try {
            std::lock_guard lk(g_audit_spill_mu);
            if (!runtime.capabilities.data_dir.empty()) {
                std::ofstream ofs(runtime.capabilities.data_dir + "/audit-spill.jsonl", std::ios::app | std::ios::binary);
                if (ofs) {
                    ofs << json::stringify(json::obj(
                        "stream", std::string(stream),
                        "actorId", std::string(actor_id),
                        "action", std::string(action),
                        "targetId", std::string(target_id),
                        "outcome", std::string(outcome),
                        "tsUtc", format_iso8601_utc(unix_ms_now()))) << "\n";
                }
            }
        } catch (...) {}
    }
}

namespace {

// Each table has a distinct transaction lock, independent of the audit chain.
// The INSERT must be a subsequent READ COMMITTED statement so that it sees
// every earlier reservation, including after restart or a lease handoff.
void enter_security_budget(pg::PgConnection& db, std::int32_t key) {
    const std::array lock = {pg::PgParam::i32(0x46535553), pg::PgParam::i32(key)};
    const std::array<pg::PgPipelineItem, 3> commands = {{
        {"SET LOCAL lock_timeout = '50ms'", {}, {}, true},
        {"SET LOCAL statement_timeout = '250ms'", {}, {}, true},
        {"SELECT pg_catalog.pg_advisory_xact_lock($1, $2)", lock, {}, true},
    }};
    try {
        db.execute_pipeline_discard(commands);
    } catch (const pg::PgError& error) {
        if (error.sqlstate != "55P03") throw;
        throw PublicUnavailableError();
    }
}

void insert_risk_event(pg::PgConnection& db, std::string_view path, std::string_view rule,
                       std::int32_t score, std::string_view detail) {
    enter_security_budget(db, 0x5249534b);
    if (db.execute_args(
            "INSERT INTO public.v1_waf_risk_event (ip_text, path, action, rule_id, score, detail_json) "
            "SELECT 'redacted', $1, 'log', $2, $3, $4 WHERE NOT EXISTS "
            "(SELECT 1 FROM public.v1_waf_risk_event OFFSET 32767 LIMIT 1)",
            path, rule, score, detail) != 1) {
        ++waf_engine().retention.event_rejections;
        throw BusinessError(503, "Security event capacity temporarily exhausted.");
    }
}

} // namespace

void record_v1_anonymous_report(pg::PgConnection& db, std::int64_t comment_id, std::string_view reason) {
    static constexpr std::string_view categories[] = {
        "spam", "harassment", "hate", "privacy", "illegal", "misinformation", "other"};
    if (!std::ranges::contains(categories, reason)) reason = "other";
    insert_risk_event(db, std::format("/api/binary/comment/{}/anonymous-report", comment_id),
                      "anon_report", 10, json::stringify(json::obj("reasonCode", std::string(reason))));
}

// Hold the selected tuples locked and use their physical addresses only within
// this statement. An array of at most 512 TIDs avoids a second table scan.
std::int64_t purge_expired_v1_challenges(pg::PgConnection& db) {
    return db.execute(
        "WITH victims AS MATERIALIZED (SELECT ctid FROM public.v1_security_challenge "
        "WHERE expires_at <= pg_catalog.statement_timestamp() ORDER BY expires_at "
        "LIMIT 512 FOR UPDATE SKIP LOCKED) "
        "DELETE FROM public.v1_security_challenge "
        "WHERE ctid = ANY(ARRAY(SELECT ctid FROM victims))");
}

void run_v1_security_retention_tick(ServerRuntimeContext& runtime) noexcept {
    auto& counters = waf_engine().retention;
    try {
        auto conn = runtime.pool.acquire(pg::DbClass::Background, std::chrono::milliseconds(25));
        const auto [challenges, events] = runtime.lease.run_protected_on(conn.get(), [](pg::PgConnection& db) {
            db.execute_batch_sql("SET LOCAL lock_timeout = '25ms'; SET LOCAL statement_timeout = '200ms'");
            const auto removed = purge_expired_v1_challenges(db);
            const auto expired = db.execute(
                "WITH victims AS MATERIALIZED (SELECT ctid FROM public.v1_waf_risk_event "
                "WHERE occurred_at < pg_catalog.statement_timestamp() - INTERVAL '168 hours' "
                "ORDER BY occurred_at, id LIMIT 512 FOR UPDATE SKIP LOCKED) "
                "DELETE FROM public.v1_waf_risk_event WHERE ctid = ANY(ARRAY(SELECT ctid FROM victims))");
            return std::pair{removed, expired};
        });
        counters.challenges_removed += challenges;
        counters.events_removed += events;
        counters.last_success_ms = unix_ms_now();
        ++counters.runs;
    } catch (...) {
        counters.last_failure_ms = unix_ms_now();
        ++counters.failures;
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
        std::string provider = std::string(doc.str_or("provider", "pow_sha384"));
        std::string scope = std::string(doc.str_or("scope", "default"));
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
        std::array<std::uint8_t, 48> ans_hash{};

        if (provider == "pow_sha384" || provider == "pow_sha256") {
            cobj.emplace_back("difficulty", static_cast<std::int64_t>(diff));
            ans_hash = crypto::Sha384::hash(salt);
        } else if (provider == "pospace_argon2id_v1") {
            int mem_kib = 32;
            int time_cost = 2;
            int bits = std::min(diff, 12);
            cobj.emplace_back("memoryKiB", static_cast<std::int64_t>(mem_kib));
            cobj.emplace_back("timeCost", static_cast<std::int64_t>(time_cost));
            cobj.emplace_back("parallelism", std::int64_t{1});
            cobj.emplace_back("difficultyBits", static_cast<std::int64_t>(bits));
            diff = bits;
            ans_hash = crypto::Sha384::hash("argon2id:" + salt);
        } else if (provider == "human_read_proof_v1") {
            cobj.emplace_back("minDwellMs", std::int64_t{800});
            cobj.emplace_back("minScrollRatio", 0.25);
            ans_hash = crypto::Sha384::hash("human-read:" + salt);
        } else if (provider == "passkey_step_up_v1" || provider == "admin_passkey_step_up_v1") {
            cobj.emplace_back("requiresWebAuthn", true);
            ans_hash = crypto::Sha384::hash(provider + ":" + salt);
        } else if (provider == "perception_localization_v2") {
            auto rnd = crypto::random_bytes(2);
            int tx = 60 + (rnd[0] % 200);
            int ty = 45 + (rnd[1] % 95);
            int rad = 22;
            cobj.emplace_back("svg", render_localization_svg(tx, ty, rad, "blue circle"));
            cobj.emplace_back("radius", static_cast<std::int64_t>(rad));
            cobj.emplace_back("_targetX", static_cast<std::int64_t>(tx));
            cobj.emplace_back("_targetY", static_cast<std::int64_t>(ty));
            ans_hash = crypto::Sha384::hash(std::format("{}:{}:{}", tx, ty, rad));
        } else if (provider == "perception_micro_interaction_v2") {
            auto rnd = crypto::random_bytes(1);
            int target_dx = 90 + (rnd[0] % 140);
            cobj.emplace_back("trackWidth", std::int64_t{280});
            cobj.emplace_back("targetOffsetPx", static_cast<std::int64_t>(target_dx));
            cobj.emplace_back("tolerancePx", std::int64_t{12});
            ans_hash = crypto::Sha384::hash(std::format("slide:{}", target_dx));
        } else if (provider == "perception_character_v3") {
            static constexpr std::string_view kAlpha = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789";
            auto rnd = crypto::random_bytes(5);
            std::string code;
            for (auto b : rnd) code.push_back(kAlpha[b % kAlpha.size()]);
            cobj.emplace_back("svg", render_character_svg(code));
            cobj.emplace_back("audioWavBase64", render_audio_wav_b64(code));
            ans_hash = crypto::Sha384::hash(to_ascii_lower(code));
        } else {
            throw BusinessError(Rejection::Invalid, "Unknown security challenge provider.");
        }

        // Keep only verifier inputs. The response still includes all presentation fields.
        json::Object verifier;
        for (const auto& [key, value] : cobj) {
            if (key == "salt" || key == "_targetX" || key == "_targetY" || key == "radius" ||
                key == "targetOffsetPx" || key == "tolerancePx") verifier.emplace_back(key, value);
        }
        const auto stored_json = json::stringify(json::Value(std::move(verifier)));
        auto ip_h = crypto::Sha384::hash(req.remote_ip);
        runtime.lease.run_protected(runtime.pool, [&](pg::PgConnection& db) {
            enter_security_budget(db, 0x4348414c);
            const auto inserted = db.execute_args(
                "INSERT INTO public.v1_security_challenge "
                "(id, provider, scope, challenge_json, answer_hash, difficulty, status, ip_hash, expires_at) "
                "SELECT $1, $2, $3, $4, $5, $6, 'pending', $7, $8 "
                "FROM (SELECT scope FROM public.v1_security_challenge LIMIT 16384) AS retained "
                "HAVING count(*) < 16384 AND COALESCE(sum(octet_length(scope)), 0) + octet_length($3::text) <= 33554432",
                cid, provider, scope, stored_json, ans_hash, diff, ip_h, pg::PgTimestamptz{exp_ms});
            if (inserted != 1) {
                ++waf_engine().retention.challenge_rejections;
                throw BusinessError(503, "Challenge capacity temporarily exhausted.");
            }
        }, pg::IsolationLevel::ReadCommitted, pg::DbClass::Mutation);

        // Frame the response after returning the slot and removing private targets.
        std::erase_if(cobj, [](const auto& field) { return field.first.starts_with('_'); });
        return aeds_json_resp(json::Value(std::move(cobj)));
    }, {RatePolicy::Command});

    router.add(Method::Post, "/api/binary/security/challenge/verify", [&runtime](const http::Request& req) {
        auto doc = decode_aeds_json_body(req);
        std::string cid = std::string(doc.str_or("challengeId"));
        if (cid.empty()) throw BusinessError(Rejection::Invalid, "Missing challengeId.");

        // 1. Read challenge row outside any Mutation transaction or row lock (zero DB lock across Argon2id!).
        std::string provider;
        std::string scope;
        std::string challenge_json;
        std::vector<std::uint8_t> ans_hash;
        int diff = 0;
        {
            auto read_conn = runtime.pool.acquire(pg::DbClass::PublicRead);
            std::array<pg::PgParam, 1> p = {pg::PgParam::text(cid)};
            auto rows = read_conn.get().query(
                "SELECT provider, scope, challenge_json, answer_hash, difficulty, status "
                "FROM public.v1_security_challenge WHERE id = $1 AND expires_at > pg_catalog.clock_timestamp()", p);
            if (rows.empty() || rows[0][5].as_str() != "pending") {
                throw BusinessError(Rejection::Conflict, "Challenge expired, missing, or already consumed.");
            }
            provider = rows[0][0].as_str();
            scope = rows[0][1].as_str();
            challenge_json = rows[0][2].as_str();
            ans_hash = rows[0][3].as_bytes();
            diff = rows[0][4].as_i32();
        }

        // 2. Run CPU-heavy PoW/Argon2id/Perception verification strictly outside any DB connection or transaction.
        auto cdoc = json::parse(challenge_json);
        std::string salt = (cdoc && cdoc->find("salt")) ? std::string(cdoc->find("salt")->as_str()) : "";

        bool ok = false;
        if (provider == "pow_sha384") {
            std::string nonce = std::string(doc.str_or("nonce"));
            auto h = crypto::Sha384::hash(salt + ":" + nonce);
            ok = crypto::verify_leading_zero_bits_384(h, static_cast<std::uint32_t>(diff));
        } else if (provider == "pow_sha256") {
            std::string nonce = std::string(doc.str_or("nonce"));
            auto h = crypto::Sha384::hash(salt + ":" + nonce);
            ok = crypto::verify_leading_zero_bits_384(h, static_cast<std::uint32_t>(diff)) ||
                 crypto::verify_leading_zero_bits(crypto::Sha256::hash(salt + ":" + nonce), static_cast<std::uint32_t>(diff));
        } else if (provider == "pospace_argon2id_v1") {
            std::string nonce = std::string(doc.str_or("nonce"));
            v1_crypto::Argon2Params ap{.time_cost = 2, .memory_kib = 32, .parallelism = 1, .tag_len = 48};
            auto tag = v1_crypto::argon2id_hash(as_bytes(salt + ":" + nonce), as_bytes(salt), ap);
            std::array<std::uint8_t, 48> dig{};
            std::memcpy(dig.data(), tag.data(), 48);
            ok = crypto::verify_leading_zero_bits_384(dig, static_cast<std::uint32_t>(diff));
        } else if (provider == "human_read_proof_v1") {
            std::int64_t dwell = doc.i64_or("dwellMs", 0);
            double scroll = doc.f64_or("scrollRatio", 0.0);
            ok = (dwell >= 800 && scroll >= 0.25);
        } else if (provider == "passkey_step_up_v1") {
            ok = runtime.optional_reader_pooled(req).has_value();
        } else if (provider == "admin_passkey_step_up_v1") {
            try {
                auto rc = runtime.pool.acquire(pg::DbClass::PublicRead);
                (void)runtime.require_admin(rc.get(), req, false);
                ok = true;
            } catch (...) { ok = false; }
        } else if (provider == "perception_localization_v2" && cdoc) {
            std::int64_t cx = doc.i64_or("x", -1000);
            std::int64_t cy = doc.i64_or("y", -1000);
            std::int64_t tx = cdoc->find("_targetX") ? cdoc->find("_targetX")->as_i64(0) : 0;
            std::int64_t ty = cdoc->find("_targetY") ? cdoc->find("_targetY")->as_i64(0) : 0;
            std::int64_t rad = cdoc->find("radius") ? cdoc->find("radius")->as_i64(22) : 22;
            std::int64_t dx = cx - tx, dy = cy - ty;
            ok = (dx * dx + dy * dy) <= (rad * rad);
        } else if (provider == "perception_micro_interaction_v2" && cdoc) {
            std::int64_t off = doc.i64_or("offsetPx", -999);
            std::int64_t dur = doc.i64_or("durationMs", 0);
            std::int64_t tgt = cdoc->find("targetOffsetPx") ? cdoc->find("targetOffsetPx")->as_i64(0) : 0;
            std::int64_t tol = cdoc->find("tolerancePx") ? cdoc->find("tolerancePx")->as_i64(12) : 12;
            ok = (std::abs(off - tgt) <= tol && dur >= 120);
        } else if (provider == "perception_character_v3") {
            std::string ans = doc.find("answer") ? to_ascii_lower(doc.find("answer")->as_str()) : "";
            auto h = crypto::Sha384::hash(ans);
            ok = crypto::fixed_time_equals(h, ans_hash);
        }

        if (!ok) throw BusinessError(Rejection::Unauthorized, "Security challenge solution rejected.");

        // 3. Atomic single-use consume in a short protected Mutation transaction (race-safe CAS!).
        {
            auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
            std::int64_t consumed = 0;
            runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
                std::array<pg::PgParam, 1> p = {pg::PgParam::text(cid)};
                consumed = db.execute(
                    "UPDATE public.v1_security_challenge SET status = 'verified' "
                    "WHERE id = $1 AND status = 'pending' AND expires_at > pg_catalog.clock_timestamp()", p);
            });
            if (consumed != 1) {
                throw BusinessError(Rejection::Conflict, "Challenge expired, missing, or already consumed.");
            }
        }

        std::string tok_msg = std::format("chal-pass|{}|{}|{}|{}", cid, provider, scope, unix_ms_now() + 300000LL);
        std::string pass_token = base64url_encode(as_bytes(tok_msg)) + "." +
            to_lower_hex(crypto::hmac_sha384(runtime.pow_hmac_key, as_bytes(tok_msg)));
        return aeds_json_resp(json::obj("verified", true, "provider", provider, "passToken", pass_token));
    }, {RatePolicy::Command});

    router.add(Method::Post, "/api/binary/security/challenge/cancel", [&runtime](const http::Request& req) {
        auto doc = decode_aeds_json_body(req);
        std::string cid = std::string(doc.str_or("challengeId"));
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            db.execute_args("UPDATE public.v1_security_challenge SET status = 'cancelled' WHERE id = $1 AND status = 'pending'",
                cid);
        });
        return aeds_json_resp(json::obj("cancelled", true, "challengeId", cid));
    }, {RatePolicy::Command});

    // CSP Violation Report Ingestion
    router.add(Method::Post, "/api/security/csp-report", [&runtime](const http::Request&) {
        auto& counters = waf_engine().retention;
        const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        auto next = counters.next_csp_ms.load();
        if (now >= next && counters.next_csp_ms.compare_exchange_strong(next, now + 60000)) {
            try {
                auto conn = runtime.pool.acquire(pg::DbClass::Background, std::chrono::milliseconds(25));
                runtime.lease.run_protected_on(conn.get(), [](pg::PgConnection& db) {
                    insert_risk_event(db, "/api/security/csp-report", "csp_report", 5, "{}");
                });
            } catch (...) {
                ++counters.csp_failures;
            }
        } else {
            ++counters.csp_sampled_out;
        }
        http::Response r;
        r.status = 204;
        r.set_content_type({});
        return r;
    }, {RatePolicy::Command});

    // =========================================================================
    // B. Admin Security / WAF / Anti-Crawler / PoW / Risk Control Endpoints
    // =========================================================================
    auto build_sec_overview = [](pg::PgConnection& db) {
        auto& eng = waf_engine();
        auto s = eng.current();
        std::int64_t rules_cnt = 0, ip_cnt = 0, ev_cnt = 0;
        const std::array<pg::PgPipelineItem, 3> cnt_pipe = {{
            {"SELECT COUNT(*) FROM public.v1_waf_rule WHERE enabled", {},
             [&rules_cnt](const pg::PgRowView& rv) { if (rv.size() > 0 && !rv.is_null(0)) rules_cnt = rv.as_i64(0); }, false},
            {"SELECT COUNT(*) FROM public.v1_waf_ip_list", {},
             [&ip_cnt](const pg::PgRowView& rv) { if (rv.size() > 0 && !rv.is_null(0)) ip_cnt = rv.as_i64(0); }, false},
            {"SELECT COUNT(*) FROM public.v1_waf_risk_event", {},
             [&ev_cnt](const pg::PgRowView& rv) { if (rv.size() > 0 && !rv.is_null(0)) ev_cnt = rv.as_i64(0); }, false},
        }};
        db.execute_pipeline_discard(cnt_pipe);
        return json::obj(
            "wafEnabled", s->enabled,
            "readOnlyCircuitBreaker", is_v1_read_only_circuit_breaker(),
            "wafGeneration", s->generation,
            "activeRules", rules_cnt,
            "ipListEntries", ip_cnt,
            "riskEvents", ev_cnt,
            "retention", json::obj(
                "maintenanceRuns", eng.retention.runs.load(),
                "maintenanceFailures", eng.retention.failures.load(),
                "lastSuccessMs", eng.retention.last_success_ms.load(),
                "lastFailureMs", eng.retention.last_failure_ms.load(),
                "challengesRemoved", eng.retention.challenges_removed.load(),
                "eventsRemoved", eng.retention.events_removed.load(),
                "challengeRejections", eng.retention.challenge_rejections.load(),
                "eventRejections", eng.retention.event_rejections.load(),
                "cspSampledOut", eng.retention.csp_sampled_out.load(),
                "cspFailures", eng.retention.csp_failures.load()),
            "requestsInspected", static_cast<std::int64_t>(eng.requests_inspected.sum()),
            "requestsBlocked", static_cast<std::int64_t>(eng.requests_blocked.sum()),
            "requestsChallenged", static_cast<std::int64_t>(eng.requests_challenged.sum()),
            "crawlerSpoofsBlocked", static_cast<std::int64_t>(eng.crawler_spoofs_blocked.sum()),
            "adaptivePowDifficulty", static_cast<std::int64_t>(eng.adaptive_pow_difficulty()),
            "basePowDifficulty", static_cast<std::int64_t>(s->base_pow_difficulty),
            "perceptionV2Enabled", s->perception_v2_enabled);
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
        add_admin_route(router, runtime, Method::Get, p, [build_sec_overview](pg::PgConnection& db, const AuthenticatedActor&, const http::Request&) {
            return build_sec_overview(db);
        });
    }

    auto get_opts = [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        auto s = waf_engine().current();
        return aeds_json_resp(json::obj(
            "enabled", s->enabled,
            "blockSpoofedCrawlers", s->block_spoofed_crawlers,
            "basePowDifficulty", static_cast<std::int64_t>(s->base_pow_difficulty),
            "maxPowDifficulty", static_cast<std::int64_t>(s->max_pow_difficulty),
            "riskBlockThreshold", static_cast<std::int64_t>(s->risk_block_threshold),
            "riskChallengeThreshold", static_cast<std::int64_t>(s->risk_challenge_threshold),
            "perceptionV2Enabled", s->perception_v2_enabled,
            "readOnlyCircuitBreaker", is_v1_read_only_circuit_breaker()));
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
        return aeds_json_resp(json::obj("updated", true, "generation", generation));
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
        add_admin_route(router, runtime, Method::Post, p, [](pg::PgConnection&, const AuthenticatedActor&, const http::Request&) {
            auto& eng = waf_engine();
            std::lock_guard lk(eng.writer_mu);
            auto next = std::make_shared<WafCompiledSnapshot>(*eng.canonical_snap);
            next->enabled = true; next->base_pow_difficulty = 16; next->max_pow_difficulty = 22; next->generation += 1;
            eng.publish_locked(next);
            set_v1_read_only_circuit_breaker(false);
            return json::obj("rolledBack", true, "generation", next->generation);
        }, RatePolicy::Command);
    }

    // WAF Custom Rules CRUD
    add_admin_route(router, runtime, Method::Get, "/api/binary/admin/security/anti-crawler/rules", [](pg::PgConnection& db, const AuthenticatedActor&, const http::Request&) {
        auto rows = db.query("SELECT id, name, priority, action, enabled, match_json, revision FROM public.v1_waf_rule ORDER BY priority ASC, id ASC");
        json::Array arr;
        for (const auto& r : rows.rows) {
            arr.emplace_back(json::obj(
                "id", r[0].as_str(),
                "name", r[1].as_str(),
                "priority", static_cast<std::int64_t>(r[2].as_i32()),
                "action", r[3].as_str(),
                "enabled", r[4].as_bool(),
                "matchJson", r[5].as_str(),
                "revision", static_cast<std::int64_t>(r[6].as_i32())));
        }
        return json::obj("rules", std::move(arr));
    });

    auto upsert_rule = [&runtime](const http::Request& req, std::string forced_id) {
        auto doc = decode_aeds_json_body(req);
        std::string id = forced_id.empty() ? (doc.find("id") ? std::string(doc.find("id")->as_str()) : to_lower_hex(crypto::random_bytes(8))) : forced_id;
        std::string name = std::string(doc.str_or("name", id));
        std::int32_t prio = doc.i32_or("priority", 100);
        std::string action = std::string(doc.str_or("action", "block"));
        bool enabled = doc.bool_or("enabled", true);
        std::string match_json = doc.find("match") ? json::stringify(*doc.find("match")) : json::stringify(doc);

        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, false);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            auto rev = db.scalar_args("INSERT INTO public.v1_waf_rule (id, name, priority, action, enabled, match_json, revision, updated_at) "
                "VALUES ($1, $2, $3, $4, $5, $6, 1, pg_catalog.clock_timestamp()) "
                "ON CONFLICT (id) DO UPDATE SET name = EXCLUDED.name, priority = EXCLUDED.priority, action = EXCLUDED.action, "
                "enabled = EXCLUDED.enabled, match_json = EXCLUDED.match_json, revision = public.v1_waf_rule.revision + 1, updated_at = EXCLUDED.updated_at "
                "RETURNING revision",
                id, name, prio, action, enabled, match_json)->as_i32();
            db.execute_args("INSERT INTO public.v1_waf_rule_revision (rule_id, revision, match_json, action) VALUES ($1, $2, $3, $4)",
                id, rev, match_json, action);
            (void)waf_engine().reload_from_db(db);
            record_v1_audit_event(runtime, &db, "security", admin.handle_or_name, "admin", "waf.rule.upsert", "waf_rule", id, "ok", match_json);
        });
        return aeds_json_resp(json::obj("id", id, "action", action, "saved", true));
    };
    router.add(Method::Post, "/api/binary/admin/security/anti-crawler/rules", [upsert_rule](const http::Request& req) { return upsert_rule(req, ""); }, {RatePolicy::Command, true});
    router.add(Method::Put, "/api/binary/admin/security/anti-crawler/rules/{id}", [upsert_rule](const http::Request& req) { return upsert_rule(req, std::string(req.route_param("id").value_or(""))); }, {RatePolicy::Command, true});
    router.add(Method::Delete, "/api/binary/admin/security/anti-crawler/rules/{id}", [&runtime](const http::Request& req) {
        std::string id = std::string(req.route_param("id").value_or(""));
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, false);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            db.execute_args("DELETE FROM public.v1_waf_rule WHERE id = $1", id);
            (void)waf_engine().reload_from_db(db);
            record_v1_audit_event(runtime, &db, "security", admin.handle_or_name, "admin", "waf.rule.delete", "waf_rule", id, "ok");
        });
        return aeds_json_resp(json::obj("deleted", true, "id", id));
    }, {RatePolicy::Command, true});

    // IP Allowlist & Blocklist CRUD
    auto list_ip_kind = [&runtime](const http::Request& req, std::string_view kind) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        auto rows = conn.get().query_args("SELECT cidr, reason FROM public.v1_waf_ip_list WHERE list_kind = $1 ORDER BY created_at DESC",
            kind);
        json::Array arr;
        for (const auto& r : rows.rows) {
            arr.emplace_back(json::obj("id", r[0].as_str(), "cidr", r[0].as_str(), "reason", r[1].as_str()));
        }
        return aeds_json_resp(json::obj("entries", std::move(arr)));
    };
    auto add_ip_kind = [&runtime](const http::Request& req, std::string_view kind) {
        auto doc = decode_aeds_json_body(req);
        std::string cidr = std::string(doc.str_or("cidr"));
        std::string reason = std::string(doc.str_or("reason"));
        if (cidr.empty()) throw BusinessError(Rejection::Invalid, "Missing cidr.");
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, false);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            db.execute_args("INSERT INTO public.v1_waf_ip_list (cidr, list_kind, reason) VALUES ($1, $2, $3) ON CONFLICT (cidr) DO UPDATE SET list_kind = EXCLUDED.list_kind, reason = EXCLUDED.reason",
                cidr, kind, reason);
            (void)waf_engine().reload_from_db(db);
            record_v1_audit_event(runtime, &db, "security", admin.handle_or_name, "admin", "waf.ip.upsert", "waf_ip", cidr, "ok");
        });
        return aeds_json_resp(json::obj("cidr", cidr, "listKind", std::string(kind), "saved", true));
    };
    auto del_ip_kind = [&runtime](const http::Request& req) {
        std::string cidr = std::string(req.route_param("id").value_or(""));
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        (void)runtime.require_admin(conn.get(), req, false);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            db.execute_args("DELETE FROM public.v1_waf_ip_list WHERE cidr = $1", cidr);
            (void)waf_engine().reload_from_db(db);
        });
        return aeds_json_resp(json::obj("deleted", true, "cidr", cidr));
    };
    router.add(Method::Get, "/api/binary/admin/security/anti-crawler/allowlist", [list_ip_kind](const http::Request& req) { return list_ip_kind(req, "allow"); }, {RatePolicy::Query, true});
    router.add(Method::Post, "/api/binary/admin/security/anti-crawler/allowlist", [add_ip_kind](const http::Request& req) { return add_ip_kind(req, "allow"); }, {RatePolicy::Command, true});
    router.add(Method::Delete, "/api/binary/admin/security/anti-crawler/allowlist/{id}", del_ip_kind, {RatePolicy::Command, true});
    router.add(Method::Get, "/api/binary/admin/security/anti-crawler/blocklist", [list_ip_kind](const http::Request& req) { return list_ip_kind(req, "block"); }, {RatePolicy::Query, true});
    router.add(Method::Post, "/api/binary/admin/security/anti-crawler/blocklist", [add_ip_kind](const http::Request& req) { return add_ip_kind(req, "block"); }, {RatePolicy::Command, true});
    router.add(Method::Delete, "/api/binary/admin/security/anti-crawler/blocklist/{id}", del_ip_kind, {RatePolicy::Command, true});

    // Verified Search-Crawler Ranges Sync & Status
    add_admin_route(router, runtime, Method::Get, "/api/binary/admin/security/anti-crawler/crawler-ranges/status", [](pg::PgConnection& db, const AuthenticatedActor&, const http::Request&) {
        auto cnt = db.scalar("SELECT COUNT(*) FROM public.v1_waf_crawler_cidr WHERE verified")->as_i64(0);
        return json::obj("verifiedCidrCount", cnt);
    });

    add_admin_route<pg::DbClass::Mutation>(router, runtime, Method::Post, "/api/binary/admin/security/anti-crawler/crawler-ranges/sync", [&runtime](pg::PgConnection& conn_db, const AuthenticatedActor&, const http::Request&) {
        // Official published IPv4 ranges for Googlebot & Bingbot
        static constexpr std::array<std::pair<std::string_view, std::string_view>, 5> kDefaults = {{
            {"googlebot", "66.249.64.0/19"}, {"googlebot", "64.233.160.0/19"},
            {"bingbot", "40.77.167.0/24"}, {"bingbot", "157.55.39.0/24"},
            {"applebot", "17.58.96.0/19"},
        }};
        runtime.lease.run_protected_on(conn_db, [&](pg::PgConnection& db) {
            for (const auto& [prov, cidr] : kDefaults) {
                db.execute_args("INSERT INTO public.v1_waf_crawler_cidr (provider, cidr, verified, synced_at) VALUES ($1, $2, true, pg_catalog.clock_timestamp()) ON CONFLICT (provider, cidr) DO UPDATE SET synced_at = EXCLUDED.synced_at",
                    prov, cidr);
            }
            (void)waf_engine().reload_from_db(db);
        });
        return json::obj("synced", true, "count", std::int64_t{5});
    }, RatePolicy::Command);

    // Simulation & Risk Event Queries
    auto sim_handler = [&runtime](const http::Request& req) {
        auto doc = decode_aeds_json_body(req);
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        http::Request fake;
        fake.method = http::Method::Get;
        fake.path = std::string(doc.str_or("path", "/"));
        fake.remote_ip = std::string(doc.str_or("ip", "203.0.113.10"));
        if (auto* ua = doc.find("userAgent")) fake.headers.push_back({"User-Agent", std::string(ua->as_str())});
        auto decision = evaluate_v1_waf_shield(fake);
        return aeds_json_resp(json::obj(
            "blocked", decision.has_value(),
            "status", static_cast<std::int64_t>(decision ? decision->status : 200),
            "recommendedPowDifficulty", static_cast<std::int64_t>(waf_engine().adaptive_pow_difficulty())));
    };
    router.add(Method::Post, "/api/binary/admin/security/anti-crawler/simulate", sim_handler, {RatePolicy::Query, true});
    router.add(Method::Post, "/api/binary/admin/security/pow/simulate", sim_handler, {RatePolicy::Query, true});
    router.add(Method::Post, "/api/binary/admin/security/risk-control/simulate", sim_handler, {RatePolicy::Query, true});

    auto list_risk_events = [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        auto rows = conn.get().query(
            "SELECT id, CASE WHEN rule_id IN ('anon_report', 'csp_report') THEN 'redacted' ELSE left(ip_text, 64) END, "
            "left(path, 512), left(action, 64), left(COALESCE(rule_id, ''), 128), score, occurred_at "
            "FROM public.v1_waf_risk_event ORDER BY id DESC LIMIT 100");
        json::Array arr;
        for (const auto& r : rows.rows) {
            arr.emplace_back(json::obj(
                "id", r[0].as_i64(),
                "ip", r[1].as_str(),
                "path", r[2].as_str(),
                "action", r[3].as_str(),
                "ruleId", r[4].as_str(),
                "score", static_cast<std::int64_t>(r[5].as_i32()),
                "occurredAtUtc", format_iso8601_utc(r[6].as_unix_ms())));
        }
        return aeds_json_resp(json::obj("events", std::move(arr)));
    };
    router.add(Method::Get, "/api/binary/admin/security/anti-crawler/events", list_risk_events, {RatePolicy::Query, true});
    router.add(Method::Get, "/api/binary/admin/security/anti-crawler/risk-events", list_risk_events, {RatePolicy::Query, true});
    router.add(Method::Get, "/api/binary/admin/security/pow/events", list_risk_events, {RatePolicy::Query, true});
    router.add(Method::Get, "/api/binary/admin/security/risk/events", list_risk_events, {RatePolicy::Query, true});

    add_admin_route<pg::DbClass::Mutation>(router, runtime, Method::Post, "/api/binary/admin/security/risk/{dimension}/reset", [](pg::PgConnection&, const AuthenticatedActor&, const http::Request& req) {
        waf_engine().window_requests.reset();
        return json::obj("reset", true, "dimension", std::string(req.route_param("dimension").value_or("all")));
    }, RatePolicy::Command);

    // =========================================================================
    // C. Tamper-Evident Hash-Chained + HMAC Audit Log Endpoints (6 routes)
    // =========================================================================
    add_admin_route(router, runtime, Method::Get, "/api/binary/author/audit", [](pg::PgConnection& db, const AuthenticatedActor&, const http::Request& req) {
        auto stream_q = req.query_bounded("stream", 32).value_or("");
        pg::PgResult rows;
        if (!stream_q.empty()) {
            rows = db.query_args("SELECT seq, stream, actor_id, actor_role, action, target_type, target_id, outcome, detail_json, "
                "       encode(entry_sha384, 'hex'), occurred_at FROM public.v1_audit_log WHERE stream = $1 ORDER BY seq DESC LIMIT 100",
                stream_q);
        } else {
            rows = db.query(
                "SELECT seq, stream, actor_id, actor_role, action, target_type, target_id, outcome, detail_json, "
                "       encode(entry_sha384, 'hex'), occurred_at FROM public.v1_audit_log ORDER BY seq DESC LIMIT 100");
        }
        json::Array arr;
        for (const auto& r : rows.rows) {
            arr.emplace_back(json::obj(
                "seq", r[0].as_i64(),
                "stream", r[1].as_str(),
                "actorId", r[2].as_str(),
                "actorRole", r[3].as_str(),
                "action", r[4].as_str(),
                "targetType", r[5].as_str(),
                "targetId", r[6].as_str(),
                "outcome", r[7].as_str(),
                "detailJson", r[8].as_str(),
                "entrySha384", r[9].as_str(),
                "occurredAtUtc", format_iso8601_utc(r[10].as_unix_ms())));
        }
        return json::obj("entries", std::move(arr));
    });

    add_admin_route(router, runtime, Method::Get, "/api/binary/author/audit/summary", [](pg::PgConnection& db, const AuthenticatedActor&, const http::Request&) {
        std::int64_t total = 0, latest_seq = 0, latest_cp = 0;
        std::string tip_sha;
        const std::array<pg::PgPipelineItem, 3> sum_pipe = {{
            {"SELECT COUNT(*) FROM public.v1_audit_log", {},
             [&total](const pg::PgRowView& rv) { if (rv.size() > 0 && !rv.is_null(0)) total = rv.as_i64(0); }, false},
            {"SELECT seq, encode(entry_sha384, 'hex') FROM public.v1_audit_log ORDER BY seq DESC LIMIT 1", {},
             [&latest_seq, &tip_sha](const pg::PgRowView& rv) {
                 if (rv.size() >= 2 && !rv.is_null(0)) { latest_seq = rv.as_i64(0); tip_sha = rv.as_str(1); }
             }, false},
            {"SELECT id FROM public.v1_audit_checkpoint ORDER BY id DESC LIMIT 1", {},
             [&latest_cp](const pg::PgRowView& rv) { if (rv.size() > 0 && !rv.is_null(0)) latest_cp = rv.as_i64(0); }, false},
        }};
        db.execute_pipeline_discard(sum_pipe);
        return json::obj(
            "totalEntries", total,
            "latestSeq", latest_seq,
            "tipSha384", std::move(tip_sha),
            "latestCheckpointId", latest_cp);
    });

    router.add(Method::Get, "/api/binary/author/audit/{id:long}", [&runtime](const http::Request& req) {
        std::int64_t seq = 0;
        if (auto sv = req.route_param("id")) std::from_chars(sv->data(), sv->data() + sv->size(), seq);
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        auto r = conn.get().query_args("SELECT seq, stream, actor_id, actor_role, action, target_type, target_id, outcome, detail_json, "
            "       encode(prev_sha384, 'hex'), encode(entry_sha384, 'hex'), encode(hmac_sha384, 'hex'), occurred_at "
            "FROM public.v1_audit_log WHERE seq = $1",
            seq);
        if (r.empty()) throw BusinessError(Rejection::NotFound, "Audit log entry not found.");
        return aeds_json_resp(json::obj(
            "seq", r[0][0].as_i64(),
            "stream", r[0][1].as_str(),
            "actorId", r[0][2].as_str(),
            "actorRole", r[0][3].as_str(),
            "action", r[0][4].as_str(),
            "targetType", r[0][5].as_str(),
            "targetId", r[0][6].as_str(),
            "outcome", r[0][7].as_str(),
            "detailJson", r[0][8].as_str(),
            "prevSha384", r[0][9].as_str(),
            "entrySha384", r[0][10].as_str(),
            "hmacSha384", r[0][11].as_str(),
            "occurredAtUtc", format_iso8601_utc(r[0][12].as_unix_ms())));
    }, {RatePolicy::Query, true});

    router.add(Method::Get, "/api/binary/author/audit/{id:long}/verify", [&runtime](const http::Request& req) {
        std::int64_t target_seq = 0;
        if (auto sv = req.route_param("id")) std::from_chars(sv->data(), sv->data() + sv->size(), target_seq);
        const bool force_full = req.query_bounded("full", 8).value_or("") == "1";
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);

        std::array<std::uint8_t, 48> expected_prev{};
        std::int64_t start_seq = 0;
        bool resumed_from_checkpoint = false;

        // Fail-closed checkpoint fast path: resume from latest verified signed checkpoint with seq_to < target_seq
        // unless ?full=1 requests a full-history sweep from seq=1.
        if (!force_full && target_seq > 1) {
            auto cp = conn.get().query_args(
                "SELECT seq_from, seq_to, tip_sha384, signature_hex, key_id "
                "FROM public.v1_audit_checkpoint "
                "WHERE seq_to > 0 AND seq_to < $1 "
                "ORDER BY seq_to DESC LIMIT 1",
                target_seq);
            if (!cp.empty()) {
                const std::int64_t cp_from = cp[0][0].as_i64();
                const std::int64_t cp_to = cp[0][1].as_i64();
                const auto cp_tip = cp[0][2].as_bytes();
                const std::string cp_sig_hex = cp[0][3].as_str();
                const std::string cp_kid = cp[0][4].as_str();
                if (cp_tip.size() == 48) {
                    const std::string cp_msg = std::format(
                        "fsus:audit-checkpoint:v3|{}|{}|{}", cp_from, cp_to, to_lower_hex(cp_tip));
                    bool sig_valid = false;
                    if (cp_kid == "hmac-sha384-v3") {
                        if (auto sig_b = from_hex(cp_sig_hex, false); sig_b && sig_b->size() == 48) {
                            auto calc_mac = crypto::hmac_sha384(runtime.audit_hmac_key(), as_bytes(cp_msg));
                            sig_valid = crypto::fixed_time_equals(calc_mac, *sig_b);
                        }
                    } else if (auto signer = runtime.get_pq_signer();
                               signer && signer->ready() && signer->key_id() == cp_kid) {
                        if (auto sig_b = from_hex(cp_sig_hex, false); sig_b && sig_b->size() == pqc::kMlDsa65SigBytes) {
                            sig_valid = pqc::ml_dsa_65_verify(
                                signer->public_key(), as_bytes(cp_msg),
                                std::span<const std::uint8_t, pqc::kMlDsa65SigBytes>(sig_b->data(), pqc::kMlDsa65SigBytes),
                                as_bytes("fsus:audit-checkpoint:v3"));
                        }
                    }
                    if (sig_valid) {
                        std::memcpy(expected_prev.data(), cp_tip.data(), 48);
                        start_seq = cp_to;
                        resumed_from_checkpoint = true;
                    }
                }
            }
        }

        // O(1) RAM streaming verification via query_each_args + piecewise SHA-384 (zero std::format / bytea heap allocs!)
        bool chain_ok = true;
        bool hmac_ok = true;
        std::int64_t broken_at = 0;
        std::size_t checked_count = 0;
        const auto audit_key = runtime.audit_hmac_key();
        static constexpr std::string_view kPrefix = "fsus:audit:v1|";
        static constexpr std::string_view kPipe = "|";

        auto decode_bytea48 = [](const pg::PgRowView& rv, std::size_t col,
                                 std::array<std::uint8_t, 48>& out) noexcept -> bool {
            if (rv.is_null(col)) return false;
            const auto raw = rv.as_bytes_view(col);
            if (raw.size() == 48) {
                std::memcpy(out.data(), raw.data(), 48);
                return true;
            }
            // PostgreSQL text-format bytea: "\x" followed by 96 hex characters
            if (raw.size() == 98 && raw[0] == '\\' && (raw[1] == 'x' || raw[1] == 'X')) {
                auto hex_nib = [](std::uint8_t c) noexcept -> int {
                    if (c >= '0' && c <= '9') return c - '0';
                    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
                    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
                    return -1;
                };
                for (std::size_t i = 0; i < 48; ++i) {
                    const int hi = hex_nib(raw[2 + i * 2]);
                    const int lo = hex_nib(raw[3 + i * 2]);
                    if (hi < 0 || lo < 0) return false;
                    out[i] = static_cast<std::uint8_t>((hi << 4) | lo);
                }
                return true;
            }
            return false;
        };

        (void)conn.get().query_each_args(
            "SELECT seq, stream, actor_id, actor_role, action, target_type, target_id, outcome, detail_json, "
            "       prev_sha384, entry_sha384, hmac_sha384 "
            "FROM public.v1_audit_log WHERE seq > $1 AND seq <= $2 ORDER BY seq ASC",
            [&](const pg::PgRowView& rv) {
                ++checked_count;
                if (!chain_ok) return;
                std::array<std::uint8_t, 48> prev{};
                std::array<std::uint8_t, 48> ent{};
                std::array<std::uint8_t, 48> mac{};
                if (!decode_bytea48(rv, 9, prev) || !decode_bytea48(rv, 10, ent) || !decode_bytea48(rv, 11, mac) ||
                    !crypto::fixed_time_equals(prev, expected_prev)) {
                    chain_ok = false;
                    broken_at = rv.as_i64(0);
                    return;
                }
                crypto::Sha384 h;
                h.update(prev);
                h.update(kPrefix);
                h.update(rv.as_str_view(1)); h.update(kPipe);
                h.update(rv.as_str_view(2)); h.update(kPipe);
                h.update(rv.as_str_view(3)); h.update(kPipe);
                h.update(rv.as_str_view(4)); h.update(kPipe);
                h.update(rv.as_str_view(5)); h.update(kPipe);
                h.update(rv.as_str_view(6)); h.update(kPipe);
                h.update(rv.as_str_view(7)); h.update(kPipe);
                h.update(rv.as_str_view(8));
                const auto calc = h.finalize();
                if (!crypto::fixed_time_equals(calc, ent)) {
                    chain_ok = false;
                    broken_at = rv.as_i64(0);
                    return;
                }
                const auto calc_mac384 = crypto::hmac_sha384(audit_key, calc);
                if (!crypto::fixed_time_equals(calc_mac384, mac)) hmac_ok = false;
                expected_prev = ent;
            },
            start_seq, target_seq);

        if (checked_count == 0) throw BusinessError(Rejection::NotFound, "Audit log entry not found.");

        return aeds_json_resp(json::obj(
            "verified", chain_ok && hmac_ok,
            "chainValid", chain_ok,
            "hmacValid", hmac_ok,
            "checkedCount", static_cast<std::int64_t>(checked_count),
            "resumedFromSeq", resumed_from_checkpoint ? start_seq : std::int64_t{0},
            "brokenAtSeq", broken_at,
            "tipSha384", to_lower_hex(expected_prev)));
    }, {RatePolicy::Query, true});

    router.add(Method::Post, "/api/binary/author/audit/checkpoint", [&runtime](const http::Request& req) {
        std::int64_t cp_id = 0, seq_to = 0, prev_to = 0;
        std::vector<std::uint8_t> tip_b;
        std::string tip_hex;
        // Phase 1: Authenticate & read current audit tip + previous checkpoint watermark (release conn BEFORE ML-DSA-65 signing!).
        {
            auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
            (void)runtime.require_admin(conn.get(), req, false);
            bool has_tip = false;
            const std::array<pg::PgPipelineItem, 2> rpipe = {{
                {"SELECT seq, entry_sha384 FROM public.v1_audit_log ORDER BY seq DESC LIMIT 1", {},
                 [&](const pg::PgRowView& rv) {
                     if (rv.size() >= 2) {
                         has_tip = true;
                         seq_to = rv.as_i64(0);
                         tip_b = rv.as_bytes(1);
                     }
                 }, false},
                {"SELECT COALESCE(MAX(seq_to), 0) FROM public.v1_audit_checkpoint", {},
                 [&](const pg::PgRowView& rv) {
                     if (rv.size() > 0 && !rv.is_null(0)) prev_to = rv.as_i64(0);
                 }, false},
            }};
            conn.get().execute_pipeline_discard(rpipe);
            if (!has_tip) throw BusinessError(Rejection::Conflict, "No audit entries to checkpoint.");
        } // DB connection returned to pool BEFORE ML-DSA-65 sign + verify-after-sign!

        // Phase 2: Sign checkpoint outside DB connection/tx!
        tip_hex = to_lower_hex(tip_b);
        std::string sig_hex;
        std::string kid;
        const std::string cp_msg = std::format("fsus:audit-checkpoint:v3|{}|{}|{}", prev_to, seq_to, tip_hex);
        if (auto signer = runtime.get_pq_signer(); signer && signer->ready()) {
            // Bank-grade ML-DSA-65 signature with mandatory verify-after-sign fault injection guard
            auto pq_sig = signer->sign_ml_dsa_65(as_bytes(cp_msg), as_bytes("fsus:audit-checkpoint:v3"), true);
            sig_hex = to_lower_hex(pq_sig);
            kid = std::string(signer->key_id());
        } else {
            sig_hex = to_lower_hex(crypto::hmac_sha384(runtime.audit_hmac_key(), as_bytes(cp_msg)));
            kid = "hmac-sha384-v3";
        }

        // Phase 3: Ultra-short 1-RTT fused protected insert!
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        const std::array<pg::PgParam, 5> cp_p = {
            pg::PgParam::i64(prev_to),
            pg::PgParam::i64(seq_to),
            pg::PgParam::bytea_view(tip_b),
            pg::PgParam::text_view(sig_hex),
            pg::PgParam::text_view(kid),
        };
        cp_id = runtime.lease.run_protected_returning_i64_on(conn.get(),
            "INSERT INTO public.v1_audit_checkpoint (seq_from, seq_to, tip_sha384, signature_hex, key_id) "
            "VALUES ($1, $2, $3, $4, $5) RETURNING id",
            cp_p);
        return aeds_json_resp(json::obj("checkpointId", cp_id, "seqTo", seq_to, "tipSha384", tip_hex));
    }, {RatePolicy::Command, true});
}

} // namespace fsus::server
