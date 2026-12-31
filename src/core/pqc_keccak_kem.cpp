module;

#if defined(__aarch64__) || defined(__ARM_NEON)
#include <arm_neon.h>
#endif
#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#endif
#if defined(__aarch64__) && defined(__APPLE__)
#include <sys/sysctl.h>
#elif defined(__aarch64__) && defined(__linux__)
#include <sys/auxv.h>
#endif

module fsus.pqc;

import std;
import fsus.types;
import fsus.secure_mem;
import fsus.drbg;

#if defined(__aarch64__)
extern "C" void fsus_keccak_f1600_arm64(std::uint64_t state[25]) noexcept;
extern "C" void fsus_keccak_f1600_x2_arm64(std::uint64_t state_x2[50]) noexcept;
extern "C" void fsus_keccak_absorb_blocks_arm64(
    std::uint64_t state[25], const std::uint8_t* data, std::size_t nblocks, std::size_t rate_words) noexcept;
extern "C" void fsus_keccak_squeeze_blocks_arm64(
    std::uint64_t state[25], std::uint8_t* out, std::size_t nblocks, std::size_t rate_words, int permute_first) noexcept;
extern "C" void fsus_slh_f_x2_arm64(
    const std::uint8_t pk_seed[24], const std::uint8_t adrs0[32], const std::uint8_t adrs1[32],
    const std::uint8_t m0[24], const std::uint8_t m1[24],
    std::uint8_t out0[24], std::uint8_t out1[24]) noexcept;
extern "C" void fsus_slh_h_x2_arm64(
    const std::uint8_t pk_seed[24], const std::uint8_t adrs0[32], const std::uint8_t adrs1[32],
    const std::uint8_t l0[24], const std::uint8_t l1[24],
    const std::uint8_t r0[24], const std::uint8_t r1[24],
    std::uint8_t out0[24], std::uint8_t out1[24]) noexcept;
struct Shake128X3Args {
    const std::uint8_t* rho;
    std::uint8_t* out0;
    std::uint8_t* out1;
    std::uint8_t* out2;
    std::uint64_t* st2_out;
    std::uint64_t* st1_out;
    std::uint32_t ij0;
    std::uint32_t ij1;
    std::uint32_t ij2;
    std::uint32_t nblocks;
};
static_assert(sizeof(Shake128X3Args) == 64);
extern "C" void fsus_shake128_x3_nblocks_arm64(const void* args) noexcept;
extern "C" void fsus_shake128_x2_nblocks_arm64(
    const std::uint8_t rho[32], std::uint16_t ij0, std::uint16_t ij1,
    std::uint8_t* out0, std::uint8_t* out1, std::uint64_t state_out[50], std::uint32_t nblocks) noexcept;
extern "C" void fsus_shake128_x1_nblocks_arm64(
    const std::uint8_t rho[32], std::uint16_t ij,
    std::uint8_t* out, std::uint64_t state_out[25], std::uint32_t nblocks) noexcept;
extern "C" void fsus_shake256_x3_128_arm64(
    const std::uint8_t seed32[32], std::uint32_t n012_packed,
    std::uint8_t out0[128], std::uint8_t out1[128], std::uint8_t out2[128]) noexcept;
extern "C" void fsus_kem_decaps_hash_pair_arm64(
    const std::uint8_t ek[1184], const std::uint8_t z[32], const std::uint8_t ct[1088],
    std::uint8_t out_h_ek[32], std::uint8_t out_k_bar[32]) noexcept;
#endif
#if defined(__x86_64__)
extern "C" void fsus_keccak_f1600_x4_avx2(std::uint64_t state_x4[100]) noexcept;
extern "C" void fsus_keccak_f1600_x8_avx512(std::uint64_t state_x8[200]) noexcept;
extern "C" void fsus_keccak_f1600_x1_avx512(std::uint64_t state[25]) noexcept;
extern "C" void fsus_mlkem_ntt_avx2(std::int16_t a[256], const std::int16_t* zetas, const std::int16_t* zetas_qinv) noexcept;
extern "C" void fsus_mlkem_invntt_avx2(std::int16_t a[256], const std::int16_t* inv_zetas, const std::int16_t* inv_zetas_qinv) noexcept;
extern "C" void fsus_mlkem_basemul_acc_avx2(
    std::int16_t r[256], const std::int16_t a[256], const std::int16_t b[256],
    const std::int16_t* bm_zetas, const std::int16_t* bm_zetas_qinv, int acc) noexcept;
extern "C" void fsus_mlkem_polyvec_dot3_avx2(
    std::int16_t r[256], const std::int16_t a[3][256], const std::int16_t b[3][256],
    const std::int16_t* bm_zetas) noexcept;
extern "C" void fsus_mlkem_polyvec_dot3_x3_avx2(
    std::int16_t r[3][256], const std::int16_t a[3][3][256], const std::int16_t b[3][256],
    const std::int16_t* bm_zetas) noexcept;
#endif
#if defined(__aarch64__)
extern "C" void fsus_mlkem_ntt_arm64(std::int16_t a[256], const std::int16_t* zetas, const std::int16_t* zetas_qinv) noexcept;
extern "C" void fsus_mlkem_invntt_arm64(std::int16_t a[256], const std::int16_t* inv_zetas, const std::int16_t* inv_zetas_qinv) noexcept;
extern "C" void fsus_mlkem_basemul_acc_arm64(
    std::int16_t r[256], const std::int16_t a[256], const std::int16_t b[256],
    const std::int16_t* bm_zetas, const std::int16_t* bm_zetas_qinv, int acc) noexcept;
extern "C" void fsus_mlkem_polyvec_dot3_arm64(
    std::int16_t r[256], const std::int16_t a[3][256], const std::int16_t b[3][256],
    const std::int16_t* bm_zetas) noexcept;
extern "C" void fsus_mlkem_polyvec_dot3_x3_arm64(
    std::int16_t r[3][256], const std::int16_t a[3][3][256], const std::int16_t b[3][256],
    const std::int16_t* bm_zetas) noexcept;
#endif

namespace fsus::pqc {

// =============================================================================
// 1. FIPS 202: Keccak-f[1600], SHA3, SHAKE128/256 & 4-Way Batched XOF
// =============================================================================
namespace {

constexpr std::array<std::uint64_t, 24> kKeccakRc = {
    0x0000000000000001ULL, 0x0000000000008082ULL, 0x800000000000808aULL, 0x8000000080008000ULL,
    0x000000000000808bULL, 0x0000000080000001ULL, 0x8000000080008081ULL, 0x8000000000008009ULL,
    0x000000000000008aULL, 0x0000000000000088ULL, 0x0000000080008009ULL, 0x000000008000000aULL,
    0x000000008000808bULL, 0x800000000000008bULL, 0x8000000000008089ULL, 0x8000000000008003ULL,
    0x8000000000008002ULL, 0x8000000000000080ULL, 0x000000000000800aULL, 0x800000008000000aULL,
    0x8000000080008081ULL, 0x8000000000008080ULL, 0x0000000080000001ULL, 0x8000000080008008ULL,
};

// Fully unrolled 2-round register-resident Keccak-f[1600] (zero LUT loads, immediate rotations, BIC/ANDN chi).
[[gnu::always_inline]] inline void keccak_f1600_impl(std::uint64_t st[25]) noexcept {
    std::uint64_t a0  = st[0],  a1  = st[1],  a2  = st[2],  a3  = st[3],  a4  = st[4];
    std::uint64_t a5  = st[5],  a6  = st[6],  a7  = st[7],  a8  = st[8],  a9  = st[9];
    std::uint64_t a10 = st[10], a11 = st[11], a12 = st[12], a13 = st[13], a14 = st[14];
    std::uint64_t a15 = st[15], a16 = st[16], a17 = st[17], a18 = st[18], a19 = st[19];
    std::uint64_t a20 = st[20], a21 = st[21], a22 = st[22], a23 = st[23], a24 = st[24];
    std::uint64_t e0,  e1,  e2,  e3,  e4,  e5,  e6,  e7,  e8,  e9;
    std::uint64_t e10, e11, e12, e13, e14, e15, e16, e17, e18, e19;
    std::uint64_t e20, e21, e22, e23, e24;

    #define KECCAK_ROUND(s, o, rc)                                                                           \
        do {                                                                                                 \
            const std::uint64_t c0_ = s##0 ^ s##5 ^ s##10 ^ s##15 ^ s##20;                                   \
            const std::uint64_t c1_ = s##1 ^ s##6 ^ s##11 ^ s##16 ^ s##21;                                   \
            const std::uint64_t c2_ = s##2 ^ s##7 ^ s##12 ^ s##17 ^ s##22;                                   \
            const std::uint64_t c3_ = s##3 ^ s##8 ^ s##13 ^ s##18 ^ s##23;                                   \
            const std::uint64_t c4_ = s##4 ^ s##9 ^ s##14 ^ s##19 ^ s##24;                                   \
            const std::uint64_t d0_ = c4_ ^ std::rotl(c1_, 1);                                               \
            const std::uint64_t d1_ = c0_ ^ std::rotl(c2_, 1);                                               \
            const std::uint64_t d2_ = c1_ ^ std::rotl(c3_, 1);                                               \
            const std::uint64_t d3_ = c2_ ^ std::rotl(c4_, 1);                                               \
            const std::uint64_t d4_ = c3_ ^ std::rotl(c0_, 1);                                               \
            std::uint64_t b0_, b1_, b2_, b3_, b4_;                                                           \
            b0_ = s##0 ^ d0_;                                                                                \
            b1_ = std::rotl(s##6  ^ d1_, 44);                                                                \
            b2_ = std::rotl(s##12 ^ d2_, 43);                                                                \
            b3_ = std::rotl(s##18 ^ d3_, 21);                                                                \
            b4_ = std::rotl(s##24 ^ d4_, 14);                                                                \
            o##0 = b0_ ^ ((~b1_) & b2_) ^ (rc);                                                              \
            o##1 = b1_ ^ ((~b2_) & b3_);                                                                     \
            o##2 = b2_ ^ ((~b3_) & b4_);                                                                     \
            o##3 = b3_ ^ ((~b4_) & b0_);                                                                     \
            o##4 = b4_ ^ ((~b0_) & b1_);                                                                     \
            b0_ = std::rotl(s##3  ^ d3_, 28);                                                                \
            b1_ = std::rotl(s##9  ^ d4_, 20);                                                                \
            b2_ = std::rotl(s##10 ^ d0_, 3);                                                                 \
            b3_ = std::rotl(s##16 ^ d1_, 45);                                                                \
            b4_ = std::rotl(s##22 ^ d2_, 61);                                                                \
            o##5 = b0_ ^ ((~b1_) & b2_);                                                                     \
            o##6 = b1_ ^ ((~b2_) & b3_);                                                                     \
            o##7 = b2_ ^ ((~b3_) & b4_);                                                                     \
            o##8 = b3_ ^ ((~b4_) & b0_);                                                                     \
            o##9 = b4_ ^ ((~b0_) & b1_);                                                                     \
            b0_ = std::rotl(s##1  ^ d1_, 1);                                                                 \
            b1_ = std::rotl(s##7  ^ d2_, 6);                                                                 \
            b2_ = std::rotl(s##13 ^ d3_, 25);                                                                \
            b3_ = std::rotl(s##19 ^ d4_, 8);                                                                 \
            b4_ = std::rotl(s##20 ^ d0_, 18);                                                                \
            o##10 = b0_ ^ ((~b1_) & b2_);                                                                    \
            o##11 = b1_ ^ ((~b2_) & b3_);                                                                    \
            o##12 = b2_ ^ ((~b3_) & b4_);                                                                    \
            o##13 = b3_ ^ ((~b4_) & b0_);                                                                    \
            o##14 = b4_ ^ ((~b0_) & b1_);                                                                    \
            b0_ = std::rotl(s##4  ^ d4_, 27);                                                                \
            b1_ = std::rotl(s##5  ^ d0_, 36);                                                                \
            b2_ = std::rotl(s##11 ^ d1_, 10);                                                                \
            b3_ = std::rotl(s##17 ^ d2_, 15);                                                                \
            b4_ = std::rotl(s##23 ^ d3_, 56);                                                                \
            o##15 = b0_ ^ ((~b1_) & b2_);                                                                    \
            o##16 = b1_ ^ ((~b2_) & b3_);                                                                    \
            o##17 = b2_ ^ ((~b3_) & b4_);                                                                    \
            o##18 = b3_ ^ ((~b4_) & b0_);                                                                    \
            o##19 = b4_ ^ ((~b0_) & b1_);                                                                    \
            b0_ = std::rotl(s##2  ^ d2_, 62);                                                                \
            b1_ = std::rotl(s##8  ^ d3_, 55);                                                                \
            b2_ = std::rotl(s##14 ^ d4_, 39);                                                                \
            b3_ = std::rotl(s##15 ^ d0_, 41);                                                                \
            b4_ = std::rotl(s##21 ^ d1_, 2);                                                                 \
            o##20 = b0_ ^ ((~b1_) & b2_);                                                                    \
            o##21 = b1_ ^ ((~b2_) & b3_);                                                                    \
            o##22 = b2_ ^ ((~b3_) & b4_);                                                                    \
            o##23 = b3_ ^ ((~b4_) & b0_);                                                                    \
            o##24 = b4_ ^ ((~b0_) & b1_);                                                                    \
        } while (0)

    for (std::size_t r = 0; r < 24; r += 2) {
        KECCAK_ROUND(a, e, kKeccakRc[r]);
        KECCAK_ROUND(e, a, kKeccakRc[r + 1]);
    }
    #undef KECCAK_ROUND

    st[0]  = a0;  st[1]  = a1;  st[2]  = a2;  st[3]  = a3;  st[4]  = a4;
    st[5]  = a5;  st[6]  = a6;  st[7]  = a7;  st[8]  = a8;  st[9]  = a9;
    st[10] = a10; st[11] = a11; st[12] = a12; st[13] = a13; st[14] = a14;
    st[15] = a15; st[16] = a16; st[17] = a17; st[18] = a18; st[19] = a19;
    st[20] = a20; st[21] = a21; st[22] = a22; st[23] = a23; st[24] = a24;
}

[[maybe_unused]] [[gnu::noinline]] void keccak_f1600_scalar(std::uint64_t st[25]) noexcept {
    keccak_f1600_impl(st);
}

#if defined(__x86_64__) && (defined(__clang__) || defined(__GNUC__))
[[gnu::noinline]] __attribute__((target("bmi,bmi2")))
void keccak_f1600_bmi2(std::uint64_t st[25]) noexcept {
    keccak_f1600_impl(st);
}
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

#if defined(__x86_64__)
#if !defined(__AVX2__)
const bool kKemX86HasAvx2 = []() noexcept -> bool {
    __builtin_cpu_init();
    return __builtin_cpu_supports("avx2") != 0;
}();
#endif
[[nodiscard]] inline bool x86_has_avx2() noexcept {
#if defined(__AVX2__)
    return true;
#else
    return kKemX86HasAvx2;
#endif
}

#if !defined(__AVX512F__)
const bool kKemX86HasAvx512f = []() noexcept -> bool {
    __builtin_cpu_init();
    return __builtin_cpu_supports("avx512f") != 0;
}();
#endif
[[nodiscard]] inline bool x86_has_avx512f() noexcept {
#if defined(__AVX512F__)
    return true;
#else
    return kKemX86HasAvx512f;
#endif
}

#if !defined(__AVX512BW__)
const bool kKemX86HasAvx512bw = []() noexcept -> bool {
    __builtin_cpu_init();
    return __builtin_cpu_supports("avx512bw") != 0;
}();
#endif
[[nodiscard]] inline bool x86_has_avx512bw() noexcept {
#if defined(__AVX512BW__)
    return true;
#else
    return kKemX86HasAvx512bw;
#endif
}

#if !defined(__BMI__) || !defined(__BMI2__)
const bool kKemX86HasBmi12 = []() noexcept -> bool {
    __builtin_cpu_init();
    return __builtin_cpu_supports("bmi") != 0 && __builtin_cpu_supports("bmi2") != 0;
}();
#endif
[[nodiscard]] inline bool x86_has_bmi12() noexcept {
#if defined(__BMI__) && defined(__BMI2__)
    return true;
#else
    return kKemX86HasBmi12;
#endif
}
#endif

} // namespace

void keccak_f1600(std::uint64_t state[25]) noexcept {
#if defined(__aarch64__) && defined(__ARM_FEATURE_SHA3)
    fsus_keccak_f1600_arm64(state);
    return;
#elif defined(__aarch64__)
    if (arm64_has_sha3()) {
        fsus_keccak_f1600_arm64(state);
        return;
    }
#elif defined(__x86_64__)
    if (x86_has_avx512f()) {
        fsus_keccak_f1600_x1_avx512(state);
        return;
    }
#if defined(__clang__) || defined(__GNUC__)
    if (x86_has_bmi12()) [[likely]] {
        keccak_f1600_bmi2(state);
        return;
    }
#endif
#endif
    keccak_f1600_scalar(state);
}

void keccak_f1600_x4(std::uint64_t state_x4[100]) noexcept {
#if defined(__x86_64__)
    if (x86_has_avx512f()) {
        alignas(64) std::uint64_t st8[200]{};
        for (int i = 0; i < 25; ++i) {
            st8[8 * i + 0] = state_x4[4 * i + 0];
            st8[8 * i + 1] = state_x4[4 * i + 1];
            st8[8 * i + 2] = state_x4[4 * i + 2];
            st8[8 * i + 3] = state_x4[4 * i + 3];
        }
        fsus_keccak_f1600_x8_avx512(st8);
        for (int i = 0; i < 25; ++i) {
            state_x4[4 * i + 0] = st8[8 * i + 0];
            state_x4[4 * i + 1] = st8[8 * i + 1];
            state_x4[4 * i + 2] = st8[8 * i + 2];
            state_x4[4 * i + 3] = st8[8 * i + 3];
        }
        sec::secure_zero(st8, sizeof(st8));
        return;
    }
    if (x86_has_avx2()) [[likely]] {
        fsus_keccak_f1600_x4_avx2(state_x4);
        return;
    }
#elif defined(__aarch64__)
#if !defined(__ARM_FEATURE_SHA3)
    if (arm64_has_sha3())
#endif
    {
        alignas(64) std::uint64_t pair0[50];
        alignas(64) std::uint64_t pair1[50];
        for (int i = 0; i < 25; ++i) {
            pair0[2 * i + 0] = state_x4[4 * i + 0];
            pair0[2 * i + 1] = state_x4[4 * i + 1];
            pair1[2 * i + 0] = state_x4[4 * i + 2];
            pair1[2 * i + 1] = state_x4[4 * i + 3];
        }
        fsus_keccak_f1600_x2_arm64(pair0);
        fsus_keccak_f1600_x2_arm64(pair1);
        for (int i = 0; i < 25; ++i) {
            state_x4[4 * i + 0] = pair0[2 * i + 0];
            state_x4[4 * i + 1] = pair0[2 * i + 1];
            state_x4[4 * i + 2] = pair1[2 * i + 0];
            state_x4[4 * i + 3] = pair1[2 * i + 1];
        }
        sec::secure_zero(pair0, sizeof(pair0));
        sec::secure_zero(pair1, sizeof(pair1));
        return;
    }
#endif
    std::uint64_t lane[25];
    for (int w = 0; w < 4; ++w) {
        for (int i = 0; i < 25; ++i) lane[i] = state_x4[4 * i + w];
        keccak_f1600_scalar(lane);
        for (int i = 0; i < 25; ++i) state_x4[4 * i + w] = lane[i];
    }
    sec::secure_zero(lane, sizeof(lane));
}

KeccakSponge::KeccakSponge(std::size_t rate_bytes, std::uint8_t domain_sep) noexcept
    : rate_(rate_bytes), domain_sep_(domain_sep) {
    reset();
}

void KeccakSponge::reset() noexcept {
    std::memset(state_, 0, sizeof(state_));
    pos_ = 0;
    finalized_ = false;
}

void KeccakSponge::wipe() noexcept {
    sec::secure_zero(state_, sizeof(state_));
    pos_ = 0;
    finalized_ = false;
}

#if defined(__x86_64__) && (defined(__clang__) || defined(__GNUC__))
inline void keccak_xor_bytes_sse2(std::uint8_t* dst, const std::uint8_t* src, std::size_t n) noexcept {
    std::size_t i = 0;
    for (; i + 16 <= n; i += 16) {
        const __m128i a = _mm_loadu_si128(reinterpret_cast<const __m128i*>(dst + i));
        const __m128i b = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + i));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + i), _mm_xor_si128(a, b));
    }
    for (; i + 8 <= n; i += 8) {
        std::uint64_t x = 0, y = 0;
        std::memcpy(&x, dst + i, 8);
        std::memcpy(&y, src + i, 8);
        x ^= y;
        std::memcpy(dst + i, &x, 8);
    }
}

inline void keccak_copy_bytes_sse2(std::uint8_t* dst, const std::uint8_t* src, std::size_t n) noexcept {
    std::size_t i = 0;
    for (; i + 16 <= n; i += 16) {
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + i),
                         _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + i)));
    }
    if (i < n) std::memcpy(dst + i, src + i, n - i);
}

[[gnu::noinline]] __attribute__((target("avx2")))
void keccak_xor_bytes_avx2(std::uint8_t* dst, const std::uint8_t* src, std::size_t n) noexcept {
    std::size_t i = 0;
    for (; i + 32 <= n; i += 32) {
        const __m256i a = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(dst + i));
        const __m256i b = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src + i));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + i), _mm256_xor_si256(a, b));
    }
    if (i < n) keccak_xor_bytes_sse2(dst + i, src + i, n - i);
}

[[gnu::noinline]] __attribute__((target("avx2")))
void keccak_copy_bytes_avx2(std::uint8_t* dst, const std::uint8_t* src, std::size_t n) noexcept {
    std::size_t i = 0;
    for (; i + 32 <= n; i += 32) {
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + i),
                            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src + i)));
    }
    if (i < n) keccak_copy_bytes_sse2(dst + i, src + i, n - i);
}

__attribute__((target("avx2")))
void keccak_avx2_zeroupper() noexcept {
    _mm256_zeroupper();
}
#endif

void KeccakSponge::absorb(std::span<const std::uint8_t> data) noexcept {
    std::size_t off = 0;
    auto* sb = reinterpret_cast<std::uint8_t*>(state_);
    if (pos_ > 0 && off < data.size()) {
        const std::size_t take = std::min(rate_ - pos_, data.size());
        for (std::size_t i = 0; i < take; ++i) sb[pos_ + i] ^= data[i];
        pos_ += take;
        off += take;
        if (pos_ == rate_) {
            keccak_f1600(state_);
            pos_ = 0;
        }
    }
    const std::size_t rem_bytes = data.size() - off;
    if (pos_ == 0 && rem_bytes >= rate_) {
        const std::size_t nblocks = rem_bytes / rate_;
#if defined(__aarch64__)
        const std::size_t rate_words = rate_ / 8;
#if !defined(__ARM_FEATURE_SHA3)
        if (arm64_has_sha3() && (rate_words == 9 || rate_words == 13 || rate_words == 17 || rate_words == 21))
#else
        if (rate_words == 9 || rate_words == 13 || rate_words == 17 || rate_words == 21)
#endif
        {
            fsus_keccak_absorb_blocks_arm64(state_, data.data() + off, nblocks, rate_words);
            off += nblocks * rate_;
        } else
#endif
        {
#if defined(__x86_64__) && (defined(__clang__) || defined(__GNUC__))
            const bool avx2 = x86_has_avx2();
            for (std::size_t b = 0; b < nblocks; ++b) {
                if (avx2) {
                    keccak_xor_bytes_avx2(sb, data.data() + off, rate_);
                } else {
                    keccak_xor_bytes_sse2(sb, data.data() + off, rate_);
                }
                keccak_f1600(state_);
                off += rate_;
            }
            if (avx2) keccak_avx2_zeroupper();
#else
            const std::size_t rate_words = rate_ / 8;
            for (std::size_t b = 0; b < nblocks; ++b) {
                for (std::size_t w = 0; w < rate_words; ++w) {
                    state_[w] ^= read_u64_le(data.data() + off + w * 8);
                }
                keccak_f1600(state_);
                off += rate_;
            }
#endif
        }
    }
    if (off < data.size()) {
        const std::size_t tail = data.size() - off;
        for (std::size_t i = 0; i < tail; ++i) sb[pos_ + i] ^= data[off + i];
        pos_ += tail;
    }
}

void KeccakSponge::finalize_absorb() noexcept {
    if (finalized_) return;
    auto* sb = reinterpret_cast<std::uint8_t*>(state_);
    sb[pos_] ^= domain_sep_;
    sb[rate_ - 1] ^= 0x80u;
    keccak_f1600(state_);
    pos_ = 0;
    finalized_ = true;
}

void KeccakSponge::squeeze(std::span<std::uint8_t> out) noexcept {
    if (!finalized_) finalize_absorb();
    auto* sb = reinterpret_cast<const std::uint8_t*>(state_);
    std::size_t off = 0;
    if (pos_ > 0 && pos_ < rate_ && off < out.size()) {
        const std::size_t take = std::min(rate_ - pos_, out.size());
        std::memcpy(out.data(), sb + pos_, take);
        pos_ += take;
        off += take;
    }
#if defined(__aarch64__)
    const std::size_t rem_bytes = out.size() - off;
    if ((pos_ == 0 || pos_ == rate_) && rem_bytes >= rate_) {
        const std::size_t nblocks = rem_bytes / rate_;
        const std::size_t rate_words = rate_ / 8;
#if !defined(__ARM_FEATURE_SHA3)
        if (arm64_has_sha3() && nblocks >= 2 &&
            (rate_words == 9 || rate_words == 13 || rate_words == 17 || rate_words == 21))
#else
        if (nblocks >= 2 &&
            (rate_words == 9 || rate_words == 13 || rate_words == 17 || rate_words == 21))
#endif
        {
            fsus_keccak_squeeze_blocks_arm64(
                state_, out.data() + off, nblocks, rate_words, pos_ == rate_ ? 1 : 0);
            off += nblocks * rate_;
            pos_ = rate_;
        }
    }
#endif
#if defined(__x86_64__) && (defined(__clang__) || defined(__GNUC__))
    const bool avx2 = x86_has_avx2();
#endif
    while (off < out.size()) {
        if (pos_ == rate_) {
            keccak_f1600(state_);
            pos_ = 0;
        }
        const std::size_t take = std::min(rate_ - pos_, out.size() - off);
#if defined(__x86_64__) && (defined(__clang__) || defined(__GNUC__))
        if (take >= 16 && avx2) {
            keccak_copy_bytes_avx2(out.data() + off, sb + pos_, take);
        } else if (take >= 16) {
            keccak_copy_bytes_sse2(out.data() + off, sb + pos_, take);
        } else {
            std::memcpy(out.data() + off, sb + pos_, take);
        }
#else
        std::memcpy(out.data() + off, sb + pos_, take);
#endif
        pos_ += take;
        off += take;
    }
#if defined(__x86_64__) && (defined(__clang__) || defined(__GNUC__))
    if (avx2) keccak_avx2_zeroupper();
#endif
}

void KeccakSponge::squeeze_blocks(std::uint8_t* out, std::size_t nblocks) noexcept {
    if (!finalized_) finalize_absorb();
    if (nblocks == 0) return;
#if defined(__aarch64__)
    const std::size_t rate_words = rate_ / 8;
#if !defined(__ARM_FEATURE_SHA3)
    if (arm64_has_sha3() && (pos_ == 0 || pos_ == rate_) &&
        (rate_words == 9 || rate_words == 13 || rate_words == 17 || rate_words == 21))
#else
    if ((pos_ == 0 || pos_ == rate_) &&
        (rate_words == 9 || rate_words == 13 || rate_words == 17 || rate_words == 21))
#endif
    {
        fsus_keccak_squeeze_blocks_arm64(state_, out, nblocks, rate_words, pos_ == rate_ ? 1 : 0);
        pos_ = rate_;
        return;
    }
#endif
#if defined(__x86_64__) && (defined(__clang__) || defined(__GNUC__))
    const bool avx2 = x86_has_avx2();
#endif
    for (std::size_t b = 0; b < nblocks; ++b) {
        if (pos_ == rate_) {
            keccak_f1600(state_);
            pos_ = 0;
        }
#if defined(__x86_64__) && (defined(__clang__) || defined(__GNUC__))
        if (avx2) {
            keccak_copy_bytes_avx2(out + b * rate_, reinterpret_cast<const std::uint8_t*>(state_), rate_);
        } else {
            keccak_copy_bytes_sse2(out + b * rate_, reinterpret_cast<const std::uint8_t*>(state_), rate_);
        }
#else
        std::memcpy(out + b * rate_, reinterpret_cast<const std::uint8_t*>(state_), rate_);
#endif
        pos_ = rate_;
    }
#if defined(__x86_64__) && (defined(__clang__) || defined(__GNUC__))
    if (avx2) keccak_avx2_zeroupper();
#endif
}

namespace {

// Zero-transpose native layout for Shake4x:
// - ARM64: two contiguous 2-way states [0..49] and [50..99] -> ZERO transpose, ZERO stack copy!
// - x86_64 / other: interleaved 4-way [4*word + k] for AVX2 fsus_keccak_f1600_x4_avx2.
[[nodiscard]] inline constexpr std::size_t shake4x_slot(std::size_t word, int k) noexcept {
#if defined(__aarch64__)
    return static_cast<std::size_t>(k >> 1) * 50u + word * 2u + static_cast<std::size_t>(k & 1);
#else
    return word * 4u + static_cast<std::size_t>(k);
#endif
}

inline void shake4x_permute_native(std::uint64_t state[100]) noexcept {
#if defined(__aarch64__)
#if !defined(__ARM_FEATURE_SHA3)
    if (arm64_has_sha3())
#endif
    {
        fsus_keccak_f1600_x2_arm64(state);
        fsus_keccak_f1600_x2_arm64(state + 50);
        return;
    }
#if !defined(__ARM_FEATURE_SHA3)
    std::uint64_t lane[25];
    for (int k = 0; k < 4; ++k) {
        for (std::size_t w = 0; w < 25; ++w) lane[w] = state[shake4x_slot(w, k)];
        keccak_f1600_scalar(lane);
        for (std::size_t w = 0; w < 25; ++w) state[shake4x_slot(w, k)] = lane[w];
    }
    sec::secure_zero(lane, sizeof(lane));
#endif
#else
    keccak_f1600_x4(state);
#endif
}

} // namespace

Shake4x::Shake4x(std::size_t rate_bytes) noexcept : rate_(rate_bytes) {
    std::memset(state_x4_, 0, sizeof(state_x4_));
}

void Shake4x::wipe() noexcept {
    sec::secure_zero(state_x4_, sizeof(state_x4_));
}

void Shake4x::absorb_once(
    std::span<const std::uint8_t> in0,
    std::span<const std::uint8_t> in1,
    std::span<const std::uint8_t> in2,
    std::span<const std::uint8_t> in3) noexcept {
    std::memset(state_x4_, 0, sizeof(state_x4_));
    const std::array<std::span<const std::uint8_t>, 4> ins = {in0, in1, in2, in3};
    const std::size_t words = rate_ / 8;

    if (in0.size() == in1.size() && in1.size() == in2.size() && in2.size() == in3.size()) [[likely]] {
        const std::size_t total_len = in0.size();
        std::size_t off = 0;
        while (off + rate_ <= total_len) {
            for (std::size_t w = 0; w < words; ++w) {
                for (int k = 0; k < 4; ++k) {
                    state_x4_[shake4x_slot(w, k)] ^= read_u64_le(ins[static_cast<std::size_t>(k)].data() + off + w * 8);
                }
            }
            shake4x_permute_native(state_x4_);
            off += rate_;
        }
        const std::size_t rem = total_len - off;
        const std::size_t full_w = rem >> 3;
        const std::size_t rem_b = rem & 7u;
        for (int k = 0; k < 4; ++k) {
            const std::uint8_t* p = ins[static_cast<std::size_t>(k)].data() + off;
            for (std::size_t w = 0; w < full_w; ++w) {
                state_x4_[shake4x_slot(w, k)] ^= read_u64_le(p + w * 8);
            }
            std::uint64_t tail_w = static_cast<std::uint64_t>(0x1Fu) << (rem_b * 8);
            for (std::size_t b = 0; b < rem_b; ++b) {
                tail_w |= static_cast<std::uint64_t>(p[full_w * 8 + b]) << (b * 8);
            }
            state_x4_[shake4x_slot(full_w, k)] ^= tail_w;
            state_x4_[shake4x_slot(words - 1, k)] ^= 0x8000000000000000ULL;
        }
        shake4x_permute_native(state_x4_);
        return;
    }

    for (int k = 0; k < 4; ++k) {
        std::uint64_t st[25]{};
        std::size_t off = 0;
        const auto s = ins[static_cast<std::size_t>(k)];
        while (off + rate_ <= s.size()) {
            for (std::size_t w = 0; w < words; ++w) st[w] ^= read_u64_le(s.data() + off + w * 8);
            keccak_f1600(st);
            off += rate_;
        }
        const std::size_t rem = s.size() - off;
        auto* sb = reinterpret_cast<std::uint8_t*>(st);
        for (std::size_t i = 0; i < rem; ++i) sb[i] ^= s[off + i];
        sb[rem] ^= 0x1Fu;
        sb[rate_ - 1] ^= 0x80u;
        keccak_f1600(st);
        for (std::size_t w = 0; w < 25; ++w) state_x4_[shake4x_slot(w, k)] = st[w];
        sec::secure_zero(st, sizeof(st));
    }
}

void Shake4x::squeeze_block(std::uint8_t* out0, std::uint8_t* out1, std::uint8_t* out2, std::uint8_t* out3) noexcept {
    const std::size_t words = rate_ / 8;
    if (out0) { for (std::size_t w = 0; w < words; ++w) write_u64_le(out0 + w * 8, state_x4_[shake4x_slot(w, 0)]); }
    if (out1) { for (std::size_t w = 0; w < words; ++w) write_u64_le(out1 + w * 8, state_x4_[shake4x_slot(w, 1)]); }
    if (out2) { for (std::size_t w = 0; w < words; ++w) write_u64_le(out2 + w * 8, state_x4_[shake4x_slot(w, 2)]); }
    if (out3) { for (std::size_t w = 0; w < words; ++w) write_u64_le(out3 + w * 8, state_x4_[shake4x_slot(w, 3)]); }
    shake4x_permute_native(state_x4_);
}

void Shake4x::squeeze_bytes(
    std::span<std::uint8_t> out0, std::span<std::uint8_t> out1,
    std::span<std::uint8_t> out2, std::span<std::uint8_t> out3) noexcept {
    const std::size_t n = out0.size();
    const std::array<std::uint8_t*, 4> outs = {out0.data(), out1.data(), out2.data(), out3.data()};
    std::size_t off = 0;
    while (off < n) {
        const std::size_t take = std::min(rate_, n - off);
        const std::size_t full_w = take >> 3;
        const std::size_t rem_b = take & 7u;
        for (int k = 0; k < 4; ++k) {
            std::uint8_t* dst = outs[static_cast<std::size_t>(k)] + off;
            for (std::size_t w = 0; w < full_w; ++w) {
                write_u64_le(dst + w * 8, state_x4_[shake4x_slot(w, k)]);
            }
            if (rem_b > 0) {
                const std::uint64_t tw = state_x4_[shake4x_slot(full_w, k)];
                for (std::size_t b = 0; b < rem_b; ++b) {
                    dst[full_w * 8 + b] = static_cast<std::uint8_t>(tw >> (b * 8));
                }
            }
        }
        off += take;
        if (off < n) shake4x_permute_native(state_x4_);
    }
}

void Shake4x::shake256_x4_80_24(
    const std::uint8_t pk_seed[24],
    const std::uint8_t* a0, const std::uint8_t* a1, const std::uint8_t* a2, const std::uint8_t* a3,
    const std::uint8_t* m0, const std::uint8_t* m1, const std::uint8_t* m2, const std::uint8_t* m3,
    std::uint8_t* out0, std::uint8_t* out1, std::uint8_t* out2, std::uint8_t* out3) noexcept {
#if defined(__aarch64__)
#if !defined(__ARM_FEATURE_SHA3)
    if (arm64_has_sha3())
#endif
    {
        fsus_slh_f_x2_arm64(pk_seed, a0, a1, m0, m1, out0, out1);
        fsus_slh_f_x2_arm64(pk_seed, a2, a3, m2, m3, out2, out3);
        return;
    }
#endif
    alignas(64) std::uint64_t st[100]{};
    const std::uint64_t p0 = read_u64_le(pk_seed + 0);
    const std::uint64_t p1 = read_u64_le(pk_seed + 8);
    const std::uint64_t p2 = read_u64_le(pk_seed + 16);
    const std::array<const std::uint8_t*, 4> as = {a0, a1, a2, a3};
    const std::array<const std::uint8_t*, 4> ms = {m0, m1, m2, m3};
    for (int k = 0; k < 4; ++k) {
        st[shake4x_slot(0, k)] = p0;
        st[shake4x_slot(1, k)] = p1;
        st[shake4x_slot(2, k)] = p2;
        const std::uint8_t* ap = as[static_cast<std::size_t>(k)];
        st[shake4x_slot(3, k)] = read_u64_le(ap + 0);
        st[shake4x_slot(4, k)] = read_u64_le(ap + 8);
        st[shake4x_slot(5, k)] = read_u64_le(ap + 16);
        st[shake4x_slot(6, k)] = read_u64_le(ap + 24);
        const std::uint8_t* mp = ms[static_cast<std::size_t>(k)];
        st[shake4x_slot(7, k)] = read_u64_le(mp + 0);
        st[shake4x_slot(8, k)] = read_u64_le(mp + 8);
        st[shake4x_slot(9, k)] = read_u64_le(mp + 16);
        st[shake4x_slot(10, k)] = 0x1FULL;
        st[shake4x_slot(16, k)] = 0x8000000000000000ULL;
    }
    shake4x_permute_native(st);
    const std::array<std::uint8_t*, 4> outs = {out0, out1, out2, out3};
    for (int k = 0; k < 4; ++k) {
        std::uint8_t* dp = outs[static_cast<std::size_t>(k)];
        write_u64_le(dp + 0,  st[shake4x_slot(0, k)]);
        write_u64_le(dp + 8,  st[shake4x_slot(1, k)]);
        write_u64_le(dp + 16, st[shake4x_slot(2, k)]);
    }
    sec::secure_zero(st, sizeof(st));
}

void Shake4x::shake256_x4_104_24(
    const std::uint8_t pk_seed[24],
    const std::uint8_t* a0, const std::uint8_t* a1, const std::uint8_t* a2, const std::uint8_t* a3,
    const std::uint8_t* l0, const std::uint8_t* l1, const std::uint8_t* l2, const std::uint8_t* l3,
    const std::uint8_t* r0, const std::uint8_t* r1, const std::uint8_t* r2, const std::uint8_t* r3,
    std::uint8_t* out0, std::uint8_t* out1, std::uint8_t* out2, std::uint8_t* out3) noexcept {
#if defined(__aarch64__)
#if !defined(__ARM_FEATURE_SHA3)
    if (arm64_has_sha3())
#endif
    {
        fsus_slh_h_x2_arm64(pk_seed, a0, a1, l0, l1, r0, r1, out0, out1);
        fsus_slh_h_x2_arm64(pk_seed, a2, a3, l2, l3, r2, r3, out2, out3);
        return;
    }
#endif
    alignas(64) std::uint64_t st[100]{};
    const std::uint64_t p0 = read_u64_le(pk_seed + 0);
    const std::uint64_t p1 = read_u64_le(pk_seed + 8);
    const std::uint64_t p2 = read_u64_le(pk_seed + 16);
    const std::array<const std::uint8_t*, 4> as = {a0, a1, a2, a3};
    const std::array<const std::uint8_t*, 4> ls = {l0, l1, l2, l3};
    const std::array<const std::uint8_t*, 4> rs = {r0, r1, r2, r3};
    for (int k = 0; k < 4; ++k) {
        st[shake4x_slot(0, k)] = p0;
        st[shake4x_slot(1, k)] = p1;
        st[shake4x_slot(2, k)] = p2;
        const std::uint8_t* ap = as[static_cast<std::size_t>(k)];
        st[shake4x_slot(3, k)] = read_u64_le(ap + 0);
        st[shake4x_slot(4, k)] = read_u64_le(ap + 8);
        st[shake4x_slot(5, k)] = read_u64_le(ap + 16);
        st[shake4x_slot(6, k)] = read_u64_le(ap + 24);
        const std::uint8_t* lp = ls[static_cast<std::size_t>(k)];
        st[shake4x_slot(7, k)] = read_u64_le(lp + 0);
        st[shake4x_slot(8, k)] = read_u64_le(lp + 8);
        st[shake4x_slot(9, k)] = read_u64_le(lp + 16);
        const std::uint8_t* rp = rs[static_cast<std::size_t>(k)];
        st[shake4x_slot(10, k)] = read_u64_le(rp + 0);
        st[shake4x_slot(11, k)] = read_u64_le(rp + 8);
        st[shake4x_slot(12, k)] = read_u64_le(rp + 16);
        st[shake4x_slot(13, k)] = 0x1FULL;
        st[shake4x_slot(16, k)] = 0x8000000000000000ULL;
    }
    shake4x_permute_native(st);
    const std::array<std::uint8_t*, 4> outs = {out0, out1, out2, out3};
    for (int k = 0; k < 4; ++k) {
        std::uint8_t* dp = outs[static_cast<std::size_t>(k)];
        write_u64_le(dp + 0,  st[shake4x_slot(0, k)]);
        write_u64_le(dp + 8,  st[shake4x_slot(1, k)]);
        write_u64_le(dp + 16, st[shake4x_slot(2, k)]);
    }
    sec::secure_zero(st, sizeof(st));
}

std::array<std::uint8_t, 32> sha3_256(std::span<const std::uint8_t> data) noexcept {
    KeccakSponge sp(136, 0x06u);
    sp.absorb(data);
    std::array<std::uint8_t, 32> out{};
    sp.squeeze(out);
    return out;
}

std::array<std::uint8_t, 48> sha3_384(std::span<const std::uint8_t> data) noexcept {
    KeccakSponge sp(104, 0x06u);
    sp.absorb(data);
    std::array<std::uint8_t, 48> out{};
    sp.squeeze(out);
    return out;
}

std::array<std::uint8_t, 64> sha3_512(std::span<const std::uint8_t> data) noexcept {
    KeccakSponge sp(72, 0x06u);
    sp.absorb(data);
    std::array<std::uint8_t, 64> out{};
    sp.squeeze(out);
    return out;
}

void shake128(std::span<const std::uint8_t> data, std::span<std::uint8_t> out) noexcept {
    KeccakSponge sp(168, 0x1Fu);
    sp.absorb(data);
    sp.squeeze(out);
}

#if defined(__x86_64__) && (defined(__clang__) || defined(__GNUC__))
void shake256_fixed_x86(
    const std::uint8_t* data, std::size_t data_len, std::uint8_t* out, std::size_t out_len) noexcept {
    alignas(64) std::uint64_t st[25]{};
    auto* sb = reinterpret_cast<std::uint8_t*>(st);
    const bool avx2 = x86_has_avx2();
    std::size_t off = 0;
    while (off + 136 <= data_len) {
        if (avx2) keccak_xor_bytes_avx2(sb, data + off, 136);
        else keccak_xor_bytes_sse2(sb, data + off, 136);
        keccak_f1600(st);
        off += 136;
    }
    const std::size_t tail = data_len - off;
    for (std::size_t i = 0; i < tail; ++i) sb[i] ^= data[off + i];
    sb[tail] ^= 0x1Fu;
    sb[135] ^= 0x80u;
    keccak_f1600(st);
    std::size_t produced = 0;
    while (produced < out_len) {
        const std::size_t take = std::min<std::size_t>(136, out_len - produced);
        if (take >= 16 && avx2) keccak_copy_bytes_avx2(out + produced, sb, take);
        else if (take >= 16) keccak_copy_bytes_sse2(out + produced, sb, take);
        else std::memcpy(out + produced, sb, take);
        produced += take;
        if (produced < out_len) keccak_f1600(st);
    }
    if (avx2) keccak_avx2_zeroupper();
    sec::secure_zero(st, sizeof(st));
}
#endif

void shake256(std::span<const std::uint8_t> data, std::span<std::uint8_t> out) noexcept {
#if defined(__x86_64__) && (defined(__clang__) || defined(__GNUC__))
    // ML-DSA-65 hot sizes: c_tilde, SampleInBall first block, ExpandMask remainder.
    if ((data.size() == 832 && out.size() == 48) ||
        (data.size() == 48 && out.size() == 136) ||
        (data.size() == 66 && out.size() == 640)) {
        shake256_fixed_x86(data.data(), data.size(), out.data(), out.size());
        return;
    }
#endif
    KeccakSponge sp(136, 0x1Fu);
    sp.absorb(data);
    sp.squeeze(out);
}

std::array<std::uint8_t, 48> shake256_384(std::span<const std::uint8_t> data) noexcept {
    std::array<std::uint8_t, 48> out{};
    shake256(data, out);
    return out;
}

// =============================================================================
// 2. FIPS 203: ML-KEM-768 (Zero-Allocation, Constant-Time, ASM-Accelerated)
// =============================================================================
namespace {

constexpr std::int16_t kKemQ = 3329;
constexpr std::int16_t kKemQInv = -3327;     // q * qinv = 1 mod 2^16
constexpr std::int16_t kKemMontF = 1441;     // 128^-1 * 2^32 mod 3329
constexpr std::int16_t kKemR2ModQ = 1353;    // 2^32 mod 3329
constexpr std::size_t  kKemK = 3;

consteval int bitrev7(int x) noexcept {
    int r = 0;
    for (int i = 0; i < 7; ++i) r = (r << 1) | ((x >> i) & 1);
    return r;
}

consteval std::int64_t powmod_const(std::int64_t a, int e, std::int64_t m) noexcept {
    std::int64_t r = 1;
    while (e > 0) {
        if (e & 1) r = (r * a) % m;
        a = (a * a) % m;
        e >>= 1;
    }
    return r;
}

struct KemTables {
    alignas(64) std::array<std::int16_t, 128> zetas{};
    alignas(64) std::array<std::int16_t, 128> zetas_qinv{};
    alignas(64) std::array<std::int16_t, 128> inv_zetas{};
    alignas(64) std::array<std::int16_t, 128> inv_zetas_qinv{};
    alignas(64) std::array<std::int16_t, 128> bm_zetas{};
    alignas(64) std::array<std::int16_t, 128> bm_zetas_qinv{};
};

consteval KemTables build_kem_tables() noexcept {
    KemTables t{};
    for (int i = 0; i < 128; ++i) {
        std::int64_t z = (powmod_const(17, bitrev7(i), 3329) * 65536LL) % 3329;
        if (z > 1664) z -= 3329;
        t.zetas[static_cast<std::size_t>(i)] = static_cast<std::int16_t>(z);
        t.zetas_qinv[static_cast<std::size_t>(i)] = static_cast<std::int16_t>(static_cast<std::int32_t>(z) * kKemQInv);
    }
    std::size_t idx = 0;
    for (int k = 127; k >= 1; --k) {
        t.inv_zetas[idx] = t.zetas[static_cast<std::size_t>(k)];
        t.inv_zetas_qinv[idx] = t.zetas_qinv[static_cast<std::size_t>(k)];
        ++idx;
    }
    t.inv_zetas[127] = kKemMontF;
    t.inv_zetas_qinv[127] = static_cast<std::int16_t>(static_cast<std::int32_t>(kKemMontF) * kKemQInv);
    // Fuse last-stage InvNTT (len=128) zeta[1] with final scale kKemMontF = 1441 (saves 128 Mont muls/InvNTT!)
    {
        const std::int32_t prod = static_cast<std::int32_t>(t.zetas[1]) * kKemMontF;
        const std::int16_t red_t = static_cast<std::int16_t>(static_cast<std::int16_t>(prod) * kKemQInv);
        std::int16_t f_z1 = static_cast<std::int16_t>((prod - static_cast<std::int32_t>(red_t) * kKemQ) >> 16);
        if (f_z1 > kKemQ / 2) f_z1 = static_cast<std::int16_t>(f_z1 - kKemQ);
        if (f_z1 < -kKemQ / 2) f_z1 = static_cast<std::int16_t>(f_z1 + kKemQ);
        t.inv_zetas[126] = f_z1;
        t.inv_zetas_qinv[126] = static_cast<std::int16_t>(static_cast<std::int32_t>(f_z1) * kKemQInv);
    }
    for (int i = 0; i < 64; ++i) {
        const auto z = t.zetas[static_cast<std::size_t>(64 + i)];
        const auto nz = static_cast<std::int16_t>(-z);
        t.bm_zetas[static_cast<std::size_t>(2 * i)] = z;
        t.bm_zetas[static_cast<std::size_t>(2 * i + 1)] = nz;
        t.bm_zetas_qinv[static_cast<std::size_t>(2 * i)] = t.zetas_qinv[static_cast<std::size_t>(64 + i)];
        t.bm_zetas_qinv[static_cast<std::size_t>(2 * i + 1)] = static_cast<std::int16_t>(static_cast<std::int32_t>(nz) * kKemQInv);
    }
    return t;
}

constexpr KemTables kKemTbl = build_kem_tables();

[[nodiscard]] inline std::int16_t kem_mont_reduce(std::int32_t a) noexcept {
    const std::int16_t t = static_cast<std::int16_t>(static_cast<std::int16_t>(a) * kKemQInv);
    return static_cast<std::int16_t>((a - static_cast<std::int32_t>(t) * kKemQ) >> 16);
}

[[maybe_unused]] [[nodiscard]] inline std::int16_t kem_fqmul(std::int16_t a, std::int16_t b) noexcept {
    return kem_mont_reduce(static_cast<std::int32_t>(a) * b);
}

#if defined(__x86_64__)
__attribute__((target("avx512f,avx512bw"), always_inline))
inline __m512i kem_fqmul512(__m512i a, __m512i b, __m512i bq, __m512i q) noexcept {
    const auto lo = _mm512_mullo_epi16(bq, a);
    const auto hi = _mm512_mulhi_epi16(b, a);
    return _mm512_sub_epi16(hi, _mm512_mulhi_epi16(q, lo));
}

__attribute__((target("avx512f,avx512bw")))
void kem_basemul_avx512bw(
    std::int16_t* r, const std::int16_t* a, const std::int16_t* b,
    const std::int16_t* zetas, const std::int16_t* zetas_qinv, int acc) noexcept {
    const auto q = _mm512_set1_epi16(kKemQ);
    const auto qinv = _mm512_set1_epi16(kKemQInv);
    alignas(64) static constexpr auto even_idx = [] {
        std::array<std::uint16_t, 32> idx{};
        for (int i = 0; i < 32; ++i) idx[static_cast<std::size_t>(i)] = static_cast<std::uint16_t>(2 * i);
        return idx;
    }();
    alignas(64) static constexpr auto odd_idx = [] {
        std::array<std::uint16_t, 32> idx{};
        for (int i = 0; i < 32; ++i) idx[static_cast<std::size_t>(i)] = static_cast<std::uint16_t>(2 * i + 1);
        return idx;
    }();
    alignas(64) static constexpr auto zip_lo = [] {
        std::array<std::uint16_t, 32> idx{};
        for (int i = 0; i < 16; ++i) {
            idx[static_cast<std::size_t>(2 * i)] = static_cast<std::uint16_t>(i);
            idx[static_cast<std::size_t>(2 * i + 1)] = static_cast<std::uint16_t>(32 + i);
        }
        return idx;
    }();
    alignas(64) static constexpr auto zip_hi = [] {
        std::array<std::uint16_t, 32> idx{};
        for (int i = 0; i < 16; ++i) {
            idx[static_cast<std::size_t>(2 * i)] = static_cast<std::uint16_t>(16 + i);
            idx[static_cast<std::size_t>(2 * i + 1)] = static_cast<std::uint16_t>(48 + i);
        }
        return idx;
    }();
    const auto ie = _mm512_loadu_si512(even_idx.data());
    const auto io = _mm512_loadu_si512(odd_idx.data());
    const auto zl = _mm512_loadu_si512(zip_lo.data());
    const auto zh = _mm512_loadu_si512(zip_hi.data());
    for (int off = 0; off < 256; off += 64) {
        const auto a_lo = _mm512_loadu_si512(a + off);
        const auto a_hi = _mm512_loadu_si512(a + off + 32);
        const auto b_lo = _mm512_loadu_si512(b + off);
        const auto b_hi = _mm512_loadu_si512(b + off + 32);
        const auto a0 = _mm512_permutex2var_epi16(a_lo, ie, a_hi);
        const auto a1 = _mm512_permutex2var_epi16(a_lo, io, a_hi);
        const auto b0 = _mm512_permutex2var_epi16(b_lo, ie, b_hi);
        const auto b1 = _mm512_permutex2var_epi16(b_lo, io, b_hi);
        const auto zeta = _mm512_loadu_si512(zetas + off / 2);
        const auto zetaq = _mm512_loadu_si512(zetas_qinv + off / 2);
        const auto b0q = _mm512_mullo_epi16(qinv, b0);
        const auto b1q = _mm512_mullo_epi16(qinv, b1);
        auto t = kem_fqmul512(a1, b1, b1q, q);
        t = kem_fqmul512(t, zeta, zetaq, q);
        auto r0 = _mm512_add_epi16(t, kem_fqmul512(a0, b0, b0q, q));
        auto r1 = _mm512_add_epi16(kem_fqmul512(a0, b1, b1q, q), kem_fqmul512(a1, b0, b0q, q));
        auto out_lo = _mm512_permutex2var_epi16(r0, zl, r1);
        auto out_hi = _mm512_permutex2var_epi16(r0, zh, r1);
        if (acc != 0) {
            out_lo = _mm512_add_epi16(out_lo, _mm512_loadu_si512(r + off));
            out_hi = _mm512_add_epi16(out_hi, _mm512_loadu_si512(r + off + 32));
        }
        _mm512_storeu_si512(r + off, out_lo);
        _mm512_storeu_si512(r + off + 32, out_hi);
    }
    _mm256_zeroupper();
}

__attribute__((target("avx512f,avx512bw"), always_inline))
inline void kem_dot3_accum512(
    const std::int16_t* ap, __m512i b, __m512i bs, __m512i even, __m512i odd,
    __m512i& s0, __m512i& s1, __m512i& sx, bool first) noexcept {
    const auto av = _mm512_loadu_si512(ap);
    const auto p0 = _mm512_madd_epi16(b, _mm512_and_si512(av, even));
    const auto p1 = _mm512_madd_epi16(b, _mm512_and_si512(av, odd));
    const auto px = _mm512_madd_epi16(bs, av);
    if (first) {
        s0 = p0;
        s1 = p1;
        sx = px;
    } else {
        s0 = _mm512_add_epi32(s0, p0);
        s1 = _mm512_add_epi32(s1, p1);
        sx = _mm512_add_epi32(sx, px);
    }
}

__attribute__((target("avx512f,avx512bw"), always_inline))
inline void kem_dot3_chunk512(
    std::int16_t* r, const std::int16_t* a0, const std::int16_t* a1, const std::int16_t* a2,
    __m512i b0, __m512i b1, __m512i b2, __m512i b0s, __m512i b1s, __m512i b2s,
    __m512i zeta32, __m512i q, __m512i qinv, __m512i even, __m512i odd) noexcept {
    __m512i s0{}, s1{}, sx{};
    kem_dot3_accum512(a0, b0, b0s, even, odd, s0, s1, sx, true);
    kem_dot3_accum512(a1, b1, b1s, even, odd, s0, s1, sx, false);
    kem_dot3_accum512(a2, b2, b2s, even, odd, s0, s1, sx, false);

    auto t = _mm512_and_si512(_mm512_mullo_epi16(qinv, s1), even);
    s1 = _mm512_srli_epi32(_mm512_sub_epi32(s1, _mm512_madd_epi16(q, t)), 16);
    s0 = _mm512_add_epi32(s0, _mm512_madd_epi16(zeta32, s1));

    t = _mm512_and_si512(_mm512_mullo_epi16(qinv, s0), even);
    s0 = _mm512_srli_epi32(_mm512_sub_epi32(s0, _mm512_madd_epi16(q, t)), 16);
    t = _mm512_and_si512(_mm512_mullo_epi16(qinv, sx), even);
    sx = _mm512_sub_epi32(sx, _mm512_madd_epi16(q, t));
    _mm512_storeu_si512(r, _mm512_mask_blend_epi16(0xAAAAAAAA, s0, sx));
}

__attribute__((target("avx512f,avx512bw")))
void kem_dot3_avx512bw(
    std::int16_t* r, const std::int16_t* a, const std::int16_t* b, const std::int16_t* zetas) noexcept {
    const auto q = _mm512_set1_epi16(kKemQ);
    const auto qinv = _mm512_set1_epi16(kKemQInv);
    const auto even = _mm512_set1_epi32(0x0000FFFF);
    const auto odd = _mm512_set1_epi32(static_cast<int>(0xFFFF0000));
    alignas(64) static constexpr std::uint8_t kSwap[64] = {
        2, 3, 0, 1, 6, 7, 4, 5, 10, 11, 8, 9, 14, 15, 12, 13,
        2, 3, 0, 1, 6, 7, 4, 5, 10, 11, 8, 9, 14, 15, 12, 13,
        2, 3, 0, 1, 6, 7, 4, 5, 10, 11, 8, 9, 14, 15, 12, 13,
        2, 3, 0, 1, 6, 7, 4, 5, 10, 11, 8, 9, 14, 15, 12, 13};
    const auto swap = _mm512_loadu_si512(kSwap);
    for (int off = 0; off < 256; off += 32) {
        const auto b0 = _mm512_loadu_si512(b + off);
        const auto b1 = _mm512_loadu_si512(b + 256 + off);
        const auto b2 = _mm512_loadu_si512(b + 512 + off);
        const auto zeta32 = _mm512_cvtepu16_epi32(_mm256_loadu_si256(
            reinterpret_cast<const __m256i*>(zetas + off / 2)));
        kem_dot3_chunk512(
            r + off, a + off, a + 256 + off, a + 512 + off,
            b0, b1, b2,
            _mm512_shuffle_epi8(b0, swap), _mm512_shuffle_epi8(b1, swap), _mm512_shuffle_epi8(b2, swap),
            zeta32, q, qinv, even, odd);
    }
    _mm256_zeroupper();
}

__attribute__((target("avx512f,avx512bw")))
void kem_dot3_x3_avx512bw(
    std::int16_t* r, const std::int16_t* a, const std::int16_t* b, const std::int16_t* zetas) noexcept {
    const auto q = _mm512_set1_epi16(kKemQ);
    const auto qinv = _mm512_set1_epi16(kKemQInv);
    const auto even = _mm512_set1_epi32(0x0000FFFF);
    const auto odd = _mm512_set1_epi32(static_cast<int>(0xFFFF0000));
    alignas(64) static constexpr std::uint8_t kSwap[64] = {
        2, 3, 0, 1, 6, 7, 4, 5, 10, 11, 8, 9, 14, 15, 12, 13,
        2, 3, 0, 1, 6, 7, 4, 5, 10, 11, 8, 9, 14, 15, 12, 13,
        2, 3, 0, 1, 6, 7, 4, 5, 10, 11, 8, 9, 14, 15, 12, 13,
        2, 3, 0, 1, 6, 7, 4, 5, 10, 11, 8, 9, 14, 15, 12, 13};
    const auto swap = _mm512_loadu_si512(kSwap);
    for (int off = 0; off < 256; off += 32) {
        const auto b0 = _mm512_loadu_si512(b + off);
        const auto b1 = _mm512_loadu_si512(b + 256 + off);
        const auto b2 = _mm512_loadu_si512(b + 512 + off);
        const auto b0s = _mm512_shuffle_epi8(b0, swap);
        const auto b1s = _mm512_shuffle_epi8(b1, swap);
        const auto b2s = _mm512_shuffle_epi8(b2, swap);
        const auto zeta32 = _mm512_cvtepu16_epi32(_mm256_loadu_si256(
            reinterpret_cast<const __m256i*>(zetas + off / 2)));
        for (int row = 0; row < 3; ++row) {
            kem_dot3_chunk512(
                r + row * 256 + off,
                a + row * 768 + off,
                a + row * 768 + 256 + off,
                a + row * 768 + 512 + off,
                b0, b1, b2, b0s, b1s, b2s, zeta32, q, qinv, even, odd);
        }
    }
    _mm256_zeroupper();
}
#endif

[[nodiscard]] inline std::int16_t kem_barrett_reduce(std::int16_t a) noexcept {
    const std::int16_t t = static_cast<std::int16_t>((static_cast<std::int32_t>(20159) * a + (1 << 25)) >> 26);
    return static_cast<std::int16_t>(a - t * kKemQ);
}

// Constant-time canonical reduction into [0, 3328] from any int16_t in [-3328, 6657]
[[maybe_unused]] [[nodiscard]] inline std::uint16_t kem_canon(std::int16_t a) noexcept {
    std::int32_t r = kem_barrett_reduce(a);
    r += (r >> 31) & kKemQ;
    r -= kKemQ;
    r += (r >> 31) & kKemQ;
    return static_cast<std::uint16_t>(r);
}

struct alignas(64) KemPoly {
    std::int16_t c[256]{};
};
static_assert(sizeof(KemPoly) == 512, "KemPoly must be tightly packed 512 bytes for dot3 ASM");

void kem_polyvec_dot3(KemPoly& r, const KemPoly a[3], const KemPoly b[3]) noexcept {
#if defined(__aarch64__)
    fsus_mlkem_polyvec_dot3_arm64(
        r.c,
        reinterpret_cast<const std::int16_t(*)[256]>(a),
        reinterpret_cast<const std::int16_t(*)[256]>(b),
        kKemTbl.bm_zetas.data());
#else
#if defined(__x86_64__)
    if (x86_has_avx512f() && x86_has_avx512bw()) {
        kem_dot3_avx512bw(
            r.c,
            reinterpret_cast<const std::int16_t*>(a),
            reinterpret_cast<const std::int16_t*>(b),
            kKemTbl.bm_zetas.data());
        return;
    }
    if (x86_has_avx2()) [[likely]] {
        fsus_mlkem_polyvec_dot3_avx2(
            r.c,
            reinterpret_cast<const std::int16_t(*)[256]>(a),
            reinterpret_cast<const std::int16_t(*)[256]>(b),
            kKemTbl.bm_zetas.data());
        return;
    }
#endif
    for (int i = 0; i < 128; ++i) {
        std::int32_t s0 = 0, s1 = 0, sx = 0;
        for (int k = 0; k < 3; ++k) {
            const std::int32_t a0 = a[k].c[2 * i + 0];
            const std::int32_t a1 = a[k].c[2 * i + 1];
            const std::int32_t b0 = b[k].c[2 * i + 0];
            const std::int32_t b1 = b[k].c[2 * i + 1];
            s0 += a0 * b0;
            s1 += a1 * b1;
            sx += a0 * b1 + a1 * b0;
        }
        const std::int16_t t1 = kem_mont_reduce(s1);
        r.c[2 * i + 0] = kem_mont_reduce(s0 + static_cast<std::int32_t>(t1) * kKemTbl.bm_zetas[static_cast<std::size_t>(i)]);
        r.c[2 * i + 1] = kem_mont_reduce(sx);
    }
#endif
}

void kem_polyvec_dot3_x3(KemPoly r[3], const KemPoly a[3][3], const KemPoly b[3]) noexcept {
#if defined(__aarch64__)
    fsus_mlkem_polyvec_dot3_x3_arm64(
        reinterpret_cast<std::int16_t(*)[256]>(r),
        reinterpret_cast<const std::int16_t(*)[3][256]>(a),
        reinterpret_cast<const std::int16_t(*)[256]>(b),
        kKemTbl.bm_zetas.data());
#else
#if defined(__x86_64__)
    if (x86_has_avx512f() && x86_has_avx512bw()) {
        kem_dot3_x3_avx512bw(
            reinterpret_cast<std::int16_t*>(r),
            reinterpret_cast<const std::int16_t*>(a),
            reinterpret_cast<const std::int16_t*>(b),
            kKemTbl.bm_zetas.data());
        return;
    }
    if (x86_has_avx2()) [[likely]] {
        fsus_mlkem_polyvec_dot3_x3_avx2(
            reinterpret_cast<std::int16_t(*)[256]>(r),
            reinterpret_cast<const std::int16_t(*)[3][256]>(a),
            reinterpret_cast<const std::int16_t(*)[256]>(b),
            kKemTbl.bm_zetas.data());
        return;
    }
#endif
    for (std::size_t row = 0; row < 3; ++row) {
        kem_polyvec_dot3(r[row], a[row], b);
    }
#endif
}

#if defined(__x86_64__)
inline bool kem_has_ifma() noexcept {
    return __builtin_cpu_supports("avx512f") && __builtin_cpu_supports("avx512bw")
        && __builtin_cpu_supports("avx512ifma");
}

// The outer butterflies share one twiddle across 128 coefficients. Bias
// the signed low Montgomery word by 2^15 in bits 36..51. IFMA ignores bits
// above bit 51, so the carry out of the biased word is discarded for free.
template<std::int16_t Z, std::int16_t ZInv>
__attribute__((target("avx512f,avx512bw,avx512ifma"), always_inline))
inline __m128i kem_outer_mul(__m128i input) noexcept {
    const auto x = _mm512_cvtepi16_epi64(input);
    const auto factor = _mm512_set1_epi64(std::uint64_t{static_cast<std::uint16_t>(ZInv)} << 36);
    const auto t = _mm512_madd52lo_epu64(_mm512_set1_epi64(1LL << 51), x, factor);
    const auto correction = _mm512_madd52hi_epu64(_mm512_setzero_si512(), t, _mm512_set1_epi64(kKemQ));
    const auto product = _mm512_madd52lo_epu64(_mm512_set1_epi64(kKemQ << 15), x, _mm512_set1_epi64(Z));
    return _mm512_cvtepi64_epi16(_mm512_sub_epi64(_mm512_srli_epi64(product, 16), correction));
}

template<int Len, bool Inverse>
__attribute__((target("avx512f,avx512bw,avx512ifma"), always_inline))
inline void kem_stage(__m512i (&rows)[8]) noexcept {
    // A short layer consumes the preceding packed butterflies directly.
    // Restore natural order only on the last short layer.
    static constexpr auto indices = [] {
        std::array<std::array<std::uint16_t, 32>, 4> idx{};
        for (int j = 0; j < 32; ++j) {
            constexpr int prev = Inverse ? Len / 2 : Len * 2;
            const auto packed = [](int x) {
                if constexpr (prev < 2 || prev >= 32) return x;
                else return (x / prev % 2) * 32 + x / (2 * prev) * prev + x % prev;
            };
            const int x = j / Len * 2 * Len + j % Len;
            idx[0][j] = packed(x);
            idx[1][j] = packed(x + Len);
            idx[2][j] = (j / Len % 2) * 32 + j / (2 * Len) * Len + j % Len;
            idx[3][j] = idx[2][j] + 16;
        }
        return idx;
    }();
    static constexpr auto factors = [] {
        std::array<std::array<std::int16_t, 128>, 2> t{};
        for (int i = 0; i < 128; ++i) {
            const int k = (Inverse ? 128 - 256 / Len : 128 / Len) + i / Len;
            t[0][i] = Inverse ? kKemTbl.inv_zetas[k] : kKemTbl.zetas[k];
            t[1][i] = Inverse ? kKemTbl.inv_zetas_qinv[k] : kKemTbl.zetas_qinv[k];
        }
        return t;
    }();
    #pragma clang loop unroll(full)
    for (int i = 0; i < 4; ++i) {
        constexpr int step = Len >= 32 ? Len / 32 : 1;
        auto& lo = rows[i / step * 2 * step + i % step];
        auto& hi = rows[i / step * 2 * step + i % step + step];
        auto a = lo, b = hi;
        if constexpr (Len < 32) {
            a = _mm512_permutex2var_epi16(lo, _mm512_loadu_si512(indices[0].data()), hi);
            b = _mm512_permutex2var_epi16(lo, _mm512_loadu_si512(indices[1].data()), hi);
        }
        const auto q = _mm512_set1_epi16(kKemQ);
        const auto x = Inverse ? _mm512_sub_epi16(b, a) : b;
        const auto t = _mm512_mullo_epi16(x, _mm512_loadu_si512(factors[1].data() + 32 * i));
        const auto m = _mm512_sub_epi16(_mm512_mulhi_epi16(x, _mm512_loadu_si512(factors[0].data() + 32 * i)),
                                        _mm512_mulhi_epi16(q, t));
        if constexpr (Inverse) {
            a = _mm512_add_epi16(a, b);
            b = m;
        } else {
            b = _mm512_sub_epi16(a, m);
            a = _mm512_add_epi16(a, m);
        }
        // Match the AVX2 representative used between layers.
        if constexpr (Inverse || Len == 2) {
            const auto v = _mm512_set1_epi16(20159);
            a = _mm512_sub_epi16(a, _mm512_mullo_epi16(q, _mm512_srai_epi16(_mm512_mulhi_epi16(a, v), 10)));
            if constexpr (!Inverse)
                b = _mm512_sub_epi16(b, _mm512_mullo_epi16(q, _mm512_srai_epi16(_mm512_mulhi_epi16(b, v), 10)));
        }
        if constexpr (Len == (Inverse ? 16 : 2)) {
            lo = _mm512_permutex2var_epi16(a, _mm512_loadu_si512(indices[2].data()), b);
            hi = _mm512_permutex2var_epi16(a, _mm512_loadu_si512(indices[3].data()), b);
        } else {
            lo = a;
            hi = b;
        }
    }
}

template<bool Inverse>
__attribute__((target("avx512f,avx512bw,avx512ifma")))
void kem_ntt_ifma(std::int16_t* p) noexcept {
    __m512i rows[8];
    if constexpr (!Inverse) {
        for (int i = 0; i < 128; i += 8) {
            const auto a = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i));
            const auto b = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i + 128));
            const auto m = kem_outer_mul<kKemTbl.zetas[1], kKemTbl.zetas_qinv[1]>(b);
            _mm_storeu_si128(reinterpret_cast<__m128i*>(p + i), _mm_add_epi16(a, m));
            _mm_storeu_si128(reinterpret_cast<__m128i*>(p + i + 128), _mm_sub_epi16(a, m));
        }
    }
    for (int i = 0; i < 8; ++i) rows[i] = _mm512_loadu_si512(p + 32 * i);
    if constexpr (Inverse) {
        kem_stage<2, true>(rows);
        kem_stage<4, true>(rows);
        kem_stage<8, true>(rows);
        kem_stage<16, true>(rows);
        kem_stage<32, true>(rows);
        kem_stage<64, true>(rows);
    } else {
        kem_stage<64, false>(rows);
        kem_stage<32, false>(rows);
        kem_stage<16, false>(rows);
        kem_stage<8, false>(rows);
        kem_stage<4, false>(rows);
        kem_stage<2, false>(rows);
    }
    for (int i = 0; i < 8; ++i) _mm512_storeu_si512(p + 32 * i, rows[i]);
    if constexpr (Inverse) {
        for (int i = 0; i < 128; i += 8) {
            const auto a = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i));
            const auto b = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i + 128));
            const auto u = kem_outer_mul<kKemTbl.inv_zetas[127], kKemTbl.inv_zetas_qinv[127]>(_mm_add_epi16(a, b));
            const auto v = kem_outer_mul<kKemTbl.inv_zetas[126], kKemTbl.inv_zetas_qinv[126]>(_mm_sub_epi16(b, a));
            _mm_storeu_si128(reinterpret_cast<__m128i*>(p + i), u);
            _mm_storeu_si128(reinterpret_cast<__m128i*>(p + i + 128), v);
        }
    }
}
#endif

void kem_poly_ntt(KemPoly& p) noexcept {
#if defined(__aarch64__)
    fsus_mlkem_ntt_arm64(p.c, kKemTbl.zetas.data(), kKemTbl.zetas_qinv.data());
#else
#if defined(__x86_64__)
    if (kem_has_ifma()) return kem_ntt_ifma<false>(p.c);
    if (x86_has_avx2()) [[likely]] {
        fsus_mlkem_ntt_avx2(p.c, kKemTbl.zetas.data(), kKemTbl.zetas_qinv.data());
        return;
    }
#endif
    std::size_t k = 1;
    for (std::size_t len = 128; len >= 2; len >>= 1) {
        for (std::size_t start = 0; start < 256; start += 2 * len) {
            const std::int16_t z = kKemTbl.zetas[k++];
            for (std::size_t j = start; j < start + len; ++j) {
                const std::int16_t t = kem_fqmul(z, p.c[j + len]);
                p.c[j + len] = static_cast<std::int16_t>(p.c[j] - t);
                p.c[j] = static_cast<std::int16_t>(p.c[j] + t);
            }
        }
    }
    for (int i = 0; i < 256; ++i) p.c[i] = kem_barrett_reduce(p.c[i]);
#endif
}

void kem_poly_invntt(KemPoly& p) noexcept {
#if defined(__aarch64__)
    fsus_mlkem_invntt_arm64(p.c, kKemTbl.inv_zetas.data(), kKemTbl.inv_zetas_qinv.data());
#else
#if defined(__x86_64__)
    if (kem_has_ifma()) return kem_ntt_ifma<true>(p.c);
    if (x86_has_avx2()) [[likely]] {
        fsus_mlkem_invntt_avx2(p.c, kKemTbl.inv_zetas.data(), kKemTbl.inv_zetas_qinv.data());
        return;
    }
#endif
    std::size_t k = 127;
    for (std::size_t len = 2; len <= 128; len <<= 1) {
        for (std::size_t start = 0; start < 256; start += 2 * len) {
            const std::int16_t z = kKemTbl.zetas[k--];
            for (std::size_t j = start; j < start + len; ++j) {
                const std::int16_t t = p.c[j];
                p.c[j] = kem_barrett_reduce(static_cast<std::int16_t>(t + p.c[j + len]));
                p.c[j + len] = kem_fqmul(z, static_cast<std::int16_t>(p.c[j + len] - t));
            }
        }
    }
    for (int i = 0; i < 256; ++i) p.c[i] = kem_fqmul(p.c[i], kKemMontF);
#endif
}

[[maybe_unused]] void kem_poly_basemul_acc(KemPoly& r, const KemPoly& a, const KemPoly& b, bool acc) noexcept {
#if defined(__aarch64__)
    fsus_mlkem_basemul_acc_arm64(r.c, a.c, b.c, kKemTbl.bm_zetas.data(), kKemTbl.bm_zetas_qinv.data(), acc ? 1 : 0);
#else
#if defined(__x86_64__)
    if (x86_has_avx512f() && x86_has_avx512bw()) {
        kem_basemul_avx512bw(r.c, a.c, b.c, kKemTbl.bm_zetas.data(), kKemTbl.bm_zetas_qinv.data(), acc ? 1 : 0);
        return;
    }
    if (x86_has_avx2()) [[likely]] {
        fsus_mlkem_basemul_acc_avx2(r.c, a.c, b.c, kKemTbl.bm_zetas.data(), kKemTbl.bm_zetas_qinv.data(), acc ? 1 : 0);
        return;
    }
#endif
    for (std::size_t i = 0; i < 128; ++i) {
        const std::int16_t a0 = a.c[2 * i], a1 = a.c[2 * i + 1];
        const std::int16_t b0 = b.c[2 * i], b1 = b.c[2 * i + 1];
        const std::int16_t z = kKemTbl.bm_zetas[i];
        const std::int16_t r0 = static_cast<std::int16_t>(kem_fqmul(kem_fqmul(a1, b1), z) + kem_fqmul(a0, b0));
        const std::int16_t r1 = static_cast<std::int16_t>(kem_fqmul(a0, b1) + kem_fqmul(a1, b0));
        if (acc) {
            r.c[2 * i] = static_cast<std::int16_t>(r.c[2 * i] + r0);
            r.c[2 * i + 1] = static_cast<std::int16_t>(r.c[2 * i + 1] + r1);
        } else {
            r.c[2 * i] = r0;
            r.c[2 * i + 1] = r1;
        }
    }
#endif
}

#if defined(__x86_64__) || defined(_M_X64)
[[gnu::target("avx2")]] void kem_poly_to_mont_avx2(KemPoly& p) noexcept {
    const __m256i vq = _mm256_set1_epi16(kKemQ);
    const __m256i vr2 = _mm256_set1_epi16(kKemR2ModQ);
    const __m256i vr2q = _mm256_set1_epi16(static_cast<std::int16_t>(static_cast<std::int32_t>(kKemR2ModQ) * kKemQInv));
    for (int i = 0; i < 256; i += 16) {
        const __m256i a = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p.c + i));
        const __m256i t = _mm256_mullo_epi16(a, vr2q);
        const __m256i hi = _mm256_mulhi_epi16(a, vr2);
        const __m256i qhi = _mm256_mulhi_epi16(t, vq);
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(p.c + i), _mm256_sub_epi16(hi, qhi));
    }
}

[[gnu::target("avx2")]] void kem_poly_reduce_avx2(KemPoly& p) noexcept {
    const __m256i vq = _mm256_set1_epi16(kKemQ);
    const __m256i vv = _mm256_set1_epi16(20159);
    const __m256i vr = _mm256_set1_epi16(1 << 9);
    for (int i = 0; i < 256; i += 16) {
        const __m256i a = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p.c + i));
        __m256i t = _mm256_mulhi_epi16(a, vv);
        t = _mm256_srai_epi16(_mm256_add_epi16(t, vr), 10);
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(p.c + i), _mm256_sub_epi16(a, _mm256_mullo_epi16(t, vq)));
    }
}

[[gnu::target("avx2")]] void kem_poly_add_avx2(KemPoly& r, const KemPoly& a, const KemPoly& b) noexcept {
    for (int i = 0; i < 256; i += 16) {
        _mm256_storeu_si256(
            reinterpret_cast<__m256i*>(r.c + i),
            _mm256_add_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(a.c + i)),
                             _mm256_loadu_si256(reinterpret_cast<const __m256i*>(b.c + i))));
    }
}

[[gnu::target("avx2")]] void kem_poly_sub_avx2(KemPoly& r, const KemPoly& a, const KemPoly& b) noexcept {
    for (int i = 0; i < 256; i += 16) {
        _mm256_storeu_si256(
            reinterpret_cast<__m256i*>(r.c + i),
            _mm256_sub_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(a.c + i)),
                             _mm256_loadu_si256(reinterpret_cast<const __m256i*>(b.c + i))));
    }
}

[[gnu::target("avx512f,avx512bw")]] void kem_poly_to_mont_avx512(KemPoly& p) noexcept {
    const __m512i vq = _mm512_set1_epi16(kKemQ);
    const __m512i vr2 = _mm512_set1_epi16(kKemR2ModQ);
    const __m512i vr2q = _mm512_set1_epi16(static_cast<std::int16_t>(static_cast<std::int32_t>(kKemR2ModQ) * kKemQInv));
    for (int i = 0; i < 256; i += 32) {
        const __m512i a = _mm512_loadu_si512(p.c + i);
        const __m512i t = _mm512_mullo_epi16(a, vr2q);
        const __m512i hi = _mm512_mulhi_epi16(a, vr2);
        const __m512i qhi = _mm512_mulhi_epi16(t, vq);
        _mm512_storeu_si512(p.c + i, _mm512_sub_epi16(hi, qhi));
    }
    _mm256_zeroupper();
}

[[gnu::target("avx512f,avx512bw")]] void kem_poly_reduce_avx512(KemPoly& p) noexcept {
    const __m512i vq = _mm512_set1_epi16(kKemQ);
    const __m512i vv = _mm512_set1_epi16(20159);
    const __m512i vr = _mm512_set1_epi16(1 << 9);
    for (int i = 0; i < 256; i += 32) {
        const __m512i a = _mm512_loadu_si512(p.c + i);
        __m512i t = _mm512_mulhi_epi16(a, vv);
        t = _mm512_srai_epi16(_mm512_add_epi16(t, vr), 10);
        _mm512_storeu_si512(p.c + i, _mm512_sub_epi16(a, _mm512_mullo_epi16(t, vq)));
    }
    _mm256_zeroupper();
}

[[gnu::target("avx512f,avx512bw")]] void kem_poly_add_avx512(KemPoly& r, const KemPoly& a, const KemPoly& b) noexcept {
    for (int i = 0; i < 256; i += 32) {
        _mm512_storeu_si512(r.c + i, _mm512_add_epi16(_mm512_loadu_si512(a.c + i), _mm512_loadu_si512(b.c + i)));
    }
    _mm256_zeroupper();
}

[[gnu::target("avx512f,avx512bw")]] void kem_poly_sub_avx512(KemPoly& r, const KemPoly& a, const KemPoly& b) noexcept {
    for (int i = 0; i < 256; i += 32) {
        _mm512_storeu_si512(r.c + i, _mm512_sub_epi16(_mm512_loadu_si512(a.c + i), _mm512_loadu_si512(b.c + i)));
    }
    _mm256_zeroupper();
}
#endif

void kem_poly_to_mont(KemPoly& p) noexcept {
#if defined(__aarch64__) || defined(__ARM_NEON)
    const int16x8_t vq = vdupq_n_s16(kKemQ);
    const int16x8_t vr2 = vdupq_n_s16(kKemR2ModQ);
    const int16x8_t vr2q = vdupq_n_s16(static_cast<std::int16_t>(static_cast<std::int32_t>(kKemR2ModQ) * kKemQInv));
    for (int i = 0; i < 256; i += 8) {
        const int16x8_t a = vld1q_s16(p.c + i);
        const int16x8_t t = vmulq_s16(a, vr2q);
        const int16x8_t hi = vqdmulhq_s16(a, vr2);
        const int16x8_t qhi = vqdmulhq_s16(t, vq);
        vst1q_s16(p.c + i, vhsubq_s16(hi, qhi));
    }
#else
#if defined(__x86_64__) || defined(_M_X64)
    if (x86_has_avx512f() && x86_has_avx512bw()) {
        kem_poly_to_mont_avx512(p);
        return;
    }
    if (x86_has_avx2()) [[likely]] {
        kem_poly_to_mont_avx2(p);
        return;
    }
#endif
    for (int i = 0; i < 256; ++i) p.c[i] = kem_fqmul(p.c[i], kKemR2ModQ);
#endif
}

[[maybe_unused]] void kem_poly_reduce(KemPoly& p) noexcept {
#if defined(__aarch64__) || defined(__ARM_NEON)
    const int16x8_t vq = vdupq_n_s16(kKemQ);
    const int16x8_t vv = vdupq_n_s16(20159);
    for (int i = 0; i < 256; i += 8) {
        const int16x8_t a = vld1q_s16(p.c + i);
        const int16x8_t t = vrshrq_n_s16(vqdmulhq_s16(a, vv), 11);
        vst1q_s16(p.c + i, vmlsq_s16(a, t, vq));
    }
#else
#if defined(__x86_64__) || defined(_M_X64)
    if (x86_has_avx512f() && x86_has_avx512bw()) {
        kem_poly_reduce_avx512(p);
        return;
    }
    if (x86_has_avx2()) [[likely]] {
        kem_poly_reduce_avx2(p);
        return;
    }
#endif
    for (int i = 0; i < 256; ++i) p.c[i] = kem_barrett_reduce(p.c[i]);
#endif
}

void kem_poly_add(KemPoly& r, const KemPoly& a, const KemPoly& b) noexcept {
#if defined(__aarch64__) || defined(__ARM_NEON)
    for (int i = 0; i < 256; i += 8) {
        vst1q_s16(r.c + i, vaddq_s16(vld1q_s16(a.c + i), vld1q_s16(b.c + i)));
    }
#else
#if defined(__x86_64__) || defined(_M_X64)
    if (x86_has_avx512f() && x86_has_avx512bw()) {
        kem_poly_add_avx512(r, a, b);
        return;
    }
    if (x86_has_avx2()) [[likely]] {
        kem_poly_add_avx2(r, a, b);
        return;
    }
#endif
    for (int i = 0; i < 256; ++i) r.c[i] = static_cast<std::int16_t>(a.c[i] + b.c[i]);
#endif
}

void kem_poly_sub(KemPoly& r, const KemPoly& a, const KemPoly& b) noexcept {
#if defined(__aarch64__) || defined(__ARM_NEON)
    for (int i = 0; i < 256; i += 8) {
        vst1q_s16(r.c + i, vsubq_s16(vld1q_s16(a.c + i), vld1q_s16(b.c + i)));
    }
#else
#if defined(__x86_64__) || defined(_M_X64)
    if (x86_has_avx512f() && x86_has_avx512bw()) {
        kem_poly_sub_avx512(r, a, b);
        return;
    }
    if (x86_has_avx2()) [[likely]] {
        kem_poly_sub_avx2(r, a, b);
        return;
    }
#endif
    for (int i = 0; i < 256; ++i) r.c[i] = static_cast<std::int16_t>(a.c[i] - b.c[i]);
#endif
}

#if defined(__aarch64__) || defined(__x86_64__) || defined(_M_X64)
struct KemRejTable {
    alignas(64) std::array<std::array<std::uint8_t, 16>, 256> shuf{};
    alignas(64) std::array<std::uint8_t, 256> cnt{};
};

consteval KemRejTable build_kem_rej_table() noexcept {
    KemRejTable t{};
    for (std::size_t m = 0; m < 256; ++m) {
        std::size_t out_pos = 0;
        for (std::size_t k = 0; k < 8; ++k) {
            if ((m >> k) & 1u) {
                t.shuf[m][out_pos * 2 + 0] = static_cast<std::uint8_t>(k * 2);
                t.shuf[m][out_pos * 2 + 1] = static_cast<std::uint8_t>(k * 2 + 1);
                ++out_pos;
            }
        }
        t.cnt[m] = static_cast<std::uint8_t>(out_pos);
        for (std::size_t k = out_pos * 2; k < 16; ++k) t.shuf[m][k] = 255u;
    }
    return t;
}

constexpr KemRejTable kKemRejTbl = build_kem_rej_table();
#endif

#if defined(__x86_64__) || defined(_M_X64)
__attribute__((target("avx2"), always_inline))
inline void kem_rej_uniform_sample8_avx2(
    std::int16_t* dst, std::size_t& filled, const std::uint8_t* buf, std::size_t at,
    __m128i vunpack, __m128i vmask12, __m128i vq) noexcept {
    const __m128i raw = _mm_loadu_si128(reinterpret_cast<const __m128i*>(buf + at));
    const __m128i u = _mm_shuffle_epi8(raw, vunpack);
    const __m128i c = _mm_and_si128(_mm_blend_epi16(u, _mm_srli_epi16(u, 4), 0xAA), vmask12);
    const __m128i ok = _mm_cmpgt_epi16(vq, c);
    const std::uint8_t m = static_cast<std::uint8_t>(_mm_movemask_epi8(_mm_packs_epi16(ok, ok)) & 0xFF);
    const std::size_t cnt = kKemRejTbl.cnt[m];
    const __m128i compacted = _mm_shuffle_epi8(
        c, _mm_loadu_si128(reinterpret_cast<const __m128i*>(kKemRejTbl.shuf[m].data())));
    if (filled + 8 <= 256) [[likely]] {
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + filled), compacted);
        filled += cnt;
    } else {
        alignas(16) std::int16_t tmp[8];
        _mm_store_si128(reinterpret_cast<__m128i*>(tmp), compacted);
        const std::size_t take = std::min(cnt, 256 - filled);
        for (std::size_t k = 0; k < take; ++k) dst[filled + k] = tmp[k];
        filled += take;
    }
}

__attribute__((target("avx2"), noinline))
void kem_rej_uniform_avx2(
    std::int16_t* dst, std::size_t& filled,
    const std::uint8_t* buf, std::size_t buflen, std::size_t& pos) noexcept {
    const __m128i vunpack = _mm_setr_epi8(0, 1, 1, 2, 3, 4, 4, 5, 6, 7, 7, 8, 9, 10, 10, 11);
    const __m128i vmask12 = _mm_set1_epi16(0x0FFF);
    const __m128i vq = _mm_set1_epi16(kKemQ);
    while (filled < 256 && pos + 28 <= buflen) {
        kem_rej_uniform_sample8_avx2(dst, filled, buf, pos, vunpack, vmask12, vq);
        pos += 12;
        if (filled >= 256) break;
        kem_rej_uniform_sample8_avx2(dst, filled, buf, pos, vunpack, vmask12, vq);
        pos += 12;
    }
    while (filled < 256 && pos + 16 <= buflen) {
        kem_rej_uniform_sample8_avx2(dst, filled, buf, pos, vunpack, vmask12, vq);
        pos += 12;
    }
}

__attribute__((target("avx512f"), always_inline))
inline __m128i kem_rej_uniform_unpack8_avx512(
    const std::uint8_t* buf, std::size_t at, __m128i vunpack, __m128i vmask12) noexcept {
    const __m128i raw = _mm_loadu_si128(reinterpret_cast<const __m128i*>(buf + at));
    const __m128i u = _mm_shuffle_epi8(raw, vunpack);
    return _mm_and_si128(_mm_blend_epi16(u, _mm_srli_epi16(u, 4), 0xAA), vmask12);
}

__attribute__((target("avx512f"), always_inline))
inline void kem_rej_uniform_sample16_avx512(
    std::int16_t* dst, std::size_t& filled, const std::uint8_t* buf, std::size_t at,
    __m128i vunpack, __m128i vmask12, __m512i vq) noexcept {
    const __m128i c0 = kem_rej_uniform_unpack8_avx512(buf, at, vunpack, vmask12);
    const __m128i c1 = kem_rej_uniform_unpack8_avx512(buf, at + 12, vunpack, vmask12);
    const __m256i c16 = _mm256_inserti128_si256(_mm256_castsi128_si256(c0), c1, 1);
    const __m512i c32 = _mm512_cvtepi16_epi32(c16);
    const __mmask16 ok = _mm512_cmpgt_epi32_mask(vq, c32);
    const __m256i packed = _mm512_cvtepi32_epi16(_mm512_maskz_compress_epi32(ok, c32));
    const std::size_t cnt = static_cast<std::size_t>(std::popcount(static_cast<unsigned>(ok)));
    if (filled + 16 <= 256) [[likely]] {
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + filled), packed);
        filled += cnt;
    } else {
        alignas(32) std::int16_t tmp[16];
        _mm256_store_si256(reinterpret_cast<__m256i*>(tmp), packed);
        const std::size_t take = std::min(cnt, 256 - filled);
        for (std::size_t k = 0; k < take; ++k) dst[filled + k] = tmp[k];
        filled += take;
    }
}

__attribute__((target("avx512f"), noinline))
void kem_rej_uniform_avx512(
    std::int16_t* dst, std::size_t& filled,
    const std::uint8_t* buf, std::size_t buflen, std::size_t& pos) noexcept {
    const __m128i vunpack = _mm_setr_epi8(0, 1, 1, 2, 3, 4, 4, 5, 6, 7, 7, 8, 9, 10, 10, 11);
    const __m128i vmask12 = _mm_set1_epi16(0x0FFF);
    const __m512i vq = _mm512_set1_epi32(kKemQ);
    while (filled + 32 <= 256 && pos + 52 <= buflen) {
        kem_rej_uniform_sample16_avx512(dst, filled, buf, pos, vunpack, vmask12, vq);
        pos += 24;
        if (filled + 16 > 256) break;
        kem_rej_uniform_sample16_avx512(dst, filled, buf, pos, vunpack, vmask12, vq);
        pos += 24;
    }
    while (filled + 16 <= 256 && pos + 28 <= buflen) {
        kem_rej_uniform_sample16_avx512(dst, filled, buf, pos, vunpack, vmask12, vq);
        pos += 24;
    }
    const __m128i vq8 = _mm_set1_epi16(kKemQ);
    while (filled < 256 && pos + 16 <= buflen) {
        kem_rej_uniform_sample8_avx2(dst, filled, buf, pos, vunpack, vmask12, vq8);
        pos += 12;
    }
    _mm256_zeroupper();
}

__attribute__((target("avx2"), noinline))
void kem_cbd2_avx2(KemPoly& p, const std::uint8_t* buf) noexcept {
    const __m256i m55 = _mm256_set1_epi8(0x55);
    const __m256i m03 = _mm256_set1_epi8(0x03);
    for (std::size_t i = 0; i < 4; ++i) {
        const __m256i t = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(buf + i * 32));
        const __m256i d = _mm256_add_epi8(
            _mm256_and_si256(t, m55),
            _mm256_and_si256(_mm256_srli_epi16(t, 1), m55));
        const __m256i c0 = _mm256_sub_epi8(
            _mm256_and_si256(d, m03),
            _mm256_and_si256(_mm256_srli_epi16(d, 2), m03));
        const __m256i c1 = _mm256_sub_epi8(
            _mm256_and_si256(_mm256_srli_epi16(d, 4), m03),
            _mm256_and_si256(_mm256_srli_epi16(d, 6), m03));
        const __m256i lo8 = _mm256_unpacklo_epi8(c0, c1);
        const __m256i hi8 = _mm256_unpackhi_epi8(c0, c1);
        const __m128i lo0 = _mm256_castsi256_si128(lo8);
        const __m128i hi0 = _mm256_castsi256_si128(hi8);
        const __m128i lo1 = _mm256_extracti128_si256(lo8, 1);
        const __m128i hi1 = _mm256_extracti128_si256(hi8, 1);
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(p.c + i * 64 + 0),  _mm256_cvtepi8_epi16(lo0));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(p.c + i * 64 + 16), _mm256_cvtepi8_epi16(hi0));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(p.c + i * 64 + 32), _mm256_cvtepi8_epi16(lo1));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(p.c + i * 64 + 48), _mm256_cvtepi8_epi16(hi1));
    }
    _mm256_zeroupper();
}
#endif

// Rejection sampling from SHAKE128 blocks into NTT polynomial (FIPS 203 Alg 7 SampleNTT)
// ARM64 NEON / x86_64 AVX2 branchless 8-wide compaction eliminates ~18.7% branch mispredictions!
std::size_t kem_rej_uniform(std::int16_t* dst, std::size_t filled, const std::uint8_t* buf, std::size_t buflen) noexcept {
    std::size_t pos = 0;
#if defined(__aarch64__)
    static constexpr std::uint8_t kUnpackIdx[16] = {
        0, 1,  1, 2,  3, 4,  4, 5,  6, 7,  7, 8,  9, 10,  10, 11
    };
    static constexpr std::int16_t kShift[8] = {0, -4, 0, -4, 0, -4, 0, -4};
    static constexpr std::uint16_t kBitWeights[8] = {1, 2, 4, 8, 16, 32, 64, 128};
    const uint8x16_t vunpack = vld1q_u8(kUnpackIdx);
    const int16x8_t vshift = vld1q_s16(kShift);
    const uint16x8_t vmask12 = vdupq_n_u16(0x0FFFu);
    const uint16x8_t vq = vdupq_n_u16(static_cast<std::uint16_t>(kKemQ));
    const uint16x8_t vbits = vld1q_u16(kBitWeights);
    while (filled < 256 && pos + 16 <= buflen) {
        const uint8x16_t raw = vld1q_u8(buf + pos);
        const uint16x8_t c = vandq_u16(vshlq_u16(vreinterpretq_u16_u8(vqtbl1q_u8(raw, vunpack)), vshift), vmask12);
        const uint16x8_t ok = vcltq_u16(c, vq);
        const std::uint8_t m = static_cast<std::uint8_t>(vaddvq_u16(vandq_u16(ok, vbits)));
        const std::size_t cnt = kKemRejTbl.cnt[m];
        const uint8x16_t compacted = vqtbl1q_u8(vreinterpretq_u8_u16(c), vld1q_u8(kKemRejTbl.shuf[m].data()));
        if (filled + 8 <= 256) [[likely]] {
            vst1q_s16(dst + filled, vreinterpretq_s16_u8(compacted));
            filled += cnt;
        } else {
            alignas(16) std::int16_t tmp[8];
            vst1q_s16(tmp, vreinterpretq_s16_u8(compacted));
            const std::size_t take = std::min(cnt, 256 - filled);
            for (std::size_t k = 0; k < take; ++k) dst[filled + k] = tmp[k];
            filled += take;
        }
        pos += 12;
    }
#elif defined(__x86_64__) || defined(_M_X64)
    if (x86_has_avx512f()) {
        kem_rej_uniform_avx512(dst, filled, buf, buflen, pos);
    } else if (x86_has_avx2()) [[likely]] {
        kem_rej_uniform_avx2(dst, filled, buf, buflen, pos);
    }
#endif
    while (filled < 256 && pos + 3 <= buflen) {
        const std::uint16_t d1 = static_cast<std::uint16_t>(buf[pos]) | (static_cast<std::uint16_t>(buf[pos + 1] & 0x0Fu) << 8);
        const std::uint16_t d2 = static_cast<std::uint16_t>(buf[pos + 1] >> 4) | (static_cast<std::uint16_t>(buf[pos + 2]) << 4);
        pos += 3;
        if (d1 < static_cast<std::uint16_t>(kKemQ)) dst[filled++] = static_cast<std::int16_t>(d1);
        if (filled < 256 && d2 < static_cast<std::uint16_t>(kKemQ)) dst[filled++] = static_cast<std::int16_t>(d2);
    }
    return filled;
}

// Batched matrix A expansion (3x3 = 9 entries).
// On ARM64 FEAT_SHA3, expands all 9 entries in 3 exact hybrid 3-way register-resident 3-block SHAKE128 bursts
// (2 NEON FEAT_SHA3 + 1 Scalar GPR concurrent = 9 x3 perms vs 15 x2/x1 perms, zero wasted lanes!).
void kem_expand_matrix(std::span<const std::uint8_t, 32> rho, KemPoly A[3][3], bool transposed) noexcept {
#if defined(__aarch64__)
#if !defined(__ARM_FEATURE_SHA3)
    if (arm64_has_sha3())
#endif
    {
        auto expand_triple = [&](int i0, int j0, int i1, int j1, int i2, int j2) noexcept {
            auto pack_ij = [transposed](int i, int j) noexcept -> std::uint32_t {
                return transposed
                    ? static_cast<std::uint32_t>((i & 0xFF) | ((j & 0xFF) << 8))
                    : static_cast<std::uint32_t>((j & 0xFF) | ((i & 0xFF) << 8));
            };
            alignas(16) std::uint8_t b0[504], b1[504], b2[504];
            alignas(64) std::uint64_t st2[50], st1[25];
            const Shake128X3Args args{
                rho.data(), b0, b1, b2, st2, st1,
                pack_ij(i0, j0), pack_ij(i1, j1), pack_ij(i2, j2), 3u
            };
            fsus_shake128_x3_nblocks_arm64(&args);
            std::size_t c0 = kem_rej_uniform(A[i0][j0].c, 0, b0, 504);
            std::size_t c1 = kem_rej_uniform(A[i1][j1].c, 0, b1, 504);
            std::size_t c2 = kem_rej_uniform(A[i2][j2].c, 0, b2, 504);
            while (c0 < 256 || c1 < 256) [[unlikely]] {
                fsus_keccak_f1600_x2_arm64(st2);
                alignas(16) std::uint8_t e0[168], e1[168];
                for (std::size_t w = 0; w < 21; ++w) {
                    write_u64_le(e0 + w * 8, st2[2 * w + 0]);
                    write_u64_le(e1 + w * 8, st2[2 * w + 1]);
                }
                if (c0 < 256) c0 = kem_rej_uniform(A[i0][j0].c, c0, e0, 168);
                if (c1 < 256) c1 = kem_rej_uniform(A[i1][j1].c, c1, e1, 168);
            }
            while (c2 < 256) [[unlikely]] {
                fsus_keccak_f1600_arm64(st1);
                c2 = kem_rej_uniform(A[i2][j2].c, c2, reinterpret_cast<const std::uint8_t*>(st1), 168);
            }
        };
        expand_triple(0, 0, 0, 1, 0, 2);
        expand_triple(1, 0, 1, 1, 1, 2);
        expand_triple(2, 0, 2, 1, 2, 2);
        return;
    }
#elif defined(__x86_64__)
    if (x86_has_avx512f()) {
        // Wave 18C: Expand first 8 of 9 matrix entries in ONE 8-way AVX-512 Keccak burst!
        constexpr std::array<std::pair<int, int>, 8> kCoords8 = {{
            {0, 0}, {0, 1}, {0, 2}, {1, 0}, {1, 1}, {1, 2}, {2, 0}, {2, 1}
        }};
        alignas(64) std::uint64_t st[200]{};
        const std::uint64_t r0 = read_u64_le(rho.data() + 0);
        const std::uint64_t r1 = read_u64_le(rho.data() + 8);
        const std::uint64_t r2 = read_u64_le(rho.data() + 16);
        const std::uint64_t r3 = read_u64_le(rho.data() + 24);
        for (std::size_t k = 0; k < 8; ++k) {
            const std::uint64_t b32 = static_cast<std::uint64_t>(transposed ? kCoords8[k].first : kCoords8[k].second);
            const std::uint64_t b33 = static_cast<std::uint64_t>(transposed ? kCoords8[k].second : kCoords8[k].first);
            st[0 * 8 + k] = r0;
            st[1 * 8 + k] = r1;
            st[2 * 8 + k] = r2;
            st[3 * 8 + k] = r3;
            st[4 * 8 + k] = b32 | (b33 << 8) | (0x1FULL << 16);
            st[20 * 8 + k] = (0x80ULL << 56);
        }
        alignas(16) std::uint8_t blk[8][504];
        for (std::size_t b = 0; b < 3; ++b) {
            fsus_keccak_f1600_x8_avx512(st);
            for (std::size_t k = 0; k < 8; ++k) {
                for (std::size_t w = 0; w < 21; ++w) {
                    write_u64_le(blk[k] + b * 168 + w * 8, st[w * 8 + k]);
                }
            }
        }
        std::array<std::size_t, 8> ctr{};
        bool need_more = false;
        for (std::size_t k = 0; k < 8; ++k) {
            ctr[k] = kem_rej_uniform(A[kCoords8[k].first][kCoords8[k].second].c, 0, blk[k], 504);
            if (ctr[k] < 256) need_more = true;
        }
        while (need_more) [[unlikely]] {
            fsus_keccak_f1600_x8_avx512(st);
            need_more = false;
            for (std::size_t k = 0; k < 8; ++k) {
                if (ctr[k] < 256) {
                    alignas(16) std::uint8_t e[168];
                    for (std::size_t w = 0; w < 21; ++w) write_u64_le(e + w * 8, st[w * 8 + k]);
                    ctr[k] = kem_rej_uniform(A[kCoords8[k].first][kCoords8[k].second].c, ctr[k], e, 168);
                    if (ctr[k] < 256) need_more = true;
                }
            }
        }
        std::array<std::uint8_t, 34> s8{};
        std::memcpy(s8.data(), rho.data(), 32);
        s8[32] = 2u;
        s8[33] = 2u;
        KeccakSponge sp(168, 0x1Fu);
        sp.absorb(s8);
        std::size_t c8 = 0;
        alignas(16) std::uint8_t b8[168];
        while (c8 < 256) {
            sp.squeeze(b8);
            c8 = kem_rej_uniform(A[2][2].c, c8, b8, 168);
        }
        return;
    }
#endif
    auto expand_4 = [&](std::array<std::pair<int, int>, 4> coords) noexcept {
        std::array<std::array<std::uint8_t, 34>, 4> seeds{};
        for (std::size_t k = 0; k < 4; ++k) {
            std::memcpy(seeds[k].data(), rho.data(), 32);
            const int i = coords[k].first;
            const int j = coords[k].second;
            seeds[k][32] = static_cast<std::uint8_t>(transposed ? i : j);
            seeds[k][33] = static_cast<std::uint8_t>(transposed ? j : i);
        }
        Shake4x xof(168);
        xof.absorb_once(seeds[0], seeds[1], seeds[2], seeds[3]);
        std::array<std::size_t, 4> ctr{};
        alignas(8) std::uint8_t b0[168], b1[168], b2[168], b3[168];
        while (ctr[0] < 256 || ctr[1] < 256 || ctr[2] < 256 || ctr[3] < 256) {
            xof.squeeze_block(b0, b1, b2, b3);
            if (ctr[0] < 256) ctr[0] = kem_rej_uniform(A[coords[0].first][coords[0].second].c, ctr[0], b0, 168);
            if (ctr[1] < 256) ctr[1] = kem_rej_uniform(A[coords[1].first][coords[1].second].c, ctr[1], b1, 168);
            if (ctr[2] < 256) ctr[2] = kem_rej_uniform(A[coords[2].first][coords[2].second].c, ctr[2], b2, 168);
            if (ctr[3] < 256) ctr[3] = kem_rej_uniform(A[coords[3].first][coords[3].second].c, ctr[3], b3, 168);
        }
    };

    expand_4({{{0, 0}, {0, 1}, {0, 2}, {1, 0}}});
    expand_4({{{1, 1}, {1, 2}, {2, 0}, {2, 1}}});

    // Entry (2, 2)
    std::array<std::uint8_t, 34> s8{};
    std::memcpy(s8.data(), rho.data(), 32);
    s8[32] = 2u;
    s8[33] = 2u;
    KeccakSponge sp(168, 0x1Fu);
    sp.absorb(s8);
    std::size_t c8 = 0;
    alignas(8) std::uint8_t blk[168];
    while (c8 < 256) {
        sp.squeeze(blk);
        c8 = kem_rej_uniform(A[2][2].c, c8, blk, 168);
    }
}

// FIPS 203 Alg 8 SamplePolyCBD_2 (eta = 2: 128 bytes -> 256 coeffs in [-2, 2])
void kem_cbd2(KemPoly& p, std::span<const std::uint8_t, 128> buf) noexcept {
#if defined(__aarch64__) || defined(__ARM_NEON)
    const uint8x16_t m55 = vdupq_n_u8(0x55u);
    const uint8x16_t m03 = vdupq_n_u8(0x03u);
    for (std::size_t i = 0; i < 8; ++i) {
        const uint8x16_t t = vld1q_u8(buf.data() + i * 16);
        const uint8x16_t d = vaddq_u8(vandq_u8(t, m55), vandq_u8(vshrq_n_u8(t, 1), m55));
        const int8x16_t c0 = vsubq_s8(
            vreinterpretq_s8_u8(vandq_u8(d, m03)),
            vreinterpretq_s8_u8(vandq_u8(vshrq_n_u8(d, 2), m03)));
        const int8x16_t c1 = vsubq_s8(
            vreinterpretq_s8_u8(vandq_u8(vshrq_n_u8(d, 4), m03)),
            vreinterpretq_s8_u8(vshrq_n_u8(d, 6)));
        const int8x16_t lo8 = vzip1q_s8(c0, c1);
        const int8x16_t hi8 = vzip2q_s8(c0, c1);
        vst1q_s16(p.c + i * 32 + 0,  vmovl_s8(vget_low_s8(lo8)));
        vst1q_s16(p.c + i * 32 + 8,  vmovl_high_s8(lo8));
        vst1q_s16(p.c + i * 32 + 16, vmovl_s8(vget_low_s8(hi8)));
        vst1q_s16(p.c + i * 32 + 24, vmovl_high_s8(hi8));
    }
#else
#if defined(__x86_64__) || defined(_M_X64)
    if (x86_has_avx2()) [[likely]] {
        kem_cbd2_avx2(p, buf.data());
        return;
    }
#endif
    for (std::size_t i = 0; i < 32; ++i) {
        const std::uint32_t t = read_u32_le(buf.data() + 4 * i);
        std::uint32_t d = t & 0x55555555u;
        d += (t >> 1) & 0x55555555u;
        for (std::size_t j = 0; j < 8; ++j) {
            const std::int16_t a = static_cast<std::int16_t>((d >> (4 * j)) & 0x3u);
            const std::int16_t b = static_cast<std::int16_t>((d >> (4 * j + 2)) & 0x3u);
            p.c[8 * i + j] = static_cast<std::int16_t>(a - b);
        }
    }
#endif
}

void kem_sample_cbd2_x2(
    std::span<const std::uint8_t, 32> seed,
    std::uint8_t n0, std::uint8_t n1,
    KemPoly& p0, KemPoly& p1) noexcept;

void kem_sample_cbd2_x4(
    std::span<const std::uint8_t, 32> seed,
    std::uint8_t n0, std::uint8_t n1, std::uint8_t n2, std::uint8_t n3,
    KemPoly& p0, KemPoly& p1, KemPoly& p2, KemPoly& p3) noexcept {
#if defined(__aarch64__)
#if !defined(__ARM_FEATURE_SHA3)
    if (arm64_has_sha3())
#endif
    {
        kem_sample_cbd2_x2(seed, n0, n1, p0, p1);
        kem_sample_cbd2_x2(seed, n2, n3, p2, p3);
        return;
    }
#endif
    std::array<std::array<std::uint8_t, 33>, 4> in{};
    const std::array<std::uint8_t, 4> nonces = {n0, n1, n2, n3};
    for (std::size_t k = 0; k < 4; ++k) {
        std::memcpy(in[k].data(), seed.data(), 32);
        in[k][32] = nonces[k];
    }
    Shake4x xof(136);
    xof.absorb_once(in[0], in[1], in[2], in[3]);
    alignas(8) std::array<std::uint8_t, 128> b0{}, b1{}, b2{}, b3{};
    xof.squeeze_bytes(b0, b1, b2, b3);
    kem_cbd2(p0, b0);
    kem_cbd2(p1, b1);
    kem_cbd2(p2, b2);
    kem_cbd2(p3, b3);
    sec::secure_zero(in.data(), sizeof(in));
    sec::secure_zero(b0);
    sec::secure_zero(b1);
    sec::secure_zero(b2);
    sec::secure_zero(b3);
}

void kem_sample_cbd2_x2(
    std::span<const std::uint8_t, 32> seed,
    std::uint8_t n0, std::uint8_t n1,
    KemPoly& p0, KemPoly& p1) noexcept {
#if defined(__aarch64__)
#if !defined(__ARM_FEATURE_SHA3)
    if (arm64_has_sha3())
#endif
    {
        alignas(64) std::uint64_t st2[50]{};
        for (std::size_t w = 0; w < 4; ++w) {
            const std::uint64_t sw = read_u64_le(seed.data() + w * 8);
            st2[2 * w + 0] = sw;
            st2[2 * w + 1] = sw;
        }
        st2[2 * 4 + 0] = static_cast<std::uint64_t>(n0) | (static_cast<std::uint64_t>(0x1Fu) << 8);
        st2[2 * 4 + 1] = static_cast<std::uint64_t>(n1) | (static_cast<std::uint64_t>(0x1Fu) << 8);
        st2[2 * 16 + 0] = 0x8000000000000000ULL;
        st2[2 * 16 + 1] = 0x8000000000000000ULL;
        fsus_keccak_f1600_x2_arm64(st2);
        alignas(8) std::array<std::uint8_t, 128> b0{}, b1{};
        for (std::size_t w = 0; w < 16; ++w) {
            write_u64_le(b0.data() + w * 8, st2[2 * w + 0]);
            write_u64_le(b1.data() + w * 8, st2[2 * w + 1]);
        }
        kem_cbd2(p0, b0);
        kem_cbd2(p1, b1);
        sec::secure_zero(st2, sizeof(st2));
        sec::secure_zero(b0);
        sec::secure_zero(b1);
        return;
    }
#endif
    KemPoly d0, d1;
    kem_sample_cbd2_x4(seed, n0, n1, n0, n1, p0, p1, d0, d1);
    sec::secure_zero(&d0, sizeof(d0));
    sec::secure_zero(&d1, sizeof(d1));
}

[[maybe_unused]] void kem_sample_cbd2_x1(
    std::span<const std::uint8_t, 32> seed,
    std::uint8_t n0,
    KemPoly& p0) noexcept {
    alignas(64) std::uint64_t st1[25]{};
    for (std::size_t w = 0; w < 4; ++w) st1[w] = read_u64_le(seed.data() + w * 8);
    st1[4] = static_cast<std::uint64_t>(n0) | (static_cast<std::uint64_t>(0x1Fu) << 8);
    st1[16] = 0x8000000000000000ULL;
    keccak_f1600(st1);
    alignas(16) std::array<std::uint8_t, 128> b0{};
    for (std::size_t w = 0; w < 16; ++w) write_u64_le(b0.data() + w * 8, st1[w]);
    kem_cbd2(p0, b0);
    sec::secure_zero(st1, sizeof(st1));
    sec::secure_zero(b0);
}

void kem_sample_cbd2_x3(
    std::span<const std::uint8_t, 32> seed,
    std::uint8_t n0, std::uint8_t n1, std::uint8_t n2,
    KemPoly& p0, KemPoly& p1, KemPoly& p2) noexcept {
#if defined(__aarch64__)
#if !defined(__ARM_FEATURE_SHA3)
    if (arm64_has_sha3())
#endif
    {
        alignas(16) std::array<std::uint8_t, 128> b0{}, b1{}, b2{};
        const std::uint32_t packed = static_cast<std::uint32_t>(n0)
            | (static_cast<std::uint32_t>(n1) << 8)
            | (static_cast<std::uint32_t>(n2) << 16);
        fsus_shake256_x3_128_arm64(seed.data(), packed, b0.data(), b1.data(), b2.data());
        kem_cbd2(p0, b0);
        kem_cbd2(p1, b1);
        kem_cbd2(p2, b2);
        sec::secure_zero(b0);
        sec::secure_zero(b1);
        sec::secure_zero(b2);
        return;
    }
#endif
    KemPoly dummy;
    kem_sample_cbd2_x4(seed, n0, n1, n2, n2, p0, p1, p2, dummy);
    sec::secure_zero(&dummy, sizeof(dummy));
}

#if defined(__x86_64__)
void kem_sample_cbd2_n_avx512(
    std::span<const std::uint8_t, 32> seed,
    const std::uint8_t* nonces,
    KemPoly* const* out_polys,
    std::size_t count) noexcept {
    alignas(64) std::uint64_t st[200]{};
    const std::uint64_t s0 = read_u64_le(seed.data() + 0);
    const std::uint64_t s1 = read_u64_le(seed.data() + 8);
    const std::uint64_t s2 = read_u64_le(seed.data() + 16);
    const std::uint64_t s3 = read_u64_le(seed.data() + 24);
    for (std::size_t k = 0; k < count; ++k) {
        st[0 * 8 + k] = s0;
        st[1 * 8 + k] = s1;
        st[2 * 8 + k] = s2;
        st[3 * 8 + k] = s3;
        st[4 * 8 + k] = static_cast<std::uint64_t>(nonces[k]) | (0x1FULL << 8);
        st[16 * 8 + k] = 0x8000000000000000ULL;
    }
    fsus_keccak_f1600_x8_avx512(st);
    alignas(32) std::array<std::uint8_t, 128> buf{};
    for (std::size_t k = 0; k < count; ++k) {
        for (std::size_t w = 0; w < 16; ++w) write_u64_le(buf.data() + w * 8, st[w * 8 + k]);
        kem_cbd2(*out_polys[k], buf);
    }
    sec::secure_zero(st, sizeof(st));
    sec::secure_zero(buf);
}
#endif

#if defined(__aarch64__)
// Exact constant-time NEON canonicalization for ALL int16_t values into [0, 3328].
// Verified across all 65,536 int16_t inputs: r in [-1664, 1664], so a single sign-mask add maps to [0, 3328]!
[[nodiscard]] inline uint16x8_t kem_canon_neon(int16x8_t v) noexcept {
    const int16x8_t v20159 = vdupq_n_s16(20159);
    const int16x8_t vq = vdupq_n_s16(kKemQ);
    const int16x8_t t = vrshrq_n_s16(vqdmulhq_s16(v, v20159), 11);
    const int16x8_t r = vmlsq_s16(v, t, vq);
    return vreinterpretq_u16_s16(vaddq_s16(r, vandq_s16(vshrq_n_s16(r, 15), vq)));
}
#elif (defined(__x86_64__) || defined(_M_X64)) && defined(__SSSE3__)
// Exact constant-time SSE2/SSSE3 centered residue in [-1664, 1664] and canonicalization into [0, 3328].
// Exhaustively verified across all 65,536 int16_t inputs!
[[nodiscard]] inline __m128i kem_center_sse(__m128i v) noexcept {
    const __m128i v20159 = _mm_set1_epi16(20159);
    const __m128i v512 = _mm_set1_epi16(512);
    const __m128i vq = _mm_set1_epi16(kKemQ);
    const __m128i t = _mm_srai_epi16(_mm_add_epi16(_mm_mulhi_epi16(v, v20159), v512), 10);
    return _mm_sub_epi16(v, _mm_mullo_epi16(t, vq));
}

[[nodiscard]] inline __m128i kem_canon_sse(__m128i v) noexcept {
    const __m128i vq = _mm_set1_epi16(kKemQ);
    const __m128i r = kem_center_sse(v);
    return _mm_add_epi16(r, _mm_and_si128(_mm_srai_epi16(r, 15), vq));
}

#if !defined(__AVX2__)
__attribute__((target("avx2")))
#endif
inline __m256i kem_center_avx2(__m256i v) noexcept {
    const __m256i v20159 = _mm256_set1_epi16(20159);
    const __m256i v512 = _mm256_set1_epi16(512);
    const __m256i vq = _mm256_set1_epi16(kKemQ);
    const __m256i t = _mm256_srai_epi16(_mm256_add_epi16(_mm256_mulhi_epi16(v, v20159), v512), 10);
    return _mm256_sub_epi16(v, _mm256_mullo_epi16(t, vq));
}

#if !defined(__AVX2__)
__attribute__((target("avx2")))
#endif
inline __m256i kem_canon_avx2(__m256i v) noexcept {
    const __m256i vq = _mm256_set1_epi16(kKemQ);
    const __m256i r = kem_center_avx2(v);
    return _mm256_add_epi16(r, _mm256_and_si256(_mm256_srai_epi16(r, 15), vq));
}

#if !defined(__AVX2__)
__attribute__((target("avx2")))
#endif
inline void kem_store12_from_shuffle(__m128i bytes, std::uint8_t* out12) noexcept {
    const std::uint64_t lo8 = static_cast<std::uint64_t>(_mm_cvtsi128_si64(bytes));
    const std::uint32_t hi4 = static_cast<std::uint32_t>(_mm_cvtsi128_si32(_mm_srli_si128(bytes, 8)));
    std::memcpy(out12, &lo8, 8);
    std::memcpy(out12 + 8, &hi4, 4);
}

#if !defined(__AVX2__)
__attribute__((target("avx2")))
#endif
inline void kem_pack12_avx2_from_canon(__m256i u, std::uint8_t* out24) noexcept {
    const __m256i vpack = _mm256_broadcastsi128_si256(
        _mm_setr_epi8(0, 1, 2, 4, 5, 6, 8, 9, 10, 12, 13, 14, -1, -1, -1, -1));
    const __m256i m16 = _mm256_set1_epi32(0x0000FFFF);
    const __m256i p24 = _mm256_or_si256(_mm256_and_si256(u, m16),
                                        _mm256_slli_epi32(_mm256_srli_epi32(u, 16), 12));
    const __m256i bytes = _mm256_shuffle_epi8(p24, vpack);
    kem_store12_from_shuffle(_mm256_castsi256_si128(bytes), out24);
    kem_store12_from_shuffle(_mm256_extracti128_si256(bytes, 1), out24 + 12);
}

#if !defined(__AVX2__)
__attribute__((target("avx2")))
#endif
inline void kem_unpack12_avx2(std::int16_t* out16, const std::uint8_t* in24) noexcept {
    const __m256i vidx = _mm256_broadcastsi128_si256(
        _mm_setr_epi8(0, 1, 1, 2, 3, 4, 4, 5, 6, 7, 7, 8, 9, 10, 10, 11));
    const __m256i ev_mask = _mm256_set1_epi32(0x00000FFF);
    const __m256i od_mul = _mm256_broadcastsi128_si256(
        _mm_setr_epi16(0, 1 << 12, 0, 1 << 12, 0, 1 << 12, 0, 1 << 12));
    const __m128i lo_bytes = _mm_loadu_si128(reinterpret_cast<const __m128i*>(in24));
    const __m128i hi_bytes = _mm_loadu_si128(reinterpret_cast<const __m128i*>(in24 + 12));
    const __m256i raw = _mm256_shuffle_epi8(
        _mm256_inserti128_si256(_mm256_castsi128_si256(lo_bytes), hi_bytes, 1), vidx);
    const __m256i u = _mm256_or_si256(_mm256_and_si256(raw, ev_mask), _mm256_mulhi_epu16(raw, od_mul));
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(out16), u);
}

#if !defined(__AVX2__)
__attribute__((target("avx2")))
#endif
void kem_encode_12_avx2(std::uint8_t* out384, const KemPoly& p) noexcept {
    for (std::size_t i = 0; i < 16; ++i) {
        const __m256i u = kem_canon_avx2(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(p.c + 16 * i)));
        kem_pack12_avx2_from_canon(u, out384 + 24 * i);
    }
    _mm256_zeroupper();
}

#if !defined(__AVX2__)
__attribute__((target("avx2")))
#endif
void kem_decode_12_avx2(KemPoly& p, const std::uint8_t* in384) noexcept {
    for (std::size_t i = 0; i < 15; ++i) {
        kem_unpack12_avx2(p.c + 16 * i, in384 + 24 * i);
    }
    alignas(16) std::uint8_t tail[32]{};
    std::memcpy(tail, in384 + 360, 24);
    kem_unpack12_avx2(p.c + 240, tail);
    _mm256_zeroupper();
}

#if !defined(__AVX2__)
__attribute__((target("avx2")))
#endif
inline void kem_store5_u10(__m128i p40, std::uint8_t* out5) noexcept {
    const std::uint64_t w = static_cast<std::uint64_t>(_mm_cvtsi128_si64(p40));
    const std::uint32_t lo4 = static_cast<std::uint32_t>(w);
    std::memcpy(out5, &lo4, 4);
    out5[4] = static_cast<std::uint8_t>(w >> 32);
}

#if !defined(__AVX2__)
__attribute__((target("avx2")))
#endif
inline void kem_pack8_u10_avx2(__m256i n, std::uint8_t* out_lo5, std::uint8_t* out_hi5) noexcept {
    const __m256i vmul = _mm256_set1_epi32(1290168);
    const __m256i v03ff64 = _mm256_set_epi32(0, 0x03FF, 0, 0x03FF, 0, 0x03FF, 0, 0x03FF);
    const __m256i ev = _mm256_and_si256(_mm256_srli_epi64(_mm256_mul_epu32(n, vmul), 32), v03ff64);
    const __m256i od = _mm256_and_si256(
        _mm256_srli_epi64(_mm256_mul_epu32(_mm256_srli_epi64(n, 32), vmul), 32), v03ff64);
    const __m256i p20 = _mm256_or_si256(ev, _mm256_slli_epi64(od, 10));
    const __m256i p40 = _mm256_or_si256(p20, _mm256_slli_epi64(_mm256_srli_si256(p20, 8), 20));
    kem_store5_u10(_mm256_castsi256_si128(p40), out_lo5);
    kem_store5_u10(_mm256_extracti128_si256(p40, 1), out_hi5);
}

#if !defined(__AVX2__)
__attribute__((target("avx2")))
#endif
void kem_encode_u10_avx2(std::uint8_t* out960, const KemPoly u[3]) noexcept {
    const __m256i zero = _mm256_setzero_si256();
    const __m256i v1664 = _mm256_set1_epi32(1664);
    std::uint8_t* dst = out960;
    for (std::size_t i = 0; i < kKemK; ++i) {
        for (std::size_t j = 0; j < 16; ++j) {
            const __m256i c = kem_canon_avx2(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(u[i].c + 16 * j)));
            const __m256i n0 = _mm256_add_epi32(_mm256_slli_epi32(_mm256_unpacklo_epi16(c, zero), 10), v1664);
            const __m256i n1 = _mm256_add_epi32(_mm256_slli_epi32(_mm256_unpackhi_epi16(c, zero), 10), v1664);
            kem_pack8_u10_avx2(n0, dst, dst + 10);
            kem_pack8_u10_avx2(n1, dst + 5, dst + 15);
            dst += 20;
        }
    }
    _mm256_zeroupper();
}

#if !defined(__AVX2__)
__attribute__((target("avx2")))
#endif
inline void kem_unpack10_avx2(std::int16_t* out16, const std::uint8_t* in20) noexcept {
    const __m256i vidx = _mm256_broadcastsi128_si256(
        _mm_setr_epi8(0, 1, 1, 2, 2, 3, 3, 4, 5, 6, 6, 7, 7, 8, 8, 9));
    const __m256i m_lane0 = _mm256_broadcastsi128_si256(
        _mm_setr_epi16(0x03FF, 0, 0, 0, 0x03FF, 0, 0, 0));
    const __m256i sh_mul = _mm256_broadcastsi128_si256(
        _mm_setr_epi16(0, 1 << 14, 1 << 12, 1 << 10, 0, 1 << 14, 1 << 12, 1 << 10));
    const __m256i vmask = _mm256_set1_epi16(0x03FF);
    const __m256i vq = _mm256_set1_epi16(kKemQ);
    const __m128i lo_bytes = _mm_loadu_si128(reinterpret_cast<const __m128i*>(in20));
    const __m128i hi_bytes = _mm_loadu_si128(reinterpret_cast<const __m128i*>(in20 + 10));
    const __m256i raw = _mm256_shuffle_epi8(
        _mm256_inserti128_si256(_mm256_castsi128_si256(lo_bytes), hi_bytes, 1), vidx);
    const __m256i t = _mm256_or_si256(_mm256_and_si256(raw, m_lane0),
                                     _mm256_and_si256(_mm256_mulhi_epu16(raw, sh_mul), vmask));
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(out16),
                        _mm256_mulhrs_epi16(_mm256_slli_epi16(t, 5), vq));
}

#if !defined(__AVX2__)
__attribute__((target("avx2")))
#endif
void kem_decode_u10_avx2(KemPoly u[3], const std::uint8_t* in960) noexcept {
    const std::uint8_t* src = in960;
    for (std::size_t i = 0; i < kKemK; ++i) {
        for (std::size_t j = 0; j < 15; ++j) {
            kem_unpack10_avx2(u[i].c + 16 * j, src);
            src += 20;
        }
        alignas(16) std::uint8_t tail[32]{};
        std::memcpy(tail, src, 20);
        kem_unpack10_avx2(u[i].c + 240, tail);
        src += 20;
    }
    _mm256_zeroupper();
}

#if !defined(__AVX2__)
__attribute__((target("avx2")))
#endif
inline std::uint16_t kem_pack4_nib_from_sse(__m128i nib) noexcept {
    const std::uint32_t b0 = static_cast<std::uint32_t>(_mm_cvtsi128_si32(nib));
    const std::uint32_t b1 = static_cast<std::uint32_t>(_mm_cvtsi128_si32(_mm_srli_si128(nib, 8)));
    return static_cast<std::uint16_t>(b0 | (b1 << 8));
}

#if !defined(__AVX2__)
__attribute__((target("avx2")))
#endif
inline std::uint32_t kem_pack8_nib_avx2(__m256i n) noexcept {
    const __m256i vmul = _mm256_set1_epi32(1290168);
    const __m256i v0f64 = _mm256_set_epi32(0, 0x0F, 0, 0x0F, 0, 0x0F, 0, 0x0F);
    const __m256i ev = _mm256_and_si256(_mm256_srli_epi64(_mm256_mul_epu32(n, vmul), 32), v0f64);
    const __m256i od = _mm256_and_si256(
        _mm256_srli_epi64(_mm256_mul_epu32(_mm256_srli_epi64(n, 32), vmul), 32), v0f64);
    const __m256i nib = _mm256_or_si256(ev, _mm256_slli_epi64(od, 4));
    const std::uint16_t lo = kem_pack4_nib_from_sse(_mm256_castsi256_si128(nib));
    const std::uint16_t hi = kem_pack4_nib_from_sse(_mm256_extracti128_si256(nib, 1));
    return static_cast<std::uint32_t>(lo) | (static_cast<std::uint32_t>(hi) << 16);
}

#if !defined(__AVX2__)
__attribute__((target("avx2")))
#endif
void kem_encode_v4_avx2(std::uint8_t* out128, const KemPoly& v) noexcept {
    const __m256i zero = _mm256_setzero_si256();
    const __m256i v1664 = _mm256_set1_epi32(1664);
    for (std::size_t i = 0; i < 16; ++i) {
        const __m256i c = kem_canon_avx2(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(v.c + 16 * i)));
        const __m256i n0 = _mm256_add_epi32(_mm256_slli_epi32(_mm256_unpacklo_epi16(c, zero), 4), v1664);
        const __m256i n1 = _mm256_add_epi32(_mm256_slli_epi32(_mm256_unpackhi_epi16(c, zero), 4), v1664);
        const std::uint32_t p0 = kem_pack8_nib_avx2(n0);
        const std::uint32_t p1 = kem_pack8_nib_avx2(n1);
        const std::uint32_t w0 = (p0 & 0xFFFFu) | (p1 << 16);
        const std::uint32_t w1 = (p0 >> 16) | (p1 & 0xFFFF0000u);
        std::memcpy(out128 + 8 * i, &w0, 4);
        std::memcpy(out128 + 8 * i + 4, &w1, 4);
    }
    _mm256_zeroupper();
}

#if !defined(__AVX2__)
__attribute__((target("avx2")))
#endif
void kem_decode_v4_avx2(KemPoly& v, const std::uint8_t* in128) noexcept {
    const __m256i zero = _mm256_setzero_si256();
    const __m256i m0f = _mm256_set1_epi8(0x0F);
    const __m256i vq = _mm256_set1_epi16(kKemQ);
    for (std::size_t i = 0; i < 4; ++i) {
        const __m256i raw = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(in128 + i * 32));
        const __m256i t0 = _mm256_and_si256(raw, m0f);
        const __m256i t1 = _mm256_and_si256(_mm256_srli_epi16(raw, 4), m0f);
        const __m256i lo = _mm256_unpacklo_epi8(t0, t1);
        const __m256i hi = _mm256_unpackhi_epi8(t0, t1);
        const __m256i c0 = _mm256_mulhrs_epi16(_mm256_slli_epi16(_mm256_unpacklo_epi8(lo, zero), 11), vq);
        const __m256i c1 = _mm256_mulhrs_epi16(_mm256_slli_epi16(_mm256_unpackhi_epi8(lo, zero), 11), vq);
        const __m256i c2 = _mm256_mulhrs_epi16(_mm256_slli_epi16(_mm256_unpacklo_epi8(hi, zero), 11), vq);
        const __m256i c3 = _mm256_mulhrs_epi16(_mm256_slli_epi16(_mm256_unpackhi_epi8(hi, zero), 11), vq);
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(v.c + i * 64 +  0),
            _mm256_inserti128_si256(c0, _mm256_castsi256_si128(c1), 1));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(v.c + i * 64 + 16),
            _mm256_inserti128_si256(c2, _mm256_castsi256_si128(c3), 1));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(v.c + i * 64 + 32),
            _mm256_inserti128_si256(_mm256_permute2x128_si256(c0, c0, 1), _mm256_extracti128_si256(c1, 1), 1));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(v.c + i * 64 + 48),
            _mm256_inserti128_si256(_mm256_permute2x128_si256(c2, c2, 1), _mm256_extracti128_si256(c3, 1), 1));
    }
    _mm256_zeroupper();
}

#if !defined(__AVX2__)
__attribute__((target("avx2")))
#endif
void kem_msg_to_poly_avx2(KemPoly& p, std::span<const std::uint8_t, 32> msg) noexcept {
    const __m256i vhalf = _mm256_set1_epi16(1665);
    const __m256i vzero = _mm256_setzero_si256();
    const __m256i vbits = _mm256_setr_epi16(1, 2, 4, 8, 16, 32, 64, 128, 1, 2, 4, 8, 16, 32, 64, 128);
    for (std::size_t i = 0; i < 16; ++i) {
        const __m256i vb = _mm256_setr_epi16(
            static_cast<short>(msg[2 * i]), static_cast<short>(msg[2 * i]),
            static_cast<short>(msg[2 * i]), static_cast<short>(msg[2 * i]),
            static_cast<short>(msg[2 * i]), static_cast<short>(msg[2 * i]),
            static_cast<short>(msg[2 * i]), static_cast<short>(msg[2 * i]),
            static_cast<short>(msg[2 * i + 1]), static_cast<short>(msg[2 * i + 1]),
            static_cast<short>(msg[2 * i + 1]), static_cast<short>(msg[2 * i + 1]),
            static_cast<short>(msg[2 * i + 1]), static_cast<short>(msg[2 * i + 1]),
            static_cast<short>(msg[2 * i + 1]), static_cast<short>(msg[2 * i + 1]));
        const __m256i mask = _mm256_cmpeq_epi16(_mm256_and_si256(vb, vbits), vzero);
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(p.c + 16 * i), _mm256_andnot_si256(mask, vhalf));
    }
    _mm256_zeroupper();
}

#if !defined(__AVX2__)
__attribute__((target("avx2")))
#endif
void kem_poly_to_msg_avx2(std::span<std::uint8_t, 32> msg, const KemPoly& p) noexcept {
    const __m256i v832 = _mm256_set1_epi16(832);
    for (std::size_t i = 0; i < 8; ++i) {
        const __m256i r0 = kem_center_avx2(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(p.c + 32 * i + 0)));
        const __m256i r1 = kem_center_avx2(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(p.c + 32 * i + 16)));
        const __m256i m0 = _mm256_cmpgt_epi16(_mm256_abs_epi16(r0), v832);
        const __m256i m1 = _mm256_cmpgt_epi16(_mm256_abs_epi16(r1), v832);
        const std::uint16_t bits0 = static_cast<std::uint16_t>(_mm_movemask_epi8(_mm_packs_epi16(
            _mm256_castsi256_si128(m0), _mm256_extracti128_si256(m0, 1))));
        const std::uint16_t bits1 = static_cast<std::uint16_t>(_mm_movemask_epi8(_mm_packs_epi16(
            _mm256_castsi256_si128(m1), _mm256_extracti128_si256(m1, 1))));
        msg[4 * i + 0] = static_cast<std::uint8_t>(bits0 & 0xFFu);
        msg[4 * i + 1] = static_cast<std::uint8_t>(bits0 >> 8);
        msg[4 * i + 2] = static_cast<std::uint8_t>(bits1 & 0xFFu);
        msg[4 * i + 3] = static_cast<std::uint8_t>(bits1 >> 8);
    }
    _mm256_zeroupper();
}

#if !defined(__AVX2__)
__attribute__((target("avx2")))
#endif
bool kem_validate_and_decode_ek_avx2(
    std::span<const std::uint8_t, kMlKem768EkBytes> ek,
    KemPoly t_hat[3]) noexcept {
    const __m256i vq_m1 = _mm256_set1_epi16(kKemQ - 1);
    __m256i bad = _mm256_setzero_si256();
    for (std::size_t k = 0; k < 3; ++k) {
        const std::uint8_t* src = ek.data() + k * 384;
        for (std::size_t i = 0; i < 15; ++i) {
            kem_unpack12_avx2(t_hat[k].c + 16 * i, src + 24 * i);
            const __m256i u = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(t_hat[k].c + 16 * i));
            bad = _mm256_or_si256(bad, _mm256_cmpgt_epi16(u, vq_m1));
        }
        alignas(16) std::uint8_t tail[32]{};
        std::memcpy(tail, src + 360, 24);
        kem_unpack12_avx2(t_hat[k].c + 240, tail);
        const __m256i u = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(t_hat[k].c + 240));
        bad = _mm256_or_si256(bad, _mm256_cmpgt_epi16(u, vq_m1));
    }
    const bool ok = _mm256_movemask_epi8(bad) == 0;
    _mm256_zeroupper();
    return ok;
}

#if !defined(__AVX2__)
__attribute__((target("avx2")))
#endif
bool kem_validate_ek_avx2(std::span<const std::uint8_t, kMlKem768EkBytes> ek) noexcept {
    const __m256i vq_m1 = _mm256_set1_epi16(kKemQ - 1);
    __m256i bad = _mm256_setzero_si256();
    for (std::size_t i = 0; i < 1152; i += 24) {
        alignas(32) std::int16_t tmp[16];
        kem_unpack12_avx2(tmp, ek.data() + i);
        const __m256i u = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(tmp));
        bad = _mm256_or_si256(bad, _mm256_cmpgt_epi16(u, vq_m1));
    }
    const bool ok = _mm256_movemask_epi8(bad) == 0;
    _mm256_zeroupper();
    return ok;
}

[[gnu::target("avx512f,avx512bw"), gnu::always_inline]]
inline __m512i kem_center_avx512(__m512i v) noexcept {
    const __m512i v20159 = _mm512_set1_epi16(20159);
    const __m512i v512 = _mm512_set1_epi16(512);
    const __m512i vq = _mm512_set1_epi16(kKemQ);
    const __m512i t = _mm512_srai_epi16(_mm512_add_epi16(_mm512_mulhi_epi16(v, v20159), v512), 10);
    return _mm512_sub_epi16(v, _mm512_mullo_epi16(t, vq));
}

[[gnu::target("avx512f,avx512bw"), gnu::always_inline]]
inline __m512i kem_canon_avx512(__m512i v) noexcept {
    const __m512i vq = _mm512_set1_epi16(kKemQ);
    const __m512i r = kem_center_avx512(v);
    return _mm512_add_epi16(r, _mm512_and_si512(_mm512_srai_epi16(r, 15), vq));
}

[[gnu::target("avx512f,avx512bw")]]
void kem_encode_12_avx512(std::uint8_t* out384, const KemPoly& p) noexcept {
    for (std::size_t i = 0; i < 8; ++i) {
        const __m512i u = kem_canon_avx512(_mm512_loadu_si512(p.c + 32 * i));
        kem_pack12_avx2_from_canon(_mm512_castsi512_si256(u), out384 + 48 * i);
        kem_pack12_avx2_from_canon(_mm512_extracti64x4_epi64(u, 1), out384 + 48 * i + 24);
    }
    _mm256_zeroupper();
}

[[gnu::target("avx512f,avx512bw")]]
void kem_decode_12_avx512(KemPoly& p, const std::uint8_t* in384) noexcept {
    for (std::size_t i = 0; i < 7; ++i) {
        kem_unpack12_avx2(p.c + 32 * i, in384 + 48 * i);
        kem_unpack12_avx2(p.c + 32 * i + 16, in384 + 48 * i + 24);
    }
    alignas(16) std::uint8_t tail[64]{};
    std::memcpy(tail, in384 + 336, 48);
    kem_unpack12_avx2(p.c + 224, tail);
    kem_unpack12_avx2(p.c + 240, tail + 24);
    _mm256_zeroupper();
}

[[gnu::target("avx512f,avx512bw")]]
void kem_encode_u10_avx512(std::uint8_t* out960, const KemPoly u[3]) noexcept {
    const __m512i zero = _mm512_setzero_si512();
    const __m512i v1664 = _mm512_set1_epi32(1664);
    std::uint8_t* dst = out960;
    for (std::size_t i = 0; i < kKemK; ++i) {
        for (std::size_t j = 0; j < 8; ++j) {
            const __m512i c = kem_canon_avx512(_mm512_loadu_si512(u[i].c + 32 * j));
            const __m512i n0 = _mm512_add_epi32(_mm512_slli_epi32(_mm512_unpacklo_epi16(c, zero), 10), v1664);
            const __m512i n1 = _mm512_add_epi32(_mm512_slli_epi32(_mm512_unpackhi_epi16(c, zero), 10), v1664);
            kem_pack8_u10_avx2(_mm512_castsi512_si256(n0), dst, dst + 10);
            kem_pack8_u10_avx2(_mm512_castsi512_si256(n1), dst + 5, dst + 15);
            kem_pack8_u10_avx2(_mm512_extracti64x4_epi64(n0, 1), dst + 20, dst + 30);
            kem_pack8_u10_avx2(_mm512_extracti64x4_epi64(n1, 1), dst + 25, dst + 35);
            dst += 40;
        }
    }
    _mm256_zeroupper();
}

[[gnu::target("avx512f,avx512bw")]]
void kem_encode_v4_avx512(std::uint8_t* out128, const KemPoly& v) noexcept {
    const __m512i zero = _mm512_setzero_si512();
    const __m512i v1664 = _mm512_set1_epi32(1664);
    for (std::size_t i = 0; i < 8; ++i) {
        const __m512i c = kem_canon_avx512(_mm512_loadu_si512(v.c + 32 * i));
        const __m512i n0 = _mm512_add_epi32(_mm512_slli_epi32(_mm512_unpacklo_epi16(c, zero), 4), v1664);
        const __m512i n1 = _mm512_add_epi32(_mm512_slli_epi32(_mm512_unpackhi_epi16(c, zero), 4), v1664);
        const std::uint32_t p0_lo = kem_pack8_nib_avx2(_mm512_castsi512_si256(n0));
        const std::uint32_t p1_lo = kem_pack8_nib_avx2(_mm512_castsi512_si256(n1));
        const std::uint32_t p0_hi = kem_pack8_nib_avx2(_mm512_extracti64x4_epi64(n0, 1));
        const std::uint32_t p1_hi = kem_pack8_nib_avx2(_mm512_extracti64x4_epi64(n1, 1));
        const std::uint32_t w0 = (p0_lo & 0xFFFFu) | (p1_lo << 16);
        const std::uint32_t w1 = (p0_lo >> 16) | (p1_lo & 0xFFFF0000u);
        const std::uint32_t w2 = (p0_hi & 0xFFFFu) | (p1_hi << 16);
        const std::uint32_t w3 = (p0_hi >> 16) | (p1_hi & 0xFFFF0000u);
        std::memcpy(out128 + 16 * i, &w0, 4);
        std::memcpy(out128 + 16 * i + 4, &w1, 4);
        std::memcpy(out128 + 16 * i + 8, &w2, 4);
        std::memcpy(out128 + 16 * i + 12, &w3, 4);
    }
    _mm256_zeroupper();
}

[[gnu::target("avx512f,avx512bw")]]
void kem_msg_to_poly_avx512(KemPoly& p, std::span<const std::uint8_t, 32> msg) noexcept {
    const __m512i vhalf = _mm512_set1_epi16(1665);
    const __m512i vbits = _mm512_set_epi16(128, 64, 32, 16, 8, 4, 2, 1, 128, 64, 32, 16, 8, 4, 2, 1,
                                           128, 64, 32, 16, 8, 4, 2, 1, 128, 64, 32, 16, 8, 4, 2, 1);
    for (std::size_t i = 0; i < 8; ++i) {
        const __m512i vb = _mm512_set_epi16(
            static_cast<short>(msg[4 * i + 3]), static_cast<short>(msg[4 * i + 3]),
            static_cast<short>(msg[4 * i + 3]), static_cast<short>(msg[4 * i + 3]),
            static_cast<short>(msg[4 * i + 3]), static_cast<short>(msg[4 * i + 3]),
            static_cast<short>(msg[4 * i + 3]), static_cast<short>(msg[4 * i + 3]),
            static_cast<short>(msg[4 * i + 2]), static_cast<short>(msg[4 * i + 2]),
            static_cast<short>(msg[4 * i + 2]), static_cast<short>(msg[4 * i + 2]),
            static_cast<short>(msg[4 * i + 2]), static_cast<short>(msg[4 * i + 2]),
            static_cast<short>(msg[4 * i + 2]), static_cast<short>(msg[4 * i + 2]),
            static_cast<short>(msg[4 * i + 1]), static_cast<short>(msg[4 * i + 1]),
            static_cast<short>(msg[4 * i + 1]), static_cast<short>(msg[4 * i + 1]),
            static_cast<short>(msg[4 * i + 1]), static_cast<short>(msg[4 * i + 1]),
            static_cast<short>(msg[4 * i + 1]), static_cast<short>(msg[4 * i + 1]),
            static_cast<short>(msg[4 * i + 0]), static_cast<short>(msg[4 * i + 0]),
            static_cast<short>(msg[4 * i + 0]), static_cast<short>(msg[4 * i + 0]),
            static_cast<short>(msg[4 * i + 0]), static_cast<short>(msg[4 * i + 0]),
            static_cast<short>(msg[4 * i + 0]), static_cast<short>(msg[4 * i + 0]));
        const __mmask32 hit = _mm512_test_epi16_mask(vb, vbits);
        _mm512_storeu_si512(p.c + 32 * i, _mm512_maskz_mov_epi16(hit, vhalf));
    }
    _mm256_zeroupper();
}

[[gnu::target("avx512f,avx512bw")]]
void kem_poly_to_msg_avx512(std::span<std::uint8_t, 32> msg, const KemPoly& p) noexcept {
    const __m512i v832 = _mm512_set1_epi16(832);
    for (std::size_t i = 0; i < 8; ++i) {
        const __m512i r = kem_center_avx512(_mm512_loadu_si512(p.c + 32 * i));
        const __mmask32 bits = _mm512_cmpgt_epi16_mask(_mm512_abs_epi16(r), v832);
        msg[4 * i + 0] = static_cast<std::uint8_t>(bits & 0xFFu);
        msg[4 * i + 1] = static_cast<std::uint8_t>((bits >> 8) & 0xFFu);
        msg[4 * i + 2] = static_cast<std::uint8_t>((bits >> 16) & 0xFFu);
        msg[4 * i + 3] = static_cast<std::uint8_t>((bits >> 24) & 0xFFu);
    }
    _mm256_zeroupper();
}

[[gnu::target("avx512f,avx512bw")]]
bool kem_validate_and_decode_ek_avx512(
    std::span<const std::uint8_t, kMlKem768EkBytes> ek,
    KemPoly t_hat[3]) noexcept {
    const __m512i vq_m1 = _mm512_set1_epi16(kKemQ - 1);
    __mmask32 bad = 0;
    for (std::size_t k = 0; k < 3; ++k) {
        kem_decode_12_avx512(t_hat[k], ek.data() + k * 384);
        for (std::size_t i = 0; i < 8; ++i) {
            const __m512i u = _mm512_loadu_si512(t_hat[k].c + 32 * i);
            bad = static_cast<__mmask32>(bad | _mm512_cmpgt_epi16_mask(u, vq_m1));
        }
    }
    _mm256_zeroupper();
    return bad == 0;
}

[[gnu::target("avx512f,avx512bw")]]
bool kem_validate_ek_avx512(std::span<const std::uint8_t, kMlKem768EkBytes> ek) noexcept {
    KemPoly tmp[3];
    const bool ok = kem_validate_and_decode_ek_avx512(ek, tmp);
    sec::secure_zero(tmp, sizeof(tmp));
    return ok;
}

[[gnu::target("avx512f,avx512bw")]]
void kem_decode_u10_avx512(KemPoly u[3], const std::uint8_t* in960) noexcept {
    const std::uint8_t* src = in960;
    for (std::size_t i = 0; i < kKemK; ++i) {
        for (std::size_t j = 0; j < 7; ++j) {
            kem_unpack10_avx2(u[i].c + 32 * j, src);
            kem_unpack10_avx2(u[i].c + 32 * j + 16, src + 20);
            src += 40;
        }
        alignas(16) std::uint8_t tail[64]{};
        std::memcpy(tail, src, 40);
        kem_unpack10_avx2(u[i].c + 224, tail);
        kem_unpack10_avx2(u[i].c + 240, tail + 20);
        src += 40;
    }
    _mm256_zeroupper();
}

[[gnu::target("avx512f,avx512bw")]]
void kem_decode_v4_avx512(KemPoly& v, const std::uint8_t* in128) noexcept {
    const __m512i zero = _mm512_setzero_si512();
    const __m512i m0f = _mm512_set1_epi8(0x0F);
    const __m512i vq = _mm512_set1_epi16(kKemQ);
    for (std::size_t i = 0; i < 2; ++i) {
        const __m512i raw = _mm512_loadu_si512(in128 + i * 64);
        const __m512i t0 = _mm512_and_si512(raw, m0f);
        const __m512i t1 = _mm512_and_si512(_mm512_srli_epi16(raw, 4), m0f);
        const __m512i lo = _mm512_unpacklo_epi8(t0, t1);
        const __m512i hi = _mm512_unpackhi_epi8(t0, t1);
        const __m512i c0 = _mm512_mulhrs_epi16(_mm512_slli_epi16(_mm512_unpacklo_epi8(lo, zero), 11), vq);
        const __m512i c1 = _mm512_mulhrs_epi16(_mm512_slli_epi16(_mm512_unpackhi_epi8(lo, zero), 11), vq);
        const __m512i c2 = _mm512_mulhrs_epi16(_mm512_slli_epi16(_mm512_unpacklo_epi8(hi, zero), 11), vq);
        const __m512i c3 = _mm512_mulhrs_epi16(_mm512_slli_epi16(_mm512_unpackhi_epi8(hi, zero), 11), vq);
#define KEM_STORE_V4_LANE(lane) do { \
            const __m128i a = _mm512_extracti32x4_epi32(c0, lane); \
            const __m128i b = _mm512_extracti32x4_epi32(c1, lane); \
            const __m128i c = _mm512_extracti32x4_epi32(c2, lane); \
            const __m128i d = _mm512_extracti32x4_epi32(c3, lane); \
            _mm256_storeu_si256( \
                reinterpret_cast<__m256i*>(v.c + i * 128 + (lane) * 32 + 0), \
                _mm256_inserti128_si256(_mm256_castsi128_si256(a), b, 1)); \
            _mm256_storeu_si256( \
                reinterpret_cast<__m256i*>(v.c + i * 128 + (lane) * 32 + 16), \
                _mm256_inserti128_si256(_mm256_castsi128_si256(c), d, 1)); \
        } while (0)
        KEM_STORE_V4_LANE(0);
        KEM_STORE_V4_LANE(1);
        KEM_STORE_V4_LANE(2);
        KEM_STORE_V4_LANE(3);
#undef KEM_STORE_V4_LANE
    }
    _mm256_zeroupper();
}
#endif

void kem_encode_12(std::uint8_t* out384, const KemPoly& p) noexcept {
#if (defined(__x86_64__) || defined(_M_X64)) && defined(__SSSE3__)
    if (x86_has_avx512f() && x86_has_avx512bw()) {
        kem_encode_12_avx512(out384, p);
        return;
    }
    if (x86_has_avx2()) [[likely]] {
        kem_encode_12_avx2(out384, p);
        return;
    }
#endif
#if defined(__aarch64__)
    static constexpr std::uint8_t kPack12[16] = {
        0, 1, 2,  4, 5, 6,  8, 9, 10,  12, 13, 14,  255, 255, 255, 255
    };
    const uint8x16_t vpack = vld1q_u8(kPack12);
    const uint32x4_t m16 = vdupq_n_u32(0xFFFFu);
    for (std::size_t i = 0; i < 32; ++i) {
        const uint32x4_t u32 = vreinterpretq_u32_u16(kem_canon_neon(vld1q_s16(p.c + 8 * i)));
        const uint32x4_t p24 = vorrq_u32(vandq_u32(u32, m16), vshlq_n_u32(vshrq_n_u32(u32, 16), 12));
        const uint8x16_t bytes = vqtbl1q_u8(vreinterpretq_u8_u32(p24), vpack);
        vst1_u8(out384 + 12 * i, vget_low_u8(bytes));
        const std::uint32_t hi4 = vgetq_lane_u32(vreinterpretq_u32_u8(bytes), 2);
        std::memcpy(out384 + 12 * i + 8, &hi4, 4);
    }
#elif (defined(__x86_64__) || defined(_M_X64)) && defined(__SSSE3__)
    const __m128i vpack = _mm_setr_epi8(0, 1, 2, 4, 5, 6, 8, 9, 10, 12, 13, 14, -1, -1, -1, -1);
    const __m128i m16 = _mm_set1_epi32(0x0000FFFF);
    for (std::size_t i = 0; i < 32; ++i) {
        const __m128i u = kem_canon_sse(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p.c + 8 * i)));
        const __m128i p24 = _mm_or_si128(_mm_and_si128(u, m16), _mm_slli_epi32(_mm_srli_epi32(u, 16), 12));
        const __m128i bytes = _mm_shuffle_epi8(p24, vpack);
        const std::uint64_t lo8 = static_cast<std::uint64_t>(_mm_cvtsi128_si64(bytes));
        const std::uint32_t hi4 = static_cast<std::uint32_t>(_mm_cvtsi128_si32(_mm_srli_si128(bytes, 8)));
        std::memcpy(out384 + 12 * i, &lo8, 8);
        std::memcpy(out384 + 12 * i + 8, &hi4, 4);
    }
#else
    for (std::size_t i = 0; i < 128; ++i) {
        const std::uint16_t t0 = kem_canon(p.c[2 * i]);
        const std::uint16_t t1 = kem_canon(p.c[2 * i + 1]);
        out384[3 * i + 0] = static_cast<std::uint8_t>(t0 & 0xFFu);
        out384[3 * i + 1] = static_cast<std::uint8_t>((t0 >> 8) | ((t1 & 0x0Fu) << 4));
        out384[3 * i + 2] = static_cast<std::uint8_t>(t1 >> 4);
    }
#endif
}

void kem_decode_12(KemPoly& p, const std::uint8_t* in384) noexcept {
#if (defined(__x86_64__) || defined(_M_X64)) && defined(__SSSE3__)
    if (x86_has_avx512f() && x86_has_avx512bw()) {
        kem_decode_12_avx512(p, in384);
        return;
    }
    if (x86_has_avx2()) [[likely]] {
        kem_decode_12_avx2(p, in384);
        return;
    }
#endif
#if defined(__aarch64__)
    static constexpr std::uint8_t kIdx[16] = {
        0, 1,  1, 2,  3, 4,  4, 5,  6, 7,  7, 8,  9, 10,  10, 11
    };
    static constexpr std::int16_t kShift[8] = {0, -4, 0, -4, 0, -4, 0, -4};
    const uint8x16_t vidx = vld1q_u8(kIdx);
    const int16x8_t vshift = vld1q_s16(kShift);
    const uint16x8_t vmask = vdupq_n_u16(0x0FFFu);
    for (std::size_t i = 0; i < 30; ++i) {
        const uint8x16_t raw = vld1q_u8(in384 + 12 * i);
        const uint16x8_t u = vandq_u16(vshlq_u16(vreinterpretq_u16_u8(vqtbl1q_u8(raw, vidx)), vshift), vmask);
        vst1q_s16(p.c + 8 * i, vreinterpretq_s16_u16(u));
    }
    for (std::size_t i = 120; i < 128; ++i) {
        p.c[2 * i + 0] = static_cast<std::int16_t>(
            static_cast<std::uint16_t>(in384[3 * i + 0]) | (static_cast<std::uint16_t>(in384[3 * i + 1] & 0x0Fu) << 8));
        p.c[2 * i + 1] = static_cast<std::int16_t>(
            static_cast<std::uint16_t>(in384[3 * i + 1] >> 4) | (static_cast<std::uint16_t>(in384[3 * i + 2]) << 4));
    }
#elif (defined(__x86_64__) || defined(_M_X64)) && defined(__SSSE3__)
    const __m128i vidx = _mm_setr_epi8(0, 1, 1, 2, 3, 4, 4, 5, 6, 7, 7, 8, 9, 10, 10, 11);
    const __m128i ev_mask = _mm_set1_epi32(0x00000FFF);
    const __m128i od_mul = _mm_setr_epi16(0, 1 << 12, 0, 1 << 12, 0, 1 << 12, 0, 1 << 12);
    for (std::size_t i = 0; i < 31; ++i) {
        const __m128i raw = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(in384 + 12 * i)), vidx);
        const __m128i u = _mm_or_si128(_mm_and_si128(raw, ev_mask), _mm_mulhi_epu16(raw, od_mul));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(p.c + 8 * i), u);
    }
    for (std::size_t i = 124; i < 128; ++i) {
        p.c[2 * i + 0] = static_cast<std::int16_t>(
            static_cast<std::uint16_t>(in384[3 * i + 0]) | (static_cast<std::uint16_t>(in384[3 * i + 1] & 0x0Fu) << 8));
        p.c[2 * i + 1] = static_cast<std::int16_t>(
            static_cast<std::uint16_t>(in384[3 * i + 1] >> 4) | (static_cast<std::uint16_t>(in384[3 * i + 2]) << 4));
    }
#else
    for (std::size_t i = 0; i < 128; ++i) {
        p.c[2 * i + 0] = static_cast<std::int16_t>(
            static_cast<std::uint16_t>(in384[3 * i + 0]) | (static_cast<std::uint16_t>(in384[3 * i + 1] & 0x0Fu) << 8));
        p.c[2 * i + 1] = static_cast<std::int16_t>(
            static_cast<std::uint16_t>(in384[3 * i + 1] >> 4) | (static_cast<std::uint16_t>(in384[3 * i + 2]) << 4));
    }
#endif
}

// Constant-time FIPS 203 Compress_d(x) using verified exact magic multiplier M = 10321340 = ceil(2^35 / 3329)
template <unsigned D>
[[maybe_unused]] [[nodiscard]] inline std::uint32_t kem_compress(std::int16_t coeff) noexcept {
    constexpr std::uint64_t kMul = 10321340ULL;
    constexpr std::uint32_t kMask = (1u << D) - 1u;
    const std::uint64_t x = kem_canon(coeff);
    return static_cast<std::uint32_t>((((x << D) + 1664ULL) * kMul) >> 35) & kMask;
}

void kem_encode_u10(std::uint8_t* out960, const KemPoly u[3]) noexcept {
    std::uint8_t* dst = out960;
#if (defined(__x86_64__) || defined(_M_X64)) && defined(__SSSE3__)
    if (x86_has_avx512f() && x86_has_avx512bw()) {
        kem_encode_u10_avx512(out960, u);
        return;
    }
    if (x86_has_avx2()) [[likely]] {
        kem_encode_u10_avx2(out960, u);
        return;
    }
#endif
#if defined(__aarch64__)
    static constexpr std::uint8_t kPack10[16] = {
        0, 1, 2, 3, 4,  8, 9, 10, 11, 12,  255, 255, 255, 255, 255, 255
    };
    const uint8x16_t vpack = vld1q_u8(kPack10);
    const int32x4_t v1664 = vdupq_n_s32(1664);
    const int32x4_t vmul = vdupq_n_s32(645084); // Exact for all x in [0,3328]: sqdmulh((x<<10)+1664, 645084) == floor(((x<<10)+1664)/3329)!
    const uint32x4_t v03ff = vdupq_n_u32(0x03FFu);
    const uint64x2_t v0fffff = vdupq_n_u64(0xFFFFFULL);
    for (std::size_t i = 0; i < kKemK; ++i) {
        for (std::size_t j = 0; j < 32; ++j) {
            const uint16x8_t c = kem_canon_neon(vld1q_s16(u[i].c + 8 * j));
            const int32x4_t n0 = vaddq_s32(vshlq_n_s32(vreinterpretq_s32_u32(vmovl_u16(vget_low_u16(c))), 10), v1664);
            const int32x4_t n1 = vaddq_s32(vshlq_n_s32(vreinterpretq_s32_u32(vmovl_high_u16(c)), 10), v1664);
            const uint32x4_t q0 = vandq_u32(vreinterpretq_u32_s32(vqdmulhq_s32(n0, vmul)), v03ff);
            const uint32x4_t q1 = vandq_u32(vreinterpretq_u32_s32(vqdmulhq_s32(n1, vmul)), v03ff);
            const uint32x4_t ev = vuzp1q_u32(q0, q1);
            const uint32x4_t od = vuzp2q_u32(q0, q1);
            const uint64x2_t p20 = vreinterpretq_u64_u32(vorrq_u32(ev, vshlq_n_u32(od, 10)));
            const uint64x2_t p40 = vorrq_u64(vandq_u64(p20, v0fffff), vshlq_n_u64(vshrq_n_u64(p20, 32), 20));
            const uint8x16_t bytes = vqtbl1q_u8(vreinterpretq_u8_u64(p40), vpack);
            vst1_u8(dst, vget_low_u8(bytes));
            const std::uint16_t hi2 = vgetq_lane_u16(vreinterpretq_u16_u8(bytes), 4);
            std::memcpy(dst + 8, &hi2, 2);
            dst += 10;
        }
    }
#elif (defined(__x86_64__) || defined(_M_X64)) && defined(__SSSE3__)
    // Exhaustively verified across all x in [0, 3328]: (((x<<10)+1664) * 1290168ULL) >> 32 == round(x*1024/3329)!
    const __m128i zero = _mm_setzero_si128();
    const __m128i v1664 = _mm_set1_epi32(1664);
    const __m128i vmul = _mm_set1_epi32(1290168);
    const __m128i v03ff64 = _mm_set_epi32(0, 0x03FF, 0, 0x03FF);
    auto pack4 = [&](__m128i n, std::uint8_t* out5) noexcept {
        const __m128i ev = _mm_and_si128(_mm_srli_epi64(_mm_mul_epu32(n, vmul), 32), v03ff64);
        const __m128i od = _mm_and_si128(_mm_srli_epi64(_mm_mul_epu32(_mm_srli_epi64(n, 32), vmul), 32), v03ff64);
        const __m128i p20 = _mm_or_si128(ev, _mm_slli_epi64(od, 10));
        const __m128i p40 = _mm_or_si128(p20, _mm_slli_epi64(_mm_srli_si128(p20, 8), 20));
        const std::uint64_t w = static_cast<std::uint64_t>(_mm_cvtsi128_si64(p40));
        const std::uint32_t lo4 = static_cast<std::uint32_t>(w);
        std::memcpy(out5, &lo4, 4);
        out5[4] = static_cast<std::uint8_t>(w >> 32);
    };
    for (std::size_t i = 0; i < kKemK; ++i) {
        for (std::size_t j = 0; j < 32; ++j) {
            const __m128i c = kem_canon_sse(_mm_loadu_si128(reinterpret_cast<const __m128i*>(u[i].c + 8 * j)));
            const __m128i n0 = _mm_add_epi32(_mm_slli_epi32(_mm_unpacklo_epi16(c, zero), 10), v1664);
            const __m128i n1 = _mm_add_epi32(_mm_slli_epi32(_mm_unpackhi_epi16(c, zero), 10), v1664);
            pack4(n0, dst);
            pack4(n1, dst + 5);
            dst += 10;
        }
    }
#else
    for (std::size_t i = 0; i < kKemK; ++i) {
        for (std::size_t j = 0; j < 64; ++j) {
            const std::uint32_t t0 = kem_compress<10>(u[i].c[4 * j + 0]);
            const std::uint32_t t1 = kem_compress<10>(u[i].c[4 * j + 1]);
            const std::uint32_t t2 = kem_compress<10>(u[i].c[4 * j + 2]);
            const std::uint32_t t3 = kem_compress<10>(u[i].c[4 * j + 3]);
            dst[0] = static_cast<std::uint8_t>(t0);
            dst[1] = static_cast<std::uint8_t>((t0 >> 8) | (t1 << 2));
            dst[2] = static_cast<std::uint8_t>((t1 >> 6) | (t2 << 4));
            dst[3] = static_cast<std::uint8_t>((t2 >> 4) | (t3 << 6));
            dst[4] = static_cast<std::uint8_t>(t3 >> 2);
            dst += 5;
        }
    }
#endif
}

void kem_decode_u10(KemPoly u[3], const std::uint8_t* in960) noexcept {
#if (defined(__x86_64__) || defined(_M_X64)) && defined(__SSSE3__)
    if (x86_has_avx512f() && x86_has_avx512bw()) {
        kem_decode_u10_avx512(u, in960);
        return;
    }
    if (x86_has_avx2()) [[likely]] {
        kem_decode_u10_avx2(u, in960);
        return;
    }
#endif
#if defined(__aarch64__)
    static constexpr std::uint8_t kIdx[16] = {
        0, 1,  1, 2,  2, 3,  3, 4,  5, 6,  6, 7,  7, 8,  8, 9
    };
    static constexpr std::int16_t kShift[8] = {0, -2, -4, -6, 0, -2, -4, -6};
    const uint8x16_t vidx = vld1q_u8(kIdx);
    const int16x8_t vshift = vld1q_s16(kShift);
    const uint16x8_t vmask = vdupq_n_u16(0x03FFu);
    const uint16x4_t vq = vdup_n_u16(3329u);
    const std::uint8_t* src = in960;
    for (std::size_t i = 0; i < kKemK; ++i) {
        for (std::size_t j = 0; j < 31; ++j) {
            const uint8x16_t raw = vld1q_u8(src);
            const uint16x8_t t = vandq_u16(vshlq_u16(vreinterpretq_u16_u8(vqtbl1q_u8(raw, vidx)), vshift), vmask);
            const uint16x4_t lo = vrshrn_n_u32(vmull_u16(vget_low_u16(t), vq), 10);
            const uint16x4_t hi = vrshrn_n_u32(vmull_u16(vget_high_u16(t), vq), 10);
            vst1q_s16(u[i].c + 8 * j, vreinterpretq_s16_u16(vcombine_u16(lo, hi)));
            src += 10;
        }
        for (std::size_t j = 62; j < 64; ++j) {
            const std::uint32_t t0 = static_cast<std::uint32_t>(src[0]) | (static_cast<std::uint32_t>(src[1] & 0x03u) << 8);
            const std::uint32_t t1 = static_cast<std::uint32_t>(src[1] >> 2) | (static_cast<std::uint32_t>(src[2] & 0x0Fu) << 6);
            const std::uint32_t t2 = static_cast<std::uint32_t>(src[2] >> 4) | (static_cast<std::uint32_t>(src[3] & 0x3Fu) << 4);
            const std::uint32_t t3 = static_cast<std::uint32_t>(src[3] >> 6) | (static_cast<std::uint32_t>(src[4]) << 2);
            u[i].c[4 * j + 0] = static_cast<std::int16_t>((t0 * 3329u + 512u) >> 10);
            u[i].c[4 * j + 1] = static_cast<std::int16_t>((t1 * 3329u + 512u) >> 10);
            u[i].c[4 * j + 2] = static_cast<std::int16_t>((t2 * 3329u + 512u) >> 10);
            u[i].c[4 * j + 3] = static_cast<std::int16_t>((t3 * 3329u + 512u) >> 10);
            src += 5;
        }
    }
#elif (defined(__x86_64__) || defined(_M_X64)) && defined(__SSSE3__)
    // Single-instruction per-lane shift via pmulhuw + exact 16-bit pmulhrsw((t<<5), 3329) decompression!
    const __m128i vidx = _mm_setr_epi8(0, 1, 1, 2, 2, 3, 3, 4, 5, 6, 6, 7, 7, 8, 8, 9);
    const __m128i m_lane0 = _mm_setr_epi16(0x03FF, 0, 0, 0, 0x03FF, 0, 0, 0);
    const __m128i sh_mul = _mm_setr_epi16(0, 1 << 14, 1 << 12, 1 << 10, 0, 1 << 14, 1 << 12, 1 << 10);
    const __m128i vmask = _mm_set1_epi16(0x03FF);
    const __m128i vq = _mm_set1_epi16(kKemQ);
    const std::uint8_t* src = in960;
    for (std::size_t i = 0; i < kKemK; ++i) {
        for (std::size_t j = 0; j < 31; ++j) {
            const __m128i raw = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(src)), vidx);
            const __m128i t = _mm_or_si128(_mm_and_si128(raw, m_lane0), _mm_and_si128(_mm_mulhi_epu16(raw, sh_mul), vmask));
            _mm_storeu_si128(reinterpret_cast<__m128i*>(u[i].c + 8 * j), _mm_mulhrs_epi16(_mm_slli_epi16(t, 5), vq));
            src += 10;
        }
        for (std::size_t j = 62; j < 64; ++j) {
            const std::uint32_t t0 = static_cast<std::uint32_t>(src[0]) | (static_cast<std::uint32_t>(src[1] & 0x03u) << 8);
            const std::uint32_t t1 = static_cast<std::uint32_t>(src[1] >> 2) | (static_cast<std::uint32_t>(src[2] & 0x0Fu) << 6);
            const std::uint32_t t2 = static_cast<std::uint32_t>(src[2] >> 4) | (static_cast<std::uint32_t>(src[3] & 0x3Fu) << 4);
            const std::uint32_t t3 = static_cast<std::uint32_t>(src[3] >> 6) | (static_cast<std::uint32_t>(src[4]) << 2);
            u[i].c[4 * j + 0] = static_cast<std::int16_t>((t0 * 3329u + 512u) >> 10);
            u[i].c[4 * j + 1] = static_cast<std::int16_t>((t1 * 3329u + 512u) >> 10);
            u[i].c[4 * j + 2] = static_cast<std::int16_t>((t2 * 3329u + 512u) >> 10);
            u[i].c[4 * j + 3] = static_cast<std::int16_t>((t3 * 3329u + 512u) >> 10);
            src += 5;
        }
    }
#else
    const std::uint8_t* src = in960;
    for (std::size_t i = 0; i < kKemK; ++i) {
        for (std::size_t j = 0; j < 64; ++j) {
            const std::uint32_t t0 = static_cast<std::uint32_t>(src[0]) | (static_cast<std::uint32_t>(src[1] & 0x03u) << 8);
            const std::uint32_t t1 = static_cast<std::uint32_t>(src[1] >> 2) | (static_cast<std::uint32_t>(src[2] & 0x0Fu) << 6);
            const std::uint32_t t2 = static_cast<std::uint32_t>(src[2] >> 4) | (static_cast<std::uint32_t>(src[3] & 0x3Fu) << 4);
            const std::uint32_t t3 = static_cast<std::uint32_t>(src[3] >> 6) | (static_cast<std::uint32_t>(src[4]) << 2);
            u[i].c[4 * j + 0] = static_cast<std::int16_t>((t0 * 3329u + 512u) >> 10);
            u[i].c[4 * j + 1] = static_cast<std::int16_t>((t1 * 3329u + 512u) >> 10);
            u[i].c[4 * j + 2] = static_cast<std::int16_t>((t2 * 3329u + 512u) >> 10);
            u[i].c[4 * j + 3] = static_cast<std::int16_t>((t3 * 3329u + 512u) >> 10);
            src += 5;
        }
    }
#endif
}

void kem_encode_v4(std::uint8_t* out128, const KemPoly& v) noexcept {
#if (defined(__x86_64__) || defined(_M_X64)) && defined(__SSSE3__)
    if (x86_has_avx512f() && x86_has_avx512bw()) {
        kem_encode_v4_avx512(out128, v);
        return;
    }
    if (x86_has_avx2()) [[likely]] {
        kem_encode_v4_avx2(out128, v);
        return;
    }
#endif
#if defined(__aarch64__)
    static constexpr std::uint8_t kPack4[8] = {0, 4, 8, 12, 0, 0, 0, 0};
    const uint8x8_t vpack4 = vld1_u8(kPack4);
    const int32x4_t v1664 = vdupq_n_s32(1664);
    const int32x4_t vmul = vdupq_n_s32(645084);
    const uint32x4_t v0f = vdupq_n_u32(0x0Fu);
    for (std::size_t i = 0; i < 32; ++i) {
        const uint16x8_t c = kem_canon_neon(vld1q_s16(v.c + 8 * i));
        const int32x4_t n0 = vaddq_s32(vshlq_n_s32(vreinterpretq_s32_u32(vmovl_u16(vget_low_u16(c))), 4), v1664);
        const int32x4_t n1 = vaddq_s32(vshlq_n_s32(vreinterpretq_s32_u32(vmovl_high_u16(c)), 4), v1664);
        const uint32x4_t q0 = vandq_u32(vreinterpretq_u32_s32(vqdmulhq_s32(n0, vmul)), v0f);
        const uint32x4_t q1 = vandq_u32(vreinterpretq_u32_s32(vqdmulhq_s32(n1, vmul)), v0f);
        const uint32x4_t nib = vorrq_u32(vuzp1q_u32(q0, q1), vshlq_n_u32(vuzp2q_u32(q0, q1), 4));
        const uint8x8_t packed = vqtbl1_u8(vreinterpretq_u8_u32(nib), vpack4);
        const std::uint32_t w4 = vget_lane_u32(vreinterpret_u32_u8(packed), 0);
        std::memcpy(out128 + 4 * i, &w4, 4);
    }
#elif (defined(__x86_64__) || defined(_M_X64)) && defined(__SSSE3__)
    const __m128i zero = _mm_setzero_si128();
    const __m128i v1664 = _mm_set1_epi32(1664);
    const __m128i vmul = _mm_set1_epi32(1290168);
    const __m128i v0f64 = _mm_set_epi32(0, 0x0F, 0, 0x0F);
    auto pack4_nib = [&](__m128i n) noexcept -> std::uint16_t {
        const __m128i ev = _mm_and_si128(_mm_srli_epi64(_mm_mul_epu32(n, vmul), 32), v0f64);
        const __m128i od = _mm_and_si128(_mm_srli_epi64(_mm_mul_epu32(_mm_srli_epi64(n, 32), vmul), 32), v0f64);
        const __m128i nib = _mm_or_si128(ev, _mm_slli_epi64(od, 4));
        const std::uint32_t b0 = static_cast<std::uint32_t>(_mm_cvtsi128_si32(nib));
        const std::uint32_t b1 = static_cast<std::uint32_t>(_mm_cvtsi128_si32(_mm_srli_si128(nib, 8)));
        return static_cast<std::uint16_t>(b0 | (b1 << 8));
    };
    for (std::size_t i = 0; i < 32; ++i) {
        const __m128i c = kem_canon_sse(_mm_loadu_si128(reinterpret_cast<const __m128i*>(v.c + 8 * i)));
        const __m128i n0 = _mm_add_epi32(_mm_slli_epi32(_mm_unpacklo_epi16(c, zero), 4), v1664);
        const __m128i n1 = _mm_add_epi32(_mm_slli_epi32(_mm_unpackhi_epi16(c, zero), 4), v1664);
        const std::uint32_t w4 = static_cast<std::uint32_t>(pack4_nib(n0)) | (static_cast<std::uint32_t>(pack4_nib(n1)) << 16);
        std::memcpy(out128 + 4 * i, &w4, 4);
    }
#else
    for (std::size_t i = 0; i < 128; ++i) {
        const std::uint32_t t0 = kem_compress<4>(v.c[2 * i + 0]);
        const std::uint32_t t1 = kem_compress<4>(v.c[2 * i + 1]);
        out128[i] = static_cast<std::uint8_t>(t0 | (t1 << 4));
    }
#endif
}

void kem_decode_v4(KemPoly& v, const std::uint8_t* in128) noexcept {
#if (defined(__x86_64__) || defined(_M_X64)) && defined(__SSSE3__)
    if (x86_has_avx512f() && x86_has_avx512bw()) {
        kem_decode_v4_avx512(v, in128);
        return;
    }
    if (x86_has_avx2()) [[likely]] {
        kem_decode_v4_avx2(v, in128);
        return;
    }
#endif
#if defined(__aarch64__) || defined(__ARM_NEON)
    const uint8x16_t m0f = vdupq_n_u8(0x0Fu);
    const uint16x8_t vq = vdupq_n_u16(3329u);
    for (std::size_t i = 0; i < 8; ++i) {
        const uint8x16_t raw = vld1q_u8(in128 + i * 16);
        const uint8x16_t t0 = vandq_u8(raw, m0f);
        const uint8x16_t t1 = vshrq_n_u8(raw, 4);
        const uint8x16_t lo = vzip1q_u8(t0, t1);
        const uint8x16_t hi = vzip2q_u8(t0, t1);
        vst1q_s16(v.c + i * 32 + 0,  vreinterpretq_s16_u16(vrshrq_n_u16(vmulq_u16(vmovl_u8(vget_low_u8(lo)), vq), 4)));
        vst1q_s16(v.c + i * 32 + 8,  vreinterpretq_s16_u16(vrshrq_n_u16(vmulq_u16(vmovl_high_u8(lo), vq), 4)));
        vst1q_s16(v.c + i * 32 + 16, vreinterpretq_s16_u16(vrshrq_n_u16(vmulq_u16(vmovl_u8(vget_low_u8(hi)), vq), 4)));
        vst1q_s16(v.c + i * 32 + 24, vreinterpretq_s16_u16(vrshrq_n_u16(vmulq_u16(vmovl_high_u8(hi), vq), 4)));
    }
#elif (defined(__x86_64__) || defined(_M_X64)) && defined(__SSSE3__)
    const __m128i zero = _mm_setzero_si128();
    const __m128i m0f = _mm_set1_epi8(0x0F);
    const __m128i vq = _mm_set1_epi16(kKemQ);
    for (std::size_t i = 0; i < 8; ++i) {
        const __m128i raw = _mm_loadu_si128(reinterpret_cast<const __m128i*>(in128 + i * 16));
        const __m128i t0 = _mm_and_si128(raw, m0f);
        const __m128i t1 = _mm_and_si128(_mm_srli_epi16(raw, 4), m0f);
        const __m128i lo = _mm_unpacklo_epi8(t0, t1);
        const __m128i hi = _mm_unpackhi_epi8(t0, t1);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(v.c + i * 32 +  0), _mm_mulhrs_epi16(_mm_slli_epi16(_mm_unpacklo_epi8(lo, zero), 11), vq));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(v.c + i * 32 +  8), _mm_mulhrs_epi16(_mm_slli_epi16(_mm_unpackhi_epi8(lo, zero), 11), vq));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(v.c + i * 32 + 16), _mm_mulhrs_epi16(_mm_slli_epi16(_mm_unpacklo_epi8(hi, zero), 11), vq));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(v.c + i * 32 + 24), _mm_mulhrs_epi16(_mm_slli_epi16(_mm_unpackhi_epi8(hi, zero), 11), vq));
    }
#else
    for (std::size_t i = 0; i < 128; ++i) {
        const std::uint32_t t0 = in128[i] & 0x0Fu;
        const std::uint32_t t1 = in128[i] >> 4;
        v.c[2 * i + 0] = static_cast<std::int16_t>((t0 * 3329u + 8u) >> 4);
        v.c[2 * i + 1] = static_cast<std::int16_t>((t1 * 3329u + 8u) >> 4);
    }
#endif
}

void kem_msg_to_poly(KemPoly& p, std::span<const std::uint8_t, 32> msg) noexcept {
#if (defined(__x86_64__) || defined(_M_X64)) && defined(__SSSE3__)
    if (x86_has_avx512f() && x86_has_avx512bw()) {
        kem_msg_to_poly_avx512(p, msg);
        return;
    }
    if (x86_has_avx2()) [[likely]] {
        kem_msg_to_poly_avx2(p, msg);
        return;
    }
#endif
#if defined(__aarch64__) || defined(__ARM_NEON)
    // Branchless hardware NEON bit-test: 100% constant-time, eliminates 256 scalar asm barriers!
    static constexpr std::uint16_t kBitMasks[8] = {1u, 2u, 4u, 8u, 16u, 32u, 64u, 128u};
    const uint16x8_t vbits = vld1q_u16(kBitMasks);
    const uint16x8_t vhalf = vdupq_n_u16(1665u); // ceil(3329/2)
    for (std::size_t i = 0; i < 32; ++i) {
        const uint16x8_t vb = vdupq_n_u16(static_cast<std::uint16_t>(msg[i]));
        const uint16x8_t mask = vtstq_u16(vb, vbits);
        vst1q_s16(p.c + 8 * i, vreinterpretq_s16_u16(vandq_u16(mask, vhalf)));
    }
#elif defined(__x86_64__) || defined(_M_X64)
    const __m128i vbits = _mm_setr_epi16(1, 2, 4, 8, 16, 32, 64, 128);
    const __m128i vhalf = _mm_set1_epi16(1665);
    const __m128i vzero = _mm_setzero_si128();
    for (std::size_t i = 0; i < 32; ++i) {
        const __m128i vb = _mm_set1_epi16(static_cast<short>(msg[i]));
        const __m128i mask = _mm_cmpeq_epi16(_mm_and_si128(vb, vbits), vzero);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(p.c + 8 * i), _mm_andnot_si128(mask, vhalf));
    }
#else
    for (std::size_t i = 0; i < 32; ++i) {
        for (std::size_t j = 0; j < 8; ++j) {
            const std::uint32_t bit = (static_cast<std::uint32_t>(msg[i]) >> j) & 1u;
            const std::uint32_t mask = 0u - sec::ct_barrier_u32(bit);
            p.c[8 * i + j] = static_cast<std::int16_t>(mask & 1665u); // ceil(3329/2) = 1665
        }
    }
#endif
}

void kem_poly_to_msg(std::span<std::uint8_t, 32> msg, const KemPoly& p) noexcept {
#if (defined(__x86_64__) || defined(_M_X64)) && defined(__SSSE3__)
    if (x86_has_avx512f() && x86_has_avx512bw()) {
        kem_poly_to_msg_avx512(msg, p);
        return;
    }
    if (x86_has_avx2()) [[likely]] {
        kem_poly_to_msg_avx2(msg, p);
        return;
    }
#endif
#if defined(__aarch64__)
    static constexpr std::uint16_t kBitWeights[8] = {1, 2, 4, 8, 16, 32, 64, 128};
    const int16x8_t v20159 = vdupq_n_s16(20159);
    const int16x8_t vq = vdupq_n_s16(kKemQ);
    const int16x8_t v833 = vdupq_n_s16(833);
    const uint16x8_t vbits = vld1q_u16(kBitWeights);
    for (std::size_t i = 0; i < 32; ++i) {
        const int16x8_t v = vld1q_s16(p.c + 8 * i);
        // Centered residue r in [-1664, 1664]: Compress_1(r) == 1 iff |r| >= 833 (exact across all 65536 int16)!
        const int16x8_t t = vrshrq_n_s16(vqdmulhq_s16(v, v20159), 11);
        const int16x8_t r = vmlsq_s16(v, t, vq);
        const uint16x8_t mask = vcgeq_s16(vabsq_s16(r), v833);
        msg[i] = static_cast<std::uint8_t>(vaddvq_u16(vandq_u16(mask, vbits)));
    }
#elif (defined(__x86_64__) || defined(_M_X64)) && defined(__SSSE3__)
    // Centered residue r in [-1664, 1664]: Compress_1(r) == 1 iff |r| > 832; pack 16 coeffs -> 2 bytes via pmovmskb!
    const __m128i v832 = _mm_set1_epi16(832);
    for (std::size_t i = 0; i < 16; ++i) {
        const __m128i r0 = kem_center_sse(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p.c + 16 * i + 0)));
        const __m128i r1 = kem_center_sse(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p.c + 16 * i + 8)));
        const __m128i m0 = _mm_cmpgt_epi16(_mm_abs_epi16(r0), v832);
        const __m128i m1 = _mm_cmpgt_epi16(_mm_abs_epi16(r1), v832);
        const std::uint16_t bits = static_cast<std::uint16_t>(_mm_movemask_epi8(_mm_packs_epi16(m0, m1)));
        msg[2 * i + 0] = static_cast<std::uint8_t>(bits & 0xFFu);
        msg[2 * i + 1] = static_cast<std::uint8_t>(bits >> 8);
    }
#else
    for (std::size_t i = 0; i < 32; ++i) {
        std::uint8_t byte = 0;
        for (std::size_t j = 0; j < 8; ++j) {
            byte |= static_cast<std::uint8_t>(kem_compress<1>(p.c[8 * i + j]) << j);
        }
        msg[i] = byte;
    }
#endif
}

void kpke_encrypt_t_hat(
    const KemPoly t_hat[3],
    std::span<const std::uint8_t, 32> rho,
    std::span<const std::uint8_t, 32> m,
    std::span<const std::uint8_t, 32> coins,
    std::span<std::uint8_t, kMlKem768CtBytes> out_ct) noexcept {
    alignas(64) KemPoly at[3][3];
    kem_expand_matrix(rho, at, true);

    alignas(64) KemPoly y[3], e1[3], e2;
#if defined(__aarch64__)
#if !defined(__ARM_FEATURE_SHA3)
    if (arm64_has_sha3())
#endif
    {
        // On ARM64 FEAT_SHA3, 2x hybrid 3-way + 1x 1-way = 3 Keccak bursts vs 4!
        kem_sample_cbd2_x3(coins, 0, 1, 2, y[0], y[1], y[2]);
        kem_sample_cbd2_x3(coins, 3, 4, 5, e1[0], e1[1], e1[2]);
        kem_sample_cbd2_x1(coins, 6, e2);
    }
#if !defined(__ARM_FEATURE_SHA3)
    else {
        kem_sample_cbd2_x4(coins, 0, 1, 2, 3, y[0], y[1], y[2], e1[0]);
        kem_sample_cbd2_x3(coins, 4, 5, 6, e1[1], e1[2], e2);
    }
#endif
#else
#if defined(__x86_64__)
    if (x86_has_avx512f()) {
        // Single 8-way AVX-512 Keccak burst for all 7 noise polynomials (y[0..2], e1[0..2], e2)!
        static constexpr std::uint8_t kNonces7[7] = {0, 1, 2, 3, 4, 5, 6};
        KemPoly* const polys7[7] = {&y[0], &y[1], &y[2], &e1[0], &e1[1], &e1[2], &e2};
        kem_sample_cbd2_n_avx512(coins, kNonces7, polys7, 7);
    } else
#endif
    {
        kem_sample_cbd2_x4(coins, 0, 1, 2, 3, y[0], y[1], y[2], e1[0]);
        kem_sample_cbd2_x3(coins, 4, 5, 6, e1[1], e1[2], e2);
    }
#endif

    for (std::size_t i = 0; i < 3; ++i) kem_poly_ntt(y[i]);

    alignas(64) KemPoly u[3];
    kem_polyvec_dot3_x3(u, at, y);
    for (std::size_t i = 0; i < 3; ++i) {
        kem_poly_invntt(u[i]);
        kem_poly_add(u[i], u[i], e1[i]);
    }

    alignas(64) KemPoly v, mpoly;
    kem_polyvec_dot3(v, t_hat, y);
    kem_poly_invntt(v);
    kem_msg_to_poly(mpoly, m);
    kem_poly_add(v, v, e2);
    kem_poly_add(v, v, mpoly);

    kem_encode_u10(out_ct.data(), u);
    kem_encode_v4(out_ct.data() + 960, v);

    sec::secure_zero(y, sizeof(y));
    sec::secure_zero(e1, sizeof(e1));
    sec::secure_zero(&e2, sizeof(e2));
    sec::secure_zero(&mpoly, sizeof(mpoly));
}

void kpke_encrypt(
    std::span<const std::uint8_t, kMlKem768EkBytes> ek,
    std::span<const std::uint8_t, 32> m,
    std::span<const std::uint8_t, 32> coins,
    std::span<std::uint8_t, kMlKem768CtBytes> out_ct) noexcept {
    alignas(64) KemPoly t_hat[3];
    for (std::size_t i = 0; i < 3; ++i) kem_decode_12(t_hat[i], ek.data() + i * 384);
    const std::span<const std::uint8_t, 32> rho(ek.data() + 1152, 32);
    kpke_encrypt_t_hat(t_hat, rho, m, coins, out_ct);
}

// Single-pass FIPS 203 §7.2 encapsulation key validation + ByteDecode_12 (eliminates double unpack in Encaps!)
[[nodiscard]] bool kem_validate_and_decode_ek(
    std::span<const std::uint8_t, kMlKem768EkBytes> ek,
    KemPoly t_hat[3]) noexcept {
#if (defined(__x86_64__) || defined(_M_X64)) && defined(__SSSE3__)
    if (x86_has_avx512f() && x86_has_avx512bw()) {
        return kem_validate_and_decode_ek_avx512(ek, t_hat);
    }
    if (x86_has_avx2()) [[likely]] {
        return kem_validate_and_decode_ek_avx2(ek, t_hat);
    }
#endif
#if defined(__aarch64__)
    static constexpr std::uint8_t kIdx[16] = {
        0, 1,  1, 2,  3, 4,  4, 5,  6, 7,  7, 8,  9, 10,  10, 11
    };
    static constexpr std::int16_t kShift[8] = {0, -4, 0, -4, 0, -4, 0, -4};
    const uint8x16_t vidx = vld1q_u8(kIdx);
    const int16x8_t vshift = vld1q_s16(kShift);
    const uint16x8_t vmask = vdupq_n_u16(0x0FFFu);
    const uint16x8_t vq = vdupq_n_u16(static_cast<std::uint16_t>(kKemQ));
    uint16x8_t bad = vdupq_n_u16(0);
    for (std::size_t k = 0; k < 3; ++k) {
        const std::uint8_t* src = ek.data() + k * 384;
        for (std::size_t i = 0; i < 32; ++i) {
            const uint8x16_t raw = vld1q_u8(src + 12 * i);
            const uint16x8_t u = vandq_u16(vshlq_u16(vreinterpretq_u16_u8(vqtbl1q_u8(raw, vidx)), vshift), vmask);
            bad = vorrq_u16(bad, vcgeq_u16(u, vq));
            vst1q_s16(t_hat[k].c + 8 * i, vreinterpretq_s16_u16(u));
        }
    }
    return vmaxvq_u16(bad) == 0u;
#elif (defined(__x86_64__) || defined(_M_X64)) && defined(__SSSE3__)
    const __m128i vidx = _mm_setr_epi8(0, 1, 1, 2, 3, 4, 4, 5, 6, 7, 7, 8, 9, 10, 10, 11);
    const __m128i ev_mask = _mm_set1_epi32(0x00000FFF);
    const __m128i od_mul = _mm_setr_epi16(0, 1 << 12, 0, 1 << 12, 0, 1 << 12, 0, 1 << 12);
    const __m128i vq_m1 = _mm_set1_epi16(kKemQ - 1);
    __m128i bad = _mm_setzero_si128();
    for (std::size_t k = 0; k < 3; ++k) {
        const std::uint8_t* src = ek.data() + k * 384;
        for (std::size_t i = 0; i < 32; ++i) {
            const __m128i raw = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(src + 12 * i)), vidx);
            const __m128i u = _mm_or_si128(_mm_and_si128(raw, ev_mask), _mm_mulhi_epu16(raw, od_mul));
            bad = _mm_or_si128(bad, _mm_cmpgt_epi16(u, vq_m1));
            _mm_storeu_si128(reinterpret_cast<__m128i*>(t_hat[k].c + 8 * i), u);
        }
    }
    return _mm_movemask_epi8(bad) == 0;
#else
    for (std::size_t k = 0; k < 3; ++k) {
        const std::uint8_t* src = ek.data() + k * 384;
        for (std::size_t i = 0; i < 128; ++i) {
            const std::uint16_t c0 = static_cast<std::uint16_t>(src[3 * i + 0]) | (static_cast<std::uint16_t>(src[3 * i + 1] & 0x0Fu) << 8);
            const std::uint16_t c1 = static_cast<std::uint16_t>(src[3 * i + 1] >> 4) | (static_cast<std::uint16_t>(src[3 * i + 2]) << 4);
            if (c0 >= static_cast<std::uint16_t>(kKemQ) || c1 >= static_cast<std::uint16_t>(kKemQ)) return false;
            t_hat[k].c[2 * i + 0] = static_cast<std::int16_t>(c0);
            t_hat[k].c[2 * i + 1] = static_cast<std::int16_t>(c1);
        }
    }
    return true;
#endif
}

// Batched 2-way H(ek) = SHA3-256(ek[1184]) + J(z||ct) = SHAKE256(z[32]||ct[1088]) in 9 x2 perms (vs 18 1-way perms!)
void kem_decaps_hash_pair(
    std::span<const std::uint8_t, kMlKem768EkBytes> ek,
    std::span<const std::uint8_t, 32> z,
    std::span<const std::uint8_t, kMlKem768CtBytes> ct,
    std::array<std::uint8_t, 32>& out_h_ek,
    std::span<std::uint8_t, 32> out_k_bar) noexcept {
#if defined(__aarch64__)
#if !defined(__ARM_FEATURE_SHA3)
    if (arm64_has_sha3())
#endif
    {
        fsus_kem_decaps_hash_pair_arm64(ek.data(), z.data(), ct.data(), out_h_ek.data(), out_k_bar.data());
        return;
    }
#elif defined(__x86_64__)
    if (x86_has_avx512f()) {
        // Batched 2-way H(ek[1184]) (SHA3-256, 0x06) + J(z[32]||ct[1088]) (SHAKE256, 0x1F) in 9 AVX-512 perms!
        alignas(64) std::uint64_t st[200]{};
        alignas(16) std::uint8_t b0[136]{}, b1[136]{};
        // Block 0: ek[0..135] and z[0..31]||ct[0..103]
        std::memcpy(b1, z.data(), 32);
        std::memcpy(b1 + 32, ct.data(), 104);
        for (std::size_t w = 0; w < 17; ++w) {
            st[w * 8 + 0] ^= read_u64_le(ek.data() + w * 8);
            st[w * 8 + 1] ^= read_u64_le(b1 + w * 8);
        }
        fsus_keccak_f1600_x8_avx512(st);
        // Blocks 1..7 (7 full 136-byte blocks)
        for (std::size_t blk = 1; blk < 8; ++blk) {
            const std::uint8_t* p0 = ek.data() + blk * 136;
            const std::uint8_t* p1 = ct.data() + (blk * 136 - 32);
            for (std::size_t w = 0; w < 17; ++w) {
                st[w * 8 + 0] ^= read_u64_le(p0 + w * 8);
                st[w * 8 + 1] ^= read_u64_le(p1 + w * 8);
            }
            fsus_keccak_f1600_x8_avx512(st);
        }
        // Final block 8: ek[1088..1183] (96 B, 0x06) and ct[1056..1087] (32 B, 0x1F)
        std::memset(b0, 0, sizeof(b0));
        std::memset(b1, 0, sizeof(b1));
        std::memcpy(b0, ek.data() + 1088, 96);
        b0[96] = 0x06u;
        b0[135] = 0x80u;
        std::memcpy(b1, ct.data() + 1056, 32);
        b1[32] = 0x1Fu;
        b1[135] = 0x80u;
        for (std::size_t w = 0; w < 17; ++w) {
            st[w * 8 + 0] ^= read_u64_le(b0 + w * 8);
            st[w * 8 + 1] ^= read_u64_le(b1 + w * 8);
        }
        fsus_keccak_f1600_x8_avx512(st);
        for (std::size_t w = 0; w < 4; ++w) {
            write_u64_le(out_h_ek.data() + w * 8, st[w * 8 + 0]);
            write_u64_le(out_k_bar.data() + w * 8, st[w * 8 + 1]);
        }
        sec::secure_zero(st, sizeof(st));
        sec::secure_zero(b0, sizeof(b0));
        sec::secure_zero(b1, sizeof(b1));
        return;
    }
#endif
    out_h_ek = sha3_256(ek);
    alignas(16) std::uint8_t zct[32 + kMlKem768CtBytes];
    std::memcpy(zct, z.data(), 32);
    std::memcpy(zct + 32, ct.data(), kMlKem768CtBytes);
    shake256(zct, out_k_bar);
    sec::secure_zero(zct, sizeof(zct));
}

void kpke_decrypt(
    const std::uint8_t* dk_pke,
    std::span<const std::uint8_t, kMlKem768CtBytes> ct,
    std::span<std::uint8_t, 32> out_m) noexcept {
    alignas(64) KemPoly u[3], s_hat[3], v, su;
    kem_decode_u10(u, ct.data());
    kem_decode_v4(v, ct.data() + 960);
    for (std::size_t i = 0; i < 3; ++i) {
        kem_decode_12(s_hat[i], dk_pke + i * 384);
        kem_poly_ntt(u[i]);
    }
    kem_polyvec_dot3(su, s_hat, u);
    kem_poly_invntt(su);
    kem_poly_sub(v, v, su);
    kem_poly_to_msg(out_m, v);

    sec::secure_zero(s_hat, sizeof(s_hat));
    sec::secure_zero(&su, sizeof(su));
    sec::secure_zero(&v, sizeof(v));
}

} // namespace

bool ml_kem_768_validate_ek(std::span<const std::uint8_t, kMlKem768EkBytes> ek) noexcept {
    // FIPS 203 §7.2 encapsulation key modulus check: every 12-bit coefficient < 3329
#if (defined(__x86_64__) || defined(_M_X64)) && defined(__SSSE3__)
    if (x86_has_avx512f() && x86_has_avx512bw()) {
        return kem_validate_ek_avx512(ek);
    }
    if (x86_has_avx2()) [[likely]] {
        return kem_validate_ek_avx2(ek);
    }
#endif
#if defined(__aarch64__)
    static constexpr std::uint8_t kIdx[16] = {
        0, 1,  1, 2,  3, 4,  4, 5,  6, 7,  7, 8,  9, 10,  10, 11
    };
    static constexpr std::int16_t kShift[8] = {0, -4, 0, -4, 0, -4, 0, -4};
    const uint8x16_t vidx = vld1q_u8(kIdx);
    const int16x8_t vshift = vld1q_s16(kShift);
    const uint16x8_t vmask = vdupq_n_u16(0x0FFFu);
    const uint16x8_t vq = vdupq_n_u16(static_cast<std::uint16_t>(kKemQ));
    uint16x8_t bad = vdupq_n_u16(0);
    // ek has 1184 bytes (1152 coeff bytes + 32 rho bytes), so 16-byte loads at 12*i (max 1140+16=1156 < 1184) are always in-bounds!
    for (std::size_t i = 0; i < 1152; i += 12) {
        const uint8x16_t raw = vld1q_u8(ek.data() + i);
        const uint16x8_t u = vandq_u16(vshlq_u16(vreinterpretq_u16_u8(vqtbl1q_u8(raw, vidx)), vshift), vmask);
        bad = vorrq_u16(bad, vcgeq_u16(u, vq));
    }
    return vmaxvq_u16(bad) == 0u;
#elif (defined(__x86_64__) || defined(_M_X64)) && defined(__SSSE3__)
    const __m128i vidx = _mm_setr_epi8(0, 1, 1, 2, 3, 4, 4, 5, 6, 7, 7, 8, 9, 10, 10, 11);
    const __m128i ev_mask = _mm_set1_epi32(0x00000FFF);
    const __m128i od_mul = _mm_setr_epi16(0, 1 << 12, 0, 1 << 12, 0, 1 << 12, 0, 1 << 12);
    const __m128i vq_m1 = _mm_set1_epi16(kKemQ - 1);
    __m128i bad = _mm_setzero_si128();
    for (std::size_t i = 0; i < 1152; i += 12) {
        const __m128i raw = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(ek.data() + i)), vidx);
        const __m128i u = _mm_or_si128(_mm_and_si128(raw, ev_mask), _mm_mulhi_epu16(raw, od_mul));
        bad = _mm_or_si128(bad, _mm_cmpgt_epi16(u, vq_m1));
    }
    return _mm_movemask_epi8(bad) == 0;
#else
    for (std::size_t i = 0; i < 1152; i += 3) {
        const std::uint16_t c0 = static_cast<std::uint16_t>(ek[i]) | (static_cast<std::uint16_t>(ek[i + 1] & 0x0Fu) << 8);
        const std::uint16_t c1 = static_cast<std::uint16_t>(ek[i + 1] >> 4) | (static_cast<std::uint16_t>(ek[i + 2]) << 4);
        if (c0 >= static_cast<std::uint16_t>(kKemQ) || c1 >= static_cast<std::uint16_t>(kKemQ)) {
            return false;
        }
    }
    return true;
#endif
}

MlKem768KeyPair ml_kem_768_keygen_internal(
    std::span<const std::uint8_t, 32> d,
    std::span<const std::uint8_t, 32> z) noexcept {
    MlKem768KeyPair kp{};

    // (rho, sigma) = G(d || 0x03) per FIPS 203 Alg 13 line 1
    sec::SecretBytes<33> d_dom{};
    std::memcpy(d_dom.data(), d.data(), 32);
    d_dom[32] = static_cast<std::uint8_t>(kKemK);
    auto g = sha3_512(d_dom.cspan());
    std::array<std::uint8_t, 32> rho{};
    sec::SecretBytes<32> sigma{};
    std::memcpy(rho.data(), g.data(), 32);
    std::memcpy(sigma.data(), g.data() + 32, 32);
    sec::secure_zero(g);

    alignas(64) KemPoly A[3][3];
    kem_expand_matrix(rho, A, false);

    alignas(64) KemPoly s[3], e[3];
#if defined(__aarch64__)
#if !defined(__ARM_FEATURE_SHA3)
    if (arm64_has_sha3())
#endif
    {
        // On ARM64 FEAT_SHA3, 2x hybrid 3-way = 2 Keccak bursts vs 3!
        kem_sample_cbd2_x3(sigma.cspan(), 0, 1, 2, s[0], s[1], s[2]);
        kem_sample_cbd2_x3(sigma.cspan(), 3, 4, 5, e[0], e[1], e[2]);
    }
#if !defined(__ARM_FEATURE_SHA3)
    else {
        kem_sample_cbd2_x4(sigma.cspan(), 0, 1, 2, 3, s[0], s[1], s[2], e[0]);
        kem_sample_cbd2_x2(sigma.cspan(), 4, 5, e[1], e[2]);
    }
#endif
#else
#if defined(__x86_64__)
    if (x86_has_avx512f()) {
        // Single 8-way AVX-512 Keccak burst for all 6 keygen noise polynomials (s[0..2], e[0..2])!
        static constexpr std::uint8_t kNonces6[6] = {0, 1, 2, 3, 4, 5};
        KemPoly* const polys6[6] = {&s[0], &s[1], &s[2], &e[0], &e[1], &e[2]};
        kem_sample_cbd2_n_avx512(sigma.cspan(), kNonces6, polys6, 6);
    } else
#endif
    {
        kem_sample_cbd2_x4(sigma.cspan(), 0, 1, 2, 3, s[0], s[1], s[2], e[0]);
        kem_sample_cbd2_x2(sigma.cspan(), 4, 5, e[1], e[2]);
    }
#endif

    for (std::size_t i = 0; i < 3; ++i) {
        kem_poly_ntt(s[i]);
        kem_poly_ntt(e[i]);
    }

    // Encode dk_PKE = ByteEncode_12(s_hat) before converting copy of s to Montgomery for A*s
    for (std::size_t i = 0; i < 3; ++i) {
        kem_encode_12(kp.dk.data() + i * 384, s[i]);
        kem_poly_to_mont(s[i]);
    }

    alignas(64) KemPoly t_hat[3];
    kem_polyvec_dot3_x3(t_hat, A, s);
    for (std::size_t i = 0; i < 3; ++i) {
        kem_poly_add(t_hat[i], t_hat[i], e[i]);
        kem_encode_12(kp.ek.data() + i * 384, t_hat[i]);
    }
    std::memcpy(kp.ek.data() + 1152, rho.data(), 32);

    // dk = dk_PKE (1152) || ek (1184) || H(ek) (32) || z (32) = 2400 B
    std::memcpy(kp.dk.data() + 1152, kp.ek.data(), kMlKem768EkBytes);
    const auto h_ek = sha3_256(kp.ek);
    std::memcpy(kp.dk.data() + 2336, h_ek.data(), 32);
    std::memcpy(kp.dk.data() + 2368, z.data(), 32);

    sec::secure_zero(s, sizeof(s));
    sec::secure_zero(e, sizeof(e));
    return kp;
}

std::optional<MlKem768EncapsResult> ml_kem_768_encaps_internal(
    std::span<const std::uint8_t, kMlKem768EkBytes> ek,
    std::span<const std::uint8_t, 32> m) noexcept {
    alignas(64) KemPoly t_hat[3];
    if (!kem_validate_and_decode_ek(ek, t_hat)) return std::nullopt;

    const auto h_ek = sha3_256(ek);
    sec::SecretBytes<64> mh{};
    std::memcpy(mh.data(), m.data(), 32);
    std::memcpy(mh.data() + 32, h_ek.data(), 32);
    auto kr = sha3_512(mh.cspan());

    MlKem768EncapsResult res{};
    std::memcpy(res.ss.data(), kr.data(), 32);
    sec::SecretBytes<32> r_coins{};
    std::memcpy(r_coins.data(), kr.data() + 32, 32);
    sec::secure_zero(kr);

    const std::span<const std::uint8_t, 32> rho(ek.data() + 1152, 32);
    kpke_encrypt_t_hat(t_hat, rho, m, r_coins.cspan(), res.ct);
    return res;
}

bool ml_kem_768_decaps_internal(
    std::span<const std::uint8_t, kMlKem768DkBytes> dk,
    std::span<const std::uint8_t, kMlKem768CtBytes> ct,
    std::span<std::uint8_t, kMlKem768SsBytes> out_ss) noexcept {
    const std::span<const std::uint8_t, kMlKem768EkBytes> ek(dk.data() + 1152, kMlKem768EkBytes);
    const std::span<const std::uint8_t, 32> h_stored(dk.data() + 2336, 32);
    const std::span<const std::uint8_t, 32> z(dk.data() + 2368, 32);

    // FIPS 203 §7.3 H(ek) check + implicit rejection key K_bar = J(z || ct) batched 2-way (9 perms vs 18)!
    std::array<std::uint8_t, 32> h_calc{};
    sec::SecretBytes<32> k_bar{};
    kem_decaps_hash_pair(ek, z, ct, h_calc, k_bar.span());
    if (!sec::ct_equal(h_calc, h_stored)) {
        sec::secure_zero(out_ss);
        return false;
    }

    sec::SecretBytes<32> m_prime{};
    kpke_decrypt(dk.data(), ct, m_prime.span());

    sec::SecretBytes<64> mh{};
    std::memcpy(mh.data(), m_prime.data(), 32);
    std::memcpy(mh.data() + 32, h_stored.data(), 32);
    auto kr_prime = sha3_512(mh.cspan());

    sec::SecretBytes<32> k_prime{};
    sec::SecretBytes<32> r_prime{};
    std::memcpy(k_prime.data(), kr_prime.data(), 32);
    std::memcpy(r_prime.data(), kr_prime.data() + 32, 32);
    sec::secure_zero(kr_prime);

    // Re-encrypt and compare c == c' in strictly constant time (SIMD vectorized 1088 = 68 x 16 B)
    std::array<std::uint8_t, kMlKem768CtBytes> ct_prime{};
    kpke_encrypt(ek, m_prime.cspan(), r_prime.cspan(), ct_prime);

    std::uint32_t diff = 0;
#if defined(__aarch64__) || defined(__ARM_NEON)
    uint8x16_t vacc = vdupq_n_u8(0);
    for (std::size_t i = 0; i < kMlKem768CtBytes; i += 16) {
        vacc = vorrq_u8(vacc, veorq_u8(vld1q_u8(ct.data() + i), vld1q_u8(ct_prime.data() + i)));
    }
    diff = static_cast<std::uint32_t>(vmaxvq_u8(vacc));
#elif defined(__x86_64__) || defined(_M_X64)
    __m128i vacc = _mm_setzero_si128();
    for (std::size_t i = 0; i < kMlKem768CtBytes; i += 16) {
        const __m128i a = _mm_loadu_si128(reinterpret_cast<const __m128i*>(ct.data() + i));
        const __m128i b = _mm_loadu_si128(reinterpret_cast<const __m128i*>(ct_prime.data() + i));
        vacc = _mm_or_si128(vacc, _mm_xor_si128(a, b));
    }
    diff = static_cast<std::uint32_t>(_mm_movemask_epi8(_mm_cmpeq_epi8(vacc, _mm_setzero_si128())) ^ 0xFFFFu);
#else
    for (std::size_t i = 0; i < kMlKem768CtBytes; ++i) {
        diff |= static_cast<std::uint32_t>(ct[i] ^ ct_prime[i]);
    }
#endif
    const std::uint32_t eq_mask = sec::ct_is_zero_u32(diff);

    std::memcpy(out_ss.data(), k_bar.data(), 32);
    sec::ct_cmov_bytes(out_ss.data(), k_prime.data(), 32, eq_mask);
    sec::secure_zero(ct_prime);
    return true;
}

MlKem768KeyPair ml_kem_768_keygen() {
    sec::SecretBytes<32> d{};
    sec::SecretBytes<32> z{};
    drbg::fill_random(d.span());
    drbg::fill_random(z.span());
    auto kp = ml_kem_768_keygen_internal(d.cspan(), z.cspan());

    // FIPS 140-3 Pair-Wise Consistency Test (PCT) on every newly generated keypair
    sec::SecretBytes<32> pct_m{};
    drbg::fill_random(pct_m.span());
    auto enc = ml_kem_768_encaps_internal(kp.ek, pct_m.cspan());
    sec::SecretBytes<32> dec_ss{};
    if (!enc || !ml_kem_768_decaps_internal(kp.dk.cspan(), enc->ct, dec_ss.span()) ||
        !sec::ct_equal(enc->ss.cspan(), dec_ss.cspan())) {
        kp.dk.wipe();
        throw std::runtime_error("FIPS 140-3 PCT failed for ML-KEM-768 key generation.");
    }
    return kp;
}

std::optional<MlKem768EncapsResult> ml_kem_768_encaps(std::span<const std::uint8_t, kMlKem768EkBytes> ek) {
    sec::SecretBytes<32> m{};
    drbg::fill_random(m.span());
    return ml_kem_768_encaps_internal(ek, m.cspan());
}

std::optional<sec::SecretBytes<kMlKem768SsBytes>> ml_kem_768_decaps(
    std::span<const std::uint8_t, kMlKem768DkBytes> dk,
    std::span<const std::uint8_t, kMlKem768CtBytes> ct) noexcept {
    sec::SecretBytes<kMlKem768SsBytes> ss{};
    if (!ml_kem_768_decaps_internal(dk, ct, ss.span())) {
        return std::nullopt;
    }
    return ss;
}

} // namespace fsus::pqc
