module;

#if defined(__aarch64__) || defined(__ARM_NEON)
#include <arm_neon.h>
#elif (defined(__x86_64__) || defined(_M_X64)) && defined(__SSSE3__)
#include <immintrin.h>
#endif

module fsus.types;

import std;

namespace fsus::detail {

namespace {

// Keiser-Lemire (RFC 3629) 3-table SIMD UTF-8 validation tables.
alignas(16) constexpr std::uint8_t kUtf8T1Hi[16] = {
    0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02,
    0x02, 0x02, 0x02, 0x02, 0x11, 0x01, 0x0D, 0xE1,
};
alignas(16) constexpr std::uint8_t kUtf8T1Lo[16] = {
    0x97, 0x13, 0x03, 0x03, 0x23, 0x43, 0x43, 0x43,
    0x43, 0x43, 0x43, 0x43, 0x43, 0x4B, 0x43, 0x43,
};
alignas(16) constexpr std::uint8_t kUtf8T2Hi[16] = {
    0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
    0xD6, 0x76, 0x7A, 0x7A, 0x01, 0x01, 0x01, 0x01,
};
alignas(16) constexpr std::uint8_t kUtf8IncompleteMask[16] = {
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xEF, 0xDF, 0xBF,
};
alignas(16) constexpr std::uint8_t kHexDigitsLut[16] = {
    '0', '1', '2', '3', '4', '5', '6', '7',
    '8', '9', 'a', 'b', 'c', 'd', 'e', 'f',
};

} // namespace

#if defined(__aarch64__) || defined(__ARM_NEON)

template <bool RejectNul>
bool validate_utf8_arm64(std::span<const std::uint8_t> data) noexcept {
    const std::uint8_t* ptr = data.data();
    std::size_t rem = data.size();

    // Fast 64-byte + 16-byte ASCII prefix bypass BEFORE loading the 8 UTF-8 LUT vectors
    while (rem >= 64) {
        const uint8x16_t a = vld1q_u8(ptr);
        const uint8x16_t b = vld1q_u8(ptr + 16);
        const uint8x16_t c = vld1q_u8(ptr + 32);
        const uint8x16_t d = vld1q_u8(ptr + 48);
        if constexpr (RejectNul) {
            if (vminvq_u8(vminq_u8(vminq_u8(a, b), vminq_u8(c, d))) == 0u) return false;
        }
        if (vmaxvq_u8(vorrq_u8(vorrq_u8(a, b), vorrq_u8(c, d))) < 0x80u) {
            ptr += 64;
            rem -= 64;
            continue;
        }
        break;
    }
    if (rem < 64) {
        if (try_ascii_swar_short<RejectNul>(ptr, rem)) [[likely]] return true;
    }

    const uint8x16_t t1_hi = vld1q_u8(kUtf8T1Hi);
    const uint8x16_t t1_lo = vld1q_u8(kUtf8T1Lo);
    const uint8x16_t t2_hi = vld1q_u8(kUtf8T2Hi);
    const uint8x16_t inc_mask = vld1q_u8(kUtf8IncompleteMask);
    const uint8x16_t lo_nib_mask = vdupq_n_u8(0x0Fu);
    const uint8x16_t kE0 = vdupq_n_u8(0xE0u);
    const uint8x16_t kF0 = vdupq_n_u8(0xF0u);
    const uint8x16_t k02 = vdupq_n_u8(0x02u);

    uint8x16_t prev = vdupq_n_u8(0);
    uint8x16_t err = vdupq_n_u8(0);

    auto check_utf8_raw = [&](uint8x16_t p, uint8x16_t curr) noexcept -> uint8x16_t {
        const uint8x16_t prev1 = vextq_u8(p, curr, 15);
        const uint8x16_t prev2 = vextq_u8(p, curr, 14);
        const uint8x16_t prev3 = vextq_u8(p, curr, 13);

        const uint8x16_t sc = vandq_u8(
            vandq_u8(vqtbl1q_u8(t1_hi, vshrq_n_u8(prev1, 4)),
                     vqtbl1q_u8(t1_lo, vandq_u8(prev1, lo_nib_mask))),
            vqtbl1q_u8(t2_hi, vshrq_n_u8(curr, 4)));
        const uint8x16_t must23 = vandq_u8(
            vorrq_u8(vcgeq_u8(prev2, kE0), vcgeq_u8(prev3, kF0)), k02);
        return veorq_u8(sc, must23);
    };

    auto check_block = [&](uint8x16_t curr) noexcept {
        if constexpr (RejectNul) {
            err = vorrq_u8(err, vceqzq_u8(curr));
        }
        if (vmaxvq_u8(curr) < 0x80u) {
            err = vorrq_u8(err, vqsubq_u8(prev, inc_mask));
            prev = curr;
            return;
        }
        err = vorrq_u8(err, check_utf8_raw(prev, curr));
        prev = curr;
    };

    // 64-byte (4x16B) unrolled main loop: adaptive ASCII/UTF-8 mode avoids wasted umaxv+fmov on CJK runs!
    bool ascii_hint = false;
    while (rem >= 64) {
        const uint8x16_t v0 = vld1q_u8(ptr);
        const uint8x16_t v1 = vld1q_u8(ptr + 16);
        const uint8x16_t v2 = vld1q_u8(ptr + 32);
        const uint8x16_t v3 = vld1q_u8(ptr + 48);
        if constexpr (RejectNul) {
            err = vorrq_u8(err, vceqzq_u8(vminq_u8(vminq_u8(v0, v1), vminq_u8(v2, v3))));
        }
        if (ascii_hint) {
            const uint8x16_t u = vorrq_u8(vorrq_u8(v0, v1), vorrq_u8(v2, v3));
            if (vmaxvq_u8(u) < 0x80u) {
                err = vorrq_u8(err, vqsubq_u8(prev, inc_mask));
                prev = v3;
                ptr += 64;
                rem -= 64;
                continue;
            }
            ascii_hint = false;
        }
        const uint8x16_t e0 = check_utf8_raw(prev, v0);
        const uint8x16_t e1 = check_utf8_raw(v0, v1);
        const uint8x16_t e2 = check_utf8_raw(v1, v2);
        const uint8x16_t e3 = check_utf8_raw(v2, v3);
        err = vorrq_u8(err, vorrq_u8(vorrq_u8(e0, e1), vorrq_u8(e2, e3)));
        prev = v3;
        ptr += 64;
        rem -= 64;
        if (((rem & 448uz) == 0uz) && vmaxvq_u8(v3) < 0x80u) {
            ascii_hint = true;
        }
    }

    while (rem >= 16) {
        check_block(vld1q_u8(ptr));
        ptr += 16;
        rem -= 16;
    }

    if (rem > 0) {
        alignas(16) std::uint8_t tail[16];
        std::memset(tail, RejectNul ? 0x20 : 0x00, 16);
        std::memcpy(tail, ptr, rem);
        check_block(vld1q_u8(tail));
    }
    // Flush any incomplete trailing multibyte sequence at the very end of prev
    err = vorrq_u8(err, vqsubq_u8(prev, inc_mask));
    return vmaxvq_u8(err) == 0u;
}

bool validate_utf8_simd(std::span<const std::uint8_t> data) noexcept {
    return validate_utf8_arm64<false>(data);
}

bool validate_utf8_no_nul_simd(std::span<const std::uint8_t> data) noexcept {
    return validate_utf8_arm64<true>(data);
}

void to_lower_hex_simd(char* dst, const std::uint8_t* src, std::size_t n) noexcept {
    const uint8x16_t lut = vld1q_u8(kHexDigitsLut);
    const uint8x16_t mask = vdupq_n_u8(0x0Fu);
    std::size_t i = 0;
    for (; i + 16 <= n; i += 16) {
        const uint8x16_t v = vld1q_u8(src + i);
        const uint8x16_t hi = vqtbl1q_u8(lut, vshrq_n_u8(v, 4));
        const uint8x16_t lo = vqtbl1q_u8(lut, vandq_u8(v, mask));
        const uint8x16_t out0 = vzip1q_u8(hi, lo);
        const uint8x16_t out1 = vzip2q_u8(hi, lo);
        vst1q_u8(reinterpret_cast<std::uint8_t*>(dst + i * 2), out0);
        vst1q_u8(reinterpret_cast<std::uint8_t*>(dst + i * 2 + 16), out1);
    }
    for (; i < n; ++i) {
        const std::uint16_t pair = HexPairLut[src[i]];
        std::memcpy(dst + i * 2, &pair, 2);
    }
}

std::size_t find_crlfcrlf_simd(const char* data, std::size_t len) noexcept {
    const auto* p = reinterpret_cast<const std::uint8_t*>(data);
    const uint8x16_t cr = vdupq_n_u8('\r');
    std::size_t i = 0;
    while (i + 19 <= len) {
        const uint8x16_t v0 = vld1q_u8(p + i);
        const uint8x16_t v2 = vld1q_u8(p + i + 2);
        const uint8x16_t eq = vandq_u8(vceqq_u8(v0, cr), vceqq_u8(v2, cr));
        const uint8x8_t packed = vshrn_n_u16(vreinterpretq_u16_u8(eq), 4);
        std::uint64_t mask = vget_lane_u64(vreinterpret_u64_u8(packed), 0);
        while (mask != 0) {
            const std::size_t bit = static_cast<std::size_t>(std::countr_zero(mask)) >> 2;
            const std::size_t pos = i + bit;
            if (p[pos + 1] == '\n' && p[pos + 3] == '\n') return pos;
            mask &= ~(0xFULL << (bit * 4));
        }
        i += 16;
    }
    for (; i + 4 <= len; ++i) {
        if (p[i] == '\r' && p[i + 1] == '\n' && p[i + 2] == '\r' && p[i + 3] == '\n') return i;
    }
    return std::string_view::npos;
}

#elif (defined(__x86_64__) || defined(_M_X64)) && defined(__SSSE3__)

#if defined(__clang__) || defined(__GNUC__)
template <bool RejectNul>
__attribute__((target("avx2")))
bool validate_utf8_avx2(std::span<const std::uint8_t> data) noexcept {
    const std::uint8_t* ptr = data.data();
    std::size_t rem = data.size();

    const __m256i t1_hi = _mm256_broadcastsi128_si256(_mm_load_si128(reinterpret_cast<const __m128i*>(kUtf8T1Hi)));
    const __m256i t1_lo = _mm256_broadcastsi128_si256(_mm_load_si128(reinterpret_cast<const __m128i*>(kUtf8T1Lo)));
    const __m256i t2_hi = _mm256_broadcastsi128_si256(_mm_load_si128(reinterpret_cast<const __m128i*>(kUtf8T2Hi)));
    const __m256i inc_mask = _mm256_set_m128i(
        _mm_load_si128(reinterpret_cast<const __m128i*>(kUtf8IncompleteMask)), _mm_set1_epi8(-1));
    const __m256i lo_nib_mask = _mm256_set1_epi8(0x0F);
    const __m256i kDF = _mm256_set1_epi8(static_cast<char>(0xDF));
    const __m256i kEF = _mm256_set1_epi8(static_cast<char>(0xEF));
    const __m256i k02 = _mm256_set1_epi8(0x02);
    const __m256i zero = _mm256_setzero_si256();

    __m256i prev = zero;
    __m256i err = zero;

    #define AVX2_CHECK32(P, C, EOUT)                                                                 \
        do {                                                                                         \
            const __m256i hi_lo_ = _mm256_permute2x128_si256((P), (C), 0x21);                        \
            const __m256i prev1_ = _mm256_alignr_epi8((C), hi_lo_, 15);                              \
            const __m256i prev2_ = _mm256_alignr_epi8((C), hi_lo_, 14);                              \
            const __m256i prev3_ = _mm256_alignr_epi8((C), hi_lo_, 13);                              \
            const __m256i p1_hi_ = _mm256_and_si256(_mm256_srli_epi16(prev1_, 4), lo_nib_mask);      \
            const __m256i p1_lo_ = _mm256_and_si256(prev1_, lo_nib_mask);                            \
            const __m256i c_hi_  = _mm256_and_si256(_mm256_srli_epi16((C), 4), lo_nib_mask);         \
            const __m256i sc_ = _mm256_and_si256(                                                    \
                _mm256_and_si256(_mm256_shuffle_epi8(t1_hi, p1_hi_), _mm256_shuffle_epi8(t1_lo, p1_lo_)), \
                _mm256_shuffle_epi8(t2_hi, c_hi_));                                                  \
            const __m256i is23_ = _mm256_or_si256(_mm256_subs_epu8(prev2_, kDF), _mm256_subs_epu8(prev3_, kEF)); \
            const __m256i must23_ = _mm256_andnot_si256(_mm256_cmpeq_epi8(is23_, zero), k02);        \
            (EOUT) = _mm256_xor_si256(sc_, must23_);                                                 \
        } while (0)

    while (rem >= 64) {
        const __m256i v0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr));
        const __m256i v1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr + 32));
        if constexpr (RejectNul) {
            err = _mm256_or_si256(err, _mm256_cmpeq_epi8(_mm256_min_epu8(v0, v1), zero));
        }
        if (_mm256_movemask_epi8(_mm256_or_si256(v0, v1)) == 0) {
            err = _mm256_or_si256(err, _mm256_subs_epu8(prev, inc_mask));
        } else {
            __m256i e0, e1;
            AVX2_CHECK32(prev, v0, e0);
            AVX2_CHECK32(v0, v1, e1);
            err = _mm256_or_si256(err, _mm256_or_si256(e0, e1));
        }
        prev = v1;
        ptr += 64;
        rem -= 64;
    }

    if (rem >= 32) {
        const __m256i v0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr));
        if constexpr (RejectNul) {
            err = _mm256_or_si256(err, _mm256_cmpeq_epi8(v0, zero));
        }
        if (_mm256_movemask_epi8(v0) == 0) {
            err = _mm256_or_si256(err, _mm256_subs_epu8(prev, inc_mask));
        } else {
            __m256i e0;
            AVX2_CHECK32(prev, v0, e0);
            err = _mm256_or_si256(err, e0);
        }
        prev = v0;
        ptr += 32;
        rem -= 32;
    }

    if (rem > 0) {
        alignas(32) std::uint8_t tail[32];
        std::memset(tail, RejectNul ? 0x20 : 0x00, 32);
        std::memcpy(tail, ptr, rem);
        const __m256i v0 = _mm256_load_si256(reinterpret_cast<const __m256i*>(tail));
        if constexpr (RejectNul) {
            err = _mm256_or_si256(err, _mm256_cmpeq_epi8(v0, zero));
        }
        __m256i e0;
        AVX2_CHECK32(prev, v0, e0);
        err = _mm256_or_si256(err, e0);
        prev = v0;
    }
    #undef AVX2_CHECK32

    err = _mm256_or_si256(err, _mm256_subs_epu8(prev, inc_mask));
    return _mm256_testz_si256(err, err) != 0;
}

__attribute__((target("avx2")))
void to_lower_hex_avx2(char* dst, const std::uint8_t* src, std::size_t n) noexcept {
    const __m256i lut = _mm256_broadcastsi128_si256(_mm_load_si128(reinterpret_cast<const __m128i*>(kHexDigitsLut)));
    const __m256i mask = _mm256_set1_epi8(0x0F);
    std::size_t i = 0;
    for (; i + 32 <= n; i += 32) {
        const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src + i));
        const __m256i hi = _mm256_shuffle_epi8(lut, _mm256_and_si256(_mm256_srli_epi16(v, 4), mask));
        const __m256i lo = _mm256_shuffle_epi8(lut, _mm256_and_si256(v, mask));
        const __m256i u0 = _mm256_unpacklo_epi8(hi, lo);
        const __m256i u1 = _mm256_unpackhi_epi8(hi, lo);
        const __m256i out0 = _mm256_permute2x128_si256(u0, u1, 0x20);
        const __m256i out1 = _mm256_permute2x128_si256(u0, u1, 0x31);
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + i * 2), out0);
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + i * 2 + 32), out1);
    }
    for (; i < n; ++i) {
        const std::uint16_t pair = HexPairLut[src[i]];
        std::memcpy(dst + i * 2, &pair, 2);
    }
}
#endif

template <bool RejectNul>
bool validate_utf8_x86(std::span<const std::uint8_t> data) noexcept {
#if defined(__clang__) || defined(__GNUC__)
    if (data.size() >= 64) {
        static const bool has_avx2 = __builtin_cpu_supports("avx2");
        if (has_avx2) return validate_utf8_avx2<RejectNul>(data);
    }
#endif
    const std::uint8_t* ptr = data.data();
    std::size_t rem = data.size();

    const __m128i t1_hi = _mm_load_si128(reinterpret_cast<const __m128i*>(kUtf8T1Hi));
    const __m128i t1_lo = _mm_load_si128(reinterpret_cast<const __m128i*>(kUtf8T1Lo));
    const __m128i t2_hi = _mm_load_si128(reinterpret_cast<const __m128i*>(kUtf8T2Hi));
    const __m128i inc_mask = _mm_load_si128(reinterpret_cast<const __m128i*>(kUtf8IncompleteMask));
    const __m128i lo_nib_mask = _mm_set1_epi8(0x0F);
    const __m128i kDF = _mm_set1_epi8(static_cast<char>(0xDF));
    const __m128i kEF = _mm_set1_epi8(static_cast<char>(0xEF));
    const __m128i k02 = _mm_set1_epi8(0x02);
    const __m128i zero = _mm_setzero_si128();

    __m128i prev = zero;
    __m128i err = zero;

    auto check_utf8_raw = [&](__m128i p, __m128i curr) noexcept -> __m128i {
        const __m128i prev1 = _mm_alignr_epi8(curr, p, 15);
        const __m128i prev2 = _mm_alignr_epi8(curr, p, 14);
        const __m128i prev3 = _mm_alignr_epi8(curr, p, 13);

        const __m128i p1_hi = _mm_and_si128(_mm_srli_epi16(prev1, 4), lo_nib_mask);
        const __m128i p1_lo = _mm_and_si128(prev1, lo_nib_mask);
        const __m128i c_hi  = _mm_and_si128(_mm_srli_epi16(curr, 4), lo_nib_mask);

        const __m128i sc = _mm_and_si128(
            _mm_and_si128(_mm_shuffle_epi8(t1_hi, p1_hi), _mm_shuffle_epi8(t1_lo, p1_lo)),
            _mm_shuffle_epi8(t2_hi, c_hi));
        const __m128i is23 = _mm_or_si128(_mm_subs_epu8(prev2, kDF), _mm_subs_epu8(prev3, kEF));
        const __m128i must23 = _mm_andnot_si128(_mm_cmpeq_epi8(is23, zero), k02);
        return _mm_xor_si128(sc, must23);
    };

    auto check_block = [&](__m128i curr) noexcept {
        if constexpr (RejectNul) {
            err = _mm_or_si128(err, _mm_cmpeq_epi8(curr, zero));
        }
        if (_mm_movemask_epi8(curr) == 0) {
            err = _mm_or_si128(err, _mm_subs_epu8(prev, inc_mask));
            prev = curr;
            return;
        }
        err = _mm_or_si128(err, check_utf8_raw(prev, curr));
        prev = curr;
    };

    while (rem >= 64) {
        const __m128i v0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(ptr));
        const __m128i v1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(ptr + 16));
        const __m128i v2 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(ptr + 32));
        const __m128i v3 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(ptr + 48));
        if constexpr (RejectNul) {
            err = _mm_or_si128(err, _mm_cmpeq_epi8(_mm_min_epu8(_mm_min_epu8(v0, v1), _mm_min_epu8(v2, v3)), zero));
        }
        if (_mm_movemask_epi8(_mm_or_si128(_mm_or_si128(v0, v1), _mm_or_si128(v2, v3))) == 0) {
            err = _mm_or_si128(err, _mm_subs_epu8(prev, inc_mask));
        } else {
            const __m128i e0 = check_utf8_raw(prev, v0);
            const __m128i e1 = check_utf8_raw(v0, v1);
            const __m128i e2 = check_utf8_raw(v1, v2);
            const __m128i e3 = check_utf8_raw(v2, v3);
            err = _mm_or_si128(err, _mm_or_si128(_mm_or_si128(e0, e1), _mm_or_si128(e2, e3)));
        }
        prev = v3;
        ptr += 64;
        rem -= 64;
    }

    while (rem >= 16) {
        check_block(_mm_loadu_si128(reinterpret_cast<const __m128i*>(ptr)));
        ptr += 16;
        rem -= 16;
    }

    if (rem > 0) {
        alignas(16) std::uint8_t tail[16];
        std::memset(tail, RejectNul ? 0x20 : 0x00, 16);
        std::memcpy(tail, ptr, rem);
        check_block(_mm_load_si128(reinterpret_cast<const __m128i*>(tail)));
    }
    err = _mm_or_si128(err, _mm_subs_epu8(prev, inc_mask));
    return _mm_movemask_epi8(_mm_cmpeq_epi8(err, zero)) == 0xFFFF;
}

bool validate_utf8_simd(std::span<const std::uint8_t> data) noexcept {
    return validate_utf8_x86<false>(data);
}

bool validate_utf8_no_nul_simd(std::span<const std::uint8_t> data) noexcept {
    return validate_utf8_x86<true>(data);
}

void to_lower_hex_simd(char* dst, const std::uint8_t* src, std::size_t n) noexcept {
#if defined(__clang__) || defined(__GNUC__)
    if (n >= 32) {
        static const bool has_avx2 = __builtin_cpu_supports("avx2");
        if (has_avx2) { to_lower_hex_avx2(dst, src, n); return; }
    }
#endif
    const __m128i lut = _mm_load_si128(reinterpret_cast<const __m128i*>(kHexDigitsLut));
    const __m128i mask = _mm_set1_epi8(0x0F);
    std::size_t i = 0;
    for (; i + 16 <= n; i += 16) {
        const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + i));
        const __m128i hi = _mm_shuffle_epi8(lut, _mm_and_si128(_mm_srli_epi16(v, 4), mask));
        const __m128i lo = _mm_shuffle_epi8(lut, _mm_and_si128(v, mask));
        const __m128i out0 = _mm_unpacklo_epi8(hi, lo);
        const __m128i out1 = _mm_unpackhi_epi8(hi, lo);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + i * 2), out0);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + i * 2 + 16), out1);
    }
    for (; i < n; ++i) {
        const std::uint16_t pair = HexPairLut[src[i]];
        std::memcpy(dst + i * 2, &pair, 2);
    }
}

std::size_t find_crlfcrlf_simd(const char* data, std::size_t len) noexcept {
    const auto* p = reinterpret_cast<const std::uint8_t*>(data);
    const __m128i cr = _mm_set1_epi8('\r');
    std::size_t i = 0;
    while (i + 19 <= len) {
        const __m128i v0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i));
        const __m128i v2 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i + 2));
        const __m128i eq = _mm_and_si128(_mm_cmpeq_epi8(v0, cr), _mm_cmpeq_epi8(v2, cr));
        unsigned mask = static_cast<unsigned>(_mm_movemask_epi8(eq));
        while (mask != 0) {
            const std::size_t bit = static_cast<std::size_t>(std::countr_zero(mask));
            const std::size_t pos = i + bit;
            if (p[pos + 1] == '\n' && p[pos + 3] == '\n') return pos;
            mask &= (mask - 1u);
        }
        i += 16;
    }
    for (; i + 4 <= len; ++i) {
        if (p[i] == '\r' && p[i + 1] == '\n' && p[i + 2] == '\r' && p[i + 3] == '\n') return i;
    }
    return std::string_view::npos;
}

#endif

} // namespace fsus::detail
