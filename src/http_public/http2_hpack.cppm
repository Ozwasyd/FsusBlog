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
    [[nodiscard]] bool append_content_length(std::size_t size);
    [[nodiscard]] bool append_trace_id(std::string_view trace_id);
    [[nodiscard]] bool append_search_index_generation(std::string_view value);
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
