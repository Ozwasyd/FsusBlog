module;

#if defined(__aarch64__) || defined(__ARM_NEON)
#include <arm_neon.h>
#endif
#if defined(__aarch64__) && defined(__APPLE__)
#include <sys/sysctl.h>
#elif defined(__aarch64__) && defined(__linux__)
#include <sys/auxv.h>
#endif
#if defined(__x86_64__) || defined(_M_X64)
#include <cpuid.h>
#include <immintrin.h>
#endif

module fsus.v1_crypto;

import std;
import fsus.types;
import fsus.crypto;
import fsus.secure_mem;

#if defined(__aarch64__)
extern "C" void fsus_mont_mul8_arm64(
    std::uint64_t out[8], const std::uint64_t a[8], const std::uint64_t b[8],
    const std::uint64_t mod[8], std::uint64_t inv) noexcept;
extern "C" void fsus_mont_sqr8_arm64(
    std::uint64_t out[8], const std::uint64_t a[8],
    const std::uint64_t mod[8], std::uint64_t inv) noexcept;
extern "C" void fsus_mont_sqrn8_arm64(
    std::uint64_t acc[8], const std::uint64_t mod[8],
    std::uint64_t inv, std::uint64_t count) noexcept;
extern "C" void fsus_mont_mul16_arm64(
    std::uint64_t out[16], const std::uint64_t a[16], const std::uint64_t b[16],
    const std::uint64_t mod[16], std::uint64_t inv) noexcept;
extern "C" void fsus_mont_sqr16_arm64(
    std::uint64_t out[16], const std::uint64_t a[16],
    const std::uint64_t mod[16], std::uint64_t inv) noexcept;
extern "C" void fsus_mont_sqrn16_arm64(
    std::uint64_t acc[16], const std::uint64_t mod[16],
    std::uint64_t inv, std::uint64_t count) noexcept;
#endif

namespace fsus::v1_crypto {

namespace {

__extension__ using u128 = unsigned __int128;

[[maybe_unused]] [[nodiscard]] inline std::uint64_t read_le64(const std::uint8_t* p) noexcept {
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
// BLAKE2b (RFC 7693) — SIMD Accelerated (ARM64 NEON / x86_64 SSSE3 / AVX2)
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
alignas(16) constexpr std::uint8_t kBlake2bRotr24Ssse3[16] = {
    3, 4, 5, 6, 7, 0, 1, 2, 11, 12, 13, 14, 15, 8, 9, 10};
alignas(16) constexpr std::uint8_t kBlake2bRotr16Ssse3[16] = {
    2, 3, 4, 5, 6, 7, 0, 1, 10, 11, 12, 13, 14, 15, 8, 9};

[[nodiscard]] inline __m128i sse_rotr32(__m128i x) noexcept {
    return _mm_shuffle_epi32(x, _MM_SHUFFLE(2, 3, 0, 1));
}
[[nodiscard]] inline __m128i sse_rotr24(__m128i x) noexcept {
    return _mm_shuffle_epi8(x, _mm_load_si128(reinterpret_cast<const __m128i*>(kBlake2bRotr24Ssse3)));
}
[[nodiscard]] inline __m128i sse_rotr16(__m128i x) noexcept {
    return _mm_shuffle_epi8(x, _mm_load_si128(reinterpret_cast<const __m128i*>(kBlake2bRotr16Ssse3)));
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

template <int A, int B>
[[nodiscard]] inline __m128i b2_pair_ssse3(const __m128i (&mv)[8]) noexcept {
    constexpr int va = A >> 1, la = A & 1;
    constexpr int vb = B >> 1, lb = B & 1;
    if constexpr (va == vb && la == 0 && lb == 1) return mv[va];
    else if constexpr (va == vb && la == 1 && lb == 0) return _mm_shuffle_epi32(mv[va], _MM_SHUFFLE(1, 0, 3, 2));
    else if constexpr (la == 0 && lb == 0) return _mm_unpacklo_epi64(mv[va], mv[vb]);
    else if constexpr (la == 1 && lb == 1) return _mm_unpackhi_epi64(mv[va], mv[vb]);
    else if constexpr (la == 0 && lb == 1) {
        return _mm_castpd_si128(_mm_shuffle_pd(_mm_castsi128_pd(mv[va]), _mm_castsi128_pd(mv[vb]), 2));
    } else {
        return _mm_castpd_si128(_mm_shuffle_pd(_mm_castsi128_pd(mv[va]), _mm_castsi128_pd(mv[vb]), 1));
    }
}

template <int R>
inline void blake2b_round_ssse3(__m128i& r0l, __m128i& r0h, __m128i& r1l, __m128i& r1h,
                                __m128i& r2l, __m128i& r2h, __m128i& r3l, __m128i& r3h,
                                const __m128i (&mv)[8]) noexcept {
    constexpr auto s = kBlake2bSigma[R];
    sse_blake2b_g(r0l, r1l, r2l, r3l, b2_pair_ssse3<s[0], s[2]>(mv), b2_pair_ssse3<s[1], s[3]>(mv));
    sse_blake2b_g(r0h, r1h, r2h, r3h, b2_pair_ssse3<s[4], s[6]>(mv), b2_pair_ssse3<s[5], s[7]>(mv));
    sse_diagonalize(r1l, r1h, r2l, r2h, r3l, r3h);
    sse_blake2b_g(r0l, r1l, r2l, r3l, b2_pair_ssse3<s[8], s[10]>(mv), b2_pair_ssse3<s[9], s[11]>(mv));
    sse_blake2b_g(r0h, r1h, r2h, r3h, b2_pair_ssse3<s[12], s[14]>(mv), b2_pair_ssse3<s[13], s[15]>(mv));
    sse_undiagonalize(r1l, r1h, r2l, r2h, r3l, r3h);
}

inline void blake2b_compress_ssse3_once(std::array<std::uint64_t, 8>& h, const std::uint8_t block[128],
                                        u128 t) noexcept {
    const __m128i mv[8] = {
        _mm_loadu_si128(reinterpret_cast<const __m128i*>(block)),
        _mm_loadu_si128(reinterpret_cast<const __m128i*>(block + 16)),
        _mm_loadu_si128(reinterpret_cast<const __m128i*>(block + 32)),
        _mm_loadu_si128(reinterpret_cast<const __m128i*>(block + 48)),
        _mm_loadu_si128(reinterpret_cast<const __m128i*>(block + 64)),
        _mm_loadu_si128(reinterpret_cast<const __m128i*>(block + 80)),
        _mm_loadu_si128(reinterpret_cast<const __m128i*>(block + 96)),
        _mm_loadu_si128(reinterpret_cast<const __m128i*>(block + 112)),
    };
    __m128i r0l = _mm_loadu_si128(reinterpret_cast<const __m128i*>(&h[0]));
    __m128i r0h = _mm_loadu_si128(reinterpret_cast<const __m128i*>(&h[2]));
    __m128i r1l = _mm_loadu_si128(reinterpret_cast<const __m128i*>(&h[4]));
    __m128i r1h = _mm_loadu_si128(reinterpret_cast<const __m128i*>(&h[6]));
    __m128i r2l = _mm_loadu_si128(reinterpret_cast<const __m128i*>(&kBlake2bIv[0]));
    __m128i r2h = _mm_loadu_si128(reinterpret_cast<const __m128i*>(&kBlake2bIv[2]));
    const std::uint64_t v12 = kBlake2bIv[4] ^ static_cast<std::uint64_t>(t);
    const std::uint64_t v13 = kBlake2bIv[5] ^ static_cast<std::uint64_t>(t >> 64);
    const std::uint64_t v14 = ~kBlake2bIv[6];
    const std::uint64_t v15 = kBlake2bIv[7];
    __m128i r3l = _mm_set_epi64x(static_cast<long long>(v13), static_cast<long long>(v12));
    __m128i r3h = _mm_set_epi64x(static_cast<long long>(v15), static_cast<long long>(v14));
    blake2b_round_ssse3<0>(r0l, r0h, r1l, r1h, r2l, r2h, r3l, r3h, mv);
    blake2b_round_ssse3<1>(r0l, r0h, r1l, r1h, r2l, r2h, r3l, r3h, mv);
    blake2b_round_ssse3<2>(r0l, r0h, r1l, r1h, r2l, r2h, r3l, r3h, mv);
    blake2b_round_ssse3<3>(r0l, r0h, r1l, r1h, r2l, r2h, r3l, r3h, mv);
    blake2b_round_ssse3<4>(r0l, r0h, r1l, r1h, r2l, r2h, r3l, r3h, mv);
    blake2b_round_ssse3<5>(r0l, r0h, r1l, r1h, r2l, r2h, r3l, r3h, mv);
    blake2b_round_ssse3<6>(r0l, r0h, r1l, r1h, r2l, r2h, r3l, r3h, mv);
    blake2b_round_ssse3<7>(r0l, r0h, r1l, r1h, r2l, r2h, r3l, r3h, mv);
    blake2b_round_ssse3<8>(r0l, r0h, r1l, r1h, r2l, r2h, r3l, r3h, mv);
    blake2b_round_ssse3<9>(r0l, r0h, r1l, r1h, r2l, r2h, r3l, r3h, mv);
    blake2b_round_ssse3<10>(r0l, r0h, r1l, r1h, r2l, r2h, r3l, r3h, mv);
    blake2b_round_ssse3<11>(r0l, r0h, r1l, r1h, r2l, r2h, r3l, r3h, mv);
    auto xor_store = [&](std::size_t off, __m128i a, __m128i b) noexcept {
        __m128i prev = _mm_loadu_si128(reinterpret_cast<const __m128i*>(&h[off]));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(&h[off]), _mm_xor_si128(prev, _mm_xor_si128(a, b)));
    };
    xor_store(0, r0l, r2l); xor_store(2, r0h, r2h);
    xor_store(4, r1l, r3l); xor_store(6, r1h, r3h);
}

#if defined(__clang__) || defined(__GNUC__)
[[nodiscard]] inline bool blake2b_x86_has_avx2() noexcept {
    static const bool ok = []() noexcept -> bool {
#if !defined(__AVX2__)
        __builtin_cpu_init();
        if (__builtin_cpu_supports("avx2") == 0) return false;
#endif
        unsigned a = 0, b = 0, c = 0, d = 0;
        if (!__get_cpuid(0, &a, &b, &c, &d)) return true;
        const bool amd = b == 0x68747541u && d == 0x69746e65u && c == 0x444d4163u;
        if (!amd) return true;
        if (!__get_cpuid(1, &a, &b, &c, &d)) return true;
        unsigned family = (a >> 8) & 0xfu;
        if (family == 0xfu) family += (a >> 20) & 0xffu;
        const unsigned model = ((a >> 4) & 0xfu) | ((a >> 12) & 0xf0u);
        // The 4-wide AVX2 compressor beat SSSE3 on Intel and AMD Zen 4.
        // Long BLAKE2b inputs stayed slower on EPYC 7763 (Zen 3) and
        // EPYC 9V45 (Zen 5, family 0x1A model 2), so those AMD hosts keep SSSE3.
        if (family != 0x19u) return false;
        return (model >= 0x10u && model <= 0x1fu) || (model >= 0x60u && model <= 0x6fu) ||
               (model >= 0x70u && model <= 0x7fu) || (model >= 0xa0u && model <= 0xafu);
    }();
    return ok;
}


#endif
#endif

#if defined(__aarch64__) && !defined(__ARM_FEATURE_SHA3)
[[nodiscard]] bool arm64_has_sha3() noexcept {
    static const bool supported = []() noexcept -> bool {
#if defined(__APPLE__)
        int val = 0;
        std::size_t len = sizeof(val);
        if (::sysctlbyname("hw.optional.arm.FEAT_SHA3", &val, &len, nullptr, 0) == 0 && val != 0) return true;
        val = 0; len = sizeof(val);
        if (::sysctlbyname("hw.optional.armv8_2_sha3", &val, &len, nullptr, 0) == 0 && val != 0) return true;
        return false;
#elif defined(__linux__)
        constexpr unsigned long kHwcapSha3 = 1UL << 17;
        return (::getauxval(AT_HWCAP) & kHwcapSha3) != 0;
#else
        return false;
#endif
    }();
    return supported;
}
#endif

#if defined(__aarch64__) && (defined(__clang__) || defined(__GNUC__))
template <int A, int B>
[[nodiscard]] __attribute__((always_inline)) inline uint64x2_t b2_pair_neon(const uint64x2_t (&mv)[8]) noexcept {
    constexpr int va = A >> 1, la = A & 1;
    constexpr int vb = B >> 1, lb = B & 1;
    if constexpr (va == vb && la == 0 && lb == 1) return mv[va];
    else if constexpr (va == vb && la == 1 && lb == 0) return vextq_u64(mv[va], mv[va], 1);
    else if constexpr (la == 0 && lb == 0) return vtrn1q_u64(mv[va], mv[vb]);
    else if constexpr (la == 1 && lb == 1) return vtrn2q_u64(mv[va], mv[vb]);
    else if constexpr (la == 1 && lb == 0) return vextq_u64(mv[va], mv[vb], 1);
    else return vcopyq_laneq_u64(mv[va], 1, mv[vb], 1);
}

__attribute__((always_inline, target("+sha3"))) inline void blake2b_g_x2_arm64_sha3(
    uint64x2_t& r0l, uint64x2_t& r0h, uint64x2_t& r1l, uint64x2_t& r1h,
    uint64x2_t& r2l, uint64x2_t& r2h, uint64x2_t& r3l, uint64x2_t& r3h,
    uint64x2_t xl, uint64x2_t yl, uint64x2_t xh, uint64x2_t yh) noexcept {
    r0l = vaddq_u64(vaddq_u64(r0l, r1l), xl);
    r0h = vaddq_u64(vaddq_u64(r0h, r1h), xh);
    r3l = vxarq_u64(r3l, r0l, 32);
    r3h = vxarq_u64(r3h, r0h, 32);
    r2l = vaddq_u64(r2l, r3l);
    r2h = vaddq_u64(r2h, r3h);
    r1l = vxarq_u64(r1l, r2l, 24);
    r1h = vxarq_u64(r1h, r2h, 24);
    r0l = vaddq_u64(vaddq_u64(r0l, r1l), yl);
    r0h = vaddq_u64(vaddq_u64(r0h, r1h), yh);
    r3l = vxarq_u64(r3l, r0l, 16);
    r3h = vxarq_u64(r3h, r0h, 16);
    r2l = vaddq_u64(r2l, r3l);
    r2h = vaddq_u64(r2h, r3h);
    r1l = vxarq_u64(r1l, r2l, 63);
    r1h = vxarq_u64(r1h, r2h, 63);
}

template <int R>
__attribute__((always_inline, target("+sha3"))) inline void blake2b_round_arm64_sha3(
    uint64x2_t& r0l, uint64x2_t& r0h, uint64x2_t& r1l, uint64x2_t& r1h,
    uint64x2_t& r2l, uint64x2_t& r2h, uint64x2_t& r3l, uint64x2_t& r3h,
    const uint64x2_t (&mv)[8]) noexcept {
    constexpr auto s = kBlake2bSigma[R];
    blake2b_g_x2_arm64_sha3(r0l, r0h, r1l, r1h, r2l, r2h, r3l, r3h,
                            b2_pair_neon<s[0], s[2]>(mv), b2_pair_neon<s[1], s[3]>(mv),
                            b2_pair_neon<s[4], s[6]>(mv), b2_pair_neon<s[5], s[7]>(mv));
    neon_diagonalize(r1l, r1h, r2l, r2h, r3l, r3h);
    blake2b_g_x2_arm64_sha3(r0l, r0h, r1l, r1h, r2l, r2h, r3l, r3h,
                            b2_pair_neon<s[8], s[10]>(mv), b2_pair_neon<s[9], s[11]>(mv),
                            b2_pair_neon<s[12], s[14]>(mv), b2_pair_neon<s[13], s[15]>(mv));
    neon_undiagonalize(r1l, r1h, r2l, r2h, r3l, r3h);
}

__attribute__((target("+sha3")))
void blake2b_compress_arm64_sha3(
    std::array<std::uint64_t, 8>& h, const std::uint8_t block[128], u128 t, bool last) noexcept {
    // Load all 16 message words into 8 NEON vectors ONCE -> pure SIMD shuffles, 0 GPR->SIMD stalls!
    alignas(16) std::uint64_t m[16];
    std::memcpy(m, block, 128);
    const uint64x2_t mv[8] = {
        vld1q_u64(&m[0]),  vld1q_u64(&m[2]),  vld1q_u64(&m[4]),  vld1q_u64(&m[6]),
        vld1q_u64(&m[8]),  vld1q_u64(&m[10]), vld1q_u64(&m[12]), vld1q_u64(&m[14]),
    };
    const uint64x2_t h0 = vld1q_u64(&h[0]);
    const uint64x2_t h1 = vld1q_u64(&h[2]);
    const uint64x2_t h2 = vld1q_u64(&h[4]);
    const uint64x2_t h3 = vld1q_u64(&h[6]);
    uint64x2_t r0l = h0, r0h = h1, r1l = h2, r1h = h3;
    uint64x2_t r2l = vld1q_u64(&kBlake2bIv[0]);
    uint64x2_t r2h = vld1q_u64(&kBlake2bIv[2]);
    const std::uint64_t v12 = kBlake2bIv[4] ^ static_cast<std::uint64_t>(t);
    const std::uint64_t v13 = kBlake2bIv[5] ^ static_cast<std::uint64_t>(t >> 64);
    const std::uint64_t v14 = last ? ~kBlake2bIv[6] : kBlake2bIv[6];
    const std::uint64_t v15 = kBlake2bIv[7];
    uint64x2_t r3l = vcombine_u64(vcreate_u64(v12), vcreate_u64(v13));
    uint64x2_t r3h = vcombine_u64(vcreate_u64(v14), vcreate_u64(v15));

    blake2b_round_arm64_sha3<0>(r0l, r0h, r1l, r1h, r2l, r2h, r3l, r3h, mv);
    blake2b_round_arm64_sha3<1>(r0l, r0h, r1l, r1h, r2l, r2h, r3l, r3h, mv);
    blake2b_round_arm64_sha3<2>(r0l, r0h, r1l, r1h, r2l, r2h, r3l, r3h, mv);
    blake2b_round_arm64_sha3<3>(r0l, r0h, r1l, r1h, r2l, r2h, r3l, r3h, mv);
    blake2b_round_arm64_sha3<4>(r0l, r0h, r1l, r1h, r2l, r2h, r3l, r3h, mv);
    blake2b_round_arm64_sha3<5>(r0l, r0h, r1l, r1h, r2l, r2h, r3l, r3h, mv);
    blake2b_round_arm64_sha3<6>(r0l, r0h, r1l, r1h, r2l, r2h, r3l, r3h, mv);
    blake2b_round_arm64_sha3<7>(r0l, r0h, r1l, r1h, r2l, r2h, r3l, r3h, mv);
    blake2b_round_arm64_sha3<8>(r0l, r0h, r1l, r1h, r2l, r2h, r3l, r3h, mv);
    blake2b_round_arm64_sha3<9>(r0l, r0h, r1l, r1h, r2l, r2h, r3l, r3h, mv);
    blake2b_round_arm64_sha3<10>(r0l, r0h, r1l, r1h, r2l, r2h, r3l, r3h, mv);
    blake2b_round_arm64_sha3<11>(r0l, r0h, r1l, r1h, r2l, r2h, r3l, r3h, mv);

    vst1q_u64(&h[0], veor3q_u64(h0, r0l, r2l));
    vst1q_u64(&h[2], veor3q_u64(h1, r0h, r2h));
    vst1q_u64(&h[4], veor3q_u64(h2, r1l, r3l));
    vst1q_u64(&h[6], veor3q_u64(h3, r1h, r3h));
}
#endif

void blake2b_compress(std::array<std::uint64_t, 8>& h, const std::uint8_t block[128], u128 t, bool last) noexcept {
#if defined(__aarch64__) && (defined(__clang__) || defined(__GNUC__))
#if defined(__ARM_FEATURE_SHA3)
    blake2b_compress_arm64_sha3(h, block, t, last);
    return;
#else
    if (arm64_has_sha3()) {
        blake2b_compress_arm64_sha3(h, block, t, last);
        return;
    }
#endif
#endif
#if defined(__aarch64__) || defined(__ARM_NEON)
    std::uint64_t m[16];
    std::memcpy(m, block, 128);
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
    std::uint64_t m[16];
    std::memcpy(m, block, 128);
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
    std::uint64_t m[16];
    std::memcpy(m, block, 128);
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

#if (defined(__x86_64__) || defined(_M_X64)) && (defined(__clang__) || defined(__GNUC__))
alignas(32) constexpr std::uint8_t kBlake2bRotr24Avx2[32] = {
    3, 4, 5, 6, 7, 0, 1, 2, 11, 12, 13, 14, 15, 8, 9, 10,
    3, 4, 5, 6, 7, 0, 1, 2, 11, 12, 13, 14, 15, 8, 9, 10};
alignas(32) constexpr std::uint8_t kBlake2bRotr16Avx2[32] = {
    2, 3, 4, 5, 6, 7, 0, 1, 10, 11, 12, 13, 14, 15, 8, 9,
    2, 3, 4, 5, 6, 7, 0, 1, 10, 11, 12, 13, 14, 15, 8, 9};

[[nodiscard]] __attribute__((always_inline, target("avx2")))
inline __m256i blake2b_rotr32_avx2(__m256i x) noexcept {
    return _mm256_shuffle_epi32(x, _MM_SHUFFLE(2, 3, 0, 1));
}
[[nodiscard]] __attribute__((always_inline, target("avx2")))
inline __m256i blake2b_rotr24_avx2(__m256i x) noexcept {
    return _mm256_shuffle_epi8(x, _mm256_load_si256(reinterpret_cast<const __m256i*>(kBlake2bRotr24Avx2)));
}
[[nodiscard]] __attribute__((always_inline, target("avx2")))
inline __m256i blake2b_rotr16_avx2(__m256i x) noexcept {
    return _mm256_shuffle_epi8(x, _mm256_load_si256(reinterpret_cast<const __m256i*>(kBlake2bRotr16Avx2)));
}
[[nodiscard]] __attribute__((always_inline, target("avx2")))
inline __m256i blake2b_rotr63_avx2(__m256i x) noexcept {
    return _mm256_xor_si256(_mm256_add_epi64(x, x), _mm256_srli_epi64(x, 63));
}

__attribute__((always_inline, target("avx2")))
inline void blake2b_g_avx2(__m256i& a, __m256i& b, __m256i& c, __m256i& d,
                           __m256i x, __m256i y) noexcept {
    a = _mm256_add_epi64(_mm256_add_epi64(a, b), x);
    d = blake2b_rotr32_avx2(_mm256_xor_si256(d, a));
    c = _mm256_add_epi64(c, d);
    b = blake2b_rotr24_avx2(_mm256_xor_si256(b, c));
    a = _mm256_add_epi64(_mm256_add_epi64(a, b), y);
    d = blake2b_rotr16_avx2(_mm256_xor_si256(d, a));
    c = _mm256_add_epi64(c, d);
    b = blake2b_rotr63_avx2(_mm256_xor_si256(b, c));
}

__attribute__((always_inline, target("avx2")))
inline void blake2b_diagonalize_avx2(__m256i& r1, __m256i& r2, __m256i& r3) noexcept {
    r1 = _mm256_permute4x64_epi64(r1, _MM_SHUFFLE(0, 3, 2, 1));
    r2 = _mm256_permute4x64_epi64(r2, _MM_SHUFFLE(1, 0, 3, 2));
    r3 = _mm256_permute4x64_epi64(r3, _MM_SHUFFLE(2, 1, 0, 3));
}
__attribute__((always_inline, target("avx2")))
inline void blake2b_undiagonalize_avx2(__m256i& r1, __m256i& r2, __m256i& r3) noexcept {
    r1 = _mm256_permute4x64_epi64(r1, _MM_SHUFFLE(2, 1, 0, 3));
    r2 = _mm256_permute4x64_epi64(r2, _MM_SHUFFLE(1, 0, 3, 2));
    r3 = _mm256_permute4x64_epi64(r3, _MM_SHUFFLE(0, 3, 2, 1));
}

template <int A, int B>
[[nodiscard]] __attribute__((always_inline, target("avx2")))
inline __m128i b2_pair_avx2(const __m128i (&mv)[8]) noexcept {
    constexpr int va = A >> 1, la = A & 1;
    constexpr int vb = B >> 1, lb = B & 1;
    if constexpr (va == vb && la == 0 && lb == 1) return mv[va];
    else if constexpr (va == vb && la == 1 && lb == 0) return _mm_shuffle_epi32(mv[va], _MM_SHUFFLE(1, 0, 3, 2));
    else if constexpr (la == 0 && lb == 0) return _mm_unpacklo_epi64(mv[va], mv[vb]);
    else if constexpr (la == 1 && lb == 1) return _mm_unpackhi_epi64(mv[va], mv[vb]);
    else if constexpr (la == 0 && lb == 1) {
        return _mm_castpd_si128(_mm_shuffle_pd(_mm_castsi128_pd(mv[va]), _mm_castsi128_pd(mv[vb]), 2));
    } else {
        return _mm_castpd_si128(_mm_shuffle_pd(_mm_castsi128_pd(mv[va]), _mm_castsi128_pd(mv[vb]), 1));
    }
}

template <int R, int Base>
__attribute__((always_inline, target("avx2")))
inline void blake2b_halfround_avx2(__m256i& r0, __m256i& r1, __m256i& r2, __m256i& r3,
                                   const __m128i (&mv)[8]) noexcept {
    constexpr auto s = kBlake2bSigma[R];
    blake2b_g_avx2(
        r0, r1, r2, r3,
        _mm256_set_m128i(b2_pair_avx2<s[Base + 4], s[Base + 6]>(mv),
                         b2_pair_avx2<s[Base + 0], s[Base + 2]>(mv)),
        _mm256_set_m128i(b2_pair_avx2<s[Base + 5], s[Base + 7]>(mv),
                         b2_pair_avx2<s[Base + 1], s[Base + 3]>(mv)));
}

template <int R>
__attribute__((always_inline, target("avx2")))
inline void blake2b_round_avx2(__m256i& r0, __m256i& r1, __m256i& r2, __m256i& r3,
                               const __m128i (&mv)[8]) noexcept {
    blake2b_halfround_avx2<R, 0>(r0, r1, r2, r3, mv);
    blake2b_diagonalize_avx2(r1, r2, r3);
    blake2b_halfround_avx2<R, 8>(r0, r1, r2, r3, mv);
    blake2b_undiagonalize_avx2(r1, r2, r3);
}

__attribute__((target("avx2")))
inline void blake2b_avx2_zeroupper() noexcept {
    _mm256_zeroupper();
}

__attribute__((always_inline, target("avx2")))
inline void blake2b_compress_avx2_inline(std::array<std::uint64_t, 8>& h, const std::uint8_t block[128],
                                         u128 t, bool last) noexcept {
    const __m128i mv[8] = {
        _mm_loadu_si128(reinterpret_cast<const __m128i*>(block)),
        _mm_loadu_si128(reinterpret_cast<const __m128i*>(block + 16)),
        _mm_loadu_si128(reinterpret_cast<const __m128i*>(block + 32)),
        _mm_loadu_si128(reinterpret_cast<const __m128i*>(block + 48)),
        _mm_loadu_si128(reinterpret_cast<const __m128i*>(block + 64)),
        _mm_loadu_si128(reinterpret_cast<const __m128i*>(block + 80)),
        _mm_loadu_si128(reinterpret_cast<const __m128i*>(block + 96)),
        _mm_loadu_si128(reinterpret_cast<const __m128i*>(block + 112)),
    };
    __m256i r0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(&h[0]));
    __m256i r1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(&h[4]));
    __m256i r2 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(&kBlake2bIv[0]));
    const std::uint64_t v12 = kBlake2bIv[4] ^ static_cast<std::uint64_t>(t);
    const std::uint64_t v13 = kBlake2bIv[5] ^ static_cast<std::uint64_t>(t >> 64);
    const std::uint64_t v14 = last ? ~kBlake2bIv[6] : kBlake2bIv[6];
    const std::uint64_t v15 = kBlake2bIv[7];
    __m256i r3 = _mm256_set_epi64x(static_cast<long long>(v15), static_cast<long long>(v14),
                                   static_cast<long long>(v13), static_cast<long long>(v12));
    blake2b_round_avx2<0>(r0, r1, r2, r3, mv);
    blake2b_round_avx2<1>(r0, r1, r2, r3, mv);
    blake2b_round_avx2<2>(r0, r1, r2, r3, mv);
    blake2b_round_avx2<3>(r0, r1, r2, r3, mv);
    blake2b_round_avx2<4>(r0, r1, r2, r3, mv);
    blake2b_round_avx2<5>(r0, r1, r2, r3, mv);
    blake2b_round_avx2<6>(r0, r1, r2, r3, mv);
    blake2b_round_avx2<7>(r0, r1, r2, r3, mv);
    blake2b_round_avx2<8>(r0, r1, r2, r3, mv);
    blake2b_round_avx2<9>(r0, r1, r2, r3, mv);
    blake2b_round_avx2<10>(r0, r1, r2, r3, mv);
    blake2b_round_avx2<11>(r0, r1, r2, r3, mv);
    const __m256i h0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(&h[0]));
    const __m256i h1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(&h[4]));
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(&h[0]), _mm256_xor_si256(h0, _mm256_xor_si256(r0, r2)));
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(&h[4]), _mm256_xor_si256(h1, _mm256_xor_si256(r1, r3)));
}
#endif

// Argon2id helpers (RFC 9106) — In-Place SIMD BlaMka
struct alignas(64) Argon2Block {
    std::array<std::uint64_t, 128> v;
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

struct Argon2Scratch {
    alignas(64) Argon2Block r;
    alignas(64) Argon2Block z;
};

#if (defined(__x86_64__) || defined(_M_X64)) && (defined(__clang__) || defined(__GNUC__))
#if !defined(__AVX512F__)
const bool kArgon2X86HasAvx512f = []() noexcept -> bool {
    __builtin_cpu_init();
    return __builtin_cpu_supports("avx512f") != 0;
}();
#endif
#if !defined(__AVX2__)
const bool kArgon2X86HasAvx2 = []() noexcept -> bool {
    __builtin_cpu_init();
    return __builtin_cpu_supports("avx2") != 0;
}();
#endif

template <bool XorDst>
[[gnu::noinline]] __attribute__((target("avx512f")))
void argon2_g_into_avx512(
    Argon2Block& dst, const Argon2Block& x, const Argon2Block& y, Argon2Scratch& scratch) noexcept {
    // 512-bit AVX-512F 2-row / 2-column fused BlaMka: 8x u64 per ZMM + single-op vprorq rotations!
    Argon2Block& r = scratch.r;
    Argon2Block& z = scratch.z;
    const __m512i col_idx = _mm512_set_epi64(7, 6, 3, 2, 5, 4, 1, 0);

    #define AVX512_BLAMKA(A, B) \
        _mm512_add_epi64(_mm512_add_epi64((A), (B)), _mm512_slli_epi64(_mm512_mul_epu32((A), (B)), 1))

    #define AVX512_GB(A, B, C, D)                                                      \
        do {                                                                           \
            (A) = AVX512_BLAMKA((A), (B));                                             \
            (D) = _mm512_ror_epi64(_mm512_xor_si512((D), (A)), 32);                    \
            (C) = AVX512_BLAMKA((C), (D));                                             \
            (B) = _mm512_ror_epi64(_mm512_xor_si512((B), (C)), 24);                    \
            (A) = AVX512_BLAMKA((A), (B));                                             \
            (D) = _mm512_ror_epi64(_mm512_xor_si512((D), (A)), 16);                    \
            (C) = AVX512_BLAMKA((C), (D));                                             \
            (B) = _mm512_ror_epi64(_mm512_xor_si512((B), (C)), 63);                    \
        } while (0)

    // _mm512_permutex_epi64 permutes lanes 0..3 and 4..7 independently with the same 4-lane shuffle!
    #define AVX512_P16X2(R0, R1, R2, R3)                                               \
        do {                                                                           \
            AVX512_GB((R0), (R1), (R2), (R3));                                         \
            (R1) = _mm512_permutex_epi64((R1), _MM_SHUFFLE(0, 3, 2, 1));               \
            (R2) = _mm512_permutex_epi64((R2), _MM_SHUFFLE(1, 0, 3, 2));               \
            (R3) = _mm512_permutex_epi64((R3), _MM_SHUFFLE(2, 1, 0, 3));               \
            AVX512_GB((R0), (R1), (R2), (R3));                                         \
            (R1) = _mm512_permutex_epi64((R1), _MM_SHUFFLE(2, 1, 0, 3));               \
            (R2) = _mm512_permutex_epi64((R2), _MM_SHUFFLE(1, 0, 3, 2));               \
            (R3) = _mm512_permutex_epi64((R3), _MM_SHUFFLE(0, 3, 2, 1));               \
        } while (0)

    #define AVX512_PACK_ROWS(A256, B256) \
        _mm512_inserti64x4(_mm512_castsi256_si512(A256), (B256), 1)

    #define AVX512_LOAD_XOR_PAIR(DST, Q)                                                  \
        do {                                                                              \
            const __m256i a_ = _mm256_xor_si256(                                          \
                _mm256_loadu_si256(reinterpret_cast<const __m256i*>(&x.v[o0 + (Q)])),     \
                _mm256_loadu_si256(reinterpret_cast<const __m256i*>(&y.v[o0 + (Q)])));    \
            const __m256i b_ = _mm256_xor_si256(                                          \
                _mm256_loadu_si256(reinterpret_cast<const __m256i*>(&x.v[o1 + (Q)])),     \
                _mm256_loadu_si256(reinterpret_cast<const __m256i*>(&y.v[o1 + (Q)])));    \
            _mm256_store_si256(reinterpret_cast<__m256i*>(&r.v[o0 + (Q)]), a_);           \
            _mm256_store_si256(reinterpret_cast<__m256i*>(&r.v[o1 + (Q)]), b_);           \
            (DST) = AVX512_PACK_ROWS(a_, b_);                                             \
        } while (0)

    // Pass 1: 2 rows simultaneously (4 iterations total!)
    for (std::size_t row = 0; row < 8; row += 2) {
        const std::size_t o0 = row * 16;
        const std::size_t o1 = (row + 1) * 16;
        __m512i r0, r1, r2, r3;
        AVX512_LOAD_XOR_PAIR(r0, 0);
        AVX512_LOAD_XOR_PAIR(r1, 4);
        AVX512_LOAD_XOR_PAIR(r2, 8);
        AVX512_LOAD_XOR_PAIR(r3, 12);
        AVX512_P16X2(r0, r1, r2, r3);
        _mm256_store_si256(reinterpret_cast<__m256i*>(&z.v[o0 +  0]), _mm512_castsi512_si256(r0));
        _mm256_store_si256(reinterpret_cast<__m256i*>(&z.v[o1 +  0]), _mm512_extracti64x4_epi64(r0, 1));
        _mm256_store_si256(reinterpret_cast<__m256i*>(&z.v[o0 +  4]), _mm512_castsi512_si256(r1));
        _mm256_store_si256(reinterpret_cast<__m256i*>(&z.v[o1 +  4]), _mm512_extracti64x4_epi64(r1, 1));
        _mm256_store_si256(reinterpret_cast<__m256i*>(&z.v[o0 +  8]), _mm512_castsi512_si256(r2));
        _mm256_store_si256(reinterpret_cast<__m256i*>(&z.v[o1 +  8]), _mm512_extracti64x4_epi64(r2, 1));
        _mm256_store_si256(reinterpret_cast<__m256i*>(&z.v[o0 + 12]), _mm512_castsi512_si256(r3));
        _mm256_store_si256(reinterpret_cast<__m256i*>(&z.v[o1 + 12]), _mm512_extracti64x4_epi64(r3, 1));
    }

    // Pass 2: 2 columns simultaneously with contiguous 256-bit loads/stores + self-inverse col_idx permute!
    #define AVX512_LOAD_COL2(B, R0, R1)                                                \
        _mm512_permutexvar_epi64(col_idx, AVX512_PACK_ROWS(                            \
            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(&(B).v[(R0) * 16 + c])), \
            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(&(B).v[(R1) * 16 + c]))))

    for (std::size_t pair = 0; pair < 4; ++pair) {
        const std::size_t c = 4 * pair;
        __m512i c0 = AVX512_LOAD_COL2(z, 0, 1);
        __m512i c1 = AVX512_LOAD_COL2(z, 2, 3);
        __m512i c2 = AVX512_LOAD_COL2(z, 4, 5);
        __m512i c3 = AVX512_LOAD_COL2(z, 6, 7);
        AVX512_P16X2(c0, c1, c2, c3);
        // Unpermute back to contiguous [row0_4q | row1_4q] BEFORE XORing r (and dst) directly in contiguous layout!
        c0 = _mm512_permutexvar_epi64(col_idx, c0);
        c1 = _mm512_permutexvar_epi64(col_idx, c1);
        c2 = _mm512_permutexvar_epi64(col_idx, c2);
        c3 = _mm512_permutexvar_epi64(col_idx, c3);
        #define AVX512_LOAD_RAW2(B, R0, R1) \
            AVX512_PACK_ROWS(               \
                _mm256_loadu_si256(reinterpret_cast<const __m256i*>(&(B).v[(R0) * 16 + c])), \
                _mm256_loadu_si256(reinterpret_cast<const __m256i*>(&(B).v[(R1) * 16 + c])))
        c0 = _mm512_xor_si512(c0, AVX512_LOAD_RAW2(r, 0, 1));
        c1 = _mm512_xor_si512(c1, AVX512_LOAD_RAW2(r, 2, 3));
        c2 = _mm512_xor_si512(c2, AVX512_LOAD_RAW2(r, 4, 5));
        c3 = _mm512_xor_si512(c3, AVX512_LOAD_RAW2(r, 6, 7));
        if constexpr (XorDst) {
            c0 = _mm512_xor_si512(c0, AVX512_LOAD_RAW2(dst, 0, 1));
            c1 = _mm512_xor_si512(c1, AVX512_LOAD_RAW2(dst, 2, 3));
            c2 = _mm512_xor_si512(c2, AVX512_LOAD_RAW2(dst, 4, 5));
            c3 = _mm512_xor_si512(c3, AVX512_LOAD_RAW2(dst, 6, 7));
        }
        #undef AVX512_LOAD_RAW2
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(&dst.v[0 * 16 + c]), _mm512_castsi512_si256(c0));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(&dst.v[1 * 16 + c]), _mm512_extracti64x4_epi64(c0, 1));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(&dst.v[2 * 16 + c]), _mm512_castsi512_si256(c1));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(&dst.v[3 * 16 + c]), _mm512_extracti64x4_epi64(c1, 1));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(&dst.v[4 * 16 + c]), _mm512_castsi512_si256(c2));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(&dst.v[5 * 16 + c]), _mm512_extracti64x4_epi64(c2, 1));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(&dst.v[6 * 16 + c]), _mm512_castsi512_si256(c3));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(&dst.v[7 * 16 + c]), _mm512_extracti64x4_epi64(c3, 1));
    }

    #undef AVX512_LOAD_COL2
    #undef AVX512_LOAD_XOR_PAIR
    #undef AVX512_PACK_ROWS
    #undef AVX512_P16X2
    #undef AVX512_GB
    #undef AVX512_BLAMKA
}

template <bool XorDst>
__attribute__((target("avx2")))
void argon2_g_into_avx2(
    Argon2Block& dst, const Argon2Block& x, const Argon2Block& y, Argon2Scratch& scratch) noexcept {
    // 256-bit AVX2 fused 2-pass BlaMka: 4x u64 per YMM register (2x width, 50% memory traffic!)
    Argon2Block& r = scratch.r;
    Argon2Block& z = scratch.z;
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
        if constexpr (XorDst) {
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

#if defined(__aarch64__) && (defined(__clang__) || defined(__GNUC__))
// ARMv8.2-A FEAT_SHA3 (XAR) 2-row / 2-column 4-way interleaved BlaMka:
//   - Replaces 11 NEON ops per G with 4 single-cycle vxarq_u64 (XAR) instructions.
//   - Interleaves 4 independent dependency chains (2 rows x {l,h} or 2 cols x {l,h})
//     in 16 state registers (out of 32 NEON regs -> 0 spills), saturating all 4 NEON pipes!
template <bool XorDst>
__attribute__((target("+sha3")))
void argon2_g_into_arm64_sha3_impl(
    Argon2Block& dst, const Argon2Block& x, const Argon2Block& y, Argon2Scratch& scratch) noexcept {
    std::uint64_t* __restrict r = scratch.r.v.data();
    std::uint64_t* __restrict z = scratch.z.v.data();

    #define SHA3_BLAMKA_4(A0, B0, A1, B1, A2, B2, A3, B3)                                     \
        do {                                                                                  \
            const uint32x4_t a01_ = vuzp1q_u32(vreinterpretq_u32_u64(A0), vreinterpretq_u32_u64(A1)); \
            const uint32x4_t b01_ = vuzp1q_u32(vreinterpretq_u32_u64(B0), vreinterpretq_u32_u64(B1)); \
            const uint32x4_t a23_ = vuzp1q_u32(vreinterpretq_u32_u64(A2), vreinterpretq_u32_u64(A3)); \
            const uint32x4_t b23_ = vuzp1q_u32(vreinterpretq_u32_u64(B2), vreinterpretq_u32_u64(B3)); \
            const uint64x2_t p0_ = vmull_u32(vget_low_u32(a01_), vget_low_u32(b01_));         \
            const uint64x2_t p1_ = vmull_high_u32(a01_, b01_);                                \
            const uint64x2_t p2_ = vmull_u32(vget_low_u32(a23_), vget_low_u32(b23_));         \
            const uint64x2_t p3_ = vmull_high_u32(a23_, b23_);                                \
            (A0) = vaddq_u64(vaddq_u64((A0), (B0)), vaddq_u64(p0_, p0_));                     \
            (A1) = vaddq_u64(vaddq_u64((A1), (B1)), vaddq_u64(p1_, p1_));                     \
            (A2) = vaddq_u64(vaddq_u64((A2), (B2)), vaddq_u64(p2_, p2_));                     \
            (A3) = vaddq_u64(vaddq_u64((A3), (B3)), vaddq_u64(p3_, p3_));                     \
        } while (0)

    #define SHA3_XAR_4(D0, A0, D1, A1, D2, A2, D3, A3, R)                                     \
        do {                                                                                  \
            (D0) = vxarq_u64((D0), (A0), (R));                                                \
            (D1) = vxarq_u64((D1), (A1), (R));                                                \
            (D2) = vxarq_u64((D2), (A2), (R));                                                \
            (D3) = vxarq_u64((D3), (A3), (R));                                                \
        } while (0)

    #define SHA3_GB_X4(A0, B0, C0, D0, A1, B1, C1, D1, A2, B2, C2, D2, A3, B3, C3, D3)        \
        do {                                                                                  \
            SHA3_BLAMKA_4(A0, B0, A1, B1, A2, B2, A3, B3);                                    \
            SHA3_XAR_4(D0, A0, D1, A1, D2, A2, D3, A3, 32);                                   \
            SHA3_BLAMKA_4(C0, D0, C1, D1, C2, D2, C3, D3);                                    \
            SHA3_XAR_4(B0, C0, B1, C1, B2, C2, B3, C3, 24);                                   \
            SHA3_BLAMKA_4(A0, B0, A1, B1, A2, B2, A3, B3);                                    \
            SHA3_XAR_4(D0, A0, D1, A1, D2, A2, D3, A3, 16);                                   \
            SHA3_BLAMKA_4(C0, D0, C1, D1, C2, D2, C3, D3);                                    \
            SHA3_XAR_4(B0, C0, B1, C1, B2, C2, B3, C3, 63);                                   \
        } while (0)

    #define SHA3_P16_X2(a0l, a0h, a1l, a1h, a2l, a2h, a3l, a3h,                               \
                        b0l, b0h, b1l, b1h, b2l, b2h, b3l, b3h)                               \
        do {                                                                                  \
            SHA3_GB_X4(a0l, a1l, a2l, a3l, a0h, a1h, a2h, a3h,                                \
                       b0l, b1l, b2l, b3l, b0h, b1h, b2h, b3h);                               \
            neon_diagonalize(a1l, a1h, a2l, a2h, a3l, a3h);                                   \
            neon_diagonalize(b1l, b1h, b2l, b2h, b3l, b3h);                                   \
            SHA3_GB_X4(a0l, a1l, a2l, a3l, a0h, a1h, a2h, a3h,                                \
                       b0l, b1l, b2l, b3l, b0h, b1h, b2h, b3h);                               \
            neon_undiagonalize(a1l, a1h, a2l, a2h, a3l, a3h);                                 \
            neon_undiagonalize(b1l, b1h, b2l, b2h, b3l, b3h);                                 \
        } while (0)

    // Pass 1: 2 rows per iteration (4 iterations x 4-way interleaved BlaMka+XAR)
    for (std::size_t row = 0; row < 8; row += 2) {
        const std::size_t o0 = row * 16;
        const std::size_t o1 = o0 + 16;
        uint64x2_t a0l = veorq_u64(vld1q_u64(&x.v[o0 + 0]),  vld1q_u64(&y.v[o0 + 0]));
        uint64x2_t a0h = veorq_u64(vld1q_u64(&x.v[o0 + 2]),  vld1q_u64(&y.v[o0 + 2]));
        uint64x2_t a1l = veorq_u64(vld1q_u64(&x.v[o0 + 4]),  vld1q_u64(&y.v[o0 + 4]));
        uint64x2_t a1h = veorq_u64(vld1q_u64(&x.v[o0 + 6]),  vld1q_u64(&y.v[o0 + 6]));
        uint64x2_t a2l = veorq_u64(vld1q_u64(&x.v[o0 + 8]),  vld1q_u64(&y.v[o0 + 8]));
        uint64x2_t a2h = veorq_u64(vld1q_u64(&x.v[o0 + 10]), vld1q_u64(&y.v[o0 + 10]));
        uint64x2_t a3l = veorq_u64(vld1q_u64(&x.v[o0 + 12]), vld1q_u64(&y.v[o0 + 12]));
        uint64x2_t a3h = veorq_u64(vld1q_u64(&x.v[o0 + 14]), vld1q_u64(&y.v[o0 + 14]));
        uint64x2_t b0l = veorq_u64(vld1q_u64(&x.v[o1 + 0]),  vld1q_u64(&y.v[o1 + 0]));
        uint64x2_t b0h = veorq_u64(vld1q_u64(&x.v[o1 + 2]),  vld1q_u64(&y.v[o1 + 2]));
        uint64x2_t b1l = veorq_u64(vld1q_u64(&x.v[o1 + 4]),  vld1q_u64(&y.v[o1 + 4]));
        uint64x2_t b1h = veorq_u64(vld1q_u64(&x.v[o1 + 6]),  vld1q_u64(&y.v[o1 + 6]));
        uint64x2_t b2l = veorq_u64(vld1q_u64(&x.v[o1 + 8]),  vld1q_u64(&y.v[o1 + 8]));
        uint64x2_t b2h = veorq_u64(vld1q_u64(&x.v[o1 + 10]), vld1q_u64(&y.v[o1 + 10]));
        uint64x2_t b3l = veorq_u64(vld1q_u64(&x.v[o1 + 12]), vld1q_u64(&y.v[o1 + 12]));
        uint64x2_t b3h = veorq_u64(vld1q_u64(&x.v[o1 + 14]), vld1q_u64(&y.v[o1 + 14]));
        vst1q_u64(&r[o0 + 0], a0l);  vst1q_u64(&r[o0 + 2], a0h);
        vst1q_u64(&r[o0 + 4], a1l);  vst1q_u64(&r[o0 + 6], a1h);
        vst1q_u64(&r[o0 + 8], a2l);  vst1q_u64(&r[o0 + 10], a2h);
        vst1q_u64(&r[o0 + 12], a3l); vst1q_u64(&r[o0 + 14], a3h);
        vst1q_u64(&r[o1 + 0], b0l);  vst1q_u64(&r[o1 + 2], b0h);
        vst1q_u64(&r[o1 + 4], b1l);  vst1q_u64(&r[o1 + 6], b1h);
        vst1q_u64(&r[o1 + 8], b2l);  vst1q_u64(&r[o1 + 10], b2h);
        vst1q_u64(&r[o1 + 12], b3l); vst1q_u64(&r[o1 + 14], b3h);

        SHA3_P16_X2(a0l, a0h, a1l, a1h, a2l, a2h, a3l, a3h,
                    b0l, b0h, b1l, b1h, b2l, b2h, b3l, b3h);

        vst1q_u64(&z[o0 + 0], a0l);  vst1q_u64(&z[o0 + 2], a0h);
        vst1q_u64(&z[o0 + 4], a1l);  vst1q_u64(&z[o0 + 6], a1h);
        vst1q_u64(&z[o0 + 8], a2l);  vst1q_u64(&z[o0 + 10], a2h);
        vst1q_u64(&z[o0 + 12], a3l); vst1q_u64(&z[o0 + 14], a3h);
        vst1q_u64(&z[o1 + 0], b0l);  vst1q_u64(&z[o1 + 2], b0h);
        vst1q_u64(&z[o1 + 4], b1l);  vst1q_u64(&z[o1 + 6], b1h);
        vst1q_u64(&z[o1 + 8], b2l);  vst1q_u64(&z[o1 + 10], b2h);
        vst1q_u64(&z[o1 + 12], b3l); vst1q_u64(&z[o1 + 14], b3h);
    }

    // Pass 2: 2 columns per iteration (4 iterations x 4-way interleaved BlaMka+XAR)
    for (std::size_t col = 0; col < 8; col += 2) {
        const std::size_t c0 = 2 * col;
        const std::size_t c1 = c0 + 2;
        uint64x2_t a0l = vld1q_u64(&z[0 * 16 + c0]), a0h = vld1q_u64(&z[1 * 16 + c0]);
        uint64x2_t a1l = vld1q_u64(&z[2 * 16 + c0]), a1h = vld1q_u64(&z[3 * 16 + c0]);
        uint64x2_t a2l = vld1q_u64(&z[4 * 16 + c0]), a2h = vld1q_u64(&z[5 * 16 + c0]);
        uint64x2_t a3l = vld1q_u64(&z[6 * 16 + c0]), a3h = vld1q_u64(&z[7 * 16 + c0]);
        uint64x2_t b0l = vld1q_u64(&z[0 * 16 + c1]), b0h = vld1q_u64(&z[1 * 16 + c1]);
        uint64x2_t b1l = vld1q_u64(&z[2 * 16 + c1]), b1h = vld1q_u64(&z[3 * 16 + c1]);
        uint64x2_t b2l = vld1q_u64(&z[4 * 16 + c1]), b2h = vld1q_u64(&z[5 * 16 + c1]);
        uint64x2_t b3l = vld1q_u64(&z[6 * 16 + c1]), b3h = vld1q_u64(&z[7 * 16 + c1]);

        SHA3_P16_X2(a0l, a0h, a1l, a1h, a2l, a2h, a3l, a3h,
                    b0l, b0h, b1l, b1h, b2l, b2h, b3l, b3h);

        if constexpr (XorDst) {
            // ARMv8.2-A FEAT_SHA3 veor3q_u64 (EOR3): 3-way XOR (z ^ r ^ dst) in 1 single cycle!
            vst1q_u64(&dst.v[0 * 16 + c0], veor3q_u64(a0l, vld1q_u64(&r[0 * 16 + c0]), vld1q_u64(&dst.v[0 * 16 + c0])));
            vst1q_u64(&dst.v[1 * 16 + c0], veor3q_u64(a0h, vld1q_u64(&r[1 * 16 + c0]), vld1q_u64(&dst.v[1 * 16 + c0])));
            vst1q_u64(&dst.v[2 * 16 + c0], veor3q_u64(a1l, vld1q_u64(&r[2 * 16 + c0]), vld1q_u64(&dst.v[2 * 16 + c0])));
            vst1q_u64(&dst.v[3 * 16 + c0], veor3q_u64(a1h, vld1q_u64(&r[3 * 16 + c0]), vld1q_u64(&dst.v[3 * 16 + c0])));
            vst1q_u64(&dst.v[4 * 16 + c0], veor3q_u64(a2l, vld1q_u64(&r[4 * 16 + c0]), vld1q_u64(&dst.v[4 * 16 + c0])));
            vst1q_u64(&dst.v[5 * 16 + c0], veor3q_u64(a2h, vld1q_u64(&r[5 * 16 + c0]), vld1q_u64(&dst.v[5 * 16 + c0])));
            vst1q_u64(&dst.v[6 * 16 + c0], veor3q_u64(a3l, vld1q_u64(&r[6 * 16 + c0]), vld1q_u64(&dst.v[6 * 16 + c0])));
            vst1q_u64(&dst.v[7 * 16 + c0], veor3q_u64(a3h, vld1q_u64(&r[7 * 16 + c0]), vld1q_u64(&dst.v[7 * 16 + c0])));
            vst1q_u64(&dst.v[0 * 16 + c1], veor3q_u64(b0l, vld1q_u64(&r[0 * 16 + c1]), vld1q_u64(&dst.v[0 * 16 + c1])));
            vst1q_u64(&dst.v[1 * 16 + c1], veor3q_u64(b0h, vld1q_u64(&r[1 * 16 + c1]), vld1q_u64(&dst.v[1 * 16 + c1])));
            vst1q_u64(&dst.v[2 * 16 + c1], veor3q_u64(b1l, vld1q_u64(&r[2 * 16 + c1]), vld1q_u64(&dst.v[2 * 16 + c1])));
            vst1q_u64(&dst.v[3 * 16 + c1], veor3q_u64(b1h, vld1q_u64(&r[3 * 16 + c1]), vld1q_u64(&dst.v[3 * 16 + c1])));
            vst1q_u64(&dst.v[4 * 16 + c1], veor3q_u64(b2l, vld1q_u64(&r[4 * 16 + c1]), vld1q_u64(&dst.v[4 * 16 + c1])));
            vst1q_u64(&dst.v[5 * 16 + c1], veor3q_u64(b2h, vld1q_u64(&r[5 * 16 + c1]), vld1q_u64(&dst.v[5 * 16 + c1])));
            vst1q_u64(&dst.v[6 * 16 + c1], veor3q_u64(b3l, vld1q_u64(&r[6 * 16 + c1]), vld1q_u64(&dst.v[6 * 16 + c1])));
            vst1q_u64(&dst.v[7 * 16 + c1], veor3q_u64(b3h, vld1q_u64(&r[7 * 16 + c1]), vld1q_u64(&dst.v[7 * 16 + c1])));
        } else {
            vst1q_u64(&dst.v[0 * 16 + c0], veorq_u64(a0l, vld1q_u64(&r[0 * 16 + c0])));
            vst1q_u64(&dst.v[1 * 16 + c0], veorq_u64(a0h, vld1q_u64(&r[1 * 16 + c0])));
            vst1q_u64(&dst.v[2 * 16 + c0], veorq_u64(a1l, vld1q_u64(&r[2 * 16 + c0])));
            vst1q_u64(&dst.v[3 * 16 + c0], veorq_u64(a1h, vld1q_u64(&r[3 * 16 + c0])));
            vst1q_u64(&dst.v[4 * 16 + c0], veorq_u64(a2l, vld1q_u64(&r[4 * 16 + c0])));
            vst1q_u64(&dst.v[5 * 16 + c0], veorq_u64(a2h, vld1q_u64(&r[5 * 16 + c0])));
            vst1q_u64(&dst.v[6 * 16 + c0], veorq_u64(a3l, vld1q_u64(&r[6 * 16 + c0])));
            vst1q_u64(&dst.v[7 * 16 + c0], veorq_u64(a3h, vld1q_u64(&r[7 * 16 + c0])));
            vst1q_u64(&dst.v[0 * 16 + c1], veorq_u64(b0l, vld1q_u64(&r[0 * 16 + c1])));
            vst1q_u64(&dst.v[1 * 16 + c1], veorq_u64(b0h, vld1q_u64(&r[1 * 16 + c1])));
            vst1q_u64(&dst.v[2 * 16 + c1], veorq_u64(b1l, vld1q_u64(&r[2 * 16 + c1])));
            vst1q_u64(&dst.v[3 * 16 + c1], veorq_u64(b1h, vld1q_u64(&r[3 * 16 + c1])));
            vst1q_u64(&dst.v[4 * 16 + c1], veorq_u64(b2l, vld1q_u64(&r[4 * 16 + c1])));
            vst1q_u64(&dst.v[5 * 16 + c1], veorq_u64(b2h, vld1q_u64(&r[5 * 16 + c1])));
            vst1q_u64(&dst.v[6 * 16 + c1], veorq_u64(b3l, vld1q_u64(&r[6 * 16 + c1])));
            vst1q_u64(&dst.v[7 * 16 + c1], veorq_u64(b3h, vld1q_u64(&r[7 * 16 + c1])));
        }
    }

    #undef SHA3_P16_X2
    #undef SHA3_GB_X4
    #undef SHA3_XAR_4
    #undef SHA3_BLAMKA_4
}
#endif

template <bool XorDst>
inline void argon2_g_into(
    Argon2Block& dst, const Argon2Block& x, const Argon2Block& y, Argon2Scratch& scratch) noexcept {
#if defined(__aarch64__) && (defined(__clang__) || defined(__GNUC__))
#if defined(__ARM_FEATURE_SHA3)
    argon2_g_into_arm64_sha3_impl<XorDst>(dst, x, y, scratch);
    return;
#else
    if (arm64_has_sha3()) {
        argon2_g_into_arm64_sha3_impl<XorDst>(dst, x, y, scratch);
        return;
    }
#endif
#endif
#if (defined(__x86_64__) || defined(_M_X64)) && (defined(__clang__) || defined(__GNUC__))
#if defined(__AVX512F__)
    argon2_g_into_avx512<XorDst>(dst, x, y, scratch);
    return;
#else
    if (kArgon2X86HasAvx512f) {
        argon2_g_into_avx512<XorDst>(dst, x, y, scratch);
        return;
    }
#endif
#if defined(__AVX2__)
    argon2_g_into_avx2<XorDst>(dst, x, y, scratch);
    return;
#else
    if (kArgon2X86HasAvx2) {
        argon2_g_into_avx2<XorDst>(dst, x, y, scratch);
        return;
    }
#endif
#endif
    Argon2Block& r = scratch.r;
    Argon2Block& z = scratch.z;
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
    // Fused Pass 2: column-wise P + direct XOR with r (and dst if XorDst) -> dst (alias-safe since x,y consumed!)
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
        if constexpr (XorDst) {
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
        if constexpr (XorDst) {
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
    if constexpr (XorDst) {
        for (int i = 0; i < 128; ++i) dst.v[i] ^= z.v[i] ^ r.v[i];
    } else {
        for (int i = 0; i < 128; ++i) dst.v[i] = z.v[i] ^ r.v[i];
    }
#endif
}

#if (defined(__x86_64__) || defined(_M_X64)) && (defined(__clang__) || defined(__GNUC__))
__attribute__((target("avx2")))
void blake2b_into_avx2(std::uint8_t* out, std::size_t out_len,
                       std::span<const std::uint8_t> data,
                       std::span<const std::uint8_t> key) noexcept {
    std::array<std::uint64_t, 8> h = kBlake2bIv;
    h[0] ^= 0x01010000ULL ^ (static_cast<std::uint64_t>(key.size()) << 8) ^ static_cast<std::uint64_t>(out_len);
    if (key.empty() && data.size() <= 128) {
        alignas(16) std::uint8_t blk[128] = {};
        if (!data.empty()) std::memcpy(blk, data.data(), data.size());
        blake2b_compress_avx2_inline(h, blk, data.size(), true);
        blake2b_avx2_zeroupper();
        if constexpr (std::endian::native == std::endian::little) {
            std::memcpy(out, h.data(), out_len);
        } else {
            std::uint8_t raw[64];
            for (int i = 0; i < 8; ++i) write_le64(raw + i * 8, h[i]);
            std::memcpy(out, raw, out_len);
        }
        return;
    }
    std::uint8_t buf[128] = {};
    std::size_t buf_len = 0;
    u128 t = 0;
    struct Feed {
        std::array<std::uint64_t, 8>& h;
        std::uint8_t* buf;
        std::size_t& buf_len;
        u128& t;
        __attribute__((target("avx2")))
        void operator()(std::span<const std::uint8_t> chunk) noexcept {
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
                    blake2b_compress_avx2_inline(h, buf, t, false);
                    buf_len = 0;
                }
                if (chunk.size() - off > 128) {
                    t += 128;
                    blake2b_compress_avx2_inline(h, chunk.data() + off, t, false);
                    off += 128;
                } else {
                    const std::size_t take = chunk.size() - off;
                    std::memcpy(buf, chunk.data() + off, take);
                    buf_len = take;
                    off += take;
                }
            }
        }
    } feed{h, buf, buf_len, t};
    if (!key.empty()) {
        std::uint8_t kb[128] = {};
        std::memcpy(kb, key.data(), key.size());
        feed(kb);
    }
    feed(data);
    t += buf_len;
    if (buf_len < 128) std::memset(buf + buf_len, 0, 128 - buf_len);
    blake2b_compress_avx2_inline(h, buf, t, true);
    blake2b_avx2_zeroupper();
    std::uint8_t raw[64];
    for (int i = 0; i < 8; ++i) write_le64(raw + i * 8, h[i]);
    std::memcpy(out, raw, out_len);
}

__attribute__((target("avx2")))
inline void blake2b_64_into_avx2(std::uint8_t* out, std::size_t out_len, const std::uint8_t in[64]) noexcept {
    std::array<std::uint64_t, 8> h = kBlake2bIv;
    h[0] ^= 0x01010000ULL ^ static_cast<std::uint64_t>(out_len);
    alignas(16) std::uint8_t blk[128] = {};
    std::memcpy(blk, in, 64);
    blake2b_compress_avx2_inline(h, blk, 64, true);
    blake2b_avx2_zeroupper();
    if constexpr (std::endian::native == std::endian::little) {
        std::memcpy(out, h.data(), out_len);
    } else {
        std::uint8_t raw[64];
        for (int i = 0; i < 8; ++i) write_le64(raw + i * 8, h[i]);
        std::memcpy(out, raw, out_len);
    }
}
#endif

// Stack-only internal BLAKE2b digest into caller buffer (zero heap allocations for Argon2id H')
void blake2b_into(std::uint8_t* out, std::size_t out_len,
                  std::span<const std::uint8_t> data,
                  std::span<const std::uint8_t> key = {}) noexcept {
#if (defined(__x86_64__) || defined(_M_X64)) && (defined(__clang__) || defined(__GNUC__))
    if (blake2b_x86_has_avx2()) {
        blake2b_into_avx2(out, out_len, data, key);
        return;
    }
#endif
    std::array<std::uint64_t, 8> h = kBlake2bIv;
    h[0] ^= 0x01010000ULL ^ (static_cast<std::uint64_t>(key.size()) << 8) ^ static_cast<std::uint64_t>(out_len);
    if (key.empty() && data.size() <= 128) {
        alignas(16) std::uint8_t blk[128] = {};
        if (!data.empty()) std::memcpy(blk, data.data(), data.size());
#if (defined(__x86_64__) || defined(_M_X64)) && defined(__SSSE3__)
        blake2b_compress_ssse3_once(h, blk, data.size());
#else
        blake2b_compress(h, blk, data.size(), true);
#endif
        if constexpr (std::endian::native == std::endian::little) {
            std::memcpy(out, h.data(), out_len);
        } else {
            std::uint8_t raw[64];
            for (int i = 0; i < 8; ++i) write_le64(raw + i * 8, h[i]);
            std::memcpy(out, raw, out_len);
        }
        return;
    }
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

inline void blake2b_64_into(std::uint8_t* out, std::size_t out_len, const std::uint8_t in[64]) noexcept {
#if (defined(__x86_64__) || defined(_M_X64)) && (defined(__clang__) || defined(__GNUC__))
    if (blake2b_x86_has_avx2()) {
        blake2b_64_into_avx2(out, out_len, in);
        return;
    }
#endif
    std::array<std::uint64_t, 8> h = kBlake2bIv;
    h[0] ^= 0x01010000ULL ^ static_cast<std::uint64_t>(out_len);
    alignas(16) std::uint8_t blk[128] = {};
    std::memcpy(blk, in, 64);
#if (defined(__x86_64__) || defined(_M_X64)) && defined(__SSSE3__)
    blake2b_compress_ssse3_once(h, blk, 64);
#else
    blake2b_compress(h, blk, 64, true);
#endif
    if constexpr (std::endian::native == std::endian::little) {
        std::memcpy(out, h.data(), out_len);
    } else {
        std::uint8_t raw[64];
        for (int i = 0; i < 8; ++i) write_le64(raw + i * 8, h[i]);
        std::memcpy(out, raw, out_len);
    }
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
    alignas(16) std::uint8_t vi[64];
    blake2b_into(vi, 64, in_span);
    std::memcpy(out, vi, 32);
    std::size_t pos = 32;
    for (std::uint32_t i = 2; i <= r; ++i) {
        blake2b_64_into(vi, 64, vi);
        std::memcpy(out + pos, vi, 32);
        pos += 32;
    }
    const std::uint32_t rem = out_len - 32u * r;
    blake2b_64_into(out + pos, rem, vi);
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
#elif defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
inline const bool kV1X86HasBmi2Adx = []() noexcept -> bool {
    __builtin_cpu_init();
    return __builtin_cpu_supports("bmi2") && __builtin_cpu_supports("adx");
}();

[[nodiscard]] inline bool x86_has_bmi2_adx() noexcept {
    return kV1X86HasBmi2Adx;
}

[[nodiscard]] __attribute__((target("bmi2,adx")))
std::uint64_t addmul4_x86_64_bmi2(
    std::uint64_t* dst, const std::uint64_t* src, std::uint64_t s, std::uint64_t cin) noexcept {
    std::uint64_t lo, hi, zero;
    __asm__ (
        "xorq  %[zero], %[zero]\n\t"
        "mulxq 0(%[src]),  %[lo], %[hi]\n\t"
        "adcxq %[cin],     %[lo]\n\t"
        "adoxq 0(%[dst]),  %[lo]\n\t"
        "movq  %[lo],      0(%[dst])\n\t"
        "movq  %[hi],      %[cin]\n\t"
        "mulxq 8(%[src]),  %[lo], %[hi]\n\t"
        "adcxq %[cin],     %[lo]\n\t"
        "adoxq 8(%[dst]),  %[lo]\n\t"
        "movq  %[lo],      8(%[dst])\n\t"
        "movq  %[hi],      %[cin]\n\t"
        "mulxq 16(%[src]), %[lo], %[hi]\n\t"
        "adcxq %[cin],     %[lo]\n\t"
        "adoxq 16(%[dst]), %[lo]\n\t"
        "movq  %[lo],      16(%[dst])\n\t"
        "movq  %[hi],      %[cin]\n\t"
        "mulxq 24(%[src]), %[lo], %[hi]\n\t"
        "adcxq %[cin],     %[lo]\n\t"
        "adoxq 24(%[dst]), %[lo]\n\t"
        "movq  %[lo],      24(%[dst])\n\t"
        "adcxq %[zero],    %[hi]\n\t"
        "adoxq %[zero],    %[hi]\n\t"
        : [cin] "+&r" (cin), [lo] "=&r" (lo), [hi] "=&r" (hi), [zero] "=&r" (zero),
          "+m" (*reinterpret_cast<std::uint64_t(*)[4]>(dst))
        : [dst] "r" (dst), [src] "r" (src), "d" (s),
          "m" (*reinterpret_cast<const std::uint64_t(*)[4]>(src))
        : "cc"
    );
    return hi;
}
// Dedicated BMI2+ADX target clones so addmul4_x86_64_bmi2 inlines 100% into the CIOS/SOS loops
// (eliminating 64-256 out-of-line calls per mul/sqr on portable x86_64 builds).
template <std::size_t N>
[[gnu::noinline]] __attribute__((target("bmi2,adx"))) void mont_mul_fixed_bmi2(
    std::uint64_t* out, const std::uint64_t* a, const std::uint64_t* b,
    const std::uint64_t* mod, std::uint64_t inv) noexcept {
    static_assert(N % 4 == 0);
    std::uint64_t t[2 * N + 1] = {};
    for (std::size_t i = 0; i < N; ++i) {
        const std::uint64_t ai = a[i];
        std::uint64_t* win = t + i;
        std::uint64_t carry = 0;
        for (std::size_t j = 0; j < N; j += 4) {
            carry = addmul4_x86_64_bmi2(win + j, b + j, ai, carry);
        }
        const u128 top1 = static_cast<u128>(win[N]) + carry;
        win[N] = static_cast<std::uint64_t>(top1);
        const std::uint64_t top_hi = static_cast<std::uint64_t>(top1 >> 64);

        const std::uint64_t m = win[0] * inv;
        std::uint64_t rcarry = 0;
        for (std::size_t j = 0; j < N; j += 4) {
            rcarry = addmul4_x86_64_bmi2(win + j, mod + j, m, rcarry);
        }
        const u128 top2 = static_cast<u128>(win[N]) + rcarry;
        win[N] = static_cast<std::uint64_t>(top2);
        win[N + 1] = top_hi + static_cast<std::uint64_t>(top2 >> 64);
    }
    const std::uint64_t* res = t + N;
    std::uint64_t diff[N];
    std::uint64_t borrow = 0;
    for (std::size_t i = 0; i < N; ++i) {
        const u128 d = static_cast<u128>(res[i]) - mod[i] - borrow;
        diff[i] = static_cast<std::uint64_t>(d);
        borrow = static_cast<std::uint64_t>(d >> 127);
    }
    const std::uint64_t mask = hide_mask_from_optimizer(0ULL - (res[N] | (1ULL - borrow)));
    for (std::size_t i = 0; i < N; ++i) {
        out[i] = (diff[i] & mask) | (res[i] & ~mask);
    }
}

template <std::size_t N>
[[gnu::noinline]] __attribute__((target("bmi2,adx"))) void mont_sqr_fixed_bmi2(
    std::uint64_t* out, const std::uint64_t* a,
    const std::uint64_t* mod, std::uint64_t inv) noexcept {
    static_assert(N % 4 == 0);
    std::uint64_t w[2 * N + 2] = {};
    for (std::size_t i = 0; i < N; ++i) {
        const std::uint64_t ai = a[i];
        std::size_t j = i + 1;
        std::uint64_t carry = 0;
        for (; j + 4 <= N; j += 4) {
            carry = addmul4_x86_64_bmi2(w + i + j, a + j, ai, carry);
        }
        u128 c = carry;
        for (; j < N; ++j) {
            c += static_cast<u128>(ai) * a[j] + w[i + j];
            w[i + j] = static_cast<std::uint64_t>(c);
            c >>= 64;
        }
        w[i + N] = static_cast<std::uint64_t>(c);
    }
    std::uint64_t carry = 0;
    for (std::size_t i = 0; i < N; ++i) {
        const u128 sq = static_cast<u128>(a[i]) * a[i];
        const u128 d0 = (static_cast<u128>(w[2 * i]) << 1) + static_cast<std::uint64_t>(sq) + carry;
        w[2 * i] = static_cast<std::uint64_t>(d0);
        const u128 d1 = (static_cast<u128>(w[2 * i + 1]) << 1) + static_cast<std::uint64_t>(sq >> 64) + static_cast<std::uint64_t>(d0 >> 64);
        w[2 * i + 1] = static_cast<std::uint64_t>(d1);
        carry = static_cast<std::uint64_t>(d1 >> 64);
    }
    w[2 * N] = carry;

    // Strictly constant-time O(1) deferred top_carry SOS Montgomery reduction (zero data-dependent carry loop).
    std::uint64_t top_carry = 0;
    for (std::size_t i = 0; i < N; ++i) {
        const std::uint64_t q = w[i] * inv;
        std::uint64_t rcarry = 0;
        for (std::size_t j = 0; j < N; j += 4) {
            rcarry = addmul4_x86_64_bmi2(w + i + j, mod + j, q, rcarry);
        }
        const u128 v = static_cast<u128>(w[i + N]) + rcarry + top_carry;
        w[i + N] = static_cast<std::uint64_t>(v);
        top_carry = static_cast<std::uint64_t>(v >> 64);
    }
    w[2 * N] += top_carry;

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
#endif

template <std::size_t N>
void mont_mul_fixed(std::uint64_t* out, const std::uint64_t* a, const std::uint64_t* b,
                    const std::uint64_t* mod, std::uint64_t inv) noexcept {
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
    if (x86_has_bmi2_adx()) [[likely]] {
        mont_mul_fixed_bmi2<N>(out, a, b, mod, inv);
        return;
    }
#endif
    // Zero-shift sliding-window CIOS: window advances as (t + i), eliminating O(N^2) shift copies!
    std::uint64_t t[2 * N + 1] = {};
    for (std::size_t i = 0; i < N; ++i) {
        const std::uint64_t ai = a[i];
        std::uint64_t* win = t + i;
#if defined(__aarch64__)
        static_assert(N % 4 == 0);
        std::uint64_t carry = 0;
        for (std::size_t j = 0; j < N; j += 4) {
            carry = addmul4_arm64(win + j, b + j, ai, carry);
        }
        const u128 top1 = static_cast<u128>(win[N]) + carry;
        win[N] = static_cast<std::uint64_t>(top1);
        const std::uint64_t top_hi = static_cast<std::uint64_t>(top1 >> 64);

        const std::uint64_t m = win[0] * inv;
        std::uint64_t rcarry = 0;
        for (std::size_t j = 0; j < N; j += 4) {
            rcarry = addmul4_arm64(win + j, mod + j, m, rcarry);
        }
        const u128 top2 = static_cast<u128>(win[N]) + rcarry;
        win[N] = static_cast<std::uint64_t>(top2);
        win[N + 1] = top_hi + static_cast<std::uint64_t>(top2 >> 64);
#else
        u128 c = 0;
        for (std::size_t j = 0; j < N; ++j) {
            c += static_cast<u128>(ai) * b[j] + win[j];
            win[j] = static_cast<std::uint64_t>(c);
            c >>= 64;
        }
        c += win[N];
        win[N] = static_cast<std::uint64_t>(c);
        const std::uint64_t top_hi = static_cast<std::uint64_t>(c >> 64);

        const std::uint64_t m = win[0] * inv;
        c = static_cast<u128>(m) * mod[0] + win[0];
        c >>= 64;
        for (std::size_t j = 1; j < N; ++j) {
            c += static_cast<u128>(m) * mod[j] + win[j];
            win[j] = static_cast<std::uint64_t>(c);
            c >>= 64;
        }
        c += win[N];
        win[N] = static_cast<std::uint64_t>(c);
        win[N + 1] = top_hi + static_cast<std::uint64_t>(c >> 64);
#endif
    }
    const std::uint64_t* res = t + N;
    std::uint64_t diff[N];
    std::uint64_t borrow = 0;
    for (std::size_t i = 0; i < N; ++i) {
        const u128 d = static_cast<u128>(res[i]) - mod[i] - borrow;
        diff[i] = static_cast<std::uint64_t>(d);
        borrow = static_cast<std::uint64_t>(d >> 127);
    }
    const std::uint64_t mask = hide_mask_from_optimizer(0ULL - (res[N] | (1ULL - borrow)));
    for (std::size_t i = 0; i < N; ++i) {
        out[i] = (diff[i] & mask) | (res[i] & ~mask);
    }
}

template <std::size_t N>
void mont_sqr_fixed(std::uint64_t* out, const std::uint64_t* a,
                    const std::uint64_t* mod, std::uint64_t inv) noexcept {
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
    if (x86_has_bmi2_adx()) [[likely]] {
        mont_sqr_fixed_bmi2<N>(out, a, mod, inv);
        return;
    }
#endif
    std::uint64_t w[2 * N + 2] = {};
    for (std::size_t i = 0; i < N; ++i) {
        const std::uint64_t ai = a[i];
        std::size_t j = i + 1;
        std::uint64_t carry = 0;
#if defined(__aarch64__)
        for (; j + 4 <= N; j += 4) {
            carry = addmul4_arm64(w + i + j, a + j, ai, carry);
        }
#endif
        u128 c = carry;
        for (; j < N; ++j) {
            c += static_cast<u128>(ai) * a[j] + w[i + j];
            w[i + j] = static_cast<std::uint64_t>(c);
            c >>= 64;
        }
        w[i + N] = static_cast<std::uint64_t>(c);
    }
    std::uint64_t carry = 0;
    for (std::size_t i = 0; i < N; ++i) {
        const u128 sq = static_cast<u128>(a[i]) * a[i];
        const u128 d0 = (static_cast<u128>(w[2 * i]) << 1) + static_cast<std::uint64_t>(sq) + carry;
        w[2 * i] = static_cast<std::uint64_t>(d0);
        const u128 d1 = (static_cast<u128>(w[2 * i + 1]) << 1) + static_cast<std::uint64_t>(sq >> 64) + static_cast<std::uint64_t>(d0 >> 64);
        w[2 * i + 1] = static_cast<std::uint64_t>(d1);
        carry = static_cast<std::uint64_t>(d1 >> 64);
    }
    w[2 * N] = carry;

    // Strictly constant-time O(1) deferred top_carry SOS Montgomery reduction (zero data-dependent carry loop).
    std::uint64_t top_carry = 0;
    for (std::size_t i = 0; i < N; ++i) {
        const std::uint64_t q = w[i] * inv;
#if defined(__aarch64__)
        static_assert(N % 4 == 0);
        std::uint64_t rcarry = 0;
        for (std::size_t j = 0; j < N; j += 4) {
            rcarry = addmul4_arm64(w + i + j, mod + j, q, rcarry);
        }
        const u128 v = static_cast<u128>(w[i + N]) + rcarry + top_carry;
#else
        u128 c = static_cast<u128>(q) * mod[0] + w[i];
        c >>= 64;
        for (std::size_t j = 1; j < N; ++j) {
            c += static_cast<u128>(q) * mod[j] + w[i + j];
            w[i + j] = static_cast<std::uint64_t>(c);
            c >>= 64;
        }
        const u128 v = static_cast<u128>(w[i + N]) + static_cast<std::uint64_t>(c) + top_carry;
#endif
        w[i + N] = static_cast<std::uint64_t>(v);
        top_carry = static_cast<std::uint64_t>(v >> 64);
    }
    w[2 * N] += top_carry;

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
    std::uint64_t top_carry = 0;
    for (std::size_t i = 0; i < n; ++i) {
        const std::uint64_t q = w[i] * inv;
        u128 c = static_cast<u128>(q) * mod[0] + w[i];
        c >>= 64;
        for (std::size_t j = 1; j < n; ++j) {
            c += static_cast<u128>(q) * mod[j] + w[i + j];
            w[i + j] = static_cast<std::uint64_t>(c);
            c >>= 64;
        }
        const u128 v = static_cast<u128>(w[i + n]) + static_cast<std::uint64_t>(c) + top_carry;
        w[i + n] = static_cast<std::uint64_t>(v);
        top_carry = static_cast<std::uint64_t>(v >> 64);
    }
    w[2 * n] += top_carry;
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
            case 8:  fsus_mont_mul8_arm64(out, a, b, mod.data(), inv); break;
            case 16: fsus_mont_mul16_arm64(out, a, b, mod.data(), inv); break;
#else
            case 8:  mont_mul_fixed<8>(out, a, b, mod.data(), inv); break;
            case 16: mont_mul_fixed<16>(out, a, b, mod.data(), inv); break;
#endif
            case 32: mont_mul_fixed<32>(out, a, b, mod.data(), inv); break;
            case 48: mont_mul_fixed<48>(out, a, b, mod.data(), inv); break;
            case 64: mont_mul_fixed<64>(out, a, b, mod.data(), inv); break;
            default: mont_mul_dyn(out, a, b, mod.data(), inv, n); break;
        }
    }

    inline void sqr(std::uint64_t* out, const std::uint64_t* a) const noexcept {
        switch (n) {
            case 4:  mont_sqr_fixed<4>(out, a, mod.data(), inv); break;
#if defined(__aarch64__)
            case 8:  fsus_mont_sqr8_arm64(out, a, mod.data(), inv); break;
            case 16: fsus_mont_sqr16_arm64(out, a, mod.data(), inv); break;
#else
            case 8:  mont_sqr_fixed<8>(out, a, mod.data(), inv); break;
            case 16: mont_sqr_fixed<16>(out, a, mod.data(), inv); break;
#endif
            case 32: mont_sqr_fixed<32>(out, a, mod.data(), inv); break;
            case 48: mont_sqr_fixed<48>(out, a, mod.data(), inv); break;
            case 64: mont_sqr_fixed<64>(out, a, mod.data(), inv); break;
            default: mont_sqr_dyn(out, a, mod.data(), inv, n); break;
        }
    }

    inline void sqrn(std::uint64_t* acc, std::uint64_t count) const noexcept {
#if defined(__aarch64__)
        if (n == 8) {
            fsus_mont_sqrn8_arm64(acc, mod.data(), inv, count);
            return;
        }
        if (n == 16) {
            fsus_mont_sqrn16_arm64(acc, mod.data(), inv, count);
            return;
        }
#endif
        for (std::uint64_t i = 0; i < count; ++i) sqr(acc, acc);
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
            sqrn(acc, 16);
            mul(acc, acc, base_m);
        } else if (exp_bits >= 192) {
            // Constant-time 5-bit fixed-window exponentiation with contiguous stride-n table (2 KiB vs 16 KiB!)
            alignas(16) std::uint64_t tbl_buf[32 * kMaxMontLimbs];
            auto row_ptr = [&](std::size_t k) noexcept -> std::uint64_t* { return tbl_buf + k * n; };
            std::memcpy(row_ptr(0), r1.data(), n * sizeof(std::uint64_t));
            std::memcpy(row_ptr(1), base_m, n * sizeof(std::uint64_t));
            for (std::size_t k = 2; k < 32; ++k) {
                if ((k & 1u) == 0u) sqr(row_ptr(k), row_ptr(k >> 1));
                else                mul(row_ptr(k), row_ptr(k - 1), base_m);
            }
            const std::size_t top_windows = (exp_bits + 4) / 5;
            std::memcpy(acc, r1.data(), n * sizeof(std::uint64_t));
            alignas(16) std::uint64_t sel[kMaxMontLimbs];
            for (std::size_t w_idx = top_windows; w_idx-- > 0;) {
                if (w_idx + 1 < top_windows) {
                    sqrn(acc, 5);
                }
                const std::size_t bit_off = w_idx * 5;
                const std::size_t li = bit_off / 64;
                const std::size_t bi = bit_off % 64;
                std::uint64_t win = exp.limbs[li] >> bi;
                if (bi > 59 && li + 1 < exp.limbs.size()) {
                    win |= exp.limbs[li + 1] << (64 - bi);
                }
                win &= 0x1FULL;
#if defined(__aarch64__)
                if (n == 8) {
                    const uint64x2_t vwin = vdupq_n_u64(hide_mask_from_optimizer(win));
                    const uint64x2_t vone = vdupq_n_u64(1);
                    uint64x2_t vk = vdupq_n_u64(0);
                    uint64x2_t s0 = vdupq_n_u64(0), s1 = vdupq_n_u64(0), s2 = vdupq_n_u64(0), s3 = vdupq_n_u64(0);
                    for (std::uint64_t k = 0; k < 32; ++k) {
                        const uint64x2_t mv = vceqq_u64(vk, vwin);
                        vk = vaddq_u64(vk, vone);
                        const std::uint64_t* rp = tbl_buf + k * 8;
                        s0 = vbslq_u64(mv, vld1q_u64(rp + 0), s0);
                        s1 = vbslq_u64(mv, vld1q_u64(rp + 2), s1);
                        s2 = vbslq_u64(mv, vld1q_u64(rp + 4), s2);
                        s3 = vbslq_u64(mv, vld1q_u64(rp + 6), s3);
                    }
                    vst1q_u64(sel + 0, s0);
                    vst1q_u64(sel + 2, s1);
                    vst1q_u64(sel + 4, s2);
                    vst1q_u64(sel + 6, s3);
                } else if (n == 16) {
                    const uint64x2_t vwin = vdupq_n_u64(hide_mask_from_optimizer(win));
                    const uint64x2_t vone = vdupq_n_u64(1);
                    uint64x2_t vk = vdupq_n_u64(0);
                    uint64x2_t s0 = vdupq_n_u64(0), s1 = vdupq_n_u64(0), s2 = vdupq_n_u64(0), s3 = vdupq_n_u64(0);
                    uint64x2_t s4 = vdupq_n_u64(0), s5 = vdupq_n_u64(0), s6 = vdupq_n_u64(0), s7 = vdupq_n_u64(0);
                    for (std::uint64_t k = 0; k < 32; ++k) {
                        const uint64x2_t mv = vceqq_u64(vk, vwin);
                        vk = vaddq_u64(vk, vone);
                        const std::uint64_t* rp = tbl_buf + k * 16;
                        s0 = vbslq_u64(mv, vld1q_u64(rp + 0),  s0);
                        s1 = vbslq_u64(mv, vld1q_u64(rp + 2),  s1);
                        s2 = vbslq_u64(mv, vld1q_u64(rp + 4),  s2);
                        s3 = vbslq_u64(mv, vld1q_u64(rp + 6),  s3);
                        s4 = vbslq_u64(mv, vld1q_u64(rp + 8),  s4);
                        s5 = vbslq_u64(mv, vld1q_u64(rp + 10), s5);
                        s6 = vbslq_u64(mv, vld1q_u64(rp + 12), s6);
                        s7 = vbslq_u64(mv, vld1q_u64(rp + 14), s7);
                    }
                    vst1q_u64(sel + 0,  s0);
                    vst1q_u64(sel + 2,  s1);
                    vst1q_u64(sel + 4,  s2);
                    vst1q_u64(sel + 6,  s3);
                    vst1q_u64(sel + 8,  s4);
                    vst1q_u64(sel + 10, s5);
                    vst1q_u64(sel + 12, s6);
                    vst1q_u64(sel + 14, s7);
                } else
#elif defined(__x86_64__) || defined(_M_X64)
                if (n == 8) {
                    __m128i s0 = _mm_setzero_si128(), s1 = _mm_setzero_si128();
                    __m128i s2 = _mm_setzero_si128(), s3 = _mm_setzero_si128();
                    for (std::uint64_t k = 0; k < 32; ++k) {
                        const __m128i mv = _mm_set1_epi64x(static_cast<std::int64_t>(
                            hide_mask_from_optimizer(0ULL - static_cast<std::uint64_t>(k == win))));
                        const std::uint64_t* rp = tbl_buf + k * 8;
                        s0 = _mm_or_si128(s0, _mm_and_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(rp + 0)), mv));
                        s1 = _mm_or_si128(s1, _mm_and_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(rp + 2)), mv));
                        s2 = _mm_or_si128(s2, _mm_and_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(rp + 4)), mv));
                        s3 = _mm_or_si128(s3, _mm_and_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(rp + 6)), mv));
                    }
                    _mm_storeu_si128(reinterpret_cast<__m128i*>(sel + 0), s0);
                    _mm_storeu_si128(reinterpret_cast<__m128i*>(sel + 2), s1);
                    _mm_storeu_si128(reinterpret_cast<__m128i*>(sel + 4), s2);
                    _mm_storeu_si128(reinterpret_cast<__m128i*>(sel + 6), s3);
                } else if (n == 16) {
                    __m128i s0 = _mm_setzero_si128(), s1 = _mm_setzero_si128();
                    __m128i s2 = _mm_setzero_si128(), s3 = _mm_setzero_si128();
                    __m128i s4 = _mm_setzero_si128(), s5 = _mm_setzero_si128();
                    __m128i s6 = _mm_setzero_si128(), s7 = _mm_setzero_si128();
                    for (std::uint64_t k = 0; k < 32; ++k) {
                        const __m128i mv = _mm_set1_epi64x(static_cast<std::int64_t>(
                            hide_mask_from_optimizer(0ULL - static_cast<std::uint64_t>(k == win))));
                        const std::uint64_t* rp = tbl_buf + k * 16;
                        s0 = _mm_or_si128(s0, _mm_and_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(rp + 0)),  mv));
                        s1 = _mm_or_si128(s1, _mm_and_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(rp + 2)),  mv));
                        s2 = _mm_or_si128(s2, _mm_and_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(rp + 4)),  mv));
                        s3 = _mm_or_si128(s3, _mm_and_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(rp + 6)),  mv));
                        s4 = _mm_or_si128(s4, _mm_and_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(rp + 8)),  mv));
                        s5 = _mm_or_si128(s5, _mm_and_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(rp + 10)), mv));
                        s6 = _mm_or_si128(s6, _mm_and_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(rp + 12)), mv));
                        s7 = _mm_or_si128(s7, _mm_and_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(rp + 14)), mv));
                    }
                    _mm_storeu_si128(reinterpret_cast<__m128i*>(sel + 0),  s0);
                    _mm_storeu_si128(reinterpret_cast<__m128i*>(sel + 2),  s1);
                    _mm_storeu_si128(reinterpret_cast<__m128i*>(sel + 4),  s2);
                    _mm_storeu_si128(reinterpret_cast<__m128i*>(sel + 6),  s3);
                    _mm_storeu_si128(reinterpret_cast<__m128i*>(sel + 8),  s4);
                    _mm_storeu_si128(reinterpret_cast<__m128i*>(sel + 10), s5);
                    _mm_storeu_si128(reinterpret_cast<__m128i*>(sel + 12), s6);
                    _mm_storeu_si128(reinterpret_cast<__m128i*>(sel + 14), s7);
                } else
#endif
                {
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
                if ((k & 1u) == 0u) sqr(row_ptr(k), row_ptr(k >> 1));
                else                mul(row_ptr(k), row_ptr(k - 1), base_m);
            }
            const std::size_t top_nibbles = (exp_bits + 3) / 4;
            std::memcpy(acc, r1.data(), n * sizeof(std::uint64_t));
            alignas(16) std::uint64_t sel[kMaxMontLimbs];
            for (std::size_t w_idx = top_nibbles; w_idx-- > 0;) {
                if (w_idx + 1 < top_nibbles) {
                    sqrn(acc, 4);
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

    // Lock-free thread-local fast slab (<= 256 KiB) + bounded shared slab pool (<= 4 slabs, <= 64 MiB):
    // eliminates mutex lock/unlock on fast logins while ALWAYS scrubbing slabs with sec::secure_zero!
    static constexpr std::size_t kMaxSlabs = 4;
    static constexpr std::uint32_t kMinPoolBlocks = 8u;
    static constexpr std::uint32_t kMaxTlsBlocks = 256u; // 256 KiB
    static constexpr std::uint32_t kMaxPoolBlocks = 65536u; // 64 MiB
    struct PooledSlab {
        std::unique_ptr<Argon2Block[]> ptr;
        std::uint32_t cap = 0;
    };
    struct TlsSlabSlot {
        PooledSlab slab{};
        ~TlsSlabSlot() noexcept {
            if (slab.ptr && slab.cap > 0) {
                sec::secure_zero(slab.ptr.get(), static_cast<std::size_t>(slab.cap) * sizeof(Argon2Block));
            }
        }
    };
    thread_local TlsSlabSlot tl_slab;
    struct SlabPool {
        std::mutex mu;
        std::array<PooledSlab, kMaxSlabs> slots{};
        std::size_t count = 0;

        PooledSlab acquire(std::uint32_t blocks) {
            if (blocks >= kMinPoolBlocks && blocks <= kMaxPoolBlocks) {
                const std::uint32_t max_cap = std::max(blocks * 4u, 256u);
                std::lock_guard lk(mu);
                std::size_t best = count;
                for (std::size_t i = 0; i < count; ++i) {
                    if (slots[i].cap >= blocks && slots[i].cap <= max_cap) {
                        if (best == count || slots[i].cap < slots[best].cap) best = i;
                    }
                }
                if (best < count) {
                    PooledSlab out = std::move(slots[best]);
                    if (best + 1 < count) slots[best] = std::move(slots[count - 1]);
                    slots[count - 1] = {};
                    --count;
                    return out;
                }
            }
            return {std::make_unique_for_overwrite<Argon2Block[]>(blocks), blocks};
        }

        void release(PooledSlab&& slab) noexcept {
            if (!slab.ptr || slab.cap < kMinPoolBlocks || slab.cap > kMaxPoolBlocks) return;
            std::lock_guard lk(mu);
            if (count < kMaxSlabs) {
                slots[count++] = std::move(slab);
            }
        }
    };
    static SlabPool s_slab_pool;
    PooledSlab slab{};
    if (m_prime <= kMaxTlsBlocks && tl_slab.slab.ptr && tl_slab.slab.cap >= m_prime) {
        slab = std::move(tl_slab.slab);
        tl_slab.slab = {};
    } else if (m_prime <= kMaxTlsBlocks) {
        slab = {std::make_unique_for_overwrite<Argon2Block[]>(m_prime), m_prime};
    } else {
        slab = s_slab_pool.acquire(m_prime);
    }
    Argon2Block* const mem = slab.ptr.get();
    auto blk_at = [mem, q](std::uint32_t lane, std::uint32_t idx) noexcept -> Argon2Block& {
        return mem[static_cast<std::size_t>(lane) * q + idx];
    };

    std::uint8_t init_in[72];
    std::memcpy(init_in, h0, 64);
    for (std::uint32_t lane = 0; lane < p; ++lane) {
        for (std::uint32_t idx = 0; idx < 2; ++idx) {
            write_le32(init_in + 64, idx);
            write_le32(init_in + 68, lane);
            auto& b = blk_at(lane, idx);
            if constexpr (std::endian::native == std::endian::little) {
                argon2_h_prime_into(reinterpret_cast<std::uint8_t*>(b.v.data()), 1024, init_in);
            } else {
                std::uint8_t raw_blk[1024];
                argon2_h_prime_into(raw_blk, 1024, init_in);
                for (int w = 0; w < 128; ++w) b.v[w] = read_le64(raw_blk + w * 8);
            }
        }
    }

    auto prefetch_block_read = [](const Argon2Block& b) noexcept {
        const auto* base = reinterpret_cast<const char*>(b.v.data());
#if defined(__aarch64__)
        for (std::size_t off = 0; off < 1024; off += 128) __builtin_prefetch(base + off, 0, 1);
#else
        for (std::size_t off = 0; off < 1024; off += 64) __builtin_prefetch(base + off, 0, 1);
#endif
    };

    auto compute_ref = [&](std::uint32_t pass, std::uint32_t slice, std::uint32_t lane,
                           std::uint32_t index, std::uint64_t pseudo,
                           std::uint32_t& out_lane, std::uint32_t& out_idx) noexcept {
        const std::uint64_t j1 = pseudo & 0xFFFFFFFFULL;
        const std::uint32_t j2 = static_cast<std::uint32_t>(pseudo >> 32);
        const std::uint32_t ref_lane = (p == 1u || (pass == 0 && slice == 0)) ? lane : (j2 % p);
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
        const std::uint32_t raw_idx = start_pos + static_cast<std::uint32_t>(rel);
        out_lane = ref_lane;
        out_idx = (raw_idx >= q) ? (raw_idx - q) : raw_idx;
    };

    const bool do_prefetch = (m_prime > 128u);
    const Argon2Block zero_blk{};
    auto run_lane_slice = [&](std::uint32_t pass, std::uint32_t slice, std::uint32_t lane,
                              Argon2Block& addr_blk, Argon2Block& in_blk, Argon2Block& tmp_blk,
                              Argon2Scratch& scratch) noexcept {
        const bool data_indep = (pass == 0 && slice < 2);
        const bool xor_mode = (pass != 0);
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
        auto run_slice_body = [&]<bool XorMode>() noexcept {
            for (std::uint32_t index = start_idx; index < seg_len; ++index) {
                const std::uint32_t cur = slice * seg_len + index;
                const std::uint32_t prev = (cur == 0) ? (q - 1) : (cur - 1);

                std::uint64_t pseudo = 0;
                if (data_indep) {
                    const std::uint32_t pos_in_addr = index & 127u;
                    if (pos_in_addr == 0 || (index == start_idx && in_blk.v[6] == 0)) {
                        in_blk.v[6] = (index >> 7) + 1;
                        argon2_g_into<false>(tmp_blk, zero_blk, in_blk, scratch);
                        argon2_g_into<false>(addr_blk, zero_blk, tmp_blk, scratch);
                    }
                    pseudo = addr_blk.v[pos_in_addr];
                    // Lookahead DRAM prefetch: overlap next 1 KiB random reference fetch when working set > L1d!
                    if (do_prefetch && index + 1u < seg_len && pos_in_addr < 127u) {
                        std::uint32_t next_rl = 0, next_ri = 0;
                        compute_ref(pass, slice, lane, index + 1u, addr_blk.v[pos_in_addr + 1u], next_rl, next_ri);
                        prefetch_block_read(blk_at(next_rl, next_ri));
                    }
                } else {
                    pseudo = blk_at(lane, prev).v[0];
                }

                std::uint32_t ref_lane = 0, ref_idx = 0;
                compute_ref(pass, slice, lane, index, pseudo, ref_lane, ref_idx);
                if (do_prefetch && !data_indep) {
                    prefetch_block_read(blk_at(ref_lane, ref_idx));
                    if constexpr (XorMode) {
                        if (index + 1u < seg_len) {
                            prefetch_block_read(blk_at(lane, cur + 1u));
                        }
                    }
                }
                argon2_g_into<XorMode>(blk_at(lane, cur), blk_at(lane, prev), blk_at(ref_lane, ref_idx), scratch);
            }
        };
        if (xor_mode) run_slice_body.template operator()<true>();
        else run_slice_body.template operator()<false>();
    };

    const std::uint32_t hw_threads = std::max(1u, std::thread::hardware_concurrency());
    const std::uint32_t num_workers = (p > 1u && m_prime >= 256u) ? std::min(p, hw_threads) : 1u;
    if (num_workers <= 1u) {
        Argon2Block addr_blk, in_blk, tmp_blk;
        Argon2Scratch scratch;
        for (std::uint32_t pass = 0; pass < t; ++pass) {
            for (std::uint32_t slice = 0; slice < 4; ++slice) {
                for (std::uint32_t lane = 0; lane < p; ++lane) {
                    run_lane_slice(pass, slice, lane, addr_blk, in_blk, tmp_blk, scratch);
                }
            }
        }
        sec::secure_zero(&addr_blk, sizeof(addr_blk));
        sec::secure_zero(&in_blk, sizeof(in_blk));
        sec::secure_zero(&tmp_blk, sizeof(tmp_blk));
        sec::secure_zero(&scratch, sizeof(scratch));
    } else {
        std::barrier sync_point(static_cast<std::ptrdiff_t>(num_workers));
        auto worker_fn = [&](std::uint32_t tid) noexcept {
            Argon2Block addr_blk, in_blk, tmp_blk;
            Argon2Scratch scratch;
            for (std::uint32_t pass = 0; pass < t; ++pass) {
                for (std::uint32_t slice = 0; slice < 4; ++slice) {
                    for (std::uint32_t lane = tid; lane < p; lane += num_workers) {
                        run_lane_slice(pass, slice, lane, addr_blk, in_blk, tmp_blk, scratch);
                    }
                    sync_point.arrive_and_wait();
                }
            }
            sec::secure_zero(&addr_blk, sizeof(addr_blk));
            sec::secure_zero(&in_blk, sizeof(in_blk));
            sec::secure_zero(&tmp_blk, sizeof(tmp_blk));
            sec::secure_zero(&scratch, sizeof(scratch));
        };
        std::vector<std::thread> threads;
        threads.reserve(num_workers - 1u);
        for (std::uint32_t tid = 1; tid < num_workers; ++tid) {
            threads.emplace_back(worker_fn, tid);
        }
        worker_fn(0u);
        for (auto& th : threads) th.join();
    }

    Argon2Block final_blk = blk_at(0, q - 1);
    for (std::uint32_t lane = 1; lane < p; ++lane) {
        const auto& lb = blk_at(lane, q - 1);
        for (int w = 0; w < 128; ++w) final_blk.v[w] ^= lb.v[w];
    }
    std::vector<std::uint8_t> tag(tag_len);
    if constexpr (std::endian::native == std::endian::little) {
        argon2_h_prime_into(tag.data(), tag_len,
            std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(final_blk.v.data()), 1024));
    } else {
        std::uint8_t final_bytes[1024];
        for (int w = 0; w < 128; ++w) write_le64(final_bytes + w * 8, final_blk.v[w]);
        argon2_h_prime_into(tag.data(), tag_len, final_bytes);
        sec::secure_zero(final_bytes, sizeof(final_bytes));
    }
    sec::secure_zero(mem, static_cast<std::size_t>(m_prime) * sizeof(Argon2Block));
    if (slab.cap <= kMaxTlsBlocks && (!tl_slab.slab.ptr || slab.cap >= tl_slab.slab.cap)) {
        tl_slab.slab = std::move(slab);
    } else {
        s_slab_pool.release(std::move(slab));
    }
    sec::secure_zero(h0, sizeof(h0));
    sec::secure_zero(init_in, sizeof(init_in));
    sec::secure_zero(&final_blk, sizeof(final_blk));
    return tag;
}


} // namespace fsus::v1_crypto
