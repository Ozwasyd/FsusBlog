module;

#if defined(__aarch64__) || defined(__ARM_NEON)
#include <arm_neon.h>
#endif
#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#endif

module fsus.pqc;

import std;
import fsus.types;
import fsus.secure_mem;
import fsus.crypto;
import fsus.drbg;

#if defined(__aarch64__) && (defined(__ARM_FEATURE_CRYPTO) || defined(__ARM_FEATURE_AES))
extern "C" void fsus_polyval_16way_arm64(
    std::uint8_t s_inout[16], const std::uint8_t* hp16_hxp8,
    const std::uint8_t* data, std::size_t n_chunks_256) noexcept;
#endif

namespace fsus::pqc {

namespace {

// =============================================================================
// Hardware-Accelerated 4-Way Karatsuba POLYVAL (RFC 8452 §3)
// P(x) = x^128 + x^127 + x^126 + x^121 + 1 -> Montgomery Q = 0xC200000000000000
// =============================================================================
#if defined(__aarch64__) && (defined(__ARM_FEATURE_CRYPTO) || defined(__ARM_FEATURE_AES))

inline uint8x16_t polyval_reduce_neon(uint64x2_t vlo, uint64x2_t vmid_raw, uint64x2_t vhi) noexcept {
    // 100% pure-NEON Montgomery reduction mod x^128 + x^127 + x^126 + x^121 + 1 (ZERO SIMD<->GPR bounces!)
    const uint64x2_t zero = vdupq_n_u64(0);
    const poly64x2_t kq = vreinterpretq_p64_u64(vdupq_n_u64(0xC200000000000000ULL));
    const uint64x2_t vmid = veorq_u64(vmid_raw, veorq_u64(vlo, vhi));

    // low128 = [c1, c0], high128 = [c3, c2]
    uint64x2_t l128 = veorq_u64(vlo, vextq_u64(zero, vmid, 1));
    uint64x2_t h128 = veorq_u64(vhi, vextq_u64(vmid, zero, 1));

    // Step 1: reduce c0 (lane 0 of l128)
    uint64x2_t t1 = vreinterpretq_u64_p128(vmull_p64(
        vgetq_lane_p64(vreinterpretq_p64_u64(l128), 0),
        vgetq_lane_p64(kq, 0)));
    l128 = veorq_u64(vextq_u64(l128, l128, 1), t1); // [c0 ^ t1_hi, c1 ^ t1_lo]

    // Step 2: reduce (c1 ^ t1_lo) (lane 0 of l128)
    uint64x2_t t2 = vreinterpretq_u64_p128(vmull_p64(
        vgetq_lane_p64(vreinterpretq_p64_u64(l128), 0),
        vgetq_lane_p64(kq, 0)));
    uint64x2_t l2 = veorq_u64(vextq_u64(l128, l128, 1), t2);
    return vreinterpretq_u8_u64(veorq_u64(h128, l2));
}

inline uint8x16_t polyval_mul_neon(uint8x16_t a, uint8x16_t b) noexcept {
    const uint64x2_t ua = vreinterpretq_u64_u8(a);
    const uint64x2_t ub = vreinterpretq_u64_u8(b);
    const poly64x2_t pa = vreinterpretq_p64_u64(ua);
    const poly64x2_t pb = vreinterpretq_p64_u64(ub);
    const uint64x2_t ax = veorq_u64(ua, vextq_u64(ua, ua, 1));
    const uint64x2_t bx = veorq_u64(ub, vextq_u64(ub, ub, 1));
    const uint64x2_t lo  = vreinterpretq_u64_p128(vmull_p64(vgetq_lane_p64(pa, 0), vgetq_lane_p64(pb, 0)));
    const uint64x2_t hi  = vreinterpretq_u64_p128(vmull_high_p64(pa, pb));
    const uint64x2_t mid = vreinterpretq_u64_p128(vmull_p64(
        vgetq_lane_p64(vreinterpretq_p64_u64(ax), 0),
        vgetq_lane_p64(vreinterpretq_p64_u64(bx), 0)));
    return polyval_reduce_neon(lo, mid, hi);
}

#elif (defined(__x86_64__) || defined(_M_X64)) && defined(__PCLMUL__)

inline __m128i polyval_reduce_pclmul(__m128i lo, __m128i mid, __m128i hi) noexcept {
    const __m128i q = _mm_set_epi64x(static_cast<long long>(0xC200000000000000ULL), 0);
    // Combine [lo, mid, hi] -> low128 = [c1, c0], high128 = [c3, c2]
    __m128i l128 = _mm_xor_si128(lo, _mm_slli_si128(mid, 8));
    __m128i h128 = _mm_xor_si128(hi, _mm_srli_si128(mid, 8));
    // Step 1: c0 * Q
    __m128i t1 = _mm_clmulepi64_si128(l128, q, 0x10); // c0 * Q
    __m128i l_sw = _mm_shuffle_epi32(l128, 0x4E);      // [c0, c1]
    l128 = _mm_xor_si128(l_sw, t1);                    // [c0 ^ t1_hi, c1 ^ t1_lo]
    // Step 2: (c1 ^ t1_lo) * Q
    __m128i t2 = _mm_clmulepi64_si128(l128, q, 0x10);
    __m128i l_sw2 = _mm_shuffle_epi32(l128, 0x4E);
    return _mm_xor_si128(h128, _mm_xor_si128(l_sw2, t2));
}

inline __m128i polyval_mul_pclmul(__m128i a, __m128i b) noexcept {
    __m128i lo = _mm_clmulepi64_si128(a, b, 0x00);
    __m128i hi = _mm_clmulepi64_si128(a, b, 0x11);
    __m128i ax = _mm_xor_si128(a, _mm_srli_si128(a, 8));
    __m128i bx = _mm_xor_si128(b, _mm_srli_si128(b, 8));
    __m128i mid = _mm_xor_si128(_mm_clmulepi64_si128(ax, bx, 0x00), _mm_xor_si128(lo, hi));
    return polyval_reduce_pclmul(lo, mid, hi);
}

#if defined(__clang__) || defined(__GNUC__)
inline bool polyval_vpclmul_avx512_available() noexcept {
#if defined(__AVX512F__) && defined(__AVX512BW__) && defined(__AVX512VL__) && defined(__VPCLMULQDQ__)
    return true;
#else
    static const bool enabled = []() noexcept -> bool {
        __builtin_cpu_init();
        return __builtin_cpu_supports("avx512f") && __builtin_cpu_supports("avx512bw") &&
               __builtin_cpu_supports("avx512vl") && __builtin_cpu_supports("vpclmulqdq");
    }();
    return enabled;
#endif
}

__attribute__((target("avx512f,avx512bw,avx512vl,vpclmulqdq")))
inline __m512i polyval_cross512(__m512i v) noexcept {
    return _mm512_xor_si512(v, _mm512_shuffle_epi32(v, _MM_PERM_BADC));
}

__attribute__((target("avx512f,avx512bw,avx512vl,vpclmulqdq")))
inline __m128i polyval_collapse512(__m512i v) noexcept {
    const __m256i h = _mm256_xor_si256(_mm512_castsi512_si256(v), _mm512_extracti64x4_epi64(v, 1));
    return _mm_xor_si128(_mm256_castsi256_si128(h), _mm256_extracti128_si256(h, 1));
}

__attribute__((target("avx512f,avx512bw,avx512vl,vpclmulqdq")))
inline __m128i polyval_collapse_reduce_avx512(__m512i lo512, __m512i mid512, __m512i hi512) noexcept {
    const __m128i q = _mm_set_epi64x(static_cast<long long>(0xC200000000000000ULL), 0);
    const __m128i lo  = polyval_collapse512(lo512);
    const __m128i hi  = polyval_collapse512(hi512);
    const __m128i mid = _mm_xor_si128(polyval_collapse512(mid512), _mm_xor_si128(lo, hi));
    __m128i l128 = _mm_xor_si128(lo, _mm_slli_si128(mid, 8));
    const __m128i h128 = _mm_xor_si128(hi, _mm_srli_si128(mid, 8));
    const __m128i t1 = _mm_clmulepi64_si128(l128, q, 0x10);
    l128 = _mm_xor_si128(_mm_shuffle_epi32(l128, 0x4E), t1);
    const __m128i t2 = _mm_clmulepi64_si128(l128, q, 0x10);
    return _mm_xor_si128(h128, _mm_xor_si128(_mm_shuffle_epi32(l128, 0x4E), t2));
}

__attribute__((target("avx512f,avx512bw,avx512vl,vpclmulqdq")))
inline __m512i polyval_mul512_avx512(__m512i a, __m512i b) noexcept {
    const __m512i q = _mm512_set_epi64(
        static_cast<long long>(0xC200000000000000ULL), 0,
        static_cast<long long>(0xC200000000000000ULL), 0,
        static_cast<long long>(0xC200000000000000ULL), 0,
        static_cast<long long>(0xC200000000000000ULL), 0);
    const __m512i lo = _mm512_clmulepi64_epi128(a, b, 0x00);
    const __m512i hi = _mm512_clmulepi64_epi128(a, b, 0x11);
    const __m512i mid_raw = _mm512_clmulepi64_epi128(polyval_cross512(a), polyval_cross512(b), 0x00);
    const __m512i mid = _mm512_xor_si512(mid_raw, _mm512_xor_si512(lo, hi));
    __m512i l128 = _mm512_xor_si512(lo, _mm512_bslli_epi128(mid, 8));
    const __m512i h128 = _mm512_xor_si512(hi, _mm512_bsrli_epi128(mid, 8));
    const __m512i t1 = _mm512_clmulepi64_epi128(l128, q, 0x10);
    l128 = _mm512_xor_si512(_mm512_shuffle_epi32(l128, _MM_PERM_BADC), t1);
    const __m512i t2 = _mm512_clmulepi64_epi128(l128, q, 0x10);
    return _mm512_xor_si512(h128, _mm512_xor_si512(_mm512_shuffle_epi32(l128, _MM_PERM_BADC), t2));
}

[[gnu::noinline]] __attribute__((target("avx512f,avx512bw,avx512vl,vpclmulqdq")))
std::size_t polyval_update_vpclmul_avx512(
    std::uint8_t s_inout[16],
    const std::uint8_t powers_1_to_8[128],
    const std::uint8_t* data,
    std::size_t len) noexcept {
    #define PV512_LOAD_H(EXP) _mm_loadu_si128(reinterpret_cast<const __m128i*>(powers_1_to_8 + ((EXP) - 1) * 16))
    const __m512i h4321 = _mm512_inserti64x4(
        _mm512_castsi256_si512(_mm256_set_m128i(PV512_LOAD_H(3), PV512_LOAD_H(4))),
        _mm256_set_m128i(PV512_LOAD_H(1), PV512_LOAD_H(2)), 1);
    const __m512i h8765 = _mm512_inserti64x4(
        _mm512_castsi256_si512(_mm256_set_m128i(PV512_LOAD_H(7), PV512_LOAD_H(8))),
        _mm256_set_m128i(PV512_LOAD_H(5), PV512_LOAD_H(6)), 1);
    const __m512i h4321x = polyval_cross512(h4321);
    const __m512i h8765x = polyval_cross512(h8765);

    __m128i cur = _mm_loadu_si128(reinterpret_cast<const __m128i*>(s_inout));
    std::size_t off = 0;

    if (len >= 256) {
        const __m512i h8_bc = _mm512_broadcast_i32x4(PV512_LOAD_H(8));
        alignas(64) __m512i hi_h[2];
        alignas(64) __m512i hi_hx[2];
        hi_h[0] = polyval_mul512_avx512(h8_bc, h8765); // (H^16, H^15, H^14, H^13)
        hi_h[1] = polyval_mul512_avx512(h8_bc, h4321); // (H^12, H^11, H^10, H^9)
        hi_hx[0] = polyval_cross512(hi_h[0]);
        hi_hx[1] = polyval_cross512(hi_h[1]);

        while (off + 256 <= len) {
            const std::uint8_t* ptr = data + off;
            const __m512i b3 = _mm512_loadu_si512(ptr + 192);
            const __m512i b2 = _mm512_loadu_si512(ptr + 128);
            const __m512i b1 = _mm512_loadu_si512(ptr +  64);
            const __m512i b0 = _mm512_xor_si512(_mm512_loadu_si512(ptr), _mm512_zextsi128_si512(cur));
            const __m512i lo = _mm512_xor_si512(
                _mm512_xor_si512(_mm512_clmulepi64_epi128(b3, h4321, 0x00), _mm512_clmulepi64_epi128(b2, h8765, 0x00)),
                _mm512_xor_si512(_mm512_clmulepi64_epi128(b1, hi_h[1], 0x00), _mm512_clmulepi64_epi128(b0, hi_h[0], 0x00)));
            const __m512i hi = _mm512_xor_si512(
                _mm512_xor_si512(_mm512_clmulepi64_epi128(b3, h4321, 0x11), _mm512_clmulepi64_epi128(b2, h8765, 0x11)),
                _mm512_xor_si512(_mm512_clmulepi64_epi128(b1, hi_h[1], 0x11), _mm512_clmulepi64_epi128(b0, hi_h[0], 0x11)));
            const __m512i mid = _mm512_xor_si512(
                _mm512_xor_si512(_mm512_clmulepi64_epi128(polyval_cross512(b3), h4321x, 0x00),
                                 _mm512_clmulepi64_epi128(polyval_cross512(b2), h8765x, 0x00)),
                _mm512_xor_si512(_mm512_clmulepi64_epi128(polyval_cross512(b1), hi_hx[1], 0x00),
                                 _mm512_clmulepi64_epi128(polyval_cross512(b0), hi_hx[0], 0x00)));
            cur = polyval_collapse_reduce_avx512(lo, mid, hi);
            off += 256;
        }
        sec::secure_zero(hi_h, sizeof(hi_h));
        sec::secure_zero(hi_hx, sizeof(hi_hx));
    }

    if (off + 128 <= len) {
        const std::uint8_t* ptr = data + off;
        const __m512i b1 = _mm512_loadu_si512(ptr + 64);
        const __m512i b0 = _mm512_xor_si512(_mm512_loadu_si512(ptr), _mm512_zextsi128_si512(cur));
        const __m512i lo  = _mm512_xor_si512(_mm512_clmulepi64_epi128(b1, h4321, 0x00), _mm512_clmulepi64_epi128(b0, h8765, 0x00));
        const __m512i hi  = _mm512_xor_si512(_mm512_clmulepi64_epi128(b1, h4321, 0x11), _mm512_clmulepi64_epi128(b0, h8765, 0x11));
        const __m512i mid = _mm512_xor_si512(_mm512_clmulepi64_epi128(polyval_cross512(b1), h4321x, 0x00),
                                             _mm512_clmulepi64_epi128(polyval_cross512(b0), h8765x, 0x00));
        cur = polyval_collapse_reduce_avx512(lo, mid, hi);
        off += 128;
    }

    if (off + 64 <= len) {
        const __m512i b0 = _mm512_xor_si512(_mm512_loadu_si512(data + off), _mm512_zextsi128_si512(cur));
        const __m512i lo  = _mm512_clmulepi64_epi128(b0, h4321, 0x00);
        const __m512i hi  = _mm512_clmulepi64_epi128(b0, h4321, 0x11);
        const __m512i mid = _mm512_clmulepi64_epi128(polyval_cross512(b0), h4321x, 0x00);
        cur = polyval_collapse_reduce_avx512(lo, mid, hi);
        off += 64;
    }

    #undef PV512_LOAD_H
    _mm_storeu_si128(reinterpret_cast<__m128i*>(s_inout), cur);
    return off;
}

inline bool polyval_vpclmul_avx2_available() noexcept {
#if defined(__AVX2__) && defined(__VPCLMULQDQ__)
    return true;
#else
    static const bool enabled = []() noexcept -> bool {
        __builtin_cpu_init();
        return __builtin_cpu_supports("avx2") && __builtin_cpu_supports("vpclmulqdq");
    }();
    return enabled;
#endif
}

// Runtime-dispatched 256-bit AVX2 + VPCLMULQDQ POLYVAL (16-way >= 256 B, 8-way >= 128 B, 4-way >= 64 B):
// halves CLMUL instruction count vs 128-bit SSE and folds cur LAST to break the loop-carried chain.
__attribute__((target("avx2,vpclmulqdq")))
inline __m256i polyval_cross256(__m256i v) noexcept {
    return _mm256_xor_si256(v, _mm256_shuffle_epi32(v, 0x4E));
}

__attribute__((target("avx2,vpclmulqdq")))
inline __m128i polyval_collapse_reduce_avx2(__m256i lo256, __m256i mid256, __m256i hi256) noexcept {
    const __m128i q = _mm_set_epi64x(static_cast<long long>(0xC200000000000000ULL), 0);
    const __m128i lo  = _mm_xor_si128(_mm256_castsi256_si128(lo256),  _mm256_extracti128_si256(lo256, 1));
    const __m128i hi  = _mm_xor_si128(_mm256_castsi256_si128(hi256),  _mm256_extracti128_si256(hi256, 1));
    const __m128i mr  = _mm_xor_si128(_mm256_castsi256_si128(mid256), _mm256_extracti128_si256(mid256, 1));
    const __m128i mid = _mm_xor_si128(mr, _mm_xor_si128(lo, hi));
    __m128i l128 = _mm_xor_si128(lo, _mm_slli_si128(mid, 8));
    const __m128i h128 = _mm_xor_si128(hi, _mm_srli_si128(mid, 8));
    const __m128i t1 = _mm_clmulepi64_si128(l128, q, 0x10);
    l128 = _mm_xor_si128(_mm_shuffle_epi32(l128, 0x4E), t1);
    const __m128i t2 = _mm_clmulepi64_si128(l128, q, 0x10);
    return _mm_xor_si128(h128, _mm_xor_si128(_mm_shuffle_epi32(l128, 0x4E), t2));
}

__attribute__((target("avx2,vpclmulqdq")))
inline __m256i polyval_mul256_avx2(__m256i a, __m256i b) noexcept {
    const __m256i q = _mm256_set_epi64x(
        static_cast<long long>(0xC200000000000000ULL), 0,
        static_cast<long long>(0xC200000000000000ULL), 0);
    const __m256i lo = _mm256_clmulepi64_epi128(a, b, 0x00);
    const __m256i hi = _mm256_clmulepi64_epi128(a, b, 0x11);
    const __m256i mid_raw = _mm256_clmulepi64_epi128(polyval_cross256(a), polyval_cross256(b), 0x00);
    const __m256i mid = _mm256_xor_si256(mid_raw, _mm256_xor_si256(lo, hi));
    __m256i l128 = _mm256_xor_si256(lo, _mm256_bslli_epi128(mid, 8));
    const __m256i h128 = _mm256_xor_si256(hi, _mm256_bsrli_epi128(mid, 8));
    const __m256i t1 = _mm256_clmulepi64_epi128(l128, q, 0x10);
    l128 = _mm256_xor_si256(_mm256_shuffle_epi32(l128, 0x4E), t1);
    const __m256i t2 = _mm256_clmulepi64_epi128(l128, q, 0x10);
    return _mm256_xor_si256(h128, _mm256_xor_si256(_mm256_shuffle_epi32(l128, 0x4E), t2));
}

[[gnu::noinline]] __attribute__((target("avx2,vpclmulqdq")))
std::size_t polyval_update_vpclmul_avx2(
    std::uint8_t s_inout[16],
    const std::uint8_t powers_1_to_8[128],
    const std::uint8_t* data,
    std::size_t len) noexcept {
    #define PV_LOAD_H(EXP) _mm_loadu_si128(reinterpret_cast<const __m128i*>(powers_1_to_8 + ((EXP) - 1) * 16))
    // lane0 = higher power (earlier block), lane1 = lower power (later block)
    const __m256i h87  = _mm256_set_m128i(PV_LOAD_H(7), PV_LOAD_H(8));
    const __m256i h65  = _mm256_set_m128i(PV_LOAD_H(5), PV_LOAD_H(6));
    const __m256i h43  = _mm256_set_m128i(PV_LOAD_H(3), PV_LOAD_H(4));
    const __m256i h21  = _mm256_set_m128i(PV_LOAD_H(1), PV_LOAD_H(2));
    const __m256i h87x = polyval_cross256(h87);
    const __m256i h65x = polyval_cross256(h65);
    const __m256i h43x = polyval_cross256(h43);
    const __m256i h21x = polyval_cross256(h21);

    __m128i cur = _mm_loadu_si128(reinterpret_cast<const __m128i*>(s_inout));
    std::size_t off = 0;

    #define PV_ACC_PAIR(BV, HP_V, HX_V)                                            \
        do {                                                                        \
            const __m256i bv_ = (BV);                                               \
            lo  = _mm256_xor_si256(lo,  _mm256_clmulepi64_epi128(bv_, (HP_V), 0x00)); \
            hi  = _mm256_xor_si256(hi,  _mm256_clmulepi64_epi128(bv_, (HP_V), 0x11)); \
            mid = _mm256_xor_si256(mid, _mm256_clmulepi64_epi128(polyval_cross256(bv_), (HX_V), 0x00)); \
        } while (0)

    if (len >= 256) {
        // Lazy H^9..H^16 derivation via 4 parallel 256-bit POLYVAL products; scrubbed before return!
        const __m256i h8_dup = _mm256_broadcastsi128_si256(PV_LOAD_H(8));
        alignas(32) __m256i hi_h[4];
        alignas(32) __m256i hi_hx[4];
        hi_h[0]  = polyval_mul256_avx2(h8_dup, h87); // (H^16, H^15)
        hi_h[1]  = polyval_mul256_avx2(h8_dup, h65); // (H^14, H^13)
        hi_h[2]  = polyval_mul256_avx2(h8_dup, h43); // (H^12, H^11)
        hi_h[3]  = polyval_mul256_avx2(h8_dup, h21); // (H^10, H^9)
        for (int i = 0; i < 4; ++i) hi_hx[i] = polyval_cross256(hi_h[i]);

        while (off + 256 <= len) {
            const std::uint8_t* ptr = data + off;
            const __m256i b7 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr + 224));
            __m256i lo  = _mm256_clmulepi64_epi128(b7, h21, 0x00);
            __m256i hi  = _mm256_clmulepi64_epi128(b7, h21, 0x11);
            __m256i mid = _mm256_clmulepi64_epi128(polyval_cross256(b7), h21x, 0x00);

            PV_ACC_PAIR(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr + 192)), h43,     h43x);
            PV_ACC_PAIR(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr + 160)), h65,     h65x);
            PV_ACC_PAIR(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr + 128)), h87,     h87x);
            PV_ACC_PAIR(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr +  96)), hi_h[3], hi_hx[3]);
            PV_ACC_PAIR(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr +  64)), hi_h[2], hi_hx[2]);
            PV_ACC_PAIR(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr +  32)), hi_h[1], hi_hx[1]);
            PV_ACC_PAIR(_mm256_xor_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr + 0)),
                                         _mm256_zextsi128_si256(cur)),
                        hi_h[0], hi_hx[0]);
            cur = polyval_collapse_reduce_avx2(lo, mid, hi);
            off += 256;
        }
        sec::secure_zero(hi_h, sizeof(hi_h));
        sec::secure_zero(hi_hx, sizeof(hi_hx));
    }

    while (off + 128 <= len) {
        const std::uint8_t* ptr = data + off;
        const __m256i b3 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr + 96));
        __m256i lo  = _mm256_clmulepi64_epi128(b3, h21, 0x00);
        __m256i hi  = _mm256_clmulepi64_epi128(b3, h21, 0x11);
        __m256i mid = _mm256_clmulepi64_epi128(polyval_cross256(b3), h21x, 0x00);

        PV_ACC_PAIR(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr + 64)), h43, h43x);
        PV_ACC_PAIR(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr + 32)), h65, h65x);
        PV_ACC_PAIR(_mm256_xor_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr + 0)),
                                     _mm256_zextsi128_si256(cur)),
                    h87, h87x);

        cur = polyval_collapse_reduce_avx2(lo, mid, hi);
        off += 128;
    }

    if (off + 64 <= len) {
        const std::uint8_t* ptr = data + off;
        const __m256i b1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr + 32));
        __m256i lo  = _mm256_clmulepi64_epi128(b1, h21, 0x00);
        __m256i hi  = _mm256_clmulepi64_epi128(b1, h21, 0x11);
        __m256i mid = _mm256_clmulepi64_epi128(polyval_cross256(b1), h21x, 0x00);

        PV_ACC_PAIR(_mm256_xor_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr + 0)),
                                     _mm256_zextsi128_si256(cur)),
                    h43, h43x);

        cur = polyval_collapse_reduce_avx2(lo, mid, hi);
        off += 64;
    }

    #undef PV_ACC_PAIR
    #undef PV_LOAD_H

    _mm_storeu_si128(reinterpret_cast<__m128i*>(s_inout), cur);
    return off;
}
#endif

#else

void polyval_mul_scalar(std::uint8_t s[16], const std::uint8_t h[16]) noexcept {
    // RFC 8452 section 3. POLYVAL uses little-endian coefficients.
    using crypto::detail::clmul64_soft;
    using crypto::detail::Polynomial128;
    const auto a0 = read_u64_le(s), a1 = read_u64_le(s + 8);
    const auto b0 = read_u64_le(h), b1 = read_u64_le(h + 8);
    const auto a = clmul64_soft(a0, b0);
    const auto b = clmul64_soft(a1, b1);
    const auto mid = clmul64_soft(a0 ^ a1, b0 ^ b1) ^ a ^ b;
    const auto lo = a ^ (mid << 64);
    const auto hi = b ^ (mid >> 64);

    // Two Montgomery steps divide by x^128 in the field. The fixed
    // multiplier 0xc200000000000000 is x^63 + x^62 + x^57.
    const auto fold = [](std::uint64_t v) {
        const auto wide = static_cast<Polynomial128>(v);
        return (wide << 63) ^ (wide << 62) ^ (wide << 57);
    };
    const auto c0 = static_cast<std::uint64_t>(lo);
    const auto step = fold(c0);
    const auto c1 = static_cast<std::uint64_t>((lo >> 64) ^ step);
    const auto result = hi ^ c0 ^ (step >> 64) ^ fold(c1) ^ (static_cast<Polynomial128>(c1) << 64);
    write_u64_le(s, static_cast<std::uint64_t>(result));
    write_u64_le(s + 8, static_cast<std::uint64_t>(result >> 64));
}

#endif

// Lazy 8/16-way batched POLYVAL state (skips power precompute on short messages < 128 B!)
struct PolyvalState {
    alignas(16) std::array<std::uint8_t, 16> s{};
#if defined(__aarch64__) && (defined(__ARM_FEATURE_CRYPTO) || defined(__ARM_FEATURE_AES))
    // [0..255] = H^1..H^16, [256..383] = packed Karatsuba Hxp[0..7] ({H^(2p+1)x, H^(2p+2)x})
    alignas(16) std::array<std::uint8_t, 384> powers{};
    bool powers16_ready = false;
#else
    // The stitched implementation consumes one contiguous 128-byte span.
    alignas(16) std::array<std::uint8_t, 128> powers{};
#endif
    bool powers_ready = false;

    std::uint8_t* power(unsigned exponent) noexcept {
        return powers.data() + 16 * (exponent - 1);
    }

    void init(std::span<const std::uint8_t, 16> key) noexcept {
        s.fill(0);
        std::memcpy(power(1), key.data(), 16);
        powers_ready = false;
#if defined(__aarch64__) && (defined(__ARM_FEATURE_CRYPTO) || defined(__ARM_FEATURE_AES))
        powers16_ready = false;
#endif
    }

    bool ensure_powers8() noexcept {
        if (powers_ready) return true;
#if defined(__aarch64__) && (defined(__ARM_FEATURE_CRYPTO) || defined(__ARM_FEATURE_AES))
        uint8x16_t h1 = vld1q_u8(power(1));
        uint8x16_t h2 = polyval_mul_neon(h1, h1);
        uint8x16_t h3 = polyval_mul_neon(h2, h1);
        uint8x16_t h4 = polyval_mul_neon(h2, h2);
        uint8x16_t h5 = polyval_mul_neon(h4, h1);
        uint8x16_t h6 = polyval_mul_neon(h4, h2);
        uint8x16_t h7 = polyval_mul_neon(h4, h3);
        uint8x16_t h8 = polyval_mul_neon(h4, h4);
        vst1q_u8(power(2), h2);
        vst1q_u8(power(3), h3);
        vst1q_u8(power(4), h4);
        vst1q_u8(power(5), h5);
        vst1q_u8(power(6), h6);
        vst1q_u8(power(7), h7);
        vst1q_u8(power(8), h8);
        auto pack_hxp = [](uint8x16_t a, uint8x16_t b, std::uint8_t* dst) noexcept {
            const uint64x2_t ua = vreinterpretq_u64_u8(a);
            const uint64x2_t ub = vreinterpretq_u64_u8(b);
            vst1q_u64(reinterpret_cast<std::uint64_t*>(dst), veorq_u64(vuzp1q_u64(ua, ub), vuzp2q_u64(ua, ub)));
        };
        pack_hxp(h1, h2, powers.data() + 256);
        pack_hxp(h3, h4, powers.data() + 272);
        pack_hxp(h5, h6, powers.data() + 288);
        pack_hxp(h7, h8, powers.data() + 304);
#elif (defined(__x86_64__) || defined(_M_X64)) && defined(__PCLMUL__)
        __m128i h1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(power(1)));
        __m128i h2 = polyval_mul_pclmul(h1, h1);
        __m128i h3 = polyval_mul_pclmul(h2, h1);
        __m128i h4 = polyval_mul_pclmul(h2, h2);
        __m128i h5 = polyval_mul_pclmul(h4, h1);
        __m128i h6 = polyval_mul_pclmul(h4, h2);
        __m128i h7 = polyval_mul_pclmul(h4, h3);
        __m128i h8 = polyval_mul_pclmul(h4, h4);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(power(2)), h2);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(power(3)), h3);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(power(4)), h4);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(power(5)), h5);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(power(6)), h6);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(power(7)), h7);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(power(8)), h8);
#else
        // The serial reduction only consumes H. Skip the stitched
        // operation and the seven unused powers when it is unavailable.
        return false;
#endif
        powers_ready = true;
        return true;
    }

#if defined(__aarch64__) && (defined(__ARM_FEATURE_CRYPTO) || defined(__ARM_FEATURE_AES))
    bool ensure_powers16() noexcept {
        if (powers16_ready) return true;
        if (!ensure_powers8()) return false;
        const uint8x16_t h8 = vld1q_u8(power(8));
        auto pack_hxp = [](uint8x16_t a, uint8x16_t b, std::uint8_t* dst) noexcept {
            const uint64x2_t ua = vreinterpretq_u64_u8(a);
            const uint64x2_t ub = vreinterpretq_u64_u8(b);
            vst1q_u64(reinterpret_cast<std::uint64_t*>(dst), veorq_u64(vuzp1q_u64(ua, ub), vuzp2q_u64(ua, ub)));
        };
        for (unsigned k = 0; k < 8; k += 2) {
            const uint8x16_t ha = polyval_mul_neon(vld1q_u8(power(k + 1)), h8);
            const uint8x16_t hb = polyval_mul_neon(vld1q_u8(power(k + 2)), h8);
            vst1q_u8(power(k + 9), ha);
            vst1q_u8(power(k + 10), hb);
            pack_hxp(ha, hb, powers.data() + 320 + (k / 2) * 16);
        }
        powers16_ready = true;
        return true;
    }
#endif

    void update_block(const std::uint8_t blk[16]) noexcept {
#if defined(__aarch64__) && (defined(__ARM_FEATURE_CRYPTO) || defined(__ARM_FEATURE_AES))
        uint8x16_t cur = veorq_u8(vld1q_u8(s.data()), vld1q_u8(blk));
        vst1q_u8(s.data(), polyval_mul_neon(cur, vld1q_u8(power(1))));
#elif (defined(__x86_64__) || defined(_M_X64)) && defined(__PCLMUL__)
        __m128i cur = _mm_xor_si128(
            _mm_loadu_si128(reinterpret_cast<const __m128i*>(s.data())),
            _mm_loadu_si128(reinterpret_cast<const __m128i*>(blk)));
        _mm_storeu_si128(
            reinterpret_cast<__m128i*>(s.data()),
            polyval_mul_pclmul(cur, _mm_loadu_si128(reinterpret_cast<const __m128i*>(power(1)))));
#else
        for (int i = 0; i < 16; ++i) s[i] ^= blk[i];
        polyval_mul_scalar(s.data(), power(1));
#endif
    }

    void update_padded(std::span<const std::uint8_t> data) noexcept {
        std::size_t off = 0;
#if defined(__aarch64__) && (defined(__ARM_FEATURE_CRYPTO) || defined(__ARM_FEATURE_AES))
        if (data.size() >= 256) {
            ensure_powers16();
            const std::size_t n256 = data.size() >> 8;
            fsus_polyval_16way_arm64(s.data(), powers.data(), data.data(), n256);
            off = n256 << 8;
        }
        if (data.size() - off >= 64 && (powers_ready || data.size() >= 128)) {
            ensure_powers8();
            auto pv_xor3 = [](uint64x2_t a, uint64x2_t b, uint64x2_t c) noexcept -> uint64x2_t {
#if defined(__ARM_FEATURE_SHA3)
                return veor3q_u64(a, b, c);
#else
                return veorq_u64(a, veorq_u64(b, c));
#endif
            };
            uint8x16_t cur = vld1q_u8(s.data());
            poly64x2_t ph[8];
            for (int k = 0; k < 8; ++k) {
                ph[k] = vreinterpretq_p64_u64(vld1q_u64(reinterpret_cast<const std::uint64_t*>(power(8 - k))));
            }
            poly64x2_t hxp[4];
            for (int p = 0; p < 4; ++p) {
                const uint64x2_t a = vreinterpretq_u64_p64(ph[2 * p]);
                const uint64x2_t b = vreinterpretq_u64_p64(ph[2 * p + 1]);
                hxp[p] = vreinterpretq_p64_u64(veorq_u64(vuzp1q_u64(a, b), vuzp2q_u64(a, b)));
            }
            auto pv_pair = [](uint64x2_t u0, uint64x2_t u1, poly64x2_t ph0, poly64x2_t ph1, poly64x2_t hx01,
                              uint64x2_t& lo_o, uint64x2_t& hi_o, uint64x2_t& mid_o) noexcept {
                const poly64x2_t p0 = vreinterpretq_p64_u64(u0);
                const poly64x2_t p1 = vreinterpretq_p64_u64(u1);
                const uint64x2_t x01 = veorq_u64(vuzp1q_u64(u0, u1), vuzp2q_u64(u0, u1));
                const poly64x2_t px01 = vreinterpretq_p64_u64(x01);
                lo_o  = veorq_u64(
                    vreinterpretq_u64_p128(vmull_p64(vgetq_lane_p64(p0, 0), vgetq_lane_p64(ph0, 0))),
                    vreinterpretq_u64_p128(vmull_p64(vgetq_lane_p64(p1, 0), vgetq_lane_p64(ph1, 0))));
                hi_o  = veorq_u64(
                    vreinterpretq_u64_p128(vmull_high_p64(p0, ph0)),
                    vreinterpretq_u64_p128(vmull_high_p64(p1, ph1)));
                mid_o = veorq_u64(
                    vreinterpretq_u64_p128(vmull_p64(vgetq_lane_p64(px01, 0), vgetq_lane_p64(hx01, 0))),
                    vreinterpretq_u64_p128(vmull_high_p64(px01, hx01)));
            };
            while (off + 128 <= data.size()) {
                const std::uint8_t* ptr = data.data() + off;
                uint64x2_t lo0, hi0, mid0, lo1, hi1, mid1, tlo, thi, tmid;
                pv_pair(vreinterpretq_u64_u8(vld1q_u8(ptr + 96)), vreinterpretq_u64_u8(vld1q_u8(ptr + 112)),
                        ph[6], ph[7], hxp[3], lo0, hi0, mid0);
                pv_pair(vreinterpretq_u64_u8(vld1q_u8(ptr + 64)), vreinterpretq_u64_u8(vld1q_u8(ptr + 80)),
                        ph[4], ph[5], hxp[2], lo1, hi1, mid1);
                pv_pair(vreinterpretq_u64_u8(vld1q_u8(ptr + 32)), vreinterpretq_u64_u8(vld1q_u8(ptr + 48)),
                        ph[2], ph[3], hxp[1], tlo, thi, tmid);
                lo0 = veorq_u64(lo0, tlo); hi0 = veorq_u64(hi0, thi); mid0 = veorq_u64(mid0, tmid);
                pv_pair(vreinterpretq_u64_u8(veorq_u8(cur, vld1q_u8(ptr + 0))),
                        vreinterpretq_u64_u8(vld1q_u8(ptr + 16)),
                        ph[0], ph[1], hxp[0], tlo, thi, tmid);
                lo0  = pv_xor3(lo0,  lo1,  tlo);
                hi0  = pv_xor3(hi0,  hi1,  thi);
                mid0 = pv_xor3(mid0, mid1, tmid);
                cur = polyval_reduce_neon(lo0, mid0, hi0);
                off += 128;
            }
            if (off + 64 <= data.size()) {
                const std::uint8_t* ptr = data.data() + off;
                uint64x2_t lo0, hi0, mid0, lo1, hi1, mid1;
                pv_pair(vreinterpretq_u64_u8(vld1q_u8(ptr + 32)), vreinterpretq_u64_u8(vld1q_u8(ptr + 48)),
                        ph[6], ph[7], hxp[3], lo0, hi0, mid0);
                pv_pair(vreinterpretq_u64_u8(veorq_u8(cur, vld1q_u8(ptr + 0))),
                        vreinterpretq_u64_u8(vld1q_u8(ptr + 16)),
                        ph[4], ph[5], hxp[2], lo1, hi1, mid1);
                cur = polyval_reduce_neon(veorq_u64(lo0, lo1), veorq_u64(mid0, mid1), veorq_u64(hi0, hi1));
                off += 64;
            }
            vst1q_u8(s.data(), cur);
        }
#elif (defined(__x86_64__) || defined(_M_X64)) && defined(__PCLMUL__)
        if (data.size() >= 128) {
            ensure_powers8();
#if defined(__clang__) || defined(__GNUC__)
            if (polyval_vpclmul_avx512_available()) {
                off = polyval_update_vpclmul_avx512(s.data(), powers.data(), data.data(), data.size());
            } else if (polyval_vpclmul_avx2_available()) {
                off = polyval_update_vpclmul_avx2(s.data(), powers.data(), data.data(), data.size());
            } else
#endif
            {
            __m128i cur = _mm_loadu_si128(reinterpret_cast<const __m128i*>(s.data()));
            __m128i hv[8], hxv[8];
            for (int k = 0; k < 8; ++k) {
                hv[k] = _mm_loadu_si128(reinterpret_cast<const __m128i*>(power(8 - k)));
                hxv[k] = _mm_xor_si128(hv[k], _mm_srli_si128(hv[k], 8));
            }
            while (off + 128 <= data.size()) {
                // Break loop-carried dependency on `cur`: accumulate blocks 7..1 first, fold (cur ^ blk0) * H^8 last!
                const __m128i x7 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(data.data() + off + 112));
                __m128i lo  = _mm_clmulepi64_si128(x7, hv[7], 0x00);
                __m128i hi  = _mm_clmulepi64_si128(x7, hv[7], 0x11);
                __m128i mid = _mm_clmulepi64_si128(_mm_xor_si128(x7, _mm_srli_si128(x7, 8)), hxv[7], 0x00);
                for (int k = 6; k >= 1; --k) {
                    const __m128i xk = _mm_loadu_si128(reinterpret_cast<const __m128i*>(data.data() + off + k * 16));
                    lo  = _mm_xor_si128(lo,  _mm_clmulepi64_si128(xk, hv[k], 0x00));
                    hi  = _mm_xor_si128(hi,  _mm_clmulepi64_si128(xk, hv[k], 0x11));
                    mid = _mm_xor_si128(mid, _mm_clmulepi64_si128(_mm_xor_si128(xk, _mm_srli_si128(xk, 8)), hxv[k], 0x00));
                }
                const __m128i x0 = _mm_xor_si128(cur, _mm_loadu_si128(reinterpret_cast<const __m128i*>(data.data() + off)));
                lo  = _mm_xor_si128(lo,  _mm_clmulepi64_si128(x0, hv[0], 0x00));
                hi  = _mm_xor_si128(hi,  _mm_clmulepi64_si128(x0, hv[0], 0x11));
                mid = _mm_xor_si128(mid, _mm_clmulepi64_si128(_mm_xor_si128(x0, _mm_srli_si128(x0, 8)), hxv[0], 0x00));
                mid = _mm_xor_si128(mid, _mm_xor_si128(lo, hi));
                cur = polyval_reduce_pclmul(lo, mid, hi);
                off += 128;
            }
            if (off + 64 <= data.size()) {
                __m128i x0 = _mm_xor_si128(cur, _mm_loadu_si128(reinterpret_cast<const __m128i*>(data.data() + off)));
                __m128i lo  = _mm_clmulepi64_si128(x0, hv[4], 0x00);
                __m128i hi  = _mm_clmulepi64_si128(x0, hv[4], 0x11);
                __m128i mid = _mm_clmulepi64_si128(_mm_xor_si128(x0, _mm_srli_si128(x0, 8)), hxv[4], 0x00);
                for (int k = 1; k < 4; ++k) {
                    __m128i xk = _mm_loadu_si128(reinterpret_cast<const __m128i*>(data.data() + off + k * 16));
                    lo  = _mm_xor_si128(lo,  _mm_clmulepi64_si128(xk, hv[4 + k], 0x00));
                    hi  = _mm_xor_si128(hi,  _mm_clmulepi64_si128(xk, hv[4 + k], 0x11));
                    mid = _mm_xor_si128(mid, _mm_clmulepi64_si128(_mm_xor_si128(xk, _mm_srli_si128(xk, 8)), hxv[4 + k], 0x00));
                }
                mid = _mm_xor_si128(mid, _mm_xor_si128(lo, hi));
                cur = polyval_reduce_pclmul(lo, mid, hi);
                off += 64;
            }
            _mm_storeu_si128(reinterpret_cast<__m128i*>(s.data()), cur);
            }
        }
#endif
        while (off + 16 <= data.size()) {
            update_block(data.data() + off);
            off += 16;
        }
        if (off < data.size()) {
            std::array<std::uint8_t, 16> tail{};
            std::memcpy(tail.data(), data.data() + off, data.size() - off);
            update_block(tail.data());
            sec::secure_zero(tail);
        }
    }

    void wipe() noexcept {
        sec::secure_zero(s);
        sec::secure_zero(powers);
        powers_ready = false;
    }
};

// Pipelined 6-way RFC 8452 §4 subkey derivation (single 6-block hardware AES burst!)
void derive_siv_subkeys(
    const crypto::AesGcmContext& kgen,
    std::span<const std::uint8_t, 12> nonce,
    sec::SecretBytes<16>& out_auth_key,
    sec::SecretBytes<32>& out_enc_key) noexcept {
    alignas(16) std::array<std::uint8_t, 6 * 16> blks{};
    for (std::uint32_t c = 0; c < 6; ++c) {
        write_u32_le(blks.data() + c * 16, c);
        std::memcpy(blks.data() + c * 16 + 4, nonce.data(), 12);
    }
    kgen.encrypt_blocks_ecb(blks.data(), blks.data(), 6);
    std::memcpy(out_auth_key.data() + 0, blks.data() + 0 * 16, 8);
    std::memcpy(out_auth_key.data() + 8, blks.data() + 1 * 16, 8);
    std::memcpy(out_enc_key.data() + 0,  blks.data() + 2 * 16, 8);
    std::memcpy(out_enc_key.data() + 8,  blks.data() + 3 * 16, 8);
    std::memcpy(out_enc_key.data() + 16, blks.data() + 4 * 16, 8);
    std::memcpy(out_enc_key.data() + 24, blks.data() + 5 * 16, 8);
    sec::secure_zero(blks);
}

} // namespace

void Aes256GcmSivContext::init(std::span<const std::uint8_t, 32> key) noexcept {
    kgen_aes_.init_aes256_ecb_only(key);
    initialized_ = true;
}

void Aes256GcmSivContext::wipe() noexcept {
    sec::secure_zero(&kgen_aes_, sizeof(kgen_aes_));
    initialized_ = false;
}

void Aes256GcmSivContext::seal(
    std::span<const std::uint8_t, 12> nonce,
    std::span<const std::uint8_t> aad,
    std::span<const std::uint8_t> plaintext,
    std::uint8_t* dst_ciphertext,
    std::array<std::uint8_t, 16>& out_tag) const noexcept {
    sec::SecretBytes<16> auth_key{};
    sec::SecretBytes<32> enc_key{};
    derive_siv_subkeys(kgen_aes_, nonce, auth_key, enc_key);

    PolyvalState pv{};
    pv.init(auth_key.cspan());
    pv.update_padded(aad);
    pv.update_padded(plaintext);
    std::array<std::uint8_t, 16> len_blk{};
    write_u64_le(len_blk.data() + 0, static_cast<std::uint64_t>(aad.size()) * 8ULL);
    write_u64_le(len_blk.data() + 8, static_cast<std::uint64_t>(plaintext.size()) * 8ULL);
    pv.update_block(len_blk.data());

    std::array<std::uint8_t, 16> s = pv.s;
    for (std::size_t i = 0; i < 12; ++i) s[i] ^= nonce[i];
    s[15] &= 0x7Fu;

    crypto::AesGcmContext enc_aes;
    enc_aes.init_aes256_ecb_only(enc_key.cspan());
    out_tag = enc_aes.encrypt_block(s);

    std::array<std::uint8_t, 16> init_ctr = out_tag;
    init_ctr[15] |= 0x80u;
    if (!plaintext.empty()) {
        enc_aes.xor_ctr_le32(init_ctr, plaintext.data(), dst_ciphertext, plaintext.size());
    }

    pv.wipe();
    enc_aes.wipe_ecb_only();
    sec::secure_zero(s);
    sec::secure_zero(init_ctr);
}

bool Aes256GcmSivContext::open(
    std::span<const std::uint8_t, 12> nonce,
    std::span<const std::uint8_t> aad,
    std::span<const std::uint8_t> ciphertext,
    std::span<const std::uint8_t, 16> tag,
    std::uint8_t* dst_plaintext) const noexcept {
    sec::SecretBytes<16> auth_key{};
    sec::SecretBytes<32> enc_key{};
    derive_siv_subkeys(kgen_aes_, nonce, auth_key, enc_key);

    crypto::AesGcmContext enc_aes;
    enc_aes.init_aes256_ecb_only(enc_key.cspan());
    std::array<std::uint8_t, 16> init_ctr{};
    std::memcpy(init_ctr.data(), tag.data(), 16);
    init_ctr[15] |= 0x80u;

    PolyvalState pv{};
    pv.init(auth_key.cspan());
    pv.update_padded(aad);
    if (!ciphertext.empty()) {
        bool stitched_done = false;
#if defined(__aarch64__) && (defined(__ARM_FEATURE_CRYPTO) || defined(__ARM_FEATURE_AES))
        if (ciphertext.size() >= 512 && pv.ensure_powers16()) {
            stitched_done = enc_aes.xor_ctr_le32_polyval(
                init_ctr,
                ciphertext.data(),
                dst_plaintext,
                ciphertext.size(),
                pv.powers,
                pv.s);
        } else if (ciphertext.size() >= 128 && pv.ensure_powers8()) {
            stitched_done = enc_aes.xor_ctr_le32_polyval(
                init_ctr,
                ciphertext.data(),
                dst_plaintext,
                ciphertext.size(),
                std::span<const std::uint8_t>(pv.powers.data(), 128),
                pv.s);
        }
#else
        if (ciphertext.size() >= 128 && pv.ensure_powers8()) {
            stitched_done = enc_aes.xor_ctr_le32_polyval(
                init_ctr,
                ciphertext.data(),
                dst_plaintext,
                ciphertext.size(),
                pv.powers,
                pv.s);
        }
#endif
        if (!stitched_done) {
            enc_aes.xor_ctr_le32(init_ctr, ciphertext.data(), dst_plaintext, ciphertext.size());
            pv.update_padded(std::span<const std::uint8_t>(dst_plaintext, ciphertext.size()));
        }
    }
    std::array<std::uint8_t, 16> len_blk{};
    write_u64_le(len_blk.data() + 0, static_cast<std::uint64_t>(aad.size()) * 8ULL);
    write_u64_le(len_blk.data() + 8, static_cast<std::uint64_t>(ciphertext.size()) * 8ULL);
    pv.update_block(len_blk.data());

    std::array<std::uint8_t, 16> s = pv.s;
    for (std::size_t i = 0; i < 12; ++i) s[i] ^= nonce[i];
    s[15] &= 0x7Fu;
    auto expected_tag = enc_aes.encrypt_block(s);

    const bool ok = sec::ct_equal(expected_tag, tag);
    if (!ok && !ciphertext.empty()) {
        sec::secure_zero(dst_plaintext, ciphertext.size());
    }

    pv.wipe();
    enc_aes.wipe_ecb_only();
    sec::secure_zero(s);
    sec::secure_zero(init_ctr);
    sec::secure_zero(expected_tag);
    return ok;
}

// =============================================================================
// Versioned Layered EnvelopeV3 (KEK -> HKDF-SHA384(salt) -> DEK + AES-256-GCM-SIV)
// =============================================================================
namespace {

constexpr std::uint8_t kEnvMagic0 = 'F';
constexpr std::uint8_t kEnvMagic1 = '3';
constexpr std::uint8_t kEnvVersion = 3;
constexpr std::uint8_t kEnvAlgAes256GcmSiv = 1;

void derive_envelope_v3_dek(
    std::span<const std::uint8_t, 32> kek,
    std::span<const std::uint8_t, 32> salt,
    std::span<const std::uint8_t> header_and_aad,
    sec::SecretBytes<32>& out_dek) noexcept {
    auto prk = crypto::hkdf_extract_sha384(salt, kek);
    crypto::hkdf_expand_sha384(prk, header_and_aad, out_dek.span());
    sec::secure_zero(prk);
}

struct EnvV3AadBuf {
    std::array<std::uint8_t, 256> stack{};
    std::vector<std::uint8_t> heap;
    std::size_t len = 0;

    void build(std::span<const std::uint8_t> header_bytes, std::span<const std::uint8_t> user_aad) {
        static constexpr std::string_view kDomain = "fsus:envelope:v3:";
        len = kDomain.size() + header_bytes.size() + user_aad.size();
        std::uint8_t* dst = stack.data();
        if (len > stack.size()) {
            heap.resize(len);
            dst = heap.data();
        }
        std::memcpy(dst, kDomain.data(), kDomain.size());
        std::memcpy(dst + kDomain.size(), header_bytes.data(), header_bytes.size());
        if (!user_aad.empty()) {
            std::memcpy(dst + kDomain.size() + header_bytes.size(), user_aad.data(), user_aad.size());
        }
    }

    [[nodiscard]] std::span<const std::uint8_t> span() const noexcept {
        return {heap.empty() ? stack.data() : heap.data(), len};
    }
};

} // namespace

std::vector<std::uint8_t> envelope_v3_seal(
    std::string_view kek_id,
    std::span<const std::uint8_t, 32> kek,
    std::span<const std::uint8_t> plaintext,
    std::span<const std::uint8_t> aad) {
    if (kek_id.empty() || kek_id.size() > 64) {
        throw std::invalid_argument("EnvelopeV3 kek_id must be 1..64 bytes.");
    }
    const std::size_t hdr_len = 5 + kek_id.size() + 32 + 12;
    std::vector<std::uint8_t> out(hdr_len + plaintext.size() + 16);
    out[0] = kEnvMagic0;
    out[1] = kEnvMagic1;
    out[2] = kEnvVersion;
    out[3] = kEnvAlgAes256GcmSiv;
    out[4] = static_cast<std::uint8_t>(kek_id.size());
    std::memcpy(out.data() + 5, kek_id.data(), kek_id.size());

    std::span<std::uint8_t, 32> salt(out.data() + 5 + kek_id.size(), 32);
    std::span<std::uint8_t, 12> nonce(out.data() + 5 + kek_id.size() + 32, 12);
    drbg::fill_random(salt);
    drbg::fill_random(nonce);

    EnvV3AadBuf full_aad;
    full_aad.build(std::span<const std::uint8_t>(out.data(), hdr_len), aad);
    sec::SecretBytes<32> dek{};
    derive_envelope_v3_dek(kek, salt, full_aad.span(), dek);

    Aes256GcmSivContext ctx;
    ctx.init(dek.cspan());
    std::array<std::uint8_t, 16> tag{};
    ctx.seal(nonce, full_aad.span(), plaintext, out.data() + hdr_len, tag);
    std::memcpy(out.data() + hdr_len + plaintext.size(), tag.data(), 16);
    return out;
}

std::optional<std::string> envelope_v3_peek_kek_id(std::span<const std::uint8_t> envelope) {
    if (envelope.size() < 5 + 1 + 32 + 12 + 16) return std::nullopt;
    if (envelope[0] != kEnvMagic0 || envelope[1] != kEnvMagic1 ||
        envelope[2] != kEnvVersion || envelope[3] != kEnvAlgAes256GcmSiv) {
        return std::nullopt;
    }
    const std::size_t kid_len = envelope[4];
    if (kid_len == 0 || kid_len > 64 || envelope.size() < 5 + kid_len + 32 + 12 + 16) {
        return std::nullopt;
    }
    return std::string(reinterpret_cast<const char*>(envelope.data() + 5), kid_len);
}

std::optional<std::vector<std::uint8_t>> envelope_v3_open(
    const std::function<std::optional<std::array<std::uint8_t, 32>>(std::string_view)>& kek_lookup,
    std::span<const std::uint8_t> envelope,
    std::span<const std::uint8_t> aad) {
    auto kid = envelope_v3_peek_kek_id(envelope);
    if (!kid) return std::nullopt;
    auto kek_opt = kek_lookup(*kid);
    if (!kek_opt) return std::nullopt;

    const std::size_t hdr_len = 5 + kid->size() + 32 + 12;
    const std::size_t ct_len = envelope.size() - hdr_len - 16;
    std::span<const std::uint8_t, 32> salt(envelope.data() + 5 + kid->size(), 32);
    std::span<const std::uint8_t, 12> nonce(envelope.data() + 5 + kid->size() + 32, 12);
    std::span<const std::uint8_t> ct(envelope.data() + hdr_len, ct_len);
    std::span<const std::uint8_t, 16> tag(envelope.data() + hdr_len + ct_len, 16);

    EnvV3AadBuf full_aad;
    full_aad.build(envelope.first(hdr_len), aad);
    sec::SecretBytes<32> dek{};
    derive_envelope_v3_dek(*kek_opt, salt, full_aad.span(), dek);
    sec::secure_zero(*kek_opt);

    Aes256GcmSivContext ctx;
    ctx.init(dek.cspan());
    std::vector<std::uint8_t> pt(ct_len);
    if (!ctx.open(nonce, full_aad.span(), ct, tag, pt.data())) {
        sec::secure_zero(pt);
        return std::nullopt;
    }
    return pt;
}

std::optional<std::vector<std::uint8_t>> envelope_v3_open_single(
    std::string_view expected_kek_id,
    std::span<const std::uint8_t, 32> kek,
    std::span<const std::uint8_t> envelope,
    std::span<const std::uint8_t> aad) {
    return envelope_v3_open(
        [&](std::string_view id) -> std::optional<std::array<std::uint8_t, 32>> {
            if (id != expected_kek_id) return std::nullopt;
            std::array<std::uint8_t, 32> k{};
            std::memcpy(k.data(), kek.data(), 32);
            return k;
        },
        envelope, aad);
}

} // namespace fsus::pqc
