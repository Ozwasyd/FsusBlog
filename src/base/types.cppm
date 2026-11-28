export module fsus.types;

import std;

export namespace fsus {

enum class Rejection : std::uint8_t {
    Invalid = 1,
    Unauthorized = 2,
    Forbidden = 3,
    NotFound = 4,
    Conflict = 5,
    Internal = 6,
};

class ProtocolError : public std::runtime_error {
public:
    explicit ProtocolError(std::string_view msg) : std::runtime_error(std::string(msg)) {}
};

class BusinessError : public std::runtime_error {
public:
    Rejection rejection;
    int custom_status = 0;
    std::string details;

    BusinessError(Rejection rej, std::string_view msg, std::string_view det = {})
        : std::runtime_error(std::string(msg)), rejection(rej), details(det) {}

    BusinessError(int http_status, std::string_view msg, std::string_view det = {})
        : std::runtime_error(std::string(msg)), rejection(Rejection::Invalid), custom_status(http_status), details(det) {}

    [[nodiscard]] int http_status() const noexcept {
        if (custom_status != 0) return custom_status;
        switch (rejection) {
            case Rejection::Invalid: return 400;
            case Rejection::Unauthorized: return 401;
            case Rejection::Forbidden: return 403;
            case Rejection::NotFound: return 404;
            case Rejection::Conflict: return 409;
            default: return 500;
        }
    }
};

class PublicUnavailableError : public std::runtime_error {
public:
    PublicUnavailableError() : std::runtime_error("This operation is temporarily unavailable.") {}
    explicit PublicUnavailableError(std::string_view msg) : std::runtime_error(std::string(msg)) {}
};

class BadHttpRequestError : public std::runtime_error {
public:
    int status_code;
    BadHttpRequestError(std::string_view msg, int code = 400)
        : std::runtime_error(std::string(msg)), status_code(code) {}
};

class AuthorHeadingBudgetError : public std::runtime_error {
public:
    AuthorHeadingBudgetError()
        : std::runtime_error("A saved article exceeds the heading parser's work limit.") {}
};

class PublicListError : public std::runtime_error {
public:
    int status;
    std::string details;
    PublicListError(int st, std::string_view msg, std::string_view det = {})
        : std::runtime_error(std::string(msg)), status(st), details(det) {}

    static PublicListError invalid_cursor() {
        return PublicListError(400, "Invalid article cursor.", "article_cursor_invalid");
    }
};

class PublicSearchError : public std::runtime_error {
public:
    int status;
    std::string details;
    PublicSearchError(int st, std::string_view msg, std::string_view det = {})
        : std::runtime_error(std::string(msg)), status(st), details(det) {}

    static PublicSearchError invalid_cursor() {
        return PublicSearchError(400, "Invalid search cursor.", "search_cursor_invalid");
    }
};

struct Uuid {
    std::array<std::uint8_t, 16> bytes{};

    constexpr bool operator==(const Uuid&) const noexcept = default;
    constexpr auto operator<=>(const Uuid&) const noexcept = default;

    [[nodiscard]] constexpr bool is_empty() const noexcept {
        for (std::uint8_t b : bytes) {
            if (b != 0) return false;
        }
        return true;
    }

    [[nodiscard]] static constexpr std::optional<Uuid> parse(std::string_view text) noexcept {
        if (text.size() != 36 || text[8] != '-' || text[13] != '-' || text[18] != '-' || text[23] != '-') {
            return std::nullopt;
        }
        auto hex_nibble = [](char c) constexpr -> int {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            if (c >= 'A' && c <= 'F') return c - 'A' + 10;
            return -1;
        };
        Uuid out{};
        constexpr int positions[16] = {0, 2, 4, 6, 9, 11, 14, 16, 19, 21, 24, 26, 28, 30, 32, 34};
        for (int i = 0; i < 16; ++i) {
            int hi = hex_nibble(text[static_cast<std::size_t>(positions[i])]);
            int lo = hex_nibble(text[static_cast<std::size_t>(positions[i] + 1)]);
            if (hi < 0 || lo < 0) return std::nullopt;
            out.bytes[static_cast<std::size_t>(i)] = static_cast<std::uint8_t>((hi << 4) | lo);
        }
        return out;
    }

    [[nodiscard]] static constexpr std::optional<Uuid> parse_exact_lower(std::string_view text) noexcept {
        if (text.size() != 36) return std::nullopt;
        for (char c : text) {
            if (c >= 'A' && c <= 'F') return std::nullopt;
        }
        return parse(text);
    }

    [[nodiscard]] std::string to_string() const {
        static constexpr char hex[] = "0123456789abcdef";
        std::string s(36, '-');
        constexpr int positions[16] = {0, 2, 4, 6, 9, 11, 14, 16, 19, 21, 24, 26, 28, 30, 32, 34};
        for (int i = 0; i < 16; ++i) {
            std::uint8_t b = bytes[static_cast<std::size_t>(i)];
            s[static_cast<std::size_t>(positions[i])] = hex[b >> 4];
            s[static_cast<std::size_t>(positions[i] + 1)] = hex[b & 0x0f];
        }
        return s;
    }
};

// Strict RFC 3629 UTF-8 validation (rejects surrogates, overlongs, > U+10FFFF)
[[nodiscard]] constexpr bool is_valid_utf8(std::span<const std::uint8_t> data) noexcept {
    std::size_t i = 0;
    const std::size_t n = data.size();
    while (i < n) {
        std::uint8_t b0 = data[i];
        if (b0 < 0x80) {
            ++i;
            continue;
        }
        if (b0 >= 0xC2 && b0 <= 0xDF) {
            if (i + 1 >= n) return false;
            std::uint8_t b1 = data[i + 1];
            if ((b1 & 0xC0) != 0x80) return false;
            i += 2;
        } else if (b0 >= 0xE0 && b0 <= 0xEF) {
            if (i + 2 >= n) return false;
            std::uint8_t b1 = data[i + 1];
            std::uint8_t b2 = data[i + 2];
            if ((b1 & 0xC0) != 0x80 || (b2 & 0xC0) != 0x80) return false;
            if (b0 == 0xE0 && b1 < 0xA0) return false;
            if (b0 == 0xED && b1 >= 0xA0) return false;
            i += 3;
        } else if (b0 >= 0xF0 && b0 <= 0xF4) {
            if (i + 3 >= n) return false;
            std::uint8_t b1 = data[i + 1];
            std::uint8_t b2 = data[i + 2];
            std::uint8_t b3 = data[i + 3];
            if ((b1 & 0xC0) != 0x80 || (b2 & 0xC0) != 0x80 || (b3 & 0xC0) != 0x80) return false;
            if (b0 == 0xF0 && b1 < 0x90) return false;
            if (b0 == 0xF4 && b1 > 0x8F) return false;
            i += 4;
        } else {
            return false;
        }
    }
    return true;
}

[[nodiscard]] inline bool is_valid_utf8(std::string_view sv) noexcept {
    return is_valid_utf8(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(sv.data()), sv.size()));
}

[[nodiscard]] constexpr std::size_t utf16_length(std::string_view utf8) noexcept {
    std::size_t units = 0;
    std::size_t i = 0;
    const std::size_t n = utf8.size();
    while (i < n) {
        auto b = static_cast<std::uint8_t>(utf8[i]);
        if (b < 0x80) {
            units += 1;
            i += 1;
        } else if ((b & 0xE0) == 0xC0) {
            units += 1;
            i += 2;
        } else if ((b & 0xF0) == 0xE0) {
            units += 1;
            i += 3;
        } else {
            units += 2;
            i += 4;
        }
    }
    return units;
}

[[nodiscard]] constexpr std::size_t utf8_codepoints(std::string_view utf8) noexcept {
    std::size_t cps = 0;
    for (char c : utf8) {
        if ((static_cast<std::uint8_t>(c) & 0xC0u) != 0x80u) ++cps;
    }
    return cps;
}

[[nodiscard]] constexpr bool is_valid_unix_ms(std::int64_t ms) noexcept {
    return ms >= -62'135'596'800'000LL && ms <= 253'402'300'799'999LL;
}

[[nodiscard]] inline std::int64_t monotonic_ns() noexcept {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

[[nodiscard]] inline std::int64_t unix_ms_now() noexcept {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

[[nodiscard]] inline std::string format_iso8601_utc(std::int64_t unix_ms) {
    auto tp = std::chrono::sys_time<std::chrono::milliseconds>{std::chrono::milliseconds{unix_ms}};
    return std::format("{:%Y-%m-%dT%H:%M:%S}Z", tp);
}

// Little-endian & Big-endian unaligned load/store
[[nodiscard]] inline std::uint16_t read_u16_le(const std::uint8_t* p) noexcept {
    std::uint16_t v;
    std::memcpy(&v, p, sizeof(v));
    if constexpr (std::endian::native == std::endian::big) v = std::byteswap(v);
    return v;
}
[[nodiscard]] inline std::int16_t read_i16_le(const std::uint8_t* p) noexcept { return static_cast<std::int16_t>(read_u16_le(p)); }
[[nodiscard]] inline std::uint32_t read_u32_le(const std::uint8_t* p) noexcept {
    std::uint32_t v;
    std::memcpy(&v, p, sizeof(v));
    if constexpr (std::endian::native == std::endian::big) v = std::byteswap(v);
    return v;
}
[[nodiscard]] inline std::int32_t read_i32_le(const std::uint8_t* p) noexcept { return static_cast<std::int32_t>(read_u32_le(p)); }
[[nodiscard]] inline std::uint64_t read_u64_le(const std::uint8_t* p) noexcept {
    std::uint64_t v;
    std::memcpy(&v, p, sizeof(v));
    if constexpr (std::endian::native == std::endian::big) v = std::byteswap(v);
    return v;
}
[[nodiscard]] inline std::int64_t read_i64_le(const std::uint8_t* p) noexcept { return static_cast<std::int64_t>(read_u64_le(p)); }

inline void write_u16_le(std::uint8_t* p, std::uint16_t v) noexcept {
    if constexpr (std::endian::native == std::endian::big) v = std::byteswap(v);
    std::memcpy(p, &v, sizeof(v));
}
inline void write_i16_le(std::uint8_t* p, std::int16_t v) noexcept { write_u16_le(p, static_cast<std::uint16_t>(v)); }
inline void write_u32_le(std::uint8_t* p, std::uint32_t v) noexcept {
    if constexpr (std::endian::native == std::endian::big) v = std::byteswap(v);
    std::memcpy(p, &v, sizeof(v));
}
inline void write_i32_le(std::uint8_t* p, std::int32_t v) noexcept { write_u32_le(p, static_cast<std::uint32_t>(v)); }
inline void write_u64_le(std::uint8_t* p, std::uint64_t v) noexcept {
    if constexpr (std::endian::native == std::endian::big) v = std::byteswap(v);
    std::memcpy(p, &v, sizeof(v));
}
inline void write_i64_le(std::uint8_t* p, std::int64_t v) noexcept { write_u64_le(p, static_cast<std::uint64_t>(v)); }

[[nodiscard]] inline std::uint16_t read_u16_be(const std::uint8_t* p) noexcept {
    std::uint16_t v;
    std::memcpy(&v, p, sizeof(v));
    if constexpr (std::endian::native == std::endian::little) v = std::byteswap(v);
    return v;
}
[[nodiscard]] inline std::int16_t read_i16_be(const std::uint8_t* p) noexcept { return static_cast<std::int16_t>(read_u16_be(p)); }
[[nodiscard]] inline std::uint32_t read_u32_be(const std::uint8_t* p) noexcept {
    std::uint32_t v;
    std::memcpy(&v, p, sizeof(v));
    if constexpr (std::endian::native == std::endian::little) v = std::byteswap(v);
    return v;
}
[[nodiscard]] inline std::int32_t read_i32_be(const std::uint8_t* p) noexcept { return static_cast<std::int32_t>(read_u32_be(p)); }
[[nodiscard]] inline std::uint64_t read_u64_be(const std::uint8_t* p) noexcept {
    std::uint64_t v;
    std::memcpy(&v, p, sizeof(v));
    if constexpr (std::endian::native == std::endian::little) v = std::byteswap(v);
    return v;
}
[[nodiscard]] inline std::int64_t read_i64_be(const std::uint8_t* p) noexcept { return static_cast<std::int64_t>(read_u64_be(p)); }

inline void write_u16_be(std::uint8_t* p, std::uint16_t v) noexcept {
    if constexpr (std::endian::native == std::endian::little) v = std::byteswap(v);
    std::memcpy(p, &v, sizeof(v));
}
inline void write_i16_be(std::uint8_t* p, std::int16_t v) noexcept { write_u16_be(p, static_cast<std::uint16_t>(v)); }
inline void write_u32_be(std::uint8_t* p, std::uint32_t v) noexcept {
    if constexpr (std::endian::native == std::endian::little) v = std::byteswap(v);
    std::memcpy(p, &v, sizeof(v));
}
inline void write_i32_be(std::uint8_t* p, std::int32_t v) noexcept { write_u32_be(p, static_cast<std::uint32_t>(v)); }
inline void write_u64_be(std::uint8_t* p, std::uint64_t v) noexcept {
    if constexpr (std::endian::native == std::endian::little) v = std::byteswap(v);
    std::memcpy(p, &v, sizeof(v));
}
inline void write_i64_be(std::uint8_t* p, std::int64_t v) noexcept { write_u64_be(p, static_cast<std::uint64_t>(v)); }

// Hex & Base64 / Base64Url
[[nodiscard]] inline std::string to_lower_hex(std::span<const std::uint8_t> data) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string out;
    out.resize(data.size() * 2);
    for (std::size_t i = 0; i < data.size(); ++i) {
        out[i * 2] = digits[data[i] >> 4];
        out[i * 2 + 1] = digits[data[i] & 0x0f];
    }
    return out;
}

[[nodiscard]] inline std::optional<std::vector<std::uint8_t>> from_hex(std::string_view hex, bool lower_only = false) {
    if ((hex.size() & 1) != 0) return std::nullopt;
    auto nib = [lower_only](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (!lower_only && c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    std::vector<std::uint8_t> out(hex.size() / 2);
    for (std::size_t i = 0; i < out.size(); ++i) {
        int hi = nib(hex[i * 2]);
        int lo = nib(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) return std::nullopt;
        out[i] = static_cast<std::uint8_t>((hi << 4) | lo);
    }
    return out;
}

[[nodiscard]] inline constexpr bool is_lower_hex(std::string_view s, std::size_t expected_len) noexcept {
    if (s.size() != expected_len) return false;
    for (char c : s) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    }
    return true;
}

[[nodiscard]] inline constexpr bool is_base64url_chars(std::string_view s) noexcept {
    for (char c : s) {
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_')) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] inline std::string base64_encode(std::span<const std::uint8_t> data, bool url_safe = false, bool pad = true) {
    static constexpr char std_tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    static constexpr char url_tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    const char* tbl = url_safe ? url_tbl : std_tbl;
    std::string out;
    out.reserve(((data.size() + 2) / 3) * 4);
    std::size_t i = 0;
    while (i + 3 <= data.size()) {
        std::uint32_t v = (std::uint32_t{data[i]} << 16) | (std::uint32_t{data[i + 1]} << 8) | std::uint32_t{data[i + 2]};
        out.push_back(tbl[(v >> 18) & 0x3F]);
        out.push_back(tbl[(v >> 12) & 0x3F]);
        out.push_back(tbl[(v >> 6) & 0x3F]);
        out.push_back(tbl[v & 0x3F]);
        i += 3;
    }
    const std::size_t rem = data.size() - i;
    if (rem == 1) {
        std::uint32_t v = std::uint32_t{data[i]} << 16;
        out.push_back(tbl[(v >> 18) & 0x3F]);
        out.push_back(tbl[(v >> 12) & 0x3F]);
        if (pad) { out.push_back('='); out.push_back('='); }
    } else if (rem == 2) {
        std::uint32_t v = (std::uint32_t{data[i]} << 16) | (std::uint32_t{data[i + 1]} << 8);
        out.push_back(tbl[(v >> 18) & 0x3F]);
        out.push_back(tbl[(v >> 12) & 0x3F]);
        out.push_back(tbl[(v >> 6) & 0x3F]);
        if (pad) out.push_back('=');
    }
    return out;
}

[[nodiscard]] inline std::string base64url_encode(std::span<const std::uint8_t> data) {
    return base64_encode(data, true, false);
}

[[nodiscard]] inline std::optional<std::vector<std::uint8_t>> base64_decode(std::string_view input, bool url_safe = false, bool allow_padding = true) {
    auto val = [url_safe](char c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (!url_safe && c == '+') return 62;
        if (!url_safe && c == '/') return 63;
        if (url_safe && c == '-') return 62;
        if (url_safe && c == '_') return 63;
        return -1;
    };
    std::size_t len = input.size();
    std::size_t pad = 0;
    if (allow_padding) {
        while (len > 0 && input[len - 1] == '=') { ++pad; --len; }
        if (pad > 2 || (pad > 0 && ((len + pad) % 4 != 0))) return std::nullopt;
    }
    if (len % 4 == 1) return std::nullopt;
    std::vector<std::uint8_t> out;
    out.reserve((len * 3) / 4);
    std::size_t i = 0;
    while (i + 4 <= len) {
        int a = val(input[i]), b = val(input[i + 1]), c = val(input[i + 2]), d = val(input[i + 3]);
        if ((a | b | c | d) < 0) return std::nullopt;
        std::uint32_t v = (static_cast<std::uint32_t>(a) << 18) | (static_cast<std::uint32_t>(b) << 12) |
                          (static_cast<std::uint32_t>(c) << 6) | static_cast<std::uint32_t>(d);
        out.push_back(static_cast<std::uint8_t>((v >> 16) & 0xFF));
        out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFF));
        out.push_back(static_cast<std::uint8_t>(v & 0xFF));
        i += 4;
    }
    const std::size_t rem = len - i;
    if (rem == 2) {
        int a = val(input[i]), b = val(input[i + 1]);
        if ((a | b) < 0 || (b & 0x0F) != 0) return std::nullopt;
        std::uint32_t v = (static_cast<std::uint32_t>(a) << 18) | (static_cast<std::uint32_t>(b) << 12);
        out.push_back(static_cast<std::uint8_t>((v >> 16) & 0xFF));
    } else if (rem == 3) {
        int a = val(input[i]), b = val(input[i + 1]), c = val(input[i + 2]);
        if ((a | b | c) < 0 || (c & 0x03) != 0) return std::nullopt;
        std::uint32_t v = (static_cast<std::uint32_t>(a) << 18) | (static_cast<std::uint32_t>(b) << 12) | (static_cast<std::uint32_t>(c) << 6);
        out.push_back(static_cast<std::uint8_t>((v >> 16) & 0xFF));
        out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFF));
    }
    return out;
}

[[nodiscard]] inline std::optional<std::vector<std::uint8_t>> base64url_decode(std::string_view input) {
    return base64_decode(input, true, false);
}

namespace wire {

class Writer {
public:
    Writer() { buf_.reserve(256); }
    explicit Writer(std::size_t reserve_bytes) { buf_.reserve(reserve_bytes); }

    Writer& u8(std::uint8_t v) { buf_.push_back(v); return *this; }
    Writer& u16(std::uint16_t v) { std::uint8_t t[2]; write_u16_le(t, v); buf_.insert(buf_.end(), t, t + 2); return *this; }
    Writer& i16(std::int16_t v) { return u16(static_cast<std::uint16_t>(v)); }
    Writer& u32(std::uint32_t v) { std::uint8_t t[4]; write_u32_le(t, v); buf_.insert(buf_.end(), t, t + 4); return *this; }
    Writer& i32(std::int32_t v) { return u32(static_cast<std::uint32_t>(v)); }
    Writer& u64(std::uint64_t v) { std::uint8_t t[8]; write_u64_le(t, v); buf_.insert(buf_.end(), t, t + 8); return *this; }
    Writer& i64(std::int64_t v) { return u64(static_cast<std::uint64_t>(v)); }
    Writer& boolean(bool v) { return u8(v ? 1 : 0); }

    Writer& uuid(const Uuid& v) {
        buf_.insert(buf_.end(), v.bytes.begin(), v.bytes.end());
        return *this;
    }

    Writer& text(std::string_view v, std::uint32_t limit) {
        if (v.size() > limit) throw ProtocolError("AEDS text exceeds its byte limit");
        if (!is_valid_utf8(v)) throw ProtocolError("Invalid AEDS UTF-8");
        i32(static_cast<std::int32_t>(v.size()));
        if (!v.empty()) {
            const auto* p = reinterpret_cast<const std::uint8_t*>(v.data());
            buf_.insert(buf_.end(), p, p + v.size());
        }
        return *this;
    }

    Writer& i32s(std::span<const std::int32_t> values, std::uint32_t limit) {
        if (values.size() > limit) throw ProtocolError("AEDS collection exceeds its item limit");
        i32(static_cast<std::int32_t>(values.size()));
        for (std::int32_t x : values) i32(x);
        return *this;
    }

    template <typename T, typename Fn>
    Writer& list(std::span<const T> values, std::uint32_t limit, Fn&& write_item) {
        if (values.size() > limit) throw ProtocolError("AEDS collection exceeds its item limit");
        i32(static_cast<std::int32_t>(values.size()));
        for (const auto& item : values) write_item(*this, item);
        return *this;
    }

    template <typename T, typename Fn>
    Writer& optional(const std::optional<T>& val, Fn&& write_item) {
        boolean(val.has_value());
        if (val.has_value()) write_item(*this, *val);
        return *this;
    }

    Writer& fixed_bytes(std::span<const std::uint8_t> data) {
        buf_.insert(buf_.end(), data.begin(), data.end());
        return *this;
    }

    Writer& bytes(std::span<const std::uint8_t> data) {
        i32(static_cast<std::int32_t>(data.size()));
        return fixed_bytes(data);
    }

    [[nodiscard]] std::span<const std::uint8_t> written() const noexcept { return buf_; }
    [[nodiscard]] std::vector<std::uint8_t> take_buffer() noexcept { return std::move(buf_); }

private:
    std::vector<std::uint8_t> buf_;
};

class Reader {
public:
    explicit constexpr Reader(std::span<const std::uint8_t> payload) noexcept : rem_(payload) {}

    [[nodiscard]] std::uint8_t u8() { return take(1)[0]; }
    [[nodiscard]] std::uint16_t u16() { return read_u16_le(take(2).data()); }
    [[nodiscard]] std::int16_t i16() { return read_i16_le(take(2).data()); }
    [[nodiscard]] std::uint32_t u32() { return read_u32_le(take(4).data()); }
    [[nodiscard]] std::int32_t i32() { return read_i32_le(take(4).data()); }
    [[nodiscard]] std::uint64_t u64() { return read_u64_le(take(8).data()); }
    [[nodiscard]] std::int64_t i64() { return read_i64_le(take(8).data()); }

    [[nodiscard]] bool boolean() {
        std::uint8_t b = take(1)[0];
        if (b == 0) return false;
        if (b == 1) return true;
        throw ProtocolError("Invalid AEDS boolean");
    }

    [[nodiscard]] Uuid uuid() {
        auto s = take(16);
        Uuid out{};
        std::memcpy(out.bytes.data(), s.data(), 16);
        return out;
    }

    [[nodiscard]] std::string text(std::uint32_t limit) {
        std::int32_t len = i32();
        if (len < 0 || static_cast<std::uint32_t>(len) > limit) throw ProtocolError("Invalid AEDS text length");
        auto s = take(static_cast<std::size_t>(len));
        if (!is_valid_utf8(s)) throw ProtocolError("Invalid AEDS UTF-8");
        return std::string(reinterpret_cast<const char*>(s.data()), s.size());
    }

    [[nodiscard]] std::string_view text_view(std::uint32_t limit) {
        std::int32_t len = i32();
        if (len < 0 || static_cast<std::uint32_t>(len) > limit) throw ProtocolError("Invalid AEDS text length");
        auto s = take(static_cast<std::size_t>(len));
        if (!is_valid_utf8(s)) throw ProtocolError("Invalid AEDS UTF-8");
        return std::string_view(reinterpret_cast<const char*>(s.data()), s.size());
    }

    [[nodiscard]] std::vector<std::int32_t> i32s(std::uint32_t limit) {
        return list<std::int32_t>(limit, 4, [](Reader& r) { return r.i32(); });
    }

    template <typename T, typename Fn>
    [[nodiscard]] std::vector<T> list(std::uint32_t limit, std::size_t min_item_bytes, Fn&& read_item) {
        std::int32_t count = i32();
        if (count < 0 || static_cast<std::uint32_t>(count) > limit ||
            (min_item_bytes > 0 && static_cast<std::size_t>(count) > rem_.size() / min_item_bytes)) {
            throw ProtocolError("Invalid AEDS collection length");
        }
        std::vector<T> out;
        out.reserve(static_cast<std::size_t>(count));
        for (std::int32_t i = 0; i < count; ++i) out.push_back(read_item(*this));
        return out;
    }

    template <typename T, typename Fn>
    [[nodiscard]] std::optional<T> optional(Fn&& read_item) {
        if (!boolean()) return std::nullopt;
        return read_item(*this);
    }

    [[nodiscard]] std::span<const std::uint8_t> fixed_bytes(std::size_t len) { return take(len); }

    [[nodiscard]] std::vector<std::uint8_t> bytes(std::uint32_t limit) {
        std::int32_t len = i32();
        if (len < 0 || static_cast<std::uint32_t>(len) > limit) throw ProtocolError("Invalid AEDS byte collection length");
        auto s = take(static_cast<std::size_t>(len));
        return std::vector<std::uint8_t>(s.begin(), s.end());
    }

    [[nodiscard]] std::span<const std::uint8_t> bytes_view(std::uint32_t limit) {
        std::int32_t len = i32();
        if (len < 0 || static_cast<std::uint32_t>(len) > limit) throw ProtocolError("Invalid AEDS byte collection length");
        return take(static_cast<std::size_t>(len));
    }

    [[nodiscard]] std::span<const std::uint8_t> remaining() const noexcept { return rem_; }

    void finish() const {
        if (!rem_.empty()) throw ProtocolError("Trailing AEDS payload data");
    }

    [[nodiscard]] std::span<const std::uint8_t> take(std::size_t len) {
        if (len > rem_.size()) throw ProtocolError("Truncated AEDS payload");
        auto out = rem_.first(len);
        rem_ = rem_.subspan(len);
        return out;
    }

private:
    std::span<const std::uint8_t> rem_;
};

} // namespace wire
} // namespace fsus
