module;

#if defined(__aarch64__) || defined(__ARM_NEON)
#include <arm_neon.h>
#endif
#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#include <cpuid.h>
#endif
#if defined(__aarch64__) && !defined(__ARM_FEATURE_SHA3)
#if defined(__APPLE__)
#include <sys/sysctl.h>
#elif defined(__linux__)
#include <sys/auxv.h>
#endif
#endif

module fsus.pqc;

import std;
import fsus.types;
import fsus.secure_mem;
import fsus.drbg;

#if defined(__aarch64__)
extern "C" void fsus_mldsa_ntt_arm64(std::int32_t a[256], const std::int32_t* zetas, const std::int32_t* zetas_qinv) noexcept;
extern "C" void fsus_mldsa_ntt_out_arm64(
    std::int32_t dst[256], const std::int32_t src[256],
    const std::int32_t* zetas, const std::int32_t* zetas_qinv) noexcept;
extern "C" void fsus_mldsa_ntt_with_qinv_arm64(
    std::int32_t a[256], std::int32_t a_qinv[256],
    const std::int32_t* zetas, const std::int32_t* zetas_qinv) noexcept;
extern "C" void fsus_mldsa_invntt_arm64(std::int32_t a[256], const std::int32_t* inv_zetas, const std::int32_t* inv_zetas_qinv) noexcept;
extern "C" void fsus_mldsa_pointwise_acc_arm64(std::int32_t r[256], const std::int32_t a[256], const std::int32_t b[256], int acc) noexcept;
extern "C" void fsus_mldsa_pointwise_premul_arm64(
    std::int32_t r[256], const std::int32_t a[256], const std::int32_t c[256], const std::int32_t c_qinv[256]) noexcept;
extern "C" void fsus_mldsa_pointwise_c_invntt_arm64(
    std::int32_t out[256], const std::int32_t a[256], const std::int32_t c[256],
    const std::int32_t c_qinv[256], const std::int32_t* inv_zetas, const std::int32_t* inv_zetas_qinv) noexcept;
extern "C" int fsus_mldsa_pointwise_c_invntt_chknorm_arm64(
    std::int32_t out[256], const std::int32_t a[256], const std::int32_t c[256],
    const std::int32_t c_qinv[256], const std::int32_t* inv_zetas,
    const std::int32_t* inv_zetas_qinv, std::int32_t bound) noexcept;
extern "C" int fsus_mldsa_pointwise_c_invntt_add_chknorm_arm64(
    std::int32_t out[256], const std::int32_t a[256], const std::int32_t c[256],
    const std::int32_t c_qinv[256], const std::int32_t add_src[256], std::int32_t bound,
    const std::int32_t* inv_zetas, const std::int32_t* inv_zetas_qinv) noexcept;
extern "C" int fsus_mldsa_pointwise_c_invntt_sub_chknorm_arm64(
    std::int32_t out_sub_lhs[256], std::int32_t scratch[256], const std::int32_t a[256],
    const std::int32_t c[256], const std::int32_t c_qinv[256], std::int32_t bound,
    const std::int32_t* inv_zetas, const std::int32_t* inv_zetas_qinv) noexcept;
extern "C" void fsus_mldsa_invntt_decompose_pack_w1_arm64(
    std::int32_t w[256], std::int32_t w0[256], std::uint8_t out_w1_128[128],
    const std::int32_t* inv_zetas, const std::int32_t* inv_zetas_qinv) noexcept;
extern "C" void fsus_mldsa_invntt_use_hint_pack_w1_arm64(
    std::int32_t w[256], const std::uint8_t hints[256], std::uint8_t out_w1_128[128],
    const std::int32_t* inv_zetas, const std::int32_t* inv_zetas_qinv) noexcept;
extern "C" void fsus_mldsa_polyvec_dot5_arm64(std::int32_t r[256], const std::int32_t a[5][256], const std::int32_t b[5][256]) noexcept;
extern "C" void fsus_mldsa_polyvec_dot5_x2_arm64(
    std::int32_t r0[256], std::int32_t r1[256],
    const std::int32_t a0[5][256], const std::int32_t a1[5][256], const std::int32_t b[5][256]) noexcept;
extern "C" void fsus_mldsa_polyvec_dot5_sub_arm64(
    std::int32_t r[256], const std::int32_t a[5][256], const std::int32_t b[5][256],
    const std::int32_t c[256], const std::int32_t t1[256]) noexcept;
extern "C" void fsus_mldsa_polyvec_dot5_sub_x2_arm64(
    std::int32_t r0[256], std::int32_t r1[256],
    const std::int32_t a0[5][256], const std::int32_t a1[5][256], const std::int32_t b[5][256],
    const std::int32_t c[256], const std::int32_t t1_0[256], const std::int32_t t1_1[256]) noexcept;
struct DsaMask640X3Args {
    const std::uint8_t* rho_pp;
    std::uint8_t* out0;
    std::uint8_t* out1;
    std::uint8_t* out2;
    std::uint32_t kappa0;
    std::uint32_t kappa1;
    std::uint32_t kappa2;
    std::uint32_t pad;
};
static_assert(sizeof(DsaMask640X3Args) == 48);
extern "C" void fsus_shake256_x3_mask640_arm64(const DsaMask640X3Args* args) noexcept;
extern "C" void fsus_shake256_832_to_48_arm64(const std::uint8_t in832[832], std::uint8_t out48[48]) noexcept;
extern "C" void fsus_shake256_48_to_136_arm64(const std::uint8_t in48[48], std::uint8_t out136[136]) noexcept;
extern "C" void fsus_shake256_x2_mask640_arm64(
    const std::uint8_t rho_pp[64], std::uint16_t kappa0, std::uint16_t kappa1,
    std::uint8_t out0[640], std::uint8_t out1[640]) noexcept;
extern "C" void fsus_shake256_x1_mask640_arm64(
    const std::uint8_t rho_pp[64], std::uint16_t kappa, std::uint8_t out[640]) noexcept;
struct DsaShake128X3Args {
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
static_assert(sizeof(DsaShake128X3Args) == 64);
extern "C" void fsus_shake128_x3_nblocks_arm64(const void* args) noexcept;
extern "C" void fsus_keccak_f1600_arm64(std::uint64_t state[25]) noexcept;
extern "C" void fsus_shake128_x2_nblocks_arm64(
    const std::uint8_t rho[32], std::uint16_t ij0, std::uint16_t ij1,
    std::uint8_t* out0, std::uint8_t* out1, std::uint64_t state_out[50], std::uint32_t nblocks) noexcept;
extern "C" void fsus_keccak_f1600_x2_arm64(std::uint64_t state_x2[50]) noexcept;
#endif
#if defined(__x86_64__)
extern "C" void fsus_keccak_f1600_x8_avx512(std::uint64_t state_x8[200]) noexcept;
extern "C" void fsus_mldsa_ntt_avx2(std::int32_t a[256], const std::int32_t* zetas) noexcept;
extern "C" void fsus_mldsa_ntt_out_avx2(std::int32_t dst[256], const std::int32_t src[256], const std::int32_t* zetas) noexcept;
extern "C" void fsus_mldsa_invntt_avx2(std::int32_t a[256], const std::int32_t* inv_zetas) noexcept;
extern "C" void fsus_mldsa_pointwise_invntt_avx2(
    std::int32_t out[256], const std::int32_t a[256], const std::int32_t c[256],
    const std::int32_t* inv_zetas) noexcept;
extern "C" void fsus_mldsa_invntt_decompose_pack_w1_avx2(
    std::int32_t w[256], std::int32_t w0[256], std::uint8_t out_w1_128[128],
    const std::int32_t* inv_zetas) noexcept;
extern "C" int fsus_mldsa_pointwise_invntt_chknorm_avx2(
    std::int32_t out[256], const std::int32_t a[256], const std::int32_t c[256],
    const std::int32_t* inv_zetas, std::int32_t bound) noexcept;
extern "C" int fsus_mldsa_pointwise_invntt_add_chknorm_avx2(
    std::int32_t out[256], const std::int32_t a[256], const std::int32_t c[256],
    const std::int32_t add_src[256], const std::int32_t* inv_zetas, std::int32_t bound) noexcept;
extern "C" int fsus_mldsa_pointwise_invntt_sub_chknorm_avx2(
    std::int32_t lhs[256], std::int32_t scratch[256], const std::int32_t a[256],
    const std::int32_t c[256], const std::int32_t* inv_zetas, std::int32_t bound) noexcept;
extern "C" void fsus_mldsa_pointwise_acc_avx2(std::int32_t r[256], const std::int32_t a[256], const std::int32_t b[256], int acc) noexcept;
extern "C" void fsus_mldsa_polyvec_dot5_avx2(std::int32_t r[256], const std::int32_t a[5][256], const std::int32_t b[5][256]) noexcept;
extern "C" void fsus_mldsa_polyvec_dot5_x2_avx2(
    std::int32_t r0[256], std::int32_t r1[256],
    const std::int32_t a0[5][256], const std::int32_t a1[5][256], const std::int32_t b[5][256]) noexcept;
extern "C" void fsus_mldsa_polyvec_dot5_sub_avx2(
    std::int32_t r[256], const std::int32_t a[5][256], const std::int32_t b[5][256],
    const std::int32_t c[256], const std::int32_t t1[256]) noexcept;
extern "C" void fsus_mldsa_polyvec_dot5_sub_x2_avx2(
    std::int32_t r0[256], std::int32_t r1[256],
    const std::int32_t a0[5][256], const std::int32_t a1[5][256], const std::int32_t b[5][256],
    const std::int32_t c[256], const std::int32_t t1_0[256], const std::int32_t t1_1[256]) noexcept;
#endif

namespace fsus::pqc {

namespace {

#if defined(__aarch64__) && !defined(__ARM_FEATURE_SHA3)
[[nodiscard]] bool dsa_arm64_has_sha3() noexcept {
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
[[nodiscard]] inline bool dsa_x86_is_amd() noexcept {
    static const bool amd = []() noexcept -> bool {
        unsigned a = 0, b = 0, c = 0, d = 0;
        if (!__get_cpuid(0, &a, &b, &c, &d)) return false;
        return b == 0x68747541u && d == 0x69746e65u && c == 0x444d4163u;
    }();
    return amd;
}

[[nodiscard]] inline bool dsa_x86_has_avx2() noexcept {
#if defined(__AVX2__)
    return true;
#else
    static const bool ok = []() noexcept -> bool {
        __builtin_cpu_init();
        return __builtin_cpu_supports("avx2") != 0;
    }();
    return ok;
#endif
}

[[nodiscard]] inline bool dsa_x86_has_avx512f() noexcept {
#if defined(__AVX512F__)
    return true;
#else
    static const bool ok = []() noexcept -> bool {
        __builtin_cpu_init();
        return __builtin_cpu_supports("avx512f") != 0;
    }();
    return ok;
#endif
}
#endif

// FIPS 204 ML-DSA-65 exact parameters
constexpr std::int32_t  kDsaQ       = 8380417;
constexpr std::uint32_t kDsaQInv    = 58728449u; // q * qinv = 1 mod 2^32
constexpr std::int32_t  kDsaMontF   = 41978;     // 256^-1 * 2^64 mod q
constexpr std::size_t   kDsaK       = 6;
constexpr std::size_t   kDsaL       = 5;
constexpr std::int32_t  kDsaEta     = 4;
constexpr std::size_t   kDsaTau     = 49;
constexpr std::int32_t  kDsaBeta    = 196;       // tau * eta
constexpr std::int32_t  kDsaGamma1  = 524288;    // 2^19
constexpr std::int32_t  kDsaGamma2  = 261888;    // (q - 1) / 32
constexpr std::size_t   kDsaOmega   = 55;
constexpr std::size_t   kDsaCTilde  = 48;        // 2 * lambda / 8 = 384 / 8

consteval int bitrev8(int x) noexcept {
    int r = 0;
    for (int i = 0; i < 8; ++i) r = (r << 1) | ((x >> i) & 1);
    return r;
}

consteval std::int64_t dsa_powmod(std::int64_t a, int e, std::int64_t m) noexcept {
    std::int64_t r = 1;
    while (e > 0) {
        if (e & 1) r = (r * a) % m;
        a = (a * a) % m;
        e >>= 1;
    }
    return r;
}

struct DsaTables {
    alignas(64) std::array<std::int32_t, 256> zetas{};
    alignas(64) std::array<std::int32_t, 256> zetas_qinv{};
    alignas(64) std::array<std::int32_t, 256> inv_zetas{};
    alignas(64) std::array<std::int32_t, 256> inv_zetas_qinv{};
};

consteval DsaTables build_dsa_tables() noexcept {
    DsaTables t{};
    for (int i = 0; i < 256; ++i) {
        std::int64_t z = (dsa_powmod(1753, bitrev8(i), kDsaQ) * (1LL << 32)) % kDsaQ;
        if (z > kDsaQ / 2) z -= kDsaQ;
        t.zetas[static_cast<std::size_t>(i)] = static_cast<std::int32_t>(z);
        t.zetas_qinv[static_cast<std::size_t>(i)] = static_cast<std::int32_t>(static_cast<std::uint32_t>(z) * kDsaQInv);
    }
    std::size_t idx = 0;
    for (int k = 255; k >= 1; --k) {
        const std::int32_t nz = -t.zetas[static_cast<std::size_t>(k)];
        t.inv_zetas[idx] = nz;
        t.inv_zetas_qinv[idx] = static_cast<std::int32_t>(static_cast<std::uint32_t>(nz) * kDsaQInv);
        ++idx;
    }
    t.inv_zetas[255] = kDsaMontF;
    t.inv_zetas_qinv[255] = static_cast<std::int32_t>(static_cast<std::uint32_t>(kDsaMontF) * kDsaQInv);
    // Fuse last-stage InvNTT (len=128) -zetas[1] with final scale kDsaMontF (saves 128 Mont muls/InvNTT!)
    {
        const std::int64_t prod = static_cast<std::int64_t>(-t.zetas[1]) * kDsaMontF;
        const std::int32_t red_t = static_cast<std::int32_t>(static_cast<std::uint32_t>(prod) * kDsaQInv);
        std::int32_t f_z1 = static_cast<std::int32_t>((prod - static_cast<std::int64_t>(red_t) * kDsaQ) >> 32);
        if (f_z1 > kDsaQ / 2) f_z1 -= kDsaQ;
        if (f_z1 < -kDsaQ / 2) f_z1 += kDsaQ;
        t.inv_zetas[254] = f_z1;
        t.inv_zetas_qinv[254] = static_cast<std::int32_t>(static_cast<std::uint32_t>(f_z1) * kDsaQInv);
    }
    return t;
}

constexpr DsaTables kDsaTbl = build_dsa_tables();

[[maybe_unused]] [[nodiscard]] inline std::int32_t dsa_mont_reduce(std::int64_t a) noexcept {
    const std::int32_t t = static_cast<std::int32_t>(static_cast<std::uint32_t>(a) * kDsaQInv);
    return static_cast<std::int32_t>((a - static_cast<std::int64_t>(t) * kDsaQ) >> 32);
}

// Reduce32: brings any int32_t a <= 2^31 - 2^22 into [-6283009, 6283008]
[[nodiscard]] inline std::int32_t dsa_reduce32(std::int32_t a) noexcept {
    const std::int32_t t = (a + (1 << 22)) >> 23;
    return a - t * kDsaQ;
}

// Constant-time canonical freeze into [0, q - 1]
[[nodiscard]] inline std::int32_t dsa_freeze(std::int32_t a) noexcept {
    std::int32_t r = dsa_reduce32(a);
    r += (r >> 31) & kDsaQ;
    r -= kDsaQ;
    r += (r >> 31) & kDsaQ;
    return r;
}

#if defined(__x86_64__)
inline bool dsa_has_ifma() noexcept {
    // Full signing/verification improved on Intel family 6 model 0xAD.
    // Verify improved on Intel family 6 model 0xCF with no signing regression.
    // The same IFMA kernels were slower on the tested AMD host. Default
    // unknown microarchitectures to the established AVX2/scalar paths.
    static const bool enabled = []() noexcept {
        __builtin_cpu_init();
        if (!__builtin_cpu_supports("avx2") || !__builtin_cpu_supports("avx512f") ||
            !__builtin_cpu_supports("avx512ifma")) return false;
        unsigned a, b, c, d;
        if (!__get_cpuid(0, &a, &b, &c, &d) ||
            b != 0x756e6547u || d != 0x49656e69u || c != 0x6c65746eu) return false;
        if (!__get_cpuid(1, &a, &b, &c, &d)) return false;
        const auto family = (a >> 8) & 0xfu;
        const auto model = ((a >> 4) & 0xfu) | ((a >> 12) & 0xf0u);
        return family == 6u && (model == 0xadu || model == 0xcfu);
    }();
    return enabled;
}

// Signed Montgomery reduction with a biased, unsigned IFMA correction.
// For t = signed_low32(x*z*qinv), the low 52 bits of m are
// (t + 2^31) << 20. Subtracting the high product with q cancels the
// identical bias on x*z. The two products have the same low 32 bits.
__attribute__((target("avx512f,avx512ifma"), always_inline))
inline __m512i dsa_mul_ifma(__m512i x, __m512i z, __m512i zinv) noexcept {
    const auto m = _mm512_madd52lo_epu64(_mm512_set1_epi64(1LL << 51), x, _mm512_slli_epi64(zinv, 20));
    const auto hi = _mm512_madd52hi_epu64(_mm512_setzero_si512(), m, _mm512_set1_epi64(kDsaQ));
    const auto product = _mm512_add_epi64(_mm512_mul_epi32(x, z), _mm512_set1_epi64(std::int64_t{kDsaQ} << 31));
    return _mm512_sub_epi64(_mm512_srai_epi64(product, 32), hi);
}

template<int Len, bool Inverse>
__attribute__((target("avx512f,avx512ifma"), always_inline))
inline void dsa_stage(__m512i (&rows)[16], int half) noexcept {
    constexpr auto& zetas = Inverse ? kDsaTbl.inv_zetas : kDsaTbl.zetas;
    constexpr auto& inverses = Inverse ? kDsaTbl.inv_zetas_qinv : kDsaTbl.zetas_qinv;
    constexpr int base = Inverse ? 256 - 256 / Len : 128 / Len;
    constexpr int step = Len < 8 ? 8 : Len;
    // The final three short layers pack several independent butterflies in
    // each vector. Indices and twiddles depend only on the public layer.
    static constexpr auto idx = [] {
        std::array<std::array<std::int64_t, 8>, 4> v{};
        for (int i = 0; i < 8; ++i) {
            // A short layer consumes its predecessor's packed pairs directly.
            constexpr int prev = Inverse ? Len / 2 : Len * 2;
            const auto packed = [](int j) {
                if constexpr (prev == 0 || prev >= 8) return j;
                else return (j / prev % 2) * 8 + j / (2 * prev) * prev + j % prev;
            };
            const int j = i / Len * 2 * Len + i % Len;
            v[0][i] = packed(j);
            v[1][i] = packed(j + Len);
            v[2][i] = (i / Len % 2) * 8 + i / (2 * Len) * Len + i % Len;
            v[3][i] = v[2][i] + 4;
        }
        return v;
    }();
    #pragma clang loop unroll(full)
    for (int n = 0; n < 64; n += 8) {
        const int i = half * 64 + n;
        const int j = (n / step * 2 * step + n % step) / 8;
        const auto lo = rows[j], hi = rows[j + step / 8];
        __m512i z, zi, a = lo, b = hi;
        if constexpr (Len < 8) {
            a = _mm512_permutex2var_epi64(lo, _mm512_loadu_si512(idx[0].data()), hi);
            b = _mm512_permutex2var_epi64(lo, _mm512_loadu_si512(idx[1].data()), hi);
            static constexpr auto factors = [] {
                std::array<std::array<std::int32_t, 128>, 2> t{};
                for (int n = 0; n < 128; ++n) {
                    const int k = base + n / Len;
                    t[0][n] = Inverse ? kDsaTbl.inv_zetas[k] : kDsaTbl.zetas[k];
                    t[1][n] = Inverse ? kDsaTbl.inv_zetas_qinv[k] : kDsaTbl.zetas_qinv[k];
                }
                return t;
            }();
            z = _mm512_cvtepi32_epi64(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(factors[0].data() + i)));
            zi = _mm512_cvtepi32_epi64(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(factors[1].data() + i)));
        } else {
            z = _mm512_set1_epi64(zetas[base + i / Len]);
            zi = _mm512_set1_epi64(inverses[base + i / Len]);
        }
        if constexpr (Inverse) {
            const auto diff = _mm512_sub_epi64(a, b);
            a = _mm512_add_epi64(a, b);
            b = dsa_mul_ifma(diff, z, zi);
        } else {
            const auto m = dsa_mul_ifma(b, z, zi);
            b = _mm512_sub_epi64(a, m);
            a = _mm512_add_epi64(a, m);
        }
        auto u = a, v = b;
        if constexpr (Len == (Inverse ? 4 : 1)) {
            u = _mm512_permutex2var_epi64(a, _mm512_loadu_si512(idx[2].data()), b);
            v = _mm512_permutex2var_epi64(a, _mm512_loadu_si512(idx[3].data()), b);
        }
        rows[j] = u;
        rows[j + step / 8] = v;
    }
}

template<bool Inverse>
__attribute__((target("avx512f,avx512ifma")))
void dsa_ntt_ifma(std::int32_t* dst, const std::int32_t* src) noexcept {
    // The outermost butterflies span both halves. Keep each independent
    // 128-coefficient half in widened lanes for the remaining seven layers.
    auto outer = [](std::int32_t* out, const std::int32_t* in) __attribute__((target("avx512f,avx512ifma"), always_inline)) {
        for (int i = 0; i < 128; i += 8) {
            auto a = _mm512_cvtepi32_epi64(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(in + i)));
            auto b = _mm512_cvtepi32_epi64(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(in + i + 128)));
            if constexpr (Inverse) {
                const auto d = _mm512_sub_epi64(a, b);
                a = dsa_mul_ifma(_mm512_add_epi64(a, b), _mm512_set1_epi64(kDsaTbl.inv_zetas[255]),
                                 _mm512_set1_epi64(kDsaTbl.inv_zetas_qinv[255]));
                b = dsa_mul_ifma(d, _mm512_set1_epi64(kDsaTbl.inv_zetas[254]),
                                 _mm512_set1_epi64(kDsaTbl.inv_zetas_qinv[254]));
            } else {
                const auto m = dsa_mul_ifma(b, _mm512_set1_epi64(kDsaTbl.zetas[1]), _mm512_set1_epi64(kDsaTbl.zetas_qinv[1]));
                b = _mm512_sub_epi64(a, m);
                a = _mm512_add_epi64(a, m);
            }
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(out + i), _mm512_cvtepi64_epi32(a));
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(out + i + 128), _mm512_cvtepi64_epi32(b));
        }
    };
    if constexpr (!Inverse) outer(dst, src);
    #pragma clang loop unroll(disable)
    for (int h = 0; h < 2; ++h) {
        __m512i rows[16];
        for (int j = 0; j < 16; ++j)
            rows[j] = _mm512_cvtepi32_epi64(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(
                (Inverse ? src : dst) + h * 128 + j * 8)));
        dsa_stage<Inverse ? 1 : 64, Inverse>(rows, h);
        dsa_stage<Inverse ? 2 : 32, Inverse>(rows, h);
        dsa_stage<Inverse ? 4 : 16, Inverse>(rows, h);
        dsa_stage<8, Inverse>(rows, h);
        dsa_stage<Inverse ? 16 : 4, Inverse>(rows, h);
        dsa_stage<Inverse ? 32 : 2, Inverse>(rows, h);
        dsa_stage<Inverse ? 64 : 1, Inverse>(rows, h);
        for (int j = 0; j < 16; ++j)
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + h * 128 + j * 8), _mm512_cvtepi64_epi32(rows[j]));
    }
    if constexpr (Inverse) outer(dst, dst);
}

#endif

void dsa_poly_ntt(std::int32_t a[256]) noexcept {
#if defined(__aarch64__)
    fsus_mldsa_ntt_arm64(a, kDsaTbl.zetas.data(), kDsaTbl.zetas_qinv.data());
#else
#if defined(__x86_64__)
    if (dsa_has_ifma()) return dsa_ntt_ifma<false>(a, a);
    if (dsa_x86_has_avx2()) [[likely]] {
        fsus_mldsa_ntt_avx2(a, kDsaTbl.zetas.data());
        return;
    }
#endif
    std::size_t k = 0;
    for (std::size_t len = 128; len >= 1; len >>= 1) {
        for (std::size_t start = 0; start < 256; start += 2 * len) {
            const std::int32_t z = kDsaTbl.zetas[++k];
            for (std::size_t j = start; j < start + len; ++j) {
                const std::int32_t t = dsa_mont_reduce(static_cast<std::int64_t>(z) * a[j + len]);
                a[j + len] = a[j] - t;
                a[j] = a[j] + t;
            }
        }
    }
#endif
}

void dsa_poly_invntt(std::int32_t a[256]) noexcept {
#if defined(__aarch64__)
    fsus_mldsa_invntt_arm64(a, kDsaTbl.inv_zetas.data(), kDsaTbl.inv_zetas_qinv.data());
#else
#if defined(__x86_64__)
    if (dsa_has_ifma()) return dsa_ntt_ifma<true>(a, a);
    if (dsa_x86_has_avx2()) [[likely]] {
        fsus_mldsa_invntt_avx2(a, kDsaTbl.inv_zetas.data());
        return;
    }
#endif
    std::size_t k = 256;
    for (std::size_t len = 1; len < 256; len <<= 1) {
        for (std::size_t start = 0; start < 256; start += 2 * len) {
            const std::int32_t z = -kDsaTbl.zetas[--k];
            for (std::size_t j = start; j < start + len; ++j) {
                const std::int32_t t = a[j];
                a[j] = t + a[j + len];
                a[j + len] = dsa_mont_reduce(static_cast<std::int64_t>(z) * (t - a[j + len]));
            }
        }
    }
    for (int i = 0; i < 256; ++i) {
        a[i] = dsa_mont_reduce(static_cast<std::int64_t>(kDsaMontF) * a[i]);
    }
#endif
}

#if defined(__x86_64__)
__attribute__((target("avx512f"), noinline))
void dsa_poly_pointwise_acc_avx512(std::int32_t r[256], const std::int32_t a[256], const std::int32_t b[256], bool acc) noexcept {
    const __m512i q = _mm512_set1_epi32(kDsaQ);
    const __m512i qinv = _mm512_set1_epi32(static_cast<int>(kDsaQInv));
    for (int i = 0; i < 256; i += 16) {
        const __m512i va = _mm512_loadu_si512(a + i);
        const __m512i vb = _mm512_loadu_si512(b + i);
        const __m512i even_prod = _mm512_mul_epi32(va, vb);
        const __m512i odd_prod = _mm512_mul_epi32(_mm512_srli_epi64(va, 32), _mm512_srli_epi64(vb, 32));
        const __m512i even_t = _mm512_mul_epi32(even_prod, qinv);
        const __m512i odd_t = _mm512_mul_epi32(odd_prod, qinv);
        const __m512i even = _mm512_srli_epi64(_mm512_sub_epi64(even_prod, _mm512_mul_epi32(even_t, q)), 32);
        const __m512i odd = _mm512_srli_epi64(_mm512_sub_epi64(odd_prod, _mm512_mul_epi32(odd_t, q)), 32);
        __m512i out = _mm512_or_si512(even, _mm512_slli_epi64(odd, 32));
        if (acc) out = _mm512_add_epi32(out, _mm512_loadu_si512(r + i));
        _mm512_storeu_si512(r + i, out);
    }
    _mm256_zeroupper();
}
#endif

[[maybe_unused]] void dsa_poly_pointwise_acc(std::int32_t r[256], const std::int32_t a[256], const std::int32_t b[256], bool acc) noexcept {
#if defined(__aarch64__)
    fsus_mldsa_pointwise_acc_arm64(r, a, b, acc ? 1 : 0);
#else
#if defined(__x86_64__)
    if (dsa_x86_has_avx512f()) {
        dsa_poly_pointwise_acc_avx512(r, a, b, acc);
        return;
    }
    if (dsa_x86_has_avx2()) [[likely]] {
        fsus_mldsa_pointwise_acc_avx2(r, a, b, acc ? 1 : 0);
        return;
    }
#endif
    for (int i = 0; i < 256; ++i) {
        const std::int32_t prod = dsa_mont_reduce(static_cast<std::int64_t>(a[i]) * b[i]);
        r[i] = acc ? (r[i] + prod) : prod;
    }
#endif
}

void dsa_poly_ntt_out(std::int32_t dst[256], const std::int32_t src[256]) noexcept {
#if defined(__aarch64__)
    fsus_mldsa_ntt_out_arm64(dst, src, kDsaTbl.zetas.data(), kDsaTbl.zetas_qinv.data());
#else
#if defined(__x86_64__)
    if (dsa_has_ifma()) return dsa_ntt_ifma<false>(dst, src);
    if (dsa_x86_has_avx2()) [[likely]] {
        fsus_mldsa_ntt_out_avx2(dst, src, kDsaTbl.zetas.data());
        return;
    }
#endif
    std::memcpy(dst, src, 256 * sizeof(std::int32_t));
    dsa_poly_ntt(dst);
#endif
}

[[maybe_unused]] inline void dsa_poly_precompute_qinv(std::int32_t c_qinv[256], const std::int32_t c[256]) noexcept {
#if defined(__aarch64__)
    const int32x4_t vqinv = vdupq_n_s32(static_cast<std::int32_t>(kDsaQInv));
    for (int i = 0; i < 256; i += 8) {
        vst1q_s32(c_qinv + i + 0, vmulq_s32(vld1q_s32(c + i + 0), vqinv));
        vst1q_s32(c_qinv + i + 4, vmulq_s32(vld1q_s32(c + i + 4), vqinv));
    }
#else
    (void)c_qinv;
    (void)c;
#endif
}

inline void dsa_poly_ntt_with_qinv(std::int32_t a[256], std::int32_t a_qinv[256]) noexcept {
#if defined(__aarch64__)
    fsus_mldsa_ntt_with_qinv_arm64(a, a_qinv, kDsaTbl.zetas.data(), kDsaTbl.zetas_qinv.data());
#else
    dsa_poly_ntt(a);
    dsa_poly_precompute_qinv(a_qinv, a);
#endif
}

[[maybe_unused]] inline void dsa_poly_pointwise_c(
    std::int32_t r[256], const std::int32_t a[256],
    const std::int32_t c[256], const std::int32_t c_qinv[256]) noexcept {
#if defined(__aarch64__)
    fsus_mldsa_pointwise_premul_arm64(r, a, c, c_qinv);
#else
    (void)c_qinv;
    dsa_poly_pointwise_acc(r, c, a, false);
#endif
}

[[maybe_unused]] inline void dsa_poly_pointwise_c_invntt(
    std::int32_t out[256], const std::int32_t a[256],
    const std::int32_t c[256], const std::int32_t c_qinv[256]) noexcept {
#if defined(__aarch64__)
    fsus_mldsa_pointwise_c_invntt_arm64(out, a, c, c_qinv, kDsaTbl.inv_zetas.data(), kDsaTbl.inv_zetas_qinv.data());
#else
#if defined(__x86_64__)
    if (dsa_has_ifma()) {
        dsa_poly_pointwise_c(out, a, c, c_qinv);
        dsa_ntt_ifma<true>(out, out);
        return;
    }
    if (dsa_x86_has_avx512f()) {
        dsa_poly_pointwise_c(out, a, c, c_qinv);
        dsa_poly_invntt(out);
        return;
    }
    // The fused AVX2 pointwise/invNTT head stayed slightly slower on EPYC 7763.
    if (dsa_x86_has_avx2() && !dsa_x86_is_amd()) [[likely]] {
        fsus_mldsa_pointwise_invntt_avx2(out, a, c, kDsaTbl.inv_zetas.data());
        return;
    }
#endif
    dsa_poly_pointwise_c(out, a, c, c_qinv);
    dsa_poly_invntt(out);
#endif
}

#if defined(__x86_64__)
[[gnu::target("avx512f")]] inline __m512i dsa_mont_reduce_avx512(__m512i even, __m512i odd) noexcept {
    const __m512i q = _mm512_set1_epi32(kDsaQ);
    const __m512i qinv = _mm512_set1_epi32(static_cast<int>(kDsaQInv));
    const __m512i even_t = _mm512_mul_epi32(even, qinv);
    const __m512i odd_t = _mm512_mul_epi32(odd, qinv);
    const __m512i even_r = _mm512_srli_epi64(_mm512_sub_epi64(even, _mm512_mul_epi32(even_t, q)), 32);
    const __m512i odd_r = _mm512_srli_epi64(_mm512_sub_epi64(odd, _mm512_mul_epi32(odd_t, q)), 32);
    return _mm512_or_si512(even_r, _mm512_slli_epi64(odd_r, 32));
}

[[gnu::target("avx512f")]] inline void dsa_dot5_acc_avx512(
    __m512i& even, __m512i& odd, const std::int32_t* a, const std::int32_t* b) noexcept {
    const __m512i va = _mm512_loadu_si512(a);
    const __m512i vb = _mm512_loadu_si512(b);
    even = _mm512_add_epi64(even, _mm512_mul_epi32(va, vb));
    odd = _mm512_add_epi64(odd, _mm512_mul_epi32(_mm512_srli_epi64(va, 32), _mm512_srli_epi64(vb, 32)));
}

[[gnu::target("avx512f"), gnu::noinline]]
void dsa_polyvec_dot5_avx512(
    std::int32_t r[256], const std::int32_t a_row[5][256], const std::int32_t b_vec[5][256]) noexcept {
    for (int i = 0; i < 256; i += 16) {
        __m512i even = _mm512_setzero_si512();
        __m512i odd = _mm512_setzero_si512();
        for (int j = 0; j < 5; ++j) dsa_dot5_acc_avx512(even, odd, a_row[j] + i, b_vec[j] + i);
        _mm512_storeu_si512(r + i, dsa_mont_reduce_avx512(even, odd));
    }
    _mm256_zeroupper();
}

[[gnu::target("avx512f"), gnu::noinline]]
void dsa_polyvec_dot5_x2_avx512(
    std::int32_t r0[256], std::int32_t r1[256],
    const std::int32_t a0[5][256], const std::int32_t a1[5][256],
    const std::int32_t b_vec[5][256]) noexcept {
    for (int i = 0; i < 256; i += 16) {
        __m512i even0 = _mm512_setzero_si512();
        __m512i odd0 = _mm512_setzero_si512();
        __m512i even1 = _mm512_setzero_si512();
        __m512i odd1 = _mm512_setzero_si512();
        for (int j = 0; j < 5; ++j) {
            const __m512i vb = _mm512_loadu_si512(b_vec[j] + i);
            const __m512i vb_odd = _mm512_srli_epi64(vb, 32);
            const __m512i va0 = _mm512_loadu_si512(a0[j] + i);
            const __m512i va1 = _mm512_loadu_si512(a1[j] + i);
            even0 = _mm512_add_epi64(even0, _mm512_mul_epi32(va0, vb));
            odd0 = _mm512_add_epi64(odd0, _mm512_mul_epi32(_mm512_srli_epi64(va0, 32), vb_odd));
            even1 = _mm512_add_epi64(even1, _mm512_mul_epi32(va1, vb));
            odd1 = _mm512_add_epi64(odd1, _mm512_mul_epi32(_mm512_srli_epi64(va1, 32), vb_odd));
        }
        _mm512_storeu_si512(r0 + i, dsa_mont_reduce_avx512(even0, odd0));
        _mm512_storeu_si512(r1 + i, dsa_mont_reduce_avx512(even1, odd1));
    }
    _mm256_zeroupper();
}

[[gnu::target("avx512f"), gnu::noinline]]
void dsa_polyvec_dot5_sub_avx512(
    std::int32_t r[256], const std::int32_t a_row[5][256], const std::int32_t b_vec[5][256],
    const std::int32_t c[256], const std::int32_t t1[256]) noexcept {
    for (int i = 0; i < 256; i += 16) {
        __m512i even = _mm512_setzero_si512();
        __m512i odd = _mm512_setzero_si512();
        for (int j = 0; j < 5; ++j) dsa_dot5_acc_avx512(even, odd, a_row[j] + i, b_vec[j] + i);
        const __m512i vc = _mm512_loadu_si512(c + i);
        const __m512i vt = _mm512_loadu_si512(t1 + i);
        even = _mm512_sub_epi64(even, _mm512_mul_epi32(vc, vt));
        odd = _mm512_sub_epi64(odd, _mm512_mul_epi32(_mm512_srli_epi64(vc, 32), _mm512_srli_epi64(vt, 32)));
        _mm512_storeu_si512(r + i, dsa_mont_reduce_avx512(even, odd));
    }
    _mm256_zeroupper();
}

[[gnu::target("avx512f"), gnu::noinline]]
void dsa_polyvec_dot5_sub_x2_avx512(
    std::int32_t r0[256], std::int32_t r1[256],
    const std::int32_t a0[5][256], const std::int32_t a1[5][256],
    const std::int32_t b_vec[5][256], const std::int32_t c[256],
    const std::int32_t t1_0[256], const std::int32_t t1_1[256]) noexcept {
    for (int i = 0; i < 256; i += 16) {
        __m512i even0 = _mm512_setzero_si512();
        __m512i odd0 = _mm512_setzero_si512();
        __m512i even1 = _mm512_setzero_si512();
        __m512i odd1 = _mm512_setzero_si512();
        for (int j = 0; j < 5; ++j) {
            const __m512i vb = _mm512_loadu_si512(b_vec[j] + i);
            const __m512i vb_odd = _mm512_srli_epi64(vb, 32);
            const __m512i va0 = _mm512_loadu_si512(a0[j] + i);
            const __m512i va1 = _mm512_loadu_si512(a1[j] + i);
            even0 = _mm512_add_epi64(even0, _mm512_mul_epi32(va0, vb));
            odd0 = _mm512_add_epi64(odd0, _mm512_mul_epi32(_mm512_srli_epi64(va0, 32), vb_odd));
            even1 = _mm512_add_epi64(even1, _mm512_mul_epi32(va1, vb));
            odd1 = _mm512_add_epi64(odd1, _mm512_mul_epi32(_mm512_srli_epi64(va1, 32), vb_odd));
        }
        const __m512i vc = _mm512_loadu_si512(c + i);
        const __m512i vc_odd = _mm512_srli_epi64(vc, 32);
        const __m512i vt0 = _mm512_loadu_si512(t1_0 + i);
        const __m512i vt1 = _mm512_loadu_si512(t1_1 + i);
        even0 = _mm512_sub_epi64(even0, _mm512_mul_epi32(vc, vt0));
        odd0 = _mm512_sub_epi64(odd0, _mm512_mul_epi32(vc_odd, _mm512_srli_epi64(vt0, 32)));
        even1 = _mm512_sub_epi64(even1, _mm512_mul_epi32(vc, vt1));
        odd1 = _mm512_sub_epi64(odd1, _mm512_mul_epi32(vc_odd, _mm512_srli_epi64(vt1, 32)));
        _mm512_storeu_si512(r0 + i, dsa_mont_reduce_avx512(even0, odd0));
        _mm512_storeu_si512(r1 + i, dsa_mont_reduce_avx512(even1, odd1));
    }
    _mm256_zeroupper();
}
#endif

// Fused 5-way lazy 64-bit dot product: r = mont_reduce(sum_{j=0..4} a_row[j] * b_vec[j]), output in (-q, q)!
void dsa_polyvec_dot5(std::int32_t r[256], const std::int32_t a_row[5][256], const std::int32_t b_vec[5][256]) noexcept {
#if defined(__aarch64__)
    fsus_mldsa_polyvec_dot5_arm64(r, a_row, b_vec);
#else
#if defined(__x86_64__)
    if (dsa_x86_has_avx512f()) {
        dsa_polyvec_dot5_avx512(r, a_row, b_vec);
        return;
    }
    if (dsa_x86_has_avx2()) [[likely]] {
        fsus_mldsa_polyvec_dot5_avx2(r, a_row, b_vec);
        return;
    }
#endif
    for (int i = 0; i < 256; ++i) {
        std::int64_t acc = static_cast<std::int64_t>(a_row[0][i]) * b_vec[0][i] +
                           static_cast<std::int64_t>(a_row[1][i]) * b_vec[1][i] +
                           static_cast<std::int64_t>(a_row[2][i]) * b_vec[2][i] +
                           static_cast<std::int64_t>(a_row[3][i]) * b_vec[3][i] +
                           static_cast<std::int64_t>(a_row[4][i]) * b_vec[4][i];
        r[i] = dsa_mont_reduce(acc);
    }
#endif
}

inline void dsa_polyvec_dot5_x2(
    std::int32_t r0[256], std::int32_t r1[256],
    const std::int32_t a0[5][256], const std::int32_t a1[5][256],
    const std::int32_t b_vec[5][256]) noexcept {
#if defined(__aarch64__)
    fsus_mldsa_polyvec_dot5_x2_arm64(r0, r1, a0, a1, b_vec);
#else
#if defined(__x86_64__)
    if (dsa_x86_has_avx512f()) {
        dsa_polyvec_dot5_x2_avx512(r0, r1, a0, a1, b_vec);
        return;
    }
    if (dsa_x86_has_avx2()) [[likely]] {
        fsus_mldsa_polyvec_dot5_x2_avx2(r0, r1, a0, a1, b_vec);
        return;
    }
#endif
    dsa_polyvec_dot5(r0, a0, b_vec);
    dsa_polyvec_dot5(r1, a1, b_vec);
#endif
}

// Fused 6-term verify row: r = mont_reduce(sum_{j=0..4} a_row[j] * b_vec[j] - c * t1), output in (-q, q)!
[[maybe_unused]] void dsa_polyvec_dot5_sub(
    std::int32_t r[256], const std::int32_t a_row[5][256], const std::int32_t b_vec[5][256],
    const std::int32_t c[256], const std::int32_t t1[256]) noexcept {
#if defined(__aarch64__)
    fsus_mldsa_polyvec_dot5_sub_arm64(r, a_row, b_vec, c, t1);
#else
#if defined(__x86_64__)
    if (dsa_x86_has_avx512f()) {
        dsa_polyvec_dot5_sub_avx512(r, a_row, b_vec, c, t1);
        return;
    }
    if (dsa_x86_has_avx2()) [[likely]] {
        fsus_mldsa_polyvec_dot5_sub_avx2(r, a_row, b_vec, c, t1);
        return;
    }
#endif
    for (int i = 0; i < 256; ++i) {
        std::int64_t acc = static_cast<std::int64_t>(a_row[0][i]) * b_vec[0][i] +
                           static_cast<std::int64_t>(a_row[1][i]) * b_vec[1][i] +
                           static_cast<std::int64_t>(a_row[2][i]) * b_vec[2][i] +
                           static_cast<std::int64_t>(a_row[3][i]) * b_vec[3][i] +
                           static_cast<std::int64_t>(a_row[4][i]) * b_vec[4][i] -
                           static_cast<std::int64_t>(c[i]) * t1[i];
        r[i] = dsa_mont_reduce(acc);
    }
#endif
}

inline void dsa_polyvec_dot5_sub_x2(
    std::int32_t r0[256], std::int32_t r1[256],
    const std::int32_t a0[5][256], const std::int32_t a1[5][256],
    const std::int32_t b_vec[5][256], const std::int32_t c[256],
    const std::int32_t t1_0[256], const std::int32_t t1_1[256]) noexcept {
#if defined(__aarch64__)
    fsus_mldsa_polyvec_dot5_sub_x2_arm64(r0, r1, a0, a1, b_vec, c, t1_0, t1_1);
#else
#if defined(__x86_64__)
    if (dsa_x86_has_avx512f()) {
        dsa_polyvec_dot5_sub_x2_avx512(r0, r1, a0, a1, b_vec, c, t1_0, t1_1);
        return;
    }
    if (dsa_x86_has_avx2()) [[likely]] {
        fsus_mldsa_polyvec_dot5_sub_x2_avx2(r0, r1, a0, a1, b_vec, c, t1_0, t1_1);
        return;
    }
#endif
    dsa_polyvec_dot5_sub(r0, a0, b_vec, c, t1_0);
    dsa_polyvec_dot5_sub(r1, a1, b_vec, c, t1_1);
#endif
}

#if defined(__x86_64__) || defined(_M_X64)
[[gnu::target("avx2")]] inline __m256i dsa_reduce32_avx2(__m256i v) noexcept {
    const __m256i vq = _mm256_set1_epi32(kDsaQ);
    const __m256i vhalf = _mm256_set1_epi32(1 << 22);
    const __m256i t = _mm256_srai_epi32(_mm256_add_epi32(v, vhalf), 23);
    return _mm256_sub_epi32(v, _mm256_mullo_epi32(t, vq));
}

[[gnu::target("avx2")]] void dsa_poly_reduce_avx2(std::int32_t a[256]) noexcept {
    for (int i = 0; i < 256; i += 16) {
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(a + i),
                            dsa_reduce32_avx2(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(a + i))));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(a + i + 8),
                            dsa_reduce32_avx2(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(a + i + 8))));
    }
    _mm256_zeroupper();
}

[[gnu::target("avx2")]] [[nodiscard]] bool dsa_poly_reduce_chknorm_avx2(std::int32_t a[256], std::int32_t bound) noexcept {
    const __m256i vbound_m1 = _mm256_set1_epi32(bound - 1);
    __m256i acc = _mm256_setzero_si256();
    for (int i = 0; i < 256; i += 16) {
        const __m256i r0 = dsa_reduce32_avx2(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(a + i)));
        const __m256i r1 = dsa_reduce32_avx2(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(a + i + 8)));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(a + i), r0);
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(a + i + 8), r1);
        acc = _mm256_or_si256(acc, _mm256_cmpgt_epi32(_mm256_abs_epi32(r0), vbound_m1));
        acc = _mm256_or_si256(acc, _mm256_cmpgt_epi32(_mm256_abs_epi32(r1), vbound_m1));
    }
    const bool bad = _mm256_movemask_epi8(acc) != 0;
    _mm256_zeroupper();
    return bad;
}

[[gnu::target("avx2")]] [[nodiscard]] bool dsa_poly_add_reduce_chknorm_avx2(
    std::int32_t dst[256], const std::int32_t a[256], const std::int32_t b[256], std::int32_t bound) noexcept {
    const __m256i vbound_m1 = _mm256_set1_epi32(bound - 1);
    __m256i acc = _mm256_setzero_si256();
    for (int i = 0; i < 256; i += 16) {
        const __m256i r0 = dsa_reduce32_avx2(_mm256_add_epi32(
            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(a + i)),
            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(b + i))));
        const __m256i r1 = dsa_reduce32_avx2(_mm256_add_epi32(
            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(a + i + 8)),
            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(b + i + 8))));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + i), r0);
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + i + 8), r1);
        acc = _mm256_or_si256(acc, _mm256_cmpgt_epi32(_mm256_abs_epi32(r0), vbound_m1));
        acc = _mm256_or_si256(acc, _mm256_cmpgt_epi32(_mm256_abs_epi32(r1), vbound_m1));
    }
    const bool bad = _mm256_movemask_epi8(acc) != 0;
    _mm256_zeroupper();
    return bad;
}

[[gnu::target("avx2")]] [[nodiscard]] bool dsa_poly_sub_reduce_chknorm_avx2(
    std::int32_t dst[256], const std::int32_t a[256], const std::int32_t b[256], std::int32_t bound) noexcept {
    const __m256i vbound_m1 = _mm256_set1_epi32(bound - 1);
    __m256i acc = _mm256_setzero_si256();
    for (int i = 0; i < 256; i += 16) {
        const __m256i r0 = dsa_reduce32_avx2(_mm256_sub_epi32(
            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(a + i)),
            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(b + i))));
        const __m256i r1 = dsa_reduce32_avx2(_mm256_sub_epi32(
            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(a + i + 8)),
            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(b + i + 8))));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + i), r0);
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + i + 8), r1);
        acc = _mm256_or_si256(acc, _mm256_cmpgt_epi32(_mm256_abs_epi32(r0), vbound_m1));
        acc = _mm256_or_si256(acc, _mm256_cmpgt_epi32(_mm256_abs_epi32(r1), vbound_m1));
    }
    const bool bad = _mm256_movemask_epi8(acc) != 0;
    _mm256_zeroupper();
    return bad;
}

[[gnu::target("avx2")]] [[nodiscard]] bool dsa_poly_chknorm_avx2(const std::int32_t a[256], std::int32_t bound) noexcept {
    const __m256i vbound_m1 = _mm256_set1_epi32(bound - 1);
    __m256i acc = _mm256_setzero_si256();
    for (int i = 0; i < 256; i += 16) {
        const __m256i v0 = _mm256_abs_epi32(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(a + i)));
        const __m256i v1 = _mm256_abs_epi32(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(a + i + 8)));
        acc = _mm256_or_si256(acc, _mm256_cmpgt_epi32(v0, vbound_m1));
        acc = _mm256_or_si256(acc, _mm256_cmpgt_epi32(v1, vbound_m1));
    }
    const bool bad = _mm256_movemask_epi8(acc) != 0;
    _mm256_zeroupper();
    return bad;
}

[[gnu::target("avx512f")]] inline __m512i dsa_reduce32_avx512(__m512i v) noexcept {
    const __m512i vq = _mm512_set1_epi32(kDsaQ);
    const __m512i vhalf = _mm512_set1_epi32(1 << 22);
    const __m512i t = _mm512_srai_epi32(_mm512_add_epi32(v, vhalf), 23);
    return _mm512_sub_epi32(v, _mm512_mullo_epi32(t, vq));
}

[[gnu::target("avx512f")]] void dsa_poly_reduce_avx512(std::int32_t a[256]) noexcept {
    for (int i = 0; i < 256; i += 16) {
        _mm512_storeu_si512(a + i, dsa_reduce32_avx512(_mm512_loadu_si512(a + i)));
    }
    _mm256_zeroupper();
}

[[gnu::target("avx512f")]] [[nodiscard]] bool dsa_poly_reduce_chknorm_avx512(
    std::int32_t a[256], std::int32_t bound) noexcept {
    const __m512i vbound_m1 = _mm512_set1_epi32(bound - 1);
    __mmask16 bad = 0;
    for (int i = 0; i < 256; i += 16) {
        const __m512i r = dsa_reduce32_avx512(_mm512_loadu_si512(a + i));
        _mm512_storeu_si512(a + i, r);
        bad = static_cast<__mmask16>(bad | _mm512_cmpgt_epi32_mask(_mm512_abs_epi32(r), vbound_m1));
    }
    _mm256_zeroupper();
    return bad != 0;
}

[[gnu::target("avx512f")]] [[nodiscard]] bool dsa_poly_add_reduce_chknorm_avx512(
    std::int32_t dst[256], const std::int32_t a[256], const std::int32_t b[256], std::int32_t bound) noexcept {
    const __m512i vbound_m1 = _mm512_set1_epi32(bound - 1);
    __mmask16 bad = 0;
    for (int i = 0; i < 256; i += 16) {
        const __m512i r = dsa_reduce32_avx512(_mm512_add_epi32(_mm512_loadu_si512(a + i), _mm512_loadu_si512(b + i)));
        _mm512_storeu_si512(dst + i, r);
        bad = static_cast<__mmask16>(bad | _mm512_cmpgt_epi32_mask(_mm512_abs_epi32(r), vbound_m1));
    }
    _mm256_zeroupper();
    return bad != 0;
}

[[gnu::target("avx512f")]] [[nodiscard]] bool dsa_poly_sub_reduce_chknorm_avx512(
    std::int32_t dst[256], const std::int32_t a[256], const std::int32_t b[256], std::int32_t bound) noexcept {
    const __m512i vbound_m1 = _mm512_set1_epi32(bound - 1);
    __mmask16 bad = 0;
    for (int i = 0; i < 256; i += 16) {
        const __m512i r = dsa_reduce32_avx512(_mm512_sub_epi32(_mm512_loadu_si512(a + i), _mm512_loadu_si512(b + i)));
        _mm512_storeu_si512(dst + i, r);
        bad = static_cast<__mmask16>(bad | _mm512_cmpgt_epi32_mask(_mm512_abs_epi32(r), vbound_m1));
    }
    _mm256_zeroupper();
    return bad != 0;
}

[[gnu::target("avx512f")]] [[nodiscard]] bool dsa_poly_chknorm_avx512(
    const std::int32_t a[256], std::int32_t bound) noexcept {
    const __m512i vbound_m1 = _mm512_set1_epi32(bound - 1);
    __mmask16 bad = 0;
    for (int i = 0; i < 256; i += 16) {
        bad = static_cast<__mmask16>(
            bad | _mm512_cmpgt_epi32_mask(_mm512_abs_epi32(_mm512_loadu_si512(a + i)), vbound_m1));
    }
    _mm256_zeroupper();
    return bad != 0;
}

[[gnu::target("avx2")]] inline void dsa_pack_w1_nibbles_avx2(__m256i h0, __m256i h1, std::uint8_t* out) noexcept {
    const __m128i words0 = _mm_packus_epi32(_mm256_castsi256_si128(h0), _mm256_extracti128_si256(h0, 1));
    const __m128i words1 = _mm_packus_epi32(_mm256_castsi256_si128(h1), _mm256_extracti128_si256(h1, 1));
    const __m128i bytes = _mm_packus_epi16(words0, words1);
    const __m128i even = _mm_and_si128(bytes, _mm_set1_epi16(0x00ff));
    const __m128i odd = _mm_slli_epi16(_mm_srli_epi16(bytes, 8), 4);
    const __m128i packed = _mm_packus_epi16(_mm_or_si128(even, odd), _mm_setzero_si128());
    const std::uint64_t w8 = static_cast<std::uint64_t>(_mm_cvtsi128_si64(packed));
    std::memcpy(out, &w8, 8);
}

[[gnu::target("avx2")]] void dsa_freeze_decompose_pack_w1_avx2(
    const std::int32_t w[256], std::int32_t w0[256], std::uint8_t* out_w1_128) noexcept {
    const __m256i vq = _mm256_set1_epi32(kDsaQ);
    const __m256i vhalf = _mm256_set1_epi32(1 << 22);
    const __m256i v127 = _mm256_set1_epi32(127);
    const __m256i v1025 = _mm256_set1_epi32(1025);
    const __m256i v2p21 = _mm256_set1_epi32(1 << 21);
    const __m256i v15 = _mm256_set1_epi32(15);
    const __m256i v2g2 = _mm256_set1_epi32(2 * kDsaGamma2);
    const __m256i vqhalf = _mm256_set1_epi32((kDsaQ - 1) / 2);
    for (int i = 0; i < 256; i += 16) {
        const __m256i v0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + i));
        const __m256i v1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + i + 8));
        const __m256i t0 = _mm256_srai_epi32(_mm256_add_epi32(v0, vhalf), 23);
        const __m256i t1 = _mm256_srai_epi32(_mm256_add_epi32(v1, vhalf), 23);
        __m256i r0 = _mm256_sub_epi32(v0, _mm256_mullo_epi32(t0, vq));
        __m256i r1 = _mm256_sub_epi32(v1, _mm256_mullo_epi32(t1, vq));
        r0 = _mm256_add_epi32(r0, _mm256_and_si256(_mm256_srai_epi32(r0, 31), vq));
        r1 = _mm256_add_epi32(r1, _mm256_and_si256(_mm256_srai_epi32(r1, 31), vq));
        r0 = _mm256_sub_epi32(r0, vq);
        r1 = _mm256_sub_epi32(r1, vq);
        r0 = _mm256_add_epi32(r0, _mm256_and_si256(_mm256_srai_epi32(r0, 31), vq));
        r1 = _mm256_add_epi32(r1, _mm256_and_si256(_mm256_srai_epi32(r1, 31), vq));
        __m256i h0 = _mm256_srai_epi32(_mm256_add_epi32(r0, v127), 7);
        __m256i h1 = _mm256_srai_epi32(_mm256_add_epi32(r1, v127), 7);
        h0 = _mm256_srai_epi32(_mm256_add_epi32(_mm256_mullo_epi32(h0, v1025), v2p21), 22);
        h1 = _mm256_srai_epi32(_mm256_add_epi32(_mm256_mullo_epi32(h1, v1025), v2p21), 22);
        h0 = _mm256_and_si256(h0, v15);
        h1 = _mm256_and_si256(h1, v15);
        __m256i lo0 = _mm256_sub_epi32(r0, _mm256_mullo_epi32(h0, v2g2));
        __m256i lo1 = _mm256_sub_epi32(r1, _mm256_mullo_epi32(h1, v2g2));
        lo0 = _mm256_sub_epi32(lo0, _mm256_and_si256(_mm256_srai_epi32(_mm256_sub_epi32(vqhalf, lo0), 31), vq));
        lo1 = _mm256_sub_epi32(lo1, _mm256_and_si256(_mm256_srai_epi32(_mm256_sub_epi32(vqhalf, lo1), 31), vq));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(w0 + i), lo0);
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(w0 + i + 8), lo1);
        dsa_pack_w1_nibbles_avx2(h0, h1, out_w1_128 + (i >> 1));
    }
    _mm256_zeroupper();
}

[[gnu::target("avx2")]] void dsa_freeze_use_hint_pack_w1_avx2(
    const std::int32_t w[256], const std::uint8_t hints[256], std::uint8_t* out_w1_128) noexcept {
    const __m256i vq = _mm256_set1_epi32(kDsaQ);
    const __m256i v127 = _mm256_set1_epi32(127);
    const __m256i v1025 = _mm256_set1_epi32(1025);
    const __m256i v2p21 = _mm256_set1_epi32(1 << 21);
    const __m256i v15 = _mm256_set1_epi32(15);
    const __m256i v2g2 = _mm256_set1_epi32(2 * kDsaGamma2);
    const __m256i vqhalf = _mm256_set1_epi32((kDsaQ - 1) / 2);
    const __m256i vzero = _mm256_setzero_si256();
    const __m256i vone = _mm256_set1_epi32(1);
    const __m256i vmone = _mm256_set1_epi32(-1);
    for (int i = 0; i < 256; i += 16) {
        const __m256i v0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + i));
        const __m256i v1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(w + i + 8));
        const __m256i r0 = _mm256_add_epi32(v0, _mm256_and_si256(_mm256_srai_epi32(v0, 31), vq));
        const __m256i r1 = _mm256_add_epi32(v1, _mm256_and_si256(_mm256_srai_epi32(v1, 31), vq));
        __m256i h0 = _mm256_srai_epi32(_mm256_add_epi32(r0, v127), 7);
        __m256i h1 = _mm256_srai_epi32(_mm256_add_epi32(r1, v127), 7);
        h0 = _mm256_srai_epi32(_mm256_add_epi32(_mm256_mullo_epi32(h0, v1025), v2p21), 22);
        h1 = _mm256_srai_epi32(_mm256_add_epi32(_mm256_mullo_epi32(h1, v1025), v2p21), 22);
        h0 = _mm256_and_si256(h0, v15);
        h1 = _mm256_and_si256(h1, v15);
        __m256i lo0 = _mm256_sub_epi32(r0, _mm256_mullo_epi32(h0, v2g2));
        __m256i lo1 = _mm256_sub_epi32(r1, _mm256_mullo_epi32(h1, v2g2));
        lo0 = _mm256_sub_epi32(lo0, _mm256_and_si256(_mm256_srai_epi32(_mm256_sub_epi32(vqhalf, lo0), 31), vq));
        lo1 = _mm256_sub_epi32(lo1, _mm256_and_si256(_mm256_srai_epi32(_mm256_sub_epi32(vqhalf, lo1), 31), vq));
        const __m128i h16 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(hints + i));
        const __m256i hm0 = _mm256_cmpgt_epi32(_mm256_cvtepu8_epi32(h16), vzero);
        const __m256i hm1 = _mm256_cmpgt_epi32(_mm256_cvtepu8_epi32(_mm_srli_si128(h16, 8)), vzero);
        const __m256i delta0 = _mm256_blendv_epi8(vmone, vone, _mm256_cmpgt_epi32(lo0, vzero));
        const __m256i delta1 = _mm256_blendv_epi8(vmone, vone, _mm256_cmpgt_epi32(lo1, vzero));
        const __m256i hinted0 = _mm256_and_si256(_mm256_add_epi32(h0, delta0), v15);
        const __m256i hinted1 = _mm256_and_si256(_mm256_add_epi32(h1, delta1), v15);
        const __m256i res0 = _mm256_blendv_epi8(h0, hinted0, hm0);
        const __m256i res1 = _mm256_blendv_epi8(h1, hinted1, hm1);
        dsa_pack_w1_nibbles_avx2(res0, res1, out_w1_128 + (i >> 1));
    }
    _mm256_zeroupper();
}

[[gnu::target("avx512f")]] inline void dsa_pack_w1_nibbles_avx512(__m512i h, std::uint8_t* out) noexcept {
    const __m128i bytes = _mm512_cvtepi32_epi8(h);
    const __m128i even = _mm_and_si128(bytes, _mm_set1_epi16(0x00ff));
    const __m128i odd = _mm_slli_epi16(_mm_srli_epi16(bytes, 8), 4);
    alignas(8) std::uint8_t packed[8];
    _mm_storel_epi64(reinterpret_cast<__m128i*>(packed),
                     _mm_packus_epi16(_mm_or_si128(even, odd), _mm_setzero_si128()));
    std::memcpy(out, packed, 8);
}

[[gnu::target("avx512f")]] void dsa_freeze_decompose_pack_w1_avx512(
    const std::int32_t w[256], std::int32_t w0[256], std::uint8_t* out_w1_128) noexcept {
    const __m512i vq = _mm512_set1_epi32(kDsaQ);
    const __m512i vhalf = _mm512_set1_epi32(1 << 22);
    const __m512i v127 = _mm512_set1_epi32(127);
    const __m512i v1025 = _mm512_set1_epi32(1025);
    const __m512i v2p21 = _mm512_set1_epi32(1 << 21);
    const __m512i v15 = _mm512_set1_epi32(15);
    const __m512i v2g2 = _mm512_set1_epi32(2 * kDsaGamma2);
    const __m512i vqhalf = _mm512_set1_epi32((kDsaQ - 1) / 2);
    for (int i = 0; i < 256; i += 16) {
        const __m512i v = _mm512_loadu_si512(w + i);
        const __m512i t = _mm512_srai_epi32(_mm512_add_epi32(v, vhalf), 23);
        __m512i r = _mm512_sub_epi32(v, _mm512_mullo_epi32(t, vq));
        r = _mm512_add_epi32(r, _mm512_and_si512(_mm512_srai_epi32(r, 31), vq));
        r = _mm512_sub_epi32(r, vq);
        r = _mm512_add_epi32(r, _mm512_and_si512(_mm512_srai_epi32(r, 31), vq));
        __m512i h = _mm512_srai_epi32(_mm512_add_epi32(r, v127), 7);
        h = _mm512_srai_epi32(_mm512_add_epi32(_mm512_mullo_epi32(h, v1025), v2p21), 22);
        h = _mm512_and_si512(h, v15);
        __m512i lo = _mm512_sub_epi32(r, _mm512_mullo_epi32(h, v2g2));
        lo = _mm512_sub_epi32(lo, _mm512_and_si512(_mm512_srai_epi32(_mm512_sub_epi32(vqhalf, lo), 31), vq));
        _mm512_storeu_si512(w0 + i, lo);
        dsa_pack_w1_nibbles_avx512(h, out_w1_128 + (i >> 1));
    }
    _mm256_zeroupper();
}

[[gnu::target("avx512f")]] void dsa_freeze_use_hint_pack_w1_avx512(
    const std::int32_t w[256], const std::uint8_t hints[256], std::uint8_t* out_w1_128) noexcept {
    const __m512i vq = _mm512_set1_epi32(kDsaQ);
    const __m512i v127 = _mm512_set1_epi32(127);
    const __m512i v1025 = _mm512_set1_epi32(1025);
    const __m512i v2p21 = _mm512_set1_epi32(1 << 21);
    const __m512i v15 = _mm512_set1_epi32(15);
    const __m512i v2g2 = _mm512_set1_epi32(2 * kDsaGamma2);
    const __m512i vqhalf = _mm512_set1_epi32((kDsaQ - 1) / 2);
    const __m512i vzero = _mm512_setzero_si512();
    const __m512i vone = _mm512_set1_epi32(1);
    const __m512i vmone = _mm512_set1_epi32(-1);
    for (int i = 0; i < 256; i += 16) {
        const __m512i v = _mm512_loadu_si512(w + i);
        const __m512i r = _mm512_add_epi32(v, _mm512_and_si512(_mm512_srai_epi32(v, 31), vq));
        __m512i h = _mm512_srai_epi32(_mm512_add_epi32(r, v127), 7);
        h = _mm512_srai_epi32(_mm512_add_epi32(_mm512_mullo_epi32(h, v1025), v2p21), 22);
        h = _mm512_and_si512(h, v15);
        __m512i lo = _mm512_sub_epi32(r, _mm512_mullo_epi32(h, v2g2));
        lo = _mm512_sub_epi32(lo, _mm512_and_si512(_mm512_srai_epi32(_mm512_sub_epi32(vqhalf, lo), 31), vq));
        const __mmask16 hint_mask = _mm512_cmpgt_epi32_mask(
            _mm512_cvtepu8_epi32(_mm_loadu_si128(reinterpret_cast<const __m128i*>(hints + i))), vzero);
        const __mmask16 pos = _mm512_cmpgt_epi32_mask(lo, vzero);
        const __m512i delta = _mm512_mask_blend_epi32(pos, vmone, vone);
        const __m512i hinted = _mm512_and_si512(_mm512_add_epi32(h, delta), v15);
        const __m512i res = _mm512_mask_blend_epi32(hint_mask, h, hinted);
        dsa_pack_w1_nibbles_avx512(res, out_w1_128 + (i >> 1));
    }
    _mm256_zeroupper();
}

[[gnu::target("avx2")]] void dsa_poly_add_reduce_avx2(
    std::int32_t dst[256], const std::int32_t a[256], const std::int32_t b[256]) noexcept {
    for (int i = 0; i < 256; i += 16) {
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + i), dsa_reduce32_avx2(_mm256_add_epi32(
            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(a + i)),
            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(b + i)))));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + i + 8), dsa_reduce32_avx2(_mm256_add_epi32(
            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(a + i + 8)),
            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(b + i + 8)))));
    }
    _mm256_zeroupper();
}

[[gnu::target("avx2")]] void dsa_poly_sub_reduce_avx2(
    std::int32_t dst[256], const std::int32_t a[256], const std::int32_t b[256]) noexcept {
    for (int i = 0; i < 256; i += 16) {
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + i), dsa_reduce32_avx2(_mm256_sub_epi32(
            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(a + i)),
            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(b + i)))));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + i + 8), dsa_reduce32_avx2(_mm256_sub_epi32(
            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(a + i + 8)),
            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(b + i + 8)))));
    }
    _mm256_zeroupper();
}

[[gnu::target("avx512f")]] void dsa_poly_add_reduce_avx512(
    std::int32_t dst[256], const std::int32_t a[256], const std::int32_t b[256]) noexcept {
    for (int i = 0; i < 256; i += 16) {
        const __m512i v = _mm512_add_epi32(_mm512_loadu_si512(a + i), _mm512_loadu_si512(b + i));
        _mm512_storeu_si512(dst + i, dsa_reduce32_avx512(v));
    }
    _mm256_zeroupper();
}

[[gnu::target("avx512f")]] void dsa_poly_sub_reduce_avx512(
    std::int32_t dst[256], const std::int32_t a[256], const std::int32_t b[256]) noexcept {
    for (int i = 0; i < 256; i += 16) {
        const __m512i v = _mm512_sub_epi32(_mm512_loadu_si512(a + i), _mm512_loadu_si512(b + i));
        _mm512_storeu_si512(dst + i, dsa_reduce32_avx512(v));
    }
    _mm256_zeroupper();
}

[[gnu::target("avx2"), gnu::always_inline]] inline void dsa_rej_uniform_sample8_avx2(
    std::int32_t* dst, std::size_t& filled, const std::uint8_t* buf, std::size_t& pos,
    __m256i shuf2, __m256i vmask, __m256i vq) noexcept {
    const __m128i lo = _mm_loadu_si128(reinterpret_cast<const __m128i*>(buf + pos));
    const __m128i hi = _mm_loadu_si128(reinterpret_cast<const __m128i*>(buf + pos + 12));
    const __m256i raw = _mm256_inserti128_si256(_mm256_castsi128_si256(lo), hi, 1);
    const __m256i vals = _mm256_and_si256(_mm256_shuffle_epi8(raw, shuf2), vmask);
    const __m256i lt = _mm256_cmpgt_epi32(vq, vals);
    if (_mm256_movemask_ps(_mm256_castsi256_ps(lt)) == 0xFF) [[likely]] {
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + filled), vals);
        filled += 8;
    } else {
        alignas(32) std::int32_t tmp[8];
        _mm256_store_si256(reinterpret_cast<__m256i*>(tmp), vals);
        for (int j = 0; j < 8; ++j) {
            if (tmp[j] < kDsaQ) dst[filled++] = tmp[j];
        }
    }
    pos += 24;
}

[[gnu::target("avx2")]] void dsa_rej_uniform_avx2(
    std::int32_t* dst, std::size_t& filled, const std::uint8_t* buf, std::size_t len, std::size_t& pos) noexcept {
    const __m128i shuf = _mm_setr_epi8(0, 1, 2, -1, 3, 4, 5, -1, 6, 7, 8, -1, 9, 10, 11, -1);
    const __m256i shuf2 = _mm256_broadcastsi128_si256(shuf);
    const __m256i vmask = _mm256_set1_epi32(0x7FFFFF);
    const __m256i vq = _mm256_set1_epi32(kDsaQ);
    while (filled + 16 <= 256 && pos + 52 <= len) {
        dsa_rej_uniform_sample8_avx2(dst, filled, buf, pos, shuf2, vmask, vq);
        if (filled + 8 > 256) break;
        dsa_rej_uniform_sample8_avx2(dst, filled, buf, pos, shuf2, vmask, vq);
    }
    while (filled + 8 <= 256 && pos + 28 <= len) {
        dsa_rej_uniform_sample8_avx2(dst, filled, buf, pos, shuf2, vmask, vq);
    }
}

[[gnu::target("avx512f"), gnu::always_inline]] inline __m256i dsa_rej_uniform_unpack8_avx512(
    const std::uint8_t* buf, std::size_t at, __m256i shuf2, __m256i vmask) noexcept {
    const __m128i lo = _mm_loadu_si128(reinterpret_cast<const __m128i*>(buf + at));
    const __m128i hi = _mm_loadu_si128(reinterpret_cast<const __m128i*>(buf + at + 12));
    const __m256i raw = _mm256_inserti128_si256(_mm256_castsi128_si256(lo), hi, 1);
    return _mm256_and_si256(_mm256_shuffle_epi8(raw, shuf2), vmask);
}

[[gnu::target("avx512f"), gnu::always_inline]] inline void dsa_rej_uniform_sample16_avx512(
    std::int32_t* dst, std::size_t& filled, const std::uint8_t* buf, std::size_t& pos,
    __m256i shuf2, __m256i vmask, __m512i vq) noexcept {
    const __m256i v0 = dsa_rej_uniform_unpack8_avx512(buf, pos, shuf2, vmask);
    const __m256i v1 = dsa_rej_uniform_unpack8_avx512(buf, pos + 24, shuf2, vmask);
    const __m512i vals = _mm512_inserti64x4(_mm512_castsi256_si512(v0), v1, 1);
    const __mmask16 ok = _mm512_cmpgt_epi32_mask(vq, vals);
    if (ok == 0xFFFFu && filled + 16 <= 256) [[likely]] {
        _mm512_storeu_si512(dst + filled, vals);
        filled += 16;
    } else {
        const __m512i packed = _mm512_maskz_compress_epi32(ok, vals);
        const std::size_t cnt = static_cast<std::size_t>(std::popcount(static_cast<unsigned>(ok)));
        if (filled + 16 <= 256) [[likely]] {
            _mm512_storeu_si512(dst + filled, packed);
            filled += cnt;
        } else {
            alignas(64) std::int32_t tmp[16];
            _mm512_store_si512(tmp, packed);
            const std::size_t take = std::min(cnt, 256 - filled);
            for (std::size_t k = 0; k < take; ++k) dst[filled + k] = tmp[k];
            filled += take;
        }
    }
    pos += 48;
}

[[gnu::target("avx512f")]] void dsa_rej_uniform_avx512(
    std::int32_t* dst, std::size_t& filled, const std::uint8_t* buf, std::size_t len, std::size_t& pos) noexcept {
    const __m128i shuf = _mm_setr_epi8(0, 1, 2, -1, 3, 4, 5, -1, 6, 7, 8, -1, 9, 10, 11, -1);
    const __m256i shuf2 = _mm256_broadcastsi128_si256(shuf);
    const __m256i vmask = _mm256_set1_epi32(0x7FFFFF);
    const __m512i vq = _mm512_set1_epi32(kDsaQ);
    while (filled + 16 <= 256 && pos + 52 <= len) {
        dsa_rej_uniform_sample16_avx512(dst, filled, buf, pos, shuf2, vmask, vq);
    }
    const __m256i vq8 = _mm256_set1_epi32(kDsaQ);
    while (filled + 8 <= 256 && pos + 28 <= len) {
        dsa_rej_uniform_sample8_avx2(dst, filled, buf, pos, shuf2, vmask, vq8);
    }
    _mm256_zeroupper();
}

[[gnu::target("avx2")]] [[nodiscard]] std::size_t dsa_poly_make_hint_avx2(
    std::uint8_t out_hints[256],
    const std::int32_t r0_poly[256],
    const std::int32_t ct0_poly[256],
    const std::uint8_t w1_packed_128[128]) noexcept {
    const __m256i vg2 = _mm256_set1_epi32(kDsaGamma2);
    const __m256i vng2 = _mm256_set1_epi32(-kDsaGamma2);
    const __m256i vzero = _mm256_setzero_si256();
    const __m256i vone = _mm256_set1_epi32(1);
    std::size_t weight = 0;
    for (int n = 0; n < 256; n += 16) {
        const __m256i v0 = _mm256_add_epi32(
            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(r0_poly + n)),
            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(ct0_poly + n)));
        const __m256i v1 = _mm256_add_epi32(
            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(r0_poly + n + 8)),
            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(ct0_poly + n + 8)));
        const __m128i packed = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(w1_packed_128 + (n >> 1)));
        const __m128i nib_lo = _mm_and_si128(packed, _mm_set1_epi8(0x0f));
        const __m128i nib_hi = _mm_and_si128(_mm_srli_epi16(packed, 4), _mm_set1_epi8(0x0f));
        const __m128i nibbles = _mm_unpacklo_epi8(nib_lo, nib_hi);
        const __m256i w1_0 = _mm256_cvtepu8_epi32(nibbles);
        const __m256i w1_1 = _mm256_cvtepu8_epi32(_mm_srli_si128(nibbles, 8));
        const __m256i hb0 = _mm256_and_si256(
            _mm256_or_si256(_mm256_or_si256(_mm256_cmpgt_epi32(v0, vg2), _mm256_cmpgt_epi32(vng2, v0)),
                            _mm256_andnot_si256(_mm256_cmpeq_epi32(w1_0, vzero), _mm256_cmpeq_epi32(v0, vng2))),
            vone);
        const __m256i hb1 = _mm256_and_si256(
            _mm256_or_si256(_mm256_or_si256(_mm256_cmpgt_epi32(v1, vg2), _mm256_cmpgt_epi32(vng2, v1)),
                            _mm256_andnot_si256(_mm256_cmpeq_epi32(w1_1, vzero), _mm256_cmpeq_epi32(v1, vng2))),
            vone);
        const __m128i hints = _mm_packus_epi16(
            _mm_packus_epi32(_mm256_castsi256_si128(hb0), _mm256_extracti128_si256(hb0, 1)),
            _mm_packus_epi32(_mm256_castsi256_si128(hb1), _mm256_extracti128_si256(hb1, 1)));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(out_hints + n), hints);
        weight += static_cast<std::size_t>(_mm_cvtsi128_si32(_mm_sad_epu8(hints, _mm_setzero_si128()))) +
                  static_cast<std::size_t>(_mm_extract_epi16(_mm_sad_epu8(hints, _mm_setzero_si128()), 4));
    }
    _mm256_zeroupper();
    return weight;
}

[[gnu::target("avx512f")]] [[nodiscard]] std::size_t dsa_poly_make_hint_avx512(
    std::uint8_t out_hints[256],
    const std::int32_t r0_poly[256],
    const std::int32_t ct0_poly[256],
    const std::uint8_t w1_packed_128[128]) noexcept {
    const __m512i vg2 = _mm512_set1_epi32(kDsaGamma2);
    const __m512i vng2 = _mm512_set1_epi32(-kDsaGamma2);
    const __m512i vzero = _mm512_setzero_si512();
    std::size_t weight = 0;
    for (int n = 0; n < 256; n += 16) {
        const __m512i v = _mm512_add_epi32(_mm512_loadu_si512(r0_poly + n), _mm512_loadu_si512(ct0_poly + n));
        const __m128i packed = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(w1_packed_128 + (n >> 1)));
        const __m128i lo = _mm_and_si128(packed, _mm_set1_epi8(0x0f));
        const __m128i hi = _mm_and_si128(_mm_srli_epi16(packed, 4), _mm_set1_epi8(0x0f));
        const __m512i w1 = _mm512_cvtepu8_epi32(_mm_unpacklo_epi8(lo, hi));
        const __mmask16 hi_out = _mm512_cmpgt_epi32_mask(v, vg2);
        const __mmask16 lo_out = _mm512_cmpgt_epi32_mask(vng2, v);
        const __mmask16 eq_neg = _mm512_cmpeq_epi32_mask(v, vng2);
        const __mmask16 w1_nz = _mm512_cmpneq_epi32_mask(w1, vzero);
        const __mmask16 hb = static_cast<__mmask16>(hi_out | lo_out | (eq_neg & w1_nz));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(out_hints + n),
                         _mm512_cvtepi32_epi8(_mm512_maskz_mov_epi32(hb, _mm512_set1_epi32(1))));
        weight += static_cast<std::size_t>(std::popcount(static_cast<unsigned>(hb)));
    }
    _mm256_zeroupper();
    return weight;
}
#endif

[[maybe_unused]] void dsa_poly_reduce(std::int32_t a[256]) noexcept {
#if defined(__aarch64__) || defined(__ARM_NEON)
    const int32x4_t vq = vdupq_n_s32(kDsaQ);
    const int32x4_t vhalf = vdupq_n_s32(1 << 22);
    for (int i = 0; i < 256; i += 4) {
        const int32x4_t v = vld1q_s32(a + i);
        const int32x4_t t = vshrq_n_s32(vaddq_s32(v, vhalf), 23);
        vst1q_s32(a + i, vmlsq_s32(v, t, vq));
    }
#else
#if defined(__x86_64__) || defined(_M_X64)
    if (dsa_x86_has_avx512f()) {
        dsa_poly_reduce_avx512(a);
        return;
    }
    if (dsa_x86_has_avx2()) [[likely]] {
        dsa_poly_reduce_avx2(a);
        return;
    }
#endif
    for (int i = 0; i < 256; ++i) a[i] = dsa_reduce32(a[i]);
#endif
}

// Fused single-pass reduce32 + constant-time infinity-norm check: returns true iff max_i |a[i]| >= bound
[[maybe_unused]] [[nodiscard]] bool dsa_poly_reduce_chknorm(std::int32_t a[256], std::int32_t bound) noexcept {
    if (bound > (kDsaQ - 1) / 8) return true;
#if defined(__aarch64__) || defined(__ARM_NEON)
    const int32x4_t vq = vdupq_n_s32(kDsaQ);
    const int32x4_t vhalf = vdupq_n_s32(1 << 22);
    const int32x4_t vbound = vdupq_n_s32(bound);
    uint32x4_t acc0 = vdupq_n_u32(0), acc1 = vdupq_n_u32(0);
    for (int i = 0; i < 256; i += 8) {
        const int32x4_t v0 = vld1q_s32(a + i + 0);
        const int32x4_t v1 = vld1q_s32(a + i + 4);
        const int32x4_t r0 = vmlsq_s32(v0, vshrq_n_s32(vaddq_s32(v0, vhalf), 23), vq);
        const int32x4_t r1 = vmlsq_s32(v1, vshrq_n_s32(vaddq_s32(v1, vhalf), 23), vq);
        vst1q_s32(a + i + 0, r0);
        vst1q_s32(a + i + 4, r1);
        acc0 = vorrq_u32(acc0, vcgeq_s32(vabsq_s32(r0), vbound));
        acc1 = vorrq_u32(acc1, vcgeq_s32(vabsq_s32(r1), vbound));
    }
    return vmaxvq_u32(vorrq_u32(acc0, acc1)) != 0u;
#else
#if defined(__x86_64__) || defined(_M_X64)
    if (dsa_x86_has_avx512f()) {
        return dsa_poly_reduce_chknorm_avx512(a, bound);
    }
    if (dsa_x86_has_avx2()) [[likely]] {
        return dsa_poly_reduce_chknorm_avx2(a, bound);
    }
#endif
    std::uint32_t bad = 0;
    for (int i = 0; i < 256; ++i) {
        const std::int32_t r = dsa_reduce32(a[i]);
        a[i] = r;
        const std::int32_t s = r >> 31;
        const std::int32_t abs_r = r - (s & (2 * r));
        bad |= sec::ct_ge_u32(static_cast<std::uint32_t>(abs_r), static_cast<std::uint32_t>(bound));
    }
    return bad != 0u;
#endif
}

// Fused single-pass dst = reduce32(a + b) + constant-time infinity-norm check
[[maybe_unused]] [[nodiscard]] bool dsa_poly_add_reduce_chknorm(
    std::int32_t dst[256], const std::int32_t a[256], const std::int32_t b[256], std::int32_t bound) noexcept {
    if (bound > (kDsaQ - 1) / 8) return true;
#if defined(__aarch64__) || defined(__ARM_NEON)
    const int32x4_t vq = vdupq_n_s32(kDsaQ);
    const int32x4_t vhalf = vdupq_n_s32(1 << 22);
    const int32x4_t vbound = vdupq_n_s32(bound);
    uint32x4_t acc0 = vdupq_n_u32(0), acc1 = vdupq_n_u32(0);
    for (int i = 0; i < 256; i += 8) {
        const int32x4_t v0 = vaddq_s32(vld1q_s32(a + i + 0), vld1q_s32(b + i + 0));
        const int32x4_t v1 = vaddq_s32(vld1q_s32(a + i + 4), vld1q_s32(b + i + 4));
        const int32x4_t r0 = vmlsq_s32(v0, vshrq_n_s32(vaddq_s32(v0, vhalf), 23), vq);
        const int32x4_t r1 = vmlsq_s32(v1, vshrq_n_s32(vaddq_s32(v1, vhalf), 23), vq);
        vst1q_s32(dst + i + 0, r0);
        vst1q_s32(dst + i + 4, r1);
        acc0 = vorrq_u32(acc0, vcgeq_s32(vabsq_s32(r0), vbound));
        acc1 = vorrq_u32(acc1, vcgeq_s32(vabsq_s32(r1), vbound));
    }
    return vmaxvq_u32(vorrq_u32(acc0, acc1)) != 0u;
#else
#if defined(__x86_64__) || defined(_M_X64)
    if (dsa_x86_has_avx512f()) {
        return dsa_poly_add_reduce_chknorm_avx512(dst, a, b, bound);
    }
    if (dsa_x86_has_avx2()) [[likely]] {
        return dsa_poly_add_reduce_chknorm_avx2(dst, a, b, bound);
    }
#endif
    std::uint32_t bad = 0;
    for (int i = 0; i < 256; ++i) {
        const std::int32_t r = dsa_reduce32(a[i] + b[i]);
        dst[i] = r;
        const std::int32_t s = r >> 31;
        const std::int32_t abs_r = r - (s & (2 * r));
        bad |= sec::ct_ge_u32(static_cast<std::uint32_t>(abs_r), static_cast<std::uint32_t>(bound));
    }
    return bad != 0u;
#endif
}

// Fused single-pass dst = reduce32(a - b) + constant-time infinity-norm check
[[maybe_unused]] [[nodiscard]] bool dsa_poly_sub_reduce_chknorm(
    std::int32_t dst[256], const std::int32_t a[256], const std::int32_t b[256], std::int32_t bound) noexcept {
    if (bound > (kDsaQ - 1) / 8) return true;
#if defined(__aarch64__) || defined(__ARM_NEON)
    const int32x4_t vq = vdupq_n_s32(kDsaQ);
    const int32x4_t vhalf = vdupq_n_s32(1 << 22);
    const int32x4_t vbound = vdupq_n_s32(bound);
    uint32x4_t acc0 = vdupq_n_u32(0), acc1 = vdupq_n_u32(0);
    for (int i = 0; i < 256; i += 8) {
        const int32x4_t v0 = vsubq_s32(vld1q_s32(a + i + 0), vld1q_s32(b + i + 0));
        const int32x4_t v1 = vsubq_s32(vld1q_s32(a + i + 4), vld1q_s32(b + i + 4));
        const int32x4_t r0 = vmlsq_s32(v0, vshrq_n_s32(vaddq_s32(v0, vhalf), 23), vq);
        const int32x4_t r1 = vmlsq_s32(v1, vshrq_n_s32(vaddq_s32(v1, vhalf), 23), vq);
        vst1q_s32(dst + i + 0, r0);
        vst1q_s32(dst + i + 4, r1);
        acc0 = vorrq_u32(acc0, vcgeq_s32(vabsq_s32(r0), vbound));
        acc1 = vorrq_u32(acc1, vcgeq_s32(vabsq_s32(r1), vbound));
    }
    return vmaxvq_u32(vorrq_u32(acc0, acc1)) != 0u;
#else
#if defined(__x86_64__) || defined(_M_X64)
    if (dsa_x86_has_avx512f()) {
        return dsa_poly_sub_reduce_chknorm_avx512(dst, a, b, bound);
    }
    if (dsa_x86_has_avx2()) [[likely]] {
        return dsa_poly_sub_reduce_chknorm_avx2(dst, a, b, bound);
    }
#endif
    std::uint32_t bad = 0;
    for (int i = 0; i < 256; ++i) {
        const std::int32_t r = dsa_reduce32(a[i] - b[i]);
        dst[i] = r;
        const std::int32_t s = r >> 31;
        const std::int32_t abs_r = r - (s & (2 * r));
        bad |= sec::ct_ge_u32(static_cast<std::uint32_t>(abs_r), static_cast<std::uint32_t>(bound));
    }
    return bad != 0u;
#endif
}

// Constant-time Power2Round (FIPS 204 Alg 35, d = 13)
inline void dsa_power2round(std::int32_t a_canon, std::int32_t& a1, std::int32_t& a0) noexcept {
    a1 = (a_canon + (1 << 12) - 1) >> 13;
    a0 = a_canon - (a1 << 13);
}

#if defined(__x86_64__) || defined(_M_X64)
[[gnu::target("avx2")]] inline __m256i dsa_freeze_avx2(__m256i a) noexcept {
    const __m256i vq = _mm256_set1_epi32(kDsaQ);
    __m256i r = dsa_reduce32_avx2(a);
    r = _mm256_add_epi32(r, _mm256_and_si256(_mm256_srai_epi32(r, 31), vq));
    r = _mm256_sub_epi32(r, vq);
    return _mm256_add_epi32(r, _mm256_and_si256(_mm256_srai_epi32(r, 31), vq));
}

[[gnu::target("avx2")]] inline void dsa_power2round8_avx2(__m256i canon, __m256i& a1, __m256i& a0) noexcept {
    a1 = _mm256_srai_epi32(_mm256_add_epi32(canon, _mm256_set1_epi32((1 << 12) - 1)), 13);
    a0 = _mm256_sub_epi32(canon, _mm256_slli_epi32(a1, 13));
}

[[gnu::target("avx2")]] void dsa_poly_add_freeze_power2round_avx2(
    const std::int32_t t[256], const std::int32_t s2[256],
    std::int32_t t1[256], std::int32_t t0[256]) noexcept {
    for (int n = 0; n < 256; n += 16) {
        __m256i a1_0, a0_0, a1_1, a0_1;
        dsa_power2round8_avx2(dsa_freeze_avx2(_mm256_add_epi32(
            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(t + n)),
            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s2 + n)))), a1_0, a0_0);
        dsa_power2round8_avx2(dsa_freeze_avx2(_mm256_add_epi32(
            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(t + n + 8)),
            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s2 + n + 8)))), a1_1, a0_1);
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(t1 + n), a1_0);
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(t0 + n), a0_0);
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(t1 + n + 8), a1_1);
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(t0 + n + 8), a0_1);
    }
    _mm256_zeroupper();
}

[[gnu::target("avx2")]] [[nodiscard]] bool dsa_poly_add_freeze_power2round_check_avx2(
    const std::int32_t t[256], const std::int32_t s2[256],
    std::int32_t t1[256], std::int32_t t1_shifted[256], const std::int32_t t0_expected[256]) noexcept {
    __m256i bad = _mm256_setzero_si256();
    for (int n = 0; n < 256; n += 16) {
        __m256i a1_0, a0_0, a1_1, a0_1;
        dsa_power2round8_avx2(dsa_freeze_avx2(_mm256_add_epi32(
            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(t + n)),
            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s2 + n)))), a1_0, a0_0);
        dsa_power2round8_avx2(dsa_freeze_avx2(_mm256_add_epi32(
            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(t + n + 8)),
            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s2 + n + 8)))), a1_1, a0_1);
        bad = _mm256_or_si256(bad, _mm256_xor_si256(a0_0,
            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(t0_expected + n))));
        bad = _mm256_or_si256(bad, _mm256_xor_si256(a0_1,
            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(t0_expected + n + 8))));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(t1 + n), a1_0);
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(t1 + n + 8), a1_1);
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(t1_shifted + n), _mm256_slli_epi32(a1_0, 13));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(t1_shifted + n + 8), _mm256_slli_epi32(a1_1, 13));
    }
    const bool mismatch = _mm256_movemask_epi8(bad) != 0;
    _mm256_zeroupper();
    return mismatch;
}

[[gnu::target("avx2")]] void dsa_poly_shl13_avx2(std::int32_t p[256]) noexcept {
    for (int n = 0; n < 256; n += 16) {
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(p + n),
            _mm256_slli_epi32(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + n)), 13));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(p + n + 8),
            _mm256_slli_epi32(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + n + 8)), 13));
    }
    _mm256_zeroupper();
}
#endif

void dsa_poly_add_freeze_power2round(
    const std::int32_t t[256], const std::int32_t s2[256],
    std::int32_t t1[256], std::int32_t t0[256]) noexcept {
#if defined(__x86_64__) || defined(_M_X64)
    if (dsa_x86_has_avx2()) [[likely]] {
        dsa_poly_add_freeze_power2round_avx2(t, s2, t1, t0);
        return;
    }
#endif
    for (int n = 0; n < 256; ++n) {
        const std::int32_t canon = dsa_freeze(t[n] + s2[n]);
        dsa_power2round(canon, t1[n], t0[n]);
    }
}

[[nodiscard]] bool dsa_poly_add_freeze_power2round_check(
    const std::int32_t t[256], const std::int32_t s2[256],
    std::int32_t t1[256], std::int32_t t1_shifted[256], const std::int32_t t0_expected[256]) noexcept {
#if defined(__x86_64__) || defined(_M_X64)
    if (dsa_x86_has_avx2()) [[likely]] {
        return dsa_poly_add_freeze_power2round_check_avx2(t, s2, t1, t1_shifted, t0_expected);
    }
#endif
    bool mismatch = false;
    for (int n = 0; n < 256; ++n) {
        const std::int32_t canon = dsa_freeze(t[n] + s2[n]);
        std::int32_t t0_chk = 0;
        dsa_power2round(canon, t1[n], t0_chk);
        mismatch = mismatch || (t0_chk != t0_expected[n]);
        t1_shifted[n] = t1[n] << 13;
    }
    return mismatch;
}

void dsa_poly_shl13(std::int32_t p[256]) noexcept {
#if defined(__x86_64__) || defined(_M_X64)
    if (dsa_x86_has_avx2()) [[likely]] {
        dsa_poly_shl13_avx2(p);
        return;
    }
#endif
    for (int n = 0; n < 256; ++n) p[n] <<= 13;
}

// Constant-time Decompose (FIPS 204 Alg 36, gamma2 = (q-1)/32 = 261888)
inline void dsa_decompose(std::int32_t a_canon, std::int32_t& a1, std::int32_t& a0) noexcept {
    std::int32_t h = (a_canon + 127) >> 7;
    h = (h * 1025 + (1 << 21)) >> 22;
    h &= 15;
    std::int32_t lo = a_canon - h * (2 * kDsaGamma2);
    lo -= (((kDsaQ - 1) / 2 - lo) >> 31) & kDsaQ;
    a1 = h;
    a0 = lo;
}

[[maybe_unused]] [[nodiscard]] inline std::int32_t dsa_use_hint(std::int32_t a_canon, std::uint8_t hint) noexcept {
    std::int32_t a1 = 0, a0 = 0;
    dsa_decompose(a_canon, a1, a0);
    if (hint == 0) return a1;
    if (a0 > 0) return (a1 + 1) & 15;
    return (a1 - 1) & 15;
}

// Constant-time infinity norm check: returns true iff max_i |a[i]| >= bound (fails bound check)
[[maybe_unused]] [[nodiscard]] bool dsa_poly_chknorm(const std::int32_t a[256], std::int32_t bound) noexcept {
    if (bound > (kDsaQ - 1) / 8) return true;
#if defined(__aarch64__) || defined(__ARM_NEON)
    const int32x4_t vbound = vdupq_n_s32(bound);
    uint32x4_t acc = vdupq_n_u32(0);
    for (int i = 0; i < 256; i += 4) {
        const int32x4_t v = vabsq_s32(vld1q_s32(a + i));
        acc = vorrq_u32(acc, vcgeq_s32(v, vbound));
    }
    return vmaxvq_u32(acc) != 0u;
#else
#if defined(__x86_64__) || defined(_M_X64)
    if (dsa_x86_has_avx512f()) {
        return dsa_poly_chknorm_avx512(a, bound);
    }
    if (dsa_x86_has_avx2()) [[likely]] {
        return dsa_poly_chknorm_avx2(a, bound);
    }
#endif
    std::uint32_t bad = 0;
    for (int i = 0; i < 256; ++i) {
        std::int32_t t = a[i] >> 31;
        t = a[i] - (t & (2 * a[i])); // |a[i]| branchless
        bad |= sec::ct_ge_u32(static_cast<std::uint32_t>(t), static_cast<std::uint32_t>(bound));
    }
    return bad != 0u;
#endif
}

// Vectorized constant-time freeze (from invNTT output strictly in (-q, q)) + Decompose + pack_w1 across 256 coeffs!
[[maybe_unused]] void dsa_freeze_decompose_pack_w1(
    const std::int32_t w[256],
    std::int32_t w0[256],
    std::uint8_t* out_w1_128) noexcept {
#if defined(__aarch64__) || defined(__ARM_NEON)
    static constexpr std::uint8_t kPack4[8] = {0, 4, 8, 12, 0, 0, 0, 0};
    const uint8x8_t vpack4 = vld1_u8(kPack4);
    const int32x4_t vq = vdupq_n_s32(kDsaQ);
    const int32x4_t v127 = vdupq_n_s32(127);
    const int32x4_t v1025 = vdupq_n_s32(1025);
    const int32x4_t v2p21 = vdupq_n_s32(1 << 21);
    const int32x4_t v15 = vdupq_n_s32(15);
    const int32x4_t v2g2 = vdupq_n_s32(2 * kDsaGamma2);
    const int32x4_t vqhalf = vdupq_n_s32((kDsaQ - 1) / 2);
    for (int i = 0; i < 256; i += 8) {
        const int32x4_t v0 = vld1q_s32(w + i);
        const int32x4_t v1 = vld1q_s32(w + i + 4);
        // InvNTT output satisfies |w| < 0.51q < q, so one conditional +q maps (-q, q) -> [0, q-1]!
        const int32x4_t r0 = vaddq_s32(v0, vandq_s32(vshrq_n_s32(v0, 31), vq));
        const int32x4_t r1 = vaddq_s32(v1, vandq_s32(vshrq_n_s32(v1, 31), vq));
        int32x4_t h0 = vshrq_n_s32(vaddq_s32(r0, v127), 7);
        int32x4_t h1 = vshrq_n_s32(vaddq_s32(r1, v127), 7);
        h0 = vandq_s32(vshrq_n_s32(vmlaq_s32(v2p21, h0, v1025), 22), v15);
        h1 = vandq_s32(vshrq_n_s32(vmlaq_s32(v2p21, h1, v1025), 22), v15);
        int32x4_t lo0 = vmlsq_s32(r0, h0, v2g2);
        int32x4_t lo1 = vmlsq_s32(r1, h1, v2g2);
        lo0 = vsubq_s32(lo0, vandq_s32(vshrq_n_s32(vsubq_s32(vqhalf, lo0), 31), vq));
        lo1 = vsubq_s32(lo1, vandq_s32(vshrq_n_s32(vsubq_s32(vqhalf, lo1), 31), vq));
        vst1q_s32(w0 + i, lo0);
        vst1q_s32(w0 + i + 4, lo1);
        const uint32x4_t even = vuzp1q_u32(vreinterpretq_u32_s32(h0), vreinterpretq_u32_s32(h1));
        const uint32x4_t odd  = vuzp2q_u32(vreinterpretq_u32_s32(h0), vreinterpretq_u32_s32(h1));
        const uint32x4_t nib  = vorrq_u32(even, vshlq_n_u32(odd, 4));
        const uint8x8_t packed = vqtbl1_u8(vreinterpretq_u8_u32(nib), vpack4);
        const std::uint32_t w4 = vget_lane_u32(vreinterpret_u32_u8(packed), 0);
        std::memcpy(out_w1_128 + (i >> 1), &w4, 4);
    }
#else
#if defined(__x86_64__) || defined(_M_X64)
    if (dsa_x86_has_avx512f()) {
        dsa_freeze_decompose_pack_w1_avx512(w, w0, out_w1_128);
        return;
    }
    if (dsa_x86_has_avx2()) [[likely]] {
        dsa_freeze_decompose_pack_w1_avx2(w, w0, out_w1_128);
        return;
    }
#endif
    for (int n = 0; n < 128; ++n) {
        std::int32_t h0 = 0, h1 = 0;
        dsa_decompose(dsa_freeze(w[2 * n + 0]), h0, w0[2 * n + 0]);
        dsa_decompose(dsa_freeze(w[2 * n + 1]), h1, w0[2 * n + 1]);
        out_w1_128[n] = static_cast<std::uint8_t>((h0 & 0x0F) | ((h1 & 0x0F) << 4));
    }
#endif
}

// Vectorized verify path: fuse freeze (from invNTT in (-q, q)) + use_hint + pack_w1 across 256 coeffs!
[[maybe_unused]] void dsa_freeze_use_hint_pack_w1(
    const std::int32_t w[256],
    const std::uint8_t hints[256],
    std::uint8_t* out_w1_128) noexcept {
#if defined(__aarch64__) || defined(__ARM_NEON)
    static constexpr std::uint8_t kPack4[8] = {0, 4, 8, 12, 0, 0, 0, 0};
    const uint8x8_t vpack4 = vld1_u8(kPack4);
    const int32x4_t vq = vdupq_n_s32(kDsaQ);
    const int32x4_t v127 = vdupq_n_s32(127);
    const int32x4_t v1025 = vdupq_n_s32(1025);
    const int32x4_t v2p21 = vdupq_n_s32(1 << 21);
    const int32x4_t v15 = vdupq_n_s32(15);
    const int32x4_t v2g2 = vdupq_n_s32(2 * kDsaGamma2);
    const int32x4_t vqhalf = vdupq_n_s32((kDsaQ - 1) / 2);
    const int32x4_t vzero = vdupq_n_s32(0);
    const int32x4_t vone = vdupq_n_s32(1);
    const int32x4_t vmone = vdupq_n_s32(-1);
    for (int i = 0; i < 256; i += 8) {
        const int32x4_t v0 = vld1q_s32(w + i);
        const int32x4_t v1 = vld1q_s32(w + i + 4);
        const int32x4_t r0 = vaddq_s32(v0, vandq_s32(vshrq_n_s32(v0, 31), vq));
        const int32x4_t r1 = vaddq_s32(v1, vandq_s32(vshrq_n_s32(v1, 31), vq));
        int32x4_t h0 = vandq_s32(vshrq_n_s32(vmlaq_s32(v2p21, vshrq_n_s32(vaddq_s32(r0, v127), 7), v1025), 22), v15);
        int32x4_t h1 = vandq_s32(vshrq_n_s32(vmlaq_s32(v2p21, vshrq_n_s32(vaddq_s32(r1, v127), 7), v1025), 22), v15);
        int32x4_t lo0 = vmlsq_s32(r0, h0, v2g2);
        int32x4_t lo1 = vmlsq_s32(r1, h1, v2g2);
        lo0 = vsubq_s32(lo0, vandq_s32(vshrq_n_s32(vsubq_s32(vqhalf, lo0), 31), vq));
        lo1 = vsubq_s32(lo1, vandq_s32(vshrq_n_s32(vsubq_s32(vqhalf, lo1), 31), vq));
        const uint16x8_t h16 = vmovl_u8(vld1_u8(hints + i));
        const uint32x4_t hm0 = vtstq_s32(vreinterpretq_s32_u32(vmovl_u16(vget_low_u16(h16))), vone);
        const uint32x4_t hm1 = vtstq_s32(vreinterpretq_s32_u32(vmovl_u16(vget_high_u16(h16))), vone);
        const int32x4_t d0 = vbslq_s32(vcgtq_s32(lo0, vzero), vone, vmone);
        const int32x4_t d1 = vbslq_s32(vcgtq_s32(lo1, vzero), vone, vmone);
        const int32x4_t res0 = vbslq_s32(hm0, vandq_s32(vaddq_s32(h0, d0), v15), h0);
        const int32x4_t res1 = vbslq_s32(hm1, vandq_s32(vaddq_s32(h1, d1), v15), h1);
        const uint32x4_t even = vuzp1q_u32(vreinterpretq_u32_s32(res0), vreinterpretq_u32_s32(res1));
        const uint32x4_t odd  = vuzp2q_u32(vreinterpretq_u32_s32(res0), vreinterpretq_u32_s32(res1));
        const uint32x4_t nib  = vorrq_u32(even, vshlq_n_u32(odd, 4));
        const uint8x8_t packed = vqtbl1_u8(vreinterpretq_u8_u32(nib), vpack4);
        const std::uint32_t w4 = vget_lane_u32(vreinterpret_u32_u8(packed), 0);
        std::memcpy(out_w1_128 + (i >> 1), &w4, 4);
    }
#elif defined(__x86_64__) && defined(__SSE4_1__)
#if defined(__x86_64__)
    if (dsa_x86_has_avx512f()) {
        dsa_freeze_use_hint_pack_w1_avx512(w, hints, out_w1_128);
        return;
    }
    if (dsa_x86_has_avx2()) [[likely]] {
        dsa_freeze_use_hint_pack_w1_avx2(w, hints, out_w1_128);
        return;
    }
#endif
    const __m128i vq = _mm_set1_epi32(kDsaQ);
    const __m128i v127 = _mm_set1_epi32(127);
    const __m128i v1025 = _mm_set1_epi32(1025);
    const __m128i v2p21 = _mm_set1_epi32(1 << 21);
    const __m128i v15 = _mm_set1_epi32(15);
    const __m128i v2g2 = _mm_set1_epi32(2 * kDsaGamma2);
    const __m128i vqhalf = _mm_set1_epi32((kDsaQ - 1) / 2);
    const __m128i vzero = _mm_setzero_si128();
    const __m128i vone = _mm_set1_epi32(1);
    const __m128i vmone = _mm_set1_epi32(-1);
    const __m128i vnib = _mm_set1_epi16(0x1001);
    for (int i = 0; i < 256; i += 8) {
        const __m128i v0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(w + i));
        const __m128i v1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(w + i + 4));
        const __m128i r0 = _mm_add_epi32(v0, _mm_and_si128(_mm_srai_epi32(v0, 31), vq));
        const __m128i r1 = _mm_add_epi32(v1, _mm_and_si128(_mm_srai_epi32(v1, 31), vq));
        const __m128i h0 = _mm_and_si128(_mm_srai_epi32(_mm_add_epi32(_mm_mullo_epi32(_mm_srai_epi32(_mm_add_epi32(r0, v127), 7), v1025), v2p21), 22), v15);
        const __m128i h1 = _mm_and_si128(_mm_srai_epi32(_mm_add_epi32(_mm_mullo_epi32(_mm_srai_epi32(_mm_add_epi32(r1, v127), 7), v1025), v2p21), 22), v15);
        __m128i lo0 = _mm_sub_epi32(r0, _mm_mullo_epi32(h0, v2g2));
        __m128i lo1 = _mm_sub_epi32(r1, _mm_mullo_epi32(h1, v2g2));
        lo0 = _mm_sub_epi32(lo0, _mm_and_si128(_mm_srai_epi32(_mm_sub_epi32(vqhalf, lo0), 31), vq));
        lo1 = _mm_sub_epi32(lo1, _mm_and_si128(_mm_srai_epi32(_mm_sub_epi32(vqhalf, lo1), 31), vq));
        const __m128i h8 = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(hints + i));
        const __m128i hm0 = _mm_cmpgt_epi32(_mm_cvtepu8_epi32(h8), vzero);
        const __m128i hm1 = _mm_cmpgt_epi32(_mm_cvtepu8_epi32(_mm_srli_si128(h8, 4)), vzero);
        const __m128i d0 = _mm_blendv_epi8(vmone, vone, _mm_cmpgt_epi32(lo0, vzero));
        const __m128i d1 = _mm_blendv_epi8(vmone, vone, _mm_cmpgt_epi32(lo1, vzero));
        const __m128i res0 = _mm_blendv_epi8(h0, _mm_and_si128(_mm_add_epi32(h0, d0), v15), hm0);
        const __m128i res1 = _mm_blendv_epi8(h1, _mm_and_si128(_mm_add_epi32(h1, d1), v15), hm1);
        const __m128i p16 = _mm_packus_epi32(res0, res1);
        const __m128i p8 = _mm_packus_epi16(p16, p16);
        const __m128i nib16 = _mm_maddubs_epi16(p8, vnib);
        const __m128i nib8 = _mm_packus_epi16(nib16, nib16);
        const std::uint32_t w4 = static_cast<std::uint32_t>(_mm_cvtsi128_si32(nib8));
        std::memcpy(out_w1_128 + (i >> 1), &w4, 4);
    }
#else
    for (int n = 0; n < 128; ++n) {
        const std::int32_t h0 = dsa_use_hint(dsa_freeze(w[2 * n + 0]), hints[2 * n + 0]);
        const std::int32_t h1 = dsa_use_hint(dsa_freeze(w[2 * n + 1]), hints[2 * n + 1]);
        out_w1_128[n] = static_cast<std::uint8_t>((h0 & 0x0F) | ((h1 & 0x0F) << 4));
    }
#endif
}

[[maybe_unused]] void dsa_poly_add_reduce(std::int32_t dst[256], const std::int32_t a[256], const std::int32_t b[256]) noexcept {
#if defined(__aarch64__) || defined(__ARM_NEON)
    const int32x4_t vq = vdupq_n_s32(kDsaQ);
    const int32x4_t vhalf = vdupq_n_s32(1 << 22);
    for (int i = 0; i < 256; i += 4) {
        const int32x4_t v = vaddq_s32(vld1q_s32(a + i), vld1q_s32(b + i));
        const int32x4_t t = vshrq_n_s32(vaddq_s32(v, vhalf), 23);
        vst1q_s32(dst + i, vmlsq_s32(v, t, vq));
    }
#else
#if defined(__x86_64__) || defined(_M_X64)
    if (dsa_x86_has_avx512f()) {
        dsa_poly_add_reduce_avx512(dst, a, b);
        return;
    }
    if (dsa_x86_has_avx2()) [[likely]] {
        dsa_poly_add_reduce_avx2(dst, a, b);
        return;
    }
#endif
    for (int i = 0; i < 256; ++i) dst[i] = dsa_reduce32(a[i] + b[i]);
#endif
}

[[maybe_unused]] void dsa_poly_sub_reduce(std::int32_t dst[256], const std::int32_t a[256], const std::int32_t b[256]) noexcept {
#if defined(__aarch64__) || defined(__ARM_NEON)
    const int32x4_t vq = vdupq_n_s32(kDsaQ);
    const int32x4_t vhalf = vdupq_n_s32(1 << 22);
    for (int i = 0; i < 256; i += 4) {
        const int32x4_t v = vsubq_s32(vld1q_s32(a + i), vld1q_s32(b + i));
        const int32x4_t t = vshrq_n_s32(vaddq_s32(v, vhalf), 23);
        vst1q_s32(dst + i, vmlsq_s32(v, t, vq));
    }
#else
#if defined(__x86_64__) || defined(_M_X64)
    if (dsa_x86_has_avx512f()) {
        dsa_poly_sub_reduce_avx512(dst, a, b);
        return;
    }
    if (dsa_x86_has_avx2()) [[likely]] {
        dsa_poly_sub_reduce_avx2(dst, a, b);
        return;
    }
#endif
    for (int i = 0; i < 256; ++i) dst[i] = dsa_reduce32(a[i] - b[i]);
#endif
}

// FIPS 204 Alg 30 RejNTTPoly (SHAKE128 rejection sampling into [0, q-1]).
// Public seed rho only: 4-wide NEON / 8-wide AVX2 fast path hits 99.6%/99.2% of chunks with zero branches!
std::size_t dsa_rej_uniform(std::int32_t* dst, std::size_t filled, const std::uint8_t* buf, std::size_t len) noexcept {
    std::size_t pos = 0;
#if defined(__aarch64__)
    alignas(16) static constexpr std::uint8_t kUnpack4[16] = {
        0, 1, 2, 0xFF, 3, 4, 5, 0xFF, 6, 7, 8, 0xFF, 9, 10, 11, 0xFF
    };
    const uint8x16_t tbl = vld1q_u8(kUnpack4);
    const uint32x4_t vmask = vdupq_n_u32(0x7FFFFFu);
    const uint32x4_t vq = vdupq_n_u32(static_cast<std::uint32_t>(kDsaQ));
    while (filled + 4 <= 256 && pos + 16 <= len) {
        const uint8x16_t raw = vld1q_u8(buf + pos);
        const uint32x4_t vals = vandq_u32(vreinterpretq_u32_u8(vqtbl1q_u8(raw, tbl)), vmask);
        const uint32x4_t lt = vcltq_u32(vals, vq);
        if (vminvq_u32(lt) != 0u) [[likely]] {
            vst1q_s32(dst + filled, vreinterpretq_s32_u32(vals));
            filled += 4;
            pos += 12;
        } else {
            alignas(16) std::uint32_t tmp[4];
            vst1q_u32(tmp, vals);
            for (int j = 0; j < 4; ++j) {
                if (tmp[j] < static_cast<std::uint32_t>(kDsaQ)) {
                    dst[filled++] = static_cast<std::int32_t>(tmp[j]);
                }
            }
            pos += 12;
        }
    }
#elif defined(__x86_64__) || defined(_M_X64)
    if (dsa_x86_has_avx512f()) {
        dsa_rej_uniform_avx512(dst, filled, buf, len, pos);
    } else if (dsa_x86_has_avx2()) [[likely]] {
        dsa_rej_uniform_avx2(dst, filled, buf, len, pos);
    }
#endif
    while (filled < 256 && pos + 3 <= len) {
        std::uint32_t t = static_cast<std::uint32_t>(buf[pos]) |
                          (static_cast<std::uint32_t>(buf[pos + 1]) << 8) |
                          (static_cast<std::uint32_t>(buf[pos + 2] & 0x7Fu) << 16);
        pos += 3;
        if (t < static_cast<std::uint32_t>(kDsaQ)) {
            dst[filled++] = static_cast<std::int32_t>(t);
        }
    }
    return filled;
}

// Batched matrix A expansion (6x5 = 30 entries).
// On ARM64 FEAT_SHA3, pairs all 30 entries into 15 register-resident 5-block SHAKE128 x2 bursts!
void dsa_expand_matrix_a(std::span<const std::uint8_t, 32> rho, std::int32_t a_hat[6][5][256]) noexcept {
    std::array<std::pair<std::uint8_t, std::uint8_t>, 30> coords{};
    std::size_t idx = 0;
    for (std::uint8_t r = 0; r < kDsaK; ++r) {
        for (std::uint8_t s = 0; s < kDsaL; ++s) {
            coords[idx++] = {r, s};
        }
    }

#if defined(__aarch64__)
#if !defined(__ARM_FEATURE_SHA3)
    if (dsa_arm64_has_sha3())
#endif
    {
        for (std::size_t base = 0; base < 30; base += 3) {
            const auto [r0, s0] = coords[base + 0];
            const auto [r1, s1] = coords[base + 1];
            const auto [r2, s2] = coords[base + 2];
            const std::uint32_t ij0 = static_cast<std::uint32_t>(s0) | (static_cast<std::uint32_t>(r0) << 8);
            const std::uint32_t ij1 = static_cast<std::uint32_t>(s1) | (static_cast<std::uint32_t>(r1) << 8);
            const std::uint32_t ij2 = static_cast<std::uint32_t>(s2) | (static_cast<std::uint32_t>(r2) << 8);
            alignas(16) std::uint8_t b0[840], b1[840], b2[840];
            alignas(64) std::uint64_t st2[50], st1[25];
            const DsaShake128X3Args args{rho.data(), b0, b1, b2, st2, st1, ij0, ij1, ij2, 5u};
            fsus_shake128_x3_nblocks_arm64(&args);
            std::size_t c0 = dsa_rej_uniform(a_hat[r0][s0], 0, b0, 840);
            std::size_t c1 = dsa_rej_uniform(a_hat[r1][s1], 0, b1, 840);
            std::size_t c2 = dsa_rej_uniform(a_hat[r2][s2], 0, b2, 840);
            while (c0 < 256 || c1 < 256) [[unlikely]] {
                fsus_keccak_f1600_x2_arm64(st2);
                alignas(16) std::uint8_t e0[168], e1[168];
                for (std::size_t w = 0; w < 21; ++w) {
                    write_u64_le(e0 + w * 8, st2[2 * w + 0]);
                    write_u64_le(e1 + w * 8, st2[2 * w + 1]);
                }
                if (c0 < 256) c0 = dsa_rej_uniform(a_hat[r0][s0], c0, e0, 168);
                if (c1 < 256) c1 = dsa_rej_uniform(a_hat[r1][s1], c1, e1, 168);
            }
            while (c2 < 256) [[unlikely]] {
                fsus_keccak_f1600_arm64(st1);
                c2 = dsa_rej_uniform(a_hat[r2][s2], c2, reinterpret_cast<const std::uint8_t*>(st1), 168);
            }
        }
        return;
    }
#elif defined(__x86_64__)
    if (dsa_x86_has_avx512f()) {
        // Wave 18C: Expand all 30 matrix A entries in 4 x 8-way AVX-512 SHAKE128 bursts!
        const std::uint64_t r0 = read_u64_le(rho.data() + 0);
        const std::uint64_t r1 = read_u64_le(rho.data() + 8);
        const std::uint64_t r2 = read_u64_le(rho.data() + 16);
        const std::uint64_t r3 = read_u64_le(rho.data() + 24);
        for (std::size_t base = 0; base < 30; base += 8) {
            const std::size_t batch = std::min<std::size_t>(8, 30 - base);
            alignas(64) std::uint64_t st[200]{};
            for (std::size_t k = 0; k < 8; ++k) {
                const auto [row, col] = coords[base + (k < batch ? k : 0)];
                st[0 * 8 + k] = r0;
                st[1 * 8 + k] = r1;
                st[2 * 8 + k] = r2;
                st[3 * 8 + k] = r3;
                st[4 * 8 + k] = static_cast<std::uint64_t>(col) |
                                (static_cast<std::uint64_t>(row) << 8) |
                                (0x1FULL << 16);
                st[20 * 8 + k] = (0x80ULL << 56);
            }
            alignas(16) std::uint8_t blk[8][840];
            for (std::size_t b = 0; b < 5; ++b) {
                fsus_keccak_f1600_x8_avx512(st);
                for (std::size_t k = 0; k < batch; ++k) {
                    for (std::size_t w = 0; w < 21; ++w) {
                        write_u64_le(blk[k] + b * 168 + w * 8, st[w * 8 + k]);
                    }
                }
            }
            std::array<std::size_t, 8> ctr{};
            bool need_more = false;
            for (std::size_t k = 0; k < batch; ++k) {
                const auto [row, col] = coords[base + k];
                ctr[k] = dsa_rej_uniform(a_hat[row][col], 0, blk[k], 840);
                if (ctr[k] < 256) need_more = true;
            }
            while (need_more) [[unlikely]] {
                fsus_keccak_f1600_x8_avx512(st);
                need_more = false;
                for (std::size_t k = 0; k < batch; ++k) {
                    if (ctr[k] < 256) {
                        alignas(16) std::uint8_t e[168];
                        for (std::size_t w = 0; w < 21; ++w) write_u64_le(e + w * 8, st[w * 8 + k]);
                        const auto [row, col] = coords[base + k];
                        ctr[k] = dsa_rej_uniform(a_hat[row][col], ctr[k], e, 168);
                        if (ctr[k] < 256) need_more = true;
                    }
                }
            }
        }
        return;
    }
#endif

    for (std::size_t base = 0; base < 28; base += 4) {
        std::array<std::array<std::uint8_t, 34>, 4> seeds{};
        for (std::size_t w = 0; w < 4; ++w) {
            std::memcpy(seeds[w].data(), rho.data(), 32);
            // FIPS 204 Alg 32: rho || IntegerToBytes(s, 1) || IntegerToBytes(r, 1) (col first, then row!)
            seeds[w][32] = coords[base + w].second;
            seeds[w][33] = coords[base + w].first;
        }
        Shake4x xof(168);
        xof.absorb_once(seeds[0], seeds[1], seeds[2], seeds[3]);
        std::array<std::size_t, 4> ctr{};
        alignas(8) std::uint8_t b0[168], b1[168], b2[168], b3[168];
        while (ctr[0] < 256 || ctr[1] < 256 || ctr[2] < 256 || ctr[3] < 256) {
            xof.squeeze_block(b0, b1, b2, b3);
            for (std::size_t w = 0; w < 4; ++w) {
                if (ctr[w] < 256) {
                    const std::uint8_t* blk = (w == 0) ? b0 : (w == 1) ? b1 : (w == 2) ? b2 : b3;
                    ctr[w] = dsa_rej_uniform(a_hat[coords[base + w].first][coords[base + w].second], ctr[w], blk, 168);
                }
            }
        }
    }

    // Remaining 2 entries: (5, 3) and (5, 4)
    for (std::size_t p = 28; p < 30; ++p) {
        std::array<std::uint8_t, 34> seed{};
        std::memcpy(seed.data(), rho.data(), 32);
        seed[32] = coords[p].second;
        seed[33] = coords[p].first;
        KeccakSponge sp(168, 0x1Fu);
        sp.absorb(seed);
        std::size_t ctr = 0;
        alignas(8) std::uint8_t blk[168];
        while (ctr < 256) {
            sp.squeeze(blk);
            ctr = dsa_rej_uniform(a_hat[coords[p].first][coords[p].second], ctr, blk, 168);
        }
    }
}

#if defined(__x86_64__) || defined(_M_X64)
struct DsaEta4RejTable {
    alignas(64) std::array<std::array<std::uint8_t, 8>, 256> shuf{};
    alignas(64) std::array<std::uint8_t, 256> cnt{};
};

consteval DsaEta4RejTable build_dsa_eta4_rej_table() noexcept {
    DsaEta4RejTable t{};
    for (std::size_t m = 0; m < 256; ++m) {
        std::size_t out_pos = 0;
        for (std::size_t k = 0; k < 8; ++k) {
            if ((m >> k) & 1u) t.shuf[m][out_pos++] = static_cast<std::uint8_t>(k);
        }
        t.cnt[m] = static_cast<std::uint8_t>(out_pos);
        for (std::size_t k = out_pos; k < 8; ++k) t.shuf[m][k] = 255u;
    }
    return t;
}

constexpr DsaEta4RejTable kDsaEta4RejTbl = build_dsa_eta4_rej_table();

[[gnu::target("avx2"), gnu::always_inline]] inline void dsa_rej_eta4_sample8_avx2(
    std::int32_t* dst, std::size_t& filled, __m128i nibbles, __m128i vnine, __m128i veta) noexcept {
    const __m128i ok = _mm_cmpgt_epi8(vnine, nibbles);
    const std::uint8_t m = static_cast<std::uint8_t>(_mm_movemask_epi8(ok) & 0xFF);
    const std::size_t cnt = kDsaEta4RejTbl.cnt[m];
    const __m128i compacted = _mm_shuffle_epi8(
        nibbles, _mm_loadl_epi64(reinterpret_cast<const __m128i*>(kDsaEta4RejTbl.shuf[m].data())));
    const __m128i c0 = _mm_sub_epi32(veta, _mm_cvtepu8_epi32(compacted));
    const __m128i c1 = _mm_sub_epi32(veta, _mm_cvtepu8_epi32(_mm_srli_si128(compacted, 4)));
    if (filled + 8 <= 256) [[likely]] {
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + filled), c0);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + filled + 4), c1);
        filled += cnt;
    } else {
        alignas(16) std::int32_t tmp[8];
        _mm_store_si128(reinterpret_cast<__m128i*>(tmp), c0);
        _mm_store_si128(reinterpret_cast<__m128i*>(tmp + 4), c1);
        const std::size_t take = std::min(cnt, 256 - filled);
        for (std::size_t k = 0; k < take; ++k) dst[filled + k] = tmp[k];
        filled += take;
    }
}

[[gnu::target("avx2")]] std::size_t dsa_rej_eta4_avx2(
    std::int32_t* dst, std::size_t filled, const std::uint8_t* buf, std::size_t len) noexcept {
    std::size_t pos = 0;
    const __m128i v0f = _mm_set1_epi8(0x0f);
    const __m128i vnine = _mm_set1_epi8(9);
    const __m128i veta = _mm_set1_epi32(kDsaEta);
    while (filled < 256 && pos + 16 <= len) {
        const __m128i raw = _mm_loadu_si128(reinterpret_cast<const __m128i*>(buf + pos));
        const __m128i lo = _mm_and_si128(raw, v0f);
        const __m128i hi = _mm_and_si128(_mm_srli_epi16(raw, 4), v0f);
        const __m128i n0 = _mm_unpacklo_epi8(lo, hi);
        const __m128i n1 = _mm_unpackhi_epi8(lo, hi);
        dsa_rej_eta4_sample8_avx2(dst, filled, n0, vnine, veta);
        if (filled >= 256) break;
        dsa_rej_eta4_sample8_avx2(dst, filled, _mm_srli_si128(n0, 8), vnine, veta);
        if (filled >= 256) break;
        dsa_rej_eta4_sample8_avx2(dst, filled, n1, vnine, veta);
        if (filled >= 256) break;
        dsa_rej_eta4_sample8_avx2(dst, filled, _mm_srli_si128(n1, 8), vnine, veta);
        pos += 16;
    }
    _mm256_zeroupper();
    for (; pos < len && filled < 256; ++pos) {
        const std::uint32_t t0 = buf[pos] & 0x0Fu;
        const std::uint32_t t1 = buf[pos] >> 4;
        if (t0 < 9u) dst[filled++] = 4 - static_cast<std::int32_t>(t0);
        if (filled < 256 && t1 < 9u) dst[filled++] = 4 - static_cast<std::int32_t>(t1);
    }
    return filled;
}
#endif

// FIPS 204 Alg 31 RejBoundedPoly for eta = 4 (SHAKE256, nibbles < 9 -> 4 - nibble)
std::size_t dsa_rej_eta4(std::int32_t* dst, std::size_t filled, const std::uint8_t* buf, std::size_t len) noexcept {
#if defined(__x86_64__) || defined(_M_X64)
    if (dsa_x86_has_avx2()) [[likely]] {
        return dsa_rej_eta4_avx2(dst, filled, buf, len);
    }
#endif
    for (std::size_t pos = 0; pos < len && filled < 256; ++pos) {
        const std::uint32_t t0 = buf[pos] & 0x0Fu;
        const std::uint32_t t1 = buf[pos] >> 4;
        if (t0 < 9u) dst[filled++] = 4 - static_cast<std::int32_t>(t0);
        if (filled < 256 && t1 < 9u) dst[filled++] = 4 - static_cast<std::int32_t>(t1);
    }
    return filled;
}

void dsa_expand_s_eta4(std::span<const std::uint8_t, 64> rho_prime, std::int32_t s1[5][256], std::int32_t s2[6][256]) noexcept {
    // 11 polynomials total (nonces 0..10): two 4x batches (0..3, 4..7) + one 4x batch (8..10 + dummy)
    std::int32_t dummy[256];
    std::array<std::int32_t*, 12> ptrs = {
        s1[0], s1[1], s1[2], s1[3],
        s1[4], s2[0], s2[1], s2[2],
        s2[3], s2[4], s2[5], dummy,
    };
    for (std::size_t base = 0; base < 12; base += 4) {
        std::array<std::array<std::uint8_t, 66>, 4> seeds{};
        for (std::size_t w = 0; w < 4; ++w) {
            std::memcpy(seeds[w].data(), rho_prime.data(), 64);
            const std::uint16_t nonce = static_cast<std::uint16_t>(base + w);
            seeds[w][64] = static_cast<std::uint8_t>(nonce & 0xFFu);
            seeds[w][65] = static_cast<std::uint8_t>(nonce >> 8);
        }
        Shake4x xof(136);
        xof.absorb_once(seeds[0], seeds[1], seeds[2], seeds[3]);
        std::array<std::size_t, 4> ctr{};
        if (base == 8) ctr[3] = 256; // skip dummy
        alignas(8) std::uint8_t b0[136], b1[136], b2[136], b3[136];
        while (ctr[0] < 256 || ctr[1] < 256 || ctr[2] < 256 || ctr[3] < 256) {
            xof.squeeze_block(b0, b1, b2, b3);
            for (std::size_t w = 0; w < 4; ++w) {
                if (ctr[w] < 256) {
                    const std::uint8_t* blk = (w == 0) ? b0 : (w == 1) ? b1 : (w == 2) ? b2 : b3;
                    ctr[w] = dsa_rej_eta4(ptrs[base + w], ctr[w], blk, 136);
                }
            }
        }
        sec::secure_zero(seeds.data(), sizeof(seeds));
        sec::secure_zero(b0, sizeof(b0));
        sec::secure_zero(b1, sizeof(b1));
        sec::secure_zero(b2, sizeof(b2));
        sec::secure_zero(b3, sizeof(b3));
    }
    sec::secure_zero(dummy, sizeof(dummy));
}

// Packing & unpacking codecs (exact FIPS 204 bit layouts for ML-DSA-65)
#if defined(__x86_64__) || defined(_M_X64)
[[gnu::target("avx2")]] inline void dsa_store5_t1(__m128i p40, std::uint8_t* out5) noexcept {
    const std::uint64_t w = static_cast<std::uint64_t>(_mm_cvtsi128_si64(p40));
    const std::uint32_t lo4 = static_cast<std::uint32_t>(w);
    std::memcpy(out5, &lo4, 4);
    out5[4] = static_cast<std::uint8_t>(w >> 32);
}

[[gnu::target("avx2")]] inline void dsa_pack8_t1_avx2(__m256i n, std::uint8_t* out_lo5, std::uint8_t* out_hi5) noexcept {
    const __m256i vmask = _mm256_set1_epi32(0x3FF);
    const __m256i v64_lo = _mm256_set_epi32(0, -1, 0, -1, 0, -1, 0, -1);
    const __m256i t = _mm256_and_si256(n, vmask);
    const __m256i even = _mm256_and_si256(t, v64_lo);
    const __m256i odd = _mm256_srli_epi64(t, 32);
    const __m256i p20 = _mm256_or_si256(even, _mm256_slli_epi64(odd, 10));
    const __m256i p40 = _mm256_or_si256(p20, _mm256_slli_epi64(_mm256_srli_si256(p20, 8), 20));
    dsa_store5_t1(_mm256_castsi256_si128(p40), out_lo5);
    dsa_store5_t1(_mm256_extracti128_si256(p40, 1), out_hi5);
}

[[gnu::target("avx2")]] inline __m256i dsa_unpack8_t1_avx2(const std::uint8_t* in10) noexcept {
    const __m256i vidx = _mm256_broadcastsi128_si256(
        _mm_setr_epi8(0, 1, 2, 3, 1, 2, 3, 4, 2, 3, 4, 5, 3, 4, 5, 6));
    const __m256i vshift = _mm256_setr_epi32(0, 2, 4, 6, 0, 2, 4, 6);
    const __m256i vmask = _mm256_set1_epi32(0x3FF);
    const __m128i lo_bytes = _mm_loadu_si128(reinterpret_cast<const __m128i*>(in10));
    const __m128i hi_bytes = _mm_loadu_si128(reinterpret_cast<const __m128i*>(in10 + 5));
    const __m256i raw = _mm256_inserti128_si256(_mm256_castsi128_si256(lo_bytes), hi_bytes, 1);
    return _mm256_and_si256(_mm256_srlv_epi32(_mm256_shuffle_epi8(raw, vidx), vshift), vmask);
}

[[gnu::target("avx2")]] void dsa_pack_t1_avx2(std::uint8_t* out320, const std::int32_t p[256]) noexcept {
    for (std::size_t i = 0; i < 32; ++i) {
        const __m256i c = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + 8 * i));
        dsa_pack8_t1_avx2(c, out320 + 10 * i, out320 + 10 * i + 5);
    }
    _mm256_zeroupper();
}

[[gnu::target("avx2")]] void dsa_unpack_t1_avx2(std::int32_t p[256], const std::uint8_t* in320) noexcept {
    for (std::size_t i = 0; i < 31; ++i) {
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(p + 8 * i), dsa_unpack8_t1_avx2(in320 + 10 * i));
    }
    alignas(16) std::uint8_t tail[32]{};
    std::memcpy(tail, in320 + 310, 10);
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(p + 248), dsa_unpack8_t1_avx2(tail));
    _mm256_zeroupper();
}
#endif

void dsa_pack_t1(std::uint8_t* out320, const std::int32_t p[256]) noexcept {
#if defined(__x86_64__) || defined(_M_X64)
    if (dsa_x86_has_avx2()) [[likely]] {
        dsa_pack_t1_avx2(out320, p);
        return;
    }
#endif
    for (std::size_t i = 0; i < 64; ++i) {
        const std::uint32_t a0 = static_cast<std::uint32_t>(p[4 * i + 0]);
        const std::uint32_t a1 = static_cast<std::uint32_t>(p[4 * i + 1]);
        const std::uint32_t a2 = static_cast<std::uint32_t>(p[4 * i + 2]);
        const std::uint32_t a3 = static_cast<std::uint32_t>(p[4 * i + 3]);
        out320[5 * i + 0] = static_cast<std::uint8_t>(a0);
        out320[5 * i + 1] = static_cast<std::uint8_t>((a0 >> 8) | (a1 << 2));
        out320[5 * i + 2] = static_cast<std::uint8_t>((a1 >> 6) | (a2 << 4));
        out320[5 * i + 3] = static_cast<std::uint8_t>((a2 >> 4) | (a3 << 6));
        out320[5 * i + 4] = static_cast<std::uint8_t>(a3 >> 2);
    }
}

void dsa_unpack_t1(std::int32_t p[256], const std::uint8_t* in320) noexcept {
#if defined(__x86_64__) || defined(_M_X64)
    if (dsa_x86_has_avx2()) [[likely]] {
        dsa_unpack_t1_avx2(p, in320);
        return;
    }
#endif
    for (std::size_t i = 0; i < 64; ++i) {
        p[4 * i + 0] = static_cast<std::int32_t>((static_cast<std::uint32_t>(in320[5 * i + 0]) | (static_cast<std::uint32_t>(in320[5 * i + 1]) << 8)) & 0x3FFu);
        p[4 * i + 1] = static_cast<std::int32_t>(((static_cast<std::uint32_t>(in320[5 * i + 1]) >> 2) | (static_cast<std::uint32_t>(in320[5 * i + 2]) << 6)) & 0x3FFu);
        p[4 * i + 2] = static_cast<std::int32_t>(((static_cast<std::uint32_t>(in320[5 * i + 2]) >> 4) | (static_cast<std::uint32_t>(in320[5 * i + 3]) << 4)) & 0x3FFu);
        p[4 * i + 3] = static_cast<std::int32_t>(((static_cast<std::uint32_t>(in320[5 * i + 3]) >> 6) | (static_cast<std::uint32_t>(in320[5 * i + 4]) << 2)) & 0x3FFu);
    }
}

#if defined(__x86_64__) || defined(_M_X64)
[[gnu::target("avx2")]] inline void dsa_pack8_t0_avx2(__m256i p, std::uint8_t* out13) noexcept {
    const __m256i t = _mm256_and_si256(
        _mm256_sub_epi32(_mm256_set1_epi32(1 << 12), p), _mm256_set1_epi32(0x1FFF));
    const __m256i v64_lo = _mm256_set_epi32(0, -1, 0, -1, 0, -1, 0, -1);
    const __m256i even = _mm256_and_si256(t, v64_lo);
    const __m256i odd = _mm256_srli_epi64(t, 32);
    const __m256i p26 = _mm256_or_si256(even, _mm256_slli_epi64(odd, 13));
    const std::uint64_t a = static_cast<std::uint64_t>(_mm256_extract_epi64(p26, 0));
    const std::uint64_t b = static_cast<std::uint64_t>(_mm256_extract_epi64(p26, 1));
    const std::uint64_t c = static_cast<std::uint64_t>(_mm256_extract_epi64(p26, 2));
    const std::uint64_t d = static_cast<std::uint64_t>(_mm256_extract_epi64(p26, 3));
    const std::uint64_t lo = a | (b << 26) | (c << 52);
    const std::uint64_t hi = (c >> 12) | (d << 14);
    std::memcpy(out13, &lo, 8);
    const std::uint32_t hi4 = static_cast<std::uint32_t>(hi);
    std::memcpy(out13 + 8, &hi4, 4);
    out13[12] = static_cast<std::uint8_t>(hi >> 32);
}

[[gnu::target("avx2")]] inline __m256i dsa_unpack8_t0_avx2(const std::uint8_t* in13) noexcept {
    const __m256i vidx = _mm256_setr_epi8(
        0, 1, 2, 3, 1, 2, 3, 4, 3, 4, 5, 6, 4, 5, 6, 7,
        6, 7, 8, 9, 8, 9, 10, 11, 9, 10, 11, 12, 11, 12, 13, 14);
    const __m256i vshift = _mm256_setr_epi32(0, 5, 2, 7, 4, 1, 6, 3);
    const __m128i raw = _mm_loadu_si128(reinterpret_cast<const __m128i*>(in13));
    const __m256i shuf = _mm256_shuffle_epi8(_mm256_broadcastsi128_si256(raw), vidx);
    const __m256i u = _mm256_and_si256(_mm256_srlv_epi32(shuf, vshift), _mm256_set1_epi32(0x1FFF));
    return _mm256_sub_epi32(_mm256_set1_epi32(1 << 12), u);
}

[[gnu::target("avx2")]] void dsa_pack_t0_avx2(std::uint8_t* out416, const std::int32_t p[256]) noexcept {
    for (std::size_t i = 0; i < 32; ++i) {
        dsa_pack8_t0_avx2(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + 8 * i)), out416 + 13 * i);
    }
    _mm256_zeroupper();
}

[[gnu::target("avx2")]] void dsa_unpack_t0_avx2(std::int32_t p[256], const std::uint8_t* in416) noexcept {
    for (std::size_t i = 0; i < 31; ++i) {
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(p + 8 * i), dsa_unpack8_t0_avx2(in416 + 13 * i));
    }
    alignas(16) std::uint8_t tail[16]{};
    std::memcpy(tail, in416 + 403, 13);
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(p + 248), dsa_unpack8_t0_avx2(tail));
    _mm256_zeroupper();
}
#endif

void dsa_pack_t0(std::uint8_t* out416, const std::int32_t p[256]) noexcept {
#if defined(__x86_64__) || defined(_M_X64)
    if (dsa_x86_has_avx2()) [[likely]] {
        dsa_pack_t0_avx2(out416, p);
        return;
    }
#endif
    for (std::size_t i = 0; i < 32; ++i) {
        std::uint32_t t[8];
        for (std::size_t j = 0; j < 8; ++j) t[j] = static_cast<std::uint32_t>((1 << 12) - p[8 * i + j]);
        out416[13 * i + 0]  = static_cast<std::uint8_t>(t[0]);
        out416[13 * i + 1]  = static_cast<std::uint8_t>((t[0] >> 8) | (t[1] << 5));
        out416[13 * i + 2]  = static_cast<std::uint8_t>(t[1] >> 3);
        out416[13 * i + 3]  = static_cast<std::uint8_t>((t[1] >> 11) | (t[2] << 2));
        out416[13 * i + 4]  = static_cast<std::uint8_t>((t[2] >> 6) | (t[3] << 7));
        out416[13 * i + 5]  = static_cast<std::uint8_t>(t[3] >> 1);
        out416[13 * i + 6]  = static_cast<std::uint8_t>((t[3] >> 9) | (t[4] << 4));
        out416[13 * i + 7]  = static_cast<std::uint8_t>(t[4] >> 4);
        out416[13 * i + 8]  = static_cast<std::uint8_t>((t[4] >> 12) | (t[5] << 1));
        out416[13 * i + 9]  = static_cast<std::uint8_t>((t[5] >> 7) | (t[6] << 6));
        out416[13 * i + 10] = static_cast<std::uint8_t>(t[6] >> 2);
        out416[13 * i + 11] = static_cast<std::uint8_t>((t[6] >> 10) | (t[7] << 3));
        out416[13 * i + 12] = static_cast<std::uint8_t>(t[7] >> 5);
    }
}

void dsa_unpack_t0(std::int32_t p[256], const std::uint8_t* in416) noexcept {
#if defined(__x86_64__) || defined(_M_X64)
    if (dsa_x86_has_avx2()) [[likely]] {
        dsa_unpack_t0_avx2(p, in416);
        return;
    }
#endif
    for (std::size_t i = 0; i < 32; ++i) {
        const std::uint8_t* s = in416 + 13 * i;
        std::uint32_t t[8];
        t[0] = (static_cast<std::uint32_t>(s[0]) | (static_cast<std::uint32_t>(s[1]) << 8)) & 0x1FFFu;
        t[1] = ((static_cast<std::uint32_t>(s[1]) >> 5) | (static_cast<std::uint32_t>(s[2]) << 3) | (static_cast<std::uint32_t>(s[3]) << 11)) & 0x1FFFu;
        t[2] = ((static_cast<std::uint32_t>(s[3]) >> 2) | (static_cast<std::uint32_t>(s[4]) << 6)) & 0x1FFFu;
        t[3] = ((static_cast<std::uint32_t>(s[4]) >> 7) | (static_cast<std::uint32_t>(s[5]) << 1) | (static_cast<std::uint32_t>(s[6]) << 9)) & 0x1FFFu;
        t[4] = ((static_cast<std::uint32_t>(s[6]) >> 4) | (static_cast<std::uint32_t>(s[7]) << 4) | (static_cast<std::uint32_t>(s[8]) << 12)) & 0x1FFFu;
        t[5] = ((static_cast<std::uint32_t>(s[8]) >> 1) | (static_cast<std::uint32_t>(s[9]) << 7)) & 0x1FFFu;
        t[6] = ((static_cast<std::uint32_t>(s[9]) >> 6) | (static_cast<std::uint32_t>(s[10]) << 2) | (static_cast<std::uint32_t>(s[11]) << 10)) & 0x1FFFu;
        t[7] = ((static_cast<std::uint32_t>(s[11]) >> 3) | (static_cast<std::uint32_t>(s[12]) << 5)) & 0x1FFFu;
        for (std::size_t j = 0; j < 8; ++j) p[8 * i + j] = (1 << 12) - static_cast<std::int32_t>(t[j]);
    }
}

#if defined(__x86_64__) || defined(_M_X64)
[[gnu::target("avx2")]] void dsa_pack_eta4_avx2(std::uint8_t* out128, const std::int32_t p[256]) noexcept {
    const __m256i veta = _mm256_set1_epi32(kDsaEta);
    for (std::size_t i = 0; i < 16; ++i) {
        const __m256i a = _mm256_sub_epi32(veta, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + 16 * i)));
        const __m256i b = _mm256_sub_epi32(veta, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + 16 * i + 8)));
        const __m128i packed16 = _mm_packus_epi32(_mm256_castsi256_si128(a), _mm256_extracti128_si256(a, 1));
        const __m128i packed16b = _mm_packus_epi32(_mm256_castsi256_si128(b), _mm256_extracti128_si256(b, 1));
        const __m128i bytes = _mm_packus_epi16(packed16, packed16b);
        const __m128i even = _mm_and_si128(bytes, _mm_set1_epi16(0x00ff));
        const __m128i odd = _mm_slli_epi16(_mm_srli_epi16(bytes, 8), 4);
        const __m128i nibbles = _mm_packus_epi16(_mm_or_si128(even, odd), _mm_setzero_si128());
        _mm_storel_epi64(reinterpret_cast<__m128i*>(out128 + 8 * i), nibbles);
    }
    _mm256_zeroupper();
}

[[gnu::target("avx2")]] [[nodiscard]] bool dsa_eta4_bytes_valid_avx2(const std::uint8_t* in128) noexcept {
    const __m256i v0f = _mm256_set1_epi8(0x0f);
    const __m256i v8 = _mm256_set1_epi8(8);
    for (std::size_t i = 0; i < 128; i += 32) {
        const __m256i raw = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(in128 + i));
        const __m256i lo = _mm256_and_si256(raw, v0f);
        const __m256i hi = _mm256_and_si256(_mm256_srli_epi16(raw, 4), v0f);
        const __m256i bad = _mm256_or_si256(_mm256_cmpgt_epi8(lo, v8), _mm256_cmpgt_epi8(hi, v8));
        if (_mm256_movemask_epi8(bad) != 0) {
            _mm256_zeroupper();
            return false;
        }
    }
    _mm256_zeroupper();
    return true;
}

[[gnu::target("avx2")]] void dsa_unpack_eta4_avx2(std::int32_t p[256], const std::uint8_t* in128) noexcept {
    const __m128i v0f = _mm_set1_epi8(0x0f);
    const __m256i veta = _mm256_set1_epi32(kDsaEta);
    for (std::size_t i = 0; i < 8; ++i) {
        const __m128i raw = _mm_loadu_si128(reinterpret_cast<const __m128i*>(in128 + 16 * i));
        const __m128i lo = _mm_and_si128(raw, v0f);
        const __m128i hi = _mm_and_si128(_mm_srli_epi16(raw, 4), v0f);
        const __m128i n0 = _mm_unpacklo_epi8(lo, hi);
        const __m128i n1 = _mm_unpackhi_epi8(lo, hi);
        const __m256i c0 = _mm256_sub_epi32(veta, _mm256_cvtepu8_epi32(n0));
        const __m256i c1 = _mm256_sub_epi32(veta, _mm256_cvtepu8_epi32(_mm_srli_si128(n0, 8)));
        const __m256i c2 = _mm256_sub_epi32(veta, _mm256_cvtepu8_epi32(n1));
        const __m256i c3 = _mm256_sub_epi32(veta, _mm256_cvtepu8_epi32(_mm_srli_si128(n1, 8)));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(p + 32 * i + 0), c0);
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(p + 32 * i + 8), c1);
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(p + 32 * i + 16), c2);
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(p + 32 * i + 24), c3);
    }
    _mm256_zeroupper();
}
#endif

void dsa_pack_eta4(std::uint8_t* out128, const std::int32_t p[256]) noexcept {
#if defined(__x86_64__) || defined(_M_X64)
    if (dsa_x86_has_avx2()) [[likely]] {
        dsa_pack_eta4_avx2(out128, p);
        return;
    }
#endif
    for (std::size_t i = 0; i < 128; ++i) {
        const std::uint8_t t0 = static_cast<std::uint8_t>(kDsaEta - p[2 * i + 0]);
        const std::uint8_t t1 = static_cast<std::uint8_t>(kDsaEta - p[2 * i + 1]);
        out128[i] = static_cast<std::uint8_t>(t0 | (t1 << 4));
    }
}

void dsa_unpack_eta4(std::int32_t p[256], const std::uint8_t* in128) noexcept {
#if defined(__x86_64__) || defined(_M_X64)
    if (dsa_x86_has_avx2()) [[likely]] {
        dsa_unpack_eta4_avx2(p, in128);
        return;
    }
#endif
    for (std::size_t i = 0; i < 128; ++i) {
        p[2 * i + 0] = kDsaEta - static_cast<std::int32_t>(in128[i] & 0x0Fu);
        p[2 * i + 1] = kDsaEta - static_cast<std::int32_t>(in128[i] >> 4);
    }
}

#if defined(__x86_64__) || defined(_M_X64)
[[gnu::target("avx2")]] inline __m256i dsa_unpack8_z20_avx2(const std::uint8_t* in20) noexcept {
    const __m256i vidx = _mm256_broadcastsi128_si256(
        _mm_setr_epi8(0, 1, 2, -1, 2, 3, 4, -1, 5, 6, 7, -1, 7, 8, 9, -1));
    const __m256i vmask = _mm256_set1_epi32(0xFFFFF);
    const __m256i vgamma1 = _mm256_set1_epi32(kDsaGamma1);
    const __m128i lo_bytes = _mm_loadu_si128(reinterpret_cast<const __m128i*>(in20));
    const __m128i hi_bytes = _mm_loadu_si128(reinterpret_cast<const __m128i*>(in20 + 10));
    const __m256i raw = _mm256_inserti128_si256(_mm256_castsi128_si256(lo_bytes), hi_bytes, 1);
    const __m256i shuf = _mm256_shuffle_epi8(raw, vidx);
    const __m256i u = _mm256_and_si256(_mm256_blend_epi16(shuf, _mm256_srli_epi32(shuf, 4), 0xCC), vmask);
    return _mm256_sub_epi32(vgamma1, u);
}

[[gnu::target("avx2")]] void dsa_pack_z20_avx2(std::uint8_t* out640, const std::int32_t p[256]) noexcept {
    const __m256i vpack = _mm256_broadcastsi128_si256(
        _mm_setr_epi8(0, 1, 2, 3, 4, 8, 9, 10, 11, 12, -1, -1, -1, -1, -1, -1));
    const __m256i vgamma1 = _mm256_set1_epi32(kDsaGamma1);
    const __m256i v64_lo = _mm256_set_epi32(0, -1, 0, -1, 0, -1, 0, -1);
    for (std::size_t i = 0; i < 32; ++i) {
        const __m256i t = _mm256_sub_epi32(
            vgamma1, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + 8 * i)));
        const __m256i even = _mm256_and_si256(t, v64_lo);
        const __m256i odd = _mm256_slli_epi64(_mm256_srli_epi64(t, 32), 20);
        const __m256i bytes = _mm256_shuffle_epi8(_mm256_or_si256(even, odd), vpack);
        const __m128i lo = _mm256_castsi256_si128(bytes);
        const __m128i hi = _mm256_extracti128_si256(bytes, 1);
        _mm_storel_epi64(reinterpret_cast<__m128i*>(out640 + 20 * i), lo);
        const std::uint16_t lo2 = static_cast<std::uint16_t>(_mm_extract_epi16(lo, 4));
        std::memcpy(out640 + 20 * i + 8, &lo2, 2);
        _mm_storel_epi64(reinterpret_cast<__m128i*>(out640 + 20 * i + 10), hi);
        const std::uint16_t hi2 = static_cast<std::uint16_t>(_mm_extract_epi16(hi, 4));
        std::memcpy(out640 + 20 * i + 18, &hi2, 2);
    }
    _mm256_zeroupper();
}

[[gnu::target("avx2")]] void dsa_unpack_z20_avx2(std::int32_t p[256], const std::uint8_t* in640) noexcept {
    for (std::size_t i = 0; i < 31; ++i) {
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(p + 8 * i), dsa_unpack8_z20_avx2(in640 + 20 * i));
    }
    alignas(32) std::uint8_t tail[32]{};
    std::memcpy(tail, in640 + 620, 20);
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(p + 248), dsa_unpack8_z20_avx2(tail));
    _mm256_zeroupper();
}

[[gnu::target("avx2")]] void dsa_unpack_z20_dual_avx2(
    std::int32_t p0[256], std::int32_t p1[256], const std::uint8_t* in640) noexcept {
    for (std::size_t i = 0; i < 31; ++i) {
        const __m256i v = dsa_unpack8_z20_avx2(in640 + 20 * i);
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(p0 + 8 * i), v);
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(p1 + 8 * i), v);
    }
    alignas(32) std::uint8_t tail[32]{};
    std::memcpy(tail, in640 + 620, 20);
    const __m256i last = dsa_unpack8_z20_avx2(tail);
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(p0 + 248), last);
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(p1 + 248), last);
    _mm256_zeroupper();
}

[[gnu::target("avx2")]] [[nodiscard]] bool dsa_unpack_z20_chknorm_avx2(
    std::int32_t p[256], const std::uint8_t* in640, std::int32_t bound) noexcept {
    const __m256i vbound_m1 = _mm256_set1_epi32(bound - 1);
    __m256i bad = _mm256_setzero_si256();
    for (std::size_t i = 0; i < 31; ++i) {
        const __m256i v = dsa_unpack8_z20_avx2(in640 + 20 * i);
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(p + 8 * i), v);
        bad = _mm256_or_si256(bad, _mm256_cmpgt_epi32(_mm256_abs_epi32(v), vbound_m1));
    }
    alignas(32) std::uint8_t tail[32]{};
    std::memcpy(tail, in640 + 620, 20);
    const __m256i last = dsa_unpack8_z20_avx2(tail);
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(p + 248), last);
    bad = _mm256_or_si256(bad, _mm256_cmpgt_epi32(_mm256_abs_epi32(last), vbound_m1));
    const bool failed = _mm256_movemask_epi8(bad) != 0;
    _mm256_zeroupper();
    return failed;
}
#endif

// 20-bit packing for z and y (gamma1 = 2^19 -> 640 bytes per poly; 4 coeffs -> 10 bytes)
void dsa_pack_z20(std::uint8_t* out640, const std::int32_t p[256]) noexcept {
#if defined(__aarch64__)
    static constexpr std::uint8_t kPack10[16] = {
        0, 1, 2, 3, 4,  8, 9, 10, 11, 12,  255, 255, 255, 255, 255, 255
    };
    const uint8x16_t vpack = vld1q_u8(kPack10);
    const int32x4_t vg1 = vdupq_n_s32(kDsaGamma1);
    const uint64x2_t vmask20 = vdupq_n_u64(0xFFFFFULL);
    for (std::size_t i = 0; i < 64; ++i) {
        const uint32x4_t t = vreinterpretq_u32_s32(vsubq_s32(vg1, vld1q_s32(p + 4 * i)));
        const uint64x2_t u = vreinterpretq_u64_u32(t);
        const uint64x2_t p40 = vorrq_u64(vandq_u64(u, vmask20), vshlq_n_u64(vshrq_n_u64(u, 32), 20));
        const uint8x16_t bytes = vqtbl1q_u8(vreinterpretq_u8_u64(p40), vpack);
        vst1_u8(out640 + 10 * i, vget_low_u8(bytes));
        const std::uint16_t hi2 = vgetq_lane_u16(vreinterpretq_u16_u8(bytes), 4);
        std::memcpy(out640 + 10 * i + 8, &hi2, 2);
    }
#elif defined(__x86_64__) && defined(__SSE4_1__)
    if (dsa_x86_has_avx2()) [[likely]] {
        dsa_pack_z20_avx2(out640, p);
        return;
    }
    const __m128i vpack = _mm_setr_epi8(0, 1, 2, 3, 4, 8, 9, 10, 11, 12, -1, -1, -1, -1, -1, -1);
    const __m128i vgamma1 = _mm_set1_epi32(kDsaGamma1);
    const __m128i v64_lo = _mm_set_epi32(0, -1, 0, -1);
    for (std::size_t i = 0; i < 64; ++i) {
        const __m128i t = _mm_sub_epi32(vgamma1, _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 4 * i)));
        const __m128i even = _mm_and_si128(t, v64_lo);
        const __m128i odd = _mm_slli_epi64(_mm_srli_epi64(t, 32), 20);
        const __m128i bytes = _mm_shuffle_epi8(_mm_or_si128(even, odd), vpack);
        _mm_storel_epi64(reinterpret_cast<__m128i*>(out640 + 10 * i), bytes);
        const std::uint16_t hi2 = static_cast<std::uint16_t>(_mm_extract_epi16(bytes, 4));
        std::memcpy(out640 + 10 * i + 8, &hi2, 2);
    }
#else
    for (std::size_t i = 0; i < 64; ++i) {
        const std::uint64_t t0 = static_cast<std::uint32_t>(kDsaGamma1 - p[4 * i + 0]);
        const std::uint64_t t1 = static_cast<std::uint32_t>(kDsaGamma1 - p[4 * i + 1]);
        const std::uint64_t t2 = static_cast<std::uint32_t>(kDsaGamma1 - p[4 * i + 2]);
        const std::uint64_t t3 = static_cast<std::uint32_t>(kDsaGamma1 - p[4 * i + 3]);
        const std::uint64_t w0 = t0 | (t1 << 20) | (t2 << 40) | ((t3 & 0xFULL) << 60);
        const std::uint16_t w1 = static_cast<std::uint16_t>(t3 >> 4);
        std::memcpy(out640 + 10 * i + 0, &w0, 8);
        std::memcpy(out640 + 10 * i + 8, &w1, 2);
    }
#endif
}

void dsa_unpack_z20(std::int32_t p[256], const std::uint8_t* in640) noexcept {
#if defined(__aarch64__)
    static constexpr std::uint8_t kIdx[16] = {
        0, 1, 2, 255,  2, 3, 4, 255,  5, 6, 7, 255,  7, 8, 9, 255
    };
    static constexpr std::int32_t kShift[4] = {0, -4, 0, -4};
    const uint8x16_t vidx = vld1q_u8(kIdx);
    const int32x4_t vshift = vld1q_s32(kShift);
    const uint32x4_t vmask = vdupq_n_u32(0xFFFFFu);
    const int32x4_t vgamma1 = vdupq_n_s32(kDsaGamma1);
    for (std::size_t i = 0; i < 63; ++i) {
        const uint8x16_t raw = vld1q_u8(in640 + 10 * i);
        const uint32x4_t u = vandq_u32(vshlq_u32(vreinterpretq_u32_u8(vqtbl1q_u8(raw, vidx)), vshift), vmask);
        vst1q_s32(p + 4 * i, vsubq_s32(vgamma1, vreinterpretq_s32_u32(u)));
    }
    for (std::size_t i = 126; i < 128; ++i) {
        const std::uint8_t* s = in640 + 5 * i;
        const std::uint32_t t0 = (static_cast<std::uint32_t>(s[0]) | (static_cast<std::uint32_t>(s[1]) << 8) | (static_cast<std::uint32_t>(s[2]) << 16)) & 0xFFFFFu;
        const std::uint32_t t1 = ((static_cast<std::uint32_t>(s[2]) >> 4) | (static_cast<std::uint32_t>(s[3]) << 4) | (static_cast<std::uint32_t>(s[4]) << 12)) & 0xFFFFFu;
        p[2 * i + 0] = kDsaGamma1 - static_cast<std::int32_t>(t0);
        p[2 * i + 1] = kDsaGamma1 - static_cast<std::int32_t>(t1);
    }
#elif defined(__x86_64__) && defined(__SSE4_1__)
    if (dsa_x86_has_avx2()) [[likely]] {
        dsa_unpack_z20_avx2(p, in640);
        return;
    }
    const __m128i vidx = _mm_setr_epi8(0, 1, 2, -1, 2, 3, 4, -1, 5, 6, 7, -1, 7, 8, 9, -1);
    const __m128i vmask = _mm_set1_epi32(0xFFFFF);
    const __m128i vgamma1 = _mm_set1_epi32(kDsaGamma1);
    for (std::size_t i = 0; i < 63; ++i) {
        const __m128i raw = _mm_loadu_si128(reinterpret_cast<const __m128i*>(in640 + 10 * i));
        const __m128i shuf = _mm_shuffle_epi8(raw, vidx);
        const __m128i u = _mm_and_si128(_mm_blend_epi16(shuf, _mm_srli_epi32(shuf, 4), 0xCC), vmask);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(p + 4 * i), _mm_sub_epi32(vgamma1, u));
    }
    for (std::size_t i = 126; i < 128; ++i) {
        const std::uint8_t* s = in640 + 5 * i;
        const std::uint32_t t0 = (static_cast<std::uint32_t>(s[0]) | (static_cast<std::uint32_t>(s[1]) << 8) | (static_cast<std::uint32_t>(s[2]) << 16)) & 0xFFFFFu;
        const std::uint32_t t1 = ((static_cast<std::uint32_t>(s[2]) >> 4) | (static_cast<std::uint32_t>(s[3]) << 4) | (static_cast<std::uint32_t>(s[4]) << 12)) & 0xFFFFFu;
        p[2 * i + 0] = kDsaGamma1 - static_cast<std::int32_t>(t0);
        p[2 * i + 1] = kDsaGamma1 - static_cast<std::int32_t>(t1);
    }
#else
    for (std::size_t i = 0; i < 128; ++i) {
        const std::uint8_t* s = in640 + 5 * i;
        const std::uint32_t t0 = (static_cast<std::uint32_t>(s[0]) | (static_cast<std::uint32_t>(s[1]) << 8) | (static_cast<std::uint32_t>(s[2]) << 16)) & 0xFFFFFu;
        const std::uint32_t t1 = ((static_cast<std::uint32_t>(s[2]) >> 4) | (static_cast<std::uint32_t>(s[3]) << 4) | (static_cast<std::uint32_t>(s[4]) << 12)) & 0xFFFFFu;
        p[2 * i + 0] = kDsaGamma1 - static_cast<std::int32_t>(t0);
        p[2 * i + 1] = kDsaGamma1 - static_cast<std::int32_t>(t1);
    }
#endif
}

// Dual-output 20-bit unpack: writes directly to BOTH y[i] and y_hat[i] (eliminates 5 KiB memcpy/attempt!).
[[maybe_unused]] inline void dsa_unpack_z20_dual(std::int32_t p0[256], std::int32_t p1[256], const std::uint8_t* in640) noexcept {
#if defined(__aarch64__)
    static constexpr std::uint8_t kIdx[16] = {
        0, 1, 2, 255,  2, 3, 4, 255,  5, 6, 7, 255,  7, 8, 9, 255
    };
    static constexpr std::int32_t kShift[4] = {0, -4, 0, -4};
    const uint8x16_t vidx = vld1q_u8(kIdx);
    const int32x4_t vshift = vld1q_s32(kShift);
    const uint32x4_t vmask = vdupq_n_u32(0xFFFFFu);
    const int32x4_t vgamma1 = vdupq_n_s32(kDsaGamma1);
    for (std::size_t i = 0; i < 63; ++i) {
        const uint8x16_t raw = vld1q_u8(in640 + 10 * i);
        const uint32x4_t u = vandq_u32(vshlq_u32(vreinterpretq_u32_u8(vqtbl1q_u8(raw, vidx)), vshift), vmask);
        const int32x4_t v = vsubq_s32(vgamma1, vreinterpretq_s32_u32(u));
        vst1q_s32(p0 + 4 * i, v);
        vst1q_s32(p1 + 4 * i, v);
    }
    for (std::size_t i = 126; i < 128; ++i) {
        const std::uint8_t* s = in640 + 5 * i;
        const std::uint32_t t0 = (static_cast<std::uint32_t>(s[0]) | (static_cast<std::uint32_t>(s[1]) << 8) | (static_cast<std::uint32_t>(s[2]) << 16)) & 0xFFFFFu;
        const std::uint32_t t1 = ((static_cast<std::uint32_t>(s[2]) >> 4) | (static_cast<std::uint32_t>(s[3]) << 4) | (static_cast<std::uint32_t>(s[4]) << 12)) & 0xFFFFFu;
        const std::int32_t v0 = kDsaGamma1 - static_cast<std::int32_t>(t0);
        const std::int32_t v1 = kDsaGamma1 - static_cast<std::int32_t>(t1);
        p0[2 * i + 0] = v0; p1[2 * i + 0] = v0;
        p0[2 * i + 1] = v1; p1[2 * i + 1] = v1;
    }
#elif defined(__x86_64__) && defined(__SSE4_1__)
    if (dsa_x86_has_avx2()) [[likely]] {
        dsa_unpack_z20_dual_avx2(p0, p1, in640);
        return;
    }
    const __m128i vidx = _mm_setr_epi8(0, 1, 2, -1, 2, 3, 4, -1, 5, 6, 7, -1, 7, 8, 9, -1);
    const __m128i vmask = _mm_set1_epi32(0xFFFFF);
    const __m128i vgamma1 = _mm_set1_epi32(kDsaGamma1);
    for (std::size_t i = 0; i < 63; ++i) {
        const __m128i raw = _mm_loadu_si128(reinterpret_cast<const __m128i*>(in640 + 10 * i));
        const __m128i shuf = _mm_shuffle_epi8(raw, vidx);
        const __m128i u = _mm_and_si128(_mm_blend_epi16(shuf, _mm_srli_epi32(shuf, 4), 0xCC), vmask);
        const __m128i v = _mm_sub_epi32(vgamma1, u);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(p0 + 4 * i), v);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(p1 + 4 * i), v);
    }
    for (std::size_t i = 126; i < 128; ++i) {
        const std::uint8_t* s = in640 + 5 * i;
        const std::uint32_t t0 = (static_cast<std::uint32_t>(s[0]) | (static_cast<std::uint32_t>(s[1]) << 8) | (static_cast<std::uint32_t>(s[2]) << 16)) & 0xFFFFFu;
        const std::uint32_t t1 = ((static_cast<std::uint32_t>(s[2]) >> 4) | (static_cast<std::uint32_t>(s[3]) << 4) | (static_cast<std::uint32_t>(s[4]) << 12)) & 0xFFFFFu;
        const std::int32_t v0 = kDsaGamma1 - static_cast<std::int32_t>(t0);
        const std::int32_t v1 = kDsaGamma1 - static_cast<std::int32_t>(t1);
        p0[2 * i + 0] = v0; p1[2 * i + 0] = v0;
        p0[2 * i + 1] = v1; p1[2 * i + 1] = v1;
    }
#else
    dsa_unpack_z20(p0, in640);
    std::memcpy(p1, p0, 256 * sizeof(std::int32_t));
#endif
}

// Fused 20-bit unpack + infinity-norm check for Verify: returns true iff max_i |p[i]| >= bound!
[[nodiscard]] inline bool dsa_unpack_z20_chknorm(std::int32_t p[256], const std::uint8_t* in640, std::int32_t bound) noexcept {
#if defined(__aarch64__)
    static constexpr std::uint8_t kIdx[16] = {
        0, 1, 2, 255,  2, 3, 4, 255,  5, 6, 7, 255,  7, 8, 9, 255
    };
    static constexpr std::int32_t kShift[4] = {0, -4, 0, -4};
    const uint8x16_t vidx = vld1q_u8(kIdx);
    const int32x4_t vshift = vld1q_s32(kShift);
    const uint32x4_t vmask = vdupq_n_u32(0xFFFFFu);
    const int32x4_t vgamma1 = vdupq_n_s32(kDsaGamma1);
    const int32x4_t vbound = vdupq_n_s32(bound);
    uint32x4_t bad = vdupq_n_u32(0);
    for (std::size_t i = 0; i < 63; ++i) {
        const uint8x16_t raw = vld1q_u8(in640 + 10 * i);
        const uint32x4_t u = vandq_u32(vshlq_u32(vreinterpretq_u32_u8(vqtbl1q_u8(raw, vidx)), vshift), vmask);
        const int32x4_t v = vsubq_s32(vgamma1, vreinterpretq_s32_u32(u));
        vst1q_s32(p + 4 * i, v);
        bad = vorrq_u32(bad, vcgeq_s32(vabsq_s32(v), vbound));
    }
    std::uint32_t tail_bad = 0;
    for (std::size_t i = 126; i < 128; ++i) {
        const std::uint8_t* s = in640 + 5 * i;
        const std::uint32_t t0 = (static_cast<std::uint32_t>(s[0]) | (static_cast<std::uint32_t>(s[1]) << 8) | (static_cast<std::uint32_t>(s[2]) << 16)) & 0xFFFFFu;
        const std::uint32_t t1 = ((static_cast<std::uint32_t>(s[2]) >> 4) | (static_cast<std::uint32_t>(s[3]) << 4) | (static_cast<std::uint32_t>(s[4]) << 12)) & 0xFFFFFu;
        const std::int32_t v0 = kDsaGamma1 - static_cast<std::int32_t>(t0);
        const std::int32_t v1 = kDsaGamma1 - static_cast<std::int32_t>(t1);
        p[2 * i + 0] = v0;
        p[2 * i + 1] = v1;
        if ((v0 < 0 ? -v0 : v0) >= bound || (v1 < 0 ? -v1 : v1) >= bound) tail_bad = 1u;
    }
    return (vmaxvq_u32(bad) | tail_bad) != 0u;
#elif defined(__x86_64__) && defined(__SSE4_1__)
    if (dsa_x86_has_avx2()) [[likely]] {
        return dsa_unpack_z20_chknorm_avx2(p, in640, bound);
    }
    const __m128i vidx = _mm_setr_epi8(0, 1, 2, -1, 2, 3, 4, -1, 5, 6, 7, -1, 7, 8, 9, -1);
    const __m128i vmask = _mm_set1_epi32(0xFFFFF);
    const __m128i vgamma1 = _mm_set1_epi32(kDsaGamma1);
    const __m128i vbound_m1 = _mm_set1_epi32(bound - 1);
    __m128i bad = _mm_setzero_si128();
    for (std::size_t i = 0; i < 63; ++i) {
        const __m128i raw = _mm_loadu_si128(reinterpret_cast<const __m128i*>(in640 + 10 * i));
        const __m128i shuf = _mm_shuffle_epi8(raw, vidx);
        const __m128i u = _mm_and_si128(_mm_blend_epi16(shuf, _mm_srli_epi32(shuf, 4), 0xCC), vmask);
        const __m128i v = _mm_sub_epi32(vgamma1, u);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(p + 4 * i), v);
        bad = _mm_or_si128(bad, _mm_cmpgt_epi32(_mm_abs_epi32(v), vbound_m1));
    }
    int tail_bad = 0;
    for (std::size_t i = 126; i < 128; ++i) {
        const std::uint8_t* s = in640 + 5 * i;
        const std::uint32_t t0 = (static_cast<std::uint32_t>(s[0]) | (static_cast<std::uint32_t>(s[1]) << 8) | (static_cast<std::uint32_t>(s[2]) << 16)) & 0xFFFFFu;
        const std::uint32_t t1 = ((static_cast<std::uint32_t>(s[2]) >> 4) | (static_cast<std::uint32_t>(s[3]) << 4) | (static_cast<std::uint32_t>(s[4]) << 12)) & 0xFFFFFu;
        const std::int32_t v0 = kDsaGamma1 - static_cast<std::int32_t>(t0);
        const std::int32_t v1 = kDsaGamma1 - static_cast<std::int32_t>(t1);
        p[2 * i + 0] = v0;
        p[2 * i + 1] = v1;
        if ((v0 < 0 ? -v0 : v0) >= bound || (v1 < 0 ? -v1 : v1) >= bound) tail_bad = 1;
    }
    return (!_mm_testz_si128(bad, bad)) || (tail_bad != 0);
#else
    dsa_unpack_z20(p, in640);
    return dsa_poly_chknorm(p, bound);
#endif
}

inline void dsa_shake256_832_to_48(const std::uint8_t in832[832], std::span<std::uint8_t, kDsaCTilde> out48) noexcept {
#if defined(__aarch64__)
#if !defined(__ARM_FEATURE_SHA3)
    if (dsa_arm64_has_sha3())
#endif
    {
        fsus_shake256_832_to_48_arm64(in832, out48.data());
        return;
    }
#endif
    shake256(std::span<const std::uint8_t>(in832, 832), out48);
}

// Vectorized constant-time MakeHint reading 4-bit packed w1 nibbles directly from ch_buf; returns hint count!
[[nodiscard]] std::size_t dsa_poly_make_hint(
    std::uint8_t out_hints[256],
    const std::int32_t r0_poly[256],
    const std::int32_t ct0_poly[256],
    const std::uint8_t w1_packed_128[128]) noexcept {
#if defined(__aarch64__) || defined(__ARM_NEON)
    const int32x4_t vg2 = vdupq_n_s32(kDsaGamma2);
    const int32x4_t vng2 = vdupq_n_s32(-kDsaGamma2);
    const uint8x8_t v0f = vdup_n_u8(0x0Fu);
    uint32x4_t vweight0 = vdupq_n_u32(0);
    uint32x4_t vweight1 = vdupq_n_u32(0);
    for (int n = 0; n < 256; n += 8) {
        const int32x4_t v0 = vaddq_s32(vld1q_s32(r0_poly + n + 0), vld1q_s32(ct0_poly + n + 0));
        const int32x4_t v1 = vaddq_s32(vld1q_s32(r0_poly + n + 4), vld1q_s32(ct0_poly + n + 4));
        std::uint32_t p4 = 0;
        std::memcpy(&p4, w1_packed_128 + (n >> 1), 4);
        const uint8x8_t raw4 = vreinterpret_u8_u32(vdup_n_u32(p4));
        const uint8x8_t nib8 = vzip1_u8(vand_u8(raw4, v0f), vshr_n_u8(raw4, 4));
        const int16x8_t nz16 = vmovl_s8(vreinterpret_s8_u8(vtst_u8(nib8, nib8)));
        const uint32x4_t w1_nz0 = vreinterpretq_u32_s32(vmovl_s16(vget_low_s16(nz16)));
        const uint32x4_t w1_nz1 = vreinterpretq_u32_s32(vmovl_high_s16(nz16));
        const uint32x4_t hb0 = vshrq_n_u32(
            vorrq_u32(vorrq_u32(vcgtq_s32(v0, vg2), vcltq_s32(v0, vng2)), vandq_u32(vceqq_s32(v0, vng2), w1_nz0)),
            31);
        const uint32x4_t hb1 = vshrq_n_u32(
            vorrq_u32(vorrq_u32(vcgtq_s32(v1, vg2), vcltq_s32(v1, vng2)), vandq_u32(vceqq_s32(v1, vng2), w1_nz1)),
            31);
        vweight0 = vaddq_u32(vweight0, hb0);
        vweight1 = vaddq_u32(vweight1, hb1);
        const uint16x8_t h16 = vuzp1q_u16(vreinterpretq_u16_u32(hb0), vreinterpretq_u16_u32(hb1));
        vst1_u8(out_hints + n, vmovn_u16(h16));
    }
    return static_cast<std::size_t>(vaddvq_u32(vaddq_u32(vweight0, vweight1)));
#else
#if defined(__x86_64__) || defined(_M_X64)
    if (dsa_x86_has_avx512f()) {
        return dsa_poly_make_hint_avx512(out_hints, r0_poly, ct0_poly, w1_packed_128);
    }
    if (dsa_x86_has_avx2()) [[likely]] {
        return dsa_poly_make_hint_avx2(out_hints, r0_poly, ct0_poly, w1_packed_128);
    }
#endif
    std::size_t weight = 0;
    for (int n = 0; n < 256; ++n) {
        const std::int32_t v = r0_poly[n] + ct0_poly[n];
        const std::uint32_t w1_nib = (n & 1) ? static_cast<std::uint32_t>(w1_packed_128[n >> 1] >> 4)
                                             : static_cast<std::uint32_t>(w1_packed_128[n >> 1] & 0x0Fu);
        constexpr std::uint32_t kBias = 1u << 25;
        const std::uint32_t vu = static_cast<std::uint32_t>(v) + kBias;
        const std::uint32_t hi_out = sec::ct_lt_u32(kBias + static_cast<std::uint32_t>(kDsaGamma2), vu);
        const std::uint32_t lo_out = sec::ct_lt_u32(vu, kBias - static_cast<std::uint32_t>(kDsaGamma2));
        const std::uint32_t eq_neg = sec::ct_eq_u32(static_cast<std::uint32_t>(v), static_cast<std::uint32_t>(-kDsaGamma2)) &
                                     sec::ct_is_nonzero_u32(w1_nib);
        const std::uint8_t hb = static_cast<std::uint8_t>((hi_out | lo_out | eq_neg) & 1u);
        out_hints[n] = hb;
        weight += hb;
    }
    return weight;
#endif
}

// 4-bit packing for w1 (coeffs in [0, 15], 128 bytes per poly -> 768 bytes for k=6)
[[maybe_unused]] void dsa_pack_w1(std::uint8_t* out128, const std::int32_t p[256]) noexcept {
    for (std::size_t i = 0; i < 128; ++i) {
        out128[i] = static_cast<std::uint8_t>((p[2 * i + 0] & 0x0F) | ((p[2 * i + 1] & 0x0F) << 4));
    }
}

// Batched ExpandMask for l=5 (gamma1 = 2^19, 640 bytes/poly)
[[maybe_unused]] void dsa_expand_mask_l5(
    std::span<const std::uint8_t, 64> rho_pp,
    std::uint16_t kappa,
    std::int32_t y[5][256]) noexcept {
#if defined(__aarch64__)
#if !defined(__ARM_FEATURE_SHA3)
    if (dsa_arm64_has_sha3())
#endif
    {
        alignas(16) std::uint8_t b0[640], b1[640];
        fsus_shake256_x2_mask640_arm64(rho_pp.data(), static_cast<std::uint16_t>(kappa + 0), static_cast<std::uint16_t>(kappa + 1), b0, b1);
        dsa_unpack_z20(y[0], b0);
        dsa_unpack_z20(y[1], b1);
        fsus_shake256_x2_mask640_arm64(rho_pp.data(), static_cast<std::uint16_t>(kappa + 2), static_cast<std::uint16_t>(kappa + 3), b0, b1);
        dsa_unpack_z20(y[2], b0);
        dsa_unpack_z20(y[3], b1);
        fsus_shake256_x1_mask640_arm64(rho_pp.data(), static_cast<std::uint16_t>(kappa + 4), b0);
        dsa_unpack_z20(y[4], b0);
        sec::secure_zero(b0, sizeof(b0));
        sec::secure_zero(b1, sizeof(b1));
        return;
    }
#endif
    std::array<std::array<std::uint8_t, 66>, 4> seeds{};
    for (std::size_t w = 0; w < 4; ++w) {
        std::memcpy(seeds[w].data(), rho_pp.data(), 64);
        const std::uint16_t n = static_cast<std::uint16_t>(kappa + w);
        seeds[w][64] = static_cast<std::uint8_t>(n & 0xFFu);
        seeds[w][65] = static_cast<std::uint8_t>(n >> 8);
    }
    Shake4x xof(136);
    xof.absorb_once(seeds[0], seeds[1], seeds[2], seeds[3]);
    alignas(8) std::array<std::uint8_t, 640> b0{}, b1{}, b2{}, b3{};
    xof.squeeze_bytes(b0, b1, b2, b3);
    dsa_unpack_z20(y[0], b0.data());
    dsa_unpack_z20(y[1], b1.data());
    dsa_unpack_z20(y[2], b2.data());
    dsa_unpack_z20(y[3], b3.data());

    // 5th polynomial y[4]
    std::array<std::uint8_t, 66> s4{};
    std::memcpy(s4.data(), rho_pp.data(), 64);
    const std::uint16_t n4 = static_cast<std::uint16_t>(kappa + 4);
    s4[64] = static_cast<std::uint8_t>(n4 & 0xFFu);
    s4[65] = static_cast<std::uint8_t>(n4 >> 8);
    alignas(8) std::array<std::uint8_t, 640> b4{};
    shake256(s4, b4);
    dsa_unpack_z20(y[4], b4.data());

    sec::secure_zero(seeds.data(), sizeof(seeds));
    sec::secure_zero(s4);
    sec::secure_zero(b0);
    sec::secure_zero(b1);
    sec::secure_zero(b2);
    sec::secure_zero(b3);
    sec::secure_zero(b4);
}

// FIPS 204 Alg 29 SampleInBall (tau = 49, c_tilde = 48 B)
void dsa_sample_in_ball(std::int32_t c[256], std::span<const std::uint8_t, kDsaCTilde> c_tilde) noexcept {
    std::memset(c, 0, 256 * sizeof(std::int32_t));
#if defined(__aarch64__)
#if !defined(__ARM_FEATURE_SHA3)
    if (dsa_arm64_has_sha3())
#endif
    {
        alignas(16) std::uint8_t buf[136];
        fsus_shake256_48_to_136_arm64(c_tilde.data(), buf);
        std::uint64_t signs = read_u64_le(buf);
        std::size_t pos = 8;
        bool need_more = false;
        for (std::size_t i = 256 - kDsaTau; i < 256; ++i) {
            std::uint8_t j = 0;
            do {
                if (pos >= 136) [[unlikely]] {
                    need_more = true;
                    break;
                }
                j = buf[pos++];
            } while (j > i);
            if (need_more) [[unlikely]] break;
            c[i] = c[j];
            c[j] = 1 - 2 * static_cast<std::int32_t>(signs & 1ULL);
            signs >>= 1;
        }
        if (!need_more) [[likely]] return;
        std::memset(c, 0, 256 * sizeof(std::int32_t));
    }
#endif
#if defined(__x86_64__) || defined(_M_X64)
    {
        alignas(16) std::uint8_t buf[136];
        shake256(c_tilde, buf);
        std::uint64_t signs = read_u64_le(buf);
        std::size_t pos = 8;
        bool need_more = false;
        for (std::size_t i = 256 - kDsaTau; i < 256; ++i) {
            std::uint8_t j = 0;
            do {
                if (pos >= 136) [[unlikely]] {
                    need_more = true;
                    break;
                }
                j = buf[pos++];
            } while (j > i);
            if (need_more) [[unlikely]] break;
            c[i] = c[j];
            c[j] = 1 - 2 * static_cast<std::int32_t>(signs & 1ULL);
            signs >>= 1;
        }
        if (!need_more) [[likely]] return;
        std::memset(c, 0, 256 * sizeof(std::int32_t));
    }
#endif
    KeccakSponge sp(136, 0x1Fu);
    sp.absorb(c_tilde);
    alignas(8) std::uint8_t buf[136];
    sp.squeeze(buf);

    std::uint64_t signs = read_u64_le(buf);
    std::size_t pos = 8;
    for (std::size_t i = 256 - kDsaTau; i < 256; ++i) {
        std::uint8_t j = 0;
        do {
            if (pos >= 136) {
                sp.squeeze(buf);
                pos = 0;
            }
            j = buf[pos++];
        } while (j > i);
        c[i] = c[j];
        c[j] = 1 - 2 * static_cast<std::int32_t>(signs & 1ULL);
        signs >>= 1;
    }
}

void dsa_compute_mu(
    std::span<const std::uint8_t, 64> tr,
    std::span<const std::uint8_t> msg,
    std::span<const std::uint8_t> ctx,
    bool external_domain_sep,
    std::span<std::uint8_t, 64> out_mu) noexcept {
    const std::size_t total = 64 + (external_domain_sep ? (2 + ctx.size()) : 0) + msg.size();
    if (total <= 576) {
        alignas(16) std::uint8_t buf[576];
        std::size_t off = 0;
        std::memcpy(buf, tr.data(), 64);
        off = 64;
        if (external_domain_sep) {
            buf[off++] = 0x00u;
            buf[off++] = static_cast<std::uint8_t>(ctx.size());
            if (!ctx.empty()) {
                std::memcpy(buf + off, ctx.data(), ctx.size());
                off += ctx.size();
            }
        }
        if (!msg.empty()) {
            std::memcpy(buf + off, msg.data(), msg.size());
            off += msg.size();
        }
        shake256(std::span<const std::uint8_t>(buf, off), out_mu);
        return;
    }
    KeccakSponge sp(136, 0x1Fu);
    sp.absorb(tr);
    if (external_domain_sep) {
        const std::array<std::uint8_t, 2> dom = {0x00u, static_cast<std::uint8_t>(ctx.size())};
        sp.absorb(dom);
        if (!ctx.empty()) sp.absorb(ctx);
    }
    if (!msg.empty()) sp.absorb(msg);
    sp.squeeze(out_mu);
}

#if defined(__x86_64__) || defined(_M_X64)
[[gnu::target("avx2")]] void dsa_pack_hints_avx2(std::uint8_t* hbuf, const std::uint8_t h[6][256]) noexcept {
    std::memset(hbuf, 0, kDsaOmega + kDsaK);
    std::size_t k = 0;
    const __m256i vzero = _mm256_setzero_si256();
    for (std::size_t i = 0; i < kDsaK; ++i) {
        for (std::size_t j = 0; j < 256; j += 32) {
            std::uint32_t mask = static_cast<std::uint32_t>(_mm256_movemask_epi8(
                _mm256_cmpeq_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(h[i] + j)), vzero)));
            mask = ~mask;
            while (mask != 0u) {
                const unsigned bit = static_cast<unsigned>(std::countr_zero(mask));
                hbuf[k++] = static_cast<std::uint8_t>(j + bit);
                mask &= mask - 1u;
            }
        }
        hbuf[kDsaOmega + i] = static_cast<std::uint8_t>(k);
    }
    _mm256_zeroupper();
}
#endif

// Encode ML-DSA-65 signature (c_tilde[48] || z[3200] || hints[61] = 3309 B)
void dsa_pack_sig(
    std::span<std::uint8_t, kMlDsa65SigBytes> out,
    std::span<const std::uint8_t, kDsaCTilde> c_tilde,
    const std::int32_t z[5][256],
    const std::uint8_t h[6][256]) noexcept {
    std::memcpy(out.data(), c_tilde.data(), kDsaCTilde);
    for (std::size_t i = 0; i < kDsaL; ++i) {
        dsa_pack_z20(out.data() + kDsaCTilde + i * 640, z[i]);
    }
    std::uint8_t* hbuf = out.data() + kDsaCTilde + kDsaL * 640;
#if defined(__x86_64__) || defined(_M_X64)
    if (dsa_x86_has_avx2()) [[likely]] {
        dsa_pack_hints_avx2(hbuf, h);
        return;
    }
#endif
    std::memset(hbuf, 0, kDsaOmega + kDsaK);
    std::size_t k = 0;
    for (std::size_t i = 0; i < kDsaK; ++i) {
        for (std::size_t j = 0; j < 256; ++j) {
            if (h[i][j] != 0) {
                hbuf[k++] = static_cast<std::uint8_t>(j);
            }
        }
        hbuf[kDsaOmega + i] = static_cast<std::uint8_t>(k);
    }
}

[[nodiscard]] bool dsa_unpack_hints(
    const std::uint8_t* hbuf,
    std::uint8_t h[6][256]) noexcept {
    std::memset(h, 0, kDsaK * 256);
    std::size_t k = 0;
    for (std::size_t i = 0; i < kDsaK; ++i) {
        const std::size_t limit = hbuf[kDsaOmega + i];
        if (limit < k || limit > kDsaOmega) return false;
        for (std::size_t j = k; j < limit; ++j) {
            if (j > k && hbuf[j] <= hbuf[j - 1]) return false; // strict ascending index order
            h[i][hbuf[j]] = 1u;
        }
        k = limit;
    }
    // All remaining hint slots MUST be zero (canonical encoding check per FIPS 204)
    for (std::size_t j = k; j < kDsaOmega; ++j) {
        if (hbuf[j] != 0u) return false;
    }
    return true;
}

[[maybe_unused]] [[nodiscard]] bool dsa_unpack_sig(
    std::span<const std::uint8_t, kMlDsa65SigBytes> sig,
    std::span<std::uint8_t, kDsaCTilde> c_tilde,
    std::int32_t z[5][256],
    std::uint8_t h[6][256]) noexcept {
    std::memcpy(c_tilde.data(), sig.data(), kDsaCTilde);
    for (std::size_t i = 0; i < kDsaL; ++i) {
        dsa_unpack_z20(z[i], sig.data() + kDsaCTilde + i * 640);
    }
    return dsa_unpack_hints(sig.data() + kDsaCTilde + kDsaL * 640, h);
}

} // namespace

// =============================================================================
// ML-DSA-65 Key Generation & Pre-Expanded HFT Contexts
// =============================================================================
MlDsa65KeyPair ml_dsa_65_keygen_internal(std::span<const std::uint8_t, 32> xi) noexcept {
    MlDsa65KeyPair kp{};
    std::memcpy(kp.seed.data(), xi.data(), 32);

    // (rho, rho', K) = SHAKE256(xi || byte(k=6) || byte(l=5), 128)
    sec::SecretBytes<34> xi_dom{};
    std::memcpy(xi_dom.data(), xi.data(), 32);
    xi_dom[32] = static_cast<std::uint8_t>(kDsaK);
    xi_dom[33] = static_cast<std::uint8_t>(kDsaL);
    sec::SecretBytes<128> seedbuf{};
    shake256(xi_dom.cspan(), seedbuf.span());

    std::array<std::uint8_t, 32> rho{};
    sec::SecretBytes<64> rho_prime{};
    sec::SecretBytes<32> K{};
    std::memcpy(rho.data(), seedbuf.data(), 32);
    std::memcpy(rho_prime.data(), seedbuf.data() + 32, 64);
    std::memcpy(K.data(), seedbuf.data() + 96, 32);

    alignas(64) std::int32_t a_hat[6][5][256];
    dsa_expand_matrix_a(rho, a_hat);

    alignas(64) std::int32_t s1[5][256], s2[6][256], s1_hat[5][256];
    dsa_expand_s_eta4(rho_prime.cspan(), s1, s2);
    for (std::size_t j = 0; j < kDsaL; ++j) dsa_poly_ntt_out(s1_hat[j], s1[j]);

    // t = NTT^-1(A_hat * s1_hat) + s2, then Power2Round -> (t1, t0)
    alignas(64) std::int32_t t[6][256], t1[6][256], t0[6][256];
    for (std::size_t i = 0; i < kDsaK; ++i) {
        dsa_polyvec_dot5(t[i], a_hat[i], s1_hat);
        dsa_poly_invntt(t[i]);
        dsa_poly_add_freeze_power2round(t[i], s2[i], t1[i], t0[i]);
    }

    // pk = rho (32) || pack_t1(t1) (6 * 320 = 1920) = 1952 B
    std::memcpy(kp.pk.data(), rho.data(), 32);
    for (std::size_t i = 0; i < kDsaK; ++i) {
        dsa_pack_t1(kp.pk.data() + 32 + i * 320, t1[i]);
    }

    // tr = SHAKE256(pk, 64)
    std::array<std::uint8_t, 64> tr{};
    shake256(kp.pk, tr);

    // sk = rho (32) || K (32) || tr (64) || s1 (640) || s2 (768) || t0 (2496) = 4032 B
    std::size_t off = 0;
    std::memcpy(kp.sk.data() + off, rho.data(), 32); off += 32;
    std::memcpy(kp.sk.data() + off, K.data(), 32);   off += 32;
    std::memcpy(kp.sk.data() + off, tr.data(), 64);  off += 64;
    for (std::size_t j = 0; j < kDsaL; ++j) { dsa_pack_eta4(kp.sk.data() + off, s1[j]); off += 128; }
    for (std::size_t i = 0; i < kDsaK; ++i) { dsa_pack_eta4(kp.sk.data() + off, s2[i]); off += 128; }
    for (std::size_t i = 0; i < kDsaK; ++i) { dsa_pack_t0(kp.sk.data() + off, t0[i]);   off += 416; }

    sec::secure_zero(s1, sizeof(s1));
    sec::secure_zero(s2, sizeof(s2));
    sec::secure_zero(s1_hat, sizeof(s1_hat));
    sec::secure_zero(t, sizeof(t));
    sec::secure_zero(t0, sizeof(t0));
    return kp;
}

MlDsa65KeyPair ml_dsa_65_keygen() {
    sec::SecretBytes<32> xi{};
    drbg::fill_random(xi.span());
    auto kp = ml_dsa_65_keygen_internal(xi.cspan());

    // FIPS 140-3 Pair-Wise Consistency Test (PCT) on every newly generated keypair
    static constexpr std::array<std::uint8_t, 16> kPctMsg = {
        'f','s','u','s','b','l','o','g','-','p','c','t','-','v','3','!'
    };
    std::array<std::uint8_t, kMlDsa65SigBytes> sig{};
    std::array<std::uint8_t, 32> zero_rnd{};
    if (!ml_dsa_65_sign_internal(kp.sk.cspan(), kPctMsg, {}, zero_rnd, sig, true) ||
        !ml_dsa_65_verify(kp.pk, kPctMsg, sig, {}, true)) {
        kp.sk.wipe();
        kp.seed.wipe();
        throw std::runtime_error("FIPS 140-3 PCT failed for ML-DSA-65 key generation.");
    }
    return kp;
}

void MlDsa65SigningContext::wipe() noexcept {
    sec::secure_zero(a_hat_, sizeof(a_hat_));
    sec::secure_zero(s1_hat_, sizeof(s1_hat_));
    sec::secure_zero(s2_hat_, sizeof(s2_hat_));
    sec::secure_zero(t0_hat_, sizeof(t0_hat_));
    sec::secure_zero(t1_2d_hat_, sizeof(t1_2d_hat_));
    K_.wipe();
    sec::secure_zero(tr_);
    pk_.fill(0);
    initialized_ = false;
}

bool MlDsa65SigningContext::init_from_sk(std::span<const std::uint8_t, kMlDsa65SkBytes> sk) noexcept {
    wipe();
    std::array<std::uint8_t, 32> rho{};
    std::memcpy(rho.data(), sk.data(), 32);
    std::memcpy(K_.data(), sk.data() + 32, 32);
    std::memcpy(tr_.data(), sk.data() + 64, 64);

    // Validate s1, s2 nibbles are strictly in [0, 8]
    std::size_t off = 128;
    for (std::size_t j = 0; j < kDsaL; ++j) {
#if defined(__x86_64__) || defined(_M_X64)
        if (dsa_x86_has_avx2()) [[likely]] {
            if (!dsa_eta4_bytes_valid_avx2(sk.data() + off)) { wipe(); return false; }
        } else
#endif
        {
            for (std::size_t b = 0; b < 128; ++b) {
                if ((sk[off + b] & 0x0Fu) > 8u || (sk[off + b] >> 4) > 8u) { wipe(); return false; }
            }
        }
        dsa_unpack_eta4(s1_hat_[j], sk.data() + off);
        off += 128;
    }
    for (std::size_t i = 0; i < kDsaK; ++i) {
#if defined(__x86_64__) || defined(_M_X64)
        if (dsa_x86_has_avx2()) [[likely]] {
            if (!dsa_eta4_bytes_valid_avx2(sk.data() + off)) { wipe(); return false; }
        } else
#endif
        {
            for (std::size_t b = 0; b < 128; ++b) {
                if ((sk[off + b] & 0x0Fu) > 8u || (sk[off + b] >> 4) > 8u) { wipe(); return false; }
            }
        }
        dsa_unpack_eta4(s2_hat_[i], sk.data() + off);
        off += 128;
    }
    for (std::size_t i = 0; i < kDsaK; ++i) {
        dsa_unpack_t0(t0_hat_[i], sk.data() + off);
        off += 416;
    }

    dsa_expand_matrix_a(rho, a_hat_);
    for (std::size_t j = 0; j < kDsaL; ++j) dsa_poly_ntt(s1_hat_[j]);

    // Reconstruct pk (rho || t1) and cache t1*2^13 in NTT domain for optional verify-after-sign!
    alignas(64) std::int32_t t_poly[256], t1_poly[256];
    std::memcpy(pk_.data(), rho.data(), 32);
    for (std::size_t i = 0; i < kDsaK; ++i) {
        dsa_polyvec_dot5(t_poly, a_hat_[i], s1_hat_);
        dsa_poly_invntt(t_poly);
        if (dsa_poly_add_freeze_power2round_check(t_poly, s2_hat_[i], t1_poly, t1_2d_hat_[i], t0_hat_[i])) {
            sec::secure_zero(t_poly, sizeof(t_poly));
            wipe();
            return false; // sk consistency failure
        }
        dsa_pack_t1(pk_.data() + 32 + i * 320, t1_poly);
        dsa_poly_ntt(t1_2d_hat_[i]);
        dsa_poly_ntt(s2_hat_[i]);
        dsa_poly_ntt(t0_hat_[i]);
    }
    sec::secure_zero(t_poly, sizeof(t_poly));

    // Verify stored tr matches SHAKE256(pk, 64)
    std::array<std::uint8_t, 64> tr_calc{};
    shake256(pk_, tr_calc);
    if (!sec::ct_equal(tr_calc, tr_)) {
        wipe();
        return false;
    }

    initialized_ = true;
    return true;
}

bool MlDsa65SigningContext::init_from_seed(std::span<const std::uint8_t, kMlDsa65SeedBytes> seed) noexcept {
    auto kp = ml_dsa_65_keygen_internal(seed);
    return init_from_sk(kp.sk.cspan());
}

bool MlDsa65SigningContext::sign_internal(
    std::span<const std::uint8_t> msg,
    std::span<const std::uint8_t> ctx,
    std::span<const std::uint8_t, 32> rnd,
    std::span<std::uint8_t, kMlDsa65SigBytes> out_sig,
    bool external_domain_sep) const noexcept {
    if (!initialized_ || ctx.size() > 255) return false;

    std::array<std::uint8_t, 64> mu{};
    dsa_compute_mu(tr_, msg, ctx, external_domain_sep, mu);

    // rho'' = SHAKE256(K || rnd || mu, 64)
    sec::SecretBytes<128> krm{};
    std::memcpy(krm.data(), K_.data(), 32);
    std::memcpy(krm.data() + 32, rnd.data(), 32);
    std::memcpy(krm.data() + 64, mu.data(), 64);
    sec::SecretBytes<64> rho_pp{};
    shake256(krm.cspan(), rho_pp.span());

    // Single compact contiguous secret scratch struct (22 KiB vs 43 KiB: halves L1d pressure & memset_s!)
    // Disjoint lifetimes: y_hat[5] is dead after A*y_hat and reused as z[5]; w0[6] is updated in-place to r0[6];
    // w_tmp[2] holds 2-row dot5_x2 outputs and w_tmp[0] is reused as scratch/ct0_tmp.
    struct alignas(64) SignScratch {
        std::int32_t y[5][256];
        std::int32_t y_hat[5][256];
        std::int32_t w0[6][256];
        std::int32_t w_tmp[2][256];
#if defined(__aarch64__)
        std::int32_t cached_y[2][256];
        alignas(16) std::uint8_t mask_b[3][640];
#elif defined(__x86_64__) || defined(_M_X64)
        std::int32_t cached_y[7][256];
        alignas(64) std::uint8_t mask_b[8][640];
#endif
    } scr;
    alignas(64) std::int32_t c_poly[256], c_qinv[256];
    alignas(64) std::uint8_t ch_buf[64 + kDsaK * 128];
    std::memcpy(ch_buf, mu.data(), 64);
    std::array<std::uint8_t, kDsaCTilde> c_tilde{};
    std::uint8_t hints[6][256];

#if defined(__aarch64__) || defined(__x86_64__) || defined(_M_X64)
    std::size_t cached_cnt = 0;
    std::uint32_t next_nonce = 0;
#endif
    std::uint16_t kappa = 0;
    for (int attempt = 0; attempt < 1024; ++attempt) {
        bool expanded_spec = false;
#if defined(__aarch64__)
#if !defined(__ARM_FEATURE_SHA3)
        if (dsa_arm64_has_sha3())
#endif
        {
            // Speculative 3-way hybrid ExpandMask ring: 5 x3 calls per 3 attempts (0 wasted lanes!)
            // Single-output unpack into y[j] + out-of-place NTT(y_hat[j], y[j]) eliminates 5 KiB duplicate writes!
            std::size_t filled = 0;
            for (std::size_t c = 0; c < cached_cnt; ++c) {
                std::memcpy(scr.y[filled], scr.cached_y[c], sizeof(scr.y[0]));
                ++filled;
            }
            cached_cnt = 0;
            while (filled < kDsaL) {
                const DsaMask640X3Args margs{
                    rho_pp.data(),
                    scr.mask_b[0], scr.mask_b[1], scr.mask_b[2],
                    next_nonce + 0u, next_nonce + 1u, next_nonce + 2u, 0u
                };
                fsus_shake256_x3_mask640_arm64(&margs);
                next_nonce += 3u;
                for (std::size_t m = 0; m < 3; ++m) {
                    if (filled < kDsaL) {
                        dsa_unpack_z20(scr.y[filled], scr.mask_b[m]);
                        ++filled;
                    } else {
                        dsa_unpack_z20(scr.cached_y[cached_cnt++], scr.mask_b[m]);
                    }
                }
            }
            expanded_spec = true;
        }
#elif defined(__x86_64__) || defined(_M_X64)
        {
            // Wave 18C: Speculative 8-way (AVX-512) / 4-way (AVX2/x86_64) ExpandMask ring!
            // Eliminates the serial 5th 1-way SHAKE256 on every ML-DSA-65 signing rejection attempt.
            std::size_t filled = 0;
            const std::size_t take_cached = std::min<std::size_t>(cached_cnt, kDsaL);
            for (std::size_t c = 0; c < take_cached; ++c) {
                std::memcpy(scr.y[filled++], scr.cached_y[c], sizeof(scr.y[0]));
            }
            const std::size_t rem_cached = cached_cnt - take_cached;
            for (std::size_t c = 0; c < rem_cached; ++c) {
                std::memcpy(scr.cached_y[c], scr.cached_y[take_cached + c], sizeof(scr.cached_y[0]));
            }
            cached_cnt = rem_cached;
#if defined(__x86_64__)
            if (dsa_x86_has_avx512f()) {
                std::uint64_t rp_w[8];
                for (std::size_t w = 0; w < 8; ++w) rp_w[w] = read_u64_le(rho_pp.data() + w * 8);
                while (filled < kDsaL) {
                    alignas(64) std::uint64_t st[200]{};
                    for (std::size_t k = 0; k < 8; ++k) {
                        for (std::size_t w = 0; w < 8; ++w) st[w * 8 + k] = rp_w[w];
                        const std::uint16_t n = static_cast<std::uint16_t>(next_nonce + k);
                        st[8 * 8 + k] = static_cast<std::uint64_t>(n) | (0x1FULL << 16);
                        st[16 * 8 + k] = (0x80ULL << 56);
                    }
                    for (std::size_t b = 0; b < 4; ++b) {
                        fsus_keccak_f1600_x8_avx512(st);
                        for (std::size_t k = 0; k < 8; ++k) {
                            for (std::size_t w = 0; w < 17; ++w) {
                                write_u64_le(scr.mask_b[k] + b * 136 + w * 8, st[w * 8 + k]);
                            }
                        }
                    }
                    fsus_keccak_f1600_x8_avx512(st);
                    for (std::size_t k = 0; k < 8; ++k) {
                        for (std::size_t w = 0; w < 12; ++w) {
                            write_u64_le(scr.mask_b[k] + 544 + w * 8, st[w * 8 + k]);
                        }
                    }
                    sec::secure_zero(st, sizeof(st));
                    next_nonce += 8u;
                    for (std::size_t m = 0; m < 8; ++m) {
                        if (filled < kDsaL) {
                            dsa_unpack_z20(scr.y[filled++], scr.mask_b[m]);
                        } else {
                            dsa_unpack_z20(scr.cached_y[cached_cnt++], scr.mask_b[m]);
                        }
                    }
                }
                sec::secure_zero(rp_w, sizeof(rp_w));
                expanded_spec = true;
            }
#endif
            if (!expanded_spec) {
                while (filled < kDsaL) {
                    std::array<std::array<std::uint8_t, 66>, 4> seeds{};
                    for (std::size_t w = 0; w < 4; ++w) {
                        std::memcpy(seeds[w].data(), rho_pp.data(), 64);
                        const std::uint16_t n = static_cast<std::uint16_t>(next_nonce + w);
                        seeds[w][64] = static_cast<std::uint8_t>(n & 0xFFu);
                        seeds[w][65] = static_cast<std::uint8_t>(n >> 8);
                    }
                    Shake4x xof(136);
                    xof.absorb_once(seeds[0], seeds[1], seeds[2], seeds[3]);
                    xof.squeeze_bytes(scr.mask_b[0], scr.mask_b[1], scr.mask_b[2], scr.mask_b[3]);
                    sec::secure_zero(seeds.data(), sizeof(seeds));
                    next_nonce += 4u;
                    for (std::size_t m = 0; m < 4; ++m) {
                        if (filled < kDsaL) {
                            dsa_unpack_z20(scr.y[filled++], scr.mask_b[m]);
                        } else {
                            dsa_unpack_z20(scr.cached_y[cached_cnt++], scr.mask_b[m]);
                        }
                    }
                }
                expanded_spec = true;
            }
        }
#endif
        if (!expanded_spec) {
            dsa_expand_mask_l5(rho_pp.cspan(), kappa, scr.y);
        }
        kappa = static_cast<std::uint16_t>(kappa + kDsaL);

        for (std::size_t j = 0; j < kDsaL; ++j) dsa_poly_ntt_out(scr.y_hat[j], scr.y[j]);

        // w = NTT^-1(A_hat * y_hat) -> fused InvNTT + Decompose + pack_w1 (zero w1[6][256] stores!)
        for (std::size_t i = 0; i < kDsaK; i += 2) {
            dsa_polyvec_dot5_x2(scr.w_tmp[0], scr.w_tmp[1], a_hat_[i], a_hat_[i + 1], scr.y_hat);
#if defined(__aarch64__)
            fsus_mldsa_invntt_decompose_pack_w1_arm64(
                scr.w_tmp[0], scr.w0[i], ch_buf + 64 + i * 128,
                kDsaTbl.inv_zetas.data(), kDsaTbl.inv_zetas_qinv.data());
            fsus_mldsa_invntt_decompose_pack_w1_arm64(
                scr.w_tmp[1], scr.w0[i + 1], ch_buf + 64 + (i + 1) * 128,
                kDsaTbl.inv_zetas.data(), kDsaTbl.inv_zetas_qinv.data());
#elif defined(__x86_64__)
            if (dsa_has_ifma()) {
                dsa_ntt_ifma<true>(scr.w_tmp[0], scr.w_tmp[0]);
                dsa_freeze_decompose_pack_w1(scr.w_tmp[0], scr.w0[i], ch_buf + 64 + i * 128);
                dsa_ntt_ifma<true>(scr.w_tmp[1], scr.w_tmp[1]);
                dsa_freeze_decompose_pack_w1(scr.w_tmp[1], scr.w0[i + 1], ch_buf + 64 + (i + 1) * 128);
            } else {
                dsa_poly_invntt(scr.w_tmp[0]);
                dsa_freeze_decompose_pack_w1(scr.w_tmp[0], scr.w0[i], ch_buf + 64 + i * 128);
                dsa_poly_invntt(scr.w_tmp[1]);
                dsa_freeze_decompose_pack_w1(scr.w_tmp[1], scr.w0[i + 1], ch_buf + 64 + (i + 1) * 128);
            }
#else
            dsa_poly_invntt(scr.w_tmp[0]);
            dsa_freeze_decompose_pack_w1(scr.w_tmp[0], scr.w0[i], ch_buf + 64 + i * 128);
            dsa_poly_invntt(scr.w_tmp[1]);
            dsa_freeze_decompose_pack_w1(scr.w_tmp[1], scr.w0[i + 1], ch_buf + 64 + (i + 1) * 128);
#endif
        }

        // c_tilde = SHAKE256(mu || w1Encode(w1), 48) via register-resident 832->48 ASM!
        dsa_shake256_832_to_48(ch_buf, c_tilde);

        dsa_sample_in_ball(c_poly, c_tilde);
        dsa_poly_ntt_with_qinv(c_poly, c_qinv);

        // Optimal FIPS 204 rejection order: check r0 (68.3% reject rate) BEFORE z (38.0% reject rate)!
        // Saves ~6.9 full pointwise_c_invntt + chknorm calls per signature (100% bit-exact FIPS 204 output!).
        bool reject = false;
        for (std::size_t i = 0; i < kDsaK; ++i) {
#if defined(__aarch64__)
            if (fsus_mldsa_pointwise_c_invntt_sub_chknorm_arm64(
                    scr.w0[i], scr.w_tmp[0], s2_hat_[i], c_poly, c_qinv, kDsaGamma2 - kDsaBeta,
                    kDsaTbl.inv_zetas.data(), kDsaTbl.inv_zetas_qinv.data()) != 0) {
                reject = true;
                break;
            }
#elif defined(__x86_64__)
            dsa_poly_pointwise_c_invntt(scr.w_tmp[0], s2_hat_[i], c_poly, c_qinv);
            if (dsa_poly_sub_reduce_chknorm(scr.w0[i], scr.w0[i], scr.w_tmp[0], kDsaGamma2 - kDsaBeta)) {
                reject = true;
                break;
            }
#else
            dsa_poly_pointwise_c_invntt(scr.w_tmp[0], s2_hat_[i], c_poly, c_qinv);
            if (dsa_poly_sub_reduce_chknorm(scr.w0[i], scr.w0[i], scr.w_tmp[0], kDsaGamma2 - kDsaBeta)) {
                reject = true;
                break;
            }
#endif
        }
        if (reject) continue;

        // z = y + NTT^-1(c_hat * s1_hat) written directly into dead y_hat[5]; reject if ||z||_inf >= gamma1 - beta
        for (std::size_t j = 0; j < kDsaL; ++j) {
#if defined(__aarch64__)
            if (fsus_mldsa_pointwise_c_invntt_add_chknorm_arm64(
                    scr.y_hat[j], s1_hat_[j], c_poly, c_qinv, scr.y[j], kDsaGamma1 - kDsaBeta,
                    kDsaTbl.inv_zetas.data(), kDsaTbl.inv_zetas_qinv.data()) != 0) {
                reject = true;
                break;
            }
#elif defined(__x86_64__)
            dsa_poly_pointwise_c_invntt(scr.y_hat[j], s1_hat_[j], c_poly, c_qinv);
            if (dsa_poly_add_reduce_chknorm(scr.y_hat[j], scr.y_hat[j], scr.y[j], kDsaGamma1 - kDsaBeta)) {
                reject = true;
                break;
            }
#else
            dsa_poly_pointwise_c_invntt(scr.y_hat[j], s1_hat_[j], c_poly, c_qinv);
            if (dsa_poly_add_reduce_chknorm(scr.y_hat[j], scr.y_hat[j], scr.y[j], kDsaGamma1 - kDsaBeta)) {
                reject = true;
                break;
            }
#endif
        }
        if (reject) continue;

        // c*t0 into w_tmp[0]; reject if ||c*t0||_inf >= gamma2; compute hints and check weight <= omega = 55
        std::size_t hint_weight = 0;
        for (std::size_t i = 0; i < kDsaK; ++i) {
#if defined(__aarch64__)
            if (fsus_mldsa_pointwise_c_invntt_chknorm_arm64(
                    scr.w_tmp[0], t0_hat_[i], c_poly, c_qinv,
                    kDsaTbl.inv_zetas.data(), kDsaTbl.inv_zetas_qinv.data(), kDsaGamma2) != 0) {
                reject = true;
                break;
            }
#elif defined(__x86_64__)
            dsa_poly_pointwise_c_invntt(scr.w_tmp[0], t0_hat_[i], c_poly, c_qinv);
            if (dsa_poly_reduce_chknorm(scr.w_tmp[0], kDsaGamma2)) {
                reject = true;
                break;
            }
#else
            dsa_poly_pointwise_c_invntt(scr.w_tmp[0], t0_hat_[i], c_poly, c_qinv);
            if (dsa_poly_reduce_chknorm(scr.w_tmp[0], kDsaGamma2)) {
                reject = true;
                break;
            }
#endif
            hint_weight += dsa_poly_make_hint(hints[i], scr.w0[i], scr.w_tmp[0], ch_buf + 64 + i * 128);
            if (hint_weight > kDsaOmega) {
                reject = true;
                break;
            }
        }
        if (reject) continue;

        dsa_pack_sig(out_sig, c_tilde, scr.y_hat, hints);
        sec::secure_zero(&scr, sizeof(scr));
        return true;
    }

    sec::secure_zero(&scr, sizeof(scr));
    return false;
}

bool MlDsa65SigningContext::sign_hedged(
    std::span<const std::uint8_t> msg,
    std::span<std::uint8_t, kMlDsa65SigBytes> out_sig,
    std::span<const std::uint8_t> ctx,
    bool verify_after_sign) const {
    sec::SecretBytes<32> rnd{};
    drbg::fill_random(rnd.span());
    if (!sign_internal(msg, ctx, rnd.cspan(), out_sig, true)) {
        return false;
    }
    if (verify_after_sign) {
        // Fast verify-after-sign fault-injection defense using already-cached A_hat, t1_2d_hat_, tr_!
        std::uint8_t hints[6][256];
        if (!dsa_unpack_hints(out_sig.data() + kDsaCTilde + kDsaL * 640, hints)) return false;
        std::array<std::uint8_t, kDsaCTilde> c_tilde{};
        std::memcpy(c_tilde.data(), out_sig.data(), kDsaCTilde);
        alignas(64) std::int32_t z[5][256];
        for (std::size_t j = 0; j < kDsaL; ++j) {
            if (dsa_unpack_z20_chknorm(z[j], out_sig.data() + kDsaCTilde + j * 640, kDsaGamma1 - kDsaBeta)) return false;
            dsa_poly_ntt(z[j]);
        }
        alignas(64) std::int32_t c_poly[256];
        dsa_sample_in_ball(c_poly, c_tilde);
        dsa_poly_ntt(c_poly);

        alignas(64) std::uint8_t ch_buf[64 + kDsaK * 128];
        dsa_compute_mu(tr_, msg, ctx, true, std::span<std::uint8_t, 64>(ch_buf, 64));

        alignas(64) std::int32_t w_acc0[256], w_acc1[256];
        for (std::size_t i = 0; i < kDsaK; i += 2) {
            dsa_polyvec_dot5_sub_x2(w_acc0, w_acc1, a_hat_[i], a_hat_[i + 1], z, c_poly, t1_2d_hat_[i], t1_2d_hat_[i + 1]);
#if defined(__aarch64__)
            fsus_mldsa_invntt_use_hint_pack_w1_arm64(
                w_acc0, hints[i], ch_buf + 64 + i * 128,
                kDsaTbl.inv_zetas.data(), kDsaTbl.inv_zetas_qinv.data());
            fsus_mldsa_invntt_use_hint_pack_w1_arm64(
                w_acc1, hints[i + 1], ch_buf + 64 + (i + 1) * 128,
                kDsaTbl.inv_zetas.data(), kDsaTbl.inv_zetas_qinv.data());
#elif defined(__x86_64__)
            if (dsa_has_ifma()) {
                dsa_ntt_ifma<true>(w_acc0, w_acc0);
                dsa_freeze_use_hint_pack_w1(w_acc0, hints[i], ch_buf + 64 + i * 128);
                dsa_ntt_ifma<true>(w_acc1, w_acc1);
                dsa_freeze_use_hint_pack_w1(w_acc1, hints[i + 1], ch_buf + 64 + (i + 1) * 128);
            } else {
                dsa_poly_invntt(w_acc0);
                dsa_freeze_use_hint_pack_w1(w_acc0, hints[i], ch_buf + 64 + i * 128);
                dsa_poly_invntt(w_acc1);
                dsa_freeze_use_hint_pack_w1(w_acc1, hints[i + 1], ch_buf + 64 + (i + 1) * 128);
            }
#else
            dsa_poly_invntt(w_acc0);
            dsa_freeze_use_hint_pack_w1(w_acc0, hints[i], ch_buf + 64 + i * 128);
            dsa_poly_invntt(w_acc1);
            dsa_freeze_use_hint_pack_w1(w_acc1, hints[i + 1], ch_buf + 64 + (i + 1) * 128);
#endif
        }
        std::array<std::uint8_t, kDsaCTilde> c_check{};
        dsa_shake256_832_to_48(ch_buf, c_check);
        if (!sec::ct_equal(c_tilde, c_check)) {
            sec::secure_zero(out_sig);
            return false;
        }
    }
    return true;
}

bool MlDsa65VerifyContext::init_from_pk(std::span<const std::uint8_t, kMlDsa65PkBytes> pk) noexcept {
    std::array<std::uint8_t, 32> rho{};
    std::memcpy(rho.data(), pk.data(), 32);
    shake256(pk, tr_);
    dsa_expand_matrix_a(rho, a_hat_);
    for (std::size_t i = 0; i < kDsaK; ++i) {
        dsa_unpack_t1(t1_2d_hat_[i], pk.data() + 32 + i * 320);
        dsa_poly_shl13(t1_2d_hat_[i]);
        dsa_poly_ntt(t1_2d_hat_[i]);
    }
    initialized_ = true;
    return true;
}

bool MlDsa65VerifyContext::verify(
    std::span<const std::uint8_t> msg,
    std::span<const std::uint8_t, kMlDsa65SigBytes> sig,
    std::span<const std::uint8_t> ctx,
    bool external_domain_sep) const noexcept {
    if (!initialized_ || ctx.size() > 255) return false;

    std::uint8_t hints[6][256];
    if (!dsa_unpack_hints(sig.data() + kDsaCTilde + kDsaL * 640, hints)) return false;

    std::array<std::uint8_t, kDsaCTilde> c_tilde{};
    std::memcpy(c_tilde.data(), sig.data(), kDsaCTilde);

    alignas(64) std::int32_t z[5][256];
    for (std::size_t j = 0; j < kDsaL; ++j) {
        if (dsa_unpack_z20_chknorm(z[j], sig.data() + kDsaCTilde + j * 640, kDsaGamma1 - kDsaBeta)) return false;
        dsa_poly_ntt(z[j]);
    }

    alignas(64) std::uint8_t ch_buf[64 + kDsaK * 128];
    dsa_compute_mu(tr_, msg, ctx, external_domain_sep, std::span<std::uint8_t, 64>(ch_buf, 64));

    alignas(64) std::int32_t c_poly[256];
    dsa_sample_in_ball(c_poly, c_tilde);
    dsa_poly_ntt(c_poly);

    alignas(64) std::int32_t w_acc0[256], w_acc1[256];
    for (std::size_t i = 0; i < kDsaK; i += 2) {
        dsa_polyvec_dot5_sub_x2(w_acc0, w_acc1, a_hat_[i], a_hat_[i + 1], z, c_poly, t1_2d_hat_[i], t1_2d_hat_[i + 1]);
#if defined(__aarch64__)
        fsus_mldsa_invntt_use_hint_pack_w1_arm64(
            w_acc0, hints[i], ch_buf + 64 + i * 128,
            kDsaTbl.inv_zetas.data(), kDsaTbl.inv_zetas_qinv.data());
        fsus_mldsa_invntt_use_hint_pack_w1_arm64(
            w_acc1, hints[i + 1], ch_buf + 64 + (i + 1) * 128,
            kDsaTbl.inv_zetas.data(), kDsaTbl.inv_zetas_qinv.data());
#elif defined(__x86_64__)
        if (dsa_has_ifma()) {
            dsa_ntt_ifma<true>(w_acc0, w_acc0);
            dsa_freeze_use_hint_pack_w1(w_acc0, hints[i], ch_buf + 64 + i * 128);
            dsa_ntt_ifma<true>(w_acc1, w_acc1);
            dsa_freeze_use_hint_pack_w1(w_acc1, hints[i + 1], ch_buf + 64 + (i + 1) * 128);
        } else {
            dsa_poly_invntt(w_acc0);
            dsa_freeze_use_hint_pack_w1(w_acc0, hints[i], ch_buf + 64 + i * 128);
            dsa_poly_invntt(w_acc1);
            dsa_freeze_use_hint_pack_w1(w_acc1, hints[i + 1], ch_buf + 64 + (i + 1) * 128);
        }
#else
        dsa_poly_invntt(w_acc0);
        dsa_freeze_use_hint_pack_w1(w_acc0, hints[i], ch_buf + 64 + i * 128);
        dsa_poly_invntt(w_acc1);
        dsa_freeze_use_hint_pack_w1(w_acc1, hints[i + 1], ch_buf + 64 + (i + 1) * 128);
#endif
    }

    std::array<std::uint8_t, kDsaCTilde> c_check{};
    dsa_shake256_832_to_48(ch_buf, c_check);
    return sec::ct_equal(c_tilde, c_check);
}

bool ml_dsa_65_sign_internal(
    std::span<const std::uint8_t, kMlDsa65SkBytes> sk,
    std::span<const std::uint8_t> msg,
    std::span<const std::uint8_t> ctx,
    std::span<const std::uint8_t, 32> rnd,
    std::span<std::uint8_t, kMlDsa65SigBytes> out_sig,
    bool external_domain_sep) noexcept {
    MlDsa65SigningContext sctx;
    if (!sctx.init_from_sk(sk)) return false;
    return sctx.sign_internal(msg, ctx, rnd, out_sig, external_domain_sep);
}

std::array<std::uint8_t, kMlDsa65SigBytes> ml_dsa_65_sign(
    std::span<const std::uint8_t, kMlDsa65SkBytes> sk,
    std::span<const std::uint8_t> msg,
    std::span<const std::uint8_t> ctx,
    bool verify_after_sign) {
    MlDsa65SigningContext sctx;
    if (!sctx.init_from_sk(sk)) {
        throw std::runtime_error("Invalid ML-DSA-65 private key.");
    }
    std::array<std::uint8_t, kMlDsa65SigBytes> sig{};
    if (!sctx.sign_hedged(msg, sig, ctx, verify_after_sign)) {
        throw std::runtime_error("ML-DSA-65 signing failed.");
    }
    return sig;
}

bool ml_dsa_65_verify(
    std::span<const std::uint8_t, kMlDsa65PkBytes> pk,
    std::span<const std::uint8_t> msg,
    std::span<const std::uint8_t, kMlDsa65SigBytes> sig,
    std::span<const std::uint8_t> ctx,
    bool external_domain_sep) noexcept {
    MlDsa65VerifyContext vctx;
    if (!vctx.init_from_pk(pk)) return false;
    return vctx.verify(msg, sig, ctx, external_domain_sep);
}

// =============================================================================
// RFC 9881 ML-DSA-65 SPKI & PKCS#8 DER Codecs (OID 2.16.840.1.101.3.4.3.18)
// =============================================================================
namespace {

// AlgorithmIdentifier SEQUENCE { OBJECT IDENTIFIER 2.16.840.1.101.3.4.3.18 } (no NULL params per RFC 9881)
constexpr std::array<std::uint8_t, 13> kMlDsa65AlgId = {
    0x30, 0x0B, 0x06, 0x09, 0x60, 0x86, 0x48, 0x01, 0x65, 0x03, 0x04, 0x03, 0x12
};

void der_push_len(std::vector<std::uint8_t>& out, std::size_t len) {
    if (len < 128) {
        out.push_back(static_cast<std::uint8_t>(len));
    } else if (len < 256) {
        out.push_back(0x81u);
        out.push_back(static_cast<std::uint8_t>(len));
    } else {
        out.push_back(0x82u);
        out.push_back(static_cast<std::uint8_t>((len >> 8) & 0xFFu));
        out.push_back(static_cast<std::uint8_t>(len & 0xFFu));
    }
}

[[nodiscard]] bool der_read_tlv(
    std::span<const std::uint8_t> in,
    std::size_t& pos,
    std::uint8_t& tag,
    std::span<const std::uint8_t>& val) noexcept {
    if (pos + 2 > in.size()) return false;
    tag = in[pos++];
    std::uint8_t l0 = in[pos++];
    std::size_t len = 0;
    if ((l0 & 0x80u) == 0) {
        len = l0;
    } else {
        const std::size_t nbytes = l0 & 0x7Fu;
        if (nbytes == 0 || nbytes > 3 || pos + nbytes > in.size()) return false;
        for (std::size_t i = 0; i < nbytes; ++i) len = (len << 8) | in[pos++];
    }
    if (pos + len > in.size()) return false;
    val = in.subspan(pos, len);
    pos += len;
    return true;
}

} // namespace

std::vector<std::uint8_t> ml_dsa_65_encode_spki(std::span<const std::uint8_t, kMlDsa65PkBytes> pk) {
    std::vector<std::uint8_t> bs;
    bs.reserve(1 + 3 + 1 + kMlDsa65PkBytes);
    bs.push_back(0x03u); // BIT STRING
    der_push_len(bs, 1 + kMlDsa65PkBytes);
    bs.push_back(0x00u); // 0 unused bits
    bs.insert(bs.end(), pk.begin(), pk.end());

    std::vector<std::uint8_t> out;
    out.reserve(4 + kMlDsa65AlgId.size() + bs.size());
    out.push_back(0x30u);
    der_push_len(out, kMlDsa65AlgId.size() + bs.size());
    out.insert(out.end(), kMlDsa65AlgId.begin(), kMlDsa65AlgId.end());
    out.insert(out.end(), bs.begin(), bs.end());
    return out;
}

std::optional<std::array<std::uint8_t, kMlDsa65PkBytes>> ml_dsa_65_parse_spki(std::span<const std::uint8_t> spki_der) {
    std::size_t pos = 0;
    std::uint8_t tag = 0;
    std::span<const std::uint8_t> seq;
    if (!der_read_tlv(spki_der, pos, tag, seq) || tag != 0x30u || pos != spki_der.size()) return std::nullopt;
    if (seq.size() < kMlDsa65AlgId.size() + 4) return std::nullopt;
    if (std::memcmp(seq.data(), kMlDsa65AlgId.data(), kMlDsa65AlgId.size()) != 0) return std::nullopt;
    std::size_t spos = kMlDsa65AlgId.size();
    std::span<const std::uint8_t> bs;
    if (!der_read_tlv(seq, spos, tag, bs) || tag != 0x03u || spos != seq.size()) return std::nullopt;
    if (bs.size() != 1 + kMlDsa65PkBytes || bs[0] != 0x00u) return std::nullopt;
    std::array<std::uint8_t, kMlDsa65PkBytes> pk{};
    std::memcpy(pk.data(), bs.data() + 1, kMlDsa65PkBytes);
    return pk;
}

std::vector<std::uint8_t> ml_dsa_65_encode_pkcs8_seed(std::span<const std::uint8_t, 32> seed) {
    // RFC 9881 / draft-ietf-lamps-dilithium-certificates seed choice:
    // PrivateKeyInfo ::= SEQUENCE { version 0, algId ML-DSA-65, privateKey OCTET STRING (CONTAINING [0] IMPLICIT OCTET STRING(32)) }
    std::vector<std::uint8_t> priv_oct;
    priv_oct.reserve(2 + 2 + 32);
    priv_oct.push_back(0x04u); // OCTET STRING wrapper
    priv_oct.push_back(34u);
    priv_oct.push_back(0x80u); // [0] IMPLICIT seed
    priv_oct.push_back(32u);
    priv_oct.insert(priv_oct.end(), seed.begin(), seed.end());

    const std::array<std::uint8_t, 3> ver = {0x02, 0x01, 0x00};
    std::vector<std::uint8_t> out;
    out.reserve(4 + ver.size() + kMlDsa65AlgId.size() + priv_oct.size());
    out.push_back(0x30u);
    der_push_len(out, ver.size() + kMlDsa65AlgId.size() + priv_oct.size());
    out.insert(out.end(), ver.begin(), ver.end());
    out.insert(out.end(), kMlDsa65AlgId.begin(), kMlDsa65AlgId.end());
    out.insert(out.end(), priv_oct.begin(), priv_oct.end());
    sec::secure_zero(priv_oct);
    return out;
}

std::optional<MlDsa65KeyPair> ml_dsa_65_parse_pkcs8(std::span<const std::uint8_t> pkcs8_or_pem) {
    std::vector<std::uint8_t> der_storage;
    std::span<const std::uint8_t> der = pkcs8_or_pem;
    std::string_view sv(reinterpret_cast<const char*>(pkcs8_or_pem.data()), pkcs8_or_pem.size());
    if (auto b = sv.find("-----BEGIN PRIVATE KEY-----"); b != std::string_view::npos) {
        auto e = sv.find("-----END PRIVATE KEY-----", b);
        if (e == std::string_view::npos) return std::nullopt;
        std::string b64;
        for (char c : sv.substr(b + 27, e - (b + 27))) {
            if (c != '\r' && c != '\n' && c != ' ' && c != '\t') b64.push_back(c);
        }
        auto dec = base64_decode(b64);
        sec::secure_zero(b64.data(), b64.size());
        if (!dec) return std::nullopt;
        der_storage = std::move(*dec);
        der = der_storage;
    }

    auto cleanup = [&]() noexcept { sec::secure_zero(der_storage); };

    std::size_t pos = 0;
    std::uint8_t tag = 0;
    std::span<const std::uint8_t> seq;
    if (!der_read_tlv(der, pos, tag, seq) || tag != 0x30u || pos != der.size()) { cleanup(); return std::nullopt; }
    std::size_t spos = 0;
    std::span<const std::uint8_t> ver_v, alg_v, pk_oct;
    if (!der_read_tlv(seq, spos, tag, ver_v) || tag != 0x02u || ver_v.size() != 1 || ver_v[0] != 0u) { cleanup(); return std::nullopt; }
    const std::size_t alg_start = spos;
    if (!der_read_tlv(seq, spos, tag, alg_v) || tag != 0x30u) { cleanup(); return std::nullopt; }
    const std::size_t alg_total = spos - alg_start;
    if (alg_total != kMlDsa65AlgId.size() || std::memcmp(seq.data() + alg_start, kMlDsa65AlgId.data(), kMlDsa65AlgId.size()) != 0) {
        cleanup();
        return std::nullopt;
    }
    if (!der_read_tlv(seq, spos, tag, pk_oct) || tag != 0x04u) { cleanup(); return std::nullopt; }

    // Accept all 3 RFC 9881 / OpenSSL 3.6.2 ML-DSA-65 private key encodings:
    //   1) [0] IMPLICIT OCTET STRING (32-byte seed): 0x80 0x20 <32B>
    //   2) Raw 32-byte seed directly inside OCTET STRING
    //   3) SEQUENCE { OCTET STRING(32 seed), OCTET STRING(4032 expanded) } (both form)
    //   4) OCTET STRING(4032 expanded) or raw 4032 expanded bytes
    if (pk_oct.size() == 34 && pk_oct[0] == 0x80u && pk_oct[1] == 32u) {
        auto kp = ml_dsa_65_keygen_internal(std::span<const std::uint8_t, 32>(pk_oct.data() + 2, 32));
        cleanup();
        return kp;
    }
    if (pk_oct.size() == 32) {
        auto kp = ml_dsa_65_keygen_internal(std::span<const std::uint8_t, 32>(pk_oct.data(), 32));
        cleanup();
        return kp;
    }
    if (!pk_oct.empty() && pk_oct[0] == 0x30u) {
        std::size_t p2 = 0;
        std::span<const std::uint8_t> both_seq, seed_v;
        if (der_read_tlv(pk_oct, p2, tag, both_seq) && tag == 0x30u) {
            std::size_t bpos = 0;
            if (der_read_tlv(both_seq, bpos, tag, seed_v) && tag == 0x04u && seed_v.size() == 32) {
                auto kp = ml_dsa_65_keygen_internal(std::span<const std::uint8_t, 32>(seed_v.data(), 32));
                cleanup();
                return kp;
            }
        }
    }
    if (pk_oct.size() == kMlDsa65SkBytes || (pk_oct.size() > kMlDsa65SkBytes && pk_oct[0] == 0x04u)) {
        std::span<const std::uint8_t> raw_sk = pk_oct;
        if (pk_oct.size() != kMlDsa65SkBytes) {
            std::size_t p2 = 0;
            if (!der_read_tlv(pk_oct, p2, tag, raw_sk) || tag != 0x04u || raw_sk.size() != kMlDsa65SkBytes) {
                cleanup();
                return std::nullopt;
            }
        }
        MlDsa65SigningContext sctx;
        if (!sctx.init_from_sk(std::span<const std::uint8_t, kMlDsa65SkBytes>(raw_sk.data(), kMlDsa65SkBytes))) {
            cleanup();
            return std::nullopt;
        }
        MlDsa65KeyPair kp{};
        kp.pk = sctx.public_key();
        std::memcpy(kp.sk.data(), raw_sk.data(), kMlDsa65SkBytes);
        cleanup();
        return kp;
    }

    cleanup();
    return std::nullopt;
}

} // namespace fsus::pqc
