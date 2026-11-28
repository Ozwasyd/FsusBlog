module fsus.http;

import std;
import fsus.types;
import fsus.sys;
import fsus.crypto;
import fsus.zip;
import fsus.aeds;
import fsus.pg;

namespace fsus::http {

namespace {

[[nodiscard]] constexpr bool ascii_iequals(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        char ca = a[i], cb = b[i];
        if (ca >= 'A' && ca <= 'Z') ca = static_cast<char>(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = static_cast<char>(cb - 'A' + 'a');
        if (ca != cb) return false;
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

[[nodiscard]] std::string make_trace_id() {
    std::array<std::uint8_t, 16> rnd{};
    sys::fill_entropy(rnd);
    return to_lower_hex(rnd);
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
    [[nodiscard]] std::size_t operator()(std::string_view sv) const noexcept {
        // FNV-1a 64-bit
        std::uint64_t h = 14695981039346656037ULL;
        for (unsigned char c : sv) {
            h ^= c;
            h *= 1099511628211ULL;
        }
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

std::size_t split_path_segments_stack(std::string_view path, std::array<std::string_view, kMaxRouteSegments>& out) noexcept {
    std::size_t count = 0;
    std::size_t i = 0;
    while (i < path.size()) {
        while (i < path.size() && path[i] == '/') ++i;
        if (i >= path.size()) break;
        if (count >= kMaxRouteSegments) return kMaxRouteSegments + 1;
        std::size_t slash = path.find('/', i);
        if (slash == std::string_view::npos) {
            out[count++] = path.substr(i);
            break;
        }
        out[count++] = path.substr(i, slash - i);
        i = slash + 1;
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

bool match_segment(const RouteSegSpec& spec, std::string_view actual, std::string* out_val) {
    if (!spec.is_param) {
        return actual == spec.literal;
    }
    if (actual.size() <= spec.prefix.size() + spec.suffix.size()) return false;
    if (!actual.starts_with(spec.prefix) || !actual.ends_with(spec.suffix)) return false;
    std::string_view mid = actual.substr(spec.prefix.size(), actual.size() - spec.prefix.size() - spec.suffix.size());

    // Fast path: if mid contains no '%', avoid url_decode allocation during constraint checks!
    std::string decoded_storage;
    std::string_view val_sv = mid;
    if (mid.contains('%')) {
        auto decoded = url_decode(mid, false);
        if (!decoded || decoded->empty()) return false;
        decoded_storage = std::move(*decoded);
        val_sv = decoded_storage;
    } else if (mid.empty()) {
        return false;
    }

    if (spec.constraint == RouteParamConstraint::Int32) {
        std::int32_t v = 0;
        auto [p, ec] = std::from_chars(val_sv.data(), val_sv.data() + val_sv.size(), v);
        if (ec != std::errc{} || p != val_sv.data() + val_sv.size()) return false;
    } else if (spec.constraint == RouteParamConstraint::Int64) {
        std::int64_t v = 0;
        auto [p, ec] = std::from_chars(val_sv.data(), val_sv.data() + val_sv.size(), v);
        if (ec != std::errc{} || p != val_sv.data() + val_sv.size()) return false;
    } else if (spec.constraint == RouteParamConstraint::Guid) {
        if (!Uuid::parse(val_sv).has_value()) return false;
    }
    if (out_val) {
        if (!decoded_storage.empty()) *out_val = std::move(decoded_storage);
        else out_val->assign(val_sv.data(), val_sv.size());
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
        std::unordered_map<std::string, std::unique_ptr<TrieNode>, TransparentStrHash, std::equal_to<>> literal_children;
        struct ParamChild {
            RouteSegSpec spec;
            std::unique_ptr<TrieNode> child;
        };
        std::vector<ParamChild> param_children;
    };

    // O(1) static exact route table (zero segment splitting, zero allocations!)
    std::unordered_map<std::string, EndpointLeaf, TransparentStrHash, std::equal_to<>> exact_routes;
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
            auto it = cur->literal_children.find(sp.literal);
            if (it == cur->literal_children.end()) {
                auto nxt = std::make_unique<Node::TrieNode>();
                auto* ptr = nxt.get();
                cur->literal_children.emplace(sp.literal, std::move(nxt));
                cur = ptr;
            } else {
                cur = it->second.get();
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
        auto& exact_leaf = root_->exact_routes[canonical];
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

    // 1. O(1) exact static route fast-path (zero segment split, zero allocations)
    if (auto it = root_->exact_routes.find(path); it != root_->exact_routes.end()) {
        const auto& leaf = it->second;
        if (m_idx < 7 && leaf.methods[m_idx].present) {
            res.handler = &leaf.methods[m_idx].handler;
            res.meta = leaf.methods[m_idx].meta;
            return res;
        }
        if (method == Method::Head && leaf.methods[static_cast<std::size_t>(Method::Get)].present) {
            res.handler = &leaf.methods[static_cast<std::size_t>(Method::Get)].handler;
            res.meta = leaf.methods[static_cast<std::size_t>(Method::Get)].meta;
            return res;
        }
    }

    // 2. Compiled Segment Radix Trie traversal (stack-only segment array)
    std::array<std::string_view, kMaxRouteSegments> segs{};
    const std::size_t nseg = split_path_segments_stack(path, segs);
    if (nseg > kMaxRouteSegments) return res;

    struct BestMatch {
        const Node::MethodEntry* entry = nullptr;
        const Node::MethodEntry* head_get = nullptr;
        std::vector<std::pair<std::string, std::string>> params;
        std::vector<std::pair<std::string, std::string>> head_params;
        std::array<bool, 7> other_methods{};
        bool any_other = false;
    } best;

    std::vector<std::pair<std::string, std::string>> cur_params;
    cur_params.reserve(4);

    auto dfs = [&](auto&& self, const Node::TrieNode& node, std::size_t depth) -> bool {
        if (depth == nseg) {
            if (!node.leaf.any_method) return false;
            if (m_idx < 7 && node.leaf.methods[m_idx].present) {
                best.entry = &node.leaf.methods[m_idx];
                best.params = cur_params;
                return true;
            }
            if (method == Method::Head && !best.head_get &&
                node.leaf.methods[static_cast<std::size_t>(Method::Get)].present) {
                best.head_get = &node.leaf.methods[static_cast<std::size_t>(Method::Get)];
                best.head_params = cur_params;
            }
            for (std::size_t m = 0; m < 7; ++m) {
                if (node.leaf.methods[m].present) {
                    best.other_methods[m] = true;
                    best.any_other = true;
                }
            }
            return false;
        }

        // Literal children have highest specificity — probe O(1) hash map first
        if (auto lit = node.literal_children.find(segs[depth]); lit != node.literal_children.end()) {
            if (self(self, *lit->second, depth + 1)) return true;
        }

        // Parametric children sorted by descending specificity
        for (const auto& pc : node.param_children) {
            std::string val;
            if (!match_segment(pc.spec, segs[depth], &val)) continue;
            cur_params.emplace_back(pc.spec.param_name, std::move(val));
            bool exact = self(self, *pc.child, depth + 1);
            cur_params.pop_back();
            if (exact) return true;
        }
        return false;
    };

    (void)dfs(dfs, root_->trie_root, 0);

    if (best.entry) {
        out_params = std::move(best.params);
        res.handler = &best.entry->handler;
        res.meta = best.entry->meta;
        return res;
    }
    if (best.head_get) {
        out_params = std::move(best.head_params);
        res.handler = &best.head_get->handler;
        res.meta = best.head_get->meta;
        return res;
    }
    if (best.any_other) {
        res.path_matched_other_method = true;
        collect_allowed(best.other_methods, res.allowed_methods);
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

    if (auto it = root_->exact_routes.find(path); it != root_->exact_routes.end()) {
        const auto& leaf = it->second;
        if (m_idx < 7 && leaf.methods[m_idx].present) return leaf.methods[m_idx].meta.nonblocking_fast_path;
        if (method == Method::Head && leaf.methods[static_cast<std::size_t>(Method::Get)].present) {
            return leaf.methods[static_cast<std::size_t>(Method::Get)].meta.nonblocking_fast_path;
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
        if (auto lit = node.literal_children.find(segs[depth]); lit != node.literal_children.end()) {
            int r = self(self, *lit->second, depth + 1);
            if (r >= 0) return r;
        }
        for (const auto& pc : node.param_children) {
            try {
                if (!match_segment(pc.spec, segs[depth], nullptr)) continue;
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

    [[nodiscard]] bool allow(std::string_view ip, std::size_t policy_slot, int rate_per_sec) {
        if (rate_per_sec <= 0) return false;
        const std::size_t hash = TransparentStrHash{}(ip);
        Shard& sh = shards_[hash & (NumShards - 1)];
        const std::int64_t now_ns = monotonic_ns();
        const std::int64_t emission_ns = 1'000'000'000LL / static_cast<std::int64_t>(rate_per_sec);
        const std::int64_t burst_tokens = std::max<std::int64_t>(4, rate_per_sec);
        const std::int64_t burst_ns = emission_ns * burst_tokens;
        const std::size_t slot = std::min<std::size_t>(policy_slot, 3);

        std::lock_guard lk(sh.mu);
        auto it = sh.index.find(ip);
        if (it != sh.index.end()) {
            auto list_it = it->second;
            std::int64_t tat = std::max(now_ns, list_it->tat_ns[slot]);
            if (tat - now_ns > burst_ns) {
                return false;
            }
            list_it->tat_ns[slot] = tat + emission_ns;
            sh.lru.splice(sh.lru.begin(), sh.lru, list_it);
            return true;
        }

        if (sh.lru.size() >= MaxEntriesPerShard) {
            auto& victim = sh.lru.back();
            sh.index.erase(victim.ip);
            sh.lru.pop_back();
        }
        Entry e;
        e.ip = std::string(ip);
        e.tat_ns[slot] = now_ns + emission_ns;
        sh.lru.push_front(std::move(e));
        sh.index.emplace(std::string_view(sh.lru.front().ip), sh.lru.begin());
        return true;
    }

private:
    struct Entry {
        std::string ip;
        std::array<std::int64_t, 4> tat_ns{};
    };

    struct alignas(64) Shard {
        std::mutex mu;
        std::list<Entry> lru;
        std::unordered_map<std::string_view, std::list<Entry>::iterator, TransparentStrHash, std::equal_to<>> index;
    };

    std::array<Shard, NumShards> shards_;
};

} // namespace

struct HttpServer::Impl {
    Router& router;
    RequestPipelineConfig cfg;
    ImmediateConcurrencyLimiter query_limiter;
    ImmediateConcurrencyLimiter command_limiter;
    ImmediateConcurrencyLimiter pdf_limiter;
    ShardedGcraLimiter gcra_limiter;

    StripedCounter stat_requests;
    StripedCounter stat_fast_inline;
    StripedCounter stat_worker_pool;
    StripedCounter stat_gzip_served;
    StripedCounter stat_rate_limited;

    int listener_fd = -1;
    std::uint16_t local_port = 0;
    std::atomic<bool> internal_stop{false};
    std::vector<std::jthread> workers;

    // Dedicated bounded Work Thread Pool for blocking DB/disk/export/mutation handlers
    struct WorkTask {
        std::function<void()> fn;
    };
    std::mutex work_mu;
    std::condition_variable work_cv;
    std::deque<WorkTask> work_queue;
    std::vector<std::jthread> work_threads;
    static constexpr std::size_t kMaxWorkQueue = 4096;

    Impl(Router& r, RequestPipelineConfig pcfg)
        : router(r),
          cfg(std::move(pcfg)),
          query_limiter(std::max(1, pcfg.query_permits)),
          command_limiter(std::max(1, pcfg.command_permits)),
          pdf_limiter(std::max(1, pcfg.pdf_permits)) {}

    bool enqueue_work(std::function<void()> fn) {
        {
            std::lock_guard lk(work_mu);
            if (work_queue.size() >= kMaxWorkQueue) return false;
            work_queue.push_back(WorkTask{std::move(fn)});
        }
        work_cv.notify_one();
        return true;
    }

    void start_work_pool() {
        std::size_t n = cfg.work_threads;
        if (n == 0) {
            unsigned hw = std::thread::hardware_concurrency();
            n = std::clamp<std::size_t>(hw == 0 ? 8 : static_cast<std::size_t>(hw) * 2, 8, 32);
        }
        work_threads.reserve(n);
        for (std::size_t i = 0; i < n; ++i) {
            work_threads.emplace_back([this]() {
                while (true) {
                    WorkTask task;
                    {
                        std::unique_lock lk(work_mu);
                        work_cv.wait(lk, [this]() {
                            return internal_stop.load(std::memory_order_acquire) || !work_queue.empty();
                        });
                        if (work_queue.empty()) {
                            if (internal_stop.load(std::memory_order_acquire)) break;
                            continue;
                        }
                        task = std::move(work_queue.front());
                        work_queue.pop_front();
                    }
                    try { task.fn(); } catch (...) {}
                }
            });
        }
    }

    void stop_work_pool() noexcept {
        internal_stop.store(true, std::memory_order_release);
        work_cv.notify_all();
        work_threads.clear();
        std::lock_guard lk(work_mu);
        work_queue.clear();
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

    void maybe_apply_gzip(const Request& req, Response& resp) {
        if (resp.status != 200 || req.method == Method::Head || resp.sendfile_fd >= 0) return;
        for (const auto& h : resp.headers) {
            if (ascii_iequals(h.name, "Content-Encoding")) return;
        }
        if (!client_accepts_gzip(req)) return;

        std::span<const std::uint8_t> raw = !resp.shared_body.empty()
            ? resp.shared_body
            : std::span<const std::uint8_t>(resp.owned_body);
        if (raw.empty()) return;

        if (!resp.precompressed_gzip_body.empty() && resp.precompressed_gzip_body.size() < raw.size()) {
            resp.shared_body = resp.precompressed_gzip_body;
            resp.owned_body.clear();
            resp.set_header("Content-Encoding", "gzip");
            resp.set_header("Vary", "Accept-Encoding");
            stat_gzip_served.add();
            return;
        }

        if (resp.allow_dynamic_gzip && raw.size() >= 1024 && raw.size() <= 4 * 1024 * 1024) {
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
    }

    Response dispatch(Request& req) {
        stat_requests.add();
        if (req.trace_id.empty()) req.trace_id = make_trace_id();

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

        // Fail-closed InstanceLease check
        if (cfg.lease_is_current && !cfg.lease_is_current()) {
            return make_pipeline_error(req, 503, "This operation is temporarily unavailable.", "lease_unavailable");
        }

        // Canonical Admin Origin Gate (before routing & rate limiting so non-admin origins return 404 and never leak 429)
        const bool path_is_admin = is_admin_surface_path(req.path);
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

        // V1 WAF Shield & Read-Only Load Circuit-Breaker (O(log N) IpCidrTable + rules, zero DB hit on hot path)
        if (cfg.pre_route_shield) {
            if (auto blocked = cfg.pre_route_shield(req)) {
                apply_security_headers(req, *blocked);
                return *blocked;
            }
        }

        auto matched = router.match(req.method, req.path, req.route_params);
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

        // Sharded O(1) GCRA Rate & Immediate Concurrency Limiters
        std::optional<ImmediateConcurrencyLimiter::Permit> permit;
        if (matched.meta.rate_policy == RatePolicy::Command) {
            if (!check_ip_rate(req.remote_ip, 1, 60)) return make_pipeline_error(req, 429, "Too many requests.");
            permit.emplace(command_limiter.try_acquire());
            if (!*permit) return make_pipeline_error(req, 503, "Server command concurrency budget exhausted.");
        } else if (matched.meta.rate_policy == RatePolicy::PdfExport) {
            if (!check_ip_rate(req.remote_ip, 2, 6)) return make_pipeline_error(req, 429, "Too many PDF export requests.");
            permit.emplace(pdf_limiter.try_acquire());
            if (!*permit) return make_pipeline_error(req, 503, "PDF export worker capacity busy.");
        } else if (matched.meta.rate_policy == RatePolicy::PublicMedia) {
            if (!check_ip_rate(req.remote_ip, 3, 400)) return make_pipeline_error(req, 429, "Too many requests.");
            permit.emplace(query_limiter.try_acquire());
            if (!*permit) return make_pipeline_error(req, 503, "Server query concurrency budget exhausted.");
        } else if (matched.meta.rate_policy == RatePolicy::Query) {
            if (!check_ip_rate(req.remote_ip, 0, 400)) return make_pipeline_error(req, 429, "Too many requests.");
            permit.emplace(query_limiter.try_acquire());
            if (!*permit) return make_pipeline_error(req, 503, "Server query concurrency budget exhausted.");
        }

        Response resp;
        try {
            resp = (*matched.handler)(req);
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
            int st = matched.meta.private_media_hide_errors && (e.http_status() == 403 || e.http_status() == 404)
                         ? 404
                         : e.http_status();
            resp = make_pipeline_error(req, st, st == 404 && matched.meta.private_media_hide_errors ? "Not found." : e.what(), e.details);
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

        // Final post-commit lease verification for non-error responses on protected endpoints
        if (resp.status < 500 && cfg.lease_is_current && !cfg.lease_is_current()) {
            if (resp.sendfile_fd >= 0) {
                sys::close_fd(resp.sendfile_fd);
                resp.sendfile_fd = -1;
            }
            return make_pipeline_error(req, 503, "This operation is temporarily unavailable.", "lease_unavailable");
        }

        maybe_apply_gzip(req, resp);
        apply_security_headers(req, resp);
        if (cfg.observe_traffic) {
            try { cfg.observe_traffic(req, resp.status); } catch (...) {}
        }
        return resp;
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
    std::string remote_ip;
    bool is_loopback = false;
    bool keep_alive = true;
    bool is_websocket = false;
    bool in_flight_async = false;
    bool want_read = false;
    bool want_write = false;

    std::vector<std::uint8_t> in_buf;
    std::size_t in_consumed = 0;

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

enum class ParseStep { Incomplete, Ready, BadRequest, PayloadTooLarge };

ParseStep try_parse_http_request(ConnState& cs, Request& out_req) {
    const std::uint8_t* base = cs.in_buf.data() + cs.in_consumed;
    const std::size_t avail = cs.in_buf.size() - cs.in_consumed;
    if (avail == 0) return ParseStep::Incomplete;

    std::string_view sv(reinterpret_cast<const char*>(base), avail);
    std::size_t hdr_end = sv.find("\r\n\r\n");
    if (hdr_end == std::string_view::npos) {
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

    out_req = Request{};
    out_req.remote_ip = cs.remote_ip;
    out_req.peer_is_loopback = cs.is_loopback;
    out_req.raw_method = std::string(m_str);
    if (m_str == "GET") out_req.method = Method::Get;
    else if (m_str == "HEAD") out_req.method = Method::Head;
    else if (m_str == "POST") out_req.method = Method::Post;
    else if (m_str == "PUT") out_req.method = Method::Put;
    else if (m_str == "DELETE") out_req.method = Method::Delete;
    else if (m_str == "OPTIONS") out_req.method = Method::Options;
    else out_req.method = Method::Other;

    if (auto qpos = target.find('?'); qpos != std::string_view::npos) {
        std::string_view raw_p = target.substr(0, qpos);
        if (!raw_p.contains('%')) {
            if (!is_valid_utf8(raw_p)) return ParseStep::BadRequest;
            out_req.path.assign(raw_p.data(), raw_p.size());
        } else {
            auto dec_path = url_decode(raw_p, false);
            if (!dec_path) return ParseStep::BadRequest;
            out_req.path = std::move(*dec_path);
        }
        out_req.raw_query = std::string(target.substr(qpos + 1));
        parse_query_string(out_req.raw_query, out_req.query_params);
    } else {
        if (!target.contains('%')) {
            if (!is_valid_utf8(target)) return ParseStep::BadRequest;
            out_req.path.assign(target.data(), target.size());
        } else {
            auto dec_path = url_decode(target, false);
            if (!dec_path) return ParseStep::BadRequest;
            out_req.path = std::move(*dec_path);
        }
    }

    if (out_req.path.contains("/../") || out_req.path.ends_with("/..")) return ParseStep::BadRequest;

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
        if (col == std::string_view::npos || col == 0) return ParseStep::BadRequest;
        std::string_view hname = line.substr(0, col);
        std::string_view hval = trim_ows(line.substr(col + 1));

        if (ascii_iequals(hname, "Transfer-Encoding")) {
            return ParseStep::BadRequest;
        }
        if (ascii_iequals(hname, "Content-Length")) {
            if (has_content_len) return ParseStep::BadRequest;
            has_content_len = true;
            auto [p, ec] = std::from_chars(hval.data(), hval.data() + hval.size(), content_len);
            if (ec != std::errc{} || p != hval.data() + hval.size()) return ParseStep::BadRequest;
            if (content_len > kMaxHttpBodyBytes) return ParseStep::PayloadTooLarge;
        } else if (ascii_iequals(hname, "Host")) {
            if (!out_req.host.empty()) return ParseStep::BadRequest;
            out_req.host = std::string(hval);
        } else if (ascii_iequals(hname, "Connection")) {
            if (ascii_iequals(hval, "close")) cs.keep_alive = false;
            else if (ascii_iequals(hval, "keep-alive")) cs.keep_alive = true;
        } else if (ascii_iequals(hname, "Cookie")) {
            parse_cookies(hval, out_req.cookies);
        }
        out_req.headers.push_back(HeaderPair{std::string(hname), std::string(hval)});
        if (out_req.headers.size() > 96) return ParseStep::BadRequest;
    }

    if (ver == "HTTP/1.1" && out_req.host.empty()) return ParseStep::BadRequest;

    const std::size_t total_needed = hdr_end + 4 + content_len;
    if (avail < total_needed) return ParseStep::Incomplete;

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

std::string serialize_http_headers(const Request& req, const Response& resp, bool keep_alive) {
    std::size_t content_len = 0;
    if (resp.sendfile_fd >= 0) content_len = resp.sendfile_length;
    else if (!resp.shared_body.empty()) content_len = resp.shared_body.size();
    else content_len = resp.owned_body.size();

    std::string out;
    out.reserve(512);
    out += "HTTP/1.1 ";
    char num_buf[32];
    auto [ep1, ec1] = std::to_chars(num_buf, num_buf + sizeof(num_buf), resp.status);
    out.append(num_buf, ep1);
    out.push_back(' ');
    out += status_reason(resp.status);
    out += "\r\n";

    if (resp.status != 204 && resp.status != 304) {
        if (!resp.content_type.empty()) {
            out += "Content-Type: ";
            out += resp.content_type;
            out += "\r\n";
        }
        out += "Content-Length: ";
        auto [ep2, ec2] = std::to_chars(num_buf, num_buf + sizeof(num_buf), content_len);
        out.append(num_buf, ep2);
        out += "\r\n";
    } else {
        out += "Content-Length: 0\r\n";
    }
    out += keep_alive ? "Connection: keep-alive\r\n" : "Connection: close\r\n";
    for (const auto& h : resp.headers) {
        if (ascii_iequals(h.name, "Content-Length") || ascii_iequals(h.name, "Content-Type") ||
            ascii_iequals(h.name, "Connection")) {
            continue;
        }
        out += h.name;
        out += ": ";
        out += h.value;
        out += "\r\n";
    }
    out += "\r\n";
    (void)req;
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

HttpServer::HttpServer(Router& router, RequestPipelineConfig pipeline_cfg)
    : impl_(std::make_unique<Impl>(router, std::move(pipeline_cfg))) {
    if (!impl_->cfg.web_dist_dir.empty()) {
        std::string dist_root = impl_->cfg.web_dist_dir;
        router.set_fallback([dist_root](const Request& req) -> Response {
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

HttpServerStats HttpServer::stats() const noexcept {
    if (!impl_) return {};
    return HttpServerStats{
        .requests_total = impl_->stat_requests.sum(),
        .fast_path_inline_total = impl_->stat_fast_inline.sum(),
        .worker_pool_total = impl_->stat_worker_pool.sum(),
        .gzip_responses_total = impl_->stat_gzip_served.sum(),
        .rate_limited_total = impl_->stat_rate_limited.sum(),
    };
}

void HttpServer::bind_and_start(std::string_view host, std::uint16_t port, std::size_t io_threads) {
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

    struct WorkerCtx {
        sys::EventPoller poller;
        std::mutex incoming_mu;
        std::vector<sys::AcceptedClient> incoming_clients;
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
            auto& wctx = *(*worker_ctxs)[wi];
            std::unordered_map<int, ConnState> conns;
            std::array<sys::EventPoller::Event, 128> evs{};
            std::array<std::uint8_t, 16384> rbuf{};

            auto set_interest = [&](ConnState& cs, bool want_r, bool want_w) {
                if (cs.want_read == want_r && cs.want_write == want_w) return;
                cs.want_read = want_r;
                cs.want_write = want_w;
                wctx.poller.add_or_modify(cs.fd, static_cast<std::uint64_t>(cs.fd), want_r, want_w);
            };

            auto close_conn = [&](int cfd) {
                auto it = conns.find(cfd);
                if (it != conns.end()) {
                    if (it->second.active_resp.sendfile_fd >= 0) {
                        sys::close_fd(it->second.active_resp.sendfile_fd);
                        it->second.active_resp.sendfile_fd = -1;
                    }
                    if (it->second.is_websocket && it->second.ws_conn) {
                        it->second.ws_conn->mark_closed();
                        if (it->second.ws_handler && it->second.ws_handler->on_close) {
                            try { it->second.ws_handler->on_close(it->second.ws_conn); } catch (...) {}
                        }
                    }
                    conns.erase(it);
                }
                wctx.poller.remove(cfd);
                sys::close_fd(cfd);
            };

            auto try_flush_http = [&](ConnState& cs) -> bool {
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
                        std::int64_t now_ns = monotonic_ns();
                        if (cs.sendfile_next_ns > now_ns) {
                            // Yield reactor until pacing window opens (never block other connections!)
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
                        cs.body_sent += static_cast<std::size_t>(sent);
                        if (paced && cs.body_sent < r.sendfile_length) {
                            std::int64_t delay_ns =
                                (static_cast<std::int64_t>(sent) * 1'000'000'000LL) /
                                static_cast<std::int64_t>(r.sendfile_pace_bytes_per_sec);
                            cs.sendfile_next_ns = monotonic_ns() + std::max<std::int64_t>(delay_ns, 1'000'000LL);
                            set_interest(cs, false, false);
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
                if (!cs.keep_alive) return false;
                set_interest(cs, true, false);
                return true;
            };

            auto process_http_requests = [&](ConnState& cs) -> bool {
                while (!cs.has_active_resp && !cs.in_flight_async && !cs.is_websocket &&
                       (cs.in_buf.size() > cs.in_consumed)) {
                    Request req;
                    auto step = try_parse_http_request(cs, req);
                    if (step == ParseStep::Incomplete) break;
                    if (step == ParseStep::BadRequest || step == ParseStep::PayloadTooLarge) {
                        cs.keep_alive = false;
                        req.trace_id = make_trace_id();
                        int st = (step == ParseStep::PayloadTooLarge) ? 413 : 400;
                        cs.active_resp = Response::text(st == 413 ? "Payload too large." : "Bad HTTP request.", st);
                        cs.resp_header_bytes = serialize_http_headers(req, cs.active_resp, false);
                        cs.has_active_resp = true;
                        if (!try_flush_http(cs)) return false;
                        break;
                    }

                    // WebSocket Upgrade
                    auto upg = req.header("Upgrade");
                    if (req.method == Method::Get && upg && ascii_iequals(*upg, "websocket")) {
                        req.trace_id = make_trace_id();
                        bool admin_only = false;
                        const auto* wsh = impl_->router.match_websocket(req.path, admin_only);
                        auto ws_key = req.header("Sec-WebSocket-Key");
                        auto ws_ver = req.header("Sec-WebSocket-Version");
                        if (!wsh || !ws_key || !ws_ver || *ws_ver != "13" ||
                            !impl_->verify_same_origin_mutation(req, admin_only)) {
                            cs.keep_alive = false;
                            cs.active_resp = impl_->make_pipeline_error(req, wsh ? 403 : 404, "WebSocket upgrade rejected.");
                            cs.resp_header_bytes = serialize_http_headers(req, cs.active_resp, false);
                            cs.has_active_resp = true;
                            if (!try_flush_http(cs)) return false;
                            break;
                        }
                        Response reject_resp;
                        if (wsh->authorize && !wsh->authorize(req, reject_resp)) {
                            cs.keep_alive = false;
                            impl_->apply_security_headers(req, reject_resp);
                            cs.active_resp = std::move(reject_resp);
                            cs.resp_header_bytes = serialize_http_headers(req, cs.active_resp, false);
                            cs.has_active_resp = true;
                            if (!try_flush_http(cs)) return false;
                            break;
                        }

                        std::string accept_in = std::string(*ws_key) + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
                        auto sha1_dig = crypto::sha1(std::span<const std::uint8_t>(
                            reinterpret_cast<const std::uint8_t*>(accept_in.data()), accept_in.size()));
                        std::string accept_b64 = base64_encode(sha1_dig);
                        std::string hs = std::format(
                            "HTTP/1.1 101 Switching Protocols\r\n"
                            "Upgrade: websocket\r\n"
                            "Connection: Upgrade\r\n"
                            "Sec-WebSocket-Accept: {}\r\n"
                            "X-Fsus-Trace-Id: {}\r\n\r\n",
                            accept_b64, req.trace_id);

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

                    // Hybrid Dispatch: pure in-memory PublicSnapshot fast-path executes inline on Reactor
                    // (zero thread-hop); all DB/disk/mutation/export routes execute on bounded Work Thread Pool!
                    if (impl_->router.is_nonblocking_fast_path(req.method, req.path)) {
                        impl_->stat_fast_inline.add();
                        Response resp = impl_->dispatch(req);
                        cs.resp_header_bytes = serialize_http_headers(req, resp, cs.keep_alive);
                        if (req.method == Method::Head) strip_head_body(resp);
                        cs.active_resp = std::move(resp);
                        cs.has_active_resp = true;
                        if (!try_flush_http(cs)) return false;
                    } else {
                        impl_->stat_worker_pool.add();
                        cs.in_flight_async = true;
                        set_interest(cs, false, false);
                        int cfd = cs.fd;
                        std::uint64_t cid = cs.conn_id;
                        bool ka = cs.keep_alive;
                        auto req_ptr = std::make_shared<Request>(std::move(req));
                        bool queued = impl_->enqueue_work([this, worker_ctxs, wi, cfd, cid, ka, req_ptr]() {
                            Response resp = impl_->dispatch(*req_ptr);
                            std::string hdrs = serialize_http_headers(*req_ptr, resp, ka);
                            if (req_ptr->method == Method::Head) strip_head_body(resp);
                            auto& dst_ctx = *(*worker_ctxs)[wi];
                            {
                                std::lock_guard lk(dst_ctx.completed_mu);
                                dst_ctx.completed.push_back(CompletedResp{cfd, cid, ka, std::move(hdrs), std::move(resp)});
                            }
                            dst_ctx.poller.wake();
                        });
                        if (!queued) {
                            cs.in_flight_async = false;
                            cs.keep_alive = false;
                            req_ptr->trace_id = make_trace_id();
                            cs.active_resp = impl_->make_pipeline_error(*req_ptr, 503, "Server execution queue saturated.");
                            cs.resp_header_bytes = serialize_http_headers(*req_ptr, cs.active_resp, false);
                            cs.has_active_resp = true;
                            if (!try_flush_http(cs)) return false;
                        }
                        break;
                    }
                }
                return true;
            };

            while (!impl_->internal_stop.load(std::memory_order_acquire)) {
                // 1. Accept handoffs from acceptor
                {
                    std::vector<sys::AcceptedClient> batch;
                    {
                        std::lock_guard lk(wctx.incoming_mu);
                        batch.swap(wctx.incoming_clients);
                    }
                    for (auto& ac : batch) {
                        ConnState cs;
                        cs.fd = ac.fd;
                        cs.conn_id = next_conn_id->fetch_add(1, std::memory_order_relaxed);
                        cs.remote_ip = std::move(ac.remote_ip);
                        cs.is_loopback = ac.is_loopback;
                        auto [it, _] = conns.emplace(ac.fd, std::move(cs));
                        set_interest(it->second, true, false);
                    }
                }

                // 2. Drain completed responses from Work Thread Pool
                {
                    std::vector<CompletedResp> done;
                    {
                        std::lock_guard lk(wctx.completed_mu);
                        done.swap(wctx.completed);
                    }
                    for (auto& item : done) {
                        auto it = conns.find(item.fd);
                        if (it == conns.end() || it->second.conn_id != item.conn_id) {
                            if (item.resp.sendfile_fd >= 0) sys::close_fd(item.resp.sendfile_fd);
                            continue;
                        }
                        ConnState& cs = it->second;
                        cs.in_flight_async = false;
                        cs.keep_alive = item.keep_alive;
                        cs.resp_header_bytes = std::move(item.header_bytes);
                        cs.active_resp = std::move(item.resp);
                        cs.has_active_resp = true;
                        if (!try_flush_http(cs)) {
                            close_conn(cs.fd);
                            continue;
                        }
                        if (!cs.has_active_resp && !cs.in_flight_async && cs.in_buf.size() > cs.in_consumed) {
                            if (!process_http_requests(cs)) {
                                close_conn(cs.fd);
                            }
                        }
                    }
                }

                // 3. Flush any progressive-paced sendfile connections whose pacing window opened
                bool any_paced = false;
                {
                    std::int64_t now_ns = 0;
                    std::vector<int> dead_fds;
                    for (auto& [cfd, cs] : conns) {
                        if (cs.has_active_resp && cs.sendfile_next_ns > 0) {
                            if (now_ns == 0) now_ns = monotonic_ns();
                            if (now_ns >= cs.sendfile_next_ns) {
                                cs.sendfile_next_ns = 0;
                                if (!try_flush_http(cs)) {
                                    dead_fds.push_back(cfd);
                                    continue;
                                }
                            }
                            if (cs.has_active_resp && cs.sendfile_next_ns > 0) any_paced = true;
                        }
                    }
                    for (int dfd : dead_fds) close_conn(dfd);
                }

                const int poll_ms = any_paced ? 8 : 200;
                std::size_t nev = wctx.poller.wait(evs, poll_ms);
                for (std::size_t ei = 0; ei < nev; ++ei) {
                    int cfd = evs[ei].fd;
                    auto it = conns.find(cfd);
                    if (it == conns.end()) continue;
                    ConnState& cs = it->second;

                    if (evs[ei].hangup_or_error && !evs[ei].readable) {
                        close_conn(cfd);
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
                        if (!try_flush_http(cs)) {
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
                            cs.in_buf.insert(cs.in_buf.end(), rbuf.data(), rbuf.data() + nr);
                        }
                    }

                    if (!cs.has_active_resp && !cs.in_flight_async && !cs.is_websocket) {
                        if (!process_http_requests(cs)) {
                            close_conn(cfd);
                            continue;
                        }
                    }
                }
            }

            std::vector<int> open_fds;
            for (const auto& [fd_key, _] : conns) open_fds.push_back(fd_key);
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
