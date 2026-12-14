export module fsus.http2.hpack;

import std;

export namespace fsus::http2::hpack {

inline constexpr std::size_t DynamicCapacity = 4096;
inline constexpr std::size_t MaxBlockBytes = 32 * 1024;
inline constexpr std::size_t MaxHeaderListBytes = 32 * 1024;
inline constexpr std::size_t MaxFields = 96;
inline constexpr std::string_view StaticCspValue =
    "default-src 'self'; script-src 'self' 'wasm-unsafe-eval'; style-src 'self' 'unsafe-inline'; "
    "img-src 'self' data: blob: https:; worker-src 'self' blob:; connect-src 'self' ws: wss:; "
    "object-src 'none'; base-uri 'none'; frame-ancestors 'none'";

enum class KnownContentType : std::uint8_t {
    Aeds = 0,
    Html = 1,
    JavaScript = 2,
    Css = 3,
    Plain = 4,
    Json = 5,
    ManifestJson = 6,
    Xml = 7,
    RssXml = 8,
    AtomXml = 9,
    FeedJson = 10,
    Wasm = 11,
    Svg = 12,
    Woff2 = 13,
    Webp = 14,
    Png = 15,
    Jpeg = 16,
    Gif = 17,
    Custom = 18,
};

inline constexpr std::array<std::string_view, static_cast<std::size_t>(KnownContentType::Custom)> kKnownContentTypes = {
    "application/octet-stream",
    "text/html; charset=utf-8",
    "text/javascript; charset=utf-8",
    "text/css; charset=utf-8",
    "text/plain; charset=utf-8",
    "application/json; charset=utf-8",
    "application/manifest+json; charset=utf-8",
    "application/xml; charset=utf-8",
    "application/rss+xml; charset=utf-8",
    "application/atom+xml; charset=utf-8",
    "application/feed+json; charset=utf-8",
    "application/wasm",
    "image/svg+xml",
    "font/woff2",
    "image/webp",
    "image/png",
    "image/jpeg",
    "image/gif",
};

struct PreencodedHeader {
    std::vector<std::uint8_t> wire;
    std::size_t list_bytes = 0;
};

struct HuffmanCode {
    std::uint32_t bits;
    std::uint8_t width;
};

struct Header {
    std::string name;
    std::string value;
    bool never_index = false;
};

enum class DecodeStatus : std::uint8_t { Ok, CompressionError, LimitExceeded, Unusable };

// Shared RFC 7541 Appendix B Huffman codec (also required verbatim by QPACK RFC 9204 §4.1.2).
[[nodiscard]] DecodeStatus huffman_decode(std::span<const std::uint8_t> encoded, std::string& dst, std::size_t limit);
[[nodiscard]] std::size_t huffman_encoded_len(std::string_view input) noexcept;
void huffman_encode_into(std::string_view input, std::uint8_t* dst) noexcept;
// Single-pass 8-char grouped hex Huffman encoder for 32-char lowercase hex trace IDs.
// Writes up to 24 bytes into dst (dst must have >= 32 bytes scratch room) and sets out_len.
[[nodiscard]] bool huffman_encode_hex32(std::string_view hex32, std::uint8_t* dst, std::size_t& out_len) noexcept;

// One instance for incoming header blocks on one connection, in wire order.
// A non-Ok result is terminal: it clears output and this instance may not be reused.
class Decoder {
public:
    [[nodiscard]] DecodeStatus decode(std::span<const std::uint8_t> block, std::vector<Header>& output);

    void reset() noexcept {
        dynamic_.clear();
        bytes_ = 0;
        capacity_ = DynamicCapacity;
        usable_ = true;
    }

private:
    std::deque<Header> dynamic_;
    std::size_t bytes_ = 0;
    std::size_t capacity_ = DynamicCapacity;
    bool usable_ = true;

    void resize_table(std::size_t capacity) noexcept;
    void insert(const Header& header);
};

// One outbound slot for the invariant CSP of a single connection.
class StaticCspSlot {
public:
    void note_peer_table_size(std::uint32_t minimum, std::uint32_t final) noexcept;

private:
    friend class ResponseEncoder;
    std::uint16_t wire_capacity_ = DynamicCapacity;
    bool fits_ = true;
    bool saw_unfit_ = false;
    bool present_ = false;
};

// Encodes static indices and literals, with optional indexing of the default CSP.
// The caller supplies the reusable output buffer and performs HTTP semantics.
// The caller commits its provisional slot only after admitting the entire field block.
class ResponseEncoder {
public:
    explicit ResponseEncoder(std::vector<std::uint8_t>& output, StaticCspSlot* csp = nullptr) noexcept
        : out_(output), csp_(csp) {}
    [[nodiscard]] bool begin(int status);
    [[nodiscard]] bool append(std::string_view name, std::string_view value, bool never_index = false);
    // Fast emitters for pre-validated server-managed lowercase response headers (still enforce value & list-size limits).
    [[nodiscard]] bool append_static_name(std::uint8_t static_idx, std::string_view value, bool never_index = false);
    [[nodiscard]] bool append_content_type(std::string_view type);
    [[nodiscard]] bool append_content_type_known(KnownContentType kind);
    [[nodiscard]] bool append_content_length(std::size_t size);
    [[nodiscard]] bool append_trace_id(std::string_view trace_id);
    [[nodiscard]] bool append_search_index_generation(std::string_view value);
    [[nodiscard]] bool append_public_article_media(std::string_view value);
    [[nodiscard]] bool append_preencoded(std::span<const std::uint8_t> wire, std::size_t list_bytes);
    [[nodiscard]] static PreencodedHeader preencode_known_lower(std::string_view lower_name, std::string_view value);
    [[nodiscard]] bool append_known_lower(std::string_view lower_name, std::string_view value, bool never_index = false);
    // Appends the five invariant FsusBlog security headers from one pre-encoded HPACK block.
    [[nodiscard]] bool append_static_security_headers(bool index_default_csp = true);
    // Appends the five invariant FsusBlog security headers + HSTS in one single pre-encoded HPACK copy.
    [[nodiscard]] bool append_static_security_headers_with_hsts();
    // Appends Strict-Transport-Security from one pre-encoded stateless HPACK entry.
    [[nodiscard]] bool append_static_hsts();
    [[nodiscard]] std::size_t header_list_bytes() const noexcept { return MaxHeaderListBytes - remaining_; }

private:
    [[nodiscard]] bool append_security_block(bool with_hsts, bool index_default_csp);

    std::vector<std::uint8_t>& out_;
    StaticCspSlot* csp_;
    std::size_t remaining_ = 0;
    std::size_t fields_ = 0;
    bool started_ = false;
};

} // namespace fsus::http2::hpack
