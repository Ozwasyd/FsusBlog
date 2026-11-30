module fsus.http;

import std;
import fsus.types;
import fsus.sys;
import fsus.crypto;
import fsus.zip;
import fsus.aeds;
import fsus.pg;
import fsus.http2.hpack;
import fsus.http2.frames;

namespace fsus::http {

namespace {

consteval std::array<std::uint8_t, 256> build_ascii_lower_lut() noexcept {
    std::array<std::uint8_t, 256> t{};
    for (std::size_t i = 0; i < 256; ++i) {
        t[i] = static_cast<std::uint8_t>((i >= 'A' && i <= 'Z') ? (i - 'A' + 'a') : i);
    }
    return t;
}

alignas(64) constexpr auto AsciiLowerLut = build_ascii_lower_lut();

[[nodiscard]] inline bool ascii_iequals(std::string_view a, std::string_view b) noexcept {
    const std::size_t n = a.size();
    if (n != b.size()) return false;
    const auto* pa = reinterpret_cast<const std::uint8_t*>(a.data());
    const auto* pb = reinterpret_cast<const std::uint8_t*>(b.data());
    std::size_t i = 0;
    // 8-byte SWAR exact-equal fast skip (most header names have identical casing!)
    while (i + 8 <= n) {
        std::uint64_t wa, wb;
        std::memcpy(&wa, pa + i, 8);
        std::memcpy(&wb, pb + i, 8);
        if (wa != wb) {
            if (((wa ^ wb) & ~0x2020202020202020ULL) != 0) return false;
            for (std::size_t k = 0; k < 8; ++k) {
                if (AsciiLowerLut[pa[i + k]] != AsciiLowerLut[pb[i + k]]) return false;
            }
        }
        i += 8;
    }
    for (; i < n; ++i) {
        if (AsciiLowerLut[pa[i]] != AsciiLowerLut[pb[i]]) return false;
    }
    return true;
}

[[nodiscard]] std::string_view trim_ows(std::string_view sv) noexcept {
    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t')) sv.remove_prefix(1);
    while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t')) sv.remove_suffix(1);
    return sv;
}

[[nodiscard]] constexpr std::string_view status_reason(int code) noexcept {
    switch (code) {
        case 101: return "Switching Protocols";
        case 200: return "OK";
        case 201: return "Created";
        case 204: return "No Content";
        case 206: return "Partial Content";
        case 301: return "Moved Permanently";
        case 302: return "Found";
        case 304: return "Not Modified";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 409: return "Conflict";
        case 411: return "Length Required";
        case 412: return "Precondition Failed";
        case 413: return "Payload Too Large";
        case 415: return "Unsupported Media Type";
        case 422: return "Unprocessable Entity";
        case 423: return "Locked";
        case 428: return "Precondition Required";
        case 429: return "Too Many Requests";
        case 500: return "Internal Server Error";
        case 503: return "Service Unavailable";
        default: return "Response";
    }
}

[[nodiscard]] constexpr std::string_view method_name(Method m) noexcept {
    switch (m) {
        case Method::Get: return "GET";
        case Method::Head: return "HEAD";
        case Method::Post: return "POST";
        case Method::Put: return "PUT";
        case Method::Delete: return "DELETE";
        case Method::Options: return "OPTIONS";
        default: return "OTHER";
    }
}

[[nodiscard]] std::string format_http_date(std::int64_t unix_ms) {
    auto sec = std::chrono::floor<std::chrono::seconds>(std::chrono::milliseconds{unix_ms});
    std::chrono::sys_seconds tp{sec};
    return std::format("{:%a, %d %b %Y %H:%M:%S} GMT", tp);
}

[[nodiscard]] bool is_binary_api_path(std::string_view path) noexcept {
    return path.starts_with("/api/binary/") || path.starts_with("/api/v2/") || path.ends_with(".aeds");
}

void parse_query_string(std::string_view raw, std::vector<std::pair<std::string, std::string>>& out) {
    out.clear();
    std::size_t pos = 0;
    while (pos < raw.size() && out.size() < 64) {
        std::size_t amp = raw.find('&', pos);
        std::string_view pair = (amp == std::string_view::npos) ? raw.substr(pos) : raw.substr(pos, amp - pos);
        if (!pair.empty()) {
            std::size_t eq = pair.find('=');
            std::string_view k = (eq == std::string_view::npos) ? pair : pair.substr(0, eq);
            std::string_view v = (eq == std::string_view::npos) ? std::string_view{} : pair.substr(eq + 1);
            auto dk = url_decode(k, true);
            auto dv = url_decode(v, true);
            if (dk && dv) out.emplace_back(std::move(*dk), std::move(*dv));
        }
        if (amp == std::string_view::npos) break;
        pos = amp + 1;
    }
}

void parse_cookies(std::string_view raw, std::vector<std::pair<std::string, std::string>>& out) {
    std::size_t pos = 0;
    while (pos < raw.size() && out.size() < 64) {
        std::size_t semi = raw.find(';', pos);
        std::string_view pair = trim_ows((semi == std::string_view::npos) ? raw.substr(pos) : raw.substr(pos, semi - pos));
        if (auto eq = pair.find('='); eq != std::string_view::npos && eq > 0) {
            std::string_view k = trim_ows(pair.substr(0, eq));
            std::string_view v = trim_ows(pair.substr(eq + 1));
            if (v.size() >= 2 && v.front() == '"' && v.back() == '"') v = v.substr(1, v.size() - 2);
            out.emplace_back(std::string(k), std::string(v));
        }
        if (semi == std::string_view::npos) break;
        pos = semi + 1;
    }
}

// Zero-syscall thread-local Xoshiro256** Trace ID generator (seeded ONCE per thread from OS CSPRNG; reuses buffer in-place!)
void fill_trace_id_in_place(std::string& out) {
    struct FastTracePrng {
        std::array<std::uint64_t, 4> s{};
        FastTracePrng() {
            std::array<std::uint8_t, 32> seed{};
            sys::fill_entropy(seed);
            std::memcpy(s.data(), seed.data(), 32);
            if ((s[0] | s[1] | s[2] | s[3]) == 0) s[0] = 0x9E3779B97F4A7C15ULL;
        }
        std::uint64_t next() noexcept {
            const std::uint64_t res = std::rotl(s[1] * 5ULL, 7) * 9ULL;
            const std::uint64_t t = s[1] << 17;
            s[2] ^= s[0];
            s[3] ^= s[1];
            s[1] ^= s[2];
            s[0] ^= s[3];
            s[2] ^= t;
            s[3] = std::rotl(s[3], 45);
            return res;
        }
    };
    thread_local FastTracePrng prng;
    static constexpr char kHex[] = "0123456789abcdef";
    out.resize(32);
    char* p = out.data();
    const std::uint64_t lo = prng.next();
    const std::uint64_t hi = prng.next();
    for (int i = 0; i < 16; ++i) {
        p[i] = kHex[(lo >> ((15 - i) * 4)) & 0xFu];
        p[16 + i] = kHex[(hi >> ((15 - i) * 4)) & 0xFu];
    }
}

[[nodiscard]] std::string_view guess_static_mime(std::string_view rel_path) noexcept {
    if (rel_path.ends_with(".html")) return "text/html; charset=utf-8";
    if (rel_path.ends_with(".js") || rel_path.ends_with(".mjs")) return "text/javascript; charset=utf-8";
    if (rel_path.ends_with(".css")) return "text/css; charset=utf-8";
    if (rel_path.ends_with(".json") || rel_path.ends_with(".webmanifest")) return "application/json; charset=utf-8";
    if (rel_path.ends_with(".wasm")) return "application/wasm";
    if (rel_path.ends_with(".svg")) return "image/svg+xml";
    if (rel_path.ends_with(".png")) return "image/png";
    if (rel_path.ends_with(".jpg") || rel_path.ends_with(".jpeg")) return "image/jpeg";
    if (rel_path.ends_with(".webp")) return "image/webp";
    if (rel_path.ends_with(".ico")) return "image/x-icon";
    if (rel_path.ends_with(".woff2")) return "font/woff2";
    if (rel_path.ends_with(".txt")) return "text/plain; charset=utf-8";
    if (rel_path.ends_with(".xml")) return "application/xml; charset=utf-8";
    return "application/octet-stream";
}

} // namespace

std::optional<std::string> url_decode(std::string_view encoded, bool plus_as_space) {
    auto hex = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    std::string out;
    out.reserve(encoded.size());
    for (std::size_t i = 0; i < encoded.size(); ++i) {
        char c = encoded[i];
        if (c == '%' ) {
            if (i + 2 >= encoded.size()) return std::nullopt;
            int hi = hex(encoded[i + 1]);
            int lo = hex(encoded[i + 2]);
            if (hi < 0 || lo < 0) return std::nullopt;
            char decoded = static_cast<char>((hi << 4) | lo);
            if (decoded == '\0') return std::nullopt;
            out.push_back(decoded);
            i += 2;
        } else if (plus_as_space && c == '+') {
            out.push_back(' ');
        } else {
            if (c == '\0') return std::nullopt;
            out.push_back(c);
        }
    }
    if (!is_valid_utf8(out)) return std::nullopt;
    return out;
}

std::string html_escape(std::string_view raw) {
    std::string out;
    out.reserve(raw.size() + 16);
    for (char c : raw) {
        switch (c) {
            case '&': out += "&amp;"; break;
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            case '"': out += "&quot;"; break;
            case '\'': out += "&#39;"; break;
            default: out.push_back(c); break;
        }
    }
    return out;
}

std::optional<std::string_view> Request::header(std::string_view name) const noexcept {
    for (const auto& h : headers) {
        if (ascii_iequals(h.name, name)) return h.value;
    }
    return std::nullopt;
}

std::size_t Request::header_count(std::string_view name) const noexcept {
    std::size_t n = 0;
    for (const auto& h : headers) {
        if (ascii_iequals(h.name, name)) ++n;
    }
    return n;
}

std::optional<std::string_view> Request::cookie(std::string_view name) const noexcept {
    for (const auto& [k, v] : cookies) {
        if (k == name) return v;
    }
    return std::nullopt;
}

std::optional<std::string_view> Request::route_param(std::string_view name) const noexcept {
    for (const auto& [k, v] : route_params) {
        if (k == name) return v;
    }
    return std::nullopt;
}

std::optional<std::int32_t> Request::route_i32(std::string_view name) const {
    auto sv = route_param(name);
    if (!sv || sv->empty()) return std::nullopt;
    std::int32_t val = 0;
    auto [ptr, ec] = std::from_chars(sv->data(), sv->data() + sv->size(), val);
    if (ec != std::errc{} || ptr != sv->data() + sv->size()) return std::nullopt;
    return val;
}

std::optional<std::string_view> Request::query_bounded(std::string_view name, std::size_t max_chars) const {
    std::optional<std::string_view> found;
    for (const auto& [k, v] : query_params) {
        if (k == name) {
            if (found.has_value()) throw BadHttpRequestError("Duplicate query parameter.");
            if (utf8_codepoints(v) > max_chars) throw BadHttpRequestError("Query parameter exceeds length limit.");
            found = v;
        }
    }
    return found;
}

std::optional<std::string_view> Request::read_list_cursor() const {
    auto c = query_bounded("cursor", wire::layouts::ArticleListCursorMaxBytes);
    if (!c || c->empty()) return std::nullopt;
    if (!is_base64url_chars(*c)) throw PublicListError::invalid_cursor();
    return c;
}

std::optional<std::string_view> Request::read_search_cursor() const {
    auto c = query_bounded("cursor", wire::limits::PublicSearchCursorMaxBytes);
    if (!c || c->empty()) return std::nullopt;
    if (!is_base64url_chars(*c)) throw PublicSearchError::invalid_cursor();
    return c;
}

std::span<const std::uint8_t> Request::require_aeds_body(std::size_t max_bytes) const {
    auto ct = header("Content-Type");
    if (!ct.has_value()) throw BadHttpRequestError("Expected Content-Type: application/octet-stream.", 415);
    std::string_view media = *ct;
    if (auto semi = media.find(';'); semi != std::string_view::npos) media = media.substr(0, semi);
    media = trim_ows(media);
    if (!ascii_iequals(media, wire::Aeds::ContentType)) {
        throw BadHttpRequestError("Expected Content-Type: application/octet-stream.", 415);
    }
    if (body.size() < wire::Aeds::HeaderSize) {
        throw BadHttpRequestError("Truncated AEDS request frame.", 400);
    }
    if (body.size() > max_bytes) {
        throw BadHttpRequestError("AEDS request frame exceeds endpoint byte budget.", 413);
    }
    return body;
}

void Response::set_header(std::string_view name, std::string_view value) {
    for (auto& h : headers) {
        if (ascii_iequals(h.name, name)) {
            h.value = std::string(value);
            return;
        }
    }
    headers.push_back(HeaderPair{std::string(name), std::string(value)});
}

void Response::remove_header(std::string_view name) {
    std::erase_if(headers, [&](const HeaderPair& h) { return ascii_iequals(h.name, name); });
}

void Response::add_set_cookie(std::string_view name, std::string_view value, const CookieOptions& opts) {
    std::string cookie_val = std::format("{}={}; Path={}", name, value, opts.path);
    if (opts.expires_unix_ms.has_value()) {
        cookie_val += "; Expires=" + format_http_date(*opts.expires_unix_ms);
    }
    if (opts.max_age_seconds.has_value()) {
        cookie_val += std::format("; Max-Age={}", *opts.max_age_seconds);
    }
    if (opts.http_only) cookie_val += "; HttpOnly";
    if (opts.secure) cookie_val += "; Secure";
    if (!opts.same_site.empty()) cookie_val += std::format("; SameSite={}", opts.same_site);
    headers.push_back(HeaderPair{"Set-Cookie", std::move(cookie_val)});
}

void Response::clear_cookie(std::string_view name, bool secure) {
    CookieOptions opts;
    opts.http_only = true;
    opts.secure = secure;
    opts.same_site = "Strict";
    opts.max_age_seconds = 0;
    opts.expires_unix_ms = 0;
    add_set_cookie(name, "", opts);
}

void Response::set_no_store() {
    set_header("Cache-Control", "no-store");
}

Response Response::aeds_owned(std::vector<std::uint8_t> frame, int status_code) {
    Response r;
    r.status = status_code;
    r.content_type = std::string(wire::Aeds::ContentType);
    r.owned_body = std::move(frame);
    return r;
}

Response Response::aeds_shared(std::shared_ptr<const void> guard, std::span<const std::uint8_t> frame, int status_code) {
    Response r;
    r.status = status_code;
    r.content_type = std::string(wire::Aeds::ContentType);
    r.lifetime_guard = std::move(guard);
    r.shared_body = frame;
    return r;
}

Response Response::aeds_shared_gz(
    std::shared_ptr<const void> guard,
    std::span<const std::uint8_t> frame,
    std::span<const std::uint8_t> gzip_frame,
    int status_code) {
    Response r;
    r.status = status_code;
    r.content_type = std::string(wire::Aeds::ContentType);
    r.lifetime_guard = std::move(guard);
    r.shared_body = frame;
    r.precompressed_gzip_body = gzip_frame;
    return r;
}

Response Response::aeds_empty_success() {
    return aeds_shared({}, wire::Aeds::empty_success_frame_view(), 200);
}

Response Response::aeds_error(int status_code, std::string_view message, std::string_view details, std::string_view trace_id) {
    auto r = aeds_owned(wire::Aeds::encode_error(status_code, message, details, trace_id), status_code);
    r.set_no_store();
    return r;
}

Response Response::text(std::string body_text, int status_code, std::string_view media_type) {
    Response r;
    r.status = status_code;
    r.content_type = std::string(media_type);
    r.owned_body.assign(reinterpret_cast<const std::uint8_t*>(body_text.data()),
                        reinterpret_cast<const std::uint8_t*>(body_text.data()) + body_text.size());
    return r;
}

Response Response::html_shared(std::shared_ptr<const void> guard, std::span<const std::uint8_t> html_utf8, int status_code) {
    Response r;
    r.status = status_code;
    r.content_type = "text/html; charset=utf-8";
    r.lifetime_guard = std::move(guard);
    r.shared_body = html_utf8;
    return r;
}

Response Response::html_shared_gz(
    std::shared_ptr<const void> guard,
    std::span<const std::uint8_t> html_utf8,
    std::span<const std::uint8_t> gzip_html,
    int status_code) {
    Response r;
    r.status = status_code;
    r.content_type = "text/html; charset=utf-8";
    r.lifetime_guard = std::move(guard);
    r.shared_body = html_utf8;
    r.precompressed_gzip_body = gzip_html;
    return r;
}

Response Response::bytes_owned(std::vector<std::uint8_t> data, std::string_view media_type, int status_code) {
    Response r;
    r.status = status_code;
    r.content_type = std::string(media_type);
    r.owned_body = std::move(data);
    return r;
}

std::shared_ptr<const std::vector<std::uint8_t>> WebSocketConnection::encode_binary_frame(std::span<const std::uint8_t> payload) {
    auto frm = std::make_shared<std::vector<std::uint8_t>>();
    frm->reserve(10 + payload.size());
    frm->push_back(0x82u);
    if (payload.size() < 126) {
        frm->push_back(static_cast<std::uint8_t>(payload.size()));
    } else if (payload.size() <= 0xFFFFu) {
        frm->push_back(126);
        std::uint8_t len2[2];
        write_u16_be(len2, static_cast<std::uint16_t>(payload.size()));
        frm->insert(frm->end(), len2, len2 + 2);
    } else {
        frm->push_back(127);
        std::uint8_t len8[8];
        write_u64_be(len8, static_cast<std::uint64_t>(payload.size()));
        frm->insert(frm->end(), len8, len8 + 8);
    }
    if (!payload.empty()) {
        frm->insert(frm->end(), payload.begin(), payload.end());
    }
    return frm;
}

// =============================================================================
// Compiled O(1) Static-Hash + Segment Radix Trie Router (zero heap alloc per match)
// =============================================================================
namespace {

struct TransparentStrHash {
    using is_transparent = void;
    // Fast 64-bit word-at-a-time multiplicative hash (8x fewer iterations than byte FNV-1a)
    [[nodiscard]] std::size_t operator()(std::string_view sv) const noexcept {
        constexpr std::uint64_t kMul = 0x9E3779B97F4A7C15ULL;
        std::uint64_t h = 0x517CC1B727220A95ULL ^ (sv.size() * kMul);
        const auto* p = reinterpret_cast<const std::uint8_t*>(sv.data());
        std::size_t n = sv.size();
        while (n >= 8) {
            h = std::rotl(h ^ read_u64_le(p), 27) * kMul;
            p += 8;
            n -= 8;
        }
        if (n >= 4) {
            h = std::rotl(h ^ read_u32_le(p), 23) * kMul;
            p += 4;
            n -= 4;
        }
        while (n > 0) {
            h = (h ^ static_cast<std::uint64_t>(*p++)) * kMul;
            --n;
        }
        h ^= h >> 33;
        h *= 0xFF51AFD7ED558CCDULL;
        h ^= h >> 33;
        return static_cast<std::size_t>(h);
    }
    [[nodiscard]] std::size_t operator()(const std::string& s) const noexcept {
        return (*this)(std::string_view(s));
    }
};

enum class RouteParamConstraint : std::uint8_t { Any = 0, Int32 = 1, Int64 = 2, Guid = 3 };

struct RouteSegSpec {
    bool is_param = false;
    std::string literal;
    std::string prefix;
    std::string param_name;
    std::string suffix;
    RouteParamConstraint constraint = RouteParamConstraint::Any;
    int specificity = 0;

    bool same_pattern(const RouteSegSpec& o) const noexcept {
        return is_param == o.is_param && literal == o.literal && prefix == o.prefix &&
               param_name == o.param_name && suffix == o.suffix && constraint == o.constraint;
    }
};

constexpr std::size_t kMaxRouteSegments = 16;

inline std::size_t split_path_segments_stack(std::string_view path, std::array<std::string_view, kMaxRouteSegments>& out) noexcept {
    const char* p = path.data();
    const char* const end = p + path.size();
    std::size_t count = 0;
    while (p < end) {
        while (p < end && *p == '/') ++p;
        if (p >= end) break;
        if (count >= kMaxRouteSegments) [[unlikely]] return kMaxRouteSegments + 1;
        const char* start = p;
        while (p < end && *p != '/') ++p;
        out[count++] = std::string_view(start, static_cast<std::size_t>(p - start));
    }
    return count;
}

RouteSegSpec parse_seg_spec(std::string_view raw) {
    RouteSegSpec spec;
    auto lb = raw.find('{');
    auto rb = raw.find('}', lb == std::string_view::npos ? 0 : lb);
    if (lb == std::string_view::npos || rb == std::string_view::npos) {
        spec.is_param = false;
        spec.literal = std::string(raw);
        spec.specificity = 10;
        return spec;
    }
    spec.is_param = true;
    spec.prefix = std::string(raw.substr(0, lb));
    spec.suffix = std::string(raw.substr(rb + 1));
    spec.specificity = (!spec.prefix.empty() || !spec.suffix.empty()) ? 3 : 1;
    std::string_view inside = raw.substr(lb + 1, rb - lb - 1);
    if (auto col = inside.find(':'); col != std::string_view::npos) {
        spec.param_name = std::string(inside.substr(0, col));
        std::string_view c = inside.substr(col + 1);
        if (c == "int") { spec.constraint = RouteParamConstraint::Int32; spec.specificity += 1; }
        else if (c == "long") { spec.constraint = RouteParamConstraint::Int64; spec.specificity += 1; }
        else if (c == "guid") { spec.constraint = RouteParamConstraint::Guid; spec.specificity += 1; }
    } else {
        spec.param_name = std::string(inside);
    }
    return spec;
}

[[nodiscard]] inline bool validate_int32_sv(std::string_view sv) noexcept {
    const std::size_t n = sv.size();
    if (n == 0) return false;
    if (n <= 9 && sv[0] != '-') [[likely]] {
        for (std::size_t i = 0; i < n; ++i) {
            if (static_cast<unsigned char>(sv[i] - '0') > 9u) return false;
        }
        return true;
    }
    std::int32_t v = 0;
    auto [p, ec] = std::from_chars(sv.data(), sv.data() + n, v);
    return ec == std::errc{} && p == sv.data() + n;
}

[[nodiscard]] inline bool validate_int64_sv(std::string_view sv) noexcept {
    const std::size_t n = sv.size();
    if (n == 0) return false;
    if (n <= 18 && sv[0] != '-') [[likely]] {
        for (std::size_t i = 0; i < n; ++i) {
            if (static_cast<unsigned char>(sv[i] - '0') > 9u) return false;
        }
        return true;
    }
    std::int64_t v = 0;
    auto [p, ec] = std::from_chars(sv.data(), sv.data() + n, v);
    return ec == std::errc{} && p == sv.data() + n;
}

// Zero-allocation parametric segment matcher (only touches decoded_out if '%' is present)
inline bool match_segment_view(
    const RouteSegSpec& spec,
    std::string_view actual,
    std::string_view* out_view,
    std::string* decoded_out) {
    if (!spec.is_param) {
        return actual == spec.literal;
    }
    const std::size_t pre_len = spec.prefix.size();
    const std::size_t suf_len = spec.suffix.size();
    if (actual.size() <= pre_len + suf_len) return false;
    if (pre_len > 0 && std::memcmp(actual.data(), spec.prefix.data(), pre_len) != 0) return false;
    if (suf_len > 0 && std::memcmp(actual.data() + actual.size() - suf_len, spec.suffix.data(), suf_len) != 0) return false;

    std::string_view mid = actual.substr(pre_len, actual.size() - pre_len - suf_len);
    std::string_view val_sv = mid;
    std::string local_decoded;
    if (std::memchr(mid.data(), '%', mid.size()) != nullptr) [[unlikely]] {
        auto decoded = url_decode(mid, false);
        if (!decoded || decoded->empty()) return false;
        if (decoded_out) {
            *decoded_out = std::move(*decoded);
            val_sv = *decoded_out;
        } else {
            local_decoded = std::move(*decoded);
            val_sv = local_decoded;
        }
    }

    if (spec.constraint == RouteParamConstraint::Int32) {
        if (!validate_int32_sv(val_sv)) return false;
    } else if (spec.constraint == RouteParamConstraint::Int64) {
        if (!validate_int64_sv(val_sv)) return false;
    } else if (spec.constraint == RouteParamConstraint::Guid) {
        if (!Uuid::parse(val_sv).has_value()) return false;
    }
    if (out_view) *out_view = val_sv;
    return true;
}

inline bool match_segment(const RouteSegSpec& spec, std::string_view actual, std::string* out_val) {
    std::string_view sv;
    std::string dec;
    if (!match_segment_view(spec, actual, &sv, &dec)) return false;
    if (out_val) {
        if (!dec.empty()) *out_val = std::move(dec);
        else out_val->assign(sv.data(), sv.size());
    }
    return true;
}

[[nodiscard]] bool client_accepts_gzip(const Request& req) noexcept {
    auto ae = req.header("Accept-Encoding");
    if (!ae || ae->empty()) return false;
    std::string_view sv = *ae;
    while (!sv.empty()) {
        auto comma = sv.find(',');
        std::string_view item = trim_ows(comma == std::string_view::npos ? sv : sv.substr(0, comma));
        std::string_view enc = item;
        bool rejected = false;
        if (auto semi = item.find(';'); semi != std::string_view::npos) {
            enc = trim_ows(item.substr(0, semi));
            std::string_view qpart = trim_ows(item.substr(semi + 1));
            if (qpart.starts_with("q=0") && !qpart.starts_with("q=0.")) rejected = true;
            else if (qpart == "q=0.0" || qpart == "q=0.00" || qpart == "q=0.000") rejected = true;
        }
        if (!rejected && (ascii_iequals(enc, "gzip") || ascii_iequals(enc, "x-gzip"))) {
            return true;
        }
        if (comma == std::string_view::npos) break;
        sv.remove_prefix(comma + 1);
    }
    return false;
}

} // namespace

struct Router::CompiledWsRoute {
    std::string exact_path;
    bool has_params = false;
    std::vector<RouteSegSpec> segs;
    WebSocketHandler handler;
    bool admin_only = false;
};

struct Router::Node {
    struct MethodEntry {
        bool present = false;
        RouteHandler handler;
        RouteMetadata meta{};
    };
    struct EndpointLeaf {
        std::array<MethodEntry, 7> methods{};
        bool any_method = false;
    };
    struct TrieNode {
        EndpointLeaf leaf;
        struct LitChild {
            std::string literal;
            std::uint16_t len = 0;
            char first_ch = 0;
            std::unique_ptr<TrieNode> child;
        };
        struct ParamChild {
            RouteSegSpec spec;
            std::unique_ptr<TrieNode> child;
        };
        // Compact flat array of literal children (zero unordered_map udiv/node-chase per Trie depth!)
        std::vector<LitChild> literal_children;
        std::vector<ParamChild> param_children;

        [[nodiscard]] inline TrieNode* find_literal(std::string_view seg) const noexcept {
            const std::size_t n = seg.size();
            if (n == 0) return nullptr;
            const char f = seg[0];
            for (const auto& lc : literal_children) {
                if (lc.len == n && lc.first_ch == f && std::memcmp(lc.literal.data(), seg.data(), n) == 0) {
                    return lc.child.get();
                }
            }
            return nullptr;
        }
    };

    // Power-of-2 open-addressed flat hash table for O(1) exact static routes + 64-bit length bitmask pre-filter!
    struct ExactSlot {
        std::size_t hash = 0;
        std::string path;
        EndpointLeaf leaf;
        bool occupied = false;
    };
    std::vector<ExactSlot> exact_slots;
    std::size_t exact_mask = 0;
    std::size_t exact_count = 0;
    std::uint64_t exact_len_mask = 0;

    [[nodiscard]] inline const EndpointLeaf* find_exact(std::string_view path) const noexcept {
        const std::size_t bit = path.size() < 63 ? path.size() : 63;
        if (((exact_len_mask >> bit) & 1ULL) == 0ULL) return nullptr;
        const std::size_t h = TransparentStrHash{}(path);
        std::size_t idx = h & exact_mask;
        while (true) {
            const auto& sl = exact_slots[idx];
            if (!sl.occupied) return nullptr;
            if (sl.hash == h && sl.path.size() == path.size() &&
                std::memcmp(sl.path.data(), path.data(), path.size()) == 0) {
                return &sl.leaf;
            }
            idx = (idx + 1) & exact_mask;
        }
    }

    EndpointLeaf& emplace_exact(std::string_view path) {
        if (exact_slots.empty() || (exact_count + 1) * 2 >= exact_slots.size()) {
            const std::size_t new_cap = exact_slots.empty() ? 64 : (exact_slots.size() * 2);
            std::vector<ExactSlot> next(new_cap);
            const std::size_t nmask = new_cap - 1;
            for (auto& sl : exact_slots) {
                if (!sl.occupied) continue;
                std::size_t ni = sl.hash & nmask;
                while (next[ni].occupied) ni = (ni + 1) & nmask;
                next[ni] = std::move(sl);
            }
            exact_slots = std::move(next);
            exact_mask = nmask;
        }
        const std::size_t h = TransparentStrHash{}(path);
        std::size_t idx = h & exact_mask;
        while (exact_slots[idx].occupied) {
            if (exact_slots[idx].hash == h && exact_slots[idx].path == path) {
                return exact_slots[idx].leaf;
            }
            idx = (idx + 1) & exact_mask;
        }
        auto& dst = exact_slots[idx];
        dst.hash = h;
        dst.path.assign(path.data(), path.size());
        dst.occupied = true;
        ++exact_count;
        exact_len_mask |= (1ULL << (path.size() < 63 ? path.size() : 63));
        return dst.leaf;
    }

    TrieNode trie_root;
};

Router::Router() : root_(std::make_unique<Node>()) {}
Router::~Router() = default;

void Router::add(Method method, std::string_view pattern, RouteHandler handler, RouteMetadata meta) {
    const std::size_t m_idx = static_cast<std::size_t>(method);
    if (m_idx >= 7) return;

    std::array<std::string_view, kMaxRouteSegments> segs{};
    std::size_t nseg = split_path_segments_stack(pattern, segs);
    if (nseg > kMaxRouteSegments) return;

    bool has_param = false;
    std::vector<RouteSegSpec> specs;
    specs.reserve(nseg);
    for (std::size_t i = 0; i < nseg; ++i) {
        auto sp = parse_seg_spec(segs[i]);
        if (sp.is_param) has_param = true;
        specs.push_back(std::move(sp));
    }

    // Insert into Trie (always, so fallback/405 resolution across static + parametric sibling patterns stays exact)
    Node::TrieNode* cur = &root_->trie_root;
    for (const auto& sp : specs) {
        if (!sp.is_param) {
            if (Node::TrieNode* found = cur->find_literal(sp.literal)) {
                cur = found;
            } else {
                auto nxt = std::make_unique<Node::TrieNode>();
                auto* ptr = nxt.get();
                cur->literal_children.push_back(Node::TrieNode::LitChild{
                    sp.literal,
                    static_cast<std::uint16_t>(sp.literal.size()),
                    sp.literal.empty() ? '\0' : sp.literal[0],
                    std::move(nxt),
                });
                cur = ptr;
            }
        } else {
            Node::TrieNode* found = nullptr;
            for (auto& pc : cur->param_children) {
                if (pc.spec.same_pattern(sp)) {
                    found = pc.child.get();
                    break;
                }
            }
            if (!found) {
                auto nxt = std::make_unique<Node::TrieNode>();
                found = nxt.get();
                cur->param_children.push_back(Node::TrieNode::ParamChild{sp, std::move(nxt)});
                std::stable_sort(cur->param_children.begin(), cur->param_children.end(),
                                 [](const auto& a, const auto& b) {
                                     return a.spec.specificity > b.spec.specificity;
                                 });
            }
            cur = found;
        }
    }

    if (!has_param) {
        std::string canonical = "/";
        for (std::size_t i = 0; i < nseg; ++i) {
            if (i > 0) canonical.push_back('/');
            canonical.append(segs[i]);
        }
        auto& exact_leaf = root_->emplace_exact(canonical);
        exact_leaf.any_method = true;
        exact_leaf.methods[m_idx] = Node::MethodEntry{true, handler, meta};
    }

    cur->leaf.any_method = true;
    cur->leaf.methods[m_idx] = Node::MethodEntry{true, std::move(handler), meta};
}

void Router::add_methods(std::span<const Method> methods, std::string_view pattern, RouteHandler handler, RouteMetadata meta) {
    for (Method m : methods) add(m, pattern, handler, meta);
}

void Router::add_websocket(std::string_view exact_path, WebSocketHandler ws_handler, bool admin_only_origin) {
    CompiledWsRoute r;
    r.exact_path = std::string(exact_path);
    r.handler = std::move(ws_handler);
    r.admin_only = admin_only_origin;
    std::array<std::string_view, kMaxRouteSegments> segs{};
    std::size_t n = split_path_segments_stack(exact_path, segs);
    if (n <= kMaxRouteSegments) {
        r.segs.reserve(n);
        for (std::size_t i = 0; i < n; ++i) {
            auto sp = parse_seg_spec(segs[i]);
            if (sp.is_param) r.has_params = true;
            r.segs.push_back(std::move(sp));
        }
    }
    ws_routes_.push_back(std::move(r));
}

void Router::set_fallback(RouteHandler fallback_handler) {
    fallback_ = std::move(fallback_handler);
}

namespace {

void collect_allowed(const std::array<bool, 7>& present, std::vector<Method>& out) {
    for (std::size_t m = 0; m < 7; ++m) {
        if (present[m]) {
            auto mm = static_cast<Method>(m);
            if (std::find(out.begin(), out.end(), mm) == out.end()) out.push_back(mm);
        }
    }
}

} // namespace

Router::MatchResult Router::match(
    Method method,
    std::string_view path,
    std::vector<std::pair<std::string, std::string>>& out_params) const {
    MatchResult res{};
    out_params.clear();
    const std::size_t m_idx = static_cast<std::size_t>(method);

    // 1. O(1) flat open-addressed static route fast-path (zero udiv, zero segment split, zero allocations)
    if (const auto* leaf = root_->find_exact(path)) {
        if (m_idx < 7 && leaf->methods[m_idx].present) [[likely]] {
            res.handler = &leaf->methods[m_idx].handler;
            res.meta = leaf->methods[m_idx].meta;
            return res;
        }
        if (method == Method::Head && leaf->methods[static_cast<std::size_t>(Method::Get)].present) {
            res.handler = &leaf->methods[static_cast<std::size_t>(Method::Get)].handler;
            res.meta = leaf->methods[static_cast<std::size_t>(Method::Get)].meta;
            return res;
        }
    }

    // 2. Compiled Segment Radix Trie traversal with iterative literal prefix descent (ZERO recursion on prefix!)
    std::array<std::string_view, kMaxRouteSegments> segs;
    const std::size_t nseg = split_path_segments_stack(path, segs);
    if (nseg > kMaxRouteSegments) [[unlikely]] return res;

    // Fast iterative descent across unambiguous literal-only prefix nodes (e.g. /api/binary/article/...)
    const Node::TrieNode* start_node = &root_->trie_root;
    std::size_t start_depth = 0;
    while (start_depth < nseg && start_node->param_children.empty()) {
        const Node::TrieNode* lit = start_node->find_literal(segs[start_depth]);
        if (!lit) {
            if (fallback_ && (method == Method::Get || method == Method::Head)) res.handler = &fallback_;
            return res;
        }
        start_node = lit;
        ++start_depth;
    }

    // Ultra-fast terminal single-param leaf shortcut (handles /api/binary/article/{id:int}.aeds with ZERO recursion!)
    if (start_depth + 1 == nseg && start_node->literal_children.empty() && start_node->param_children.size() == 1) {
        const auto& pc = start_node->param_children[0];
        const Node::TrieNode& leaf_node = *pc.child;
        if (leaf_node.leaf.any_method && m_idx < 7 && leaf_node.leaf.methods[m_idx].present) [[likely]] {
            std::string_view val_sv;
            std::string dec;
            const std::string_view seg = segs[start_depth];
            bool ok = (std::memchr(seg.data(), '%', seg.size()) == nullptr)
                ? match_segment_view(pc.spec, seg, &val_sv, nullptr)
                : match_segment_view(pc.spec, seg, &val_sv, &dec);
            if (ok) [[likely]] {
                if (!dec.empty()) [[unlikely]] {
                    out_params.emplace_back(pc.spec.param_name, std::move(dec));
                } else {
                    out_params.emplace_back(pc.spec.param_name, std::string(val_sv));
                }
                res.handler = &leaf_node.leaf.methods[m_idx].handler;
                res.meta = leaf_node.leaf.methods[m_idx].meta;
                return res;
            }
        }
    }

    struct StackParam {
        std::string_view name;
        std::string_view val;
        int dec_idx;
    };

    // Lazily allocated ONLY if a parametric segment actually contains '%' URL-encoding
    std::vector<std::string> decoded_pool;
    StackParam cur_params[kMaxRouteSegments];
    std::size_t cur_n = 0;

    const Node::MethodEntry* best_entry = nullptr;
    const Node::MethodEntry* head_get = nullptr;
    StackParam head_params[kMaxRouteSegments];
    std::size_t head_n = 0;
    std::array<bool, 7> other_methods{};
    bool any_other = false;

    auto dfs = [&](auto&& self, const Node::TrieNode& node, std::size_t depth) -> bool {
        if (depth == nseg) {
            if (!node.leaf.any_method) return false;
            if (m_idx < 7 && node.leaf.methods[m_idx].present) [[likely]] {
                best_entry = &node.leaf.methods[m_idx];
                return true;
            }
            if (method == Method::Head && !head_get &&
                node.leaf.methods[static_cast<std::size_t>(Method::Get)].present) {
                head_get = &node.leaf.methods[static_cast<std::size_t>(Method::Get)];
                head_n = cur_n;
                for (std::size_t k = 0; k < cur_n; ++k) head_params[k] = cur_params[k];
            }
            for (std::size_t m = 0; m < 7; ++m) {
                if (node.leaf.methods[m].present) {
                    other_methods[m] = true;
                    any_other = true;
                }
            }
            return false;
        }

        // Literal children have highest specificity — flat array scan (zero hash, zero udiv)
        if (const Node::TrieNode* lit = node.find_literal(segs[depth])) {
            if (self(self, *lit, depth + 1)) return true;
        }

        // Parametric children sorted by descending specificity
        for (const auto& pc : node.param_children) {
            std::string_view val_sv;
            int dec_idx = -1;
            const std::string_view seg = segs[depth];
            if (std::memchr(seg.data(), '%', seg.size()) == nullptr) [[likely]] {
                if (!match_segment_view(pc.spec, seg, &val_sv, nullptr)) continue;
            } else {
                std::string dec;
                if (!match_segment_view(pc.spec, seg, &val_sv, &dec)) continue;
                if (!dec.empty()) {
                    dec_idx = static_cast<int>(decoded_pool.size());
                    decoded_pool.push_back(std::move(dec));
                    val_sv = decoded_pool.back();
                }
            }
            cur_params[cur_n++] = StackParam{pc.spec.param_name, val_sv, dec_idx};
            if (self(self, *pc.child, depth + 1)) return true;
            --cur_n;
        }
        return false;
    };

    if (dfs(dfs, *start_node, start_depth) && best_entry) [[likely]] {
        // Materialize params ONCE into caller's pre-reserved vector (short names/IDs fit SSO = 0 heap allocs!)
        for (std::size_t k = 0; k < cur_n; ++k) {
            const auto& sp = cur_params[k];
            if (sp.dec_idx >= 0) [[unlikely]] {
                out_params.emplace_back(std::string(sp.name), std::move(decoded_pool[static_cast<std::size_t>(sp.dec_idx)]));
            } else {
                out_params.emplace_back(std::string(sp.name), std::string(sp.val));
            }
        }
        res.handler = &best_entry->handler;
        res.meta = best_entry->meta;
        return res;
    }
    if (head_get) {
        for (std::size_t k = 0; k < head_n; ++k) {
            const auto& sp = head_params[k];
            out_params.emplace_back(std::string(sp.name), std::string(sp.val));
        }
        res.handler = &head_get->handler;
        res.meta = head_get->meta;
        return res;
    }
    if (any_other) {
        res.path_matched_other_method = true;
        collect_allowed(other_methods, res.allowed_methods);
        return res;
    }
    if (fallback_ && (method == Method::Get || method == Method::Head)) {
        res.handler = &fallback_;
    }
    return res;
}

bool Router::is_nonblocking_fast_path(Method method, std::string_view path) const noexcept {
    if (method != Method::Get && method != Method::Head) return false;
    const std::size_t m_idx = static_cast<std::size_t>(method);

    if (const auto* leaf = root_->find_exact(path)) {
        if (m_idx < 7 && leaf->methods[m_idx].present) return leaf->methods[m_idx].meta.nonblocking_fast_path;
        if (method == Method::Head && leaf->methods[static_cast<std::size_t>(Method::Get)].present) {
            return leaf->methods[static_cast<std::size_t>(Method::Get)].meta.nonblocking_fast_path;
        }
        return false;
    }

    std::array<std::string_view, kMaxRouteSegments> segs{};
    const std::size_t nseg = split_path_segments_stack(path, segs);
    if (nseg > kMaxRouteSegments) return false;

    auto dfs = [&](auto&& self, const Node::TrieNode& node, std::size_t depth) noexcept -> int {
        if (depth == nseg) {
            if (!node.leaf.any_method) return -1;
            if (m_idx < 7 && node.leaf.methods[m_idx].present) {
                return node.leaf.methods[m_idx].meta.nonblocking_fast_path ? 1 : 0;
            }
            if (method == Method::Head && node.leaf.methods[static_cast<std::size_t>(Method::Get)].present) {
                return node.leaf.methods[static_cast<std::size_t>(Method::Get)].meta.nonblocking_fast_path ? 1 : 0;
            }
            return 0;
        }
        if (const Node::TrieNode* lit = node.find_literal(segs[depth])) {
            int r = self(self, *lit, depth + 1);
            if (r >= 0) return r;
        }
        for (const auto& pc : node.param_children) {
            try {
                if (!match_segment_view(pc.spec, segs[depth], nullptr, nullptr)) continue;
            } catch (...) {
                return 0;
            }
            int r = self(self, *pc.child, depth + 1);
            if (r >= 0) return r;
        }
        return -1;
    };

    return dfs(dfs, root_->trie_root, 0) == 1;
}

const WebSocketHandler* Router::match_websocket(std::string_view path, bool& out_admin_only) const noexcept {
    std::array<std::string_view, kMaxRouteSegments> actual_segs{};
    const std::size_t nseg = split_path_segments_stack(path, actual_segs);
    for (const auto& r : ws_routes_) {
        if (!r.has_params) {
            if (r.exact_path == path) {
                out_admin_only = r.admin_only;
                return &r.handler;
            }
            continue;
        }
        if (r.segs.size() == nseg) {
            bool ok = true;
            for (std::size_t i = 0; i < nseg; ++i) {
                try {
                    if (!match_segment(r.segs[i], actual_segs[i], nullptr)) {
                        ok = false;
                        break;
                    }
                } catch (...) {
                    ok = false;
                    break;
                }
            }
            if (ok) {
                out_admin_only = r.admin_only;
                return &r.handler;
            }
        }
    }
    return nullptr;
}

// =============================================================================
// 64-Shard O(1) GCRA Per-IP Rate Limiter (131,072 IP capacity, zero global lock,
// zero alloc on hot IP lookup, O(1) LRU tail eviction — fuses V2 PublicMediaAddressRate)
// =============================================================================
namespace {

class ShardedGcraLimiter {
public:
    static constexpr std::size_t NumShards = 64;
    static constexpr std::size_t MaxEntriesPerShard = 2048; // 64 * 2048 = 131,072 IPs

    ShardedGcraLimiter() noexcept : instance_id_(next_instance_id()) {}

    [[nodiscard]] bool allow(std::string_view ip, std::size_t policy_slot, int rate_per_sec) {
        if (rate_per_sec <= 0) return false;
        const std::size_t slot = std::min<std::size_t>(policy_slot, 3);
        const std::size_t hash = TransparentStrHash{}(ip);
        const std::int64_t now_ns = monotonic_ns();

        // Thread-local micro-batch lease for high-rate public policies (rate_per_sec >= 128):
        // Eliminates single-hot-IP cross-core mutex serialization (e.g. NAT/proxy/loopback) by 12x-32x,
        // while low-rate security/command/PDF policies (<128/s) stay 100% exact single-token per request!
        const int max_batch = (rate_per_sec >= 128 && ip.size() <= 46)
            ? std::min<int>(32, std::max<int>(1, rate_per_sec / 32))
            : 1;

        struct LocalLease {
            std::uint64_t owner_id = 0;
            std::size_t hash = 0;
            std::size_t slot = 0;
            int rate = 0;
            int remaining = 0;
            std::int64_t expires_ns = 0;
            std::uint8_t ip_len = 0;
            char ip_buf[48]{};
        };
        thread_local std::array<LocalLease, 4> tls_cache{};
        thread_local std::size_t tls_evict_idx = 0;

        LocalLease* matched_tls = nullptr;
        bool hot_refill = false;
        int expired_unused = 0;
        if (max_batch > 1) {
            for (auto& le : tls_cache) {
                if (le.owner_id == instance_id_ && le.hash == hash && le.slot == slot &&
                    le.rate == rate_per_sec && le.ip_len == ip.size() &&
                    std::memcmp(le.ip_buf, ip.data(), ip.size()) == 0) {
                    if (le.remaining > 0 && now_ns < le.expires_ns) [[likely]] {
                        --le.remaining;
                        return true;
                    }
                    hot_refill = (le.remaining == 0 && now_ns < le.expires_ns);
                    expired_unused = le.remaining;
                    le.remaining = 0;
                    matched_tls = &le;
                    break;
                }
            }
        }

        Shard& sh = shards_[hash & (NumShards - 1)];
        const std::int64_t emission_ns = std::max<std::int64_t>(1LL, 1'000'000'000LL / static_cast<std::int64_t>(rate_per_sec));
        const std::int64_t burst_tokens = std::max<std::int64_t>(4, rate_per_sec);
        const std::int64_t burst_ns = emission_ns * burst_tokens;
        int granted = 1;

        {
            std::lock_guard lk(sh.mu);
            auto it = sh.index.find(ip);
            if (it != sh.index.end()) {
                auto list_it = it->second;
                if (expired_unused > 0) {
                    // Refund unused tokens from expired TLS lease so low-rate clients never leak GCRA budget!
                    list_it->tat_ns[slot] -= emission_ns * expired_unused;
                }
                std::int64_t tat = std::max(now_ns, list_it->tat_ns[slot]);
                if (tat - now_ns > burst_ns) {
                    return false;
                }
                if (hot_refill && max_batch > 1) {
                    std::int64_t headroom = burst_ns - (tat - now_ns);
                    std::int64_t affordable = 1 + (headroom / emission_ns);
                    granted = static_cast<int>(std::min<std::int64_t>(max_batch, std::max<std::int64_t>(1, affordable / 4)));
                }
                list_it->tat_ns[slot] = tat + emission_ns * granted;
                if (list_it != sh.lru.begin()) {
                    sh.lru.splice(sh.lru.begin(), sh.lru, list_it);
                }
            } else {
                if (sh.lru.size() >= MaxEntriesPerShard) {
                    auto& victim = sh.lru.back();
                    sh.index.erase(victim.ip);
                    sh.lru.pop_back();
                }
                Entry e;
                e.ip = std::string(ip);
                e.tat_ns[slot] = now_ns + emission_ns * granted;
                sh.lru.push_front(std::move(e));
                sh.index.emplace(std::string_view(sh.lru.front().ip), sh.lru.begin());
            }
        }

        if (max_batch > 1) {
            LocalLease& dst = matched_tls ? *matched_tls : tls_cache[(tls_evict_idx++) & 3];
            dst.owner_id = instance_id_;
            dst.hash = hash;
            dst.slot = slot;
            dst.rate = rate_per_sec;
            dst.remaining = granted - 1;
            dst.expires_ns = now_ns + 10'000'000LL; // 10ms adaptive lease window
            dst.ip_len = static_cast<std::uint8_t>(ip.size());
            std::memcpy(dst.ip_buf, ip.data(), ip.size());
        }
        return true;
    }

private:
    static std::uint64_t next_instance_id() noexcept {
        static std::atomic<std::uint64_t> seq{1};
        return seq.fetch_add(1, std::memory_order_relaxed);
    }

    struct Entry {
        std::string ip;
        std::array<std::int64_t, 4> tat_ns{};
    };

    struct alignas(64) Shard {
        std::mutex mu;
        std::list<Entry> lru;
        std::unordered_map<std::string_view, std::list<Entry>::iterator, TransparentStrHash, std::equal_to<>> index;
    };

    std::uint64_t instance_id_ = 0;
    std::array<Shard, NumShards> shards_;
};

} // namespace

struct HttpServer::Impl {
    HttpServer::H2Handoff h2_handoff;
    Router& router;
    RequestPipelineConfig cfg;
    ImmediateConcurrencyLimiter query_limiter;
    ImmediateConcurrencyLimiter command_limiter;
    ImmediateConcurrencyLimiter pdf_limiter;
    ShardedGcraLimiter gcra_limiter;

    StripedCounter stat_requests;
    StripedCounter stat_fast_inline;
    StripedCounter stat_fast_deferred;
    StripedCounter stat_worker_pool;
    StripedCounter stat_gzip_served;
    StripedCounter stat_rate_limited;
    StripedCounter stat_slow_clients_evicted;

    int listener_fd = -1;
    std::uint16_t local_port = 0;
    std::atomic<bool> internal_stop{false};
    std::vector<std::jthread> workers;

    struct BulkSendBudget {
        std::atomic<std::size_t> outstanding{0};

        bool try_charge(std::size_t bytes) noexcept {
            auto used = outstanding.load(std::memory_order_relaxed);
            do {
                // A single oversize export still works, but only when alone.
                if (!bulk_export_send_fits(used, bytes)) return false;
            } while (!outstanding.compare_exchange_weak(used, used + bytes, std::memory_order_relaxed));
            return true;
        }
    };
    struct BulkSendCharge {
        std::shared_ptr<BulkSendBudget> budget;
        std::shared_ptr<const void> previous_guard;
        std::size_t bytes = 0;
        ~BulkSendCharge() {
            if (bytes != 0) budget->outstanding.fetch_sub(bytes, std::memory_order_relaxed);
        }
    };
    const std::shared_ptr<BulkSendBudget> bulk_send_budget = std::make_shared<BulkSendBudget>();

    bool hold_bulk_send_budget(Response& response) {
        const auto bytes = response.owned_body.capacity();
        if (response.status != 200 || bytes == 0) return true;
        auto charge = std::make_shared<BulkSendCharge>();
        charge->budget = bulk_send_budget;
        if (!bulk_send_budget->try_charge(bytes)) return false;
        charge->bytes = bytes;
        charge->previous_guard = std::move(response.lifetime_guard);
        response.lifetime_guard = std::move(charge);
        return true;
    }

    struct WorkPool {
        explicit WorkPool(std::size_t capacity, bool prune_cancelled = false)
            : capacity(capacity), prune_cancelled(prune_cancelled) {}

        struct Task {
            std::function<void()> run;
            std::stop_token cancel;
        };

        bool enqueue(std::function<void()> task, std::stop_token cancel = {}) {
            {
                std::lock_guard lock(mu);
                if (closed || cancel.stop_requested()) return false;
                if (tasks.size() >= capacity && prune_cancelled) {
                    std::erase_if(tasks, [](const Task& queued) { return queued.cancel.stop_requested(); });
                }
                if (tasks.size() >= capacity) return false;
                tasks.push_back(Task{std::move(task), std::move(cancel)});
            }
            cv.notify_one();
            return true;
        }

        void start(std::size_t n) {
            {
                std::lock_guard lock(mu);
                closed = false;
            }
            threads.reserve(n);
            for (std::size_t i = 0; i < n; ++i) {
                threads.emplace_back([this] {
                    sys::set_thread_worker_priority();
                    while (true) {
                        Task task;
                        {
                            std::unique_lock lock(mu);
                            cv.wait(lock, [this] { return closed || !tasks.empty(); });
                            if (tasks.empty()) break;
                            task = std::move(tasks.front());
                            tasks.pop_front();
                        }
                        if (!task.cancel.stop_requested()) try { task.run(); } catch (...) {}
                    }
                });
            }
        }

        void close(bool drain) noexcept {
            {
                std::lock_guard lock(mu);
                closed = true;
                if (!drain) tasks.clear();
            }
            cv.notify_all();
        }

        void join() noexcept { threads.clear(); }

        const std::size_t capacity;
        const bool prune_cancelled;
        std::mutex mu;
        std::condition_variable cv;
        std::deque<Task> tasks;
        std::vector<std::jthread> threads;
        bool closed = true;
    };

    struct ResumeGate {
        std::mutex mu;
        bool closed = false;
    };
    ResumeGate resume_gate;

    // CPU-heavy cold renders never park threads that are needed by DB/disk work.
    WorkPool general_work{4096};
    WorkPool cold_work;
    WorkPool bulk_export_work{6, true};

    Impl(Router& r, RequestPipelineConfig pcfg)
        : router(r),
          cfg(std::move(pcfg)),
          query_limiter(std::max(1, pcfg.query_permits)),
          command_limiter(std::max(1, pcfg.command_permits)),
          pdf_limiter(std::max(1, pcfg.pdf_permits)),
          cold_work(static_cast<std::size_t>(std::clamp(cfg.query_permits, 1, 4096))) {}

    void start_work_pool() {
        {
            std::lock_guard lock(resume_gate.mu);
            resume_gate.closed = false;
        }
        std::size_t n = cfg.work_threads;
        if (n == 0) {
            unsigned hw = std::thread::hardware_concurrency();
            n = std::clamp<std::size_t>(hw == 0 ? 8 : static_cast<std::size_t>(hw) * 2, 8, 32);
        }
        general_work.start(n);
        cold_work.start(4);
        bulk_export_work.start(3);
    }

    void stop_work_pool() noexcept {
        internal_stop.store(true, std::memory_order_release);
        {
            std::lock_guard lock(resume_gate.mu);
            resume_gate.closed = true;
        }
        general_work.close(true);
        cold_work.close(false); // Queued reads have no effects; the reactor is closing their sockets.
        bulk_export_work.close(false);
        general_work.join();
        cold_work.join();
        bulk_export_work.join();
    }

    bool check_ip_rate(std::string_view ip, std::size_t policy_slot, int limit_per_sec) {
        bool ok = gcra_limiter.allow(ip, policy_slot, limit_per_sec);
        if (!ok) stat_rate_limited.add();
        return ok;
    }

    void apply_security_headers(const Request& req, Response& resp) const {
        resp.set_header(wire::headers::TraceId, req.trace_id);
        resp.set_header("X-Content-Type-Options", "nosniff");
        resp.set_header("X-Frame-Options", "DENY");
        resp.set_header("Referrer-Policy", "same-origin");
        resp.set_header("Permissions-Policy", "camera=(), microphone=(), geolocation=()");
        resp.set_header("Content-Security-Policy",
            "default-src 'self'; script-src 'self' 'wasm-unsafe-eval'; style-src 'self' 'unsafe-inline'; "
            "img-src 'self' data: blob: https:; worker-src 'self' blob:; connect-src 'self' ws: wss:; "
            "object-src 'none'; base-uri 'none'; frame-ancestors 'none'");
        if (req.is_https) {
            resp.set_header("Strict-Transport-Security", "max-age=31536000; includeSubDomains");
        }
    }

    Response make_pipeline_error(const Request& req, int status, std::string_view msg, std::string_view details = {}) const {
        Response resp = is_binary_api_path(req.path)
            ? Response::aeds_error(status, msg, details, req.trace_id)
            : Response::text(std::string(msg), status);
        resp.set_no_store();
        if (status == 503 || status == 429) resp.set_header("Retry-After", "1");
        apply_security_headers(req, resp);
        return resp;
    }

    static bool is_valid_forwarded_ip(std::string_view ip) noexcept {
        if (ip.empty() || ip.size() > 45) return false;
        if (ip.find('%') != std::string_view::npos || ip.find('[') != std::string_view::npos ||
            ip.find(',') != std::string_view::npos || ip.find(' ') != std::string_view::npos) {
            return false;
        }
        if (IpCidrTable::parse_ipv4(ip).has_value()) return true;
        // Strict IPv6 hex/colon syntax validation (no zone IDs, no brackets)
        bool has_colon = false;
        for (char c : ip) {
            if (c == ':') { has_colon = true; continue; }
            if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F') || c == '.') continue;
            return false;
        }
        return has_colon;
    }

    static bool is_admin_surface_path(std::string_view path) noexcept {
        auto seg = [&](std::string_view prefix) noexcept {
            return path == prefix || (path.size() > prefix.size() && path.starts_with(prefix) && path[prefix.size()] == '/');
        };
        return seg("/admin") || seg("/api/v2/admin/identity") || seg("/api/v2/authoring") ||
               seg("/api/v2/media") || path == "/api/binary/system/page" ||
               seg("/api/binary/author/comments");
    }

    bool verify_same_origin_mutation(const Request& req, bool admin_only_route) const {
        if (!req.is_https && !req.peer_is_loopback) return false;
        if (auto sfs = req.header("Sec-Fetch-Site")) {
            if (!ascii_iequals(*sfs, "same-origin")) return false;
        }
        const std::size_t orig_count = req.header_count("Origin");
        if (orig_count > 1) return false;
        if (orig_count == 1) {
            auto origin = req.header("Origin");
            if (!origin || *origin == "null") return false;
            std::string expected_cur = std::format("{}://{}", req.scheme, req.host);
            if (!ascii_iequals(*origin, expected_cur)) return false;
            if (admin_only_route && cfg.admin_origin_authority.has_value() && cfg.admin_origin_scheme.has_value()) {
                std::string expected_adm = std::format("{}://{}", *cfg.admin_origin_scheme, *cfg.admin_origin_authority);
                if (!ascii_iequals(*origin, expected_adm)) return false;
            }
        }
        return true;
    }

    // Returns true if dynamic gzip exceeded reactor CPU budget and requires WorkPool offload
    bool maybe_apply_gzip(const Request& req, Response& resp) {
        if (resp.status != 200 || req.method == Method::Head || resp.sendfile_fd >= 0) return false;
        for (const auto& h : resp.headers) {
            if (ascii_iequals(h.name, "Content-Encoding")) return false;
        }
        if (!client_accepts_gzip(req)) return false;

        std::span<const std::uint8_t> raw = !resp.shared_body.empty()
            ? resp.shared_body
            : std::span<const std::uint8_t>(resp.owned_body);
        if (raw.empty()) return false;

        if (!resp.precompressed_gzip_body.empty() && resp.precompressed_gzip_body.size() < raw.size()) {
            resp.shared_body = resp.precompressed_gzip_body;
            resp.owned_body.clear();
            resp.set_header("Content-Encoding", "gzip");
            resp.set_header("Vary", "Accept-Encoding");
            stat_gzip_served.add();
            return false;
        }

        if (resp.allow_dynamic_gzip && raw.size() >= 1024 && raw.size() <= 4 * 1024 * 1024) {
            // Hard reactor CPU guard: never run >= 8 KiB dynamic DEFLATE synchronously on a network event loop thread!
            if (req.on_reactor_thread && raw.size() >= 8192) {
                return true;
            }
            auto gz = zip::gzip_compress(raw, 1);
            if (gz.size() + 64 < raw.size()) {
                resp.shared_body = {};
                resp.lifetime_guard.reset();
                resp.owned_body = std::move(gz);
                resp.set_header("Content-Encoding", "gzip");
                resp.set_header("Vary", "Accept-Encoding");
                stat_gzip_served.add();
            }
        }
        return false;
    }

    template<class Producer>
    Response invoke_and_finish(const Request& req, const RouteMetadata& meta,
                               bool materialize_static_headers, Producer&& produce) {
        Response resp;
        try {
            resp = produce();
        } catch (const BadHttpRequestError& e) {
            resp = make_pipeline_error(req, e.status_code, e.what());
        } catch (const ProtocolError& e) {
            resp = make_pipeline_error(req, 400, e.what(), "protocol_error");
        } catch (const PublicListError& e) {
            resp = make_pipeline_error(req, e.status, e.what(), e.details);
        } catch (const PublicSearchError& e) {
            resp = make_pipeline_error(req, e.status, e.what(), e.details);
        } catch (const AuthorHeadingBudgetError& e) {
            resp = make_pipeline_error(req, 422, e.what(), "heading_budget_exceeded");
        } catch (const BusinessError& e) {
            int st = meta.private_media_hide_errors && (e.http_status() == 403 || e.http_status() == 404)
                         ? 404
                         : e.http_status();
            resp = make_pipeline_error(req, st, st == 404 && meta.private_media_hide_errors ? "Not found." : e.what(), e.details);
        } catch (const PublicUnavailableError& e) {
            resp = make_pipeline_error(req, 503, e.what(), "temporarily_unavailable");
        } catch (const pg::PgError& e) {
            if (e.is_serialization_failure() || e.is_unique_violation()) {
                resp = make_pipeline_error(req, 409, "Concurrent modification conflict.", "db_conflict");
            } else {
                resp = make_pipeline_error(req, 500, "Internal server error.");
            }
        } catch (const std::exception&) {
            resp = make_pipeline_error(req, 500, "Internal server error.");
        }

        // Cooperative Reactor Offload: return sentinel immediately without finalizing headers or gzip!
        if (resp.worker_lane != WorkerLane::None || resp.is_deferred()) {
            if (resp.sendfile_fd >= 0) {
                sys::close_fd(resp.sendfile_fd);
                resp.sendfile_fd = -1;
            }
            return resp;
        }

        // Final post-commit lease verification for non-error responses on protected endpoints
        if (resp.status < 500 && cfg.lease_is_current && !cfg.lease_is_current()) {
            if (resp.sendfile_fd >= 0) {
                sys::close_fd(resp.sendfile_fd);
                resp.sendfile_fd = -1;
            }
            return make_pipeline_error(req, 503, "This operation is temporarily unavailable.", "lease_unavailable");
        }

        if (maybe_apply_gzip(req, resp)) {
            if (resp.sendfile_fd >= 0) {
                sys::close_fd(resp.sendfile_fd);
                resp.sendfile_fd = -1;
            }
            return Response::defer_to_work_pool();
        }
        if (materialize_static_headers) {
            apply_security_headers(req, resp);
        } else {
            resp.use_static_security_headers = true;
        }
        if (cfg.observe_traffic) {
            try { cfg.observe_traffic(req, resp.status); } catch (...) {}
        }
        return resp;
    }

    Response dispatch_internal(
        Request& req,
        const Router::MatchResult* prematched,
        bool materialize_static_headers,
        bool already_admitted = false,
        std::optional<ImmediateConcurrencyLimiter::Permit>* waiting_permit = nullptr) {
        if (!already_admitted) {
            stat_requests.add();
            if (req.trace_id.empty()) fill_trace_id_in_place(req.trace_id);

            if (cfg.trust_loopback_proxy) {
                if (!req.peer_is_loopback) {
                    return make_pipeline_error(req, 403, "A local reverse proxy is required.");
                }
                if (req.header_count("X-Forwarded-For") != 1 || req.header_count("X-Forwarded-Proto") != 1) {
                    return make_pipeline_error(req, 400, "Invalid forwarding headers.");
                }
                auto xff = req.header("X-Forwarded-For");
                auto xfp = req.header("X-Forwarded-Proto");
                if (!xff || !xfp || !is_valid_forwarded_ip(*xff) || (*xfp != "https" && *xfp != "http")) {
                    return make_pipeline_error(req, 400, "Invalid forwarding headers.");
                }
                req.remote_ip = std::string(*xff);
                req.scheme = std::string(*xfp);
                req.is_https = (*xfp == "https");
                if (!req.is_https) {
                    return make_pipeline_error(req, 403, "Secure transport is required.");
                }
            }

            // Reject retired V1 / legacy-media paths immediately
            if (req.path == "/legacy-media" || req.path.starts_with("/legacy-media/")) {
                return make_pipeline_error(req, 404, "Not found.");
            }
        }

        // Fail-closed InstanceLease check (always verified before execution)
        if (cfg.lease_is_current && !cfg.lease_is_current()) {
            return make_pipeline_error(req, 503, "This operation is temporarily unavailable.", "lease_unavailable");
        }

        const bool path_is_admin = is_admin_surface_path(req.path);
        if (!already_admitted) {
            // Canonical Admin Origin Gate (before routing & rate limiting so non-admin origins return 404 and never leak 429)
            if (path_is_admin) {
                if (!cfg.admin_enabled) {
                    return make_pipeline_error(req, 404, "This route is unavailable on the current origin.");
                }
                if (cfg.admin_origin_authority.has_value() && !ascii_iequals(req.host, *cfg.admin_origin_authority)) {
                    return make_pipeline_error(req, 404, "This route is unavailable on the current origin.");
                }
                if (cfg.admin_origin_scheme.has_value() && !ascii_iequals(req.scheme, *cfg.admin_origin_scheme)) {
                    return make_pipeline_error(req, 404, "This route is unavailable on the current origin.");
                }
            }

            // V1 WAF Shield & Read-Only Load Circuit-Breaker (64-slot lock-free IpCidrTable + zero-alloc rules)
            if (cfg.pre_route_shield) {
                if (auto blocked = cfg.pre_route_shield(req)) {
                    if (materialize_static_headers) apply_security_headers(req, *blocked);
                    else blocked->use_static_security_headers = true;
                    return *blocked;
                }
            }
        }

        Router::MatchResult local_match;
        const Router::MatchResult& matched = prematched ? *prematched : (local_match = router.match(req.method, req.path, req.route_params));
        if (!matched.handler) {
            if (matched.path_matched_other_method) {
                std::string allow_hdr;
                for (std::size_t i = 0; i < matched.allowed_methods.size(); ++i) {
                    if (i > 0) allow_hdr += ", ";
                    allow_hdr += method_name(matched.allowed_methods[i]);
                }
                auto r = make_pipeline_error(req, 405, "Method not allowed.");
                r.set_header("Allow", allow_hdr);
                return r;
            }
            return make_pipeline_error(req, 404, "Not found.");
        }

        const bool admin_only_route = path_is_admin || matched.meta.admin_only_origin;
        if (!already_admitted) {
            if (admin_only_route) {
                if (!cfg.admin_enabled) {
                    return make_pipeline_error(req, 404, "This route is unavailable on the current origin.");
                }
                if (cfg.admin_origin_authority.has_value() && !ascii_iequals(req.host, *cfg.admin_origin_authority)) {
                    return make_pipeline_error(req, 404, "This route is unavailable on the current origin.");
                }
            }

            const bool is_mutation = (req.method == Method::Post || req.method == Method::Put || req.method == Method::Delete);
            if (is_mutation && !verify_same_origin_mutation(req, admin_only_route)) {
                return make_pipeline_error(req, 403, "Cross-site mutation rejected.", "csrf_origin_rejected");
            }
        }

        // Sharded O(1) GCRA Rate (once per request) & Immediate Concurrency Limiters
        std::optional<ImmediateConcurrencyLimiter::Permit> permit;
        if (matched.meta.rate_policy == RatePolicy::Command) {
            if (!already_admitted && !check_ip_rate(req.remote_ip, 1, 60)) return make_pipeline_error(req, 429, "Too many requests.");
            permit.emplace(command_limiter.try_acquire());
            if (!*permit) return make_pipeline_error(req, 503, "Server command concurrency budget exhausted.");
        } else if (matched.meta.rate_policy == RatePolicy::PdfExport) {
            if (!already_admitted && !check_ip_rate(req.remote_ip, 2, 6)) return make_pipeline_error(req, 429, "Too many PDF export requests.");
            permit.emplace(pdf_limiter.try_acquire());
            if (!*permit) return make_pipeline_error(req, 503, "PDF export worker capacity busy.");
        } else if (matched.meta.rate_policy == RatePolicy::PublicMedia) {
            if (!already_admitted && !check_ip_rate(req.remote_ip, 3, cfg.query_rate_per_sec)) return make_pipeline_error(req, 429, "Too many requests.");
            const bool reactor_headroom_ok = req.on_reactor_thread && query_limiter.limit() >= 32 &&
                                             query_limiter.active_approx() < query_limiter.limit() - 16;
            if (!reactor_headroom_ok) {
                permit.emplace(query_limiter.try_acquire());
                if (!*permit) return make_pipeline_error(req, 503, "Server query concurrency budget exhausted.");
            }
        } else if (matched.meta.rate_policy == RatePolicy::Query) {
            if (!already_admitted && !check_ip_rate(req.remote_ip, 0, cfg.query_rate_per_sec)) return make_pipeline_error(req, 429, "Too many requests.");
            const bool reactor_headroom_ok = req.on_reactor_thread && query_limiter.limit() >= 32 &&
                                             query_limiter.active_approx() < query_limiter.limit() - 16;
            if (!reactor_headroom_ok) {
                permit.emplace(query_limiter.try_acquire());
                if (!*permit) return make_pipeline_error(req, 503, "Server query concurrency budget exhausted.");
            }
        }

        auto resp = invoke_and_finish(req, matched.meta, materialize_static_headers, [&] {
            return (*matched.handler)(req);
        });
        if (resp.is_deferred() && waiting_permit && permit) {
            waiting_permit->emplace(std::move(*permit));
        }
        return resp;
    }

    Response dispatch(Request& req) {
        return dispatch_internal(req, nullptr, true);
    }
};

namespace {

// Zero-copy shared pre-framed WebSocket connection with bounded backpressure & writev batching
// (fuses V1 SharedNotificationStreamFrame + NotificationStreamFramePump directly into the socket layer)
class SocketWsConn final : public WebSocketConnection {
public:
    static constexpr std::size_t kMaxPendingFrames = 64;
    static constexpr std::size_t kMaxPendingBytes = 512 * 1024;

    SocketWsConn(int fd, sys::EventPoller& poller) : fd_(fd), poller_(poller) {}

    bool send_binary(std::span<const std::uint8_t> payload) override {
        return send_preframed(WebSocketConnection::encode_binary_frame(payload));
    }

    bool send_text(std::string_view payload) override {
        auto frm = std::make_shared<std::vector<std::uint8_t>>();
        frm->reserve(10 + payload.size());
        frm->push_back(0x81u);
        if (payload.size() < 126) {
            frm->push_back(static_cast<std::uint8_t>(payload.size()));
        } else if (payload.size() <= 0xFFFFu) {
            frm->push_back(126);
            std::uint8_t len2[2];
            write_u16_be(len2, static_cast<std::uint16_t>(payload.size()));
            frm->insert(frm->end(), len2, len2 + 2);
        } else {
            frm->push_back(127);
            std::uint8_t len8[8];
            write_u64_be(len8, static_cast<std::uint64_t>(payload.size()));
            frm->insert(frm->end(), len8, len8 + 8);
        }
        const auto* p = reinterpret_cast<const std::uint8_t*>(payload.data());
        if (!payload.empty()) frm->insert(frm->end(), p, p + payload.size());
        return send_preframed(std::move(frm));
    }

    bool send_preframed(std::shared_ptr<const std::vector<std::uint8_t>> shared_frame) override {
        if (!is_open() || !shared_frame || shared_frame->empty()) return false;
        return enqueue_shared(std::move(shared_frame), false);
    }

    void close(std::uint16_t code, std::string_view reason) override {
        bool expected = true;
        if (!open_.compare_exchange_strong(expected, false, std::memory_order_acq_rel)) return;
        auto frm = std::make_shared<std::vector<std::uint8_t>>();
        std::size_t plen = 2 + std::min<std::size_t>(123, reason.size());
        frm->reserve(2 + plen);
        frm->push_back(0x88u);
        frm->push_back(static_cast<std::uint8_t>(plen));
        std::uint8_t c2[2];
        write_u16_be(c2, code);
        frm->insert(frm->end(), c2, c2 + 2);
        if (plen > 2) {
            const auto* p = reinterpret_cast<const std::uint8_t*>(reason.data());
            frm->insert(frm->end(), p, p + (plen - 2));
        }
        (void)enqueue_shared(std::move(frm), true);
    }

    bool is_open() const noexcept override { return open_.load(std::memory_order_acquire); }
    void mark_closed() noexcept { open_.store(false, std::memory_order_release); }

    bool flush_pending() {
        std::lock_guard lk(mu_);
        while (!queue_.empty()) {
            std::array<sys::IoSpan, 16> spans{};
            std::size_t cnt = 0;
            for (const auto& item : queue_) {
                if (cnt >= spans.size()) break;
                spans[cnt++] = sys::IoSpan{item.buf->data() + item.off, item.buf->size() - item.off};
            }
            bool wb = false;
            auto n = sys::writev_nonblocking(fd_, std::span<const sys::IoSpan>(spans.data(), cnt), wb);
            if (n > 0) {
                std::size_t rem = static_cast<std::size_t>(n);
                pending_bytes_ = (rem <= pending_bytes_) ? (pending_bytes_ - rem) : 0;
                while (rem > 0 && !queue_.empty()) {
                    auto& front = queue_.front();
                    std::size_t avail = front.buf->size() - front.off;
                    if (rem < avail) {
                        front.off += rem;
                        rem = 0;
                    } else {
                        rem -= avail;
                        queue_.pop_front();
                    }
                }
            } else if (wb) {
                return true;
            } else {
                open_.store(false, std::memory_order_release);
                queue_.clear();
                pending_bytes_ = 0;
                return false;
            }
        }
        return false;
    }

    bool enqueue_raw(std::span<const std::uint8_t> raw) {
        auto buf = std::make_shared<std::vector<std::uint8_t>>(raw.begin(), raw.end());
        return enqueue_shared(std::move(buf), true);
    }

private:
    struct PendingChunk {
        std::shared_ptr<const std::vector<std::uint8_t>> buf;
        std::size_t off = 0;
    };

    bool enqueue_shared(std::shared_ptr<const std::vector<std::uint8_t>> buf, bool allow_when_closing) {
        if (!allow_when_closing && !is_open()) return false;
        std::lock_guard lk(mu_);
        if (!allow_when_closing &&
            (queue_.size() >= kMaxPendingFrames || pending_bytes_ + buf->size() > kMaxPendingBytes)) {
            // Backpressure eviction of slow consumer
            open_.store(false, std::memory_order_release);
            poller_.wake();
            return false;
        }
        pending_bytes_ += buf->size();
        queue_.push_back(PendingChunk{std::move(buf), 0});
        poller_.add_or_modify(fd_, static_cast<std::uint64_t>(fd_), true, true);
        poller_.wake();
        return true;
    }

    int fd_;
    sys::EventPoller& poller_;
    std::atomic<bool> open_{true};
    std::mutex mu_;
    std::deque<PendingChunk> queue_;
    std::size_t pending_bytes_ = 0;
};

struct ConnState {
    int fd = -1;
    std::uint64_t conn_id = 0;
    std::size_t active_idx = std::numeric_limits<std::size_t>::max();
    std::string remote_ip;
    bool is_loopback = false;
    bool protocol_decided = true;
    bool keep_alive = true;
    bool is_websocket = false;
    bool in_flight_async = false;
    bool bulk_export_in_flight = false;
    bool bulk_export_read_eof = false;
    std::optional<std::stop_source> deferred_stop;
    bool want_read = false;
    bool want_write = false;

    std::int64_t last_activity_ns = 0;
    std::int64_t header_start_ns = 0;

    std::vector<std::uint8_t> in_buf;
    std::size_t in_consumed = 0;
    std::size_t header_scan_from = 0;
    std::size_t pending_header_end = 0;
    std::size_t pending_message_size = 0;

    // Scatter-gather zero-copy HTTP response state + progressive paced sendfile state
    std::string resp_header_bytes;
    Response active_resp;
    std::size_t hdr_sent = 0;
    std::size_t body_sent = 0;
    std::int64_t sendfile_next_ns = 0;
    bool has_active_resp = false;

    // WebSocket state
    std::shared_ptr<SocketWsConn> ws_conn;
    const WebSocketHandler* ws_handler = nullptr;
};

constexpr std::size_t kMaxHttpHeaderBytes = 32 * 1024;
constexpr std::size_t kMaxHttpBodyBytes = 24 * 1024 * 1024;

inline void assign_request_method(std::string_view m_str, Request& out_req) {
    out_req.raw_method.assign(m_str);
    switch (m_str.size()) {
        case 3:
            if (m_str == "GET") out_req.method = Method::Get;
            else if (m_str == "PUT") out_req.method = Method::Put;
            else out_req.method = Method::Other;
            break;
        case 4:
            if (m_str == "POST") out_req.method = Method::Post;
            else if (m_str == "HEAD") out_req.method = Method::Head;
            else out_req.method = Method::Other;
            break;
        case 6:
            out_req.method = (m_str == "DELETE") ? Method::Delete : Method::Other;
            break;
        case 7:
            out_req.method = (m_str == "OPTIONS") ? Method::Options : Method::Other;
            break;
        default:
            out_req.method = Method::Other;
            break;
    }
}

// Ordinary ASCII paths need neither URL decoding nor traversal checks.
[[nodiscard]] inline bool plain_request_path(std::string_view target) noexcept {
    const auto plain_word = [](const char* p) {
        constexpr auto ones = 0x0101010101010101ULL;
        constexpr auto high = ones * 128;
        const auto has_zero = [](std::uint64_t word) {
            return ((word - ones) & ~word & high) != 0;
        };
        std::uint64_t word;
        std::memcpy(&word, p, sizeof word);
        return !(word & high) && !has_zero(word ^ (ones * '?')) &&
               !has_zero(word ^ (ones * '%')) && !has_zero(word ^ (ones * '.'));
    };
    if (target.size() < 8) {
        for (char c : target) {
            if (static_cast<unsigned char>(c) >= 128 || c == '?' || c == '%' || c == '.') return false;
        }
        return true;
    }
    const auto* p = target.data();
    const auto* last = p + target.size() - 8;
    for (; p < last; p += 8) {
        if (!plain_word(p)) return false;
    }
    return plain_word(last);
}

[[nodiscard]] inline bool assign_request_target(std::string_view target, Request& out_req) {
    if (plain_request_path(target)) [[likely]] {
        out_req.path.assign(target);
        return true;
    }
    if (auto qpos = target.find('?'); qpos != std::string_view::npos) {
        std::string_view raw_p = target.substr(0, qpos);
        if (std::memchr(raw_p.data(), '%', raw_p.size()) == nullptr) [[likely]] {
            if (!is_valid_utf8(raw_p)) [[unlikely]] return false;
            out_req.path.assign(raw_p.data(), raw_p.size());
        } else {
            auto dec_path = url_decode(raw_p, false);
            if (!dec_path) return false;
            out_req.path = std::move(*dec_path);
        }
        out_req.raw_query.assign(target.substr(qpos + 1));
        parse_query_string(out_req.raw_query, out_req.query_params);
    } else {
        if (std::memchr(target.data(), '%', target.size()) == nullptr) [[likely]] {
            if (!is_valid_utf8(target)) [[unlikely]] return false;
            out_req.path.assign(target.data(), target.size());
        } else {
            auto dec_path = url_decode(target, false);
            if (!dec_path) return false;
            out_req.path = std::move(*dec_path);
        }
    }

    if (out_req.path.contains("/../") || out_req.path.ends_with("/..")) [[unlikely]] return false;
    return true;
}

enum class ParseStep { Incomplete, Ready, BadRequest, PayloadTooLarge };

ParseStep try_parse_http_request(ConnState& cs, Request& out_req) {
    const std::size_t avail = cs.in_buf.size() - cs.in_consumed;
    if (avail == 0 || avail < cs.pending_message_size) return ParseStep::Incomplete;

    const auto* base = cs.in_buf.data() + cs.in_consumed;
    const std::string_view sv(reinterpret_cast<const char*>(base), avail);
    const auto hdr_end = cs.pending_message_size != 0
        ? cs.pending_header_end : sv.find("\r\n\r\n", cs.header_scan_from);
    if (hdr_end == std::string_view::npos) {
        // Only the last three bytes can start a delimiter crossing recv calls.
        cs.header_scan_from = avail > 3 ? avail - 3 : 0;
        return (avail > kMaxHttpHeaderBytes) ? ParseStep::BadRequest : ParseStep::Incomplete;
    }
    if (hdr_end > kMaxHttpHeaderBytes) return ParseStep::BadRequest;

    std::string_view hdr_block = sv.substr(0, hdr_end);
    std::size_t line_end = hdr_block.find("\r\n");
    std::string_view req_line = (line_end == std::string_view::npos) ? hdr_block : hdr_block.substr(0, line_end);

    auto sp1 = req_line.find(' ');
    if (sp1 == std::string_view::npos) return ParseStep::BadRequest;
    auto sp2 = req_line.find(' ', sp1 + 1);
    if (sp2 == std::string_view::npos) return ParseStep::BadRequest;

    std::string_view m_str = req_line.substr(0, sp1);
    std::string_view target = req_line.substr(sp1 + 1, sp2 - sp1 - 1);
    std::string_view ver = req_line.substr(sp2 + 1);
    if (ver != "HTTP/1.1" && ver != "HTTP/1.0") return ParseStep::BadRequest;
    if (target.empty() || target[0] != '/') return ParseStep::BadRequest;

    out_req.reset_for_reuse();
    out_req.remote_ip.assign(cs.remote_ip);
    out_req.peer_is_loopback = cs.is_loopback;
    assign_request_method(m_str, out_req);
    if (!assign_request_target(target, out_req)) return ParseStep::BadRequest;

    bool has_content_len = false;
    std::size_t content_len = 0;
    cs.keep_alive = (ver == "HTTP/1.1");

    std::size_t pos = (line_end == std::string_view::npos) ? hdr_block.size() : line_end + 2;
    while (pos < hdr_block.size()) {
        std::size_t nl = hdr_block.find("\r\n", pos);
        std::string_view line = (nl == std::string_view::npos) ? hdr_block.substr(pos) : hdr_block.substr(pos, nl - pos);
        pos = (nl == std::string_view::npos) ? hdr_block.size() : nl + 2;
        if (line.empty()) continue;
        auto col = line.find(':');
        if (col == std::string_view::npos || col == 0) [[unlikely]] return ParseStep::BadRequest;
        std::string_view hname = line.substr(0, col);
        std::string_view hval = trim_ows(line.substr(col + 1));

        switch (hname.size()) {
            case 4:
                if (ascii_iequals(hname, "Host")) {
                    if (!out_req.host.empty()) [[unlikely]] return ParseStep::BadRequest;
                    out_req.host.assign(hval);
                }
                break;
            case 6:
                if (ascii_iequals(hname, "Cookie")) {
                    parse_cookies(hval, out_req.cookies);
                }
                break;
            case 10:
                if (ascii_iequals(hname, "Connection")) {
                    if (ascii_iequals(hval, "close")) cs.keep_alive = false;
                    else if (ascii_iequals(hval, "keep-alive")) cs.keep_alive = true;
                }
                break;
            case 14:
                if (ascii_iequals(hname, "Content-Length")) {
                    if (has_content_len) [[unlikely]] return ParseStep::BadRequest;
                    has_content_len = true;
                    auto [p, ec] = std::from_chars(hval.data(), hval.data() + hval.size(), content_len);
                    if (ec != std::errc{} || p != hval.data() + hval.size()) [[unlikely]] return ParseStep::BadRequest;
                    if (content_len > kMaxHttpBodyBytes) [[unlikely]] return ParseStep::PayloadTooLarge;
                }
                break;
            case 17:
                if (ascii_iequals(hname, "Transfer-Encoding")) [[unlikely]] {
                    return ParseStep::BadRequest;
                }
                break;
            default:
                break;
        }
        out_req.headers.emplace_back(std::string(hname), std::string(hval));
        if (out_req.headers.size() > 96) [[unlikely]] return ParseStep::BadRequest;
    }

    if (ver == "HTTP/1.1" && out_req.host.empty()) return ParseStep::BadRequest;

    const std::size_t total_needed = hdr_end + 4 + content_len;
    if (avail < total_needed) {
        // Request storage is shared between sockets on this reactor. Retain
        // offsets only, then decode once more into that storage when complete.
        cs.pending_header_end = hdr_end;
        cs.pending_message_size = total_needed;
        return ParseStep::Incomplete;
    }

    cs.pending_message_size = 0;
    cs.header_scan_from = 0;
    if (content_len > 0) {
        const std::uint8_t* bstart = base + hdr_end + 4;
        out_req.body.assign(bstart, bstart + content_len);
    }
    cs.in_consumed += total_needed;
    if (cs.in_consumed == cs.in_buf.size()) {
        cs.in_buf.clear();
        cs.in_consumed = 0;
    }
    return ParseStep::Ready;
}

void serialize_http_headers_into(const Request& req, const Response& resp, bool keep_alive, std::string& out) {
    static constexpr std::string_view kStaticSecBlock =
        "X-Content-Type-Options: nosniff\r\n"
        "X-Frame-Options: DENY\r\n"
        "Referrer-Policy: same-origin\r\n"
        "Permissions-Policy: camera=(), microphone=(), geolocation=()\r\n"
        "Content-Security-Policy: default-src 'self'; script-src 'self' 'wasm-unsafe-eval'; style-src 'self' 'unsafe-inline'; "
        "img-src 'self' data: blob: https:; worker-src 'self' blob:; connect-src 'self' ws: wss:; "
        "object-src 'none'; base-uri 'none'; frame-ancestors 'none'\r\n";

    std::size_t content_len = 0;
    if (resp.sendfile_fd >= 0) content_len = resp.sendfile_length;
    else if (!resp.shared_body.empty()) content_len = resp.shared_body.size();
    else content_len = resp.owned_body.size();

    out.clear();
    if (out.capacity() < 640) [[unlikely]] out.reserve(640);
    char num_buf[32];
    if (resp.status == 200) [[likely]] {
        out.append("HTTP/1.1 200 OK\r\n", 17);
    } else {
        out.append("HTTP/1.1 ", 9);
        auto [ep1, ec1] = std::to_chars(num_buf, num_buf + sizeof(num_buf), resp.status);
        out.append(num_buf, ep1);
        out.push_back(' ');
        out += status_reason(resp.status);
        out.append("\r\n", 2);
    }

    if (resp.status != 204 && resp.status != 304) [[likely]] {
        if (!resp.content_type.empty()) {
            out.append("Content-Type: ", 14);
            out.append(resp.content_type.data(), resp.content_type.size());
            out.append("\r\n", 2);
        }
        out.append("Content-Length: ", 16);
        auto [ep2, ec2] = std::to_chars(num_buf, num_buf + sizeof(num_buf), content_len);
        out.append(num_buf, ep2);
        out.append("\r\n", 2);
    } else {
        out.append("Content-Length: 0\r\n", 19);
    }
    if (keep_alive) [[likely]] {
        out.append("Connection: keep-alive\r\n", 24);
    } else {
        out.append("Connection: close\r\n", 19);
    }

    bool has_trace = false;
    bool ov_nosniff = false, ov_xfo = false, ov_ref = false, ov_perm = false, ov_csp = false, ov_hsts = false;
    for (const auto& h : resp.headers) {
        const std::size_t hlen = h.name.size();
        if (hlen == 10 && ascii_iequals(h.name, "Connection")) continue;
        if (hlen == 12 && ascii_iequals(h.name, "Content-Type")) continue;
        if (hlen == 14 && ascii_iequals(h.name, "Content-Length")) continue;
        if (resp.use_static_security_headers) {
            switch (hlen) {
                case 15:
                    if (ascii_iequals(h.name, "X-Frame-Options")) ov_xfo = true;
                    else if (ascii_iequals(h.name, "Referrer-Policy")) ov_ref = true;
                    else if (ascii_iequals(h.name, wire::headers::TraceId)) has_trace = true;
                    break;
                case 18:
                    if (ascii_iequals(h.name, "Permissions-Policy")) ov_perm = true;
                    break;
                case 22:
                    if (ascii_iequals(h.name, "X-Content-Type-Options")) ov_nosniff = true;
                    break;
                case 23:
                    if (ascii_iequals(h.name, "Content-Security-Policy")) ov_csp = true;
                    break;
                case 25:
                    if (ascii_iequals(h.name, "Strict-Transport-Security")) ov_hsts = true;
                    break;
                default:
                    if (hlen == wire::headers::TraceId.size() && ascii_iequals(h.name, wire::headers::TraceId)) has_trace = true;
                    break;
            }
        }
        out.append(h.name.data(), h.name.size());
        out.append(": ", 2);
        out.append(h.value.data(), h.value.size());
        out.append("\r\n", 2);
    }
    if (resp.use_static_security_headers) {
        if (!has_trace && !req.trace_id.empty()) {
            out += wire::headers::TraceId;
            out += ": ";
            out += req.trace_id;
            out += "\r\n";
        }
        if (!ov_nosniff && !ov_xfo && !ov_ref && !ov_perm && !ov_csp) {
            // Single memcpy for all invariant security headers (zero per-header heap allocs!)
            out.append(kStaticSecBlock.data(), kStaticSecBlock.size());
        } else {
            if (!ov_nosniff) out += "X-Content-Type-Options: nosniff\r\n";
            if (!ov_xfo) out += "X-Frame-Options: DENY\r\n";
            if (!ov_ref) out += "Referrer-Policy: same-origin\r\n";
            if (!ov_perm) out += "Permissions-Policy: camera=(), microphone=(), geolocation=()\r\n";
            if (!ov_csp) {
                out += "Content-Security-Policy: default-src 'self'; script-src 'self' 'wasm-unsafe-eval'; style-src 'self' 'unsafe-inline'; "
                       "img-src 'self' data: blob: https:; worker-src 'self' blob:; connect-src 'self' ws: wss:; "
                       "object-src 'none'; base-uri 'none'; frame-ancestors 'none'\r\n";
            }
        }
        if (req.is_https && !ov_hsts) {
            out += "Strict-Transport-Security: max-age=31536000; includeSubDomains\r\n";
        }
    }
    out += "\r\n";
}

std::string serialize_http_headers(const Request& req, const Response& resp, bool keep_alive) {
    std::string out;
    serialize_http_headers_into(req, resp, keep_alive, out);
    return out;
}

void strip_head_body(Response& resp) noexcept {
    if (resp.sendfile_fd >= 0) {
        sys::close_fd(resp.sendfile_fd);
        resp.sendfile_fd = -1;
    }
    resp.shared_body = {};
    resp.precompressed_gzip_body = {};
    resp.owned_body.clear();
}

} // namespace

H2RequestStatus prepare_h2c_request(
    std::span<http2::hpack::Header> fields, bool end_stream,
    Request& request, std::optional<std::size_t>& content_length) {
    request.reset_for_reuse();
    content_length.reset();

    std::optional<std::string_view> method, scheme, target, authority, host;
    std::optional<std::size_t> declared;
    std::size_t regular = 0;
    const auto token = [](std::string_view value, bool lowercase_only) noexcept {
        if (value.empty()) return false;
        for (unsigned char c : value) {
            if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                (!lowercase_only && c >= 'A' && c <= 'Z')) continue;
            if (std::string_view("!#$%&'*+-.^`_|~").find(static_cast<char>(c)) == std::string_view::npos) return false;
        }
        return true;
    };
    const auto valid_authority = [](std::string_view value) noexcept {
        if (value.empty()) return false;
        for (unsigned char c : value) {
            if (c <= 0x20u || c >= 0x7fu ||
                std::string_view("/?#@\\,").find(static_cast<char>(c)) != std::string_view::npos) return false;
        }
        return true;
    };
    for (const auto& f : fields) {
        const std::string_view name = f.name, value = f.value;
        if (name.empty() || trim_ows(value) != value) return H2RequestStatus::Malformed;
        for (unsigned char c : value) {
            if ((c < 0x20u && c != '\t') || c == 0x7fu) return H2RequestStatus::Malformed;
        }
        if (name.front() == ':') {
            if (regular != 0) return H2RequestStatus::Malformed;
            std::optional<std::string_view>* slot;
            if (name == ":method") slot = &method;
            else if (name == ":scheme") slot = &scheme;
            else if (name == ":path") slot = &target;
            else if (name == ":authority") slot = &authority;
            else return H2RequestStatus::Malformed;
            if (slot->has_value()) return H2RequestStatus::Malformed;
            *slot = value;
            continue;
        }
        ++regular;
        if (!token(name, true)) return H2RequestStatus::Malformed;
        if (name == "connection" || name == "proxy-connection" || name == "keep-alive" ||
            name == "transfer-encoding" || name == "upgrade" ||
            (name == "te" && !ascii_iequals(value, "trailers"))) return H2RequestStatus::Malformed;
        if (name == "host") {
            if (host) return H2RequestStatus::Malformed;
            host = value;
        } else if (name == "content-length") {
            if (declared || value.empty()) return H2RequestStatus::Malformed;
            std::size_t length = 0;
            const auto [end, ec] = std::from_chars(value.data(), value.data() + value.size(), length);
            if (ec != std::errc{} || end != value.data() + value.size()) return H2RequestStatus::Malformed;
            if (length > kMaxHttpBodyBytes) return H2RequestStatus::BodyTooLarge;
            declared = length;
        }
    }
    if (!method || !token(*method, false)) return H2RequestStatus::Malformed;
    if (*method == "CONNECT" || (target && *target == "*")) return H2RequestStatus::Unsupported;
    if (!scheme || !target || target->empty() || target->front() != '/' || (!authority && !host)) {
        return H2RequestStatus::Malformed;
    }
    // This adapter is for the cleartext origin. The trusted proxy pipeline,
    // not a request pseudo-field, is responsible for changing transport security.
    if (*scheme != "http") return H2RequestStatus::Unsupported;
    const auto canonical_host = authority ? *authority : *host;
    if (!valid_authority(canonical_host) ||
        (host && (!valid_authority(*host) || !ascii_iequals(canonical_host, *host)))) {
        return H2RequestStatus::Malformed;
    }
    for (unsigned char c : *target) {
        if (c <= 0x20u || c == 0x7fu || c == '#') return H2RequestStatus::Malformed;
    }
    if (end_stream && declared.value_or(0) != 0) return H2RequestStatus::Malformed;
    if (!assign_request_target(*target, request)) {
        request.reset_for_reuse();
        return H2RequestStatus::Malformed;
    }

    assign_request_method(*method, request);
    request.host.assign(canonical_host);
    request.headers.reserve(regular);
    std::size_t cookie_idx = std::numeric_limits<std::size_t>::max();
    for (auto& f : fields) {
        if (f.name.front() == ':') continue;
        if (f.name == "cookie") {
            if (cookie_idx != std::numeric_limits<std::size_t>::max()) {
                request.headers[cookie_idx].value += "; ";
                request.headers[cookie_idx].value += f.value;
                continue;
            }
            cookie_idx = request.headers.size();
        }
        request.headers.emplace_back(std::move(f.name), std::move(f.value));
    }
    if (cookie_idx != std::numeric_limits<std::size_t>::max()) {
        parse_cookies(request.headers[cookie_idx].value, request.cookies);
    }
    content_length = declared;
    return H2RequestStatus::Ok;
}

HttpServer::HttpServer(Router& router, RequestPipelineConfig pipeline_cfg)
    : impl_(std::make_shared<Impl>(router, std::move(pipeline_cfg))) {
    if (!impl_->cfg.web_dist_dir.empty()) {
        std::string dist_root = impl_->cfg.web_dist_dir;
        router.set_fallback([dist_root](const Request& req) -> Response {
            if (req.path == "/api" || req.path.starts_with("/api/")) {
                return Response::aeds_error(404, "Unknown API route.", {}, req.trace_id);
            }
            if (req.method != Method::Get && req.method != Method::Head) {
                return Response::text("Not found.", 404, "text/plain; charset=utf-8");
            }
            std::string rel = (req.path == "/" || req.path.empty()) ? "index.html" : std::string(req.path.substr(1));
            if (rel.contains("..") || rel.contains('\\')) return Response::text("Not found.", 404);
            try {
                auto dir = sys::DirFd::open_dir(dist_root, false, false);
                if (rel.find('/') == std::string::npos) {
                    auto f = dir.open_readonly_no_follow(rel);
                    auto st = f.fstat_info();
                    if (st.is_regular) {
                        Response r;
                        r.status = 200;
                        r.content_type = std::string(guess_static_mime(rel));
                        r.sendfile_fd = f.release();
                        r.sendfile_offset = 0;
                        r.sendfile_length = static_cast<std::size_t>(st.size);
                        return r;
                    }
                } else {
                    std::string full = dist_root + "/" + rel;
                    auto st = sys::stat_path(full, false);
                    if (st.exists && st.is_regular) {
                        std::size_t slash = rel.rfind('/');
                        auto sub = sys::DirFd::open_dir(dist_root + "/" + rel.substr(0, slash), false, false);
                        auto f = sub.open_readonly_no_follow(rel.substr(slash + 1));
                        Response r;
                        r.status = 200;
                        r.content_type = std::string(guess_static_mime(rel));
                        r.sendfile_fd = f.release();
                        r.sendfile_offset = 0;
                        r.sendfile_length = static_cast<std::size_t>(st.size);
                        if (rel.starts_with("assets/")) {
                            r.set_header("Cache-Control", "public, max-age=31536000, immutable");
                        }
                        return r;
                    }
                }
            } catch (...) {}
            return Response::text("Not found.", 404);
        });
    }
}

HttpServer::~HttpServer() { stop(); }

Response HttpServer::dispatch_through_pipeline(Request& req) {
    return impl_->dispatch(req);
}

std::optional<Response> HttpServer::try_inline_read(
    Request& req, std::optional<Router::MatchResult>& admitted_match, WorkerLane& lane) {
    lane = WorkerLane::None;
    admitted_match.reset();
    if ((req.method != Method::Get && req.method != Method::Head) || !req.body.empty()) {
        return std::nullopt;
    }
    auto match = impl_->router.match(req.method, req.path, req.route_params);
    if (!match.handler || !match.meta.nonblocking_fast_path) return std::nullopt;

    req.on_reactor_thread = true;
    struct ResetFlag {
        Request& request;
        ~ResetFlag() { request.on_reactor_thread = false; }
    } reset{req};
    auto response = impl_->dispatch_internal(req, &match, true, false);
    if (response.worker_lane != WorkerLane::None || response.is_deferred()) {
        impl_->stat_fast_deferred.add();
        lane = response.worker_lane;
        admitted_match.emplace(std::move(match));
        return std::nullopt;
    }
    impl_->stat_fast_inline.add();
    return response;
}

bool HttpServer::enqueue_admitted_bulk_export(
    Request req, Router::MatchResult match, std::stop_token stop,
    std::function<void(Response)> complete) {
    return impl_->bulk_export_work.enqueue(
        [impl = impl_.get(), req = std::move(req), match = std::move(match), stop,
         complete = std::move(complete)]() mutable {
            if (stop.stop_requested()) return;
            req.bulk_export_stop = stop;
            Response response;
            try {
                response = impl->dispatch_internal(req, &match, true, true);
            } catch (...) {
                response.status = 500;
            }
            if (!stop.stop_requested()) complete(std::move(response));
        }, stop);
}

Response HttpServer::resume_admitted_read(Request& req, const Router::MatchResult& match) {
    return impl_->dispatch_internal(req, &match, true, true);
}

HttpServerStats HttpServer::stats() const noexcept {
    if (!impl_) return {};
    return HttpServerStats{
        .requests_total = impl_->stat_requests.sum(),
        .fast_path_inline_total = impl_->stat_fast_inline.sum(),
        .fast_path_deferred_total = impl_->stat_fast_deferred.sum(),
        .worker_pool_total = impl_->stat_worker_pool.sum(),
        .gzip_responses_total = impl_->stat_gzip_served.sum(),
        .rate_limited_total = impl_->stat_rate_limited.sum(),
        .slow_clients_evicted_total = impl_->stat_slow_clients_evicted.sum(),
    };
}

void HttpServer::set_h2_prior_knowledge_handoff(H2Handoff handoff) {
    if (impl_->listener_fd >= 0) throw std::logic_error("Configure HTTP/2 handoff before binding.");
    impl_->h2_handoff = std::move(handoff);
}

void HttpServer::bind_and_start(std::string_view host, std::uint16_t port, std::size_t io_threads) {
    if (impl_->h2_handoff && host != "127.0.0.1") {
        throw std::invalid_argument("Shared HTTP/2 is restricted to 127.0.0.1.");
    }
    impl_->listener_fd = sys::create_nonblocking_listener(host, port, 1024);
    impl_->local_port = sys::socket_local_port(impl_->listener_fd);
    impl_->internal_stop.store(false, std::memory_order_release);
    impl_->start_work_pool();

    if (io_threads == 0) {
        unsigned hw = std::thread::hardware_concurrency();
        io_threads = std::clamp<std::size_t>(hw == 0 ? 4 : hw, 2, 8);
    }

    struct CompletedResp {
        int fd = -1;
        std::uint64_t conn_id = 0;
        bool keep_alive = true;
        std::string header_bytes;
        Response resp;
    };

    struct alignas(64) WorkerCtx {
        sys::EventPoller poller;
        alignas(64) std::atomic<bool> has_incoming{false};
        std::mutex incoming_mu;
        std::vector<sys::AcceptedClient> incoming_clients;
        alignas(64) std::atomic<bool> has_completed{false};
        std::mutex completed_mu;
        std::vector<CompletedResp> completed;
    };
    auto worker_ctxs = std::make_shared<std::vector<std::unique_ptr<WorkerCtx>>>();
    for (std::size_t i = 0; i < io_threads; ++i) {
        worker_ctxs->push_back(std::make_unique<WorkerCtx>());
    }
    auto next_conn_id = std::make_shared<std::atomic<std::uint64_t>>(1);

    for (std::size_t wi = 0; wi < io_threads; ++wi) {
        impl_->workers.emplace_back([this, worker_ctxs, wi, next_conn_id]() {
            sys::set_thread_io_priority();
            auto& wctx = *(*worker_ctxs)[wi];

            // O(1) flat direct-indexed FD table (zero hash lookup on kqueue/epoll hot path!) + dense active list
            constexpr int kFlatLimit = 65536;
            struct FlatConnTable {
                std::vector<std::unique_ptr<ConnState>> flat;
                std::unordered_map<int, std::unique_ptr<ConnState>> overflow;
                std::vector<int> active_fds;

                ConnState* find(int fd) noexcept {
                    if (fd >= 0 && static_cast<std::size_t>(fd) < flat.size()) return flat[static_cast<std::size_t>(fd)].get();
                    if (fd >= kFlatLimit) {
                        auto it = overflow.find(fd);
                        return (it != overflow.end()) ? it->second.get() : nullptr;
                    }
                    return nullptr;
                }

                ConnState& insert(std::unique_ptr<ConnState> ptr) {
                    int fd = ptr->fd;
                    ptr->active_idx = active_fds.size();
                    active_fds.push_back(fd);
                    if (fd >= 0 && fd < kFlatLimit) {
                        if (static_cast<std::size_t>(fd) >= flat.size()) {
                            flat.resize(static_cast<std::size_t>(fd) + 256);
                        }
                        flat[static_cast<std::size_t>(fd)] = std::move(ptr);
                        return *flat[static_cast<std::size_t>(fd)];
                    }
                    auto [it, _] = overflow.emplace(fd, std::move(ptr));
                    return *it->second;
                }

                void erase(int fd) noexcept {
                    ConnState* cs = find(fd);
                    if (!cs) return;
                    const std::size_t idx = cs->active_idx;
                    if (idx < active_fds.size()) {
                        int last_fd = active_fds.back();
                        active_fds[idx] = last_fd;
                        active_fds.pop_back();
                        if (last_fd != fd) {
                            if (ConnState* moved = find(last_fd)) moved->active_idx = idx;
                        }
                    }
                    if (fd >= 0 && static_cast<std::size_t>(fd) < flat.size()) {
                        flat[static_cast<std::size_t>(fd)].reset();
                    } else {
                        overflow.erase(fd);
                    }
                }
            } conns;

            // Min-heap of ONLY active paced-sendfile timers (O(1) when empty, zero full-connection scans!)
            struct PacedEntry {
                std::int64_t due_ns = 0;
                int fd = -1;
                std::uint64_t conn_id = 0;
                bool operator>(const PacedEntry& o) const noexcept { return due_ns > o.due_ns; }
            };
            std::priority_queue<PacedEntry, std::vector<PacedEntry>, std::greater<PacedEntry>> paced_heap;

            const std::int64_t hdr_timeout_ns = static_cast<std::int64_t>(std::max(50, impl_->cfg.header_read_timeout_ms)) * 1'000'000LL;
            const std::int64_t idle_ka_ns = static_cast<std::int64_t>(std::max(100, impl_->cfg.idle_keepalive_timeout_ms)) * 1'000'000LL;
            const std::int64_t write_stall_ns = static_cast<std::int64_t>(std::max(100, impl_->cfg.write_stall_timeout_ms)) * 1'000'000LL;
            const std::int64_t min_to_ns = std::min({hdr_timeout_ns, idle_ka_ns, write_stall_ns});
            const std::int64_t sweep_interval_ns = std::clamp<std::int64_t>(min_to_ns / 4, 20'000'000LL, 1'000'000'000LL);
            std::int64_t last_sweep_ns = monotonic_ns();

            std::array<sys::EventPoller::Event, 128> evs{};
            std::array<std::uint8_t, 16384> rbuf{};

            auto set_interest = [&](ConnState& cs, bool want_r, bool want_w) {
                if (cs.want_read == want_r && cs.want_write == want_w) return;
                cs.want_read = want_r;
                cs.want_write = want_w;
                wctx.poller.queue_modify(cs.fd, static_cast<std::uint64_t>(cs.fd), want_r, want_w);
            };

            auto close_conn = [&](int cfd) {
                if (ConnState* cs = conns.find(cfd)) {
                    if (cs->deferred_stop) cs->deferred_stop->request_stop();
                    if (cs->active_resp.sendfile_fd >= 0) {
                        sys::close_fd(cs->active_resp.sendfile_fd);
                        cs->active_resp.sendfile_fd = -1;
                    }
                    if (cs->is_websocket && cs->ws_conn) {
                        cs->ws_conn->mark_closed();
                        if (cs->ws_handler && cs->ws_handler->on_close) {
                            try { cs->ws_handler->on_close(cs->ws_conn); } catch (...) {}
                        }
                    }
                    conns.erase(cfd);
                }
                wctx.poller.queue_remove(cfd);
                sys::close_fd(cfd);
            };

            auto try_flush_http = [&](ConnState& cs, std::int64_t now_ns) -> bool {
                if (!cs.has_active_resp) return true;
                const auto& r = cs.active_resp;
                std::span<const std::uint8_t> body_span =
                    !r.shared_body.empty() ? r.shared_body : std::span<const std::uint8_t>(r.owned_body);

                // Step 1: Scatter-gather writev(header + memory body) in a single syscall
                while (cs.hdr_sent < cs.resp_header_bytes.size() ||
                       (r.sendfile_fd < 0 && cs.body_sent < body_span.size())) {
                    std::array<sys::IoSpan, 2> iov{};
                    std::size_t iov_cnt = 0;
                    if (cs.hdr_sent < cs.resp_header_bytes.size()) {
                        iov[iov_cnt++] = sys::IoSpan{
                            reinterpret_cast<const std::uint8_t*>(cs.resp_header_bytes.data()) + cs.hdr_sent,
                            cs.resp_header_bytes.size() - cs.hdr_sent
                        };
                    }
                    if (r.sendfile_fd < 0 && cs.body_sent < body_span.size()) {
                        iov[iov_cnt++] = sys::IoSpan{
                            body_span.data() + cs.body_sent,
                            body_span.size() - cs.body_sent
                        };
                    }
                    bool wb = false;
                    auto written = sys::writev_nonblocking(cs.fd, std::span<const sys::IoSpan>(iov.data(), iov_cnt), wb);
                    if (written > 0) {
                        cs.last_activity_ns = now_ns;
                        auto rem = static_cast<std::size_t>(written);
                        std::size_t hdr_rem = cs.resp_header_bytes.size() - cs.hdr_sent;
                        if (rem <= hdr_rem) {
                            cs.hdr_sent += rem;
                        } else {
                            cs.hdr_sent = cs.resp_header_bytes.size();
                            cs.body_sent += (rem - hdr_rem);
                        }
                    } else if (wb) {
                        set_interest(cs, false, true);
                        return true;
                    } else {
                        return false;
                    }
                }

                // Step 2: Zero-copy sendfile (with optional progressive burst+paced streaming & revocation checks)
                while (r.sendfile_fd >= 0 && cs.body_sent < r.sendfile_length) {
                    const bool paced = (r.sendfile_burst_bytes > 0 && r.sendfile_pace_bytes_per_sec > 0 &&
                                        cs.body_sent >= r.sendfile_burst_bytes);
                    if (paced) {
                        if (cs.sendfile_next_ns > now_ns) {
                            set_interest(cs, false, false);
                            return true;
                        }
                        if (r.sendfile_still_valid && !r.sendfile_still_valid()) {
                            return false; // Media publication revoked mid-stream -> abort cleanly
                        }
                    }
                    std::size_t to_send = r.sendfile_length - cs.body_sent;
                    if (paced) {
                        to_send = std::min<std::size_t>(to_send, 65536);
                    } else if (r.sendfile_burst_bytes > 0 && cs.body_sent < r.sendfile_burst_bytes) {
                        to_send = std::min<std::size_t>(to_send, r.sendfile_burst_bytes - cs.body_sent);
                    }
                    bool wb = false;
                    auto sent = sys::sendfile_nonblocking(
                        cs.fd, r.sendfile_fd, r.sendfile_offset + cs.body_sent, to_send, wb);
                    if (sent > 0) {
                        cs.last_activity_ns = now_ns;
                        cs.body_sent += static_cast<std::size_t>(sent);
                        if (paced && cs.body_sent < r.sendfile_length) {
                            std::int64_t delay_ns =
                                (static_cast<std::int64_t>(sent) * 1'000'000'000LL) /
                                static_cast<std::int64_t>(r.sendfile_pace_bytes_per_sec);
                            cs.sendfile_next_ns = now_ns + std::max<std::int64_t>(delay_ns, 1'000'000LL);
                            paced_heap.push(PacedEntry{cs.sendfile_next_ns, cs.fd, cs.conn_id});
                            set_interest(cs, false, false);
                            return true;
                        }
                        if (wb && cs.body_sent < r.sendfile_length) {
                            set_interest(cs, false, true);
                            return true;
                        }
                    } else if (wb) {
                        set_interest(cs, false, true);
                        return true;
                    } else {
                        return false;
                    }
                }

                if (cs.active_resp.sendfile_fd >= 0) {
                    sys::close_fd(cs.active_resp.sendfile_fd);
                    cs.active_resp.sendfile_fd = -1;
                }
                cs.has_active_resp = false;
                cs.active_resp = Response{};
                cs.resp_header_bytes.clear();
                cs.hdr_sent = 0;
                cs.body_sent = 0;
                cs.sendfile_next_ns = 0;
                cs.last_activity_ns = now_ns;
                if (!cs.keep_alive) return false;
                set_interest(cs, true, false);
                return true;
            };

            auto offload_to_work_pool = [&](ConnState& cs, Request req, Router::MatchResult matched, std::int64_t now_ns, bool already_admitted, WorkerLane lane) -> bool {
                impl_->stat_worker_pool.add();
                cs.in_flight_async = true;
                cs.last_activity_ns = now_ns;
                std::stop_token cancel;
                cs.bulk_export_in_flight = lane == WorkerLane::BulkExport;
                cs.bulk_export_read_eof = false;
                if (matched.meta.cancellable_deferred || cs.bulk_export_in_flight) {
                    cancel = cs.deferred_stop.emplace().get_token();
                }
                set_interest(cs, cancel.stop_possible(), false);
                int cfd = cs.fd;
                std::uint64_t cid = cs.conn_id;
                bool ka = cs.keep_alive;
                req.on_reactor_thread = false;
                if (cs.bulk_export_in_flight) {
                    req.bulk_export_stop = cancel;
                    if (req.method != Method::Head) req.bulk_export_send_used = &impl_->bulk_send_budget->outstanding;
                }
                auto req_ptr = std::make_shared<Request>(std::move(req));
                auto matched_ptr = std::make_shared<Router::MatchResult>(std::move(matched));
                auto& pool = lane == WorkerLane::ColdArticle ? impl_->cold_work
                    : lane == WorkerLane::BulkExport ? impl_->bulk_export_work : impl_->general_work;
                bool queued = pool.enqueue([this, worker_ctxs, wi, cfd, cid, ka, already_admitted, req_ptr, matched_ptr, cancel, lane]() {
                    if (cancel.stop_requested()) return;
                    auto send = [worker_ctxs, wi, cfd, cid, ka, req_ptr](Response resp) {
                        std::string hdrs = serialize_http_headers(*req_ptr, resp, ka);
                        if (req_ptr->method == Method::Head) strip_head_body(resp);
                        auto& dst_ctx = *(*worker_ctxs)[wi];
                        {
                            std::lock_guard lk(dst_ctx.completed_mu);
                            dst_ctx.completed.push_back(CompletedResp{cfd, cid, ka, std::move(hdrs), std::move(resp)});
                            dst_ctx.has_completed.store(true, std::memory_order_release);
                        }
                        dst_ctx.poller.wake();
                    };
                    std::optional<ImmediateConcurrencyLimiter::Permit> permit;
                    req_ptr->allow_deferred_response = true;
                    Response resp = impl_->dispatch_internal(*req_ptr, matched_ptr.get(), false, already_admitted, &permit);
                    if (!resp.is_deferred()) {
                        if (cancel.stop_requested()) {
                            if (resp.sendfile_fd >= 0) sys::close_fd(resp.sendfile_fd);
                            return;
                        }
                        if (lane == WorkerLane::BulkExport && req_ptr->method != Method::Head &&
                            !impl_->hold_bulk_send_budget(resp)) {
                            resp = impl_->make_pipeline_error(*req_ptr, 503, "Bulk export sending capacity busy.");
                        }
                        send(std::move(resp));
                        return;
                    }

                    if (resp.deferred_work) {
                        try {
                            struct HeldAdmission {
                                std::shared_ptr<Impl> impl;
                                std::optional<ImmediateConcurrencyLimiter::Permit> permit;
                            };
                            auto held = std::make_shared<HeldAdmission>(impl_, std::move(permit));
                            auto* impl = held->impl.get();
                            const auto meta = matched_ptr->meta;
                            auto post = [impl, held, cancel](std::function<void()> work) -> bool {
                                std::lock_guard lock(impl->resume_gate.mu);
                                if (impl->resume_gate.closed || cancel.stop_requested()) return false;
                                try {
                                    return impl->general_work.enqueue([impl, held, cancel, work = std::move(work)] {
                                        if (!cancel.stop_requested() &&
                                            !impl->internal_stop.load(std::memory_order_acquire)) work();
                                    });
                                } catch (...) { return false; }
                            };
                            (*resp.deferred_work)(*req_ptr, cancel,
                                [impl, req_ptr, meta, send, held, cancel](Response::DeferredWork work) {
                                    std::lock_guard lock(impl->resume_gate.mu);
                                    if (impl->resume_gate.closed || cancel.stop_requested()) return;
                                    try {
                                        if (impl->general_work.enqueue([impl, req_ptr, meta, send, held, cancel,
                                                                        work = std::move(work)] {
                                            if (cancel.stop_requested() ||
                                                impl->internal_stop.load(std::memory_order_acquire)) return;
                                            auto out = impl->invoke_and_finish(*req_ptr, meta, false, [&] {
                                                if (impl->cfg.lease_is_current && !impl->cfg.lease_is_current())
                                                    throw PublicUnavailableError();
                                                return work();
                                            });
                                            if (!cancel.stop_requested()) send(std::move(out));
                                            else if (out.sendfile_fd >= 0) sys::close_fd(out.sendfile_fd);
                                        })) return;
                                    } catch (...) {}
                                    send(impl->make_pipeline_error(*req_ptr, 503, "Server execution queue saturated."));
                                }, std::move(post));
                        } catch (...) {
                            if (!cancel.stop_requested()) {
                                send(impl_->make_pipeline_error(*req_ptr, 500, "Internal server error."));
                            }
                        }
                        return;
                    }

                    // Registration may complete immediately if the render finished between dispatch and subscription.
                    // Keep the admitted request's permit until the result is finalized, not merely until this task returns.
                    try {
                        auto held = std::make_shared<decltype(permit)>(std::move(permit));
                        const auto meta = matched_ptr->meta;
                        (*resp.deferred_registration)([this, req_ptr, meta, send, held](Response out, std::exception_ptr error) {
                            send(impl_->invoke_and_finish(*req_ptr, meta, false, [&] {
                                if (error) std::rethrow_exception(error);
                                return std::move(out);
                            }));
                        });
                    } catch (...) {
                        send(impl_->make_pipeline_error(*req_ptr, 500, "Internal server error."));
                    }
                }, cs.bulk_export_in_flight ? cancel : std::stop_token{});
                if (!queued) {
                    cs.deferred_stop.reset();
                    cs.in_flight_async = false;
                    cs.bulk_export_in_flight = false;
                    cs.keep_alive = false;
                    fill_trace_id_in_place(req_ptr->trace_id);
                    cs.active_resp = impl_->make_pipeline_error(*req_ptr, 503,
                        lane == WorkerLane::BulkExport ? "Bulk export capacity busy." : "Server execution queue saturated.");
                    if (lane == WorkerLane::BulkExport) cs.active_resp.set_header("Retry-After", "1");
                    serialize_http_headers_into(*req_ptr, cs.active_resp, false, cs.resp_header_bytes);
                    cs.has_active_resp = true;
                    return try_flush_http(cs, now_ns);
                }
                return true;
            };

            Request reusable_req;
            reusable_req.headers.reserve(16);
            reusable_req.route_params.reserve(4);
            reusable_req.trace_id.reserve(32);

            auto process_http_requests = [&](ConnState& cs, std::int64_t now_ns) -> bool {
                while (!cs.has_active_resp && !cs.in_flight_async && !cs.is_websocket &&
                       (cs.in_buf.size() > cs.in_consumed)) {
                    Request& req = reusable_req;
                    auto step = try_parse_http_request(cs, req);
                    if (step == ParseStep::Incomplete) {
                        if (cs.header_start_ns == 0) cs.header_start_ns = now_ns;
                        break;
                    }
                    cs.header_start_ns = 0;
                    if (step == ParseStep::BadRequest || step == ParseStep::PayloadTooLarge) {
                        cs.keep_alive = false;
                        fill_trace_id_in_place(req.trace_id);
                        int st = (step == ParseStep::PayloadTooLarge) ? 413 : 400;
                        cs.active_resp = Response::text(st == 413 ? "Payload too large." : "Bad HTTP request.", st);
                        serialize_http_headers_into(req, cs.active_resp, false, cs.resp_header_bytes);
                        cs.has_active_resp = true;
                        if (!try_flush_http(cs, now_ns)) return false;
                        break;
                    }

                    // WebSocket Upgrade
                    auto upg = req.header("Upgrade");
                    if (req.method == Method::Get && upg && ascii_iequals(*upg, "websocket")) {
                        fill_trace_id_in_place(req.trace_id);
                        bool admin_only = false;
                        const auto* wsh = impl_->router.match_websocket(req.path, admin_only);
                        auto ws_key = req.header("Sec-WebSocket-Key");
                        auto ws_ver = req.header("Sec-WebSocket-Version");
                        if (!wsh || !ws_key || !ws_ver || *ws_ver != "13" ||
                            !impl_->verify_same_origin_mutation(req, admin_only)) {
                            cs.keep_alive = false;
                            cs.active_resp = impl_->make_pipeline_error(req, wsh ? 403 : 404, "WebSocket upgrade rejected.");
                            serialize_http_headers_into(req, cs.active_resp, false, cs.resp_header_bytes);
                            cs.has_active_resp = true;
                            if (!try_flush_http(cs, now_ns)) return false;
                            break;
                        }
                        Response reject_resp;
                        if (wsh->authorize && !wsh->authorize(req, reject_resp)) {
                            cs.keep_alive = false;
                            impl_->apply_security_headers(req, reject_resp);
                            cs.active_resp = std::move(reject_resp);
                            serialize_http_headers_into(req, cs.active_resp, false, cs.resp_header_bytes);
                            cs.has_active_resp = true;
                            if (!try_flush_http(cs, now_ns)) return false;
                            break;
                        }

                        std::string accept_in = std::string(*ws_key) + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
                        auto sha1_dig = crypto::sha1(std::span<const std::uint8_t>(
                            reinterpret_cast<const std::uint8_t*>(accept_in.data()), accept_in.size()));
                        std::string accept_b64 = base64_encode(sha1_dig);
                        std::string selected_proto;
                        if (auto proto_hdr = req.header("Sec-WebSocket-Protocol"); proto_hdr && !proto_hdr->empty()) {
                            std::string_view rem = *proto_hdr;
                            while (!rem.empty()) {
                                auto comma = rem.find(',');
                                std::string_view tok = trim_ows(comma == std::string_view::npos ? rem : rem.substr(0, comma));
                                if (tok == "fsus-inbox-wake.v2") {
                                    selected_proto = "fsus-inbox-wake.v2";
                                    break;
                                }
                                if (comma == std::string_view::npos) break;
                                rem.remove_prefix(comma + 1);
                            }
                        }
                        std::string hs = std::format(
                            "HTTP/1.1 101 Switching Protocols\r\n"
                            "Upgrade: websocket\r\n"
                            "Connection: Upgrade\r\n"
                            "Sec-WebSocket-Accept: {}\r\n"
                            "{}"
                            "X-Fsus-Trace-Id: {}\r\n\r\n",
                            accept_b64,
                            selected_proto.empty() ? std::string{} : std::format("Sec-WebSocket-Protocol: {}\r\n", selected_proto),
                            req.trace_id);

                        cs.is_websocket = true;
                        cs.ws_handler = wsh;
                        cs.ws_conn = std::make_shared<SocketWsConn>(cs.fd, wctx.poller);
                        cs.ws_conn->enqueue_raw(std::span<const std::uint8_t>(
                            reinterpret_cast<const std::uint8_t*>(hs.data()), hs.size()));
                        cs.ws_conn->flush_pending();
                        if (wsh->on_open) {
                            try { wsh->on_open(cs.ws_conn, req); } catch (...) {}
                        }
                        break;
                    }

                    // Single-pass Radix Route Match + Cooperative Non-Blocking Fast-Path / WorkPool Handoff
                    auto matched = impl_->router.match(req.method, req.path, req.route_params);
                    const bool can_try_inline =
                        (req.method == Method::Get || req.method == Method::Head) &&
                        matched.handler != nullptr &&
                        matched.meta.nonblocking_fast_path;

                    if (can_try_inline) {
                        req.on_reactor_thread = true;
                        Response resp = impl_->dispatch_internal(req, &matched, false, false);
                        if (resp.worker_lane != WorkerLane::None) {
                            // Cold-cache miss, disk media open, dynamic scan, or large dynamic gzip -> seamless WorkPool handoff!
                            impl_->stat_fast_deferred.add();
                            Request moved_req = std::move(req);
                            reusable_req = Request{};
                            reusable_req.headers.reserve(16);
                            reusable_req.route_params.reserve(4);
                            reusable_req.trace_id.reserve(32);
                            if (!offload_to_work_pool(cs, std::move(moved_req), std::move(matched), now_ns, true, resp.worker_lane)) return false;
                            break;
                        }
                        impl_->stat_fast_inline.add();
                        serialize_http_headers_into(req, resp, cs.keep_alive, cs.resp_header_bytes);
                        if (req.method == Method::Head) strip_head_body(resp);
                        cs.active_resp = std::move(resp);
                        cs.has_active_resp = true;
                        if (!try_flush_http(cs, now_ns)) return false;
                    } else {
                        Request moved_req = std::move(req);
                        reusable_req = Request{};
                        reusable_req.headers.reserve(16);
                        reusable_req.route_params.reserve(4);
                        reusable_req.trace_id.reserve(32);
                        if (!offload_to_work_pool(cs, std::move(moved_req), std::move(matched), now_ns, false, WorkerLane::General)) return false;
                        break;
                    }
                }
                return true;
            };

            while (!impl_->internal_stop.load(std::memory_order_acquire)) {
                std::int64_t now_ns = monotonic_ns();

                // 1. Accept handoffs from acceptor (zero-mutex fast check when idle!)
                if (wctx.has_incoming.load(std::memory_order_acquire)) {
                    std::vector<sys::AcceptedClient> batch;
                    {
                        std::lock_guard lk(wctx.incoming_mu);
                        batch.swap(wctx.incoming_clients);
                        wctx.has_incoming.store(false, std::memory_order_release);
                    }
                    for (auto& ac : batch) {
                        auto cs_ptr = std::make_unique<ConnState>();
                        cs_ptr->fd = ac.fd;
                        cs_ptr->conn_id = next_conn_id->fetch_add(1, std::memory_order_relaxed);
                        cs_ptr->remote_ip = std::move(ac.remote_ip);
                        cs_ptr->is_loopback = ac.is_loopback;
                        cs_ptr->protocol_decided = !impl_->h2_handoff || !ac.is_loopback;
                        cs_ptr->last_activity_ns = now_ns;
                        ConnState& cs = conns.insert(std::move(cs_ptr));
                        set_interest(cs, true, false);
                    }
                }

                // 2. Drain completed responses from Work Thread Pool (zero-mutex fast check when idle!)
                if (wctx.has_completed.load(std::memory_order_acquire)) {
                    std::vector<CompletedResp> done;
                    {
                        std::lock_guard lk(wctx.completed_mu);
                        done.swap(wctx.completed);
                        wctx.has_completed.store(false, std::memory_order_release);
                    }
                    for (auto& item : done) {
                        ConnState* cs = conns.find(item.fd);
                        if (!cs || cs->conn_id != item.conn_id) {
                            if (item.resp.sendfile_fd >= 0) sys::close_fd(item.resp.sendfile_fd);
                            continue;
                        }
                        cs->in_flight_async = false;
                        cs->deferred_stop.reset();
                        cs->keep_alive = item.keep_alive && !cs->bulk_export_read_eof;
                        if (item.keep_alive && cs->bulk_export_read_eof) {
                            constexpr std::string_view keep = "\r\nConnection: keep-alive\r\n";
                            if (const auto at = item.header_bytes.find(keep); at != std::string::npos) {
                                item.header_bytes.replace(at, keep.size(), "\r\nConnection: close\r\n");
                            }
                        }
                        cs->bulk_export_in_flight = false;
                        cs->bulk_export_read_eof = false;
                        cs->last_activity_ns = now_ns;
                        cs->resp_header_bytes = std::move(item.header_bytes);
                        cs->active_resp = std::move(item.resp);
                        cs->has_active_resp = true;
                        if (!try_flush_http(*cs, now_ns)) {
                            close_conn(cs->fd);
                            continue;
                        }
                        if (!cs->has_active_resp && !cs->in_flight_async && cs->in_buf.size() > cs->in_consumed) {
                            if (!process_http_requests(*cs, now_ns)) {
                                close_conn(cs->fd);
                            }
                        }
                    }
                }

                // 3. O(log P) Min-Heap Flush for active paced-sendfile timers (O(1) zero scan when none active!)
                while (!paced_heap.empty() && paced_heap.top().due_ns <= now_ns) {
                    PacedEntry pe = paced_heap.top();
                    paced_heap.pop();
                    ConnState* cs = conns.find(pe.fd);
                    if (!cs || cs->conn_id != pe.conn_id || !cs->has_active_resp || cs->sendfile_next_ns != pe.due_ns) {
                        continue;
                    }
                    cs->sendfile_next_ns = 0;
                    if (!try_flush_http(*cs, now_ns)) {
                        close_conn(pe.fd);
                    }
                }

                // 4. Periodic Slow-Client / Slowloris / Write-Stall / Idle-KeepAlive Eviction Sweep
                if (now_ns - last_sweep_ns >= sweep_interval_ns) {
                    last_sweep_ns = now_ns;
                    std::vector<int> evict_fds;
                    for (int cfd : conns.active_fds) {
                        ConnState* cs = conns.find(cfd);
                        if (!cs || cs->is_websocket) continue;
                        if (cs->header_start_ns > 0 && (now_ns - cs->header_start_ns) >= hdr_timeout_ns) {
                            evict_fds.push_back(cfd);
                        } else if (cs->has_active_resp && cs->sendfile_next_ns == 0 && (now_ns - cs->last_activity_ns) >= write_stall_ns) {
                            evict_fds.push_back(cfd);
                        } else if (!cs->has_active_resp && !cs->in_flight_async && cs->header_start_ns == 0 &&
                                   (now_ns - cs->last_activity_ns) >= idle_ka_ns) {
                            evict_fds.push_back(cfd);
                        }
                    }
                    for (int dfd : evict_fds) {
                        impl_->stat_slow_clients_evicted.add();
                        close_conn(dfd);
                    }
                }

                int poll_ms = static_cast<int>(std::clamp<std::int64_t>(sweep_interval_ns / 1'000'000LL, 10, 200));
                if (!paced_heap.empty()) {
                    std::int64_t rem_ms = (paced_heap.top().due_ns - now_ns + 999'999LL) / 1'000'000LL;
                    poll_ms = static_cast<int>(std::clamp<std::int64_t>(rem_ms, 1, poll_ms));
                }

                std::size_t nev = wctx.poller.wait(evs, poll_ms);
                if (nev == 0) continue;
                now_ns = monotonic_ns();

                for (std::size_t ei = 0; ei < nev; ++ei) {
                    int cfd = evs[ei].fd;
                    ConnState* cs_ptr = conns.find(cfd);
                    if (!cs_ptr) continue;
                    ConnState& cs = *cs_ptr;

                    if (evs[ei].hangup_or_error && !evs[ei].readable) {
                        close_conn(cfd);
                        continue;
                    }

                    if (cs.deferred_stop && evs[ei].readable) {
                        // Observe disconnects while a cancellable read is parked.
                        // Preserve pipelined bytes, but do not grow this buffer
                        // without bound or re-enter the parser before completion.
                        const auto pending = cs.in_buf.size() - cs.in_consumed;
                        if (pending >= rbuf.size()) {
                            set_interest(cs, false, false);
                            continue;
                        }
                        bool blocked = false;
                        const auto n = sys::recv_nonblocking(cfd, std::span(rbuf).first(rbuf.size() - pending), blocked);
                        if (n <= 0 && !blocked) {
                            if (n == 0 && cs.bulk_export_in_flight) {
                                // FIN only closes the client's write side. Keep the
                                // export alive and finish its response before closing.
                                cs.bulk_export_read_eof = true;
                                set_interest(cs, false, false);
                            } else {
                                close_conn(cfd);
                            }
                            continue;
                        }
                        if (n > 0) cs.in_buf.insert(cs.in_buf.end(), rbuf.data(), rbuf.data() + n);
                        if (cs.in_buf.size() - cs.in_consumed >= rbuf.size()) set_interest(cs, false, false);
                        continue;
                    }

                    if (cs.is_websocket) {
                        if (evs[ei].writable && cs.ws_conn) {
                            bool still_pending = cs.ws_conn->flush_pending();
                            if (!cs.ws_conn->is_open() && !still_pending) {
                                close_conn(cfd);
                                continue;
                            }
                            set_interest(cs, true, still_pending);
                        }
                        if (evs[ei].readable) {
                            bool wb = false;
                            auto nr = sys::recv_nonblocking(cfd, rbuf, wb);
                            if (nr <= 0 && !wb) {
                                close_conn(cfd);
                                continue;
                            }
                            if (nr > 0) {
                                cs.last_activity_ns = now_ns;
                                cs.in_buf.insert(cs.in_buf.end(), rbuf.data(), rbuf.data() + nr);
                                bool fatal_ws = false;
                                while (cs.in_buf.size() - cs.in_consumed >= 2) {
                                    const std::uint8_t* p = cs.in_buf.data() + cs.in_consumed;
                                    const std::size_t rem = cs.in_buf.size() - cs.in_consumed;
                                    std::uint8_t op = p[0] & 0x0Fu;
                                    bool masked = (p[1] & 0x80u) != 0;
                                    if (!masked) { fatal_ws = true; break; }
                                    std::uint64_t plen = p[1] & 0x7Fu;
                                    std::size_t hdr_sz = 2;
                                    if (plen == 126) {
                                        if (rem < 4) break;
                                        plen = read_u16_be(p + 2);
                                        hdr_sz = 4;
                                    } else if (plen == 127) {
                                        if (rem < 10) break;
                                        plen = read_u64_be(p + 2);
                                        hdr_sz = 10;
                                    }
                                    if (plen > 64 * 1024) { fatal_ws = true; break; }
                                    if (rem < hdr_sz + 4 + plen) break;
                                    const std::uint8_t* mask_key = p + hdr_sz;
                                    std::vector<std::uint8_t> msg_data(static_cast<std::size_t>(plen));
                                    const std::uint8_t* enc = p + hdr_sz + 4;
                                    for (std::size_t bi = 0; bi < msg_data.size(); ++bi) {
                                        msg_data[bi] = enc[bi] ^ mask_key[bi & 3];
                                    }
                                    cs.in_consumed += hdr_sz + 4 + static_cast<std::size_t>(plen);
                                    if (op == 0x8) {
                                        fatal_ws = true;
                                        break;
                                    } else if (op == 0x9) {
                                        std::vector<std::uint8_t> pong;
                                        pong.push_back(0x8Au);
                                        pong.push_back(static_cast<std::uint8_t>(std::min<std::size_t>(125, msg_data.size())));
                                        pong.insert(pong.end(), msg_data.begin(),
                                                    msg_data.begin() + std::min<std::size_t>(125, msg_data.size()));
                                        cs.ws_conn->enqueue_raw(pong);
                                    } else if ((op == 0x1 || op == 0x2) && cs.ws_handler && cs.ws_handler->on_message) {
                                        try { cs.ws_handler->on_message(cs.ws_conn, msg_data, op == 0x2); } catch (...) {}
                                    }
                                }
                                if (cs.in_consumed == cs.in_buf.size()) {
                                    cs.in_buf.clear();
                                    cs.in_consumed = 0;
                                }
                                if (fatal_ws || !cs.ws_conn->is_open()) {
                                    close_conn(cfd);
                                    continue;
                                }
                            }
                        }
                        continue;
                    }

                    // HTTP/1.1 connection handling
                    if (evs[ei].writable && cs.has_active_resp) {
                        if (!try_flush_http(cs, now_ns)) {
                            close_conn(cfd);
                            continue;
                        }
                    }

                    if (evs[ei].readable && !cs.has_active_resp && !cs.in_flight_async) {
                        bool wb = false;
                        auto nr = sys::recv_nonblocking(cfd, rbuf, wb);
                        if (nr <= 0 && !wb) {
                            close_conn(cfd);
                            continue;
                        }
                        if (nr > 0) {
                            cs.last_activity_ns = now_ns;
                            cs.in_buf.insert(cs.in_buf.end(), rbuf.data(), rbuf.data() + nr);
                        }
                    }

                    if (!cs.protocol_decided) {
                        const auto detected = http2::probe_preface(cs.in_buf);
                        if (detected == http2::PrefaceState::Incomplete) {
                            if (!cs.in_buf.empty() && cs.header_start_ns == 0) cs.header_start_ns = now_ns;
                            continue;
                        }
                        cs.protocol_decided = true;
                        if (detected == http2::PrefaceState::Match) {
                            auto remote = std::move(cs.remote_ip);
                            auto received = std::move(cs.in_buf);
                            wctx.poller.remove(cfd);
                            conns.erase(cfd);
                            impl_->h2_handoff(cfd, std::move(remote), std::move(received));
                            continue;
                        }
                    }

                    if (!cs.has_active_resp && !cs.in_flight_async && !cs.is_websocket) {
                        if (!process_http_requests(cs, now_ns)) {
                            close_conn(cfd);
                            continue;
                        }
                    }
                }
            }

            std::vector<int> open_fds = conns.active_fds;
            for (int cfd : open_fds) close_conn(cfd);
            std::lock_guard lk(wctx.completed_mu);
            for (auto& item : wctx.completed) {
                if (item.resp.sendfile_fd >= 0) sys::close_fd(item.resp.sendfile_fd);
            }
            wctx.completed.clear();
        });
    }

    // Acceptor thread multiplexing listener_fd across I/O workers
    impl_->workers.emplace_back([this, worker_ctxs, io_threads]() {
        sys::set_thread_io_priority();
        sys::EventPoller accept_poller;
        accept_poller.add_or_modify(impl_->listener_fd, 1, true, false);
        std::array<sys::EventPoller::Event, 16> evs{};
        std::size_t rr = 0;

        while (!impl_->internal_stop.load(std::memory_order_acquire)) {
            std::size_t n = accept_poller.wait(evs, 200);
            if (n == 0) continue;
            while (auto client = sys::accept_nonblocking(impl_->listener_fd)) {
                auto& target = *(*worker_ctxs)[rr % io_threads];
                ++rr;
                {
                    std::lock_guard lk(target.incoming_mu);
                    target.incoming_clients.push_back(std::move(*client));
                    target.has_incoming.store(true, std::memory_order_release);
                }
                target.poller.wake();
            }
        }
    });
}

std::uint16_t HttpServer::bound_port() const noexcept {
    return impl_ ? impl_->local_port : 0;
}

void HttpServer::run_until_stopped(std::atomic<bool>& stop_flag) {
    while (!stop_flag.load(std::memory_order_acquire) &&
           !impl_->internal_stop.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    stop();
}

void HttpServer::stop() noexcept {
    if (!impl_) return;
    impl_->stop_work_pool();
    impl_->workers.clear();
    if (impl_->listener_fd >= 0) {
        sys::close_fd(impl_->listener_fd);
        impl_->listener_fd = -1;
    }
}

} // namespace fsus::http
