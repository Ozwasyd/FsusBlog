module fsus.http;

import std;
import fsus.types;
import fsus.sys;
import fsus.crypto;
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

Response Response::aeds_empty_success() {
    return aeds_owned(wire::Aeds::encode_empty_success(), 200);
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

Response Response::bytes_owned(std::vector<std::uint8_t> data, std::string_view media_type, int status_code) {
    Response r;
    r.status = status_code;
    r.content_type = std::string(media_type);
    r.owned_body = std::move(data);
    return r;
}

// Segment-aware Route Compiler & Matcher
namespace {

enum class RouteParamConstraint : std::uint8_t { Any = 0, Int32 = 1, Int64 = 2, Guid = 3 };

struct RouteSegSpec {
    bool is_param = false;
    std::string literal;
    std::string prefix;
    std::string param_name;
    std::string suffix;
    RouteParamConstraint constraint = RouteParamConstraint::Any;
};

std::vector<std::string_view> split_path_segments(std::string_view path) {
    std::vector<std::string_view> out;
    std::size_t i = 0;
    while (i < path.size()) {
        while (i < path.size() && path[i] == '/') ++i;
        if (i >= path.size()) break;
        std::size_t slash = path.find('/', i);
        if (slash == std::string_view::npos) {
            out.push_back(path.substr(i));
            break;
        }
        out.push_back(path.substr(i, slash - i));
        i = slash + 1;
    }
    return out;
}

RouteSegSpec parse_seg_spec(std::string_view raw) {
    RouteSegSpec spec;
    auto lb = raw.find('{');
    auto rb = raw.find('}', lb == std::string_view::npos ? 0 : lb);
    if (lb == std::string_view::npos || rb == std::string_view::npos) {
        spec.is_param = false;
        spec.literal = std::string(raw);
        return spec;
    }
    spec.is_param = true;
    spec.prefix = std::string(raw.substr(0, lb));
    spec.suffix = std::string(raw.substr(rb + 1));
    std::string_view inside = raw.substr(lb + 1, rb - lb - 1);
    if (auto col = inside.find(':'); col != std::string_view::npos) {
        spec.param_name = std::string(inside.substr(0, col));
        std::string_view c = inside.substr(col + 1);
        if (c == "int") spec.constraint = RouteParamConstraint::Int32;
        else if (c == "long") spec.constraint = RouteParamConstraint::Int64;
        else if (c == "guid") spec.constraint = RouteParamConstraint::Guid;
    } else {
        spec.param_name = std::string(inside);
    }
    return spec;
}

bool match_segment(const RouteSegSpec& spec, std::string_view actual, std::string& out_val) {
    if (!spec.is_param) {
        return actual == spec.literal;
    }
    if (actual.size() <= spec.prefix.size() + spec.suffix.size()) return false;
    if (!actual.starts_with(spec.prefix) || !actual.ends_with(spec.suffix)) return false;
    std::string_view mid = actual.substr(spec.prefix.size(), actual.size() - spec.prefix.size() - spec.suffix.size());
    auto decoded = url_decode(mid, false);
    if (!decoded || decoded->empty()) return false;

    if (spec.constraint == RouteParamConstraint::Int32) {
        std::int32_t v = 0;
        auto [p, ec] = std::from_chars(decoded->data(), decoded->data() + decoded->size(), v);
        if (ec != std::errc{} || p != decoded->data() + decoded->size()) return false;
    } else if (spec.constraint == RouteParamConstraint::Int64) {
        std::int64_t v = 0;
        auto [p, ec] = std::from_chars(decoded->data(), decoded->data() + decoded->size(), v);
        if (ec != std::errc{} || p != decoded->data() + decoded->size()) return false;
    } else if (spec.constraint == RouteParamConstraint::Guid) {
        if (!Uuid::parse(*decoded).has_value()) return false;
    }
    out_val = std::move(*decoded);
    return true;
}

} // namespace

struct Router::Node {
    struct CompiledRoute {
        Method method;
        std::vector<RouteSegSpec> segs;
        RouteHandler handler;
        RouteMetadata meta;
        int specificity = 0;
    };
    std::vector<CompiledRoute> routes;
};

Router::Router() : root_(std::make_unique<Node>()) {}
Router::~Router() = default;

void Router::add(Method method, std::string_view pattern, RouteHandler handler, RouteMetadata meta) {
    Node::CompiledRoute cr;
    cr.method = method;
    cr.handler = std::move(handler);
    cr.meta = meta;
    for (auto seg : split_path_segments(pattern)) {
        auto sp = parse_seg_spec(seg);
        if (!sp.is_param) cr.specificity += 10;
        else if (!sp.prefix.empty() || !sp.suffix.empty()) cr.specificity += 3;
        else cr.specificity += 1;
        cr.segs.push_back(std::move(sp));
    }
    root_->routes.push_back(std::move(cr));
    std::stable_sort(root_->routes.begin(), root_->routes.end(),
                     [](const Node::CompiledRoute& a, const Node::CompiledRoute& b) {
                         return a.specificity > b.specificity;
                     });
}

void Router::add_methods(std::span<const Method> methods, std::string_view pattern, RouteHandler handler, RouteMetadata meta) {
    for (Method m : methods) add(m, pattern, handler, meta);
}

void Router::add_websocket(std::string_view exact_path, WebSocketHandler ws_handler, bool admin_only_origin) {
    ws_routes_.emplace_back(std::string(exact_path), std::move(ws_handler), admin_only_origin);
}

void Router::set_fallback(RouteHandler fallback_handler) {
    fallback_ = std::move(fallback_handler);
}

Router::MatchResult Router::match(
    Method method,
    std::string_view path,
    std::vector<std::pair<std::string, std::string>>& out_params) const {
    MatchResult res{};
    const auto actual_segs = split_path_segments(path);
    std::vector<std::pair<std::string, std::string>> candidate_params;

    const Node::CompiledRoute* head_fallback_get = nullptr;
    std::vector<std::pair<std::string, std::string>> head_fallback_params;

    for (const auto& cr : root_->routes) {
        if (cr.segs.size() != actual_segs.size()) continue;
        candidate_params.clear();
        bool ok = true;
        for (std::size_t i = 0; i < cr.segs.size(); ++i) {
            std::string val;
            if (!match_segment(cr.segs[i], actual_segs[i], val)) {
                ok = false;
                break;
            }
            if (cr.segs[i].is_param) {
                candidate_params.emplace_back(cr.segs[i].param_name, std::move(val));
            }
        }
        if (!ok) continue;

        if (cr.method == method) {
            out_params = std::move(candidate_params);
            res.handler = &cr.handler;
            res.meta = cr.meta;
            return res;
        }
        if (method == Method::Head && cr.method == Method::Get && !head_fallback_get) {
            head_fallback_get = &cr;
            head_fallback_params = candidate_params;
        }
        res.path_matched_other_method = true;
        if (std::find(res.allowed_methods.begin(), res.allowed_methods.end(), cr.method) == res.allowed_methods.end()) {
            res.allowed_methods.push_back(cr.method);
        }
    }

    if (head_fallback_get) {
        out_params = std::move(head_fallback_params);
        res.handler = &head_fallback_get->handler;
        res.meta = head_fallback_get->meta;
        res.path_matched_other_method = false;
        return res;
    }

    if (!res.path_matched_other_method && fallback_ && (method == Method::Get || method == Method::Head)) {
        res.handler = &fallback_;
    }
    return res;
}

const WebSocketHandler* Router::match_websocket(std::string_view path, bool& out_admin_only) const noexcept {
    // Also support prefix/pattern match for `/api/v2/admin/identity/inbox/{id:long}/wake`
    const auto actual_segs = split_path_segments(path);
    for (const auto& [pat, h, adm] : ws_routes_) {
        if (pat == path) {
            out_admin_only = adm;
            return &h;
        }
        auto psegs = split_path_segments(pat);
        if (psegs.size() == actual_segs.size()) {
            bool ok = true;
            std::string dummy;
            for (std::size_t i = 0; i < psegs.size(); ++i) {
                if (!match_segment(parse_seg_spec(psegs[i]), actual_segs[i], dummy)) {
                    ok = false;
                    break;
                }
            }
            if (ok) {
                out_admin_only = adm;
                return &h;
            }
        }
    }
    return nullptr;
}

struct HttpServer::Impl {
    Router& router;
    RequestPipelineConfig cfg;
    ImmediateConcurrencyLimiter query_limiter;
    ImmediateConcurrencyLimiter command_limiter;
    ImmediateConcurrencyLimiter pdf_limiter;

    int listener_fd = -1;
    std::uint16_t local_port = 0;
    std::atomic<bool> internal_stop{false};
    std::vector<std::jthread> workers;

    // Lightweight per-IP sliding window rate limiter
    struct IpBucket {
        std::int64_t window_sec = 0;
        int count = 0;
    };
    std::mutex rate_mu;
    std::unordered_map<std::string, IpBucket> ip_buckets;

    Impl(Router& r, RequestPipelineConfig pcfg)
        : router(r),
          cfg(std::move(pcfg)),
          query_limiter(std::max(1, pcfg.query_permits)),
          command_limiter(std::max(1, pcfg.command_permits)),
          pdf_limiter(std::max(1, pcfg.pdf_permits)) {}

    bool check_ip_rate(std::string_view ip, int limit_per_sec) {
        std::int64_t now_s = unix_ms_now() / 1000;
        std::lock_guard lk(rate_mu);
        if (ip_buckets.size() > 8192) ip_buckets.clear();
        auto& b = ip_buckets[std::string(ip)];
        if (b.window_sec != now_s) {
            b.window_sec = now_s;
            b.count = 1;
            return true;
        }
        if (b.count >= limit_per_sec) return false;
        ++b.count;
        return true;
    }

    void apply_security_headers(const Request& req, Response& resp) const {
        resp.set_header(wire::headers::TraceId, req.trace_id);
        resp.set_header("X-Content-Type-Options", "nosniff");
        resp.set_header("X-Frame-Options", "DENY");
        resp.set_header("Referrer-Policy", "strict-origin-when-cross-origin");
        resp.set_header("Permissions-Policy", "camera=(), microphone=(), geolocation=()");
        if (resp.content_type.starts_with("text/html")) {
            resp.set_header("Content-Security-Policy",
                "default-src 'self'; script-src 'self'; style-src 'self' 'unsafe-inline'; "
                "img-src 'self' data: blob:; font-src 'self'; connect-src 'self' ws: wss:; "
                "object-src 'none'; base-uri 'self'; frame-ancestors 'none'; form-action 'self'");
        }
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

    bool verify_same_origin_mutation(const Request& req, bool admin_only_route) const {
        if (auto sfs = req.header("Sec-Fetch-Site")) {
            if (ascii_iequals(*sfs, "cross-site")) return false;
        }
        if (auto origin = req.header("Origin")) {
            if (*origin == "null") return false;
            std::string expected_cur = std::format("{}://{}", req.scheme, req.host);
            bool matches_req = ascii_iequals(*origin, expected_cur);
            bool matches_pub = cfg.public_origin_scheme && cfg.public_origin_authority &&
                               ascii_iequals(*origin, std::format("{}://{}", *cfg.public_origin_scheme, *cfg.public_origin_authority));
            bool matches_adm = cfg.admin_origin_scheme && cfg.admin_origin_authority &&
                               ascii_iequals(*origin, std::format("{}://{}", *cfg.admin_origin_scheme, *cfg.admin_origin_authority));
            if (admin_only_route && cfg.admin_origin_authority.has_value()) {
                return matches_adm;
            }
            if (!matches_req && !matches_pub && !matches_adm) return false;
        }
        return true;
    }

    Response dispatch(Request& req) {
        if (req.trace_id.empty()) req.trace_id = make_trace_id();

        if (cfg.trust_loopback_proxy && req.peer_is_loopback) {
            if (auto xfp = req.header("X-Forwarded-Proto")) {
                std::string_view proto = trim_ows(*xfp);
                if (ascii_iequals(proto, "https")) {
                    req.scheme = "https";
                    req.is_https = true;
                } else if (ascii_iequals(proto, "http")) {
                    req.scheme = "http";
                    req.is_https = false;
                }
            }
            if (auto xff = req.header("X-Forwarded-For")) {
                auto comma = xff->find(',');
                std::string_view first_ip = trim_ows(comma == std::string_view::npos ? *xff : xff->substr(0, comma));
                if (!first_ip.empty()) req.remote_ip = std::string(first_ip);
            }
        }

        // Reject retired V1 / legacy-media paths immediately
        if (req.path == "/legacy-media" || req.path.starts_with("/legacy-media/") ||
            req.path == "/api/v1" || req.path.starts_with("/api/v1/")) {
            return make_pipeline_error(req, 404, "Not found.");
        }

        // Fail-closed InstanceLease check
        if (cfg.lease_is_current && !cfg.lease_is_current()) {
            return make_pipeline_error(req, 503, "This operation is temporarily unavailable.", "lease_unavailable");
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

        if (matched.meta.admin_only_origin) {
            if (!cfg.admin_enabled) {
                return make_pipeline_error(req, 404, "Not found.");
            }
            if (cfg.admin_origin_authority.has_value() && !ascii_iequals(req.host, *cfg.admin_origin_authority)) {
                return make_pipeline_error(req, 404, "Not found.");
            }
        }

        const bool is_mutation = (req.method == Method::Post || req.method == Method::Put || req.method == Method::Delete);
        if (is_mutation && !verify_same_origin_mutation(req, matched.meta.admin_only_origin)) {
            return make_pipeline_error(req, 403, "Cross-site mutation rejected.", "csrf_origin_rejected");
        }

        // Rate & Immediate Concurrency Limiters
        std::optional<ImmediateConcurrencyLimiter::Permit> permit;
        if (matched.meta.rate_policy == RatePolicy::Command) {
            if (!check_ip_rate(req.remote_ip, 60)) return make_pipeline_error(req, 429, "Too many requests.");
            permit.emplace(command_limiter.try_acquire());
            if (!*permit) return make_pipeline_error(req, 503, "Server command concurrency budget exhausted.");
        } else if (matched.meta.rate_policy == RatePolicy::PdfExport) {
            if (!check_ip_rate(req.remote_ip, 6)) return make_pipeline_error(req, 429, "Too many PDF export requests.");
            permit.emplace(pdf_limiter.try_acquire());
            if (!*permit) return make_pipeline_error(req, 503, "PDF export worker capacity busy.");
        } else if (matched.meta.rate_policy == RatePolicy::Query || matched.meta.rate_policy == RatePolicy::PublicMedia) {
            if (!check_ip_rate(req.remote_ip, 400)) return make_pipeline_error(req, 429, "Too many requests.");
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
            return make_pipeline_error(req, 503, "This operation is temporarily unavailable.", "lease_unavailable");
        }

        apply_security_headers(req, resp);
        if (cfg.observe_traffic) {
            try { cfg.observe_traffic(req, resp.status); } catch (...) {}
        }
        return resp;
    }
};

namespace {

class SocketWsConn final : public WebSocketConnection {
public:
    SocketWsConn(int fd, sys::EventPoller& poller) : fd_(fd), poller_(poller) {}

    bool send_binary(std::span<const std::uint8_t> payload) override {
        return enqueue_frame(0x82u, payload);
    }
    bool send_text(std::string_view payload) override {
        return enqueue_frame(0x81u, std::span<const std::uint8_t>(
            reinterpret_cast<const std::uint8_t*>(payload.data()), payload.size()));
    }
    void close(std::uint16_t code, std::string_view reason) override {
        bool expected = true;
        if (!open_.compare_exchange_strong(expected, false, std::memory_order_acq_rel)) return;
        std::vector<std::uint8_t> body;
        body.resize(2 + reason.size());
        write_u16_be(body.data(), code);
        if (!reason.empty()) std::memcpy(body.data() + 2, reason.data(), reason.size());
        (void)enqueue_frame(0x88u, body, true);
    }
    bool is_open() const noexcept override { return open_.load(std::memory_order_acquire); }

    void mark_closed() noexcept { open_.store(false, std::memory_order_release); }

    bool flush_pending() {
        std::lock_guard lk(mu_);
        while (out_off_ < out_buf_.size()) {
            sys::IoSpan sp{out_buf_.data() + out_off_, out_buf_.size() - out_off_};
            bool wb = false;
            auto n = sys::writev_nonblocking(fd_, std::span<const sys::IoSpan>(&sp, 1), wb);
            if (n > 0) {
                out_off_ += static_cast<std::size_t>(n);
            } else if (wb) {
                return true; // still has pending bytes
            } else {
                open_.store(false, std::memory_order_release);
                return false;
            }
        }
        out_buf_.clear();
        out_off_ = 0;
        return false;
    }

    bool enqueue_raw(std::span<const std::uint8_t> raw) {
        std::lock_guard lk(mu_);
        out_buf_.insert(out_buf_.end(), raw.begin(), raw.end());
        poller_.add_or_modify(fd_, static_cast<std::uint64_t>(fd_), true, true);
        poller_.wake();
        return true;
    }

private:
    bool enqueue_frame(std::uint8_t first_byte, std::span<const std::uint8_t> payload, bool allow_when_closing = false) {
        if (!allow_when_closing && !is_open()) return false;
        std::vector<std::uint8_t> frm;
        frm.reserve(10 + payload.size());
        frm.push_back(first_byte);
        if (payload.size() < 126) {
            frm.push_back(static_cast<std::uint8_t>(payload.size()));
        } else if (payload.size() <= 0xFFFFu) {
            frm.push_back(126);
            std::uint8_t len2[2];
            write_u16_be(len2, static_cast<std::uint16_t>(payload.size()));
            frm.insert(frm.end(), len2, len2 + 2);
        } else {
            frm.push_back(127);
            std::uint8_t len8[8];
            write_u64_be(len8, static_cast<std::uint64_t>(payload.size()));
            frm.insert(frm.end(), len8, len8 + 8);
        }
        frm.insert(frm.end(), payload.begin(), payload.end());
        return enqueue_raw(frm);
    }

    int fd_;
    sys::EventPoller& poller_;
    std::atomic<bool> open_{true};
    std::mutex mu_;
    std::vector<std::uint8_t> out_buf_;
    std::size_t out_off_ = 0;
};

struct ConnState {
    int fd = -1;
    std::string remote_ip;
    bool is_loopback = false;
    bool keep_alive = true;
    bool is_websocket = false;

    std::vector<std::uint8_t> in_buf;
    std::size_t in_consumed = 0;

    // Scatter-gather zero-copy HTTP response state
    std::string resp_header_bytes;
    Response active_resp;
    std::size_t hdr_sent = 0;
    std::size_t body_sent = 0;
    bool has_active_resp = false;

    // WebSocket state
    std::shared_ptr<SocketWsConn> ws_conn;
    const WebSocketHandler* ws_handler = nullptr;
};

constexpr std::size_t kMaxHttpHeaderBytes = 32 * 1024;
constexpr std::size_t kMaxHttpBodyBytes = 24 * 1024 * 1024; // 20 MiB PrivateMediaBytes + framing headroom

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
        auto dec_path = url_decode(target.substr(0, qpos), false);
        if (!dec_path) return ParseStep::BadRequest;
        out_req.path = std::move(*dec_path);
        out_req.raw_query = std::string(target.substr(qpos + 1));
        parse_query_string(out_req.raw_query, out_req.query_params);
    } else {
        auto dec_path = url_decode(target, false);
        if (!dec_path) return ParseStep::BadRequest;
        out_req.path = std::move(*dec_path);
    }

    // Reject path traversal segments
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
            return ParseStep::BadRequest; // Disallow ambiguous chunked smuggling; all AEDS/media clients send Content-Length
        }
        if (ascii_iequals(hname, "Content-Length")) {
            if (has_content_len) return ParseStep::BadRequest;
            has_content_len = true;
            auto [p, ec] = std::from_chars(hval.data(), hval.data() + hval.size(), content_len);
            if (ec != std::errc{} || p != hval.data() + hval.size()) return ParseStep::BadRequest;
            if (content_len > kMaxHttpBodyBytes) return ParseStep::PayloadTooLarge;
        } else if (ascii_iequals(hname, "Host")) {
            if (!out_req.host.empty()) return ParseStep::BadRequest; // Reject duplicate Host header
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
    out += std::format("HTTP/1.1 {} {}\r\n", resp.status, status_reason(resp.status));
    if (resp.status != 204 && resp.status != 304) {
        out += std::format("Content-Type: {}\r\n", resp.content_type);
    }
    if (resp.status != 204 && resp.status != 304) {
        out += std::format("Content-Length: {}\r\n", content_len);
    } else {
        out += "Content-Length: 0\r\n";
    }
    out += std::format("Connection: {}\r\n", keep_alive ? "keep-alive" : "close");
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

} // namespace

HttpServer::HttpServer(Router& router, RequestPipelineConfig pipeline_cfg)
    : impl_(std::make_unique<Impl>(router, std::move(pipeline_cfg))) {
    // Serve static files from web_dist_dir as fallback when present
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

void HttpServer::bind_and_start(std::string_view host, std::uint16_t port, std::size_t io_threads) {
    impl_->listener_fd = sys::create_nonblocking_listener(host, port, 1024);
    impl_->local_port = sys::socket_local_port(impl_->listener_fd);
    impl_->internal_stop.store(false, std::memory_order_release);

    if (io_threads == 0) {
        unsigned hw = std::thread::hardware_concurrency();
        io_threads = std::clamp<std::size_t>(hw == 0 ? 4 : hw, 2, 8);
    }

    // Acceptor + per-worker kqueue/epoll event loops with round-robin socket handoff
    struct WorkerCtx {
        sys::EventPoller poller;
        std::mutex incoming_mu;
        std::vector<sys::AcceptedClient> incoming_clients;
    };
    auto worker_ctxs = std::make_shared<std::vector<std::unique_ptr<WorkerCtx>>>();
    for (std::size_t i = 0; i < io_threads; ++i) {
        worker_ctxs->push_back(std::make_unique<WorkerCtx>());
    }

    for (std::size_t wi = 0; wi < io_threads; ++wi) {
        impl_->workers.emplace_back([this, worker_ctxs, wi]() {
            auto& wctx = *(*worker_ctxs)[wi];
            std::unordered_map<int, ConnState> conns;
            std::array<sys::EventPoller::Event, 128> evs{};
            std::array<std::uint8_t, 16384> rbuf{};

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

                // Step 1: Scatter-gather writev(header + memory body) in a single syscall!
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
                        wctx.poller.add_or_modify(cs.fd, static_cast<std::uint64_t>(cs.fd), false, true);
                        return true;
                    } else {
                        return false;
                    }
                }

                // Step 2: Zero-copy sendfile if response carries a file descriptor
                while (r.sendfile_fd >= 0 && cs.body_sent < r.sendfile_length) {
                    bool wb = false;
                    auto sent = sys::sendfile_nonblocking(
                        cs.fd, r.sendfile_fd, r.sendfile_offset + cs.body_sent, r.sendfile_length - cs.body_sent, wb);
                    if (sent > 0) {
                        cs.body_sent += static_cast<std::size_t>(sent);
                    } else if (wb) {
                        wctx.poller.add_or_modify(cs.fd, static_cast<std::uint64_t>(cs.fd), false, true);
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
                if (!cs.keep_alive) return false;
                wctx.poller.add_or_modify(cs.fd, static_cast<std::uint64_t>(cs.fd), true, false);
                return true;
            };

            while (!impl_->internal_stop.load(std::memory_order_acquire)) {
                {
                    std::vector<sys::AcceptedClient> batch;
                    {
                        std::lock_guard lk(wctx.incoming_mu);
                        batch.swap(wctx.incoming_clients);
                    }
                    for (auto& ac : batch) {
                        ConnState cs;
                        cs.fd = ac.fd;
                        cs.remote_ip = std::move(ac.remote_ip);
                        cs.is_loopback = ac.is_loopback;
                        conns.emplace(ac.fd, std::move(cs));
                        wctx.poller.add_or_modify(ac.fd, static_cast<std::uint64_t>(ac.fd), true, false);
                    }
                }

                std::size_t nev = wctx.poller.wait(evs, 200);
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
                            wctx.poller.add_or_modify(cfd, static_cast<std::uint64_t>(cfd), true, still_pending);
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
                                // Decode RFC 6455 client-masked frames
                                bool fatal_ws = false;
                                while (cs.in_buf.size() - cs.in_consumed >= 2) {
                                    const std::uint8_t* p = cs.in_buf.data() + cs.in_consumed;
                                    const std::size_t rem = cs.in_buf.size() - cs.in_consumed;
                                    std::uint8_t op = p[0] & 0x0Fu;
                                    bool masked = (p[1] & 0x80u) != 0;
                                    if (!masked) { fatal_ws = true; break; } // RFC 6455 requires client masking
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
                                    if (op == 0x8) { // Close
                                        fatal_ws = true;
                                        break;
                                    } else if (op == 0x9) { // Ping -> Pong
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
                                if (fatal_ws) {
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

                    if (evs[ei].readable && !cs.has_active_resp) {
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

                    while (!cs.has_active_resp && !cs.is_websocket && (cs.in_buf.size() > cs.in_consumed)) {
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
                            if (!try_flush_http(cs)) close_conn(cfd);
                            break;
                        }

                        // Check WebSocket Upgrade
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
                                if (!try_flush_http(cs)) close_conn(cfd);
                                break;
                            }
                            Response reject_resp;
                            if (wsh->authorize && !wsh->authorize(req, reject_resp)) {
                                cs.keep_alive = false;
                                impl_->apply_security_headers(req, reject_resp);
                                cs.active_resp = std::move(reject_resp);
                                cs.resp_header_bytes = serialize_http_headers(req, cs.active_resp, false);
                                cs.has_active_resp = true;
                                if (!try_flush_http(cs)) close_conn(cfd);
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
                            cs.ws_conn = std::make_shared<SocketWsConn>(cfd, wctx.poller);
                            cs.ws_conn->enqueue_raw(std::span<const std::uint8_t>(
                                reinterpret_cast<const std::uint8_t*>(hs.data()), hs.size()));
                            cs.ws_conn->flush_pending();
                            if (wsh->on_open) {
                                try { wsh->on_open(cs.ws_conn, req); } catch (...) {}
                            }
                            break;
                        }

                        // Standard HTTP/1.1 request through pipeline
                        Response resp = impl_->dispatch(req);
                        cs.resp_header_bytes = serialize_http_headers(req, resp, cs.keep_alive);
                        if (req.method == Method::Head) {
                            // Preserve Content-Length in serialized header, strip body payload
                            if (resp.sendfile_fd >= 0) {
                                sys::close_fd(resp.sendfile_fd);
                                resp.sendfile_fd = -1;
                            }
                            resp.shared_body = {};
                            resp.owned_body.clear();
                        }
                        cs.active_resp = std::move(resp);
                        cs.has_active_resp = true;
                        if (!try_flush_http(cs)) {
                            close_conn(cfd);
                            break;
                        }
                    }
                }
            }

            std::vector<int> open_fds;
            for (const auto& [fd_key, _] : conns) open_fds.push_back(fd_key);
            for (int cfd : open_fds) close_conn(cfd);
        });
    }

    // Acceptor thread multiplexing listener_fd across workers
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
    impl_->internal_stop.store(true, std::memory_order_release);
    impl_->workers.clear(); // joins all jthreads
    if (impl_->listener_fd >= 0) {
        sys::close_fd(impl_->listener_fd);
        impl_->listener_fd = -1;
    }
}

} // namespace fsus::http
