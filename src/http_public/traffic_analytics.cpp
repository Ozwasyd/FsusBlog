module;

#if defined(__x86_64__) || defined(_M_X64)
#include <emmintrin.h>
#endif

module fsus.server.context;

import std;
import fsus.types;
import fsus.secure_mem;
import fsus.crypto;
import fsus.sys;
import fsus.pg;
import fsus.http;

namespace fsus::server {

namespace {

constexpr std::uint64_t hash_region_sv(std::string_view sv) noexcept {
    std::uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : sv) {
        h ^= static_cast<std::uint64_t>(c);
        h *= 1099511628211ULL;
    }
    return h ^ (h >> 33);
}

[[nodiscard]] constexpr char ascii_lower(char c) noexcept {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + ('a' - 'A')) : c;
}

enum UserAgentMatch : std::uint16_t {
    UaFeed = 1u << 0,
    UaBot = 1u << 1,
    UaAndroid = 1u << 2,
    UaMobile = 1u << 3,
    UaTablet = 1u << 4,
    UaHandheld = 1u << 5,
    UaDesktop = 1u << 6,
    UaEdge = 1u << 7,
    UaFirefox = 1u << 8,
    UaChrome = 1u << 9,
    UaSafari = 1u << 10,
};

struct UserAgentRuleGroup {
    UserAgentMatch match;
    std::initializer_list<std::string_view> patterns;
};

constexpr UserAgentRuleGroup kUserAgentGroups[] = {
    {UaFeed, {
        "feedly", "inoreader", "netnewswire", "freshrss", "miniflux", "reeder",
        "newsblur", "tiny tiny rss", "ttrss", "folo", "follow/", "feedbin",
        "bazqux", "the old reader", "feedfetcher", "rss",
    }},
    {UaBot, {
        "bot", "spider", "crawler", "slurp", "curl/", "wget/",
        "python-requests", "python-urllib", "httpx", "go-http-client", "axios/",
        "node-fetch", "undici", "scrapy", "headlesschrome", "playwright",
        "puppeteer", "lighthouse", "facebookexternalhit", "twitterbot",
        "linkedinbot", "discordbot", "telegrambot", "whatsapp", "slackbot",
        "applebot", "gptbot", "claudebot", "anthropic-ai", "bytespider",
        "uptime", "pingdom",
    }},
    {UaAndroid, {"android"}},
    {UaMobile, {"mobile", "mobi"}},
    {UaTablet, {"ipad", "tablet"}},
    {UaHandheld, {"iphone", "ipod", "windows phone"}},
    {UaDesktop, {"windows", "macintosh", "mac os x", "linux", "x11", "cros"}},
    {UaEdge, {"edg/", "edga/", "edgios/", "edge/"}},
    {UaFirefox, {"firefox/", "fxios/"}},
    {UaChrome, {"chrome/", "crios/", "chromium/"}},
    {UaSafari, {"safari/"}},
};

constexpr auto kUserAgentAlphabet = []() consteval {
    struct Alphabet {
        std::array<std::uint8_t, 256> column{};
        std::size_t size = 1; // Bytes outside the effective alphabet return to the root.
    } alphabet;
    for (const auto& [match, patterns] : kUserAgentGroups) {
        for (const auto pattern : patterns) {
            for (char raw : pattern) {
                const auto c = static_cast<unsigned char>(ascii_lower(raw));
                if (alphabet.column[c] != 0) continue;
                alphabet.column[c] = static_cast<std::uint8_t>(alphabet.size++);
                if (c >= 'a' && c <= 'z') alphabet.column[c - 'a' + 'A'] = alphabet.column[c];
            }
        }
    }
    return alphabet;
}();

struct UserAgentState {
    std::array<std::uint16_t, kUserAgentAlphabet.size> next{};
    std::uint16_t matches = 0;
};

consteval auto make_user_agent_dfa() {
    constexpr auto trie = []() consteval {
        constexpr std::size_t max_states = []() consteval {
            std::size_t count = 1;
            for (const auto& [match, patterns] : kUserAgentGroups) {
                for (const auto pattern : patterns) count += pattern.size();
            }
            return count;
        }();
        static_assert(max_states <= std::numeric_limits<std::uint16_t>::max());
        struct Trie {
            std::array<UserAgentState, max_states> states{};
            std::uint16_t size = 1; // State zero is the root.
        } result;
        for (const auto& [match, patterns] : kUserAgentGroups) {
            for (const auto pattern : patterns) {
                std::uint16_t index = 0;
                for (unsigned char c : pattern) {
                    auto& next = result.states[index].next[kUserAgentAlphabet.column[c]];
                    if (next == 0) next = result.size++;
                    index = next;
                }
                result.states[index].matches |= match;
            }
        }
        return result;
    }();

    std::array<UserAgentState, trie.size> states{};
    std::copy_n(trie.states.begin(), states.size(), states.begin());
    std::array<std::uint16_t, trie.size> fallback{};
    std::array<std::uint16_t, trie.size> queue{};
    std::size_t end = 0;
    for (const auto child : states[0].next) {
        if (child != 0) queue[end++] = child;
    }
    // Complete fallback edges breadth-first and inherit the suffix's matches.
    for (std::size_t pos = 0; pos < end; ++pos) {
        const auto index = queue[pos];
        auto& state = states[index];
        const auto& suffix = states[fallback[index]];
        state.matches |= suffix.matches;
        for (std::size_t column = 0; column < state.next.size(); ++column) {
            auto& next = state.next[column];
            if (next != 0) {
                fallback[next] = suffix.next[column];
                queue[end++] = next;
            } else {
                next = suffix.next[column];
            }
        }
    }
    return states;
}

constexpr auto kUserAgentDfa = make_user_agent_dfa();

#if defined(__x86_64__) || defined(_M_X64)
// Intern identical transition rows at compile time. For each input byte the
// packed cell carries both the next row offset and all matches of the destination;
// the hot scan needs one dependent table load rather than a row multiply and
// two dependent loads. Hashes only accelerate exact row equality checks.
constexpr auto kUserAgentRows = []() consteval {
    struct Rows {
        std::array<std::uint16_t, kUserAgentDfa.size()> row{};
        std::array<std::uint16_t, kUserAgentDfa.size()> representative{};
        std::size_t size = 0;
    } rows;
    std::array<std::uint64_t, kUserAgentDfa.size()> hashes{};
    for (std::size_t state = 0; state < kUserAgentDfa.size(); ++state) {
        const auto& edges = kUserAgentDfa[state].next;
        std::uint64_t hash = 14695981039346656037ULL;
        for (auto edge : edges) hash = (hash ^ edge) * 1099511628211ULL;
        std::size_t row = 0;
        while (row < rows.size &&
               (hashes[row] != hash || edges != kUserAgentDfa[rows.representative[row]].next)) {
            ++row;
        }
        if (row == rows.size) {
            rows.representative[row] = static_cast<std::uint16_t>(state);
            hashes[row] = hash;
            ++rows.size;
        }
        rows.row[state] = static_cast<std::uint16_t>(row);
    }
    return rows;
}();
constexpr auto kPackedUserAgentDfa = []() consteval {
    constexpr std::size_t columns = kUserAgentAlphabet.size;
    static_assert(kUserAgentRows.size * columns <= 65536);
    std::array<std::uint32_t, kUserAgentRows.size * columns> entries{};
    for (std::size_t row = 0; row < kUserAgentRows.size; ++row) {
        const auto& edges = kUserAgentDfa[kUserAgentRows.representative[row]].next;
        for (std::size_t column = 0; column < columns; ++column) {
            const auto next = edges[column];
            entries[row * columns + column] =
                static_cast<std::uint32_t>(kUserAgentRows.row[next] * columns) |
                (static_cast<std::uint32_t>(kUserAgentDfa[next].matches) << 16);
        }
    }
    return entries;
}();
#endif

[[nodiscard]] bool is_valid_region_code(std::string_view code) noexcept {
    if (code == "unknown") return true;
    if (code.size() < 2 || code.size() > 6) return false;
    auto is_upper = [](char c) { return c >= 'A' && c <= 'Z'; };
    auto is_alnum_upper = [](char c) { return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'); };
    if (!is_upper(code[0]) || !is_upper(code[1])) return false;
    if (code.size() == 2) return true;
    if (code[2] != '-' || code.size() < 4 || code.size() > 6) return false;
    for (std::size_t i = 3; i < code.size(); ++i) {
        if (!is_alnum_upper(code[i])) return false;
    }
    return true;
}

[[nodiscard]] bool parse_positive_id_segment(std::string_view seg, std::int32_t& out) noexcept {
    if (seg.empty() || seg.size() > 10 || seg[0] == '0') return false;
    std::int64_t val = 0;
    auto [p, ec] = std::from_chars(seg.data(), seg.data() + seg.size(), val);
    if (ec != std::errc{} || p != seg.data() + seg.size() || val <= 0 || val > 2'147'483'647LL) {
        return false;
    }
    out = static_cast<std::int32_t>(val);
    return true;
}

[[nodiscard]] std::string normalize_host_for_compare(std::string_view raw) {
    while (!raw.empty() && (raw.front() == ' ' || raw.front() == '\t')) raw.remove_prefix(1);
    while (!raw.empty() && (raw.back() == ' ' || raw.back() == '\t')) raw.remove_suffix(1);
    if (const auto colon = raw.find(':'); colon != std::string_view::npos) {
        raw = raw.substr(0, colon);
    }
    std::string out;
    out.reserve(raw.size());
    for (char c : raw) out.push_back(ascii_lower(c));
    while (!out.empty() && out.back() == '.') out.pop_back();
    if (out.starts_with("www.") && out.size() > 4) {
        out.erase(0, 4);
    }
    return out;
}

[[nodiscard]] bool is_search_engine_domain(std::string_view host) noexcept {
    if (host == "google.com" || host.starts_with("google.") || host.ends_with(".google.com") ||
        host == "bing.com" || host.ends_with(".bing.com") ||
        host == "baidu.com" || host.ends_with(".baidu.com") ||
        host == "duckduckgo.com" || host.ends_with(".duckduckgo.com") ||
        host == "yandex.com" || host == "yandex.ru" || host.starts_with("yandex.") ||
        host == "sogou.com" || host.ends_with(".sogou.com") ||
        host == "so.com" || host.ends_with(".so.com") ||
        host == "ecosia.org" || host.ends_with(".ecosia.org") ||
        host == "kagi.com" || host.ends_with(".kagi.com") ||
        host == "search.brave.com" ||
        host == "startpage.com" || host.ends_with(".startpage.com") ||
        host == "qwant.com" || host.ends_with(".qwant.com") ||
        host == "naver.com" || host.ends_with(".naver.com") ||
        host == "sm.cn" || host.ends_with(".sm.cn") ||
        host == "search.yahoo.com" || host.starts_with("search.yahoo.") || host == "yahoo.co.jp") {
        return true;
    }
    return false;
}

[[nodiscard]] std::string format_utc_day(std::int64_t day_epoch) {
    const auto sd = std::chrono::sys_days{std::chrono::days{day_epoch}};
    return std::format("{:%Y-%m-%d}", sd);
}

[[nodiscard]] std::string format_utc_hour_iso(std::int64_t hour_epoch) {
    const auto tp = std::chrono::sys_time<std::chrono::hours>{std::chrono::hours{hour_epoch}};
    return std::format("{:%Y-%m-%dT%H:00:00Z}", tp);
}

struct EndpointV6 {
    IpCidrTable::IpV6Addr addr{};
    bool overflow = false; // true represents 2^128 (exclusive upper bound past ffff:...:ffff)
    auto operator<=>(const EndpointV6& o) const noexcept {
        if (overflow != o.overflow) return overflow <=> o.overflow;
        return addr <=> o.addr;
    }
    bool operator==(const EndpointV6& o) const noexcept = default;
};

[[nodiscard]] EndpointV6 add_one_v6(IpCidrTable::IpV6Addr a) noexcept {
    if (a.lo != ~0ULL) {
        return EndpointV6{{a.hi, a.lo + 1ULL}, false};
    }
    if (a.hi != ~0ULL) {
        return EndpointV6{{a.hi + 1ULL, 0ULL}, false};
    }
    return EndpointV6{{0ULL, 0ULL}, true};
}

[[nodiscard]] IpCidrTable::IpV6Addr sub_one_v6(EndpointV6 e) noexcept {
    if (e.overflow) return {~0ULL, ~0ULL};
    if (e.addr.lo != 0ULL) return {e.addr.hi, e.addr.lo - 1ULL};
    return {e.addr.hi - 1ULL, ~0ULL};
}

struct Span128 {
    std::uint64_t hi = 0;
    std::uint64_t lo = 0;
    auto operator<=>(const Span128&) const noexcept = default;
};

[[nodiscard]] Span128 sub_v6(IpCidrTable::IpV6Addr a, IpCidrTable::IpV6Addr b) noexcept {
    const std::uint64_t lo = a.lo - b.lo;
    const std::uint64_t borrow = (a.lo < b.lo) ? 1ULL : 0ULL;
    const std::uint64_t hi = a.hi - b.hi - borrow;
    return Span128{hi, lo};
}

} // namespace

std::optional<std::string_view> normalize_public_traffic_path_into(std::string_view raw_path, char (&buf)[64]) noexcept {
    if (raw_path.empty() || raw_path.size() > 256 || raw_path[0] != '/') return std::nullopt;
    if (const auto q = raw_path.find_first_of("?#"); q != std::string_view::npos) {
        raw_path = raw_path.substr(0, q);
    }
    while (raw_path.size() > 1 && raw_path.back() == '/') {
        raw_path.remove_suffix(1);
    }
    if (raw_path == "/" || raw_path == "/archive" || raw_path == "/search" ||
        raw_path == "/about" || raw_path == "/privacy" ||
        raw_path == "/guidelines" || raw_path == "/copyright") {
        return raw_path;
    }
    auto format_prefix_id = [&](std::string_view prefix, std::int32_t id) noexcept -> std::string_view {
        std::memcpy(buf, prefix.data(), prefix.size());
        auto [end, ec] = std::to_chars(buf + prefix.size(), buf + sizeof(buf), id);
        return (ec == std::errc{}) ? std::string_view(buf, static_cast<std::size_t>(end - buf)) : std::string_view{};
    };
    std::int32_t id = 0;
    if (raw_path.starts_with("/article/") && parse_positive_id_segment(raw_path.substr(9), id)) {
        return format_prefix_id("/article/", id);
    }
    if (raw_path.starts_with("/articles/") && parse_positive_id_segment(raw_path.substr(10), id)) {
        return format_prefix_id("/article/", id);
    }
    if (raw_path.starts_with("/category/") && parse_positive_id_segment(raw_path.substr(10), id)) {
        return format_prefix_id("/category/", id);
    }
    if (raw_path.starts_with("/tag/") && parse_positive_id_segment(raw_path.substr(5), id)) {
        return format_prefix_id("/tag/", id);
    }
    return std::nullopt;
}

std::optional<std::string> normalize_public_traffic_path(std::string_view raw_path) {
    char buf[64];
    if (auto sv = normalize_public_traffic_path_into(raw_path, buf)) {
        return std::string(*sv);
    }
    return std::nullopt;
}

std::optional<std::string_view> classify_feed_path(std::string_view raw_path) noexcept {
    if (const auto q = raw_path.find_first_of("?#"); q != std::string_view::npos) {
        raw_path = raw_path.substr(0, q);
    }
    if (raw_path == "/feed/rss.xml" || raw_path == "/rss.xml" || raw_path == "/api/Article/rss") {
        return "rss";
    }
    if (raw_path == "/feed/atom.xml" || raw_path == "/atom.xml") {
        return "atom";
    }
    if (raw_path == "/feed/feed.json" || raw_path == "/feed.json") {
        return "json";
    }
    return std::nullopt;
}

std::string normalize_traffic_host(std::string_view raw_host) {
    return normalize_host_for_compare(raw_host);
}

std::string_view classify_referrer_into_uncached(std::string_view referer_hdr,
                                                std::string_view normalized_public_host,
                                                char (&buf)[128],
                                                TrafficChannel& out_channel) noexcept {
    out_channel = TrafficChannel::Direct;
    while (!referer_hdr.empty() && (referer_hdr.front() == ' ' || referer_hdr.front() == '\t')) {
        referer_hdr.remove_prefix(1);
    }
    if (referer_hdr.size() < 8) return "direct";

    std::size_t host_start = 0;
    if (ascii_lower(referer_hdr[0]) == 'h' && ascii_lower(referer_hdr[1]) == 't' &&
        ascii_lower(referer_hdr[2]) == 't' && ascii_lower(referer_hdr[3]) == 'p') {
        if (referer_hdr.substr(4, 3) == "://") {
            host_start = 7;
        } else if (ascii_lower(referer_hdr[4]) == 's' && referer_hdr.substr(5, 3) == "://") {
            host_start = 8;
        } else {
            return "direct";
        }
    } else {
        return "direct";
    }

    std::string_view rest = referer_hdr.substr(host_start);
    const std::size_t auth_end = rest.find_first_of("/?#");
    std::string_view authority = (auth_end == std::string_view::npos) ? rest : rest.substr(0, auth_end);
    if (const auto at = authority.rfind('@'); at != std::string_view::npos) {
        authority = authority.substr(at + 1);
    }
    if (authority.empty() || authority.front() == '[') return "direct"; // reject IPv6 literal referer
    if (const auto colon = authority.find(':'); colon != std::string_view::npos) {
        authority = authority.substr(0, colon);
    }
    if (authority.empty() || authority.size() > 128) return "direct";

    std::size_t len = 0;
    bool has_alpha = false;
    bool has_dot = false;
    for (char c : authority) {
        const char lc = ascii_lower(c);
        if (lc >= 'a' && lc <= 'z') {
            has_alpha = true;
            buf[len++] = lc;
        } else if ((lc >= '0' && lc <= '9') || lc == '-' || lc == '.') {
            if (lc == '.') has_dot = true;
            buf[len++] = lc;
        } else {
            return "direct";
        }
    }
    while (len > 0 && buf[len - 1] == '.') --len;
    std::string_view host(buf, len);
    if (host.starts_with("www.") && host.size() > 4) host.remove_prefix(4);
    if (host.empty() || host.front() == '.' || host.front() == '-' || host.back() == '-' ||
        host.find("..") != std::string_view::npos || !has_alpha || (!has_dot && host != "localhost")) {
        return "direct";
    }

    if (!normalized_public_host.empty() && host == normalized_public_host) {
        return "direct";
    }

    out_channel = is_search_engine_domain(host) ? TrafficChannel::Search : TrafficChannel::Referral;
    return host;
}

std::string_view classify_referrer_into(std::string_view referer_hdr,
                                        std::string_view normalized_public_host,
                                        char (&buf)[128],
                                        TrafficChannel& out_channel) noexcept {
    constexpr std::size_t kRefererMax = 256;
    constexpr std::size_t kHostMax = 128;
    thread_local bool cached_valid = false;
    thread_local std::uint16_t cached_referer_len = 0;
    thread_local std::uint8_t cached_host_len = 0;
    thread_local std::uint8_t cached_domain_len = 0;
    thread_local TrafficChannel cached_channel = TrafficChannel::Direct;
    thread_local char cached_referer[kRefererMax]{};
    thread_local char cached_host[kHostMax]{};
    thread_local char cached_domain[kHostMax]{};
    if (cached_valid && cached_referer_len == referer_hdr.size() &&
        cached_host_len == normalized_public_host.size() &&
        referer_hdr.size() <= kRefererMax && normalized_public_host.size() <= kHostMax &&
        std::memcmp(cached_referer, referer_hdr.data(), referer_hdr.size()) == 0 &&
        std::memcmp(cached_host, normalized_public_host.data(), normalized_public_host.size()) == 0) {
        out_channel = cached_channel;
        if (cached_domain_len == 6 && std::memcmp(cached_domain, "direct", 6) == 0) return "direct";
        std::memcpy(buf, cached_domain, cached_domain_len);
        return std::string_view(buf, cached_domain_len);
    }

    const auto domain = classify_referrer_into_uncached(referer_hdr, normalized_public_host, buf, out_channel);
    if (referer_hdr.size() <= kRefererMax && normalized_public_host.size() <= kHostMax &&
        domain.size() <= kHostMax) {
        if (!referer_hdr.empty()) std::memcpy(cached_referer, referer_hdr.data(), referer_hdr.size());
        if (!normalized_public_host.empty()) {
            std::memcpy(cached_host, normalized_public_host.data(), normalized_public_host.size());
        }
        std::memcpy(cached_domain, domain.data(), domain.size());
        cached_referer_len = static_cast<std::uint16_t>(referer_hdr.size());
        cached_host_len = static_cast<std::uint8_t>(normalized_public_host.size());
        cached_domain_len = static_cast<std::uint8_t>(domain.size());
        cached_channel = out_channel;
        cached_valid = true;
    } else {
        cached_valid = false;
    }
    return domain;
}

TrafficReferrerInfo classify_referrer(std::string_view referer_hdr, std::string_view public_host) {
    char own_buf[128];
    std::string_view raw = public_host;
    while (!raw.empty() && (raw.front() == ' ' || raw.front() == '\t')) raw.remove_prefix(1);
    while (!raw.empty() && (raw.back() == ' ' || raw.back() == '\t')) raw.remove_suffix(1);
    if (const auto colon = raw.find(':'); colon != std::string_view::npos) raw = raw.substr(0, colon);
    std::string_view norm_own;
    std::string own_fallback;
    if (raw.size() <= sizeof(own_buf)) {
        std::size_t olen = 0;
        for (char c : raw) own_buf[olen++] = ascii_lower(c);
        while (olen > 0 && own_buf[olen - 1] == '.') --olen;
        norm_own = std::string_view(own_buf, olen);
        if (norm_own.starts_with("www.") && norm_own.size() > 4) norm_own.remove_prefix(4);
    } else {
        own_fallback = normalize_host_for_compare(public_host);
        norm_own = own_fallback;
    }
    char host_buf[128];
    TrafficChannel ch = TrafficChannel::Direct;
    const std::string_view dom = classify_referrer_into(referer_hdr, norm_own, host_buf, ch);
    return TrafficReferrerInfo{ch, std::string(dom)};
}

namespace {
struct UserAgentCache {
    static constexpr std::size_t Max = 256;
    bool valid = false;
    std::uint16_t len = 0;
    char ua[Max]{};
    TrafficClientInfo info{};
};
// Keep the scan and cache refill out of the repeated-header hit path.
#if defined(__x86_64__) || defined(_M_X64)
[[gnu::noinline]]
#endif
static TrafficClientInfo classify_user_agent_miss(std::string_view ua, UserAgentCache& cache) noexcept {
    TrafficClientInfo info{TrafficDevice::Other, TrafficBrowser::Bot, true};
    if (!ua.empty()) {
#if defined(__x86_64__) || defined(_M_X64)
        std::uint32_t transition = 0;
        std::uint32_t match_bits = 0;
        for (unsigned char c : ua) {
            transition = kPackedUserAgentDfa[(transition & 0xffffu) + kUserAgentAlphabet.column[c]];
            match_bits |= transition;
        }
        const auto matches = static_cast<std::uint16_t>(match_bits >> 16);
#else
        std::uint16_t index = 0;
        std::uint16_t matches = 0;
        for (unsigned char c : ua) {
            index = kUserAgentDfa[index].next[kUserAgentAlphabet.column[c]];
            matches |= kUserAgentDfa[index].matches;
        }
#endif

        if ((matches & UaFeed) != 0) {
            info = TrafficClientInfo{TrafficDevice::Other, TrafficBrowser::FeedReader, true};
        } else if ((matches & UaBot) != 0) {
            info = TrafficClientInfo{TrafficDevice::Other, TrafficBrowser::Bot, true};
        } else {
            const bool mobile = (matches & UaMobile) != 0;
            TrafficDevice dev = TrafficDevice::Other;
            if ((matches & UaTablet) != 0 || ((matches & UaAndroid) != 0 && !mobile)) {
                dev = TrafficDevice::Tablet;
            } else if (mobile || (matches & UaHandheld) != 0) {
                dev = TrafficDevice::Mobile;
            } else if ((matches & UaDesktop) != 0) {
                dev = TrafficDevice::Desktop;
            }

            TrafficBrowser br = TrafficBrowser::Other;
            if ((matches & UaEdge) != 0) {
                br = TrafficBrowser::Edge;
            } else if ((matches & UaFirefox) != 0) {
                br = TrafficBrowser::Firefox;
            } else if ((matches & UaChrome) != 0) {
                br = TrafficBrowser::Chrome;
            } else if ((matches & UaSafari) != 0) {
                br = TrafficBrowser::Safari;
            }
            info = TrafficClientInfo{dev, br, false};
        }
    }

    if (ua.size() <= UserAgentCache::Max) {
        if (!ua.empty()) std::memcpy(cache.ua, ua.data(), ua.size());
        cache.len = static_cast<std::uint16_t>(ua.size());
        cache.info = info;
        cache.valid = true;
    } else {
        cache.valid = false;
    }
    return info;
}

#if defined(__x86_64__) || defined(_M_X64)
[[nodiscard]] static inline bool equal_cached_user_agent(const char* a, const char* b, std::size_t n) noexcept {
    // Both views contain n bytes; overlapping the last vector avoids a scalar tail.
    if (n >= 16) {
        auto diff_at = [](const char* x, const char* y) noexcept {
            return _mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i_u*>(x)),
                                 _mm_loadu_si128(reinterpret_cast<const __m128i_u*>(y)));
        };
        __m128i diff = _mm_setzero_si128();
        for (std::size_t i = 0; i + 64 <= n; i += 64) {
            diff = _mm_or_si128(diff, _mm_or_si128(
                _mm_or_si128(diff_at(a + i, b + i), diff_at(a + i + 16, b + i + 16)),
                _mm_or_si128(diff_at(a + i + 32, b + i + 32), diff_at(a + i + 48, b + i + 48))));
        }
        for (std::size_t i = n & ~std::size_t{63}; i + 16 <= n; i += 16) {
            diff = _mm_or_si128(diff, diff_at(a + i, b + i));
        }
        if ((n & 15u) != 0) diff = _mm_or_si128(diff, diff_at(a + n - 16, b + n - 16));
        return _mm_movemask_epi8(_mm_cmpeq_epi8(diff, _mm_setzero_si128())) == 0xffff;
    }
    if (n >= 8) return std::memcmp(a, b, 8) == 0 && std::memcmp(a + n - 8, b + n - 8, 8) == 0;
    if (n >= 4) return std::memcmp(a, b, 4) == 0 && std::memcmp(a + n - 4, b + n - 4, 4) == 0;
    if (n >= 2) return std::memcmp(a, b, 2) == 0 && std::memcmp(a + n - 2, b + n - 2, 2) == 0;
    return n == 0 || a[0] == b[0];
}
#endif

} // namespace

TrafficClientInfo classify_user_agent(std::string_view ua) noexcept {
    thread_local UserAgentCache cache{};
    // A valid cached length was written only for values at most Max bytes.
    if (cache.valid && cache.len == ua.size() &&
#if defined(__x86_64__) || defined(_M_X64)
        equal_cached_user_agent(cache.ua, ua.data(), ua.size())) {
#else
        (ua.empty() || std::memcmp(cache.ua, ua.data(), ua.size()) == 0)) {
#endif
        return cache.info;
    }
    return classify_user_agent_miss(ua, cache);
}

// =============================================================================
// TrafficRegionMatcher (IPv4 /16 L1 + IPv6 Disjoint Longest-Prefix-First)
// =============================================================================
bool TrafficRegionMatcher::load_from_file(std::string_view path, SiteTrafficAggregator& agg) {
    if (path.empty() || !sys::stat_path(path).exists) return false;
    std::ifstream in{std::string(path)};
    if (!in) return false;
    return load_from_stream(in, agg);
}

bool TrafficRegionMatcher::load_from_stream(std::istream& in, SiteTrafficAggregator& agg) {
    intervals_v4_.clear();
    l1_direct_.clear();
    l1_slices_.clear();
    intervals_v6_.clear();

    struct RawV4 {
        std::uint32_t lo = 0;
        std::uint32_t hi = 0;
        std::uint32_t region_idx = 0;
    };
    struct RawV6 {
        IpCidrTable::IpV6Addr lo{};
        IpCidrTable::IpV6Addr hi{};
        std::uint32_t region_idx = 0;
    };

    std::unordered_map<std::string, std::uint32_t> region_ids;
    std::vector<RawV4> raw_v4;
    std::vector<RawV6> raw_v6;

    std::string line;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == '#') continue;
        const auto comma = line.find(',');
        if (comma == std::string::npos) continue;
        std::string_view cidr_sv(line.data(), comma);
        while (!cidr_sv.empty() && (cidr_sv.front() == ' ' || cidr_sv.front() == '\t')) cidr_sv.remove_prefix(1);
        while (!cidr_sv.empty() && (cidr_sv.back() == ' ' || cidr_sv.back() == '\t')) cidr_sv.remove_suffix(1);
        std::string code = line.substr(comma + 1);
        while (!code.empty() && (code.back() == '\r' || code.back() == ' ' || code.back() == '\t')) code.pop_back();
        std::size_t lead = 0;
        while (lead < code.size() && (code[lead] == ' ' || code[lead] == '\t')) ++lead;
        if (lead > 0) code.erase(0, lead);
        if (cidr_sv.empty() || code.empty() || !is_valid_region_code(code)) continue;

        auto get_region_id = [&]() -> std::uint32_t {
            auto [it, inserted] = region_ids.emplace(code, 0u);
            if (inserted) {
                const std::size_t idx = agg.register_region(code);
                it->second = (idx < SiteTrafficAggregator::MaxRegions) ? static_cast<std::uint32_t>(idx) : 0u;
            }
            return it->second;
        };

        if (cidr_sv.find(':') != std::string_view::npos) {
            auto range6 = IpCidrTable::parse_cidr_v6(cidr_sv);
            if (!range6) continue;
            raw_v6.push_back(RawV6{range6->first, range6->second, get_region_id()});
        } else {
            const auto slash = cidr_sv.find('/');
            const std::string_view ip_part = (slash == std::string_view::npos) ? cidr_sv : cidr_sv.substr(0, slash);
            int prefix = 32;
            if (slash != std::string_view::npos) {
                const auto psv = cidr_sv.substr(slash + 1);
                auto [p, ec] = std::from_chars(psv.data(), psv.data() + psv.size(), prefix);
                if (ec != std::errc{} || p != psv.data() + psv.size() || prefix < 0 || prefix > 32) continue;
            }
            auto ip = IpCidrTable::parse_ipv4(ip_part);
            if (!ip) continue;
            const std::uint32_t mask = (prefix == 0) ? 0u : (~0u << (32 - prefix));
            const std::uint32_t lo = *ip & mask;
            const std::uint32_t hi = lo | (~mask);
            raw_v4.push_back(RawV4{lo, hi, get_region_id()});
        }
    }

    if (!raw_v4.empty()) {
        std::sort(raw_v4.begin(), raw_v4.end(), [](const RawV4& a, const RawV4& b) {
            return a.lo < b.lo || (a.lo == b.lo && a.hi < b.hi);
        });
        std::vector<std::uint64_t> pts;
        pts.reserve(raw_v4.size() * 2);
        for (const auto& rc : raw_v4) {
            pts.push_back(rc.lo);
            pts.push_back(static_cast<std::uint64_t>(rc.hi) + 1ULL);
        }
        std::sort(pts.begin(), pts.end());
        pts.erase(std::unique(pts.begin(), pts.end()), pts.end());

        struct ActiveV4 {
            std::uint32_t span = 0;
            std::uint32_t hi = 0;
            std::uint32_t region_idx = 0;
            bool operator>(const ActiveV4& o) const noexcept { return span > o.span; }
        };
        std::priority_queue<ActiveV4, std::vector<ActiveV4>, std::greater<ActiveV4>> active;
        std::size_t ri = 0;
        for (std::size_t pi = 0; pi + 1 < pts.size(); ++pi) {
            const std::uint64_t seg_lo = pts[pi];
            const std::uint64_t seg_hi = pts[pi + 1] - 1ULL;
            while (ri < raw_v4.size() && raw_v4[ri].lo == seg_lo) {
                const auto& rc = raw_v4[ri++];
                active.push(ActiveV4{rc.hi - rc.lo, rc.hi, rc.region_idx});
            }
            while (!active.empty() && active.top().hi < seg_lo) active.pop();
            if (active.empty()) continue;
            const std::uint32_t reg = active.top().region_idx;
            if (!intervals_v4_.empty() &&
                intervals_v4_.back().region_idx == reg &&
                static_cast<std::uint64_t>(intervals_v4_.back().hi) + 1ULL == seg_lo) {
                intervals_v4_.back().hi = static_cast<std::uint32_t>(seg_hi);
            } else {
                intervals_v4_.push_back(IntervalV4{
                    static_cast<std::uint32_t>(seg_lo), static_cast<std::uint32_t>(seg_hi), reg});
            }
        }

        constexpr std::uint32_t kEmptyBucket = 0xFFFFFFFFu;
        std::vector<BucketSlice> bucket_slices(65536, BucketSlice{kEmptyBucket, 0});
        for (std::uint32_t idx = 0; idx < intervals_v4_.size(); ++idx) {
            const auto& iv = intervals_v4_[idx];
            const std::uint32_t b_lo = iv.lo >> 16;
            const std::uint32_t b_hi = iv.hi >> 16;
            for (std::uint32_t b = b_lo; b <= b_hi; ++b) {
                if (bucket_slices[b].begin == kEmptyBucket) bucket_slices[b].begin = idx;
                bucket_slices[b].end = idx + 1;
            }
        }
        l1_direct_.assign(65536, 0u);
        for (std::uint32_t b = 0; b < 65536; ++b) {
            const auto sl = bucket_slices[b];
            if (sl.begin == kEmptyBucket) continue;
            if (sl.end - sl.begin == 1u) {
                const auto& iv = intervals_v4_[sl.begin];
                const std::uint32_t b_lo = b << 16;
                const std::uint32_t b_hi = b_lo | 0xFFFFu;
                if (iv.lo <= b_lo && iv.hi >= b_hi && (iv.region_idx & 0x80000000u) == 0u) {
                    l1_direct_[b] = iv.region_idx;
                    continue;
                }
            }
            const std::uint32_t slice_idx = static_cast<std::uint32_t>(l1_slices_.size());
            l1_slices_.push_back(sl);
            l1_direct_[b] = 0x80000000u | slice_idx;
        }
    }

    if (!raw_v6.empty()) {
        std::sort(raw_v6.begin(), raw_v6.end(), [](const RawV6& a, const RawV6& b) {
            return a.lo < b.lo || (a.lo == b.lo && a.hi < b.hi);
        });
        std::vector<EndpointV6> pts;
        pts.reserve(raw_v6.size() * 2);
        for (const auto& rc : raw_v6) {
            pts.push_back(EndpointV6{rc.lo, false});
            pts.push_back(add_one_v6(rc.hi));
        }
        std::sort(pts.begin(), pts.end());
        pts.erase(std::unique(pts.begin(), pts.end()), pts.end());

        struct ActiveV6 {
            Span128 span{};
            IpCidrTable::IpV6Addr hi{};
            std::uint32_t region_idx = 0;
            bool operator>(const ActiveV6& o) const noexcept { return span > o.span; }
        };
        std::priority_queue<ActiveV6, std::vector<ActiveV6>, std::greater<ActiveV6>> active;
        std::size_t ri = 0;
        for (std::size_t pi = 0; pi + 1 < pts.size(); ++pi) {
            if (pts[pi].overflow) break;
            const IpCidrTable::IpV6Addr seg_lo = pts[pi].addr;
            const IpCidrTable::IpV6Addr seg_hi = sub_one_v6(pts[pi + 1]);
            while (ri < raw_v6.size() && raw_v6[ri].lo == seg_lo) {
                const auto& rc = raw_v6[ri++];
                active.push(ActiveV6{sub_v6(rc.hi, rc.lo), rc.hi, rc.region_idx});
            }
            while (!active.empty() && active.top().hi < seg_lo) active.pop();
            if (active.empty()) continue;
            const std::uint32_t reg = active.top().region_idx;
            if (!intervals_v6_.empty() && intervals_v6_.back().region_idx == reg) {
                const auto next_after_prev = add_one_v6(intervals_v6_.back().hi);
                if (!next_after_prev.overflow && next_after_prev.addr == seg_lo) {
                    intervals_v6_.back().hi = seg_hi;
                    continue;
                }
            }
            intervals_v6_.push_back(IntervalV6{seg_lo, seg_hi, reg});
        }
    }

    return !empty();
}

std::size_t TrafficRegionMatcher::lookup_v4(std::uint32_t ip) const noexcept {
    if (l1_direct_.empty()) return 0;
    const std::uint32_t entry = l1_direct_[ip >> 16];
    if ((entry & 0x80000000u) == 0u) return entry;
    const BucketSlice sl = l1_slices_[entry & 0x7FFFFFFFu];
    std::size_t lo = sl.begin;
    std::size_t hi = sl.end;
    while (lo < hi) {
        const std::size_t mid = lo + ((hi - lo) >> 1);
        if (intervals_v4_[mid].lo <= ip) lo = mid + 1;
        else hi = mid;
    }
    if (lo <= sl.begin) return 0;
    const auto& iv = intervals_v4_[lo - 1];
    return (ip <= iv.hi) ? iv.region_idx : 0;
}

std::size_t TrafficRegionMatcher::lookup_v6(IpCidrTable::IpV6Addr ip) const noexcept {
    if (intervals_v6_.empty()) return 0;
    std::size_t lo = 0;
    std::size_t hi = intervals_v6_.size();
    while (lo < hi) {
        const std::size_t mid = lo + ((hi - lo) >> 1);
        if (intervals_v6_[mid].lo <= ip) lo = mid + 1;
        else hi = mid;
    }
    if (lo == 0) return 0;
    const auto& iv = intervals_v6_[lo - 1];
    return (ip <= iv.hi) ? iv.region_idx : 0;
}

std::size_t TrafficRegionMatcher::lookup(std::string_view ip_text) const noexcept {
    if (empty() || ip_text.empty()) return 0;
    if (ip_text.find(':') == std::string_view::npos) {
        if (auto ip4 = IpCidrTable::parse_ipv4(ip_text)) {
            return lookup_v4(*ip4);
        }
        return 0;
    }
    auto ip6 = IpCidrTable::parse_ipv6(ip_text);
    if (!ip6) return 0;
    if (auto mapped_v4 = IpCidrTable::extract_ipv4_mapped_v6(*ip6); mapped_v4 && !l1_direct_.empty()) {
        if (const std::size_t r = lookup_v4(*mapped_v4); r != 0) return r;
    }
    return lookup_v6(*ip6);
}

// =============================================================================
// SiteTrafficAggregator (10-Second Sharded Multi-Dimensional Aggregation)
// =============================================================================
SiteTrafficAggregator::SiteTrafficAggregator()
    : stripes_(std::make_unique<std::array<Stripe, NumStripes>>()),
      detail_shards_(std::make_unique<std::array<DetailShard, NumStripes>>()) {
    constexpr std::string_view kUnknown = "unknown";
    regions_[0].len = static_cast<std::uint8_t>(kUnknown.size());
    std::memcpy(regions_[0].name, kUnknown.data(), kUnknown.size());
    regions_[0].state.store(2, std::memory_order_release);
    active_mask_[0].store(1ULL, std::memory_order_release);
}

std::size_t SiteTrafficAggregator::register_region(std::string_view region) noexcept {
    if (region.empty() || region == "unknown") return 0;
    if (region.size() > sizeof(RegionSlot::name)) {
        region = region.substr(0, sizeof(RegionSlot::name));
    }
    constexpr std::size_t kMask = MaxRegions - 1;
    const std::size_t start = static_cast<std::size_t>(hash_region_sv(region)) & kMask;
    for (std::size_t step = 0; step < MaxRegions; ++step) {
        const std::size_t idx = (start + step) & kMask;
        if (idx == 0) continue;
        RegionSlot& slot = regions_[idx];
        std::uint8_t st = slot.state.load(std::memory_order_acquire);
        if (st == 0) {
            std::uint8_t expected = 0;
            if (slot.state.compare_exchange_strong(expected, 1, std::memory_order_acq_rel, std::memory_order_acquire)) {
                slot.len = static_cast<std::uint8_t>(region.size());
                std::memcpy(slot.name, region.data(), region.size());
                slot.state.store(2, std::memory_order_release);
                active_mask_[idx >> 6].fetch_or(1ULL << (idx & 63u), std::memory_order_release);
                return idx;
            }
            st = expected;
        }
        while (st == 1) {
            std::this_thread::yield();
            st = slot.state.load(std::memory_order_acquire);
        }
        if (st == 2 && slot.len == region.size() && std::memcmp(slot.name, region.data(), slot.len) == 0) {
            return idx;
        }
    }
    return kInvalidRegion;
}

std::string SiteTrafficAggregator::region_name(std::size_t region_idx) const {
    if (region_idx >= MaxRegions || regions_[region_idx].state.load(std::memory_order_acquire) != 2) {
        return "unknown";
    }
    return std::string(regions_[region_idx].name, regions_[region_idx].len);
}

void SiteTrafficAggregator::record_hit_indexed(std::size_t region_idx) noexcept {
    if (region_idx >= MaxRegions) return;
    thread_local std::int64_t cached_day = 0;
    thread_local std::int64_t cached_until_ns = 0;
    const std::int64_t now_mono = monotonic_ns();
    std::int64_t utc_day = cached_day;
    if (now_mono >= cached_until_ns || utc_day == 0) [[unlikely]] {
        utc_day = std::chrono::floor<std::chrono::days>(
            std::chrono::system_clock::now()).time_since_epoch().count();
        cached_day = utc_day;
        cached_until_ns = now_mono + 1'000'000'000LL;
    }
    const std::size_t parity = static_cast<std::size_t>(utc_day & 1);
    DayCounter& cell = (*stripes_)[thread_stripe()].by_parity[parity][region_idx];
    if (cell.day.load(std::memory_order_relaxed) != utc_day) [[unlikely]] {
        cell.day.store(utc_day, std::memory_order_relaxed);
    }
    cell.count.fetch_add(1, std::memory_order_release);
}

void SiteTrafficAggregator::record_hit(std::string_view region) noexcept {
    const std::size_t idx = register_region(region);
    if (idx < MaxRegions) record_hit_indexed(idx);
}

std::uint64_t SiteTrafficAggregator::hash_visitor_daily(std::int64_t utc_day,
                                                        std::string_view remote_ip,
                                                        TrafficDevice device,
                                                        TrafficBrowser browser) noexcept {
    const std::size_t parity = static_cast<std::size_t>(utc_day & 1);
    if (salt_days_[parity].load(std::memory_order_acquire) != utc_day) [[unlikely]] {
        std::lock_guard lk(salt_mu_);
        if (salt_days_[parity].load(std::memory_order_relaxed) != utc_day) {
            try {
                auto rnd = crypto::random_bytes(32);
                std::memcpy(daily_salts_[parity].data(), rnd.data(), 32);
            } catch (...) {
                // Fallback deterministic-free mix from steady_clock if entropy fails transiently
                const std::uint64_t seed = static_cast<std::uint64_t>(monotonic_ns()) ^
                                           (static_cast<std::uint64_t>(utc_day) * 0x9E3779B97F4A7C15ULL);
                for (std::size_t i = 0; i < 32; ++i) {
                    daily_salts_[parity][i] = static_cast<std::uint8_t>((seed >> ((i & 7) * 8)) ^ (i * 31));
                }
            }
            salt_days_[parity].store(utc_day, std::memory_order_release);
        }
    }

    thread_local bool cached_valid = false;
    thread_local std::int64_t cached_day = 0;
    thread_local TrafficDevice cached_device{};
    thread_local TrafficBrowser cached_browser{};
    thread_local std::uint8_t cached_ip_len = 0;
    thread_local char cached_ip[64]{};
    thread_local std::uint64_t cached_hash = 0;
    if (cached_valid && cached_day == utc_day && cached_device == device && cached_browser == browser &&
        cached_ip_len == remote_ip.size() && remote_ip.size() <= sizeof(cached_ip) &&
        std::memcmp(cached_ip, remote_ip.data(), remote_ip.size()) == 0) [[likely]] {
        return cached_hash;
    }

    crypto::Sha256 sha;
    sha.update(daily_salts_[parity]);
    const std::uint8_t meta[3] = {
        0x1F,
        static_cast<std::uint8_t>(device),
        static_cast<std::uint8_t>(browser),
    };
    sha.update(meta);
    if (!remote_ip.empty()) {
        sha.update(as_bytes(remote_ip));
    }
    const auto digest = sha.finalize();
    const std::uint64_t hash = read_u64_le(digest.data());
    if (remote_ip.size() <= sizeof(cached_ip)) {
        cached_day = utc_day;
        cached_device = device;
        cached_browser = browser;
        cached_ip_len = static_cast<std::uint8_t>(remote_ip.size());
        if (!remote_ip.empty()) std::memcpy(cached_ip, remote_ip.data(), remote_ip.size());
        cached_hash = hash;
        cached_valid = true;
    }
    return hash;
}

void SiteTrafficAggregator::record_observation(const TrafficObservation& obs) noexcept {
    thread_local std::int64_t cached_day = 0;
    thread_local std::int64_t cached_hour = 0;
    thread_local std::int64_t cached_until_ns = 0;
    const std::int64_t now_mono = monotonic_ns();
    std::int64_t utc_day = cached_day;
    std::int64_t utc_hour = cached_hour;
    if (now_mono >= cached_until_ns || utc_day == 0) [[unlikely]] {
        const auto now = std::chrono::system_clock::now();
        utc_day = std::chrono::floor<std::chrono::days>(now).time_since_epoch().count();
        utc_hour = std::chrono::floor<std::chrono::hours>(now).time_since_epoch().count();
        cached_day = utc_day;
        cached_hour = utc_hour;
        cached_until_ns = now_mono + 1'000'000'000LL;
    }
    record_observation_at(obs, utc_day, utc_hour);
}

SiteTrafficAggregator::EventRing* SiteTrafficAggregator::ensure_shard_ring(DetailShard& shard) noexcept {
    if (EventRing* r = shard.ring.load(std::memory_order_acquire)) [[likely]] {
        return r;
    }
    try {
        std::lock_guard lk(shard.ring_init_mu);
        if (EventRing* r = shard.ring.load(std::memory_order_relaxed)) {
            return r;
        }
        shard.ring_owner = std::make_unique<EventRing>();
        EventRing* r = shard.ring_owner.get();
        shard.ring.store(r, std::memory_order_release);
        return r;
    } catch (...) {
        return nullptr;
    }
}

void SiteTrafficAggregator::fold_event_into_bank(DetailBank& bank,
                                                 std::int64_t utc_day,
                                                 std::int64_t utc_hour,
                                                 const TrafficObservation& obs) noexcept {
    try {
        const std::size_t ridx = (obs.region_idx < MaxRegions) ? obs.region_idx : 0u;
        const std::uint64_t bot_bit = obs.is_bot ? 1ULL : 0ULL;
        const std::uint64_t visitor_hash = obs.remote_ip.empty()
            ? 0ULL
            : hash_visitor_daily(utc_day, obs.remote_ip, obs.device, obs.browser);

        auto format_composite_key = [](char (&buf)[256], std::int64_t day, char mid, std::string_view tail) noexcept -> std::string_view {
            auto [p, ec] = std::to_chars(buf, buf + 32, day);
            if (ec != std::errc{}) return {};
            *p++ = '\x1f';
            *p++ = mid;
            *p++ = '\x1f';
            const std::size_t rem = static_cast<std::size_t>((buf + sizeof(buf)) - p);
            const std::size_t copy_n = std::min(rem, tail.size());
            std::memcpy(p, tail.data(), copy_n);
            return std::string_view(buf, static_cast<std::size_t>((p - buf) + copy_n));
        };

        // 1. Daily summary (PV + HLL UV)
        {
            const std::uint64_t dkey = (static_cast<std::uint64_t>(utc_day) << 1) | bot_bit;
            auto& acc = bank.daily_summary[dkey];
            acc.views += 1;
            if (visitor_hash != 0ULL) acc.hll.add_hash(visitor_hash);
        }

        // 2. Hourly summary (PV + HLL UV)
        {
            const std::uint64_t hkey = (static_cast<std::uint64_t>(utc_hour) << 1) | bot_bit;
            auto& acc = bank.hourly_summary[hkey];
            acc.views += 1;
            if (visitor_hash != 0ULL) acc.hll.add_hash(visitor_hash);
        }

        // 3. Region daily count
        {
            const std::uint64_t rkey = (static_cast<std::uint64_t>(utc_day) << 11) |
                                       (static_cast<std::uint64_t>(ridx) << 1) | bot_bit;
            bank.region_counts[rkey] += 1;
        }

        // 4. Canonical path daily count (zero-alloc stack probe; bounded cardinality per shard)
        if (!obs.path.empty() && obs.path.size() <= 128) {
            char kbuf[256];
            const std::string_view pkey = format_composite_key(kbuf, utc_day, obs.is_bot ? '1' : '0', obs.path);
            auto it = bank.path_counts.find(pkey);
            if (it != bank.path_counts.end()) [[likely]] {
                it->second += 1;
            } else if (bank.path_counts.size() < kMaxUniquePathsPerShard) {
                bank.path_counts.emplace(std::string(pkey), 1);
            } else {
                const std::string_view other_key = format_composite_key(kbuf, utc_day, obs.is_bot ? '1' : '0', "/__other__");
                if (auto oit = bank.path_counts.find(other_key); oit != bank.path_counts.end()) {
                    oit->second += 1;
                } else {
                    bank.path_counts.emplace(std::string(other_key), 1);
                }
            }
        }

        // 5. Referrer / acquisition channel (zero-alloc stack probe; only on initial entry & feed fetches)
        if (obs.record_referrer && !obs.domain.empty() && obs.domain.size() <= 128) {
            char kbuf[256];
            const char ch_char = static_cast<char>('0' + (static_cast<unsigned>(obs.channel) & 3u));
            const std::string_view rfkey = format_composite_key(kbuf, utc_day, ch_char, obs.domain);
            auto it = bank.referrer_counts.find(rfkey);
            if (it != bank.referrer_counts.end()) [[likely]] {
                it->second += 1;
            } else if (bank.referrer_counts.size() < kMaxUniqueDomainsPerShard) {
                bank.referrer_counts.emplace(std::string(rfkey), 1);
            } else {
                const std::string_view other_key = format_composite_key(kbuf, utc_day, ch_char, "other");
                if (auto oit = bank.referrer_counts.find(other_key); oit != bank.referrer_counts.end()) {
                    oit->second += 1;
                } else {
                    bank.referrer_counts.emplace(std::string(other_key), 1);
                }
            }
        }

        // 6. Client device x browser x bot
        {
            const std::uint64_t ckey = (static_cast<std::uint64_t>(utc_day) << 8) |
                                       (static_cast<std::uint64_t>(obs.device) << 5) |
                                       (static_cast<std::uint64_t>(obs.browser) << 1) |
                                       bot_bit;
            bank.client_counts[ckey] += 1;
        }

        // 7. Per-article x region daily count (canonical /article/<id> only; bounded cardinality per shard)
        if (obs.path.starts_with("/article/")) {
            const std::string_view rest = obs.path.substr(9);
            if (!rest.empty() && rest.size() <= 10 && rest[0] != '0') {
                std::int32_t art_id = 0;
                auto [ptr, ec] = std::from_chars(rest.data(), rest.data() + rest.size(), art_id);
                if (ec == std::errc{} && ptr == rest.data() + rest.size() && art_id > 0) {
                    const ArticleRegionKey akey{utc_day, art_id, static_cast<std::uint16_t>(ridx), obs.is_bot};
                    auto it = bank.article_region_counts.find(akey);
                    if (it != bank.article_region_counts.end()) [[likely]] {
                        it->second += 1;
                    } else if (bank.article_region_counts.size() < kMaxUniqueArticleRegionsPerShard) {
                        bank.article_region_counts.emplace(akey, 1);
                    } else {
                        const ArticleRegionKey unk_key{utc_day, art_id, 0u, obs.is_bot};
                        if (auto uit = bank.article_region_counts.find(unk_key); uit != bank.article_region_counts.end()) {
                            uit->second += 1;
                        }
                    }
                }
            }
        }
    } catch (...) {
        // Never throw from traffic aggregation.
    }
}

void SiteTrafficAggregator::drain_shard_ring_locked(DetailShard& shard) noexcept {
    EventRing* ring = shard.ring.load(std::memory_order_acquire);
    if (!ring) return;
    std::uint64_t pos = ring->dequeue;
    for (;;) {
        EventSlot& slot = ring->slots[pos & kEventRingMask];
        const std::uint64_t seq = slot.seq.load(std::memory_order_acquire);
        if (seq != pos + 1) break;
        TrafficObservation obs{};
        obs.region_idx = slot.region_idx;
        obs.path = std::string_view(slot.path, slot.path_len);
        obs.domain = std::string_view(slot.domain, slot.domain_len);
        obs.remote_ip = std::string_view(slot.ip, slot.ip_len);
        obs.channel = static_cast<TrafficChannel>(slot.channel);
        obs.device = static_cast<TrafficDevice>(slot.device);
        obs.browser = static_cast<TrafficBrowser>(slot.browser);
        obs.is_bot = (slot.flags & 1u) != 0u;
        obs.record_referrer = (slot.flags & 2u) != 0u;
        const std::int64_t day = slot.utc_day;
        const std::int64_t hour = slot.utc_hour;
        fold_event_into_bank(shard.bank, day, hour, obs);
        // Scrub raw visitor IP from volatile RAM immediately after salted HLL folding.
        if (slot.ip_len > 0) {
            sec::secure_zero(slot.ip, slot.ip_len);
            slot.ip_len = 0;
        }
        ++pos;
        slot.seq.store(pos - 1 + kEventRingCap, std::memory_order_release);
    }
    ring->dequeue = pos;
}

void SiteTrafficAggregator::drain_rings_to_banks() noexcept {
    for (std::size_t s = 0; s < NumStripes; ++s) {
        DetailShard& shard = (*detail_shards_)[s];
        if (!shard.ring.load(std::memory_order_acquire)) continue;
        std::lock_guard lk(shard.bank.mu);
        drain_shard_ring_locked(shard);
    }
}

void SiteTrafficAggregator::record_observation_at(const TrafficObservation& obs,
                                                  std::int64_t utc_day,
                                                  std::int64_t utc_hour) noexcept {
    DetailShard& shard = (*detail_shards_)[thread_stripe()];
    EventRing* ring = ensure_shard_ring(shard);
    if (ring) [[likely]] {
        std::uint64_t pos = ring->enqueue.load(std::memory_order_relaxed);
        for (;;) {
            EventSlot& slot = ring->slots[pos & kEventRingMask];
            const std::uint64_t seq = slot.seq.load(std::memory_order_acquire);
            const std::int64_t diff = static_cast<std::int64_t>(seq - pos);
            if (diff == 0) {
                if (ring->enqueue.compare_exchange_weak(pos, pos + 1, std::memory_order_relaxed)) {
                    slot.utc_day = utc_day;
                    slot.utc_hour = utc_hour;
                    slot.region_idx = static_cast<std::uint16_t>((obs.region_idx < MaxRegions) ? obs.region_idx : 0u);
                    slot.device = static_cast<std::uint8_t>(obs.device);
                    slot.browser = static_cast<std::uint8_t>(obs.browser);
                    slot.channel = static_cast<std::uint8_t>(obs.channel);
                    slot.flags = static_cast<std::uint8_t>((obs.is_bot ? 1u : 0u) | (obs.record_referrer ? 2u : 0u));
                    const std::size_t ip_n = std::min<std::size_t>(obs.remote_ip.size(), sizeof(slot.ip));
                    const std::size_t path_n = (obs.path.size() <= sizeof(slot.path)) ? obs.path.size() : 0u;
                    const std::size_t dom_n = (obs.record_referrer && obs.domain.size() <= sizeof(slot.domain))
                        ? obs.domain.size() : 0u;
                    slot.ip_len = static_cast<std::uint8_t>(ip_n);
                    slot.path_len = static_cast<std::uint8_t>(path_n);
                    slot.domain_len = static_cast<std::uint8_t>(dom_n);
                    if (ip_n > 0) std::memcpy(slot.ip, obs.remote_ip.data(), ip_n);
                    if (path_n > 0) std::memcpy(slot.path, obs.path.data(), path_n);
                    if (dom_n > 0) std::memcpy(slot.domain, obs.domain.data(), dom_n);
                    slot.seq.store(pos + 1, std::memory_order_release);
                    return;
                }
            } else if (diff < 0) {
                break; // Ring full: fold batch synchronously below (zero dropped observations).
            } else {
                pos = ring->enqueue.load(std::memory_order_relaxed);
            }
        }
    }
    // Cold fallback when ring is saturated (>1024 observations before background tick): drain + fold directly.
    std::lock_guard lk(shard.bank.mu);
    drain_shard_ring_locked(shard);
    fold_event_into_bank(shard.bank, utc_day, utc_hour, obs);
}

std::size_t SiteTrafficAggregator::drain_pending(std::vector<std::string>& days,
                                                 std::vector<std::string>& regions,
                                                 std::vector<std::int64_t>& counts) {
    days.clear();
    regions.clear();
    counts.clear();

    struct DayRegionKey {
        std::int64_t day = 0;
        std::size_t region_idx = 0;
        bool operator==(const DayRegionKey&) const noexcept = default;
    };
    struct DayRegionKeyHash {
        std::size_t operator()(const DayRegionKey& k) const noexcept {
            return static_cast<std::size_t>(k.day * 1315423911LL) ^ (k.region_idx * 2654435761ULL);
        }
    };

    std::unordered_map<DayRegionKey, std::int64_t, DayRegionKeyHash> agg;
    for (std::size_t word_idx = 0; word_idx < active_mask_.size(); ++word_idx) {
        std::uint64_t bits = active_mask_[word_idx].load(std::memory_order_acquire);
        while (bits != 0) {
            const unsigned bit = static_cast<unsigned>(std::countr_zero(bits));
            bits &= (bits - 1);
            const std::size_t ridx = (word_idx << 6) | static_cast<std::size_t>(bit);
            if (regions_[ridx].state.load(std::memory_order_acquire) != 2) continue;

            for (std::size_t parity = 0; parity < 2; ++parity) {
                for (std::size_t s = 0; s < NumStripes; ++s) {
                    DayCounter& cell = (*stripes_)[s].by_parity[parity][ridx];
                    if (cell.count.load(std::memory_order_relaxed) == 0) continue;
                    const std::uint64_t c = cell.count.exchange(0, std::memory_order_acq_rel);
                    if (c == 0) continue;
                    const std::int64_t d = cell.day.load(std::memory_order_acquire);
                    agg[DayRegionKey{d, ridx}] += static_cast<std::int64_t>(c);
                }
            }
        }
    }
    if (agg.empty()) return 0;

    std::unordered_map<std::int64_t, std::string> formatted_days;
    days.reserve(agg.size());
    regions.reserve(agg.size());
    counts.reserve(agg.size());
    for (const auto& [k, v] : agg) {
        if (v <= 0) continue;
        auto dit = formatted_days.find(k.day);
        if (dit == formatted_days.end()) {
            dit = formatted_days.emplace(k.day, format_utc_day(k.day)).first;
        }
        const RegionSlot& slot = regions_[k.region_idx];
        days.push_back(dit->second);
        regions.emplace_back(slot.name, slot.len);
        counts.push_back(v);
    }
    return days.size();
}

bool SiteTrafficAggregator::drain_all_pending(DrainedTrafficBatch& out) {
    out = DrainedTrafficBatch{};

    std::unordered_map<std::uint64_t, SummaryAccum> merged_daily;
    std::unordered_map<std::uint64_t, SummaryAccum> merged_hourly;
    std::unordered_map<std::uint64_t, std::int64_t> merged_regions;
    std::unordered_map<std::string, std::int64_t> merged_paths;
    std::unordered_map<std::string, std::int64_t> merged_referrers;
    std::unordered_map<std::uint64_t, std::int64_t> merged_clients;
    std::unordered_map<ArticleRegionKey, std::int64_t, ArticleRegionKeyHash> merged_article_regions;

    // Drain any legacy region-only hits from stripes_ and include them in human regions + daily summary.
    for (std::size_t word_idx = 0; word_idx < active_mask_.size(); ++word_idx) {
        std::uint64_t bits = active_mask_[word_idx].load(std::memory_order_acquire);
        while (bits != 0) {
            const unsigned bit = static_cast<unsigned>(std::countr_zero(bits));
            bits &= (bits - 1);
            const std::size_t ridx = (word_idx << 6) | static_cast<std::size_t>(bit);
            if (regions_[ridx].state.load(std::memory_order_acquire) != 2) continue;
            for (std::size_t parity = 0; parity < 2; ++parity) {
                for (std::size_t s = 0; s < NumStripes; ++s) {
                    DayCounter& cell = (*stripes_)[s].by_parity[parity][ridx];
                    if (cell.count.load(std::memory_order_relaxed) == 0) continue;
                    const std::uint64_t c = cell.count.exchange(0, std::memory_order_acq_rel);
                    if (c == 0) continue;
                    const std::int64_t d = cell.day.load(std::memory_order_acquire);
                    const std::uint64_t rkey = (static_cast<std::uint64_t>(d) << 11) |
                                               (static_cast<std::uint64_t>(ridx) << 1);
                    merged_regions[rkey] += static_cast<std::int64_t>(c);
                    merged_daily[static_cast<std::uint64_t>(d) << 1].views += static_cast<std::int64_t>(c);
                }
            }
        }
    }

    // Drain all 16 detail shards: first fold each lock-free EventRing into its bank,
    // then merge & clear the bank while preserving its bucket array allocations.
    for (std::size_t s = 0; s < NumStripes; ++s) {
        DetailShard& shard = (*detail_shards_)[s];
        DetailBank& bank = shard.bank;
        std::lock_guard lk(bank.mu);
        drain_shard_ring_locked(shard);
        for (const auto& [k, v] : bank.daily_summary) {
            auto& dst = merged_daily[k];
            dst.views += v.views;
            dst.hll.merge(v.hll);
        }
        for (const auto& [k, v] : bank.hourly_summary) {
            auto& dst = merged_hourly[k];
            dst.views += v.views;
            dst.hll.merge(v.hll);
        }
        for (const auto& [k, v] : bank.region_counts) merged_regions[k] += v;
        for (const auto& [k, v] : bank.path_counts) merged_paths[k] += v;
        for (const auto& [k, v] : bank.referrer_counts) merged_referrers[k] += v;
        for (const auto& [k, v] : bank.client_counts) merged_clients[k] += v;
        for (const auto& [k, v] : bank.article_region_counts) merged_article_regions[k] += v;
        bank.daily_summary.clear();
        bank.hourly_summary.clear();
        bank.region_counts.clear();
        bank.path_counts.clear();
        bank.referrer_counts.clear();
        bank.client_counts.clear();
        bank.article_region_counts.clear();
    }

    if (merged_daily.empty() && merged_hourly.empty() && merged_regions.empty() &&
        merged_paths.empty() && merged_referrers.empty() && merged_clients.empty() &&
        merged_article_regions.empty()) {
        return false;
    }

    std::unordered_map<std::int64_t, std::string> day_cache;
    auto day_str = [&](std::int64_t d) -> const std::string& {
        auto it = day_cache.find(d);
        if (it == day_cache.end()) {
            it = day_cache.emplace(d, format_utc_day(d)).first;
        }
        return it->second;
    };

    out.daily_summaries.reserve(merged_daily.size());
    for (const auto& [k, acc] : merged_daily) {
        if (acc.views <= 0 && acc.hll.empty()) continue;
        const std::int64_t d = static_cast<std::int64_t>(k >> 1);
        out.daily_summaries.push_back(DrainedTrafficBatch::SummaryRow{
            day_str(d), (k & 1ULL) != 0ULL, acc.views, acc.hll});
    }

    out.hourly_summaries.reserve(merged_hourly.size());
    for (const auto& [k, acc] : merged_hourly) {
        if (acc.views <= 0 && acc.hll.empty()) continue;
        const std::int64_t h = static_cast<std::int64_t>(k >> 1);
        out.hourly_summaries.push_back(DrainedTrafficBatch::SummaryRow{
            format_utc_hour_iso(h), (k & 1ULL) != 0ULL, acc.views, acc.hll});
    }

    out.regions.reserve(merged_regions.size());
    for (const auto& [k, v] : merged_regions) {
        if (v <= 0) continue;
        const std::int64_t d = static_cast<std::int64_t>(k >> 11);
        const std::size_t ridx = static_cast<std::size_t>((k >> 1) & 0x3FFu);
        const bool is_bot = (k & 1ULL) != 0ULL;
        out.regions.push_back(DrainedTrafficBatch::RegionRow{
            day_str(d), region_name(ridx), is_bot, v});
    }

    out.paths.reserve(merged_paths.size());
    for (const auto& [k, v] : merged_paths) {
        if (v <= 0) continue;
        const auto p1 = k.find('\x1f');
        if (p1 == std::string::npos) continue;
        const auto p2 = k.find('\x1f', p1 + 1);
        if (p2 == std::string::npos) continue;
        std::int64_t d = 0;
        auto [ptr, ec] = std::from_chars(k.data(), k.data() + p1, d);
        if (ec != std::errc{} || ptr != k.data() + p1) continue;
        const bool is_bot = (p2 == p1 + 2 && k[p1 + 1] == '1');
        out.paths.push_back(DrainedTrafficBatch::PathRow{
            day_str(d), k.substr(p2 + 1), is_bot, v});
    }

    out.referrers.reserve(merged_referrers.size());
    for (const auto& [k, v] : merged_referrers) {
        if (v <= 0) continue;
        const auto p1 = k.find('\x1f');
        if (p1 == std::string::npos) continue;
        const auto p2 = k.find('\x1f', p1 + 1);
        if (p2 == std::string::npos) continue;
        std::int64_t d = 0;
        unsigned ch = 0;
        auto [ptr1, ec1] = std::from_chars(k.data(), k.data() + p1, d);
        auto [ptr2, ec2] = std::from_chars(k.data() + p1 + 1, k.data() + p2, ch);
        if (ec1 != std::errc{} || ptr1 != k.data() + p1 || ec2 != std::errc{} || ptr2 != k.data() + p2 || ch > 3) continue;
        out.referrers.push_back(DrainedTrafficBatch::ReferrerRow{
            day_str(d), static_cast<std::int16_t>(ch), k.substr(p2 + 1), v});
    }

    out.clients.reserve(merged_clients.size());
    for (const auto& [k, v] : merged_clients) {
        if (v <= 0) continue;
        const std::int64_t d = static_cast<std::int64_t>(k >> 8);
        const auto dev = static_cast<std::int16_t>((k >> 5) & 0x7u);
        const auto br = static_cast<std::int16_t>((k >> 1) & 0xFu);
        const bool is_bot = (k & 1ULL) != 0ULL;
        out.clients.push_back(DrainedTrafficBatch::ClientRow{day_str(d), dev, br, is_bot, v});
    }

    out.article_regions.reserve(merged_article_regions.size());
    for (const auto& [k, v] : merged_article_regions) {
        if (v <= 0 || k.article_id <= 0) continue;
        out.article_regions.push_back(DrainedTrafficBatch::ArticleRegionRow{
            day_str(k.day), k.article_id, region_name(k.region_idx), k.is_bot, v});
    }

    return !out.empty();
}

void SiteTrafficAggregator::flush_drained_to_db(
    pg::PgConnection& db,
    const std::vector<std::string>& days,
    const std::vector<std::string>& regions,
    const std::vector<std::int64_t>& counts) {
    if (days.empty()) return;
    db.execute_args("INSERT INTO public.site_traffic_daily (day_utc, region, is_bot, views) "
        "SELECT d, r, false, v FROM unnest($1::date[], $2::text[], $3::bigint[]) AS t(d, r, v) "
        "ON CONFLICT (day_utc, region, is_bot) DO UPDATE SET views = public.site_traffic_daily.views + EXCLUDED.views",
        pg::PgDateArray{days}, regions, counts);
}

void SiteTrafficAggregator::flush_drained_batch_to_db(pg::PgConnection& db, const DrainedTrafficBatch& batch) {
    if (batch.empty()) return;

    // Stage 1: Pipeline all daily & hourly HLL INSERT DO NOTHING + SELECT FOR UPDATE into 1 RTT.
    const std::size_t n_daily = batch.daily_summaries.size();
    const std::size_t n_hourly = batch.hourly_summaries.size();
    std::vector<HyperLogLog4096> merged_daily;
    std::vector<HyperLogLog4096> merged_hourly;
    if (n_daily > 0 || n_hourly > 0) {
        merged_daily.reserve(n_daily);
        for (const auto& row : batch.daily_summaries) merged_daily.push_back(row.hll);
        merged_hourly.reserve(n_hourly);
        for (const auto& row : batch.hourly_summaries) merged_hourly.push_back(row.hll);

        std::vector<std::array<pg::PgParam, 3>> ins_params;
        ins_params.reserve(n_daily + n_hourly);
        std::vector<std::array<pg::PgParam, 2>> sel_params;
        sel_params.reserve(n_daily + n_hourly);
        std::vector<pg::PgPipelineItem> lock_pipe;
        lock_pipe.reserve((n_daily + n_hourly) * 2);

        for (std::size_t i = 0; i < n_daily; ++i) {
            const auto& row = batch.daily_summaries[i];
            ins_params.push_back({
                pg::PgParam::text_view(row.bucket),
                pg::PgParam::boolean(row.is_bot),
                pg::PgParam::bytea_view(std::span<const std::uint8_t>(row.hll.regs.data(), row.hll.regs.size())),
            });
            sel_params.push_back({
                pg::PgParam::text_view(row.bucket),
                pg::PgParam::boolean(row.is_bot),
            });
            lock_pipe.push_back({
                "INSERT INTO public.site_traffic_daily_summary (day_utc, is_bot, views, uv_hll) "
                "VALUES ($1::date, $2, 0, $3) ON CONFLICT (day_utc, is_bot) DO NOTHING",
                ins_params.back(), {}, true,
            });
            lock_pipe.push_back({
                "SELECT uv_hll FROM public.site_traffic_daily_summary WHERE day_utc = $1::date AND is_bot = $2 FOR UPDATE",
                sel_params.back(),
                [&merged_daily, i](const pg::PgRowView& rv) {
                    if (!rv.is_null(0)) {
                        if (auto bv = rv.as_bytes_view(0); !bv.empty()) {
                            merged_daily[i].merge_bytes(bv);
                        } else {
                            merged_daily[i].merge_bytes(rv.as_bytes(0));
                        }
                    }
                },
                true,
            });
        }
        for (std::size_t i = 0; i < n_hourly; ++i) {
            const auto& row = batch.hourly_summaries[i];
            ins_params.push_back({
                pg::PgParam::text_view(row.bucket),
                pg::PgParam::boolean(row.is_bot),
                pg::PgParam::bytea_view(std::span<const std::uint8_t>(row.hll.regs.data(), row.hll.regs.size())),
            });
            sel_params.push_back({
                pg::PgParam::text_view(row.bucket),
                pg::PgParam::boolean(row.is_bot),
            });
            lock_pipe.push_back({
                "INSERT INTO public.site_traffic_hourly (hour_utc, is_bot, views, uv_hll) "
                "VALUES ($1::timestamptz, $2, 0, $3) ON CONFLICT (hour_utc, is_bot) DO NOTHING",
                ins_params.back(), {}, true,
            });
            lock_pipe.push_back({
                "SELECT uv_hll FROM public.site_traffic_hourly WHERE hour_utc = $1::timestamptz AND is_bot = $2 FOR UPDATE",
                sel_params.back(),
                [&merged_hourly, i](const pg::PgRowView& rv) {
                    if (!rv.is_null(0)) {
                        if (auto bv = rv.as_bytes_view(0); !bv.empty()) {
                            merged_hourly[i].merge_bytes(bv);
                        } else {
                            merged_hourly[i].merge_bytes(rv.as_bytes(0));
                        }
                    }
                },
                true,
            });
        }
        db.execute_pipeline_discard(lock_pipe);
    }

    // Stage 2: Pipeline all HLL summary UPDATEs + all 5 unnest batch upserts into 1 single RTT.
    std::vector<pg::PgPipelineItem> write_pipe;
    write_pipe.reserve(n_daily + n_hourly + 5);

    std::vector<std::array<pg::PgParam, 4>> upd_params;
    upd_params.reserve(n_daily + n_hourly);
    for (std::size_t i = 0; i < n_daily; ++i) {
        const auto& row = batch.daily_summaries[i];
        upd_params.push_back({
            pg::PgParam::text_view(row.bucket),
            pg::PgParam::boolean(row.is_bot),
            pg::PgParam::i64(row.views),
            pg::PgParam::bytea_view(std::span<const std::uint8_t>(merged_daily[i].regs.data(), merged_daily[i].regs.size())),
        });
        write_pipe.push_back({
            "UPDATE public.site_traffic_daily_summary SET views = views + $3, uv_hll = $4 "
            "WHERE day_utc = $1::date AND is_bot = $2",
            upd_params.back(), {}, true,
        });
    }
    for (std::size_t i = 0; i < n_hourly; ++i) {
        const auto& row = batch.hourly_summaries[i];
        upd_params.push_back({
            pg::PgParam::text_view(row.bucket),
            pg::PgParam::boolean(row.is_bot),
            pg::PgParam::i64(row.views),
            pg::PgParam::bytea_view(std::span<const std::uint8_t>(merged_hourly[i].regs.data(), merged_hourly[i].regs.size())),
        });
        write_pipe.push_back({
            "UPDATE public.site_traffic_hourly SET views = views + $3, uv_hll = $4 "
            "WHERE hour_utc = $1::timestamptz AND is_bot = $2",
            upd_params.back(), {}, true,
        });
    }

    // 3. Batch upsert regions
    std::array<pg::PgParam, 4> reg_params{};
    if (!batch.regions.empty()) {
        std::vector<std::string> days, regions;
        std::vector<std::int32_t> bots;
        std::vector<std::int64_t> views;
        days.reserve(batch.regions.size());
        regions.reserve(batch.regions.size());
        bots.reserve(batch.regions.size());
        views.reserve(batch.regions.size());
        for (const auto& r : batch.regions) {
            days.push_back(r.day);
            regions.push_back(r.region);
            bots.push_back(r.is_bot ? 1 : 0);
            views.push_back(r.views);
        }
        reg_params = {
            pg::PgParam::date_array(days), pg::PgParam::text_array(regions),
            pg::PgParam::i32_array(bots), pg::PgParam::i64_array(views),
        };
        write_pipe.push_back({
            "INSERT INTO public.site_traffic_daily (day_utc, region, is_bot, views) "
            "SELECT d, r, (b <> 0), v FROM unnest($1::date[], $2::text[], $3::int4[], $4::bigint[]) AS t(d, r, b, v) "
            "ON CONFLICT (day_utc, region, is_bot) DO UPDATE SET views = public.site_traffic_daily.views + EXCLUDED.views",
            reg_params, {}, true,
        });
    }

    // 4. Batch upsert canonical paths
    std::array<pg::PgParam, 4> path_params{};
    if (!batch.paths.empty()) {
        std::vector<std::string> days, paths;
        std::vector<std::int32_t> bots;
        std::vector<std::int64_t> views;
        days.reserve(batch.paths.size());
        paths.reserve(batch.paths.size());
        bots.reserve(batch.paths.size());
        views.reserve(batch.paths.size());
        for (const auto& p : batch.paths) {
            days.push_back(p.day);
            paths.push_back(p.path);
            bots.push_back(p.is_bot ? 1 : 0);
            views.push_back(p.views);
        }
        path_params = {
            pg::PgParam::date_array(days), pg::PgParam::text_array(paths),
            pg::PgParam::i32_array(bots), pg::PgParam::i64_array(views),
        };
        write_pipe.push_back({
            "INSERT INTO public.site_traffic_path_daily (day_utc, path, is_bot, views) "
            "SELECT d, p, (b <> 0), v FROM unnest($1::date[], $2::text[], $3::int4[], $4::bigint[]) AS t(d, p, b, v) "
            "ON CONFLICT (day_utc, path, is_bot) DO UPDATE SET views = public.site_traffic_path_daily.views + EXCLUDED.views",
            path_params, {}, true,
        });
    }

    // 5. Batch upsert referrers
    std::array<pg::PgParam, 4> ref_params{};
    if (!batch.referrers.empty()) {
        std::vector<std::string> days, domains;
        std::vector<std::int32_t> channels;
        std::vector<std::int64_t> views;
        days.reserve(batch.referrers.size());
        channels.reserve(batch.referrers.size());
        domains.reserve(batch.referrers.size());
        views.reserve(batch.referrers.size());
        for (const auto& rf : batch.referrers) {
            days.push_back(rf.day);
            channels.push_back(static_cast<std::int32_t>(rf.channel));
            domains.push_back(rf.domain);
            views.push_back(rf.views);
        }
        ref_params = {
            pg::PgParam::date_array(days), pg::PgParam::i32_array(channels),
            pg::PgParam::text_array(domains), pg::PgParam::i64_array(views),
        };
        write_pipe.push_back({
            "INSERT INTO public.site_traffic_referrer_daily (day_utc, channel, domain, views) "
            "SELECT d, c::smallint, dm, v FROM unnest($1::date[], $2::int4[], $3::text[], $4::bigint[]) AS t(d, c, dm, v) "
            "ON CONFLICT (day_utc, channel, domain) DO UPDATE SET views = public.site_traffic_referrer_daily.views + EXCLUDED.views",
            ref_params, {}, true,
        });
    }

    // 6. Batch upsert clients
    std::array<pg::PgParam, 5> cli_params{};
    if (!batch.clients.empty()) {
        std::vector<std::string> days;
        std::vector<std::int32_t> devices, browsers, bots;
        std::vector<std::int64_t> views;
        days.reserve(batch.clients.size());
        devices.reserve(batch.clients.size());
        browsers.reserve(batch.clients.size());
        bots.reserve(batch.clients.size());
        views.reserve(batch.clients.size());
        for (const auto& c : batch.clients) {
            days.push_back(c.day);
            devices.push_back(static_cast<std::int32_t>(c.device));
            browsers.push_back(static_cast<std::int32_t>(c.browser));
            bots.push_back(c.is_bot ? 1 : 0);
            views.push_back(c.views);
        }
        cli_params = {
            pg::PgParam::date_array(days), pg::PgParam::i32_array(devices),
            pg::PgParam::i32_array(browsers), pg::PgParam::i32_array(bots),
            pg::PgParam::i64_array(views),
        };
        write_pipe.push_back({
            "INSERT INTO public.site_traffic_client_daily (day_utc, device, browser, is_bot, views) "
            "SELECT d, dv::smallint, br::smallint, (b <> 0), v "
            "FROM unnest($1::date[], $2::int4[], $3::int4[], $4::int4[], $5::bigint[]) AS t(d, dv, br, b, v) "
            "ON CONFLICT (day_utc, device, browser, is_bot) DO UPDATE SET views = public.site_traffic_client_daily.views + EXCLUDED.views",
            cli_params, {}, true,
        });
    }

    // 7. Batch upsert per-article regions (JOIN public.article prevents invalid/purged article IDs from aborting flush)
    std::array<pg::PgParam, 5> ar_params{};
    if (!batch.article_regions.empty()) {
        std::vector<std::string> days, regions;
        std::vector<std::int32_t> article_ids, bots;
        std::vector<std::int64_t> views;
        days.reserve(batch.article_regions.size());
        article_ids.reserve(batch.article_regions.size());
        regions.reserve(batch.article_regions.size());
        bots.reserve(batch.article_regions.size());
        views.reserve(batch.article_regions.size());
        for (const auto& ar : batch.article_regions) {
            days.push_back(ar.day);
            article_ids.push_back(ar.article_id);
            regions.push_back(ar.region);
            bots.push_back(ar.is_bot ? 1 : 0);
            views.push_back(ar.views);
        }
        ar_params = {
            pg::PgParam::date_array(days), pg::PgParam::i32_array(article_ids),
            pg::PgParam::text_array(regions), pg::PgParam::i32_array(bots),
            pg::PgParam::i64_array(views),
        };
        write_pipe.push_back({
            "INSERT INTO public.site_traffic_article_region_daily (day_utc, article_id, region, is_bot, views) "
            "SELECT t.d, t.aid, t.r, (t.b <> 0), t.v "
            "FROM unnest($1::date[], $2::int4[], $3::text[], $4::int4[], $5::bigint[]) AS t(d, aid, r, b, v) "
            "JOIN public.article a ON a.id = t.aid "
            "ON CONFLICT (day_utc, article_id, region, is_bot) DO UPDATE "
            "SET views = public.site_traffic_article_region_daily.views + EXCLUDED.views",
            ar_params, {}, true,
        });
    }

    if (!write_pipe.empty()) {
        db.execute_pipeline_discard(write_pipe);
    }
}

std::size_t SiteTrafficAggregator::flush_to_db(pg::PgConnection& db) {
    DrainedTrafficBatch batch;
    if (!drain_all_pending(batch)) return 0;
    flush_drained_batch_to_db(db, batch);
    return batch.daily_summaries.size() + batch.regions.size();
}

// =============================================================================
// AdminSessionDigestTracker (Zero-DB Hot-Path Self-Visit Exclusion)
// =============================================================================
void AdminSessionDigestTracker::replace_all(std::vector<Digest> digests) {
    std::sort(digests.begin(), digests.end());
    digests.erase(std::unique(digests.begin(), digests.end()), digests.end());
    std::lock_guard lk(write_mu_);
    rcu_.store(std::make_shared<std::vector<Digest>>(std::move(digests)));
}

void AdminSessionDigestTracker::mark_active(const Digest& digest) {
    std::lock_guard lk(write_mu_);
    std::vector<Digest> next;
    if (auto g = rcu_.read_guard(); g) {
        const auto& cur = *g.get();
        if (std::binary_search(cur.begin(), cur.end(), digest)) return;
        next = cur;
    }
    auto pos = std::lower_bound(next.begin(), next.end(), digest);
    next.insert(pos, digest);
    rcu_.store(std::make_shared<std::vector<Digest>>(std::move(next)));
}

void AdminSessionDigestTracker::evict(const Digest& digest) {
    std::lock_guard lk(write_mu_);
    std::vector<Digest> next;
    if (auto g = rcu_.read_guard(); g) {
        const auto& cur = *g.get();
        auto it = std::lower_bound(cur.begin(), cur.end(), digest);
        if (it == cur.end() || *it != digest) return;
        next = cur;
    } else {
        return;
    }
    auto it = std::lower_bound(next.begin(), next.end(), digest);
    if (it != next.end() && *it == digest) {
        next.erase(it);
        rcu_.store(std::make_shared<std::vector<Digest>>(std::move(next)));
    }
}

bool AdminSessionDigestTracker::contains(const Digest& digest) const noexcept {
    auto g = rcu_.read_guard();
    if (!g || g.get()->empty()) return false;
    return std::binary_search(g.get()->begin(), g.get()->end(), digest);
}

std::optional<std::array<std::uint8_t, 48>>
reuse_session_token_digest_384(std::string_view tok) noexcept {
    if (tok.empty() || tok.size() > 256) return std::nullopt;
    struct Cache {
        bool valid = false;
        std::uint16_t len = 0;
        char tok[256]{};
        std::array<std::uint8_t, 48> digest{};
        void wipe() noexcept {
            sec::secure_zero(tok, sizeof(tok));
            sec::secure_zero(digest.data(), digest.size());
            valid = false;
            len = 0;
        }
        ~Cache() { wipe(); }
    };
    thread_local Cache cache;
    if (cache.valid && cache.len == tok.size() &&
        sec::ct_equal(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(cache.tok), cache.len),
                      as_bytes(tok))) {
        return cache.digest;
    }
    cache.wipe();
    auto dig = crypto::hash_session_token_384(tok);
    if (!dig) return std::nullopt;
    std::memcpy(cache.tok, tok.data(), tok.size());
    cache.len = static_cast<std::uint16_t>(tok.size());
    cache.digest = *dig;
    cache.valid = true;
    return cache.digest;
}

bool ServerRuntimeContext::is_active_admin_request(const http::Request& req) const noexcept {
    if (!capabilities.admin_enabled || !admin_session_digests) return false;
    auto tok = req.cookie(capabilities.session_cookie_name());
    if (!tok || tok->empty()) return false;
    auto dig = reuse_session_token_digest_384(*tok);
    if (!dig) return false;
    return admin_session_digests->contains(*dig);
}

void ServerRuntimeContext::refresh_active_admin_sessions(pg::PgConnection& db) const {
    if (!capabilities.admin_enabled || !admin_session_digests) return;
    std::vector<AdminSessionDigestTracker::Digest> active;
    (void)db.query_each(
        "SELECT s.digest "
        "FROM public.user_session s "
        "JOIN public.blog_user u ON u.id = s.user_id "
        "WHERE u.enabled AND u.role = 'admin' AND s.generation = u.generation "
        "  AND s.expires_at > pg_catalog.clock_timestamp()",
        {},
        [&](const pg::PgRowView& rv) {
            if (rv.size() == 0 || rv.is_null(0)) return;
            auto b = rv.as_bytes(0);
            if (b.size() != 48) return;
            AdminSessionDigestTracker::Digest dig{};
            std::memcpy(dig.data(), b.data(), 48);
            active.push_back(dig);
        });
    admin_session_digests->replace_all(std::move(active));
}

} // namespace fsus::server
