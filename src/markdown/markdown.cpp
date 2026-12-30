module;

#if defined(__aarch64__)
#include <arm_neon.h>
#endif
#if defined(__SSSE3__)
#include <immintrin.h>
#elif defined(__SSE2__) || defined(__x86_64__) || defined(_M_X64)
#include <emmintrin.h>
#endif

module fsus.markdown;

import std;
import fsus.types;

namespace fsus::markdown {

namespace {

constexpr std::size_t MaxHeadingWorkUnits = 2'000'000;
constexpr std::size_t MaxHeadingsCount = 2048;

struct InlineByteClass {
    std::array<bool, 256> flags{};
#if defined(__aarch64__) || defined(__SSSE3__)
    std::array<std::uint8_t, 16> low_masks{};
#endif

    constexpr explicit InlineByteClass(std::string_view bytes) {
        for (unsigned char c : bytes) {
            flags[c] = true;
#if defined(__aarch64__) || defined(__SSSE3__)
            // A byte matches if its low-nibble row contains the bit for its high nibble.
            low_masks[c & 15u] |= 1u << (c >> 4);
#endif
        }
    }
};

constexpr InlineByteClass TextInlineSyntax{"\\`![*_~"};
constexpr InlineByteClass ProseStopSyntax{"\n\r\\`![*_~"};
constexpr InlineByteClass HtmlInlineSyntax{"\\`$![*_~&<>\"'"};
constexpr InlineByteClass HtmlEscapeSyntax{"&<>\"'"};
#if defined(__aarch64__) || defined(__SSSE3__)
constexpr std::array<std::uint8_t, 16> InlineHighMasks{1, 2, 4, 8, 16, 32, 64, 128};
#endif

enum MdFeatureMask : std::uint8_t {
    kFeatPipe      = 1u << 0,
    kFeatLBracket  = 1u << 1,
    kFeatDollar    = 1u << 2,
    kFeatBackslash = 1u << 3,
};

#if defined(__x86_64__)
// The low and high nibble tables encode feature bits independently. A byte
// must match both nibbles; high bytes map to zero. Fold all 32 lanes once.
__attribute__((target("avx2")))
std::uint8_t scan_md_features_avx2(const char* data, std::size_t n) noexcept {
    const auto low = _mm256_setr_epi8(0,0,0,0,kFeatDollar,0,0,0,0,0,0,kFeatLBracket,kFeatPipe|kFeatBackslash,0,0,0,
                                     0,0,0,0,kFeatDollar,0,0,0,0,0,0,kFeatLBracket,kFeatPipe|kFeatBackslash,0,0,0);
    const auto high = _mm256_setr_epi8(0,0,kFeatDollar,0,0,kFeatLBracket|kFeatBackslash,0,kFeatPipe,0,0,0,0,0,0,0,0,
                                      0,0,kFeatDollar,0,0,kFeatLBracket|kFeatBackslash,0,kFeatPipe,0,0,0,0,0,0,0,0);
    const auto nibble = _mm256_set1_epi8(15);
    auto acc = _mm256_setzero_si256();
    auto offset = std::size_t{0};
    for (; offset + 32 < n; offset += 32) {
        const auto bytes = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + offset));
        acc |= _mm256_shuffle_epi8(low, bytes & nibble) & _mm256_shuffle_epi8(high, _mm256_srli_epi16(bytes, 4) & nibble);
    }
    // The caller guarantees >=64 bytes; re-reading a previously OR-reduced
    // part of the final block is idempotent and never reads beyond n.
    const auto tail = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + n - 32));
    acc |= _mm256_shuffle_epi8(low, tail & nibble) & _mm256_shuffle_epi8(high, _mm256_srli_epi16(tail, 4) & nibble);
    auto r = _mm_or_si128(_mm256_castsi256_si128(acc), _mm256_extracti128_si256(acc, 1));
    r = _mm_or_si128(r, _mm_srli_si128(r, 8));
    r = _mm_or_si128(r, _mm_srli_si128(r, 4));
    r = _mm_or_si128(r, _mm_srli_si128(r, 2));
    r = _mm_or_si128(r, _mm_srli_si128(r, 1));
    return static_cast<std::uint8_t>(_mm_cvtsi128_si32(r));
}
#endif

[[nodiscard]] inline std::uint8_t scan_md_features_mask(const char* data, std::size_t n) noexcept {
#if defined(__x86_64__)
    if (n >= 64 && fsus::detail::has_avx2()) return scan_md_features_avx2(data, n);
#endif
    std::uint8_t mask = 0;
    std::size_t pos = 0;
#if defined(__aarch64__)
    if (n >= 16) {
        const uint8x16_t v_pipe = vdupq_n_u8('|');
        const uint8x16_t v_lbrk = vdupq_n_u8('[');
        const uint8x16_t v_dlr  = vdupq_n_u8('$');
        const uint8x16_t v_bsl  = vdupq_n_u8('\\');
        uint8x16_t acc_pipe = vdupq_n_u8(0);
        uint8x16_t acc_lbrk = vdupq_n_u8(0);
        uint8x16_t acc_dlr  = vdupq_n_u8(0);
        uint8x16_t acc_bsl  = vdupq_n_u8(0);
        for (; pos + 16 <= n; pos += 16) {
            const uint8x16_t v = vld1q_u8(reinterpret_cast<const std::uint8_t*>(data + pos));
            acc_pipe = vorrq_u8(acc_pipe, vceqq_u8(v, v_pipe));
            acc_lbrk = vorrq_u8(acc_lbrk, vceqq_u8(v, v_lbrk));
            acc_dlr  = vorrq_u8(acc_dlr,  vceqq_u8(v, v_dlr));
            acc_bsl  = vorrq_u8(acc_bsl,  vceqq_u8(v, v_bsl));
        }
        if (pos < n) {
            const uint8x16_t v = vld1q_u8(reinterpret_cast<const std::uint8_t*>(data + n - 16));
            acc_pipe = vorrq_u8(acc_pipe, vceqq_u8(v, v_pipe));
            acc_lbrk = vorrq_u8(acc_lbrk, vceqq_u8(v, v_lbrk));
            acc_dlr  = vorrq_u8(acc_dlr,  vceqq_u8(v, v_dlr));
            acc_bsl  = vorrq_u8(acc_bsl,  vceqq_u8(v, v_bsl));
        }
        if (vmaxvq_u8(acc_pipe) != 0) mask |= kFeatPipe;
        if (vmaxvq_u8(acc_lbrk) != 0) mask |= kFeatLBracket;
        if (vmaxvq_u8(acc_dlr)  != 0) mask |= kFeatDollar;
        if (vmaxvq_u8(acc_bsl)  != 0) mask |= kFeatBackslash;
        return mask;
    }
#elif defined(__SSE2__) || defined(__x86_64__) || defined(_M_X64)
    if (n >= 16) {
        const __m128i v_pipe = _mm_set1_epi8('|');
        const __m128i v_lbrk = _mm_set1_epi8('[');
        const __m128i v_dlr  = _mm_set1_epi8('$');
        const __m128i v_bsl  = _mm_set1_epi8('\\');
        __m128i acc_pipe = _mm_setzero_si128();
        __m128i acc_lbrk = _mm_setzero_si128();
        __m128i acc_dlr  = _mm_setzero_si128();
        __m128i acc_bsl  = _mm_setzero_si128();
        for (; pos + 16 <= n; pos += 16) {
            const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(data + pos));
            acc_pipe = _mm_or_si128(acc_pipe, _mm_cmpeq_epi8(v, v_pipe));
            acc_lbrk = _mm_or_si128(acc_lbrk, _mm_cmpeq_epi8(v, v_lbrk));
            acc_dlr  = _mm_or_si128(acc_dlr,  _mm_cmpeq_epi8(v, v_dlr));
            acc_bsl  = _mm_or_si128(acc_bsl,  _mm_cmpeq_epi8(v, v_bsl));
        }
        if (pos < n) {
            const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(data + n - 16));
            acc_pipe = _mm_or_si128(acc_pipe, _mm_cmpeq_epi8(v, v_pipe));
            acc_lbrk = _mm_or_si128(acc_lbrk, _mm_cmpeq_epi8(v, v_lbrk));
            acc_dlr  = _mm_or_si128(acc_dlr,  _mm_cmpeq_epi8(v, v_dlr));
            acc_bsl  = _mm_or_si128(acc_bsl,  _mm_cmpeq_epi8(v, v_bsl));
        }
        if (_mm_movemask_epi8(acc_pipe) != 0) mask |= kFeatPipe;
        if (_mm_movemask_epi8(acc_lbrk) != 0) mask |= kFeatLBracket;
        if (_mm_movemask_epi8(acc_dlr)  != 0) mask |= kFeatDollar;
        if (_mm_movemask_epi8(acc_bsl)  != 0) mask |= kFeatBackslash;
        return mask;
    }
#endif
    for (; pos < n; ++pos) {
        const char ch = data[pos];
        if (ch == '|') mask |= kFeatPipe;
        else if (ch == '[') mask |= kFeatLBracket;
        else if (ch == '$') mask |= kFeatDollar;
        else if (ch == '\\') mask |= kFeatBackslash;
    }
    return mask;
}

[[nodiscard]] inline std::size_t find_byte_simd(
    const char* data, std::size_t pos, std::size_t n, char target) noexcept {
    if (pos >= n) return std::string_view::npos;
#if defined(__aarch64__)
    if (n - pos >= 16) {
        const uint8x16_t vt = vdupq_n_u8(static_cast<std::uint8_t>(target));
        // Check first 16B eagerly (covers short lines/tokens without a speculative second load)
        const uint8x16_t eq_first = vceqq_u8(vld1q_u8(reinterpret_cast<const std::uint8_t*>(data + pos)), vt);
        const std::uint64_t m_first = vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16(vreinterpretq_u16_u8(eq_first), 4)), 0);
        if (m_first != 0) return pos + (static_cast<std::size_t>(std::countr_zero(m_first)) >> 2);
        pos += 16;
        for (; pos + 32 <= n; pos += 32) {
            const uint8x16_t eq0 = vceqq_u8(vld1q_u8(reinterpret_cast<const std::uint8_t*>(data + pos)), vt);
            const uint8x16_t eq1 = vceqq_u8(vld1q_u8(reinterpret_cast<const std::uint8_t*>(data + pos + 16)), vt);
            if (vmaxvq_u8(vorrq_u8(eq0, eq1)) != 0) {
                const std::uint64_t m0 = vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16(vreinterpretq_u16_u8(eq0), 4)), 0);
                if (m0 != 0) return pos + (static_cast<std::size_t>(std::countr_zero(m0)) >> 2);
                const std::uint64_t m1 = vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16(vreinterpretq_u16_u8(eq1), 4)), 0);
                return pos + 16 + (static_cast<std::size_t>(std::countr_zero(m1)) >> 2);
            }
        }
        if (pos + 16 <= n) {
            const uint8x16_t eq = vceqq_u8(vld1q_u8(reinterpret_cast<const std::uint8_t*>(data + pos)), vt);
            const std::uint64_t mask = vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16(vreinterpretq_u16_u8(eq), 4)), 0);
            if (mask != 0) return pos + (static_cast<std::size_t>(std::countr_zero(mask)) >> 2);
            pos += 16;
        }
    }
    if (pos + 8 <= n) {
        const uint8x8_t eq = vceq_u8(vld1_u8(reinterpret_cast<const std::uint8_t*>(data + pos)),
                                     vdup_n_u8(static_cast<std::uint8_t>(target)));
        const std::uint64_t mask = vget_lane_u64(vreinterpret_u64_u8(eq), 0);
        if (mask != 0) return pos + (static_cast<std::size_t>(std::countr_zero(mask)) >> 3);
        pos += 8;
    }
#elif defined(__SSSE3__) || defined(__SSE2__)
    if (pos + 32 <= n && fsus::detail::has_avx2()) {
        const auto hit = fsus::detail::find_any_avx2(data, pos, n, target);
        return hit == n ? std::string_view::npos : hit;
    }
    if (n - pos >= 16) {
        const __m128i vt = _mm_set1_epi8(target);
        const unsigned m_first = static_cast<unsigned>(_mm_movemask_epi8(
            _mm_cmpeq_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(data + pos)), vt)));
        if (m_first != 0) return pos + static_cast<std::size_t>(std::countr_zero(m_first));
        pos += 16;
        for (; pos + 32 <= n; pos += 32) {
            const unsigned m0 = static_cast<unsigned>(_mm_movemask_epi8(
                _mm_cmpeq_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(data + pos)), vt)));
            if (m0 != 0) return pos + static_cast<std::size_t>(std::countr_zero(m0));
            const unsigned m1 = static_cast<unsigned>(_mm_movemask_epi8(
                _mm_cmpeq_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(data + pos + 16)), vt)));
            if (m1 != 0) return pos + 16 + static_cast<std::size_t>(std::countr_zero(m1));
        }
        if (pos + 16 <= n) {
            const unsigned mask = static_cast<unsigned>(_mm_movemask_epi8(
                _mm_cmpeq_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(data + pos)), vt)));
            if (mask != 0) return pos + static_cast<std::size_t>(std::countr_zero(mask));
            pos += 16;
        }
    }
#endif
    while (pos < n) {
        if (data[pos] == target) return pos;
        ++pos;
    }
    return std::string_view::npos;
}

[[nodiscard]] inline std::size_t find_any2_simd(
    const char* data, std::size_t pos, std::size_t n, char c0, char c1) noexcept {
#if defined(__aarch64__) || defined(__ARM_NEON)
    if (pos + 16 <= n) {
        const uint8x16_t v0 = vdupq_n_u8(static_cast<std::uint8_t>(c0));
        const uint8x16_t v1 = vdupq_n_u8(static_cast<std::uint8_t>(c1));
        while (pos + 16 <= n) {
            const uint8x16_t v = vld1q_u8(reinterpret_cast<const std::uint8_t*>(data + pos));
            const uint8x16_t eq = vorrq_u8(vceqq_u8(v, v0), vceqq_u8(v, v1));
            const std::uint64_t mask = vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16(vreinterpretq_u16_u8(eq), 4)), 0);
            if (mask != 0) return pos + (static_cast<std::size_t>(std::countr_zero(mask)) >> 2);
            pos += 16;
        }
    }
    if (pos + 8 <= n) {
        const uint8x8_t v = vld1_u8(reinterpret_cast<const std::uint8_t*>(data + pos));
        const uint8x8_t eq = vorr_u8(vceq_u8(v, vdup_n_u8(static_cast<std::uint8_t>(c0))),
                                     vceq_u8(v, vdup_n_u8(static_cast<std::uint8_t>(c1))));
        const std::uint64_t mask = vget_lane_u64(vreinterpret_u64_u8(eq), 0);
        if (mask != 0) return pos + (static_cast<std::size_t>(std::countr_zero(mask)) >> 3);
        pos += 8;
    }
#elif defined(__SSE2__) || defined(__x86_64__) || defined(_M_X64)
    if (pos + 32 <= n && fsus::detail::has_avx2()) {
        const auto hit = fsus::detail::find_any_avx2(data, pos, n, c0, c1);
        return hit == n ? std::string_view::npos : hit;
    }
    if (pos + 16 <= n) {
        const __m128i v0 = _mm_set1_epi8(c0);
        const __m128i v1 = _mm_set1_epi8(c1);
        while (pos + 16 <= n) {
            const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(data + pos));
            const __m128i eq = _mm_or_si128(_mm_cmpeq_epi8(v, v0), _mm_cmpeq_epi8(v, v1));
            const unsigned mask = static_cast<unsigned>(_mm_movemask_epi8(eq));
            if (mask != 0) return pos + static_cast<std::size_t>(std::countr_zero(mask));
            pos += 16;
        }
    }
#endif
    while (pos < n) {
        const char ch = data[pos];
        if (ch == c0 || ch == c1) return pos;
        ++pos;
    }
    return std::string_view::npos;
}

[[nodiscard]] inline std::size_t find_any4_simd(
    const char* data, std::size_t pos, std::size_t n, char c0, char c1, char c2, char c3) noexcept {
#if defined(__aarch64__) || defined(__ARM_NEON)
    if (pos + 16 <= n) {
        const uint8x16_t v0 = vdupq_n_u8(static_cast<std::uint8_t>(c0));
        const uint8x16_t v1 = vdupq_n_u8(static_cast<std::uint8_t>(c1));
        const uint8x16_t v2 = vdupq_n_u8(static_cast<std::uint8_t>(c2));
        const uint8x16_t v3 = vdupq_n_u8(static_cast<std::uint8_t>(c3));
        while (pos + 16 <= n) {
            const uint8x16_t v = vld1q_u8(reinterpret_cast<const std::uint8_t*>(data + pos));
            const uint8x16_t eq = vorrq_u8(vorrq_u8(vceqq_u8(v, v0), vceqq_u8(v, v1)),
                                           vorrq_u8(vceqq_u8(v, v2), vceqq_u8(v, v3)));
            const uint64_t mask = vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16(vreinterpretq_u16_u8(eq), 4)), 0);
            if (mask != 0) return pos + (static_cast<std::size_t>(std::countr_zero(mask)) >> 2);
            pos += 16;
        }
    }
    if (pos + 8 <= n) {
        const uint8x8_t v = vld1_u8(reinterpret_cast<const std::uint8_t*>(data + pos));
        const uint8x8_t eq = vorr_u8(
            vorr_u8(vceq_u8(v, vdup_n_u8(static_cast<std::uint8_t>(c0))),
                    vceq_u8(v, vdup_n_u8(static_cast<std::uint8_t>(c1)))),
            vorr_u8(vceq_u8(v, vdup_n_u8(static_cast<std::uint8_t>(c2))),
                    vceq_u8(v, vdup_n_u8(static_cast<std::uint8_t>(c3)))));
        const std::uint64_t mask = vget_lane_u64(vreinterpret_u64_u8(eq), 0);
        if (mask != 0) return pos + (static_cast<std::size_t>(std::countr_zero(mask)) >> 3);
        pos += 8;
    }
#elif defined(__SSE2__) || defined(__x86_64__) || defined(_M_X64)
    if (pos + 32 <= n && fsus::detail::has_avx2()) {
        const auto hit = fsus::detail::find_any_avx2(data, pos, n, c0, c1, c2, c3);
        return hit == n ? std::string_view::npos : hit;
    }
    if (pos + 16 <= n) {
        const __m128i v0 = _mm_set1_epi8(c0);
        const __m128i v1 = _mm_set1_epi8(c1);
        const __m128i v2 = _mm_set1_epi8(c2);
        const __m128i v3 = _mm_set1_epi8(c3);
        while (pos + 16 <= n) {
            const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(data + pos));
            const __m128i eq = _mm_or_si128(_mm_or_si128(_mm_cmpeq_epi8(v, v0), _mm_cmpeq_epi8(v, v1)),
                                            _mm_or_si128(_mm_cmpeq_epi8(v, v2), _mm_cmpeq_epi8(v, v3)));
            const unsigned mask = static_cast<unsigned>(_mm_movemask_epi8(eq));
            if (mask != 0) return pos + static_cast<std::size_t>(std::countr_zero(mask));
            pos += 16;
        }
    }
#endif
    while (pos < n) {
        const char ch = data[pos];
        if (ch == c0 || ch == c1 || ch == c2 || ch == c3) return pos;
        ++pos;
    }
    return std::string_view::npos;
}

[[gnu::always_inline]] inline void copy_small_inline(char* dst, const char* src, std::size_t n) noexcept {
    if (n <= 32) [[likely]] {
        if (n >= 16) {
            std::memcpy(dst, src, 16);
            std::memcpy(dst + n - 16, src + n - 16, 16);
        } else if (n >= 8) {
            std::memcpy(dst, src, 8);
            std::memcpy(dst + n - 8, src + n - 8, 8);
        } else if (n >= 4) {
            std::memcpy(dst, src, 4);
            std::memcpy(dst + n - 4, src + n - 4, 4);
        } else if (n > 0) {
            dst[0] = src[0];
            if (n >= 2) dst[1] = src[1];
            if (n == 3) dst[2] = src[2];
        }
        return;
    }
    std::memcpy(dst, src, n);
}

[[nodiscard]] inline std::size_t find_double_byte_simd(
    const char* data, std::size_t pos, std::size_t n, char target) noexcept {
    while (pos + 1 < n) {
        const std::size_t p = find_byte_simd(data, pos, n - 1, target);
        if (p == std::string_view::npos) return std::string_view::npos;
        if (data[p + 1] == target) return p;
        pos = p + 1;
    }
    return std::string_view::npos;
}

#if defined(__x86_64__)
template<const InlineByteClass& syntax, bool Copy = false>
__attribute__((target("avx2")))
std::size_t inline_end_avx2(const char* data, std::size_t pos, std::size_t n, char* dst = nullptr) noexcept {
    const auto low = _mm256_broadcastsi128_si256(_mm_loadu_si128(reinterpret_cast<const __m128i*>(syntax.low_masks.data())));
    const auto high = _mm256_broadcastsi128_si256(_mm_loadu_si128(reinterpret_cast<const __m128i*>(InlineHighMasks.data())));
    const auto nibble = _mm256_set1_epi8(15);
    for (; pos + 32 <= n; pos += 32) {
        const auto v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + pos));
        const auto flags = _mm256_shuffle_epi8(low, v & nibble) & _mm256_shuffle_epi8(high, _mm256_srli_epi16(v, 4) & nibble);
        if constexpr (Copy) {
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst), v);
            dst += 32;
        }
        const auto mask = ~static_cast<unsigned>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(flags, _mm256_setzero_si256())));
        if (mask) return pos + std::countr_zero(mask);
    }
    while (pos < n && !syntax.flags[static_cast<unsigned char>(data[pos])]) {
        if constexpr (Copy) *dst++ = data[pos];
        ++pos;
    }
    return pos;
}
#endif

template <const InlineByteClass& syntax>
[[nodiscard]] std::size_t plain_inline_end(std::string_view line, std::size_t pos) noexcept {
    if (pos == line.size() || syntax.flags[static_cast<unsigned char>(line[pos])]) return pos;

#if defined(__aarch64__)
    const std::size_t rem = line.size() - pos;
    if (rem >= 8) {
        const auto low_masks = vld1q_u8(syntax.low_masks.data());
        const auto high_masks = vld1q_u8(InlineHighMasks.data());
        const auto nibble = vdupq_n_u8(15);
        for (; line.size() - pos >= 16; pos += 16) {
            const auto bytes = vld1q_u8(reinterpret_cast<const std::uint8_t*>(line.data() + pos));
            const auto lo = vqtbl1q_u8(low_masks, vandq_u8(bytes, nibble));
            const auto hi = vqtbl1q_u8(high_masks, vshrq_n_u8(bytes, 4));
            const auto hit = vtstq_u8(lo, hi);
            const auto mask64 = vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16(vreinterpretq_u16_u8(hit), 4)), 0);
            if (mask64 != 0) return pos + (static_cast<std::size_t>(std::countr_zero(mask64)) >> 2);
        }
        if (line.size() - pos >= 8) {
            const auto bytes8 = vld1_u8(reinterpret_cast<const std::uint8_t*>(line.data() + pos));
            const auto lo8 = vqtbl1_u8(low_masks, vand_u8(bytes8, vdup_n_u8(15)));
            const auto hi8 = vqtbl1_u8(high_masks, vshr_n_u8(bytes8, 4));
            const auto hit8 = vtst_u8(lo8, hi8);
            const auto mask64 = vget_lane_u64(vreinterpret_u64_u8(hit8), 0);
            if (mask64 != 0) return pos + (static_cast<std::size_t>(std::countr_zero(mask64)) >> 3);
            pos += 8;
        }
    }
#elif defined(__SSSE3__)
    if (line.size() - pos >= 32 && fsus::detail::has_avx2())
        return inline_end_avx2<syntax>(line.data(), pos, line.size());
    if (line.size() - pos >= 16) {
        const auto low_masks = _mm_loadu_si128(reinterpret_cast<const __m128i*>(syntax.low_masks.data()));
        const auto high_masks = _mm_loadu_si128(reinterpret_cast<const __m128i*>(InlineHighMasks.data()));
        const auto nibble = _mm_set1_epi8(15);
        for (; line.size() - pos >= 16; pos += 16) {
            const auto bytes = _mm_loadu_si128(reinterpret_cast<const __m128i*>(line.data() + pos));
            const auto lo = _mm_shuffle_epi8(low_masks, _mm_and_si128(bytes, nibble));
            const auto hi = _mm_shuffle_epi8(high_masks, _mm_and_si128(_mm_srli_epi16(bytes, 4), nibble));
            const auto equal = _mm_cmpeq_epi8(_mm_and_si128(lo, hi), _mm_setzero_si128());
            const auto matches = static_cast<unsigned>(_mm_movemask_epi8(equal)) ^ 0xffffu;
            if (matches != 0) return pos + std::countr_zero(matches);
        }
    }
#endif

    while (pos < line.size() && !syntax.flags[static_cast<unsigned char>(line[pos])]) ++pos;
    return pos;
}

// Single-pass fused SIMD copy-scan: speculatively stores plain bytes to dst while classifying in 1 pass.
// Caller guarantees dst has at least (n - pos) bytes of writable space.
template <const InlineByteClass& syntax>
[[gnu::always_inline]] [[nodiscard]] inline std::size_t copy_plain_simd(
    const char* __restrict__ src, std::size_t pos, std::size_t n, char*& dst) noexcept {
    if (pos >= n || syntax.flags[static_cast<unsigned char>(src[pos])]) return pos;
    char* __restrict__ d = dst;
#if defined(__aarch64__)
    if (n - pos >= 8) {
        const uint8x16_t low_masks = vld1q_u8(syntax.low_masks.data());
        const uint8x16_t high_masks = vld1q_u8(InlineHighMasks.data());
        const uint8x16_t nibble = vdupq_n_u8(15);
        for (; pos + 16 <= n; pos += 16, d += 16) {
            const uint8x16_t bytes = vld1q_u8(reinterpret_cast<const std::uint8_t*>(src + pos));
            vst1q_u8(reinterpret_cast<std::uint8_t*>(d), bytes);
            const uint8x16_t lo = vqtbl1q_u8(low_masks, vandq_u8(bytes, nibble));
            const uint8x16_t hi = vqtbl1q_u8(high_masks, vshrq_n_u8(bytes, 4));
            const uint8x16_t hit = vtstq_u8(lo, hi);
            const std::uint64_t mask64 = vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16(vreinterpretq_u16_u8(hit), 4)), 0);
            if (mask64 != 0) {
                const std::size_t adv = static_cast<std::size_t>(std::countr_zero(mask64)) >> 2;
                dst = d + adv;
                return pos + adv;
            }
        }
        if (pos + 8 <= n) {
            const uint8x8_t bytes8 = vld1_u8(reinterpret_cast<const std::uint8_t*>(src + pos));
            vst1_u8(reinterpret_cast<std::uint8_t*>(d), bytes8);
            const uint8x8_t lo8 = vqtbl1_u8(low_masks, vand_u8(bytes8, vdup_n_u8(15)));
            const uint8x8_t hi8 = vqtbl1_u8(high_masks, vshr_n_u8(bytes8, 4));
            const uint8x8_t hit8 = vtst_u8(lo8, hi8);
            const std::uint64_t mask64 = vget_lane_u64(vreinterpret_u64_u8(hit8), 0);
            if (mask64 != 0) {
                const std::size_t adv = static_cast<std::size_t>(std::countr_zero(mask64)) >> 3;
                dst = d + adv;
                return pos + adv;
            }
            pos += 8;
            d += 8;
        }
    }
#elif defined(__SSSE3__)
    if (n - pos >= 32 && fsus::detail::has_avx2()) {
        const auto stop = inline_end_avx2<syntax, true>(src, pos, n, dst);
        dst += stop - pos;
        return stop;
    }
    if (n - pos >= 16) {
        const __m128i low_masks = _mm_loadu_si128(reinterpret_cast<const __m128i*>(syntax.low_masks.data()));
        const __m128i high_masks = _mm_loadu_si128(reinterpret_cast<const __m128i*>(InlineHighMasks.data()));
        const __m128i nibble = _mm_set1_epi8(15);
        for (; pos + 16 <= n; pos += 16, d += 16) {
            const __m128i bytes = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + pos));
            _mm_storeu_si128(reinterpret_cast<__m128i*>(d), bytes);
            const __m128i lo = _mm_shuffle_epi8(low_masks, _mm_and_si128(bytes, nibble));
            const __m128i hi = _mm_shuffle_epi8(high_masks, _mm_and_si128(_mm_srli_epi16(bytes, 4), nibble));
            const __m128i equal = _mm_cmpeq_epi8(_mm_and_si128(lo, hi), _mm_setzero_si128());
            const unsigned matches = static_cast<unsigned>(_mm_movemask_epi8(equal)) ^ 0xffffu;
            if (matches != 0) {
                const std::size_t adv = static_cast<std::size_t>(std::countr_zero(matches));
                dst = d + adv;
                return pos + adv;
            }
        }
    }
#endif
    while (pos < n) {
        const char c = src[pos];
        if (syntax.flags[static_cast<unsigned char>(c)]) { dst = d; return pos; }
        *d++ = c;
        ++pos;
    }
    dst = d;
    return pos;
}

// Single-pass fused copy-until-byte (copies [pos, stop) into dst and returns stop, or n if not found).
// Caller guarantees dst has at least (n - pos) bytes of writable space.
[[gnu::always_inline]] [[nodiscard]] inline std::size_t copy_until_byte_simd(
    const char* __restrict__ src, std::size_t pos, std::size_t n, char target, char*& dst) noexcept {
    char* __restrict__ d = dst;
#if defined(__aarch64__)
    if (pos + 16 <= n) {
        const uint8x16_t vt = vdupq_n_u8(static_cast<std::uint8_t>(target));
        for (; pos + 16 <= n; pos += 16, d += 16) {
            const uint8x16_t v = vld1q_u8(reinterpret_cast<const std::uint8_t*>(src + pos));
            vst1q_u8(reinterpret_cast<std::uint8_t*>(d), v);
            const uint8x16_t eq = vceqq_u8(v, vt);
            const std::uint64_t mask = vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16(vreinterpretq_u16_u8(eq), 4)), 0);
            if (mask != 0) {
                const std::size_t adv = static_cast<std::size_t>(std::countr_zero(mask)) >> 2;
                dst = d + adv;
                return pos + adv;
            }
        }
    }
    if (pos + 8 <= n) {
        const uint8x8_t v = vld1_u8(reinterpret_cast<const std::uint8_t*>(src + pos));
        vst1_u8(reinterpret_cast<std::uint8_t*>(d), v);
        const uint8x8_t eq = vceq_u8(v, vdup_n_u8(static_cast<std::uint8_t>(target)));
        const std::uint64_t mask = vget_lane_u64(vreinterpret_u64_u8(eq), 0);
        if (mask != 0) {
            const std::size_t adv = static_cast<std::size_t>(std::countr_zero(mask)) >> 3;
            dst = d + adv;
            return pos + adv;
        }
        pos += 8;
        d += 8;
    }
#elif defined(__SSE2__) || defined(__x86_64__) || defined(_M_X64)
    if (pos + 16 <= n) {
        const __m128i vt = _mm_set1_epi8(target);
        for (; pos + 16 <= n; pos += 16, d += 16) {
            const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + pos));
            _mm_storeu_si128(reinterpret_cast<__m128i*>(d), v);
            const unsigned mask = static_cast<unsigned>(_mm_movemask_epi8(_mm_cmpeq_epi8(v, vt)));
            if (mask != 0) {
                const std::size_t adv = static_cast<std::size_t>(std::countr_zero(mask));
                dst = d + adv;
                return pos + adv;
            }
        }
    }
#endif
    while (pos < n) {
        const char c = src[pos];
        if (c == target) { dst = d; return pos; }
        *d++ = c;
        ++pos;
    }
    dst = d;
    return n;
}

// Direct-to-std::string raw-pointer writer (zero 4 KiB stack buffer, zero double copy, zero dyld memcpy stubs on tags/slices).
class MdOut {
public:
    explicit MdOut(std::string& out) : out_(&out) { bind(); }
    ~MdOut() noexcept { flush(); }

    MdOut(const MdOut&) = delete;
    MdOut& operator=(const MdOut&) = delete;

    [[gnu::always_inline]] inline void flush() noexcept {
        if (base_) {
            out_->resize(static_cast<std::size_t>(p_ - base_));
            base_ = p_ = end_ = nullptr;
        }
    }

    [[nodiscard]] [[gnu::always_inline]] inline std::size_t avail() const noexcept {
        return static_cast<std::size_t>(end_ - p_);
    }

    inline void retarget(std::string& out) {
        flush();
        out_ = &out;
        bind();
    }

    [[nodiscard]] [[gnu::always_inline]] inline std::size_t size() const noexcept {
        return base_ ? static_cast<std::size_t>(p_ - base_) : out_->size();
    }

    [[gnu::always_inline]] inline void push(char c) {
        if (p_ == end_) [[unlikely]] grow(1);
        *p_++ = c;
    }

    [[gnu::always_inline]] inline void append(const char* s, std::size_t n) {
        if (n == 0) return;
        if (static_cast<std::size_t>(end_ - p_) < n) [[unlikely]] grow(n);
        copy_small_inline(p_, s, n);
        p_ += n;
    }

    template <std::size_t N>
    [[gnu::always_inline]] inline void append(const char (&lit)[N]) {
        constexpr std::size_t len = N - 1;
        if constexpr (len > 0) {
            if (static_cast<std::size_t>(end_ - p_) < len) [[unlikely]] grow(len);
            std::memcpy(p_, lit, len);
            p_ += len;
        }
    }

    [[gnu::always_inline]] inline void append(std::string_view sv) { append(sv.data(), sv.size()); }

    [[gnu::always_inline]] inline char* reserve_contiguous(std::size_t n) {
        if (static_cast<std::size_t>(end_ - p_) < n) [[unlikely]] grow(n);
        return p_;
    }

    [[gnu::always_inline]] inline void ensure(std::size_t n) {
        if (static_cast<std::size_t>(end_ - p_) < n) [[unlikely]] grow(n);
    }

    [[nodiscard]] [[gnu::always_inline]] inline char* raw_ptr() const noexcept { return p_; }
    [[nodiscard]] [[gnu::always_inline]] inline char* raw_end() const noexcept { return end_; }

    [[gnu::always_inline]] inline void commit(char* new_p) noexcept { p_ = new_p; }

    inline void pop_trailing_space(std::size_t min_size) noexcept {
        if (base_) [[likely]] {
            char* const floor = base_ + min_size;
            while (p_ > floor && (p_[-1] == ' ' || p_[-1] == '\t')) --p_;
        } else {
            while (out_->size() > min_size && (out_->back() == ' ' || out_->back() == '\t')) out_->pop_back();
        }
    }

    void emplace_slice_to(std::vector<std::string>& dst, std::size_t start) {
        if (base_) [[likely]] {
            dst.emplace_back(base_ + start, static_cast<std::size_t>(p_ - (base_ + start)));
        } else {
            dst.emplace_back(out_->data() + start, out_->size() - start);
        }
    }

private:
    void bind() {
        const std::size_t used = out_->size();
        const std::size_t cap = std::max<std::size_t>(out_->capacity(), used + 256);
        out_->resize_and_overwrite(cap, [](char*, std::size_t n) noexcept { return n; });
        base_ = out_->data();
        p_ = base_ + used;
        end_ = base_ + out_->size();
    }

    [[gnu::noinline]] void grow(std::size_t need) {
        if (!base_) {
            bind();
            if (static_cast<std::size_t>(end_ - p_) >= need) return;
        }
        const std::size_t used = static_cast<std::size_t>(p_ - base_);
        const std::size_t new_cap = std::max<std::size_t>(used + need + 128, used * 2 + 256);
        out_->resize_and_overwrite(new_cap, [](char*, std::size_t n) noexcept { return n; });
        base_ = out_->data();
        p_ = base_ + used;
        end_ = base_ + out_->size();
    }

    std::string* out_;
    char* base_ = nullptr;
    char* p_ = nullptr;
    char* end_ = nullptr;
};

[[gnu::always_inline]] inline void append_html_escaped_raw(char*& dst, char c) noexcept {
    switch (c) {
        case '&':  std::memcpy(dst, "&amp;",  5); dst += 5; break;
        case '<':  std::memcpy(dst, "&lt;",   4); dst += 4; break;
        case '>':  std::memcpy(dst, "&gt;",   4); dst += 4; break;
        case '"':  std::memcpy(dst, "&quot;", 6); dst += 6; break;
        case '\'': std::memcpy(dst, "&#39;",  5); dst += 5; break;
        default:   *dst++ = c; break;
    }
}

[[gnu::always_inline]] inline void append_html_escaped_char(MdOut& out, char c) {
    switch (c) {
        case '&':  out.append("&amp;"); break;
        case '<':  out.append("&lt;"); break;
        case '>':  out.append("&gt;"); break;
        case '"':  out.append("&quot;"); break;
        case '\'': out.append("&#39;"); break;
        default:   out.push(c); break;
    }
}

[[gnu::noinline]] void append_html_escaped_slow(MdOut& out, std::string_view s, std::size_t pos) {
    const std::size_t n = s.size();
    const char* const src = s.data();
    append_html_escaped_char(out, src[pos++]);
    while (pos < n) {
        char* p = out.reserve_contiguous((n - pos) + 8);
        const std::size_t end = copy_plain_simd<HtmlEscapeSyntax>(src, pos, n, p);
        out.commit(p);
        pos = end;
        if (pos == n) break;
        append_html_escaped_char(out, src[pos++]);
    }
}

[[gnu::always_inline]] inline void append_html_escaped(MdOut& out, std::string_view s) {
    if (s.empty()) return;
    char* p = out.reserve_contiguous(s.size() + 8);
    const std::size_t end = copy_plain_simd<HtmlEscapeSyntax>(s.data(), 0, s.size(), p);
    out.commit(p);
    if (end == s.size()) [[likely]] return;
    append_html_escaped_slow(out, s, end);
}

[[gnu::noinline]] bool is_safe_url_scheme_slow(std::string_view url, bool allow_private_attachment) noexcept {
    char lower_buf[24];
    const std::size_t n = std::min<std::size_t>(url.size(), sizeof(lower_buf));
    for (std::size_t i = 0; i < n; ++i) {
        char c = url[i];
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        lower_buf[i] = c;
    }
    const std::string_view lower(lower_buf, n);
    if (lower.starts_with("https://") || lower.starts_with("http://") || lower.starts_with("mailto:")) {
        return true;
    }
    if (allow_private_attachment && lower.starts_with("fsus-media:")) {
        return true;
    }
    // Allow relative path without scheme colon before first '/'
    auto colon = url.find(':');
    auto slash = url.find('/');
    return colon == std::string_view::npos || (slash != std::string_view::npos && slash < colon);
}

[[gnu::always_inline]] inline bool is_safe_url(std::string_view url, bool allow_private_attachment) noexcept {
    while (!url.empty() && (url.front() == ' ' || url.front() == '\t')) url.remove_prefix(1);
    while (!url.empty() && (url.back() == ' ' || url.back() == '\t')) url.remove_suffix(1);
    if (url.empty()) return false;
    const char* const p = url.data();
    const std::size_t n = url.size();
    std::size_t i = 0;
#if defined(__aarch64__)
    if (n >= 16) {
        const uint8x16_t v7f = vdupq_n_u8(0x7Fu);
        for (; i + 16 <= n; i += 16) {
            const uint8x16_t v = vld1q_u8(reinterpret_cast<const std::uint8_t*>(p + i));
            if (vminvq_u8(v) < 0x20u || vmaxvq_u8(vceqq_u8(v, v7f)) != 0) [[unlikely]] return false;
        }
    }
    if (i + 8 <= n) {
        const uint8x8_t v = vld1_u8(reinterpret_cast<const std::uint8_t*>(p + i));
        if (vminv_u8(v) < 0x20u || vmaxv_u8(vceq_u8(v, vdup_n_u8(0x7Fu))) != 0) [[unlikely]] return false;
        i += 8;
    }
#elif defined(__x86_64__)
    if (n >= 32 && fsus::detail::has_avx2()) {
        if (!fsus::detail::valid_text_avx2(url, fsus::detail::ByteRule::Url)) return false;
        i = n;
    }
#endif
    for (; i < n; ++i) {
        const unsigned char c = static_cast<unsigned char>(p[i]);
        if (c < 0x20u || c == 0x7Fu) [[unlikely]] return false;
    }
    if (url.front() == '/' && (url.size() == 1 || url[1] != '/')) return true;
    if (url.front() == '#') return true;
    return is_safe_url_scheme_slow(url, allow_private_attachment);
}

// Zero-node flat slug frequency table (POD inline linear scan for <= 8 short slugs, open-addressed for large docs)
class FlatSlugTable {
public:
    [[gnu::always_inline]] inline int next_count(std::string_view base) {
        const std::uint64_t h = hash_sv(base);
        if (ht_.empty()) [[likely]] {
            for (std::size_t i = 0; i < small_n_; ++i) {
                const auto& s = small_[i];
                if (s.hash == h && s.len == base.size() && std::memcmp(s.buf, base.data(), s.len) == 0) {
                    return small_[i].count++;
                }
            }
            if (small_n_ < small_.size() && base.size() <= sizeof(SmallEntry::buf)) [[likely]] {
                auto& dst = small_[small_n_++];
                dst.hash = h;
                dst.len = static_cast<std::uint8_t>(base.size());
                dst.count = 1;
                std::memcpy(dst.buf, base.data(), base.size());
                return 0;
            }
        }
        return next_count_slow(base, h);
    }

private:
    struct SmallEntry {
        std::uint64_t hash;
        int count;
        std::uint8_t len;
        char buf[48];
    };
    struct Entry {
        std::uint64_t hash = 0;
        std::string key;
        int count = 0;
    };

    [[gnu::noinline]] int next_count_slow(std::string_view base, std::uint64_t h) {
        if (ht_.empty()) {
            entries_.reserve(64);
            for (std::size_t i = 0; i < small_n_; ++i) {
                entries_.push_back(Entry{small_[i].hash, std::string(small_[i].buf, small_[i].len), small_[i].count});
            }
            small_n_ = 0;
            rehash(64);
        }
        if ((entries_.size() + 1) * 2 >= ht_.size()) rehash(ht_.size() * 2);
        const std::size_t mask = ht_.size() - 1;
        std::size_t slot = static_cast<std::size_t>(h) & mask;
        while (ht_[slot] != 0) {
            auto& e = entries_[ht_[slot] - 1];
            if (e.hash == h && e.key == base) return e.count++;
            slot = (slot + 1) & mask;
        }
        entries_.push_back(Entry{h, std::string(base), 1});
        ht_[slot] = static_cast<std::uint32_t>(entries_.size());
        return 0;
    }

    [[gnu::always_inline]] static inline std::uint64_t hash_sv(std::string_view s) noexcept {
        std::uint64_t h = 14695981039346656037ULL ^ s.size();
        const char* p = s.data();
        std::size_t rem = s.size();
        while (rem >= 8) {
            std::uint64_t w;
            std::memcpy(&w, p, 8);
            h = (h ^ w) * 1099511628211ULL;
            p += 8;
            rem -= 8;
        }
        while (rem > 0) {
            h = (h ^ static_cast<unsigned char>(*p++)) * 1099511628211ULL;
            --rem;
        }
        return h ^ (h >> 33);
    }

    void rehash(std::size_t new_sz) {
        ht_.assign(new_sz, 0u);
        const std::size_t mask = new_sz - 1;
        for (std::size_t i = 0; i < entries_.size(); ++i) {
            std::size_t slot = static_cast<std::size_t>(entries_[i].hash) & mask;
            while (ht_[slot] != 0) slot = (slot + 1) & mask;
            ht_[slot] = static_cast<std::uint32_t>(i + 1);
        }
    }

    std::array<SmallEntry, 8> small_;
    std::size_t small_n_ = 0;
    std::vector<Entry> entries_;
    std::vector<std::uint32_t> ht_;
};

consteval std::array<std::uint8_t, 256> build_slug_char_lut() noexcept {
    std::array<std::uint8_t, 256> t{};
    for (int c = 'A'; c <= 'Z'; ++c) t[static_cast<std::size_t>(c)] = static_cast<std::uint8_t>(c - 'A' + 'a');
    for (int c = 'a'; c <= 'z'; ++c) t[static_cast<std::size_t>(c)] = static_cast<std::uint8_t>(c);
    for (int c = '0'; c <= '9'; ++c) t[static_cast<std::size_t>(c)] = static_cast<std::uint8_t>(c);
    for (int c = 0x80; c < 256; ++c) t[static_cast<std::size_t>(c)] = static_cast<std::uint8_t>(c);
    t[static_cast<std::size_t>(' ')] = '-';
    t[static_cast<std::size_t>('-')] = '-';
    t[static_cast<std::size_t>('_')] = '-';
    return t;
}
alignas(64) constexpr auto kSlugCharLut = build_slug_char_lut();

void make_slug_into(std::string_view text, FlatSlugTable& used_counts, std::string& base) {
    base.clear();
    bool prev_dash = false;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const std::uint8_t m = kSlugCharLut[static_cast<unsigned char>(text[i])];
        if (m == 0) continue;
        if (m == '-') {
            if (!base.empty() && !prev_dash) {
                base.push_back('-');
                prev_dash = true;
            }
        } else {
            base.push_back(static_cast<char>(m));
            prev_dash = false;
        }
    }
    while (!base.empty() && base.back() == '-') base.pop_back();
    if (base.empty()) base.assign("section", 7);
    const int cnt = used_counts.next_count(base);
    if (cnt == 0) return;
    char num[16];
    auto [ptr, ec] = std::to_chars(num, num + sizeof(num), cnt);
    (void)ec;
    base.push_back('-');
    base.append(num, static_cast<std::size_t>(ptr - num));
}

std::string make_slug(std::string_view text, FlatSlugTable& used_counts) {
    std::string base;
    base.reserve(text.size() + 4);
    make_slug_into(text, used_counts, base);
    return base;
}

std::string_view trim_inline_text(std::string_view text) noexcept {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) text.remove_prefix(1);
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t')) text.remove_suffix(1);
    return text;
}

std::string_view strip_inline_markdown_to_text(std::string_view line, std::string& scratch) {
    std::size_t pos = plain_inline_end<TextInlineSyntax>(line, 0);
    if (pos == line.size()) return trim_inline_text(line);

    scratch.assign(line.substr(0, pos));
    while (pos < line.size()) {
        const char c = line[pos];
        if (c == '`') {
            ++pos;
            const auto end = std::min(find_byte_simd(line.data(), pos, line.size(), '`'), line.size());
            scratch.append(line.substr(pos, end - pos));
            pos = end < line.size() ? end + 1 : end;
        } else if (c == '[' || (c == '!' && pos + 1 < line.size() && line[pos + 1] == '[')) {
            pos += c == '[' ? 1 : 2;
            const auto end = std::min(find_byte_simd(line.data(), pos, line.size(), ']'), line.size());
            scratch.append(line.substr(pos, end - pos));
            pos = end < line.size() ? end + 1 : end;
            if (pos < line.size() && line[pos] == '(') {
                int depth = 1;
                ++pos;
                while (pos < line.size() && depth > 0) {
                    if (line[pos] == '(') ++depth;
                    else if (line[pos] == ')') --depth;
                    ++pos;
                }
            }
        } else if (c == '*' || c == '_' || c == '~') {
            ++pos;
        } else if (c == '\\' && pos + 1 < line.size()) {
            scratch.push_back(line[pos + 1]);
            pos += 2;
        } else {
            // A lone '!' or final backslash survives as a literal.
            const auto end = plain_inline_end<TextInlineSyntax>(line, pos + 1);
            scratch.append(line.substr(pos, end - pos));
            pos = end;
            continue;
        }
        const auto end = plain_inline_end<TextInlineSyntax>(line, pos);
        scratch.append(line.substr(pos, end - pos));
        pos = end;
    }
    return trim_inline_text(scratch);
}

// Single-pass inline-strip + slugify directly from raw heading text into stack buf[256]
[[gnu::noinline]] void append_heading_slug_direct(
    MdOut& out, std::string_view htext, FlatSlugTable& used_counts,
    std::string& inline_scratch, std::string& fallback_buf) {
    if (htext.size() <= 240) [[likely]] {
        char buf[256];
        std::size_t len = 0;
        bool prev_dash = false;
        auto push_slug_byte = [&](unsigned char ch) noexcept {
            const std::uint8_t m = kSlugCharLut[ch];
            if (m == 0) return;
            if (m == '-') {
                if (len > 0 && !prev_dash) {
                    buf[len++] = '-';
                    prev_dash = true;
                }
            } else {
                buf[len++] = static_cast<char>(m);
                prev_dash = false;
            }
        };
        auto push_slug_span = [&](const char* p, std::size_t count) noexcept {
            for (std::size_t k = 0; k < count; ++k) push_slug_byte(static_cast<unsigned char>(p[k]));
        };
        const char* const src = htext.data();
        const std::size_t n = htext.size();
        std::size_t pos = 0;
        while (pos < n) {
            const std::size_t plain_end = plain_inline_end<TextInlineSyntax>(htext, pos);
            if (plain_end > pos) {
                push_slug_span(src + pos, plain_end - pos);
                pos = plain_end;
                if (pos >= n) break;
            }
            const char c = src[pos];
            if (c == '`') {
                ++pos;
                const auto end = std::min(find_byte_simd(src, pos, n, '`'), n);
                push_slug_span(src + pos, end - pos);
                pos = end < n ? end + 1 : end;
            } else if (c == '[' || (c == '!' && pos + 1 < n && src[pos + 1] == '[')) {
                pos += (c == '[') ? 1uz : 2uz;
                const auto end = std::min(find_byte_simd(src, pos, n, ']'), n);
                push_slug_span(src + pos, end - pos);
                pos = end < n ? end + 1 : end;
                if (pos < n && src[pos] == '(') {
                    int depth = 1;
                    ++pos;
                    while (pos < n && depth > 0) {
                        if (src[pos] == '(') ++depth;
                        else if (src[pos] == ')') --depth;
                        ++pos;
                    }
                }
            } else if (c == '*' || c == '_' || c == '~') {
                ++pos;
            } else if (c == '\\' && pos + 1 < n) {
                push_slug_byte(static_cast<unsigned char>(src[pos + 1]));
                pos += 2;
            } else {
                push_slug_byte(static_cast<unsigned char>(c));
                ++pos;
            }
        }
        while (len > 0 && buf[len - 1] == '-') --len;
        std::string_view base = (len > 0) ? std::string_view(buf, len) : std::string_view("section", 7);
        const int cnt = used_counts.next_count(base);
        out.append(base);
        if (cnt > 0) [[unlikely]] {
            out.push('-');
            if (cnt < 10) [[likely]] {
                out.push(static_cast<char>('0' + cnt));
            } else if (cnt < 100) {
                out.push(static_cast<char>('0' + cnt / 10));
                out.push(static_cast<char>('0' + cnt % 10));
            } else {
                char num[16];
                auto [ptr, ec] = std::to_chars(num, num + sizeof(num), cnt);
                (void)ec;
                out.append(num, static_cast<std::size_t>(ptr - num));
            }
        }
        return;
    }
    const auto clean = strip_inline_markdown_to_text(htext, inline_scratch);
    make_slug_into(clean, used_counts, fallback_buf);
    out.append(fallback_buf);
}

[[nodiscard]] bool is_md_ws(char c) noexcept {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
}

[[nodiscard]] bool is_md_digit(char c) noexcept {
    return c >= '0' && c <= '9';
}

[[nodiscard]] bool is_unescaped_md(std::string_view text, std::size_t pos) noexcept {
    std::size_t bs = 0;
    while (pos > bs && text[pos - 1 - bs] == '\\') ++bs;
    return (bs & 1uz) == 0uz;
}

[[nodiscard]] bool contains_matched_backtick_span_md(std::string_view text, std::size_t start, std::size_t end) noexcept {
    std::size_t pos = find_byte_simd(text.data(), start, end, '`');
    while (pos != std::string_view::npos && pos < end) {
        std::size_t run = 1;
        while (pos + run < text.size() && text[pos + run] == '`') ++run;
        if (is_unescaped_md(text, pos)) {
            std::size_t scan = pos + run;
            while (scan < text.size()) {
                const std::size_t close = find_byte_simd(text.data(), scan, text.size(), '`');
                if (close == std::string_view::npos) break;
                std::size_t close_run = 1;
                while (close + close_run < text.size() && text[close + close_run] == '`') ++close_run;
                if (close_run == run) return true;
                scan = close + close_run;
            }
        }
        pos = find_byte_simd(text.data(), pos + run, end, '`');
    }
    return false;
}

[[nodiscard]] bool find_inline_dollar_math_md(
    std::string_view text,
    std::size_t index,
    std::size_t& dlen_out,
    std::size_t& close_out,
    std::size_t& dol1_fail_until,
    std::size_t& dol2_fail_until) noexcept {
    const std::size_t n = text.size();
    if (index >= n || text[index] != '$' || !is_unescaped_md(text, index)) return false;

    if (index + 1 < n && text[index + 1] == '$') {
        if (index + 2 >= n || index + 2 < dol2_fail_until) return false;
        std::size_t cursor = index + 2;
        while (cursor < n) {
            const std::size_t close = find_double_byte_simd(text.data(), cursor, n, '$');
            if (close == std::string_view::npos) {
                dol2_fail_until = n;
                return false;
            }
            if (!is_unescaped_md(text, close)) {
                cursor = close + 1;
                continue;
            }
            std::string_view body = text.substr(index + 2, close - (index + 2));
            while (!body.empty() && is_md_ws(body.front())) body.remove_prefix(1);
            while (!body.empty() && is_md_ws(body.back())) body.remove_suffix(1);
            if (body.empty()) return false;
            dlen_out = 2;
            close_out = close;
            return true;
        }
        dol2_fail_until = n;
        return false;
    }

    if (index + 1 >= n || index + 1 < dol1_fail_until) return false;
    if (is_md_ws(text[index + 1])) return false;

    std::size_t cursor = index + 1;
    while (cursor < n) {
        const std::size_t close = find_byte_simd(text.data(), cursor, n, '$');
        if (close == std::string_view::npos) {
            dol1_fail_until = n;
            return false;
        }
        const std::string_view span = text.substr(cursor, close - cursor);
        if (find_byte_simd(span.data(), 0, span.size(), '\n') != std::string_view::npos ||
            find_byte_simd(span.data(), 0, span.size(), '\r') != std::string_view::npos) {
            return false;
        }
        if (find_byte_simd(span.data(), 0, span.size(), '`') != std::string_view::npos &&
            contains_matched_backtick_span_md(text, cursor, close)) {
            return false;
        }
        if (!is_unescaped_md(text, close)) {
            cursor = close + 1;
            continue;
        }
        const bool valid_close =
            close > index + 1 &&
            !is_md_ws(text[close - 1]) &&
            !(close + 1 < n && is_md_digit(text[close + 1]));
        if (!valid_close) return false;
        dlen_out = 1;
        close_out = close;
        return true;
    }
    return false;
}

[[nodiscard]] bool has_inline_dollar_math_md(std::string_view line) noexcept {
    std::size_t dol1_fail = 0;
    std::size_t dol2_fail = 0;
    std::size_t pos = 0;
    while (pos < line.size()) {
        const std::size_t hit = find_byte_simd(line.data(), pos, line.size(), '$');
        if (hit == std::string_view::npos) return false;
        std::size_t dlen = 0;
        std::size_t close = 0;
        if (find_inline_dollar_math_md(line, hit, dlen, close, dol1_fail, dol2_fail)) return true;
        pos = (hit + 1 < line.size() && line[hit + 1] == '$') ? (hit + 2) : (hit + 1);
    }
    return false;
}

[[gnu::noinline]] [[nodiscard]] std::size_t find_delim_skipping_code_and_math_slow(
    std::string_view line, std::size_t start, std::size_t pos, char ch, std::size_t count) noexcept {
    const std::size_t n = line.size();
    const char* const data = line.data();
    std::size_t dol1_fail = 0;
    std::size_t dol2_fail = 0;
    while (pos < n) {
        const char c = data[pos];
        if (c == ch) [[likely]] {
            if (count == 1) {
                if (pos > start && !is_md_ws(data[pos - 1])) return pos;
            } else if (pos + 1 < n && data[pos + 1] == ch) {
                if (pos > start && !is_md_ws(data[pos - 1])) return pos;
            }
            ++pos;
        } else if (c == '\\' && pos + 1 < n) {
            if (data[pos + 1] == '(' || data[pos + 1] == '[') {
                const std::string_view needle = (data[pos + 1] == '(') ? std::string_view{"\\)"} : std::string_view{"\\]"};
                if (const auto close = line.find(needle, pos + 2); close != std::string_view::npos) {
                    pos = close + 2;
                } else {
                    pos += 2;
                }
            } else {
                pos += 2;
            }
        } else if (c == '`') {
            std::size_t ticks = 1;
            while (pos + ticks < n && data[pos + ticks] == '`') ++ticks;
            const auto close = (ticks == 1)
                ? find_byte_simd(data, pos + 1, n, '`')
                : line.find(line.substr(pos, ticks), pos + ticks);
            pos = (close != std::string_view::npos) ? (close + ticks) : (pos + ticks);
        } else if (c == '$') {
            std::size_t dlen = 0;
            std::size_t close = 0;
            if (find_inline_dollar_math_md(line, pos, dlen, close, dol1_fail, dol2_fail)) {
                pos = close + dlen;
            } else {
                pos += (pos + 1 < n && data[pos + 1] == '$') ? 2uz : 1uz;
            }
        } else {
            ++pos;
        }
        pos = find_any4_simd(data, pos, n, ch, '\\', '`', '$');
        if (pos == std::string_view::npos) return std::string_view::npos;
    }
    return std::string_view::npos;
}

[[gnu::always_inline]] [[nodiscard]] inline std::size_t find_delim_skipping_code_and_math(
    std::string_view line, std::size_t start, char ch, std::size_t count) noexcept {
    const std::size_t n = line.size();
    const char* const data = line.data();
    const std::size_t pos = find_any4_simd(data, start, n, ch, '\\', '`', '$');
    if (pos == std::string_view::npos) return std::string_view::npos;
    if (data[pos] == ch && pos > start && !is_md_ws(data[pos - 1]) &&
        (count == 1 || (pos + 1 < n && data[pos + 1] == ch))) [[likely]] {
        return pos;
    }
    return find_delim_skipping_code_and_math_slow(line, start, pos, ch, count);
}

struct LinkLabelScanCache {
    std::size_t next_rb = 0;
    bool rb_valid = false;
    std::size_t next_special = 0;
    bool special_valid = false;
    std::size_t scanned_special = std::string_view::npos;
    std::size_t scanned_rb = std::string_view::npos;
};

[[nodiscard]] std::size_t find_link_label_end_md(
    std::string_view line, std::size_t open_bracket, LinkLabelScanCache& cache) noexcept {
    const std::size_t n = line.size();
    std::size_t rb;
    if (cache.rb_valid && cache.next_rb > open_bracket) {
        rb = cache.next_rb;
    } else {
        rb = find_byte_simd(line.data(), open_bracket + 1, n, ']');
        cache.next_rb = rb;
        cache.rb_valid = (rb != std::string_view::npos);
    }
    if (rb == std::string_view::npos) return std::string_view::npos;

    std::size_t sp;
    if (cache.special_valid && cache.next_special > open_bracket) {
        sp = cache.next_special;
    } else {
        sp = find_any4_simd(line.data(), open_bracket + 1, rb, '\\', '`', '$', '$');
        if (sp == std::string_view::npos) [[likely]] return rb;
        cache.next_special = sp;
        cache.special_valid = true;
    }
    if (sp == std::string_view::npos || sp >= rb) return rb;

    if (cache.scanned_special == sp) return cache.scanned_rb;

    std::size_t dol1_fail = 0;
    std::size_t dol2_fail = 0;
    std::size_t pos = sp;
    std::size_t result = std::string_view::npos;
    while (pos < n) {
        const char c = line[pos];
        if (c == '\\' && pos + 1 < n) {
            if (line[pos + 1] == '(' || line[pos + 1] == '[') {
                const std::string_view needle = (line[pos + 1] == '(') ? std::string_view{"\\)"} : std::string_view{"\\]"};
                if (const auto close = line.find(needle, pos + 2); close != std::string_view::npos) {
                    pos = close + 2;
                    continue;
                }
            }
            pos += 2;
            continue;
        }
        if (c == '`') {
            std::size_t ticks = 1;
            while (pos + ticks < n && line[pos + ticks] == '`') ++ticks;
            const auto close = (ticks == 1)
                ? find_byte_simd(line.data(), pos + 1, n, '`')
                : line.find(line.substr(pos, ticks), pos + ticks);
            if (close != std::string_view::npos) {
                pos = close + ticks;
                continue;
            }
            pos += ticks;
            continue;
        }
        if (c == '$') {
            std::size_t dlen = 0;
            std::size_t close = 0;
            if (find_inline_dollar_math_md(line, pos, dlen, close, dol1_fail, dol2_fail)) {
                pos = close + dlen;
                continue;
            }
            pos += (pos + 1 < n && line[pos + 1] == '$') ? 2uz : 1uz;
            continue;
        }
        if (c == ']') {
            result = pos;
            break;
        }
        ++pos;
    }
    cache.scanned_special = sp;
    cache.scanned_rb = result;
    return result;
}

[[gnu::noinline]] void render_inlines_complex(
    MdOut& out, std::string_view line, std::size_t first,
    const HtmlRenderOptions& opts, bool* saw_math, int depth);

[[gnu::always_inline]] inline void render_inlines(
    MdOut& out, std::string_view line, const HtmlRenderOptions& opts,
    bool* saw_math = nullptr, int depth = 0) {
    if (line.empty()) return;
    char* p = out.reserve_contiguous(line.size() + 16);
    const std::size_t first = copy_plain_simd<HtmlInlineSyntax>(line.data(), 0, line.size(), p);
    out.commit(p);
    if (first == line.size()) [[likely]] return;
    render_inlines_complex(out, line, first, opts, saw_math, depth);
}

[[gnu::noinline]] void render_inlines_complex(
    MdOut& out, std::string_view line, std::size_t first,
    const HtmlRenderOptions& opts, bool* saw_math, int depth) {
    constexpr int kMaxInlineDepth = 32;
    if (depth >= kMaxInlineDepth) [[unlikely]] {
        append_html_escaped_slow(out, line, first);
        return;
    }
    const std::size_t n = line.size();
    const char* __restrict__ const src = line.data();
    const std::size_t rem_init = n - first;
    // Reserve generous contiguous space once per line so hot loop stays in register-resident p/end!
    out.ensure(std::min<std::size_t>(rem_init * 4 + 256, 8192));
    char* p = out.raw_ptr();
    char* end = out.raw_end();

    auto ensure_cap = [&](std::size_t need) {
        if (static_cast<std::size_t>(end - p) < need) [[unlikely]] {
            out.commit(p);
            out.ensure(need);
            p = out.raw_ptr();
            end = out.raw_end();
        }
    };
    auto emit_lit = [&]<std::size_t N>(const char (&lit)[N]) {
        constexpr std::size_t len = N - 1;
        ensure_cap(len);
        std::memcpy(p, lit, len);
        p += len;
    };
    auto emit_esc = [&](std::string_view sv) {
        if (sv.empty()) return;
        ensure_cap(sv.size() + 16);
        const std::size_t pe = copy_plain_simd<HtmlEscapeSyntax>(sv.data(), 0, sv.size(), p);
        if (pe == sv.size()) [[likely]] return;
        out.commit(p);
        append_html_escaped_slow(out, sv, pe);
        p = out.raw_ptr();
        end = out.raw_end();
    };
    auto emit_sub = [&](std::string_view sub) {
        if (sub.empty()) return;
        ensure_cap(sub.size() + 16);
        const std::size_t pe = copy_plain_simd<HtmlInlineSyntax>(sub.data(), 0, sub.size(), p);
        if (pe == sub.size()) [[likely]] return;
        out.commit(p);
        render_inlines_complex(out, sub, pe, opts, saw_math, depth + 1);
        p = out.raw_ptr();
        end = out.raw_end();
    };

#if defined(__aarch64__)
    const uint8x16_t h_low_masks = vld1q_u8(HtmlInlineSyntax.low_masks.data());
    const uint8x16_t h_high_masks = vld1q_u8(InlineHighMasks.data());
    const uint8x16_t h_nibble = vdupq_n_u8(15);
    const uint8x8_t h_nibble8 = vdup_n_u8(15);
#elif defined(__SSSE3__)
    const __m128i h_low_masks = _mm_loadu_si128(reinterpret_cast<const __m128i*>(HtmlInlineSyntax.low_masks.data()));
    const __m128i h_high_masks = _mm_loadu_si128(reinterpret_cast<const __m128i*>(InlineHighMasks.data()));
    const __m128i h_nibble = _mm_set1_epi8(15);
#endif

    // Hoisted fused plain-span copy-scan using line-resident SIMD table registers
    auto copy_plain_html = [&](std::size_t pos) -> std::size_t {
        if (pos >= n || HtmlInlineSyntax.flags[static_cast<unsigned char>(src[pos])]) return pos;
        ensure_cap((n - pos) + 16);
#if defined(__aarch64__)
        for (; pos + 16 <= n; pos += 16, p += 16) {
            const uint8x16_t bytes = vld1q_u8(reinterpret_cast<const std::uint8_t*>(src + pos));
            vst1q_u8(reinterpret_cast<std::uint8_t*>(p), bytes);
            const uint8x16_t lo = vqtbl1q_u8(h_low_masks, vandq_u8(bytes, h_nibble));
            const uint8x16_t hi = vqtbl1q_u8(h_high_masks, vshrq_n_u8(bytes, 4));
            const uint8x16_t hit = vtstq_u8(lo, hi);
            const std::uint64_t mask64 = vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16(vreinterpretq_u16_u8(hit), 4)), 0);
            if (mask64 != 0) {
                const std::size_t adv = static_cast<std::size_t>(std::countr_zero(mask64)) >> 2;
                p += adv;
                return pos + adv;
            }
        }
        if (pos + 8 <= n) {
            const uint8x8_t bytes8 = vld1_u8(reinterpret_cast<const std::uint8_t*>(src + pos));
            vst1_u8(reinterpret_cast<std::uint8_t*>(p), bytes8);
            const uint8x8_t lo8 = vqtbl1_u8(h_low_masks, vand_u8(bytes8, h_nibble8));
            const uint8x8_t hi8 = vqtbl1_u8(h_high_masks, vshr_n_u8(bytes8, 4));
            const uint8x8_t hit8 = vtst_u8(lo8, hi8);
            const std::uint64_t mask64 = vget_lane_u64(vreinterpret_u64_u8(hit8), 0);
            if (mask64 != 0) {
                const std::size_t adv = static_cast<std::size_t>(std::countr_zero(mask64)) >> 3;
                p += adv;
                return pos + adv;
            }
            pos += 8;
            p += 8;
        }
#elif defined(__SSSE3__)
        for (; pos + 16 <= n; pos += 16, p += 16) {
            const __m128i bytes = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + pos));
            _mm_storeu_si128(reinterpret_cast<__m128i*>(p), bytes);
            const __m128i lo = _mm_shuffle_epi8(h_low_masks, _mm_and_si128(bytes, h_nibble));
            const __m128i hi = _mm_shuffle_epi8(h_high_masks, _mm_and_si128(_mm_srli_epi16(bytes, 4), h_nibble));
            const __m128i equal = _mm_cmpeq_epi8(_mm_and_si128(lo, hi), _mm_setzero_si128());
            const unsigned matches = static_cast<unsigned>(_mm_movemask_epi8(equal)) ^ 0xffffu;
            if (matches != 0) {
                const std::size_t adv = static_cast<std::size_t>(std::countr_zero(matches));
                p += adv;
                return pos + adv;
            }
        }
#endif
        while (pos < n) {
            const char c = src[pos];
            if (HtmlInlineSyntax.flags[static_cast<unsigned char>(c)]) return pos;
            *p++ = c;
            ++pos;
        }
        return pos;
    };

    // Lazy-initialized O(N^2) guards (skip zeroing link/math caches on lines without them)
    std::uint16_t no_close_mask = 0;
    std::uint8_t init_flags = 0; // bit 0: ticks, bit 1: dollar, bit 2: latex, bit 3: link
    std::uint64_t no_close_ticks_mask;
    std::size_t no_close_long_tick_min;
    std::size_t dol1_fail_until;
    std::size_t dol2_fail_until;
    std::size_t next_latex_paren;
    std::size_t next_latex_bracket;
    LinkLabelScanCache link_cache;
    std::size_t cached_next_rp;
    bool cached_rp_valid;
    constexpr std::uint16_t kNoRBrack = 1u << 3;
    constexpr std::uint16_t kNoRParen = 1u << 4;
    constexpr std::uint16_t kNoStar2  = 1u << 5;
    constexpr std::uint16_t kNoUnder2 = 1u << 6;
    constexpr std::uint16_t kNoTilde2 = 1u << 7;
    constexpr std::uint16_t kNoStar1  = 1u << 8;
    constexpr std::uint16_t kNoUnder1 = 1u << 9;

    std::size_t i = first;
    while (i < n) {
        if (i != first) {
            i = copy_plain_html(i);
            if (i == n) break;
        }
        const char ch = src[i];
        switch (ch) {
            case '&':  emit_lit("&amp;");  ++i; continue;
            case '<':  emit_lit("&lt;");   ++i; continue;
            case '>':  emit_lit("&gt;");   ++i; continue;
            case '"':  emit_lit("&quot;"); ++i; continue;
            case '\'': emit_lit("&#39;");  ++i; continue;
            case '\\':
                if (i + 1 < n) {
                    const char next_ch = src[i + 1];
                    if (next_ch == '(' || next_ch == '[') {
                        if ((init_flags & 4u) == 0u) {
                            next_latex_paren = 0;
                            next_latex_bracket = 0;
                            init_flags |= 4u;
                        }
                        std::size_t& cursor = (next_ch == '(') ? next_latex_paren : next_latex_bracket;
                        if (cursor < i + 2) {
                            const std::string_view needle = (next_ch == '(') ? std::string_view{"\\)"} : std::string_view{"\\]"};
                            cursor = line.find(needle, i + 2);
                        }
                        if (cursor != std::string_view::npos && cursor > i + 2) {
                            if (saw_math) *saw_math = true;
                            if (next_ch == '[') emit_lit("<span class=\"fsus-math-display\">");
                            else emit_lit("<span class=\"fsus-math-inline\">");
                            emit_esc(line.substr(i + 2, cursor - (i + 2)));
                            emit_lit("</span>");
                            i = cursor + 2;
                            continue;
                        }
                    }
                    ensure_cap(6);
                    append_html_escaped_raw(p, next_ch);
                    i += 2;
                    continue;
                }
                break;
            case '`': {
                if ((init_flags & 1u) == 0u) {
                    no_close_ticks_mask = 0;
                    no_close_long_tick_min = std::string_view::npos;
                    init_flags |= 1u;
                }
                std::size_t ticks = 1;
                while (i + ticks < n && src[i + ticks] == '`') ++ticks;
                const bool known_unclosed = (ticks < 64)
                    ? ((no_close_ticks_mask & (1ULL << ticks)) != 0)
                    : (ticks >= no_close_long_tick_min);
                if (!known_unclosed) {
                    const auto close = (ticks == 1)
                        ? find_byte_simd(src, i + 1, n, '`')
                        : line.find(line.substr(i, ticks), i + ticks);
                    if (close != std::string_view::npos) {
                        emit_lit("<code>");
                        emit_esc(line.substr(i + ticks, close - (i + ticks)));
                        emit_lit("</code>");
                        i = close + ticks;
                        continue;
                    }
                    if (ticks < 64) no_close_ticks_mask |= (1ULL << ticks);
                    else if (ticks < no_close_long_tick_min) no_close_long_tick_min = ticks;
                }
                ensure_cap(ticks);
                copy_small_inline(p, src + i, ticks);
                p += ticks;
                i += ticks;
                continue;
            }
            case '$': {
                if ((init_flags & 2u) == 0u) {
                    dol1_fail_until = 0;
                    dol2_fail_until = 0;
                    init_flags |= 2u;
                }
                std::size_t dlen = 0;
                std::size_t close = 0;
                if (find_inline_dollar_math_md(line, i, dlen, close, dol1_fail_until, dol2_fail_until)) {
                    if (saw_math) *saw_math = true;
                    if (dlen == 2) emit_lit("<span class=\"fsus-math-display\">");
                    else emit_lit("<span class=\"fsus-math-inline\">");
                    emit_esc(line.substr(i + dlen, close - (i + dlen)));
                    emit_lit("</span>");
                    i = close + dlen;
                    continue;
                }
                if (i + 1 < n && src[i + 1] == '$') {
                    emit_lit("$$");
                    i += 2;
                    continue;
                }
                break;
            }
            case '!':
            case '[': {
                const bool is_img = (ch == '!');
                if ((!is_img || (i + 1 < n && src[i + 1] == '[')) &&
                    (no_close_mask & (kNoRBrack | kNoRParen)) == 0) {
                    if ((init_flags & 8u) == 0u) {
                        link_cache = LinkLabelScanCache{};
                        cached_next_rp = 0;
                        cached_rp_valid = false;
                        init_flags |= 8u;
                    }
                    const std::size_t lb = is_img ? (i + 1) : i;
                    const std::size_t rb = is_img
                        ? (link_cache.rb_valid && link_cache.next_rb > lb
                            ? link_cache.next_rb
                            : (link_cache.next_rb = find_byte_simd(src, lb + 1, n, ']'),
                               link_cache.rb_valid = (link_cache.next_rb != std::string_view::npos),
                               link_cache.next_rb))
                        : find_link_label_end_md(line, lb, link_cache);
                    if (rb == std::string_view::npos) {
                        no_close_mask |= kNoRBrack;
                    } else if (rb + 1 < n && src[rb + 1] == '(') {
                        std::size_t rp;
                        if (cached_rp_valid && cached_next_rp >= rb + 2) {
                            rp = cached_next_rp;
                        } else {
                            rp = find_byte_simd(src, rb + 2, n, ')');
                            cached_next_rp = rp;
                            cached_rp_valid = (rp != std::string_view::npos);
                        }
                        if (rp == std::string_view::npos) {
                            no_close_mask |= kNoRParen;
                        } else {
                            std::string_view label = line.substr(lb + 1, rb - (lb + 1));
                            std::string_view url = line.substr(rb + 2, rp - (rb + 2));
                            if (is_safe_url(url, opts.allow_private_attachment_urls)) {
                                if (is_img) {
                                    emit_lit("<img src=\"");
                                    emit_esc(url);
                                    emit_lit("\" alt=\"");
                                    emit_esc(label);
                                    emit_lit("\" loading=\"lazy\" />");
                                } else {
                                    emit_lit("<a href=\"");
                                    emit_esc(url);
                                    emit_lit("\" rel=\"noopener noreferrer\">");
                                    emit_sub(label);
                                    emit_lit("</a>");
                                }
                            } else {
                                emit_esc(label);
                            }
                            i = rp + 1;
                            continue;
                        }
                    }
                }
                break;
            }
            case '*':
            case '_': {
                if (i + 1 < n && src[i + 1] == ch && i + 2 < n && !is_md_ws(src[i + 2])) {
                    const std::uint16_t bit = (ch == '*') ? kNoStar2 : kNoUnder2;
                    if ((no_close_mask & bit) == 0) {
                        const auto close = find_delim_skipping_code_and_math(line, i + 2, ch, 2);
                        if (close != std::string_view::npos && close > i + 2) {
                            emit_lit("<strong>");
                            emit_sub(line.substr(i + 2, close - (i + 2)));
                            emit_lit("</strong>");
                            i = close + 2;
                            continue;
                        }
                        if (close == std::string_view::npos) no_close_mask |= bit;
                    }
                }
                if (i + 1 < n && !is_md_ws(src[i + 1])) {
                    const std::uint16_t bit1 = (ch == '*') ? kNoStar1 : kNoUnder1;
                    if ((no_close_mask & bit1) == 0) {
                        const auto close = find_delim_skipping_code_and_math(line, i + 1, ch, 1);
                        if (close != std::string_view::npos && close > i + 1) {
                            emit_lit("<em>");
                            emit_sub(line.substr(i + 1, close - (i + 1)));
                            emit_lit("</em>");
                            i = close + 1;
                            continue;
                        }
                        if (close == std::string_view::npos) no_close_mask |= bit1;
                    }
                }
                break;
            }
            case '~': {
                if (i + 1 < n && src[i + 1] == '~') {
                    if ((no_close_mask & kNoTilde2) == 0) {
                        const auto close = find_double_byte_simd(src, i + 2, n, '~');
                        if (close != std::string_view::npos && close > i + 2) {
                            emit_lit("<del>");
                            emit_sub(line.substr(i + 2, close - (i + 2)));
                            emit_lit("</del>");
                            i = close + 2;
                            continue;
                        }
                        if (close == std::string_view::npos) no_close_mask |= kNoTilde2;
                    }
                }
                break;
            }
            default:
                break;
        }
        ensure_cap(1);
        *p++ = ch;
        ++i;
    }
    out.commit(p);
}

struct TableCells {
    std::array<std::string_view, 65> items{};
    std::size_t count = 0;
    [[nodiscard]] bool empty() const noexcept { return count == 0; }
    [[nodiscard]] std::size_t size() const noexcept { return count; }
    const std::string_view& operator[](std::size_t idx) const noexcept { return items[idx]; }
    const std::string_view* begin() const noexcept { return items.data(); }
    const std::string_view* end() const noexcept { return items.data() + count; }
};

TableCells split_table_cells(std::string_view row) noexcept {
    while (!row.empty() && (row.front() == ' ' || row.front() == '\t')) row.remove_prefix(1);
    while (!row.empty() && (row.back() == ' ' || row.back() == '\t')) row.remove_suffix(1);
    if (!row.empty() && row.front() == '|') row.remove_prefix(1);
    if (!row.empty() && row.back() == '|') row.remove_suffix(1);

    TableCells cells{};
    std::size_t start = 0;
    std::size_t dol1_fail = 0;
    std::size_t dol2_fail = 0;
    for (std::size_t i = 0; i <= row.size(); ++i) {
        if (i < row.size()) {
            const char c = row[i];
            if (c == '\\' && i + 1 < row.size()) {
                if (row[i + 1] == '(' || row[i + 1] == '[') {
                    const std::string_view needle = (row[i + 1] == '(') ? std::string_view{"\\)"} : std::string_view{"\\]"};
                    if (const auto close = row.find(needle, i + 2); close != std::string_view::npos) {
                        i = close + 1;
                        continue;
                    }
                }
                ++i;
                continue;
            }
            if (c == '`') {
                std::size_t ticks = 1;
                while (i + ticks < row.size() && row[i + ticks] == '`') ++ticks;
                const auto close = (ticks == 1)
                    ? find_byte_simd(row.data(), i + 1, row.size(), '`')
                    : row.find(row.substr(i, ticks), i + ticks);
                if (close != std::string_view::npos) {
                    i = close + ticks - 1;
                    continue;
                }
                i += ticks - 1;
                continue;
            }
            if (c == '$') {
                std::size_t dlen = 0;
                std::size_t close = 0;
                if (find_inline_dollar_math_md(row, i, dlen, close, dol1_fail, dol2_fail)) {
                    i = close + dlen - 1;
                    continue;
                }
                if (i + 1 < row.size() && row[i + 1] == '$') ++i;
                continue;
            }
        }
        if (i == row.size() || row[i] == '|') {
            auto c = row.substr(start, i - start);
            while (!c.empty() && (c.front() == ' ' || c.front() == '\t')) c.remove_prefix(1);
            while (!c.empty() && (c.back() == ' ' || c.back() == '\t')) c.remove_suffix(1);
            cells.items[cells.count++] = c;
            start = i + 1;
            if (cells.count > 64) break; // Bound table expansion matching V2 HtmlDocumentExport
        }
    }
    return cells;
}

bool is_table_delimiter_row(std::string_view line, std::size_t expected_cols) noexcept {
    if (find_byte_simd(line.data(), 0, line.size(), '|') == std::string_view::npos) return false;
    const auto cells = split_table_cells(line);
    if (cells.size() != expected_cols || cells.empty()) return false;
    for (auto c : cells) {
        if (c.empty()) return false;
        if (c.front() == ':') c.remove_prefix(1);
        if (!c.empty() && c.back() == ':') c.remove_suffix(1);
        if (c.size() < 3) return false;
        for (char ch : c) if (ch != '-') return false;
    }
    return true;
}

// Zero-alloc streaming line cursor with O(1) 1-line lookahead (eliminates upfront vector<string_view> split)
struct LineCursor {
    std::string_view src;
    std::size_t pos = 0;
    bool eof = false;
    std::string_view cur{};
    std::size_t after_cur = 0;
    bool cur_is_last = false;

    explicit LineCursor(std::string_view s) noexcept : src(s) {
        load_at(0);
    }

    [[gnu::always_inline]] inline void load_at(std::size_t p) noexcept {
        pos = p;
        const std::size_t sz = src.size();
        const char* const d = src.data();
        if (p < sz && d[p] == '\n') {
            cur = {};
            after_cur = p + 1;
            cur_is_last = false;
            return;
        }
        const std::size_t nl = find_byte_simd(d, p, sz, '\n');
        if (nl == std::string_view::npos) {
            cur = src.substr(p);
            after_cur = sz;
            cur_is_last = true;
        } else {
            cur = src.substr(p, nl - p);
            after_cur = nl + 1;
            cur_is_last = false;
        }
        if (!cur.empty() && cur.back() == '\r') cur.remove_suffix(1);
    }

    [[nodiscard]] bool has_more() const noexcept { return !eof; }
    [[nodiscard]] std::string_view line() const noexcept { return cur; }
    [[nodiscard]] bool has_next() const noexcept { return !eof && !cur_is_last; }

    // O(1) prefix filter for GFM table delimiter rows: must start (after optional spaces/tabs) with '|', '-', or ':'.
    [[nodiscard]] bool next_line_maybe_table_delim() const noexcept {
        if (!has_next()) return false;
        std::size_t p = after_cur;
        const std::size_t sz = src.size();
        const char* const d = src.data();
        while (p < sz && (d[p] == ' ' || d[p] == '\t')) ++p;
        if (p >= sz) return false;
        const char ch = d[p];
        return ch == '|' || ch == '-' || ch == ':';
    }

    [[nodiscard]] std::string_view peek_next() const noexcept {
        const std::size_t nl = find_byte_simd(src.data(), after_cur, src.size(), '\n');
        std::string_view nxt = (nl == std::string_view::npos)
            ? src.substr(after_cur)
            : src.substr(after_cur, nl - after_cur);
        if (!nxt.empty() && nxt.back() == '\r') nxt.remove_suffix(1);
        return nxt;
    }

    [[gnu::always_inline]] inline void advance() noexcept {
        if (cur_is_last) {
            eof = true;
            cur = {};
        } else {
            load_at(after_cur);
        }
    }
};

// Append stripped inline markdown directly into contiguous dst buffer (caller already copied [0..first) into [dst0..dst))
[[gnu::noinline]] char* append_stripped_inline_tail_contiguous(
    const char* __restrict__ src, std::size_t pos, std::size_t n, char* dst0, char* dst) noexcept {
#if defined(__aarch64__)
    const uint8x16_t t_low_masks = vld1q_u8(TextInlineSyntax.low_masks.data());
    const uint8x16_t t_high_masks = vld1q_u8(InlineHighMasks.data());
    const uint8x16_t t_nibble = vdupq_n_u8(15);
    const uint8x8_t t_nibble8 = vdup_n_u8(15);
#elif defined(__SSSE3__)
    const __m128i t_low_masks = _mm_loadu_si128(reinterpret_cast<const __m128i*>(TextInlineSyntax.low_masks.data()));
    const __m128i t_high_masks = _mm_loadu_si128(reinterpret_cast<const __m128i*>(InlineHighMasks.data()));
    const __m128i t_nibble = _mm_set1_epi8(15);
#endif
    auto copy_plain_text = [&](std::size_t p) noexcept -> std::size_t {
        if (dst == dst0) {
            while (p < n && (src[p] == ' ' || src[p] == '\t')) ++p;
        }
        if (p >= n || TextInlineSyntax.flags[static_cast<unsigned char>(src[p])]) return p;
#if defined(__aarch64__)
        for (; p + 16 <= n; p += 16, dst += 16) {
            const uint8x16_t bytes = vld1q_u8(reinterpret_cast<const std::uint8_t*>(src + p));
            vst1q_u8(reinterpret_cast<std::uint8_t*>(dst), bytes);
            const uint8x16_t lo = vqtbl1q_u8(t_low_masks, vandq_u8(bytes, t_nibble));
            const uint8x16_t hi = vqtbl1q_u8(t_high_masks, vshrq_n_u8(bytes, 4));
            const uint8x16_t hit = vtstq_u8(lo, hi);
            const std::uint64_t mask64 = vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16(vreinterpretq_u16_u8(hit), 4)), 0);
            if (mask64 != 0) {
                const std::size_t adv = static_cast<std::size_t>(std::countr_zero(mask64)) >> 2;
                dst += adv;
                return p + adv;
            }
        }
        if (p + 8 <= n) {
            const uint8x8_t bytes8 = vld1_u8(reinterpret_cast<const std::uint8_t*>(src + p));
            vst1_u8(reinterpret_cast<std::uint8_t*>(dst), bytes8);
            const uint8x8_t lo8 = vqtbl1_u8(t_low_masks, vand_u8(bytes8, t_nibble8));
            const uint8x8_t hi8 = vqtbl1_u8(t_high_masks, vshr_n_u8(bytes8, 4));
            const uint8x8_t hit8 = vtst_u8(lo8, hi8);
            const std::uint64_t mask64 = vget_lane_u64(vreinterpret_u64_u8(hit8), 0);
            if (mask64 != 0) {
                const std::size_t adv = static_cast<std::size_t>(std::countr_zero(mask64)) >> 3;
                dst += adv;
                return p + adv;
            }
            p += 8;
            dst += 8;
        }
#elif defined(__SSSE3__)
        for (; p + 16 <= n; p += 16, dst += 16) {
            const __m128i bytes = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + p));
            _mm_storeu_si128(reinterpret_cast<__m128i*>(dst), bytes);
            const __m128i lo = _mm_shuffle_epi8(t_low_masks, _mm_and_si128(bytes, t_nibble));
            const __m128i hi = _mm_shuffle_epi8(t_high_masks, _mm_and_si128(_mm_srli_epi16(bytes, 4), t_nibble));
            const __m128i equal = _mm_cmpeq_epi8(_mm_and_si128(lo, hi), _mm_setzero_si128());
            const unsigned matches = static_cast<unsigned>(_mm_movemask_epi8(equal)) ^ 0xffffu;
            if (matches != 0) {
                const std::size_t adv = static_cast<std::size_t>(std::countr_zero(matches));
                dst += adv;
                return p + adv;
            }
        }
#endif
        while (p < n) {
            const char c = src[p];
            if (TextInlineSyntax.flags[static_cast<unsigned char>(c)]) return p;
            *dst++ = c;
            ++p;
        }
        return p;
    };

    while (pos < n) {
        const char c = src[pos];
        switch (c) {
            case '`': {
                ++pos;
                if (dst == dst0) {
                    while (pos < n && (src[pos] == ' ' || src[pos] == '\t')) ++pos;
                }
                const std::size_t end = copy_until_byte_simd(src, pos, n, '`', dst);
                pos = end < n ? end + 1 : end;
                break;
            }
            case '!':
                if (pos + 1 >= n || src[pos + 1] != '[') {
                    *dst++ = '!';
                    ++pos;
                    break;
                }
                ++pos;
                [[fallthrough]];
            case '[': {
                ++pos;
                if (dst == dst0) {
                    while (pos < n && (src[pos] == ' ' || src[pos] == '\t')) ++pos;
                }
                const std::size_t end = copy_until_byte_simd(src, pos, n, ']', dst);
                pos = end < n ? end + 1 : end;
                if (pos < n && src[pos] == '(') {
                    ++pos;
                    const std::size_t hit = find_any2_simd(src, pos, n, '(', ')');
                    if (hit == std::string_view::npos) {
                        pos = n;
                    } else if (src[hit] == ')') [[likely]] {
                        pos = hit + 1;
                    } else {
                        int depth = 1;
                        pos = hit;
                        while (pos < n && depth > 0) {
                            if (src[pos] == '(') ++depth;
                            else if (src[pos] == ')') --depth;
                            ++pos;
                        }
                    }
                }
                break;
            }
            case '*':
            case '_':
            case '~':
                do { ++pos; } while (pos < n && (src[pos] == '*' || src[pos] == '_' || src[pos] == '~'));
                break;
            case '\\':
                if (pos + 1 < n) {
                    const char nc = src[pos + 1];
                    if (dst != dst0 || (nc != ' ' && nc != '\t')) *dst++ = nc;
                    pos += 2;
                    break;
                }
                *dst++ = '\\';
                ++pos;
                break;
            default:
                *dst++ = c;
                ++pos;
                break;
        }
        pos = copy_plain_text(pos);
    }
    while (dst > dst0 && (dst[-1] == ' ' || dst[-1] == '\t')) --dst;
    return dst;
}

// Append stripped inline markdown directly into MdOut (fast contiguous raw-pointer path for <= 2048 B lines!)
[[gnu::noinline]] bool append_stripped_inline_out_complex(MdOut& dest, std::string_view line, std::size_t first) {
    const std::size_t n = line.size();
    if (n <= 2048) [[likely]] {
        if (char* const dst0 = dest.reserve_contiguous(n + 16)) [[likely]] {
            const char* const src = line.data();
            char* dst = dst0;
            if (first > 0) {
                std::size_t s0 = 0;
                while (s0 < first && (src[s0] == ' ' || src[s0] == '\t')) ++s0;
                if (s0 < first) {
                    const std::size_t len = first - s0;
                    copy_small_inline(dst, src + s0, len);
                    dst += len;
                }
            }
            dst = append_stripped_inline_tail_contiguous(src, first, n, dst0, dst);
            dest.commit(dst);
            return dst > dst0;
        }
    }

    const std::size_t start = dest.size();
    bool started = false;
    auto push_slice = [&](std::string_view sv) {
        if (!started) {
            while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t')) sv.remove_prefix(1);
            if (sv.empty()) return;
            started = true;
        }
        dest.append(sv.data(), sv.size());
    };
    auto push_char = [&](char ch) {
        if (!started) {
            if (ch == ' ' || ch == '\t') return;
            started = true;
        }
        dest.push(ch);
    };

    if (first > 0) push_slice(line.substr(0, first));
    std::size_t pos = first;
    while (pos < n) {
        const char c = line[pos];
        switch (c) {
            case '`': {
                ++pos;
                const auto end = std::min(find_byte_simd(line.data(), pos, n, '`'), n);
                push_slice(line.substr(pos, end - pos));
                pos = end < n ? end + 1 : end;
                break;
            }
            case '!':
                if (pos + 1 >= n || line[pos + 1] != '[') {
                    const auto end = plain_inline_end<TextInlineSyntax>(line, pos + 1);
                    push_slice(line.substr(pos, end - pos));
                    pos = end;
                    continue;
                }
                ++pos;
                [[fallthrough]];
            case '[': {
                ++pos;
                const auto end = std::min(find_byte_simd(line.data(), pos, n, ']'), n);
                push_slice(line.substr(pos, end - pos));
                pos = end < n ? end + 1 : end;
                if (pos < n && line[pos] == '(') {
                    int depth = 1;
                    ++pos;
                    while (pos < n && depth > 0) {
                        if (line[pos] == '(') ++depth;
                        else if (line[pos] == ')') --depth;
                        ++pos;
                    }
                }
                break;
            }
            case '*':
            case '_':
            case '~':
                ++pos;
                break;
            case '\\':
                if (pos + 1 < n) {
                    push_char(line[pos + 1]);
                    pos += 2;
                    break;
                }
                [[fallthrough]];
            default: {
                const auto end = plain_inline_end<TextInlineSyntax>(line, pos + 1);
                push_slice(line.substr(pos, end - pos));
                pos = end;
                continue;
            }
        }
        const auto end = plain_inline_end<TextInlineSyntax>(line, pos);
        if (end > pos) push_slice(line.substr(pos, end - pos));
        pos = end;
    }

    dest.pop_trailing_space(start);
    return dest.size() > start;
}

[[gnu::always_inline]] inline bool append_stripped_inline_out(MdOut& dest, std::string_view line) {
    while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) line.remove_prefix(1);
    if (line.empty()) return false;
    if (line.size() <= 2048) [[likely]] {
        char* const dst0 = dest.reserve_contiguous(line.size() + 16);
        char* dst = dst0;
        const std::size_t hit = copy_plain_simd<TextInlineSyntax>(line.data(), 0, line.size(), dst);
        if (hit == line.size()) [[likely]] {
            while (dst > dst0 && (dst[-1] == ' ' || dst[-1] == '\t')) --dst;
            dest.commit(dst);
            return dst > dst0;
        }
        dst = append_stripped_inline_tail_contiguous(line.data(), hit, line.size(), dst0, dst);
        dest.commit(dst);
        return dst > dst0;
    }
    const std::size_t first = plain_inline_end<TextInlineSyntax>(line, 0);
    if (first == line.size()) [[likely]] {
        const auto t = trim_inline_text(line);
        if (t.empty()) return false;
        dest.append(t.data(), t.size());
        return true;
    }
    return append_stripped_inline_out_complex(dest, line, first);
}

struct MarkdownAnalysis {
    SyntaxFeatures features;
    FlatSlugTable slug_counts;
    std::string inline_scratch;
    int line_no = 0;
};

template <bool CollectFeatures>
std::conditional_t<CollectFeatures, SyntaxFeatures, void>
scan_markdown(std::string_view markdown, bool enforce_author_budget) {
    if (enforce_author_budget && markdown.size() > 1048576) {
        throw AuthorHeadingBudgetError();
    }
    [[maybe_unused]] std::conditional_t<CollectFeatures, MarkdownAnalysis, std::monostate> analysis{};
    std::size_t work = 0;
    std::size_t heading_count = 0;

    bool in_fence = false;
    char fence_char = 0;
    std::size_t fence_len = 0;
    bool in_math_block = false;

    std::size_t pos = 0;
    while (pos <= markdown.size()) {
        std::size_t nl = find_byte_simd(markdown.data(), pos, markdown.size(), '\n');
        std::size_t line_end = (nl == std::string_view::npos) ? markdown.size() : nl;
        std::string_view raw_line = markdown.substr(pos, line_end - pos);
        std::string_view line = raw_line;
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        if constexpr (CollectFeatures) ++analysis.line_no;

        work += 16 + line.size();
        if (enforce_author_budget && work > MaxHeadingWorkUnits) {
            throw AuthorHeadingBudgetError();
        }

        std::string_view trimmed = line;
        std::size_t indent = 0;
        while (indent < 4 && !trimmed.empty() && trimmed.front() == ' ') {
            trimmed.remove_prefix(1);
            ++indent;
        }

        if (in_fence) {
            if (trimmed.size() >= fence_len && trimmed[0] == fence_char) {
                std::size_t k = 0;
                while (k < trimmed.size() && trimmed[k] == fence_char) ++k;
                std::string_view rest = trimmed.substr(k);
                while (!rest.empty() && (rest.front() == ' ' || rest.front() == '\t')) rest.remove_prefix(1);
                if (k >= fence_len && rest.empty()) {
                    in_fence = false;
                }
            }
        } else if (in_math_block) {
            if (trimmed == "$$") in_math_block = false;
        } else {
            if (trimmed.size() >= 3 && (trimmed.starts_with("```") || trimmed.starts_with("~~~"))) {
                in_fence = true;
                fence_char = trimmed[0];
                fence_len = 0;
                while (fence_len < trimmed.size() && trimmed[fence_len] == fence_char) ++fence_len;
                if constexpr (CollectFeatures) {
                    analysis.features.has_code_fence = true;
                    std::string_view info = trimmed.substr(fence_len);
                    while (!info.empty() && (info.front() == ' ' || info.front() == '\t')) info.remove_prefix(1);
                    if (info.starts_with("mermaid")) analysis.features.has_mermaid = true;
                    else if (info.starts_with("math") || info.starts_with("latex")) analysis.features.has_math = true;
                }
            } else if (trimmed == "$$") {
                in_math_block = true;
                if constexpr (CollectFeatures) analysis.features.has_math = true;
            } else {
                bool is_atx_heading = false;
                if (!trimmed.empty() && trimmed.front() == '#') {
                    int lvl = 0;
                    while (static_cast<std::size_t>(lvl) < trimmed.size() && lvl < 7 && trimmed[static_cast<std::size_t>(lvl)] == '#') {
                        ++lvl;
                    }
                    if (lvl >= 1 && lvl <= 6 && (static_cast<std::size_t>(lvl) == trimmed.size() ||
                        trimmed[static_cast<std::size_t>(lvl)] == ' ' || trimmed[static_cast<std::size_t>(lvl)] == '\t')) {
                        is_atx_heading = true;
                        if (enforce_author_budget && ++heading_count > MaxHeadingsCount) {
                            throw AuthorHeadingBudgetError();
                        }
                        if constexpr (CollectFeatures) {
                            std::string_view htext = trimmed.substr(static_cast<std::size_t>(lvl));
                            while (!htext.empty() && (htext.front() == ' ' || htext.front() == '\t')) htext.remove_prefix(1);
                            while (!htext.empty() && (htext.back() == ' ' || htext.back() == '\t')) htext.remove_suffix(1);
                            while (!htext.empty() && htext.back() == '#') htext.remove_suffix(1);
                            while (!htext.empty() && (htext.back() == ' ' || htext.back() == '\t')) htext.remove_suffix(1);
                            const auto clean = strip_inline_markdown_to_text(htext, analysis.inline_scratch);
                            std::string slug = make_slug(clean, analysis.slug_counts);
                            analysis.features.headings.push_back(HeadingItem{
                                .level = lvl,
                                .line_number = analysis.line_no,
                                .byte_offset = static_cast<std::uint32_t>(pos),
                                .byte_length = static_cast<std::uint32_t>(raw_line.size()),
                                .text = std::string(clean),
                                .slug = std::move(slug),
                            });
                        }
                    }
                }
                if constexpr (CollectFeatures) {
                    auto& feat = analysis.features;
                    if (!is_atx_heading && !feat.has_task_list &&
                        (trimmed.starts_with("- [ ] ") || trimmed.starts_with("- [x] ") || trimmed.starts_with("- [X] ") ||
                         trimmed.starts_with("* [ ] ") || trimmed.starts_with("* [x] "))) {
                        feat.has_task_list = true;
                    }
                    const bool want_table = (!is_atx_heading && !feat.has_table);
                    if (want_table || !feat.has_footnote || !feat.has_math) {
                        const std::uint8_t fmask = scan_md_features_mask(trimmed.data(), trimmed.size());
                        if (want_table && (fmask & kFeatPipe) != 0) {
                            feat.has_table = true;
                        }
                        if (!feat.has_footnote && (fmask & kFeatLBracket) != 0 &&
                            trimmed.find("[^") != std::string_view::npos) {
                            feat.has_footnote = true;
                        }
                        if (!feat.has_math) {
                            if ((fmask & kFeatDollar) != 0 &&
                                (trimmed.find("$$") != std::string_view::npos || has_inline_dollar_math_md(trimmed))) {
                                feat.has_math = true;
                            } else if ((fmask & kFeatBackslash) != 0 &&
                                       (trimmed.find("\\(") != std::string_view::npos || trimmed.find("\\[") != std::string_view::npos)) {
                                feat.has_math = true;
                            }
                        }
                    }
                }
            }
        }

        if (nl == std::string_view::npos) break;
        pos = nl + 1;
    }
    if constexpr (CollectFeatures) return std::move(analysis.features);
}

[[gnu::noinline]] void render_fenced_code_block(
    MdOut& out, LineCursor& cur, std::string_view trimmed, char c0) {
    auto trim_leading_ws = [](std::string_view s) noexcept -> std::string_view {
        while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
        return s;
    };
    std::size_t flen = 0;
    while (flen < trimmed.size() && trimmed[flen] == c0) ++flen;
    std::string_view lang = trimmed.substr(flen);
    while (!lang.empty() && (lang.front() == ' ' || lang.front() == '\t')) lang.remove_prefix(1);
    auto sp = lang.find(' ');
    if (sp != std::string_view::npos) lang = lang.substr(0, sp);

    if (!lang.empty()) {
        out.append("<pre><code class=\"language-");
        append_html_escaped(out, lang);
        out.append("\">");
    } else {
        out.append("<pre><code>");
    }
    cur.advance();
    while (cur.has_more()) {
        std::string_view cl = cur.line();
        std::string_view ct = trim_leading_ws(cl);
        if (ct.size() >= flen && ct[0] == c0) {
            std::size_t k = 0;
            while (k < ct.size() && ct[k] == c0) ++k;
            if (k >= flen) { cur.advance(); break; }
        }
        append_html_escaped(out, cl);
        out.push('\n');
        cur.advance();
    }
    out.append("</code></pre>\n");
}

[[gnu::noinline]] bool try_render_gfm_table(
    MdOut& out, LineCursor& cur, std::string_view trimmed, const HtmlRenderOptions& opts,
    std::string& pending_group, std::size_t& plain_count) {
    const auto hdr_cells = split_table_cells(trimmed);
    if (hdr_cells.empty() || !is_table_delimiter_row(cur.peek_next(), hdr_cells.size())) {
        return false;
    }
    if (!pending_group.empty()) {
        out.append(pending_group);
        pending_group.clear();
        plain_count = 0;
    }
    out.append("<table><thead><tr>");
    for (auto c : hdr_cells) {
        out.append("<th>");
        render_inlines(out, c, opts);
        out.append("</th>");
    }
    out.append("</tr></thead><tbody>");
    cur.advance();
    cur.advance();
    while (cur.has_more() && find_byte_simd(cur.line().data(), 0, cur.line().size(), '|') != std::string_view::npos) {
        const auto rcells = split_table_cells(cur.line());
        out.append("<tr>");
        for (std::size_t col = 0; col < hdr_cells.size(); ++col) {
            out.append("<td>");
            if (col < rcells.size()) render_inlines(out, rcells[col], opts);
            out.append("</td>");
        }
        out.append("</tr>");
        cur.advance();
    }
    out.append("</tbody></table>\n");
    return true;
}

} // namespace

SyntaxFeatures analyze_markdown(std::string_view markdown, bool enforce_author_budget) {
    return scan_markdown<true>(markdown, enforce_author_budget);
}

void validate_author_markdown_budget(std::string_view markdown) {
    scan_markdown<false>(markdown, true);
}

std::string render_safe_html(std::string_view markdown, HtmlRenderOptions opts) {
    LineCursor cur(markdown);

    std::string html;
    html.reserve(markdown.size() * 2 + 512);
    FlatSlugTable slug_counts;
    std::string inline_scratch;
    std::string slug_scratch;

    // Keep the opening blocks eager. Each complete group becomes a single
    // offscreen layout boundary in the public article stylesheet.
    constexpr std::size_t group_size = 32;
    const bool group_prose = opts.group_article_paragraphs && markdown.size() >= 64 * 1024;
    std::size_t blocks = 0;
    std::size_t plain_count = 0;
    std::string pending_group;
    auto trim_leading_ws = [](std::string_view s) noexcept -> std::string_view {
        while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
        return s;
    };
    auto is_atx_heading_line = [](std::string_view trimmed) noexcept -> bool {
        if (trimmed.empty() || trimmed[0] != '#') return false;
        std::size_t lvl = 0;
        while (lvl < trimmed.size() && lvl < 7 && trimmed[lvl] == '#') ++lvl;
        return lvl >= 1 && lvl <= 6 && (lvl == trimmed.size() || trimmed[lvl] == ' ');
    };

    {
        MdOut out(html);
        auto flush_pending_group = [&]() {
            if (!pending_group.empty()) {
                out.append(pending_group);
                pending_group.clear();
                plain_count = 0;
            }
        };

        static constexpr std::array<std::string_view, 7> kOpenH = {"", "<h1", "<h2", "<h3", "<h4", "<h5", "<h6"};
        static constexpr std::array<std::string_view, 7> kCloseH = {"", "</h1>\n", "</h2>\n", "</h3>\n", "</h4>\n", "</h5>\n", "</h6>\n"};

        while (cur.has_more()) {
            std::string_view line = cur.line();
            std::string_view trimmed = trim_leading_ws(line);

            if (trimmed.empty()) {
                cur.advance();
                continue;
            }

            ++blocks;
            const char c0 = trimmed[0];

            // Fenced code block
            if ((c0 == '`' || c0 == '~') && (trimmed.starts_with("```") || trimmed.starts_with("~~~"))) {
                flush_pending_group();
                render_fenced_code_block(out, cur, trimmed, c0);
                continue;
            }

            // Horizontal rule
            if (trimmed.size() == 3 && (trimmed == "---" || trimmed == "***" || trimmed == "___")) {
                flush_pending_group();
                out.append("<hr />\n");
                cur.advance();
                continue;
            }

            // ATX Heading
            if (c0 == '#') {
                int lvl = 0;
                while (static_cast<std::size_t>(lvl) < trimmed.size() && lvl < 7 && trimmed[static_cast<std::size_t>(lvl)] == '#') ++lvl;
                if (lvl >= 1 && lvl <= 6 && (static_cast<std::size_t>(lvl) == trimmed.size() || trimmed[static_cast<std::size_t>(lvl)] == ' ')) {
                    flush_pending_group();
                    std::string_view htext = trimmed.substr(static_cast<std::size_t>(lvl));
                    while (!htext.empty() && htext.front() == ' ') htext.remove_prefix(1);
                    while (!htext.empty() && htext.back() == '#') htext.remove_suffix(1);
                    while (!htext.empty() && htext.back() == ' ') htext.remove_suffix(1);

                    out.append(kOpenH[static_cast<std::size_t>(lvl)]);
                    if (opts.add_heading_ids) {
                        out.append(" id=\"");
                        append_heading_slug_direct(out, htext, slug_counts, inline_scratch, slug_scratch);
                        out.push('"');
                    }
                    out.push('>');
                    render_inlines(out, htext, opts);
                    out.append(kCloseH[static_cast<std::size_t>(lvl)]);
                    cur.advance();
                    continue;
                }
            }

            // Blockquote
            if (c0 == '>') {
                flush_pending_group();
                out.append("<blockquote>\n");
                while (cur.has_more()) {
                    std::string_view qt = trim_leading_ws(cur.line());
                    if (qt.empty() || qt.front() != '>') break;
                    qt.remove_prefix(1);
                    if (!qt.empty() && qt.front() == ' ') qt.remove_prefix(1);
                    out.append("<p>");
                    render_inlines(out, qt, opts);
                    out.append("</p>\n");
                    cur.advance();
                }
                out.append("</blockquote>\n");
                continue;
            }

            // GFM Table: O(1) next-line prefix filter avoids SIMD '|' scan on 99.9% of paragraphs!
            if (cur.next_line_maybe_table_delim() &&
                find_byte_simd(trimmed.data(), 0, trimmed.size(), '|') != std::string_view::npos) {
                if (try_render_gfm_table(out, cur, trimmed, opts, pending_group, plain_count)) {
                    continue;
                }
            }

            // Unordered list
            if ((c0 == '-' || c0 == '*' || c0 == '+') && trimmed.size() >= 2 && trimmed[1] == ' ') {
                flush_pending_group();
                out.append("<ul>\n");
                while (cur.has_more()) {
                    std::string_view lt = trim_leading_ws(cur.line());
                    if (lt.size() < 2 || lt[1] != ' ' || (lt[0] != '-' && lt[0] != '*' && lt[0] != '+')) break;
                    lt.remove_prefix(2);
                    out.append("<li>");
                    if (lt.starts_with("[ ] ")) {
                        out.append("<input type=\"checkbox\" disabled /> ");
                        lt.remove_prefix(4);
                    } else if (lt.starts_with("[x] ") || lt.starts_with("[X] ")) {
                        out.append("<input type=\"checkbox\" checked disabled /> ");
                        lt.remove_prefix(4);
                    }
                    render_inlines(out, lt, opts);
                    out.append("</li>\n");
                    cur.advance();
                }
                out.append("</ul>\n");
                continue;
            }

            // Ordered list
            auto is_ordered_item = [](std::string_view s, std::string_view& rest) noexcept -> bool {
                if (s.empty() || s[0] < '0' || s[0] > '9') return false;
                std::size_t d = 1;
                while (d < s.size() && s[d] >= '0' && s[d] <= '9') ++d;
                if (d + 1 < s.size() && s[d] == '.' && s[d + 1] == ' ') {
                    rest = s.substr(d + 2);
                    return true;
                }
                return false;
            };
            std::string_view ol_rest;
            if (c0 >= '0' && c0 <= '9' && is_ordered_item(trimmed, ol_rest)) {
                flush_pending_group();
                out.append("<ol>\n");
                while (cur.has_more()) {
                    std::string_view lt = trim_leading_ws(cur.line());
                    std::string_view item_text;
                    if (!is_ordered_item(lt, item_text)) break;
                    out.append("<li>");
                    render_inlines(out, item_text, opts);
                    out.append("</li>\n");
                    cur.advance();
                }
                out.append("</ol>\n");
                continue;
            }

            // Paragraph (raw HTML tags in markdown are escaped via render_inlines!)
            const bool may_group = group_prose && blocks > group_size;
            if (may_group) {
                out.retarget(pending_group);
            }
            out.append("<p>");
            const auto text_start = may_group ? out.size() : 0uz;
            render_inlines(out, trimmed, opts);
            cur.advance();
            while (cur.has_more()) {
                std::string_view pt = trim_leading_ws(cur.line());
                if (pt.empty()) break;
                const char pc0 = pt[0];
                if ((pc0 == '#' && is_atx_heading_line(pt)) || pc0 == '>' ||
                    ((pc0 == '`' || pc0 == '~') && (pt.starts_with("```") || pt.starts_with("~~~"))) ||
                    ((pc0 == '-' || pc0 == '*' || pc0 == '+') && pt.size() >= 2 && pt[1] == ' ')) {
                    break;
                }
                out.push('\n');
                render_inlines(out, pt, opts);
                cur.advance();
            }
            if (may_group) {
                out.flush();
                // Any literal '<' emitted inside this paragraph came from the inline
                // renderer. Keep links, code, emphasized text and media outside groups.
                const bool plain = find_byte_simd(pending_group.data(), text_start, pending_group.size(), '<') == std::string_view::npos;
                pending_group.append("</p>\n", 5);
                out.retarget(html);
                if (plain) {
                    if (++plain_count == group_size) {
                        out.append("<div class=\"article-prose-group\">");
                        out.append(pending_group);
                        out.append("</div>");
                        pending_group.clear();
                        plain_count = 0;
                    }
                } else {
                    // pending_group already holds prior plain paragraphs followed contiguously by this non-plain paragraph!
                    flush_pending_group();
                }
            } else {
                out.append("</p>\n");
            }
        }
        flush_pending_group();
        out.flush();
    }
    return html;
}

namespace {
constexpr std::size_t kSummaryBytes = 240;
constexpr std::size_t kSummaryLookahead = kSummaryBytes + 1;

enum class ExtractMode { Full, Spans, Summary };

template <ExtractMode mode>
auto extract_text(std::string_view markdown) {
    constexpr bool summary_only = (mode == ExtractMode::Summary);
    constexpr bool spans_only = (mode == ExtractMode::Spans);
    std::conditional_t<spans_only, ExtractedSearchSpans, ExtractedSearchDocument> doc{};
    if constexpr (summary_only) doc.body_text.reserve(std::min(markdown.size(), kSummaryLookahead));
    else doc.body_text.reserve(markdown.size() + 32);
    const auto append = [](std::string& dest, std::string_view text) {
        if constexpr (summary_only) {
            dest.append(text.substr(0, kSummaryLookahead - dest.size()));
        } else {
            dest.append(text);
        }
    };

    std::string cur_code;
    std::string inline_scratch;
    const std::size_t struct_hint = std::min<std::size_t>(std::max<std::size_t>(markdown.size() / 192, 8uz), 128uz);

    struct NoopOut {
        explicit NoopOut(std::string&) noexcept {}
        void flush() noexcept {}
    };

    {
        std::conditional_t<summary_only, NoopOut, MdOut> body_out(doc.body_text);
        std::size_t pos = 0;
        const std::size_t n = markdown.size();
        const char* const md_data = markdown.data();
        while (pos < n) {
            while (pos < n && md_data[pos] == '\n') ++pos;
            if (pos >= n) break;
            if constexpr (!summary_only) {
                // Single-pass fused prefix-strip + copy-scan for ALL non-fence lines (prose, headings,
                // blockquotes, and bullet lists): eliminates the 2-pass find_byte_simd('\n') + inline scan!
                std::size_t p = pos;
                while (p < n && (md_data[p] == ' ' || md_data[p] == '\t')) ++p;
                if (p >= n) break;
                if (md_data[p] == '\n') { pos = p + 1; continue; }
                if (md_data[p] == '\r') {
                    pos = (p + 1 < n && md_data[p + 1] == '\n') ? (p + 2) : (p + 1);
                    continue;
                }
                const char c0 = md_data[p];
                const bool is_fence = (c0 == '`' || c0 == '~') && p + 2 < n &&
                                      md_data[p + 1] == c0 && md_data[p + 2] == c0;
                if (!is_fence) [[likely]] {
                    bool is_heading = false;
                    if (c0 == '#') {
                        is_heading = true;
                        int lvl = 0;
                        while (p < n && lvl < 7 && md_data[p] == '#') { ++p; ++lvl; }
                        while (p < n && (md_data[p] == ' ' || md_data[p] == '\t')) ++p;
                    } else if (c0 == '>') {
                        ++p;
                        while (p < n && (md_data[p] == ' ' || md_data[p] == '\t')) ++p;
                    } else if ((c0 == '-' || c0 == '*' || c0 == '+') && p + 1 < n && md_data[p + 1] == ' ') {
                        p += 2;
                        while (p < n && (md_data[p] == ' ' || md_data[p] == '\t')) ++p;
                    }
                    if (p >= n) break;
                    if (md_data[p] == '\n') { pos = p + 1; continue; }
                    if (md_data[p] == '\r') {
                        pos = (p + 1 < n && md_data[p + 1] == '\n') ? (p + 2) : (p + 1);
                        continue;
                    }
                    const std::size_t hstart = body_out.size();
                    char* const dst0 = body_out.reserve_contiguous((n - p) + 16);
                    char* dst = dst0;
                    std::size_t hit = copy_plain_simd<ProseStopSyntax>(md_data, p, n, dst);
                    while (hit < n && md_data[hit] == '\r' && hit + 1 < n && md_data[hit + 1] != '\n') [[unlikely]] {
                        *dst++ = '\r';
                        hit = copy_plain_simd<ProseStopSyntax>(md_data, hit + 1, n, dst);
                    }
                    if (hit == n || md_data[hit] == '\n' || md_data[hit] == '\r') [[likely]] {
                        while (dst > dst0 && (dst[-1] == ' ' || dst[-1] == '\t')) --dst;
                        if (dst > dst0) {
                            const std::size_t hlen = static_cast<std::size_t>(dst - dst0);
                            if (is_heading) {
                                if constexpr (spans_only) {
                                    if (doc.heading_spans.empty()) doc.heading_spans.reserve(struct_hint);
                                    doc.heading_spans.push_back(TextSpan{
                                        static_cast<std::uint32_t>(hstart),
                                        static_cast<std::uint32_t>(hlen)});
                                } else {
                                    if (doc.headings.empty()) doc.headings.reserve(struct_hint);
                                    doc.headings.emplace_back(dst0, hlen);
                                }
                            }
                            *dst++ = '\n';
                        }
                        body_out.commit(dst);
                        if (hit == n) break;
                        pos = (md_data[hit] == '\r' && hit + 1 < n && md_data[hit + 1] == '\n') ? (hit + 2) : (hit + 1);
                        continue;
                    }
                    // Mid-line inline syntax hit: [p, hit) is already copied into [dst0, dst)!
                    const std::size_t nl = find_byte_simd(md_data, hit, n, '\n');
                    const std::size_t end = (nl == std::string_view::npos) ? n : nl;
                    const std::size_t line_end = (end > p && md_data[end - 1] == '\r') ? (end - 1) : end;
                    dst = append_stripped_inline_tail_contiguous(md_data + p, hit - p, line_end - p, dst0, dst);
                    if (dst > dst0) {
                        const std::size_t hlen = static_cast<std::size_t>(dst - dst0);
                        if (is_heading) {
                            if constexpr (spans_only) {
                                if (doc.heading_spans.empty()) doc.heading_spans.reserve(struct_hint);
                                doc.heading_spans.push_back(TextSpan{
                                    static_cast<std::uint32_t>(hstart),
                                    static_cast<std::uint32_t>(hlen)});
                            } else {
                                if (doc.headings.empty()) doc.headings.reserve(struct_hint);
                                doc.headings.emplace_back(dst0, hlen);
                            }
                        }
                        *dst++ = '\n';
                    }
                    body_out.commit(dst);
                    if (nl == std::string_view::npos) break;
                    pos = nl + 1;
                    continue;
                }
            }
            std::size_t nl = find_byte_simd(md_data, pos, n, '\n');
            std::size_t end = (nl == std::string_view::npos) ? n : nl;
            const std::size_t line_end = (end > pos && md_data[end - 1] == '\r') ? (end - 1) : end;

            std::size_t p = pos;
            while (p < line_end && (md_data[p] == ' ' || md_data[p] == '\t')) ++p;
            if (p < line_end) {
                std::string_view trimmed(md_data + p, line_end - p);
                const char c0 = trimmed[0];
                if ((c0 == '`' || c0 == '~') && (trimmed.starts_with("```") || trimmed.starts_with("~~~"))) {
                    if (nl == std::string_view::npos) break;
                    const char fence_char = c0;
                    std::size_t fence_len = 0;
                    while (fence_len < trimmed.size() && trimmed[fence_len] == fence_char) ++fence_len;
                    const std::size_t fence_body_start = nl + 1;
                    bool fence_has_cr = false;
                    pos = nl + 1;
                    bool closed = false;
                    while (pos <= n) {
                        std::size_t fnl = find_byte_simd(md_data, pos, n, '\n');
                        std::size_t fend = (fnl == std::string_view::npos) ? n : fnl;
                        const bool fcr = (fend > pos && md_data[fend - 1] == '\r');
                        const std::size_t fline_end = fend - (fcr ? 1uz : 0uz);
                        std::size_t fp = pos;
                        while (fp < fline_end && (md_data[fp] == ' ' || md_data[fp] == '\t')) ++fp;
                        if (fline_end - fp >= fence_len && md_data[fp] == fence_char) {
                            std::size_t k = 0;
                            while (fp + k < fline_end && md_data[fp + k] == fence_char) ++k;
                            if (k >= fence_len) {
                                closed = true;
                                if (!fence_has_cr && pos > fence_body_start) {
                                    const std::string_view code_sv(md_data + fence_body_start, pos - fence_body_start);
                                    if constexpr (summary_only) {
                                        append(doc.body_text, code_sv);
                                        append(doc.body_text, "\n");
                                    } else if constexpr (spans_only) {
                                        const std::size_t cstart = body_out.size();
                                        body_out.append(code_sv);
                                        body_out.push('\n');
                                        if (doc.code_block_spans.empty()) doc.code_block_spans.reserve(struct_hint);
                                        doc.code_block_spans.push_back(TextSpan{
                                            static_cast<std::uint32_t>(cstart),
                                            static_cast<std::uint32_t>(code_sv.size())});
                                    } else {
                                        body_out.append(code_sv);
                                        body_out.push('\n');
                                        if (doc.code_blocks.empty()) doc.code_blocks.reserve(struct_hint);
                                        doc.code_blocks.emplace_back(code_sv);
                                    }
                                } else if (fence_has_cr && pos > fence_body_start) {
                                    cur_code.clear();
                                    std::size_t cp = fence_body_start;
                                    while (cp < pos) {
                                        std::size_t cnl = find_byte_simd(md_data, cp, pos, '\n');
                                        std::size_t cend = (cnl == std::string_view::npos || cnl >= pos) ? pos : cnl;
                                        std::string_view cline(md_data + cp, cend - cp);
                                        if (!cline.empty() && cline.back() == '\r') cline.remove_suffix(1);
                                        cur_code.append(cline);
                                        cur_code.push_back('\n');
                                        if constexpr (summary_only) {
                                            if (cur_code.size() >= kSummaryLookahead) break;
                                        }
                                        if (cnl == std::string_view::npos || cnl >= pos) break;
                                        cp = cnl + 1;
                                    }
                                    if (!cur_code.empty()) {
                                        if constexpr (summary_only) {
                                            append(doc.body_text, cur_code);
                                            append(doc.body_text, "\n");
                                        } else if constexpr (spans_only) {
                                            const std::size_t cstart = body_out.size();
                                            body_out.append(cur_code);
                                            body_out.push('\n');
                                            if (doc.code_block_spans.empty()) doc.code_block_spans.reserve(struct_hint);
                                            doc.code_block_spans.push_back(TextSpan{
                                                static_cast<std::uint32_t>(cstart),
                                                static_cast<std::uint32_t>(cur_code.size())});
                                        } else {
                                            body_out.append(cur_code);
                                            body_out.push('\n');
                                            if (doc.code_blocks.empty()) doc.code_blocks.reserve(struct_hint);
                                            doc.code_blocks.push_back(std::move(cur_code));
                                        }
                                        cur_code.clear();
                                    }
                                }
                                pos = (fnl == std::string_view::npos) ? n : (fnl + 1);
                                break;
                            }
                        }
                        if (fcr) fence_has_cr = true;
                        if (fnl == std::string_view::npos) break;
                        pos = fnl + 1;
                    }
                    if (!closed) break;
                    if constexpr (summary_only) {
                        if (doc.body_text.size() == kSummaryLookahead) break;
                    }
                    continue;
                } else if (c0 == '#') {
                    int lvl = 0;
                    while (static_cast<std::size_t>(lvl) < trimmed.size() && lvl < 7 && trimmed[static_cast<std::size_t>(lvl)] == '#') ++lvl;
                    std::string_view hsub = trimmed.substr(static_cast<std::size_t>(lvl));
                    if constexpr (summary_only) {
                        const auto clean = strip_inline_markdown_to_text(hsub, inline_scratch);
                        if (!clean.empty()) {
                            append(doc.body_text, clean);
                            append(doc.body_text, "\n");
                        }
                    } else if constexpr (spans_only) {
                        const std::size_t hstart = body_out.size();
                        if (append_stripped_inline_out(body_out, hsub)) {
                            const std::size_t hlen = body_out.size() - hstart;
                            if (doc.heading_spans.empty()) doc.heading_spans.reserve(struct_hint);
                            doc.heading_spans.push_back(TextSpan{
                                static_cast<std::uint32_t>(hstart),
                                static_cast<std::uint32_t>(hlen)});
                            body_out.push('\n');
                        }
                    } else {
                        const std::size_t hstart = body_out.size();
                        if (append_stripped_inline_out(body_out, hsub)) {
                            if (doc.headings.empty()) doc.headings.reserve(struct_hint);
                            body_out.emplace_slice_to(doc.headings, hstart);
                            body_out.push('\n');
                        }
                    }
                } else {
                    if (c0 == '>') trimmed.remove_prefix(1);
                    else if ((c0 == '-' || c0 == '*' || c0 == '+') && trimmed.size() >= 2 && trimmed[1] == ' ') trimmed.remove_prefix(2);
                    if constexpr (summary_only) {
                        const auto clean = strip_inline_markdown_to_text(trimmed, inline_scratch);
                        if (!clean.empty()) {
                            append(doc.body_text, clean);
                            append(doc.body_text, "\n");
                        }
                    } else {
                        if (append_stripped_inline_out(body_out, trimmed)) {
                            body_out.push('\n');
                        }
                    }
                }
            }

            if constexpr (summary_only) {
                if (doc.body_text.size() == kSummaryLookahead) break;
            }
            if (nl == std::string_view::npos) break;
            pos = nl + 1;
        }
        body_out.flush();
    }
    return doc;
}
} // namespace

ExtractedSearchDocument extract_for_search(std::string_view markdown) {
    return extract_text<ExtractMode::Full>(markdown);
}

ExtractedSearchSpans extract_for_search_spans(std::string_view markdown) {
    return extract_text<ExtractMode::Spans>(markdown);
}

std::string extract_summary(std::string_view markdown) {
    auto text = extract_text<ExtractMode::Summary>(markdown).body_text;
    if (text.size() == kSummaryLookahead) {
        auto cut = kSummaryBytes;
        while (cut > 0 && (static_cast<std::uint8_t>(text[cut]) & 0xC0u) == 0x80u) --cut;
        text.resize(cut);
    }
    return text;
}

} // namespace fsus::markdown
