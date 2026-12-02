module;

#if defined(__aarch64__) || defined(__ARM_NEON)
#include <arm_neon.h>
#elif (defined(__x86_64__) || defined(_M_X64)) && defined(__SSSE3__)
#include <tmmintrin.h>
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

bool validate_utf8_simd(std::span<const std::uint8_t> data) noexcept {
    const std::uint8_t* ptr = data.data();
    std::size_t rem = data.size();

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

    auto check_block = [&](uint8x16_t curr) noexcept {
        if (vmaxvq_u8(curr) < 0x80u) {
            err = vorrq_u8(err, vqsubq_u8(prev, inc_mask));
            prev = curr;
            return;
        }
        const uint8x16_t prev1 = vextq_u8(prev, curr, 15);
        const uint8x16_t prev2 = vextq_u8(prev, curr, 14);
        const uint8x16_t prev3 = vextq_u8(prev, curr, 13);

        const uint8x16_t sc = vandq_u8(
            vandq_u8(vqtbl1q_u8(t1_hi, vshrq_n_u8(prev1, 4)),
                     vqtbl1q_u8(t1_lo, vandq_u8(prev1, lo_nib_mask))),
            vqtbl1q_u8(t2_hi, vshrq_n_u8(curr, 4)));
        const uint8x16_t must23 = vandq_u8(
            vorrq_u8(vcgeq_u8(prev2, kE0), vcgeq_u8(prev3, kF0)), k02);
        err = vorrq_u8(err, veorq_u8(sc, must23));
        prev = curr;
    };

    // Fast 32-byte ASCII prefix bypass when prev is zero/ASCII
    while (rem >= 32) {
        const uint8x16_t a = vld1q_u8(ptr);
        const uint8x16_t b = vld1q_u8(ptr + 16);
        if (vmaxvq_u8(vorrq_u8(a, b)) < 0x80u) {
            ptr += 32;
            rem -= 32;
            continue;
        }
        break;
    }

    while (rem >= 16) {
        check_block(vld1q_u8(ptr));
        ptr += 16;
        rem -= 16;
    }

    if (rem > 0) {
        alignas(16) std::uint8_t tail[16]{};
        std::memcpy(tail, ptr, rem);
        check_block(vld1q_u8(tail));
    }
    // Flush any incomplete trailing multibyte sequence at the very end of prev
    err = vorrq_u8(err, vqsubq_u8(prev, inc_mask));
    return vmaxvq_u8(err) == 0u;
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

#elif (defined(__x86_64__) || defined(_M_X64)) && defined(__SSSE3__)

bool validate_utf8_simd(std::span<const std::uint8_t> data) noexcept {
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

    auto check_block = [&](__m128i curr) noexcept {
        if (_mm_movemask_epi8(curr) == 0) {
            err = _mm_or_si128(err, _mm_subs_epu8(prev, inc_mask));
            prev = curr;
            return;
        }
        const __m128i prev1 = _mm_alignr_epi8(curr, prev, 15);
        const __m128i prev2 = _mm_alignr_epi8(curr, prev, 14);
        const __m128i prev3 = _mm_alignr_epi8(curr, prev, 13);

        const __m128i p1_hi = _mm_and_si128(_mm_srli_epi16(prev1, 4), lo_nib_mask);
        const __m128i p1_lo = _mm_and_si128(prev1, lo_nib_mask);
        const __m128i c_hi  = _mm_and_si128(_mm_srli_epi16(curr, 4), lo_nib_mask);

        const __m128i sc = _mm_and_si128(
            _mm_and_si128(_mm_shuffle_epi8(t1_hi, p1_hi), _mm_shuffle_epi8(t1_lo, p1_lo)),
            _mm_shuffle_epi8(t2_hi, c_hi));
        const __m128i is23 = _mm_or_si128(_mm_subs_epu8(prev2, kDF), _mm_subs_epu8(prev3, kEF));
        const __m128i must23 = _mm_andnot_si128(_mm_cmpeq_epi8(is23, zero), k02);
        err = _mm_or_si128(err, _mm_xor_si128(sc, must23));
        prev = curr;
    };

    while (rem >= 32) {
        const __m128i a = _mm_loadu_si128(reinterpret_cast<const __m128i*>(ptr));
        const __m128i b = _mm_loadu_si128(reinterpret_cast<const __m128i*>(ptr + 16));
        if (_mm_movemask_epi8(_mm_or_si128(a, b)) == 0) {
            ptr += 32;
            rem -= 32;
            continue;
        }
        break;
    }

    while (rem >= 16) {
        check_block(_mm_loadu_si128(reinterpret_cast<const __m128i*>(ptr)));
        ptr += 16;
        rem -= 16;
    }

    if (rem > 0) {
        alignas(16) std::uint8_t tail[16]{};
        std::memcpy(tail, ptr, rem);
        check_block(_mm_load_si128(reinterpret_cast<const __m128i*>(tail)));
    }
    err = _mm_or_si128(err, _mm_subs_epu8(prev, inc_mask));
    return _mm_movemask_epi8(_mm_cmpeq_epi8(err, zero)) == 0xFFFF;
}

void to_lower_hex_simd(char* dst, const std::uint8_t* src, std::size_t n) noexcept {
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

#endif

} // namespace fsus::detail
