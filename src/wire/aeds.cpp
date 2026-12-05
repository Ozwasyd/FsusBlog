module;

#if defined(__aarch64__) && defined(__ARM_FEATURE_CRYPTO) && defined(__AARCH64EL__) && defined(__clang__)
#include <arm_neon.h>
#elif defined(__x86_64__) && defined(__PCLMUL__) && defined(__clang__)
#include <wmmintrin.h>
#endif

module fsus.aeds;

import std;

#if defined(__clang__) && ((defined(__aarch64__) && defined(__ARM_FEATURE_CRYPTO) && defined(__AARCH64EL__)) || \
                          (defined(__x86_64__) && defined(__PCLMUL__)))
namespace fsus::wire::detail {

namespace {

// Coefficients are x^exp modulo the normal (non-reflected) polynomial.
consteval std::uint16_t crc16_pow(std::size_t exp) {
    constexpr std::uint32_t normal_poly = 0x10000u | __builtin_bitreverse16(static_cast<std::uint16_t>(header::CrcPolynomial));
    std::uint32_t result = 1;
    while (exp--) {
        result <<= 1;
        if ((result & 0x10000u) != 0) result ^= normal_poly;
    }
    return static_cast<std::uint16_t>(result);
}

// Reflected 64-bit Barrett constant mu = rev64(floor(x^79 / P_norm)) for 3-PMULL 128->16 reduction.
consteval std::uint64_t crc16_barrett_mu() {
    constexpr std::uint32_t normal_poly = 0x10000u | __builtin_bitreverse16(static_cast<std::uint16_t>(header::CrcPolynomial));
    std::uint64_t q = 0;
    std::uint32_t rem = 0x10000u;
    for (int bit = 63; bit >= 0; --bit) {
        if ((rem & 0x10000u) != 0) {
            rem ^= normal_poly;
            q |= (1ULL << bit);
        }
        rem <<= 1;
    }
    return __builtin_bitreverse64(q);
}

constexpr std::uint64_t kCrc16K80 = static_cast<std::uint64_t>(__builtin_bitreverse16(crc16_pow(80))) << 1;
constexpr std::uint64_t kCrc16BarrettMu = crc16_barrett_mu();
constexpr std::uint64_t kCrc16PolyRef17 = (static_cast<std::uint64_t>(header::CrcPolynomial) << 1) | 1ULL;

#if defined(__aarch64__)
inline uint64x2_t load_crc16_block(const std::uint8_t* ptr) noexcept {
    return vreinterpretq_u64_u8(vld1q_u8(ptr));
}

template<std::size_t Shift>
inline uint64x2_t fold_crc16(uint64x2_t state, uint64x2_t input) noexcept {
    // Keep the accumulator in reflected wire bit order (eliminates vrbit/vrev/vext per block!).
    const uint64x2_t coeff_u{
        __builtin_bitreverse64(crc16_pow(Shift + 63)),
        __builtin_bitreverse64(crc16_pow(Shift - 1))};
    const auto p_state = vreinterpretq_p64_u64(state);
    const auto p_coeff = vreinterpretq_p64_u64(coeff_u);
    const auto low = vreinterpretq_u64_p128(vmull_p64(vgetq_lane_p64(p_state, 0), vgetq_lane_p64(p_coeff, 0)));
    const auto high = vreinterpretq_u64_p128(vmull_high_p64(p_state, p_coeff));
    return veorq_u64(input, veorq_u64(low, high));
}

// 3-PMULL 128-bit -> 16-bit Barrett final reduction (zero memory spill, zero table lookups!).
inline std::uint16_t reduce_crc16_arm64(uint64x2_t state) noexcept {
    const auto p_state = vreinterpretq_p64_u64(state);
    const auto folded = vreinterpretq_u64_p128(vmull_p64(vgetq_lane_p64(p_state, 0), static_cast<poly64_t>(kCrc16K80)));
    const std::uint64_t w_hi = vgetq_lane_u64(state, 1) ^ vgetq_lane_u64(folded, 0);
    const std::uint64_t w_lo = vgetq_lane_u64(folded, 1);
    const auto q = vreinterpretq_u64_p128(vmull_p64(static_cast<poly64_t>(w_hi), static_cast<poly64_t>(kCrc16BarrettMu)));
    const auto rem = vreinterpretq_u64_p128(vmull_p64(static_cast<poly64_t>(vgetq_lane_u64(q, 0)), static_cast<poly64_t>(kCrc16PolyRef17)));
    return static_cast<std::uint16_t>(vgetq_lane_u64(rem, 1) ^ w_lo);
}

} // namespace

std::uint16_t crc16_fold_arm64(std::span<const std::uint8_t> payload) noexcept {
    const auto* ptr = payload.data();
    auto len = payload.size();
    uint64x2_t state;
    if (len >= 64) {
        auto s0 = veorq_u64(load_crc16_block(ptr), uint64x2_t{header::CrcInitial, 0});
        auto s1 = load_crc16_block(ptr + 16);
        auto s2 = load_crc16_block(ptr + 32);
        auto s3 = load_crc16_block(ptr + 48);
        ptr += 64;
        len -= 64;

        if (len >= 128) {
            auto s4 = load_crc16_block(ptr);
            auto s5 = load_crc16_block(ptr + 16);
            auto s6 = load_crc16_block(ptr + 32);
            auto s7 = load_crc16_block(ptr + 48);
            ptr += 64;
            len -= 64;
            while (len >= 128) {
                s0 = fold_crc16<1024>(s0, load_crc16_block(ptr));
                s1 = fold_crc16<1024>(s1, load_crc16_block(ptr + 16));
                s2 = fold_crc16<1024>(s2, load_crc16_block(ptr + 32));
                s3 = fold_crc16<1024>(s3, load_crc16_block(ptr + 48));
                s4 = fold_crc16<1024>(s4, load_crc16_block(ptr + 64));
                s5 = fold_crc16<1024>(s5, load_crc16_block(ptr + 80));
                s6 = fold_crc16<1024>(s6, load_crc16_block(ptr + 96));
                s7 = fold_crc16<1024>(s7, load_crc16_block(ptr + 112));
                ptr += 128;
                len -= 128;
            }
            s0 = fold_crc16<512>(s0, s4);
            s1 = fold_crc16<512>(s1, s5);
            s2 = fold_crc16<512>(s2, s6);
            s3 = fold_crc16<512>(s3, s7);
        }

        while (len >= 64) {
            s0 = fold_crc16<512>(s0, load_crc16_block(ptr));
            s1 = fold_crc16<512>(s1, load_crc16_block(ptr + 16));
            s2 = fold_crc16<512>(s2, load_crc16_block(ptr + 32));
            s3 = fold_crc16<512>(s3, load_crc16_block(ptr + 48));
            ptr += 64;
            len -= 64;
        }

        const uint64x2_t zero = vdupq_n_u64(0);
        state = veorq_u64(fold_crc16<384>(s0, s3),
                          veorq_u64(fold_crc16<256>(s1, zero), fold_crc16<128>(s2, zero)));
    } else {
        state = veorq_u64(load_crc16_block(ptr), uint64x2_t{header::CrcInitial, 0});
        ptr += 16;
        len -= 16;
    }

    while (len >= 16) {
        state = fold_crc16<128>(state, load_crc16_block(ptr));
        ptr += 16;
        len -= 16;
    }
    const std::uint16_t crc = reduce_crc16_arm64(state);
    return len == 0 ? crc : crc16_scalar({ptr, len}, crc);
}

#else
inline __m128i load_crc16_block(const std::uint8_t* ptr) noexcept {
    return _mm_loadu_si128(reinterpret_cast<const __m128i*>(ptr));
}

template<std::size_t Shift>
inline __m128i fold_crc16(__m128i state, __m128i input) noexcept {
    // The accumulator stays in wire order. Each normal coefficient is x times
    // the remainder of x^(shift-1). That factor cancels the one-bit offset
    // between a reversed 128-bit product and the product of reversed 64-bit lanes.
    const auto coeff = _mm_set_epi64x(
        static_cast<std::int64_t>(__builtin_bitreverse64(crc16_pow(Shift - 1))),
        static_cast<std::int64_t>(__builtin_bitreverse64(crc16_pow(Shift + 63))));
    const auto low = _mm_clmulepi64_si128(state, coeff, 0x00);
    const auto high = _mm_clmulepi64_si128(state, coeff, 0x11);
    return _mm_xor_si128(input, _mm_xor_si128(low, high));
}

// 3-PCLMULQDQ 128-bit -> 16-bit Barrett final reduction (zero memory spill, zero table lookups!).
inline std::uint16_t reduce_crc16_x86_64(__m128i state) noexcept {
    const auto k80 = _mm_cvtsi64_si128(static_cast<long long>(kCrc16K80));
    const auto folded = _mm_clmulepi64_si128(state, k80, 0x00);
    const auto w_hi = _mm_xor_si128(_mm_srli_si128(state, 8), folded);
    const auto w_lo = static_cast<std::uint64_t>(_mm_cvtsi128_si64(_mm_srli_si128(folded, 8)));
    const auto mu = _mm_cvtsi64_si128(static_cast<long long>(kCrc16BarrettMu));
    const auto q = _mm_clmulepi64_si128(w_hi, mu, 0x00);
    const auto poly = _mm_cvtsi64_si128(static_cast<long long>(kCrc16PolyRef17));
    const auto rem = _mm_clmulepi64_si128(q, poly, 0x00);
    const auto rem_hi = static_cast<std::uint64_t>(_mm_cvtsi128_si64(_mm_srli_si128(rem, 8)));
    return static_cast<std::uint16_t>(rem_hi ^ w_lo);
}

} // namespace

std::uint16_t crc16_fold_x86_64(std::span<const std::uint8_t> payload) noexcept {
    const auto* ptr = payload.data();
    auto len = payload.size();
    __m128i state;
    if (len >= 64) {
        auto s0 = _mm_xor_si128(load_crc16_block(ptr), _mm_cvtsi32_si128(header::CrcInitial));
        auto s1 = load_crc16_block(ptr + 16);
        auto s2 = load_crc16_block(ptr + 32);
        auto s3 = load_crc16_block(ptr + 48);
        ptr += 64;
        len -= 64;

        if (len >= 128) {
            auto s4 = load_crc16_block(ptr);
            auto s5 = load_crc16_block(ptr + 16);
            auto s6 = load_crc16_block(ptr + 32);
            auto s7 = load_crc16_block(ptr + 48);
            ptr += 64;
            len -= 64;
            while (len >= 128) {
                s0 = fold_crc16<1024>(s0, load_crc16_block(ptr));
                s1 = fold_crc16<1024>(s1, load_crc16_block(ptr + 16));
                s2 = fold_crc16<1024>(s2, load_crc16_block(ptr + 32));
                s3 = fold_crc16<1024>(s3, load_crc16_block(ptr + 48));
                s4 = fold_crc16<1024>(s4, load_crc16_block(ptr + 64));
                s5 = fold_crc16<1024>(s5, load_crc16_block(ptr + 80));
                s6 = fold_crc16<1024>(s6, load_crc16_block(ptr + 96));
                s7 = fold_crc16<1024>(s7, load_crc16_block(ptr + 112));
                ptr += 128;
                len -= 128;
            }
            s0 = fold_crc16<512>(s0, s4);
            s1 = fold_crc16<512>(s1, s5);
            s2 = fold_crc16<512>(s2, s6);
            s3 = fold_crc16<512>(s3, s7);
        }

        while (len >= 64) {
            s0 = fold_crc16<512>(s0, load_crc16_block(ptr));
            s1 = fold_crc16<512>(s1, load_crc16_block(ptr + 16));
            s2 = fold_crc16<512>(s2, load_crc16_block(ptr + 32));
            s3 = fold_crc16<512>(s3, load_crc16_block(ptr + 48));
            ptr += 64;
            len -= 64;
        }

        const auto zero = _mm_setzero_si128();
        state = _mm_xor_si128(fold_crc16<384>(s0, s3),
                              _mm_xor_si128(fold_crc16<256>(s1, zero), fold_crc16<128>(s2, zero)));
    } else {
        state = _mm_xor_si128(load_crc16_block(ptr), _mm_cvtsi32_si128(header::CrcInitial));
        ptr += 16;
        len -= 16;
    }

    while (len >= 16) {
        state = fold_crc16<128>(state, load_crc16_block(ptr));
        ptr += 16;
        len -= 16;
    }
    const std::uint16_t crc = reduce_crc16_x86_64(state);
    return len == 0 ? crc : crc16_scalar({ptr, len}, crc);
}
#endif

} // namespace fsus::wire::detail
#endif
