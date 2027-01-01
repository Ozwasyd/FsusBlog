export module fsus.http.types;

import std;
import fsus.types;
import fsus.sys;
import fsus.crypto;
import fsus.aeds;
import fsus.http2.hpack;

export namespace fsus::http {

inline constexpr std::size_t kMaxHttpHeaderBytes = 32 * 1024;
inline constexpr std::size_t kMaxHttpBodyBytes = 24 * 1024 * 1024;
inline constexpr std::size_t BulkExportSendBudgetBytes = 256 * 1024 * 1024;

// Called only after the protocol has checked needed <= limit <= kMaxHttpBodyBytes.
// Grow at power-of-two boundaries, independent of fragmentation. A declaration
// can cap a reservation, but cannot request the whole body before data arrives.
[[nodiscard]] constexpr std::size_t body_reserve_target(std::size_t needed, std::size_t limit) noexcept {
    return std::min(limit, std::bit_ceil(std::max<std::size_t>(needed, 16 * 1024)));
}

inline constexpr std::string_view kStaticCspHeader = http2::hpack::StaticCspValue;
inline constexpr std::string_view kStaticHstsHeader = "max-age=31536000; includeSubDomains";

// Keep-alive parsers reuse owned strings when the next request repeats the same bytes.
inline void assign_if_changed(std::string& dst, std::string_view src) {
    if (dst.size() == src.size() &&
        (src.empty() || std::memcmp(dst.data(), src.data(), src.size()) == 0)) {
        return;
    }
    dst.assign(src.data(), src.size());
}

enum class Method : std::uint8_t {
    Get = 0,
    Head = 1,
    Post = 2,
    Put = 3,
    Delete = 4,
    Options = 5,
    Other = 6,
};

struct HeaderPair {
    std::string name;
    std::string value;
};

struct CookieOptions {
    bool http_only = true;
    bool secure = false;
    std::string_view same_site = "Strict";
    std::string_view path = "/";
    std::optional<std::int64_t> expires_unix_ms;
    std::optional<int> max_age_seconds;
};

[[nodiscard]] inline bool bulk_export_send_fits(std::size_t used, std::size_t bytes) noexcept {
    return used == 0 || (used < BulkExportSendBudgetBytes && bytes <= BulkExportSendBudgetBytes - used);
}

[[nodiscard]] inline bool dynamic_gzip_size_eligible(std::size_t bytes) noexcept {
    return bytes >= 1024 && bytes <= 4 * 1024 * 1024;
}

// Tracks encoded bytes retained by the static distribution cache, not in-flight responses.
class StaticDistCacheBudget {
public:
    explicit StaticDistCacheBudget(std::size_t limit) noexcept : limit_(limit) {}

    [[nodiscard]] std::size_t used() const noexcept {
        return used_.load(std::memory_order_relaxed);
    }

    // The caller holds the entry's shard lock. On rejection the old entry is
    // still charged; the caller can remove it explicitly.
    [[nodiscard]] bool try_replace(std::size_t previous, std::size_t next) noexcept {
        if (previous == next) return true;
        auto used = used_.load(std::memory_order_relaxed);
        for (;;) {
            if (previous > used) return false;
            const auto base = used - previous;
            if (next > limit_ - base) return false;
            if (used_.compare_exchange_weak(used, base + next, std::memory_order_relaxed)) return true;
        }
    }

    void release(std::size_t bytes) noexcept {
        if (bytes != 0) used_.fetch_sub(bytes, std::memory_order_relaxed);
    }

private:
    const std::size_t limit_;
    std::atomic<std::size_t> used_{0};
};

// Keep the producer's allocation. Byte encoders build vectors, while rendered
// text and the HTTP/1 input buffer are strings. Compute views on demand so a
// move of an inline string never leaves a pointer into its previous owner.
class OwnedBody {
    using Bytes = std::vector<std::uint8_t>;
    std::variant<Bytes, std::string> storage_;
    static void grow_data(Bytes& data, std::size_t need, std::size_t target);
    void recycle_large() noexcept;

public:
    OwnedBody() noexcept = default;
    OwnedBody(Bytes data) noexcept : storage_(std::move(data)) {}
    void adopt(std::string&& data) noexcept { storage_.emplace<std::string>(std::move(data)); }
    template<class It>
    void assign(It first, It last) {
        if (auto* v = std::get_if<Bytes>(&storage_)) v->assign(first, last);
        else storage_ = Bytes(first, last);
    }
    // Framed transports only append to a fresh or cleared binary body.
    void append_data(std::span<const std::uint8_t> part, std::size_t limit) {
        auto* vp = std::get_if<Bytes>(&storage_);
        if (!vp) [[unlikely]] vp = &storage_.emplace<Bytes>();
        auto& v = *vp;
        const auto need = v.size() + part.size();
        if (need > v.capacity()) [[unlikely]] grow_data(v, need, body_reserve_target(need, limit));
        v.insert(v.end(), part.data(), part.data() + part.size());
    }
    // Same DoS-safe rule as Http1UploadSlot::try_take: only after >= 256 KiB of real bytes
    // have already arrived and a matching wiped spare exists for the validated declared length.
    bool try_adopt_spare_upload(std::size_t declared_len, std::size_t incoming_bytes = 0) noexcept;
    static void grow_input(std::string& input, std::size_t need, std::size_t target);
    void recycle_request() noexcept {
        if (capacity() > 64 * 1024) recycle_large();
        else clear();
    }
    void clear() noexcept {
        if (auto* v = std::get_if<Bytes>(&storage_)) v->clear();
        else storage_.emplace<Bytes>();
    }
    [[nodiscard]] std::size_t capacity() const noexcept {
        if (auto* v = std::get_if<Bytes>(&storage_)) return v->capacity();
        return std::get<std::string>(storage_).capacity() + 1; // Include the terminator in byte budgets.
    }
    [[nodiscard]] std::span<const std::uint8_t> bytes() const noexcept {
        if (auto* v = std::get_if<Bytes>(&storage_)) return *v;
        return as_bytes(std::get<std::string>(storage_));
    }
    [[nodiscard]] const std::uint8_t* data() const noexcept { return bytes().data(); }
    [[nodiscard]] std::size_t size() const noexcept { return bytes().size(); }
    [[nodiscard]] bool empty() const noexcept { return bytes().empty(); }
    [[nodiscard]] auto begin() const noexcept { return bytes().begin(); }
    [[nodiscard]] auto end() const noexcept { return bytes().end(); }
    [[nodiscard]] std::uint8_t operator[](std::size_t i) const noexcept { return bytes()[i]; }
    [[nodiscard]] bool operator==(const OwnedBody& other) const noexcept {
        return std::ranges::equal(bytes(), other.bytes());
    }
};

// One per reactor. A partial HTTP/1 body may borrow an already allocated
// string ahead of normal growth. Only one such body may be parked at a time.
class Http1UploadSlot {
    int fd_ = -1;
public:
    [[nodiscard]] bool try_take(int fd, std::string& input, std::size_t limit);
    void release(int fd) noexcept { if (fd_ == fd) fd_ = -1; }
};

// Parameterized matches borrow the request path by offset so keep-alive reuse
// and Request moves cannot dangle SSO views. Percent-decoded values stay owned.
class RouteParams {
public:
    static constexpr std::uint8_t kPathSlice = 0xFF;

    struct Entry {
        std::string_view name;
        std::uint16_t off = 0;
        std::uint16_t len = 0;
        std::uint8_t decoded = kPathSlice;
    };

    void clear() noexcept {
        entries_.clear();
        decoded_.clear();
    }
    void reserve(std::size_t n) { entries_.reserve(n); }
    [[nodiscard]] std::size_t size() const noexcept { return entries_.size(); }
    [[nodiscard]] bool empty() const noexcept { return entries_.empty(); }
    [[nodiscard]] std::string_view name(std::size_t i) const noexcept { return entries_[i].name; }
    [[nodiscard]] std::string_view value(std::size_t i, std::string_view path) const noexcept {
        const auto& entry = entries_[i];
        if (entry.decoded != kPathSlice) {
            return entry.decoded < decoded_.size() ? std::string_view(decoded_[entry.decoded]) : std::string_view{};
        }
        if (entry.off > path.size() || entry.len > path.size() - entry.off) return {};
        return path.substr(entry.off, entry.len);
    }
    [[nodiscard]] std::optional<std::string_view> find(std::string_view key, std::string_view path) const noexcept {
        for (std::size_t i = 0; i < entries_.size(); ++i) {
            if (entries_[i].name == key) return value(i, path);
        }
        return std::nullopt;
    }

    void assign_path_slice(std::string_view name, std::string_view path, std::string_view value) {
        entries_.clear();
        decoded_.clear();
        push_path_slice(name, path, value);
    }
    void assign_path_slices(std::string_view path,
                            std::string_view n0, std::string_view v0,
                            std::string_view n1, std::string_view v1) {
        entries_.clear();
        decoded_.clear();
        push_path_slice(n0, path, v0);
        push_path_slice(n1, path, v1);
    }
    void assign_path_slices(std::string_view path,
                            std::string_view n0, std::string_view v0,
                            std::string_view n1, std::string_view v1,
                            std::string_view n2, std::string_view v2) {
        entries_.clear();
        decoded_.clear();
        push_path_slice(n0, path, v0);
        push_path_slice(n1, path, v1);
        push_path_slice(n2, path, v2);
    }
    void push_path_slice(std::string_view name, std::string_view path, std::string_view value) {
        if (value.empty()) {
            Entry entry;
            entry.name = name;
            entries_.push_back(entry);
            return;
        }
        if (path.size() > 65535 ||
            value.data() < path.data() ||
            value.data() + value.size() > path.data() + path.size()) {
            push_decoded(name, std::string(value));
            return;
        }
        Entry entry;
        entry.name = name;
        entry.off = static_cast<std::uint16_t>(value.data() - path.data());
        entry.len = static_cast<std::uint16_t>(value.size());
        entries_.push_back(entry);
    }
    void push_decoded(std::string_view name, std::string value) {
        Entry entry;
        entry.name = name;
        entry.decoded = static_cast<std::uint8_t>(decoded_.size());
        decoded_.push_back(std::move(value));
        entries_.push_back(entry);
    }

private:
    std::vector<Entry> entries_;
    std::vector<std::string> decoded_;
};

// Query keys and values borrow raw_query by offset. Percent-decoded or
// plus-decoded tokens stay in owned storage so a moved Request cannot dangle.
class QueryParams {
public:
    static constexpr std::uint8_t kSlice = 0xFF;

    struct Entry {
        std::uint16_t key_off = 0;
        std::uint16_t key_len = 0;
        std::uint16_t val_off = 0;
        std::uint16_t val_len = 0;
        std::uint8_t key_decoded = kSlice;
        std::uint8_t val_decoded = kSlice;
    };

    void clear() noexcept {
        entries_.clear();
        decoded_.clear();
    }
    [[nodiscard]] std::size_t size() const noexcept { return entries_.size(); }
    [[nodiscard]] bool empty() const noexcept { return entries_.empty(); }
    [[nodiscard]] std::string_view key(std::size_t i, std::string_view raw_query) const noexcept {
        return field(entries_[i].key_decoded, entries_[i].key_off, entries_[i].key_len, raw_query);
    }
    [[nodiscard]] std::string_view value(std::size_t i, std::string_view raw_query) const noexcept {
        return field(entries_[i].val_decoded, entries_[i].val_off, entries_[i].val_len, raw_query);
    }
    void push(std::string_view raw_query, std::string_view key, std::string_view value);

private:
    [[nodiscard]] std::string_view field(std::uint8_t decoded, std::uint16_t off, std::uint16_t len,
                                         std::string_view raw_query) const noexcept {
        if (decoded != kSlice) {
            return decoded < decoded_.size() ? std::string_view(decoded_[decoded]) : std::string_view{};
        }
        if (off > raw_query.size() || len > raw_query.size() - off) return {};
        return raw_query.substr(off, len);
    }

    std::vector<Entry> entries_;
    std::vector<std::string> decoded_;
};

// Cookie names and values borrow one owned copy of the Cookie header bytes.
// Quoted values and trimmed whitespace stay as slices of that copy.
class CookieParams {
public:
    struct Entry {
        std::uint16_t name_off = 0;
        std::uint16_t name_len = 0;
        std::uint16_t val_off = 0;
        std::uint16_t val_len = 0;
    };

    void clear() noexcept {
        source_.clear();
        entries_.clear();
    }
    [[nodiscard]] std::size_t size() const noexcept { return entries_.size(); }
    [[nodiscard]] bool empty() const noexcept { return entries_.empty(); }
    [[nodiscard]] std::string_view name(std::size_t i) const noexcept {
        return slice(entries_[i].name_off, entries_[i].name_len);
    }
    [[nodiscard]] std::string_view value(std::size_t i) const noexcept {
        return slice(entries_[i].val_off, entries_[i].val_len);
    }
    [[nodiscard]] std::optional<std::string_view> find(std::string_view key) const noexcept {
        for (std::size_t i = 0; i < entries_.size(); ++i) {
            if (name(i) == key) return value(i);
        }
        return std::nullopt;
    }
    [[nodiscard]] std::string_view raw() const noexcept { return source_; }
    void append_header(std::string_view raw);

private:
    [[nodiscard]] std::string_view slice(std::uint16_t off, std::uint16_t len) const noexcept {
        if (off > source_.size() || len > source_.size() - off) return {};
        return std::string_view(source_).substr(off, len);
    }

    std::string source_;
    std::vector<Entry> entries_;
};

class Request {
public:
    Method method = Method::Get;
    std::string raw_method;
    std::string scheme = "http";
    std::string host;
    std::string path;
    std::string raw_query;
    std::string remote_ip;
    std::uint32_t remote_ipv4 = 0;
    bool has_remote_ipv4 = false;
    bool peer_is_loopback = false;
    bool is_https = false;
    bool on_reactor_thread = false;
    std::stop_token bulk_export_stop;
    // Borrowed from the server only for the synchronous export handler.
    const std::atomic<std::size_t>* bulk_export_send_used = nullptr;
    bool allow_deferred_response = false; // Set only for a live worker dispatch.
    std::string trace_id;

    std::vector<HeaderPair> headers;
    QueryParams query_params;
    CookieParams cookies;
    RouteParams route_params;
    OwnedBody body;

    // All three transports cap field counts at 96. Two bytes per slot
    // retain both first-value semantics and exact multiplicity.
    static constexpr std::size_t kFastHdrSlots = 18;
    struct HeaderSlot {
        std::uint8_t first = 0;
        std::uint8_t count = 0;
    };
    std::array<HeaderSlot, kFastHdrSlots> fast_headers_{};
    bool fast_hdr_indexed_ = false;
    mutable std::int8_t accepts_gzip_cached_ = -1; // -1 = unknown, 0 = no, 1 = yes

    [[gnu::always_inline]] static constexpr bool ascii_iequals_const(std::string_view a, std::string_view b) noexcept {
        if (a.size() != b.size()) return false;
        for (std::size_t i = 0; i < a.size(); ++i) {
            unsigned char ca = static_cast<unsigned char>(a[i]);
            unsigned char cb = static_cast<unsigned char>(b[i]);
            if (ca >= 'A' && ca <= 'Z') ca = static_cast<unsigned char>(ca + ('a' - 'A'));
            if (cb >= 'A' && cb <= 'Z') cb = static_cast<unsigned char>(cb + ('a' - 'A'));
            if (ca != cb) return false;
        }
        return true;
    }

    [[gnu::always_inline]] static constexpr int classify_fast_header_slot(std::string_view name) noexcept {
        switch (name.size()) {
            case 4:
                if (ascii_iequals_const(name, "Host")) return 0;
                return -1;
            case 5:
                if (ascii_iequals_const(name, "Range")) return 1;
                return -1;
            case 6:
                if (ascii_iequals_const(name, "Cookie")) return 2;
                if (ascii_iequals_const(name, "Origin")) return 3;
                return -1;
            case 7:
                if (ascii_iequals_const(name, "Referer")) return 4;
                if (ascii_iequals_const(name, "Upgrade")) return 16;
                return -1;
            case 10:
                if (ascii_iequals_const(name, "User-Agent")) return 5;
                if (ascii_iequals_const(name, "Early-Data")) return 6;
                return -1;
            case 12:
                if (ascii_iequals_const(name, "Content-Type")) return 7;
                return -1;
            case 13:
                if (ascii_iequals_const(name, "If-None-Match")) return 8;
                if (ascii_iequals_const(name, "Authorization")) return 9;
                return -1;
            case 14:
                if (ascii_iequals_const(name, "Content-Length")) return 10;
                if (ascii_iequals_const(name, "Sec-Fetch-Site")) return 17;
                return -1;
            case 15:
                if (ascii_iequals_const(name, "Accept-Encoding")) return 11;
                if (ascii_iequals_const(name, "Accept-Language")) return 12;
                if (ascii_iequals_const(name, "X-Forwarded-For")) return 13;
                return -1;
            case 17:
                if (ascii_iequals_const(name, "X-Forwarded-Proto")) return 14;
                return -1;
            case 25:
                if (ascii_iequals_const(name, "X-Fsus-Client-Mutation-Id")) return 15;
                return -1;
            default:
                return -1;
        }
    }

    void index_header_slot(std::string_view name, std::size_t idx) noexcept;
    void set_fast_header_slot(std::size_t slot, std::size_t idx) noexcept {
        if (idx >= 255) { fast_hdr_indexed_ = false; return; }
        if (slot >= kFastHdrSlots) return;
        auto& entry = fast_headers_[slot];
        if (entry.count++ == 0) {
            entry.first = static_cast<std::uint8_t>(idx);
            if (slot == 11) accepts_gzip_cached_ = -1;
        }
    }
    void set_accepts_gzip_cached(bool v) noexcept { accepts_gzip_cached_ = v ? 1 : 0; }
    void add_header(std::string&& name, std::string&& value);
    void add_header_sv(std::string_view name, std::string_view value);
    void mark_headers_indexed() noexcept { fast_hdr_indexed_ = headers.size() <= 255; }
    [[nodiscard]] bool headers_indexed() const noexcept { return fast_hdr_indexed_; }

    [[nodiscard]] std::optional<std::string_view> header_slow(std::string_view name) const noexcept;
    [[nodiscard]] std::optional<std::string_view> header_indexed(std::string_view name) const noexcept;
    template <std::size_t N>
    [[nodiscard]] [[gnu::always_inline]] std::optional<std::string_view> header(const char (&lit)[N]) const noexcept {
        if constexpr (N >= 5 && N <= 26) {
            if (fast_hdr_indexed_) [[likely]] {
                const int slot = classify_fast_header_slot(std::string_view(lit, N - 1));
                if (slot >= 0) {
                    const auto entry = fast_headers_[static_cast<std::size_t>(slot)];
                    if (entry.count && entry.first < headers.size()) return headers[entry.first].value;
                    return std::nullopt;
                }
            }
        }
        return header_slow(std::string_view(lit, N - 1));
    }
    [[nodiscard]] std::optional<std::string_view> header(std::string_view name) const noexcept {
        return header_indexed(name);
    }
    [[nodiscard]] bool accepts_gzip() const noexcept;
    struct HeaderMatch {
        std::string_view first;
        std::size_t count = 0;
    };
    [[nodiscard]] HeaderMatch match_header_slow(std::string_view name) const noexcept;
    [[nodiscard]] HeaderMatch match_header_indexed(std::string_view name) const noexcept;
    template <std::size_t N>
    [[nodiscard]] [[gnu::always_inline]] HeaderMatch match_header(const char (&lit)[N]) const noexcept {
        if constexpr (N >= 5 && N <= 26) {
            if (fast_hdr_indexed_) [[likely]] {
                const int slot = classify_fast_header_slot(std::string_view(lit, N - 1));
                if (slot >= 0) {
                    const auto entry = fast_headers_[static_cast<std::size_t>(slot)];
                    if (entry.count && entry.first < headers.size()) return {headers[entry.first].value, entry.count};
                    return {};
                }
            }
        }
        return match_header_slow(std::string_view(lit, N - 1));
    }
    [[nodiscard]] HeaderMatch match_header(std::string_view name) const noexcept {
        return match_header_indexed(name);
    }
    template <std::size_t N>
    [[nodiscard]] [[gnu::always_inline]] std::size_t header_count(const char (&lit)[N]) const noexcept {
        if constexpr (N >= 5 && N <= 26) {
            if (fast_hdr_indexed_) [[likely]] {
                const int slot = classify_fast_header_slot(std::string_view(lit, N - 1));
                if (slot >= 0) {
                    const auto entry = fast_headers_[static_cast<std::size_t>(slot)];
                    return (entry.count && entry.first < headers.size()) ? entry.count : 0;
                }
            }
        }
        return match_header_slow(std::string_view(lit, N - 1)).count;
    }
    [[nodiscard]] std::size_t header_count(std::string_view name) const noexcept { return match_header_indexed(name).count; }
    [[nodiscard]] std::optional<std::string_view> cookie(std::string_view name) const noexcept;
    [[nodiscard]] std::optional<std::string_view> route_param(std::string_view name) const noexcept;
    [[nodiscard]] std::optional<std::int32_t> route_i32(std::string_view name) const;

    [[nodiscard]] std::optional<std::string_view> query_bounded(std::string_view name, std::size_t max_chars) const;
    [[nodiscard]] std::optional<std::string_view> read_list_cursor() const;
    [[nodiscard]] std::optional<std::string_view> read_search_cursor() const;
    [[nodiscard]] std::span<const std::uint8_t> require_aeds_body(std::size_t max_bytes) const;

    void reset_for_reuse() noexcept {
        reset_non_headers_for_reuse(false);
        headers.clear();
    }

    void reset_non_headers_for_reuse(bool preserve_route_params = false) noexcept {
        method = Method::Get;
        raw_method.clear();
        scheme.assign("http");
        host.clear();
        path.clear();
        raw_query.clear();
        remote_ip.clear();
        remote_ipv4 = 0;
        has_remote_ipv4 = false;
        peer_is_loopback = false;
        is_https = false;
        on_reactor_thread = false;
        bulk_export_stop = {};
        bulk_export_send_used = nullptr;
        allow_deferred_response = false;
        trace_id.clear();
        query_params.clear();
        cookies.clear();
        if (!preserve_route_params) route_params.clear();
        body.recycle_request();
        fast_headers_.fill({});
        fast_hdr_indexed_ = false;
        accepts_gzip_cached_ = -1;
    }

    // HTTP/1.1 keep-alive reuses the connection Request. Preserve owned parse
    // strings, cookies, and query maps so the next request can skip copies and
    // reparsing when the bytes are unchanged. The parser assigns scheme from
    // the connection transport after this reset and drops leftover cookies or
    // query maps when those fields are missing or different.
    void reset_http1_parse_for_reuse() noexcept {
        reset_framed_parse_for_reuse(true);
    }

    // HTTP/2 and HTTP/3 stream slots reuse the same Request. Keep path, host,
    // scheme, method, peer strings, cookies, and query maps so a repeated
    // field can skip the copy and reparse. prepare_framed_request drops
    // leftover cookies or query maps when those fields are missing or different.
    void reset_framed_parse_for_reuse(bool preserve_cookies_and_query = false) noexcept {
        method = Method::Get;
        remote_ipv4 = 0;
        has_remote_ipv4 = false;
        peer_is_loopback = false;
        is_https = false;
        on_reactor_thread = false;
        bulk_export_stop = {};
        bulk_export_send_used = nullptr;
        allow_deferred_response = false;
        trace_id.clear();
        if (!preserve_cookies_and_query) {
            query_params.clear();
            cookies.clear();
        }
        body.recycle_request();
        fast_headers_.fill({});
        fast_hdr_indexed_ = false;
        accepts_gzip_cached_ = -1;
    }
};

enum class H2RequestStatus : std::uint8_t { Ok, Malformed, Unsupported, BodyTooLarge };

// Converts decoded HTTP/2 fields for a cleartext origin. Moves regular fields
// on success. The caller sets peer metadata and verifies the body length before
// dispatching an open stream; this function does not dispatch or trust a scheme.
[[nodiscard]] H2RequestStatus prepare_h2c_request(
    std::span<http2::hpack::Header> fields, bool end_stream, Request& request,
    std::optional<std::size_t>& content_length);

// Converts decoded HTTP/3 QPACK fields for a native TLS 1.3 QUIC origin.
// Enforces :scheme == "https" fail-closed and sets request.is_https = true.
[[nodiscard]] H2RequestStatus prepare_h3_request(
    std::span<http2::hpack::Header> fields, bool end_stream, Request& request,
    std::optional<std::size_t>& content_length);

enum class WorkerLane : std::uint8_t { None, General, ColdArticle, BulkExport };

// One bounded pread window. Only the owning reactor may consume bytes, after
// the worker publishes completion. A cancelled read can finish without a socket.
struct FileRead {
    // The reactor only signals cancellation. No callbacks or separate stop state
    // are needed since the worker already pins the read until completion.
    struct Cancellation {
        void request_stop() noexcept { stopped.store(true, std::memory_order_relaxed); }
        [[nodiscard]] bool stop_requested() const noexcept { return stopped.load(std::memory_order_relaxed); }
    private:
        std::atomic<bool> stopped{false};
    } cancel;
    std::unique_ptr<std::uint8_t[]> bytes;
    std::size_t length = 0;
    std::size_t received = 0;
};

class Response {
public:
    Response() noexcept = default;
    ~Response() noexcept = default;
    Response(Response&& other) noexcept;
    Response& operator=(Response&& other) noexcept;
    Response(const Response& other);
    Response& operator=(const Response& other);

    int status = 200;

    using ContentTypeKind = http2::hpack::KnownContentType;

private:
    static constexpr auto& kFixedContentTypes = http2::hpack::kKnownContentTypes;

    ContentTypeKind content_type_kind_ = ContentTypeKind::Aeds;

public:
    [[nodiscard]] ContentTypeKind content_type_kind() const noexcept {
        return content_type_kind_;
    }

    [[nodiscard]] std::string_view content_type() const noexcept {
        if (content_type_kind_ == ContentTypeKind::Custom) [[unlikely]] {
            return cold_ ? std::string_view(cold_->custom_content_type) : std::string_view{};
        }
        return kFixedContentTypes[static_cast<std::size_t>(content_type_kind_)];
    }

    void set_content_type_kind(ContentTypeKind kind) noexcept {
        if (kind != ContentTypeKind::Custom) {
            content_type_kind_ = kind;
            if (cold_) [[unlikely]] cold_->custom_content_type.clear();
        }
    }

    void set_content_type(std::string_view type) {
        if (type.empty()) {
            content_type_kind_ = ContentTypeKind::Custom;
            if (cold_) [[unlikely]] cold_->custom_content_type.clear();
            return;
        }
        const auto fixed = std::ranges::find(kFixedContentTypes, type);
        if (fixed == kFixedContentTypes.end()) {
            ensure_cold().custom_content_type.assign(type);
            content_type_kind_ = ContentTypeKind::Custom;
        } else {
            if (cold_) [[unlikely]] cold_->custom_content_type.clear();
            content_type_kind_ = static_cast<ContentTypeKind>(fixed - kFixedContentTypes.begin());
        }
    }

    enum class FastHeaderId : std::uint8_t {
        CacheControl = 0,
        ContentEncoding = 1,
        Vary = 2,
        ETag = 3,
        SearchIndexGeneration = 4,
        PublicArticleMediaPresent = 5,
        SearchTotal = 6,
        SearchIndexPages = 7,
        RetryAfter = 8,
        Pragma = 9,
        XRobotsTag = 10,
        Incremental = 11,
        ContentLanguage = 12,
        Location = 13,
        PrivateMediaResumable = 14,
        PrivateMediaWebp = 15,
        SearchCorpusDigest = 16,
        SearchCorpusTargetDigest = 17,
        SearchCorpusDelta = 18,
        ReferrerPolicy = 19,
        Count = 20,
    };

    static constexpr std::size_t kInlineFastHeaders = 8;
    static constexpr std::size_t kInlineFastHeaderMaxVal = 48;
    static constexpr std::size_t kInlineEtagMaxVal = 104;
    static constexpr std::size_t kInlineDigestMaxVal = 96;

    [[nodiscard]] static constexpr bool is_digest_header(FastHeaderId id) noexcept {
        return id == FastHeaderId::SearchCorpusDigest || id == FastHeaderId::SearchCorpusTargetDigest;
    }

    struct FastHeaderSlot {
        FastHeaderId id;
        std::uint8_t len;
        char val[kInlineFastHeaderMaxVal];
        [[nodiscard]] std::string_view value() const noexcept { return {val, len}; }
    };

    [[nodiscard]] static constexpr std::string_view fast_header_name(FastHeaderId id) noexcept {
        switch (id) {
            case FastHeaderId::CacheControl: return "Cache-Control";
            case FastHeaderId::ContentEncoding: return "Content-Encoding";
            case FastHeaderId::Vary: return "Vary";
            case FastHeaderId::ETag: return "ETag";
            case FastHeaderId::SearchIndexGeneration: return wire::headers::SearchIndexGeneration;
            case FastHeaderId::PublicArticleMediaPresent: return wire::headers::PublicArticleMediaPresent;
            case FastHeaderId::SearchTotal: return wire::headers::SearchTotal;
            case FastHeaderId::SearchIndexPages: return wire::headers::SearchIndexPages;
            case FastHeaderId::RetryAfter: return "Retry-After";
            case FastHeaderId::Pragma: return "Pragma";
            case FastHeaderId::XRobotsTag: return "X-Robots-Tag";
            case FastHeaderId::Incremental: return "Incremental";
            case FastHeaderId::ContentLanguage: return "Content-Language";
            case FastHeaderId::Location: return "Location";
            case FastHeaderId::PrivateMediaResumable: return wire::headers::PrivateMediaResumable;
            case FastHeaderId::PrivateMediaWebp: return wire::headers::PrivateMediaWebp;
            case FastHeaderId::SearchCorpusDigest: return wire::headers::SearchCorpusDigest;
            case FastHeaderId::SearchCorpusTargetDigest: return wire::headers::SearchCorpusTargetDigest;
            case FastHeaderId::SearchCorpusDelta: return "X-Fsus-Search-Corpus-Delta";
            case FastHeaderId::ReferrerPolicy: return "Referrer-Policy";
            default: return {};
        }
    }

    [[nodiscard]] static constexpr std::string_view fast_header_lower_name(FastHeaderId id) noexcept {
        switch (id) {
            case FastHeaderId::CacheControl: return "cache-control";
            case FastHeaderId::ContentEncoding: return "content-encoding";
            case FastHeaderId::Vary: return "vary";
            case FastHeaderId::ETag: return "etag";
            case FastHeaderId::SearchIndexGeneration: return "x-fsus-search-index-generation";
            case FastHeaderId::PublicArticleMediaPresent: return "x-fsus-public-article-media";
            case FastHeaderId::SearchTotal: return "x-fsus-search-total";
            case FastHeaderId::SearchIndexPages: return "x-fsus-search-index-pages";
            case FastHeaderId::RetryAfter: return "retry-after";
            case FastHeaderId::Pragma: return "pragma";
            case FastHeaderId::XRobotsTag: return "x-robots-tag";
            case FastHeaderId::Incremental: return "incremental";
            case FastHeaderId::ContentLanguage: return "content-language";
            case FastHeaderId::Location: return "location";
            case FastHeaderId::PrivateMediaResumable: return "x-fsus-private-media-resumable";
            case FastHeaderId::PrivateMediaWebp: return "x-fsus-private-media-webp";
            case FastHeaderId::SearchCorpusDigest: return "x-fsus-search-corpus-digest";
            case FastHeaderId::SearchCorpusTargetDigest: return "x-fsus-search-corpus-target-digest";
            case FastHeaderId::SearchCorpusDelta: return "x-fsus-search-corpus-delta";
            case FastHeaderId::ReferrerPolicy: return "referrer-policy";
            default: return {};
        }
    }

    [[nodiscard]] static constexpr std::string_view fast_header_h1_prefix(FastHeaderId id) noexcept {
        switch (id) {
            case FastHeaderId::CacheControl: return "Cache-Control: ";
            case FastHeaderId::ContentEncoding: return "Content-Encoding: ";
            case FastHeaderId::Vary: return "Vary: ";
            case FastHeaderId::ETag: return "ETag: ";
            case FastHeaderId::SearchIndexGeneration: return "X-Fsus-Search-Index-Generation: ";
            case FastHeaderId::PublicArticleMediaPresent: return "X-Fsus-Public-Article-Media: ";
            case FastHeaderId::SearchTotal: return "X-Fsus-Search-Total: ";
            case FastHeaderId::SearchIndexPages: return "X-Fsus-Search-Index-Pages: ";
            case FastHeaderId::RetryAfter: return "Retry-After: ";
            case FastHeaderId::Pragma: return "Pragma: ";
            case FastHeaderId::XRobotsTag: return "X-Robots-Tag: ";
            case FastHeaderId::Incremental: return "Incremental: ";
            case FastHeaderId::ContentLanguage: return "Content-Language: ";
            case FastHeaderId::Location: return "Location: ";
            case FastHeaderId::PrivateMediaResumable: return "X-Fsus-Private-Media-Resumable: ";
            case FastHeaderId::PrivateMediaWebp: return "X-Fsus-Private-Media-WebP: ";
            case FastHeaderId::SearchCorpusDigest: return "X-Fsus-Search-Corpus-Digest: ";
            case FastHeaderId::SearchCorpusTargetDigest: return "X-Fsus-Search-Corpus-Target-Digest: ";
            case FastHeaderId::SearchCorpusDelta: return "X-Fsus-Search-Corpus-Delta: ";
            case FastHeaderId::ReferrerPolicy: return "Referrer-Policy: ";
            default: return {};
        }
    }

    // Leave fast_headers_, etag_inline_, and digest_inline_ uninitialized on construction: only populated lengths are read.
    // etag_inline_ holds up to 104 B (covering 66 B quoted SHA-256 and 98 B quoted SHA-384 ETags)
    // without spilling into Response::headers or consuming any of the 8 FastHeaderSlots.
    // digest_inline_ holds a 64 B SHA-256 or 96 B SHA-384 lowercase hex corpus digest.
    std::array<FastHeaderSlot, kInlineFastHeaders> fast_headers_;
    std::uint8_t fast_header_count_ = 0;
    std::uint32_t fast_header_mask_ = 0;
    char etag_inline_[kInlineEtagMaxVal];
    std::uint8_t etag_inline_len_ = 0;
    char digest_inline_[kInlineDigestMaxVal];
    std::uint8_t digest_inline_len_ = 0;
    FastHeaderId digest_inline_id_ = FastHeaderId::SearchCorpusDigest;

    [[nodiscard]] std::span<const FastHeaderSlot> fast_headers() const noexcept {
        return {fast_headers_.data(), fast_header_count_};
    }
    [[nodiscard]] std::string_view fast_etag() const noexcept {
        return {etag_inline_, etag_inline_len_};
    }
    [[nodiscard]] std::string_view fast_digest() const noexcept {
        return {digest_inline_, digest_inline_len_};
    }
    [[nodiscard]] FastHeaderId fast_digest_id() const noexcept {
        return digest_inline_id_;
    }
    [[nodiscard]] bool has_fast_content_encoding() const noexcept {
        return (fast_header_mask_ & (1u << static_cast<unsigned>(FastHeaderId::ContentEncoding))) != 0;
    }
    [[nodiscard]] bool has_fast_header(FastHeaderId id) const noexcept {
        return (fast_header_mask_ & (1u << static_cast<unsigned>(id))) != 0;
    }
    [[nodiscard]] std::optional<std::string_view> header(std::string_view name) const noexcept;

    std::vector<HeaderPair> headers;

    std::shared_ptr<const void> lifetime_guard;
    RcuBorrowPin rcu_pin;
    std::span<const std::uint8_t> shared_body{};
    std::span<const std::uint8_t> precompressed_gzip_body{};
    OwnedBody owned_body;
    bool allow_dynamic_gzip = false;
    WorkerLane worker_lane = WorkerLane::None;
    bool use_static_security_headers = false;

    void materialize_lifetime_guard() noexcept {
        if (rcu_pin) {
            if (!lifetime_guard) {
                lifetime_guard = rcu_pin.upgrade_and_release();
            } else {
                rcu_pin.release();
            }
        }
    }

    using DeferredReply = std::function<void(Response, std::exception_ptr)>;
    using DeferredRegistration = std::function<void(DeferredReply)>;

    // The registration parks without a worker; resume posts the ready
    // continuation to the original server's general executor.
    using DeferredWork = std::function<Response()>;
    using DeferredResume = std::function<void(DeferredWork)>;
    using DeferredPost = std::function<bool(std::function<void()>)>;
    using DeferredWorkRegistration = std::function<void(const Request&, std::stop_token, DeferredResume, DeferredPost)>;

    // Cold optional state (custom media type, async deferred continuations, kernel sendfile).
    // Kept out-of-line behind one pointer so 99.9% of hot in-memory responses skip constructing,
    // moving, and destroying std::string, 2x shared_ptr, FileFd, and 48B std::function.
    struct ColdExt {
        std::string custom_content_type;
        std::shared_ptr<const DeferredRegistration> deferred_registration;
        std::shared_ptr<const DeferredWorkRegistration> deferred_work;
        // When true, deferred_work::resume completes inline without re-bouncing onto general_work
        // (for non-blocking CPU-only completions such as PgQueryScheduler row framing).
        bool deferred_resume_inline = false;
        // Opt in only for bounded, nonblocking submissions. The callback runs
        // under the server lifetime gate on the thread calling post().
        bool deferred_post_inline = false;
        // A queued response owns its descriptor. Moving transfers ownership and
        // copying duplicates a live descriptor without reopening a pathname.
        sys::FileFd sendfile_fd;
        std::uint64_t sendfile_offset = 0;
        std::size_t sendfile_length = 0;
        std::size_t sendfile_burst_bytes = 0;
        std::size_t sendfile_pace_bytes_per_sec = 0;
        std::function<bool()> sendfile_still_valid;
    };

private:
    std::unique_ptr<ColdExt> cold_;

public:
    [[nodiscard]] bool is_deferred() const noexcept {
        return cold_ && (cold_->deferred_registration || cold_->deferred_work);
    }
    [[nodiscard]] bool has_sendfile() const noexcept {
        return cold_ && cold_->sendfile_fd.valid();
    }
    [[nodiscard]] std::size_t sendfile_length() const noexcept {
        return cold_ ? cold_->sendfile_length : 0;
    }
    [[nodiscard]] ColdExt* cold() noexcept { return cold_.get(); }
    [[nodiscard]] const ColdExt* cold() const noexcept { return cold_.get(); }
    [[nodiscard]] ColdExt& ensure_cold() {
        if (!cold_) cold_ = std::make_unique<ColdExt>();
        return *cold_;
    }
    void close_sendfile() noexcept {
        if (cold_ && cold_->sendfile_fd.valid()) cold_->sendfile_fd.close();
    }

    void set_header(std::string_view name, std::string_view value);
    void set_fast_header(FastHeaderId id, std::string_view value);
    void remove_header(std::string_view name);
    void add_set_cookie(std::string_view name, std::string_view value, const CookieOptions& opts);
    void clear_cookie(std::string_view name, bool secure);
    void set_no_store();

    static Response defer_to_work_pool(WorkerLane lane = WorkerLane::General) noexcept {
        Response r;
        r.worker_lane = lane;
        return r;
    }

    static Response aeds_owned(std::vector<std::uint8_t> frame, int status_code = 200);
    static Response aeds_shared(std::shared_ptr<const void> guard, std::span<const std::uint8_t> frame, int status_code = 200);
    static Response aeds_shared_pinned(RcuBorrowPin pin, std::span<const std::uint8_t> frame, int status_code = 200);
    static Response aeds_shared_gz(std::shared_ptr<const void> guard, std::span<const std::uint8_t> frame, std::span<const std::uint8_t> gzip_frame, int status_code = 200);
    static Response aeds_shared_gz_pinned(RcuBorrowPin pin, std::span<const std::uint8_t> frame, std::span<const std::uint8_t> gzip_frame, int status_code = 200);
    static Response aeds_empty_success();
    static Response aeds_error(int status_code, std::string_view message, std::string_view details, std::string_view trace_id);
    static Response text(std::string body_text, int status_code = 200, std::string_view media_type = "text/plain; charset=utf-8");
    static Response html_shared(std::shared_ptr<const void> guard, std::span<const std::uint8_t> html_utf8, int status_code = 200);
    static Response html_shared_pinned(RcuBorrowPin pin, std::span<const std::uint8_t> html_utf8, int status_code = 200);
    static Response html_shared_gz(std::shared_ptr<const void> guard, std::span<const std::uint8_t> html_utf8, std::span<const std::uint8_t> gzip_html, int status_code = 200);
    static Response html_shared_gz_pinned(RcuBorrowPin pin, std::span<const std::uint8_t> html_utf8, std::span<const std::uint8_t> gzip_html, int status_code = 200);
    static Response bytes_owned(OwnedBody data, std::string_view media_type, int status_code = 200);
};

class WebSocketConnection {
public:
    virtual ~WebSocketConnection() = default;
    virtual bool send_binary(std::span<const std::uint8_t> payload) = 0;
    virtual bool send_text(std::string_view payload) = 0;
    // Zero-copy shared pre-framed RFC 6455 fanout (fuses V1 SharedNotificationStreamFrame)
    virtual bool send_preframed(std::shared_ptr<const std::vector<std::uint8_t>> shared_frame) = 0;
    virtual void close(std::uint16_t code = 1000, std::string_view reason = {}) = 0;
    [[nodiscard]] virtual bool is_open() const noexcept = 0;

    [[nodiscard]] static std::shared_ptr<const std::vector<std::uint8_t>> encode_binary_frame(std::span<const std::uint8_t> payload);
};

struct WebSocketHandler {
    std::function<bool(const Request&, Response& reject_resp)> authorize;
    std::function<void(std::shared_ptr<WebSocketConnection>, const Request&)> on_open;
    std::function<void(std::shared_ptr<WebSocketConnection>, std::span<const std::uint8_t>, bool is_binary)> on_message;
    std::function<void(std::shared_ptr<WebSocketConnection>)> on_close;
};

class ImmediateConcurrencyLimiter {
public:
    explicit ImmediateConcurrencyLimiter(int permits) noexcept : limit_(permits) {}

    class Permit {
    public:
        Permit() noexcept = default;
        explicit Permit(ImmediateConcurrencyLimiter* owner) noexcept : owner_(owner) {}
        ~Permit() {
            if (owner_) owner_->active_.fetch_sub(1, std::memory_order_release);
        }
        Permit(const Permit&) = delete;
        Permit& operator=(const Permit&) = delete;
        Permit(Permit&& other) noexcept : owner_(std::exchange(other.owner_, nullptr)) {}
        [[nodiscard]] explicit operator bool() const noexcept { return owner_ != nullptr; }
    private:
        ImmediateConcurrencyLimiter* owner_ = nullptr;
    };

    [[nodiscard]] Permit try_acquire() noexcept {
        int cur = active_.load(std::memory_order_relaxed);
        while (cur < limit_) {
            if (active_.compare_exchange_weak(cur, cur + 1, std::memory_order_acquire, std::memory_order_relaxed)) {
                return Permit(this);
            }
        }
        return Permit{};
    }

    [[nodiscard]] int limit() const noexcept { return limit_; }
    [[nodiscard]] int active_approx() const noexcept { return active_.load(std::memory_order_relaxed); }

private:
    int limit_;
    alignas(kCacheLine) std::atomic<int> active_{0};
};

// Keep the admission lease in the cold owner rather than changing the layout
// of the hot object. A charged slot survives construction, move and destruction.
template <typename T>
class AdmittedPayload {
public:
    template <typename... Args>
    explicit AdmittedPayload(ImmediateConcurrencyLimiter::Permit permit, Args&&... args)
        : permit_(std::move(permit)), payload_(std::make_unique<T>(std::forward<Args>(args)...)) {}
    AdmittedPayload(const AdmittedPayload&) = delete;
    AdmittedPayload& operator=(const AdmittedPayload&) = delete;
    AdmittedPayload(AdmittedPayload&&) noexcept = default;
    AdmittedPayload& operator=(AdmittedPayload&& other) noexcept {
        if (this != &other) {
            // Delete the old payload while its slot is still charged. Then
            // replace that slot without releasing the incoming payload's slot.
            payload_.reset();
            permit_.reset();
            if (other.permit_) permit_.emplace(std::move(*other.permit_));
            other.permit_.reset();
            payload_ = std::move(other.payload_);
        }
        return *this;
    }
    [[nodiscard]] T* get() const noexcept { return payload_.get(); }
    [[nodiscard]] T* operator->() const noexcept { return get(); }

private:
    // Reverse destruction order: full payload destruction precedes release.
    std::optional<ImmediateConcurrencyLimiter::Permit> permit_;
    std::unique_ptr<T> payload_;
};

// An admission permit covers the entire lifetime of each pending item, including
// construction, a producer interrupted before publication, and the consumer callback.
template <typename T>
class BoundedHandoffQueue {
    struct Entry {
        ImmediateConcurrencyLimiter::Permit permit;
        T payload;

        template <typename... Args>
        explicit Entry(ImmediateConcurrencyLimiter::Permit slot, Args&&... args)
            : permit(std::move(slot)), payload(std::forward<Args>(args)...) {}
    };

public:
    explicit BoundedHandoffQueue(int capacity) : slots_(capacity) {}
    BoundedHandoffQueue(const BoundedHandoffQueue&) = delete;
    BoundedHandoffQueue& operator=(const BoundedHandoffQueue&) = delete;

    template <typename... Args>
    bool try_emplace(Args&&... args) {
        auto permit = slots_.try_acquire();
        if (!permit) return false;
        queue_.emplace(std::move(permit), std::forward<Args>(args)...);
        return true;
    }

    [[nodiscard]] bool has_ready() const noexcept { return queue_.has_ready(); }
    [[nodiscard]] int active_approx() const noexcept { return slots_.active_approx(); }

    template <typename Fn>
    std::size_t try_drain_bounded(std::size_t limit, Fn&& fn) {
        return queue_.try_drain_bounded(limit, [&](Entry& entry) { fn(entry.payload); });
    }

    template <typename Fn>
    std::size_t drain(Fn&& fn) {
        return queue_.drain([&](Entry& entry) { fn(entry.payload); });
    }

private:
    // The queue is destroyed first, so all permits still have a live owner.
    ImmediateConcurrencyLimiter slots_;
    LockFreeMpscQueue<Entry> queue_;
};

enum class RatePolicy : std::uint8_t {
    None = 0,
    Query = 1,
    Command = 2,
    PdfExport = 3,
    PublicMedia = 4,
};

struct RouteMetadata {
    RatePolicy rate_policy = RatePolicy::None;
    bool admin_only_origin = false;
    bool private_media_hide_errors = false;
    // Pure in-memory zero-DB snapshot routes execute inline on the kqueue/epoll reactor (zero thread-hop);
    // all DB/disk/mutation/export routes execute on the dedicated bounded Work Thread Pool.
    bool nonblocking_fast_path = false;
    bool cancellable_deferred = false;
    // Verified non-throwing reactor fast path: returns HTTP/AEDS errors directly instead of throwing exceptions,
    // allowing invoke_and_finish() to bypass try/catch landing pads and eliminate unwind-mutex DoS vectors.
    bool noexcept_fast_path = false;
};

using RouteHandler = std::function<Response(const Request&)>;

class Router {
public:
    Router();
    ~Router();

    void add(Method method, std::string_view pattern, RouteHandler handler, RouteMetadata meta = {});
    void add_methods(std::span<const Method> methods, std::string_view pattern, RouteHandler handler, RouteMetadata meta = {});
    void add_websocket(std::string_view exact_path, WebSocketHandler ws_handler, bool admin_only_origin = false);
    void add_static_get(std::string_view exact_path, RouteHandler handler);
    void set_fallback(RouteHandler fallback_handler, RouteMetadata meta = {});

    struct AllowedMethods {
        std::array<Method, 7> data_{};
        std::uint8_t count_ = 0;

        [[nodiscard]] constexpr std::size_t size() const noexcept { return count_; }
        [[nodiscard]] constexpr bool empty() const noexcept { return count_ == 0; }
        [[nodiscard]] constexpr Method operator[](std::size_t i) const noexcept { return data_[i]; }
        constexpr void push_back(Method m) noexcept {
            if (count_ < data_.size()) data_[count_++] = m;
        }
        [[nodiscard]] constexpr const Method* begin() const noexcept { return data_.data(); }
        [[nodiscard]] constexpr const Method* end() const noexcept { return data_.data() + count_; }
    };

    struct MatchResult {
        const RouteHandler* handler = nullptr;
        RouteMetadata meta{};
        bool path_matched_other_method = false;
        AllowedMethods allowed_methods{};
    };
    static_assert(std::is_trivially_copyable_v<MatchResult>);

    [[nodiscard]] MatchResult match(Method method, std::string_view path, RouteParams& out_params) const;
    [[nodiscard]] bool is_nonblocking_fast_path(Method method, std::string_view path) const noexcept;
    [[nodiscard]] const WebSocketHandler* match_websocket(std::string_view path, bool& out_admin_only) const noexcept;

private:
    struct Node;
    struct CompiledWsRoute;
    std::unique_ptr<Node> root_;
    std::vector<CompiledWsRoute> ws_routes_;
    RouteHandler fallback_;
    RouteMetadata fallback_meta_{};
};

enum class ServerPressureLevel : std::uint8_t {
    Normal = 0,
    Elevated = 1,
    High = 2,
};

struct HttpServerStats {
    std::uint64_t requests_total = 0;
    std::uint64_t fast_path_inline_total = 0;
    std::uint64_t fast_path_deferred_total = 0;
    std::uint64_t worker_pool_total = 0;
    std::uint64_t gzip_responses_total = 0;
    std::uint64_t rate_limited_total = 0;
    std::uint64_t slow_clients_evicted_total = 0;
    std::uint64_t h2_connections_total = 0;
    std::uint64_t h2_streams_total = 0;
    std::uint64_t h2_bdp_window_grows_total = 0;
    std::uint64_t h2_settings_adjustments_total = 0;
    std::uint64_t h3_connections_total = 0;
    std::uint64_t h3_streams_total = 0;
    std::uint64_t h3_packets_in_total = 0;
    std::uint64_t h3_packets_out_total = 0;
    std::uint64_t h3_bdp_window_grows_total = 0;
    std::uint64_t static_cache_reads_total = 0;
    std::uint64_t static_cache_hashes_total = 0;
    std::uint64_t static_cache_gzips_total = 0;
    std::uint64_t static_cache_map_copies_total = 0;
    std::uint64_t static_cache_rcu_publications_total = 0;
    std::uint64_t static_cache_admission_rejections_total = 0;
    std::uint64_t static_cache_coalesced_waits_total = 0;
    std::uint64_t static_cache_stale_drops_total = 0;
    ServerPressureLevel pressure_level = ServerPressureLevel::Normal;
    // Native diagnostics only; no persisted or HTTP wire format changes.
    std::uint64_t h3_udp_shards = 0;
    std::uint64_t h3_active_peers = 0;
    std::uint64_t h3_forwarded_packets_total = 0;
    std::uint64_t h3_forwarding_admission_drops_total = 0;
};

struct RequestPipelineConfig {
    std::function<bool()> lease_is_current;
    // Optional fast-path pointer to InstanceLease::valid_until_ns_ (avoids std::function + extra monotonic_ns() per request).
    const std::atomic<std::int64_t>* lease_valid_until_ns = nullptr;
    bool trust_loopback_proxy = false;
    bool public_media_enabled = false;
    bool has_publication_proofs = false;
    std::optional<std::string> public_origin_scheme;
    std::optional<std::string> public_origin_authority;
    bool admin_enabled = true;
    bool enable_http2 = true;
    bool enable_http3 = false;
    bool enable_tcp_tls = false;
    bool tls_pq_only = false;
    std::uint16_t http3_port = 0;
    // Explicit Linux UDP sharding; independent of the ordinary TCP I/O thread count.
    std::size_t http3_reactors = 1;
    std::shared_ptr<const crypto::TlsIdentity> tls_identity;
    bool advertise_alt_svc = true;
    bool adaptive_transport = true;
    int reactor_affinity = -1;
    int busy_poll_us = -1;
    // -1 auto, 0 off, 1 on. Auto attaches Linux kTLS TLS_TX after the userspace handshake.
    int ktls_tx = -1;
    // -1 auto, 0 off, 1 on. Auto enables Linux MSG_ZEROCOPY when SO_ZEROCOPY succeeds.
    int msg_zerocopy = -1;
    std::uint32_t h2_max_concurrent_streams = 64;
    std::string web_dist_dir;
    std::size_t static_dist_cache_max_bytes = 64 * 1024 * 1024;
    std::size_t static_dist_inflight_max_keys = 64;
    std::size_t static_dist_inflight_max_waiters = 256;
    std::size_t static_dist_inflight_max_bytes = 32 * 1024 * 1024;
    std::function<void(std::string_view rel, std::uint64_t ino, std::size_t size)> static_dist_build_hook;
    int query_permits = 256;
    int command_permits = 64;
    int pdf_permits = 2;
    int query_rate_per_sec = 400;
    std::size_t work_threads = 0;
    int header_read_timeout_ms = 10'000;
    int idle_keepalive_timeout_ms = 30'000;
    int write_stall_timeout_ms = 30'000;
    std::function<void(const Request&, int status)> observe_traffic;
    // Optional zero-overhead noexcept function pointer for traffic observation (avoids std::function + try/catch).
    void* observe_traffic_ctx = nullptr;
    void (*observe_traffic_fn)(void*, const Request&, int status) noexcept = nullptr;
    std::function<std::optional<Response>(const Request&)> pre_route_shield;
    // Optional zero-overhead direct function pointer for WAF pre-route shield (avoids std::function + Response ctor on allow path).
    bool (*pre_route_shield_into)(const Request&, std::optional<Response>&) = nullptr;
};

[[nodiscard]] std::optional<std::string> url_decode(std::string_view encoded, bool plus_as_space = false);
[[nodiscard]] std::string html_escape(std::string_view raw);

// Shared HTTP parsing helpers used by both HTTP/1.1 and HTTP/2 transports.
[[nodiscard]] bool ascii_iequals(std::string_view a, std::string_view b) noexcept;
[[nodiscard]] std::string_view trim_ows(std::string_view sv) noexcept;
void parse_cookies(std::string_view raw, CookieParams& out);
void assign_request_method(std::string_view m_str, Request& out_req);
[[nodiscard]] bool assign_request_target(std::string_view target, Request& out_req);

} // namespace fsus::http
