module;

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
import fsus.sys;
import fsus.secure_mem;
import fsus.drbg;

#if defined(__aarch64__)
extern "C" void fsus_keccak_f1600_x2_arm64(std::uint64_t state_x2[50]) noexcept;
extern "C" void fsus_slh_f_x2_arm64(
    const std::uint8_t pk_seed[24], const std::uint8_t adrs0[32], const std::uint8_t adrs1[32],
    const std::uint8_t m0[24], const std::uint8_t m1[24],
    std::uint8_t out0[24], std::uint8_t out1[24]) noexcept;
extern "C" void fsus_slh_h_x2_arm64(
    const std::uint8_t pk_seed[24], const std::uint8_t adrs0[32], const std::uint8_t adrs1[32],
    const std::uint8_t l0[24], const std::uint8_t l1[24],
    const std::uint8_t r0[24], const std::uint8_t r1[24],
    std::uint8_t out0[24], std::uint8_t out1[24]) noexcept;
extern "C" void fsus_slh_wots_chain_x2_arm64(
    const std::uint8_t pk_seed[24], const std::uint8_t sk_seed[24],
    const std::uint8_t prf_adrs0[32], const std::uint8_t prf_adrs1[32],
    const std::uint8_t hash_adrs0[32], const std::uint8_t hash_adrs1[32],
    std::uint8_t out0[24], std::uint8_t out1[24]) noexcept;
extern "C" void fsus_slh_wots_steps_x2_arm64(
    const std::uint8_t pk_seed[24], const std::uint8_t hash_adrs0[32], const std::uint8_t hash_adrs1[32],
    std::uint8_t val0[24], std::uint8_t val1[24],
    std::uint32_t start0, std::uint32_t start1, std::uint32_t steps) noexcept;
extern "C" void fsus_slh_wots_steps_x2_pub_arm64(
    const std::uint8_t pk_seed[24], const std::uint8_t hash_adrs0[32], const std::uint8_t hash_adrs1[32],
    std::uint8_t val0[24], std::uint8_t val1[24],
    std::uint32_t start0, std::uint32_t start1, std::uint32_t steps) noexcept;
extern "C" void fsus_slh_fors_leaf_x2_arm64(
    const std::uint8_t pk_seed[24], const std::uint8_t sk_seed[24],
    const std::uint8_t prf_adrs0[32], const std::uint8_t prf_adrs1[32],
    const std::uint8_t tree_adrs0[32], const std::uint8_t tree_adrs1[32],
    std::uint8_t out0[24], std::uint8_t out1[24]) noexcept;
extern "C" void fsus_slh_merkle_auth_x1_arm64(
    const std::uint8_t pk_seed[24], const std::uint8_t tree_adrs[32],
    std::uint8_t cur_inout[24], const std::uint8_t* auth_path,
    std::uint32_t leaf_idx, std::uint32_t tree_height) noexcept;
extern "C" void fsus_slh_fors_auth_x2_arm64(
    const std::uint8_t pk_seed[24], const std::uint8_t tree_adrs_base[32],
    const std::uint8_t sig0[24], const std::uint8_t sig1[24],
    const std::uint8_t* auth0, const std::uint8_t* auth1,
    std::uint32_t idx0, std::uint32_t idx1,
    std::uint8_t out0[24], std::uint8_t out1[24]) noexcept;
extern "C" void fsus_slh_tl_wots_x2_arm64(
    const std::uint8_t pk_seed[24], const std::uint8_t adrs0[32], const std::uint8_t adrs1[32],
    const std::uint8_t ml0[1224], const std::uint8_t ml1[1224],
    std::uint8_t out0[24], std::uint8_t out1[24]) noexcept;
struct SlhWots3Args {
    const std::uint8_t* pk_seed;
    const std::uint8_t* sk_seed;
    const std::uint8_t* prf_adrs0;
    const std::uint8_t* prf_adrs1;
    const std::uint8_t* prf_adrs2;
    const std::uint8_t* hash_adrs0;
    const std::uint8_t* hash_adrs1;
    const std::uint8_t* hash_adrs2;
    std::uint8_t* out0;
    std::uint8_t* out1;
    std::uint8_t* out2;
};
struct SlhWotsSteps3Args {
    const std::uint8_t* pk_seed;
    const std::uint8_t* adrs0;
    const std::uint8_t* adrs1;
    const std::uint8_t* adrs2;
    std::uint8_t* val0;
    std::uint8_t* val1;
    std::uint8_t* val2;
    std::uint32_t start0;
    std::uint32_t start1;
    std::uint32_t start2;
    std::uint32_t steps;
};
extern "C" void fsus_slh_wots_steps_x3_pub_arm64(const SlhWotsSteps3Args* args) noexcept;
extern "C" void fsus_slh_wots_chain_x3_arm64(const SlhWots3Args* args) noexcept;
extern "C" void fsus_slh_fors_leaf_x3_arm64(const SlhWots3Args* args) noexcept;
extern "C" void fsus_slh_wots_leaf_x3_arm64(
    const std::uint8_t pk_seed[24], const std::uint8_t sk_seed[24],
    const std::uint8_t prf_adrs_base[32], const std::uint8_t hash_adrs_base[32],
    std::uint8_t out_1224[1224]) noexcept;
extern "C" void fsus_slh_fors_leaves30_x3_arm64(
    const std::uint8_t pk_seed[24], const std::uint8_t sk_seed[24],
    const std::uint8_t prf_adrs_base[32], const std::uint8_t tree_adrs_base[32],
    std::uint32_t base_tree_idx, std::uint8_t out_720[720]) noexcept;
extern "C" void fsus_slh_h_batch_x3_arm64(
    const std::uint8_t pk_seed[24], const std::uint8_t tree_adrs_base[32],
    std::uint32_t height, std::uint32_t base_tree_idx,
    const std::uint8_t* pairs_in, std::uint8_t* out, std::uint32_t triples) noexcept;
#endif
#if defined(__x86_64__)
extern "C" void fsus_keccak_f1600_x8_avx512(std::uint64_t state_x8[200]) noexcept;
#endif

namespace fsus::pqc {

// =============================================================================
// FIPS 205: SLH-DSA-SHAKE-192s (n=24, h=63, d=7, h'=9, a=14, k=17, w=16, len=51)
// Uses 4-way batched SHAKE256 + ARM64 register-resident 2-way WOTS/F/H kernels.
// =============================================================================
namespace {

#if defined(__aarch64__) && !defined(__ARM_FEATURE_SHA3)
[[nodiscard]] bool slh_arm64_has_sha3() noexcept {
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
[[nodiscard]] inline bool slh_x86_has_avx512f() noexcept {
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

constexpr std::size_t kN       = 24;
constexpr std::size_t kH       = 63;
constexpr std::size_t kD       = 7;
constexpr std::size_t kHp      = 9;          // h / d = 9 -> 512 leaves per XMSS tree
constexpr std::size_t kA       = 14;         // FORS tree height -> 16384 leaves per FORS tree
constexpr std::size_t kK       = 17;         // FORS trees
constexpr std::size_t kW       = 16;
constexpr std::size_t kLen1    = 48;         // 2 * n
constexpr std::size_t kLen     = 51;         // len1 + len2 (len2 = 3)
constexpr std::size_t kM       = 39;         // ceil(k*a/8)=30 + ceil((h-h')/8)=7 + ceil(h'/8)=2

constexpr std::uint32_t kAdrsWotsHash = 0;
constexpr std::uint32_t kAdrsWotsPk   = 1;
constexpr std::uint32_t kAdrsTree     = 2;
constexpr std::uint32_t kAdrsForsTree = 3;
constexpr std::uint32_t kAdrsForsRoots= 4;
constexpr std::uint32_t kAdrsWotsPrf  = 5;
constexpr std::uint32_t kAdrsForsPrf  = 6;

using Adrs = std::array<std::uint8_t, 32>;
using Node = std::array<std::uint8_t, kN>;

#if defined(__x86_64__)
inline void slh_shake256_x8_80_24_avx512(
    const std::uint8_t pk_seed[24],
    const Adrs adrs[8],
    const std::uint8_t* const in[8],
    std::uint8_t* const out[8]) noexcept {
    alignas(64) std::uint64_t st[200]{};
    const std::uint64_t pk0 = read_u64_le(pk_seed + 0);
    const std::uint64_t pk1 = read_u64_le(pk_seed + 8);
    const std::uint64_t pk2 = read_u64_le(pk_seed + 16);
    for (int k = 0; k < 8; ++k) {
        st[0 * 8 + k] = pk0;
        st[1 * 8 + k] = pk1;
        st[2 * 8 + k] = pk2;
        st[3 * 8 + k] = read_u64_le(adrs[k].data() + 0);
        st[4 * 8 + k] = read_u64_le(adrs[k].data() + 8);
        st[5 * 8 + k] = read_u64_le(adrs[k].data() + 16);
        st[6 * 8 + k] = read_u64_le(adrs[k].data() + 24);
        st[7 * 8 + k] = read_u64_le(in[k] + 0);
        st[8 * 8 + k] = read_u64_le(in[k] + 8);
        st[9 * 8 + k] = read_u64_le(in[k] + 16);
        st[10 * 8 + k] = 0x1FULL;
        st[16 * 8 + k] = (0x80ULL << 56);
    }
    fsus_keccak_f1600_x8_avx512(st);
    for (int k = 0; k < 8; ++k) {
        write_u64_le(out[k] + 0,  st[0 * 8 + k]);
        write_u64_le(out[k] + 8,  st[1 * 8 + k]);
        write_u64_le(out[k] + 16, st[2 * 8 + k]);
    }
    sec::secure_zero(st, sizeof(st));
}
#endif

inline void adrs_set_layer(Adrs& a, std::uint32_t v) noexcept { write_u32_be(a.data() + 0, v); }
inline void adrs_set_tree(Adrs& a, std::uint64_t v) noexcept {
    std::memset(a.data() + 4, 0, 4);
    write_u64_be(a.data() + 8, v);
}
inline void adrs_set_type_and_clear(Adrs& a, std::uint32_t t) noexcept {
    write_u32_be(a.data() + 16, t);
    std::memset(a.data() + 20, 0, 12);
}
inline void adrs_set_keypair(Adrs& a, std::uint32_t v) noexcept { write_u32_be(a.data() + 20, v); }
inline void adrs_set_chain(Adrs& a, std::uint32_t v) noexcept { write_u32_be(a.data() + 24, v); }
inline void adrs_set_tree_height(Adrs& a, std::uint32_t v) noexcept { write_u32_be(a.data() + 24, v); }
inline void adrs_set_hash(Adrs& a, std::uint32_t v) noexcept { write_u32_be(a.data() + 28, v); }
inline void adrs_set_tree_index(Adrs& a, std::uint32_t v) noexcept { write_u32_be(a.data() + 28, v); }
inline std::uint32_t adrs_get_keypair(const Adrs& a) noexcept { return read_u32_be(a.data() + 20); }

// FIPS 205 §11.1 SHAKE256 tweakable hashes
void slh_f(const std::uint8_t pk_seed[kN], const Adrs& adrs, const std::uint8_t m1[kN], std::uint8_t out[kN]) noexcept {
    std::array<std::uint8_t, kN + 32 + kN> buf{};
    std::memcpy(buf.data(), pk_seed, kN);
    std::memcpy(buf.data() + kN, adrs.data(), 32);
    std::memcpy(buf.data() + kN + 32, m1, kN);
    shake256(buf, std::span<std::uint8_t>(out, kN));
}

void slh_h(const std::uint8_t pk_seed[kN], const Adrs& adrs, const std::uint8_t left[kN], const std::uint8_t right[kN], std::uint8_t out[kN]) noexcept {
    std::array<std::uint8_t, kN + 32 + 2 * kN> buf{};
    std::memcpy(buf.data(), pk_seed, kN);
    std::memcpy(buf.data() + kN, adrs.data(), 32);
    std::memcpy(buf.data() + kN + 32, left, kN);
    std::memcpy(buf.data() + kN + 32 + kN, right, kN);
    shake256(buf, std::span<std::uint8_t>(out, kN));
}

void slh_prf(const std::uint8_t pk_seed[kN], const std::uint8_t sk_seed[kN], const Adrs& adrs, std::uint8_t out[kN]) noexcept {
    sec::SecretBytes<kN + 32 + kN> buf{};
    std::memcpy(buf.data(), pk_seed, kN);
    std::memcpy(buf.data() + kN, adrs.data(), 32);
    std::memcpy(buf.data() + kN + 32, sk_seed, kN);
    shake256(buf.cspan(), std::span<std::uint8_t>(out, kN));
}

void slh_tl(const std::uint8_t pk_seed[kN], const Adrs& adrs, std::span<const std::uint8_t> ml, std::uint8_t out[kN]) noexcept {
    // Stage contiguous input when ml <= 1224 B (all WOTS+ PKs and FORS roots!) so block-0
    // absorbs via 64-bit word XORs instead of hitting the 80-byte scalar tail in KeccakSponge.
    if (ml.size() <= kLen * kN) {
        alignas(16) std::uint8_t buf[kN + 32 + kLen * kN];
        std::memcpy(buf, pk_seed, kN);
        std::memcpy(buf + kN, adrs.data(), 32);
        std::memcpy(buf + kN + 32, ml.data(), ml.size());
        shake256(std::span<const std::uint8_t>(buf, kN + 32 + ml.size()), std::span<std::uint8_t>(out, kN));
        return;
    }
    KeccakSponge sp(136, 0x1Fu);
    sp.absorb(std::span<const std::uint8_t>(pk_seed, kN));
    sp.absorb(adrs);
    sp.absorb(ml);
    sp.squeeze(std::span<std::uint8_t>(out, kN));
}

#if defined(__aarch64__)
// 2-way batched T_len for two 1224-byte WOTS+ public keys (56 + 1224 = 1280 B = 9*136 + 56 B).
// Halves Keccak permutations across all 3,584 XMSS leaves on ARM64 FEAT_SHA3!
void slh_tl_wots_x2(
    const std::uint8_t pk_seed[kN],
    const Adrs& adrs0, const Adrs& adrs1,
    const std::uint8_t ml0[kLen * kN], const std::uint8_t ml1[kLen * kN],
    std::uint8_t out0[kN], std::uint8_t out1[kN]) noexcept {
#if !defined(__ARM_FEATURE_SHA3)
    if (slh_arm64_has_sha3())
#endif
    {
        fsus_slh_tl_wots_x2_arm64(pk_seed, adrs0.data(), adrs1.data(), ml0, ml1, out0, out1);
        return;
    }
    slh_tl(pk_seed, adrs0, std::span<const std::uint8_t>(ml0, kLen * kN), out0);
    slh_tl(pk_seed, adrs1, std::span<const std::uint8_t>(ml1, kLen * kN), out1);
}
#endif

// Zero-copy 4-way batched F / PRF / H using Shake4x native layout!
inline void slh_f_x4(
    const std::uint8_t pk_seed[kN],
    const Adrs adrs[4],
    const std::uint8_t* in0, const std::uint8_t* in1, const std::uint8_t* in2, const std::uint8_t* in3,
    std::uint8_t* out0, std::uint8_t* out1, std::uint8_t* out2, std::uint8_t* out3) noexcept {
    Shake4x::shake256_x4_80_24(
        pk_seed,
        adrs[0].data(), adrs[1].data(), adrs[2].data(), adrs[3].data(),
        in0, in1, in2, in3,
        out0, out1, out2, out3);
}

inline void slh_prf_x4(
    const std::uint8_t pk_seed[kN], const std::uint8_t sk_seed[kN],
    const Adrs adrs[4],
    std::uint8_t* out0, std::uint8_t* out1, std::uint8_t* out2, std::uint8_t* out3) noexcept {
    Shake4x::shake256_x4_80_24(
        pk_seed,
        adrs[0].data(), adrs[1].data(), adrs[2].data(), adrs[3].data(),
        sk_seed, sk_seed, sk_seed, sk_seed,
        out0, out1, out2, out3);
}

inline void slh_h_x4(
    const std::uint8_t pk_seed[kN],
    const Adrs adrs[4],
    const std::uint8_t* l0, const std::uint8_t* l1, const std::uint8_t* l2, const std::uint8_t* l3,
    const std::uint8_t* r0, const std::uint8_t* r1, const std::uint8_t* r2, const std::uint8_t* r3,
    std::uint8_t* out0, std::uint8_t* out1, std::uint8_t* out2, std::uint8_t* out3) noexcept {
    Shake4x::shake256_x4_104_24(
        pk_seed,
        adrs[0].data(), adrs[1].data(), adrs[2].data(), adrs[3].data(),
        l0, l1, l2, l3,
        r0, r1, r2, r3,
        out0, out1, out2, out3);
}

inline void slh_h_x2(
    const std::uint8_t pk_seed[kN],
    const Adrs& a0, const Adrs& a1,
    const std::uint8_t* l0, const std::uint8_t* l1,
    const std::uint8_t* r0, const std::uint8_t* r1,
    std::uint8_t* out0, std::uint8_t* out1) noexcept {
#if defined(__aarch64__)
#if !defined(__ARM_FEATURE_SHA3)
    if (slh_arm64_has_sha3())
#endif
    {
        fsus_slh_h_x2_arm64(pk_seed, a0.data(), a1.data(), l0, l1, r0, r1, out0, out1);
        return;
    }
#endif
    slh_h(pk_seed, a0, l0, r0, out0);
    slh_h(pk_seed, a1, l1, r1, out1);
}

inline void slh_f_x2(
    const std::uint8_t pk_seed[kN],
    const Adrs& a0, const Adrs& a1,
    const std::uint8_t* m0, const std::uint8_t* m1,
    std::uint8_t* out0, std::uint8_t* out1) noexcept {
#if defined(__aarch64__)
#if !defined(__ARM_FEATURE_SHA3)
    if (slh_arm64_has_sha3())
#endif
    {
        fsus_slh_f_x2_arm64(pk_seed, a0.data(), a1.data(), m0, m1, out0, out1);
        return;
    }
#endif
    slh_f(pk_seed, a0, m0, out0);
    slh_f(pk_seed, a1, m1, out1);
}

void wots_chain(
    const std::uint8_t pk_seed[kN], Adrs& adrs,
    std::uint8_t buf[kN], std::uint32_t start, std::uint32_t steps) noexcept {
    for (std::uint32_t i = start; i < start + steps; ++i) {
        adrs_set_hash(adrs, i);
        slh_f(pk_seed, adrs, buf, buf);
    }
}

// ARM64 register-resident multi-step WOTS+ chain advancer: sorts active chains by remaining steps
// descending and pairs adjacent chains so min(rem0, rem1) consecutive F hashes run completely in NEON regs!
[[maybe_unused]] inline void wots_advance_chains_arm64(
    const std::uint8_t pk_seed[kN],
    const Adrs& hash_adrs_base,
    std::uint8_t* chain_buf,
    std::uint32_t pos[kLen],
    const std::uint32_t target[kLen],
    bool public_verify) noexcept {
#if defined(__aarch64__)
    auto run_steps_x2 = public_verify ? &fsus_slh_wots_steps_x2_pub_arm64 : &fsus_slh_wots_steps_x2_arm64;
    std::uint32_t order[kLen];
    std::size_t n = 0;
    for (std::uint32_t c = 0; c < kLen; ++c) {
        if (pos[c] < target[c]) order[n++] = c;
    }
    // Counting-bucket sort by remaining steps [1..15] descending in O(n) (~25 ns)!
    std::uint32_t buckets[16][kLen];
    std::uint32_t bcnt[16]{};
    for (std::size_t i = 0; i < n; ++i) {
        const std::uint32_t c = order[i];
        const std::uint32_t r = target[c] - pos[c];
        buckets[r][bcnt[r]++] = c;
    }
    n = 0;
    for (int r = 15; r >= 1; --r) {
        for (std::uint32_t j = 0; j < bcnt[r]; ++j) order[n++] = buckets[r][j];
    }

    Adrs a0 = hash_adrs_base, a1 = hash_adrs_base, a2 = hash_adrs_base;
    // Group adjacent chains in triples (3-way hybrid NEON+Scalar) on public verify, else pairs (2-way).
    std::uint32_t rem_chains[kLen];
    std::size_t rem_n = 0;
    std::size_t i = 0;
    if (public_verify) {
        for (; i + 2 < n; i += 3) {
            const std::uint32_t c0 = order[i];
            const std::uint32_t c1 = order[i + 1];
            const std::uint32_t c2 = order[i + 2];
            const std::uint32_t r0 = target[c0] - pos[c0];
            const std::uint32_t r1 = target[c1] - pos[c1];
            const std::uint32_t r2 = target[c2] - pos[c2];
            const std::uint32_t common = std::min({r0, r1, r2});
            adrs_set_chain(a0, c0);
            adrs_set_chain(a1, c1);
            adrs_set_chain(a2, c2);
            const SlhWotsSteps3Args args{
                pk_seed, a0.data(), a1.data(), a2.data(),
                chain_buf + c0 * kN, chain_buf + c1 * kN, chain_buf + c2 * kN,
                pos[c0], pos[c1], pos[c2], common
            };
            fsus_slh_wots_steps_x3_pub_arm64(&args);
            pos[c0] += common;
            pos[c1] += common;
            pos[c2] += common;
            if (pos[c0] < target[c0]) rem_chains[rem_n++] = c0;
            if (pos[c1] < target[c1]) rem_chains[rem_n++] = c1;
            if (pos[c2] < target[c2]) rem_chains[rem_n++] = c2;
        }
    }
    for (; i + 1 < n; i += 2) {
        const std::uint32_t c0 = order[i];
        const std::uint32_t c1 = order[i + 1];
        const std::uint32_t r0 = target[c0] - pos[c0];
        const std::uint32_t r1 = target[c1] - pos[c1];
        const std::uint32_t common = (r0 < r1) ? r0 : r1;
        adrs_set_chain(a0, c0);
        adrs_set_chain(a1, c1);
        run_steps_x2(
            pk_seed, a0.data(), a1.data(),
            chain_buf + c0 * kN, chain_buf + c1 * kN,
            pos[c0], pos[c1], common);
        pos[c0] += common;
        pos[c1] += common;
        if (pos[c0] < target[c0]) rem_chains[rem_n++] = c0;
        if (pos[c1] < target[c1]) rem_chains[rem_n++] = c1;
    }
    if (i < n) rem_chains[rem_n++] = order[i];

    // Pair any leftover tails 3-way (public verify) then 2-way!
    while (public_verify && rem_n >= 3) {
        const std::uint32_t c0 = rem_chains[rem_n - 1];
        const std::uint32_t c1 = rem_chains[rem_n - 2];
        const std::uint32_t c2 = rem_chains[rem_n - 3];
        const std::uint32_t r0 = target[c0] - pos[c0];
        const std::uint32_t r1 = target[c1] - pos[c1];
        const std::uint32_t r2 = target[c2] - pos[c2];
        const std::uint32_t common = std::min({r0, r1, r2});
        adrs_set_chain(a0, c0);
        adrs_set_chain(a1, c1);
        adrs_set_chain(a2, c2);
        const SlhWotsSteps3Args args{
            pk_seed, a0.data(), a1.data(), a2.data(),
            chain_buf + c0 * kN, chain_buf + c1 * kN, chain_buf + c2 * kN,
            pos[c0], pos[c1], pos[c2], common
        };
        fsus_slh_wots_steps_x3_pub_arm64(&args);
        pos[c0] += common;
        pos[c1] += common;
        pos[c2] += common;
        rem_n -= 3;
        if (pos[c0] < target[c0]) rem_chains[rem_n++] = c0;
        if (pos[c1] < target[c1]) rem_chains[rem_n++] = c1;
        if (pos[c2] < target[c2]) rem_chains[rem_n++] = c2;
    }
    while (rem_n >= 2) {
        const std::uint32_t c0 = rem_chains[rem_n - 1];
        const std::uint32_t c1 = rem_chains[rem_n - 2];
        const std::uint32_t r0 = target[c0] - pos[c0];
        const std::uint32_t r1 = target[c1] - pos[c1];
        const std::uint32_t common = (r0 < r1) ? r0 : r1;
        adrs_set_chain(a0, c0);
        adrs_set_chain(a1, c1);
        run_steps_x2(
            pk_seed, a0.data(), a1.data(),
            chain_buf + c0 * kN, chain_buf + c1 * kN,
            pos[c0], pos[c1], common);
        pos[c0] += common;
        pos[c1] += common;
        rem_n -= 2;
        if (pos[c0] < target[c0]) rem_chains[rem_n++] = c0;
        if (pos[c1] < target[c1]) rem_chains[rem_n++] = c1;
    }
    if (rem_n == 1) {
        const std::uint32_t c = rem_chains[0];
        Adrs ha = hash_adrs_base;
        adrs_set_chain(ha, c);
        wots_chain(pk_seed, ha, chain_buf + c * kN, pos[c], target[c] - pos[c]);
        pos[c] = target[c];
    }
#else
    (void)pk_seed; (void)hash_adrs_base; (void)chain_buf; (void)pos; (void)target; (void)public_verify;
#endif
}

// Pick up to 4 chains with the largest remaining step counts (keeps 4-way batching saturated to the very end!)
[[maybe_unused]] [[nodiscard]] inline std::size_t pick_longest_chains_4(
    const std::uint32_t pos[kLen], const std::uint32_t target[kLen], std::uint32_t out_idx[4]) noexcept {
    std::uint32_t best_rem[4] = {0, 0, 0, 0};
    std::size_t cnt = 0;
    for (std::uint32_t c = 0; c < kLen; ++c) {
        if (pos[c] >= target[c]) continue;
        const std::uint32_t rem = target[c] - pos[c];
        if (cnt < 4) {
            out_idx[cnt] = c;
            best_rem[cnt] = rem;
            ++cnt;
        } else {
            std::size_t min_k = 0;
            if (best_rem[1] < best_rem[min_k]) min_k = 1;
            if (best_rem[2] < best_rem[min_k]) min_k = 2;
            if (best_rem[3] < best_rem[min_k]) min_k = 3;
            if (rem > best_rem[min_k]) {
                best_rem[min_k] = rem;
                out_idx[min_k] = c;
            }
        }
    }
    return cnt;
}

void wots_base16_lengths(const std::uint8_t msg[kN], std::uint32_t lengths[kLen]) noexcept {
    std::uint32_t csum = 0;
    for (std::size_t i = 0; i < kN; ++i) {
        lengths[2 * i + 0] = static_cast<std::uint32_t>(msg[i] >> 4);
        lengths[2 * i + 1] = static_cast<std::uint32_t>(msg[i] & 0x0Fu);
        csum += (15u - lengths[2 * i + 0]) + (15u - lengths[2 * i + 1]);
    }
    // len2 = 3 nibbles: shift left by 4 (since 16 - (3*4) = 4 -> csum in [0, 720] = 3 hex digits)
    lengths[kLen1 + 0] = (csum >> 8) & 0x0Fu;
    lengths[kLen1 + 1] = (csum >> 4) & 0x0Fu;
    lengths[kLen1 + 2] = csum & 0x0Fu;
}

// Compute WOTS+ public key (ARM64: register-resident fused PRF+15-step chain x2; x86_64: 4-way AVX2!)
void wots_pk_gen(
    const std::uint8_t sk_seed[kN], const std::uint8_t pk_seed[kN],
    const Adrs& base_adrs, std::uint8_t out_pk[kN]) noexcept {
    std::array<std::uint8_t, (kLen + 1) * kN> tmp{}; // 52nd slot is padding
    Adrs sk_adrs = base_adrs;
    adrs_set_type_and_clear(sk_adrs, kAdrsWotsPrf);
    adrs_set_keypair(sk_adrs, adrs_get_keypair(base_adrs));

    Adrs hash_adrs = base_adrs;
    adrs_set_type_and_clear(hash_adrs, kAdrsWotsHash);
    adrs_set_keypair(hash_adrs, adrs_get_keypair(base_adrs));

    bool done = false;
#if defined(__aarch64__)
#if !defined(__ARM_FEATURE_SHA3)
    if (slh_arm64_has_sha3())
#endif
    {
        // All 51 chains (17 x hybrid 3-way) in ONE single ASM call (zero per-triple prologue/scrub!).
        fsus_slh_wots_leaf_x3_arm64(pk_seed, sk_seed, sk_adrs.data(), hash_adrs.data(), tmp.data());
        done = true;
    }
#endif
#if defined(__x86_64__)
    if (!done && slh_x86_has_avx512f()) {
        std::array<std::uint8_t, 56 * kN> tmp56{};
        for (std::uint32_t c = 0; c < 56; c += 8) {
            Adrs pa[8] = {sk_adrs, sk_adrs, sk_adrs, sk_adrs, sk_adrs, sk_adrs, sk_adrs, sk_adrs};
            Adrs ha[8] = {hash_adrs, hash_adrs, hash_adrs, hash_adrs, hash_adrs, hash_adrs, hash_adrs, hash_adrs};
            const std::uint8_t* sk_in[8] = {sk_seed, sk_seed, sk_seed, sk_seed, sk_seed, sk_seed, sk_seed, sk_seed};
            std::uint8_t* ptrs[8];
            const std::uint8_t* cptrs[8];
            for (std::uint32_t j = 0; j < 8; ++j) {
                const std::uint32_t ch = (c + j < kLen) ? (c + j) : (kLen - 1);
                adrs_set_chain(pa[j], ch);
                adrs_set_chain(ha[j], ch);
                ptrs[j] = tmp56.data() + (c + j) * kN;
                cptrs[j] = ptrs[j];
            }
            slh_shake256_x8_80_24_avx512(pk_seed, pa, sk_in, ptrs);
            for (std::uint32_t s = 0; s < kW - 1; ++s) {
                for (std::uint32_t j = 0; j < 8; ++j) adrs_set_hash(ha[j], s);
                slh_shake256_x8_80_24_avx512(pk_seed, ha, cptrs, ptrs);
            }
        }
        std::memcpy(tmp.data(), tmp56.data(), kLen * kN);
        sec::secure_zero(tmp56);
        done = true;
    }
#endif
    if (!done) {
        for (std::uint32_t c = 0; c < 52; c += 4) {
            Adrs pa[4] = {sk_adrs, sk_adrs, sk_adrs, sk_adrs};
            Adrs ha[4] = {hash_adrs, hash_adrs, hash_adrs, hash_adrs};
            for (std::uint32_t j = 0; j < 4; ++j) {
                const std::uint32_t ch = (c + j < kLen) ? (c + j) : (kLen - 1);
                adrs_set_chain(pa[j], ch);
                adrs_set_chain(ha[j], ch);
            }
            slh_prf_x4(pk_seed, sk_seed, pa,
                       tmp.data() + (c + 0) * kN, tmp.data() + (c + 1) * kN,
                       tmp.data() + (c + 2) * kN, tmp.data() + (c + 3) * kN);
            for (std::uint32_t s = 0; s < kW - 1; ++s) {
                for (std::uint32_t j = 0; j < 4; ++j) adrs_set_hash(ha[j], s);
                slh_f_x4(pk_seed, ha,
                         tmp.data() + (c + 0) * kN, tmp.data() + (c + 1) * kN,
                         tmp.data() + (c + 2) * kN, tmp.data() + (c + 3) * kN,
                         tmp.data() + (c + 0) * kN, tmp.data() + (c + 1) * kN,
                         tmp.data() + (c + 2) * kN, tmp.data() + (c + 3) * kN);
            }
        }
    }

    Adrs pk_adrs = base_adrs;
    adrs_set_type_and_clear(pk_adrs, kAdrsWotsPk);
    adrs_set_keypair(pk_adrs, adrs_get_keypair(base_adrs));
    slh_tl(pk_seed, pk_adrs, std::span<const std::uint8_t>(tmp.data(), kLen * kN), out_pk);
    sec::secure_zero(tmp);
}

// Compute 2 adjacent WOTS+ public keys together: 102 chains = 51 full 2-way pairs (zero wasted lane!)
// + 2-way slh_tl_wots_x2 (10 perms total instead of 20 1-way perms).
void wots_pk_gen_x2(
    const std::uint8_t sk_seed[kN], const std::uint8_t pk_seed[kN],
    const Adrs& base_adrs0, const Adrs& base_adrs1,
    std::uint8_t out_pk0[kN], std::uint8_t out_pk1[kN]) noexcept {
#if defined(__aarch64__)
#if !defined(__ARM_FEATURE_SHA3)
    if (slh_arm64_has_sha3())
#endif
    {
        alignas(16) std::uint8_t tmp0[kLen * kN];
        alignas(16) std::uint8_t tmp1[kLen * kN];

        // 2 single-frame ASM calls (51 chains each via 17 x hybrid 3-way) + 1 register-resident tl_wots_x2!
        Adrs pa0 = base_adrs0;
        adrs_set_type_and_clear(pa0, kAdrsWotsPrf);
        adrs_set_keypair(pa0, adrs_get_keypair(base_adrs0));

        Adrs ha0 = base_adrs0;
        adrs_set_type_and_clear(ha0, kAdrsWotsHash);
        adrs_set_keypair(ha0, adrs_get_keypair(base_adrs0));

        fsus_slh_wots_leaf_x3_arm64(pk_seed, sk_seed, pa0.data(), ha0.data(), tmp0);

        const std::uint32_t kp1 = adrs_get_keypair(base_adrs1);
        adrs_set_keypair(pa0, kp1);
        adrs_set_keypair(ha0, kp1);
        fsus_slh_wots_leaf_x3_arm64(pk_seed, sk_seed, pa0.data(), ha0.data(), tmp1);

        Adrs pk_a0 = base_adrs0, pk_a1 = base_adrs1;
        adrs_set_type_and_clear(pk_a0, kAdrsWotsPk);
        adrs_set_keypair(pk_a0, adrs_get_keypair(base_adrs0));
        adrs_set_type_and_clear(pk_a1, kAdrsWotsPk);
        adrs_set_keypair(pk_a1, kp1);
        slh_tl_wots_x2(pk_seed, pk_a0, pk_a1, tmp0, tmp1, out_pk0, out_pk1);
        sec::secure_zero(tmp0, sizeof(tmp0));
        sec::secure_zero(tmp1, sizeof(tmp1));
        return;
    }
#endif
    wots_pk_gen(sk_seed, pk_seed, base_adrs0, out_pk0);
    wots_pk_gen(sk_seed, pk_seed, base_adrs1, out_pk1);
}

void wots_sign(
    const std::uint8_t msg[kN], const std::uint8_t sk_seed[kN],
    const std::uint8_t pk_seed[kN], const Adrs& base_adrs,
    std::uint8_t* out_sig) noexcept {
    std::uint32_t lengths[kLen];
    wots_base16_lengths(msg, lengths);

    Adrs sk_adrs = base_adrs;
    adrs_set_type_and_clear(sk_adrs, kAdrsWotsPrf);
    adrs_set_keypair(sk_adrs, adrs_get_keypair(base_adrs));

    Adrs hash_adrs = base_adrs;
    adrs_set_type_and_clear(hash_adrs, kAdrsWotsHash);
    adrs_set_keypair(hash_adrs, adrs_get_keypair(base_adrs));

    // Batch all 51 initial PRF derivations 4-way!
    Node dummy{};
    for (std::uint32_t c = 0; c < 52; c += 4) {
        Adrs pa[4] = {sk_adrs, sk_adrs, sk_adrs, sk_adrs};
        for (std::uint32_t j = 0; j < 4; ++j) {
            adrs_set_chain(pa[j], (c + j < kLen) ? (c + j) : (kLen - 1));
        }
        slh_prf_x4(pk_seed, sk_seed, pa,
                   out_sig + (c + 0) * kN,
                   out_sig + (c + 1) * kN,
                   out_sig + (c + 2) * kN,
                   (c + 3 < kLen) ? (out_sig + (c + 3) * kN) : dummy.data());
    }
    sec::secure_zero(dummy);

    // Step active chains using register-resident ARM64 multi-step pairing or 4-way longest-remaining-first!
    std::uint32_t pos[kLen]{};
#if defined(__aarch64__)
#if !defined(__ARM_FEATURE_SHA3)
    if (slh_arm64_has_sha3())
#endif
    {
        wots_advance_chains_arm64(pk_seed, hash_adrs, out_sig, pos, lengths, false);
        return;
    }
#endif
    for (;;) {
        std::uint32_t active[4];
        const std::size_t n_act = pick_longest_chains_4(pos, lengths, active);
        if (n_act == 0) break;
        if (n_act >= 3) {
            Adrs ha[4] = {hash_adrs, hash_adrs, hash_adrs, hash_adrs};
            Node sink{};
            std::uint8_t* ptrs[4];
            for (std::size_t j = 0; j < 4; ++j) {
                if (j < n_act) {
                    adrs_set_chain(ha[j], active[j]);
                    adrs_set_hash(ha[j], pos[active[j]]++);
                    ptrs[j] = out_sig + active[j] * kN;
                } else {
                    adrs_set_chain(ha[j], active[0]);
                    adrs_set_hash(ha[j], 0);
                    ptrs[j] = sink.data();
                }
            }
            slh_f_x4(pk_seed, ha, ptrs[0], ptrs[1], ptrs[2], ptrs[3], ptrs[0], ptrs[1], ptrs[2], ptrs[3]);
        } else if (n_act == 2) {
            Adrs a0 = hash_adrs, a1 = hash_adrs;
            adrs_set_chain(a0, active[0]); adrs_set_hash(a0, pos[active[0]]++);
            adrs_set_chain(a1, active[1]); adrs_set_hash(a1, pos[active[1]]++);
            std::uint8_t* p0 = out_sig + active[0] * kN;
            std::uint8_t* p1 = out_sig + active[1] * kN;
            slh_f_x2(pk_seed, a0, a1, p0, p1, p0, p1);
        } else {
            const std::uint32_t c = active[0];
            adrs_set_chain(hash_adrs, c);
            wots_chain(pk_seed, hash_adrs, out_sig + c * kN, pos[c], lengths[c] - pos[c]);
            pos[c] = lengths[c];
        }
    }
}

void wots_pk_from_sig(
    const std::uint8_t* sig, const std::uint8_t msg[kN],
    const std::uint8_t pk_seed[kN], const Adrs& base_adrs,
    std::uint8_t out_pk[kN]) noexcept {
    std::uint32_t lengths[kLen];
    wots_base16_lengths(msg, lengths);

    std::array<std::uint8_t, kLen * kN> tmp{};
    std::memcpy(tmp.data(), sig, kLen * kN);
    Adrs hash_adrs = base_adrs;
    adrs_set_type_and_clear(hash_adrs, kAdrsWotsHash);
    adrs_set_keypair(hash_adrs, adrs_get_keypair(base_adrs));

    // Public verification: ARM64 register-resident multi-step pairing or 4-way longest-remaining-first!
    std::uint32_t pos[kLen];
    std::uint32_t targets[kLen];
    for (std::size_t c = 0; c < kLen; ++c) { pos[c] = lengths[c]; targets[c] = static_cast<std::uint32_t>(kW - 1); }
    bool done = false;
#if defined(__aarch64__)
#if !defined(__ARM_FEATURE_SHA3)
    if (slh_arm64_has_sha3())
#endif
    {
        wots_advance_chains_arm64(pk_seed, hash_adrs, tmp.data(), pos, targets, true);
        done = true;
    }
#endif
    while (!done) {
        std::uint32_t active[4];
        const std::size_t n_act = pick_longest_chains_4(pos, targets, active);
        if (n_act == 0) break;
        if (n_act >= 3) {
            Adrs ha[4] = {hash_adrs, hash_adrs, hash_adrs, hash_adrs};
            Node sink{};
            std::uint8_t* ptrs[4];
            for (std::size_t j = 0; j < 4; ++j) {
                if (j < n_act) {
                    adrs_set_chain(ha[j], active[j]);
                    adrs_set_hash(ha[j], pos[active[j]]++);
                    ptrs[j] = tmp.data() + active[j] * kN;
                } else {
                    adrs_set_chain(ha[j], active[0]);
                    adrs_set_hash(ha[j], 0);
                    ptrs[j] = sink.data();
                }
            }
            slh_f_x4(pk_seed, ha, ptrs[0], ptrs[1], ptrs[2], ptrs[3], ptrs[0], ptrs[1], ptrs[2], ptrs[3]);
        } else if (n_act == 2) {
            Adrs a0 = hash_adrs, a1 = hash_adrs;
            adrs_set_chain(a0, active[0]); adrs_set_hash(a0, pos[active[0]]++);
            adrs_set_chain(a1, active[1]); adrs_set_hash(a1, pos[active[1]]++);
            std::uint8_t* p0 = tmp.data() + active[0] * kN;
            std::uint8_t* p1 = tmp.data() + active[1] * kN;
            slh_f_x2(pk_seed, a0, a1, p0, p1, p0, p1);
        } else {
            const std::uint32_t c = active[0];
            adrs_set_chain(hash_adrs, c);
            wots_chain(pk_seed, hash_adrs, tmp.data() + c * kN, pos[c], (kW - 1) - pos[c]);
            pos[c] = kW - 1;
        }
    }

    Adrs pk_adrs = base_adrs;
    adrs_set_type_and_clear(pk_adrs, kAdrsWotsPk);
    adrs_set_keypair(pk_adrs, adrs_get_keypair(base_adrs));
    slh_tl(pk_seed, pk_adrs, tmp, out_pk);
}

// Public-only Layer-6 (top static XMSS tree, h'=9, 1023 nodes = 24.5 KiB) cache keyed by a
// one-way SHAKE256 commitment of (sk_seed || pk_seed). Stores ZERO secret key material!
struct SlhLayer6Cache {
    bool valid = false;
    std::array<std::uint8_t, 32> key_digest{};
    std::array<Node, 512> lvl0{};
    std::array<Node, 256> lvl1{};
    std::array<Node, 128> lvl2{};
    std::array<Node, 64>  lvl3{};
    std::array<Node, 32>  lvl4{};
    std::array<Node, 16>  lvl5{};
    std::array<Node, 8>   lvl6{};
    std::array<Node, 4>   lvl7{};
    std::array<Node, 2>   lvl8{};
    Node root{};

    static std::array<std::uint8_t, 32> compute_key_digest(
        const std::uint8_t sk_seed[kN], const std::uint8_t pk_seed[kN]) noexcept {
        sec::SecretBytes<kN + kN + 11> buf{};
        std::memcpy(buf.data(), sk_seed, kN);
        std::memcpy(buf.data() + kN, pk_seed, kN);
        std::memcpy(buf.data() + 2 * kN, "fsus-slh-l6", 11);
        std::array<std::uint8_t, 32> out{};
        shake256(buf.cspan(), out);
        return out;
    }

    void extract(std::uint32_t target_leaf, std::uint8_t out_root[kN], std::uint8_t* out_auth_path) const noexcept {
        std::memcpy(out_root, root.data(), kN);
        if (out_auth_path) {
            std::memcpy(out_auth_path + 0 * kN, lvl0[(target_leaf >> 0) ^ 1u].data(), kN);
            std::memcpy(out_auth_path + 1 * kN, lvl1[(target_leaf >> 1) ^ 1u].data(), kN);
            std::memcpy(out_auth_path + 2 * kN, lvl2[(target_leaf >> 2) ^ 1u].data(), kN);
            std::memcpy(out_auth_path + 3 * kN, lvl3[(target_leaf >> 3) ^ 1u].data(), kN);
            std::memcpy(out_auth_path + 4 * kN, lvl4[(target_leaf >> 4) ^ 1u].data(), kN);
            std::memcpy(out_auth_path + 5 * kN, lvl5[(target_leaf >> 5) ^ 1u].data(), kN);
            std::memcpy(out_auth_path + 6 * kN, lvl6[(target_leaf >> 6) ^ 1u].data(), kN);
            std::memcpy(out_auth_path + 7 * kN, lvl7[(target_leaf >> 7) ^ 1u].data(), kN);
            std::memcpy(out_auth_path + 8 * kN, lvl8[(target_leaf >> 8) ^ 1u].data(), kN);
        }
    }
};

// Process-wide 4-slot shared cache for public-only Layer-6 XMSS trees (24.5 KiB each).
// Keygen populates it and all worker threads share immutable snapshots lock-free after lookup!
struct SharedSlhL6CachePool {
    static constexpr std::size_t kSlots = 4;
    mutable std::shared_mutex mu;
    std::array<std::shared_ptr<const SlhLayer6Cache>, kSlots> slots{};
    std::size_t next_evict = 0;

    [[nodiscard]] std::shared_ptr<const SlhLayer6Cache> find(
        const std::array<std::uint8_t, 32>& key_digest) const noexcept {
        std::shared_lock lk(mu);
        for (const auto& entry : slots) {
            if (entry && entry->valid && entry->key_digest == key_digest) return entry;
        }
        return nullptr;
    }

    void publish(std::shared_ptr<const SlhLayer6Cache> entry) noexcept {
        if (!entry || !entry->valid) return;
        std::unique_lock lk(mu);
        for (auto& slot : slots) {
            if (slot && slot->key_digest == entry->key_digest) {
                slot = std::move(entry);
                return;
            }
        }
        slots[next_evict] = std::move(entry);
        next_evict = (next_evict + 1) % kSlots;
    }
};

SharedSlhL6CachePool& shared_slh_l6_pool() noexcept {
    static SharedSlhL6CachePool pool{};
    return pool;
}

// Compute one 16-leaf XMSS subtree (height 4): 8x wots_pk_gen_x2 + batched Merkle H!
void compute_xmss_subtree_16(
    const std::uint8_t sk_seed[kN], const std::uint8_t pk_seed[kN],
    std::uint32_t layer, std::uint64_t tree_addr, std::uint32_t s,
    std::optional<std::uint32_t> target_leaf,
    Node& out_subroot,
    std::uint8_t* out_auth_path,
    SlhLayer6Cache* fill_l6_cache) noexcept {
    constexpr std::uint32_t kSubHeight = 4;
    constexpr std::uint32_t kSubLeaves = 1u << kSubHeight; // 16
    const std::uint32_t base_idx = s * kSubLeaves;
    const bool has_target = target_leaf.has_value() && ((*target_leaf >> kSubHeight) == s);

    Adrs leaf_a0{}, leaf_a1{};
    adrs_set_layer(leaf_a0, layer);
    adrs_set_tree(leaf_a0, tree_addr);
    leaf_a1 = leaf_a0;

    Node l0[16];
    for (std::uint32_t local = 0; local < kSubLeaves; local += 2) {
        adrs_set_keypair(leaf_a0, base_idx + local + 0);
        adrs_set_keypair(leaf_a1, base_idx + local + 1);
        wots_pk_gen_x2(sk_seed, pk_seed, leaf_a0, leaf_a1, l0[local + 0].data(), l0[local + 1].data());
    }
    if (fill_l6_cache) {
        std::memcpy(fill_l6_cache->lvl0.data() + base_idx, l0, sizeof(l0));
    }
    if (has_target && out_auth_path) {
        std::memcpy(out_auth_path + 0 * kN, l0[(*target_leaf ^ 1u) - base_idx].data(), kN);
    }

    Adrs node_adrs{};
    adrs_set_layer(node_adrs, layer);
    adrs_set_tree(node_adrs, tree_addr);
    adrs_set_type_and_clear(node_adrs, kAdrsTree);

    // Height 0 -> 1: 8 nodes via 2 x slh_h_x4
    Node l1[8];
    const std::uint32_t h1_base = base_idx >> 1;
    for (std::uint32_t g = 0; g < 8; g += 4) {
        Adrs ha[4] = {node_adrs, node_adrs, node_adrs, node_adrs};
        for (std::uint32_t w = 0; w < 4; ++w) {
            adrs_set_tree_height(ha[w], 1);
            adrs_set_tree_index(ha[w], h1_base + g + w);
        }
        slh_h_x4(pk_seed, ha,
                 l0[2 * (g + 0)].data(), l0[2 * (g + 1)].data(), l0[2 * (g + 2)].data(), l0[2 * (g + 3)].data(),
                 l0[2 * (g + 0) + 1].data(), l0[2 * (g + 1) + 1].data(), l0[2 * (g + 2) + 1].data(), l0[2 * (g + 3) + 1].data(),
                 l1[g + 0].data(), l1[g + 1].data(), l1[g + 2].data(), l1[g + 3].data());
    }
    if (fill_l6_cache) std::memcpy(fill_l6_cache->lvl1.data() + h1_base, l1, sizeof(l1));
    if (has_target && out_auth_path) {
        std::memcpy(out_auth_path + 1 * kN, l1[((*target_leaf >> 1) ^ 1u) - h1_base].data(), kN);
    }

    // Height 1 -> 2: 4 nodes via 1 x slh_h_x4
    Node l2[4];
    const std::uint32_t h2_base = base_idx >> 2;
    {
        Adrs ha[4] = {node_adrs, node_adrs, node_adrs, node_adrs};
        for (std::uint32_t w = 0; w < 4; ++w) {
            adrs_set_tree_height(ha[w], 2);
            adrs_set_tree_index(ha[w], h2_base + w);
        }
        slh_h_x4(pk_seed, ha,
                 l1[0].data(), l1[2].data(), l1[4].data(), l1[6].data(),
                 l1[1].data(), l1[3].data(), l1[5].data(), l1[7].data(),
                 l2[0].data(), l2[1].data(), l2[2].data(), l2[3].data());
    }
    if (fill_l6_cache) std::memcpy(fill_l6_cache->lvl2.data() + h2_base, l2, sizeof(l2));
    if (has_target && out_auth_path) {
        std::memcpy(out_auth_path + 2 * kN, l2[((*target_leaf >> 2) ^ 1u) - h2_base].data(), kN);
    }

    // Height 2 -> 3: 2 nodes via 1 x slh_h_x2
    Node l3[2];
    const std::uint32_t h3_base = base_idx >> 3;
    {
        Adrs a0 = node_adrs, a1 = node_adrs;
        adrs_set_tree_height(a0, 3); adrs_set_tree_index(a0, h3_base + 0);
        adrs_set_tree_height(a1, 3); adrs_set_tree_index(a1, h3_base + 1);
        slh_h_x2(pk_seed, a0, a1, l2[0].data(), l2[2].data(), l2[1].data(), l2[3].data(), l3[0].data(), l3[1].data());
    }
    if (fill_l6_cache) std::memcpy(fill_l6_cache->lvl3.data() + h3_base, l3, sizeof(l3));
    if (has_target && out_auth_path) {
        std::memcpy(out_auth_path + 3 * kN, l3[((*target_leaf >> 3) ^ 1u) - h3_base].data(), kN);
    }

    // Height 3 -> 4: 1 subtree root
    adrs_set_tree_height(node_adrs, 4);
    adrs_set_tree_index(node_adrs, s);
    slh_h(pk_seed, node_adrs, l3[0].data(), l3[1].data(), out_subroot.data());
    if (fill_l6_cache) fill_l6_cache->lvl4[s] = out_subroot;
}

void merge_xmss_subroots_32(
    const std::uint8_t pk_seed[kN], std::uint32_t layer, std::uint64_t tree_addr,
    const std::array<Node, 32>& subroots, std::optional<std::uint32_t> target_leaf,
    std::uint8_t out_root[kN], std::uint8_t* out_auth_path,
    SlhLayer6Cache* fill_l6_cache) noexcept {
    Adrs node_adrs{};
    adrs_set_layer(node_adrs, layer);
    adrs_set_tree(node_adrs, tree_addr);
    adrs_set_type_and_clear(node_adrs, kAdrsTree);

    if (target_leaf && out_auth_path) {
        const std::uint32_t sib4 = (*target_leaf >> 4) ^ 1u;
        std::memcpy(out_auth_path + 4 * kN, subroots[sib4].data(), kN);
    }

    std::array<Node, 16> lvl5{};
    for (std::uint32_t g = 0; g < 16; g += 4) {
        Adrs ha[4] = {node_adrs, node_adrs, node_adrs, node_adrs};
        for (std::uint32_t w = 0; w < 4; ++w) {
            adrs_set_tree_height(ha[w], 5);
            adrs_set_tree_index(ha[w], g + w);
        }
        slh_h_x4(pk_seed, ha,
                 subroots[2 * (g + 0)].data(), subroots[2 * (g + 1)].data(),
                 subroots[2 * (g + 2)].data(), subroots[2 * (g + 3)].data(),
                 subroots[2 * (g + 0) + 1].data(), subroots[2 * (g + 1) + 1].data(),
                 subroots[2 * (g + 2) + 1].data(), subroots[2 * (g + 3) + 1].data(),
                 lvl5[g + 0].data(), lvl5[g + 1].data(), lvl5[g + 2].data(), lvl5[g + 3].data());
    }
    if (fill_l6_cache) fill_l6_cache->lvl5 = lvl5;
    if (target_leaf && out_auth_path) {
        const std::uint32_t sib5 = (*target_leaf >> 5) ^ 1u;
        std::memcpy(out_auth_path + 5 * kN, lvl5[sib5].data(), kN);
    }

    std::array<Node, 8> lvl6{};
    for (std::uint32_t g = 0; g < 8; g += 4) {
        Adrs ha[4] = {node_adrs, node_adrs, node_adrs, node_adrs};
        for (std::uint32_t w = 0; w < 4; ++w) {
            adrs_set_tree_height(ha[w], 6);
            adrs_set_tree_index(ha[w], g + w);
        }
        slh_h_x4(pk_seed, ha,
                 lvl5[2 * (g + 0)].data(), lvl5[2 * (g + 1)].data(),
                 lvl5[2 * (g + 2)].data(), lvl5[2 * (g + 3)].data(),
                 lvl5[2 * (g + 0) + 1].data(), lvl5[2 * (g + 1) + 1].data(),
                 lvl5[2 * (g + 2) + 1].data(), lvl5[2 * (g + 3) + 1].data(),
                 lvl6[g + 0].data(), lvl6[g + 1].data(), lvl6[g + 2].data(), lvl6[g + 3].data());
    }
    if (fill_l6_cache) fill_l6_cache->lvl6 = lvl6;
    if (target_leaf && out_auth_path) {
        const std::uint32_t sib6 = (*target_leaf >> 6) ^ 1u;
        std::memcpy(out_auth_path + 6 * kN, lvl6[sib6].data(), kN);
    }

    std::array<Node, 4> lvl7{};
    {
        Adrs ha[4] = {node_adrs, node_adrs, node_adrs, node_adrs};
        for (std::uint32_t w = 0; w < 4; ++w) {
            adrs_set_tree_height(ha[w], 7);
            adrs_set_tree_index(ha[w], w);
        }
        slh_h_x4(pk_seed, ha,
                 lvl6[0].data(), lvl6[2].data(), lvl6[4].data(), lvl6[6].data(),
                 lvl6[1].data(), lvl6[3].data(), lvl6[5].data(), lvl6[7].data(),
                 lvl7[0].data(), lvl7[1].data(), lvl7[2].data(), lvl7[3].data());
    }
    if (fill_l6_cache) fill_l6_cache->lvl7 = lvl7;
    if (target_leaf && out_auth_path) {
        const std::uint32_t sib7 = (*target_leaf >> 7) ^ 1u;
        std::memcpy(out_auth_path + 7 * kN, lvl7[sib7].data(), kN);
    }

    std::array<Node, 2> lvl8{};
    {
        Adrs a0 = node_adrs, a1 = node_adrs;
        adrs_set_tree_height(a0, 8); adrs_set_tree_index(a0, 0);
        adrs_set_tree_height(a1, 8); adrs_set_tree_index(a1, 1);
        slh_h_x2(pk_seed, a0, a1, lvl7[0].data(), lvl7[2].data(), lvl7[1].data(), lvl7[3].data(), lvl8[0].data(), lvl8[1].data());
    }
    if (fill_l6_cache) fill_l6_cache->lvl8 = lvl8;
    if (target_leaf && out_auth_path) {
        const std::uint32_t sib8 = (*target_leaf >> 8) ^ 1u;
        std::memcpy(out_auth_path + 8 * kN, lvl8[sib8].data(), kN);
    }
    adrs_set_tree_height(node_adrs, 9);
    adrs_set_tree_index(node_adrs, 0);
    slh_h(pk_seed, node_adrs, lvl8[0].data(), lvl8[1].data(), out_root);
    if (fill_l6_cache) std::memcpy(fill_l6_cache->root.data(), out_root, kN);
}

// Compute XMSS Merkle root + optional authentication path for target_leaf (h' = 9 -> 512 leaves)
void xmss_treehash(
    const std::uint8_t sk_seed[kN], const std::uint8_t pk_seed[kN],
    std::uint32_t layer, std::uint64_t tree_addr,
    std::optional<std::uint32_t> target_leaf,
    std::uint8_t out_root[kN],
    std::uint8_t* out_auth_path) noexcept {
    constexpr std::uint32_t kSubtrees = 32;
    std::array<Node, kSubtrees> subroots{};
    std::shared_ptr<SlhLayer6Cache> new_l6_cache;
    SlhLayer6Cache* cache_target = nullptr;
    if (layer == static_cast<std::uint32_t>(kD - 1) && tree_addr == 0) {
        new_l6_cache = std::make_shared<SlhLayer6Cache>();
        new_l6_cache->key_digest = SlhLayer6Cache::compute_key_digest(sk_seed, pk_seed);
        cache_target = new_l6_cache.get();
    }

    sys::run_heavy_cpu_batch(kSubtrees, 0, [&](std::size_t s) noexcept {
        compute_xmss_subtree_16(sk_seed, pk_seed, layer, tree_addr, static_cast<std::uint32_t>(s),
                                target_leaf, subroots[s], out_auth_path, cache_target);
    });
    merge_xmss_subroots_32(pk_seed, layer, tree_addr, subroots, target_leaf, out_root, out_auth_path, cache_target);
    if (new_l6_cache) {
        new_l6_cache->valid = true;
        shared_slh_l6_pool().publish(std::move(new_l6_cache));
    }
}

void compute_merkle_root_from_auth(
    const std::uint8_t pk_seed[kN], Adrs& tree_adrs,
    const std::uint8_t leaf[kN], std::uint32_t leaf_idx,
    const std::uint8_t* auth_path, std::uint32_t tree_height,
    std::uint8_t out_root[kN]) noexcept {
    std::memcpy(out_root, leaf, kN);
#if defined(__aarch64__)
#if !defined(__ARM_FEATURE_SHA3)
    if (slh_arm64_has_sha3())
#endif
    {
        fsus_slh_merkle_auth_x1_arm64(pk_seed, tree_adrs.data(), out_root, auth_path, leaf_idx, tree_height);
        return;
    }
#endif
    Node cur{};
    std::memcpy(cur.data(), leaf, kN);
    std::uint32_t idx = leaf_idx;
    for (std::uint32_t h = 0; h < tree_height; ++h) {
        const bool is_right = (idx & 1u) != 0;
        idx >>= 1;
        adrs_set_tree_height(tree_adrs, h + 1);
        adrs_set_tree_index(tree_adrs, idx);
        Node parent{};
        if (is_right) {
            slh_h(pk_seed, tree_adrs, auth_path + h * kN, cur.data(), parent.data());
        } else {
            slh_h(pk_seed, tree_adrs, cur.data(), auth_path + h * kN, parent.data());
        }
        cur = parent;
    }
    std::memcpy(out_root, cur.data(), kN);
}

// Extract k=17 indices of a=14 bits each from md[0..29] (big-endian bit stream per FIPS 205 Alg 4 base_2b)
void fors_extract_indices(const std::uint8_t md[30], std::uint32_t indices[kK]) noexcept {
    std::uint64_t acc = 0;
    int bits = 0;
    std::size_t in_pos = 0;
    for (std::size_t i = 0; i < kK; ++i) {
        while (bits < static_cast<int>(kA)) {
            acc = (acc << 8) | md[in_pos++];
            bits += 8;
        }
        bits -= static_cast<int>(kA);
        indices[i] = static_cast<std::uint32_t>((acc >> bits) & ((1u << kA) - 1u));
    }
}

// Compute 1 of 8 eighth-subtrees (2,048 leaves, height 11) for FORS tree `tree_i`!
// 136 light tasks (~6,143 perms each) run at the LPT tail after heavier XMSS 16-leaf subtrees
// and use hybrid 3-way ARM64 PRF+F (zero secret sk stack spill!).
void compute_fors_eighth_2048(
    std::uint32_t tree_i, std::uint32_t eighth_idx, std::uint32_t target,
    const std::uint8_t sk_seed[kN], const std::uint8_t pk_seed[kN],
    const Adrs& base_adrs,
    std::uint8_t* out_sig, Node& out_eighth_root) noexcept {
    constexpr std::uint32_t kLeaves = 1u << kA;           // 16384
    constexpr std::uint32_t kEighthHeight = kA - 3;       // 11
    constexpr std::uint32_t kEighthLeaves = 1u << kEighthHeight; // 2048

    Adrs sk_adrs = base_adrs;
    adrs_set_type_and_clear(sk_adrs, kAdrsForsPrf);
    adrs_set_keypair(sk_adrs, adrs_get_keypair(base_adrs));

    Adrs tree_adrs = base_adrs;
    adrs_set_type_and_clear(tree_adrs, kAdrsForsTree);
    adrs_set_keypair(tree_adrs, adrs_get_keypair(base_adrs));

    const std::uint32_t offset = tree_i * kLeaves;
    const std::uint32_t e_start = eighth_idx * kEighthLeaves;
    const std::uint32_t e_end = e_start + kEighthLeaves;
    const bool has_target = (target >= e_start && target < e_end);
    std::uint8_t* sig_i = out_sig + tree_i * (kA + 1) * kN;
    std::uint8_t* auth_i = sig_i + kN;

    if (has_target) {
        adrs_set_tree_height(sk_adrs, 0);
        adrs_set_tree_index(sk_adrs, offset + target);
        slh_prf(pk_seed, sk_seed, sk_adrs, sig_i);
    }

    Node stack[kEighthHeight + 1]{};
    std::uint32_t heights[kEighthHeight + 1]{};
    std::size_t sp = 0;

    for (std::uint32_t base_j = e_start; base_j < e_end; base_j += 32) {
        Node leaf32[32];
        bool fused_done = false;
#if defined(__aarch64__)
#if !defined(__ARM_FEATURE_SHA3)
        if (slh_arm64_has_sha3())
#endif
        {
            // 1 single-frame ASM call for leaves 0..29 (10 x hybrid 3-way) + 1 x 2-way for leaves 30..31!
            fsus_slh_fors_leaves30_x3_arm64(
                pk_seed, sk_seed, sk_adrs.data(), tree_adrs.data(),
                offset + base_j, leaf32[0].data());
            Adrs pa0 = sk_adrs, pa1 = sk_adrs;
            Adrs fa0 = tree_adrs, fa1 = tree_adrs;
            adrs_set_tree_height(pa0, 0); adrs_set_tree_height(pa1, 0);
            adrs_set_tree_height(fa0, 0); adrs_set_tree_height(fa1, 0);
            const std::uint32_t idx30 = offset + base_j + 30;
            adrs_set_tree_index(pa0, idx30 + 0); adrs_set_tree_index(pa1, idx30 + 1);
            adrs_set_tree_index(fa0, idx30 + 0); adrs_set_tree_index(fa1, idx30 + 1);
            fsus_slh_fors_leaf_x2_arm64(
                pk_seed, sk_seed, pa0.data(), pa1.data(), fa0.data(), fa1.data(),
                leaf32[30].data(), leaf32[31].data());
            fused_done = true;
        }
#endif
        if (!fused_done) {
            for (std::uint32_t q = 0; q < 8; ++q) {
                const std::uint32_t j0 = base_j + q * 4;
                Adrs pa[4] = {sk_adrs, sk_adrs, sk_adrs, sk_adrs};
                Adrs fa[4] = {tree_adrs, tree_adrs, tree_adrs, tree_adrs};
                for (std::uint32_t w = 0; w < 4; ++w) {
                    adrs_set_tree_height(pa[w], 0);
                    adrs_set_tree_index(pa[w], offset + j0 + w);
                    adrs_set_tree_height(fa[w], 0);
                    adrs_set_tree_index(fa[w], offset + j0 + w);
                }
                Node sk4[4]{};
                slh_prf_x4(pk_seed, sk_seed, pa, sk4[0].data(), sk4[1].data(), sk4[2].data(), sk4[3].data());
                slh_f_x4(pk_seed, fa, sk4[0].data(), sk4[1].data(), sk4[2].data(), sk4[3].data(),
                         leaf32[q * 4 + 0].data(), leaf32[q * 4 + 1].data(),
                         leaf32[q * 4 + 2].data(), leaf32[q * 4 + 3].data());
                sec::secure_zero(sk4, sizeof(sk4));
            }
        }
        if (has_target) {
            const std::uint32_t sib0 = target ^ 1u;
            if (sib0 >= base_j && sib0 < base_j + 32) {
                std::memcpy(auth_i, leaf32[sib0 - base_j].data(), kN);
            }
        }

        // Height 0 -> 1: 16 nodes (ARM64: 1 x batch 3-way for 15 nodes + 1 x slh_h; else 4 x slh_h_x4)
        Node h1[16];
        const std::uint32_t h1_base = (offset + base_j) >> 1;
        if (fused_done) {
#if defined(__aarch64__)
            fsus_slh_h_batch_x3_arm64(pk_seed, tree_adrs.data(), 1, h1_base, leaf32[0].data(), h1[0].data(), 5);
            Adrs hlast = tree_adrs;
            adrs_set_tree_height(hlast, 1);
            adrs_set_tree_index(hlast, h1_base + 15);
            slh_h(pk_seed, hlast, leaf32[30].data(), leaf32[31].data(), h1[15].data());
#endif
        } else {
            for (std::uint32_t g = 0; g < 16; g += 4) {
                Adrs ha[4] = {tree_adrs, tree_adrs, tree_adrs, tree_adrs};
                for (std::uint32_t w = 0; w < 4; ++w) {
                    adrs_set_tree_height(ha[w], 1);
                    adrs_set_tree_index(ha[w], h1_base + g + w);
                }
                slh_h_x4(pk_seed, ha,
                         leaf32[2 * (g + 0)].data(), leaf32[2 * (g + 1)].data(),
                         leaf32[2 * (g + 2)].data(), leaf32[2 * (g + 3)].data(),
                         leaf32[2 * (g + 0) + 1].data(), leaf32[2 * (g + 1) + 1].data(),
                         leaf32[2 * (g + 2) + 1].data(), leaf32[2 * (g + 3) + 1].data(),
                         h1[g + 0].data(), h1[g + 1].data(), h1[g + 2].data(), h1[g + 3].data());
            }
        }
        if (has_target) {
            const std::uint32_t sib1 = (target >> 1) ^ 1u;
            if (sib1 >= (base_j >> 1) && sib1 < (base_j >> 1) + 16) {
                std::memcpy(auth_i + 1 * kN, h1[sib1 - (base_j >> 1)].data(), kN);
            }
        }

        // Height 1 -> 2: 8 nodes (ARM64: 1 x batch 3-way for 6 nodes + 1 x slh_h_x2; else 2 x slh_h_x4)
        Node h2[8];
        const std::uint32_t h2_base = (offset + base_j) >> 2;
        if (fused_done) {
#if defined(__aarch64__)
            fsus_slh_h_batch_x3_arm64(pk_seed, tree_adrs.data(), 2, h2_base, h1[0].data(), h2[0].data(), 2);
            Adrs a0 = tree_adrs, a1 = tree_adrs;
            adrs_set_tree_height(a0, 2); adrs_set_tree_index(a0, h2_base + 6);
            adrs_set_tree_height(a1, 2); adrs_set_tree_index(a1, h2_base + 7);
            slh_h_x2(pk_seed, a0, a1, h1[12].data(), h1[14].data(), h1[13].data(), h1[15].data(), h2[6].data(), h2[7].data());
#endif
        } else {
            for (std::uint32_t g = 0; g < 8; g += 4) {
                Adrs ha[4] = {tree_adrs, tree_adrs, tree_adrs, tree_adrs};
                for (std::uint32_t w = 0; w < 4; ++w) {
                    adrs_set_tree_height(ha[w], 2);
                    adrs_set_tree_index(ha[w], h2_base + g + w);
                }
                slh_h_x4(pk_seed, ha,
                         h1[2 * (g + 0)].data(), h1[2 * (g + 1)].data(),
                         h1[2 * (g + 2)].data(), h1[2 * (g + 3)].data(),
                         h1[2 * (g + 0) + 1].data(), h1[2 * (g + 1) + 1].data(),
                         h1[2 * (g + 2) + 1].data(), h1[2 * (g + 3) + 1].data(),
                         h2[g + 0].data(), h2[g + 1].data(), h2[g + 2].data(), h2[g + 3].data());
            }
        }
        if (has_target) {
            const std::uint32_t sib2 = (target >> 2) ^ 1u;
            if (sib2 >= (base_j >> 2) && sib2 < (base_j >> 2) + 8) {
                std::memcpy(auth_i + 2 * kN, h2[sib2 - (base_j >> 2)].data(), kN);
            }
        }

        // Height 2 -> 3: 4 nodes via 1 x slh_h_x4
        Node h3[4];
        const std::uint32_t h3_base = (offset + base_j) >> 3;
        {
            Adrs ha[4] = {tree_adrs, tree_adrs, tree_adrs, tree_adrs};
            for (std::uint32_t w = 0; w < 4; ++w) {
                adrs_set_tree_height(ha[w], 3);
                adrs_set_tree_index(ha[w], h3_base + w);
            }
            slh_h_x4(pk_seed, ha,
                     h2[0].data(), h2[2].data(), h2[4].data(), h2[6].data(),
                     h2[1].data(), h2[3].data(), h2[5].data(), h2[7].data(),
                     h3[0].data(), h3[1].data(), h3[2].data(), h3[3].data());
        }
        if (has_target) {
            const std::uint32_t sib3 = (target >> 3) ^ 1u;
            if (sib3 >= (base_j >> 3) && sib3 < (base_j >> 3) + 4) {
                std::memcpy(auth_i + 3 * kN, h3[sib3 - (base_j >> 3)].data(), kN);
            }
        }

        // Height 3 -> 4: 2 nodes via 1 x slh_h_x2, then fold heights 4..11 up to eighth root
        Node h4[2];
        const std::uint32_t h4_base = (offset + base_j) >> 4;
        {
            Adrs a0 = tree_adrs, a1 = tree_adrs;
            adrs_set_tree_height(a0, 4); adrs_set_tree_index(a0, h4_base + 0);
            adrs_set_tree_height(a1, 4); adrs_set_tree_index(a1, h4_base + 1);
            slh_h_x2(pk_seed, a0, a1, h3[0].data(), h3[2].data(), h3[1].data(), h3[3].data(), h4[0].data(), h4[1].data());
        }

        for (std::uint32_t w = 0; w < 2; ++w) {
            std::uint32_t h = 4;
            std::uint32_t nidx = (base_j >> 4) + w;
            Node cur = h4[w];
            if (has_target && nidx == ((target >> 4) ^ 1u)) {
                std::memcpy(auth_i + 4 * kN, cur.data(), kN);
            }
            while (sp > 0 && heights[sp - 1] == h) {
                nidx >>= 1;
                adrs_set_tree_height(tree_adrs, h + 1);
                adrs_set_tree_index(tree_adrs, (offset >> (h + 1)) + nidx);
                Node parent{};
                slh_h(pk_seed, tree_adrs, stack[sp - 1].data(), cur.data(), parent.data());
                cur = parent;
                --sp;
                ++h;
                if (has_target && h < kEighthHeight && nidx == ((target >> h) ^ 1u)) {
                    std::memcpy(auth_i + h * kN, cur.data(), kN);
                }
            }
            stack[sp] = cur;
            heights[sp] = h;
            ++sp;
        }
    }
    out_eighth_root = stack[0];
}

void merge_fors_eighths(
    const std::uint32_t indices[kK],
    const std::array<Node, kK * 8>& eighth_roots,
    const std::uint8_t pk_seed[kN],
    const Adrs& base_adrs,
    std::uint8_t* out_sig,
    std::uint8_t out_pk[kN]) noexcept {
    Adrs tree_adrs = base_adrs;
    adrs_set_type_and_clear(tree_adrs, kAdrsForsTree);
    adrs_set_keypair(tree_adrs, adrs_get_keypair(base_adrs));

    std::array<std::uint8_t, kK * kN> roots{};
    for (std::uint32_t i = 0; i < kK; ++i) {
        const std::uint32_t target = indices[i];
        std::uint8_t* auth_i = out_sig + i * (kA + 1) * kN + kN;
        const Node* e = eighth_roots.data() + i * 8;

        std::memcpy(auth_i + 11 * kN, e[(target >> 11) ^ 1u].data(), kN);

        Node h12[4];
        {
            Adrs ha[4] = {tree_adrs, tree_adrs, tree_adrs, tree_adrs};
            for (std::uint32_t w = 0; w < 4; ++w) {
                adrs_set_tree_height(ha[w], 12);
                adrs_set_tree_index(ha[w], i * 4 + w);
            }
            slh_h_x4(pk_seed, ha,
                     e[0].data(), e[2].data(), e[4].data(), e[6].data(),
                     e[1].data(), e[3].data(), e[5].data(), e[7].data(),
                     h12[0].data(), h12[1].data(), h12[2].data(), h12[3].data());
        }
        std::memcpy(auth_i + 12 * kN, h12[(target >> 12) ^ 1u].data(), kN);

        Node h13[2];
        Adrs a0 = tree_adrs, a1 = tree_adrs;
        adrs_set_tree_height(a0, 13); adrs_set_tree_index(a0, i * 2 + 0);
        adrs_set_tree_height(a1, 13); adrs_set_tree_index(a1, i * 2 + 1);
        slh_h_x2(pk_seed, a0, a1, h12[0].data(), h12[2].data(), h12[1].data(), h12[3].data(), h13[0].data(), h13[1].data());

        std::memcpy(auth_i + 13 * kN, h13[(target >> 13) ^ 1u].data(), kN);

        adrs_set_tree_height(tree_adrs, 14);
        adrs_set_tree_index(tree_adrs, i);
        slh_h(pk_seed, tree_adrs, h13[0].data(), h13[1].data(), roots.data() + i * kN);
    }

    Adrs roots_adrs = base_adrs;
    adrs_set_type_and_clear(roots_adrs, kAdrsForsRoots);
    adrs_set_keypair(roots_adrs, adrs_get_keypair(base_adrs));
    slh_tl(pk_seed, roots_adrs, roots, out_pk);
}

void fors_pk_from_sig(
    const std::uint8_t* sig, const std::uint8_t md[30],
    const std::uint8_t pk_seed[kN], const Adrs& base_adrs,
    std::uint8_t out_pk[kN]) noexcept {
    std::uint32_t indices[kK];
    fors_extract_indices(md, indices);

    std::array<std::uint8_t, kK * kN> roots{};
    constexpr std::uint32_t kLeaves = 1u << kA;

    Adrs tree_adrs = base_adrs;
    adrs_set_type_and_clear(tree_adrs, kAdrsForsTree);
    adrs_set_keypair(tree_adrs, adrs_get_keypair(base_adrs));

    bool used_arm64_fused = false;
#if defined(__aarch64__)
#if !defined(__ARM_FEATURE_SHA3)
    if (slh_arm64_has_sha3())
#endif
    {
        // Fused in-register FORS auth: 8 ASM calls for trees 0..15 (vs 120 separate calls!)
        for (std::uint32_t i = 0; i < 16; i += 2) {
            const std::uint8_t* sig0 = sig + (i + 0) * (kA + 1) * kN;
            const std::uint8_t* sig1 = sig + (i + 1) * (kA + 1) * kN;
            fsus_slh_fors_auth_x2_arm64(
                pk_seed, tree_adrs.data(),
                sig0, sig1,
                sig0 + kN, sig1 + kN,
                (i + 0) * kLeaves + indices[i + 0],
                (i + 1) * kLeaves + indices[i + 1],
                roots.data() + (i + 0) * kN,
                roots.data() + (i + 1) * kN);
        }
        // 17th FORS tree (i = 16): F + in-register 14-step Merkle auth!
        const std::uint32_t i = 16;
        const std::uint8_t* sig_i = sig + i * (kA + 1) * kN;
        const std::uint32_t cur_idx = i * kLeaves + indices[i];
        adrs_set_tree_height(tree_adrs, 0);
        adrs_set_tree_index(tree_adrs, cur_idx);
        slh_f(pk_seed, tree_adrs, sig_i, roots.data() + i * kN);
        fsus_slh_merkle_auth_x1_arm64(pk_seed, tree_adrs.data(), roots.data() + i * kN, sig_i + kN, cur_idx, kA);
        used_arm64_fused = true;
    }
#endif
    if (!used_arm64_fused) {
        // Batch 16 of the 17 FORS trees 4-way (4 groups x 4 trees -> 15 Shake4x per group instead of 60 1-way!)
        for (std::uint32_t base_i = 0; base_i < 16; base_i += 4) {
            std::uint32_t cur_idx[4];
            const std::uint8_t* sig_p[4];
            const std::uint8_t* auth_p[4];
            Adrs fa[4] = {tree_adrs, tree_adrs, tree_adrs, tree_adrs};
            for (std::uint32_t w = 0; w < 4; ++w) {
                const std::uint32_t i = base_i + w;
                sig_p[w] = sig + i * (kA + 1) * kN;
                auth_p[w] = sig_p[w] + kN;
                cur_idx[w] = i * kLeaves + indices[i];
                adrs_set_tree_height(fa[w], 0);
                adrs_set_tree_index(fa[w], cur_idx[w]);
            }
            Node cur[4]{};
            slh_f_x4(pk_seed, fa, sig_p[0], sig_p[1], sig_p[2], sig_p[3],
                     cur[0].data(), cur[1].data(), cur[2].data(), cur[3].data());

            for (std::uint32_t h = 0; h < kA; ++h) {
                const std::uint8_t* lhs[4];
                const std::uint8_t* rhs[4];
                for (std::uint32_t w = 0; w < 4; ++w) {
                    const bool is_right = (cur_idx[w] & 1u) != 0;
                    cur_idx[w] >>= 1;
                    adrs_set_tree_height(fa[w], h + 1);
                    adrs_set_tree_index(fa[w], cur_idx[w]);
                    lhs[w] = is_right ? (auth_p[w] + h * kN) : cur[w].data();
                    rhs[w] = is_right ? cur[w].data() : (auth_p[w] + h * kN);
                }
                Node parent[4]{};
                slh_h_x4(pk_seed, fa, lhs[0], lhs[1], lhs[2], lhs[3], rhs[0], rhs[1], rhs[2], rhs[3],
                         parent[0].data(), parent[1].data(), parent[2].data(), parent[3].data());
                for (std::uint32_t w = 0; w < 4; ++w) cur[w] = parent[w];
            }
            for (std::uint32_t w = 0; w < 4; ++w) {
                std::memcpy(roots.data() + (base_i + w) * kN, cur[w].data(), kN);
            }
        }

        // 17th FORS tree (i = 16)
        {
            const std::uint32_t i = 16;
            const std::uint8_t* sig_i = sig + i * (kA + 1) * kN;
            const std::uint8_t* auth_i = sig_i + kN;
            std::uint32_t cur_idx = i * kLeaves + indices[i];

            adrs_set_tree_height(tree_adrs, 0);
            adrs_set_tree_index(tree_adrs, cur_idx);
            Node cur{};
            slh_f(pk_seed, tree_adrs, sig_i, cur.data());

            for (std::uint32_t h = 0; h < kA; ++h) {
                const bool is_right = (cur_idx & 1u) != 0;
                cur_idx >>= 1;
                adrs_set_tree_height(tree_adrs, h + 1);
                adrs_set_tree_index(tree_adrs, cur_idx);
                Node parent{};
                if (is_right) slh_h(pk_seed, tree_adrs, auth_i + h * kN, cur.data(), parent.data());
                else          slh_h(pk_seed, tree_adrs, cur.data(), auth_i + h * kN, parent.data());
                cur = parent;
            }
            std::memcpy(roots.data() + i * kN, cur.data(), kN);
        }
    }

    Adrs roots_adrs = base_adrs;
    adrs_set_type_and_clear(roots_adrs, kAdrsForsRoots);
    adrs_set_keypair(roots_adrs, adrs_get_keypair(base_adrs));
    slh_tl(pk_seed, roots_adrs, roots, out_pk);
}

void slh_h_msg(
    const std::uint8_t R[kN], const std::uint8_t pk_seed[kN], const std::uint8_t pk_root[kN],
    std::span<const std::uint8_t> msg, std::span<const std::uint8_t> ctx, bool external_domain_sep,
    std::uint8_t out[kM]) noexcept {
    KeccakSponge sp(136, 0x1Fu);
    sp.absorb(std::span<const std::uint8_t>(R, kN));
    sp.absorb(std::span<const std::uint8_t>(pk_seed, kN));
    sp.absorb(std::span<const std::uint8_t>(pk_root, kN));
    if (external_domain_sep) {
        const std::array<std::uint8_t, 2> dom = {0x00u, static_cast<std::uint8_t>(ctx.size())};
        sp.absorb(dom);
        if (!ctx.empty()) sp.absorb(ctx);
    }
    if (!msg.empty()) sp.absorb(msg);
    sp.squeeze(std::span<std::uint8_t>(out, kM));
}

void slh_prf_msg(
    const std::uint8_t sk_prf[kN], const std::uint8_t opt_rand[kN],
    std::span<const std::uint8_t> msg, std::span<const std::uint8_t> ctx, bool external_domain_sep,
    std::uint8_t out_R[kN]) noexcept {
    KeccakSponge sp(136, 0x1Fu);
    sp.absorb(std::span<const std::uint8_t>(sk_prf, kN));
    sp.absorb(std::span<const std::uint8_t>(opt_rand, kN));
    if (external_domain_sep) {
        const std::array<std::uint8_t, 2> dom = {0x00u, static_cast<std::uint8_t>(ctx.size())};
        sp.absorb(dom);
        if (!ctx.empty()) sp.absorb(ctx);
    }
    if (!msg.empty()) sp.absorb(msg);
    sp.squeeze(std::span<std::uint8_t>(out_R, kN));
}

inline void parse_digest_indices(const std::uint8_t digest[kM], std::uint64_t& idx_tree, std::uint32_t& idx_leaf) noexcept {
    // bytes [30..36] (7 bytes = 56 bits) -> lower 54 bits (h - h' = 54)
    std::uint64_t t = 0;
    for (int i = 0; i < 7; ++i) t = (t << 8) | digest[30 + i];
    idx_tree = t & ((1ULL << (kH - kHp)) - 1ULL);
    // bytes [37..38] (2 bytes = 16 bits) -> lower 9 bits (h' = 9)
    const std::uint32_t l = (static_cast<std::uint32_t>(digest[37]) << 8) | digest[38];
    idx_leaf = l & ((1u << kHp) - 1u);
}

} // namespace

SlhDsa192sKeyPair slh_dsa_shake_192s_keygen_internal(
    std::span<const std::uint8_t, 24> sk_seed,
    std::span<const std::uint8_t, 24> sk_prf,
    std::span<const std::uint8_t, 24> pk_seed) noexcept {
    SlhDsa192sKeyPair kp{};
    std::memcpy(kp.sk.data() + 0 * kN, sk_seed.data(), kN);
    std::memcpy(kp.sk.data() + 1 * kN, sk_prf.data(), kN);
    std::memcpy(kp.sk.data() + 2 * kN, pk_seed.data(), kN);
    std::memcpy(kp.pk.data() + 0 * kN, pk_seed.data(), kN);

    // Top layer (layer = d - 1 = 6, tree = 0) XMSS root -> pk.root
    xmss_treehash(sk_seed.data(), pk_seed.data(), static_cast<std::uint32_t>(kD - 1), 0, std::nullopt,
                  kp.pk.data() + kN, nullptr);
    std::memcpy(kp.sk.data() + 3 * kN, kp.pk.data() + kN, kN);
    return kp;
}

SlhDsa192sKeyPair slh_dsa_shake_192s_keygen() {
    sec::SecretBytes<24> sk_seed{}, sk_prf{};
    std::array<std::uint8_t, 24> pk_seed{};
    drbg::fill_random(sk_seed.span());
    drbg::fill_random(sk_prf.span());
    drbg::fill_random(pk_seed);
    return slh_dsa_shake_192s_keygen_internal(sk_seed.cspan(), sk_prf.cspan(), pk_seed);
}

bool slh_dsa_shake_192s_sign_internal(
    std::span<const std::uint8_t, kSlhDsa192sSkBytes> sk,
    std::span<const std::uint8_t> msg,
    std::span<const std::uint8_t> ctx,
    std::span<const std::uint8_t, 24> opt_rand,
    std::span<std::uint8_t, kSlhDsa192sSigBytes> out_sig,
    bool external_domain_sep) noexcept {
    if (ctx.size() > 255) return false;
    const std::uint8_t* sk_seed = sk.data() + 0 * kN;
    const std::uint8_t* sk_prf  = sk.data() + 1 * kN;
    const std::uint8_t* pk_seed = sk.data() + 2 * kN;
    const std::uint8_t* pk_root = sk.data() + 3 * kN;

    // 1. Randomizer R (24 B) -> out_sig[0..23]
    slh_prf_msg(sk_prf, opt_rand.data(), msg, ctx, external_domain_sep, out_sig.data());

    // 2. Message digest (39 B) -> md[0..29], idx_tree (54 bits), idx_leaf (9 bits)
    std::uint8_t digest[kM]{};
    slh_h_msg(out_sig.data(), pk_seed, pk_root, msg, ctx, external_domain_sep, digest);
    std::uint64_t idx_tree = 0;
    std::uint32_t idx_leaf = 0;
    parse_digest_indices(digest, idx_tree, idx_leaf);

    // 3. Precompute all FORS & 7-layer Hypertree coordinates up front!
    //    All 68 FORS quarter-subtrees and all active XMSS 32-leaf subtrees are completely
    //    independent and run in ONE unified work-stealing batch (1 barrier vs 8 sequential barriers!).
    std::uint32_t fors_indices[kK];
    fors_extract_indices(digest, fors_indices);

    Adrs fors_adrs{};
    adrs_set_layer(fors_adrs, 0);
    adrs_set_tree(fors_adrs, idx_tree);
    adrs_set_type_and_clear(fors_adrs, kAdrsForsTree);
    adrs_set_keypair(fors_adrs, idx_leaf);

    std::array<std::uint64_t, kD> layer_trees{};
    std::array<std::uint32_t, kD> layer_leaves{};
    {
        std::uint64_t t = idx_tree;
        std::uint32_t l = idx_leaf;
        for (std::uint32_t layer = 0; layer < kD; ++layer) {
            layer_trees[layer] = t;
            layer_leaves[layer] = l;
            l = static_cast<std::uint32_t>(t & ((1ULL << kHp) - 1ULL));
            t >>= kHp;
        }
    }

    const auto key_digest = SlhLayer6Cache::compute_key_digest(sk_seed, pk_seed);
    auto cached_l6 = shared_slh_l6_pool().find(key_digest);
    const bool l6_cache_hit = static_cast<bool>(cached_l6);
    const std::uint32_t active_xmss_layers = l6_cache_hit ? static_cast<std::uint32_t>(kD - 1) : static_cast<std::uint32_t>(kD);
    std::shared_ptr<SlhLayer6Cache> new_l6_cache;
    SlhLayer6Cache* fill_l6 = nullptr;
    if (!l6_cache_hit) {
        new_l6_cache = std::make_shared<SlhLayer6Cache>();
        new_l6_cache->key_digest = key_digest;
        fill_l6 = new_l6_cache.get();
    }

    constexpr std::size_t kSubtreesPerLayer = 32; // 16 leaves each (~13,231 perms)
    constexpr std::size_t kForsTasks = kK * 8;    // 136 eighths of 2,048 leaves (~6,143 perms)
    const std::size_t xmss_tasks = static_cast<std::size_t>(active_xmss_layers) * kSubtreesPerLayer;
    const std::size_t total_tasks = xmss_tasks + kForsTasks;

    std::array<Node, kForsTasks> fors_eighth_roots{};
    std::array<std::array<Node, kSubtreesPerLayer>, kD> xmss_subroots{};
    constexpr std::size_t kHypertreeBase = kN + kK * (kA + 1) * kN;

    // True LPT (Longest Processing Time first) scheduling: run heavier XMSS 16-leaf subtrees first
    // (0..xmss_tasks-1, ~13,231 perms each) and lighter FORS 2,048-leaf eighths at the tail
    // (xmss_tasks..total_tasks-1, ~6,143 perms each) with chunk=1 work stealing!
    sys::run_heavy_cpu_batch(total_tasks, 0, [&](std::size_t task_id) noexcept {
        if (task_id < xmss_tasks) {
            const std::uint32_t layer = static_cast<std::uint32_t>(task_id / kSubtreesPerLayer);
            const std::uint32_t s = static_cast<std::uint32_t>(task_id % kSubtreesPerLayer);
            std::uint8_t* auth_path = out_sig.data() + kHypertreeBase + layer * (kLen + kHp) * kN + kLen * kN;
            SlhLayer6Cache* l6_ptr = (layer == static_cast<std::uint32_t>(kD - 1)) ? fill_l6 : nullptr;
            compute_xmss_subtree_16(
                sk_seed, pk_seed, layer, layer_trees[layer], s,
                layer_leaves[layer], xmss_subroots[layer][s], auth_path, l6_ptr);
        } else {
            const std::size_t fid = task_id - xmss_tasks;
            const std::uint32_t tree_i = static_cast<std::uint32_t>(fid / 8);
            const std::uint32_t e_idx = static_cast<std::uint32_t>(fid % 8);
            compute_fors_eighth_2048(
                tree_i, e_idx, fors_indices[tree_i],
                sk_seed, pk_seed, fors_adrs,
                out_sig.data() + kN, fors_eighth_roots[fid]);
        }
    });

    // 4. Merge 136 FORS eighth roots -> FORS public key (cur_msg)
    Node cur_msg{};
    merge_fors_eighths(fors_indices, fors_eighth_roots, pk_seed, fors_adrs, out_sig.data() + kN, cur_msg.data());

    // 5. Chain the 7 tiny WOTS+ signatures + XMSS subroot merges (all heavy leaves already computed!)
    std::size_t sig_off = kHypertreeBase;
    for (std::uint32_t layer = 0; layer < kD; ++layer) {
        Adrs layer_adrs{};
        adrs_set_layer(layer_adrs, layer);
        adrs_set_tree(layer_adrs, layer_trees[layer]);
        adrs_set_type_and_clear(layer_adrs, kAdrsWotsHash);
        adrs_set_keypair(layer_adrs, layer_leaves[layer]);

        std::uint8_t* wots_sig = out_sig.data() + sig_off;
        std::uint8_t* auth_path = wots_sig + kLen * kN;
        wots_sign(cur_msg.data(), sk_seed, pk_seed, layer_adrs, wots_sig);

        Node root{};
        if (layer == static_cast<std::uint32_t>(kD - 1) && l6_cache_hit) {
            cached_l6->extract(layer_leaves[layer], root.data(), auth_path);
        } else {
            SlhLayer6Cache* l6_ptr = (layer == static_cast<std::uint32_t>(kD - 1)) ? fill_l6 : nullptr;
            merge_xmss_subroots_32(
                pk_seed, layer, layer_trees[layer], xmss_subroots[layer],
                layer_leaves[layer], root.data(), auth_path, l6_ptr);
            if (new_l6_cache && l6_ptr) {
                new_l6_cache->valid = true;
                shared_slh_l6_pool().publish(std::move(new_l6_cache));
            }
        }
        cur_msg = root;
        sig_off += (kLen + kHp) * kN;
    }
    return true;
}

std::vector<std::uint8_t> slh_dsa_shake_192s_sign(
    std::span<const std::uint8_t, kSlhDsa192sSkBytes> sk,
    std::span<const std::uint8_t> msg,
    std::span<const std::uint8_t> ctx,
    bool verify_after_sign) {
    sec::SecretBytes<24> opt_rand{};
    drbg::fill_random(opt_rand.span());
    std::vector<std::uint8_t> sig(kSlhDsa192sSigBytes);
    if (!slh_dsa_shake_192s_sign_internal(
            sk, msg, ctx, opt_rand.cspan(),
            std::span<std::uint8_t, kSlhDsa192sSigBytes>(sig.data(), sig.size()), true)) {
        throw std::runtime_error("SLH-DSA-SHAKE-192s signing failed.");
    }
    if (verify_after_sign) {
        std::array<std::uint8_t, kSlhDsa192sPkBytes> pk{};
        std::memcpy(pk.data(), sk.data() + 2 * kN, kSlhDsa192sPkBytes);
        if (!slh_dsa_shake_192s_verify(
                pk, msg, std::span<const std::uint8_t, kSlhDsa192sSigBytes>(sig.data(), sig.size()), ctx, true)) {
            sec::secure_zero(sig);
            throw std::runtime_error("SLH-DSA-SHAKE-192s verify-after-sign fault check failed!");
        }
    }
    return sig;
}

bool slh_dsa_shake_192s_verify(
    std::span<const std::uint8_t, kSlhDsa192sPkBytes> pk,
    std::span<const std::uint8_t> msg,
    std::span<const std::uint8_t, kSlhDsa192sSigBytes> sig,
    std::span<const std::uint8_t> ctx,
    bool external_domain_sep) noexcept {
    if (ctx.size() > 255) return false;
    const std::uint8_t* pk_seed = pk.data();
    const std::uint8_t* pk_root = pk.data() + kN;

    std::uint8_t digest[kM]{};
    slh_h_msg(sig.data(), pk_seed, pk_root, msg, ctx, external_domain_sep, digest);
    std::uint64_t idx_tree = 0;
    std::uint32_t idx_leaf = 0;
    parse_digest_indices(digest, idx_tree, idx_leaf);

    Adrs adrs{};
    adrs_set_layer(adrs, 0);
    adrs_set_tree(adrs, idx_tree);
    adrs_set_type_and_clear(adrs, kAdrsForsTree);
    adrs_set_keypair(adrs, idx_leaf);

    Node cur_node{};
    fors_pk_from_sig(sig.data() + kN, digest, pk_seed, adrs, cur_node.data());

    std::size_t sig_off = kN + kK * (kA + 1) * kN;
    for (std::uint32_t layer = 0; layer < kD; ++layer) {
        const std::uint8_t* wots_sig = sig.data() + sig_off;
        const std::uint8_t* auth_path = wots_sig + kLen * kN;

        Adrs wots_adrs{};
        adrs_set_layer(wots_adrs, layer);
        adrs_set_tree(wots_adrs, idx_tree);
        adrs_set_type_and_clear(wots_adrs, kAdrsWotsHash);
        adrs_set_keypair(wots_adrs, idx_leaf);

        Node wots_pk{};
        wots_pk_from_sig(wots_sig, cur_node.data(), pk_seed, wots_adrs, wots_pk.data());

        Adrs tree_adrs{};
        adrs_set_layer(tree_adrs, layer);
        adrs_set_tree(tree_adrs, idx_tree);
        adrs_set_type_and_clear(tree_adrs, kAdrsTree);

        Node root{};
        compute_merkle_root_from_auth(pk_seed, tree_adrs, wots_pk.data(), idx_leaf, auth_path, static_cast<std::uint32_t>(kHp), root.data());
        cur_node = root;

        sig_off += (kLen + kHp) * kN;
        idx_leaf = static_cast<std::uint32_t>(idx_tree & ((1ULL << kHp) - 1ULL));
        idx_tree >>= kHp;
    }

    return sec::ct_equal(cur_node, std::span<const std::uint8_t>(pk_root, kN));
}

} // namespace fsus::pqc
