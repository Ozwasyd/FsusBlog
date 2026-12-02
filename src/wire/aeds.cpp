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

#if defined(__aarch64__)
inline uint64x2_t load_normal_crc16_block(const std::uint8_t* ptr) noexcept {
    const auto rev = vreinterpretq_u64_u8(vrev64q_u8(vrbitq_u8(vld1q_u8(ptr))));
    return vextq_u64(rev, rev, 1);
}

template<std::size_t Shift>
inline uint64x2_t fold_crc16(uint64x2_t state, uint64x2_t input) noexcept {
    const uint64x2_t coeff{crc16_pow(Shift), crc16_pow(Shift + 64)};
    const auto low = vmull_p64(vgetq_lane_u64(state, 0), vgetq_lane_u64(coeff, 0));
    const auto high = vmull_high_p64(vreinterpretq_p64_u64(state), vreinterpretq_p64_u64(coeff));
    return veorq_u64(input, veorq_u64(vreinterpretq_u64_p128(low), vreinterpretq_u64_p128(high)));
}

// Each fold retains a 128-bit polynomial congruent to the accumulated message.
} // namespace

std::uint16_t crc16_fold_arm64(std::span<const std::uint8_t> payload) noexcept {
    const auto* ptr = payload.data();
    auto len = payload.size();
    auto state = veorq_u64(load_normal_crc16_block(ptr),
        uint64x2_t{0, static_cast<std::uint64_t>(__builtin_bitreverse16(static_cast<std::uint16_t>(header::CrcInitial))) << 48});
    ptr += 16;
    len -= 16;
    auto a = load_normal_crc16_block(ptr);
    auto b = load_normal_crc16_block(ptr + 16);
    auto c = load_normal_crc16_block(ptr + 32);
    ptr += 48;
    len -= 48;
    while (len >= 64) {
        state = fold_crc16<512>(state, load_normal_crc16_block(ptr));
        a = fold_crc16<512>(a, load_normal_crc16_block(ptr + 16));
        b = fold_crc16<512>(b, load_normal_crc16_block(ptr + 32));
        c = fold_crc16<512>(c, load_normal_crc16_block(ptr + 48));
        ptr += 64;
        len -= 64;
    }
    state = fold_crc16<128>(fold_crc16<128>(fold_crc16<128>(state, a), b), c);
    while (len >= 16) {
        state = fold_crc16<128>(state, load_normal_crc16_block(ptr));
        ptr += 16;
        len -= 16;
    }
    // Convert the last polynomial back to wire bit order and finish with the scalar reducer.
    const auto rev = vrev64q_u8(vrbitq_u8(vreinterpretq_u8_u64(vextq_u64(state, state, 1))));
    std::array<std::uint8_t, 16> reduced{};
    vst1q_u8(reduced.data(), rev);
    return crc16_scalar({ptr, len}, crc16_scalar(reduced, 0));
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

} // namespace

std::uint16_t crc16_fold_x86_64(std::span<const std::uint8_t> payload) noexcept {
    const auto* ptr = payload.data();
    auto len = payload.size() - 64;
    auto state = _mm_xor_si128(load_crc16_block(ptr), _mm_cvtsi32_si128(header::CrcInitial));
    auto a = load_crc16_block(ptr + 16);
    auto b = load_crc16_block(ptr + 32);
    auto c = load_crc16_block(ptr + 48);
    ptr += 64;

    while (len >= 64) {
        state = fold_crc16<512>(state, load_crc16_block(ptr));
        a = fold_crc16<512>(a, load_crc16_block(ptr + 16));
        b = fold_crc16<512>(b, load_crc16_block(ptr + 32));
        c = fold_crc16<512>(c, load_crc16_block(ptr + 48));
        ptr += 64;
        len -= 64;
    }

    const auto zero = _mm_setzero_si128();
    state = _mm_xor_si128(fold_crc16<384>(state, c),
                         _mm_xor_si128(fold_crc16<256>(a, zero), fold_crc16<128>(b, zero)));
    while (len >= 16) {
        state = fold_crc16<128>(state, load_crc16_block(ptr));
        ptr += 16;
        len -= 16;
    }

    alignas(16) std::array<std::uint8_t, 16> reduced;
    _mm_store_si128(reinterpret_cast<__m128i*>(reduced.data()), state);
    return crc16_scalar({ptr, len}, crc16_scalar(reduced, 0));
}
#endif

} // namespace fsus::wire::detail
#endif
