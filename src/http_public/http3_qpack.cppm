export module fsus.http3.qpack;

import std;
import fsus.http2.hpack;

export namespace fsus::http3::qpack {

using Header = http2::hpack::Header;
using PreencodedHeader = http2::hpack::PreencodedHeader;

inline constexpr std::size_t MaxBlockBytes = 32 * 1024;
inline constexpr std::size_t MaxHeaderListBytes = 32 * 1024;
inline constexpr std::size_t MaxFields = 96;
inline constexpr std::size_t StaticTableSize = 99;

enum class DecodeStatus : std::uint8_t {
    Ok = 0,
    DecompressionFailed = 1,
    LimitExceeded = 2,
};

struct StaticEntry {
    std::string_view name;
    std::string_view value;
};

[[nodiscard]] std::span<const StaticEntry, StaticTableSize> static_table() noexcept;

// Stateless RFC 9204 QPACK Field Section Decoder (zero dynamic table / zero HOL blocking).
// Rejects non-zero Required Insert Count and dynamic table references with DecompressionFailed.
[[nodiscard]] DecodeStatus decode_field_section(
    std::span<const std::uint8_t> block,
    std::vector<Header>& output,
    std::size_t max_header_list_bytes = MaxHeaderListBytes);

// Stateless RFC 9204 QPACK Response Encoder (RIC=0, DeltaBase=0).
class ResponseEncoder {
public:
    explicit ResponseEncoder(std::vector<std::uint8_t>& output) noexcept : out_(output) {}

    [[nodiscard]] bool begin(int status);
    [[nodiscard]] bool append(std::string_view name, std::string_view value, bool never_index = false);
    // Fast emitter for pre-validated server-managed lowercase response headers (still validates value & list limits).
    [[nodiscard]] bool append_known_lower(std::string_view lower_name, std::string_view value, bool never_index = false);
    // Direct static-index emitter for fast headers (skips static table name scan; static_idx < 0 emits literal lower name).
    [[nodiscard]] bool append_fast_header(int static_name_idx, std::string_view lower_name, std::string_view value, bool never_index = false);
    // Zero-scan fast emitters for hot response headers (static index or pre-baked wire).
    [[nodiscard]] bool append_content_type(std::string_view type);
    [[nodiscard]] bool append_content_type_known(http2::hpack::KnownContentType kind);
    [[nodiscard]] bool append_content_length(std::size_t size);
    [[nodiscard]] bool append_trace_id(std::string_view trace_id);
    [[nodiscard]] bool append_search_index_generation(std::string_view value);
    [[nodiscard]] bool append_public_article_media(std::string_view value);
    [[nodiscard]] bool append_preencoded(std::span<const std::uint8_t> wire, std::size_t list_bytes);
    [[nodiscard]] static PreencodedHeader preencode_known_lower(std::string_view lower_name, std::string_view value);
    // Appends the five invariant FsusBlog security headers from one pre-encoded stateless QPACK block.
    [[nodiscard]] bool append_static_security_headers();
    // Appends the five security headers plus HSTS (always set on TLS 1.3 HTTP/3) in one pre-encoded block.
    [[nodiscard]] bool append_static_security_headers_with_hsts();
    [[nodiscard]] std::size_t header_list_bytes() const noexcept { return MaxHeaderListBytes - remaining_; }

private:
    std::vector<std::uint8_t>& out_;
    std::size_t remaining_ = 0;
    std::size_t fields_ = 0;
    bool started_ = false;
};

// Stateless RFC 9204 QPACK Request Encoder (used by native HTTP/3 client & interop tests).
class RequestEncoder {
public:
    explicit RequestEncoder(std::vector<std::uint8_t>& output) noexcept : out_(output) {}

    [[nodiscard]] bool begin(std::string_view method, std::string_view scheme,
                             std::string_view authority, std::string_view path);
    [[nodiscard]] bool append(std::string_view name, std::string_view value, bool never_index = false);

private:
    std::vector<std::uint8_t>& out_;
    bool started_ = false;
};

} // namespace fsus::http3::qpack
