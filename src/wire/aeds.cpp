module;

#if defined(__aarch64__) && defined(__ARM_FEATURE_CRYPTO) && defined(__AARCH64EL__) && defined(__clang__)
#include <arm_neon.h>
#elif defined(__x86_64__) && defined(__PCLMUL__) && defined(__clang__)
#include <immintrin.h>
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

// Append 1..15 bytes without reading outside the span. The overlapping load ends
// exactly at payload end; replace its old prefix with the unshifted remainder and
// fold the displaced prefix bytes by 128 bits into that final block.
inline uint64x2_t fold_crc16_tail_arm64(uint64x2_t state, const std::uint8_t* end, std::size_t len) noexcept {
    alignas(16) static constexpr std::uint8_t shuffle[] = {
        128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128,
        0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15,
        128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128
    };
    const uint8x16_t state_b = vreinterpretq_u8_u64(state);
    const uint8x16_t left = vld1q_u8(shuffle + len);
    const uint8x16_t right = vld1q_u8(shuffle + 16 + len);
    const uint8x16_t mask = vcltzq_s8(vreinterpretq_s8_u8(right));
    const uint8x16_t merged = vbslq_u8(mask, vld1q_u8(end - 16), vqtbl1q_u8(state_b, right));
    return fold_crc16<128>(vreinterpretq_u64_u8(vqtbl1q_u8(state_b, left)), vreinterpretq_u64_u8(merged));
}

} // namespace

std::uint16_t crc16_fold_arm64(std::span<const std::uint8_t> payload) noexcept {
    const auto* ptr = payload.data();
    auto len = payload.size();
    if (len == 16) {
        return reduce_crc16_arm64(veorq_u64(load_crc16_block(ptr), uint64x2_t{header::CrcInitial, 0}));
    }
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
    } else if (len >= 48) {
        const auto s0 = veorq_u64(load_crc16_block(ptr), uint64x2_t{header::CrcInitial, 0});
        const auto s1 = load_crc16_block(ptr + 16);
        const auto s2 = load_crc16_block(ptr + 32);
        state = veorq_u64(fold_crc16<256>(s0, s2), fold_crc16<128>(s1, vdupq_n_u64(0)));
        ptr += 48;
        len -= 48;
    } else if (len >= 32) {
        const auto s0 = veorq_u64(load_crc16_block(ptr), uint64x2_t{header::CrcInitial, 0});
        state = fold_crc16<128>(s0, load_crc16_block(ptr + 16));
        ptr += 32;
        len -= 32;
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
    if (len != 0) state = fold_crc16_tail_arm64(state, ptr + len, len);
    return reduce_crc16_arm64(state);
}

#else
inline __m128i load_crc16_block(const std::uint8_t* ptr) noexcept {
    return _mm_loadu_si128(reinterpret_cast<const __m128i*>(ptr));
}

template<std::size_t Shift>
inline __m128i crc16_coeff() noexcept {
    // The accumulator stays in wire order. Each normal coefficient is x times
    // the remainder of x^(shift-1). That factor cancels the one-bit offset
    // between a reversed 128-bit product and the product of reversed 64-bit lanes.
    return _mm_set_epi64x(
        static_cast<std::int64_t>(__builtin_bitreverse64(crc16_pow(Shift - 1))),
        static_cast<std::int64_t>(__builtin_bitreverse64(crc16_pow(Shift + 63))));
}

template<std::size_t Shift>
inline __m128i fold_crc16(__m128i state, __m128i input) noexcept {
    const auto coeff = crc16_coeff<Shift>();
    const auto low = _mm_clmulepi64_si128(state, coeff, 0x00);
    const auto high = _mm_clmulepi64_si128(state, coeff, 0x11);
    return _mm_xor_si128(input, _mm_xor_si128(low, high));
}

#if defined(__AVX2__) && defined(__VPCLMULQDQ__) && defined(__AVX512F__)
using CrcBlock = __m512i;

template<std::size_t Shift>
inline __m512i fold_crc16(__m512i state, __m512i input) noexcept {
    const auto coeff = _mm512_broadcast_i32x4(crc16_coeff<Shift>());
    const auto low = _mm512_clmulepi64_epi128(state, coeff, 0x00);
    const auto high = _mm512_clmulepi64_epi128(state, coeff, 0x11);
    return _mm512_ternarylogic_epi64(input, low, high, 0x96); // Three-way XOR.
}

// The four 128-bit lanes represent consecutive 16-byte chunks. Advance
// them by 48, 32, 16 and 0 bytes respectively, then XOR the remainders.
inline __m128i collapse_crc16(__m512i state) noexcept {
    auto coeff = _mm512_zextsi128_si512(crc16_coeff<384>());
    coeff = _mm512_inserti32x4(coeff, crc16_coeff<256>(), 1);
    coeff = _mm512_inserti32x4(coeff, crc16_coeff<128>(), 2);
    const auto low = _mm512_clmulepi64_epi128(state, coeff, 0x00);
    const auto high = _mm512_clmulepi64_epi128(state, coeff, 0x11);
    const auto merged = _mm512_mask_mov_epi64(_mm512_xor_si512(low, high), 0xC0, state);
    const auto half = _mm256_xor_si256(_mm512_castsi512_si256(merged), _mm512_extracti64x4_epi64(merged, 1));
    return _mm_xor_si128(_mm256_castsi256_si128(half), _mm256_extracti128_si256(half, 1));
}

#elif defined(__AVX2__) && defined(__VPCLMULQDQ__)
using CrcBlock = __m256i;

template<std::size_t Shift>
inline __m256i fold_crc16(__m256i state, __m256i input) noexcept {
    const auto coeff = _mm256_broadcastsi128_si256(crc16_coeff<Shift>());
    const auto low = _mm256_clmulepi64_epi128(state, coeff, 0x00);
    const auto high = _mm256_clmulepi64_epi128(state, coeff, 0x11);
    return _mm256_xor_si256(input, _mm256_xor_si256(low, high));
}

inline __m128i collapse_crc16(__m256i state) noexcept {
    return fold_crc16<128>(_mm256_castsi256_si128(state), _mm256_extracti128_si256(state, 1));
}

#else
using CrcBlock = __m128i;
#endif

inline __m128i collapse_crc16(__m128i state) noexcept {
    return state;
}

template<typename Block>
inline Block load_crc16_wide(const std::uint8_t* ptr) noexcept {
    Block block;
    std::memcpy(&block, ptr, sizeof(block));
    return block;
}

template<typename Block>
inline __m128i fold_crc16_blocks(const std::uint8_t*& ptr, std::size_t& len) noexcept {
    constexpr std::size_t bytes = sizeof(Block);
    constexpr std::size_t bits = bytes * 8;
    static_assert(bytes <= 64);
    // The caller has at least one whole vector. Interleave four independent
    // chains when possible and align their remainders once at the end.
    auto a = load_crc16_wide<Block>(ptr) ^ Block{header::CrcInitial};
    if (len >= 4 * bytes) {
        auto b = load_crc16_wide<Block>(ptr + bytes);
        auto c = load_crc16_wide<Block>(ptr + 2 * bytes);
        auto d = load_crc16_wide<Block>(ptr + 3 * bytes);
        ptr += 4 * bytes;
        len -= 4 * bytes;
        while (len >= 4 * bytes) {
            a = fold_crc16<4 * bits>(a, load_crc16_wide<Block>(ptr));
            b = fold_crc16<4 * bits>(b, load_crc16_wide<Block>(ptr + bytes));
            c = fold_crc16<4 * bits>(c, load_crc16_wide<Block>(ptr + 2 * bytes));
            d = fold_crc16<4 * bits>(d, load_crc16_wide<Block>(ptr + 3 * bytes));
            ptr += 4 * bytes;
            len -= 4 * bytes;
        }
        a = fold_crc16<3 * bits>(a, d) ^ fold_crc16<2 * bits>(b, {}) ^ fold_crc16<bits>(c, {});
    } else {
        ptr += bytes;
        len -= bytes;
    }
    while (len >= bytes) {
        a = fold_crc16<bits>(a, load_crc16_wide<Block>(ptr));
        ptr += bytes;
        len -= bytes;
    }
    return collapse_crc16(a);
}

#if defined(__SSSE3__)
// Append 1..15 bytes without reading outside the span. The overlapping
// load ends exactly at the payload end. Replace its old prefix with the
// unshifted remainder and fold the displaced bytes into that final block.
inline __m128i fold_crc16_tail(__m128i state, const std::uint8_t* end, std::size_t len) noexcept {
    alignas(16) static constexpr std::uint8_t shuffle[] = {
        128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128,
        0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15,
        128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128, 128
    };
    const auto left = load_crc16_block(shuffle + len);
    const auto right = load_crc16_block(shuffle + 16 + len);
    const auto suffix = _mm_and_si128(load_crc16_block(end - 16), _mm_cmpgt_epi8(_mm_setzero_si128(), right));
    return fold_crc16<128>(_mm_shuffle_epi8(state, left), _mm_or_si128(_mm_shuffle_epi8(state, right), suffix));
}
#endif

// Three carry-less products reduce the final 128 bits to 16 bits.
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

#if !(defined(__AVX2__) && defined(__VPCLMULQDQ__))
// Runtime-dispatched 256-bit VPCLMULQDQ path for portable x86_64 binaries (-mpclmul -msse4.2).
[[gnu::noinline]] __attribute__((target("avx2,vpclmulqdq")))
__m128i fold_crc16_blocks_vpclmul256(const std::uint8_t*& ptr, std::size_t& len) noexcept {
    constexpr std::int64_t k1024_hi = static_cast<std::int64_t>(__builtin_bitreverse64(crc16_pow(1024 - 1)));
    constexpr std::int64_t k1024_lo = static_cast<std::int64_t>(__builtin_bitreverse64(crc16_pow(1024 + 63)));
    constexpr std::int64_t k768_hi  = static_cast<std::int64_t>(__builtin_bitreverse64(crc16_pow(768 - 1)));
    constexpr std::int64_t k768_lo  = static_cast<std::int64_t>(__builtin_bitreverse64(crc16_pow(768 + 63)));
    constexpr std::int64_t k512_hi  = static_cast<std::int64_t>(__builtin_bitreverse64(crc16_pow(512 - 1)));
    constexpr std::int64_t k512_lo  = static_cast<std::int64_t>(__builtin_bitreverse64(crc16_pow(512 + 63)));
    constexpr std::int64_t k256_hi  = static_cast<std::int64_t>(__builtin_bitreverse64(crc16_pow(256 - 1)));
    constexpr std::int64_t k256_lo  = static_cast<std::int64_t>(__builtin_bitreverse64(crc16_pow(256 + 63)));
    constexpr std::int64_t k128_hi  = static_cast<std::int64_t>(__builtin_bitreverse64(crc16_pow(128 - 1)));
    constexpr std::int64_t k128_lo  = static_cast<std::int64_t>(__builtin_bitreverse64(crc16_pow(128 + 63)));

    const __m256i c1024 = _mm256_broadcastsi128_si256(_mm_set_epi64x(k1024_hi, k1024_lo));
    const __m256i c768  = _mm256_broadcastsi128_si256(_mm_set_epi64x(k768_hi, k768_lo));
    const __m256i c512  = _mm256_broadcastsi128_si256(_mm_set_epi64x(k512_hi, k512_lo));
    const __m256i c256  = _mm256_broadcastsi128_si256(_mm_set_epi64x(k256_hi, k256_lo));

    #define FOLD256_VPCLMUL(st_, in_, coeff_) \
        _mm256_xor_si256((in_), _mm256_xor_si256( \
            _mm256_clmulepi64_epi128((st_), (coeff_), 0x00), \
            _mm256_clmulepi64_epi128((st_), (coeff_), 0x11)))

    __m256i a = _mm256_xor_si256(
        _mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr)),
        _mm256_zextsi128_si256(_mm_cvtsi32_si128(header::CrcInitial)));
    __m256i b = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr + 32));
    __m256i c = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr + 64));
    __m256i d = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr + 96));
    ptr += 128;
    len -= 128;
    while (len >= 128) {
        a = FOLD256_VPCLMUL(a, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr)), c1024);
        b = FOLD256_VPCLMUL(b, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr + 32)), c1024);
        c = FOLD256_VPCLMUL(c, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr + 64)), c1024);
        d = FOLD256_VPCLMUL(d, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr + 96)), c1024);
        ptr += 128;
        len -= 128;
    }
    const __m256i zero = _mm256_setzero_si256();
    a = _mm256_xor_si256(
        FOLD256_VPCLMUL(a, d, c768),
        _mm256_xor_si256(FOLD256_VPCLMUL(b, zero, c512), FOLD256_VPCLMUL(c, zero, c256)));
    while (len >= 32) {
        a = FOLD256_VPCLMUL(a, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr)), c256);
        ptr += 32;
        len -= 32;
    }
    #undef FOLD256_VPCLMUL

    const __m128i lo128 = _mm256_castsi256_si128(a);
    const __m128i hi128 = _mm256_extracti128_si256(a, 1);
    const __m128i c128 = _mm_set_epi64x(k128_hi, k128_lo);
    return _mm_xor_si128(hi128, _mm_xor_si128(
        _mm_clmulepi64_si128(lo128, c128, 0x00),
        _mm_clmulepi64_si128(lo128, c128, 0x11)));
}
#endif

} // namespace

std::uint16_t crc16_fold_x86_64(std::span<const std::uint8_t> payload) noexcept {
    const auto* ptr = payload.data();
    auto len = payload.size();
    if (len == 16) {
        const auto seed = _mm_cvtsi32_si128(header::CrcInitial);
        return reduce_crc16_x86_64(_mm_xor_si128(load_crc16_block(ptr), seed));
    }
    __m128i state;
    if (len >= 64) {
        // A newly encoded frame can span several narrow stores. Prefer
        // 128-bit loads for short inputs to reduce store forwarding stalls.
        if (len < 192) {
            state = fold_crc16_blocks<__m128i>(ptr, len);
        } else {
#if !(defined(__AVX2__) && defined(__VPCLMULQDQ__))
            static const bool has_vpclmul = []() noexcept -> bool {
                __builtin_cpu_init();
                return __builtin_cpu_supports("avx2") && __builtin_cpu_supports("vpclmulqdq");
            }();
            if (has_vpclmul) {
                state = fold_crc16_blocks_vpclmul256(ptr, len);
            } else {
                state = fold_crc16_blocks<CrcBlock>(ptr, len);
            }
#else
            state = fold_crc16_blocks<CrcBlock>(ptr, len);
#endif
        }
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
#if defined(__SSSE3__)
    if (len) state = fold_crc16_tail(state, ptr + len, len);
    return reduce_crc16_x86_64(state);
#else
    const std::uint16_t crc = reduce_crc16_x86_64(state);
    return len == 0 ? crc : crc16_scalar({ptr, len}, crc);
#endif
}
#endif

} // namespace fsus::wire::detail
#endif
