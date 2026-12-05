module;

#if defined(__aarch64__) || defined(__ARM_NEON)
#include <arm_neon.h>
#endif
#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#endif

module fsus.v1_crypto;

import std;
import fsus.types;
import fsus.crypto;
import fsus.json;

namespace fsus::v1_crypto {

namespace {

__extension__ using u128 = unsigned __int128;

[[nodiscard]] inline std::uint64_t read_le64(const std::uint8_t* p) noexcept {
    std::uint64_t v = 0;
    std::memcpy(&v, p, 8);
    return v;
}

inline void write_le64(std::uint8_t* p, std::uint64_t v) noexcept {
    std::memcpy(p, &v, 8);
}

inline void write_le32(std::uint8_t* p, std::uint32_t v) noexcept {
    std::memcpy(p, &v, 4);
}

// =============================================================================
// BLAKE2b (RFC 7693) — SIMD Accelerated (ARM64 NEON / x86_64 SSSE3)
// =============================================================================
constexpr std::array<std::uint64_t, 8> kBlake2bIv = {
    0x6a09e667f3bcc908ULL, 0xbb67ae8584caa73bULL, 0x3c6ef372fe94f82bULL, 0xa54ff53a5f1d36f1ULL,
    0x510e527fade682d1ULL, 0x9b05688c2b3e6c1fULL, 0x1f83d9abfb41bd6bULL, 0x5be0cd19137e2179ULL,
};

constexpr std::uint8_t kBlake2bSigma[12][16] = {
    {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15},
    {14, 10, 4, 8, 9, 15, 13, 6, 1, 12, 0, 2, 11, 7, 5, 3},
    {11, 8, 12, 0, 5, 2, 15, 13, 10, 14, 3, 6, 7, 1, 9, 4},
    {7, 9, 3, 1, 13, 12, 11, 14, 2, 6, 5, 10, 4, 0, 15, 8},
    {9, 0, 5, 7, 2, 4, 10, 15, 14, 1, 11, 12, 6, 8, 3, 13},
    {2, 12, 6, 10, 0, 11, 8, 3, 4, 13, 7, 5, 15, 14, 1, 9},
    {12, 5, 1, 15, 14, 13, 4, 10, 0, 7, 6, 3, 9, 2, 8, 11},
    {13, 11, 7, 14, 12, 1, 3, 9, 5, 0, 15, 4, 8, 6, 2, 10},
    {6, 15, 14, 9, 11, 3, 0, 8, 12, 2, 13, 7, 1, 4, 10, 5},
    {10, 2, 8, 4, 7, 6, 1, 5, 15, 11, 9, 14, 3, 12, 13, 0},
    {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15},
    {14, 10, 4, 8, 9, 15, 13, 6, 1, 12, 0, 2, 11, 7, 5, 3},
};

#if defined(__aarch64__) || defined(__ARM_NEON)
[[nodiscard]] inline uint64x2_t neon_rotr32(uint64x2_t x) noexcept {
    return vreinterpretq_u64_u32(vrev64q_u32(vreinterpretq_u32_u64(x)));
}
[[nodiscard]] inline uint64x2_t neon_rotr24(uint64x2_t x) noexcept {
    return vsriq_n_u64(vshlq_n_u64(x, 40), x, 24);
}
[[nodiscard]] inline uint64x2_t neon_rotr16(uint64x2_t x) noexcept {
    return vsriq_n_u64(vshlq_n_u64(x, 48), x, 16);
}
[[nodiscard]] inline uint64x2_t neon_rotr63(uint64x2_t x) noexcept {
    return vsriq_n_u64(vshlq_n_u64(x, 1), x, 63);
}
[[nodiscard]] inline uint64x2_t neon_blamka(uint64x2_t a, uint64x2_t b) noexcept {
    const uint64x2_t prod = vmull_u32(vmovn_u64(a), vmovn_u64(b));
    return vaddq_u64(vaddq_u64(a, b), vshlq_n_u64(prod, 1));
}
inline void neon_gb(uint64x2_t& a, uint64x2_t& b, uint64x2_t& c, uint64x2_t& d) noexcept {
    a = neon_blamka(a, b);
    d = neon_rotr32(veorq_u64(d, a));
    c = neon_blamka(c, d);
    b = neon_rotr24(veorq_u64(b, c));
    a = neon_blamka(a, b);
    d = neon_rotr16(veorq_u64(d, a));
    c = neon_blamka(c, d);
    b = neon_rotr63(veorq_u64(b, c));
}
inline void neon_blake2b_g(uint64x2_t& a, uint64x2_t& b, uint64x2_t& c, uint64x2_t& d,
                           uint64x2_t x, uint64x2_t y) noexcept {
    a = vaddq_u64(vaddq_u64(a, b), x);
    d = neon_rotr32(veorq_u64(d, a));
    c = vaddq_u64(c, d);
    b = neon_rotr24(veorq_u64(b, c));
    a = vaddq_u64(vaddq_u64(a, b), y);
    d = neon_rotr16(veorq_u64(d, a));
    c = vaddq_u64(c, d);
    b = neon_rotr63(veorq_u64(b, c));
}
inline void neon_diagonalize(uint64x2_t& r1l, uint64x2_t& r1h,
                             uint64x2_t& r2l, uint64x2_t& r2h,
                             uint64x2_t& r3l, uint64x2_t& r3h) noexcept {
    uint64x2_t t1 = vextq_u64(r1l, r1h, 1);
    r1h = vextq_u64(r1h, r1l, 1);
    r1l = t1;
    std::swap(r2l, r2h);
    uint64x2_t t3 = vextq_u64(r3h, r3l, 1);
    r3h = vextq_u64(r3l, r3h, 1);
    r3l = t3;
}
inline void neon_undiagonalize(uint64x2_t& r1l, uint64x2_t& r1h,
                               uint64x2_t& r2l, uint64x2_t& r2h,
                               uint64x2_t& r3l, uint64x2_t& r3h) noexcept {
    uint64x2_t t1 = vextq_u64(r1h, r1l, 1);
    r1h = vextq_u64(r1l, r1h, 1);
    r1l = t1;
    std::swap(r2l, r2h);
    uint64x2_t t3 = vextq_u64(r3l, r3h, 1);
    r3h = vextq_u64(r3h, r3l, 1);
    r3l = t3;
}
#elif (defined(__x86_64__) || defined(_M_X64)) && defined(__SSSE3__)
[[nodiscard]] inline __m128i sse_rotr32(__m128i x) noexcept {
    return _mm_shuffle_epi32(x, _MM_SHUFFLE(2, 3, 0, 1));
}
[[nodiscard]] inline __m128i sse_rotr24(__m128i x) noexcept {
    const __m128i m = _mm_set_epi8(10, 9, 8, 15, 14, 13, 12, 11, 2, 1, 0, 7, 6, 5, 4, 3);
    return _mm_shuffle_epi8(x, m);
}
[[nodiscard]] inline __m128i sse_rotr16(__m128i x) noexcept {
    const __m128i m = _mm_set_epi8(9, 8, 15, 14, 13, 12, 11, 10, 1, 0, 7, 6, 5, 4, 3, 2);
    return _mm_shuffle_epi8(x, m);
}
[[nodiscard]] inline __m128i sse_rotr63(__m128i x) noexcept {
    return _mm_xor_si128(_mm_add_epi64(x, x), _mm_srli_epi64(x, 63));
}
[[nodiscard]] inline __m128i sse_blamka(__m128i a, __m128i b) noexcept {
    const __m128i prod = _mm_mul_epu32(a, b);
    return _mm_add_epi64(_mm_add_epi64(a, b), _mm_slli_epi64(prod, 1));
}
inline void sse_gb(__m128i& a, __m128i& b, __m128i& c, __m128i& d) noexcept {
    a = sse_blamka(a, b);
    d = sse_rotr32(_mm_xor_si128(d, a));
    c = sse_blamka(c, d);
    b = sse_rotr24(_mm_xor_si128(b, c));
    a = sse_blamka(a, b);
    d = sse_rotr16(_mm_xor_si128(d, a));
    c = sse_blamka(c, d);
    b = sse_rotr63(_mm_xor_si128(b, c));
}
inline void sse_blake2b_g(__m128i& a, __m128i& b, __m128i& c, __m128i& d,
                          __m128i x, __m128i y) noexcept {
    a = _mm_add_epi64(_mm_add_epi64(a, b), x);
    d = sse_rotr32(_mm_xor_si128(d, a));
    c = _mm_add_epi64(c, d);
    b = sse_rotr24(_mm_xor_si128(b, c));
    a = _mm_add_epi64(_mm_add_epi64(a, b), y);
    d = sse_rotr16(_mm_xor_si128(d, a));
    c = _mm_add_epi64(c, d);
    b = sse_rotr63(_mm_xor_si128(b, c));
}
inline void sse_diagonalize(__m128i& r1l, __m128i& r1h,
                            __m128i& r2l, __m128i& r2h,
                            __m128i& r3l, __m128i& r3h) noexcept {
    __m128i t1 = _mm_alignr_epi8(r1h, r1l, 8);
    r1h = _mm_alignr_epi8(r1l, r1h, 8);
    r1l = t1;
    std::swap(r2l, r2h);
    __m128i t3 = _mm_alignr_epi8(r3l, r3h, 8);
    r3h = _mm_alignr_epi8(r3h, r3l, 8);
    r3l = t3;
}
inline void sse_undiagonalize(__m128i& r1l, __m128i& r1h,
                              __m128i& r2l, __m128i& r2h,
                              __m128i& r3l, __m128i& r3h) noexcept {
    __m128i t1 = _mm_alignr_epi8(r1l, r1h, 8);
    r1h = _mm_alignr_epi8(r1h, r1l, 8);
    r1l = t1;
    std::swap(r2l, r2h);
    __m128i t3 = _mm_alignr_epi8(r3h, r3l, 8);
    r3h = _mm_alignr_epi8(r3l, r3h, 8);
    r3l = t3;
}
#endif

void blake2b_compress(std::array<std::uint64_t, 8>& h, const std::uint8_t block[128], u128 t, bool last) noexcept {
    std::array<std::uint64_t, 16> m{};
    std::memcpy(m.data(), block, 128);
#if defined(__aarch64__) || defined(__ARM_NEON)
    uint64x2_t r0l = vld1q_u64(&h[0]);
    uint64x2_t r0h = vld1q_u64(&h[2]);
    uint64x2_t r1l = vld1q_u64(&h[4]);
    uint64x2_t r1h = vld1q_u64(&h[6]);
    uint64x2_t r2l = vld1q_u64(&kBlake2bIv[0]);
    uint64x2_t r2h = vld1q_u64(&kBlake2bIv[2]);
    const std::uint64_t v12 = kBlake2bIv[4] ^ static_cast<std::uint64_t>(t);
    const std::uint64_t v13 = kBlake2bIv[5] ^ static_cast<std::uint64_t>(t >> 64);
    const std::uint64_t v14 = last ? ~kBlake2bIv[6] : kBlake2bIv[6];
    const std::uint64_t v15 = kBlake2bIv[7];
    uint64x2_t r3l = vcombine_u64(vcreate_u64(v12), vcreate_u64(v13));
    uint64x2_t r3h = vcombine_u64(vcreate_u64(v14), vcreate_u64(v15));
    auto pair_u64 = [&](std::uint8_t i0, std::uint8_t i1) noexcept -> uint64x2_t {
        return vcombine_u64(vcreate_u64(m[i0]), vcreate_u64(m[i1]));
    };
    for (int r = 0; r < 12; ++r) {
        const auto* s = kBlake2bSigma[r];
        neon_blake2b_g(r0l, r1l, r2l, r3l, pair_u64(s[0], s[2]), pair_u64(s[1], s[3]));
        neon_blake2b_g(r0h, r1h, r2h, r3h, pair_u64(s[4], s[6]), pair_u64(s[5], s[7]));
        neon_diagonalize(r1l, r1h, r2l, r2h, r3l, r3h);
        neon_blake2b_g(r0l, r1l, r2l, r3l, pair_u64(s[8], s[10]), pair_u64(s[9], s[11]));
        neon_blake2b_g(r0h, r1h, r2h, r3h, pair_u64(s[12], s[14]), pair_u64(s[13], s[15]));
        neon_undiagonalize(r1l, r1h, r2l, r2h, r3l, r3h);
    }
    vst1q_u64(&h[0], veorq_u64(vld1q_u64(&h[0]), veorq_u64(r0l, r2l)));
    vst1q_u64(&h[2], veorq_u64(vld1q_u64(&h[2]), veorq_u64(r0h, r2h)));
    vst1q_u64(&h[4], veorq_u64(vld1q_u64(&h[4]), veorq_u64(r1l, r3l)));
    vst1q_u64(&h[6], veorq_u64(vld1q_u64(&h[6]), veorq_u64(r1h, r3h)));
#elif (defined(__x86_64__) || defined(_M_X64)) && defined(__SSSE3__)
    __m128i r0l = _mm_loadu_si128(reinterpret_cast<const __m128i*>(&h[0]));
    __m128i r0h = _mm_loadu_si128(reinterpret_cast<const __m128i*>(&h[2]));
    __m128i r1l = _mm_loadu_si128(reinterpret_cast<const __m128i*>(&h[4]));
    __m128i r1h = _mm_loadu_si128(reinterpret_cast<const __m128i*>(&h[6]));
    __m128i r2l = _mm_loadu_si128(reinterpret_cast<const __m128i*>(&kBlake2bIv[0]));
    __m128i r2h = _mm_loadu_si128(reinterpret_cast<const __m128i*>(&kBlake2bIv[2]));
    const std::uint64_t v12 = kBlake2bIv[4] ^ static_cast<std::uint64_t>(t);
    const std::uint64_t v13 = kBlake2bIv[5] ^ static_cast<std::uint64_t>(t >> 64);
    const std::uint64_t v14 = last ? ~kBlake2bIv[6] : kBlake2bIv[6];
    const std::uint64_t v15 = kBlake2bIv[7];
    __m128i r3l = _mm_set_epi64x(static_cast<long long>(v13), static_cast<long long>(v12));
    __m128i r3h = _mm_set_epi64x(static_cast<long long>(v15), static_cast<long long>(v14));
    auto pair_u64 = [&](std::uint8_t i0, std::uint8_t i1) noexcept -> __m128i {
        return _mm_set_epi64x(static_cast<long long>(m[i1]), static_cast<long long>(m[i0]));
    };
    for (int r = 0; r < 12; ++r) {
        const auto* s = kBlake2bSigma[r];
        sse_blake2b_g(r0l, r1l, r2l, r3l, pair_u64(s[0], s[2]), pair_u64(s[1], s[3]));
        sse_blake2b_g(r0h, r1h, r2h, r3h, pair_u64(s[4], s[6]), pair_u64(s[5], s[7]));
        sse_diagonalize(r1l, r1h, r2l, r2h, r3l, r3h);
        sse_blake2b_g(r0l, r1l, r2l, r3l, pair_u64(s[8], s[10]), pair_u64(s[9], s[11]));
        sse_blake2b_g(r0h, r1h, r2h, r3h, pair_u64(s[12], s[14]), pair_u64(s[13], s[15]));
        sse_undiagonalize(r1l, r1h, r2l, r2h, r3l, r3h);
    }
    auto xor_store = [&](std::size_t off, __m128i a, __m128i b) noexcept {
        __m128i prev = _mm_loadu_si128(reinterpret_cast<const __m128i*>(&h[off]));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(&h[off]), _mm_xor_si128(prev, _mm_xor_si128(a, b)));
    };
    xor_store(0, r0l, r2l); xor_store(2, r0h, r2h);
    xor_store(4, r1l, r3l); xor_store(6, r1h, r3h);
#else
    std::array<std::uint64_t, 16> v{};
    for (int i = 0; i < 8; ++i) {
        v[i] = h[i];
        v[i + 8] = kBlake2bIv[i];
    }
    v[12] ^= static_cast<std::uint64_t>(t);
    v[13] ^= static_cast<std::uint64_t>(t >> 64);
    if (last) v[14] = ~v[14];
    auto G = [&](int a, int b, int c, int d, std::uint64_t x, std::uint64_t y) {
        v[a] = v[a] + v[b] + x;
        v[d] = std::rotr(v[d] ^ v[a], 32);
        v[c] = v[c] + v[d];
        v[b] = std::rotr(v[b] ^ v[c], 24);
        v[a] = v[a] + v[b] + y;
        v[d] = std::rotr(v[d] ^ v[a], 16);
        v[c] = v[c] + v[d];
        v[b] = std::rotr(v[b] ^ v[c], 63);
    };
    for (int r = 0; r < 12; ++r) {
        const auto* s = kBlake2bSigma[r];
        G(0, 4, 8, 12, m[s[0]], m[s[1]]);   G(1, 5, 9, 13, m[s[2]], m[s[3]]);
        G(2, 6, 10, 14, m[s[4]], m[s[5]]);  G(3, 7, 11, 15, m[s[6]], m[s[7]]);
        G(0, 5, 10, 15, m[s[8]], m[s[9]]);  G(1, 6, 11, 12, m[s[10]], m[s[11]]);
        G(2, 7, 8, 13, m[s[12]], m[s[13]]); G(3, 4, 9, 14, m[s[14]], m[s[15]]);
    }
    for (int i = 0; i < 8; ++i) h[i] ^= v[i] ^ v[i + 8];
#endif
}

// Argon2id helpers (RFC 9106) — In-Place SIMD BlaMka
struct alignas(16) Argon2Block {
    std::array<std::uint64_t, 128> v{};
};

#if !(defined(__aarch64__) || defined(__ARM_NEON)) && !((defined(__x86_64__) || defined(_M_X64)) && defined(__SSSE3__))
[[nodiscard]] inline std::uint64_t f_blamka(std::uint64_t x, std::uint64_t y) noexcept {
    std::uint64_t xl = static_cast<std::uint32_t>(x);
    std::uint64_t yl = static_cast<std::uint32_t>(y);
    return x + y + 2ULL * xl * yl;
}
inline void gb_round(std::uint64_t& a, std::uint64_t& b, std::uint64_t& c, std::uint64_t& d) noexcept {
    a = f_blamka(a, b); d = std::rotr(d ^ a, 32);
    c = f_blamka(c, d); b = std::rotr(b ^ c, 24);
    a = f_blamka(a, b); d = std::rotr(d ^ a, 16);
    c = f_blamka(c, d); b = std::rotr(b ^ c, 63);
}
inline void blake2_p16_scalar(std::uint64_t* v[16]) noexcept {
    gb_round(*v[0], *v[4], *v[8], *v[12]);  gb_round(*v[1], *v[5], *v[9], *v[13]);
    gb_round(*v[2], *v[6], *v[10], *v[14]); gb_round(*v[3], *v[7], *v[11], *v[15]);
    gb_round(*v[0], *v[5], *v[10], *v[15]); gb_round(*v[1], *v[6], *v[11], *v[12]);
    gb_round(*v[2], *v[7], *v[8], *v[13]);  gb_round(*v[3], *v[4], *v[9], *v[14]);
}
#endif

#if (defined(__x86_64__) || defined(_M_X64)) && (defined(__clang__) || defined(__GNUC__))
__attribute__((target("avx2")))
void argon2_g_into_avx2(Argon2Block& dst, const Argon2Block& x, const Argon2Block& y, bool xor_dst) noexcept {
    // 256-bit AVX2 fused 2-pass BlaMka: 4x u64 per YMM register (2x width, 50% memory traffic!)
    alignas(32) Argon2Block r;
    alignas(32) Argon2Block z;
    const __m256i rot24 = _mm256_set_epi8(
        10, 9, 8, 15, 14, 13, 12, 11, 2, 1, 0, 7, 6, 5, 4, 3,
        10, 9, 8, 15, 14, 13, 12, 11, 2, 1, 0, 7, 6, 5, 4, 3);
    const __m256i rot16 = _mm256_set_epi8(
        9, 8, 15, 14, 13, 12, 11, 10, 1, 0, 7, 6, 5, 4, 3, 2,
        9, 8, 15, 14, 13, 12, 11, 10, 1, 0, 7, 6, 5, 4, 3, 2);

    #define AVX2_BLAMKA(A, B) \
        _mm256_add_epi64(_mm256_add_epi64((A), (B)), _mm256_slli_epi64(_mm256_mul_epu32((A), (B)), 1))

    #define AVX2_GB(A, B, C, D)                                                                      \
        do {                                                                                         \
            (A) = AVX2_BLAMKA((A), (B));                                                             \
            (D) = _mm256_shuffle_epi32(_mm256_xor_si256((D), (A)), _MM_SHUFFLE(2, 3, 0, 1));         \
            (C) = AVX2_BLAMKA((C), (D));                                                             \
            (B) = _mm256_shuffle_epi8(_mm256_xor_si256((B), (C)), rot24);                            \
            (A) = AVX2_BLAMKA((A), (B));                                                             \
            (D) = _mm256_shuffle_epi8(_mm256_xor_si256((D), (A)), rot16);                            \
            (C) = AVX2_BLAMKA((C), (D));                                                             \
            {                                                                                        \
                const __m256i xb_ = _mm256_xor_si256((B), (C));                                      \
                (B) = _mm256_xor_si256(_mm256_add_epi64(xb_, xb_), _mm256_srli_epi64(xb_, 63));      \
            }                                                                                        \
        } while (0)

    #define AVX2_P16(R0, R1, R2, R3)                                                                 \
        do {                                                                                         \
            AVX2_GB((R0), (R1), (R2), (R3));                                                         \
            (R1) = _mm256_permute4x64_epi64((R1), _MM_SHUFFLE(0, 3, 2, 1));                          \
            (R2) = _mm256_permute4x64_epi64((R2), _MM_SHUFFLE(1, 0, 3, 2));                          \
            (R3) = _mm256_permute4x64_epi64((R3), _MM_SHUFFLE(2, 1, 0, 3));                          \
            AVX2_GB((R0), (R1), (R2), (R3));                                                         \
            (R1) = _mm256_permute4x64_epi64((R1), _MM_SHUFFLE(2, 1, 0, 3));                          \
            (R2) = _mm256_permute4x64_epi64((R2), _MM_SHUFFLE(1, 0, 3, 2));                          \
            (R3) = _mm256_permute4x64_epi64((R3), _MM_SHUFFLE(0, 3, 2, 1));                          \
        } while (0)

    // Pass 1 (fused x^y -> r, row-wise P -> z)
    for (std::size_t row = 0; row < 8; ++row) {
        const std::size_t off = row * 16;
        __m256i r0 = _mm256_xor_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(&x.v[off + 0])),
                                      _mm256_loadu_si256(reinterpret_cast<const __m256i*>(&y.v[off + 0])));
        __m256i r1 = _mm256_xor_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(&x.v[off + 4])),
                                      _mm256_loadu_si256(reinterpret_cast<const __m256i*>(&y.v[off + 4])));
        __m256i r2 = _mm256_xor_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(&x.v[off + 8])),
                                      _mm256_loadu_si256(reinterpret_cast<const __m256i*>(&y.v[off + 8])));
        __m256i r3 = _mm256_xor_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(&x.v[off + 12])),
                                      _mm256_loadu_si256(reinterpret_cast<const __m256i*>(&y.v[off + 12])));
        _mm256_store_si256(reinterpret_cast<__m256i*>(&r.v[off + 0]),  r0);
        _mm256_store_si256(reinterpret_cast<__m256i*>(&r.v[off + 4]),  r1);
        _mm256_store_si256(reinterpret_cast<__m256i*>(&r.v[off + 8]),  r2);
        _mm256_store_si256(reinterpret_cast<__m256i*>(&r.v[off + 12]), r3);
        AVX2_P16(r0, r1, r2, r3);
        _mm256_store_si256(reinterpret_cast<__m256i*>(&z.v[off + 0]),  r0);
        _mm256_store_si256(reinterpret_cast<__m256i*>(&z.v[off + 4]),  r1);
        _mm256_store_si256(reinterpret_cast<__m256i*>(&z.v[off + 8]),  r2);
        _mm256_store_si256(reinterpret_cast<__m256i*>(&z.v[off + 12]), r3);
    }

    #define AVX2_LOAD_COL(B, R0, R1)                                                                 \
        _mm256_set_m128i(                                                                            \
            _mm_loadu_si128(reinterpret_cast<const __m128i*>(&(B).v[(R1) * 16 + c])),                \
            _mm_loadu_si128(reinterpret_cast<const __m128i*>(&(B).v[(R0) * 16 + c])))

    // Pass 2 (fused column-wise P -> dst ^ r (^ dst))
    for (std::size_t col = 0; col < 8; ++col) {
        const std::size_t c = 2 * col;
        __m256i c0 = AVX2_LOAD_COL(z, 0, 1);
        __m256i c1 = AVX2_LOAD_COL(z, 2, 3);
        __m256i c2 = AVX2_LOAD_COL(z, 4, 5);
        __m256i c3 = AVX2_LOAD_COL(z, 6, 7);
        AVX2_P16(c0, c1, c2, c3);
        c0 = _mm256_xor_si256(c0, AVX2_LOAD_COL(r, 0, 1));
        c1 = _mm256_xor_si256(c1, AVX2_LOAD_COL(r, 2, 3));
        c2 = _mm256_xor_si256(c2, AVX2_LOAD_COL(r, 4, 5));
        c3 = _mm256_xor_si256(c3, AVX2_LOAD_COL(r, 6, 7));
        if (xor_dst) {
            c0 = _mm256_xor_si256(c0, AVX2_LOAD_COL(dst, 0, 1));
            c1 = _mm256_xor_si256(c1, AVX2_LOAD_COL(dst, 2, 3));
            c2 = _mm256_xor_si256(c2, AVX2_LOAD_COL(dst, 4, 5));
            c3 = _mm256_xor_si256(c3, AVX2_LOAD_COL(dst, 6, 7));
        }
        _mm_storeu_si128(reinterpret_cast<__m128i*>(&dst.v[0 * 16 + c]), _mm256_castsi256_si128(c0));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(&dst.v[1 * 16 + c]), _mm256_extracti128_si256(c0, 1));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(&dst.v[2 * 16 + c]), _mm256_castsi256_si128(c1));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(&dst.v[3 * 16 + c]), _mm256_extracti128_si256(c1, 1));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(&dst.v[4 * 16 + c]), _mm256_castsi256_si128(c2));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(&dst.v[5 * 16 + c]), _mm256_extracti128_si256(c2, 1));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(&dst.v[6 * 16 + c]), _mm256_castsi256_si128(c3));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(&dst.v[7 * 16 + c]), _mm256_extracti128_si256(c3, 1));
    }

    #undef AVX2_LOAD_COL

    #undef AVX2_P16
    #undef AVX2_GB
    #undef AVX2_BLAMKA
}
#endif

inline void argon2_g_into(Argon2Block& dst, const Argon2Block& x, const Argon2Block& y, bool xor_dst) noexcept {
#if (defined(__x86_64__) || defined(_M_X64)) && (defined(__clang__) || defined(__GNUC__))
    static const bool has_avx2 = __builtin_cpu_supports("avx2");
    if (has_avx2) {
        argon2_g_into_avx2(dst, x, y, xor_dst);
        return;
    }
#endif
    Argon2Block r;
    Argon2Block z;
#if defined(__aarch64__) || defined(__ARM_NEON)
    auto p16_neon = [](uint64x2_t& r0l, uint64x2_t& r0h, uint64x2_t& r1l, uint64x2_t& r1h,
                       uint64x2_t& r2l, uint64x2_t& r2h, uint64x2_t& r3l, uint64x2_t& r3h) noexcept {
        neon_gb(r0l, r1l, r2l, r3l);
        neon_gb(r0h, r1h, r2h, r3h);
        neon_diagonalize(r1l, r1h, r2l, r2h, r3l, r3h);
        neon_gb(r0l, r1l, r2l, r3l);
        neon_gb(r0h, r1h, r2h, r3h);
        neon_undiagonalize(r1l, r1h, r2l, r2h, r3l, r3h);
    };
    // Fused Pass 1: compute r = x ^ y in registers, save r, run row-wise P, store z (50% fewer loads/stores!)
    for (std::size_t row = 0; row < 8; ++row) {
        const std::size_t off = row * 16;
        uint64x2_t r0l = veorq_u64(vld1q_u64(&x.v[off + 0]),  vld1q_u64(&y.v[off + 0]));
        uint64x2_t r0h = veorq_u64(vld1q_u64(&x.v[off + 2]),  vld1q_u64(&y.v[off + 2]));
        uint64x2_t r1l = veorq_u64(vld1q_u64(&x.v[off + 4]),  vld1q_u64(&y.v[off + 4]));
        uint64x2_t r1h = veorq_u64(vld1q_u64(&x.v[off + 6]),  vld1q_u64(&y.v[off + 6]));
        uint64x2_t r2l = veorq_u64(vld1q_u64(&x.v[off + 8]),  vld1q_u64(&y.v[off + 8]));
        uint64x2_t r2h = veorq_u64(vld1q_u64(&x.v[off + 10]), vld1q_u64(&y.v[off + 10]));
        uint64x2_t r3l = veorq_u64(vld1q_u64(&x.v[off + 12]), vld1q_u64(&y.v[off + 12]));
        uint64x2_t r3h = veorq_u64(vld1q_u64(&x.v[off + 14]), vld1q_u64(&y.v[off + 14]));
        vst1q_u64(&r.v[off + 0], r0l);  vst1q_u64(&r.v[off + 2], r0h);
        vst1q_u64(&r.v[off + 4], r1l);  vst1q_u64(&r.v[off + 6], r1h);
        vst1q_u64(&r.v[off + 8], r2l);  vst1q_u64(&r.v[off + 10], r2h);
        vst1q_u64(&r.v[off + 12], r3l); vst1q_u64(&r.v[off + 14], r3h);
        p16_neon(r0l, r0h, r1l, r1h, r2l, r2h, r3l, r3h);
        vst1q_u64(&z.v[off + 0], r0l);  vst1q_u64(&z.v[off + 2], r0h);
        vst1q_u64(&z.v[off + 4], r1l);  vst1q_u64(&z.v[off + 6], r1h);
        vst1q_u64(&z.v[off + 8], r2l);  vst1q_u64(&z.v[off + 10], r2h);
        vst1q_u64(&z.v[off + 12], r3l); vst1q_u64(&z.v[off + 14], r3h);
    }
    // Fused Pass 2: column-wise P + direct XOR with r (and dst if xor_dst) -> dst (alias-safe since x,y consumed!)
    for (std::size_t col = 0; col < 8; ++col) {
        const std::size_t c = 2 * col;
        uint64x2_t r0l = vld1q_u64(&z.v[0 * 16 + c]), r0h = vld1q_u64(&z.v[1 * 16 + c]);
        uint64x2_t r1l = vld1q_u64(&z.v[2 * 16 + c]), r1h = vld1q_u64(&z.v[3 * 16 + c]);
        uint64x2_t r2l = vld1q_u64(&z.v[4 * 16 + c]), r2h = vld1q_u64(&z.v[5 * 16 + c]);
        uint64x2_t r3l = vld1q_u64(&z.v[6 * 16 + c]), r3h = vld1q_u64(&z.v[7 * 16 + c]);
        p16_neon(r0l, r0h, r1l, r1h, r2l, r2h, r3l, r3h);
        r0l = veorq_u64(r0l, vld1q_u64(&r.v[0 * 16 + c])); r0h = veorq_u64(r0h, vld1q_u64(&r.v[1 * 16 + c]));
        r1l = veorq_u64(r1l, vld1q_u64(&r.v[2 * 16 + c])); r1h = veorq_u64(r1h, vld1q_u64(&r.v[3 * 16 + c]));
        r2l = veorq_u64(r2l, vld1q_u64(&r.v[4 * 16 + c])); r2h = veorq_u64(r2h, vld1q_u64(&r.v[5 * 16 + c]));
        r3l = veorq_u64(r3l, vld1q_u64(&r.v[6 * 16 + c])); r3h = veorq_u64(r3h, vld1q_u64(&r.v[7 * 16 + c]));
        if (xor_dst) {
            r0l = veorq_u64(r0l, vld1q_u64(&dst.v[0 * 16 + c])); r0h = veorq_u64(r0h, vld1q_u64(&dst.v[1 * 16 + c]));
            r1l = veorq_u64(r1l, vld1q_u64(&dst.v[2 * 16 + c])); r1h = veorq_u64(r1h, vld1q_u64(&dst.v[3 * 16 + c]));
            r2l = veorq_u64(r2l, vld1q_u64(&dst.v[4 * 16 + c])); r2h = veorq_u64(r2h, vld1q_u64(&dst.v[5 * 16 + c]));
            r3l = veorq_u64(r3l, vld1q_u64(&dst.v[6 * 16 + c])); r3h = veorq_u64(r3h, vld1q_u64(&dst.v[7 * 16 + c]));
        }
        vst1q_u64(&dst.v[0 * 16 + c], r0l); vst1q_u64(&dst.v[1 * 16 + c], r0h);
        vst1q_u64(&dst.v[2 * 16 + c], r1l); vst1q_u64(&dst.v[3 * 16 + c], r1h);
        vst1q_u64(&dst.v[4 * 16 + c], r2l); vst1q_u64(&dst.v[5 * 16 + c], r2h);
        vst1q_u64(&dst.v[6 * 16 + c], r3l); vst1q_u64(&dst.v[7 * 16 + c], r3h);
    }
#elif (defined(__x86_64__) || defined(_M_X64)) && defined(__SSSE3__)
    auto p16_sse = [](__m128i& r0l, __m128i& r0h, __m128i& r1l, __m128i& r1h,
                      __m128i& r2l, __m128i& r2h, __m128i& r3l, __m128i& r3h) noexcept {
        sse_gb(r0l, r1l, r2l, r3l);
        sse_gb(r0h, r1h, r2h, r3h);
        sse_diagonalize(r1l, r1h, r2l, r2h, r3l, r3h);
        sse_gb(r0l, r1l, r2l, r3l);
        sse_gb(r0h, r1h, r2h, r3h);
        sse_undiagonalize(r1l, r1h, r2l, r2h, r3l, r3h);
    };
    for (std::size_t row = 0; row < 8; ++row) {
        const std::size_t off = row * 16;
        __m128i r0l = _mm_xor_si128(_mm_load_si128(reinterpret_cast<const __m128i*>(&x.v[off + 0])),  _mm_load_si128(reinterpret_cast<const __m128i*>(&y.v[off + 0])));
        __m128i r0h = _mm_xor_si128(_mm_load_si128(reinterpret_cast<const __m128i*>(&x.v[off + 2])),  _mm_load_si128(reinterpret_cast<const __m128i*>(&y.v[off + 2])));
        __m128i r1l = _mm_xor_si128(_mm_load_si128(reinterpret_cast<const __m128i*>(&x.v[off + 4])),  _mm_load_si128(reinterpret_cast<const __m128i*>(&y.v[off + 4])));
        __m128i r1h = _mm_xor_si128(_mm_load_si128(reinterpret_cast<const __m128i*>(&x.v[off + 6])),  _mm_load_si128(reinterpret_cast<const __m128i*>(&y.v[off + 6])));
        __m128i r2l = _mm_xor_si128(_mm_load_si128(reinterpret_cast<const __m128i*>(&x.v[off + 8])),  _mm_load_si128(reinterpret_cast<const __m128i*>(&y.v[off + 8])));
        __m128i r2h = _mm_xor_si128(_mm_load_si128(reinterpret_cast<const __m128i*>(&x.v[off + 10])), _mm_load_si128(reinterpret_cast<const __m128i*>(&y.v[off + 10])));
        __m128i r3l = _mm_xor_si128(_mm_load_si128(reinterpret_cast<const __m128i*>(&x.v[off + 12])), _mm_load_si128(reinterpret_cast<const __m128i*>(&y.v[off + 12])));
        __m128i r3h = _mm_xor_si128(_mm_load_si128(reinterpret_cast<const __m128i*>(&x.v[off + 14])), _mm_load_si128(reinterpret_cast<const __m128i*>(&y.v[off + 14])));
        _mm_store_si128(reinterpret_cast<__m128i*>(&r.v[off + 0]),  r0l); _mm_store_si128(reinterpret_cast<__m128i*>(&r.v[off + 2]),  r0h);
        _mm_store_si128(reinterpret_cast<__m128i*>(&r.v[off + 4]),  r1l); _mm_store_si128(reinterpret_cast<__m128i*>(&r.v[off + 6]),  r1h);
        _mm_store_si128(reinterpret_cast<__m128i*>(&r.v[off + 8]),  r2l); _mm_store_si128(reinterpret_cast<__m128i*>(&r.v[off + 10]), r2h);
        _mm_store_si128(reinterpret_cast<__m128i*>(&r.v[off + 12]), r3l); _mm_store_si128(reinterpret_cast<__m128i*>(&r.v[off + 14]), r3h);
        p16_sse(r0l, r0h, r1l, r1h, r2l, r2h, r3l, r3h);
        _mm_store_si128(reinterpret_cast<__m128i*>(&z.v[off + 0]),  r0l); _mm_store_si128(reinterpret_cast<__m128i*>(&z.v[off + 2]),  r0h);
        _mm_store_si128(reinterpret_cast<__m128i*>(&z.v[off + 4]),  r1l); _mm_store_si128(reinterpret_cast<__m128i*>(&z.v[off + 6]),  r1h);
        _mm_store_si128(reinterpret_cast<__m128i*>(&z.v[off + 8]),  r2l); _mm_store_si128(reinterpret_cast<__m128i*>(&z.v[off + 10]), r2h);
        _mm_store_si128(reinterpret_cast<__m128i*>(&z.v[off + 12]), r3l); _mm_store_si128(reinterpret_cast<__m128i*>(&z.v[off + 14]), r3h);
    }
    for (std::size_t col = 0; col < 8; ++col) {
        const std::size_t c = 2 * col;
        __m128i r0l = _mm_load_si128(reinterpret_cast<const __m128i*>(&z.v[0 * 16 + c])), r0h = _mm_load_si128(reinterpret_cast<const __m128i*>(&z.v[1 * 16 + c]));
        __m128i r1l = _mm_load_si128(reinterpret_cast<const __m128i*>(&z.v[2 * 16 + c])), r1h = _mm_load_si128(reinterpret_cast<const __m128i*>(&z.v[3 * 16 + c]));
        __m128i r2l = _mm_load_si128(reinterpret_cast<const __m128i*>(&z.v[4 * 16 + c])), r2h = _mm_load_si128(reinterpret_cast<const __m128i*>(&z.v[5 * 16 + c]));
        __m128i r3l = _mm_load_si128(reinterpret_cast<const __m128i*>(&z.v[6 * 16 + c])), r3h = _mm_load_si128(reinterpret_cast<const __m128i*>(&z.v[7 * 16 + c]));
        p16_sse(r0l, r0h, r1l, r1h, r2l, r2h, r3l, r3h);
        r0l = _mm_xor_si128(r0l, _mm_load_si128(reinterpret_cast<const __m128i*>(&r.v[0 * 16 + c])));
        r0h = _mm_xor_si128(r0h, _mm_load_si128(reinterpret_cast<const __m128i*>(&r.v[1 * 16 + c])));
        r1l = _mm_xor_si128(r1l, _mm_load_si128(reinterpret_cast<const __m128i*>(&r.v[2 * 16 + c])));
        r1h = _mm_xor_si128(r1h, _mm_load_si128(reinterpret_cast<const __m128i*>(&r.v[3 * 16 + c])));
        r2l = _mm_xor_si128(r2l, _mm_load_si128(reinterpret_cast<const __m128i*>(&r.v[4 * 16 + c])));
        r2h = _mm_xor_si128(r2h, _mm_load_si128(reinterpret_cast<const __m128i*>(&r.v[5 * 16 + c])));
        r3l = _mm_xor_si128(r3l, _mm_load_si128(reinterpret_cast<const __m128i*>(&r.v[6 * 16 + c])));
        r3h = _mm_xor_si128(r3h, _mm_load_si128(reinterpret_cast<const __m128i*>(&r.v[7 * 16 + c])));
        if (xor_dst) {
            r0l = _mm_xor_si128(r0l, _mm_load_si128(reinterpret_cast<const __m128i*>(&dst.v[0 * 16 + c])));
            r0h = _mm_xor_si128(r0h, _mm_load_si128(reinterpret_cast<const __m128i*>(&dst.v[1 * 16 + c])));
            r1l = _mm_xor_si128(r1l, _mm_load_si128(reinterpret_cast<const __m128i*>(&dst.v[2 * 16 + c])));
            r1h = _mm_xor_si128(r1h, _mm_load_si128(reinterpret_cast<const __m128i*>(&dst.v[3 * 16 + c])));
            r2l = _mm_xor_si128(r2l, _mm_load_si128(reinterpret_cast<const __m128i*>(&dst.v[4 * 16 + c])));
            r2h = _mm_xor_si128(r2h, _mm_load_si128(reinterpret_cast<const __m128i*>(&dst.v[5 * 16 + c])));
            r3l = _mm_xor_si128(r3l, _mm_load_si128(reinterpret_cast<const __m128i*>(&dst.v[6 * 16 + c])));
            r3h = _mm_xor_si128(r3h, _mm_load_si128(reinterpret_cast<const __m128i*>(&dst.v[7 * 16 + c])));
        }
        _mm_store_si128(reinterpret_cast<__m128i*>(&dst.v[0 * 16 + c]), r0l); _mm_store_si128(reinterpret_cast<__m128i*>(&dst.v[1 * 16 + c]), r0h);
        _mm_store_si128(reinterpret_cast<__m128i*>(&dst.v[2 * 16 + c]), r1l); _mm_store_si128(reinterpret_cast<__m128i*>(&dst.v[3 * 16 + c]), r1h);
        _mm_store_si128(reinterpret_cast<__m128i*>(&dst.v[4 * 16 + c]), r2l); _mm_store_si128(reinterpret_cast<__m128i*>(&dst.v[5 * 16 + c]), r2h);
        _mm_store_si128(reinterpret_cast<__m128i*>(&dst.v[6 * 16 + c]), r3l); _mm_store_si128(reinterpret_cast<__m128i*>(&dst.v[7 * 16 + c]), r3h);
    }
#else
    for (int i = 0; i < 128; ++i) { r.v[i] = x.v[i] ^ y.v[i]; z.v[i] = r.v[i]; }
    for (int row = 0; row < 8; ++row) {
        std::uint64_t* ptrs[16];
        for (int i = 0; i < 16; ++i) ptrs[i] = &z.v[row * 16 + i];
        blake2_p16_scalar(ptrs);
    }
    for (int col = 0; col < 8; ++col) {
        std::uint64_t* ptrs[16];
        for (int row = 0; row < 8; ++row) {
            ptrs[2 * row] = &z.v[row * 16 + 2 * col];
            ptrs[2 * row + 1] = &z.v[row * 16 + 2 * col + 1];
        }
        blake2_p16_scalar(ptrs);
    }
    if (xor_dst) {
        for (int i = 0; i < 128; ++i) dst.v[i] ^= z.v[i] ^ r.v[i];
    } else {
        for (int i = 0; i < 128; ++i) dst.v[i] = z.v[i] ^ r.v[i];
    }
#endif
}

// Stack-only internal BLAKE2b digest into caller buffer (zero heap allocations for Argon2id H')
void blake2b_into(std::uint8_t* out, std::size_t out_len,
                  std::span<const std::uint8_t> data,
                  std::span<const std::uint8_t> key = {}) noexcept {
    std::array<std::uint64_t, 8> h = kBlake2bIv;
    h[0] ^= 0x01010000ULL ^ (static_cast<std::uint64_t>(key.size()) << 8) ^ static_cast<std::uint64_t>(out_len);
    std::uint8_t buf[128] = {};
    std::size_t buf_len = 0;
    u128 t = 0;
    auto feed = [&](std::span<const std::uint8_t> chunk) noexcept {
        std::size_t off = 0;
        if (buf_len > 0 && buf_len < 128) {
            const std::size_t take = std::min<std::size_t>(128 - buf_len, chunk.size());
            std::memcpy(buf + buf_len, chunk.data(), take);
            buf_len += take;
            off += take;
        }
        while (off < chunk.size()) {
            if (buf_len == 128) {
                t += 128;
                blake2b_compress(h, buf, t, false);
                buf_len = 0;
            }
            if (chunk.size() - off > 128) {
                t += 128;
                blake2b_compress(h, chunk.data() + off, t, false);
                off += 128;
            } else {
                const std::size_t take = chunk.size() - off;
                std::memcpy(buf, chunk.data() + off, take);
                buf_len = take;
                off += take;
            }
        }
    };
    if (!key.empty()) {
        std::uint8_t kb[128] = {};
        std::memcpy(kb, key.data(), key.size());
        feed(kb);
    }
    feed(data);
    t += buf_len;
    if (buf_len < 128) std::memset(buf + buf_len, 0, 128 - buf_len);
    blake2b_compress(h, buf, t, true);
    std::uint8_t raw[64];
    for (int i = 0; i < 8; ++i) write_le64(raw + i * 8, h[i]);
    std::memcpy(out, raw, out_len);
}

void argon2_h_prime_into(std::uint8_t* out, std::uint32_t out_len, std::span<const std::uint8_t> input) {
    std::uint8_t stack_buf[1088];
    std::vector<std::uint8_t> heap_buf;
    std::uint8_t* buf_ptr = stack_buf;
    const std::size_t total = 4 + input.size();
    if (total > sizeof(stack_buf)) {
        heap_buf.resize(total);
        buf_ptr = heap_buf.data();
    }
    write_le32(buf_ptr, out_len);
    if (!input.empty()) std::memcpy(buf_ptr + 4, input.data(), input.size());
    std::span<const std::uint8_t> in_span(buf_ptr, total);
    if (out_len <= 64) {
        blake2b_into(out, out_len, in_span);
        return;
    }
    const std::uint32_t r = (out_len + 31u) / 32u - 2u;
    std::uint8_t vi[64];
    blake2b_into(vi, 64, in_span);
    std::memcpy(out, vi, 32);
    std::size_t pos = 32;
    for (std::uint32_t i = 2; i <= r; ++i) {
        blake2b_into(vi, 64, std::span<const std::uint8_t>(vi, 64));
        std::memcpy(out + pos, vi, 32);
        pos += 32;
    }
    const std::uint32_t rem = out_len - 32u * r;
    blake2b_into(out + pos, rem, std::span<const std::uint8_t>(vi, 64));
}

// =============================================================================
// MGF1-SHA256 & EMSA-PSS (RFC 8017 / RFC 9474)
// =============================================================================
[[nodiscard]] std::vector<std::uint8_t> mgf1_sha256(std::span<const std::uint8_t> seed, std::size_t mask_len) {
    std::vector<std::uint8_t> out;
    out.reserve(mask_len + 32);
    std::vector<std::uint8_t> buf(seed.size() + 4);
    std::memcpy(buf.data(), seed.data(), seed.size());
    for (std::uint32_t ctr = 0; out.size() < mask_len; ++ctr) {
        buf[seed.size() + 0] = static_cast<std::uint8_t>((ctr >> 24) & 0xFFu);
        buf[seed.size() + 1] = static_cast<std::uint8_t>((ctr >> 16) & 0xFFu);
        buf[seed.size() + 2] = static_cast<std::uint8_t>((ctr >> 8) & 0xFFu);
        buf[seed.size() + 3] = static_cast<std::uint8_t>(ctr & 0xFFu);
        auto h = crypto::Sha256::hash(buf);
        out.insert(out.end(), h.begin(), h.end());
    }
    out.resize(mask_len);
    return out;
}

[[nodiscard]] std::optional<std::vector<std::uint8_t>> emsa_pss_encode_sha256(
    std::span<const std::uint8_t> msg,
    std::size_t em_bits,
    std::span<const std::uint8_t> explicit_salt) {
    constexpr std::size_t h_len = 32;
    constexpr std::size_t s_len = 32;
    const std::size_t em_len = (em_bits + 7) / 8;
    if (em_len < h_len + s_len + 2) return std::nullopt;

    auto m_hash = crypto::Sha256::hash(msg);
    std::array<std::uint8_t, s_len> salt{};
    if (explicit_salt.size() == s_len) {
        std::memcpy(salt.data(), explicit_salt.data(), s_len);
    } else {
        crypto::fill_random(salt);
    }

    std::array<std::uint8_t, 8 + h_len + s_len> m_prime{};
    std::memcpy(m_prime.data() + 8, m_hash.data(), h_len);
    std::memcpy(m_prime.data() + 8 + h_len, salt.data(), s_len);
    auto h = crypto::Sha256::hash(m_prime);

    const std::size_t db_len = em_len - h_len - 1;
    std::vector<std::uint8_t> db(db_len, 0);
    db[db_len - s_len - 1] = 0x01;
    std::memcpy(db.data() + db_len - s_len, salt.data(), s_len);

    auto db_mask = mgf1_sha256(h, db_len);
    for (std::size_t i = 0; i < db_len; ++i) db[i] ^= db_mask[i];

    const std::size_t unused_bits = 8 * em_len - em_bits;
    if (unused_bits > 0) db[0] &= static_cast<std::uint8_t>(0xFFu >> unused_bits);

    std::vector<std::uint8_t> em;
    em.reserve(em_len);
    em.insert(em.end(), db.begin(), db.end());
    em.insert(em.end(), h.begin(), h.end());
    em.push_back(0xBC);
    return em;
}

[[nodiscard]] bool emsa_pss_verify_sha256(
    std::span<const std::uint8_t> msg,
    std::span<const std::uint8_t> em,
    std::size_t em_bits) {
    constexpr std::size_t h_len = 32;
    constexpr std::size_t s_len = 32;
    const std::size_t em_len = (em_bits + 7) / 8;
    if (em.size() != em_len || em_len < h_len + s_len + 2) return false;
    if (em.back() != 0xBC) return false;

    const std::size_t db_len = em_len - h_len - 1;
    const std::size_t unused_bits = 8 * em_len - em_bits;
    if (unused_bits > 0 && (em[0] & static_cast<std::uint8_t>(0xFFu << (8 - unused_bits))) != 0) return false;

    std::span<const std::uint8_t> h(em.data() + db_len, h_len);
    auto db_mask = mgf1_sha256(h, db_len);
    std::vector<std::uint8_t> db(db_len);
    for (std::size_t i = 0; i < db_len; ++i) db[i] = em[i] ^ db_mask[i];
    if (unused_bits > 0) db[0] &= static_cast<std::uint8_t>(0xFFu >> unused_bits);

    const std::size_t ps_len = db_len - s_len - 1;
    for (std::size_t i = 0; i < ps_len; ++i) {
        if (db[i] != 0) return false;
    }
    if (db[ps_len] != 0x01) return false;

    auto m_hash = crypto::Sha256::hash(msg);
    std::array<std::uint8_t, 8 + h_len + s_len> m_prime{};
    std::memcpy(m_prime.data() + 8, m_hash.data(), h_len);
    std::memcpy(m_prime.data() + 8 + h_len, db.data() + ps_len + 1, s_len);
    auto h_prime = crypto::Sha256::hash(m_prime);
    return crypto::fixed_time_equals(h, h_prime);
}

// =============================================================================
// BN254 Field & Pairing Core (ARM64/x86_64 ASM Fp, Jacobian Multi-Miller, Cyclotomic FinalExp)
// =============================================================================
using U256 = std::array<std::uint64_t, 4>;

// BN254 base field prime p = 0x30644e72e131a029b85045b68181585d97816a916871ca8d3c208c16d87cfd47 (< 2^254)
constexpr U256 kBn254P = {
    0x3c208c16d87cfd47ULL, 0x97816a916871ca8dULL, 0xb85045b68181585dULL, 0x30644e72e131a029ULL
};
constexpr U256 kBn254P2x = {
    0x7841182db0f9fa8eULL, 0x2f02d522d0e3951aULL, 0x70a08b6d0302b0bbULL, 0x60c89ce5c2634053ULL
};
constexpr U256 kBn254P4x = {
    0xf082305b61f3f51cULL, 0x5e05aa45a1c72a34ULL, 0xe14116da06056176ULL, 0xc19139cb84c680a6ULL
};
using U512 = std::array<std::uint64_t, 8>;
constexpr U512 kBn254P2 = {
    0x3b5458a2275d69b1ULL, 0xa602072d09eac101ULL, 0x4a50189c6d96cadcULL, 0x04689e957a1242c8ULL,
    0x26edfa5c34c6b38dULL, 0xb00b855116375606ULL, 0x599a6f7c0348d21cULL, 0x0925c4b8763cbf9cULL
};
constexpr U512 kBn254P2_2x = {
    0x76a8b1444ebad362ULL, 0x4c040e5a13d58202ULL, 0x94a03138db2d95b9ULL, 0x08d13d2af4248590ULL,
    0x4ddbf4b8698d671aULL, 0x60170aa22c6eac0cULL, 0xb334def80691a439ULL, 0x124b8970ec797f38ULL
};
constexpr U512 kBn254P2_4x = {
    0xed5162889d75a6c4ULL, 0x98081cb427ab0404ULL, 0x29406271b65b2b72ULL, 0x11a27a55e8490b21ULL,
    0x9bb7e970d31ace34ULL, 0xc02e154458dd5818ULL, 0x6669bdf00d234872ULL, 0x249712e1d8f2fe71ULL
};
constexpr std::uint64_t kBn254PInv = 0x87d20782e4866389ULL;
constexpr U256 kBn254PR1 = {
    0xd35d438dc58f0d9dULL, 0x0a78eb28f5c70b3dULL, 0x666ea36f7879462cULL, 0x0e0a77c19a07df2fULL
};
constexpr U256 kBn254PR2 = {
    0xf32cfc5b538afa89ULL, 0xb5e71911d44501fbULL, 0x47ab1eff0a417ff6ULL, 0x06d89f71cab8351fULL
};
// BN254 scalar field prime r = 0x30644e72e131a029b85045b68181585d2833e84879b9709143e1f593f0000001 (< 2^254)
constexpr U256 kBn254R = {
    0x43e1f593f0000001ULL, 0x2833e84879b97091ULL, 0xb85045b68181585dULL, 0x30644e72e131a029ULL
};
constexpr std::uint64_t kBn254RInv = 0xc2e1f593efffffffULL;
constexpr U256 kBn254RR2 = {
    0x1bb8e645ae216da7ULL, 0x53fe3ab1e35c59e3ULL, 0x8c49833d53bb8085ULL, 0x0216d0b17f4e44a5ULL
};
// BN254 curve parameter u = 4965661367192848881 = 0x44e992b44a6909f1 (63 bits)
[[maybe_unused]] constexpr std::uint64_t kBn254U = 0x44e992b44a6909f1ULL;
// 2-NAF of 6*u + 2 = 29793968203157093288 (66 digits, only 22 non-zero vs 37 in binary!)
constexpr std::array<std::int8_t, 66> kAteLoopNaf = {
    0, 0, 0, 1, 0, 1, 0, -1, 0, 0, -1, 0, 0, 0, 1, 0, 0, -1, 0, -1, 0, 0,
    0, 1, 0, -1, 0, 0, 0, 0, -1, 0, 0, 1, 0, -1, 0, 0, 1, 0, 0, 0, 0, 0,
    -1, 0, 0, -1, 0, 1, 0, -1, 0, 0, 0, -1, 0, -1, 0, 0, 0, 1, 0, -1, 0, 1
};

[[nodiscard]] inline int u256_cmp(const U256& a, const U256& b) noexcept {
    for (int i = 3; i >= 0; --i) {
        if (a[i] < b[i]) return -1;
        if (a[i] > b[i]) return 1;
    }
    return 0;
}

[[nodiscard]] inline bool u256_is_zero(const U256& a) noexcept {
    return (a[0] | a[1] | a[2] | a[3]) == 0;
}

// Both kBn254P and kBn254R are < 2^254, so a + b < 2^255 never overflows 256 bits!
[[maybe_unused]] [[nodiscard]] inline U256 u256_cond_sub_254(const U256& a, const U256& mod) noexcept {
#if defined(__aarch64__)
    std::uint64_t r0 = a[0], r1 = a[1], r2 = a[2], r3 = a[3];
    std::uint64_t d0, d1, d2, d3;
    __asm__ (
        "subs %[d0], %[r0], %[m0]\n\t"
        "sbcs %[d1], %[r1], %[m1]\n\t"
        "sbcs %[d2], %[r2], %[m2]\n\t"
        "sbcs %[d3], %[r3], %[m3]\n\t"
        "csel %[r0], %[d0], %[r0], cs\n\t"
        "csel %[r1], %[d1], %[r1], cs\n\t"
        "csel %[r2], %[d2], %[r2], cs\n\t"
        "csel %[r3], %[d3], %[r3], cs\n\t"
        : [r0] "+&r" (r0), [r1] "+&r" (r1), [r2] "+&r" (r2), [r3] "+&r" (r3),
          [d0] "=&r" (d0), [d1] "=&r" (d1), [d2] "=&r" (d2), [d3] "=&r" (d3)
        : [m0] "r" (mod[0]), [m1] "r" (mod[1]), [m2] "r" (mod[2]), [m3] "r" (mod[3])
        : "cc"
    );
    return {r0, r1, r2, r3};
#elif defined(__x86_64__)
    std::uint64_t r0 = a[0], r1 = a[1], r2 = a[2], r3 = a[3];
    std::uint64_t d0, d1, d2, d3;
    __asm__ (
        "movq %[r0], %[d0]\n\t"
        "movq %[r1], %[d1]\n\t"
        "movq %[r2], %[d2]\n\t"
        "movq %[r3], %[d3]\n\t"
        "subq 0(%[mp]), %[d0]\n\t"
        "sbbq 8(%[mp]), %[d1]\n\t"
        "sbbq 16(%[mp]), %[d2]\n\t"
        "sbbq 24(%[mp]), %[d3]\n\t"
        "cmovncq %[d0], %[r0]\n\t"
        "cmovncq %[d1], %[r1]\n\t"
        "cmovncq %[d2], %[r2]\n\t"
        "cmovncq %[d3], %[r3]\n\t"
        : [r0] "+&r" (r0), [r1] "+&r" (r1), [r2] "+&r" (r2), [r3] "+&r" (r3),
          [d0] "=&r" (d0), [d1] "=&r" (d1), [d2] "=&r" (d2), [d3] "=&r" (d3)
        : [mp] "r" (mod.data()), "m" (mod)
        : "cc"
    );
    return {r0, r1, r2, r3};
#else
    if (u256_cmp(a, mod) < 0) return a;
    U256 s{};
    std::uint64_t borrow = 0;
    for (int i = 0; i < 4; ++i) {
        u128 d = static_cast<u128>(a[i]) - mod[i] - borrow;
        s[i] = static_cast<std::uint64_t>(d);
        borrow = static_cast<std::uint64_t>(d >> 127);
    }
    return s;
#endif
}

[[nodiscard]] inline U256 u256_add_mod_254(const U256& a, const U256& b, const U256& mod) noexcept {
#if defined(__aarch64__)
    std::uint64_t r0 = a[0], r1 = a[1], r2 = a[2], r3 = a[3];
    std::uint64_t d0, d1, d2, d3;
    __asm__ (
        "adds %[r0], %[r0], %[b0]\n\t"
        "adcs %[r1], %[r1], %[b1]\n\t"
        "adcs %[r2], %[r2], %[b2]\n\t"
        "adc  %[r3], %[r3], %[b3]\n\t"
        "subs %[d0], %[r0], %[m0]\n\t"
        "sbcs %[d1], %[r1], %[m1]\n\t"
        "sbcs %[d2], %[r2], %[m2]\n\t"
        "sbcs %[d3], %[r3], %[m3]\n\t"
        "csel %[r0], %[d0], %[r0], cs\n\t"
        "csel %[r1], %[d1], %[r1], cs\n\t"
        "csel %[r2], %[d2], %[r2], cs\n\t"
        "csel %[r3], %[d3], %[r3], cs\n\t"
        : [r0] "+&r" (r0), [r1] "+&r" (r1), [r2] "+&r" (r2), [r3] "+&r" (r3),
          [d0] "=&r" (d0), [d1] "=&r" (d1), [d2] "=&r" (d2), [d3] "=&r" (d3)
        : [b0] "r" (b[0]), [b1] "r" (b[1]), [b2] "r" (b[2]), [b3] "r" (b[3]),
          [m0] "r" (mod[0]), [m1] "r" (mod[1]), [m2] "r" (mod[2]), [m3] "r" (mod[3])
        : "cc"
    );
    return {r0, r1, r2, r3};
#elif defined(__x86_64__)
    std::uint64_t r0 = a[0], r1 = a[1], r2 = a[2], r3 = a[3];
    std::uint64_t d0, d1, d2, d3;
    __asm__ (
        "addq 0(%[bp]), %[r0]\n\t"
        "adcq 8(%[bp]), %[r1]\n\t"
        "adcq 16(%[bp]), %[r2]\n\t"
        "adcq 24(%[bp]), %[r3]\n\t"
        "movq %[r0], %[d0]\n\t"
        "movq %[r1], %[d1]\n\t"
        "movq %[r2], %[d2]\n\t"
        "movq %[r3], %[d3]\n\t"
        "subq 0(%[mp]), %[d0]\n\t"
        "sbbq 8(%[mp]), %[d1]\n\t"
        "sbbq 16(%[mp]), %[d2]\n\t"
        "sbbq 24(%[mp]), %[d3]\n\t"
        "cmovncq %[d0], %[r0]\n\t"
        "cmovncq %[d1], %[r1]\n\t"
        "cmovncq %[d2], %[r2]\n\t"
        "cmovncq %[d3], %[r3]\n\t"
        : [r0] "+&r" (r0), [r1] "+&r" (r1), [r2] "+&r" (r2), [r3] "+&r" (r3),
          [d0] "=&r" (d0), [d1] "=&r" (d1), [d2] "=&r" (d2), [d3] "=&r" (d3)
        : [bp] "r" (b.data()), [mp] "r" (mod.data()), "m" (b), "m" (mod)
        : "cc"
    );
    return {r0, r1, r2, r3};
#else
    U256 s{};
    u128 c = 0;
    for (int i = 0; i < 4; ++i) {
        c += static_cast<u128>(a[i]) + b[i];
        s[i] = static_cast<std::uint64_t>(c);
        c >>= 64;
    }
    return u256_cond_sub_254(s, mod);
#endif
}

[[nodiscard]] inline U256 u256_sub_mod_254(const U256& a, const U256& b, const U256& mod) noexcept {
#if defined(__aarch64__)
    std::uint64_t r0 = a[0], r1 = a[1], r2 = a[2], r3 = a[3];
    std::uint64_t m, t0, t1, t2, t3;
    __asm__ (
        "subs %[r0], %[r0], %[b0]\n\t"
        "sbcs %[r1], %[r1], %[b1]\n\t"
        "sbcs %[r2], %[r2], %[b2]\n\t"
        "sbcs %[r3], %[r3], %[b3]\n\t"
        "sbc  %[m], xzr, xzr\n\t"
        "and  %[t0], %[m0], %[m]\n\t"
        "and  %[t1], %[m1], %[m]\n\t"
        "and  %[t2], %[m2], %[m]\n\t"
        "and  %[t3], %[m3], %[m]\n\t"
        "adds %[r0], %[r0], %[t0]\n\t"
        "adcs %[r1], %[r1], %[t1]\n\t"
        "adcs %[r2], %[r2], %[t2]\n\t"
        "adc  %[r3], %[r3], %[t3]\n\t"
        : [r0] "+&r" (r0), [r1] "+&r" (r1), [r2] "+&r" (r2), [r3] "+&r" (r3),
          [m] "=&r" (m), [t0] "=&r" (t0), [t1] "=&r" (t1), [t2] "=&r" (t2), [t3] "=&r" (t3)
        : [b0] "r" (b[0]), [b1] "r" (b[1]), [b2] "r" (b[2]), [b3] "r" (b[3]),
          [m0] "r" (mod[0]), [m1] "r" (mod[1]), [m2] "r" (mod[2]), [m3] "r" (mod[3])
        : "cc"
    );
    return {r0, r1, r2, r3};
#elif defined(__x86_64__)
    std::uint64_t r0 = a[0], r1 = a[1], r2 = a[2], r3 = a[3];
    std::uint64_t d0, d1, d2, d3, m;
    __asm__ (
        "subq 0(%[bp]), %[r0]\n\t"
        "sbbq 8(%[bp]), %[r1]\n\t"
        "sbbq 16(%[bp]), %[r2]\n\t"
        "sbbq 24(%[bp]), %[r3]\n\t"
        "sbbq %[m], %[m]\n\t"
        "movq %[r0], %[d0]\n\t"
        "movq %[r1], %[d1]\n\t"
        "movq %[r2], %[d2]\n\t"
        "movq %[r3], %[d3]\n\t"
        "addq 0(%[mp]), %[d0]\n\t"
        "adcq 8(%[mp]), %[d1]\n\t"
        "adcq 16(%[mp]), %[d2]\n\t"
        "adcq 24(%[mp]), %[d3]\n\t"
        "testq %[m], %[m]\n\t"
        "cmovnzq %[d0], %[r0]\n\t"
        "cmovnzq %[d1], %[r1]\n\t"
        "cmovnzq %[d2], %[r2]\n\t"
        "cmovnzq %[d3], %[r3]\n\t"
        : [r0] "+&r" (r0), [r1] "+&r" (r1), [r2] "+&r" (r2), [r3] "+&r" (r3),
          [d0] "=&r" (d0), [d1] "=&r" (d1), [d2] "=&r" (d2), [d3] "=&r" (d3), [m] "=&r" (m)
        : [bp] "r" (b.data()), [mp] "r" (mod.data()), "m" (b), "m" (mod)
        : "cc"
    );
    return {r0, r1, r2, r3};
#else
    U256 d{};
    std::uint64_t borrow = 0;
    for (int i = 0; i < 4; ++i) {
        u128 v = static_cast<u128>(a[i]) - b[i] - borrow;
        d[i] = static_cast<std::uint64_t>(v);
        borrow = static_cast<std::uint64_t>(v >> 127);
    }
    if (borrow) {
        u128 c = 0;
        for (int i = 0; i < 4; ++i) {
            c += static_cast<u128>(d[i]) + mod[i];
            d[i] = static_cast<std::uint64_t>(c);
            c >>= 64;
        }
    }
    return d;
#endif
}


[[nodiscard]] inline U256 u256_add_noreduce(const U256& a, const U256& b) noexcept {
    // Requires a + b < 2^256 (always holds for a, b < p < 2^254!)
#if defined(__aarch64__)
    std::uint64_t r0 = a[0], r1 = a[1], r2 = a[2], r3 = a[3];
    __asm__ (
        "adds %[r0], %[r0], %[b0]\n\t"
        "adcs %[r1], %[r1], %[b1]\n\t"
        "adcs %[r2], %[r2], %[b2]\n\t"
        "adc  %[r3], %[r3], %[b3]\n\t"
        : [r0] "+&r" (r0), [r1] "+&r" (r1), [r2] "+&r" (r2), [r3] "+&r" (r3)
        : [b0] "r" (b[0]), [b1] "r" (b[1]), [b2] "r" (b[2]), [b3] "r" (b[3])
        : "cc"
    );
    return {r0, r1, r2, r3};
#else
    u128 c = static_cast<u128>(a[0]) + b[0];
    const std::uint64_t r0 = static_cast<std::uint64_t>(c); c >>= 64;
    c += static_cast<u128>(a[1]) + b[1]; const std::uint64_t r1 = static_cast<std::uint64_t>(c); c >>= 64;
    c += static_cast<u128>(a[2]) + b[2]; const std::uint64_t r2 = static_cast<std::uint64_t>(c); c >>= 64;
    const std::uint64_t r3 = static_cast<std::uint64_t>(c) + a[3] + b[3];
    return {r0, r1, r2, r3};
#endif
}

[[nodiscard]] inline U512 u256_mul_wide_254(const U256& a, const U256& b) noexcept {
#if defined(__aarch64__)
    std::uint64_t t0, t1, t2, t3, t4, t5, t6, t7;
    std::uint64_t lo, hi, c, k;
    __asm__ (
        "mul   %[t0], %[a0], %[b0]\n\t"
        "umulh %[c],  %[a0], %[b0]\n\t"
        "mul   %[lo], %[a0], %[b1]\n\t"
        "umulh %[hi], %[a0], %[b1]\n\t"
        "adds  %[t1], %[lo], %[c]\n\t"
        "mul   %[lo], %[a0], %[b2]\n\t"
        "umulh %[c],  %[a0], %[b2]\n\t"
        "adcs  %[t2], %[lo], %[hi]\n\t"
        "mul   %[lo], %[a0], %[b3]\n\t"
        "umulh %[hi], %[a0], %[b3]\n\t"
        "adcs  %[t3], %[lo], %[c]\n\t"
        "adc   %[t4], %[hi], xzr\n\t"

        "mul   %[lo], %[a1], %[b0]\n\t"
        "mul   %[hi], %[a1], %[b1]\n\t"
        "mul   %[c],  %[a1], %[b2]\n\t"
        "mul   %[k],  %[a1], %[b3]\n\t"
        "adds  %[t1], %[t1], %[lo]\n\t"
        "adcs  %[t2], %[t2], %[hi]\n\t"
        "adcs  %[t3], %[t3], %[c]\n\t"
        "adcs  %[t4], %[t4], %[k]\n\t"
        "adc   %[t5], xzr,   xzr\n\t"
        "umulh %[lo], %[a1], %[b0]\n\t"
        "umulh %[hi], %[a1], %[b1]\n\t"
        "umulh %[c],  %[a1], %[b2]\n\t"
        "umulh %[k],  %[a1], %[b3]\n\t"
        "adds  %[t2], %[t2], %[lo]\n\t"
        "adcs  %[t3], %[t3], %[hi]\n\t"
        "adcs  %[t4], %[t4], %[c]\n\t"
        "adc   %[t5], %[t5], %[k]\n\t"

        "mul   %[lo], %[a2], %[b0]\n\t"
        "mul   %[hi], %[a2], %[b1]\n\t"
        "mul   %[c],  %[a2], %[b2]\n\t"
        "mul   %[k],  %[a2], %[b3]\n\t"
        "adds  %[t2], %[t2], %[lo]\n\t"
        "adcs  %[t3], %[t3], %[hi]\n\t"
        "adcs  %[t4], %[t4], %[c]\n\t"
        "adcs  %[t5], %[t5], %[k]\n\t"
        "adc   %[t6], xzr,   xzr\n\t"
        "umulh %[lo], %[a2], %[b0]\n\t"
        "umulh %[hi], %[a2], %[b1]\n\t"
        "umulh %[c],  %[a2], %[b2]\n\t"
        "umulh %[k],  %[a2], %[b3]\n\t"
        "adds  %[t3], %[t3], %[lo]\n\t"
        "adcs  %[t4], %[t4], %[hi]\n\t"
        "adcs  %[t5], %[t5], %[c]\n\t"
        "adc   %[t6], %[t6], %[k]\n\t"

        "mul   %[lo], %[a3], %[b0]\n\t"
        "mul   %[hi], %[a3], %[b1]\n\t"
        "mul   %[c],  %[a3], %[b2]\n\t"
        "mul   %[k],  %[a3], %[b3]\n\t"
        "adds  %[t3], %[t3], %[lo]\n\t"
        "adcs  %[t4], %[t4], %[hi]\n\t"
        "adcs  %[t5], %[t5], %[c]\n\t"
        "adcs  %[t6], %[t6], %[k]\n\t"
        "adc   %[t7], xzr,   xzr\n\t"
        "umulh %[lo], %[a3], %[b0]\n\t"
        "umulh %[hi], %[a3], %[b1]\n\t"
        "umulh %[c],  %[a3], %[b2]\n\t"
        "umulh %[k],  %[a3], %[b3]\n\t"
        "adds  %[t4], %[t4], %[lo]\n\t"
        "adcs  %[t5], %[t5], %[hi]\n\t"
        "adcs  %[t6], %[t6], %[c]\n\t"
        "adc   %[t7], %[t7], %[k]\n\t"
        : [t0] "=&r" (t0), [t1] "=&r" (t1), [t2] "=&r" (t2), [t3] "=&r" (t3),
          [t4] "=&r" (t4), [t5] "=&r" (t5), [t6] "=&r" (t6), [t7] "=&r" (t7),
          [lo] "=&r" (lo), [hi] "=&r" (hi), [c] "=&r" (c), [k] "=&r" (k)
        : [a0] "r" (a[0]), [a1] "r" (a[1]), [a2] "r" (a[2]), [a3] "r" (a[3]),
          [b0] "r" (b[0]), [b1] "r" (b[1]), [b2] "r" (b[2]), [b3] "r" (b[3])
        : "cc"
    );
    return {t0, t1, t2, t3, t4, t5, t6, t7};
#else
    U512 t{};
    u128 c = static_cast<u128>(a[0]) * b[0]; t[0] = static_cast<std::uint64_t>(c); c >>= 64;
    c += static_cast<u128>(a[0]) * b[1];     t[1] = static_cast<std::uint64_t>(c); c >>= 64;
    c += static_cast<u128>(a[0]) * b[2];     t[2] = static_cast<std::uint64_t>(c); c >>= 64;
    c += static_cast<u128>(a[0]) * b[3];     t[3] = static_cast<std::uint64_t>(c); t[4] = static_cast<std::uint64_t>(c >> 64);

    c = static_cast<u128>(a[1]) * b[0] + t[1]; t[1] = static_cast<std::uint64_t>(c); c >>= 64;
    c += static_cast<u128>(a[1]) * b[1] + t[2]; t[2] = static_cast<std::uint64_t>(c); c >>= 64;
    c += static_cast<u128>(a[1]) * b[2] + t[3]; t[3] = static_cast<std::uint64_t>(c); c >>= 64;
    c += static_cast<u128>(a[1]) * b[3] + t[4]; t[4] = static_cast<std::uint64_t>(c); t[5] = static_cast<std::uint64_t>(c >> 64);

    c = static_cast<u128>(a[2]) * b[0] + t[2]; t[2] = static_cast<std::uint64_t>(c); c >>= 64;
    c += static_cast<u128>(a[2]) * b[1] + t[3]; t[3] = static_cast<std::uint64_t>(c); c >>= 64;
    c += static_cast<u128>(a[2]) * b[2] + t[4]; t[4] = static_cast<std::uint64_t>(c); c >>= 64;
    c += static_cast<u128>(a[2]) * b[3] + t[5]; t[5] = static_cast<std::uint64_t>(c); t[6] = static_cast<std::uint64_t>(c >> 64);

    c = static_cast<u128>(a[3]) * b[0] + t[3]; t[3] = static_cast<std::uint64_t>(c); c >>= 64;
    c += static_cast<u128>(a[3]) * b[1] + t[4]; t[4] = static_cast<std::uint64_t>(c); c >>= 64;
    c += static_cast<u128>(a[3]) * b[2] + t[5]; t[5] = static_cast<std::uint64_t>(c); c >>= 64;
    c += static_cast<u128>(a[3]) * b[3] + t[6]; t[6] = static_cast<std::uint64_t>(c); t[7] = static_cast<std::uint64_t>(c >> 64);
    return t;
#endif
}

[[nodiscard]] inline U512 u256_sqr_wide_254(const U256& a) noexcept {
#if defined(__aarch64__)
    std::uint64_t r0, r1, r2, r3, r4, r5, r6, r7;
    std::uint64_t lo, hi, c, k;
    __asm__ (
        "mul   %[r1], %[a0], %[a1]\n\t"
        "umulh %[c],  %[a0], %[a1]\n\t"
        "mul   %[lo], %[a0], %[a2]\n\t"
        "umulh %[hi], %[a0], %[a2]\n\t"
        "adds  %[r2], %[lo], %[c]\n\t"
        "mul   %[lo], %[a0], %[a3]\n\t"
        "umulh %[c],  %[a0], %[a3]\n\t"
        "adcs  %[r3], %[lo], %[hi]\n\t"
        "adc   %[r4], %[c],  xzr\n\t"

        "mul   %[lo], %[a1], %[a2]\n\t"
        "mul   %[hi], %[a1], %[a3]\n\t"
        "adds  %[r3], %[r3], %[lo]\n\t"
        "adcs  %[r4], %[r4], %[hi]\n\t"
        "adc   %[r5], xzr,   xzr\n\t"
        "umulh %[lo], %[a1], %[a2]\n\t"
        "umulh %[hi], %[a1], %[a3]\n\t"
        "adds  %[r4], %[r4], %[lo]\n\t"
        "adc   %[r5], %[r5], %[hi]\n\t"

        "mul   %[lo], %[a2], %[a3]\n\t"
        "umulh %[hi], %[a2], %[a3]\n\t"
        "adds  %[r5], %[r5], %[lo]\n\t"
        "adc   %[r6], %[hi], xzr\n\t"

        "adds  %[r1], %[r1], %[r1]\n\t"
        "adcs  %[r2], %[r2], %[r2]\n\t"
        "adcs  %[r3], %[r3], %[r3]\n\t"
        "adcs  %[r4], %[r4], %[r4]\n\t"
        "adcs  %[r5], %[r5], %[r5]\n\t"
        "adcs  %[r6], %[r6], %[r6]\n\t"
        "adc   %[r7], xzr,   xzr\n\t"

        "mul   %[r0], %[a0], %[a0]\n\t"
        "umulh %[lo], %[a0], %[a0]\n\t"
        "mul   %[hi], %[a1], %[a1]\n\t"
        "umulh %[c],  %[a1], %[a1]\n\t"
        "adds  %[r1], %[r1], %[lo]\n\t"
        "adcs  %[r2], %[r2], %[hi]\n\t"
        "mul   %[lo], %[a2], %[a2]\n\t"
        "umulh %[hi], %[a2], %[a2]\n\t"
        "adcs  %[r3], %[r3], %[c]\n\t"
        "adcs  %[r4], %[r4], %[lo]\n\t"
        "mul   %[c],  %[a3], %[a3]\n\t"
        "umulh %[k],  %[a3], %[a3]\n\t"
        "adcs  %[r5], %[r5], %[hi]\n\t"
        "adcs  %[r6], %[r6], %[c]\n\t"
        "adc   %[r7], %[r7], %[k]\n\t"
        : [r0] "=&r" (r0), [r1] "=&r" (r1), [r2] "=&r" (r2), [r3] "=&r" (r3),
          [r4] "=&r" (r4), [r5] "=&r" (r5), [r6] "=&r" (r6), [r7] "=&r" (r7),
          [lo] "=&r" (lo), [hi] "=&r" (hi), [c] "=&r" (c), [k] "=&r" (k)
        : [a0] "r" (a[0]), [a1] "r" (a[1]), [a2] "r" (a[2]), [a3] "r" (a[3])
        : "cc"
    );
    return {r0, r1, r2, r3, r4, r5, r6, r7};
#else
    u128 c = static_cast<u128>(a[0]) * a[1];
    std::uint64_t r1 = static_cast<std::uint64_t>(c); c >>= 64;
    c += static_cast<u128>(a[0]) * a[2];
    std::uint64_t r2 = static_cast<std::uint64_t>(c); c >>= 64;
    c += static_cast<u128>(a[0]) * a[3];
    std::uint64_t r3 = static_cast<std::uint64_t>(c);
    std::uint64_t r4 = static_cast<std::uint64_t>(c >> 64);

    c = static_cast<u128>(a[1]) * a[2] + r3;
    r3 = static_cast<std::uint64_t>(c); c >>= 64;
    c += static_cast<u128>(a[1]) * a[3] + r4;
    r4 = static_cast<std::uint64_t>(c);
    std::uint64_t r5 = static_cast<std::uint64_t>(c >> 64);

    c = static_cast<u128>(a[2]) * a[3] + r5;
    r5 = static_cast<std::uint64_t>(c);
    std::uint64_t r6 = static_cast<std::uint64_t>(c >> 64);

    std::uint64_t r7 = r6 >> 63;
    r6 = (r6 << 1) | (r5 >> 63);
    r5 = (r5 << 1) | (r4 >> 63);
    r4 = (r4 << 1) | (r3 >> 63);
    r3 = (r3 << 1) | (r2 >> 63);
    r2 = (r2 << 1) | (r1 >> 63);
    r1 = r1 << 1;

    c = static_cast<u128>(a[0]) * a[0];
    const std::uint64_t r0 = static_cast<std::uint64_t>(c); c >>= 64;
    c += r1; r1 = static_cast<std::uint64_t>(c); c >>= 64;
    c += static_cast<u128>(a[1]) * a[1] + r2; r2 = static_cast<std::uint64_t>(c); c >>= 64;
    c += r3; r3 = static_cast<std::uint64_t>(c); c >>= 64;
    c += static_cast<u128>(a[2]) * a[2] + r4; r4 = static_cast<std::uint64_t>(c); c >>= 64;
    c += r5; r5 = static_cast<std::uint64_t>(c); c >>= 64;
    c += static_cast<u128>(a[3]) * a[3] + r6; r6 = static_cast<std::uint64_t>(c); c >>= 64;
    r7 += static_cast<std::uint64_t>(c);
    return {r0, r1, r2, r3, r4, r5, r6, r7};
#endif
}

// Fast 4-limb deferred-carry Montgomery reduction of 512-bit w (< mod * 2^256, mod < 2^254 => zero w7 overflow!)
// Rounds 0..3 stay entirely inside (w0..w3) with zero carry propagation to (w4..w7) until the single final add!
[[nodiscard]] inline U256 mont_reduce_254(U512 w, const U256& mod, std::uint64_t inv) noexcept {
#if defined(__aarch64__)
    std::uint64_t w0 = w[0], w1 = w[1], w2 = w[2], w3 = w[3];
    std::uint64_t q, lo, hi, c, k;
    __asm__ (
        // Round 0: (w0, w1, w2, w3) -> (w1, w2, w3, w0)
        "mul   %[q],  %[w0], %[inv]\n\t"
        "mul   %[lo], %[q],  %[m0]\n\t"
        "mul   %[hi], %[q],  %[m1]\n\t"
        "mul   %[c],  %[q],  %[m2]\n\t"
        "mul   %[k],  %[q],  %[m3]\n\t"
        "adds  xzr,   %[w0], %[lo]\n\t"
        "adcs  %[w1], %[w1], %[hi]\n\t"
        "adcs  %[w2], %[w2], %[c]\n\t"
        "adcs  %[w3], %[w3], %[k]\n\t"
        "adc   %[w0], xzr,   xzr\n\t"
        "umulh %[lo], %[q],  %[m0]\n\t"
        "umulh %[hi], %[q],  %[m1]\n\t"
        "umulh %[c],  %[q],  %[m2]\n\t"
        "umulh %[k],  %[q],  %[m3]\n\t"
        "adds  %[w1], %[w1], %[lo]\n\t"
        "adcs  %[w2], %[w2], %[hi]\n\t"
        "adcs  %[w3], %[w3], %[c]\n\t"
        "adc   %[w0], %[w0], %[k]\n\t"
        // Round 1: (w1, w2, w3, w0) -> (w2, w3, w0, w1)
        "mul   %[q],  %[w1], %[inv]\n\t"
        "mul   %[lo], %[q],  %[m0]\n\t"
        "mul   %[hi], %[q],  %[m1]\n\t"
        "mul   %[c],  %[q],  %[m2]\n\t"
        "mul   %[k],  %[q],  %[m3]\n\t"
        "adds  xzr,   %[w1], %[lo]\n\t"
        "adcs  %[w2], %[w2], %[hi]\n\t"
        "adcs  %[w3], %[w3], %[c]\n\t"
        "adcs  %[w0], %[w0], %[k]\n\t"
        "adc   %[w1], xzr,   xzr\n\t"
        "umulh %[lo], %[q],  %[m0]\n\t"
        "umulh %[hi], %[q],  %[m1]\n\t"
        "umulh %[c],  %[q],  %[m2]\n\t"
        "umulh %[k],  %[q],  %[m3]\n\t"
        "adds  %[w2], %[w2], %[lo]\n\t"
        "adcs  %[w3], %[w3], %[hi]\n\t"
        "adcs  %[w0], %[w0], %[c]\n\t"
        "adc   %[w1], %[w1], %[k]\n\t"
        // Round 2: (w2, w3, w0, w1) -> (w3, w0, w1, w2)
        "mul   %[q],  %[w2], %[inv]\n\t"
        "mul   %[lo], %[q],  %[m0]\n\t"
        "mul   %[hi], %[q],  %[m1]\n\t"
        "mul   %[c],  %[q],  %[m2]\n\t"
        "mul   %[k],  %[q],  %[m3]\n\t"
        "adds  xzr,   %[w2], %[lo]\n\t"
        "adcs  %[w3], %[w3], %[hi]\n\t"
        "adcs  %[w0], %[w0], %[c]\n\t"
        "adcs  %[w1], %[w1], %[k]\n\t"
        "adc   %[w2], xzr,   xzr\n\t"
        "umulh %[lo], %[q],  %[m0]\n\t"
        "umulh %[hi], %[q],  %[m1]\n\t"
        "umulh %[c],  %[q],  %[m2]\n\t"
        "umulh %[k],  %[q],  %[m3]\n\t"
        "adds  %[w3], %[w3], %[lo]\n\t"
        "adcs  %[w0], %[w0], %[hi]\n\t"
        "adcs  %[w1], %[w1], %[c]\n\t"
        "adc   %[w2], %[w2], %[k]\n\t"
        // Round 3: (w3, w0, w1, w2) -> (w0, w1, w2, w3)
        "mul   %[q],  %[w3], %[inv]\n\t"
        "mul   %[lo], %[q],  %[m0]\n\t"
        "mul   %[hi], %[q],  %[m1]\n\t"
        "mul   %[c],  %[q],  %[m2]\n\t"
        "mul   %[k],  %[q],  %[m3]\n\t"
        "adds  xzr,   %[w3], %[lo]\n\t"
        "adcs  %[w0], %[w0], %[hi]\n\t"
        "adcs  %[w1], %[w1], %[c]\n\t"
        "adcs  %[w2], %[w2], %[k]\n\t"
        "adc   %[w3], xzr,   xzr\n\t"
        "umulh %[lo], %[q],  %[m0]\n\t"
        "umulh %[hi], %[q],  %[m1]\n\t"
        "umulh %[c],  %[q],  %[m2]\n\t"
        "umulh %[k],  %[q],  %[m3]\n\t"
        "adds  %[w0], %[w0], %[lo]\n\t"
        "adcs  %[w1], %[w1], %[hi]\n\t"
        "adcs  %[w2], %[w2], %[c]\n\t"
        "adc   %[w3], %[w3], %[k]\n\t"
        // Single add of upper 256 bits (w4..w7) + branchless conditional sub mod (< 2*mod < 2^255)
        "adds  %[w0], %[w0], %[w4]\n\t"
        "adcs  %[w1], %[w1], %[w5]\n\t"
        "adcs  %[w2], %[w2], %[w6]\n\t"
        "adc   %[w3], %[w3], %[w7]\n\t"
        "subs  %[lo], %[w0], %[m0]\n\t"
        "sbcs  %[hi], %[w1], %[m1]\n\t"
        "sbcs  %[c],  %[w2], %[m2]\n\t"
        "sbcs  %[k],  %[w3], %[m3]\n\t"
        "csel  %[w0], %[lo], %[w0], cs\n\t"
        "csel  %[w1], %[hi], %[w1], cs\n\t"
        "csel  %[w2], %[c],  %[w2], cs\n\t"
        "csel  %[w3], %[k],  %[w3], cs\n\t"
        : [w0] "+&r" (w0), [w1] "+&r" (w1), [w2] "+&r" (w2), [w3] "+&r" (w3),
          [q] "=&r" (q), [lo] "=&r" (lo), [hi] "=&r" (hi), [c] "=&r" (c), [k] "=&r" (k)
        : [w4] "r" (w[4]), [w5] "r" (w[5]), [w6] "r" (w[6]), [w7] "r" (w[7]),
          [m0] "r" (mod[0]), [m1] "r" (mod[1]), [m2] "r" (mod[2]), [m3] "r" (mod[3]),
          [inv] "r" (inv)
        : "cc"
    );
    return {w0, w1, w2, w3};
#else
    std::uint64_t r0 = w[0], r1 = w[1], r2 = w[2], r3 = w[3];
    for (int i = 0; i < 4; ++i) {
        const std::uint64_t m = r0 * inv;
        u128 k = static_cast<u128>(m) * mod[0] + r0;
        k >>= 64;
        k += static_cast<u128>(m) * mod[1] + r1; r0 = static_cast<std::uint64_t>(k); k >>= 64;
        k += static_cast<u128>(m) * mod[2] + r2; r1 = static_cast<std::uint64_t>(k); k >>= 64;
        k += static_cast<u128>(m) * mod[3] + r3; r2 = static_cast<std::uint64_t>(k);
        r3 = static_cast<std::uint64_t>(k >> 64);
    }
    u128 c = static_cast<u128>(r0) + w[4]; r0 = static_cast<std::uint64_t>(c); c >>= 64;
    c += static_cast<u128>(r1) + w[5]; r1 = static_cast<std::uint64_t>(c); c >>= 64;
    c += static_cast<u128>(r2) + w[6]; r2 = static_cast<std::uint64_t>(c); c >>= 64;
    r3 = static_cast<std::uint64_t>(c) + r3 + w[7];
    return u256_cond_sub_254(U256{r0, r1, r2, r3}, mod);
#endif
}

[[nodiscard]] inline U512 u512_add_exact(const U512& a, const U512& b) noexcept {
#if defined(__aarch64__)
    std::uint64_t r0 = a[0], r1 = a[1], r2 = a[2], r3 = a[3];
    std::uint64_t r4 = a[4], r5 = a[5], r6 = a[6], r7 = a[7];
    __asm__ (
        "adds %[r0], %[r0], %[b0]\n\t"
        "adcs %[r1], %[r1], %[b1]\n\t"
        "adcs %[r2], %[r2], %[b2]\n\t"
        "adcs %[r3], %[r3], %[b3]\n\t"
        "adcs %[r4], %[r4], %[b4]\n\t"
        "adcs %[r5], %[r5], %[b5]\n\t"
        "adcs %[r6], %[r6], %[b6]\n\t"
        "adc  %[r7], %[r7], %[b7]\n\t"
        : [r0] "+&r" (r0), [r1] "+&r" (r1), [r2] "+&r" (r2), [r3] "+&r" (r3),
          [r4] "+&r" (r4), [r5] "+&r" (r5), [r6] "+&r" (r6), [r7] "+&r" (r7)
        : [b0] "r" (b[0]), [b1] "r" (b[1]), [b2] "r" (b[2]), [b3] "r" (b[3]),
          [b4] "r" (b[4]), [b5] "r" (b[5]), [b6] "r" (b[6]), [b7] "r" (b[7])
        : "cc"
    );
    return {r0, r1, r2, r3, r4, r5, r6, r7};
#else
    U512 r{};
    u128 c = 0;
    for (std::size_t i = 0; i < 8; ++i) {
        c += static_cast<u128>(a[i]) + b[i];
        r[i] = static_cast<std::uint64_t>(c);
        c >>= 64;
    }
    return r;
#endif
}

[[nodiscard]] inline U512 u512_add_mod_pR(const U512& a, const U512& b) noexcept {
    U512 r = u512_add_exact(a, b);
    const U256 hi = u256_cond_sub_254(U256{r[4], r[5], r[6], r[7]}, kBn254P);
    r[4] = hi[0]; r[5] = hi[1]; r[6] = hi[2]; r[7] = hi[3];
    return r;
}

[[nodiscard]] inline U512 u512_cond_sub(const U512& a, const U512& sub_val) noexcept {
#if defined(__aarch64__)
    std::uint64_t r0 = a[0], r1 = a[1], r2 = a[2], r3 = a[3];
    std::uint64_t r4 = a[4], r5 = a[5], r6 = a[6], r7 = a[7];
    std::uint64_t d0, d1, d2, d3, d4, d5, d6, d7;
    __asm__ (
        "subs %[d0], %[r0], %[s0]\n\t"
        "sbcs %[d1], %[r1], %[s1]\n\t"
        "sbcs %[d2], %[r2], %[s2]\n\t"
        "sbcs %[d3], %[r3], %[s3]\n\t"
        "sbcs %[d4], %[r4], %[s4]\n\t"
        "sbcs %[d5], %[r5], %[s5]\n\t"
        "sbcs %[d6], %[r6], %[s6]\n\t"
        "sbcs %[d7], %[r7], %[s7]\n\t"
        "csel %[r0], %[d0], %[r0], cs\n\t"
        "csel %[r1], %[d1], %[r1], cs\n\t"
        "csel %[r2], %[d2], %[r2], cs\n\t"
        "csel %[r3], %[d3], %[r3], cs\n\t"
        "csel %[r4], %[d4], %[r4], cs\n\t"
        "csel %[r5], %[d5], %[r5], cs\n\t"
        "csel %[r6], %[d6], %[r6], cs\n\t"
        "csel %[r7], %[d7], %[r7], cs\n\t"
        : [r0] "+&r" (r0), [r1] "+&r" (r1), [r2] "+&r" (r2), [r3] "+&r" (r3),
          [r4] "+&r" (r4), [r5] "+&r" (r5), [r6] "+&r" (r6), [r7] "+&r" (r7),
          [d0] "=&r" (d0), [d1] "=&r" (d1), [d2] "=&r" (d2), [d3] "=&r" (d3),
          [d4] "=&r" (d4), [d5] "=&r" (d5), [d6] "=&r" (d6), [d7] "=&r" (d7)
        : [s0] "r" (sub_val[0]), [s1] "r" (sub_val[1]), [s2] "r" (sub_val[2]), [s3] "r" (sub_val[3]),
          [s4] "r" (sub_val[4]), [s5] "r" (sub_val[5]), [s6] "r" (sub_val[6]), [s7] "r" (sub_val[7])
        : "cc"
    );
    return {r0, r1, r2, r3, r4, r5, r6, r7};
#else
    U512 d{};
    std::uint64_t bw = 0;
    for (std::size_t i = 0; i < 8; ++i) {
        const u128 v = static_cast<u128>(a[i]) - sub_val[i] - bw;
        d[i] = static_cast<std::uint64_t>(v);
        bw = static_cast<std::uint64_t>(v >> 127);
    }
    return bw ? a : d;
#endif
}

// Computes 9 * a = (a << 3) + a in U512 (requires a < 2*p^2 => 9*a < 18*p^2 < 0.65 * 2^512, zero overflow!)
[[nodiscard]] inline U512 u512_mul9_exact(const U512& a) noexcept {
    U512 shl3{
        a[0] << 3,
        (a[1] << 3) | (a[0] >> 61),
        (a[2] << 3) | (a[1] >> 61),
        (a[3] << 3) | (a[2] >> 61),
        (a[4] << 3) | (a[3] >> 61),
        (a[5] << 3) | (a[4] >> 61),
        (a[6] << 3) | (a[5] >> 61),
        (a[7] << 3) | (a[6] >> 61),
    };
    return u512_add_exact(shl3, a);
}

// Reduces upper 4 limbs of a U512 (< 5 * p * 2^256) modulo p so the U512 is strictly < p * 2^256!
[[nodiscard]] inline U512 u512_reduce_hi_5p(U512 a) noexcept {
    U256 hi{a[4], a[5], a[6], a[7]};
    hi = u256_cond_sub_254(hi, kBn254P4x);
    hi = u256_cond_sub_254(hi, kBn254P2x);
    hi = u256_cond_sub_254(hi, kBn254P);
    a[4] = hi[0]; a[5] = hi[1]; a[6] = hi[2]; a[7] = hi[3];
    return a;
}

[[nodiscard]] inline U512 u512_sub_mod_pR(const U512& a, const U512& b, const U256& mod) noexcept {
    // Computes (a - b) mod (mod * 2^256) for 0 <= a, b < mod * 2^256
#if defined(__aarch64__)
    std::uint64_t r0 = a[0], r1 = a[1], r2 = a[2], r3 = a[3];
    std::uint64_t r4 = a[4], r5 = a[5], r6 = a[6], r7 = a[7];
    std::uint64_t m, t0, t1, t2, t3;
    __asm__ (
        "subs %[r0], %[r0], %[b0]\n\t"
        "sbcs %[r1], %[r1], %[b1]\n\t"
        "sbcs %[r2], %[r2], %[b2]\n\t"
        "sbcs %[r3], %[r3], %[b3]\n\t"
        "sbcs %[r4], %[r4], %[b4]\n\t"
        "sbcs %[r5], %[r5], %[b5]\n\t"
        "sbcs %[r6], %[r6], %[b6]\n\t"
        "sbcs %[r7], %[r7], %[b7]\n\t"
        "sbc  %[m],  xzr,   xzr\n\t"
        "and  %[t0], %[m0], %[m]\n\t"
        "and  %[t1], %[m1], %[m]\n\t"
        "and  %[t2], %[m2], %[m]\n\t"
        "and  %[t3], %[m3], %[m]\n\t"
        "adds %[r4], %[r4], %[t0]\n\t"
        "adcs %[r5], %[r5], %[t1]\n\t"
        "adcs %[r6], %[r6], %[t2]\n\t"
        "adc  %[r7], %[r7], %[t3]\n\t"
        : [r0] "+&r" (r0), [r1] "+&r" (r1), [r2] "+&r" (r2), [r3] "+&r" (r3),
          [r4] "+&r" (r4), [r5] "+&r" (r5), [r6] "+&r" (r6), [r7] "+&r" (r7),
          [m] "=&r" (m), [t0] "=&r" (t0), [t1] "=&r" (t1), [t2] "=&r" (t2), [t3] "=&r" (t3)
        : [b0] "r" (b[0]), [b1] "r" (b[1]), [b2] "r" (b[2]), [b3] "r" (b[3]),
          [b4] "r" (b[4]), [b5] "r" (b[5]), [b6] "r" (b[6]), [b7] "r" (b[7]),
          [m0] "r" (mod[0]), [m1] "r" (mod[1]), [m2] "r" (mod[2]), [m3] "r" (mod[3])
        : "cc"
    );
    return {r0, r1, r2, r3, r4, r5, r6, r7};
#else
    U512 r{};
    std::uint64_t bw = 0;
    for (std::size_t i = 0; i < 8; ++i) {
        const u128 d = static_cast<u128>(a[i]) - b[i] - bw;
        r[i] = static_cast<std::uint64_t>(d);
        bw = static_cast<std::uint64_t>(d >> 127);
    }
    if (bw) {
        u128 c = 0;
        for (std::size_t i = 0; i < 4; ++i) {
            c += static_cast<u128>(r[i + 4]) + mod[i];
            r[i + 4] = static_cast<std::uint64_t>(c);
            c >>= 64;
        }
    }
    return r;
#endif
}

[[nodiscard]] inline U512 u512_sub_exact(const U512& a, const U512& b) noexcept {
#if defined(__aarch64__)
    std::uint64_t r0 = a[0], r1 = a[1], r2 = a[2], r3 = a[3];
    std::uint64_t r4 = a[4], r5 = a[5], r6 = a[6], r7 = a[7];
    __asm__ (
        "subs %[r0], %[r0], %[b0]\n\t"
        "sbcs %[r1], %[r1], %[b1]\n\t"
        "sbcs %[r2], %[r2], %[b2]\n\t"
        "sbcs %[r3], %[r3], %[b3]\n\t"
        "sbcs %[r4], %[r4], %[b4]\n\t"
        "sbcs %[r5], %[r5], %[b5]\n\t"
        "sbcs %[r6], %[r6], %[b6]\n\t"
        "sbc  %[r7], %[r7], %[b7]\n\t"
        : [r0] "+&r" (r0), [r1] "+&r" (r1), [r2] "+&r" (r2), [r3] "+&r" (r3),
          [r4] "+&r" (r4), [r5] "+&r" (r5), [r6] "+&r" (r6), [r7] "+&r" (r7)
        : [b0] "r" (b[0]), [b1] "r" (b[1]), [b2] "r" (b[2]), [b3] "r" (b[3]),
          [b4] "r" (b[4]), [b5] "r" (b[5]), [b6] "r" (b[6]), [b7] "r" (b[7])
        : "cc"
    );
    return {r0, r1, r2, r3, r4, r5, r6, r7};
#else
    U512 r{};
    std::uint64_t bw = 0;
    for (std::size_t i = 0; i < 8; ++i) {
        const u128 d = static_cast<u128>(a[i]) - b[i] - bw;
        r[i] = static_cast<std::uint64_t>(d);
        bw = static_cast<std::uint64_t>(d >> 127);
    }
    return r;
#endif
}

// Fused 4-limb CIOS Montgomery multiplication for 254-bit prime moduli (< 0.19 * 2^256 => zero t5 overflow!)
[[nodiscard]] inline U256 mont_mul_254(const U256& a, const U256& b, const U256& mod, std::uint64_t inv) noexcept {
#if defined(__aarch64__)
    std::uint64_t t0, t1, t2, t3, t4;
    std::uint64_t lo, hi, c, k, q;
    const std::uint64_t b0 = b[0], b1 = b[1], b2 = b[2], b3 = b[3];
    const std::uint64_t m0 = mod[0], m1 = mod[1], m2 = mod[2], m3 = mod[3];
    __asm__ (
        // Iteration 0
        "ldr   %[q],  [%[ap], #0]\n\t"
        "mul   %[t0], %[q],  %[b0]\n\t"
        "umulh %[c],  %[q],  %[b0]\n\t"
        "mul   %[lo], %[q],  %[b1]\n\t"
        "umulh %[hi], %[q],  %[b1]\n\t"
        "adds  %[t1], %[lo], %[c]\n\t"
        "mul   %[lo], %[q],  %[b2]\n\t"
        "umulh %[c],  %[q],  %[b2]\n\t"
        "adcs  %[t2], %[lo], %[hi]\n\t"
        "mul   %[lo], %[q],  %[b3]\n\t"
        "umulh %[hi], %[q],  %[b3]\n\t"
        "adcs  %[t3], %[lo], %[c]\n\t"
        "adc   %[t4], %[hi], xzr\n\t"
        "mul   %[q],  %[t0], %[inv]\n\t"
        "mul   %[lo], %[q],  %[m0]\n\t"
        "mul   %[hi], %[q],  %[m1]\n\t"
        "mul   %[c],  %[q],  %[m2]\n\t"
        "mul   %[k],  %[q],  %[m3]\n\t"
        "adds  xzr,   %[t0], %[lo]\n\t"
        "adcs  %[t0], %[t1], %[hi]\n\t"
        "adcs  %[t1], %[t2], %[c]\n\t"
        "adcs  %[t2], %[t3], %[k]\n\t"
        "adc   %[t3], %[t4], xzr\n\t"
        "umulh %[lo], %[q],  %[m0]\n\t"
        "umulh %[hi], %[q],  %[m1]\n\t"
        "umulh %[c],  %[q],  %[m2]\n\t"
        "umulh %[k],  %[q],  %[m3]\n\t"
        "adds  %[t0], %[t0], %[lo]\n\t"
        "adcs  %[t1], %[t1], %[hi]\n\t"
        "adcs  %[t2], %[t2], %[c]\n\t"
        "adc   %[t3], %[t3], %[k]\n\t"
        // Iteration 1
        "ldr   %[q],  [%[ap], #8]\n\t"
        "mul   %[lo], %[q],  %[b0]\n\t"
        "mul   %[hi], %[q],  %[b1]\n\t"
        "mul   %[c],  %[q],  %[b2]\n\t"
        "mul   %[k],  %[q],  %[b3]\n\t"
        "adds  %[t0], %[t0], %[lo]\n\t"
        "adcs  %[t1], %[t1], %[hi]\n\t"
        "adcs  %[t2], %[t2], %[c]\n\t"
        "adcs  %[t3], %[t3], %[k]\n\t"
        "adc   %[t4], xzr,   xzr\n\t"
        "umulh %[lo], %[q],  %[b0]\n\t"
        "umulh %[hi], %[q],  %[b1]\n\t"
        "umulh %[c],  %[q],  %[b2]\n\t"
        "umulh %[k],  %[q],  %[b3]\n\t"
        "adds  %[t1], %[t1], %[lo]\n\t"
        "adcs  %[t2], %[t2], %[hi]\n\t"
        "adcs  %[t3], %[t3], %[c]\n\t"
        "adc   %[t4], %[t4], %[k]\n\t"
        "mul   %[q],  %[t0], %[inv]\n\t"
        "mul   %[lo], %[q],  %[m0]\n\t"
        "mul   %[hi], %[q],  %[m1]\n\t"
        "mul   %[c],  %[q],  %[m2]\n\t"
        "mul   %[k],  %[q],  %[m3]\n\t"
        "adds  xzr,   %[t0], %[lo]\n\t"
        "adcs  %[t0], %[t1], %[hi]\n\t"
        "adcs  %[t1], %[t2], %[c]\n\t"
        "adcs  %[t2], %[t3], %[k]\n\t"
        "adc   %[t3], %[t4], xzr\n\t"
        "umulh %[lo], %[q],  %[m0]\n\t"
        "umulh %[hi], %[q],  %[m1]\n\t"
        "umulh %[c],  %[q],  %[m2]\n\t"
        "umulh %[k],  %[q],  %[m3]\n\t"
        "adds  %[t0], %[t0], %[lo]\n\t"
        "adcs  %[t1], %[t1], %[hi]\n\t"
        "adcs  %[t2], %[t2], %[c]\n\t"
        "adc   %[t3], %[t3], %[k]\n\t"
        // Iteration 2
        "ldr   %[q],  [%[ap], #16]\n\t"
        "mul   %[lo], %[q],  %[b0]\n\t"
        "mul   %[hi], %[q],  %[b1]\n\t"
        "mul   %[c],  %[q],  %[b2]\n\t"
        "mul   %[k],  %[q],  %[b3]\n\t"
        "adds  %[t0], %[t0], %[lo]\n\t"
        "adcs  %[t1], %[t1], %[hi]\n\t"
        "adcs  %[t2], %[t2], %[c]\n\t"
        "adcs  %[t3], %[t3], %[k]\n\t"
        "adc   %[t4], xzr,   xzr\n\t"
        "umulh %[lo], %[q],  %[b0]\n\t"
        "umulh %[hi], %[q],  %[b1]\n\t"
        "umulh %[c],  %[q],  %[b2]\n\t"
        "umulh %[k],  %[q],  %[b3]\n\t"
        "adds  %[t1], %[t1], %[lo]\n\t"
        "adcs  %[t2], %[t2], %[hi]\n\t"
        "adcs  %[t3], %[t3], %[c]\n\t"
        "adc   %[t4], %[t4], %[k]\n\t"
        "mul   %[q],  %[t0], %[inv]\n\t"
        "mul   %[lo], %[q],  %[m0]\n\t"
        "mul   %[hi], %[q],  %[m1]\n\t"
        "mul   %[c],  %[q],  %[m2]\n\t"
        "mul   %[k],  %[q],  %[m3]\n\t"
        "adds  xzr,   %[t0], %[lo]\n\t"
        "adcs  %[t0], %[t1], %[hi]\n\t"
        "adcs  %[t1], %[t2], %[c]\n\t"
        "adcs  %[t2], %[t3], %[k]\n\t"
        "adc   %[t3], %[t4], xzr\n\t"
        "umulh %[lo], %[q],  %[m0]\n\t"
        "umulh %[hi], %[q],  %[m1]\n\t"
        "umulh %[c],  %[q],  %[m2]\n\t"
        "umulh %[k],  %[q],  %[m3]\n\t"
        "adds  %[t0], %[t0], %[lo]\n\t"
        "adcs  %[t1], %[t1], %[hi]\n\t"
        "adcs  %[t2], %[t2], %[c]\n\t"
        "adc   %[t3], %[t3], %[k]\n\t"
        // Iteration 3
        "ldr   %[q],  [%[ap], #24]\n\t"
        "mul   %[lo], %[q],  %[b0]\n\t"
        "mul   %[hi], %[q],  %[b1]\n\t"
        "mul   %[c],  %[q],  %[b2]\n\t"
        "mul   %[k],  %[q],  %[b3]\n\t"
        "adds  %[t0], %[t0], %[lo]\n\t"
        "adcs  %[t1], %[t1], %[hi]\n\t"
        "adcs  %[t2], %[t2], %[c]\n\t"
        "adcs  %[t3], %[t3], %[k]\n\t"
        "adc   %[t4], xzr,   xzr\n\t"
        "umulh %[lo], %[q],  %[b0]\n\t"
        "umulh %[hi], %[q],  %[b1]\n\t"
        "umulh %[c],  %[q],  %[b2]\n\t"
        "umulh %[k],  %[q],  %[b3]\n\t"
        "adds  %[t1], %[t1], %[lo]\n\t"
        "adcs  %[t2], %[t2], %[hi]\n\t"
        "adcs  %[t3], %[t3], %[c]\n\t"
        "adc   %[t4], %[t4], %[k]\n\t"
        "mul   %[q],  %[t0], %[inv]\n\t"
        "mul   %[lo], %[q],  %[m0]\n\t"
        "mul   %[hi], %[q],  %[m1]\n\t"
        "mul   %[c],  %[q],  %[m2]\n\t"
        "mul   %[k],  %[q],  %[m3]\n\t"
        "adds  xzr,   %[t0], %[lo]\n\t"
        "adcs  %[t0], %[t1], %[hi]\n\t"
        "adcs  %[t1], %[t2], %[c]\n\t"
        "adcs  %[t2], %[t3], %[k]\n\t"
        "adc   %[t3], %[t4], xzr\n\t"
        "umulh %[lo], %[q],  %[m0]\n\t"
        "umulh %[hi], %[q],  %[m1]\n\t"
        "umulh %[c],  %[q],  %[m2]\n\t"
        "umulh %[k],  %[q],  %[m3]\n\t"
        "adds  %[t0], %[t0], %[lo]\n\t"
        "adcs  %[t1], %[t1], %[hi]\n\t"
        "adcs  %[t2], %[t2], %[c]\n\t"
        "adc   %[t3], %[t3], %[k]\n\t"
        // Final branchless conditional subtraction of mod (< 2*mod < 2^255)
        "subs  %[lo], %[t0], %[m0]\n\t"
        "sbcs  %[hi], %[t1], %[m1]\n\t"
        "sbcs  %[c],  %[t2], %[m2]\n\t"
        "sbcs  %[k],  %[t3], %[m3]\n\t"
        "csel  %[t0], %[lo], %[t0], cs\n\t"
        "csel  %[t1], %[hi], %[t1], cs\n\t"
        "csel  %[t2], %[c],  %[t2], cs\n\t"
        "csel  %[t3], %[k],  %[t3], cs\n\t"
        : [t0] "=&r" (t0), [t1] "=&r" (t1), [t2] "=&r" (t2), [t3] "=&r" (t3), [t4] "=&r" (t4),
          [lo] "=&r" (lo), [hi] "=&r" (hi), [c] "=&r" (c), [k] "=&r" (k), [q] "=&r" (q)
        : [ap] "r" (a.data()), "m" (a),
          [b0] "r" (b0), [b1] "r" (b1), [b2] "r" (b2), [b3] "r" (b3),
          [m0] "r" (m0), [m1] "r" (m1), [m2] "r" (m2), [m3] "r" (m3),
          [inv] "r" (inv)
        : "cc"
    );
    return {t0, t1, t2, t3};
#else
    std::uint64_t t0 = 0, t1 = 0, t2 = 0, t3 = 0, t4 = 0;
    for (int i = 0; i < 4; ++i) {
        const std::uint64_t ai = a[static_cast<std::size_t>(i)];
        u128 c = static_cast<u128>(ai) * b[0] + t0;
        t0 = static_cast<std::uint64_t>(c); c >>= 64;
        c += static_cast<u128>(ai) * b[1] + t1;
        t1 = static_cast<std::uint64_t>(c); c >>= 64;
        c += static_cast<u128>(ai) * b[2] + t2;
        t2 = static_cast<std::uint64_t>(c); c >>= 64;
        c += static_cast<u128>(ai) * b[3] + t3;
        t3 = static_cast<std::uint64_t>(c);
        t4 = static_cast<std::uint64_t>(c >> 64);

        const std::uint64_t m = t0 * inv;
        c = static_cast<u128>(m) * mod[0] + t0;
        c >>= 64;
        c += static_cast<u128>(m) * mod[1] + t1;
        t0 = static_cast<std::uint64_t>(c); c >>= 64;
        c += static_cast<u128>(m) * mod[2] + t2;
        t1 = static_cast<std::uint64_t>(c); c >>= 64;
        c += static_cast<u128>(m) * mod[3] + t3;
        t2 = static_cast<std::uint64_t>(c); c >>= 64;
        t3 = t4 + static_cast<std::uint64_t>(c);
    }
    return u256_cond_sub_254(U256{t0, t1, t2, t3}, mod);
#endif
}

// Dedicated 10-mul 4-limb squaring + 4-round Montgomery reduction for 254-bit prime moduli
[[nodiscard]] inline U256 mont_sqr_254(const U256& a, const U256& mod, std::uint64_t inv) noexcept {
    return mont_reduce_254(u256_sqr_wide_254(a), mod, inv);
}

// Montgomery Fp element
struct Fp {
    U256 m{}; // Montgomery representation

    static constexpr Fp zero() noexcept { return Fp{{0, 0, 0, 0}}; }
    static constexpr Fp one() noexcept { return Fp{kBn254PR1}; }
    static inline Fp from_std(const U256& v) noexcept { return Fp{mont_mul_254(v, kBn254PR2, kBn254P, kBn254PInv)}; }
    static inline Fp from_u64(std::uint64_t v) noexcept { return from_std({v, 0, 0, 0}); }
    [[nodiscard]] inline U256 to_std() const noexcept { return mont_mul_254(m, U256{1, 0, 0, 0}, kBn254P, kBn254PInv); }
    [[nodiscard]] inline bool is_zero() const noexcept { return u256_is_zero(m); }
    bool operator==(const Fp&) const noexcept = default;
};

[[nodiscard]] inline Fp operator+(const Fp& a, const Fp& b) noexcept { return Fp{u256_add_mod_254(a.m, b.m, kBn254P)}; }
[[nodiscard]] inline Fp operator-(const Fp& a, const Fp& b) noexcept { return Fp{u256_sub_mod_254(a.m, b.m, kBn254P)}; }
[[nodiscard]] inline Fp operator-(const Fp& a) noexcept { return a.is_zero() ? a : Fp{u256_sub_mod_254(kBn254P, a.m, kBn254P)}; }
[[nodiscard]] inline Fp operator*(const Fp& a, const Fp& b) noexcept { return Fp{mont_mul_254(a.m, b.m, kBn254P, kBn254PInv)}; }
[[nodiscard]] inline Fp fp_sqr(const Fp& a) noexcept { return Fp{mont_sqr_254(a.m, kBn254P, kBn254PInv)}; }

// Fast Binary Extended GCD inversion a^-1 mod kBn254P (all BN254 pairing/Groth16 inputs are public; ~6x faster than Fermat!)
[[nodiscard]] Fp fp_inv(const Fp& a) noexcept {
    if (a.is_zero()) return Fp::zero();
    U256 u = a.to_std();
    U256 v = kBn254P;
    U256 x1 = {1, 0, 0, 0};
    U256 x2 = {0, 0, 0, 0};

    auto shr1 = [](U256& x) noexcept {
        x[0] = (x[0] >> 1) | (x[1] << 63);
        x[1] = (x[1] >> 1) | (x[2] << 63);
        x[2] = (x[2] >> 1) | (x[3] << 63);
        x[3] >>= 1;
    };
    // Because kBn254P < 2^254, x + kBn254P < 2^255 NEVER carries out of limb 3!
    auto halve_p = [&](U256& x) noexcept {
        if ((x[0] & 1ULL) == 0ULL) {
            shr1(x);
        } else {
            x = u256_add_noreduce(x, kBn254P);
            shr1(x);
        }
    };
    auto sub_raw = [](U256& dst, const U256& rhs) noexcept {
#if defined(__aarch64__)
        std::uint64_t r0 = dst[0], r1 = dst[1], r2 = dst[2], r3 = dst[3];
        __asm__ (
            "subs %[r0], %[r0], %[b0]\n\t"
            "sbcs %[r1], %[r1], %[b1]\n\t"
            "sbcs %[r2], %[r2], %[b2]\n\t"
            "sbc  %[r3], %[r3], %[b3]\n\t"
            : [r0] "+&r" (r0), [r1] "+&r" (r1), [r2] "+&r" (r2), [r3] "+&r" (r3)
            : [b0] "r" (rhs[0]), [b1] "r" (rhs[1]), [b2] "r" (rhs[2]), [b3] "r" (rhs[3])
            : "cc"
        );
        dst = {r0, r1, r2, r3};
#else
        std::uint64_t bw = 0;
        for (int i = 0; i < 4; ++i) {
            const u128 d = static_cast<u128>(dst[i]) - rhs[i] - bw;
            dst[i] = static_cast<std::uint64_t>(d);
            bw = static_cast<std::uint64_t>(d >> 127);
        }
#endif
    };
    auto is_one = [](const U256& x) noexcept -> bool {
        return x[0] == 1ULL && (x[1] | x[2] | x[3]) == 0ULL;
    };

    while (!is_one(u) && !is_one(v)) {
        while ((u[0] & 1ULL) == 0ULL) {
            shr1(u);
            halve_p(x1);
        }
        while ((v[0] & 1ULL) == 0ULL) {
            shr1(v);
            halve_p(x2);
        }
        if (u256_cmp(u, v) >= 0) {
            sub_raw(u, v);
            x1 = u256_sub_mod_254(x1, x2, kBn254P);
        } else {
            sub_raw(v, u);
            x2 = u256_sub_mod_254(x2, x1, kBn254P);
        }
    }
    return Fp::from_std(is_one(u) ? x1 : x2);
}

// Fp2 = Fp[u] / (u^2 + 1)
struct Fp2 {
    Fp c0{};
    Fp c1{};

    static constexpr Fp2 zero() noexcept { return {Fp::zero(), Fp::zero()}; }
    static constexpr Fp2 one() noexcept { return {Fp::one(), Fp::zero()}; }
    [[nodiscard]] inline bool is_zero() const noexcept { return c0.is_zero() && c1.is_zero(); }
    [[nodiscard]] inline Fp2 conj() const noexcept { return {c0, -c1}; }
    bool operator==(const Fp2&) const noexcept = default;
};

[[nodiscard]] inline Fp2 operator+(const Fp2& a, const Fp2& b) noexcept { return {a.c0 + b.c0, a.c1 + b.c1}; }
[[nodiscard]] inline Fp2 operator-(const Fp2& a, const Fp2& b) noexcept { return {a.c0 - b.c0, a.c1 - b.c1}; }
[[nodiscard]] inline Fp2 operator-(const Fp2& a) noexcept { return {-a.c0, -a.c1}; }
// Lazy-reduction Fp2 / Fp6 double-width types (U512 limbs in [0, p*2^256) or [0, 2*p^2))
struct Fp2Dbl {
    U512 c0{}, c1{};
};

struct Fp6Dbl {
    Fp2Dbl c0{}, c1{}, c2{};
};

// Multiply two reduced Fp2 elements (< p) into unreduced Fp2Dbl with c0, c1 strictly in [0, 2*p^2).
[[nodiscard]] inline Fp2Dbl fp2_mul_wide(const Fp2& a, const Fp2& b) noexcept {
    const U512 p0 = u256_mul_wide_254(a.c0.m, b.c0.m);
    const U512 p1 = u256_mul_wide_254(a.c1.m, b.c1.m);
    const U256 sa = u256_add_noreduce(a.c0.m, a.c1.m);
    const U256 sb = u256_add_noreduce(b.c0.m, b.c1.m);
    const U512 p2 = u256_mul_wide_254(sa, sb);
    // p0 + p^2 - p1 is strictly in (0, 2*p^2) with zero borrow!
    const U512 c0_w = u512_sub_exact(u512_add_exact(p0, kBn254P2), p1);
    const U512 c1_w = u512_sub_exact(u512_sub_exact(p2, p0), p1);
    return {c0_w, c1_w};
}

// Multiply two unreduced sum Fp2 elements (< 2*p each limb, e.g., a + b):
// c0 has exact +4*p^2 bias in (0, 8*p^2), c1 is exact in [0, 8*p^2).
[[nodiscard]] inline Fp2Dbl fp2_mul_wide_2p(const U256& a0, const U256& a1, const U256& b0, const U256& b1) noexcept {
    const U512 p0 = u256_mul_wide_254(a0, b0);
    const U512 p1 = u256_mul_wide_254(a1, b1);
    const U256 sa = u256_add_noreduce(a0, a1); // < 4*p < 2^256
    const U256 sb = u256_add_noreduce(b0, b1); // < 4*p < 2^256
    const U512 p2 = u256_mul_wide_254(sa, sb); // < 16*p^2 < 0.58 * 2^512
    const U512 c0_w = u512_sub_exact(u512_add_exact(p0, kBn254P2_4x), p1);
    const U512 c1_w = u512_sub_exact(u512_sub_exact(p2, p0), p1);
    return {c0_w, c1_w};
}

// Wide Fp2 squaring: c0, c1 strictly in [0, 2*p^2).
[[nodiscard]] inline Fp2Dbl fp2_sqr_wide(const Fp2& a) noexcept {
    const U512 ab = u256_mul_wide_254(a.c0.m, a.c1.m);
    const U256 sum = u256_add_noreduce(a.c0.m, a.c1.m);
    const U256 diff = (a.c0 - a.c1).m;
    return {u256_mul_wide_254(sum, diff), u512_add_exact(ab, ab)};
}

[[nodiscard]] inline Fp2 fp2_reduce_wide(const Fp2Dbl& a) noexcept {
    return {Fp{mont_reduce_254(a.c0, kBn254P, kBn254PInv)},
            Fp{mont_reduce_254(a.c1, kBn254P, kBn254PInv)}};
}

// Compute (base + xi * x) reduced into [0, p*2^256), requiring base < p*2^256 and x.c0, x.c1 < 2*p^2.
// Max intermediate: p*R + 18*p^2 + 2*p^2 < 25.3*p^2 < 0.91 * 2^512 < 4.79 * p*R < 5*p*R!
[[nodiscard]] inline Fp2Dbl fp2_dbl_add_mul_xi(const Fp2Dbl& base, const Fp2Dbl& x) noexcept {
    const U512 x0_9 = u512_mul9_exact(x.c0);
    const U512 x1_9 = u512_mul9_exact(x.c1);
    const U512 r0 = u512_sub_exact(u512_add_exact(u512_add_exact(base.c0, x0_9), kBn254P2_2x), x.c1);
    const U512 r1 = u512_add_exact(u512_add_exact(base.c1, x.c0), x1_9);
    return {u512_reduce_hi_5p(r0), u512_reduce_hi_5p(r1)};
}

// Compute (xi * x) reduced into [0, p*2^256), requiring x.c0, x.c1 < 2*p^2.
[[nodiscard]] inline Fp2Dbl fp2_dbl_mul_xi(const Fp2Dbl& x) noexcept {
    const U512 x0_9 = u512_mul9_exact(x.c0);
    const U512 x1_9 = u512_mul9_exact(x.c1);
    const U512 r0 = u512_sub_exact(u512_add_exact(x0_9, kBn254P2_2x), x.c1);
    const U512 r1 = u512_add_exact(x.c0, x1_9);
    return {u512_reduce_hi_5p(r0), u512_reduce_hi_5p(r1)};
}

[[nodiscard]] inline Fp2Dbl fp2_dbl_add_mod(const Fp2Dbl& a, const Fp2Dbl& b) noexcept {
    return {u512_add_mod_pR(a.c0, b.c0), u512_add_mod_pR(a.c1, b.c1)};
}

[[nodiscard]] inline Fp2Dbl fp2_dbl_sub_mod(const Fp2Dbl& a, const Fp2Dbl& b) noexcept {
    return {u512_sub_mod_pR(a.c0, b.c0, kBn254P), u512_sub_mod_pR(a.c1, b.c1, kBn254P)};
}

// Lazy-reduction Karatsuba Fp2 multiplication: 3 wide muls + ONLY 2 Montgomery reductions!
[[nodiscard]] inline Fp2 operator*(const Fp2& a, const Fp2& b) noexcept {
    return fp2_reduce_wide(fp2_mul_wide(a, b));
}
[[nodiscard]] inline Fp2 fp2_mul_fp(const Fp2& a, const Fp& s) noexcept { return {a.c0 * s, a.c1 * s}; }
// Fused CIOS Fp2 squaring: 2 fused CIOS muls (zero U512 spills!)
[[nodiscard]] inline Fp2 fp2_sqr(const Fp2& a) noexcept {
    const Fp ab = a.c0 * a.c1;
    const U256 sum = u256_add_noreduce(a.c0.m, a.c1.m);
    const U256 diff = (a.c0 - a.c1).m;
    return {Fp{mont_mul_254(sum, diff, kBn254P, kBn254PInv)}, ab + ab};
}
[[nodiscard]] inline Fp2 fp2_inv(const Fp2& a) noexcept {
    const Fp norm = fp_sqr(a.c0) + fp_sqr(a.c1);
    const Fp inv_n = fp_inv(norm);
    return {a.c0 * inv_n, -(a.c1 * inv_n)};
}
// Multiply by xi = 9 + u
[[nodiscard]] inline Fp2 fp2_mul_xi(const Fp2& a) noexcept {
    const Fp x0_2 = a.c0 + a.c0;
    const Fp x0_4 = x0_2 + x0_2;
    const Fp x0_8 = x0_4 + x0_4;
    const Fp x0_9 = x0_8 + a.c0;
    const Fp x1_2 = a.c1 + a.c1;
    const Fp x1_4 = x1_2 + x1_2;
    const Fp x1_8 = x1_4 + x1_4;
    const Fp x1_9 = x1_8 + a.c1;
    return {x0_9 - a.c1, a.c0 + x1_9};
}

[[nodiscard]] Fp2 fp2_pow_big(const Fp2& base, const BigUint& exp) noexcept {
    Fp2 r = Fp2::one();
    Fp2 b = base;
    for (std::size_t i = 0; i < exp.bit_length(); ++i) {
        if (exp.get_bit(i)) r = r * b;
        b = fp2_sqr(b);
    }
    return r;
}

// Fp6 = Fp2[v] / (v^3 - xi)
struct Fp6 {
    Fp2 c0{}, c1{}, c2{};

    static constexpr Fp6 zero() noexcept { return {Fp2::zero(), Fp2::zero(), Fp2::zero()}; }
    static constexpr Fp6 one() noexcept { return {Fp2::one(), Fp2::zero(), Fp2::zero()}; }
    bool operator==(const Fp6&) const noexcept = default;
};

[[nodiscard]] inline Fp6 operator+(const Fp6& a, const Fp6& b) noexcept { return {a.c0 + b.c0, a.c1 + b.c1, a.c2 + b.c2}; }
[[nodiscard]] inline Fp6 operator-(const Fp6& a, const Fp6& b) noexcept { return {a.c0 - b.c0, a.c1 - b.c1, a.c2 - b.c2}; }
[[nodiscard]] inline Fp6 operator-(const Fp6& a) noexcept { return {-a.c0, -a.c1, -a.c2}; }
[[nodiscard]] inline Fp6 fp6_mul_v(const Fp6& a) noexcept { return {fp2_mul_xi(a.c2), a.c0, a.c1}; }
// Lazy-reduction Fp6 multiplication: returns Fp6Dbl with c0, c1 in [0, p*R) and c2 in [0, 2*p^2) (0 Mont reductions!)
[[nodiscard]] inline Fp6Dbl fp6_mul_wide(const Fp6& a, const Fp6& b) noexcept {
    const Fp2Dbl v0 = fp2_mul_wide(a.c0, b.c0);
    const Fp2Dbl v1 = fp2_mul_wide(a.c1, b.c1);
    const Fp2Dbl v2 = fp2_mul_wide(a.c2, b.c2);

    const Fp2Dbl t0 = fp2_mul_wide_2p(
        u256_add_noreduce(a.c1.c0.m, a.c2.c0.m), u256_add_noreduce(a.c1.c1.m, a.c2.c1.m),
        u256_add_noreduce(b.c1.c0.m, b.c2.c0.m), u256_add_noreduce(b.c1.c1.m, b.c2.c1.m));
    const Fp2Dbl t1 = fp2_mul_wide_2p(
        u256_add_noreduce(a.c0.c0.m, a.c1.c0.m), u256_add_noreduce(a.c0.c1.m, a.c1.c1.m),
        u256_add_noreduce(b.c0.c0.m, b.c1.c0.m), u256_add_noreduce(b.c0.c1.m, b.c1.c1.m));
    const Fp2Dbl t2 = fp2_mul_wide_2p(
        u256_add_noreduce(a.c0.c0.m, a.c2.c0.m), u256_add_noreduce(a.c0.c1.m, a.c2.c1.m),
        u256_add_noreduce(b.c0.c0.m, b.c2.c0.m), u256_add_noreduce(b.c0.c1.m, b.c2.c1.m));

    // u0 = t0 - v1 - v2 is strictly in [0, 4*p^2); cond-sub 2*p^2 -> [0, 2*p^2)
    const Fp2Dbl u0{
        u512_cond_sub(u512_sub_exact(u512_sub_exact(t0.c0, v1.c0), v2.c0), kBn254P2_2x),
        u512_cond_sub(u512_sub_exact(u512_sub_exact(t0.c1, v1.c1), v2.c1), kBn254P2_2x),
    };
    const Fp2Dbl c0 = fp2_dbl_add_mul_xi(v0, u0);

    // u1 = t1 - v0 - v1 is strictly in [0, 4*p^2) < p*R!
    const Fp2Dbl u1{
        u512_sub_exact(u512_sub_exact(t1.c0, v0.c0), v1.c0),
        u512_sub_exact(u512_sub_exact(t1.c1, v0.c1), v1.c1),
    };
    const Fp2Dbl c1 = fp2_dbl_add_mul_xi(u1, v2);

    // c2_raw = t2 - v0 - v2 + v1 is strictly in [0, 6*p^2); cond-sub 4*p^2 then 2*p^2 -> [0, 2*p^2) (< p*R!)
    U512 c2_0 = u512_add_exact(u512_sub_exact(u512_sub_exact(t2.c0, v0.c0), v2.c0), v1.c0);
    U512 c2_1 = u512_add_exact(u512_sub_exact(u512_sub_exact(t2.c1, v0.c1), v2.c1), v1.c1);
    c2_0 = u512_cond_sub(u512_cond_sub(c2_0, kBn254P2_4x), kBn254P2_2x);
    c2_1 = u512_cond_sub(u512_cond_sub(c2_1, kBn254P2_4x), kBn254P2_2x);
    return {c0, c1, Fp2Dbl{c2_0, c2_1}};
}

// Sparse lazy Fp6 * (b0, b1, 0): 5 Fp2 wide muls, returns c0, c1 in [0, p*R) and c2 in [0, 2*p^2).
[[nodiscard]] inline Fp6Dbl fp6_mul_01_wide(const Fp6& a, const Fp2& b0, const Fp2& b1) noexcept {
    const Fp2Dbl t0 = fp2_mul_wide(a.c0, b0);
    const Fp2Dbl t1 = fp2_mul_wide(a.c1, b1);
    const Fp2Dbl t2 = fp2_mul_wide(a.c2, b1);
    const Fp2Dbl t3 = fp2_mul_wide(a.c2, b0);
    const Fp2Dbl t4 = fp2_mul_wide_2p(
        u256_add_noreduce(a.c0.c0.m, a.c1.c0.m), u256_add_noreduce(a.c0.c1.m, a.c1.c1.m),
        u256_add_noreduce(b0.c0.m, b1.c0.m), u256_add_noreduce(b0.c1.m, b1.c1.m));
    const Fp2Dbl c0 = fp2_dbl_add_mul_xi(t0, t2);
    const Fp2Dbl c1{
        u512_sub_exact(u512_sub_exact(t4.c0, t0.c0), t1.c0),
        u512_sub_exact(u512_sub_exact(t4.c1, t0.c1), t1.c1),
    };
    const Fp2Dbl c2{
        u512_cond_sub(u512_add_exact(t1.c0, t3.c0), kBn254P2_2x),
        u512_cond_sub(u512_add_exact(t1.c1, t3.c1), kBn254P2_2x),
    };
    return {c0, c1, c2};
}

// Sparse lazy Fp6 * (b0, 0, 0): 3 Fp2 wide muls, all components in [0, 2*p^2) < p*R.
[[nodiscard]] inline Fp6Dbl fp6_mul_0_wide(const Fp6& a, const Fp2& b0) noexcept {
    return {fp2_mul_wide(a.c0, b0), fp2_mul_wide(a.c1, b0), fp2_mul_wide(a.c2, b0)};
}

[[nodiscard]] inline Fp6 fp6_reduce_wide(const Fp6Dbl& a) noexcept {
    return {fp2_reduce_wide(a.c0), fp2_reduce_wide(a.c1), fp2_reduce_wide(a.c2)};
}

// Lazy-reduction Fp6 multiplication: ONLY 6 Montgomery reductions instead of 12!
[[nodiscard]] inline Fp6 operator*(const Fp6& a, const Fp6& b) noexcept {
    return fp6_reduce_wide(fp6_mul_wide(a, b));
}
[[nodiscard]] inline Fp6 fp6_inv(const Fp6& a) noexcept {
    const Fp2 t0 = fp2_sqr(a.c0) - fp2_mul_xi(a.c1 * a.c2);
    const Fp2 t1 = fp2_mul_xi(fp2_sqr(a.c2)) - a.c0 * a.c1;
    const Fp2 t2 = fp2_sqr(a.c1) - a.c0 * a.c2;
    const Fp2 norm = a.c0 * t0 + fp2_mul_xi(a.c2 * t1 + a.c1 * t2);
    const Fp2 inv_n = fp2_inv(norm);
    return {t0 * inv_n, t1 * inv_n, t2 * inv_n};
}

// Fp12 = Fp6[w] / (w^2 - v)
struct Fp12 {
    Fp6 c0{}, c1{};

    static constexpr Fp12 one() noexcept { return {Fp6::one(), Fp6::zero()}; }
    [[nodiscard]] inline Fp12 conj() const noexcept { return {c0, -c1}; }
    bool operator==(const Fp12&) const noexcept = default;
};

// Combine lazy Karatsuba Fp6Dbl results into Fp12 with ONLY 12 Montgomery reductions total!
[[nodiscard]] inline Fp12 fp12_finish_lazy(const Fp6Dbl& v0, const Fp6Dbl& v1, const Fp6Dbl& m) noexcept {
    const Fp6 out0{
        fp2_reduce_wide(fp2_dbl_add_mul_xi(v0.c0, v1.c2)),
        fp2_reduce_wide(fp2_dbl_add_mod(v0.c1, v1.c0)),
        fp2_reduce_wide(fp2_dbl_add_mod(v0.c2, v1.c1)),
    };
    const Fp6 out1{
        fp2_reduce_wide(fp2_dbl_sub_mod(fp2_dbl_sub_mod(m.c0, v0.c0), v1.c0)),
        fp2_reduce_wide(fp2_dbl_sub_mod(fp2_dbl_sub_mod(m.c1, v0.c1), v1.c1)),
        fp2_reduce_wide(fp2_dbl_sub_mod(fp2_dbl_sub_mod(m.c2, v0.c2), v1.c2)),
    };
    return {out0, out1};
}

// Full Fp12 multiplication: ONLY 12 Montgomery reductions (vs 36 eager)!
[[nodiscard]] inline Fp12 operator*(const Fp12& a, const Fp12& b) noexcept {
    const Fp6Dbl v0 = fp6_mul_wide(a.c0, b.c0);
    const Fp6Dbl v1 = fp6_mul_wide(a.c1, b.c1);
    const Fp6Dbl m = fp6_mul_wide(a.c0 + a.c1, b.c0 + b.c1);
    return fp12_finish_lazy(v0, v1, m);
}

// Complex Fp12 squaring: ONLY 12 Montgomery reductions (vs 24 eager)!
[[nodiscard]] inline Fp12 fp12_sqr(const Fp12& a) noexcept {
    const Fp6Dbl ab = fp6_mul_wide(a.c0, a.c1);
    const Fp6Dbl m = fp6_mul_wide(a.c0 + a.c1, a.c0 + fp6_mul_v(a.c1));
    const Fp2Dbl xi_ab2 = fp2_dbl_mul_xi(ab.c2);
    const Fp6 out0{
        fp2_reduce_wide(fp2_dbl_sub_mod(fp2_dbl_sub_mod(m.c0, ab.c0), xi_ab2)),
        fp2_reduce_wide(fp2_dbl_sub_mod(fp2_dbl_sub_mod(m.c1, ab.c1), ab.c0)),
        fp2_reduce_wide(fp2_dbl_sub_mod(fp2_dbl_sub_mod(m.c2, ab.c2), ab.c1)),
    };
    const Fp6 ab_red = fp6_reduce_wide(ab);
    return {out0, ab_red + ab_red};
}

[[nodiscard]] inline Fp12 fp12_inv(const Fp12& a) noexcept {
    const Fp6 norm = (a.c0 * a.c0) - fp6_mul_v(a.c1 * a.c1);
    const Fp6 inv_n = fp6_inv(norm);
    return {a.c0 * inv_n, -(a.c1 * inv_n)};
}

// Sparse Fp12 multiplication by D-type twist line ((c00, 0, 0), (c10, c11, 0)): 13 Fp2 muls + ONLY 12 reductions!
[[nodiscard]] inline Fp12 fp12_mul_034(const Fp12& a, const Fp2& c00, const Fp2& c10, const Fp2& c11) noexcept {
    const Fp6Dbl v0 = fp6_mul_0_wide(a.c0, c00);
    const Fp6Dbl v1 = fp6_mul_01_wide(a.c1, c10, c11);
    const Fp6Dbl m = fp6_mul_01_wide(a.c0 + a.c1, c00 + c10, c11);
    return fp12_finish_lazy(v0, v1, m);
}

// Sparse Fp12 multiplication by paired-line product ((d00, d01, d02), (d10, d11, 0)): 17 Fp2 muls + ONLY 12 reductions!
[[nodiscard]] inline Fp12 fp12_mul_01234(const Fp12& a, const Fp6& d0, const Fp2& d10, const Fp2& d11) noexcept {
    const Fp6Dbl v0 = fp6_mul_wide(a.c0, d0);
    const Fp6Dbl v1 = fp6_mul_01_wide(a.c1, d10, d11);
    const Fp6Dbl m = fp6_mul_wide(a.c0 + a.c1, Fp6{d0.c0 + d10, d0.c1 + d11, d0.c2});
    return fp12_finish_lazy(v0, v1, m);
}

struct Line034 {
    Fp2 c00{}, c10{}, c11{};
};

struct Line01234 {
    Fp6 c0{};
    Fp2 c10{}, c11{};
};

// Multiply two 034-sparse lines together into a 01234-sparse element in ONLY 6 Fp2 muls (and 10 reductions)!
[[nodiscard]] inline Line01234 line034_mul(const Line034& a, const Line034& b) noexcept {
    const Fp2Dbl t00 = fp2_mul_wide(a.c00, b.c00);
    const Fp2Dbl t33 = fp2_mul_wide(a.c10, b.c10);
    const Fp2Dbl t44 = fp2_mul_wide(a.c11, b.c11);
    const Fp2Dbl p34 = fp2_mul_wide_2p(
        u256_add_noreduce(a.c10.c0.m, a.c11.c0.m), u256_add_noreduce(a.c10.c1.m, a.c11.c1.m),
        u256_add_noreduce(b.c10.c0.m, b.c11.c0.m), u256_add_noreduce(b.c10.c1.m, b.c11.c1.m));
    const Fp2Dbl p03 = fp2_mul_wide_2p(
        u256_add_noreduce(a.c00.c0.m, a.c10.c0.m), u256_add_noreduce(a.c00.c1.m, a.c10.c1.m),
        u256_add_noreduce(b.c00.c0.m, b.c10.c0.m), u256_add_noreduce(b.c00.c1.m, b.c10.c1.m));
    const Fp2Dbl p04 = fp2_mul_wide_2p(
        u256_add_noreduce(a.c00.c0.m, a.c11.c0.m), u256_add_noreduce(a.c00.c1.m, a.c11.c1.m),
        u256_add_noreduce(b.c00.c0.m, b.c11.c0.m), u256_add_noreduce(b.c00.c1.m, b.c11.c1.m));
    const Fp2 d00 = fp2_reduce_wide(fp2_dbl_add_mul_xi(t00, t44));
    const Fp2 d01 = fp2_reduce_wide(t33);
    const Fp2 d02 = fp2_reduce_wide({
        u512_sub_exact(u512_sub_exact(p34.c0, t33.c0), t44.c0),
        u512_sub_exact(u512_sub_exact(p34.c1, t33.c1), t44.c1),
    });
    const Fp2 d10 = fp2_reduce_wide({
        u512_sub_exact(u512_sub_exact(p03.c0, t00.c0), t33.c0),
        u512_sub_exact(u512_sub_exact(p03.c1, t00.c1), t33.c1),
    });
    const Fp2 d11 = fp2_reduce_wide({
        u512_sub_exact(u512_sub_exact(p04.c0, t00.c0), t44.c0),
        u512_sub_exact(u512_sub_exact(p04.c1, t00.c1), t44.c1),
    });
    return {Fp6{d00, d01, d02}, d10, d11};
}

// Granger-Scott cyclotomic squaring in G_{Phi_6}(Fp2) with lazy fp4_sqr: ONLY 12 Montgomery reductions (vs 18)!
[[nodiscard]] inline Fp12 fp12_cyc_sqr(const Fp12& f) noexcept {
    auto fp4_sqr = [](const Fp2& x, const Fp2& y, Fp2& r0, Fp2& r1) noexcept {
        const Fp2Dbl t0 = fp2_sqr_wide(x);
        const Fp2Dbl t1 = fp2_sqr_wide(y);
        const Fp2Dbl t2 = fp2_sqr_wide(x + y);
        r0 = fp2_reduce_wide(fp2_dbl_add_mul_xi(t0, t1));
        r1 = fp2_reduce_wide(fp2_dbl_sub_mod(fp2_dbl_sub_mod(t2, t0), t1));
    };
    auto sub2 = [](const Fp2& t, const Fp2& orig) noexcept -> Fp2 {
        const Fp2 d = t - orig;
        return d + d + t;
    };
    auto add2 = [](const Fp2& t, const Fp2& orig) noexcept -> Fp2 {
        const Fp2 s = t + orig;
        return s + s + t;
    };
    Fp2 t00, t01, t10, t11, t20, t21;
    fp4_sqr(f.c0.c0, f.c1.c1, t00, t01);
    fp4_sqr(f.c1.c0, f.c0.c2, t10, t11);
    fp4_sqr(f.c0.c1, f.c1.c2, t20, t21);
    return {
        Fp6{sub2(t00, f.c0.c0), sub2(t10, f.c0.c1), sub2(t20, f.c0.c2)},
        Fp6{add2(fp2_mul_xi(t21), f.c1.c0), add2(t01, f.c1.c1), add2(t11, f.c1.c2)},
    };
}

struct Bn254PairingConsts {
    Fp2 g1, g2, g3, g4, g5;     // xi^((p-1)/6 * k) for k=1..5 (frob1)
    Fp  g1_p2, g2_p2, g3_p2, g4_p2, g5_p2; // pure Fp norms g_k^(p+1) (frob2!)
    Fp2 g1_p3, g2_p3, g3_p3, g4_p3, g5_p3; // g_k^(p^2+p+1) (frob3!)
    Fp2 twist_b;                // 3 / (9 + u)
    Fp2 twist_3b;               // 9 / (9 + u) for homogeneous Miller doubling

    static Bn254PairingConsts build() {
        Bn254PairingConsts c{};
        BigUint bp;
        bp.limbs.assign(kBn254P.begin(), kBn254P.end());
        bp.trim();
        BigUint pm1 = BigUint::sub(bp, BigUint(1));
        auto [q6, rem6] = BigUint::divmod(pm1, BigUint(6));
        (void)rem6;

        Fp2 xi = {Fp::from_u64(9), Fp::from_u64(1)};
        c.g1 = fp2_pow_big(xi, q6);
        c.g2 = fp2_sqr(c.g1);
        c.g3 = c.g2 * c.g1;
        c.g4 = fp2_sqr(c.g2);
        c.g5 = c.g4 * c.g1;
        auto norm_fp = [](const Fp2& x) noexcept -> Fp { return fp_sqr(x.c0) + fp_sqr(x.c1); };
        c.g1_p2 = norm_fp(c.g1);
        c.g2_p2 = norm_fp(c.g2);
        c.g3_p2 = norm_fp(c.g3);
        c.g4_p2 = norm_fp(c.g4);
        c.g5_p2 = norm_fp(c.g5);
        c.g1_p3 = fp2_mul_fp(c.g1, c.g1_p2);
        c.g2_p3 = fp2_mul_fp(c.g2, c.g2_p2);
        c.g3_p3 = fp2_mul_fp(c.g3, c.g3_p2);
        c.g4_p3 = fp2_mul_fp(c.g4, c.g4_p2);
        c.g5_p3 = fp2_mul_fp(c.g5, c.g5_p2);
        c.twist_b = fp2_mul_fp(fp2_inv(xi), Fp::from_u64(3));
        c.twist_3b = c.twist_b + c.twist_b + c.twist_b;
        return c;
    }
};

const Bn254PairingConsts& pairing_consts() {
    static const Bn254PairingConsts c = Bn254PairingConsts::build();
    return c;
}

[[nodiscard]] inline Fp12 fp12_frob1(const Fp12& a) noexcept {
    const auto& c = pairing_consts();
    Fp6 n0{a.c0.c0.conj(), a.c0.c1.conj() * c.g2, a.c0.c2.conj() * c.g4};
    Fp6 n1{a.c1.c0.conj() * c.g1, a.c1.c1.conj() * c.g3, a.c1.c2.conj() * c.g5};
    return {n0, n1};
}

// Direct p^2 Frobenius: pure Fp scalar multiplies (10 Fp muls vs 30 for frob1(frob1))!
[[nodiscard]] inline Fp12 fp12_frob2(const Fp12& a) noexcept {
    const auto& c = pairing_consts();
    Fp6 n0{a.c0.c0, fp2_mul_fp(a.c0.c1, c.g2_p2), fp2_mul_fp(a.c0.c2, c.g4_p2)};
    Fp6 n1{fp2_mul_fp(a.c1.c0, c.g1_p2), fp2_mul_fp(a.c1.c1, c.g3_p2), fp2_mul_fp(a.c1.c2, c.g5_p2)};
    return {n0, n1};
}

// Direct p^3 Frobenius: single pass (5 Fp2 muls vs 15 for frob1^3)!
[[nodiscard]] inline Fp12 fp12_frob3(const Fp12& a) noexcept {
    const auto& c = pairing_consts();
    Fp6 n0{a.c0.c0.conj(), a.c0.c1.conj() * c.g2_p3, a.c0.c2.conj() * c.g4_p3};
    Fp6 n1{a.c1.c0.conj() * c.g1_p3, a.c1.c1.conj() * c.g3_p3, a.c1.c2.conj() * c.g5_p3};
    return {n0, n1};
}

// 4-bit wNAF of kBn254U = 0x44e992b44a6909f1 (MSB at index 62, ONLY 14 non-zero digits vs 24 in 2-NAF!)
inline constexpr std::array<std::int8_t, 63> kBn254UWnaf4 = {
     1,  0,  0,  0, -1,  0,  0,  0,  0,  5,  0,  0,  0,  0,  0,  0,
    -7,  0,  0,  0,  7,  0,  0,  0,  0,  5,  0,  0,  0,  0,  1,  0,
     0,  0, -3,  0,  0,  0, -5,  0,  0,  0,  5,  0,  0,  0,  0,  3,
     0,  0,  0, -3,  0,  0,  0,  0,  5,  0,  0,  0,  0,  0,  1
};

// w=4 wNAF cyclotomic exponentiation f^u: 16 Fp12 muls total (3 precomp + 13 loop) vs 23 in 2-NAF!
[[nodiscard]] inline Fp12 fp12_cyc_exp_u(const Fp12& f) noexcept {
    const Fp12 f2 = fp12_cyc_sqr(f);
    std::array<Fp12, 4> odd{}; // [1, 3, 5, 7] * f
    odd[0] = f;
    odd[1] = f2 * f;
    odd[2] = odd[1] * f2;
    odd[3] = odd[2] * f2;
    Fp12 r = f; // bit 62 is +1
    for (int bit = 61; bit >= 0; --bit) {
        r = fp12_cyc_sqr(r);
        const std::int8_t d = kBn254UWnaf4[static_cast<std::size_t>(bit)];
        if (d > 0) r = r * odd[static_cast<std::size_t>(d >> 1)];
        else if (d < 0) r = r * odd[static_cast<std::size_t>((-d) >> 1)].conj();
    }
    return r;
}

// Internal G1 / G2 affine & Jacobian points in Montgomery Fp/Fp2 (curve a = 0!)
struct G1M { Fp x{}, y{}; bool inf = true; };
struct G1J { Fp X{}, Y{}, Z{}; }; // O iff Z == 0
struct G2M { Fp2 x{}, y{}; bool inf = true; };
struct G2J { Fp2 X{}, Y{}, Z{}; }; // O iff Z == 0

[[nodiscard]] inline G1M to_g1m(const Bn254G1& p) noexcept {
    if (p.infinity) return G1M{};
    return G1M{Fp::from_std(p.x), Fp::from_std(p.y), false};
}
[[nodiscard]] inline Bn254G1 from_g1m(const G1M& p) noexcept {
    if (p.inf) return Bn254G1{};
    return Bn254G1{p.x.to_std(), p.y.to_std(), false};
}
[[nodiscard]] inline G2M to_g2m(const Bn254G2& p) noexcept {
    if (p.infinity) return G2M{};
    return G2M{{Fp::from_std(p.x.c0), Fp::from_std(p.x.c1)}, {Fp::from_std(p.y.c0), Fp::from_std(p.y.c1)}, false};
}
[[nodiscard]] inline Bn254G2 from_g2m(const G2M& p) noexcept {
    if (p.inf) return Bn254G2{};
    return Bn254G2{{p.x.c0.to_std(), p.x.c1.to_std()}, {p.y.c0.to_std(), p.y.c1.to_std()}, false};
}

// Jacobian G1 doubling (a = 0: dbl-2009-l, 2M + 5S, ZERO fp_inv!)
[[nodiscard]] inline G1J g1j_dbl(const G1J& P) noexcept {
    if (P.Z.is_zero() || P.Y.is_zero()) return {Fp::zero(), Fp::one(), Fp::zero()};
    const Fp A = fp_sqr(P.X);
    const Fp B = fp_sqr(P.Y);
    const Fp C = fp_sqr(B);
    Fp D = fp_sqr(P.X + B) - A - C;
    D = D + D;
    const Fp E = A + A + A;
    const Fp F = fp_sqr(E);
    const Fp X3 = F - (D + D);
    const Fp C2 = C + C;
    const Fp C4 = C2 + C2;
    const Fp C8 = C4 + C4;
    const Fp Y3 = E * (D - X3) - C8;
    const Fp Z3 = (P.Y + P.Y) * P.Z;
    return {X3, Y3, Z3};
}

[[nodiscard]] inline G1J g1j_madd(const G1J& P, const G1M& Q) noexcept {
    if (Q.inf) return P;
    if (P.Z.is_zero()) return {Q.x, Q.y, Fp::one()};
    const Fp z1z1 = fp_sqr(P.Z);
    const Fp u2 = Q.x * z1z1;
    const Fp s2 = Q.y * (P.Z * z1z1);
    const Fp H = u2 - P.X;
    const Fp R = s2 - P.Y;
    if (H.is_zero()) {
        if (R.is_zero()) return g1j_dbl(P);
        return {Fp::zero(), Fp::one(), Fp::zero()};
    }
    const Fp HH = fp_sqr(H);
    const Fp HHH = H * HH;
    const Fp V = P.X * HH;
    const Fp X3 = fp_sqr(R) - HHH - (V + V);
    const Fp Y3 = R * (V - X3) - P.Y * HHH;
    const Fp Z3 = P.Z * H;
    return {X3, Y3, Z3};
}

[[nodiscard]] inline G1J g1j_add(const G1J& P, const G1J& Q) noexcept {
    if (P.Z.is_zero()) return Q;
    if (Q.Z.is_zero()) return P;
    const Fp z1z1 = fp_sqr(P.Z);
    const Fp z2z2 = fp_sqr(Q.Z);
    const Fp u1 = P.X * z2z2;
    const Fp u2 = Q.X * z1z1;
    const Fp s1 = P.Y * (Q.Z * z2z2);
    const Fp s2 = Q.Y * (P.Z * z1z1);
    const Fp H = u2 - u1;
    const Fp R = s2 - s1;
    if (H.is_zero()) {
        if (R.is_zero()) return g1j_dbl(P);
        return {Fp::zero(), Fp::one(), Fp::zero()};
    }
    const Fp HH = fp_sqr(H);
    const Fp HHH = H * HH;
    const Fp V = u1 * HH;
    const Fp X3 = fp_sqr(R) - HHH - (V + V);
    const Fp Y3 = R * (V - X3) - s1 * HHH;
    const Fp Z3 = P.Z * Q.Z * H;
    return {X3, Y3, Z3};
}

[[nodiscard]] inline G1M g1j_to_aff(const G1J& P) noexcept {
    if (P.Z.is_zero()) return G1M{};
    const Fp zi = fp_inv(P.Z);
    const Fp zi2 = fp_sqr(zi);
    return {P.X * zi2, P.Y * (zi2 * zi), false};
}

// 4-bit windowed Jacobian G1 scalar multiplication (1 single inversion at the end!)
[[nodiscard]] G1J g1j_mul(const G1M& P, const U256& s) noexcept {
    if (P.inf || u256_is_zero(s)) return {Fp::zero(), Fp::one(), Fp::zero()};
    std::array<G1J, 16> tbl{};
    tbl[0] = {Fp::zero(), Fp::one(), Fp::zero()};
    tbl[1] = {P.x, P.y, Fp::one()};
    for (std::size_t i = 2; i < 16; ++i) tbl[i] = g1j_madd(tbl[i - 1], P);
    G1J acc{Fp::zero(), Fp::one(), Fp::zero()};
    bool started = false;
    for (int limb = 3; limb >= 0; --limb) {
        const std::uint64_t w = s[static_cast<std::size_t>(limb)];
        for (int shift = 60; shift >= 0; shift -= 4) {
            if (started) {
                acc = g1j_dbl(acc); acc = g1j_dbl(acc); acc = g1j_dbl(acc); acc = g1j_dbl(acc);
            }
            const std::size_t nib = static_cast<std::size_t>((w >> shift) & 0xFULL);
            if (nib != 0) {
                acc = started ? g1j_add(acc, tbl[nib]) : tbl[nib];
                started = true;
            }
        }
    }
    return acc;
}

// Jacobian G2 doubling & addition (a = 0, ZERO fp2_inv!)
[[nodiscard]] inline G2J g2j_dbl(const G2J& P) noexcept {
    if (P.Z.is_zero() || P.Y.is_zero()) return {Fp2::zero(), Fp2::one(), Fp2::zero()};
    const Fp2 A = fp2_sqr(P.X);
    const Fp2 B = fp2_sqr(P.Y);
    const Fp2 C = fp2_sqr(B);
    Fp2 D = fp2_sqr(P.X + B) - A - C;
    D = D + D;
    const Fp2 E = A + A + A;
    const Fp2 F = fp2_sqr(E);
    const Fp2 X3 = F - (D + D);
    const Fp2 C2 = C + C;
    const Fp2 C4 = C2 + C2;
    const Fp2 C8 = C4 + C4;
    const Fp2 Y3 = E * (D - X3) - C8;
    const Fp2 Z3 = (P.Y + P.Y) * P.Z;
    return {X3, Y3, Z3};
}

[[nodiscard]] inline G2J g2j_madd(const G2J& P, const G2M& Q) noexcept {
    if (Q.inf) return P;
    if (P.Z.is_zero()) return {Q.x, Q.y, Fp2::one()};
    const Fp2 z1z1 = fp2_sqr(P.Z);
    const Fp2 u2 = Q.x * z1z1;
    const Fp2 s2 = Q.y * (P.Z * z1z1);
    const Fp2 H = u2 - P.X;
    const Fp2 R = s2 - P.Y;
    if (H.is_zero()) {
        if (R.is_zero()) return g2j_dbl(P);
        return {Fp2::zero(), Fp2::one(), Fp2::zero()};
    }
    const Fp2 HH = fp2_sqr(H);
    const Fp2 HHH = H * HH;
    const Fp2 V = P.X * HH;
    const Fp2 X3 = fp2_sqr(R) - HHH - (V + V);
    const Fp2 Y3 = R * (V - X3) - P.Y * HHH;
    const Fp2 Z3 = P.Z * H;
    return {X3, Y3, Z3};
}

[[nodiscard]] inline G2J g2j_add(const G2J& P, const G2J& Q) noexcept {
    if (P.Z.is_zero()) return Q;
    if (Q.Z.is_zero()) return P;
    const Fp2 z1z1 = fp2_sqr(P.Z);
    const Fp2 z2z2 = fp2_sqr(Q.Z);
    const Fp2 u1 = P.X * z2z2;
    const Fp2 u2 = Q.X * z1z1;
    const Fp2 s1 = P.Y * (Q.Z * z2z2);
    const Fp2 s2 = Q.Y * (P.Z * z1z1);
    const Fp2 H = u2 - u1;
    const Fp2 R = s2 - s1;
    if (H.is_zero()) {
        if (R.is_zero()) return g2j_dbl(P);
        return {Fp2::zero(), Fp2::one(), Fp2::zero()};
    }
    const Fp2 HH = fp2_sqr(H);
    const Fp2 HHH = H * HH;
    const Fp2 V = u1 * HH;
    const Fp2 X3 = fp2_sqr(R) - HHH - (V + V);
    const Fp2 Y3 = R * (V - X3) - s1 * HHH;
    const Fp2 Z3 = P.Z * Q.Z * H;
    return {X3, Y3, Z3};
}

[[nodiscard]] inline G2M g2j_to_aff(const G2J& P) noexcept {
    if (P.Z.is_zero()) return G2M{};
    const Fp2 zi = fp2_inv(P.Z);
    const Fp2 zi2 = fp2_sqr(zi);
    return {P.X * zi2, P.Y * (zi2 * zi), false};
}

[[nodiscard]] inline G2J g2j_add_pre(const G2J& P, const G2J& Q, const Fp2& qz2, const Fp2& qz3, bool neg_y) noexcept {
    const Fp2 qy = neg_y ? -Q.Y : Q.Y;
    if (P.Z.is_zero()) return {Q.X, qy, Q.Z};
    if (Q.Z.is_zero()) return P;
    const Fp2 z1z1 = fp2_sqr(P.Z);
    const Fp2 u1 = P.X * qz2;
    const Fp2 u2 = Q.X * z1z1;
    const Fp2 s1 = P.Y * qz3;
    const Fp2 s2 = qy * (P.Z * z1z1);
    const Fp2 H = u2 - u1;
    const Fp2 R = s2 - s1;
    if (H.is_zero()) {
        if (R.is_zero()) return g2j_dbl(P);
        return {Fp2::zero(), Fp2::one(), Fp2::zero()};
    }
    const Fp2 HH = fp2_sqr(H);
    const Fp2 HHH = H * HH;
    const Fp2 V = u1 * HH;
    const Fp2 X3 = fp2_sqr(R) - HHH - (V + V);
    const Fp2 Y3 = R * (V - X3) - s1 * HHH;
    const Fp2 Z3 = P.Z * Q.Z * H;
    return {X3, Y3, Z3};
}

[[nodiscard]] G2J g2j_mul(const G2M& P, const U256& s) noexcept {
    if (P.inf || u256_is_zero(s)) return {Fp2::zero(), Fp2::one(), Fp2::zero()};
    std::array<G2J, 16> tbl{};
    tbl[0] = {Fp2::zero(), Fp2::one(), Fp2::zero()};
    tbl[1] = {P.x, P.y, Fp2::one()};
    for (std::size_t i = 2; i < 16; ++i) tbl[i] = g2j_madd(tbl[i - 1], P);
    G2J acc{Fp2::zero(), Fp2::one(), Fp2::zero()};
    bool started = false;
    for (int limb = 3; limb >= 0; --limb) {
        const std::uint64_t w = s[static_cast<std::size_t>(limb)];
        for (int shift = 60; shift >= 0; shift -= 4) {
            if (started) {
                acc = g2j_dbl(acc); acc = g2j_dbl(acc); acc = g2j_dbl(acc); acc = g2j_dbl(acc);
            }
            const std::size_t nib = static_cast<std::size_t>((w >> shift) & 0xFULL);
            if (nib != 0) {
                acc = started ? g2j_add(acc, tbl[nib]) : tbl[nib];
                started = true;
            }
        }
    }
    return acc;
}

// w=4 wNAF G2 scalar multiplication [u]P: 62 doublings + ONLY 16 additions (3 precomp + 13 loop) vs 23!
[[nodiscard]] inline G2J g2j_mul_u_naf(const G2J& P) noexcept {
    if (P.Z.is_zero()) return {Fp2::zero(), Fp2::one(), Fp2::zero()};
    const G2J p2 = g2j_dbl(P);
    const Fp2 p2z2 = fp2_sqr(p2.Z);
    const Fp2 p2z3 = p2z2 * p2.Z;
    std::array<G2J, 4> odd{};
    std::array<Fp2, 4> odd_z2{}, odd_z3{};
    odd[0] = P;
    odd_z2[0] = fp2_sqr(P.Z);
    odd_z3[0] = odd_z2[0] * P.Z;
    for (std::size_t k = 1; k < 4; ++k) {
        odd[k] = g2j_add_pre(odd[k - 1], p2, p2z2, p2z3, false);
        odd_z2[k] = fp2_sqr(odd[k].Z);
        odd_z3[k] = odd_z2[k] * odd[k].Z;
    }
    G2J acc = P; // bit 62 is +1
    for (int bit = 61; bit >= 0; --bit) {
        acc = g2j_dbl(acc);
        const std::int8_t d = kBn254UWnaf4[static_cast<std::size_t>(bit)];
        if (d != 0) {
            const std::size_t idx = static_cast<std::size_t>((d > 0 ? d : -d) >> 1);
            acc = g2j_add_pre(acc, odd[idx], odd_z2[idx], odd_z3[idx], d < 0);
        }
    }
    return acc;
}

[[nodiscard]] inline G2M g2m_frob(const G2M& q) noexcept {
    if (q.inf) return q;
    const auto& c = pairing_consts();
    return {q.x.conj() * c.g2, q.y.conj() * c.g3, false};
}

[[nodiscard]] inline G2M g2m_frob2(const G2M& q) noexcept {
    if (q.inf) return q;
    const auto& c = pairing_consts();
    return {fp2_mul_fp(q.x, c.g2_p2), fp2_mul_fp(q.y, c.g3_p2), false};
}

[[nodiscard]] inline G2M g2m_frob3(const G2M& q) noexcept {
    if (q.inf) return q;
    const auto& c = pairing_consts();
    return {q.x.conj() * c.g2_p3, q.y.conj() * c.g3_p3, false};
}

// Fast exact 63-bit BN254 G2 subgroup membership check (Scott / El Mrabet et al.):
// ker([u](1 + psi + psi^2 - 2*psi^3) + 1) == E'(Fp2)[r] == G2 (gcd(Norm, cofactor) == 1)!
// Single 63-bit 2-NAF scalar mul (62 dbl + 23 precomp adds vs 126 dbl + 56 adds: >2x faster!)
[[nodiscard]] inline bool g2m_is_in_subgroup(const G2M& q) noexcept {
    if (q.inf) return true;
    const G2M p1 = g2m_frob(q);
    const G2M p2 = g2m_frob2(q);
    const G2M p3 = g2m_frob3(q);
    G2J base = g2j_dbl({p3.x, -p3.y, Fp2::one()}); // -2 * psi^3(Q)
    base = g2j_madd(base, q);
    base = g2j_madd(base, p1);
    base = g2j_madd(base, p2);
    const G2J lhs = g2j_mul_u_naf(base); // [u](Q + psi(Q) + psi^2(Q) - 2*psi^3(Q))
    if (lhs.Z.is_zero()) return false;   // Q != O => -Q != O
    // Check lhs == -Q in projective coordinates: lhs.X == Q.x * Z^2 && lhs.Y == (-Q.y) * Z^3
    const Fp2 z2 = fp2_sqr(lhs.Z);
    const Fp2 z3 = z2 * lhs.Z;
    return lhs.X == (q.x * z2) && lhs.Y == ((-q.y) * z3);
}

// Homogeneous projective G2 point (X/Z, Y/Z) for Costello-Lange-Naehrig Miller loop (a = 0, b' = 3/xi)
struct G2H { Fp2 X{}, Y{}, Z{}; }; // O iff Z == 0

// Homogeneous D-type twist doubling + line evaluation (3M + 7S = 23 Fp muls vs 27 Jacobian; c11 = B - E is free!)
[[nodiscard]] inline bool miller_dbl_hom(G2H& t, const G1M& p, Line034& out_line) noexcept {
    if (t.Z.is_zero() || t.Y.is_zero()) {
        t = {Fp2::zero(), Fp2::one(), Fp2::zero()};
        return false;
    }
    const auto& pc = pairing_consts();
    const Fp2 D = fp2_sqr(t.X);
    const Fp2 B = fp2_sqr(t.Y);
    const Fp2 C = fp2_sqr(t.Z);
    const Fp2 E = pc.twist_3b * C;
    const Fp2 F = E + E + E; // 3E = 9*b'*Z^2
    const Fp2 G = B + F;
    const Fp2 A = fp2_sqr(t.X + t.Y) - D - B; // 2*X*Y
    const Fp2 H = fp2_sqr(t.Y + t.Z) - B - C; // 2*Y*Z
    const Fp2 X3 = A * (B - F);
    const Fp2 E2 = fp2_sqr(E);
    const Fp2 E2_3 = E2 + E2 + E2;
    const Fp2 E2_6 = E2_3 + E2_3;
    const Fp2 E2_12 = E2_6 + E2_6;
    const Fp2 Y3 = fp2_sqr(G) - E2_12;
    Fp2 Z3 = B * H;
    Z3 = Z3 + Z3;
    Z3 = Z3 + Z3;
    out_line.c00 = fp2_mul_fp(H, p.y);
    out_line.c10 = -fp2_mul_fp(D + D + D, p.x);
    out_line.c11 = B - E;
    t = {X3, Y3, Z3};
    return true;
}

// Homogeneous D-type twist mixed addition + line evaluation (11M + 2S = 37 Fp muls vs 41 Jacobian!)
[[nodiscard]] inline bool miller_madd_hom(G2H& t, const G2M& q, const G1M& p, Line034& out_line) noexcept {
    if (q.inf) return false;
    if (t.Z.is_zero()) {
        t = {q.x, q.y, Fp2::one()};
        return false;
    }
    const Fp2 theta = t.Y - q.y * t.Z;
    const Fp2 lam = t.X - q.x * t.Z;
    if (lam.is_zero()) {
        if (theta.is_zero()) return miller_dbl_hom(t, p, out_line);
        t = {Fp2::zero(), Fp2::one(), Fp2::zero()};
        return false;
    }
    const Fp2 C = fp2_sqr(lam);
    const Fp2 D = lam * C;
    const Fp2 E = fp2_sqr(theta);
    const Fp2 F = E * t.Z;
    const Fp2 G = t.X * C;
    const Fp2 H = D + F - (G + G);
    const Fp2 X3 = lam * H;
    const Fp2 Y3 = theta * (G - H) - t.Y * D;
    const Fp2 Z3 = t.Z * D;
    out_line.c00 = fp2_mul_fp(lam, p.y);
    out_line.c10 = -fp2_mul_fp(theta, p.x);
    out_line.c11 = theta * q.x - lam * q.y;
    t = {X3, Y3, Z3};
    return true;
}

// Shared multi-pairing Miller loop over 2-NAF(6u + 2) with homogeneous G2H + paired 034*034 -> 01234 absorption!
[[nodiscard]] Fp12 bn254_multi_miller_loop(std::span<const std::pair<G1M, G2M>> active) noexcept {
    if (active.empty()) return Fp12::one();
    constexpr std::size_t kStackMax = 8;
    std::array<G2H, kStackMax> t_stack{};
    std::array<G2M, kStackMax> negq_stack{};
    std::vector<G2H> t_heap;
    std::vector<G2M> negq_heap;
    G2H* ts = t_stack.data();
    G2M* negqs = negq_stack.data();
    if (active.size() > kStackMax) {
        t_heap.resize(active.size());
        negq_heap.resize(active.size());
        ts = t_heap.data();
        negqs = negq_heap.data();
    }
    for (std::size_t i = 0; i < active.size(); ++i) {
        ts[i] = {active[i].second.x, active[i].second.y, Fp2::one()};
        negqs[i] = {active[i].second.x, -active[i].second.y, false};
    }

    Fp12 f = Fp12::one();
    bool f_is_one = true;
    std::array<Line034, 16> line_buf{};
    std::size_t line_n = 0;

    auto flush_lines = [&]() noexcept {
        std::size_t idx = 0;
        if (f_is_one && line_n >= 2) {
            const Line01234 prod = line034_mul(line_buf[0], line_buf[1]);
            f = Fp12{prod.c0, Fp6{prod.c10, prod.c11, Fp2::zero()}};
            f_is_one = false;
            idx = 2;
        } else if (f_is_one && line_n == 1) {
            f = Fp12{Fp6{line_buf[0].c00, Fp2::zero(), Fp2::zero()},
                     Fp6{line_buf[0].c10, line_buf[0].c11, Fp2::zero()}};
            f_is_one = false;
            idx = 1;
        }
        while (idx + 1 < line_n) {
            const Line01234 prod = line034_mul(line_buf[idx], line_buf[idx + 1]);
            f = fp12_mul_01234(f, prod.c0, prod.c10, prod.c11);
            idx += 2;
        }
        if (idx < line_n) {
            f = fp12_mul_034(f, line_buf[idx].c00, line_buf[idx].c10, line_buf[idx].c11);
        }
        line_n = 0;
    };

    auto push_line = [&](const Line034& l) noexcept {
        line_buf[line_n++] = l;
        if (line_n == line_buf.size()) flush_lines();
    };

    // kAteLoopNaf[65] == +1 is MSB, loop bit 64 down to 0 (bit 64 skips fp12_sqr(1)!)
    for (int bit = 64; bit >= 0; --bit) {
        if (!f_is_one) f = fp12_sqr(f);
        const std::int8_t naf = kAteLoopNaf[static_cast<std::size_t>(bit)];
        for (std::size_t i = 0; i < active.size(); ++i) {
            Line034 l{};
            if (miller_dbl_hom(ts[i], active[i].first, l)) push_line(l);
            if (naf == 1) {
                if (miller_madd_hom(ts[i], active[i].second, active[i].first, l)) push_line(l);
            } else if (naf == -1) {
                if (miller_madd_hom(ts[i], negqs[i], active[i].first, l)) push_line(l);
            }
        }
        flush_lines();
    }
    // Frobenius endomorphism steps: Q1 = frob(Q), Q2 = -frob^2(Q)
    for (std::size_t i = 0; i < active.size(); ++i) {
        const G2M q1 = g2m_frob(active[i].second);
        G2M q2 = g2m_frob2(active[i].second);
        q2.y = -q2.y;
        Line034 l{};
        if (miller_madd_hom(ts[i], q1, active[i].first, l)) push_line(l);
        if (miller_madd_hom(ts[i], q2, active[i].first, l)) push_line(l);
    }
    flush_lines();
    return f;
}

// Fuentes-Castaneda et al. (2011) cyclotomic final exponentiation:
// Computes f^(c * (p^4 - p^2 + 1) / r) with gcd(c, r) == 1 using only 3 exp_u calls + Granger-Scott squarings!
[[nodiscard]] Fp12 bn254_final_exp(const Fp12& f) noexcept {
    // Easy part: f2 = f^((p^6 - 1)(p^2 + 1)) lies in the cyclotomic subgroup G_{Phi_6}(Fp2)
    const Fp12 f1 = f.conj() * fp12_inv(f);
    const Fp12 f2 = fp12_frob2(f1) * f1;

    // Hard part (Fuentes-Castaneda): 3 x 63-bit 2-NAF cyclotomic exp_u + 10 Fp12 muls
    const Fp12 ft1 = fp12_cyc_exp_u(f2);   // f2^u
    const Fp12 ft2 = fp12_cyc_exp_u(ft1);  // f2^(u^2)
    const Fp12 ft3 = fp12_cyc_exp_u(ft2);  // f2^(u^3)

    const Fp12 a = fp12_cyc_sqr(ft1);      // f2^(2u)
    const Fp12 b = fp12_cyc_sqr(a);        // f2^(4u)

    const Fp12 d2 = fp12_cyc_sqr(ft2);     // f2^(2u^2)
    const Fp12 d4 = fp12_cyc_sqr(d2);      // f2^(4u^2)
    const Fp12 d = d2 * d4;                // f2^(6u^2)

    const Fp12 g2 = fp12_cyc_sqr(ft3);     // f2^(2u^3)
    const Fp12 g4 = fp12_cyc_sqr(g2);      // f2^(4u^3)
    const Fp12 g = fp12_cyc_sqr(g2 * g4);  // f2^(12u^3)

    const Fp12 y1 = g * d * b;             // lambda_1 = 12u^3 + 6u^2 + 4u
    const Fp12 y2 = y1 * a;                // lambda_2 = 12u^3 + 6u^2 + 6u
    const Fp12 y0 = y2 * d * f2;           // lambda_0 = 12u^3 + 12u^2 + 6u + 1
    const Fp12 y3 = y1 * f2.conj();        // lambda_3 = 12u^3 + 6u^2 + 4u - 1

    const Fp12 p1 = fp12_frob1(y1);
    const Fp12 p2 = fp12_frob2(y2);
    const Fp12 p3 = fp12_frob3(y3);
    return y0 * p1 * p2 * p3;
}

[[nodiscard]] std::optional<U256> parse_fp_coord(std::string_view s) {
    auto b = s.starts_with("0x") || s.starts_with("0X") ? BigUint::from_hex(s.substr(2)) : BigUint::from_dec(s);
    if (!b) return std::nullopt;
    BigUint bp;
    bp.limbs.assign(kBn254P.begin(), kBn254P.end());
    bp.trim();
    if (BigUint::cmp(*b, bp) >= 0) return std::nullopt;
    U256 out{};
    for (std::size_t i = 0; i < std::min<std::size_t>(4, b->limbs.size()); ++i) out[i] = b->limbs[i];
    return out;
}

[[nodiscard]] std::optional<Bn254G1> parse_json_g1(const json::Value* v) {
    if (!v || !v->is_array()) return std::nullopt;
    const auto& arr = v->as_array();
    if (arr.size() < 2) return std::nullopt;
    auto x = parse_fp_coord(arr[0].as_str());
    auto y = parse_fp_coord(arr[1].as_str());
    if (!x || !y) return std::nullopt;
    if (arr.size() >= 3 && arr[2].as_str() == "0") return Bn254G1{{}, {}, true};
    Bn254G1 p{*x, *y, false};
    if (!p.is_on_curve()) return std::nullopt;
    return p;
}

[[nodiscard]] std::optional<Bn254G2> parse_json_g2(const json::Value* v) {
    if (!v || !v->is_array()) return std::nullopt;
    const auto& arr = v->as_array();
    if (arr.size() < 2 || !arr[0].is_array() || !arr[1].is_array()) return std::nullopt;
    const auto& xa = arr[0].as_array();
    const auto& ya = arr[1].as_array();
    if (xa.size() < 2 || ya.size() < 2) return std::nullopt;
    auto x0 = parse_fp_coord(xa[0].as_str());
    auto x1 = parse_fp_coord(xa[1].as_str());
    auto y0 = parse_fp_coord(ya[0].as_str());
    auto y1 = parse_fp_coord(ya[1].as_str());
    if (!x0 || !x1 || !y0 || !y1) return std::nullopt;
    Bn254G2 q{{*x0, *x1}, {*y0, *y1}, false};
    if (!q.is_on_curve()) return std::nullopt;
    return q;
}

} // namespace

// =============================================================================
// 1. BigUint Implementation
// =============================================================================
void BigUint::trim() noexcept {
    while (!limbs.empty() && limbs.back() == 0) limbs.pop_back();
}

std::size_t BigUint::bit_length() const noexcept {
    if (limbs.empty()) return 0;
    return (limbs.size() - 1) * 64 + (64 - static_cast<std::size_t>(std::countl_zero(limbs.back())));
}

bool BigUint::get_bit(std::size_t idx) const noexcept {
    std::size_t l = idx / 64;
    if (l >= limbs.size()) return false;
    return ((limbs[l] >> (idx % 64)) & 1ULL) != 0;
}

BigUint BigUint::from_be_bytes(std::span<const std::uint8_t> bytes) {
    BigUint out;
    out.limbs.assign((bytes.size() + 7) / 8, 0);
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        std::size_t rev = bytes.size() - 1 - i;
        out.limbs[rev / 8] |= static_cast<std::uint64_t>(bytes[i]) << ((rev % 8) * 8);
    }
    out.trim();
    return out;
}

std::optional<BigUint> BigUint::from_hex(std::string_view hex) {
    if (hex.starts_with("0x") || hex.starts_with("0X")) hex.remove_prefix(2);
    if (hex.empty()) return BigUint(0);
    std::string padded(hex);
    if (padded.size() % 2 == 1) padded.insert(padded.begin(), '0');
    auto raw = fsus::from_hex(padded, false);
    if (!raw) return std::nullopt;
    return from_be_bytes(*raw);
}

std::optional<BigUint> BigUint::from_dec(std::string_view dec) {
    if (dec.empty()) return std::nullopt;
    BigUint acc(0);
    std::size_t pos = 0;
    while (pos < dec.size()) {
        const std::size_t take = std::min<std::size_t>(19, dec.size() - pos);
        std::uint64_t chunk = 0;
        std::uint64_t mult = 1;
        for (std::size_t k = 0; k < take; ++k) {
            const char c = dec[pos + k];
            if (c < '0' || c > '9') return std::nullopt;
            chunk = chunk * 10ULL + static_cast<std::uint64_t>(c - '0');
            mult *= 10ULL;
        }
        pos += take;
        if (acc.limbs.empty()) {
            if (chunk != 0) acc.limbs.push_back(chunk);
        } else {
            u128 carry = chunk;
            for (auto& limb : acc.limbs) {
                carry += static_cast<u128>(limb) * mult;
                limb = static_cast<std::uint64_t>(carry);
                carry >>= 64;
            }
            if (carry != 0) acc.limbs.push_back(static_cast<std::uint64_t>(carry));
        }
    }
    acc.trim();
    return acc;
}

std::vector<std::uint8_t> BigUint::to_be_bytes(std::size_t min_len) const {
    std::size_t n = std::max(min_len, (bit_length() + 7) / 8);
    if (n == 0) return {0};
    std::vector<std::uint8_t> out(n, 0);
    for (std::size_t i = 0; i < n; ++i) {
        std::size_t l = i / 8;
        if (l < limbs.size()) {
            out[n - 1 - i] = static_cast<std::uint8_t>((limbs[l] >> ((i % 8) * 8)) & 0xFFu);
        }
    }
    return out;
}

std::string BigUint::to_hex() const {
    if (is_zero()) return "0";
    auto b = to_be_bytes();
    std::string s = to_lower_hex(b);
    std::size_t p = 0;
    while (p + 1 < s.size() && s[p] == '0') ++p;
    return s.substr(p);
}

int BigUint::cmp(const BigUint& a, const BigUint& b) noexcept {
    if (a.limbs.size() != b.limbs.size()) return a.limbs.size() < b.limbs.size() ? -1 : 1;
    for (std::size_t i = a.limbs.size(); i-- > 0;) {
        if (a.limbs[i] != b.limbs[i]) return a.limbs[i] < b.limbs[i] ? -1 : 1;
    }
    return 0;
}

BigUint BigUint::add(const BigUint& a, const BigUint& b) {
    std::size_t n = std::max(a.limbs.size(), b.limbs.size());
    BigUint r;
    r.limbs.resize(n, 0);
    u128 carry = 0;
    for (std::size_t i = 0; i < n; ++i) {
        carry += (i < a.limbs.size() ? a.limbs[i] : 0ULL);
        carry += (i < b.limbs.size() ? b.limbs[i] : 0ULL);
        r.limbs[i] = static_cast<std::uint64_t>(carry);
        carry >>= 64;
    }
    if (carry) r.limbs.push_back(static_cast<std::uint64_t>(carry));
    r.trim();
    return r;
}

namespace {

// The caller ensures value is at least subtrahend.
void subtract_in_place(BigUint& value, const BigUint& subtrahend) noexcept {
    std::uint64_t borrow = 0;
    for (std::size_t i = 0; i < value.limbs.size(); ++i) {
        const auto limb = i < subtrahend.limbs.size() ? subtrahend.limbs[i] : 0;
        const auto difference = static_cast<u128>(value.limbs[i]) - limb - borrow;
        value.limbs[i] = static_cast<std::uint64_t>(difference);
        borrow = static_cast<std::uint64_t>(difference >> 127);
    }
    value.trim();
}

[[nodiscard]] std::uint64_t biguint_mod_u64(const BigUint& a, std::uint64_t d) noexcept {
    u128 rem = 0;
    for (std::size_t i = a.limbs.size(); i-- > 0;) {
        rem = ((rem << 64) | a.limbs[i]) % d;
    }
    return static_cast<std::uint64_t>(rem);
}

// Knuth Algorithm D 64-bit multi-limb division (~50x faster than bit-by-bit)
BigUint divide_remainder(const BigUint& dividend, const BigUint& divisor, BigUint* quotient) {
    if (divisor.is_zero()) throw std::runtime_error("BigUint division by zero");
    const int order = BigUint::cmp(dividend, divisor);
    if (order < 0) return dividend;
    if (order == 0) {
        if (quotient) quotient->limbs.assign(1, 1);
        return {};
    }

    const std::size_t n = divisor.limbs.size();
    const std::size_t dlen = dividend.limbs.size();

    // Fast single-limb divisor path
    if (n == 1) {
        const std::uint64_t d = divisor.limbs[0];
        if (quotient) quotient->limbs.resize(dlen, 0);
        u128 rem = 0;
        for (std::size_t i = dlen; i-- > 0;) {
            const u128 cur = (rem << 64) | dividend.limbs[i];
            if (quotient) quotient->limbs[i] = static_cast<std::uint64_t>(cur / d);
            rem = cur % d;
        }
        if (quotient) quotient->trim();
        return rem == 0 ? BigUint{} : BigUint(static_cast<std::uint64_t>(rem));
    }

    // Multi-limb Knuth Algorithm D (n >= 2, m = dlen - n >= 0)
    const std::size_t m = dlen - n;
    const unsigned shift = static_cast<unsigned>(std::countl_zero(divisor.limbs[n - 1]));

    constexpr std::size_t kStackV = 64;
    constexpr std::size_t kStackU = 130;
    std::uint64_t v_stack[kStackV];
    std::uint64_t u_stack[kStackU];
    std::vector<std::uint64_t> v_heap, u_heap;
    std::uint64_t* v = v_stack;
    std::uint64_t* u = u_stack;
    if (n > kStackV) { v_heap.resize(n); v = v_heap.data(); }
    if (dlen + 1 > kStackU) { u_heap.resize(dlen + 1); u = u_heap.data(); }

    if (shift == 0) {
        std::memcpy(v, divisor.limbs.data(), n * sizeof(std::uint64_t));
        std::memcpy(u, dividend.limbs.data(), dlen * sizeof(std::uint64_t));
        u[dlen] = 0;
    } else {
        const unsigned rshift = 64u - shift;
        for (std::size_t i = n - 1; i > 0; --i) {
            v[i] = (divisor.limbs[i] << shift) | (divisor.limbs[i - 1] >> rshift);
        }
        v[0] = divisor.limbs[0] << shift;
        u[dlen] = dividend.limbs[dlen - 1] >> rshift;
        for (std::size_t i = dlen - 1; i > 0; --i) {
            u[i] = (dividend.limbs[i] << shift) | (dividend.limbs[i - 1] >> rshift);
        }
        u[0] = dividend.limbs[0] << shift;
    }

    if (quotient) quotient->limbs.assign(m + 1, 0);
    const std::uint64_t vn1 = v[n - 1];
    const std::uint64_t vn2 = v[n - 2];
    constexpr u128 kBase = static_cast<u128>(1) << 64;

    for (std::size_t j = m + 1; j-- > 0;) {
        const u128 num = (static_cast<u128>(u[j + n]) << 64) | u[j + n - 1];
        u128 qhat = (u[j + n] == vn1) ? ~0ULL : (num / vn1);
        u128 rhat = (u[j + n] == vn1) ? (static_cast<u128>(u[j + n - 1]) + vn1) : (num % vn1);
        while (rhat < kBase && qhat * vn2 > ((rhat << 64) | u[j + n - 2])) {
            --qhat;
            rhat += vn1;
        }
        const std::uint64_t qd = static_cast<std::uint64_t>(qhat);
        std::uint64_t borrow = 0;
        for (std::size_t i = 0; i < n; ++i) {
            const u128 p = static_cast<u128>(qd) * v[i] + borrow;
            const std::uint64_t p_lo = static_cast<std::uint64_t>(p);
            const std::uint64_t ui = u[j + i];
            u[j + i] = ui - p_lo;
            borrow = static_cast<std::uint64_t>(p >> 64) + (ui < p_lo ? 1ULL : 0ULL);
        }
        const std::uint64_t un = u[j + n];
        const bool underflow = un < borrow;
        u[j + n] = un - borrow;

        std::uint64_t q_final = qd;
        if (underflow) {
            --q_final;
            u128 carry = 0;
            for (std::size_t i = 0; i < n; ++i) {
                carry += static_cast<u128>(u[j + i]) + v[i];
                u[j + i] = static_cast<std::uint64_t>(carry);
                carry >>= 64;
            }
            u[j + n] += static_cast<std::uint64_t>(carry);
        }
        if (quotient) quotient->limbs[j] = q_final;
    }

    BigUint remainder;
    remainder.limbs.resize(n);
    if (shift == 0) {
        std::memcpy(remainder.limbs.data(), u, n * sizeof(std::uint64_t));
    } else {
        const unsigned lshift = 64u - shift;
        for (std::size_t i = 0; i + 1 < n; ++i) {
            remainder.limbs[i] = (u[i] >> shift) | (u[i + 1] << lshift);
        }
        remainder.limbs[n - 1] = u[n - 1] >> shift;
    }
    remainder.trim();
    if (quotient) quotient->trim();
    return remainder;
}

} // namespace

BigUint BigUint::sub(const BigUint& a, const BigUint& b) {
    if (cmp(a, b) <= 0) return {};
    BigUint result = a;
    subtract_in_place(result, b);
    return result;
}

BigUint BigUint::mul(const BigUint& a, const BigUint& b) {
    if (a.is_zero() || b.is_zero()) return BigUint(0);
    BigUint r;
    r.limbs.assign(a.limbs.size() + b.limbs.size(), 0);
    for (std::size_t i = 0; i < a.limbs.size(); ++i) {
        u128 carry = 0;
        for (std::size_t j = 0; j < b.limbs.size(); ++j) {
            carry += static_cast<u128>(a.limbs[i]) * b.limbs[j] + r.limbs[i + j];
            r.limbs[i + j] = static_cast<std::uint64_t>(carry);
            carry >>= 64;
        }
        r.limbs[i + b.limbs.size()] += static_cast<std::uint64_t>(carry);
    }
    r.trim();
    return r;
}

std::pair<BigUint, BigUint> BigUint::divmod(const BigUint& a, const BigUint& b) {
    BigUint quotient;
    auto remainder = divide_remainder(a, b, &quotient);
    quotient.trim();
    return {std::move(quotient), std::move(remainder)};
}

BigUint BigUint::mod(const BigUint& a, const BigUint& m) { return divide_remainder(a, m, nullptr); }
BigUint BigUint::mod_mul(const BigUint& a, const BigUint& b, const BigUint& m) { return mod(mul(a, b), m); }

namespace {

[[nodiscard]] inline std::uint64_t hide_mask_from_optimizer(std::uint64_t mask) noexcept {
    // Preserve the value while preventing the compiler from replacing the mask selection with a branch.
    asm volatile("" : "+r"(mask));
    return mask;
}

constexpr std::size_t kMaxMontLimbs = 64; // Supports up to 4096-bit odd moduli on stack

#if defined(__aarch64__)
// 8-limb register-resident zero-shift CIOS Montgomery multiplication (512-bit: RSA-512 & Blind RSA-1024 CRT!)
// Keeps accumulator t0..t8 in registers across all 8 iterations with zero stack loads/stores and zero shift copies.
void mont_mul8_arm64(std::uint64_t* out, const std::uint64_t* a, const std::uint64_t* b,
                     const std::uint64_t* mod, std::uint64_t inv) noexcept {
    std::uint64_t t0 = 0, t1 = 0, t2 = 0, t3 = 0, t4 = 0, t5 = 0, t6 = 0, t7 = 0, t8 = 0, t9 = 0;
    std::uint64_t b0, b1, b2, b3, lo, hi, c, k, s;
    const std::uint64_t* ap = a;
    std::uint64_t cnt = 8;
    __asm__ (
        "1:\n\t"
        "ldr   %[s],  [%[ap]], #8\n\t"
        // Accumulate s * b[0..7] into (t0..t8, t9)
        "ldp   %[b0], %[b1], [%[bp], #0]\n\t"
        "ldp   %[b2], %[b3], [%[bp], #16]\n\t"
        "mul   %[lo], %[s],  %[b0]\n\t"
        "mul   %[hi], %[s],  %[b1]\n\t"
        "mul   %[c],  %[s],  %[b2]\n\t"
        "mul   %[k],  %[s],  %[b3]\n\t"
        "adds  %[t0], %[t0], %[lo]\n\t"
        "adcs  %[t1], %[t1], %[hi]\n\t"
        "adcs  %[t2], %[t2], %[c]\n\t"
        "adcs  %[t3], %[t3], %[k]\n\t"
        "ldp   %[b0], %[b1], [%[bp], #32]\n\t"
        "ldp   %[b2], %[b3], [%[bp], #48]\n\t"
        "mul   %[lo], %[s],  %[b0]\n\t"
        "mul   %[hi], %[s],  %[b1]\n\t"
        "mul   %[c],  %[s],  %[b2]\n\t"
        "mul   %[k],  %[s],  %[b3]\n\t"
        "adcs  %[t4], %[t4], %[lo]\n\t"
        "adcs  %[t5], %[t5], %[hi]\n\t"
        "adcs  %[t6], %[t6], %[c]\n\t"
        "adcs  %[t7], %[t7], %[k]\n\t"
        "adcs  %[t8], %[t8], xzr\n\t"
        "adc   %[t9], xzr,   xzr\n\t"
        "ldp   %[b0], %[b1], [%[bp], #0]\n\t"
        "ldp   %[b2], %[b3], [%[bp], #16]\n\t"
        "umulh %[lo], %[s],  %[b0]\n\t"
        "umulh %[hi], %[s],  %[b1]\n\t"
        "umulh %[c],  %[s],  %[b2]\n\t"
        "umulh %[k],  %[s],  %[b3]\n\t"
        "adds  %[t1], %[t1], %[lo]\n\t"
        "adcs  %[t2], %[t2], %[hi]\n\t"
        "adcs  %[t3], %[t3], %[c]\n\t"
        "adcs  %[t4], %[t4], %[k]\n\t"
        "ldp   %[b0], %[b1], [%[bp], #32]\n\t"
        "ldp   %[b2], %[b3], [%[bp], #48]\n\t"
        "umulh %[lo], %[s],  %[b0]\n\t"
        "umulh %[hi], %[s],  %[b1]\n\t"
        "umulh %[c],  %[s],  %[b2]\n\t"
        "umulh %[k],  %[s],  %[b3]\n\t"
        "adcs  %[t5], %[t5], %[lo]\n\t"
        "adcs  %[t6], %[t6], %[hi]\n\t"
        "adcs  %[t7], %[t7], %[c]\n\t"
        "adcs  %[t8], %[t8], %[k]\n\t"
        "adc   %[t9], %[t9], xzr\n\t"
        // Reduce t0 in-place shifting t1..t9 -> t0..t8
        "mul   %[s],  %[t0], %[inv]\n\t"
        "ldp   %[b0], %[b1], [%[mp], #0]\n\t"
        "ldp   %[b2], %[b3], [%[mp], #16]\n\t"
        "mul   %[lo], %[s],  %[b0]\n\t"
        "mul   %[hi], %[s],  %[b1]\n\t"
        "mul   %[c],  %[s],  %[b2]\n\t"
        "mul   %[k],  %[s],  %[b3]\n\t"
        "adds  xzr,   %[t0], %[lo]\n\t"
        "adcs  %[t0], %[t1], %[hi]\n\t"
        "adcs  %[t1], %[t2], %[c]\n\t"
        "adcs  %[t2], %[t3], %[k]\n\t"
        "ldp   %[b0], %[b1], [%[mp], #32]\n\t"
        "ldp   %[b2], %[b3], [%[mp], #48]\n\t"
        "mul   %[lo], %[s],  %[b0]\n\t"
        "mul   %[hi], %[s],  %[b1]\n\t"
        "mul   %[c],  %[s],  %[b2]\n\t"
        "mul   %[k],  %[s],  %[b3]\n\t"
        "adcs  %[t3], %[t4], %[lo]\n\t"
        "adcs  %[t4], %[t5], %[hi]\n\t"
        "adcs  %[t5], %[t6], %[c]\n\t"
        "adcs  %[t6], %[t7], %[k]\n\t"
        "adcs  %[t7], %[t8], xzr\n\t"
        "adc   %[t8], %[t9], xzr\n\t"
        "ldp   %[b0], %[b1], [%[mp], #0]\n\t"
        "ldp   %[b2], %[b3], [%[mp], #16]\n\t"
        "umulh %[lo], %[s],  %[b0]\n\t"
        "umulh %[hi], %[s],  %[b1]\n\t"
        "umulh %[c],  %[s],  %[b2]\n\t"
        "umulh %[k],  %[s],  %[b3]\n\t"
        "adds  %[t0], %[t0], %[lo]\n\t"
        "adcs  %[t1], %[t1], %[hi]\n\t"
        "adcs  %[t2], %[t2], %[c]\n\t"
        "adcs  %[t3], %[t3], %[k]\n\t"
        "ldp   %[b0], %[b1], [%[mp], #32]\n\t"
        "ldp   %[b2], %[b3], [%[mp], #48]\n\t"
        "umulh %[lo], %[s],  %[b0]\n\t"
        "umulh %[hi], %[s],  %[b1]\n\t"
        "umulh %[c],  %[s],  %[b2]\n\t"
        "umulh %[k],  %[s],  %[b3]\n\t"
        "adcs  %[t4], %[t4], %[lo]\n\t"
        "adcs  %[t5], %[t5], %[hi]\n\t"
        "adcs  %[t6], %[t6], %[c]\n\t"
        "adcs  %[t7], %[t7], %[k]\n\t"
        "adc   %[t8], %[t8], xzr\n\t"
        "subs  %[cnt], %[cnt], #1\n\t"
        "b.ne  1b\n\t"
        : [t0] "+&r" (t0), [t1] "+&r" (t1), [t2] "+&r" (t2), [t3] "+&r" (t3),
          [t4] "+&r" (t4), [t5] "+&r" (t5), [t6] "+&r" (t6), [t7] "+&r" (t7),
          [t8] "+&r" (t8), [t9] "+&r" (t9), [ap] "+&r" (ap), [cnt] "+&r" (cnt),
          [b0] "=&r" (b0), [b1] "=&r" (b1), [b2] "=&r" (b2), [b3] "=&r" (b3),
          [lo] "=&r" (lo), [hi] "=&r" (hi), [c] "=&r" (c), [k] "=&r" (k), [s] "=&r" (s)
        : [bp] "r" (b), [mp] "r" (mod), [inv] "r" (inv),
          "m" (*reinterpret_cast<const std::uint64_t(*)[8]>(a)),
          "m" (*reinterpret_cast<const std::uint64_t(*)[8]>(b)),
          "m" (*reinterpret_cast<const std::uint64_t(*)[8]>(mod))
        : "cc"
    );
    const std::uint64_t t[8] = {t0, t1, t2, t3, t4, t5, t6, t7};
    std::uint64_t diff[8];
    std::uint64_t borrow = 0;
    for (std::size_t i = 0; i < 8; ++i) {
        const u128 d = static_cast<u128>(t[i]) - mod[i] - borrow;
        diff[i] = static_cast<std::uint64_t>(d);
        borrow = static_cast<std::uint64_t>(d >> 127);
    }
    const std::uint64_t mask = hide_mask_from_optimizer(0ULL - (t8 | (1ULL - borrow)));
    for (std::size_t i = 0; i < 8; ++i) {
        out[i] = (diff[i] & mask) | (t[i] & ~mask);
    }
}

// 8-limb squaring + deferred-carry register-resident Montgomery reduction (m0..m7 pinned in regs: zero mod loads!)
void mont_sqr8_arm64(std::uint64_t* out, const std::uint64_t* a,
                     const std::uint64_t* mod, std::uint64_t inv) noexcept {
    // A = A_lo + B^4 * A_hi => A^2 = A_lo^2 + B^8 * A_hi^2 + 2 * B^4 * (A_lo * A_hi) (10 + 10 + 16 = 36 muls!)
    // Stage sq_lo -> mid -> sq_hi sequentially to keep register pressure low (zero spills!).
    alignas(16) std::uint64_t w[16];
    const U256 alo{a[0], a[1], a[2], a[3]};
    const U256 ahi{a[4], a[5], a[6], a[7]};
    {
        const U512 sq_lo = u256_sqr_wide_254(alo);
        std::memcpy(w, sq_lo.data(), 8 * sizeof(std::uint64_t));
    }
    {
        const U512 sq_hi = u256_sqr_wide_254(ahi);
        std::memcpy(w + 8, sq_hi.data(), 8 * sizeof(std::uint64_t));
    }
    {
        const U512 mid = u256_mul_wide_254(alo, ahi);
        std::uint64_t m0 = mid[0], m1 = mid[1], m2 = mid[2], m3 = mid[3];
        std::uint64_t m4 = mid[4], m5 = mid[5], m6 = mid[6], m7 = mid[7], m8;
        std::uint64_t x0, x1, x2, x3;
        __asm__ (
            "adds %[m0], %[m0], %[m0]\n\t"
            "adcs %[m1], %[m1], %[m1]\n\t"
            "adcs %[m2], %[m2], %[m2]\n\t"
            "adcs %[m3], %[m3], %[m3]\n\t"
            "adcs %[m4], %[m4], %[m4]\n\t"
            "adcs %[m5], %[m5], %[m5]\n\t"
            "adcs %[m6], %[m6], %[m6]\n\t"
            "adcs %[m7], %[m7], %[m7]\n\t"
            "adc  %[m8], xzr,   xzr\n\t"
            "ldp  %[x0], %[x1], [%[wp], #32]\n\t"
            "ldp  %[x2], %[x3], [%[wp], #48]\n\t"
            "adds %[x0], %[x0], %[m0]\n\t"
            "adcs %[x1], %[x1], %[m1]\n\t"
            "adcs %[x2], %[x2], %[m2]\n\t"
            "adcs %[x3], %[x3], %[m3]\n\t"
            "stp  %[x0], %[x1], [%[wp], #32]\n\t"
            "stp  %[x2], %[x3], [%[wp], #48]\n\t"
            "ldp  %[x0], %[x1], [%[wp], #64]\n\t"
            "ldp  %[x2], %[x3], [%[wp], #80]\n\t"
            "adcs %[x0], %[x0], %[m4]\n\t"
            "adcs %[x1], %[x1], %[m5]\n\t"
            "adcs %[x2], %[x2], %[m6]\n\t"
            "adcs %[x3], %[x3], %[m7]\n\t"
            "stp  %[x0], %[x1], [%[wp], #64]\n\t"
            "stp  %[x2], %[x3], [%[wp], #80]\n\t"
            "ldp  %[x0], %[x1], [%[wp], #96]\n\t"
            "ldp  %[x2], %[x3], [%[wp], #112]\n\t"
            "adcs %[x0], %[x0], %[m8]\n\t"
            "adcs %[x1], %[x1], xzr\n\t"
            "adcs %[x2], %[x2], xzr\n\t"
            "adc  %[x3], %[x3], xzr\n\t"
            "stp  %[x0], %[x1], [%[wp], #96]\n\t"
            "stp  %[x2], %[x3], [%[wp], #112]\n\t"
            : [m0] "+&r" (m0), [m1] "+&r" (m1), [m2] "+&r" (m2), [m3] "+&r" (m3),
              [m4] "+&r" (m4), [m5] "+&r" (m5), [m6] "+&r" (m6), [m7] "+&r" (m7),
              [m8] "=&r" (m8), [x0] "=&r" (x0), [x1] "=&r" (x1), [x2] "=&r" (x2), [x3] "=&r" (x3),
              "+m" (w)
            : [wp] "r" (w)
            : "cc"
        );
    }

    // Deferred-carry 8-round Montgomery reduction with ALL 8 limbs of mod pinned in m0..m7!
    std::uint64_t t0 = w[0], t1 = w[1], t2 = w[2], t3 = w[3];
    std::uint64_t t4 = w[4], t5 = w[5], t6 = w[6], t7 = w[7], t8;
    const std::uint64_t m0 = mod[0], m1 = mod[1], m2 = mod[2], m3 = mod[3];
    const std::uint64_t m4 = mod[4], m5 = mod[5], m6 = mod[6], m7 = mod[7];
    std::uint64_t lo, hi, c, k, s;
    std::uint64_t cnt = 8;
    __asm__ (
        "1:\n\t"
        "mul   %[s],  %[t0], %[inv]\n\t"
        "mul   %[lo], %[s],  %[m0]\n\t"
        "mul   %[hi], %[s],  %[m1]\n\t"
        "mul   %[c],  %[s],  %[m2]\n\t"
        "mul   %[k],  %[s],  %[m3]\n\t"
        "adds  xzr,   %[t0], %[lo]\n\t"
        "adcs  %[t0], %[t1], %[hi]\n\t"
        "adcs  %[t1], %[t2], %[c]\n\t"
        "adcs  %[t2], %[t3], %[k]\n\t"
        "mul   %[lo], %[s],  %[m4]\n\t"
        "mul   %[hi], %[s],  %[m5]\n\t"
        "mul   %[c],  %[s],  %[m6]\n\t"
        "mul   %[k],  %[s],  %[m7]\n\t"
        "adcs  %[t3], %[t4], %[lo]\n\t"
        "adcs  %[t4], %[t5], %[hi]\n\t"
        "adcs  %[t5], %[t6], %[c]\n\t"
        "adcs  %[t6], %[t7], %[k]\n\t"
        "adc   %[t7], xzr,   xzr\n\t"
        "umulh %[lo], %[s],  %[m0]\n\t"
        "umulh %[hi], %[s],  %[m1]\n\t"
        "umulh %[c],  %[s],  %[m2]\n\t"
        "umulh %[k],  %[s],  %[m3]\n\t"
        "adds  %[t0], %[t0], %[lo]\n\t"
        "adcs  %[t1], %[t1], %[hi]\n\t"
        "adcs  %[t2], %[t2], %[c]\n\t"
        "adcs  %[t3], %[t3], %[k]\n\t"
        "umulh %[lo], %[s],  %[m4]\n\t"
        "umulh %[hi], %[s],  %[m5]\n\t"
        "umulh %[c],  %[s],  %[m6]\n\t"
        "umulh %[k],  %[s],  %[m7]\n\t"
        "adcs  %[t4], %[t4], %[lo]\n\t"
        "adcs  %[t5], %[t5], %[hi]\n\t"
        "adcs  %[t6], %[t6], %[c]\n\t"
        "adc   %[t7], %[t7], %[k]\n\t"
        "subs  %[cnt], %[cnt], #1\n\t"
        "b.ne  1b\n\t"
        // Add upper 512 bits w[8..15]
        "ldp   %[lo], %[hi], [%[wh], #0]\n\t"
        "ldp   %[c],  %[k],  [%[wh], #16]\n\t"
        "adds  %[t0], %[t0], %[lo]\n\t"
        "adcs  %[t1], %[t1], %[hi]\n\t"
        "adcs  %[t2], %[t2], %[c]\n\t"
        "adcs  %[t3], %[t3], %[k]\n\t"
        "ldp   %[lo], %[hi], [%[wh], #32]\n\t"
        "ldp   %[c],  %[k],  [%[wh], #48]\n\t"
        "adcs  %[t4], %[t4], %[lo]\n\t"
        "adcs  %[t5], %[t5], %[hi]\n\t"
        "adcs  %[t6], %[t6], %[c]\n\t"
        "adcs  %[t7], %[t7], %[k]\n\t"
        "adc   %[t8], xzr,   xzr\n\t"
        : [t0] "+&r" (t0), [t1] "+&r" (t1), [t2] "+&r" (t2), [t3] "+&r" (t3),
          [t4] "+&r" (t4), [t5] "+&r" (t5), [t6] "+&r" (t6), [t7] "+&r" (t7),
          [t8] "=&r" (t8), [cnt] "+&r" (cnt),
          [lo] "=&r" (lo), [hi] "=&r" (hi), [c] "=&r" (c), [k] "=&r" (k), [s] "=&r" (s)
        : [m0] "r" (m0), [m1] "r" (m1), [m2] "r" (m2), [m3] "r" (m3),
          [m4] "r" (m4), [m5] "r" (m5), [m6] "r" (m6), [m7] "r" (m7),
          [wh] "r" (w + 8), [inv] "r" (inv),
          "m" (*reinterpret_cast<const std::uint64_t(*)[8]>(w + 8))
        : "cc"
    );
    const std::uint64_t t[8] = {t0, t1, t2, t3, t4, t5, t6, t7};
    std::uint64_t diff[8];
    std::uint64_t borrow = 0;
    for (std::size_t i = 0; i < 8; ++i) {
        const u128 d = static_cast<u128>(t[i]) - mod[i] - borrow;
        diff[i] = static_cast<std::uint64_t>(d);
        borrow = static_cast<std::uint64_t>(d >> 127);
    }
    const std::uint64_t mask = hide_mask_from_optimizer(0ULL - (t8 | (1ULL - borrow)));
    for (std::size_t i = 0; i < 8; ++i) {
        out[i] = (diff[i] & mask) | (t[i] & ~mask);
    }
}

// 4-limb ARM64 ASM multiply-accumulate: dst[0..3] += s * src[0..3] + cin, returns 64-bit carry out
[[nodiscard]] inline std::uint64_t addmul4_arm64(
    std::uint64_t* dst, const std::uint64_t* src, std::uint64_t s, std::uint64_t cin) noexcept {
    std::uint64_t b0, b1, b2, b3, t0, t1, t2, t3, lo, hi, c, k, cout;
    __asm__ (
        "ldp   %[b0], %[b1], [%[bp], #0]\n\t"
        "ldp   %[b2], %[b3], [%[bp], #16]\n\t"
        "ldp   %[t0], %[t1], [%[tp], #0]\n\t"
        "ldp   %[t2], %[t3], [%[tp], #16]\n\t"
        "mul   %[lo], %[s],  %[b0]\n\t"
        "mul   %[hi], %[s],  %[b1]\n\t"
        "mul   %[c],  %[s],  %[b2]\n\t"
        "mul   %[k],  %[s],  %[b3]\n\t"
        "adds  %[t0], %[t0], %[lo]\n\t"
        "adcs  %[t1], %[t1], %[hi]\n\t"
        "adcs  %[t2], %[t2], %[c]\n\t"
        "adcs  %[t3], %[t3], %[k]\n\t"
        "adc   %[cout], xzr, xzr\n\t"
        "umulh %[lo], %[s],  %[b0]\n\t"
        "umulh %[hi], %[s],  %[b1]\n\t"
        "umulh %[c],  %[s],  %[b2]\n\t"
        "umulh %[k],  %[s],  %[b3]\n\t"
        "adds  %[t0], %[t0], %[cin]\n\t"
        "adcs  %[t1], %[t1], %[lo]\n\t"
        "adcs  %[t2], %[t2], %[hi]\n\t"
        "adcs  %[t3], %[t3], %[c]\n\t"
        "adc   %[cout], %[cout], %[k]\n\t"
        "stp   %[t0], %[t1], [%[tp], #0]\n\t"
        "stp   %[t2], %[t3], [%[tp], #16]\n\t"
        : [b0] "=&r" (b0), [b1] "=&r" (b1), [b2] "=&r" (b2), [b3] "=&r" (b3),
          [t0] "=&r" (t0), [t1] "=&r" (t1), [t2] "=&r" (t2), [t3] "=&r" (t3),
          [lo] "=&r" (lo), [hi] "=&r" (hi), [c] "=&r" (c), [k] "=&r" (k), [cout] "=&r" (cout),
          "+m" (*reinterpret_cast<std::uint64_t(*)[4]>(dst))
        : [tp] "r" (dst), [bp] "r" (src), [s] "r" (s), [cin] "r" (cin),
          "m" (*reinterpret_cast<const std::uint64_t(*)[4]>(src))
        : "cc"
    );
    return cout;
}
#endif

template <std::size_t N>
void mont_mul_fixed(std::uint64_t* out, const std::uint64_t* a, const std::uint64_t* b,
                    const std::uint64_t* mod, std::uint64_t inv) noexcept {
    std::uint64_t t[N + 2] = {};
    for (std::size_t i = 0; i < N; ++i) {
        const std::uint64_t ai = a[i];
#if defined(__aarch64__)
        static_assert(N % 4 == 0);
        std::uint64_t carry = 0;
        for (std::size_t j = 0; j < N; j += 4) {
            carry = addmul4_arm64(t + j, b + j, ai, carry);
        }
        const u128 top1 = static_cast<u128>(t[N]) + carry;
        t[N] = static_cast<std::uint64_t>(top1);
        t[N + 1] = static_cast<std::uint64_t>(top1 >> 64);

        const std::uint64_t m = t[0] * inv;
        std::uint64_t rcarry = 0;
        for (std::size_t j = 0; j < N; j += 4) {
            rcarry = addmul4_arm64(t + j, mod + j, m, rcarry);
        }
        const u128 top2 = static_cast<u128>(t[N]) + rcarry;
        // Shift down by 1 limb (t[0] is now 0!)
        for (std::size_t j = 0; j < N - 1; ++j) t[j] = t[j + 1];
        t[N - 1] = static_cast<std::uint64_t>(top2);
        t[N] = t[N + 1] + static_cast<std::uint64_t>(top2 >> 64);
#else
        u128 c = 0;
        for (std::size_t j = 0; j < N; ++j) {
            c += static_cast<u128>(ai) * b[j] + t[j];
            t[j] = static_cast<std::uint64_t>(c);
            c >>= 64;
        }
        c += t[N];
        t[N] = static_cast<std::uint64_t>(c);
        t[N + 1] = static_cast<std::uint64_t>(c >> 64);

        const std::uint64_t m = t[0] * inv;
        c = static_cast<u128>(m) * mod[0] + t[0];
        c >>= 64;
        for (std::size_t j = 1; j < N; ++j) {
            c += static_cast<u128>(m) * mod[j] + t[j];
            t[j - 1] = static_cast<std::uint64_t>(c);
            c >>= 64;
        }
        c += t[N];
        t[N - 1] = static_cast<std::uint64_t>(c);
        t[N] = t[N + 1] + static_cast<std::uint64_t>(c >> 64);
#endif
    }
    std::uint64_t diff[N];
    std::uint64_t borrow = 0;
    for (std::size_t i = 0; i < N; ++i) {
        const u128 d = static_cast<u128>(t[i]) - mod[i] - borrow;
        diff[i] = static_cast<std::uint64_t>(d);
        borrow = static_cast<std::uint64_t>(d >> 127);
    }
    const std::uint64_t mask = hide_mask_from_optimizer(0ULL - (t[N] | (1ULL - borrow)));
    for (std::size_t i = 0; i < N; ++i) {
        out[i] = (diff[i] & mask) | (t[i] & ~mask);
    }
}

template <std::size_t N>
void mont_sqr_fixed(std::uint64_t* out, const std::uint64_t* a,
                    const std::uint64_t* mod, std::uint64_t inv) noexcept {
    std::uint64_t w[2 * N + 1] = {};
    for (std::size_t i = 0; i < N; ++i) {
        const std::uint64_t ai = a[i];
        u128 c = 0;
        for (std::size_t j = i + 1; j < N; ++j) {
            c += static_cast<u128>(ai) * a[j] + w[i + j];
            w[i + j] = static_cast<std::uint64_t>(c);
            c >>= 64;
        }
        w[i + N] = static_cast<std::uint64_t>(c);
    }
    std::uint64_t carry_bit = 0;
    for (std::size_t i = 1; i < 2 * N; ++i) {
        const std::uint64_t next = w[i] >> 63;
        w[i] = (w[i] << 1) | carry_bit;
        carry_bit = next;
    }
    u128 diag_c = 0;
    for (std::size_t i = 0; i < N; ++i) {
        const u128 sq = static_cast<u128>(a[i]) * a[i];
        diag_c += static_cast<u128>(w[2 * i]) + static_cast<std::uint64_t>(sq);
        w[2 * i] = static_cast<std::uint64_t>(diag_c);
        diag_c >>= 64;
        diag_c += static_cast<u128>(w[2 * i + 1]) + static_cast<std::uint64_t>(sq >> 64);
        w[2 * i + 1] = static_cast<std::uint64_t>(diag_c);
        diag_c >>= 64;
    }
    for (std::size_t i = 0; i < N; ++i) {
        const std::uint64_t q = w[i] * inv;
#if defined(__aarch64__)
        static_assert(N % 4 == 0);
        std::uint64_t carry = 0;
        for (std::size_t j = 0; j < N; j += 4) {
            carry = addmul4_arm64(w + i + j, mod + j, q, carry);
        }
        for (std::size_t j = i + N; j <= 2 * N && carry; ++j) {
            const u128 s = static_cast<u128>(w[j]) + carry;
            w[j] = static_cast<std::uint64_t>(s);
            carry = static_cast<std::uint64_t>(s >> 64);
        }
#else
        u128 c = static_cast<u128>(q) * mod[0] + w[i];
        c >>= 64;
        for (std::size_t j = 1; j < N; ++j) {
            c += static_cast<u128>(q) * mod[j] + w[i + j];
            w[i + j] = static_cast<std::uint64_t>(c);
            c >>= 64;
        }
        for (std::size_t j = i + N; j <= 2 * N && c; ++j) {
            c += w[j];
            w[j] = static_cast<std::uint64_t>(c);
            c >>= 64;
        }
#endif
    }
    std::uint64_t diff[N];
    std::uint64_t borrow = 0;
    for (std::size_t i = 0; i < N; ++i) {
        const u128 d = static_cast<u128>(w[N + i]) - mod[i] - borrow;
        diff[i] = static_cast<std::uint64_t>(d);
        borrow = static_cast<std::uint64_t>(d >> 127);
    }
    const std::uint64_t mask = hide_mask_from_optimizer(0ULL - (w[2 * N] | (1ULL - borrow)));
    for (std::size_t i = 0; i < N; ++i) {
        out[i] = (diff[i] & mask) | (w[N + i] & ~mask);
    }
}

void mont_mul_dyn(std::uint64_t* out, const std::uint64_t* a, const std::uint64_t* b,
                  const std::uint64_t* mod, std::uint64_t inv, std::size_t n) noexcept {
    std::uint64_t t[kMaxMontLimbs + 2] = {};
    for (std::size_t i = 0; i < n; ++i) {
        const std::uint64_t ai = a[i];
        u128 c = 0;
        for (std::size_t j = 0; j < n; ++j) {
            c += static_cast<u128>(ai) * b[j] + t[j];
            t[j] = static_cast<std::uint64_t>(c);
            c >>= 64;
        }
        c += t[n];
        t[n] = static_cast<std::uint64_t>(c);
        t[n + 1] = static_cast<std::uint64_t>(c >> 64);

        const std::uint64_t m = t[0] * inv;
        c = static_cast<u128>(m) * mod[0] + t[0];
        c >>= 64;
        for (std::size_t j = 1; j < n; ++j) {
            c += static_cast<u128>(m) * mod[j] + t[j];
            t[j - 1] = static_cast<std::uint64_t>(c);
            c >>= 64;
        }
        c += t[n];
        t[n - 1] = static_cast<std::uint64_t>(c);
        t[n] = t[n + 1] + static_cast<std::uint64_t>(c >> 64);
    }
    std::uint64_t diff[kMaxMontLimbs];
    std::uint64_t borrow = 0;
    for (std::size_t i = 0; i < n; ++i) {
        const u128 d = static_cast<u128>(t[i]) - mod[i] - borrow;
        diff[i] = static_cast<std::uint64_t>(d);
        borrow = static_cast<std::uint64_t>(d >> 127);
    }
    const std::uint64_t mask = hide_mask_from_optimizer(0ULL - (t[n] | (1ULL - borrow)));
    for (std::size_t i = 0; i < n; ++i) {
        out[i] = (diff[i] & mask) | (t[i] & ~mask);
    }
}

void mont_sqr_dyn(std::uint64_t* out, const std::uint64_t* a,
                  const std::uint64_t* mod, std::uint64_t inv, std::size_t n) noexcept {
    std::uint64_t w[2 * kMaxMontLimbs + 1] = {};
    for (std::size_t i = 0; i < n; ++i) {
        const std::uint64_t ai = a[i];
        u128 c = 0;
        for (std::size_t j = i + 1; j < n; ++j) {
            c += static_cast<u128>(ai) * a[j] + w[i + j];
            w[i + j] = static_cast<std::uint64_t>(c);
            c >>= 64;
        }
        w[i + n] = static_cast<std::uint64_t>(c);
    }
    std::uint64_t carry_bit = 0;
    for (std::size_t i = 1; i < 2 * n; ++i) {
        const std::uint64_t next = w[i] >> 63;
        w[i] = (w[i] << 1) | carry_bit;
        carry_bit = next;
    }
    u128 diag_c = 0;
    for (std::size_t i = 0; i < n; ++i) {
        const u128 sq = static_cast<u128>(a[i]) * a[i];
        diag_c += static_cast<u128>(w[2 * i]) + static_cast<std::uint64_t>(sq);
        w[2 * i] = static_cast<std::uint64_t>(diag_c);
        diag_c >>= 64;
        diag_c += static_cast<u128>(w[2 * i + 1]) + static_cast<std::uint64_t>(sq >> 64);
        w[2 * i + 1] = static_cast<std::uint64_t>(diag_c);
        diag_c >>= 64;
    }
    for (std::size_t i = 0; i < n; ++i) {
        const std::uint64_t q = w[i] * inv;
        u128 c = static_cast<u128>(q) * mod[0] + w[i];
        c >>= 64;
        for (std::size_t j = 1; j < n; ++j) {
            c += static_cast<u128>(q) * mod[j] + w[i + j];
            w[i + j] = static_cast<std::uint64_t>(c);
            c >>= 64;
        }
        for (std::size_t j = i + n; j <= 2 * n && c; ++j) {
            c += w[j];
            w[j] = static_cast<std::uint64_t>(c);
            c >>= 64;
        }
    }
    std::uint64_t diff[kMaxMontLimbs];
    std::uint64_t borrow = 0;
    for (std::size_t i = 0; i < n; ++i) {
        const u128 d = static_cast<u128>(w[n + i]) - mod[i] - borrow;
        diff[i] = static_cast<std::uint64_t>(d);
        borrow = static_cast<std::uint64_t>(d >> 127);
    }
    const std::uint64_t mask = hide_mask_from_optimizer(0ULL - (w[2 * n] | (1ULL - borrow)));
    for (std::size_t i = 0; i < n; ++i) {
        out[i] = (diff[i] & mask) | (w[n + i] & ~mask);
    }
}

struct CachedOddMont {
    std::size_t n = 0;
    std::uint64_t inv = 0;
    std::array<std::uint64_t, kMaxMontLimbs> mod{};
    std::array<std::uint64_t, kMaxMontLimbs> r1{};
    std::array<std::uint64_t, kMaxMontLimbs> r2{};

    [[nodiscard]] bool matches(const BigUint& m) const noexcept {
        if (n != m.limbs.size()) return false;
        for (std::size_t i = 0; i < n; ++i) {
            if (mod[i] != m.limbs[i]) return false;
        }
        return true;
    }

    void init(const BigUint& m) {
        n = m.limbs.size();
        mod.fill(0);
        r1.fill(0);
        r2.fill(0);
        std::copy_n(m.limbs.begin(), n, mod.begin());
        std::uint64_t x = 1;
        for (int i = 0; i < 6; ++i) x *= 2ULL - mod[0] * x;
        inv = 0ULL - x;

        BigUint radix;
        radix.limbs.assign(n + 1, 0);
        radix.limbs[n] = 1;
        const BigUint r1_big = BigUint::mod(radix, m);
        std::copy_n(r1_big.limbs.begin(), r1_big.limbs.size(), r1.begin());

        BigUint radix2;
        radix2.limbs.assign(2 * n + 1, 0);
        radix2.limbs[2 * n] = 1;
        const BigUint r2_big = BigUint::mod(radix2, m);
        std::copy_n(r2_big.limbs.begin(), r2_big.limbs.size(), r2.begin());
    }

    inline void mul(std::uint64_t* out, const std::uint64_t* a, const std::uint64_t* b) const noexcept {
        switch (n) {
            case 4:  mont_mul_fixed<4>(out, a, b, mod.data(), inv); break;
#if defined(__aarch64__)
            case 8:  mont_mul8_arm64(out, a, b, mod.data(), inv); break;
#else
            case 8:  mont_mul_fixed<8>(out, a, b, mod.data(), inv); break;
#endif
            case 16: mont_mul_fixed<16>(out, a, b, mod.data(), inv); break;
            case 32: mont_mul_fixed<32>(out, a, b, mod.data(), inv); break;
            default: mont_mul_dyn(out, a, b, mod.data(), inv, n); break;
        }
    }

    inline void sqr(std::uint64_t* out, const std::uint64_t* a) const noexcept {
        switch (n) {
            case 4:  mont_sqr_fixed<4>(out, a, mod.data(), inv); break;
#if defined(__aarch64__)
            case 8:  mont_sqr8_arm64(out, a, mod.data(), inv); break;
#else
            case 8:  mont_sqr_fixed<8>(out, a, mod.data(), inv); break;
#endif
            case 16: mont_sqr_fixed<16>(out, a, mod.data(), inv); break;
            case 32: mont_sqr_fixed<32>(out, a, mod.data(), inv); break;
            default: mont_sqr_dyn(out, a, mod.data(), inv, n); break;
        }
    }

    [[nodiscard]] BigUint pow(const BigUint& reduced_base, const BigUint& exp) const {
        std::uint64_t base_std[kMaxMontLimbs] = {};
        std::copy_n(reduced_base.limbs.begin(), reduced_base.limbs.size(), base_std);
        std::uint64_t base_m[kMaxMontLimbs] = {};
        mul(base_m, base_std, r2.data());

        std::uint64_t acc[kMaxMontLimbs] = {};
        const std::size_t exp_bits = exp.bit_length();
        if (exp.limbs.size() == 1 && exp.limbs[0] == 65537ULL) {
            std::memcpy(acc, base_m, n * sizeof(std::uint64_t));
            for (int i = 0; i < 16; ++i) sqr(acc, acc);
            mul(acc, acc, base_m);
        } else if (exp_bits >= 192) {
            // Constant-time 5-bit fixed-window exponentiation with contiguous stride-n table (2 KiB vs 16 KiB!)
            alignas(16) std::uint64_t tbl_buf[32 * kMaxMontLimbs];
            auto row_ptr = [&](std::size_t k) noexcept -> std::uint64_t* { return tbl_buf + k * n; };
            std::memcpy(row_ptr(0), r1.data(), n * sizeof(std::uint64_t));
            std::memcpy(row_ptr(1), base_m, n * sizeof(std::uint64_t));
            for (std::size_t k = 2; k < 32; ++k) {
                mul(row_ptr(k), row_ptr(k - 1), base_m);
            }
            const std::size_t top_windows = (exp_bits + 4) / 5;
            std::memcpy(acc, r1.data(), n * sizeof(std::uint64_t));
            alignas(16) std::uint64_t sel[kMaxMontLimbs];
            for (std::size_t w_idx = top_windows; w_idx-- > 0;) {
                if (w_idx + 1 < top_windows) {
                    sqr(acc, acc);
                    sqr(acc, acc);
                    sqr(acc, acc);
                    sqr(acc, acc);
                    sqr(acc, acc);
                }
                const std::size_t bit_off = w_idx * 5;
                const std::size_t li = bit_off / 64;
                const std::size_t bi = bit_off % 64;
                std::uint64_t win = exp.limbs[li] >> bi;
                if (bi > 59 && li + 1 < exp.limbs.size()) {
                    win |= exp.limbs[li + 1] << (64 - bi);
                }
                win &= 0x1FULL;
                std::memset(sel, 0, n * sizeof(std::uint64_t));
                for (std::uint64_t k = 0; k < 32; ++k) {
                    const std::uint64_t mask = hide_mask_from_optimizer(0ULL - static_cast<std::uint64_t>(k == win));
                    const std::uint64_t* rp = row_ptr(static_cast<std::size_t>(k));
                    std::size_t j = 0;
#if defined(__aarch64__) || defined(__ARM_NEON)
                    const uint64x2_t mv = vdupq_n_u64(mask);
                    for (; j + 2 <= n; j += 2) {
                        vst1q_u64(sel + j, vorrq_u64(vld1q_u64(sel + j), vandq_u64(vld1q_u64(rp + j), mv)));
                    }
#elif defined(__x86_64__) || defined(_M_X64)
                    const __m128i mv = _mm_set1_epi64x(static_cast<std::int64_t>(mask));
                    for (; j + 2 <= n; j += 2) {
                        const __m128i cur = _mm_loadu_si128(reinterpret_cast<const __m128i*>(sel + j));
                        const __m128i row = _mm_loadu_si128(reinterpret_cast<const __m128i*>(rp + j));
                        _mm_storeu_si128(reinterpret_cast<__m128i*>(sel + j), _mm_or_si128(cur, _mm_and_si128(row, mv)));
                    }
#endif
                    for (; j < n; ++j) sel[j] |= rp[j] & mask;
                }
                if (w_idx + 1 == top_windows) {
                    std::memcpy(acc, sel, n * sizeof(std::uint64_t));
                } else {
                    mul(acc, acc, sel);
                }
            }
        } else {
            // Constant-time 4-bit fixed-window exponentiation with contiguous stride-n table
            alignas(16) std::uint64_t tbl_buf[16 * kMaxMontLimbs];
            auto row_ptr = [&](std::size_t k) noexcept -> std::uint64_t* { return tbl_buf + k * n; };
            std::memcpy(row_ptr(0), r1.data(), n * sizeof(std::uint64_t));
            std::memcpy(row_ptr(1), base_m, n * sizeof(std::uint64_t));
            for (std::size_t k = 2; k < 16; ++k) {
                mul(row_ptr(k), row_ptr(k - 1), base_m);
            }
            const std::size_t top_nibbles = (exp_bits + 3) / 4;
            std::memcpy(acc, r1.data(), n * sizeof(std::uint64_t));
            alignas(16) std::uint64_t sel[kMaxMontLimbs];
            for (std::size_t w_idx = top_nibbles; w_idx-- > 0;) {
                if (w_idx + 1 < top_nibbles) {
                    sqr(acc, acc);
                    sqr(acc, acc);
                    sqr(acc, acc);
                    sqr(acc, acc);
                }
                const std::size_t bit_off = w_idx * 4;
                const std::uint64_t nib = (exp.limbs[bit_off / 64] >> (bit_off % 64)) & 0xFULL;
                std::memset(sel, 0, n * sizeof(std::uint64_t));
                for (std::uint64_t k = 0; k < 16; ++k) {
                    const std::uint64_t mask = hide_mask_from_optimizer(0ULL - static_cast<std::uint64_t>(k == nib));
                    const std::uint64_t* rp = row_ptr(static_cast<std::size_t>(k));
                    std::size_t j = 0;
#if defined(__aarch64__) || defined(__ARM_NEON)
                    const uint64x2_t mv = vdupq_n_u64(mask);
                    for (; j + 2 <= n; j += 2) {
                        vst1q_u64(sel + j, vorrq_u64(vld1q_u64(sel + j), vandq_u64(vld1q_u64(rp + j), mv)));
                    }
#elif defined(__x86_64__) || defined(_M_X64)
                    const __m128i mv = _mm_set1_epi64x(static_cast<std::int64_t>(mask));
                    for (; j + 2 <= n; j += 2) {
                        const __m128i cur = _mm_loadu_si128(reinterpret_cast<const __m128i*>(sel + j));
                        const __m128i row = _mm_loadu_si128(reinterpret_cast<const __m128i*>(rp + j));
                        _mm_storeu_si128(reinterpret_cast<__m128i*>(sel + j), _mm_or_si128(cur, _mm_and_si128(row, mv)));
                    }
#endif
                    for (; j < n; ++j) sel[j] |= rp[j] & mask;
                }
                if (w_idx + 1 == top_nibbles) {
                    std::memcpy(acc, sel, n * sizeof(std::uint64_t));
                } else {
                    mul(acc, acc, sel);
                }
            }
        }

        std::uint64_t one[kMaxMontLimbs] = {};
        one[0] = 1;
        std::uint64_t res_std[kMaxMontLimbs] = {};
        mul(res_std, acc, one);

        BigUint out;
        out.limbs.assign(res_std, res_std + n);
        out.trim();
        return out;
    }
    [[nodiscard]] BigUint mul_mod(const BigUint& a, const BigUint& b) const {
        std::uint64_t a_std[kMaxMontLimbs] = {};
        std::uint64_t b_std[kMaxMontLimbs] = {};
        std::copy_n(a.limbs.begin(), a.limbs.size(), a_std);
        std::copy_n(b.limbs.begin(), b.limbs.size(), b_std);
        std::uint64_t a_m[kMaxMontLimbs] = {};
        std::uint64_t res_std[kMaxMontLimbs] = {};
        mul(a_m, a_std, r2.data());
        mul(res_std, a_m, b_std); // (a*R) * b * R^-1 = a*b mod m in just 2 Mont muls (zero Knuth division!)
        BigUint out;
        out.limbs.assign(res_std, res_std + n);
        out.trim();
        return out;
    }
};

// 4-slot thread-local LRU Montgomery context cache: holds CRT (p, q, n, extra) with 100% hit rate!
[[nodiscard]] const CachedOddMont& get_cached_odd_mont(const BigUint& m) {
    thread_local std::array<CachedOddMont, 4> slots{};
    thread_local std::uint8_t clock_hand = 0;
    for (const auto& s : slots) {
        if (s.matches(m)) return s;
    }
    auto& slot = slots[clock_hand];
    clock_hand = static_cast<std::uint8_t>((clock_hand + 1u) & 3u);
    slot.init(m);
    return slot;
}

} // namespace

BigUint BigUint::mod_pow(const BigUint& base, const BigUint& exp, const BigUint& m) {
    if (m.is_zero()) throw std::runtime_error("BigUint division by zero");
    if (m.limbs.size() == 1 && m.limbs[0] == 1) return BigUint(0);
    if (exp.is_zero()) return BigUint(1);
    BigUint b = (cmp(base, m) < 0) ? base : mod(base, m);
    if (b.is_zero()) return BigUint(0);

    if (m.is_odd() && m.limbs.size() <= kMaxMontLimbs) {
        return get_cached_odd_mont(m).pow(b, exp);
    }

    BigUint r(1);
    for (std::size_t i = 0; i < exp.bit_length(); ++i) {
        if (exp.get_bit(i)) r = mod_mul(r, b, m);
        b = mod_mul(b, b, m);
    }
    return r;
}

BigUint BigUint::gcd(const BigUint& a, const BigUint& b) {
    BigUint x = a, y = b;
    while (!y.is_zero()) {
        BigUint r = mod(x, y);
        x = std::move(y);
        y = std::move(r);
    }
    return x;
}

std::optional<BigUint> BigUint::mod_inv(const BigUint& a, const BigUint& m) {
    if (m.is_zero() || a.is_zero()) return std::nullopt;
    // Extended Euclidean tracking signs of t0, t1
    BigUint r0 = m, r1 = mod(a, m);
    BigUint t0(0), t1(1);
    bool t0_neg = false, t1_neg = false;
    while (!r1.is_zero()) {
        auto [q, r2] = divmod(r0, r1);
        BigUint qt1 = mul(q, t1);
        // t2 = t0 - q * t1
        BigUint t2;
        bool t2_neg = false;
        if (t0_neg == t1_neg) {
            if (cmp(t0, qt1) >= 0) {
                t2 = sub(t0, qt1);
                t2_neg = t0_neg;
            } else {
                t2 = sub(qt1, t0);
                t2_neg = !t0_neg;
            }
        } else {
            t2 = add(t0, qt1);
            t2_neg = t0_neg;
        }
        r0 = std::move(r1); r1 = std::move(r2);
        t0 = std::move(t1); t0_neg = t1_neg;
        t1 = std::move(t2); t1_neg = t2_neg;
    }
    if (r0.limbs.size() != 1 || r0.limbs[0] != 1) return std::nullopt;
    BigUint res = mod(t0, m);
    if (t0_neg && !res.is_zero()) res = sub(m, res);
    return res;
}

BigUint BigUint::random_bits(std::size_t bits) {
    std::size_t nbytes = (bits + 7) / 8;
    auto buf = crypto::random_bytes(nbytes);
    std::size_t extra = nbytes * 8 - bits;
    if (extra > 0) buf[0] &= static_cast<std::uint8_t>(0xFFu >> extra);
    return from_be_bytes(buf);
}

bool BigUint::is_probable_prime(const BigUint& n, int rounds) {
    if (n.limbs.empty()) return false;
    if (n.limbs.size() == 1) {
        std::uint64_t v = n.limbs[0];
        if (v < 2) return false;
        if (v == 2 || v == 3) return true;
        if ((v & 1ULL) == 0) return false;
    }
    if (!n.is_odd()) return false;
    static constexpr std::array<std::uint64_t, 25> kSmallPrimes = {
        3, 5, 7, 11, 13, 17, 19, 23, 29, 31, 37, 41, 43, 47, 53, 59, 61, 67, 71, 73, 79, 83, 89, 97, 101
    };
    for (std::uint64_t p : kSmallPrimes) {
        if (n.limbs.size() == 1 && n.limbs[0] == p) return true;
        if (biguint_mod_u64(n, p) == 0) return false;
    }

    BigUint nm1 = sub(n, BigUint(1));
    std::size_t s = 0;
    while (!nm1.get_bit(s)) ++s;
    BigUint d;
    d.limbs.assign((nm1.bit_length() - s + 63) / 64, 0);
    for (std::size_t i = s; i < nm1.bit_length(); ++i) {
        if (nm1.get_bit(i)) d.limbs[(i - s) / 64] |= (1ULL << ((i - s) % 64));
    }
    d.trim();

    BigUint one(1);
    for (int r = 0; r < rounds; ++r) {
        BigUint a = (r < 6) ? BigUint(kSmallPrimes[r]) : add(mod(random_bits(n.bit_length()), sub(n, BigUint(3))), BigUint(2));
        if (cmp(a, n) >= 0) continue;
        BigUint x = mod_pow(a, d, n);
        if (cmp(x, one) == 0 || cmp(x, nm1) == 0) continue;
        bool composite = true;
        for (std::size_t i = 1; i < s; ++i) {
            x = mod_mul(x, x, n);
            if (cmp(x, nm1) == 0) { composite = false; break; }
        }
        if (composite) return false;
    }
    return true;
}

BigUint BigUint::generate_prime(std::size_t bits) {
    while (true) {
        BigUint cand = random_bits(bits);
        std::size_t top_limb = (bits - 1) / 64;
        if (cand.limbs.size() <= top_limb) cand.limbs.resize(top_limb + 1, 0);
        cand.limbs[top_limb] |= (1ULL << ((bits - 1) % 64));
        if (bits >= 2) cand.limbs[(bits - 2) / 64] |= (1ULL << ((bits - 2) % 64));
        cand.limbs[0] |= 1ULL;
        cand.trim();
        if (is_probable_prime(cand, 16)) return cand;
    }
}

// =============================================================================
// 2. RFC 9474 Blind RSA-PSS Implementation
// =============================================================================
BlindRsaKeyPair blind_rsa_generate_key(std::size_t bits) {
    if (bits < 512) bits = 512;
    BigUint e(65537);
    while (true) {
        BigUint p = BigUint::generate_prime(bits / 2);
        BigUint q = BigUint::generate_prime(bits - bits / 2);
        if (BigUint::cmp(p, q) == 0) continue;
        if (BigUint::cmp(p, q) < 0) std::swap(p, q);
        BigUint n = BigUint::mul(p, q);
        if (n.bit_length() < bits - 1) continue;
        BigUint pm1 = BigUint::sub(p, BigUint(1));
        BigUint qm1 = BigUint::sub(q, BigUint(1));
        BigUint phi = BigUint::mul(pm1, qm1);
        auto d = BigUint::mod_inv(e, phi);
        if (!d) continue;
        auto qinv = BigUint::mod_inv(q, p);
        if (!qinv) continue;
        BlindRsaKeyPair kp;
        kp.pub.n = std::move(n);
        kp.pub.e = e;
        kp.pub.mod_bytes = (kp.pub.n.bit_length() + 7) / 8;
        kp.dp = BigUint::mod(*d, pm1);
        kp.dq = BigUint::mod(*d, qm1);
        kp.d = std::move(*d);
        kp.p = std::move(p);
        kp.q = std::move(q);
        kp.qinv = std::move(*qinv);
        return kp;
    }
}

std::optional<BlindState> blind_rsa_blind(
    const BlindRsaPublicKey& pub,
    std::span<const std::uint8_t> message,
    std::span<const std::uint8_t> salt) {
    std::size_t n_bits = pub.n.bit_length();
    if (n_bits < 512) return std::nullopt;
    auto em = emsa_pss_encode_sha256(message, n_bits - 1, salt);
    if (!em) return std::nullopt;
    BigUint m = BigUint::from_be_bytes(*em);
    if (BigUint::cmp(BigUint::gcd(m, pub.n), BigUint(1)) != 0) return std::nullopt;

    BigUint r, inv_r;
    for (int attempt = 0; attempt < 64; ++attempt) {
        r = BigUint::mod(BigUint::random_bits(n_bits), pub.n);
        if (r.is_zero() || BigUint::cmp(r, BigUint(1)) == 0) continue;
        auto inv = BigUint::mod_inv(r, pub.n);
        if (inv) { inv_r = std::move(*inv); break; }
    }
    if (inv_r.is_zero()) return std::nullopt;

    BigUint re = BigUint::mod_pow(r, pub.e, pub.n);
    BigUint blinded = BigUint::mod_mul(m, re, pub.n);
    std::size_t k = pub.mod_bytes ? pub.mod_bytes : (n_bits + 7) / 8;

    BlindState st;
    st.blinded_msg = blinded.to_be_bytes(k);
    st.inv_r = std::move(inv_r);
    st.prepared_msg.assign(message.begin(), message.end());
    return st;
}

std::optional<std::vector<std::uint8_t>> blind_rsa_sign(
    const BlindRsaKeyPair& kp,
    std::span<const std::uint8_t> blinded_msg) {
    std::size_t k = kp.pub.mod_bytes ? kp.pub.mod_bytes : (kp.pub.n.bit_length() + 7) / 8;
    if (blinded_msg.size() != k) return std::nullopt;
    BigUint b = BigUint::from_be_bytes(blinded_msg);
    if (BigUint::cmp(b, kp.pub.n) >= 0) return std::nullopt;

    BigUint z;
    if (!kp.p.is_zero() && !kp.q.is_zero() && !kp.dp.is_zero() && !kp.dq.is_zero() && !kp.qinv.is_zero()) {
        // Garner's CRT recombination (~4x faster than full-width mod_pow)
        const BigUint m1 = BigUint::mod_pow(b, kp.dp, kp.p);
        const BigUint m2 = BigUint::mod_pow(b, kp.dq, kp.q);
        const BigUint m2p = BigUint::cmp(m2, kp.p) < 0 ? m2 : BigUint::mod(m2, kp.p);
        const BigUint diff = BigUint::cmp(m1, m2p) >= 0
            ? BigUint::sub(m1, m2p)
            : BigUint::sub(BigUint::add(m1, kp.p), m2p);
        const BigUint h = (kp.p.is_odd() && kp.p.limbs.size() <= kMaxMontLimbs &&
                           BigUint::cmp(kp.qinv, kp.p) < 0 && BigUint::cmp(diff, kp.p) < 0)
            ? get_cached_odd_mont(kp.p).mul_mod(kp.qinv, diff)
            : BigUint::mod_mul(kp.qinv, diff, kp.p);
        z = BigUint::add(m2, BigUint::mul(h, kp.q));
    } else {
        z = BigUint::mod_pow(b, kp.d, kp.pub.n);
    }
    return z.to_be_bytes(k);
}

namespace {

bool verify_rsa_pss(
    const BlindRsaPublicKey& pub,
    std::span<const std::uint8_t> message,
    std::span<const std::uint8_t> signature) {
    std::size_t n_bits = pub.n.bit_length();
    std::size_t k = pub.mod_bytes ? pub.mod_bytes : (n_bits + 7) / 8;
    if (signature.size() != k || n_bits < 512) return false;
    BigUint s = BigUint::from_be_bytes(signature);
    if (BigUint::cmp(s, pub.n) >= 0) return false;
    BigUint m = BigUint::mod_pow(s, pub.e, pub.n);
    std::size_t em_len = (n_bits - 1 + 7) / 8;
    auto em = m.to_be_bytes(em_len);
    return emsa_pss_verify_sha256(message, em, n_bits - 1);
}

} // namespace

std::optional<std::vector<std::uint8_t>> blind_rsa_finalize(
    const BlindRsaPublicKey& pub,
    const BlindState& state,
    std::span<const std::uint8_t> blind_sig) {
    std::size_t k = pub.mod_bytes ? pub.mod_bytes : (pub.n.bit_length() + 7) / 8;
    if (blind_sig.size() != k) return std::nullopt;
    BigUint z = BigUint::from_be_bytes(blind_sig);
    if (BigUint::cmp(z, pub.n) >= 0) return std::nullopt;
    BigUint s = BigUint::mod_mul(z, state.inv_r, pub.n);
    auto sig = s.to_be_bytes(k);
    if (!verify_rsa_pss(pub, state.prepared_msg, sig)) return std::nullopt;
    return sig;
}

bool blind_rsa_verify(
    const BlindRsaPublicKey& pub,
    std::span<const std::uint8_t> message,
    std::span<const std::uint8_t> signature) {
    return verify_rsa_pss(pub, message, signature);
}

// =============================================================================
// 3. BLAKE2b & RFC 9106 Argon2id Implementation (SIMD-accelerated)
// =============================================================================
std::vector<std::uint8_t> blake2b(
    std::span<const std::uint8_t> data,
    std::size_t out_len,
    std::span<const std::uint8_t> key) {
    if (out_len == 0 || out_len > 64 || key.size() > 64) {
        throw std::runtime_error("Invalid BLAKE2b output or key length.");
    }
    std::vector<std::uint8_t> out(out_len);
    blake2b_into(out.data(), out_len, data, key);
    return out;
}

std::vector<std::uint8_t> argon2id_hash(
    std::span<const std::uint8_t> password,
    std::span<const std::uint8_t> salt,
    const Argon2Params& params,
    std::span<const std::uint8_t> secret,
    std::span<const std::uint8_t> associated_data) {
    const std::uint32_t p = std::max<std::uint32_t>(1, params.parallelism);
    const std::uint32_t t = std::max<std::uint32_t>(1, params.time_cost);
    const std::uint32_t m = std::max<std::uint32_t>(8 * p, params.memory_kib);
    const std::uint32_t tag_len = std::max<std::uint32_t>(4, params.tag_len);
    constexpr std::uint32_t version = 0x13u;
    constexpr std::uint32_t type_id = 2u; // Argon2id

    const std::size_t h0_len = 40 + password.size() + salt.size() + secret.size() + associated_data.size();
    std::uint8_t h0_stack[512];
    std::vector<std::uint8_t> h0_heap;
    std::uint8_t* h0_in = h0_stack;
    if (h0_len > sizeof(h0_stack)) {
        h0_heap.resize(h0_len);
        h0_in = h0_heap.data();
    }
    std::size_t h0_off = 0;
    auto push_u32 = [&](std::uint32_t v) noexcept {
        write_le32(h0_in + h0_off, v);
        h0_off += 4;
    };
    auto push_bytes = [&](std::span<const std::uint8_t> s) noexcept {
        push_u32(static_cast<std::uint32_t>(s.size()));
        if (!s.empty()) {
            std::memcpy(h0_in + h0_off, s.data(), s.size());
            h0_off += s.size();
        }
    };
    push_u32(p); push_u32(tag_len); push_u32(m); push_u32(t); push_u32(version); push_u32(type_id);
    push_bytes(password);
    push_bytes(salt);
    push_bytes(secret);
    push_bytes(associated_data);

    std::uint8_t h0[64];
    blake2b_into(h0, 64, std::span<const std::uint8_t>(h0_in, h0_off));

    const std::uint32_t m_prime = 4u * p * (m / (4u * p));
    const std::uint32_t q = m_prime / p;
    const std::uint32_t seg_len = q / 4u;

    std::vector<Argon2Block> mem(m_prime);
    auto blk_at = [&](std::uint32_t lane, std::uint32_t idx) noexcept -> Argon2Block& {
        return mem[static_cast<std::size_t>(lane) * q + idx];
    };

    std::uint8_t init_in[72];
    std::memcpy(init_in, h0, 64);
    std::uint8_t raw_blk[1024];
    for (std::uint32_t lane = 0; lane < p; ++lane) {
        for (std::uint32_t idx = 0; idx < 2; ++idx) {
            write_le32(init_in + 64, idx);
            write_le32(init_in + 68, lane);
            argon2_h_prime_into(raw_blk, 1024, init_in);
            auto& b = blk_at(lane, idx);
            for (int w = 0; w < 128; ++w) b.v[w] = read_le64(raw_blk + w * 8);
        }
    }

    const Argon2Block zero_blk{};
    Argon2Block addr_blk{}, in_blk{}, tmp_blk{};
    for (std::uint32_t pass = 0; pass < t; ++pass) {
        for (std::uint32_t slice = 0; slice < 4; ++slice) {
            const bool data_indep = (pass == 0 && slice < 2);
            const bool xor_mode = (pass != 0);
            for (std::uint32_t lane = 0; lane < p; ++lane) {
                if (data_indep) {
                    in_blk.v.fill(0);
                    in_blk.v[0] = pass;
                    in_blk.v[1] = lane;
                    in_blk.v[2] = slice;
                    in_blk.v[3] = m_prime;
                    in_blk.v[4] = t;
                    in_blk.v[5] = type_id;
                    in_blk.v[6] = 0;
                }
                const std::uint32_t start_idx = (pass == 0 && slice == 0) ? 2u : 0u;
                for (std::uint32_t index = start_idx; index < seg_len; ++index) {
                    const std::uint32_t cur = slice * seg_len + index;
                    const std::uint32_t prev = (cur == 0) ? (q - 1) : (cur - 1);

                    std::uint64_t pseudo = 0;
                    if (data_indep) {
                        const std::uint32_t pos_in_addr = index & 127u;
                        if (pos_in_addr == 0 || (index == start_idx && in_blk.v[6] == 0)) {
                            in_blk.v[6] = (index >> 7) + 1;
                            argon2_g_into(tmp_blk, zero_blk, in_blk, false);
                            argon2_g_into(addr_blk, zero_blk, tmp_blk, false);
                        }
                        pseudo = addr_blk.v[pos_in_addr];
                    } else {
                        pseudo = blk_at(lane, prev).v[0];
                    }

                    const std::uint64_t j1 = pseudo & 0xFFFFFFFFULL;
                    const std::uint32_t j2 = static_cast<std::uint32_t>(pseudo >> 32);
                    const std::uint32_t ref_lane = (pass == 0 && slice == 0) ? lane : (j2 % p);
                    const bool same_lane = (ref_lane == lane);

                    std::uint32_t ref_area = 0;
                    if (pass == 0) {
                        if (slice == 0) ref_area = index - 1;
                        else ref_area = same_lane ? (slice * seg_len + index - 1) : (slice * seg_len - (index == 0 ? 1u : 0u));
                    } else {
                        ref_area = same_lane ? (q - seg_len + index - 1) : (q - seg_len - (index == 0 ? 1u : 0u));
                    }

                    std::uint64_t rel = (j1 * j1) >> 32;
                    rel = ref_area - 1u - ((static_cast<std::uint64_t>(ref_area) * rel) >> 32);
                    const std::uint32_t start_pos = (pass == 0) ? 0u : ((slice == 3) ? 0u : (slice + 1u) * seg_len);
                    const std::uint32_t ref_idx = static_cast<std::uint32_t>((start_pos + rel) % q);

                    argon2_g_into(blk_at(lane, cur), blk_at(lane, prev), blk_at(ref_lane, ref_idx), xor_mode);
                }
            }
        }
    }

    Argon2Block final_blk = blk_at(0, q - 1);
    for (std::uint32_t lane = 1; lane < p; ++lane) {
        const auto& lb = blk_at(lane, q - 1);
        for (int w = 0; w < 128; ++w) final_blk.v[w] ^= lb.v[w];
    }
    std::uint8_t final_bytes[1024];
    for (int w = 0; w < 128; ++w) write_le64(final_bytes + w * 8, final_blk.v[w]);
    std::vector<std::uint8_t> tag(tag_len);
    argon2_h_prime_into(tag.data(), tag_len, final_bytes);
    return tag;
}

// =============================================================================
// 4. BN254 Scalar, G1, G2, Pairing & Groth16 Verifier Implementation
// =============================================================================
Bn254Scalar Bn254Scalar::from_u64(std::uint64_t v) noexcept { return Bn254Scalar{{v, 0, 0, 0}}; }

std::optional<Bn254Scalar> Bn254Scalar::from_be_bytes(std::span<const std::uint8_t> bytes) {
    BigUint b = BigUint::from_be_bytes(bytes);
    BigUint br;
    br.limbs.assign(kBn254R.begin(), kBn254R.end());
    br.trim();
    BigUint red = BigUint::mod(b, br);
    Bn254Scalar s{};
    for (std::size_t i = 0; i < std::min<std::size_t>(4, red.limbs.size()); ++i) s.limbs[i] = red.limbs[i];
    return s;
}

std::optional<Bn254Scalar> Bn254Scalar::from_dec_or_hex(std::string_view s) {
    auto b = (s.starts_with("0x") || s.starts_with("0X")) ? BigUint::from_hex(s.substr(2)) : BigUint::from_dec(s);
    if (!b) return std::nullopt;
    BigUint br;
    br.limbs.assign(kBn254R.begin(), kBn254R.end());
    br.trim();
    if (BigUint::cmp(*b, br) >= 0) return std::nullopt;
    Bn254Scalar out{};
    for (std::size_t i = 0; i < std::min<std::size_t>(4, b->limbs.size()); ++i) out.limbs[i] = b->limbs[i];
    return out;
}

Bn254Scalar Bn254Scalar::hash_to_fr(std::span<const std::uint8_t> msg) {
    auto h = crypto::Sha256::hash(msg);
    return *from_be_bytes(h);
}

Bn254Scalar Bn254Scalar::add(const Bn254Scalar& a, const Bn254Scalar& b) noexcept {
    return Bn254Scalar{u256_add_mod_254(a.limbs, b.limbs, kBn254R)};
}

Bn254Scalar Bn254Scalar::mul(const Bn254Scalar& a, const Bn254Scalar& b) noexcept {
    // MontMul(MontMul(a, b), R^2) = (a*b*R^-1) * R^2 * R^-1 = a*b mod r (2 MontMuls vs 4!)
    const U256 ab_inv_r = mont_mul_254(a.limbs, b.limbs, kBn254R, kBn254RInv);
    return Bn254Scalar{mont_mul_254(ab_inv_r, kBn254RR2, kBn254R, kBn254RInv)};
}

std::string Bn254Scalar::to_hex() const {
    BigUint b;
    b.limbs.assign(limbs.begin(), limbs.end());
    b.trim();
    return b.to_hex();
}

Bn254G1 Bn254G1::generator() noexcept { return Bn254G1{{1, 0, 0, 0}, {2, 0, 0, 0}, false}; }

bool Bn254G1::is_on_curve() const noexcept {
    if (infinity) return true;
    if (u256_cmp(x, kBn254P) >= 0 || u256_cmp(y, kBn254P) >= 0) return false;
    Fp fx = Fp::from_std(x);
    Fp fy = Fp::from_std(y);
    return fp_sqr(fy) == (fp_sqr(fx) * fx + Fp::from_u64(3));
}

Bn254G1 Bn254G1::add(const Bn254G1& a, const Bn254G1& b) noexcept {
    if (a.infinity) return b;
    if (b.infinity) return a;
    const G1M ma = to_g1m(a);
    const G1M mb = to_g1m(b);
    return from_g1m(g1j_to_aff(g1j_madd(G1J{ma.x, ma.y, Fp::one()}, mb)));
}

Bn254G1 Bn254G1::neg(const Bn254G1& a) noexcept {
    if (a.infinity || u256_is_zero(a.y)) return a;
    return Bn254G1{a.x, u256_sub_mod_254(kBn254P, a.y, kBn254P), false};
}

Bn254G1 Bn254G1::mul(const Bn254G1& p, const Bn254Scalar& s) noexcept {
    return from_g1m(g1j_to_aff(g1j_mul(to_g1m(p), s.limbs)));
}

Bn254G2 Bn254G2::generator() noexcept {
    // EIP-197 / snarkjs standard BN254 G2 generator (c0 + c1*u)
    static const Bn254G2 gen = []() {
        auto x0 = *parse_fp_coord("10857046999023057135944570762232829481370756359578518086990519993285655852781");
        auto x1 = *parse_fp_coord("11559732032986387107991004021392285783925812861821192530917403151452391805634");
        auto y0 = *parse_fp_coord("8495653923123431417604973247489272438418190587263600148770280649306958101930");
        auto y1 = *parse_fp_coord("4082367875863433681332203403145435568316851327593401208105741076214120093531");
        return Bn254G2{{x0, x1}, {y0, y1}, false};
    }();
    return gen;
}

bool Bn254G2::is_on_curve() const noexcept {
    if (infinity) return true;
    if (u256_cmp(x.c0, kBn254P) >= 0 || u256_cmp(x.c1, kBn254P) >= 0 ||
        u256_cmp(y.c0, kBn254P) >= 0 || u256_cmp(y.c1, kBn254P) >= 0) return false;
    Fp2 fx{Fp::from_std(x.c0), Fp::from_std(x.c1)};
    Fp2 fy{Fp::from_std(y.c0), Fp::from_std(y.c1)};
    return fp2_sqr(fy) == (fp2_sqr(fx) * fx + pairing_consts().twist_b);
}

Bn254G2 Bn254G2::add(const Bn254G2& a, const Bn254G2& b) noexcept {
    if (a.infinity) return b;
    if (b.infinity) return a;
    const G2M ma = to_g2m(a);
    const G2M mb = to_g2m(b);
    return from_g2m(g2j_to_aff(g2j_madd(G2J{ma.x, ma.y, Fp2::one()}, mb)));
}

Bn254G2 Bn254G2::neg(const Bn254G2& a) noexcept {
    if (a.infinity) return a;
    U256 ny0 = u256_is_zero(a.y.c0) ? a.y.c0 : u256_sub_mod_254(kBn254P, a.y.c0, kBn254P);
    U256 ny1 = u256_is_zero(a.y.c1) ? a.y.c1 : u256_sub_mod_254(kBn254P, a.y.c1, kBn254P);
    return Bn254G2{a.x, {ny0, ny1}, false};
}

Bn254G2 Bn254G2::mul(const Bn254G2& p, const Bn254Scalar& s) noexcept {
    return from_g2m(g2j_to_aff(g2j_mul(to_g2m(p), s.limbs)));
}

namespace {

[[nodiscard]] inline bool to_g1m_checked(const Bn254G1& p, G1M& out) noexcept {
    if (p.infinity) {
        out = G1M{};
        return true;
    }
    if (u256_cmp(p.x, kBn254P) >= 0 || u256_cmp(p.y, kBn254P) >= 0) return false;
    const Fp fx = Fp::from_std(p.x);
    const Fp fy = Fp::from_std(p.y);
    static const Fp kThreeMont = Fp::from_u64(3);
    if (fp_sqr(fy) != (fp_sqr(fx) * fx + kThreeMont)) return false;
    out = G1M{fx, fy, false};
    return true;
}

[[nodiscard]] inline bool to_g2m_checked(const Bn254G2& q, G2M& out) noexcept {
    if (q.infinity) {
        out = G2M{};
        return true;
    }
    if (u256_cmp(q.x.c0, kBn254P) >= 0 || u256_cmp(q.x.c1, kBn254P) >= 0 ||
        u256_cmp(q.y.c0, kBn254P) >= 0 || u256_cmp(q.y.c1, kBn254P) >= 0) return false;
    const Fp2 fx{Fp::from_std(q.x.c0), Fp::from_std(q.x.c1)};
    const Fp2 fy{Fp::from_std(q.y.c0), Fp::from_std(q.y.c1)};
    if (fp2_sqr(fy) != (fp2_sqr(fx) * fx + pairing_consts().twist_b)) return false;
    out = G2M{fx, fy, false};
    return true;
}

// Compute w=4 signed wNAF of a 256-bit scalar; returns highest non-zero bit index (-1 if zero) and max |digit|.
inline int u256_wnaf4(const U256& s, std::array<std::int8_t, 257>& naf, int& max_abs) noexcept {
    std::uint64_t w[5] = {s[0], s[1], s[2], s[3], 0};
    int top = -1;
    max_abs = 0;
    for (int i = 0; i <= 256; ++i) {
        if ((w[0] | w[1] | w[2] | w[3] | w[4]) == 0ULL) {
            naf[static_cast<std::size_t>(i)] = 0;
            break;
        }
        if ((w[0] & 1ULL) != 0ULL) {
            int digit = static_cast<int>(w[0] & 15ULL);
            if (digit >= 8) {
                digit -= 16;
                std::uint64_t add = static_cast<std::uint64_t>(-digit);
                for (int k = 0; k < 5 && add != 0ULL; ++k) {
                    const std::uint64_t prev = w[k];
                    w[k] += add;
                    add = (w[k] < prev) ? 1ULL : 0ULL;
                }
            } else {
                w[0] -= static_cast<std::uint64_t>(digit);
            }
            naf[static_cast<std::size_t>(i)] = static_cast<std::int8_t>(digit);
            top = i;
            const int ad = digit < 0 ? -digit : digit;
            if (ad > max_abs) max_abs = ad;
        } else {
            naf[static_cast<std::size_t>(i)] = 0;
        }
        w[0] = (w[0] >> 1) | (w[1] << 63);
        w[1] = (w[1] >> 1) | (w[2] << 63);
        w[2] = (w[2] >> 1) | (w[3] << 63);
        w[3] = (w[3] >> 1) | (w[4] << 63);
        w[4] >>= 1;
    }
    return top;
}

[[nodiscard]] inline G1J g1j_add_signed(const G1J& P, const G1J& Q, bool neg_y) noexcept {
    if (!neg_y) return g1j_add(P, Q);
    return g1j_add(P, G1J{Q.X, -Q.Y, Q.Z});
}

} // namespace

bool bn254_pairing_check(std::span<const std::pair<Bn254G1, Bn254G2>> pairs) {
    constexpr std::size_t kStackPairs = 8;
    std::array<std::pair<G1M, G2M>, kStackPairs> stack_active{};
    std::vector<std::pair<G1M, G2M>> heap_active;
    std::size_t active_n = 0;
    if (pairs.size() > kStackPairs) heap_active.reserve(pairs.size());

    for (const auto& [p, q] : pairs) {
        G1M pm{};
        G2M qm{};
        if (!to_g1m_checked(p, pm) || !to_g2m_checked(q, qm)) return false;
        if (pm.inf || qm.inf) continue;
        if (pairs.size() <= kStackPairs) {
            stack_active[active_n++] = {pm, qm};
        } else {
            heap_active.emplace_back(pm, qm);
        }
    }
    const auto active_span = (pairs.size() <= kStackPairs)
        ? std::span<const std::pair<G1M, G2M>>(stack_active.data(), active_n)
        : std::span<const std::pair<G1M, G2M>>(heap_active.data(), heap_active.size());
    return bn254_final_exp(bn254_multi_miller_loop(active_span)) == Fp12::one();
}

bool groth16_verify(
    const Groth16VerifyingKey& vk,
    const Groth16Proof& proof,
    std::span<const Bn254Scalar> public_inputs) {
    if (vk.ic.size() != public_inputs.size() + 1) return false;
    G1M alpha_m{}, proof_a_m{}, proof_c_m{}, ic0{};
    G2M beta_m{}, gamma_m{}, delta_m{}, proof_b_m{};
    if (!to_g1m_checked(vk.alpha_g1, alpha_m) || !to_g2m_checked(vk.beta_g2, beta_m) ||
        !to_g2m_checked(vk.gamma_g2, gamma_m) || !to_g2m_checked(vk.delta_g2, delta_m)) return false;
    if (!to_g1m_checked(proof.a, proof_a_m) || !to_g2m_checked(proof.b, proof_b_m) ||
        !to_g1m_checked(proof.c, proof_c_m)) return false;
    if (proof_a_m.inf || proof_b_m.inf || proof_c_m.inf) return false;
    if (!to_g1m_checked(vk.ic[0], ic0)) return false;

    // Fast exact BN254 G2 Frobenius subgroup check on untrusted proof.b
    if (!g2m_is_in_subgroup(proof_b_m)) return false;

    // Strauss-Shamir w=4 wNAF multi-scalar multiplication for vk_x = IC[0] + sum_i public_inputs[i] * IC[i+1]
    struct MsmTerm {
        std::array<G1J, 4> odd{}; // [1, 3, 5, 7] * P
        std::array<std::int8_t, 257> naf{};
        int top = -1;
    };
    constexpr std::size_t kStackTerms = 8;
    std::array<MsmTerm, kStackTerms> stack_terms{};
    std::vector<MsmTerm> heap_terms;
    MsmTerm* terms = stack_terms.data();
    if (public_inputs.size() > kStackTerms) {
        heap_terms.resize(public_inputs.size());
        terms = heap_terms.data();
    }
    std::size_t term_n = 0;
    int max_top = -1;
    for (std::size_t i = 0; i < public_inputs.size(); ++i) {
        G1M pt{};
        if (!to_g1m_checked(vk.ic[i + 1], pt)) return false;
        if (pt.inf || u256_is_zero(public_inputs[i].limbs)) continue;
        MsmTerm& t = terms[term_n];
        int max_abs = 0;
        t.top = u256_wnaf4(public_inputs[i].limbs, t.naf, max_abs);
        if (t.top < 0) continue;
        t.odd[0] = G1J{pt.x, pt.y, Fp::one()};
        if (max_abs >= 3) {
            const G1J p2 = g1j_dbl(t.odd[0]);
            t.odd[1] = g1j_add(t.odd[0], p2);
            if (max_abs >= 5) t.odd[2] = g1j_add(t.odd[1], p2);
            if (max_abs >= 7) t.odd[3] = g1j_add(t.odd[2], p2);
        }
        if (t.top > max_top) max_top = t.top;
        ++term_n;
    }

    G1J vk_x_j{Fp::zero(), Fp::one(), Fp::zero()};
    for (int bit = max_top; bit >= 0; --bit) {
        if (!vk_x_j.Z.is_zero()) vk_x_j = g1j_dbl(vk_x_j);
        for (std::size_t j = 0; j < term_n; ++j) {
            if (bit > terms[j].top) continue;
            const int d = terms[j].naf[static_cast<std::size_t>(bit)];
            if (d != 0) {
                const std::size_t idx = static_cast<std::size_t>((d > 0 ? d : -d) >> 1);
                if (idx == 0) {
                    const G1M aff{terms[j].odd[0].X, d < 0 ? -terms[j].odd[0].Y : terms[j].odd[0].Y, false};
                    vk_x_j = g1j_madd(vk_x_j, aff);
                } else {
                    vk_x_j = g1j_add_signed(vk_x_j, terms[j].odd[idx], d < 0);
                }
            }
        }
    }
    vk_x_j = g1j_madd(vk_x_j, ic0);
    const G1M vk_x = g1j_to_aff(vk_x_j);

    auto neg_g1m = [](G1M p) noexcept -> G1M {
        if (!p.inf && !p.y.is_zero()) p.y = -p.y;
        return p;
    };

    std::array<std::pair<G1M, G2M>, 4> active{};
    std::size_t active_n = 0;
    auto push_pair = [&](const G1M& p, const G2M& q) noexcept {
        if (!p.inf && !q.inf) active[active_n++] = {p, q};
    };
    push_pair(proof_a_m, proof_b_m);
    push_pair(neg_g1m(alpha_m), beta_m);
    push_pair(neg_g1m(vk_x), gamma_m);
    push_pair(neg_g1m(proof_c_m), delta_m);

    return bn254_final_exp(bn254_multi_miller_loop(std::span<const std::pair<G1M, G2M>>(active.data(), active_n))) == Fp12::one();
}

std::optional<Groth16VerifyingKey> parse_groth16_vk_json(std::string_view json_str) {
    auto doc = json::parse(json_str);
    if (!doc || !doc->is_object()) return std::nullopt;
    auto a = parse_json_g1(doc->find("vk_alpha_1"));
    auto b = parse_json_g2(doc->find("vk_beta_2"));
    auto g = parse_json_g2(doc->find("vk_gamma_2"));
    auto d = parse_json_g2(doc->find("vk_delta_2"));
    const auto* ic_v = doc->find("IC");
    if (!a || !b || !g || !d || !ic_v || !ic_v->is_array() || ic_v->as_array().empty()) return std::nullopt;
    Groth16VerifyingKey vk{*a, *b, *g, *d, {}};
    for (const auto& item : ic_v->as_array()) {
        auto pt = parse_json_g1(&item);
        if (!pt) return std::nullopt;
        vk.ic.push_back(*pt);
    }
    return vk;
}

std::optional<Groth16Proof> parse_groth16_proof_json(std::string_view json_str) {
    auto doc = json::parse(json_str);
    if (!doc || !doc->is_object()) return std::nullopt;
    auto a = parse_json_g1(doc->find("pi_a"));
    auto b = parse_json_g2(doc->find("pi_b"));
    auto c = parse_json_g1(doc->find("pi_c"));
    if (!a || !b || !c) return std::nullopt;
    return Groth16Proof{*a, *b, *c};
}

} // namespace fsus::v1_crypto
