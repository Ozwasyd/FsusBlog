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
        static constexpr std::array<std::uint8_t, 256> kHexAny = []() consteval {
            std::array<std::uint8_t, 256> t{};
            t.fill(0xFFu);
            for (int c = '0'; c <= '9'; ++c) t[static_cast<std::size_t>(c)] = static_cast<std::uint8_t>(c - '0');
            for (int c = 'a'; c <= 'f'; ++c) t[static_cast<std::size_t>(c)] = static_cast<std::uint8_t>(c - 'a' + 10);
            for (int c = 'A'; c <= 'F'; ++c) t[static_cast<std::size_t>(c)] = static_cast<std::uint8_t>(c - 'A' + 10);
            return t;
        }();
        Uuid out{};
        constexpr int positions[16] = {0, 2, 4, 6, 9, 11, 14, 16, 19, 21, 24, 26, 28, 30, 32, 34};
        std::uint8_t err = 0;
        for (int i = 0; i < 16; ++i) {
            const std::uint8_t hi = kHexAny[static_cast<std::uint8_t>(text[static_cast<std::size_t>(positions[i])])];
            const std::uint8_t lo = kHexAny[static_cast<std::uint8_t>(text[static_cast<std::size_t>(positions[i] + 1)])];
            err |= static_cast<std::uint8_t>(hi | lo);
            out.bytes[static_cast<std::size_t>(i)] = static_cast<std::uint8_t>((hi << 4) | lo);
        }
        if ((err & 0xF0u) != 0) [[unlikely]] return std::nullopt;
        return out;
    }

    [[nodiscard]] static constexpr std::optional<Uuid> parse_exact_lower(std::string_view text) noexcept {
        if (text.size() != 36 || text[8] != '-' || text[13] != '-' || text[18] != '-' || text[23] != '-') {
            return std::nullopt;
        }
        static constexpr std::array<std::uint8_t, 256> kHexLo = []() consteval {
            std::array<std::uint8_t, 256> t{};
            t.fill(0xFFu);
            for (int c = '0'; c <= '9'; ++c) t[static_cast<std::size_t>(c)] = static_cast<std::uint8_t>(c - '0');
            for (int c = 'a'; c <= 'f'; ++c) t[static_cast<std::size_t>(c)] = static_cast<std::uint8_t>(c - 'a' + 10);
            return t;
        }();
        Uuid out{};
        constexpr int positions[16] = {0, 2, 4, 6, 9, 11, 14, 16, 19, 21, 24, 26, 28, 30, 32, 34};
        std::uint8_t err = 0;
        for (int i = 0; i < 16; ++i) {
            const std::uint8_t hi = kHexLo[static_cast<std::uint8_t>(text[static_cast<std::size_t>(positions[i])])];
            const std::uint8_t lo = kHexLo[static_cast<std::uint8_t>(text[static_cast<std::size_t>(positions[i] + 1)])];
            err |= static_cast<std::uint8_t>(hi | lo);
            out.bytes[static_cast<std::size_t>(i)] = static_cast<std::uint8_t>((hi << 4) | lo);
        }
        if ((err & 0xF0u) != 0) [[unlikely]] return std::nullopt;
        return out;
    }

    [[nodiscard]] std::string to_string() const {
        static constexpr std::array<std::uint16_t, 256> kPair = []() consteval {
            constexpr char d[] = "0123456789abcdef";
            std::array<std::uint16_t, 256> tbl{};
            for (std::size_t b = 0; b < 256; ++b) {
                const auto c0 = static_cast<std::uint16_t>(static_cast<std::uint8_t>(d[b >> 4]));
                const auto c1 = static_cast<std::uint16_t>(static_cast<std::uint8_t>(d[b & 0x0Fu]));
                tbl[b] = (std::endian::native == std::endian::little)
                    ? static_cast<std::uint16_t>(c0 | (c1 << 8))
                    : static_cast<std::uint16_t>((c0 << 8) | c1);
            }
            return tbl;
        }();
        std::string s;
        s.resize_and_overwrite(36, [this](char* dst, std::size_t) noexcept -> std::size_t {
            constexpr int positions[16] = {0, 2, 4, 6, 9, 11, 14, 16, 19, 21, 24, 26, 28, 30, 32, 34};
            for (int i = 0; i < 16; ++i) {
                const std::uint16_t pair = kPair[bytes[static_cast<std::size_t>(i)]];
                std::memcpy(dst + positions[i], &pair, 2);
            }
            dst[8] = '-';
            dst[13] = '-';
            dst[18] = '-';
            dst[23] = '-';
            return 36;
        });
        return s;
    }
};

struct UuidHash {
    std::size_t operator()(const Uuid& u) const noexcept {
        std::uint64_t lo = 0, hi = 0;
        std::memcpy(&lo, u.bytes.data(), 8);
        std::memcpy(&hi, u.bytes.data() + 8, 8);
        return static_cast<std::size_t>(lo ^ (hi * 0x9E3779B97F4A7C15ULL));
    }
};

// Shared zero-copy / parsing / SQL utilities
[[nodiscard]] inline std::span<const std::uint8_t> as_bytes(std::string_view sv) noexcept {
    return {reinterpret_cast<const std::uint8_t*>(sv.data()), sv.size()};
}

[[nodiscard]] inline std::vector<std::uint8_t> to_bytes(std::string_view sv) {
    const auto* p = reinterpret_cast<const std::uint8_t*>(sv.data());
    return {p, p + sv.size()};
}

template <std::integral T>
[[nodiscard]] inline std::optional<T> parse_int(std::string_view sv, bool strict = false) noexcept {
    if (sv.empty() || sv.size() > 20) return std::nullopt;
    if (strict) {
        if (sv[0] == '+') return std::nullopt;
        if (sv.size() > 1 && sv[0] == '0') return std::nullopt;
        if (sv[0] == '-' && (sv.size() == 1 || sv[1] == '0')) return std::nullopt;
    }
    T val{};
    auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), val);
    if (ec != std::errc{} || ptr != sv.data() + sv.size()) return std::nullopt;
    return val;
}

[[nodiscard]] inline std::string escape_sql_like(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (char c : s) {
        if (c == '\\' || c == '%' || c == '_') out.push_back('\\');
        out.push_back(c);
    }
    return out;
}

namespace detail {

#if defined(__x86_64__)
[[nodiscard]] inline bool has_avx2() noexcept {
#if defined(__AVX2__)
    return true;
#else
    return __builtin_cpu_supports("avx2");
#endif
}

// No vector type crosses a portable call boundary. n is the sentinel for
// no match, so callers can append a complete unescaped span directly.
template<class... Chars>
__attribute__((target("avx2")))
std::size_t find_any_avx2(const char* data, std::size_t pos, std::size_t n, Chars... chars) noexcept {
    using Bytes = char __attribute__((ext_vector_type(32)));
    for (; pos + 32 <= n; pos += 32) {
        Bytes v;
        std::memcpy(&v, data + pos, 32);
        const auto hits = ((v == chars) | ...);
        const auto mask = static_cast<unsigned>(__builtin_ia32_pmovmskb256((Bytes)hits));
        if (mask) {
            const auto hit = pos + std::countr_zero(mask);
            __builtin_ia32_vzeroupper();
            return hit;
        }
    }
    for (; pos < n; ++pos) if (((data[pos] == chars) || ...)) {
        __builtin_ia32_vzeroupper();
        return pos;
    }
    __builtin_ia32_vzeroupper();
    return n;
}

enum class ByteRule { FieldValue, Path, Url };
[[nodiscard]] bool valid_text_avx2(std::string_view text, ByteRule rule) noexcept;
#endif

[[nodiscard]] inline std::size_t find_byte(std::string_view s, char c, std::size_t pos = 0) noexcept {
#if defined(__x86_64__)
    if (pos < s.size() && s.size() - pos >= 32 && has_avx2()) {
        const auto hit = find_any_avx2(s.data(), pos, s.size(), c);
        return hit == s.size() ? std::string_view::npos : hit;
    }
#endif
    return s.find(c, pos);
}

// Strict scalar rules also serve constexpr and non-ARM builds.
template <bool RejectNul = false>
[[nodiscard]] constexpr bool validate_utf8_scalar(std::span<const std::uint8_t> data) noexcept {
    std::size_t i = 0;
    const std::size_t n = data.size();
    while (i < n) {
        if consteval {
            if (data[i] < 0x80) {
                if constexpr (RejectNul) { if (data[i] == 0) return false; }
                ++i;
                continue;
            }
        } else {
            while (i + 8 <= n) {
                std::uint64_t w;
                std::memcpy(&w, data.data() + i, 8);
                if constexpr (RejectNul) {
                    if (((w & 0x8080808080808080ULL) | ((w - 0x0101010101010101ULL) & ~w & 0x8080808080808080ULL)) != 0) {
                        break;
                    }
                } else {
                    if ((w & 0x8080808080808080ULL) != 0) break;
                }
                i += 8;
            }
            if (i >= n) break;
        }
        std::uint8_t b0 = data[i];
        if (b0 < 0x80) {
            if constexpr (RejectNul) { if (b0 == 0) return false; }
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

template <bool RejectNul>
[[nodiscard]] inline bool try_ascii_swar_short(const std::uint8_t* p, std::size_t n) noexcept {
    if (n == 0) return true;
    if (n >= 8) {
        std::uint64_t bad = 0;
        std::size_t i = 0;
        for (; i + 8 <= n; i += 8) {
            std::uint64_t w;
            std::memcpy(&w, p + i, 8);
            if constexpr (RejectNul) {
                bad |= ((w - 0x0101010101010101ULL) | w) & 0x8080808080808080ULL;
            } else {
                bad |= w & 0x8080808080808080ULL;
            }
        }
        if (i < n) {
            std::uint64_t w;
            std::memcpy(&w, p + n - 8, 8);
            if constexpr (RejectNul) {
                bad |= ((w - 0x0101010101010101ULL) | w) & 0x8080808080808080ULL;
            } else {
                bad |= w & 0x8080808080808080ULL;
            }
        }
        return bad == 0;
    }
    std::uint8_t hi = 0;
    for (std::size_t i = 0; i < n; ++i) {
        const std::uint8_t b = p[i];
        hi |= b;
        if constexpr (RejectNul) {
            if (b == 0) return false;
        }
    }
    return (hi & 0x80u) == 0;
}

#if (defined(__aarch64__) || defined(__ARM_NEON)) || ((defined(__x86_64__) || defined(_M_X64)) && defined(__SSSE3__))
[[nodiscard]] bool validate_utf8_simd(std::span<const std::uint8_t> data) noexcept;
[[nodiscard]] bool validate_utf8_no_nul_simd(std::span<const std::uint8_t> data) noexcept;
void to_lower_hex_simd(char* dst, const std::uint8_t* src, std::size_t n) noexcept;
[[nodiscard]] bool from_hex_simd(std::uint8_t* dst, const std::uint8_t* src, std::size_t out_len, bool lower_only) noexcept;
void base64_encode_simd(char* dst, const std::uint8_t* src, std::size_t full_triplets, bool url_safe) noexcept;
[[nodiscard]] bool base64_decode_simd(std::uint8_t* dst, const std::uint8_t* src, std::size_t quads, bool url_safe) noexcept;
[[nodiscard]] std::size_t find_crlfcrlf_simd(const char* data, std::size_t len) noexcept;
[[nodiscard]] std::size_t find_crlf_simd(const char* data, std::size_t len) noexcept;
#if (defined(__x86_64__) || defined(_M_X64)) && (defined(__clang__) || defined(__GNUC__))
[[nodiscard]] bool crlf_use_avx2() noexcept;
[[nodiscard]] std::size_t find_crlfcrlf_avx2(const char* data, std::size_t len) noexcept;
[[nodiscard]] std::size_t find_crlf_avx2(const char* data, std::size_t len) noexcept;
#endif
#endif

} // namespace detail

[[nodiscard]] constexpr bool is_valid_utf8(std::span<const std::uint8_t> data) noexcept {
    if !consteval {
        if (data.size() < 64) {
            if (detail::try_ascii_swar_short<false>(data.data(), data.size())) [[likely]] return true;
            return detail::validate_utf8_scalar<false>(data);
        }
#if (defined(__aarch64__) || defined(__ARM_NEON)) || ((defined(__x86_64__) || defined(_M_X64)) && defined(__SSSE3__))
        return detail::validate_utf8_simd(data);
#endif
    }
    return detail::validate_utf8_scalar<false>(data);
}

[[nodiscard]] inline bool is_valid_utf8(std::string_view sv) noexcept {
    return is_valid_utf8(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(sv.data()), sv.size()));
}

[[nodiscard]] constexpr bool is_valid_utf8_no_nul(std::span<const std::uint8_t> data) noexcept {
    if !consteval {
        if (data.size() < 64) {
            if (detail::try_ascii_swar_short<true>(data.data(), data.size())) [[likely]] return true;
            return detail::validate_utf8_scalar<true>(data);
        }
#if (defined(__aarch64__) || defined(__ARM_NEON)) || ((defined(__x86_64__) || defined(_M_X64)) && defined(__SSSE3__))
        return detail::validate_utf8_no_nul_simd(data);
#endif
    }
    return detail::validate_utf8_scalar<true>(data);
}

[[nodiscard]] inline bool is_valid_utf8_no_nul(std::string_view sv) noexcept {
    return is_valid_utf8_no_nul(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(sv.data()), sv.size()));
}

[[nodiscard]] constexpr std::size_t utf16_length(std::string_view utf8) noexcept {
    std::size_t units = 0;
    std::size_t i = 0;
    const std::size_t n = utf8.size();
    while (i < n) {
        if !consteval {
            while (i + 8 <= n) {
                std::uint64_t w;
                std::memcpy(&w, utf8.data() + i, 8);
                if ((w & 0x8080808080808080ULL) != 0) break;
                units += 8;
                i += 8;
            }
            if (i >= n) break;
        }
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
    std::size_t i = 0;
    const std::size_t n = utf8.size();
    if !consteval {
        while (i + 8 <= n) {
            std::uint64_t w;
            std::memcpy(&w, utf8.data() + i, 8);
            if ((w & 0x8080808080808080ULL) == 0) {
                cps += 8;
                i += 8;
                continue;
            }
            // Count non-continuation bytes: byte is continuation iff (b & 0xC0) == 0x80
            std::uint64_t cont = ((w & 0x8080808080808080ULL) & (~w << 1));
            cps += 8 - static_cast<std::size_t>(std::popcount(cont));
            i += 8;
        }
    }
    for (; i < n; ++i) {
        if ((static_cast<std::uint8_t>(utf8[i]) & 0xC0u) != 0x80u) ++cps;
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

[[nodiscard]] inline std::uint64_t fast_monotonic_ticks() noexcept {
#if defined(__aarch64__)
    std::uint64_t v = 0;
    asm volatile("mrs %0, cntvct_el0" : "=r"(v));
    return v;
#else
    return static_cast<std::uint64_t>(monotonic_ns());
#endif
}

[[nodiscard]] inline std::uint64_t fast_monotonic_ticks_per_sec() noexcept {
#if defined(__aarch64__)
    std::uint64_t f = 0;
    asm volatile("mrs %0, cntfrq_el0" : "=r"(f));
    return f ? f : 1'000'000'000ULL;
#else
    return 1'000'000'000ULL;
#endif
}

[[nodiscard]] inline std::int64_t unix_ms_now() noexcept {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

[[nodiscard]] inline std::string format_iso8601_utc(std::int64_t unix_ms) {
    using namespace std::chrono;
    const sys_time<milliseconds> tp{milliseconds{unix_ms}};
    constexpr sys_days kFirst = year{0} / January / 1;
    constexpr sys_days kLimit = year{10000} / January / 1;
    if (tp < kFirst || tp >= kLimit) [[unlikely]] {
        return std::format("{:%Y-%m-%dT%H:%M:%S}Z", tp);
    }
    const auto day_point = floor<days>(tp);
    const year_month_day date{day_point};
    const hh_mm_ss clock{tp - day_point};
    const auto y = static_cast<unsigned>(static_cast<int>(date.year()));
    const auto ms = static_cast<unsigned>(clock.subseconds().count());
    std::string out;
    out.resize_and_overwrite(24, [&](char* dst, std::size_t) noexcept -> std::size_t {
        auto put2 = [dst](int i, unsigned n) noexcept {
            dst[i] = static_cast<char>('0' + n / 10u);
            dst[i + 1] = static_cast<char>('0' + n % 10u);
        };
        put2(0, y / 100u);
        put2(2, y % 100u);
        dst[4] = '-';
        put2(5, static_cast<unsigned>(date.month()));
        dst[7] = '-';
        put2(8, static_cast<unsigned>(date.day()));
        dst[10] = 'T';
        put2(11, static_cast<unsigned>(clock.hours().count()));
        dst[13] = ':';
        put2(14, static_cast<unsigned>(clock.minutes().count()));
        dst[16] = ':';
        put2(17, static_cast<unsigned>(clock.seconds().count()));
        dst[19] = '.';
        dst[20] = static_cast<char>('0' + ms / 100u);
        put2(21, ms % 100u);
        dst[23] = 'Z';
        return 24;
    });
    return out;
}

// Little-endian & Big-endian unaligned load/store (generic template + named aliases)
template <std::integral T, std::endian E>
[[nodiscard]] inline T read_int(const std::uint8_t* p) noexcept {
    std::make_unsigned_t<T> v{};
    std::memcpy(&v, p, sizeof(v));
    if constexpr (sizeof(T) > 1 && std::endian::native != E) v = std::byteswap(v);
    return static_cast<T>(v);
}

template <std::integral T, std::endian E>
inline void write_int(std::uint8_t* p, T val) noexcept {
    auto v = static_cast<std::make_unsigned_t<T>>(val);
    if constexpr (sizeof(T) > 1 && std::endian::native != E) v = std::byteswap(v);
    std::memcpy(p, &v, sizeof(v));
}

[[nodiscard]] inline std::uint16_t read_u16_le(const std::uint8_t* p) noexcept { return read_int<std::uint16_t, std::endian::little>(p); }
[[nodiscard]] inline std::int16_t read_i16_le(const std::uint8_t* p) noexcept { return read_int<std::int16_t, std::endian::little>(p); }
[[nodiscard]] inline std::uint32_t read_u32_le(const std::uint8_t* p) noexcept { return read_int<std::uint32_t, std::endian::little>(p); }
[[nodiscard]] inline std::int32_t read_i32_le(const std::uint8_t* p) noexcept { return read_int<std::int32_t, std::endian::little>(p); }
[[nodiscard]] inline std::uint64_t read_u64_le(const std::uint8_t* p) noexcept { return read_int<std::uint64_t, std::endian::little>(p); }
[[nodiscard]] inline std::int64_t read_i64_le(const std::uint8_t* p) noexcept { return read_int<std::int64_t, std::endian::little>(p); }
inline void write_u16_le(std::uint8_t* p, std::uint16_t v) noexcept { write_int<std::uint16_t, std::endian::little>(p, v); }
inline void write_i16_le(std::uint8_t* p, std::int16_t v) noexcept { write_int<std::int16_t, std::endian::little>(p, v); }
inline void write_u32_le(std::uint8_t* p, std::uint32_t v) noexcept { write_int<std::uint32_t, std::endian::little>(p, v); }
inline void write_i32_le(std::uint8_t* p, std::int32_t v) noexcept { write_int<std::int32_t, std::endian::little>(p, v); }
inline void write_u64_le(std::uint8_t* p, std::uint64_t v) noexcept { write_int<std::uint64_t, std::endian::little>(p, v); }
inline void write_i64_le(std::uint8_t* p, std::int64_t v) noexcept { write_int<std::int64_t, std::endian::little>(p, v); }

[[nodiscard]] inline std::uint16_t read_u16_be(const std::uint8_t* p) noexcept { return read_int<std::uint16_t, std::endian::big>(p); }
[[nodiscard]] inline std::int16_t read_i16_be(const std::uint8_t* p) noexcept { return read_int<std::int16_t, std::endian::big>(p); }
[[nodiscard]] inline std::uint32_t read_u32_be(const std::uint8_t* p) noexcept { return read_int<std::uint32_t, std::endian::big>(p); }
[[nodiscard]] inline std::int32_t read_i32_be(const std::uint8_t* p) noexcept { return read_int<std::int32_t, std::endian::big>(p); }
[[nodiscard]] inline std::uint64_t read_u64_be(const std::uint8_t* p) noexcept { return read_int<std::uint64_t, std::endian::big>(p); }
[[nodiscard]] inline std::int64_t read_i64_be(const std::uint8_t* p) noexcept { return read_int<std::int64_t, std::endian::big>(p); }
inline void write_u16_be(std::uint8_t* p, std::uint16_t v) noexcept { write_int<std::uint16_t, std::endian::big>(p, v); }
inline void write_i16_be(std::uint8_t* p, std::int16_t v) noexcept { write_int<std::int16_t, std::endian::big>(p, v); }
inline void write_u32_be(std::uint8_t* p, std::uint32_t v) noexcept { write_int<std::uint32_t, std::endian::big>(p, v); }
inline void write_i32_be(std::uint8_t* p, std::int32_t v) noexcept { write_int<std::int32_t, std::endian::big>(p, v); }
inline void write_u64_be(std::uint8_t* p, std::uint64_t v) noexcept { write_int<std::uint64_t, std::endian::big>(p, v); }
inline void write_i64_be(std::uint8_t* p, std::int64_t v) noexcept { write_int<std::int64_t, std::endian::big>(p, v); }

// Branchless 256-byte lookup tables for Hex & Base64 / Base64Url
namespace detail {

consteval std::array<std::uint16_t, 256> build_hex_pair_lut() noexcept {
    constexpr char d[] = "0123456789abcdef";
    std::array<std::uint16_t, 256> tbl{};
    for (std::size_t b = 0; b < 256; ++b) {
        auto c0 = static_cast<std::uint16_t>(static_cast<std::uint8_t>(d[b >> 4]));
        auto c1 = static_cast<std::uint16_t>(static_cast<std::uint8_t>(d[b & 0x0Fu]));
        if constexpr (std::endian::native == std::endian::little) {
            tbl[b] = static_cast<std::uint16_t>(c0 | (c1 << 8));
        } else {
            tbl[b] = static_cast<std::uint16_t>((c0 << 8) | c1);
        }
    }
    return tbl;
}

consteval std::array<std::uint8_t, 256> build_hex_decode_lut(bool lower_only) noexcept {
    std::array<std::uint8_t, 256> tbl{};
    tbl.fill(0xFFu);
    for (int c = '0'; c <= '9'; ++c) tbl[static_cast<std::size_t>(c)] = static_cast<std::uint8_t>(c - '0');
    for (int c = 'a'; c <= 'f'; ++c) tbl[static_cast<std::size_t>(c)] = static_cast<std::uint8_t>(c - 'a' + 10);
    if (!lower_only) {
        for (int c = 'A'; c <= 'F'; ++c) tbl[static_cast<std::size_t>(c)] = static_cast<std::uint8_t>(c - 'A' + 10);
    }
    return tbl;
}

consteval std::array<std::uint8_t, 256> build_b64_decode_lut(bool url_safe) noexcept {
    std::array<std::uint8_t, 256> tbl{};
    tbl.fill(0xFFu);
    for (int c = 'A'; c <= 'Z'; ++c) tbl[static_cast<std::size_t>(c)] = static_cast<std::uint8_t>(c - 'A');
    for (int c = 'a'; c <= 'z'; ++c) tbl[static_cast<std::size_t>(c)] = static_cast<std::uint8_t>(c - 'a' + 26);
    for (int c = '0'; c <= '9'; ++c) tbl[static_cast<std::size_t>(c)] = static_cast<std::uint8_t>(c - '0' + 52);
    if (url_safe) {
        tbl[static_cast<std::size_t>('-')] = 62;
        tbl[static_cast<std::size_t>('_')] = 63;
    } else {
        tbl[static_cast<std::size_t>('+')] = 62;
        tbl[static_cast<std::size_t>('/')] = 63;
    }
    return tbl;
}

alignas(64) inline constexpr auto HexPairLut = build_hex_pair_lut();
alignas(64) inline constexpr auto HexDecodeAny = build_hex_decode_lut(false);
alignas(64) inline constexpr auto HexDecodeLower = build_hex_decode_lut(true);
alignas(64) inline constexpr auto B64DecodeStd = build_b64_decode_lut(false);
alignas(64) inline constexpr auto B64DecodeUrl = build_b64_decode_lut(true);

#if defined(__x86_64__)
// These classify public encodings only; cryptographic comparisons must remain
// constant-time. The overlapping final block never reads beyond the input.
template <bool Base64Url>
__attribute__((target("avx2")))
[[nodiscard]] inline bool validate_encoded_chars_avx2(std::string_view s) noexcept {
    using Bytes = char __attribute__((ext_vector_type(32)));
    auto test = [](const char* p) __attribute__((target("avx2"))) noexcept {
        Bytes v;
        std::memcpy(&v, p, 32);
        auto valid = ((v >= '0') & (v <= '9')) |
                     ((v >= 'a') & (v <= (Base64Url ? 'z' : 'f')));
        if constexpr (Base64Url) {
            valid |= ((v >= 'A') & (v <= 'Z')) | (v == '-') | (v == '_');
        }
        return static_cast<unsigned>(__builtin_ia32_pmovmskb256(valid)) == 0xffffffffu;
    };
    const char* const end = s.data() + s.size() - 32;
    for (const char* p = s.data(); p < end; p += 32) {
        if (!test(p)) return false;
    }
    return test(end);
}

template <bool Base64Url>
[[nodiscard]] [[gnu::noinline]] inline bool validate_encoded_chars_x86(std::string_view s) noexcept {
    if (s.size() >= 32 && has_avx2()) return validate_encoded_chars_avx2<Base64Url>(s);
    using Bytes = char __attribute__((ext_vector_type(16)));
    auto test = [](const char* p) noexcept {
        Bytes v;
        std::memcpy(&v, p, 16);
        auto valid = ((v >= '0') & (v <= '9')) |
                     ((v >= 'a') & (v <= (Base64Url ? 'z' : 'f')));
        if constexpr (Base64Url) {
            valid |= ((v >= 'A') & (v <= 'Z')) | (v == '-') | (v == '_');
        }
        return __builtin_ia32_pmovmskb128(valid) == 0xffff;
    };
    const char* const end = s.data() + s.size() - 16;
    for (const char* p = s.data(); p < end; p += 16) {
        if (!test(p)) return false;
    }
    return test(end);
}
#endif

} // namespace detail

// Hex & Base64 / Base64Url
inline void to_lower_hex_into(char* dst, std::span<const std::uint8_t> data) noexcept {
    const std::uint8_t* src = data.data();
    const std::size_t n = data.size();
#if (defined(__aarch64__) || defined(__ARM_NEON)) || ((defined(__x86_64__) || defined(_M_X64)) && defined(__SSSE3__))
    if (n >= 16) {
        detail::to_lower_hex_simd(dst, src, n);
        return;
    }
#endif
    for (std::size_t i = 0; i < n; ++i) {
        std::uint16_t pair = detail::HexPairLut[src[i]];
        std::memcpy(dst + i * 2, &pair, 2);
    }
}

[[nodiscard]] inline std::size_t find_crlfcrlf(std::string_view sv, std::size_t from = 0) noexcept {
    if (from >= sv.size() || sv.size() - from < 4) return std::string_view::npos;
#if (defined(__aarch64__) || defined(__ARM_NEON)) || ((defined(__x86_64__) || defined(_M_X64)) && defined(__SSSE3__))
    const std::size_t rem = sv.size() - from;
    if (rem >= 19) {
#if (defined(__x86_64__) || defined(_M_X64)) && (defined(__clang__) || defined(__GNUC__))
        if (__builtin_expect(rem >= 256 && detail::crlf_use_avx2(), 0)) {
            const std::size_t pos = detail::find_crlfcrlf_avx2(sv.data() + from, rem);
            return (pos == std::string_view::npos) ? std::string_view::npos : (from + pos);
        }
#endif
        const std::size_t pos = detail::find_crlfcrlf_simd(sv.data() + from, rem);
        return (pos == std::string_view::npos) ? std::string_view::npos : (from + pos);
    }
#endif
    return sv.find("\r\n\r\n", from);
}

[[nodiscard]] inline std::size_t find_crlf(std::string_view sv, std::size_t from = 0) noexcept {
    if (from >= sv.size() || sv.size() - from < 2) return std::string_view::npos;
#if (defined(__aarch64__) || defined(__ARM_NEON)) || ((defined(__x86_64__) || defined(_M_X64)) && defined(__SSSE3__))
    const std::size_t rem = sv.size() - from;
    if (rem >= 17) {
#if (defined(__x86_64__) || defined(_M_X64)) && (defined(__clang__) || defined(__GNUC__))
        if (__builtin_expect(rem >= 256 && detail::crlf_use_avx2(), 0)) {
            const std::size_t pos = detail::find_crlf_avx2(sv.data() + from, rem);
            return (pos == std::string_view::npos) ? std::string_view::npos : (from + pos);
        }
#endif
        const std::size_t pos = detail::find_crlf_simd(sv.data() + from, rem);
        return (pos == std::string_view::npos) ? std::string_view::npos : (from + pos);
    }
#endif
    return sv.find("\r\n", from);
}

[[nodiscard]] inline std::string to_lower_hex(std::span<const std::uint8_t> data) {
    std::string out;
    out.resize_and_overwrite(data.size() * 2, [data](char* dst, std::size_t n) noexcept -> std::size_t {
        to_lower_hex_into(dst, data);
        return n;
    });
    return out;
}

[[nodiscard]] inline bool from_hex_into(
    std::string_view hex, std::span<std::uint8_t> dst, bool lower_only = false) noexcept {
    if (hex.size() != dst.size() * 2) [[unlikely]] return false;
    const std::size_t out_len = dst.size();
    const auto* src = reinterpret_cast<const std::uint8_t*>(hex.data());
#if (defined(__aarch64__) || defined(__ARM_NEON)) || ((defined(__x86_64__) || defined(_M_X64)) && defined(__SSSE3__))
    if (out_len >= 16) {
        return detail::from_hex_simd(dst.data(), src, out_len, lower_only);
    }
#endif
    const auto& tbl = lower_only ? detail::HexDecodeLower : detail::HexDecodeAny;
    for (std::size_t i = 0; i < out_len; ++i) {
        std::uint8_t hi = tbl[src[i * 2]];
        std::uint8_t lo = tbl[src[i * 2 + 1]];
        if (((hi | lo) & 0xF0u) != 0) [[unlikely]] return false;
        dst[i] = static_cast<std::uint8_t>((hi << 4) | lo);
    }
    return true;
}

[[nodiscard]] inline std::optional<std::vector<std::uint8_t>> from_hex(std::string_view hex, bool lower_only = false) {
    if ((hex.size() & 1uz) != 0) return std::nullopt;
    std::vector<std::uint8_t> out(hex.size() >> 1);
    if (!from_hex_into(hex, out, lower_only)) [[unlikely]] return std::nullopt;
    return out;
}

[[nodiscard]] inline constexpr bool is_lower_hex(std::string_view s, std::size_t expected_len) noexcept {
    if (s.size() != expected_len) return false;
#if defined(__x86_64__)
    if !consteval {
        if (s.size() >= 16) {
            if (detail::HexDecodeLower[static_cast<std::uint8_t>(s.front())] > 15u) return false;
            return detail::validate_encoded_chars_x86<false>(s);
        }
    }
#endif
    for (char c : s) {
        if (detail::HexDecodeLower[static_cast<std::uint8_t>(c)] > 15u) return false;
    }
    return true;
}

[[nodiscard]] inline constexpr bool is_base64url_chars(std::string_view s) noexcept {
#if defined(__x86_64__)
    if !consteval {
        if (s.size() >= 16) {
            if ((detail::B64DecodeUrl[static_cast<std::uint8_t>(s.front())] & 0xC0u) != 0) return false;
            return detail::validate_encoded_chars_x86<true>(s);
        }
    }
#endif
    for (char c : s) {
        if ((detail::B64DecodeUrl[static_cast<std::uint8_t>(c)] & 0xC0u) != 0) return false;
    }
    return true;
}

[[nodiscard]] inline std::string base64_encode(std::span<const std::uint8_t> data, bool url_safe = false, bool pad = true) {
    static constexpr char std_tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    static constexpr char url_tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    const char* tbl = url_safe ? url_tbl : std_tbl;
    const std::size_t n = data.size();
    const std::size_t full = n / 3;
    const std::size_t rem = n - full * 3;
    const std::size_t out_len = full * 4 + (rem == 0 ? 0 : (pad ? 4 : (rem + 1)));
    std::string out;
    out.resize_and_overwrite(out_len, [&](char* dst, std::size_t) noexcept -> std::size_t {
        const std::uint8_t* src = data.data();
#if (defined(__aarch64__) || defined(__ARM_NEON)) || ((defined(__x86_64__) || defined(_M_X64)) && defined(__SSSE3__))
        if (full >= 8) {
            detail::base64_encode_simd(dst, src, full, url_safe);
            src += full * 3;
            dst += full * 4;
        } else
#endif
        for (std::size_t i = 0; i < full; ++i) {
            std::uint32_t v = (std::uint32_t{src[0]} << 16) | (std::uint32_t{src[1]} << 8) | std::uint32_t{src[2]};
            dst[0] = tbl[(v >> 18) & 0x3Fu];
            dst[1] = tbl[(v >> 12) & 0x3Fu];
            dst[2] = tbl[(v >> 6) & 0x3Fu];
            dst[3] = tbl[v & 0x3Fu];
            src += 3;
            dst += 4;
        }
        if (rem == 1) {
            std::uint32_t v = std::uint32_t{src[0]} << 16;
            dst[0] = tbl[(v >> 18) & 0x3Fu];
            dst[1] = tbl[(v >> 12) & 0x3Fu];
            if (pad) { dst[2] = '='; dst[3] = '='; }
        } else if (rem == 2) {
            std::uint32_t v = (std::uint32_t{src[0]} << 16) | (std::uint32_t{src[1]} << 8);
            dst[0] = tbl[(v >> 18) & 0x3Fu];
            dst[1] = tbl[(v >> 12) & 0x3Fu];
            dst[2] = tbl[(v >> 6) & 0x3Fu];
            if (pad) dst[3] = '=';
        }
        return out_len;
    });
    return out;
}

[[nodiscard]] inline std::string base64url_encode(std::span<const std::uint8_t> data) {
    return base64_encode(data, true, false);
}

[[nodiscard]] inline bool base64_decode_into(
    std::string_view input,
    std::span<std::uint8_t> dst_buf,
    std::size_t& out_len,
    bool url_safe = false,
    bool allow_padding = true) noexcept {
    const auto& tbl = url_safe ? detail::B64DecodeUrl : detail::B64DecodeStd;
    std::size_t len = input.size();
    std::size_t pad = 0;
    if (allow_padding) {
        while (len > 0 && input[len - 1] == '=') { ++pad; --len; }
        if (pad > 2 || (pad > 0 && ((len + pad) & 3uz) != 0)) return false;
    }
    if ((len & 3uz) == 1) return false;

    const std::size_t quads = len >> 2;
    const std::size_t rem = len & 3uz;
    const std::size_t decoded_len = quads * 3 + (rem == 2 ? 1 : (rem == 3 ? 2 : 0));
    if (decoded_len > dst_buf.size()) return false;
    out_len = decoded_len;
    const auto* src = reinterpret_cast<const std::uint8_t*>(input.data());
    std::uint8_t* dst = dst_buf.data();

#if (defined(__aarch64__) || defined(__ARM_NEON)) || ((defined(__x86_64__) || defined(_M_X64)) && defined(__SSSE3__))
    if (quads >= 16) {
        if (!detail::base64_decode_simd(dst, src, quads, url_safe)) [[unlikely]] return false;
        src += quads * 4;
        dst += quads * 3;
    } else
#endif
    for (std::size_t q = 0; q < quads; ++q) {
        std::uint8_t a = tbl[src[0]];
        std::uint8_t b = tbl[src[1]];
        std::uint8_t c = tbl[src[2]];
        std::uint8_t d = tbl[src[3]];
        if (((a | b | c | d) & 0xC0u) != 0) [[unlikely]] return false;
        std::uint32_t v = (std::uint32_t{a} << 18) | (std::uint32_t{b} << 12) |
                          (std::uint32_t{c} << 6) | std::uint32_t{d};
        dst[0] = static_cast<std::uint8_t>(v >> 16);
        dst[1] = static_cast<std::uint8_t>(v >> 8);
        dst[2] = static_cast<std::uint8_t>(v);
        src += 4;
        dst += 3;
    }
    if (rem == 2) {
        std::uint8_t a = tbl[src[0]], b = tbl[src[1]];
        if (((a | b) & 0xC0u) != 0 || (b & 0x0Fu) != 0) return false;
        std::uint32_t v = (std::uint32_t{a} << 18) | (std::uint32_t{b} << 12);
        dst[0] = static_cast<std::uint8_t>(v >> 16);
    } else if (rem == 3) {
        std::uint8_t a = tbl[src[0]], b = tbl[src[1]], c = tbl[src[2]];
        if (((a | b | c) & 0xC0u) != 0 || (c & 0x03u) != 0) return false;
        std::uint32_t v = (std::uint32_t{a} << 18) | (std::uint32_t{b} << 12) | (std::uint32_t{c} << 6);
        dst[0] = static_cast<std::uint8_t>(v >> 16);
        dst[1] = static_cast<std::uint8_t>(v >> 8);
    }
    return true;
}

[[nodiscard]] inline std::optional<std::vector<std::uint8_t>> base64_decode(std::string_view input, bool url_safe = false, bool allow_padding = true) {
    const std::size_t max_len = ((input.size() + 3uz) >> 2) * 3uz;
    std::vector<std::uint8_t> out(max_len);
    std::size_t decoded_len = 0;
    if (!base64_decode_into(input, out, decoded_len, url_safe, allow_padding)) [[unlikely]] return std::nullopt;
    out.resize(decoded_len);
    return out;
}

[[nodiscard]] inline std::optional<std::vector<std::uint8_t>> base64url_decode(std::string_view input) {
    return base64_decode(input, true, false);
}

// ============================================================================
// Low-level Zero-Abstraction Performance Primitives (fused from V1 & V2):
//  1. 128-byte cache-line-padded StripedCounter (eliminates cross-core false sharing
//     on both Apple Silicon 128B and x86_64 64B cache hierarchies)
//  2. Flat Sorted Merged-Interval IpCidrTable (O(log N) binary search, zero heap per lookup)
//  3. Compact Flat Aho-Corasick Multi-Pattern Automaton (single-pass O(len) scan)
// ============================================================================
inline constexpr std::size_t kCacheLine = 128;

struct alignas(kCacheLine) CounterStripe {
    std::atomic<std::uint64_t> value{0};
};

class StripedCounter {
public:
    static constexpr std::size_t NumStripes = 64;

    void add(std::uint64_t delta = 1) noexcept {
        stripes_[thread_stripe()].value.fetch_add(delta, std::memory_order_relaxed);
    }

    [[nodiscard]] std::uint64_t sum() const noexcept {
        std::uint64_t total = 0;
        for (const auto& s : stripes_) {
            total += s.value.load(std::memory_order_relaxed);
        }
        return total;
    }

    void reset() noexcept {
        for (auto& s : stripes_) s.value.store(0, std::memory_order_relaxed);
    }

private:
    static std::size_t thread_stripe() noexcept {
        static std::atomic<std::size_t> next_id{0};
        thread_local const std::size_t id = next_id.fetch_add(1, std::memory_order_relaxed) & (NumStripes - 1);
        return id;
    }
    std::array<CounterStripe, NumStripes> stripes_{};
};

// Zero-allocation, zero-refcount-bounce RCU borrow token for reactor and worker responses.
// Keeps the owning WaitFreeStripedRcu slot quiescent-blocked until either:
//  - the owning flush completes and ~RcuBorrowPin() publishes the per-stripe exit counter
//    (ZERO atomic refcount++ / refcount-- on shared_ptr control blocks across cores!), or
//  - upgrade_and_release() promotes to std::shared_ptr<const void> when escaping the
//    current flush (EAGAIN partial write, HTTP/2/HTTP/3 queues, sendfile, bulk export),
//    releasing the RCU slot immediately. A pin created on a worker may be released on
//    the owning reactor because release is an atomic fetch_add on that stripe.
class RcuBorrowPin {
public:
    using UpgradeFn = std::shared_ptr<const void>(*)(const void* slot_ptr) noexcept;

    constexpr RcuBorrowPin() noexcept = default;
    constexpr RcuBorrowPin(std::atomic<std::uint64_t>* exit_counter,
                           const void* slot_ptr,
                           UpgradeFn upgrade_fn) noexcept
        : exit_counter_(exit_counter), slot_ptr_(slot_ptr), upgrade_fn_(upgrade_fn) {}

    ~RcuBorrowPin() noexcept { release(); }

    RcuBorrowPin(const RcuBorrowPin&) = delete;
    RcuBorrowPin& operator=(const RcuBorrowPin&) = delete;

    RcuBorrowPin(RcuBorrowPin&& o) noexcept
        : exit_counter_(std::exchange(o.exit_counter_, nullptr)),
          slot_ptr_(std::exchange(o.slot_ptr_, nullptr)),
          upgrade_fn_(std::exchange(o.upgrade_fn_, nullptr)) {}

    RcuBorrowPin& operator=(RcuBorrowPin&& o) noexcept {
        if (this != &o) {
            release();
            exit_counter_ = std::exchange(o.exit_counter_, nullptr);
            slot_ptr_ = std::exchange(o.slot_ptr_, nullptr);
            upgrade_fn_ = std::exchange(o.upgrade_fn_, nullptr);
        }
        return *this;
    }

    [[nodiscard]] explicit operator bool() const noexcept { return exit_counter_ != nullptr; }

    void release() noexcept {
        if (exit_counter_) {
            exit_counter_->fetch_add(1ULL, std::memory_order_release);
            exit_counter_ = nullptr;
            slot_ptr_ = nullptr;
            upgrade_fn_ = nullptr;
        }
    }

    [[nodiscard]] std::shared_ptr<const void> clone_shared() const noexcept {
        if (!exit_counter_) return {};
        return upgrade_fn_(slot_ptr_);
    }

    [[nodiscard]] std::shared_ptr<const void> upgrade_and_release() noexcept {
        if (!exit_counter_) return {};
        std::shared_ptr<const void> owned = upgrade_fn_(slot_ptr_);
        release();
        return owned;
    }

private:
    std::atomic<std::uint64_t>* exit_counter_ = nullptr;
    const void* slot_ptr_ = nullptr;
    UpgradeFn upgrade_fn_ = nullptr;
};

// ============================================================================
// Strictly Wait-Free Striped RCU Snapshot Cell (Herlihy O(1) bounded-step reads):
// - Readers execute ZERO loops, ZERO spinlocks (no test_and_set), ZERO CAS retries, ZERO mutexes.
// - Each reader touches ONLY its own 128-byte cache-line-aligned stripe (`head.fetch_add(1)` + `exits[idx].fetch_add(1)`).
// - Reclaimed displaced snapshots can be routed to an off-reactor background reaper callback.
// - Parameterizable stripe/slot footprint (default 64x128 for hot global singletons; smaller e.g. 16x16 for per-snapshot cells).
// ============================================================================
template <typename T, std::size_t NumStripesV = 64, std::size_t NumSlotsV = 128>
class WaitFreeStripedRcu {
    static_assert(NumStripesV >= 1 && (NumStripesV & (NumStripesV - 1)) == 0, "NumStripes must be a power of 2");
    static_assert(NumSlotsV >= 2 && NumSlotsV <= 128, "NumSlots must be in [2, 128]");
public:
    static constexpr std::size_t NumStripes = NumStripesV;
    static constexpr std::size_t NumSlots = NumSlotsV; // top 8 bits of 64-bit head hold slot_idx (0..127); low 56 bits hold entries
    static constexpr std::uint64_t EntryMask = (1ULL << 56) - 1ULL;

    struct alignas(kCacheLine) Stripe {
        mutable std::atomic<std::uint64_t> head{0};
        mutable std::array<std::atomic<std::uint64_t>, NumSlots> exits{};
    };

    struct Slot {
        std::shared_ptr<const T> ptr;
        std::array<std::uint64_t, NumStripes> expected_exits{};
        bool in_use = false;
        bool retired = false;
    };

    struct alignas(kCacheLine) State {
        std::array<Stripe, NumStripes> stripes{};
        std::array<Slot, NumSlots> slots{};
        alignas(kCacheLine) std::atomic<const T*> raw_ptr{nullptr};
        std::atomic<std::uint32_t> retired_count{0};
        std::mutex writer_mu;
        std::size_t active_slot = 0;

        State() noexcept {
            slots[0].in_use = true;
            for (auto& st : stripes) {
                st.head.store(0ULL, std::memory_order_relaxed);
                for (auto& ex : st.exits) ex.store(0ULL, std::memory_order_relaxed);
            }
        }
    };

    WaitFreeStripedRcu() : state_(std::make_unique<State>()) {}
    ~WaitFreeStripedRcu() = default;
    WaitFreeStripedRcu(const WaitFreeStripedRcu&) = delete;
    WaitFreeStripedRcu& operator=(const WaitFreeStripedRcu&) = delete;

    // Strictly wait-free O(1) RAII borrow guard (zero loops, zero spin, zero CAS, zero shared_ptr refcount touch!)
    class ReadGuard {
    public:
        ReadGuard() noexcept = default;
        ReadGuard(const State* st_ptr, std::size_t stripe, std::size_t slot_idx, const T* ptr) noexcept
            : state_(st_ptr), stripe_(stripe), slot_idx_(slot_idx), ptr_(ptr) {}
        ~ReadGuard() noexcept {
            if (state_) {
                state_->stripes[stripe_].exits[slot_idx_].fetch_add(1ULL, std::memory_order_release);
            }
        }
        ReadGuard(const ReadGuard&) = delete;
        ReadGuard& operator=(const ReadGuard&) = delete;
        ReadGuard(ReadGuard&& o) noexcept
            : state_(std::exchange(o.state_, nullptr)), stripe_(o.stripe_), slot_idx_(o.slot_idx_), ptr_(o.ptr_) {}
        ReadGuard& operator=(ReadGuard&& o) noexcept {
            if (this != &o) {
                if (state_) {
                    state_->stripes[stripe_].exits[slot_idx_].fetch_add(1ULL, std::memory_order_release);
                }
                state_ = std::exchange(o.state_, nullptr);
                stripe_ = o.stripe_;
                slot_idx_ = o.slot_idx_;
                ptr_ = o.ptr_;
            }
            return *this;
        }

        [[nodiscard]] const T* get() const noexcept { return ptr_; }
        [[nodiscard]] const T* operator->() const noexcept { return ptr_; }
        [[nodiscard]] explicit operator bool() const noexcept { return ptr_ != nullptr; }

        [[nodiscard]] RcuBorrowPin detach_pin() noexcept {
            if (!state_) return {};
            auto* ex = &state_->stripes[stripe_].exits[slot_idx_];
            const void* sl = static_cast<const void*>(&state_->slots[slot_idx_].ptr);
            state_ = nullptr;
            return RcuBorrowPin(ex, sl, &upgrade_slot_owner);
        }

        [[nodiscard]] std::shared_ptr<const T> to_shared() const noexcept {
            if (!state_) return {};
            return state_->slots[slot_idx_].ptr;
        }

        [[nodiscard]] bool matches_owner(const std::weak_ptr<const T>& expected) const noexcept {
            if (!state_ || !ptr_) return false;
            // The slot keeps its shared owner until this guard publishes its exit.
            const auto& owner = state_->slots[slot_idx_].ptr;
            if (owner.owner_before(expected) || expected.owner_before(owner)) return false;
            const std::weak_ptr<const T> empty;
            return owner.owner_before(empty) || empty.owner_before(owner);
        }

    private:
        static std::shared_ptr<const void> upgrade_slot_owner(const void* slot_ptr) noexcept {
            return *static_cast<const std::shared_ptr<const T>*>(slot_ptr);
        }

        const State* state_ = nullptr;
        std::size_t stripe_ = 0;
        std::size_t slot_idx_ = 0;
        const T* ptr_ = nullptr;
    };

    [[nodiscard]] ReadGuard read_guard() const noexcept {
        const State* s = state_.get();
        const std::size_t st = thread_stripe();
        const std::uint64_t h = s->stripes[st].head.fetch_add(1ULL, std::memory_order_acquire);
        const std::size_t idx = static_cast<std::size_t>(h >> 56);
        const T* p = s->slots[idx].ptr.get();
        return ReadGuard(s, st, idx, p);
    }

    // Strictly wait-free O(1) shared_ptr load (zero loops, zero spin, zero CAS!)
    [[nodiscard]] std::shared_ptr<const T> load() const noexcept {
        const State* s = state_.get();
        const std::size_t st = thread_stripe();
        const std::uint64_t h = s->stripes[st].head.fetch_add(1ULL, std::memory_order_acquire);
        const std::size_t idx = static_cast<std::size_t>(h >> 56);
        std::shared_ptr<const T> out = s->slots[idx].ptr;
        s->stripes[st].exits[idx].fetch_add(1ULL, std::memory_order_release);
        return out;
    }

    [[nodiscard]] const T* raw_current() const noexcept {
        return state_->raw_ptr.load(std::memory_order_acquire);
    }

    template <typename ReclaimFn>
    void store(std::shared_ptr<const T> next, ReclaimFn&& on_reclaim) noexcept {
        State& s = *state_;
        std::lock_guard lk(s.writer_mu);
        reclaim_quiescent_locked(s, on_reclaim);

        std::size_t next_idx = find_free_slot_locked(s);
        while (next_idx == NumSlots) {
            std::this_thread::yield();
            reclaim_quiescent_locked(s, on_reclaim);
            next_idx = find_free_slot_locked(s);
        }

        s.slots[next_idx].ptr = std::move(next);
        s.slots[next_idx].in_use = true;
        s.slots[next_idx].retired = false;
        for (std::size_t st = 0; st < NumStripes; ++st) {
            s.stripes[st].exits[next_idx].store(0ULL, std::memory_order_relaxed);
        }

        const std::size_t prev_idx = s.active_slot;
        s.active_slot = next_idx;
        s.raw_ptr.store(s.slots[next_idx].ptr.get(), std::memory_order_release);

        const std::uint64_t new_head = static_cast<std::uint64_t>(next_idx) << 56;
        for (std::size_t st = 0; st < NumStripes; ++st) {
            const std::uint64_t old_h = s.stripes[st].head.exchange(new_head, std::memory_order_acq_rel);
            s.slots[prev_idx].expected_exits[st] = old_h & EntryMask;
        }
        s.slots[prev_idx].retired = true;
        s.retired_count.fetch_add(1u, std::memory_order_release);

        reclaim_quiescent_locked(s, on_reclaim);
    }

    void store(std::shared_ptr<const T> next) noexcept {
        store(std::move(next), [](std::shared_ptr<const T>) noexcept {});
    }

    [[nodiscard]] bool has_retired() const noexcept {
        return state_->retired_count.load(std::memory_order_acquire) != 0u;
    }

    template <typename ReclaimFn>
    std::size_t try_reclaim_retired(ReclaimFn&& on_reclaim) noexcept {
        State& s = *state_;
        if (s.retired_count.load(std::memory_order_acquire) == 0u) return 0;
        std::lock_guard lk(s.writer_mu);
        return reclaim_quiescent_locked(s, on_reclaim);
    }

    template <typename ReclaimFn>
    void reset_all(ReclaimFn&& on_reclaim) noexcept {
        State& s = *state_;
        std::lock_guard lk(s.writer_mu);
        s.raw_ptr.store(nullptr, std::memory_order_release);
        for (auto& sl : s.slots) {
            if (sl.ptr) {
                auto obj = std::move(sl.ptr);
                on_reclaim(std::move(obj));
            }
            sl.in_use = false;
            sl.retired = false;
        }
        s.retired_count.store(0u, std::memory_order_release);
    }

private:
    static std::size_t thread_stripe() noexcept {
        static std::atomic<std::size_t> next_id{0};
        thread_local const std::size_t id = next_id.fetch_add(1, std::memory_order_relaxed) & (NumStripes - 1);
        return id;
    }

    static std::size_t find_free_slot_locked(const State& s) noexcept {
        for (std::size_t i = 0; i < NumSlots; ++i) {
            if (!s.slots[i].in_use) return i;
        }
        return NumSlots;
    }

    template <typename ReclaimFn>
    static std::size_t reclaim_quiescent_locked(State& s, ReclaimFn&& on_reclaim) noexcept {
        std::size_t reclaimed = 0;
        for (std::size_t i = 0; i < NumSlots; ++i) {
            Slot& sl = s.slots[i];
            if (!sl.in_use || !sl.retired) continue;
            bool quiescent = true;
            for (std::size_t st = 0; st < NumStripes; ++st) {
                if (s.stripes[st].exits[i].load(std::memory_order_acquire) != sl.expected_exits[st]) {
                    quiescent = false;
                    break;
                }
            }
            if (quiescent) {
                std::shared_ptr<const T> displaced = std::move(sl.ptr);
                sl.in_use = false;
                sl.retired = false;
                s.retired_count.fetch_sub(1u, std::memory_order_release);
                if (displaced) {
                    on_reclaim(std::move(displaced));
                    ++reclaimed;
                }
            }
        }
        return reclaimed;
    }

    std::unique_ptr<State> state_;
};

// ============================================================================
// Wait-Free Producer Lock-Free MPSC FIFO Queue (Vyukov intrusive stub-node queue
// with bounded lock-free SPMC Vyukov node-recycling ring):
// - Steady state executes ZERO heap malloc/free calls across producer/consumer handoffs.
// - Strictly FIFO at unbounded depth (automatically spills/releases beyond PoolCap=1024).
// - Zero ABA (64-bit monotonic sequence numbers); safe for arbitrary move-only types.
// ============================================================================
template <typename T>
class LockFreeMpscQueue {
    struct Node {
        std::atomic<Node*> next{nullptr};
        std::uint8_t origin_shard = 0;
        bool has_value = false;
        alignas(T) unsigned char storage[sizeof(T)]; // Only read during T's lifetime.

        Node() noexcept = default;
        template <typename... Args>
        explicit Node(std::in_place_t, Args&&... args) {
            std::construct_at(reinterpret_cast<T*>(storage), std::forward<Args>(args)...);
            has_value = true;
        }
        ~Node() noexcept {
            if (has_value) std::destroy_at(std::launder(reinterpret_cast<T*>(storage)));
        }
        T* ptr() noexcept { return std::launder(reinterpret_cast<T*>(storage)); }
    };

    static constexpr std::size_t PoolShards = 8;
    static constexpr std::size_t ShardCap = 32;
    static constexpr std::size_t ShardMask = ShardCap - 1;

    struct alignas(kCacheLine) PoolSlot {
        std::atomic<std::size_t> seq{0};
        Node* ptr = nullptr;
    };

    struct alignas(kCacheLine) PoolShard {
        alignas(kCacheLine) std::atomic<std::size_t> take_pos{0};
        alignas(kCacheLine) std::size_t put_pos = 0; // consumer-only
        std::array<PoolSlot, ShardCap> slots{};

        PoolShard() noexcept {
            for (std::size_t i = 0; i < ShardCap; ++i) {
                slots[i].seq.store(i, std::memory_order_relaxed);
            }
        }
    };

    static std::size_t producer_pool_shard() noexcept {
        static std::atomic<std::size_t> next_id{0};
        thread_local const std::size_t id = next_id.fetch_add(1, std::memory_order_relaxed) & (PoolShards - 1);
        return id;
    }

    template <typename... Args>
    Node* acquire_node(Args&&... args) {
        const std::size_t shard_idx = producer_pool_shard();
        if (free_pools_) [[likely]] {
            PoolShard& sh = free_pools_[shard_idx];
            std::size_t pos = sh.take_pos.load(std::memory_order_relaxed);
            auto& slot = sh.slots[pos & ShardMask];
            const std::size_t seq = slot.seq.load(std::memory_order_acquire);
            if (seq == pos + 1 &&
                sh.take_pos.compare_exchange_strong(pos, pos + 1, std::memory_order_relaxed)) [[likely]] {
                std::unique_ptr<Node> n(slot.ptr);
                slot.seq.store(pos + ShardCap, std::memory_order_release);
                n->next.store(nullptr, std::memory_order_relaxed);
                n->origin_shard = static_cast<std::uint8_t>(shard_idx);
                std::construct_at(reinterpret_cast<T*>(n->storage), std::forward<Args>(args)...);
                n->has_value = true;
                return n.release();
            }
        }
        Node* n = new Node(std::in_place, std::forward<Args>(args)...);
        n->origin_shard = static_cast<std::uint8_t>(shard_idx);
        return n;
    }

    // The single consumer returns each spare node to its producer shard.
    void recycle_node(Node* n) noexcept {
        if (free_pools_) [[likely]] {
            PoolShard& sh = free_pools_[n->origin_shard & (PoolShards - 1)];
            const std::size_t pos = sh.put_pos;
            auto& slot = sh.slots[pos & ShardMask];
            if (slot.seq.load(std::memory_order_acquire) == pos) [[likely]] {
                sh.put_pos = pos + 1;
                slot.ptr = n;
                slot.seq.store(pos + 1, std::memory_order_release);
                return;
            }
        }
        delete n;
    }

    // A nested drain can advance the tail again, but must not recycle a
    // live callback's node. Its guard recycles it on return or unwind.
    template <bool WaitForLinks, bool Bounded = false, typename Fn>
    std::size_t consume(Fn& fn, std::size_t limit = 0) {
        struct ItemGuard {
            LockFreeMpscQueue& queue;
            Node* node;
            ~ItemGuard() noexcept {
                std::destroy_at(node->ptr());
                node->has_value = false;
                if (node != queue.tail_) queue.recycle_node(node);
            }
        };
        std::size_t count = 0;
        for (;;) {
            if constexpr (Bounded) {
                if (count == limit) return count;
            }
            Node* previous = tail_;
            Node* next = previous->next.load(std::memory_order_acquire);
            if (!next) {
                if constexpr (WaitForLinks) {
                    if (previous != head_.load(std::memory_order_acquire)) {
                        std::this_thread::yield();
                        continue;
                    }
                }
                return count;
            }
            tail_ = next;
            if (!previous->has_value) recycle_node(previous);
            ItemGuard guard{*this, next};
            fn(*next->ptr());
            ++count;
        }
    }

public:
    LockFreeMpscQueue() {
        free_pools_ = std::make_unique<PoolShard[]>(PoolShards);
        Node* stub = new Node;
        head_.store(stub, std::memory_order_relaxed);
        tail_ = stub;
    }

    ~LockFreeMpscQueue() noexcept {
        drain([](T&) noexcept {});
        delete tail_;
        if (free_pools_) {
            for (std::size_t s = 0; s < PoolShards; ++s) {
                PoolShard& sh = free_pools_[s];
                std::size_t pos = sh.take_pos.load(std::memory_order_relaxed);
                while (pos != sh.put_pos) {
                    auto& slot = sh.slots[pos & ShardMask];
                    if (slot.seq.load(std::memory_order_acquire) == pos + 1) {
                        delete slot.ptr;
                    }
                    ++pos;
                }
            }
        }
    }

    LockFreeMpscQueue(const LockFreeMpscQueue&) = delete;
    LockFreeMpscQueue& operator=(const LockFreeMpscQueue&) = delete;

    template <typename... Args>
    void emplace(Args&&... args) {
        Node* n = acquire_node(std::forward<Args>(args)...);
        Node* prev = head_.exchange(n, std::memory_order_acq_rel);
        prev->next.store(n, std::memory_order_release);
    }

    void push(T val) { emplace(std::move(val)); }

    // Lock-free approximate emptiness check (exact when called on consumer thread with no concurrent pushes)
    [[nodiscard]] bool empty_approx() const noexcept {
        return tail_ == head_.load(std::memory_order_acquire);
    }

    // Strictly wait-free consumer-side readiness probe: touches only tail_->next (zero contention with head_).
    [[nodiscard]] bool has_ready() const noexcept {
        return tail_->next.load(std::memory_order_acquire) != nullptr;
    }

    // Never spin if a producer was preempted between exchange and link.
    template <typename Fn>
    std::size_t try_drain(Fn&& fn) {
        return consume<false>(fn);
    }

    // Preserve FIFO and callback lifetimes, but leave excess work for the next turn.
    template <typename Fn>
    std::size_t try_drain_bounded(std::size_t limit, Fn&& fn) {
        return consume<false, true>(fn, limit);
    }

    // During shutdown wait for any in-flight link to finish.
    template <typename Fn>
    std::size_t drain(Fn&& fn) {
        return consume<true>(fn);
    }

private:
    alignas(kCacheLine) std::atomic<Node*> head_{nullptr};
    alignas(kCacheLine) Node* tail_ = nullptr;
    std::unique_ptr<PoolShard[]> free_pools_;
};

// Cache-friendly open-addressed flat integer map (dense entries + flat uint32_t hash table, zero per-node heap allocs).
// Supports the full range of integral keys (including 0, negative values, INT_MIN, INT_MAX) with order-independent equality.
template <std::integral K, typename V>
class FlatIntMap {
public:
    using key_type = K;
    using mapped_type = V;
    using value_type = std::pair<K, V>;
    using iterator = value_type*;
    using const_iterator = const value_type*;

    FlatIntMap() = default;

    [[nodiscard]] iterator begin() noexcept { return entries_.data(); }
    [[nodiscard]] iterator end() noexcept { return entries_.data() + entries_.size(); }
    [[nodiscard]] const_iterator begin() const noexcept { return entries_.data(); }
    [[nodiscard]] const_iterator end() const noexcept { return entries_.data() + entries_.size(); }
    [[nodiscard]] const_iterator cbegin() const noexcept { return entries_.data(); }
    [[nodiscard]] const_iterator cend() const noexcept { return entries_.data() + entries_.size(); }

    [[nodiscard]] std::size_t size() const noexcept { return entries_.size(); }
    [[nodiscard]] bool empty() const noexcept { return entries_.empty(); }

    void clear() noexcept {
        entries_.clear();
        std::fill(table_.begin(), table_.end(), 0u);
    }

    void reserve(std::size_t n) {
        if (n == 0) return;
        entries_.reserve(n);
        const std::size_t target = next_pow2(std::max<std::size_t>(16, n * 2));
        if (target > table_.size()) rehash(target);
    }

    [[nodiscard]] iterator find(K key) noexcept {
        if (table_.empty()) return end();
        const std::size_t mask = table_.size() - 1;
        std::size_t slot = hash_key(key) & mask;
        while (true) {
            const std::uint32_t idx1 = table_[slot];
            if (idx1 == 0) return end();
            value_type& e = entries_[idx1 - 1];
            if (e.first == key) return &e;
            slot = (slot + 1) & mask;
        }
    }

    [[nodiscard]] const_iterator find(K key) const noexcept {
        if (table_.empty()) return end();
        const std::size_t mask = table_.size() - 1;
        std::size_t slot = hash_key(key) & mask;
        while (true) {
            const std::uint32_t idx1 = table_[slot];
            if (idx1 == 0) return end();
            const value_type& e = entries_[idx1 - 1];
            if (e.first == key) return &e;
            slot = (slot + 1) & mask;
        }
    }

    [[nodiscard]] bool contains(K key) const noexcept { return find(key) != end(); }

    [[nodiscard]] V& at(K key) {
        auto it = find(key);
        if (it == end()) throw std::out_of_range("FlatIntMap::at: key not found");
        return it->second;
    }

    [[nodiscard]] const V& at(K key) const {
        auto it = find(key);
        if (it == end()) throw std::out_of_range("FlatIntMap::at: key not found");
        return it->second;
    }

    template <typename... Args>
    std::pair<iterator, bool> emplace(K key, Args&&... args) {
        ensure_for_insert();
        const std::size_t mask = table_.size() - 1;
        std::size_t slot = hash_key(key) & mask;
        while (true) {
            const std::uint32_t idx1 = table_[slot];
            if (idx1 == 0) {
                entries_.emplace_back(std::piecewise_construct,
                    std::forward_as_tuple(key),
                    std::forward_as_tuple(std::forward<Args>(args)...));
                table_[slot] = static_cast<std::uint32_t>(entries_.size());
                return {&entries_.back(), true};
            }
            value_type& e = entries_[idx1 - 1];
            if (e.first == key) return {&e, false};
            slot = (slot + 1) & mask;
        }
    }

    V& operator[](K key) {
        ensure_for_insert();
        const std::size_t mask = table_.size() - 1;
        std::size_t slot = hash_key(key) & mask;
        while (true) {
            const std::uint32_t idx1 = table_[slot];
            if (idx1 == 0) {
                entries_.emplace_back(key, V{});
                table_[slot] = static_cast<std::uint32_t>(entries_.size());
                return entries_.back().second;
            }
            value_type& e = entries_[idx1 - 1];
            if (e.first == key) return e.second;
            slot = (slot + 1) & mask;
        }
    }

    [[nodiscard]] bool operator==(const FlatIntMap& other) const {
        if (entries_.size() != other.entries_.size()) return false;
        for (const auto& [k, v] : entries_) {
            const auto it = other.find(k);
            if (it == other.end() || !(it->second == v)) return false;
        }
        return true;
    }

private:
    static constexpr std::size_t hash_key(K key) noexcept {
        std::uint64_t x = static_cast<std::uint64_t>(static_cast<std::make_unsigned_t<K>>(key));
        x = (x ^ (x >> 16)) * 0x9E3779B97F4A7C15ULL;
        return static_cast<std::size_t>(x ^ (x >> 32));
    }

    static constexpr std::size_t next_pow2(std::size_t v) noexcept {
        if (v <= 16) return 16;
        return std::bit_ceil(v);
    }

    void ensure_for_insert() {
        if (table_.empty()) {
            rehash(16);
        } else if ((entries_.size() + 1) * 2 > table_.size()) {
            rehash(table_.size() * 2);
        }
    }

    void rehash(std::size_t new_cap) {
        table_.assign(new_cap, 0u);
        const std::size_t mask = new_cap - 1;
        for (std::size_t i = 0; i < entries_.size(); ++i) {
            std::size_t slot = hash_key(entries_[i].first) & mask;
            while (table_[slot] != 0) slot = (slot + 1) & mask;
            table_[slot] = static_cast<std::uint32_t>(i + 1);
        }
    }

    std::vector<value_type> entries_;
    std::vector<std::uint32_t> table_;
};

// Transparent hash for zero-allocation std::string_view lookup in unordered_map / ShardedLruCache
struct TransparentStringHash {
    using is_transparent = void;

    [[nodiscard]] static inline std::uint64_t wy_mix(std::uint64_t a, std::uint64_t b) noexcept {
        const unsigned __int128 r = static_cast<unsigned __int128>(a) * static_cast<unsigned __int128>(b);
        return static_cast<std::uint64_t>(r) ^ static_cast<std::uint64_t>(r >> 64);
    }

    [[nodiscard]] static inline std::size_t hash_bytes(const char* p, std::size_t len) noexcept {
        constexpr std::uint64_t s0 = 0xA0761D6478BD642FULL;
        constexpr std::uint64_t s1 = 0xE7037ED1A0B428DBULL;
        std::uint64_t seed = 0x9E3779B97F4A7C15ULL ^ s0;
        std::uint64_t a = 0, b = 0;
        if (len <= 16) [[likely]] {
            if (len >= 4) {
                std::uint32_t x0, x1, x2, x3;
                const std::size_t mid = (len >> 3) << 2;
                std::memcpy(&x0, p, 4);
                std::memcpy(&x1, p + mid, 4);
                std::memcpy(&x2, p + len - 4, 4);
                std::memcpy(&x3, p + len - 4 - mid, 4);
                a = (static_cast<std::uint64_t>(x0) << 32) | x1;
                b = (static_cast<std::uint64_t>(x2) << 32) | x3;
            } else if (len > 0) {
                a = (static_cast<std::uint64_t>(static_cast<std::uint8_t>(p[0])) << 16) |
                    (static_cast<std::uint64_t>(static_cast<std::uint8_t>(p[len >> 1])) << 8) |
                    static_cast<std::uint64_t>(static_cast<std::uint8_t>(p[len - 1]));
            }
        } else {
            std::size_t rem = len;
            const char* cur = p;
            while (rem > 16) {
                std::uint64_t w0, w1;
                std::memcpy(&w0, cur, 8);
                std::memcpy(&w1, cur + 8, 8);
                seed = wy_mix(w0 ^ s1, w1 ^ seed);
                cur += 16;
                rem -= 16;
            }
            std::memcpy(&a, p + len - 16, 8);
            std::memcpy(&b, p + len - 8, 8);
        }
        return static_cast<std::size_t>(wy_mix(s1 ^ len, wy_mix(a ^ s1, b ^ seed)));
    }

    [[nodiscard]] std::size_t operator()(std::string_view sv) const noexcept {
        return hash_bytes(sv.data(), sv.size());
    }
    [[nodiscard]] std::size_t operator()(const std::string& s) const noexcept {
        return hash_bytes(s.data(), s.size());
    }
    [[nodiscard]] std::size_t operator()(const char* s) const noexcept {
        return hash_bytes(s, std::char_traits<char>::length(s));
    }
};

inline void cpu_pause() noexcept {
#if defined(__aarch64__) || defined(__arm__)
    asm volatile("isb" ::: "memory");
#elif defined(__x86_64__) || defined(_M_X64) || defined(__i386__)
    asm volatile("pause" ::: "memory");
#else
    std::this_thread::yield();
#endif
}

// 4-byte 3-state futex/ulock parking mutex (0 = unlocked, 1 = locked uncontended,
// 2 = locked with parked waiters). Single atomic acquire/release when uncontended;
// short spin then OS wait()/notify_one() under contention (zero CPU burn under oversubscription).
class FastParkingMutex {
public:
    void lock() noexcept {
        std::uint32_t expected = 0;
        if (state_.compare_exchange_strong(expected, 1, std::memory_order_acquire, std::memory_order_relaxed)) [[likely]] {
            return;
        }
        lock_slow();
    }

    [[nodiscard]] bool try_lock() noexcept {
        std::uint32_t expected = 0;
        return state_.compare_exchange_strong(expected, 1, std::memory_order_acquire, std::memory_order_relaxed);
    }

    void unlock() noexcept {
        if (state_.exchange(0, std::memory_order_release) == 2) [[unlikely]] {
            state_.notify_one();
        }
    }

private:
    [[gnu::noinline]] void lock_slow() noexcept {
        for (int spin = 0; spin < 32; ++spin) {
            if (state_.load(std::memory_order_relaxed) == 0) {
                std::uint32_t expected = 0;
                if (state_.compare_exchange_weak(expected, 1, std::memory_order_acquire, std::memory_order_relaxed)) {
                    return;
                }
            }
            cpu_pause();
        }
        while (state_.exchange(2, std::memory_order_acquire) != 0) {
            state_.wait(2, std::memory_order_relaxed);
        }
    }

    std::atomic<std::uint32_t> state_{0};
};

// Generic Bounded Sharded LRU Cache (flat intrusive zero-node pool + open-addressed backward-shift index,
// count- or weight-bounded, optional nonblocking try_lock, heterogeneous lookup & SingleFlight)
template <typename K, typename V, std::size_t NumShards = 1, typename Hash = std::hash<K>, bool SingleFlight = false, typename KeyEq = std::equal_to<K>>
class ShardedLruCache {
    static_assert(NumShards >= 1 && (NumShards & (NumShards - 1)) == 0, "NumShards must be a power of 2");
    static constexpr std::uint32_t kNil = ~std::uint32_t{0};
    static constexpr unsigned kShardShift = static_cast<unsigned>(std::countr_zero(NumShards));

    struct Empty {};
    struct InFlight {
        std::mutex mu;
        std::condition_variable cv;
        bool done = false;
        V val{};
        std::exception_ptr err;
    };
    struct Slot {
        K key{};
        V value{};
        std::size_t weight = 0;
        std::size_t hash = 0;
        std::uint32_t prev = kNil;
        std::uint32_t next = kNil;
        bool occupied = false;
    };
    struct alignas(kCacheLine) Shard {
        mutable FastParkingMutex mu;
        std::vector<Slot> slots;
        std::vector<std::uint32_t> ht; // open-addressed power-of-2 table storing (slot_idx + 1), 0 = empty
        std::uint32_t head = kNil;
        std::uint32_t tail = kNil;
        std::uint32_t free_head = kNil;
        std::size_t count = 0;
        std::size_t current_weight = 0;
        [[no_unique_address]] std::conditional_t<SingleFlight, std::unordered_map<K, std::shared_ptr<InFlight>, Hash, KeyEq>, Empty> pending{};
    };

    [[nodiscard]] Shard& shard_for_hash(std::size_t h) const noexcept {
        if constexpr (NumShards == 1) return shards_[0];
        else return shards_[h & (NumShards - 1)];
    }

    [[nodiscard]] static inline std::size_t bucket_for_hash(std::size_t h, std::size_t mask) noexcept {
        const std::size_t mixed = (h >> kShardShift) ^ (h * static_cast<std::size_t>(0x9E3779B97F4A7C15ULL));
        return mixed & mask;
    }

    static void rehash_locked(Shard& sh, std::size_t new_cap) {
        sh.ht.assign(new_cap, 0u);
        const std::size_t mask = new_cap - 1;
        for (std::uint32_t idx = sh.head; idx != kNil; idx = sh.slots[idx].next) {
            std::size_t b = bucket_for_hash(sh.slots[idx].hash, mask);
            while (sh.ht[b] != 0u) b = (b + 1) & mask;
            sh.ht[b] = idx + 1u;
        }
    }

    template <typename KeyLike>
    [[nodiscard]] static std::pair<std::uint32_t, std::size_t> find_locked(
        const Shard& sh, const KeyLike& key, std::size_t h) noexcept {
        if (sh.ht.empty()) return {kNil, 0};
        const std::size_t mask = sh.ht.size() - 1;
        std::size_t b = bucket_for_hash(h, mask);
        const KeyEq eq{};
        for (;;) {
            const std::uint32_t enc = sh.ht[b];
            if (enc == 0u) return {kNil, b};
            const std::uint32_t idx = enc - 1u;
            const Slot& s = sh.slots[idx];
            if (s.hash == h && eq(s.key, key)) return {idx, b};
            b = (b + 1) & mask;
        }
    }

    static void unlink_locked(Shard& sh, std::uint32_t idx) noexcept {
        Slot& s = sh.slots[idx];
        const std::uint32_t p = s.prev;
        const std::uint32_t n = s.next;
        if (p != kNil) sh.slots[p].next = n;
        else sh.head = n;
        if (n != kNil) sh.slots[n].prev = p;
        else sh.tail = p;
        s.prev = kNil;
        s.next = kNil;
    }

    static void link_front_locked(Shard& sh, std::uint32_t idx) noexcept {
        Slot& s = sh.slots[idx];
        s.prev = kNil;
        s.next = sh.head;
        if (sh.head != kNil) sh.slots[sh.head].prev = idx;
        else sh.tail = idx;
        sh.head = idx;
    }

    static void move_to_front_locked(Shard& sh, std::uint32_t idx) noexcept {
        if (idx == sh.head) [[likely]] return;
        unlink_locked(sh, idx);
        link_front_locked(sh, idx);
    }

    static void ht_erase_bucket_locked(Shard& sh, std::size_t b) noexcept {
        const std::size_t mask = sh.ht.size() - 1;
        std::size_t cur = b;
        std::size_t nxt = (cur + 1) & mask;
        while (sh.ht[nxt] != 0u) {
            const std::size_t home = bucket_for_hash(sh.slots[sh.ht[nxt] - 1u].hash, mask);
            if (((cur - home) & mask) < ((nxt - home) & mask)) {
                sh.ht[cur] = sh.ht[nxt];
                cur = nxt;
            }
            nxt = (nxt + 1) & mask;
        }
        sh.ht[cur] = 0u;
    }

    static void erase_slot_locked(Shard& sh, std::uint32_t idx, std::size_t bucket) noexcept {
        Slot& s = sh.slots[idx];
        sh.current_weight = (s.weight <= sh.current_weight) ? (sh.current_weight - s.weight) : 0;
        unlink_locked(sh, idx);
        ht_erase_bucket_locked(sh, bucket);
        s.key = K{};
        s.value = V{};
        s.weight = 0;
        s.hash = 0;
        s.occupied = false;
        s.next = sh.free_head;
        sh.free_head = idx;
        --sh.count;
    }

    static void erase_by_idx_locked(Shard& sh, std::uint32_t idx) noexcept {
        const std::size_t mask = sh.ht.size() - 1;
        std::size_t b = bucket_for_hash(sh.slots[idx].hash, mask);
        while (sh.ht[b] != idx + 1u) b = (b + 1) & mask;
        erase_slot_locked(sh, idx, b);
    }

    void insert_locked(Shard& sh, K key, V val, std::size_t weight, std::size_t h) const {
        if (weight > max_weight_per_shard_) return;
        if (auto [existing, bucket] = find_locked(sh, key, h); existing != kNil) {
            erase_slot_locked(sh, existing, bucket);
        }
        while (sh.current_weight + weight > max_weight_per_shard_ && sh.tail != kNil) {
            erase_by_idx_locked(sh, sh.tail);
        }
        if (sh.ht.empty()) {
            rehash_locked(sh, 16);
        } else if ((sh.count + 1) * 2 >= sh.ht.size()) {
            rehash_locked(sh, sh.ht.size() * 2);
        }
        std::uint32_t idx = kNil;
        if (sh.free_head != kNil) {
            idx = sh.free_head;
            sh.free_head = sh.slots[idx].next;
        } else {
            idx = static_cast<std::uint32_t>(sh.slots.size());
            sh.slots.emplace_back();
        }
        Slot& s = sh.slots[idx];
        s.key = std::move(key);
        s.value = std::move(val);
        s.weight = weight;
        s.hash = h;
        s.prev = kNil;
        s.next = kNil;
        s.occupied = true;
        link_front_locked(sh, idx);
        const std::size_t mask = sh.ht.size() - 1;
        std::size_t b = bucket_for_hash(h, mask);
        while (sh.ht[b] != 0u) b = (b + 1) & mask;
        sh.ht[b] = idx + 1u;
        sh.current_weight += weight;
        ++sh.count;
    }

public:
    explicit ShardedLruCache(std::size_t max_weight_per_shard) noexcept
        : max_weight_per_shard_(std::max<std::size_t>(1, max_weight_per_shard)) {}

    template <typename KeyLike = K>
    [[nodiscard]] std::optional<V> try_get_nonblocking(const KeyLike& key) const noexcept {
        const std::size_t h = Hash{}(key);
        Shard& sh = shard_for_hash(h);
        std::unique_lock lk(sh.mu, std::try_to_lock);
        if (!lk.owns_lock()) return std::nullopt;
        const auto [idx, bucket] = find_locked(sh, key, h);
        (void)bucket;
        if (idx == kNil) return std::nullopt;
        return sh.slots[idx].value;
    }

    template <typename KeyLike = K>
    [[nodiscard]] std::optional<V> get(const KeyLike& key) const {
        const std::size_t h = Hash{}(key);
        Shard& sh = shard_for_hash(h);
        std::lock_guard lk(sh.mu);
        const auto [idx, bucket] = find_locked(sh, key, h);
        (void)bucket;
        if (idx == kNil) return std::nullopt;
        move_to_front_locked(sh, idx);
        return sh.slots[idx].value;
    }

    template <typename KeyLike, typename ValidFn>
    [[nodiscard]] std::optional<V> get_if(const KeyLike& key, ValidFn&& is_valid) const {
        const std::size_t h = Hash{}(key);
        Shard& sh = shard_for_hash(h);
        std::lock_guard lk(sh.mu);
        const auto [idx, bucket] = find_locked(sh, key, h);
        if (idx == kNil) return std::nullopt;
        if (!is_valid(sh.slots[idx].value)) {
            erase_slot_locked(sh, idx, bucket);
            return std::nullopt;
        }
        move_to_front_locked(sh, idx);
        return sh.slots[idx].value;
    }

    template <typename KeyLike, typename ValidFn, typename ProjectFn>
    [[nodiscard]] auto get_if_map(const KeyLike& key, ValidFn&& is_valid, ProjectFn&& project) const
        -> std::optional<std::remove_cvref_t<decltype(project(std::declval<const V&>()))>> {
        using OutT = std::remove_cvref_t<decltype(project(std::declval<const V&>()))>;
        const std::size_t h = Hash{}(key);
        Shard& sh = shard_for_hash(h);
        std::lock_guard lk(sh.mu);
        const auto [idx, bucket] = find_locked(sh, key, h);
        if (idx == kNil) return std::nullopt;
        if (!is_valid(sh.slots[idx].value)) {
            erase_slot_locked(sh, idx, bucket);
            return std::nullopt;
        }
        move_to_front_locked(sh, idx);
        return std::optional<OutT>(std::in_place, project(sh.slots[idx].value));
    }

    void put(K key, V val, std::size_t weight = 1) {
        const std::size_t h = Hash{}(key);
        Shard& sh = shard_for_hash(h);
        std::lock_guard lk(sh.mu);
        insert_locked(sh, std::move(key), std::move(val), weight, h);
    }

    template <typename KeyLike = K>
    void erase(const KeyLike& key) {
        const std::size_t h = Hash{}(key);
        Shard& sh = shard_for_hash(h);
        std::lock_guard lk(sh.mu);
        if (const auto [idx, bucket] = find_locked(sh, key, h); idx != kNil) {
            erase_slot_locked(sh, idx, bucket);
        }
    }

    template <typename Pred>
    void erase_if(Pred&& pred) {
        for (auto& sh : shards_) {
            std::lock_guard lk(sh.mu);
            std::uint32_t idx = sh.head;
            while (idx != kNil) {
                const std::uint32_t nxt = sh.slots[idx].next;
                if (pred(sh.slots[idx].key, sh.slots[idx].value)) {
                    erase_by_idx_locked(sh, idx);
                }
                idx = nxt;
            }
        }
    }

    void clear() {
        for (auto& sh : shards_) {
            std::lock_guard lk(sh.mu);
            sh.slots.clear();
            sh.ht.clear();
            sh.head = kNil;
            sh.tail = kNil;
            sh.free_head = kNil;
            sh.count = 0;
            sh.current_weight = 0;
        }
    }

    [[nodiscard]] std::size_t size() const {
        std::size_t total = 0;
        for (const auto& sh : shards_) {
            std::lock_guard lk(sh.mu);
            total += sh.count;
        }
        return total;
    }

    template <typename LoadFn, typename WeightFn>
        requires SingleFlight
    [[nodiscard]] V get_or_load(const K& key, LoadFn&& load_fn, WeightFn&& weight_fn) {
        const std::size_t h = Hash{}(key);
        Shard& sh = shard_for_hash(h);
        std::shared_ptr<InFlight> flight;
        bool is_leader = false;
        {
            std::lock_guard lk(sh.mu);
            if (const auto [idx, bucket] = find_locked(sh, key, h); idx != kNil) {
                (void)bucket;
                move_to_front_locked(sh, idx);
                return sh.slots[idx].value;
            }
            if (auto pit = sh.pending.find(key); pit != sh.pending.end()) {
                flight = pit->second;
            } else {
                flight = std::make_shared<InFlight>();
                sh.pending.emplace(key, flight);
                is_leader = true;
            }
        }
        if (!is_leader) {
            std::unique_lock flk(flight->mu);
            flight->cv.wait(flk, [&]() { return flight->done; });
            if (flight->err) std::rethrow_exception(flight->err);
            return flight->val;
        }
        V produced{};
        std::exception_ptr captured;
        try {
            produced = load_fn();
        } catch (...) {
            captured = std::current_exception();
        }
        {
            std::lock_guard lk(sh.mu);
            sh.pending.erase(key);
            if (!captured && static_cast<bool>(produced)) {
                std::size_t w = weight_fn(produced);
                if (w <= max_weight_per_shard_ && find_locked(sh, key, h).first == kNil) {
                    insert_locked(sh, key, produced, w, h);
                }
            }
        }
        {
            std::lock_guard flk(flight->mu);
            flight->val = produced;
            flight->err = captured;
            flight->done = true;
        }
        flight->cv.notify_all();
        if (captured) std::rethrow_exception(captured);
        return produced;
    }

private:
    std::size_t max_weight_per_shard_;
    mutable std::array<Shard, NumShards> shards_{};
};

class IpCidrTable {
public:
    struct RangeV4 {
        std::uint32_t lo = 0;
        std::uint32_t hi = 0;
    };

    void clear() { ranges_v4_.clear(); }

    void add_range_v4(std::uint32_t lo, std::uint32_t hi) { ranges_v4_.push_back({lo, hi}); }

    bool add_cidr_v4(std::string_view cidr) {
        auto slash = cidr.find('/');
        std::string_view ip_part = (slash == std::string_view::npos) ? cidr : cidr.substr(0, slash);
        int prefix = 32;
        if (slash != std::string_view::npos) {
            auto psv = cidr.substr(slash + 1);
            auto [p, ec] = std::from_chars(psv.data(), psv.data() + psv.size(), prefix);
            if (ec != std::errc{} || p != psv.data() + psv.size() || prefix < 0 || prefix > 32) return false;
        }
        auto ip = parse_ipv4(ip_part);
        if (!ip) return false;
        std::uint32_t mask = (prefix == 0) ? 0u : (~0u << (32 - prefix));
        std::uint32_t lo = *ip & mask;
        std::uint32_t hi = lo | (~mask);
        ranges_v4_.push_back(RangeV4{lo, hi});
        return true;
    }

    void finalize() {
        if (ranges_v4_.empty()) return;
        std::sort(ranges_v4_.begin(), ranges_v4_.end(), [](const RangeV4& a, const RangeV4& b) {
            return a.lo < b.lo || (a.lo == b.lo && a.hi < b.hi);
        });
        std::size_t out = 0;
        for (std::size_t i = 1; i < ranges_v4_.size(); ++i) {
            if (static_cast<std::uint64_t>(ranges_v4_[i].lo) <= static_cast<std::uint64_t>(ranges_v4_[out].hi) + 1ULL) {
                ranges_v4_[out].hi = std::max(ranges_v4_[out].hi, ranges_v4_[i].hi);
            } else {
                ranges_v4_[++out] = ranges_v4_[i];
            }
        }
        ranges_v4_.resize(out + 1);
    }

    [[nodiscard]] bool contains_v4(std::uint32_t ip_host_order) const noexcept {
        if (ranges_v4_.empty()) return false;
        std::size_t lo = 0, hi = ranges_v4_.size();
        while (lo < hi) {
            std::size_t mid = lo + ((hi - lo) >> 1);
            if (ranges_v4_[mid].lo <= ip_host_order) lo = mid + 1;
            else hi = mid;
        }
        if (lo == 0) return false;
        return ip_host_order <= ranges_v4_[lo - 1].hi;
    }

    [[nodiscard]] bool contains_ip(std::string_view ip_text) const noexcept {
        auto ip = parse_ipv4(ip_text);
        return ip.has_value() && contains_v4(*ip);
    }

    [[nodiscard]] std::size_t interval_count() const noexcept { return ranges_v4_.size(); }

    [[nodiscard]] static std::optional<std::uint32_t> parse_ipv4(std::string_view s) noexcept {
        std::uint32_t out = 0;
        std::size_t pos = 0;
        for (int octet = 0; octet < 4; ++octet) {
            if (pos >= s.size()) return std::nullopt;
            std::size_t dot = (octet < 3) ? s.find('.', pos) : s.size();
            if (dot == std::string_view::npos || dot == pos) return std::nullopt;
            unsigned val = 0;
            auto [p, ec] = std::from_chars(s.data() + pos, s.data() + dot, val);
            if (ec != std::errc{} || p != s.data() + dot || val > 255) return std::nullopt;
            out = (out << 8) | val;
            pos = dot + 1;
        }
        return out;
    }

    struct IpV6Addr {
        std::uint64_t hi = 0;
        std::uint64_t lo = 0;
        auto operator<=>(const IpV6Addr&) const noexcept = default;
        bool operator==(const IpV6Addr&) const noexcept = default;
    };

    [[nodiscard]] static std::optional<IpV6Addr> parse_ipv6(std::string_view s) noexcept {
        if (s.size() >= 2 && s.front() == '[' && s.back() == ']') {
            s = s.substr(1, s.size() - 2);
        }
        if (const auto pct = s.find('%'); pct != std::string_view::npos) {
            s = s.substr(0, pct);
        }
        if (s.empty() || s.find(':') == std::string_view::npos) return std::nullopt;

        std::array<std::uint16_t, 8> head{};
        std::array<std::uint16_t, 8> tail{};
        std::size_t head_len = 0;
        std::size_t tail_len = 0;
        bool seen_double = false;

        auto push_group = [&](std::uint16_t g) noexcept -> bool {
            if (head_len + tail_len >= 8) return false;
            if (!seen_double) head[head_len++] = g;
            else tail[tail_len++] = g;
            return true;
        };

        std::size_t pos = 0;
        if (s.size() >= 2 && s[0] == ':' && s[1] == ':') {
            seen_double = true;
            pos = 2;
            if (pos == s.size()) return IpV6Addr{0, 0};
        } else if (s[0] == ':') {
            return std::nullopt;
        }

        while (pos < s.size()) {
            const std::size_t next_colon = s.find(':', pos);
            const std::size_t tok_end = (next_colon == std::string_view::npos) ? s.size() : next_colon;
            const std::string_view tok = s.substr(pos, tok_end - pos);
            if (tok.empty()) return std::nullopt;

            if (tok.find('.') != std::string_view::npos) {
                if (next_colon != std::string_view::npos) return std::nullopt;
                auto v4 = parse_ipv4(tok);
                if (!v4) return std::nullopt;
                if (!push_group(static_cast<std::uint16_t>((*v4 >> 16) & 0xFFFFu)) ||
                    !push_group(static_cast<std::uint16_t>(*v4 & 0xFFFFu))) {
                    return std::nullopt;
                }
                pos = tok_end;
                break;
            }

            if (tok.size() > 4) return std::nullopt;
            unsigned val = 0;
            auto [p, ec] = std::from_chars(tok.data(), tok.data() + tok.size(), val, 16);
            if (ec != std::errc{} || p != tok.data() + tok.size() || val > 0xFFFFu) return std::nullopt;
            if (!push_group(static_cast<std::uint16_t>(val))) return std::nullopt;

            if (next_colon == std::string_view::npos) {
                pos = tok_end;
                break;
            }
            if (next_colon + 1 >= s.size()) return std::nullopt; // trailing single ':'
            if (s[next_colon + 1] == ':') {
                if (seen_double) return std::nullopt;
                seen_double = true;
                pos = next_colon + 2;
                if (pos < s.size() && s[pos] == ':') return std::nullopt; // ':::'
            } else {
                pos = next_colon + 1;
            }
        }

        if (seen_double) {
            if (head_len + tail_len >= 8) return std::nullopt;
        } else {
            if (head_len != 8) return std::nullopt;
        }

        std::array<std::uint16_t, 8> groups{};
        for (std::size_t i = 0; i < head_len; ++i) groups[i] = head[i];
        const std::size_t tail_start = 8 - tail_len;
        for (std::size_t i = 0; i < tail_len; ++i) groups[tail_start + i] = tail[i];

        IpV6Addr out{};
        out.hi = (static_cast<std::uint64_t>(groups[0]) << 48) |
                 (static_cast<std::uint64_t>(groups[1]) << 32) |
                 (static_cast<std::uint64_t>(groups[2]) << 16) |
                 static_cast<std::uint64_t>(groups[3]);
        out.lo = (static_cast<std::uint64_t>(groups[4]) << 48) |
                 (static_cast<std::uint64_t>(groups[5]) << 32) |
                 (static_cast<std::uint64_t>(groups[6]) << 16) |
                 static_cast<std::uint64_t>(groups[7]);
        return out;
    }

    [[nodiscard]] static std::optional<std::uint32_t> extract_ipv4_mapped_v6(IpV6Addr ip) noexcept {
        if (ip.hi == 0 && (ip.lo >> 32) == 0xFFFFULL) {
            return static_cast<std::uint32_t>(ip.lo & 0xFFFFFFFFULL);
        }
        return std::nullopt;
    }

    [[nodiscard]] static std::optional<std::pair<IpV6Addr, IpV6Addr>> parse_cidr_v6(std::string_view cidr) noexcept {
        const auto slash = cidr.find('/');
        const std::string_view ip_part = (slash == std::string_view::npos) ? cidr : cidr.substr(0, slash);
        int prefix = 128;
        if (slash != std::string_view::npos) {
            const auto psv = cidr.substr(slash + 1);
            auto [p, ec] = std::from_chars(psv.data(), psv.data() + psv.size(), prefix);
            if (ec != std::errc{} || p != psv.data() + psv.size() || prefix < 0 || prefix > 128) return std::nullopt;
        }
        auto ip = parse_ipv6(ip_part);
        if (!ip) return std::nullopt;
        IpV6Addr lo{}, hi{};
        if (prefix == 0) {
            lo = {0ULL, 0ULL};
            hi = {~0ULL, ~0ULL};
        } else if (prefix < 64) {
            const std::uint64_t mask_hi = (~0ULL) << (64 - prefix);
            lo = {ip->hi & mask_hi, 0ULL};
            hi = {lo.hi | (~mask_hi), ~0ULL};
        } else if (prefix == 64) {
            lo = {ip->hi, 0ULL};
            hi = {ip->hi, ~0ULL};
        } else if (prefix < 128) {
            const std::uint64_t mask_lo = (~0ULL) << (128 - prefix);
            lo = {ip->hi, ip->lo & mask_lo};
            hi = {ip->hi, lo.lo | (~mask_lo)};
        } else {
            lo = *ip;
            hi = *ip;
        }
        return std::pair{lo, hi};
    }

private:
    std::vector<RangeV4> ranges_v4_;
};

// Ingress and policy syntax is intentionally stricter than region-file syntax.
// Use one key for IPv4 and its IPv4-mapped IPv6 spelling, never for ::/96.
struct PolicyAddress {
    using V6 = IpCidrTable::IpV6Addr;
    V6 bits{};
    bool v4 = false;

    [[nodiscard]] static PolicyAddress ipv4(std::uint32_t ip) noexcept {
        return {{0, ip}, true};
    }

    [[nodiscard]] static std::optional<PolicyAddress> parse(std::string_view text) noexcept {
        if (text.empty() || text.size() > 45 || text.find_first_of("%[]") != text.npos) return {};
        if (text.contains('.')) {
            // Reject ambiguous octal-looking components, including embedded tails.
            const auto tail = text.substr(text.rfind(':') + 1);
            for (std::size_t i = 0; i + 1 < tail.size(); ++i) {
                if ((i == 0 || tail[i - 1] == '.') && tail[i] == '0' && tail[i + 1] != '.') return {};
            }
        }
        if (!text.contains(':')) {
            if (auto ip = IpCidrTable::parse_ipv4(text)) return ipv4(*ip);
            return {};
        }
        auto ip = IpCidrTable::parse_ipv6(text);
        if (!ip) return {};
        if (auto mapped = IpCidrTable::extract_ipv4_mapped_v6(*ip)) return ipv4(*mapped);
        return PolicyAddress{*ip, false};
    }

    [[nodiscard]] std::string text() const {
        if (v4) {
            return std::format("{}.{}.{}.{}", bits.lo >> 24, (bits.lo >> 16) & 255,
                               (bits.lo >> 8) & 255, bits.lo & 255);
        }
        std::array<std::uint16_t, 8> words{};
        unsigned start = 8, longest = 1, run = 0;
        for (unsigned i = 0; i < 8; ++i) {
            words[i] = static_cast<std::uint16_t>((i < 4 ? bits.hi : bits.lo) >> (16 * (3 - i % 4)));
            run = words[i] ? 0 : run + 1;
            if (run > longest) {
                longest = run;
                start = i + 1 - run;
            }
        }
        char buf[40];
        char* out = buf;
        for (unsigned i = 0; i < 8;) {
            if (i == start) {
                *out++ = ':';
                *out++ = ':';
                i += longest;
            } else {
                if (out != buf && out[-1] != ':') *out++ = ':';
                out = std::to_chars(out, buf + sizeof(buf), words[i++], 16).ptr;
            }
        }
        return {buf, out};
    }
};

struct PolicyPrefix {
    PolicyAddress network;
    unsigned length;

    [[nodiscard]] static std::optional<PolicyPrefix> parse(std::string_view text) noexcept {
        if (text.size() > 49) return {};
        const auto slash = text.find('/');
        const auto host = text.substr(0, slash);
        auto ip = PolicyAddress::parse(host);
        if (!ip) return {};
        unsigned len = host.contains(':') ? 128 : 32;
        if (slash != text.npos) {
            auto prefix = text.substr(slash + 1);
            if (prefix.empty() || (prefix.size() > 1 && prefix.front() == '0')) return {};
            auto end = prefix.data() + prefix.size();
            auto [p, ec] = std::from_chars(prefix.data(), end, len);
            if (ec != std::errc{} || p != end || len > 128) return {};
        }
        if (ip->v4 && host.contains(':')) {
            if (len < 96) return {};
            len -= 96;
        }
        if (ip->v4 && len > 32) return {};
        PolicyPrefix result{*ip, len};
        const auto mask = result.host_mask();
        result.network.bits.hi &= ~mask.hi;
        result.network.bits.lo &= ~mask.lo;
        return result;
    }

    [[nodiscard]] PolicyAddress::V6 host_mask() const noexcept {
        auto low_bits = [](unsigned n) { return n == 64 ? ~0ULL : (1ULL << n) - 1; };
        unsigned host = (network.v4 ? 32 : 128) - length;
        return {low_bits(host > 64 ? host - 64 : 0), low_bits(std::min(64u, host))};
    }

    [[nodiscard]] std::string text() const {
        auto out = network.text();
        if (length != (network.v4 ? 32u : 128u)) out += std::format("/{}", length);
        return out;
    }
};

// Compile overlapping rules of the same action into disjoint intervals.
// The action applies while ANY covering rule is live. A sweep at publication
// records the latest expiry, so readers never need a rebuild or a linear scan.
class IpPolicyTable {
    using V6 = PolicyAddress::V6;
    static constexpr auto forever = std::numeric_limits<std::int64_t>::max();
    template<class Key>
    struct Range { Key lo, hi; std::int64_t until; };

    IpCidrTable permanent_v4_;
    std::vector<Range<std::uint32_t>> timed_v4_;
    std::vector<Range<V6>> v6_;

    template<class Key>
    static void compile(std::vector<Range<Key>>& entries) {
        if (entries.size() < 2) return;
        struct Event { Key point; std::int64_t until; bool add; };
        std::vector<Event> events;
        events.reserve(2 * entries.size());
        constexpr auto max_key = [] {
            if constexpr (std::is_same_v<Key, V6>) return V6{~0ULL, ~0ULL};
            else return std::numeric_limits<Key>::max();
        }();
        for (auto [lo, hi, until] : entries) {
            events.push_back({lo, until, true});
            if (hi == max_key) continue;
            if constexpr (std::is_same_v<Key, V6>) {
                if (++hi.lo == 0) ++hi.hi;
            } else ++hi;
            events.push_back({hi, until, false});
        }
        std::ranges::sort(events, {}, &Event::point);
        entries.clear();
        std::multiset<std::int64_t> active;
        Key cursor = events.front().point;
        for (const auto& event : events) {
            if (cursor < event.point && !active.empty()) {
                auto prev = event.point;
                if constexpr (std::is_same_v<Key, V6>) {
                    if (prev.lo-- == 0) --prev.hi;
                } else --prev;
                entries.push_back({cursor, prev, *active.rbegin()});
            }
            cursor = event.point;
            if (event.add) active.insert(event.until);
            else active.erase(active.find(event.until));
        }
        if (!active.empty()) entries.push_back({cursor, max_key, *active.rbegin()});
    }

    template<class Key>
    [[nodiscard]] static bool match(const std::vector<Range<Key>>& entries, Key ip, std::int64_t now) noexcept {
        auto it = std::ranges::upper_bound(entries, ip, {}, &Range<Key>::lo);
        if (it == entries.begin()) return false;
        --it;
        return ip <= it->hi && now < it->until;
    }

public:
    void add(const PolicyPrefix& prefix, std::int64_t until = forever) {
        auto lo = prefix.network.bits;
        auto mask = prefix.host_mask();
        if (prefix.network.v4) {
            auto first = static_cast<std::uint32_t>(lo.lo);
            auto last = static_cast<std::uint32_t>(lo.lo | mask.lo);
            if (until == forever) permanent_v4_.add_range_v4(first, last);
            else timed_v4_.push_back({first, last, until});
        } else {
            v6_.push_back({lo, {lo.hi | mask.hi, lo.lo | mask.lo}, until});
        }
    }

    void finalize() {
        permanent_v4_.finalize();
        compile(timed_v4_);
        compile(v6_);
    }

    [[nodiscard]] std::size_t interval_count() const noexcept {
        return permanent_v4_.interval_count() + timed_v4_.size() + v6_.size();
    }

    [[nodiscard]] bool contains(PolicyAddress ip, std::int64_t now) const noexcept {
        if (!ip.v4) return match(v6_, ip.bits, now);
        auto v4 = static_cast<std::uint32_t>(ip.bits.lo);
        return permanent_v4_.contains_v4(v4) || (!timed_v4_.empty() && match(timed_v4_, v4, now));
    }
};

// Privacy-preserving fixed-size HyperLogLog (p=12, m=4096 registers, 4 KiB, ~1.6% std error)
// Used for cookieless, zero-PII daily/hourly unique visitor estimation with lossless multi-instance union merge.
class HyperLogLog4096 {
public:
    static constexpr std::size_t kPrecision = 12;
    static constexpr std::size_t kRegisters = 1u << kPrecision; // 4096 bytes

    std::array<std::uint8_t, kRegisters> regs{};

    void clear() noexcept { regs.fill(0); }

    void add_hash(std::uint64_t h) noexcept {
        const std::size_t idx = static_cast<std::size_t>(h >> (64 - kPrecision));
        const std::uint64_t w = h << kPrecision;
        const std::uint8_t rho = static_cast<std::uint8_t>(w == 0 ? (64 - kPrecision + 1) : (std::countl_zero(w) + 1));
        if (rho > regs[idx]) regs[idx] = rho;
    }

    void merge(const HyperLogLog4096& other) noexcept {
        for (std::size_t i = 0; i < kRegisters; ++i) {
            if (other.regs[i] > regs[i]) regs[i] = other.regs[i];
        }
    }

    void merge_bytes(std::span<const std::uint8_t> bytes) noexcept {
        if (bytes.size() != kRegisters) return;
        for (std::size_t i = 0; i < kRegisters; ++i) {
            if (bytes[i] > regs[i]) regs[i] = bytes[i];
        }
    }

    [[nodiscard]] bool empty() const noexcept {
        for (std::uint8_t v : regs) {
            if (v != 0) return false;
        }
        return true;
    }

    [[nodiscard]] static std::int64_t estimate_bytes(std::span<const std::uint8_t> bytes) noexcept {
        if (bytes.size() != kRegisters) return 0;
        constexpr double m = static_cast<double>(kRegisters);
        constexpr double alpha_m = 0.7213 / (1.0 + 1.079 / m);
        static constexpr std::array<double, 64> kInvPow2 = []() consteval {
            std::array<double, 64> t{};
            double p = 1.0;
            for (std::size_t i = 0; i < 64; ++i) {
                t[i] = p;
                p *= 0.5;
            }
            return t;
        }();
        double sum = 0.0;
        std::size_t zeros = 0;
        for (std::uint8_t r : bytes) {
            zeros += (r == 0);
            if (r < 64u) [[likely]] {
                sum += kInvPow2[r];
            } else {
                sum += std::ldexp(1.0, -static_cast<int>(r));
            }
        }
        if (zeros == kRegisters) return 0;
        double est = alpha_m * m * m / sum;
        if (est <= 2.5 * m && zeros > 0) {
            est = m * std::log(m / static_cast<double>(zeros));
        }
        return static_cast<std::int64_t>(std::llround(std::max(0.0, est)));
    }

    [[nodiscard]] std::int64_t estimate() const noexcept {
        return estimate_bytes(regs);
    }
};

// Compact flat-array hybrid Aho-Corasick multi-pattern matcher (zero heap allocations during scan).
// Root and high-fanout nodes (>= kDenseThreshold edges) use complete 256-entry DFA jump tables;
// low-fanout nodes store packed contiguous byte edges (~40x lower RAM than full per-node DFA).
class FlatAcAutomaton {
public:
    struct Match {
        std::uint32_t pattern_id = 0;
        std::uint32_t end_offset = 0;
        std::uint32_t length = 0;
    };

    void clear() {
        nodes_.clear();
        dense_tables_.clear();
        edge_chars_.clear();
        edge_targets_.clear();
        pattern_lens_.clear();
    }

    void build(std::span<const std::string_view> patterns, bool ascii_case_insensitive = true) {
        clear();
        case_insensitive_ = ascii_case_insensitive;
        if (patterns.empty()) return;

        pattern_lens_.reserve(patterns.size());

        // Phase 1: Compact flat linked-list trie construction (zero per-node heap allocations).
        std::array<std::int32_t, 256> root_child{};
        root_child.fill(-1);
        std::vector<std::int32_t> first_child(1, -1);
        std::vector<std::int32_t> next_sibling(1, -1);
        std::vector<std::uint8_t> edge_byte(1, 0);
        std::vector<std::int32_t> out_pattern(1, -1);
        std::vector<std::uint16_t> degree(1, 0);

        for (std::size_t pid = 0; pid < patterns.size(); ++pid) {
            std::string_view pat = patterns[pid];
            pattern_lens_.push_back(static_cast<std::uint32_t>(pat.size()));
            if (pat.empty()) continue;
            std::uint32_t cur = 0;
            for (char raw_ch : pat) {
                const std::uint8_t c = norm_byte(static_cast<std::uint8_t>(raw_ch));
                std::int32_t nxt = -1;
                if (cur == 0) {
                    nxt = root_child[c];
                } else {
                    for (std::int32_t ch = first_child[cur]; ch >= 0; ch = next_sibling[static_cast<std::size_t>(ch)]) {
                        if (edge_byte[static_cast<std::size_t>(ch)] == c) {
                            nxt = ch;
                            break;
                        }
                    }
                }
                if (nxt < 0) {
                    nxt = static_cast<std::int32_t>(first_child.size());
                    first_child.push_back(-1);
                    next_sibling.push_back(first_child[cur]);
                    edge_byte.push_back(c);
                    out_pattern.push_back(-1);
                    degree.push_back(0);
                    first_child[cur] = nxt;
                    ++degree[cur];
                    if (cur == 0) root_child[c] = nxt;
                }
                cur = static_cast<std::uint32_t>(nxt);
            }
            if (out_pattern[cur] < 0) {
                out_pattern[cur] = static_cast<std::int32_t>(pid);
            }
        }

        // Phase 2: Pack static flat arrays (root + high-fanout dense tables, low-fanout packed edges).
        const std::size_t num_nodes = first_child.size();
        nodes_.resize(num_nodes);

        std::size_t dense_count = 1; // root always gets dense_tables_[0]
        std::size_t sparse_edge_count = 0;
        for (std::size_t u = 1; u < num_nodes; ++u) {
            if (degree[u] >= kDenseThreshold) ++dense_count;
            else sparse_edge_count += degree[u];
        }
        dense_tables_.reserve(dense_count);
        edge_chars_.reserve(sparse_edge_count);
        edge_targets_.reserve(sparse_edge_count);

        // Root (node 0): complete table with missing bytes mapped to 0.
        nodes_[0].dense_idx = 0;
        nodes_[0].out_pattern = -1;
        nodes_[0].dict_link = -1;
        nodes_[0].fail = 0;
        auto& root_tbl = dense_tables_.emplace_back();
        root_tbl.fill(0);
        for (int c = 0; c < 256; ++c) {
            if (root_child[static_cast<std::size_t>(c)] >= 0) {
                root_tbl[static_cast<std::size_t>(c)] = static_cast<std::uint32_t>(root_child[static_cast<std::size_t>(c)]);
            }
        }

        for (std::size_t u = 1; u < num_nodes; ++u) {
            nodes_[u].out_pattern = out_pattern[u];
            if (degree[u] >= kDenseThreshold) {
                const std::int32_t didx = static_cast<std::int32_t>(dense_tables_.size());
                nodes_[u].dense_idx = didx;
                auto& tbl = dense_tables_.emplace_back();
                tbl.fill(kMissing);
                for (std::int32_t ch = first_child[u]; ch >= 0; ch = next_sibling[static_cast<std::size_t>(ch)]) {
                    tbl[edge_byte[static_cast<std::size_t>(ch)]] = static_cast<std::uint32_t>(ch);
                }
            } else {
                nodes_[u].dense_idx = -1;
                nodes_[u].edge_offset = static_cast<std::uint32_t>(edge_chars_.size());
                nodes_[u].edge_count = degree[u];
                for (std::int32_t ch = first_child[u]; ch >= 0; ch = next_sibling[static_cast<std::size_t>(ch)]) {
                    edge_chars_.push_back(edge_byte[static_cast<std::size_t>(ch)]);
                    edge_targets_.push_back(static_cast<std::uint32_t>(ch));
                }
            }
        }

        // Phase 3: BFS failure links, dictionary links, and dense-node DFA transition completion.
        std::vector<std::uint32_t> q;
        q.reserve(num_nodes);
        for (int c = 0; c < 256; ++c) {
            const std::uint32_t child = dense_tables_[0][static_cast<std::size_t>(c)];
            if (child != 0) {
                nodes_[child].fail = 0;
                q.push_back(child);
            }
        }
        std::size_t qh = 0;
        while (qh < q.size()) {
            const std::uint32_t u = q[qh++];
            const std::uint32_t f = nodes_[u].fail;
            nodes_[u].dict_link = (nodes_[f].out_pattern >= 0) ? static_cast<std::int32_t>(f) : nodes_[f].dict_link;
            if (nodes_[u].dense_idx >= 0) {
                auto& tbl = dense_tables_[static_cast<std::size_t>(nodes_[u].dense_idx)];
                for (int c = 0; c < 256; ++c) {
                    const std::uint32_t v = tbl[static_cast<std::size_t>(c)];
                    if (v != kMissing) {
                        nodes_[v].fail = step_build(f, static_cast<std::uint8_t>(c));
                        q.push_back(v);
                    } else {
                        tbl[static_cast<std::size_t>(c)] = step_build(f, static_cast<std::uint8_t>(c));
                    }
                }
            } else {
                const std::uint32_t begin = nodes_[u].edge_offset;
                const std::uint32_t end = begin + nodes_[u].edge_count;
                for (std::uint32_t i = begin; i < end; ++i) {
                    const std::uint32_t v = edge_targets_[i];
                    nodes_[v].fail = step_build(f, edge_chars_[i]);
                    q.push_back(v);
                }
            }
        }

        // Phase 4: Mirror ASCII uppercase transitions into dense tables (zero per-byte case folding
        // on dense/root steps) and pack MSB kOutBit directly into dense & sparse transition targets
        // so non-matching transitions never load nodes_[state] to check outputs.
        const auto has_out = [&](std::uint32_t s) noexcept -> bool {
            return nodes_[s].out_pattern >= 0 || nodes_[s].dict_link >= 0;
        };
        for (auto& tbl : dense_tables_) {
            if (case_insensitive_) {
                for (int c = 'A'; c <= 'Z'; ++c) {
                    tbl[static_cast<std::size_t>(c)] = tbl[static_cast<std::size_t>(c - 'A' + 'a')];
                }
            }
            for (std::uint32_t& tgt : tbl) {
                if (has_out(tgt)) tgt |= kOutBit;
            }
        }
        for (std::uint32_t& tgt : edge_targets_) {
            if (has_out(tgt)) tgt |= kOutBit;
        }
    }

    [[nodiscard]] bool contains_any(std::string_view text) const noexcept {
        if (nodes_.empty() || text.empty()) return false;
        const std::uint32_t* const root = dense_tables_[0].data();
        const auto* const data = reinterpret_cast<const std::uint8_t*>(text.data());
        const std::size_t n = text.size();
        std::size_t i = 0;
        std::uint32_t state = 0;
        for (;;) {
            // 4-way unrolled L1d-resident root fast-skip: blasts through clean bytes with 4 independent loads.
            while (i + 4 <= n) {
                const std::uint32_t n0 = root[data[i]];
                const std::uint32_t n1 = root[data[i + 1]];
                const std::uint32_t n2 = root[data[i + 2]];
                const std::uint32_t n3 = root[data[i + 3]];
                if ((n0 | n1 | n2 | n3) == 0u) [[likely]] {
                    i += 4;
                    continue;
                }
                break;
            }
            while (i < n) {
                const std::uint32_t nxt = root[data[i++]];
                if (nxt != 0u) [[unlikely]] {
                    if (nxt & kOutBit) [[unlikely]] return true;
                    state = nxt;
                    break;
                }
            }
            if (state == 0u) return false;
            while (i < n) {
                const std::uint32_t nxt = step_nonroot(state, data[i++]);
                if (nxt & kOutBit) [[unlikely]] return true;
                state = nxt;
                if (state == 0u) break;
            }
            if (i >= n) return false;
        }
    }

    template <typename Callback>
    void scan(std::string_view text, Callback&& cb) const {
        if (nodes_.empty() || text.empty()) return;
        const std::uint32_t* const root = dense_tables_[0].data();
        const auto* const data = reinterpret_cast<const std::uint8_t*>(text.data());
        const std::size_t n = text.size();
        std::size_t i = 0;
        std::uint32_t state = 0;
        auto emit = [&](std::uint32_t s, std::size_t end_off) -> bool {
            for (std::int32_t cur = (nodes_[s].out_pattern >= 0) ? static_cast<std::int32_t>(s) : nodes_[s].dict_link;
                 cur >= 0;
                 cur = nodes_[static_cast<std::size_t>(cur)].dict_link) {
                const std::uint32_t pid = static_cast<std::uint32_t>(nodes_[static_cast<std::size_t>(cur)].out_pattern);
                if (!cb(Match{pid, static_cast<std::uint32_t>(end_off), pattern_lens_[pid]})) return false;
            }
            return true;
        };
        for (;;) {
            while (i + 4 <= n) {
                const std::uint32_t n0 = root[data[i]];
                const std::uint32_t n1 = root[data[i + 1]];
                const std::uint32_t n2 = root[data[i + 2]];
                const std::uint32_t n3 = root[data[i + 3]];
                if ((n0 | n1 | n2 | n3) == 0u) [[likely]] {
                    i += 4;
                    continue;
                }
                break;
            }
            while (i < n) {
                const std::uint32_t nxt = root[data[i++]];
                if (nxt != 0u) [[unlikely]] {
                    if (nxt & kOutBit) [[unlikely]] {
                        state = nxt & kStateMask;
                        if (!emit(state, i)) return;
                        if (state == 0u) continue;
                    } else {
                        state = nxt;
                    }
                    break;
                }
            }
            if (state == 0u) return;
            while (i < n) {
                const std::uint32_t nxt = step_nonroot(state, data[i++]);
                if (nxt & kOutBit) [[unlikely]] {
                    state = nxt & kStateMask;
                    if (!emit(state, i)) return;
                } else {
                    state = nxt;
                }
                if (state == 0u) break;
            }
            if (i >= n) return;
        }
    }

    [[nodiscard]] std::size_t approx_memory_bytes() const noexcept {
        return nodes_.size() * sizeof(Node)
             + dense_tables_.size() * sizeof(DenseTable)
             + edge_chars_.size() * sizeof(std::uint8_t)
             + edge_targets_.size() * sizeof(std::uint32_t)
             + pattern_lens_.size() * sizeof(std::uint32_t);
    }

private:
    static constexpr std::uint16_t kDenseThreshold = 8;
    static constexpr std::uint32_t kMissing = std::numeric_limits<std::uint32_t>::max();
    static constexpr std::uint32_t kOutBit = 0x80000000u;
    static constexpr std::uint32_t kStateMask = 0x7FFFFFFFu;
    using DenseTable = std::array<std::uint32_t, 256>;

    struct Node {
        std::uint32_t edge_offset = 0;
        std::uint32_t fail = 0;
        std::int32_t out_pattern = -1;
        std::int32_t dict_link = -1;
        std::int32_t dense_idx = -1;
        std::uint16_t edge_count = 0;
    };

    [[nodiscard]] std::uint32_t step_build(std::uint32_t state, std::uint8_t c) const noexcept {
        for (;;) {
            const Node& nd = nodes_[state];
            if (nd.dense_idx >= 0) {
                return dense_tables_[static_cast<std::size_t>(nd.dense_idx)][c];
            }
            const std::uint32_t begin = nd.edge_offset;
            const std::uint32_t end = begin + nd.edge_count;
            for (std::uint32_t i = begin; i < end; ++i) {
                if (edge_chars_[i] == c) return edge_targets_[i];
            }
            state = nd.fail;
        }
    }

    [[nodiscard]] std::uint32_t step_nonroot(std::uint32_t state, std::uint8_t c) const noexcept {
        const Node& first = nodes_[state];
        if (first.dense_idx >= 0) {
            return dense_tables_[static_cast<std::size_t>(first.dense_idx)][c];
        }
        const std::uint8_t sc = (case_insensitive_ && static_cast<unsigned>(c - static_cast<std::uint8_t>('A')) <= 25u)
            ? static_cast<std::uint8_t>(c | 0x20u)
            : c;
        for (;;) {
            const Node& nd = nodes_[state];
            if (nd.dense_idx >= 0) {
                return dense_tables_[static_cast<std::size_t>(nd.dense_idx)][c];
            }
            const std::uint32_t begin = nd.edge_offset;
            const std::uint32_t end = begin + nd.edge_count;
            for (std::uint32_t i = begin; i < end; ++i) {
                if (edge_chars_[i] == sc) return edge_targets_[i];
            }
            state = nd.fail;
        }
    }

    [[nodiscard]] std::uint8_t norm_byte(std::uint8_t b) const noexcept {
        if (case_insensitive_ && b >= 'A' && b <= 'Z') return static_cast<std::uint8_t>(b - 'A' + 'a');
        return b;
    }

    std::vector<Node> nodes_;
    std::vector<DenseTable> dense_tables_;
    std::vector<std::uint8_t> edge_chars_;
    std::vector<std::uint32_t> edge_targets_;
    std::vector<std::uint32_t> pattern_lens_;
    bool case_insensitive_ = true;
};

namespace wire {

class Writer {
    struct AedsFrameTag {};
    static constexpr std::size_t FrameHeadroom = 16;

    explicit Writer(AedsFrameTag, std::size_t reserve_payload) {
        if (reserve_payload > InlineCap) {
            if (reserve_payload > heap_buf_.max_size() - FrameHeadroom) [[unlikely]] {
                throw ProtocolError("AEDS payload reservation too large");
            }
            const std::size_t total = FrameHeadroom + reserve_payload;
            heap_buf_.resize(total);
            base_ = heap_buf_.data();
            end_ = base_ + total;
        } else {
            base_ = inline_buf_;
            end_ = inline_buf_ + sizeof(inline_buf_);
        }
        ptr_ = base_ + FrameHeadroom;
        header_reserved_ = FrameHeadroom;
    }

public:
    static constexpr std::size_t InlineCap = 512;

    Writer() noexcept : base_(inline_buf_), ptr_(inline_buf_), end_(inline_buf_ + InlineCap) {}
    explicit Writer(std::size_t reserve_bytes) {
        if (reserve_bytes > InlineCap) {
            heap_buf_.resize(reserve_bytes);
            base_ = heap_buf_.data();
            end_ = base_ + reserve_bytes;
        } else {
            base_ = inline_buf_;
            end_ = inline_buf_ + InlineCap;
        }
        ptr_ = base_;
    }

    Writer(Writer&& other) noexcept
        : header_reserved_(other.header_reserved_), heap_buf_(std::move(other.heap_buf_)) {
        const std::size_t pos = static_cast<std::size_t>(other.ptr_ - other.base_);
        if (other.using_heap()) {
            base_ = heap_buf_.data();
            end_ = base_ + heap_buf_.size();
        } else {
            if (pos > 0) std::memcpy(inline_buf_, other.inline_buf_, pos);
            base_ = inline_buf_;
            end_ = inline_buf_ + InlineCap + header_reserved_;
        }
        ptr_ = base_ + pos;
        other.reset();
    }

    Writer& operator=(Writer&& other) noexcept {
        if (this == &other) return *this;
        const std::size_t pos = static_cast<std::size_t>(other.ptr_ - other.base_);
        const bool other_heap = other.using_heap();
        header_reserved_ = other.header_reserved_;
        heap_buf_ = std::move(other.heap_buf_);
        if (other_heap) {
            base_ = heap_buf_.data();
            end_ = base_ + heap_buf_.size();
        } else {
            if (pos > 0) std::memcpy(inline_buf_, other.inline_buf_, pos);
            base_ = inline_buf_;
            end_ = inline_buf_ + InlineCap + header_reserved_;
        }
        ptr_ = base_ + pos;
        other.reset();
        return *this;
    }

    Writer(const Writer&) = delete;
    Writer& operator=(const Writer&) = delete;

    // Keep the full inline payload budget even with the AEDS header reserved.
    // The sealed frame either transfers its allocation or copies the used inline bytes once.
    [[nodiscard]] static Writer for_aeds_frame(std::size_t reserve_payload = 256) {
        return Writer(AedsFrameTag{}, reserve_payload);
    }

    [[nodiscard]] inline bool using_heap() const noexcept { return base_ != inline_buf_; }
    inline std::uint8_t* raw_data() noexcept { return base_; }
    inline const std::uint8_t* raw_data() const noexcept { return base_; }
    inline std::size_t raw_cap() const noexcept { return static_cast<std::size_t>(end_ - base_); }

    inline void ensure(std::size_t extra) {
        if (static_cast<std::size_t>(end_ - ptr_) < extra) [[unlikely]] {
            grow(extra);
        }
    }

    Writer& u8(std::uint8_t v) {
        ensure(1);
        *ptr_++ = v;
        return *this;
    }
    Writer& u16(std::uint16_t v) {
        ensure(2);
        write_u16_le(ptr_, v);
        ptr_ += 2;
        return *this;
    }
    Writer& i16(std::int16_t v) { return u16(static_cast<std::uint16_t>(v)); }
    Writer& u32(std::uint32_t v) {
        ensure(4);
        write_u32_le(ptr_, v);
        ptr_ += 4;
        return *this;
    }
    Writer& i32(std::int32_t v) { return u32(static_cast<std::uint32_t>(v)); }
    Writer& u64(std::uint64_t v) {
        ensure(8);
        write_u64_le(ptr_, v);
        ptr_ += 8;
        return *this;
    }
    Writer& i64(std::int64_t v) { return u64(static_cast<std::uint64_t>(v)); }
    Writer& boolean(bool v) { return u8(v ? 1 : 0); }

    Writer& uuid(const Uuid& v) {
        ensure(16);
        std::memcpy(ptr_, v.bytes.data(), 16);
        ptr_ += 16;
        return *this;
    }

    [[gnu::noinline, noreturn]] static void throw_text_limit() {
        throw ProtocolError("AEDS text exceeds its byte limit");
    }
    [[gnu::noinline, noreturn]] static void throw_invalid_utf8() {
        throw ProtocolError("Invalid AEDS UTF-8");
    }

    [[gnu::always_inline]] inline Writer& text(std::string_view v, std::uint32_t limit) {
        if (v.size() > limit) [[unlikely]] throw_text_limit();
        if (!is_valid_utf8(v)) [[unlikely]] throw_invalid_utf8();
        const std::size_t n = v.size();
        ensure(4 + n);
        write_u32_le(ptr_, static_cast<std::uint32_t>(n));
        if (n > 0) std::memcpy(ptr_ + 4, v.data(), n);
        ptr_ += 4 + n;
        return *this;
    }

    Writer& i32s(std::span<const std::int32_t> values, std::uint32_t limit) {
        if (values.size() > limit) [[unlikely]] throw ProtocolError("AEDS collection exceeds its item limit");
        const std::size_t nbytes = values.size() * 4;
        ensure(4 + nbytes);
        write_i32_le(ptr_, static_cast<std::int32_t>(values.size()));
        if (!values.empty()) {
            if constexpr (std::endian::native == std::endian::little) {
                std::memcpy(ptr_ + 4, values.data(), nbytes);
            } else {
                for (std::size_t i = 0; i < values.size(); ++i) {
                    write_i32_le(ptr_ + 4 + i * 4, values[i]);
                }
            }
        }
        ptr_ += 4 + nbytes;
        return *this;
    }

    template <typename T, typename Fn>
    Writer& list(std::span<const T> values, std::uint32_t limit, Fn&& write_item) {
        if (values.size() > limit) [[unlikely]] throw ProtocolError("AEDS collection exceeds its item limit");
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
        return append_bytes(data, false);
    }

    Writer& pad_zeros(std::size_t n) {
        if (n > 0) {
            ensure(n);
            std::memset(ptr_, 0, n);
            ptr_ += n;
        }
        return *this;
    }

    Writer& bytes(std::span<const std::uint8_t> data) {
        if (data.size() > std::numeric_limits<std::int32_t>::max()) [[unlikely]] {
            throw ProtocolError("AEDS byte string exceeds the signed length range");
        }
        return append_bytes(data, true);
    }

    [[nodiscard]] std::span<const std::uint8_t> written() const noexcept {
        return std::span<const std::uint8_t>(base_ + header_reserved_, static_cast<std::size_t>(ptr_ - (base_ + header_reserved_)));
    }
    [[nodiscard]] std::span<std::uint8_t> full_frame_span() noexcept {
        return std::span<std::uint8_t>(base_, static_cast<std::size_t>(ptr_ - base_));
    }
    [[nodiscard]] std::size_t reserved_header() const noexcept { return header_reserved_; }
    void reset() noexcept {
        base_ = inline_buf_;
        ptr_ = inline_buf_;
        end_ = inline_buf_ + InlineCap;
        header_reserved_ = 0;
    }

    [[nodiscard]] std::vector<std::uint8_t> take_buffer() {
        const std::size_t n = static_cast<std::size_t>(ptr_ - base_);
        const bool was_heap = using_heap();
        reset();
        if (was_heap) {
            heap_buf_.resize(n);
            return std::move(heap_buf_);
        }
        return std::vector<std::uint8_t>(inline_buf_, inline_buf_ + n);
    }

    void copy_to(std::vector<std::uint8_t>& out) {
        const std::size_t n = static_cast<std::size_t>(ptr_ - base_);
        const std::uint8_t* src = base_;
        out.resize(n);
        if (n > 0) std::memcpy(out.data(), src, n);
        reset();
    }

private:
    Writer& append_bytes(std::span<const std::uint8_t> data, bool sized) {
        const std::size_t prefix = sized ? 4 : 0;
        const auto n = prefix + data.size();
        if (n > static_cast<std::size_t>(end_ - ptr_)) [[unlikely]] {
            // A field may itself be a view of the current writer. Preserve
            // the old heap allocation until that view has been consumed.
            if (data.size() >= 4096 || (using_heap() && !data.empty())) {
                grow_with_bytes(data, prefix);
                return *this;
            }
            grow(n);
        }
        if (sized) write_i32_le(ptr_, static_cast<std::int32_t>(data.size()));
        if (!data.empty()) std::memcpy(ptr_ + prefix, data.data(), data.size());
        ptr_ += n;
        return *this;
    }

    std::size_t growth_capacity(std::size_t pos, std::size_t extra) const {
        if (extra > heap_buf_.max_size() - pos) [[unlikely]] throw ProtocolError("AEDS writer size overflow");
        return std::max(pos + extra, static_cast<std::size_t>(end_ - base_) * 2);
    }

    // Append into the final storage when a field triggers growth.
    // Keep the source alive until both ranges have been copied. Leave the
    // reserved header for sealing and initialize spare space for later writes.
    [[gnu::noinline]] void grow_with_bytes(std::span<const std::uint8_t> data, std::size_t prefix) {
        const auto pos = static_cast<std::size_t>(ptr_ - base_);
        const auto cap = growth_capacity(pos, prefix + data.size());
        std::vector<std::uint8_t> next;
        next.reserve(cap);
        next.resize(header_reserved_);
        next.append_range(std::span(base_ + header_reserved_, pos - header_reserved_));
        if (prefix) {
            next.resize(pos + prefix);
            write_i32_le(next.data() + pos, static_cast<std::int32_t>(data.size()));
        }
        next.append_range(data);
        next.resize(cap);
        heap_buf_ = std::move(next);
        base_ = heap_buf_.data();
        ptr_ = base_ + pos + prefix + data.size();
        end_ = base_ + cap;
    }

    [[gnu::noinline]] void grow(std::size_t extra) {
        const std::size_t pos = static_cast<std::size_t>(ptr_ - base_);
        const auto cap = growth_capacity(pos, extra);
        const bool was_inline = !using_heap();
        heap_buf_.resize(cap);
        if (was_inline && pos > 0) std::memcpy(heap_buf_.data(), inline_buf_, pos);
        base_ = heap_buf_.data();
        ptr_ = base_ + pos;
        end_ = base_ + heap_buf_.size();
    }

    std::uint8_t* base_;
    std::uint8_t* ptr_;
    std::uint8_t* end_;
    std::size_t header_reserved_ = 0;
    std::vector<std::uint8_t> heap_buf_;
    alignas(16) std::uint8_t inline_buf_[InlineCap + FrameHeadroom];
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
        const std::int32_t count = i32();
        if (count < 0 || static_cast<std::uint32_t>(count) > limit ||
            static_cast<std::size_t>(count) > rem_.size() / 4) [[unlikely]] {
            throw ProtocolError("Invalid AEDS collection length");
        }
        const std::size_t n = static_cast<std::size_t>(count);
        std::vector<std::int32_t> out(n);
        if (n > 0) {
            auto s = take(n * 4);
            if constexpr (std::endian::native == std::endian::little) {
                std::memcpy(out.data(), s.data(), n * 4);
            } else {
                for (std::size_t i = 0; i < n; ++i) out[i] = read_i32_le(s.data() + i * 4);
            }
        }
        return out;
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

template <typename>
inline constexpr bool kIsStdFunctionV = false;

template <typename Sig>
inline constexpr bool kIsStdFunctionV<std::function<Sig>> = true;

// Zero-allocation non-owning 2-pointer callable view for synchronous reactor/protocol callbacks.
// Implicitly binds to lambdas, function pointers, std::reference_wrapper, and std::function
// (preserving empty-state semantics when passed a default-constructed std::function).
template <typename Sig>
class FunctionRef;

template <typename R, typename... Args>
class FunctionRef<R(Args...)> {
    union Storage {
        void* obj = nullptr;
        void (*fn)();
    };

public:
    constexpr FunctionRef() noexcept = default;
    constexpr FunctionRef(std::nullptr_t) noexcept {}

    constexpr FunctionRef(R (*fn)(Args...)) noexcept {
        if (fn != nullptr) {
            storage_.fn = reinterpret_cast<void (*)()>(fn);
            thunk_ = [](Storage s, Args... args) -> R {
                return reinterpret_cast<R (*)(Args...)>(s.fn)(std::forward<Args>(args)...);
            };
        }
    }

    template <typename F>
        requires (!std::same_as<std::remove_cvref_t<F>, FunctionRef> &&
                  !std::same_as<std::remove_cvref_t<F>, std::nullptr_t> &&
                  !std::is_pointer_v<std::remove_cvref_t<F>> &&
                  std::is_invocable_r_v<R, F&, Args...>)
    constexpr FunctionRef(F&& f) noexcept {
        using RawF = std::remove_cvref_t<F>;
        if constexpr (kIsStdFunctionV<RawF>) {
            if (!f) return;
        }
        storage_.obj = const_cast<void*>(static_cast<const void*>(std::addressof(f)));
        using QualifiedF = std::remove_reference_t<F>;
        thunk_ = [](Storage s, Args... args) -> R {
            if constexpr (std::is_void_v<R>) {
                std::invoke(*static_cast<QualifiedF*>(s.obj), std::forward<Args>(args)...);
            } else {
                return std::invoke(*static_cast<QualifiedF*>(s.obj), std::forward<Args>(args)...);
            }
        };
    }

    [[nodiscard]] constexpr explicit operator bool() const noexcept { return thunk_ != nullptr; }

    R operator()(Args... args) const {
        return thunk_(storage_, std::forward<Args>(args)...);
    }

private:
    Storage storage_{};
    R (*thunk_)(Storage, Args...) = nullptr;
};

} // namespace fsus
