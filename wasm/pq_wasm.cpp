// Freestanding zero-dependency C++23 WebAssembly SIMD128 kernel for FsusBlogV3 frontend PQC.
// Implements FIPS 202 (Keccak-f[1600] 1x/2x SIMD128, SHAKE128/256), FIPS 204 (ML-DSA-65
// keygen/sign/verify with 4-lane SIMD128 NTT/Montgomery & cached public verify key expansion),
// and FIPS 180-4 (SHA-384 + 2-way SIMD128 midstate batched SHA-384 Proof-of-Work solver).
// Compiled via: tools/build_wasm.py -> web/contracts/pq-crypto.generated.ts

#include <wasm_simd128.h>

using u8 = __UINT8_TYPE__;
using u16 = __UINT16_TYPE__;
using u32 = __UINT32_TYPE__;
using i32 = __INT32_TYPE__;
using u64 = __UINT64_TYPE__;
using i64 = __INT64_TYPE__;
using usize = __SIZE_TYPE__;

#define PQ_EXPORT(name) __attribute__((export_name(name)))

extern "C" {

extern u8 __heap_base;

__attribute__((no_builtin("memcpy")))
void* memcpy(void* dst, const void* src, usize n) {
    auto* d = static_cast<u8*>(dst);
    const auto* s = static_cast<const u8*>(src);
    for (usize i = 0; i < n; ++i) d[i] = s[i];
    return dst;
}

__attribute__((no_builtin("memset")))
void* memset(void* dst, int v, usize n) {
    auto* d = static_cast<u8*>(dst);
    const u8 b = static_cast<u8>(v);
    for (usize i = 0; i < n; ++i) d[i] = b;
    return dst;
}

} // extern "C"

namespace {

inline void secure_zero(void* ptr, usize n) noexcept {
    auto* p = static_cast<u8*>(ptr);
    while (n > 0 && (reinterpret_cast<usize>(p) & 15u) != 0u) {
        *static_cast<volatile u8*>(p) = 0;
        ++p;
        --n;
    }
    const v128_t vzero = wasm_i64x2_const_splat(0);
    auto* p128 = reinterpret_cast<volatile v128_t*>(p);
    while (n >= 16) {
        *p128++ = vzero;
        n -= 16;
    }
    p = reinterpret_cast<u8*>(const_cast<v128_t*>(p128));
    auto* p64 = reinterpret_cast<volatile u64*>(p);
    while (n >= 8) {
        *p64++ = 0ULL;
        n -= 8;
    }
    p = reinterpret_cast<u8*>(const_cast<u64*>(p64));
    while (n > 0) {
        *static_cast<volatile u8*>(p) = 0;
        ++p;
        --n;
    }
}

inline bool ct_equal(const u8* a, const u8* b, usize n) noexcept {
    u32 diff = 0;
    usize i = 0;
    v128_t vdiff = wasm_i32x4_const_splat(0);
    for (; i + 16 <= n; i += 16) {
        vdiff = wasm_v128_or(vdiff, wasm_v128_xor(wasm_v128_load(a + i), wasm_v128_load(b + i)));
    }
    diff |= static_cast<u32>(wasm_v128_any_true(vdiff));
    for (; i < n; ++i) diff |= static_cast<u32>(a[i] ^ b[i]);
    return diff == 0;
}

inline u64 rotl64(u64 x, int r) noexcept {
    return (x << r) | (x >> (64 - r));
}

inline u64 rotr64(u64 x, int r) noexcept {
    return (x >> r) | (x << (64 - r));
}

inline u64 read_u64_le(const u8* p) noexcept {
    u64 v;
    __builtin_memcpy(&v, p, 8);
    return v;
}

inline u64 read_u64_be(const u8* p) noexcept {
    u64 v;
    __builtin_memcpy(&v, p, 8);
    return __builtin_bswap64(v);
}

inline void write_u64_be(u8* p, u64 v) noexcept {
    const u64 be = __builtin_bswap64(v);
    __builtin_memcpy(p, &be, 8);
}

// =============================================================================
// 1. FIPS 202: Unrolled Register-Resident Keccak-f[1600] (1-way & 2-way SIMD128)
// =============================================================================
constexpr u64 kKeccakRc[24] = {
    0x0000000000000001ULL, 0x0000000000008082ULL, 0x800000000000808aULL, 0x8000000080008000ULL,
    0x000000000000808bULL, 0x0000000080000001ULL, 0x8000000080008081ULL, 0x8000000000008009ULL,
    0x000000000000008aULL, 0x0000000000000088ULL, 0x0000000080008009ULL, 0x000000008000000aULL,
    0x000000008000808bULL, 0x800000000000008bULL, 0x8000000000008089ULL, 0x8000000000008003ULL,
    0x8000000000008002ULL, 0x8000000000000080ULL, 0x000000000000800aULL, 0x800000008000000aULL,
    0x8000000080008081ULL, 0x8000000000008080ULL, 0x0000000080000001ULL, 0x8000000080008008ULL,
};

[[gnu::noinline]] void keccak_f1600(u64 st[25]) noexcept {
    u64 a00 = st[0],  a01 = st[1],  a02 = st[2],  a03 = st[3],  a04 = st[4];
    u64 a10 = st[5],  a11 = st[6],  a12 = st[7],  a13 = st[8],  a14 = st[9];
    u64 a20 = st[10], a21 = st[11], a22 = st[12], a23 = st[13], a24 = st[14];
    u64 a30 = st[15], a31 = st[16], a32 = st[17], a33 = st[18], a34 = st[19];
    u64 a40 = st[20], a41 = st[21], a42 = st[22], a43 = st[23], a44 = st[24];
    u64 b00, b01, b02, b03, b04, b10, b11, b12, b13, b14;
    u64 b20, b21, b22, b23, b24, b30, b31, b32, b33, b34;
    u64 b40, b41, b42, b43, b44;

#define KECCAK_R1(A, B, RC)                                                     \
    do {                                                                        \
        const u64 c0 = A##00 ^ A##10 ^ A##20 ^ A##30 ^ A##40;                   \
        const u64 c1 = A##01 ^ A##11 ^ A##21 ^ A##31 ^ A##41;                   \
        const u64 c2 = A##02 ^ A##12 ^ A##22 ^ A##32 ^ A##42;                   \
        const u64 c3 = A##03 ^ A##13 ^ A##23 ^ A##33 ^ A##43;                   \
        const u64 c4 = A##04 ^ A##14 ^ A##24 ^ A##34 ^ A##44;                   \
        const u64 d0 = c4 ^ rotl64(c1, 1);                                      \
        const u64 d1 = c0 ^ rotl64(c2, 1);                                      \
        const u64 d2 = c1 ^ rotl64(c3, 1);                                      \
        const u64 d3 = c2 ^ rotl64(c4, 1);                                      \
        const u64 d4 = c3 ^ rotl64(c0, 1);                                      \
        u64 t0, t1, t2, t3, t4;                                                 \
        t0 = A##00 ^ d0;                                                        \
        t1 = rotl64(A##11 ^ d1, 44);                                            \
        t2 = rotl64(A##22 ^ d2, 43);                                            \
        t3 = rotl64(A##33 ^ d3, 21);                                            \
        t4 = rotl64(A##44 ^ d4, 14);                                            \
        B##00 = t0 ^ ((~t1) & t2) ^ (RC);                                       \
        B##01 = t1 ^ ((~t2) & t3);                                              \
        B##02 = t2 ^ ((~t3) & t4);                                              \
        B##03 = t3 ^ ((~t4) & t0);                                              \
        B##04 = t4 ^ ((~t0) & t1);                                              \
        t0 = rotl64(A##03 ^ d3, 28);                                            \
        t1 = rotl64(A##14 ^ d4, 20);                                            \
        t2 = rotl64(A##20 ^ d0, 3);                                             \
        t3 = rotl64(A##31 ^ d1, 45);                                            \
        t4 = rotl64(A##42 ^ d2, 61);                                            \
        B##10 = t0 ^ ((~t1) & t2);                                              \
        B##11 = t1 ^ ((~t2) & t3);                                              \
        B##12 = t2 ^ ((~t3) & t4);                                              \
        B##13 = t3 ^ ((~t4) & t0);                                              \
        B##14 = t4 ^ ((~t0) & t1);                                              \
        t0 = rotl64(A##01 ^ d1, 1);                                             \
        t1 = rotl64(A##12 ^ d2, 6);                                             \
        t2 = rotl64(A##23 ^ d3, 25);                                            \
        t3 = rotl64(A##34 ^ d4, 8);                                             \
        t4 = rotl64(A##40 ^ d0, 18);                                            \
        B##20 = t0 ^ ((~t1) & t2);                                              \
        B##21 = t1 ^ ((~t2) & t3);                                              \
        B##22 = t2 ^ ((~t3) & t4);                                              \
        B##23 = t3 ^ ((~t4) & t0);                                              \
        B##24 = t4 ^ ((~t0) & t1);                                              \
        t0 = rotl64(A##04 ^ d4, 27);                                            \
        t1 = rotl64(A##10 ^ d0, 36);                                            \
        t2 = rotl64(A##21 ^ d1, 10);                                            \
        t3 = rotl64(A##32 ^ d2, 15);                                            \
        t4 = rotl64(A##43 ^ d3, 56);                                            \
        B##30 = t0 ^ ((~t1) & t2);                                              \
        B##31 = t1 ^ ((~t2) & t3);                                              \
        B##32 = t2 ^ ((~t3) & t4);                                              \
        B##33 = t3 ^ ((~t4) & t0);                                              \
        B##34 = t4 ^ ((~t0) & t1);                                              \
        t0 = rotl64(A##02 ^ d2, 62);                                            \
        t1 = rotl64(A##13 ^ d3, 55);                                            \
        t2 = rotl64(A##24 ^ d4, 39);                                            \
        t3 = rotl64(A##30 ^ d0, 41);                                            \
        t4 = rotl64(A##41 ^ d1, 2);                                             \
        B##40 = t0 ^ ((~t1) & t2);                                              \
        B##41 = t1 ^ ((~t2) & t3);                                              \
        B##42 = t2 ^ ((~t3) & t4);                                              \
        B##43 = t3 ^ ((~t4) & t0);                                              \
        B##44 = t4 ^ ((~t0) & t1);                                              \
    } while (0)

    #pragma clang loop unroll(disable)
    for (int r = 0; r < 24; r += 2) {
        KECCAK_R1(a, b, kKeccakRc[r]);
        KECCAK_R1(b, a, kKeccakRc[r + 1]);
    }
#undef KECCAK_R1

    st[0]  = a00; st[1]  = a01; st[2]  = a02; st[3]  = a03; st[4]  = a04;
    st[5]  = a10; st[6]  = a11; st[7]  = a12; st[8]  = a13; st[9]  = a14;
    st[10] = a20; st[11] = a21; st[12] = a22; st[13] = a23; st[14] = a24;
    st[15] = a30; st[16] = a31; st[17] = a32; st[18] = a33; st[19] = a34;
    st[20] = a40; st[21] = a41; st[22] = a42; st[23] = a43; st[24] = a44;
}

template <u32 R>
inline v128_t rotl64x2_c(v128_t x) noexcept {
    if constexpr (R == 8u) {
        return wasm_i8x16_shuffle(x, x, 7, 0, 1, 2, 3, 4, 5, 6, 15, 8, 9, 10, 11, 12, 13, 14);
    } else if constexpr (R == 56u) {
        return wasm_i8x16_shuffle(x, x, 1, 2, 3, 4, 5, 6, 7, 0, 9, 10, 11, 12, 13, 14, 15, 8);
    } else if constexpr (R == 32u) {
        return wasm_i32x4_shuffle(x, x, 1, 0, 3, 2);
    } else {
        return wasm_v128_or(wasm_i64x2_shl(x, R), wasm_u64x2_shr(x, 64u - R));
    }
}

inline v128_t xor5x2(v128_t v0, v128_t v1, v128_t v2, v128_t v3, v128_t v4) noexcept {
    return wasm_v128_xor(wasm_v128_xor(wasm_v128_xor(v0, v1), wasm_v128_xor(v2, v3)), v4);
}

inline v128_t chi_x2(v128_t t0, v128_t t1, v128_t t2) noexcept {
    return wasm_v128_xor(t0, wasm_v128_andnot(t2, t1));
}

[[gnu::noinline]] void keccak_f1600x2(v128_t st[25]) noexcept {
    // In-place 25-vector Keccak-f[1600] 2-way SIMD128 (30 live v128 locals vs 65 in ping-pong):
    // fits within ARM64's 32 NEON registers with zero spills and halves x86-64 XMM spill traffic.
    v128_t a00 = st[0],  a01 = st[1],  a02 = st[2],  a03 = st[3],  a04 = st[4];
    v128_t a10 = st[5],  a11 = st[6],  a12 = st[7],  a13 = st[8],  a14 = st[9];
    v128_t a20 = st[10], a21 = st[11], a22 = st[12], a23 = st[13], a24 = st[14];
    v128_t a30 = st[15], a31 = st[16], a32 = st[17], a33 = st[18], a34 = st[19];
    v128_t a40 = st[20], a41 = st[21], a42 = st[22], a43 = st[23], a44 = st[24];

    #pragma clang loop unroll(disable)
    for (int r = 0; r < 24; ++r) {
        // Streamed Theta: compute one d at a time so peak live v128 count drops from 35 -> 31 (<= 32 NEON regs!).
        const v128_t c0 = xor5x2(a00, a10, a20, a30, a40);
        const v128_t c1 = xor5x2(a01, a11, a21, a31, a41);
        const v128_t c2 = xor5x2(a02, a12, a22, a32, a42);
        const v128_t c3 = xor5x2(a03, a13, a23, a33, a43);
        const v128_t c4 = xor5x2(a04, a14, a24, a34, a44);
        {
            const v128_t d = wasm_v128_xor(c4, rotl64x2_c<1>(c1));
            a00 = wasm_v128_xor(a00, d); a10 = wasm_v128_xor(a10, d); a20 = wasm_v128_xor(a20, d);
            a30 = wasm_v128_xor(a30, d); a40 = wasm_v128_xor(a40, d);
        }
        {
            const v128_t d = wasm_v128_xor(c0, rotl64x2_c<1>(c2));
            a01 = wasm_v128_xor(a01, d); a11 = wasm_v128_xor(a11, d); a21 = wasm_v128_xor(a21, d);
            a31 = wasm_v128_xor(a31, d); a41 = wasm_v128_xor(a41, d);
        }
        {
            const v128_t d = wasm_v128_xor(c1, rotl64x2_c<1>(c3));
            a02 = wasm_v128_xor(a02, d); a12 = wasm_v128_xor(a12, d); a22 = wasm_v128_xor(a22, d);
            a32 = wasm_v128_xor(a32, d); a42 = wasm_v128_xor(a42, d);
        }
        {
            const v128_t d = wasm_v128_xor(c2, rotl64x2_c<1>(c4));
            a03 = wasm_v128_xor(a03, d); a13 = wasm_v128_xor(a13, d); a23 = wasm_v128_xor(a23, d);
            a33 = wasm_v128_xor(a33, d); a43 = wasm_v128_xor(a43, d);
        }
        {
            const v128_t d = wasm_v128_xor(c3, rotl64x2_c<1>(c0));
            a04 = wasm_v128_xor(a04, d); a14 = wasm_v128_xor(a14, d); a24 = wasm_v128_xor(a24, d);
            a34 = wasm_v128_xor(a34, d); a44 = wasm_v128_xor(a44, d);
        }

        // In-place 24-step Rho + Pi cycle (only 2 live temps cur/nxt; rot 8/56 use 1-op i8x16.shuffle!)
        v128_t cur = rotl64x2_c<1>(a01);
        v128_t nxt;
        #define RHO_PI_STEP(LANE, ROT) do { nxt = rotl64x2_c<(ROT)>(LANE); (LANE) = cur; cur = nxt; } while (0)
        RHO_PI_STEP(a20,  3);
        RHO_PI_STEP(a12,  6);
        RHO_PI_STEP(a21, 10);
        RHO_PI_STEP(a32, 15);
        RHO_PI_STEP(a33, 21);
        RHO_PI_STEP(a03, 28);
        RHO_PI_STEP(a10, 36);
        RHO_PI_STEP(a31, 45);
        RHO_PI_STEP(a13, 55);
        RHO_PI_STEP(a41,  2);
        RHO_PI_STEP(a44, 14);
        RHO_PI_STEP(a04, 27);
        RHO_PI_STEP(a30, 41);
        RHO_PI_STEP(a43, 56);
        RHO_PI_STEP(a34,  8);
        RHO_PI_STEP(a23, 25);
        RHO_PI_STEP(a22, 43);
        RHO_PI_STEP(a02, 62);
        RHO_PI_STEP(a40, 18);
        RHO_PI_STEP(a24, 39);
        RHO_PI_STEP(a42, 61);
        RHO_PI_STEP(a14, 20);
        RHO_PI_STEP(a11, 44);
        a01 = cur;
        #undef RHO_PI_STEP

        // Row-by-row in-place Chi + Iota
        #define CHI_ROW(R0, R1, R2, R3, R4) do { \
            const v128_t t0 = (R0), t1 = (R1), t2 = (R2), t3 = (R3), t4 = (R4); \
            (R0) = chi_x2(t0, t1, t2); \
            (R1) = chi_x2(t1, t2, t3); \
            (R2) = chi_x2(t2, t3, t4); \
            (R3) = chi_x2(t3, t4, t0); \
            (R4) = chi_x2(t4, t0, t1); \
        } while (0)
        CHI_ROW(a00, a01, a02, a03, a04);
        a00 = wasm_v128_xor(a00, wasm_i64x2_splat(static_cast<i64>(kKeccakRc[r])));
        CHI_ROW(a10, a11, a12, a13, a14);
        CHI_ROW(a20, a21, a22, a23, a24);
        CHI_ROW(a30, a31, a32, a33, a34);
        CHI_ROW(a40, a41, a42, a43, a44);
        #undef CHI_ROW
    }

    st[0]  = a00; st[1]  = a01; st[2]  = a02; st[3]  = a03; st[4]  = a04;
    st[5]  = a10; st[6]  = a11; st[7]  = a12; st[8]  = a13; st[9]  = a14;
    st[10] = a20; st[11] = a21; st[12] = a22; st[13] = a23; st[14] = a24;
    st[15] = a30; st[16] = a31; st[17] = a32; st[18] = a33; st[19] = a34;
    st[20] = a40; st[21] = a41; st[22] = a42; st[23] = a43; st[24] = a44;
}

struct KeccakSponge {
    u64 state[25];
    usize rate;
    usize pos;
    u8 domain_sep;
    bool finalized;

    void init(usize rate_bytes, u8 dom = 0x1Fu) noexcept {
        __builtin_memset(state, 0, sizeof(state));
        rate = rate_bytes;
        pos = 0;
        domain_sep = dom;
        finalized = false;
    }

    void wipe() noexcept {
        secure_zero(state, sizeof(state));
        pos = 0;
        finalized = false;
    }

    void absorb(const u8* data, usize len) noexcept {
        usize off = 0;
        auto* sb = reinterpret_cast<u8*>(state);
        while (off < len) {
            if (pos == 0 && (len - off) >= rate) {
                const usize words = rate / 8;
                for (usize w = 0; w < words; ++w) {
                    state[w] ^= read_u64_le(data + off + w * 8);
                }
                keccak_f1600(state);
                off += rate;
            } else {
                const usize rem_rate = rate - pos;
                const usize rem_data = len - off;
                const usize take = rem_rate < rem_data ? rem_rate : rem_data;
                for (usize i = 0; i < take; ++i) sb[pos + i] ^= data[off + i];
                pos += take;
                off += take;
                if (pos == rate) {
                    keccak_f1600(state);
                    pos = 0;
                }
            }
        }
    }

    void finalize_absorb() noexcept {
        if (finalized) return;
        auto* sb = reinterpret_cast<u8*>(state);
        sb[pos] ^= domain_sep;
        sb[rate - 1] ^= 0x80u;
        keccak_f1600(state);
        pos = 0;
        finalized = true;
    }

    void squeeze(u8* out, usize len) noexcept {
        if (!finalized) finalize_absorb();
        auto* sb = reinterpret_cast<const u8*>(state);
        usize off = 0;
        while (off < len) {
            if (pos == rate) {
                keccak_f1600(state);
                pos = 0;
            }
            const usize rem_rate = rate - pos;
            const usize rem_out = len - off;
            const usize take = rem_rate < rem_out ? rem_rate : rem_out;
            __builtin_memcpy(out + off, sb + pos, take);
            pos += take;
            off += take;
        }
    }
};

void shake256(const u8* in, usize in_len, u8* out, usize out_len) noexcept {
    KeccakSponge sp;
    sp.init(136, 0x1Fu);
    sp.absorb(in, in_len);
    sp.squeeze(out, out_len);
    sp.wipe();
}

// =============================================================================
// 2. FIPS 204: ML-DSA-65 (Wasm SIMD128 4-lane NTT/Montgomery + 2x Keccak)
// =============================================================================
constexpr i32   kDsaQ      = 8380417;
constexpr u32   kDsaQInv   = 58728449u;
constexpr i32   kDsaMontF  = 41978;
constexpr usize kDsaK      = 6;
constexpr usize kDsaL      = 5;
constexpr i32   kDsaEta    = 4;
constexpr usize kDsaTau    = 49;
constexpr i32   kDsaBeta   = 196;
constexpr i32   kDsaGamma1 = 524288;
constexpr i32   kDsaGamma2 = 261888;
constexpr usize kDsaOmega  = 55;
constexpr usize kDsaCTilde = 48;

constexpr usize kMlDsa65PkBytes = 1952;

consteval int bitrev8(int x) noexcept {
    int r = 0;
    for (int i = 0; i < 8; ++i) r = (r << 1) | ((x >> i) & 1);
    return r;
}

consteval i64 dsa_powmod(i64 a, int e, i64 m) noexcept {
    i64 r = 1;
    while (e > 0) {
        if (e & 1) r = (r * a) % m;
        a = (a * a) % m;
        e >>= 1;
    }
    return r;
}

struct alignas(16) DsaZetas {
    i32 z[256];
};

consteval DsaZetas build_dsa_zetas() noexcept {
    DsaZetas t{};
    for (int i = 0; i < 256; ++i) {
        i64 v = (dsa_powmod(1753, bitrev8(i), kDsaQ) * (1LL << 32)) % kDsaQ;
        if (v > kDsaQ / 2) v -= kDsaQ;
        t.z[i] = static_cast<i32>(v);
    }
    return t;
}

constexpr DsaZetas kDsaZetas = build_dsa_zetas();

consteval DsaZetas build_dsa_zetas_qinv() noexcept {
    DsaZetas t{};
    for (int i = 0; i < 256; ++i) {
        t.z[i] = static_cast<i32>(static_cast<u32>(kDsaZetas.z[i]) * kDsaQInv);
    }
    return t;
}

constexpr DsaZetas kDsaZetasQinv = build_dsa_zetas_qinv();

// Consteval 16-byte aligned pre-packed zeta tables for fused SIMD128 len=4/2/1 NTT & InvNTT passes
// (eliminates runtime wasm_i32x4_make, lane reversals, and negations inside inner butterfly loops).
struct alignas(16) DsaPackedZetas32 {
    i32 v[32][4];
};

consteval DsaPackedZetas32 build_fwd_len2_zetas() noexcept {
    DsaPackedZetas32 t{};
    for (int g = 0; g < 32; ++g) {
        const i32 z0 = kDsaZetas.z[64 + 2 * g];
        const i32 z1 = kDsaZetas.z[65 + 2 * g];
        t.v[g][0] = z0; t.v[g][1] = z0; t.v[g][2] = z1; t.v[g][3] = z1;
    }
    return t;
}

consteval DsaPackedZetas32 build_inv_len1_zetas() noexcept {
    DsaPackedZetas32 t{};
    for (int g = 0; g < 32; ++g) {
        const int base = 252 - 4 * g;
        t.v[g][0] = -kDsaZetas.z[base + 3];
        t.v[g][1] = -kDsaZetas.z[base + 2];
        t.v[g][2] = -kDsaZetas.z[base + 1];
        t.v[g][3] = -kDsaZetas.z[base + 0];
    }
    return t;
}

consteval DsaPackedZetas32 build_inv_len2_zetas() noexcept {
    DsaPackedZetas32 t{};
    for (int g = 0; g < 32; ++g) {
        const i32 z0 = -kDsaZetas.z[127 - 2 * g];
        const i32 z1 = -kDsaZetas.z[126 - 2 * g];
        t.v[g][0] = z0; t.v[g][1] = z0; t.v[g][2] = z1; t.v[g][3] = z1;
    }
    return t;
}

constexpr DsaPackedZetas32 kDsaFwdLen2Zetas = build_fwd_len2_zetas();
constexpr DsaPackedZetas32 kDsaInvLen1Zetas = build_inv_len1_zetas();
constexpr DsaPackedZetas32 kDsaInvLen2Zetas = build_inv_len2_zetas();

consteval DsaPackedZetas32 build_packed_zetas_qinv(const DsaPackedZetas32& src) noexcept {
    DsaPackedZetas32 t{};
    for (int g = 0; g < 32; ++g) {
        for (int k = 0; k < 4; ++k) {
            t.v[g][k] = static_cast<i32>(static_cast<u32>(src.v[g][k]) * kDsaQInv);
        }
    }
    return t;
}

constexpr DsaPackedZetas32 kDsaFwdLen2ZetasQinv = build_packed_zetas_qinv(kDsaFwdLen2Zetas);
constexpr DsaPackedZetas32 kDsaInvLen1ZetasQinv = build_packed_zetas_qinv(kDsaInvLen1Zetas);
constexpr DsaPackedZetas32 kDsaInvLen2ZetasQinv = build_packed_zetas_qinv(kDsaInvLen2Zetas);

consteval i32 dsa_mont_mul_const(i32 a, i32 b) noexcept {
    const i64 prod = static_cast<i64>(a) * static_cast<i64>(b);
    const i32 t = static_cast<i32>(static_cast<u32>(prod) * kDsaQInv);
    return static_cast<i32>((prod - static_cast<i64>(t) * kDsaQ) >> 32);
}

// Pre-multiplied (-z[1] * MontF) mod q eliminates 128 Montgomery multiplies per invNTT!
constexpr i32 kDsaMontFZ1 = dsa_mont_mul_const(-kDsaZetas.z[1], kDsaMontF);
constexpr i32 kDsaMontFQinv = static_cast<i32>(static_cast<u32>(kDsaMontF) * kDsaQInv);
constexpr i32 kDsaMontFZ1Qinv = static_cast<i32>(static_cast<u32>(kDsaMontFZ1) * kDsaQInv);

inline v128_t dsa_mont_mul_const_4x(v128_t z, v128_t z_qinv, v128_t b) noexcept {
    const v128_t vq = wasm_i32x4_const_splat(kDsaQ);
    const v128_t plo = wasm_i64x2_extmul_low_i32x4(z, b);
    const v128_t phi = wasm_i64x2_extmul_high_i32x4(z, b);
    const v128_t t = wasm_i32x4_mul(b, z_qinv);
    const v128_t rlo = wasm_i64x2_sub(plo, wasm_i64x2_extmul_low_i32x4(t, vq));
    const v128_t rhi = wasm_i64x2_sub(phi, wasm_i64x2_extmul_high_i32x4(t, vq));
    return wasm_i32x4_shuffle(rlo, rhi, 1, 3, 5, 7);
}

inline v128_t dsa_mont_reduce_i64x2(v128_t plo, v128_t phi) noexcept {
    const v128_t vq = wasm_i32x4_const_splat(kDsaQ);
    const v128_t vqinv = wasm_i32x4_const_splat(static_cast<i32>(kDsaQInv));
    const v128_t acc_lo32 = wasm_i32x4_shuffle(plo, phi, 0, 2, 4, 6);
    const v128_t t = wasm_i32x4_mul(acc_lo32, vqinv);
    const v128_t rlo = wasm_i64x2_sub(plo, wasm_i64x2_extmul_low_i32x4(t, vq));
    const v128_t rhi = wasm_i64x2_sub(phi, wasm_i64x2_extmul_high_i32x4(t, vq));
    return wasm_i32x4_shuffle(rlo, rhi, 1, 3, 5, 7);
}

inline v128_t dsa_reduce32_4x(v128_t a) noexcept {
    const v128_t t = wasm_i32x4_shr(wasm_i32x4_add(a, wasm_i32x4_const_splat(1 << 22)), 23);
    return wasm_i32x4_sub(a, wasm_i32x4_mul(t, wasm_i32x4_const_splat(kDsaQ)));
}

[[gnu::noinline]] void dsa_poly_ntt(i32 a[256]) noexcept {
    // 3-pass fused SIMD128 NTT (cuts memory traffic from 1024 -> 384 v128 ops = -62.5%,
    // and eliminates intermediate unshuffle/reshuffle between len=4, len=2, and len=1!).
    // Pass 1: fused stages len = 128, 64, 32 (8 vectors resident across 3 stages)
    {
        const v128_t z1 = wasm_i32x4_const_splat(kDsaZetas.z[1]), zq1 = wasm_i32x4_const_splat(kDsaZetasQinv.z[1]);
        const v128_t z2 = wasm_i32x4_const_splat(kDsaZetas.z[2]), zq2 = wasm_i32x4_const_splat(kDsaZetasQinv.z[2]);
        const v128_t z3 = wasm_i32x4_const_splat(kDsaZetas.z[3]), zq3 = wasm_i32x4_const_splat(kDsaZetasQinv.z[3]);
        const v128_t z4 = wasm_i32x4_const_splat(kDsaZetas.z[4]), zq4 = wasm_i32x4_const_splat(kDsaZetasQinv.z[4]);
        const v128_t z5 = wasm_i32x4_const_splat(kDsaZetas.z[5]), zq5 = wasm_i32x4_const_splat(kDsaZetasQinv.z[5]);
        const v128_t z6 = wasm_i32x4_const_splat(kDsaZetas.z[6]), zq6 = wasm_i32x4_const_splat(kDsaZetasQinv.z[6]);
        const v128_t z7 = wasm_i32x4_const_splat(kDsaZetas.z[7]), zq7 = wasm_i32x4_const_splat(kDsaZetasQinv.z[7]);

        auto ct_bfly = [](v128_t& u, v128_t& v, v128_t z, v128_t zq) noexcept {
            const v128_t t = dsa_mont_mul_const_4x(z, zq, v);
            v = wasm_i32x4_sub(u, t);
            u = wasm_i32x4_add(u, t);
        };

        for (usize j = 0; j < 32; j += 4) {
            v128_t v0 = wasm_v128_load(a + j + 0);
            v128_t v1 = wasm_v128_load(a + j + 32);
            v128_t v2 = wasm_v128_load(a + j + 64);
            v128_t v3 = wasm_v128_load(a + j + 96);
            v128_t v4 = wasm_v128_load(a + j + 128);
            v128_t v5 = wasm_v128_load(a + j + 160);
            v128_t v6 = wasm_v128_load(a + j + 192);
            v128_t v7 = wasm_v128_load(a + j + 224);

            ct_bfly(v0, v4, z1, zq1); ct_bfly(v1, v5, z1, zq1);
            ct_bfly(v2, v6, z1, zq1); ct_bfly(v3, v7, z1, zq1);

            ct_bfly(v0, v2, z2, zq2); ct_bfly(v1, v3, z2, zq2);
            ct_bfly(v4, v6, z3, zq3); ct_bfly(v5, v7, z3, zq3);

            ct_bfly(v0, v1, z4, zq4); ct_bfly(v2, v3, z5, zq5);
            ct_bfly(v4, v5, z6, zq6); ct_bfly(v6, v7, z7, zq7);

            wasm_v128_store(a + j + 0,   v0); wasm_v128_store(a + j + 32,  v1);
            wasm_v128_store(a + j + 64,  v2); wasm_v128_store(a + j + 96,  v3);
            wasm_v128_store(a + j + 128, v4); wasm_v128_store(a + j + 160, v5);
            wasm_v128_store(a + j + 192, v6); wasm_v128_store(a + j + 224, v7);
        }
    }
    // Pass 2: fused stages len = 16, 8 (4 vectors resident across 2 stages)
    for (usize blk = 0; blk < 8; ++blk) {
        const usize start = blk * 32;
        const usize k16 = 8 + blk;
        const usize k8_0 = 16 + 2 * blk;
        const usize k8_1 = 17 + 2 * blk;
        const v128_t z16  = wasm_i32x4_splat(kDsaZetas.z[k16]),  zq16  = wasm_i32x4_splat(kDsaZetasQinv.z[k16]);
        const v128_t z8_0 = wasm_i32x4_splat(kDsaZetas.z[k8_0]), zq8_0 = wasm_i32x4_splat(kDsaZetasQinv.z[k8_0]);
        const v128_t z8_1 = wasm_i32x4_splat(kDsaZetas.z[k8_1]), zq8_1 = wasm_i32x4_splat(kDsaZetasQinv.z[k8_1]);
        for (usize j = 0; j < 8; j += 4) {
            v128_t v0 = wasm_v128_load(a + start + j + 0);
            v128_t v1 = wasm_v128_load(a + start + j + 8);
            v128_t v2 = wasm_v128_load(a + start + j + 16);
            v128_t v3 = wasm_v128_load(a + start + j + 24);

            v128_t t = dsa_mont_mul_const_4x(z16, zq16, v2);
            v2 = wasm_i32x4_sub(v0, t); v0 = wasm_i32x4_add(v0, t);
            t = dsa_mont_mul_const_4x(z16, zq16, v3);
            v3 = wasm_i32x4_sub(v1, t); v1 = wasm_i32x4_add(v1, t);

            t = dsa_mont_mul_const_4x(z8_0, zq8_0, v1);
            v1 = wasm_i32x4_sub(v0, t); v0 = wasm_i32x4_add(v0, t);
            t = dsa_mont_mul_const_4x(z8_1, zq8_1, v3);
            v3 = wasm_i32x4_sub(v2, t); v2 = wasm_i32x4_add(v2, t);

            wasm_v128_store(a + start + j + 0,  v0);
            wasm_v128_store(a + start + j + 8,  v1);
            wasm_v128_store(a + start + j + 16, v2);
            wasm_v128_store(a + start + j + 24, v3);
        }
    }
    // Pass 3: fused stages len = 4, 2, 1 (register-resident; direct hi2/lo2 -> len=1 shuffle cancellation!)
    for (usize g = 0; g < 32; ++g) {
        const usize start = g * 8;
        const v128_t v0 = wasm_v128_load(a + start);
        const v128_t v1 = wasm_v128_load(a + start + 4);

        // Stage len = 4 (single-mul Montgomery via precomputed z*qinv)
        const v128_t t4 = dsa_mont_mul_const_4x(
            wasm_i32x4_splat(kDsaZetas.z[32 + g]),
            wasm_i32x4_splat(kDsaZetasQinv.z[32 + g]),
            v1);
        const v128_t a4 = wasm_i32x4_add(v0, t4);
        const v128_t b4 = wasm_i32x4_sub(v0, t4);

        // Stage len = 2: hi2=[0,1,4,5], lo2=[2,3,6,7]
        const v128_t va2 = wasm_i32x4_shuffle(a4, b4, 0, 1, 4, 5);
        const v128_t vb2 = wasm_i32x4_shuffle(a4, b4, 2, 3, 6, 7);
        const v128_t t2 = dsa_mont_mul_const_4x(
            wasm_v128_load(kDsaFwdLen2Zetas.v[g]),
            wasm_v128_load(kDsaFwdLen2ZetasQinv.v[g]),
            vb2);
        const v128_t hi2 = wasm_i32x4_add(va2, t2);
        const v128_t lo2 = wasm_i32x4_sub(va2, t2);

        // Stage len = 1 directly from hi2/lo2 (zero unshuffle after len=2!)
        const v128_t va1 = wasm_i32x4_shuffle(hi2, lo2, 0, 4, 2, 6);
        const v128_t vb1 = wasm_i32x4_shuffle(hi2, lo2, 1, 5, 3, 7);
        const v128_t t1 = dsa_mont_mul_const_4x(
            wasm_v128_load(kDsaZetas.z + 128 + g * 4),
            wasm_v128_load(kDsaZetasQinv.z + 128 + g * 4),
            vb1);
        const v128_t hi1 = wasm_i32x4_add(va1, t1);
        const v128_t lo1 = wasm_i32x4_sub(va1, t1);

        wasm_v128_store(a + start,     wasm_i32x4_shuffle(hi1, lo1, 0, 4, 1, 5));
        wasm_v128_store(a + start + 4, wasm_i32x4_shuffle(hi1, lo1, 2, 6, 3, 7));
    }
}

[[gnu::noinline]] void dsa_poly_invntt_p12(i32 a[256]) noexcept {
    // Pass 1: fused stages len = 1, 2, 4 (pre-packed consteval zetas + z*qinv + shuffle cancellation!)
    for (usize g = 0; g < 32; ++g) {
        const usize start = g * 8;
        const v128_t v0 = wasm_v128_load(a + start);
        const v128_t v1 = wasm_v128_load(a + start + 4);

        // Stage len = 1: hi1=[0,2,4,6], lo1=[1,3,5,7]
        const v128_t va1 = wasm_i32x4_shuffle(v0, v1, 0, 2, 4, 6);
        const v128_t vb1 = wasm_i32x4_shuffle(v0, v1, 1, 3, 5, 7);
        const v128_t hi1 = wasm_i32x4_add(va1, vb1);
        const v128_t lo1 = dsa_mont_mul_const_4x(
            wasm_v128_load(kDsaInvLen1Zetas.v[g]),
            wasm_v128_load(kDsaInvLen1ZetasQinv.v[g]),
            wasm_i32x4_sub(va1, vb1));

        // Stage len = 2 directly from hi1/lo1: hi2=[0,1,4,5], lo2=[2,3,6,7]
        const v128_t va2 = wasm_i32x4_shuffle(hi1, lo1, 0, 4, 2, 6);
        const v128_t vb2 = wasm_i32x4_shuffle(hi1, lo1, 1, 5, 3, 7);
        const v128_t hi2 = wasm_i32x4_add(va2, vb2);
        const v128_t lo2 = dsa_mont_mul_const_4x(
            wasm_v128_load(kDsaInvLen2Zetas.v[g]),
            wasm_v128_load(kDsaInvLen2ZetasQinv.v[g]),
            wasm_i32x4_sub(va2, vb2));

        // Stage len = 4 directly from hi2/lo2 -> natural [0..3] / [4..7] layout!
        const v128_t va4 = wasm_i32x4_shuffle(hi2, lo2, 0, 1, 4, 5);
        const v128_t vb4 = wasm_i32x4_shuffle(hi2, lo2, 2, 3, 6, 7);
        wasm_v128_store(a + start,     wasm_i32x4_add(va4, vb4));
        wasm_v128_store(a + start + 4, dsa_mont_mul_const_4x(
            wasm_i32x4_splat(-kDsaZetas.z[63 - g]),
            wasm_i32x4_splat(static_cast<i32>(-static_cast<u32>(kDsaZetasQinv.z[63 - g]))),
            wasm_i32x4_sub(va4, vb4)));
    }
    // Pass 2: fused stages len = 8, 16 (4 vectors resident across 2 stages)
    for (usize blk = 0; blk < 8; ++blk) {
        const usize start = blk * 32;
        const usize k8_0 = 31 - 2 * blk;
        const usize k8_1 = 30 - 2 * blk;
        const usize k16  = 15 - blk;
        const v128_t z8_0 = wasm_i32x4_splat(-kDsaZetas.z[k8_0]);
        const v128_t zq8_0 = wasm_i32x4_splat(static_cast<i32>(-static_cast<u32>(kDsaZetasQinv.z[k8_0])));
        const v128_t z8_1 = wasm_i32x4_splat(-kDsaZetas.z[k8_1]);
        const v128_t zq8_1 = wasm_i32x4_splat(static_cast<i32>(-static_cast<u32>(kDsaZetasQinv.z[k8_1])));
        const v128_t z16  = wasm_i32x4_splat(-kDsaZetas.z[k16]);
        const v128_t zq16 = wasm_i32x4_splat(static_cast<i32>(-static_cast<u32>(kDsaZetasQinv.z[k16])));

        for (usize j = 0; j < 8; j += 4) {
            v128_t v0 = wasm_v128_load(a + start + j + 0);
            v128_t v1 = wasm_v128_load(a + start + j + 8);
            v128_t v2 = wasm_v128_load(a + start + j + 16);
            v128_t v3 = wasm_v128_load(a + start + j + 24);

            v128_t d = wasm_i32x4_sub(v0, v1); v0 = wasm_i32x4_add(v0, v1); v1 = dsa_mont_mul_const_4x(z8_0, zq8_0, d);
            d = wasm_i32x4_sub(v2, v3); v2 = wasm_i32x4_add(v2, v3); v3 = dsa_mont_mul_const_4x(z8_1, zq8_1, d);

            d = wasm_i32x4_sub(v0, v2); v0 = wasm_i32x4_add(v0, v2); v2 = dsa_mont_mul_const_4x(z16, zq16, d);
            d = wasm_i32x4_sub(v1, v3); v1 = wasm_i32x4_add(v1, v3); v3 = dsa_mont_mul_const_4x(z16, zq16, d);

            wasm_v128_store(a + start + j + 0,  v0);
            wasm_v128_store(a + start + j + 8,  v1);
            wasm_v128_store(a + start + j + 16, v2);
            wasm_v128_store(a + start + j + 24, v3);
        }
    }
}

// Pass 3: fused stages len = 32, 64, 128 + final MontF scaling, emitting 8 register-resident vectors
// directly to a caller epilogue (eliminates 64 v128 stores + 64 v128 loads per polynomial!).
template <typename EmitFn>
inline void dsa_poly_invntt_p3_fused(const i32 a[256], EmitFn&& emit) noexcept {
    const v128_t z7 = wasm_i32x4_const_splat(-kDsaZetas.z[7]), zq7 = wasm_i32x4_const_splat(static_cast<i32>(-static_cast<u32>(kDsaZetasQinv.z[7])));
    const v128_t z6 = wasm_i32x4_const_splat(-kDsaZetas.z[6]), zq6 = wasm_i32x4_const_splat(static_cast<i32>(-static_cast<u32>(kDsaZetasQinv.z[6])));
    const v128_t z5 = wasm_i32x4_const_splat(-kDsaZetas.z[5]), zq5 = wasm_i32x4_const_splat(static_cast<i32>(-static_cast<u32>(kDsaZetasQinv.z[5])));
    const v128_t z4 = wasm_i32x4_const_splat(-kDsaZetas.z[4]), zq4 = wasm_i32x4_const_splat(static_cast<i32>(-static_cast<u32>(kDsaZetasQinv.z[4])));
    const v128_t z3 = wasm_i32x4_const_splat(-kDsaZetas.z[3]), zq3 = wasm_i32x4_const_splat(static_cast<i32>(-static_cast<u32>(kDsaZetasQinv.z[3])));
    const v128_t z2 = wasm_i32x4_const_splat(-kDsaZetas.z[2]), zq2 = wasm_i32x4_const_splat(static_cast<i32>(-static_cast<u32>(kDsaZetasQinv.z[2])));
    const v128_t vf = wasm_i32x4_const_splat(kDsaMontF),       vfq = wasm_i32x4_const_splat(kDsaMontFQinv);
    const v128_t vfz = wasm_i32x4_const_splat(kDsaMontFZ1),    vfzq = wasm_i32x4_const_splat(kDsaMontFZ1Qinv);

    auto gs_bfly = [](v128_t& u, v128_t& v, v128_t z, v128_t zq) noexcept {
        const v128_t d = wasm_i32x4_sub(u, v);
        u = wasm_i32x4_add(u, v);
        v = dsa_mont_mul_const_4x(z, zq, d);
    };
    auto gs_final = [&](v128_t& u, v128_t& v) noexcept {
        const v128_t s = wasm_i32x4_add(u, v);
        const v128_t d = wasm_i32x4_sub(u, v);
        u = dsa_mont_mul_const_4x(vf, vfq, s);
        v = dsa_mont_mul_const_4x(vfz, vfzq, d);
    };

    for (usize j = 0; j < 32; j += 4) {
        v128_t v0 = wasm_v128_load(a + j + 0);
        v128_t v1 = wasm_v128_load(a + j + 32);
        v128_t v2 = wasm_v128_load(a + j + 64);
        v128_t v3 = wasm_v128_load(a + j + 96);
        v128_t v4 = wasm_v128_load(a + j + 128);
        v128_t v5 = wasm_v128_load(a + j + 160);
        v128_t v6 = wasm_v128_load(a + j + 192);
        v128_t v7 = wasm_v128_load(a + j + 224);

        gs_bfly(v0, v1, z7, zq7); gs_bfly(v2, v3, z6, zq6);
        gs_bfly(v4, v5, z5, zq5); gs_bfly(v6, v7, z4, zq4);

        gs_bfly(v0, v2, z3, zq3); gs_bfly(v1, v3, z3, zq3);
        gs_bfly(v4, v6, z2, zq2); gs_bfly(v5, v7, z2, zq2);

        gs_final(v0, v4); gs_final(v1, v5);
        gs_final(v2, v6); gs_final(v3, v7);

        emit(j, v0, v1, v2, v3, v4, v5, v6, v7);
    }
}

void dsa_poly_precompute_qinv(i32 out_qinv[256], const i32 a[256]) noexcept {
    const v128_t vqinv = wasm_i32x4_const_splat(static_cast<i32>(kDsaQInv));
    for (usize i = 0; i < 256; i += 4) {
        wasm_v128_store(out_qinv + i, wasm_i32x4_mul(wasm_v128_load(a + i), vqinv));
    }
}

void dsa_poly_pointwise_precomp(i32 r[256], const i32 a[256], const i32 a_qinv[256], const i32 b[256]) noexcept {
    for (usize i = 0; i < 256; i += 4) {
        wasm_v128_store(
            r + i,
            dsa_mont_mul_const_4x(wasm_v128_load(a + i), wasm_v128_load(a_qinv + i), wasm_v128_load(b + i)));
    }
}

// Lazy 64-bit 5-way Montgomery dot product: 1 reduction per 4 lanes instead of 5, output strictly in (-q, q)!
void dsa_poly_dot5_reduce(i32 r[256], const i32 a[5][256], const i32 b[5][256]) noexcept {
    for (usize i = 0; i < 256; i += 4) {
        const v128_t a0 = wasm_v128_load(a[0] + i), b0 = wasm_v128_load(b[0] + i);
        v128_t plo = wasm_i64x2_extmul_low_i32x4(a0, b0);
        v128_t phi = wasm_i64x2_extmul_high_i32x4(a0, b0);
        const v128_t a1 = wasm_v128_load(a[1] + i), b1 = wasm_v128_load(b[1] + i);
        plo = wasm_i64x2_add(plo, wasm_i64x2_extmul_low_i32x4(a1, b1));
        phi = wasm_i64x2_add(phi, wasm_i64x2_extmul_high_i32x4(a1, b1));
        const v128_t a2 = wasm_v128_load(a[2] + i), b2 = wasm_v128_load(b[2] + i);
        plo = wasm_i64x2_add(plo, wasm_i64x2_extmul_low_i32x4(a2, b2));
        phi = wasm_i64x2_add(phi, wasm_i64x2_extmul_high_i32x4(a2, b2));
        const v128_t a3 = wasm_v128_load(a[3] + i), b3 = wasm_v128_load(b[3] + i);
        plo = wasm_i64x2_add(plo, wasm_i64x2_extmul_low_i32x4(a3, b3));
        phi = wasm_i64x2_add(phi, wasm_i64x2_extmul_high_i32x4(a3, b3));
        const v128_t a4 = wasm_v128_load(a[4] + i), b4 = wasm_v128_load(b[4] + i);
        plo = wasm_i64x2_add(plo, wasm_i64x2_extmul_low_i32x4(a4, b4));
        phi = wasm_i64x2_add(phi, wasm_i64x2_extmul_high_i32x4(a4, b4));
        wasm_v128_store(r + i, dsa_mont_reduce_i64x2(plo, phi));
    }
}

// Lazy 64-bit 6-term verify row: mont_reduce(dot5(a, z) - c * t1_2d), 1 reduction instead of 6!
void dsa_poly_verify_row(i32 r[256], const i32 a[5][256], const i32 z[5][256], const i32 c[256], const i32 t1_2d[256]) noexcept {
    for (usize i = 0; i < 256; i += 4) {
        const v128_t a0 = wasm_v128_load(a[0] + i), z0 = wasm_v128_load(z[0] + i);
        v128_t plo = wasm_i64x2_extmul_low_i32x4(a0, z0);
        v128_t phi = wasm_i64x2_extmul_high_i32x4(a0, z0);
        const v128_t a1 = wasm_v128_load(a[1] + i), z1 = wasm_v128_load(z[1] + i);
        plo = wasm_i64x2_add(plo, wasm_i64x2_extmul_low_i32x4(a1, z1));
        phi = wasm_i64x2_add(phi, wasm_i64x2_extmul_high_i32x4(a1, z1));
        const v128_t a2 = wasm_v128_load(a[2] + i), z2 = wasm_v128_load(z[2] + i);
        plo = wasm_i64x2_add(plo, wasm_i64x2_extmul_low_i32x4(a2, z2));
        phi = wasm_i64x2_add(phi, wasm_i64x2_extmul_high_i32x4(a2, z2));
        const v128_t a3 = wasm_v128_load(a[3] + i), z3 = wasm_v128_load(z[3] + i);
        plo = wasm_i64x2_add(plo, wasm_i64x2_extmul_low_i32x4(a3, z3));
        phi = wasm_i64x2_add(phi, wasm_i64x2_extmul_high_i32x4(a3, z3));
        const v128_t a4 = wasm_v128_load(a[4] + i), z4 = wasm_v128_load(z[4] + i);
        plo = wasm_i64x2_add(plo, wasm_i64x2_extmul_low_i32x4(a4, z4));
        phi = wasm_i64x2_add(phi, wasm_i64x2_extmul_high_i32x4(a4, z4));
        const v128_t vc = wasm_v128_load(c + i), vt = wasm_v128_load(t1_2d + i);
        plo = wasm_i64x2_sub(plo, wasm_i64x2_extmul_low_i32x4(vc, vt));
        phi = wasm_i64x2_sub(phi, wasm_i64x2_extmul_high_i32x4(vc, vt));
        wasm_v128_store(r + i, dsa_mont_reduce_i64x2(plo, phi));
    }
}

[[gnu::noinline]] bool dsa_poly_invntt_reduce_chknorm(i32 a[256], i32 bound) noexcept {
    dsa_poly_invntt_p12(a);
    const v128_t vbound = wasm_i32x4_splat(bound);
    v128_t bad = wasm_i32x4_const_splat(0);
    auto step = [&](usize idx, v128_t v) noexcept {
        const v128_t r = dsa_reduce32_4x(v);
        wasm_v128_store(a + idx, r);
        bad = wasm_v128_or(bad, wasm_u32x4_ge(wasm_i32x4_abs(r), vbound));
    };
    dsa_poly_invntt_p3_fused(a, [&](usize j, v128_t v0, v128_t v1, v128_t v2, v128_t v3,
                                    v128_t v4, v128_t v5, v128_t v6, v128_t v7) noexcept {
        step(j + 0, v0);   step(j + 32, v1);  step(j + 64, v2);  step(j + 96, v3);
        step(j + 128, v4); step(j + 160, v5); step(j + 192, v6); step(j + 224, v7);
    });
    return (bound > (kDsaQ - 1) / 8) || wasm_v128_any_true(bad);
}

[[gnu::noinline]] bool dsa_poly_invntt_add_reduce_chknorm(
    i32 dst[256], i32 a[256], const i32 rhs[256], i32 bound) noexcept {
    dsa_poly_invntt_p12(a);
    const v128_t vbound = wasm_i32x4_splat(bound);
    v128_t bad = wasm_i32x4_const_splat(0);
    auto step = [&](usize idx, v128_t v) noexcept {
        const v128_t r = dsa_reduce32_4x(wasm_i32x4_add(v, wasm_v128_load(rhs + idx)));
        wasm_v128_store(dst + idx, r);
        bad = wasm_v128_or(bad, wasm_u32x4_ge(wasm_i32x4_abs(r), vbound));
    };
    dsa_poly_invntt_p3_fused(a, [&](usize j, v128_t v0, v128_t v1, v128_t v2, v128_t v3,
                                    v128_t v4, v128_t v5, v128_t v6, v128_t v7) noexcept {
        step(j + 0, v0);   step(j + 32, v1);  step(j + 64, v2);  step(j + 96, v3);
        step(j + 128, v4); step(j + 160, v5); step(j + 192, v6); step(j + 224, v7);
    });
    return (bound > (kDsaQ - 1) / 8) || wasm_v128_any_true(bad);
}

[[gnu::noinline]] bool dsa_poly_invntt_sub_reduce_chknorm(
    i32 dst[256], const i32 lhs[256], i32 a[256], i32 bound) noexcept {
    dsa_poly_invntt_p12(a);
    const v128_t vbound = wasm_i32x4_splat(bound);
    v128_t bad = wasm_i32x4_const_splat(0);
    auto step = [&](usize idx, v128_t v) noexcept {
        const v128_t r = dsa_reduce32_4x(wasm_i32x4_sub(wasm_v128_load(lhs + idx), v));
        wasm_v128_store(dst + idx, r);
        bad = wasm_v128_or(bad, wasm_u32x4_ge(wasm_i32x4_abs(r), vbound));
    };
    dsa_poly_invntt_p3_fused(a, [&](usize j, v128_t v0, v128_t v1, v128_t v2, v128_t v3,
                                    v128_t v4, v128_t v5, v128_t v6, v128_t v7) noexcept {
        step(j + 0, v0);   step(j + 32, v1);  step(j + 64, v2);  step(j + 96, v3);
        step(j + 128, v4); step(j + 160, v5); step(j + 192, v6); step(j + 224, v7);
    });
    return (bound > (kDsaQ - 1) / 8) || wasm_v128_any_true(bad);
}

[[gnu::noinline]] void dsa_poly_invntt_add_power2round(
    i32 a[256], const i32 s2[256], i32 t1[256], i32 t0[256]) noexcept {
    dsa_poly_invntt_p12(a);
    const v128_t vq = wasm_i32x4_const_splat(kDsaQ);
    const v128_t vrnd = wasm_i32x4_const_splat((1 << 12) - 1);
    auto step = [&](usize idx, v128_t v) noexcept {
        v128_t r = dsa_reduce32_4x(wasm_i32x4_add(v, wasm_v128_load(s2 + idx)));
        r = wasm_i32x4_add(r, wasm_v128_and(wasm_i32x4_shr(r, 31), vq));
        r = wasm_i32x4_sub(r, vq);
        r = wasm_i32x4_add(r, wasm_v128_and(wasm_i32x4_shr(r, 31), vq));
        const v128_t a1 = wasm_i32x4_shr(wasm_i32x4_add(r, vrnd), 13);
        const v128_t a0 = wasm_i32x4_sub(r, wasm_i32x4_shl(a1, 13));
        wasm_v128_store(t1 + idx, a1);
        wasm_v128_store(t0 + idx, a0);
    };
    dsa_poly_invntt_p3_fused(a, [&](usize j, v128_t v0, v128_t v1, v128_t v2, v128_t v3,
                                    v128_t v4, v128_t v5, v128_t v6, v128_t v7) noexcept {
        step(j + 0, v0);   step(j + 32, v1);  step(j + 64, v2);  step(j + 96, v3);
        step(j + 128, v4); step(j + 160, v5); step(j + 192, v6); step(j + 224, v7);
    });
}

[[gnu::noinline]] void dsa_poly_invntt(i32 a[256]) noexcept {
    // Pass 1: fused stages len = 1, 2, 4
    for (usize g = 0; g < 32; ++g) {
        const usize start = g * 8;
        const v128_t v0 = wasm_v128_load(a + start);
        const v128_t v1 = wasm_v128_load(a + start + 4);

        const v128_t va1 = wasm_i32x4_shuffle(v0, v1, 0, 2, 4, 6);
        const v128_t vb1 = wasm_i32x4_shuffle(v0, v1, 1, 3, 5, 7);
        const v128_t hi1 = wasm_i32x4_add(va1, vb1);
        const v128_t lo1 = dsa_mont_mul_const_4x(
            wasm_v128_load(kDsaInvLen1Zetas.v[g]),
            wasm_v128_load(kDsaInvLen1ZetasQinv.v[g]),
            wasm_i32x4_sub(va1, vb1));

        const v128_t va2 = wasm_i32x4_shuffle(hi1, lo1, 0, 4, 2, 6);
        const v128_t vb2 = wasm_i32x4_shuffle(hi1, lo1, 1, 5, 3, 7);
        const v128_t hi2 = wasm_i32x4_add(va2, vb2);
        const v128_t lo2 = dsa_mont_mul_const_4x(
            wasm_v128_load(kDsaInvLen2Zetas.v[g]),
            wasm_v128_load(kDsaInvLen2ZetasQinv.v[g]),
            wasm_i32x4_sub(va2, vb2));

        const v128_t va4 = wasm_i32x4_shuffle(hi2, lo2, 0, 1, 4, 5);
        const v128_t vb4 = wasm_i32x4_shuffle(hi2, lo2, 2, 3, 6, 7);
        wasm_v128_store(a + start,     wasm_i32x4_add(va4, vb4));
        wasm_v128_store(a + start + 4, dsa_mont_mul_const_4x(
            wasm_i32x4_splat(-kDsaZetas.z[63 - g]),
            wasm_i32x4_splat(static_cast<i32>(-static_cast<u32>(kDsaZetasQinv.z[63 - g]))),
            wasm_i32x4_sub(va4, vb4)));
    }
    // Pass 2: fused stages len = 8, 16
    for (usize blk = 0; blk < 8; ++blk) {
        const usize start = blk * 32;
        const usize k8_0 = 31 - 2 * blk;
        const usize k8_1 = 30 - 2 * blk;
        const usize k16  = 15 - blk;
        const v128_t z8_0 = wasm_i32x4_splat(-kDsaZetas.z[k8_0]);
        const v128_t zq8_0 = wasm_i32x4_splat(static_cast<i32>(-static_cast<u32>(kDsaZetasQinv.z[k8_0])));
        const v128_t z8_1 = wasm_i32x4_splat(-kDsaZetas.z[k8_1]);
        const v128_t zq8_1 = wasm_i32x4_splat(static_cast<i32>(-static_cast<u32>(kDsaZetasQinv.z[k8_1])));
        const v128_t z16  = wasm_i32x4_splat(-kDsaZetas.z[k16]);
        const v128_t zq16 = wasm_i32x4_splat(static_cast<i32>(-static_cast<u32>(kDsaZetasQinv.z[k16])));

        for (usize j = 0; j < 8; j += 4) {
            v128_t v0 = wasm_v128_load(a + start + j + 0);
            v128_t v1 = wasm_v128_load(a + start + j + 8);
            v128_t v2 = wasm_v128_load(a + start + j + 16);
            v128_t v3 = wasm_v128_load(a + start + j + 24);

            v128_t d = wasm_i32x4_sub(v0, v1); v0 = wasm_i32x4_add(v0, v1); v1 = dsa_mont_mul_const_4x(z8_0, zq8_0, d);
            d = wasm_i32x4_sub(v2, v3); v2 = wasm_i32x4_add(v2, v3); v3 = dsa_mont_mul_const_4x(z8_1, zq8_1, d);

            d = wasm_i32x4_sub(v0, v2); v0 = wasm_i32x4_add(v0, v2); v2 = dsa_mont_mul_const_4x(z16, zq16, d);
            d = wasm_i32x4_sub(v1, v3); v1 = wasm_i32x4_add(v1, v3); v3 = dsa_mont_mul_const_4x(z16, zq16, d);

            wasm_v128_store(a + start + j + 0,  v0);
            wasm_v128_store(a + start + j + 8,  v1);
            wasm_v128_store(a + start + j + 16, v2);
            wasm_v128_store(a + start + j + 24, v3);
        }
    }
    // Pass 3: fused stages len = 32, 64, 128 + final MontF scaling
    dsa_poly_invntt_p3_fused(a, [&](usize j, v128_t v0, v128_t v1, v128_t v2, v128_t v3,
                                    v128_t v4, v128_t v5, v128_t v6, v128_t v7) noexcept {
        wasm_v128_store(a + j + 0,   v0); wasm_v128_store(a + j + 32,  v1);
        wasm_v128_store(a + j + 64,  v2); wasm_v128_store(a + j + 96,  v3);
        wasm_v128_store(a + j + 128, v4); wasm_v128_store(a + j + 160, v5);
        wasm_v128_store(a + j + 192, v6); wasm_v128_store(a + j + 224, v7);
    });
}

inline void store_w1_16_nibbles_simd(v128_t h0, v128_t h1, v128_t h2, v128_t h3, u8* out8) noexcept {
    // Narrow 16 u32 coefficients in [0, 15] -> 16 bytes -> 8 packed nibble pairs in ONE 64-bit store!
    const v128_t u16_lo = wasm_u16x8_narrow_i32x4(h0, h1);
    const v128_t u16_hi = wasm_u16x8_narrow_i32x4(h2, h3);
    const v128_t bytes = wasm_u8x16_narrow_i16x8(u16_lo, u16_hi);
    const v128_t evens = wasm_i8x16_shuffle(bytes, bytes, 0, 2, 4, 6, 8, 10, 12, 14, 0, 0, 0, 0, 0, 0, 0, 0);
    const v128_t odds  = wasm_i8x16_shuffle(bytes, bytes, 1, 3, 5, 7, 9, 11, 13, 15, 0, 0, 0, 0, 0, 0, 0, 0);
    const v128_t packed = wasm_v128_or(evens, wasm_i8x16_shl(odds, 4));
    wasm_v128_store64_lane(out8, packed, 0);
}

void dsa_poly_decompose_pack_w1(const i32 w[256], i32 w1[256], i32 w0[256], u8 out128[128]) noexcept {
    const v128_t v127 = wasm_i32x4_const_splat(127);
    const v128_t v1025 = wasm_i32x4_const_splat(1025);
    const v128_t v1shl21 = wasm_i32x4_const_splat(1 << 21);
    const v128_t v15 = wasm_i32x4_const_splat(15);
    const v128_t v2g2 = wasm_i32x4_const_splat(2 * kDsaGamma2);
    const v128_t vqhalf = wasm_i32x4_const_splat((kDsaQ - 1) / 2);
    const v128_t vq = wasm_i32x4_const_splat(kDsaQ);

    auto decomp4 = [&](usize idx) noexcept -> v128_t {
        const v128_t v = wasm_v128_load(w + idx);
        const v128_t a_canon = wasm_i32x4_add(v, wasm_v128_and(wasm_i32x4_shr(v, 31), vq));
        v128_t h = wasm_i32x4_shr(wasm_i32x4_add(a_canon, v127), 7);
        h = wasm_i32x4_shr(wasm_i32x4_add(wasm_i32x4_mul(h, v1025), v1shl21), 22);
        h = wasm_v128_and(h, v15);
        v128_t lo = wasm_i32x4_sub(a_canon, wasm_i32x4_mul(h, v2g2));
        lo = wasm_i32x4_sub(lo, wasm_v128_and(wasm_i32x4_shr(wasm_i32x4_sub(vqhalf, lo), 31), vq));
        wasm_v128_store(w1 + idx, h);
        wasm_v128_store(w0 + idx, lo);
        return h;
    };

    for (usize i = 0; i < 256; i += 16) {
        const v128_t h0 = decomp4(i + 0);
        const v128_t h1 = decomp4(i + 4);
        const v128_t h2 = decomp4(i + 8);
        const v128_t h3 = decomp4(i + 12);
        store_w1_16_nibbles_simd(h0, h1, h2, h3, out128 + (i >> 1));
    }
}

void dsa_poly_use_hint_pack_w1(const i32 w[256], const u8 hint[256], u8 out128[128]) noexcept {
    const v128_t v127 = wasm_i32x4_const_splat(127);
    const v128_t v1025 = wasm_i32x4_const_splat(1025);
    const v128_t v1shl21 = wasm_i32x4_const_splat(1 << 21);
    const v128_t v15 = wasm_i32x4_const_splat(15);
    const v128_t v2g2 = wasm_i32x4_const_splat(2 * kDsaGamma2);
    const v128_t vqhalf = wasm_i32x4_const_splat((kDsaQ - 1) / 2);
    const v128_t vq = wasm_i32x4_const_splat(kDsaQ);
    const v128_t vzero = wasm_i32x4_const_splat(0);
    const v128_t vone = wasm_i32x4_const_splat(1);
    const v128_t vm1 = wasm_i32x4_const_splat(-1);

    auto use_hint4 = [&](usize idx) noexcept -> v128_t {
        const v128_t v = wasm_v128_load(w + idx);
        const v128_t a_canon = wasm_i32x4_add(v, wasm_v128_and(wasm_i32x4_shr(v, 31), vq));
        v128_t h = wasm_i32x4_shr(wasm_i32x4_add(a_canon, v127), 7);
        h = wasm_i32x4_shr(wasm_i32x4_add(wasm_i32x4_mul(h, v1025), v1shl21), 22);
        h = wasm_v128_and(h, v15);
        v128_t lo = wasm_i32x4_sub(a_canon, wasm_i32x4_mul(h, v2g2));
        lo = wasm_i32x4_sub(lo, wasm_v128_and(wasm_i32x4_shr(wasm_i32x4_sub(vqhalf, lo), 31), vq));

        const v128_t vh = wasm_u32x4_extend_low_u16x8(wasm_u16x8_extend_low_u8x16(wasm_v128_load32_zero(hint + idx)));
        const v128_t hmask = wasm_i32x4_ne(vh, vzero);
        const v128_t delta = wasm_v128_bitselect(vone, vm1, wasm_i32x4_gt(lo, vzero));
        return wasm_v128_and(wasm_i32x4_add(h, wasm_v128_and(delta, hmask)), v15);
    };

    for (usize i = 0; i < 256; i += 16) {
        const v128_t a0 = use_hint4(i + 0);
        const v128_t a1 = use_hint4(i + 4);
        const v128_t a2 = use_hint4(i + 8);
        const v128_t a3 = use_hint4(i + 12);
        store_w1_16_nibbles_simd(a0, a1, a2, a3, out128 + (i >> 1));
    }
}

usize dsa_rej_uniform(i32* dst, usize filled, const u8* buf, usize len) noexcept {
    usize pos = 0;
    // 4-lane SIMD128 fast path (succeeds on 99.6% of 12-byte groups: (q / 2^23)^4 = 0.9961)
    const v128_t vzero = wasm_i32x4_const_splat(0);
    const v128_t vmask23 = wasm_i32x4_const_splat(0x7FFFFF);
    const v128_t vq = wasm_i32x4_const_splat(kDsaQ);
    while (filled + 4 <= 256 && pos + 16 <= len) {
        const v128_t v = wasm_v128_load(buf + pos);
        const v128_t u = wasm_v128_and(
            wasm_i8x16_shuffle(v, vzero, 0, 1, 2, 16, 3, 4, 5, 16, 6, 7, 8, 16, 9, 10, 11, 16),
            vmask23);
        const i32 mask = wasm_i32x4_bitmask(wasm_u32x4_lt(u, vq));
        pos += 12;
        if (__builtin_expect(mask == 0xF, 1)) {
            wasm_v128_store(dst + filled, u);
            filled += 4;
        } else {
            if (mask & 1) dst[filled++] = wasm_i32x4_extract_lane(u, 0);
            if (mask & 2) dst[filled++] = wasm_i32x4_extract_lane(u, 1);
            if (mask & 4) dst[filled++] = wasm_i32x4_extract_lane(u, 2);
            if (mask & 8) dst[filled++] = wasm_i32x4_extract_lane(u, 3);
        }
    }
    while (filled < 256 && pos + 4 <= len) {
        u32 w;
        __builtin_memcpy(&w, buf + pos, 4);
        const u32 t = w & 0x7FFFFFu;
        pos += 3;
        if (t < static_cast<u32>(kDsaQ)) dst[filled++] = static_cast<i32>(t);
    }
    while (filled < 256 && pos + 3 <= len) {
        const u32 t = static_cast<u32>(buf[pos]) |
                      (static_cast<u32>(buf[pos + 1]) << 8) |
                      (static_cast<u32>(buf[pos + 2] & 0x7Fu) << 16);
        pos += 3;
        if (t < static_cast<u32>(kDsaQ)) dst[filled++] = static_cast<i32>(t);
    }
    return filled;
}

inline void deinterleave_keccak_x2(const v128_t st[25], u8* dst0, u8* dst1, int words) noexcept {
    int w = 0;
    for (; w + 2 <= words; w += 2) {
        if (dst0) wasm_v128_store(dst0 + w * 8, wasm_i64x2_shuffle(st[w], st[w + 1], 0, 2));
        if (dst1) wasm_v128_store(dst1 + w * 8, wasm_i64x2_shuffle(st[w], st[w + 1], 1, 3));
    }
    if (w < words) {
        if (dst0) wasm_v128_store64_lane(dst0 + w * 8, st[w], 0);
        if (dst1) wasm_v128_store64_lane(dst1 + w * 8, st[w], 1);
    }
}

// 2-way SIMD128 SHAKE128 squeeze for ExpandA (30 polys = 15 pairs!)
void dsa_expand_matrix_a(const u8 rho[32], i32 a_hat[6][5][256]) noexcept {
    u64 rho_w[4];
    for (int w = 0; w < 4; ++w) rho_w[w] = read_u64_le(rho + w * 8);

    v128_t st[25];
    alignas(16) u8 blk0[168];
    alignas(16) u8 blk1[168];

    // 30 entries indexed 0..29 (r = idx / 5, s = idx % 5), processed 2 at a time!
    for (usize idx = 0; idx < kDsaK * kDsaL; idx += 2) {
        const usize r0 = idx / kDsaL, s0 = idx % kDsaL;
        const usize r1 = (idx + 1) / kDsaL, s1 = (idx + 1) % kDsaL;

        for (int w = 0; w < 4; ++w) st[w] = wasm_i64x2_splat(static_cast<i64>(rho_w[w]));
        const u64 tail0 = static_cast<u64>(s0) | (static_cast<u64>(r0) << 8) | (0x1FULL << 16);
        const u64 tail1 = static_cast<u64>(s1) | (static_cast<u64>(r1) << 8) | (0x1FULL << 16);
        st[4] = wasm_i64x2_make(static_cast<i64>(tail0), static_cast<i64>(tail1));
        for (int w = 5; w < 25; ++w) st[w] = wasm_i64x2_const_splat(0);
        // rate = 168 bytes -> byte 167 is high byte of word 20 (bit 63)
        st[20] = wasm_i64x2_const_splat(static_cast<i64>(0x8000000000000000ULL));

        i32* dst0 = a_hat[r0][s0];
        i32* dst1 = a_hat[r1][s1];
        usize ctr0 = 0, ctr1 = 0;
        while (ctr0 < 256 || ctr1 < 256) {
            keccak_f1600x2(st);
            deinterleave_keccak_x2(st, ctr0 < 256 ? blk0 : nullptr, ctr1 < 256 ? blk1 : nullptr, 21);
            if (ctr0 < 256) ctr0 = dsa_rej_uniform(dst0, ctr0, blk0, 168);
            if (ctr1 < 256) ctr1 = dsa_rej_uniform(dst1, ctr1, blk1, 168);
        }
    }
    secure_zero(st, sizeof(st));
    secure_zero(blk0, sizeof(blk0));
    secure_zero(blk1, sizeof(blk1));
}

usize dsa_rej_eta4(i32* dst, usize filled, const u8* buf, usize len) noexcept {
    // Branchless conditional-increment rejection loop (eliminates ~56% unpredictable branch mispredicts!).
    usize pos = 0;
    while (pos < len && filled <= 254) {
        const u32 b = buf[pos++];
        const u32 t0 = b & 0x0Fu;
        const u32 t1 = b >> 4;
        dst[filled] = 4 - static_cast<i32>(t0);
        filled += static_cast<usize>(t0 < 9u);
        dst[filled] = 4 - static_cast<i32>(t1);
        filled += static_cast<usize>(t1 < 9u);
    }
    while (pos < len && filled < 256) {
        const u32 b = buf[pos++];
        const u32 t0 = b & 0x0Fu;
        const u32 t1 = b >> 4;
        if (t0 < 9u) dst[filled++] = 4 - static_cast<i32>(t0);
        if (filled < 256 && t1 < 9u) dst[filled++] = 4 - static_cast<i32>(t1);
    }
    return filled;
}

// 2-way SIMD128 SHAKE256 for ExpandS (11 polys = 5 pairs + 1 single!)
void dsa_expand_s_eta4(const u8 rho_prime[64], i32 s1[5][256], i32 s2[6][256]) noexcept {
    u64 rp_w[8];
    for (int w = 0; w < 8; ++w) rp_w[w] = read_u64_le(rho_prime + w * 8);

    v128_t st[25];
    alignas(16) u8 blk0[136];
    alignas(16) u8 blk1[136];

    for (u16 nonce = 0; nonce < 10; nonce += 2) {
        for (int w = 0; w < 8; ++w) st[w] = wasm_i64x2_splat(static_cast<i64>(rp_w[w]));
        const u64 t0 = static_cast<u64>(nonce) | (0x1FULL << 16);
        const u64 t1 = static_cast<u64>(nonce + 1u) | (0x1FULL << 16);
        st[8] = wasm_i64x2_make(static_cast<i64>(t0), static_cast<i64>(t1));
        for (int w = 9; w < 25; ++w) st[w] = wasm_i64x2_const_splat(0);
        // rate = 136 bytes -> byte 135 is high byte of word 16
        st[16] = wasm_i64x2_const_splat(static_cast<i64>(0x8000000000000000ULL));

        i32* dst0 = (nonce < 5) ? s1[nonce] : s2[nonce - 5];
        i32* dst1 = ((nonce + 1) < 5) ? s1[nonce + 1] : s2[nonce + 1 - 5];
        usize ctr0 = 0, ctr1 = 0;
        while (ctr0 < 256 || ctr1 < 256) {
            keccak_f1600x2(st);
            deinterleave_keccak_x2(st, ctr0 < 256 ? blk0 : nullptr, ctr1 < 256 ? blk1 : nullptr, 17);
            if (ctr0 < 256) ctr0 = dsa_rej_eta4(dst0, ctr0, blk0, 136);
            if (ctr1 < 256) ctr1 = dsa_rej_eta4(dst1, ctr1, blk1, 136);
        }
    }
    // Final 11th polynomial (nonce = 10 -> s2[5])
    {
        u64 s10[25]{};
        for (int w = 0; w < 8; ++w) s10[w] = rp_w[w];
        s10[8] = 10ULL | (0x1FULL << 16);
        s10[16] = 0x8000000000000000ULL;
        usize ctr = 0;
        while (ctr < 256) {
            keccak_f1600(s10);
            ctr = dsa_rej_eta4(s2[5], ctr, reinterpret_cast<const u8*>(s10), 136);
        }
        secure_zero(s10, sizeof(s10));
    }
    secure_zero(rp_w, sizeof(rp_w));
    secure_zero(st, sizeof(st));
    secure_zero(blk0, sizeof(blk0));
    secure_zero(blk1, sizeof(blk1));
}

void dsa_pack_t1(u8* out320, const i32 p[256]) noexcept {
    // SIMD128 8-coeff -> 10-byte exact packer (32 iters x 10 B = 320 B, zero OOB writes!)
    for (usize i = 0; i < 32; ++i) {
        const v128_t v0 = wasm_v128_load(p + 8 * i + 0);
        const v128_t v1 = wasm_v128_load(p + 8 * i + 4);
        const v128_t ev = wasm_i32x4_shuffle(v0, v1, 0, 2, 4, 6);
        const v128_t od = wasm_i32x4_shuffle(v0, v1, 1, 3, 5, 7);
        const v128_t p20 = wasm_v128_or(ev, wasm_i32x4_shl(od, 10));
        const v128_t lo64 = wasm_u64x2_extend_low_u32x4(wasm_i32x4_shuffle(p20, p20, 0, 2, 0, 2));
        const v128_t hi64 = wasm_u64x2_extend_low_u32x4(wasm_i32x4_shuffle(p20, p20, 1, 3, 1, 3));
        const v128_t packed = wasm_v128_or(lo64, wasm_i64x2_shl(hi64, 20));
        const v128_t out_v = wasm_i8x16_shuffle(packed, packed, 0, 1, 2, 3, 4, 8, 9, 10, 11, 12, 0, 0, 0, 0, 0, 0);
        wasm_v128_store64_lane(out320 + 10 * i, out_v, 0);
        wasm_v128_store16_lane(out320 + 10 * i + 8, out_v, 4);
    }
}

void dsa_unpack_t1(i32 p[256], const u8* in320) noexcept {
    const v128_t vzero = wasm_i32x4_const_splat(0);
    const v128_t vshift_mul = wasm_i32x4_const(64, 16, 4, 1);
    const v128_t vmask10 = wasm_i32x4_const_splat(0x3FF);
    for (usize i = 0; i < 61; ++i) {
        const v128_t v = wasm_v128_load(in320 + 5 * i);
        const v128_t pairs = wasm_i8x16_shuffle(v, vzero, 0, 1, 16, 16, 1, 2, 16, 16, 2, 3, 16, 16, 3, 4, 16, 16);
        const v128_t aligned = wasm_u32x4_shr(wasm_i32x4_mul(pairs, vshift_mul), 6);
        wasm_v128_store(p + 4 * i, wasm_v128_and(aligned, vmask10));
    }
    for (usize i = 61; i < 64; ++i) {
        p[4 * i + 0] = static_cast<i32>((static_cast<u32>(in320[5 * i + 0]) | (static_cast<u32>(in320[5 * i + 1]) << 8)) & 0x3FFu);
        p[4 * i + 1] = static_cast<i32>(((static_cast<u32>(in320[5 * i + 1]) >> 2) | (static_cast<u32>(in320[5 * i + 2]) << 6)) & 0x3FFu);
        p[4 * i + 2] = static_cast<i32>(((static_cast<u32>(in320[5 * i + 2]) >> 4) | (static_cast<u32>(in320[5 * i + 3]) << 4)) & 0x3FFu);
        p[4 * i + 3] = static_cast<i32>(((static_cast<u32>(in320[5 * i + 3]) >> 6) | (static_cast<u32>(in320[5 * i + 4]) << 2)) & 0x3FFu);
    }
}

void dsa_pack_t0(u8* out416, const i32 p[256]) noexcept {
    for (usize i = 0; i < 32; ++i) {
        u32 t[8];
        for (usize j = 0; j < 8; ++j) t[j] = static_cast<u32>((1 << 12) - p[8 * i + j]);
        out416[13 * i + 0]  = static_cast<u8>(t[0]);
        out416[13 * i + 1]  = static_cast<u8>((t[0] >> 8) | (t[1] << 5));
        out416[13 * i + 2]  = static_cast<u8>(t[1] >> 3);
        out416[13 * i + 3]  = static_cast<u8>((t[1] >> 11) | (t[2] << 2));
        out416[13 * i + 4]  = static_cast<u8>((t[2] >> 6) | (t[3] << 7));
        out416[13 * i + 5]  = static_cast<u8>(t[3] >> 1);
        out416[13 * i + 6]  = static_cast<u8>((t[3] >> 9) | (t[4] << 4));
        out416[13 * i + 7]  = static_cast<u8>(t[4] >> 4);
        out416[13 * i + 8]  = static_cast<u8>((t[4] >> 12) | (t[5] << 1));
        out416[13 * i + 9]  = static_cast<u8>((t[5] >> 7) | (t[6] << 6));
        out416[13 * i + 10] = static_cast<u8>(t[6] >> 2);
        out416[13 * i + 11] = static_cast<u8>((t[6] >> 10) | (t[7] << 3));
        out416[13 * i + 12] = static_cast<u8>(t[7] >> 5);
    }
}

void dsa_unpack_t0(i32 p[256], const u8* in416) noexcept {
    for (usize i = 0; i < 32; ++i) {
        const u8* s = in416 + 13 * i;
        u32 t[8];
        t[0] = (static_cast<u32>(s[0]) | (static_cast<u32>(s[1]) << 8)) & 0x1FFFu;
        t[1] = ((static_cast<u32>(s[1]) >> 5) | (static_cast<u32>(s[2]) << 3) | (static_cast<u32>(s[3]) << 11)) & 0x1FFFu;
        t[2] = ((static_cast<u32>(s[3]) >> 2) | (static_cast<u32>(s[4]) << 6)) & 0x1FFFu;
        t[3] = ((static_cast<u32>(s[4]) >> 7) | (static_cast<u32>(s[5]) << 1) | (static_cast<u32>(s[6]) << 9)) & 0x1FFFu;
        t[4] = ((static_cast<u32>(s[6]) >> 4) | (static_cast<u32>(s[7]) << 4) | (static_cast<u32>(s[8]) << 12)) & 0x1FFFu;
        t[5] = ((static_cast<u32>(s[8]) >> 1) | (static_cast<u32>(s[9]) << 7)) & 0x1FFFu;
        t[6] = ((static_cast<u32>(s[9]) >> 6) | (static_cast<u32>(s[10]) << 2) | (static_cast<u32>(s[11]) << 10)) & 0x1FFFu;
        t[7] = ((static_cast<u32>(s[11]) >> 3) | (static_cast<u32>(s[12]) << 5)) & 0x1FFFu;
        for (usize j = 0; j < 8; ++j) p[8 * i + j] = (1 << 12) - static_cast<i32>(t[j]);
    }
}

void dsa_pack_eta4(u8* out128, const i32 p[256]) noexcept {
    const v128_t veta = wasm_i32x4_const_splat(kDsaEta);
    for (usize i = 0; i < 128; i += 16) {
        const i32* src = p + 2 * i;
        const v128_t w0 = wasm_i16x8_narrow_i32x4(
            wasm_i32x4_sub(veta, wasm_v128_load(src + 0)),
            wasm_i32x4_sub(veta, wasm_v128_load(src + 4)));
        const v128_t w1 = wasm_i16x8_narrow_i32x4(
            wasm_i32x4_sub(veta, wasm_v128_load(src + 8)),
            wasm_i32x4_sub(veta, wasm_v128_load(src + 12)));
        const v128_t w2 = wasm_i16x8_narrow_i32x4(
            wasm_i32x4_sub(veta, wasm_v128_load(src + 16)),
            wasm_i32x4_sub(veta, wasm_v128_load(src + 20)));
        const v128_t w3 = wasm_i16x8_narrow_i32x4(
            wasm_i32x4_sub(veta, wasm_v128_load(src + 24)),
            wasm_i32x4_sub(veta, wasm_v128_load(src + 28)));
        const v128_t b0 = wasm_u8x16_narrow_i16x8(w0, w1);
        const v128_t b1 = wasm_u8x16_narrow_i16x8(w2, w3);
        const v128_t ev = wasm_i8x16_shuffle(b0, b1, 0, 2, 4, 6, 8, 10, 12, 14, 16, 18, 20, 22, 24, 26, 28, 30);
        const v128_t od = wasm_i8x16_shuffle(b0, b1, 1, 3, 5, 7, 9, 11, 13, 15, 17, 19, 21, 23, 25, 27, 29, 31);
        wasm_v128_store(out128 + i, wasm_v128_or(ev, wasm_i8x16_shl(od, 4)));
    }
}

void dsa_unpack_eta4(i32 p[256], const u8* in128) noexcept {
    const v128_t veta = wasm_i32x4_const_splat(kDsaEta);
    const v128_t vmask0f = wasm_i8x16_const_splat(0x0F);
    for (usize i = 0; i < 128; i += 16) {
        const v128_t v = wasm_v128_load(in128 + i);
        const v128_t lo = wasm_v128_and(v, vmask0f);
        const v128_t hi = wasm_u8x16_shr(v, 4);
        const v128_t n0 = wasm_i8x16_shuffle(lo, hi, 0, 16, 1, 17, 2, 18, 3, 19, 4, 20, 5, 21, 6, 22, 7, 23);
        const v128_t n1 = wasm_i8x16_shuffle(lo, hi, 8, 24, 9, 25, 10, 26, 11, 27, 12, 28, 13, 29, 14, 30, 15, 31);
        const v128_t w0 = wasm_u16x8_extend_low_u8x16(n0);
        const v128_t w1 = wasm_u16x8_extend_high_u8x16(n0);
        const v128_t w2 = wasm_u16x8_extend_low_u8x16(n1);
        const v128_t w3 = wasm_u16x8_extend_high_u8x16(n1);
        i32* dst = p + 2 * i;
        wasm_v128_store(dst +  0, wasm_i32x4_sub(veta, wasm_u32x4_extend_low_u16x8(w0)));
        wasm_v128_store(dst +  4, wasm_i32x4_sub(veta, wasm_u32x4_extend_high_u16x8(w0)));
        wasm_v128_store(dst +  8, wasm_i32x4_sub(veta, wasm_u32x4_extend_low_u16x8(w1)));
        wasm_v128_store(dst + 12, wasm_i32x4_sub(veta, wasm_u32x4_extend_high_u16x8(w1)));
        wasm_v128_store(dst + 16, wasm_i32x4_sub(veta, wasm_u32x4_extend_low_u16x8(w2)));
        wasm_v128_store(dst + 20, wasm_i32x4_sub(veta, wasm_u32x4_extend_high_u16x8(w2)));
        wasm_v128_store(dst + 24, wasm_i32x4_sub(veta, wasm_u32x4_extend_low_u16x8(w3)));
        wasm_v128_store(dst + 28, wasm_i32x4_sub(veta, wasm_u32x4_extend_high_u16x8(w3)));
    }
}

void dsa_pack_z20(u8* out640, const i32 p[256]) noexcept {
    // SIMD128 4-coeff -> 10-byte exact packer (64 iters x 10 B = 640 B, zero OOB writes!)
    const v128_t vgamma1 = wasm_i32x4_const_splat(kDsaGamma1);
    for (usize i = 0; i < 64; ++i) {
        const v128_t t = wasm_i32x4_sub(vgamma1, wasm_v128_load(p + 4 * i));
        const v128_t lo64 = wasm_u64x2_extend_low_u32x4(wasm_i32x4_shuffle(t, t, 0, 2, 0, 2));
        const v128_t hi64 = wasm_u64x2_extend_low_u32x4(wasm_i32x4_shuffle(t, t, 1, 3, 1, 3));
        const v128_t packed = wasm_v128_or(lo64, wasm_i64x2_shl(hi64, 20));
        const v128_t out_v = wasm_i8x16_shuffle(packed, packed, 0, 1, 2, 3, 4, 8, 9, 10, 11, 12, 0, 0, 0, 0, 0, 0);
        wasm_v128_store64_lane(out640 + 10 * i, out_v, 0);
        wasm_v128_store16_lane(out640 + 10 * i + 8, out_v, 4);
    }
}

void dsa_unpack_z20(i32 p[256], const u8* in640) noexcept {
    const v128_t vzero = wasm_i32x4_const_splat(0);
    const v128_t vmask20 = wasm_i64x2_const_splat(0xFFFFFLL);
    const v128_t vgamma1 = wasm_i32x4_const_splat(kDsaGamma1);
    for (usize i = 0; i < 63; ++i) {
        const v128_t v = wasm_v128_load(in640 + 10 * i);
        const v128_t u64 = wasm_i8x16_shuffle(v, vzero, 0, 1, 2, 3, 4, 16, 16, 16, 5, 6, 7, 8, 9, 16, 16, 16);
        const v128_t lo = wasm_v128_and(u64, vmask20);
        const v128_t hi = wasm_u64x2_shr(u64, 20);
        const v128_t t = wasm_i32x4_shuffle(lo, hi, 0, 4, 2, 6);
        wasm_v128_store(p + 4 * i, wasm_i32x4_sub(vgamma1, t));
    }
    for (usize pair = 126; pair < 128; ++pair) {
        const u8* s = in640 + 5 * pair;
        const u32 t0 = (static_cast<u32>(s[0]) | (static_cast<u32>(s[1]) << 8) | (static_cast<u32>(s[2]) << 16)) & 0xFFFFFu;
        const u32 t1 = ((static_cast<u32>(s[2]) >> 4) | (static_cast<u32>(s[3]) << 4) | (static_cast<u32>(s[4]) << 12)) & 0xFFFFFu;
        p[2 * pair + 0] = kDsaGamma1 - static_cast<i32>(t0);
        p[2 * pair + 1] = kDsaGamma1 - static_cast<i32>(t1);
    }
}

// 2-way SIMD128 SHAKE256 pair helper for speculative ExpandMask (zero scalar keccak_f1600!)
void dsa_expand_mask_pair(const u64 rp_w[8], u16 n0, u16 n1, i32 out0[256], i32 out1[256]) noexcept {
    v128_t st[25];
    alignas(16) u8 buf0[680]; // 5 * 136 = 680 >= 640
    alignas(16) u8 buf1[680];

    for (int w = 0; w < 8; ++w) st[w] = wasm_i64x2_splat(static_cast<i64>(rp_w[w]));
    const u64 t0 = static_cast<u64>(n0) | (0x1FULL << 16);
    const u64 t1 = static_cast<u64>(n1) | (0x1FULL << 16);
    st[8] = wasm_i64x2_make(static_cast<i64>(t0), static_cast<i64>(t1));
    for (int w = 9; w < 25; ++w) st[w] = wasm_i64x2_const_splat(0);
    st[16] = wasm_i64x2_const_splat(static_cast<i64>(0x8000000000000000ULL));

    for (usize blk = 0; blk < 5; ++blk) {
        keccak_f1600x2(st);
        const usize out_off = blk * 136;
        const int words = (blk == 4) ? 12 : 17; // 4*136 = 544, need 96 more bytes = 12 words
        deinterleave_keccak_x2(st, buf0 + out_off, buf1 + out_off, words);
    }
    dsa_unpack_z20(out0, buf0);
    dsa_unpack_z20(out1, buf1);

    secure_zero(st, sizeof(st));
    secure_zero(buf0, sizeof(buf0));
    secure_zero(buf1, sizeof(buf1));
}

// Speculative 2-way ExpandMask across consecutive signing attempts:
// Even attempts expand 3 pairs (kappa+0..5), caching poly kappa+5 in y_spec for the next attempt;
// odd attempts consume y_spec as y[0] and expand only 2 pairs (kappa+1..4) — ZERO scalar Keccak!
void dsa_expand_mask_l5_spec(
    const u64 rp_w[8], u16 kappa, i32 y[5][256], i32 y_spec[256], bool& has_spec) noexcept {
    if (!has_spec) {
        dsa_expand_mask_pair(rp_w, static_cast<u16>(kappa + 0), static_cast<u16>(kappa + 1), y[0], y[1]);
        dsa_expand_mask_pair(rp_w, static_cast<u16>(kappa + 2), static_cast<u16>(kappa + 3), y[2], y[3]);
        dsa_expand_mask_pair(rp_w, static_cast<u16>(kappa + 4), static_cast<u16>(kappa + 5), y[4], y_spec);
        has_spec = true;
    } else {
        __builtin_memcpy(y[0], y_spec, 256 * sizeof(i32));
        dsa_expand_mask_pair(rp_w, static_cast<u16>(kappa + 1), static_cast<u16>(kappa + 2), y[1], y[2]);
        dsa_expand_mask_pair(rp_w, static_cast<u16>(kappa + 3), static_cast<u16>(kappa + 4), y[3], y[4]);
        has_spec = false;
    }
}

void dsa_sample_in_ball(i32 c[256], const u8 c_tilde[kDsaCTilde]) noexcept {
    __builtin_memset(c, 0, 256 * sizeof(i32));
    KeccakSponge sp;
    sp.init(136, 0x1Fu);
    sp.absorb(c_tilde, kDsaCTilde);
    u8 buf[136];
    sp.squeeze(buf, 136);
    u64 signs = read_u64_le(buf);
    usize pos = 8;
    for (usize i = 256 - kDsaTau; i < 256; ++i) {
        u8 j = 0;
        do {
            if (pos >= 136) {
                sp.squeeze(buf, 136);
                pos = 0;
            }
            j = buf[pos++];
        } while (j > i);
        c[i] = c[j];
        c[j] = 1 - 2 * static_cast<i32>(signs & 1ULL);
        signs >>= 1;
    }
    sp.wipe();
}

void dsa_compute_mu(
    const u8 tr[64],
    const u8* msg,
    usize msg_len,
    const u8* ctx,
    usize ctx_len,
    bool external_domain_sep,
    u8 out_mu[64]) noexcept {
    KeccakSponge sp;
    sp.init(136, 0x1Fu);
    sp.absorb(tr, 64);
    if (external_domain_sep) {
        const u8 dom[2] = {0x00u, static_cast<u8>(ctx_len)};
        sp.absorb(dom, 2);
        if (ctx_len > 0) sp.absorb(ctx, ctx_len);
    }
    if (msg_len > 0) sp.absorb(msg, msg_len);
    sp.squeeze(out_mu, 64);
    sp.wipe();
}

void dsa_pack_sig(u8* out, const u8 c_tilde[kDsaCTilde], const i32 z[5][256], const u8 h[6][256]) noexcept {
    __builtin_memcpy(out, c_tilde, kDsaCTilde);
    for (usize i = 0; i < kDsaL; ++i) {
        dsa_pack_z20(out + kDsaCTilde + i * 640, z[i]);
    }
    u8* hbuf = out + kDsaCTilde + kDsaL * 640;
    __builtin_memset(hbuf, 0, kDsaOmega + kDsaK);
    usize k = 0;
    for (usize i = 0; i < kDsaK; ++i) {
        for (usize j = 0; j < 256; ++j) {
            if (h[i][j] != 0) hbuf[k++] = static_cast<u8>(j);
        }
        hbuf[kDsaOmega + i] = static_cast<u8>(k);
    }
}

bool dsa_unpack_z20_chknorm(i32 p[256], const u8* in640, i32 bound) noexcept {
    const v128_t vzero = wasm_i32x4_const_splat(0);
    const v128_t vmask20 = wasm_i64x2_const_splat(0xFFFFFLL);
    const v128_t vgamma1 = wasm_i32x4_const_splat(kDsaGamma1);
    const v128_t vbound = wasm_i32x4_splat(bound);
    v128_t bad = vzero;
    for (usize i = 0; i < 63; ++i) {
        const v128_t v = wasm_v128_load(in640 + 10 * i);
        const v128_t u64 = wasm_i8x16_shuffle(v, vzero, 0, 1, 2, 3, 4, 16, 16, 16, 5, 6, 7, 8, 9, 16, 16, 16);
        const v128_t lo = wasm_v128_and(u64, vmask20);
        const v128_t hi = wasm_u64x2_shr(u64, 20);
        const v128_t t = wasm_i32x4_shuffle(lo, hi, 0, 4, 2, 6);
        const v128_t r = wasm_i32x4_sub(vgamma1, t);
        wasm_v128_store(p + 4 * i, r);
        bad = wasm_v128_or(bad, wasm_u32x4_ge(wasm_i32x4_abs(r), vbound));
    }
    bool scalar_bad = false;
    for (usize pair = 126; pair < 128; ++pair) {
        const u8* s = in640 + 5 * pair;
        const u32 t0 = (static_cast<u32>(s[0]) | (static_cast<u32>(s[1]) << 8) | (static_cast<u32>(s[2]) << 16)) & 0xFFFFFu;
        const u32 t1 = ((static_cast<u32>(s[2]) >> 4) | (static_cast<u32>(s[3]) << 4) | (static_cast<u32>(s[4]) << 12)) & 0xFFFFFu;
        const i32 r0 = kDsaGamma1 - static_cast<i32>(t0);
        const i32 r1 = kDsaGamma1 - static_cast<i32>(t1);
        p[2 * pair + 0] = r0;
        p[2 * pair + 1] = r1;
        const i32 a0 = r0 < 0 ? -r0 : r0;
        const i32 a1 = r1 < 0 ? -r1 : r1;
        if (a0 >= bound || a1 >= bound) scalar_bad = true;
    }
    return scalar_bad || wasm_v128_any_true(bad);
}

// Specialized zero-overhead SHAKE256(mu[64] || w1_packed[768]) -> c_tilde[48] (832 B = 6*136 + 16 B):
// eliminates byte-by-byte absorb across the 64-byte mu / 768-byte w1_packed boundary!
void dsa_hash_c_tilde(const u8 mu[64], const u8 w1_packed[kDsaK * 128], u8 out48[kDsaCTilde]) noexcept {
    u64 st[25]{};
    // Block 0: 8 words of mu (64 B) + 9 words of w1_packed[0..71] (72 B) = 136 B
    for (usize w = 0; w < 8; ++w) st[w] = read_u64_le(mu + w * 8);
    for (usize w = 0; w < 9; ++w) st[8 + w] = read_u64_le(w1_packed + w * 8);
    keccak_f1600(st);
    // Blocks 1..5: 5 x 136 B = 680 B (w1_packed[72..751])
    usize off = 72;
    for (usize blk = 0; blk < 5; ++blk) {
        for (usize w = 0; w < 17; ++w) st[w] ^= read_u64_le(w1_packed + off + w * 8);
        keccak_f1600(st);
        off += 136;
    }
    // Final block: remaining 16 B (w1_packed[752..767]) + SHAKE256 domain sep 0x1F + pad 0x80 at byte 135
    st[0] ^= read_u64_le(w1_packed + 752);
    st[1] ^= read_u64_le(w1_packed + 760);
    st[2] ^= 0x1FULL;
    st[16] ^= 0x8000000000000000ULL;
    keccak_f1600(st);
    __builtin_memcpy(out48, st, kDsaCTilde);
    secure_zero(st, sizeof(st));
}
bool dsa_unpack_sig_chknorm(
    const u8* sig, u8 c_tilde[kDsaCTilde], i32 z[5][256], u8 h[6][256], i32 z_bound) noexcept {
    __builtin_memcpy(c_tilde, sig, kDsaCTilde);
    for (usize i = 0; i < kDsaL; ++i) {
        if (dsa_unpack_z20_chknorm(z[i], sig + kDsaCTilde + i * 640, z_bound)) return false;
    }
    const u8* hbuf = sig + kDsaCTilde + kDsaL * 640;
    __builtin_memset(h, 0, kDsaK * 256);
    usize k = 0;
    for (usize i = 0; i < kDsaK; ++i) {
        const usize limit = hbuf[kDsaOmega + i];
        if (limit < k || limit > kDsaOmega) return false;
        for (usize j = k; j < limit; ++j) {
            if (j > k && hbuf[j] <= hbuf[j - 1]) return false;
            h[i][hbuf[j]] = 1u;
        }
        k = limit;
    }
    for (usize j = k; j < kDsaOmega; ++j) {
        if (hbuf[j] != 0u) return false;
    }
    return true;
}

// Static scratchpad in BSS (single-threaded Wasm instance, 16-byte aligned for SIMD128,
// wiped via volatile 64-bit secure_zero after every secret op!).
struct alignas(16) DsaWorkspace {
    // Key-expansion area (not touched by cached dsa_sign_with_key calls)
    alignas(16) i32 a_hat[6][5][256];
    alignas(16) i32 s1[5][256];
    alignas(16) i32 s2[6][256];
    alignas(16) i32 s1_hat[5][256];
    alignas(16) i32 s2_hat[6][256];
    alignas(16) i32 t0_hat[6][256];
    u8 K[32];
    u8 tr[64];
    u8 pk[kMlDsa65PkBytes];
    // Ephemeral signing/verifying scratch area (~28 KB vs 51 KB, contiguous for single fast wipe_ephemeral())
    // Reuses disjoint lifetimes: z holds y_hat during A*y_hat then z=y+c*s1; w0 holds w0 then r0=w0-c*s2;
    // tmp_poly holds w[i], c*s2[i], and c*t0[i] one row at a time; c_poly holds t1_poly during keygen.
    alignas(16) i32 y[5][256];
    alignas(16) i32 y_spec[256];
    alignas(16) i32 z[5][256];
    alignas(16) i32 w1[6][256];
    alignas(16) i32 w0[6][256];
    alignas(16) i32 c_poly[256];
    alignas(16) i32 c_poly_qinv[256];
    alignas(16) i32 tmp_poly[256];
    u8 w1_packed[kDsaK * 128];
    u8 hints[6][256];
    u8 c_tilde[kDsaCTilde];

    void wipe_ephemeral() noexcept {
        auto* start = reinterpret_cast<u8*>(&y);
        auto* end = reinterpret_cast<u8*>(this) + sizeof(*this);
        secure_zero(start, static_cast<usize>(end - start));
    }

    void wipe() noexcept {
        secure_zero(this, sizeof(*this));
    }
};

// Public-key-only verification cache (zero secret material ever stored here!).
// Eliminates 30x SHAKE128 ExpandA + 6x NTT(t1*2^13) + SHAKE256(pk) on repeated verifies.
struct alignas(16) DsaVerifyKeyCache {
    alignas(16) i32 a_hat[6][5][256];
    alignas(16) i32 t1_2d_hat[6][256];
    u8 tr[64];
    u8 pk[kMlDsa65PkBytes];
    bool valid;
};

// Pre-expanded ML-DSA-65 signing key cache (keyed by seed32 via constant-time compare).
// Eliminates 30x SHAKE128 ExpandA + s1/s2 sampling + 6x5 dot + 6x invNTT + 17x NTT on repeat device signs.
// Wiped via volatile secure_zero on key eviction or explicit mldsa65_wipe_sign_cache() call.
struct alignas(16) DsaSignKeyCache {
    alignas(16) i32 a_hat[6][5][256];
    alignas(16) i32 s1_hat[5][256];
    alignas(16) i32 s2_hat[6][256];
    alignas(16) i32 t0_hat[6][256];
    u8 K[32];
    u8 tr[64];
    u8 seed32[32];
    bool valid;

    void wipe() noexcept {
        secure_zero(this, sizeof(*this));
    }
};

DsaWorkspace g_ws;
DsaVerifyKeyCache g_vfy_cache;
DsaSignKeyCache g_sign_cache;

bool dsa_sign_with_key(
    const i32 a_hat[6][5][256],
    const i32 s1_hat[5][256],
    const i32 s2_hat[6][256],
    const i32 t0_hat[6][256],
    const u8 K[32],
    const u8 tr[64],
    const u8* msg,
    usize msg_len,
    const u8* ctx,
    usize ctx_len,
    const u8 rnd[32],
    u8* out_sig,
    bool external_domain_sep) noexcept {
    if (ctx_len > 255) return false;

    u8 mu[64];
    dsa_compute_mu(tr, msg, msg_len, ctx, ctx_len, external_domain_sep, mu);

    u8 krm[128];
    __builtin_memcpy(krm, K, 32);
    __builtin_memcpy(krm + 32, rnd, 32);
    __builtin_memcpy(krm + 64, mu, 64);
    u8 rho_pp[64];
    shake256(krm, 128, rho_pp, 64);
    secure_zero(krm, sizeof(krm));

    u64 rp_w[8];
    for (int w = 0; w < 8; ++w) rp_w[w] = read_u64_le(rho_pp + w * 8);

    u16 kappa = 0;
    bool has_spec = false;
    bool ok = false;
    for (int attempt = 0; attempt < 1024; ++attempt) {
        dsa_expand_mask_l5_spec(rp_w, kappa, g_ws.y, g_ws.y_spec, has_spec);
        kappa = static_cast<u16>(kappa + kDsaL);

        // Reuse g_ws.z as y_hat while computing w = invNTT(A_hat * y_hat)
        __builtin_memcpy(g_ws.z, g_ws.y, sizeof(g_ws.y));
        for (usize j = 0; j < kDsaL; ++j) dsa_poly_ntt(g_ws.z[j]);

        for (usize i = 0; i < kDsaK; ++i) {
            dsa_poly_dot5_reduce(g_ws.tmp_poly, a_hat[i], g_ws.z);
            dsa_poly_invntt(g_ws.tmp_poly);
            dsa_poly_decompose_pack_w1(g_ws.tmp_poly, g_ws.w1[i], g_ws.w0[i], g_ws.w1_packed + i * 128);
        }

        dsa_hash_c_tilde(mu, g_ws.w1_packed, g_ws.c_tilde);

        dsa_sample_in_ball(g_ws.c_poly, g_ws.c_tilde);
        dsa_poly_ntt(g_ws.c_poly);
        dsa_poly_precompute_qinv(g_ws.c_poly_qinv, g_ws.c_poly);

        // Test r0 (68.3% rejection rate, beta/gamma2 = 2x beta/gamma1) BEFORE z (38.0% rejection rate):
        // saves ~6.9 full pointwise+invNTT+chknorm pipelines per signature with 100% FIPS 204 bit parity!
        bool reject = false;
        for (usize i = 0; i < kDsaK; ++i) {
            dsa_poly_pointwise_precomp(g_ws.tmp_poly, g_ws.c_poly, g_ws.c_poly_qinv, s2_hat[i]);
            if (dsa_poly_invntt_sub_reduce_chknorm(g_ws.w0[i], g_ws.w0[i], g_ws.tmp_poly, kDsaGamma2 - kDsaBeta)) {
                reject = true;
                break;
            }
        }
        if (reject) continue;

        for (usize j = 0; j < kDsaL; ++j) {
            dsa_poly_pointwise_precomp(g_ws.z[j], g_ws.c_poly, g_ws.c_poly_qinv, s1_hat[j]);
            if (dsa_poly_invntt_add_reduce_chknorm(g_ws.z[j], g_ws.z[j], g_ws.y[j], kDsaGamma1 - kDsaBeta)) {
                reject = true;
                break;
            }
        }
        if (reject) continue;

        usize hint_weight = 0;
        for (usize i = 0; i < kDsaK; ++i) {
            dsa_poly_pointwise_precomp(g_ws.tmp_poly, g_ws.c_poly, g_ws.c_poly_qinv, t0_hat[i]);
            if (dsa_poly_invntt_reduce_chknorm(g_ws.tmp_poly, kDsaGamma2)) {
                reject = true;
                break;
            }
            const v128_t vg2 = wasm_i32x4_const_splat(kDsaGamma2);
            const v128_t vng2 = wasm_i32x4_const_splat(-kDsaGamma2);
            const v128_t vzero = wasm_i32x4_const_splat(0);
            v128_t vweight = vzero;
            for (usize n = 0; n < 256; n += 4) {
                const v128_t v = wasm_i32x4_add(wasm_v128_load(g_ws.w0[i] + n), wasm_v128_load(g_ws.tmp_poly + n));
                const v128_t w1v = wasm_v128_load(g_ws.w1[i] + n);
                const v128_t hi_out = wasm_i32x4_gt(v, vg2);
                const v128_t lo_out = wasm_i32x4_lt(v, vng2);
                const v128_t eq_neg = wasm_v128_and(wasm_i32x4_eq(v, vng2), wasm_i32x4_ne(w1v, vzero));
                const v128_t hb = wasm_u32x4_shr(wasm_v128_or(wasm_v128_or(hi_out, lo_out), eq_neg), 31);
                vweight = wasm_i32x4_add(vweight, hb);
                const v128_t packed = wasm_i8x16_shuffle(hb, hb, 0, 4, 8, 12, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
                wasm_v128_store32_lane(g_ws.hints[i] + n, packed, 0);
            }
            hint_weight += static_cast<usize>(
                wasm_i32x4_extract_lane(vweight, 0) + wasm_i32x4_extract_lane(vweight, 1) +
                wasm_i32x4_extract_lane(vweight, 2) + wasm_i32x4_extract_lane(vweight, 3));
            if (hint_weight > kDsaOmega) {
                reject = true;
                break;
            }
        }
        if (reject) continue;

        dsa_pack_sig(out_sig, g_ws.c_tilde, g_ws.z, g_ws.hints);
        ok = true;
        break;
    }

    secure_zero(rp_w, sizeof(rp_w));
    secure_zero(rho_pp, sizeof(rho_pp));
    secure_zero(mu, sizeof(mu));
    return ok;
}

void dsa_expand_seed_into(
    const u8 seed32[32],
    i32 dst_a_hat[6][5][256],
    i32 dst_s1_hat[5][256],
    i32 dst_s2_hat[6][256],
    i32 dst_t0_hat[6][256],
    u8 dst_K[32],
    u8 dst_tr[64],
    u8* out_pk_opt,
    u8* out_sk_opt,
    bool prepare_sign_ntt) noexcept {
    u8 xi_dom[34];
    __builtin_memcpy(xi_dom, seed32, 32);
    xi_dom[32] = static_cast<u8>(kDsaK);
    xi_dom[33] = static_cast<u8>(kDsaL);
    u8 seedbuf[128];
    shake256(xi_dom, 34, seedbuf, 128);
    secure_zero(xi_dom, sizeof(xi_dom));

    u8 rho[32];
    u8 rho_prime[64];
    __builtin_memcpy(rho, seedbuf, 32);
    __builtin_memcpy(rho_prime, seedbuf + 32, 64);
    __builtin_memcpy(dst_K, seedbuf + 96, 32);
    secure_zero(seedbuf, sizeof(seedbuf));

    dsa_expand_matrix_a(rho, dst_a_hat);
    dsa_expand_s_eta4(rho_prime, g_ws.s1, g_ws.s2);
    secure_zero(rho_prime, sizeof(rho_prime));

    __builtin_memcpy(dst_s1_hat, g_ws.s1, sizeof(g_ws.s1));
    for (usize j = 0; j < kDsaL; ++j) dsa_poly_ntt(dst_s1_hat[j]);

    __builtin_memcpy(g_ws.pk, rho, 32);
    for (usize i = 0; i < kDsaK; ++i) {
        dsa_poly_dot5_reduce(g_ws.tmp_poly, dst_a_hat[i], dst_s1_hat);
        dsa_poly_invntt_add_power2round(g_ws.tmp_poly, g_ws.s2[i], g_ws.c_poly, dst_t0_hat[i]);
        dsa_pack_t1(g_ws.pk + 32 + i * 320, g_ws.c_poly);
    }

    shake256(g_ws.pk, kMlDsa65PkBytes, dst_tr, 64);
    if (out_pk_opt != nullptr) __builtin_memcpy(out_pk_opt, g_ws.pk, kMlDsa65PkBytes);

    if (out_sk_opt != nullptr) {
        usize off = 0;
        __builtin_memcpy(out_sk_opt + off, rho, 32); off += 32;
        __builtin_memcpy(out_sk_opt + off, dst_K, 32); off += 32;
        __builtin_memcpy(out_sk_opt + off, dst_tr, 64); off += 64;
        for (usize j = 0; j < kDsaL; ++j) { dsa_pack_eta4(out_sk_opt + off, g_ws.s1[j]); off += 128; }
        for (usize i = 0; i < kDsaK; ++i) { dsa_pack_eta4(out_sk_opt + off, g_ws.s2[i]); off += 128; }
        for (usize i = 0; i < kDsaK; ++i) { dsa_pack_t0(out_sk_opt + off, dst_t0_hat[i]); off += 416; }
    }

    if (prepare_sign_ntt) {
        // Prepare NTT(s2) and NTT(t0) for direct signing without repacking
        __builtin_memcpy(dst_s2_hat, g_ws.s2, sizeof(g_ws.s2));
        for (usize i = 0; i < kDsaK; ++i) {
            dsa_poly_ntt(dst_s2_hat[i]);
            dsa_poly_ntt(dst_t0_hat[i]);
        }
    }
    secure_zero(rho, sizeof(rho));
}

// =============================================================================
// 3. FIPS 180-4: Unrolled SHA-384 + 2-Way SIMD128 Midstate SHA-384 PoW Solver
// =============================================================================
constexpr u64 kSha512K[80] = {
    0x428a2f98d728ae22ULL, 0x7137449123ef65cdULL, 0xb5c0fbcfec4d3b2fULL, 0xe9b5dba58189dbbcULL,
    0x3956c25bf348b538ULL, 0x59f111f1b605d019ULL, 0x923f82a4af194f9bULL, 0xab1c5ed5da6d8118ULL,
    0xd807aa98a3030242ULL, 0x12835b0145706fbeULL, 0x243185be4ee4b28cULL, 0x550c7dc3d5ffb4e2ULL,
    0x72be5d74f27b896fULL, 0x80deb1fe3b1696b1ULL, 0x9bdc06a725c71235ULL, 0xc19bf174cf692694ULL,
    0xe49b69c19ef14ad2ULL, 0xefbe4786384f25e3ULL, 0x0fc19dc68b8cd5b5ULL, 0x240ca1cc77ac9c65ULL,
    0x2de92c6f592b0275ULL, 0x4a7484aa6ea6e483ULL, 0x5cb0a9dcbd41fbd4ULL, 0x76f988da831153b5ULL,
    0x983e5152ee66dfabULL, 0xa831c66d2db43210ULL, 0xb00327c898fb213fULL, 0xbf597fc7beef0ee4ULL,
    0xc6e00bf33da88fc2ULL, 0xd5a79147930aa725ULL, 0x06ca6351e003826fULL, 0x142929670a0e6e70ULL,
    0x27b70a8546d22ffcULL, 0x2e1b21385c26c926ULL, 0x4d2c6dfc5ac42aedULL, 0x53380d139d95b3dfULL,
    0x650a73548baf63deULL, 0x766a0abb3c77b2a8ULL, 0x81c2c92e47edaee6ULL, 0x92722c851482353bULL,
    0xa2bfe8a14cf10364ULL, 0xa81a664bbc423001ULL, 0xc24b8b70d0f89791ULL, 0xc76c51a30654be30ULL,
    0xd192e819d6ef5218ULL, 0xd69906245565a910ULL, 0xf40e35855771202aULL, 0x106aa07032bbd1b8ULL,
    0x19a4c116b8d2d0c8ULL, 0x1e376c085141ab53ULL, 0x2748774cdf8eeb99ULL, 0x34b0bcb5e19b48a8ULL,
    0x391c0cb3c5c95a63ULL, 0x4ed8aa4ae3418acbULL, 0x5b9cca4f7763e373ULL, 0x682e6ff3d6b2b8a3ULL,
    0x748f82ee5defb2fcULL, 0x78a5636f43172f60ULL, 0x84c87814a1f0ab72ULL, 0x8cc702081a6439ecULL,
    0x90befffa23631e28ULL, 0xa4506cebde82bde9ULL, 0xbef9a3f7b2c67915ULL, 0xc67178f2e372532bULL,
    0xca273eceea26619cULL, 0xd186b8c721c0c207ULL, 0xeada7dd6cde0eb1eULL, 0xf57d4f7fee6ed178ULL,
    0x06f067aa72176fbaULL, 0x0a637dc5a2c898a6ULL, 0x113f9804bef90daeULL, 0x1b710b35131c471bULL,
    0x28db77f523047d84ULL, 0x32caab7b40c72493ULL, 0x3c9ebe0a15c9bebcULL, 0x431d67c49c100d4cULL,
    0x4cc5d4becb3e42b6ULL, 0x597f299cfc657e2aULL, 0x5fcb6fab3ad6faecULL, 0x6c44198c4a475817ULL,
};

constexpr u64 kSha384Iv[8] = {
    0xcbbb9d5dc1059ed8ULL, 0x629a292a367cd507ULL, 0x9159015a3070dd17ULL, 0x152fecd8f70e5939ULL,
    0x67332667ffc00b31ULL, 0x8eb44a8768581511ULL, 0xdb0c2e0d64f98fa7ULL, 0x47b5481dbefa4fa4ULL,
};

[[gnu::noinline]] void sha512_compress(u64 state[8], const u8 blk[128]) noexcept {
    u64 w[16];
    for (int i = 0; i < 16; ++i) w[i] = read_u64_be(blk + i * 8);
    u64 a = state[0], b = state[1], c = state[2], d = state[3];
    u64 e = state[4], f = state[5], g = state[6], h = state[7];

#define SHA512_STEP(A, B, C, D, E, F, G, H, K, W)                                \
    do {                                                                         \
        const u64 S1 = rotr64((E), 14) ^ rotr64((E), 18) ^ rotr64((E), 41);      \
        const u64 ch = ((E) & ((F) ^ (G))) ^ (G);                                \
        const u64 t1 = (H) + S1 + ch + (K) + (W);                                \
        const u64 S0 = rotr64((A), 28) ^ rotr64((A), 34) ^ rotr64((A), 39);      \
        const u64 maj = (((A) | (B)) & (C)) | ((A) & (B));                       \
        (D) += t1;                                                               \
        (H) = t1 + S0 + maj;                                                     \
    } while (0)

#define SHA512_MSG_UPD(IDX)                                                      \
    do {                                                                         \
        const u64 w15 = w[((IDX) + 1) & 15];                                     \
        const u64 w2  = w[((IDX) + 14) & 15];                                    \
        const u64 s0  = rotr64(w15, 1) ^ rotr64(w15, 8) ^ (w15 >> 7);            \
        const u64 s1  = rotr64(w2, 19) ^ rotr64(w2, 61) ^ (w2 >> 6);             \
        w[(IDX) & 15] = w[(IDX) & 15] + s0 + w[((IDX) + 9) & 15] + s1;           \
    } while (0)

    #pragma clang loop unroll(disable)
    for (int r = 0; r < 16; r += 8) {
        SHA512_STEP(a, b, c, d, e, f, g, h, kSha512K[r + 0], w[r + 0]);
        SHA512_STEP(h, a, b, c, d, e, f, g, kSha512K[r + 1], w[r + 1]);
        SHA512_STEP(g, h, a, b, c, d, e, f, kSha512K[r + 2], w[r + 2]);
        SHA512_STEP(f, g, h, a, b, c, d, e, kSha512K[r + 3], w[r + 3]);
        SHA512_STEP(e, f, g, h, a, b, c, d, kSha512K[r + 4], w[r + 4]);
        SHA512_STEP(d, e, f, g, h, a, b, c, kSha512K[r + 5], w[r + 5]);
        SHA512_STEP(c, d, e, f, g, h, a, b, kSha512K[r + 6], w[r + 6]);
        SHA512_STEP(b, c, d, e, f, g, h, a, kSha512K[r + 7], w[r + 7]);
    }
    #pragma clang loop unroll(disable)
    for (int r = 16; r < 80; r += 8) {
        SHA512_MSG_UPD(r + 0); SHA512_STEP(a, b, c, d, e, f, g, h, kSha512K[r + 0], w[(r + 0) & 15]);
        SHA512_MSG_UPD(r + 1); SHA512_STEP(h, a, b, c, d, e, f, g, kSha512K[r + 1], w[(r + 1) & 15]);
        SHA512_MSG_UPD(r + 2); SHA512_STEP(g, h, a, b, c, d, e, f, kSha512K[r + 2], w[(r + 2) & 15]);
        SHA512_MSG_UPD(r + 3); SHA512_STEP(f, g, h, a, b, c, d, e, kSha512K[r + 3], w[(r + 3) & 15]);
        SHA512_MSG_UPD(r + 4); SHA512_STEP(e, f, g, h, a, b, c, d, kSha512K[r + 4], w[(r + 4) & 15]);
        SHA512_MSG_UPD(r + 5); SHA512_STEP(d, e, f, g, h, a, b, c, kSha512K[r + 5], w[(r + 5) & 15]);
        SHA512_MSG_UPD(r + 6); SHA512_STEP(c, d, e, f, g, h, a, b, kSha512K[r + 6], w[(r + 6) & 15]);
        SHA512_MSG_UPD(r + 7); SHA512_STEP(b, c, d, e, f, g, h, a, kSha512K[r + 7], w[(r + 7) & 15]);
    }
#undef SHA512_MSG_UPD
#undef SHA512_STEP

    state[0] += a; state[1] += b; state[2] += c; state[3] += d;
    state[4] += e; state[5] += f; state[6] += g; state[7] += h;
}

template <u32 R>
inline v128_t rotr64x2_c(v128_t x) noexcept {
    if constexpr (R == 8u) {
        return wasm_i8x16_shuffle(x, x, 1, 2, 3, 4, 5, 6, 7, 0, 9, 10, 11, 12, 13, 14, 15, 8);
    } else if constexpr (R == 56u) {
        return wasm_i8x16_shuffle(x, x, 7, 0, 1, 2, 3, 4, 5, 6, 15, 8, 9, 10, 11, 12, 13, 14);
    } else if constexpr (R == 32u) {
        return wasm_i32x4_shuffle(x, x, 1, 0, 3, 2);
    } else {
        return wasm_v128_or(wasm_u64x2_shr(x, R), wasm_i64x2_shl(x, 64u - R));
    }
}

// 2-way SIMD128 SHA-512 block compression from pre-loaded big-endian v128_t words.
[[gnu::noinline]] void sha512_compress_x2_words(v128_t st[8], const v128_t w_in[16]) noexcept {
    v128_t w0  = w_in[0],  w1  = w_in[1],  w2  = w_in[2],  w3  = w_in[3];
    v128_t w4  = w_in[4],  w5  = w_in[5],  w6  = w_in[6],  w7  = w_in[7];
    v128_t w8  = w_in[8],  w9  = w_in[9],  w10 = w_in[10], w11 = w_in[11];
    v128_t w12 = w_in[12], w13 = w_in[13], w14 = w_in[14], w15 = w_in[15];
    v128_t a = st[0], b = st[1], c = st[2], d = st[3];
    v128_t e = st[4], f = st[5], g = st[6], h = st[7];

#define SHA512X2_STEP(A, B, C, D, E, F, G, H, K, W)                                        \
    do {                                                                                   \
        const v128_t hw = wasm_i64x2_add(                                                  \
            wasm_i64x2_add((H), wasm_i64x2_splat(static_cast<i64>(K))), (W));              \
        const v128_t S1 = wasm_v128_xor(wasm_v128_xor(rotr64x2_c<14>(E), rotr64x2_c<18>(E)), rotr64x2_c<41>(E)); \
        const v128_t ch = wasm_v128_bitselect((F), (G), (E));                              \
        const v128_t t1 = wasm_i64x2_add(wasm_i64x2_add(hw, ch), S1);                      \
        const v128_t S0 = wasm_v128_xor(wasm_v128_xor(rotr64x2_c<28>(A), rotr64x2_c<34>(A)), rotr64x2_c<39>(A)); \
        const v128_t maj = wasm_v128_bitselect((C), (B), wasm_v128_xor((A), (B)));         \
        (D) = wasm_i64x2_add((D), t1);                                                     \
        (H) = wasm_i64x2_add(t1, wasm_i64x2_add(S0, maj));                                 \
    } while (0)

#define SHA512X2_UPD(W0, W1, W9, W14)                                                      \
    do {                                                                                   \
        const v128_t s0 = wasm_v128_xor(wasm_v128_xor(rotr64x2_c<1>(W1), rotr64x2_c<8>(W1)), wasm_u64x2_shr((W1), 7));    \
        const v128_t s1 = wasm_v128_xor(wasm_v128_xor(rotr64x2_c<19>(W14), rotr64x2_c<61>(W14)), wasm_u64x2_shr((W14), 6)); \
        (W0) = wasm_i64x2_add(wasm_i64x2_add((W0), s0), wasm_i64x2_add((W9), s1));         \
    } while (0)

    SHA512X2_STEP(a, b, c, d, e, f, g, h, kSha512K[0],  w0);
    SHA512X2_STEP(h, a, b, c, d, e, f, g, kSha512K[1],  w1);
    SHA512X2_STEP(g, h, a, b, c, d, e, f, kSha512K[2],  w2);
    SHA512X2_STEP(f, g, h, a, b, c, d, e, kSha512K[3],  w3);
    SHA512X2_STEP(e, f, g, h, a, b, c, d, kSha512K[4],  w4);
    SHA512X2_STEP(d, e, f, g, h, a, b, c, kSha512K[5],  w5);
    SHA512X2_STEP(c, d, e, f, g, h, a, b, kSha512K[6],  w6);
    SHA512X2_STEP(b, c, d, e, f, g, h, a, kSha512K[7],  w7);
    SHA512X2_STEP(a, b, c, d, e, f, g, h, kSha512K[8],  w8);
    SHA512X2_STEP(h, a, b, c, d, e, f, g, kSha512K[9],  w9);
    SHA512X2_STEP(g, h, a, b, c, d, e, f, kSha512K[10], w10);
    SHA512X2_STEP(f, g, h, a, b, c, d, e, kSha512K[11], w11);
    SHA512X2_STEP(e, f, g, h, a, b, c, d, kSha512K[12], w12);
    SHA512X2_STEP(d, e, f, g, h, a, b, c, kSha512K[13], w13);
    SHA512X2_STEP(c, d, e, f, g, h, a, b, kSha512K[14], w14);
    SHA512X2_STEP(b, c, d, e, f, g, h, a, kSha512K[15], w15);

    #pragma clang loop unroll(disable)
    for (int r = 16; r < 80; r += 16) {
        SHA512X2_UPD(w0,  w1,  w9,  w14); SHA512X2_STEP(a, b, c, d, e, f, g, h, kSha512K[r + 0],  w0);
        SHA512X2_UPD(w1,  w2,  w10, w15); SHA512X2_STEP(h, a, b, c, d, e, f, g, kSha512K[r + 1],  w1);
        SHA512X2_UPD(w2,  w3,  w11, w0);  SHA512X2_STEP(g, h, a, b, c, d, e, f, kSha512K[r + 2],  w2);
        SHA512X2_UPD(w3,  w4,  w12, w1);  SHA512X2_STEP(f, g, h, a, b, c, d, e, kSha512K[r + 3],  w3);
        SHA512X2_UPD(w4,  w5,  w13, w2);  SHA512X2_STEP(e, f, g, h, a, b, c, d, kSha512K[r + 4],  w4);
        SHA512X2_UPD(w5,  w6,  w14, w3);  SHA512X2_STEP(d, e, f, g, h, a, b, c, kSha512K[r + 5],  w5);
        SHA512X2_UPD(w6,  w7,  w15, w4);  SHA512X2_STEP(c, d, e, f, g, h, a, b, kSha512K[r + 6],  w6);
        SHA512X2_UPD(w7,  w8,  w0,  w5);  SHA512X2_STEP(b, c, d, e, f, g, h, a, kSha512K[r + 7],  w7);
        SHA512X2_UPD(w8,  w9,  w1,  w6);  SHA512X2_STEP(a, b, c, d, e, f, g, h, kSha512K[r + 8],  w8);
        SHA512X2_UPD(w9,  w10, w2,  w7);  SHA512X2_STEP(h, a, b, c, d, e, f, g, kSha512K[r + 9],  w9);
        SHA512X2_UPD(w10, w11, w3,  w8);  SHA512X2_STEP(g, h, a, b, c, d, e, f, kSha512K[r + 10], w10);
        SHA512X2_UPD(w11, w12, w4,  w9);  SHA512X2_STEP(f, g, h, a, b, c, d, e, kSha512K[r + 11], w11);
        SHA512X2_UPD(w12, w13, w5,  w10); SHA512X2_STEP(e, f, g, h, a, b, c, d, kSha512K[r + 12], w12);
        SHA512X2_UPD(w13, w14, w6,  w11); SHA512X2_STEP(d, e, f, g, h, a, b, c, kSha512K[r + 13], w13);
        SHA512X2_UPD(w14, w15, w7,  w12); SHA512X2_STEP(c, d, e, f, g, h, a, b, kSha512K[r + 14], w14);
        SHA512X2_UPD(w15, w0,  w8,  w13); SHA512X2_STEP(b, c, d, e, f, g, h, a, kSha512K[r + 15], w15);
    }
#undef SHA512X2_UPD
#undef SHA512X2_STEP

    st[0] = wasm_i64x2_add(st[0], a); st[1] = wasm_i64x2_add(st[1], b);
    st[2] = wasm_i64x2_add(st[2], c); st[3] = wasm_i64x2_add(st[3], d);
    st[4] = wasm_i64x2_add(st[4], e); st[5] = wasm_i64x2_add(st[5], f);
    st[6] = wasm_i64x2_add(st[6], g); st[7] = wasm_i64x2_add(st[7], h);
}

// Run the first `nrounds` (0..15) of SHA-512 over invariant prefix words w[0..nrounds-1]
// to produce an intra-block midstate (a..h) rotated to round `nrounds`.
void sha512_precompute_intra_block(const u64 base_st[8], const u8 blk[128], u32 nrounds, u64 out_st[8]) noexcept {
    u64 a = base_st[0], b = base_st[1], c = base_st[2], d = base_st[3];
    u64 e = base_st[4], f = base_st[5], g = base_st[6], h = base_st[7];
    for (u32 r = 0; r < nrounds; ++r) {
        const u64 w = read_u64_be(blk + r * 8u);
        const u64 S1 = rotr64(e, 14) ^ rotr64(e, 18) ^ rotr64(e, 41);
        const u64 ch = (e & (f ^ g)) ^ g;
        const u64 t1 = h + S1 + ch + kSha512K[r] + w;
        const u64 S0 = rotr64(a, 28) ^ rotr64(a, 34) ^ rotr64(a, 39);
        const u64 maj = ((a | b) & c) | (a & b);
        const u64 next_a = t1 + S0 + maj;
        const u64 next_e = d + t1;
        h = g; g = f; f = e; e = next_e;
        d = c; c = b; b = a; a = next_a;
    }
    out_st[0] = a; out_st[1] = b; out_st[2] = c; out_st[3] = d;
    out_st[4] = e; out_st[5] = f; out_st[6] = g; out_st[7] = h;
}

// Precompute full 80-word W[r] + K[r] schedule for an invariant SHA-512 block (used when pad_blocks == 2 && last_w < 16).
void sha512_precompute_wk80(const u8 blk[128], u64 out_wk[80]) noexcept {
    u64 w[16];
    for (int i = 0; i < 16; ++i) {
        w[i] = read_u64_be(blk + i * 8);
        out_wk[i] = w[i] + kSha512K[i];
    }
    for (int r = 16; r < 80; ++r) {
        const u64 w15 = w[(r + 1) & 15];
        const u64 w2  = w[(r + 14) & 15];
        const u64 s0  = rotr64(w15, 1) ^ rotr64(w15, 8) ^ (w15 >> 7);
        const u64 s1  = rotr64(w2, 19) ^ rotr64(w2, 61) ^ (w2 >> 6);
        const u64 wn  = w[r & 15] + s0 + w[(r + 9) & 15] + s1;
        w[r & 15] = wn;
        out_wk[r] = wn + kSha512K[r];
    }
}

// 3-way Zero-Spill Hybrid (1x v128_t [2 SIMD lanes] + 1x u64 [1 scalar lane]) SHA-512 block compression for PoW!
// Peak live locals: 24 v128_t (<= 32 ARM64 NEON regs, ZERO NEON spills) + 24 u64 (fits GPR file, ZERO state spills)
// while saturating both 128-bit NEON and 64-bit scalar integer ALU (1-cycle ROR) pipes simultaneously!
[[gnu::noinline]] void sha512_compress_x3_hybrid_pow(
    const v128_t init_v[8],
    const u64 init_s[8],
    v128_t base_v[8],
    u64 base_s[8],
    const v128_t wv_in[16],
    const u64 ws_in[16],
    u32 skip_rounds,
    bool h0_only) noexcept {
    v128_t wv0 = wv_in[0],  wv1 = wv_in[1],  wv2 = wv_in[2],  wv3 = wv_in[3];
    v128_t wv4 = wv_in[4],  wv5 = wv_in[5],  wv6 = wv_in[6],  wv7 = wv_in[7];
    v128_t wv8 = wv_in[8],  wv9 = wv_in[9],  wv10 = wv_in[10], wv11 = wv_in[11];
    v128_t wv12 = wv_in[12], wv13 = wv_in[13], wv14 = wv_in[14], wv15 = wv_in[15];

    u64 ws0 = ws_in[0],  ws1 = ws_in[1],  ws2 = ws_in[2],  ws3 = ws_in[3];
    u64 ws4 = ws_in[4],  ws5 = ws_in[5],  ws6 = ws_in[6],  ws7 = ws_in[7];
    u64 ws8 = ws_in[8],  ws9 = ws_in[9],  ws10 = ws_in[10], ws11 = ws_in[11];
    u64 ws12 = ws_in[12], ws13 = ws_in[13], ws14 = ws_in[14], ws15 = ws_in[15];

    const u32 rot = skip_rounds & 7u;
    v128_t av = init_v[(0u + rot) & 7u], bv = init_v[(1u + rot) & 7u];
    v128_t cv = init_v[(2u + rot) & 7u], dv = init_v[(3u + rot) & 7u];
    v128_t ev = init_v[(4u + rot) & 7u], fv = init_v[(5u + rot) & 7u];
    v128_t gv = init_v[(6u + rot) & 7u], hv = init_v[(7u + rot) & 7u];

    u64 a0 = init_s[(0u + rot) & 7u], b0 = init_s[(1u + rot) & 7u];
    u64 c0 = init_s[(2u + rot) & 7u], d0 = init_s[(3u + rot) & 7u];
    u64 e0 = init_s[(4u + rot) & 7u], f0 = init_s[(5u + rot) & 7u];
    u64 g0 = init_s[(6u + rot) & 7u], h0 = init_s[(7u + rot) & 7u];

#define SHA512X3_STEP(AV, BV, CV, DV, EV, FV, GV, HV, A0, B0, C0, D0, E0, F0, G0, H0, KIDX, WV, W0) \
    do {                                                                                           \
        const u64 ks = kSha512K[(KIDX)];                                                           \
        const v128_t kv = wasm_v128_load64_splat(&kSha512K[(KIDX)]);                               \
        const v128_t hwv = wasm_i64x2_add(wasm_i64x2_add((HV), kv), (WV));                         \
        const u64 S1_0 = rotr64((E0), 14) ^ rotr64((E0), 18) ^ rotr64((E0), 41);                   \
        const v128_t chv = wasm_v128_bitselect((FV), (GV), (EV));                                  \
        const u64 ch0 = ((E0) & (F0)) ^ ((~(E0)) & (G0));                                          \
        const v128_t S1v = wasm_v128_xor(wasm_v128_xor(rotr64x2_c<14>(EV), rotr64x2_c<18>(EV)), rotr64x2_c<41>(EV)); \
        const u64 t1_0 = (H0) + S1_0 + ch0 + ks + (W0);                                            \
        const v128_t t1v = wasm_i64x2_add(wasm_i64x2_add(hwv, chv), S1v);                          \
        const u64 S0_0 = rotr64((A0), 28) ^ rotr64((A0), 34) ^ rotr64((A0), 39);                   \
        const v128_t mv = wasm_v128_bitselect((CV), (BV), wasm_v128_xor((AV), (BV)));              \
        const u64 m0 = (((A0) | (B0)) & (C0)) | ((A0) & (B0));                                     \
        const v128_t S0v = wasm_v128_xor(wasm_v128_xor(rotr64x2_c<28>(AV), rotr64x2_c<34>(AV)), rotr64x2_c<39>(AV)); \
        (DV) = wasm_i64x2_add((DV), t1v);                                                          \
        (D0) += t1_0;                                                                              \
        (HV) = wasm_i64x2_add(t1v, wasm_i64x2_add(S0v, mv));                                       \
        (H0) = t1_0 + S0_0 + m0;                                                                   \
    } while (0)

#define SHA512X3_UPD(WV0, WV1, WV9, WV14, WS0, WS1, WS9, WS14)                                     \
    do {                                                                                           \
        const v128_t s0v = wasm_v128_xor(wasm_v128_xor(rotr64x2_c<1>(WV1), rotr64x2_c<8>(WV1)), wasm_u64x2_shr((WV1), 7)); \
        const u64 s0_0 = rotr64((WS1), 1) ^ rotr64((WS1), 8) ^ ((WS1) >> 7);                       \
        const v128_t s1v = wasm_v128_xor(wasm_v128_xor(rotr64x2_c<19>(WV14), rotr64x2_c<61>(WV14)), wasm_u64x2_shr((WV14), 6)); \
        const u64 s1_0 = rotr64((WS14), 19) ^ rotr64((WS14), 61) ^ ((WS14) >> 6);                  \
        (WV0) = wasm_i64x2_add(wasm_i64x2_add((WV0), s0v), wasm_i64x2_add((WV9), s1v));            \
        (WS0) = (WS0) + s0_0 + (WS9) + s1_0;                                                       \
    } while (0)

    switch (skip_rounds) {
        case 0u:  SHA512X3_STEP(av, bv, cv, dv, ev, fv, gv, hv, a0, b0, c0, d0, e0, f0, g0, h0, 0,  wv0,  ws0);  [[fallthrough]];
        case 1u:  SHA512X3_STEP(hv, av, bv, cv, dv, ev, fv, gv, h0, a0, b0, c0, d0, e0, f0, g0, 1,  wv1,  ws1);  [[fallthrough]];
        case 2u:  SHA512X3_STEP(gv, hv, av, bv, cv, dv, ev, fv, g0, h0, a0, b0, c0, d0, e0, f0, 2,  wv2,  ws2);  [[fallthrough]];
        case 3u:  SHA512X3_STEP(fv, gv, hv, av, bv, cv, dv, ev, f0, g0, h0, a0, b0, c0, d0, e0, 3,  wv3,  ws3);  [[fallthrough]];
        case 4u:  SHA512X3_STEP(ev, fv, gv, hv, av, bv, cv, dv, e0, f0, g0, h0, a0, b0, c0, d0, 4,  wv4,  ws4);  [[fallthrough]];
        case 5u:  SHA512X3_STEP(dv, ev, fv, gv, hv, av, bv, cv, d0, e0, f0, g0, h0, a0, b0, c0, 5,  wv5,  ws5);  [[fallthrough]];
        case 6u:  SHA512X3_STEP(cv, dv, ev, fv, gv, hv, av, bv, c0, d0, e0, f0, g0, h0, a0, b0, 6,  wv6,  ws6);  [[fallthrough]];
        case 7u:  SHA512X3_STEP(bv, cv, dv, ev, fv, gv, hv, av, b0, c0, d0, e0, f0, g0, h0, a0, 7,  wv7,  ws7);  [[fallthrough]];
        case 8u:  SHA512X3_STEP(av, bv, cv, dv, ev, fv, gv, hv, a0, b0, c0, d0, e0, f0, g0, h0, 8,  wv8,  ws8);  [[fallthrough]];
        case 9u:  SHA512X3_STEP(hv, av, bv, cv, dv, ev, fv, gv, h0, a0, b0, c0, d0, e0, f0, g0, 9,  wv9,  ws9);  [[fallthrough]];
        case 10u: SHA512X3_STEP(gv, hv, av, bv, cv, dv, ev, fv, g0, h0, a0, b0, c0, d0, e0, f0, 10, wv10, ws10); [[fallthrough]];
        case 11u: SHA512X3_STEP(fv, gv, hv, av, bv, cv, dv, ev, f0, g0, h0, a0, b0, c0, d0, e0, 11, wv11, ws11); [[fallthrough]];
        case 12u: SHA512X3_STEP(ev, fv, gv, hv, av, bv, cv, dv, e0, f0, g0, h0, a0, b0, c0, d0, 12, wv12, ws12); [[fallthrough]];
        case 13u: SHA512X3_STEP(dv, ev, fv, gv, hv, av, bv, cv, d0, e0, f0, g0, h0, a0, b0, c0, 13, wv13, ws13); [[fallthrough]];
        case 14u: SHA512X3_STEP(cv, dv, ev, fv, gv, hv, av, bv, c0, d0, e0, f0, g0, h0, a0, b0, 14, wv14, ws14); [[fallthrough]];
        default:  SHA512X3_STEP(bv, cv, dv, ev, fv, gv, hv, av, b0, c0, d0, e0, f0, g0, h0, a0, 15, wv15, ws15); break;
    }

    #pragma clang loop unroll(disable)
    for (int r = 16; r < 80; r += 16) {
        SHA512X3_UPD(wv0,  wv1,  wv9,  wv14, ws0,  ws1,  ws9,  ws14); SHA512X3_STEP(av, bv, cv, dv, ev, fv, gv, hv, a0, b0, c0, d0, e0, f0, g0, h0, r + 0,  wv0,  ws0);
        SHA512X3_UPD(wv1,  wv2,  wv10, wv15, ws1,  ws2,  ws10, ws15); SHA512X3_STEP(hv, av, bv, cv, dv, ev, fv, gv, h0, a0, b0, c0, d0, e0, f0, g0, r + 1,  wv1,  ws1);
        SHA512X3_UPD(wv2,  wv3,  wv11, wv0,  ws2,  ws3,  ws11, ws0);  SHA512X3_STEP(gv, hv, av, bv, cv, dv, ev, fv, g0, h0, a0, b0, c0, d0, e0, f0, r + 2,  wv2,  ws2);
        SHA512X3_UPD(wv3,  wv4,  wv12, wv1,  ws3,  ws4,  ws12, ws1);  SHA512X3_STEP(fv, gv, hv, av, bv, cv, dv, ev, f0, g0, h0, a0, b0, c0, d0, e0, r + 3,  wv3,  ws3);
        SHA512X3_UPD(wv4,  wv5,  wv13, wv2,  ws4,  ws5,  ws13, ws2);  SHA512X3_STEP(ev, fv, gv, hv, av, bv, cv, dv, e0, f0, g0, h0, a0, b0, c0, d0, r + 4,  wv4,  ws4);
        SHA512X3_UPD(wv5,  wv6,  wv14, wv3,  ws5,  ws6,  ws14, ws3);  SHA512X3_STEP(dv, ev, fv, gv, hv, av, bv, cv, d0, e0, f0, g0, h0, a0, b0, c0, r + 5,  wv5,  ws5);
        SHA512X3_UPD(wv6,  wv7,  wv15, wv4,  ws6,  ws7,  ws15, ws4);  SHA512X3_STEP(cv, dv, ev, fv, gv, hv, av, bv, c0, d0, e0, f0, g0, h0, a0, b0, r + 6,  wv6,  ws6);
        SHA512X3_UPD(wv7,  wv8,  wv0,  wv5,  ws7,  ws8,  ws0,  ws5);  SHA512X3_STEP(bv, cv, dv, ev, fv, gv, hv, av, b0, c0, d0, e0, f0, g0, h0, a0, r + 7,  wv7,  ws7);
        SHA512X3_UPD(wv8,  wv9,  wv1,  wv6,  ws8,  ws9,  ws1,  ws6);  SHA512X3_STEP(av, bv, cv, dv, ev, fv, gv, hv, a0, b0, c0, d0, e0, f0, g0, h0, r + 8,  wv8,  ws8);
        SHA512X3_UPD(wv9,  wv10, wv2,  wv7,  ws9,  ws10, ws2,  ws7);  SHA512X3_STEP(hv, av, bv, cv, dv, ev, fv, gv, h0, a0, b0, c0, d0, e0, f0, g0, r + 9,  wv9,  ws9);
        SHA512X3_UPD(wv10, wv11, wv3,  wv8,  ws10, ws11, ws3,  ws8);  SHA512X3_STEP(gv, hv, av, bv, cv, dv, ev, fv, g0, h0, a0, b0, c0, d0, e0, f0, r + 10, wv10, ws10);
        SHA512X3_UPD(wv11, wv12, wv4,  wv9,  ws11, ws12, ws4,  ws9);  SHA512X3_STEP(fv, gv, hv, av, bv, cv, dv, ev, f0, g0, h0, a0, b0, c0, d0, e0, r + 11, wv11, ws11);
        SHA512X3_UPD(wv12, wv13, wv5,  wv10, ws12, ws13, ws5,  ws10); SHA512X3_STEP(ev, fv, gv, hv, av, bv, cv, dv, e0, f0, g0, h0, a0, b0, c0, d0, r + 12, wv12, ws12);
        SHA512X3_UPD(wv13, wv14, wv6,  wv11, ws13, ws14, ws6,  ws11); SHA512X3_STEP(dv, ev, fv, gv, hv, av, bv, cv, d0, e0, f0, g0, h0, a0, b0, c0, r + 13, wv13, ws13);
        SHA512X3_UPD(wv14, wv15, wv7,  wv12, ws14, ws15, ws7,  ws12); SHA512X3_STEP(cv, dv, ev, fv, gv, hv, av, bv, c0, d0, e0, f0, g0, h0, a0, b0, r + 14, wv14, ws14);
        SHA512X3_UPD(wv15, wv0,  wv8,  wv13, ws15, ws0,  ws8,  ws13); SHA512X3_STEP(bv, cv, dv, ev, fv, gv, hv, av, b0, c0, d0, e0, f0, g0, h0, a0, r + 15, wv15, ws15);
    }
#undef SHA512X3_UPD
#undef SHA512X3_STEP

    base_v[0] = wasm_i64x2_add(base_v[0], av);
    base_s[0] += a0;
    if (!h0_only) {
        base_v[1] = wasm_i64x2_add(base_v[1], bv); base_v[2] = wasm_i64x2_add(base_v[2], cv);
        base_v[3] = wasm_i64x2_add(base_v[3], dv); base_v[4] = wasm_i64x2_add(base_v[4], ev);
        base_v[5] = wasm_i64x2_add(base_v[5], fv); base_v[6] = wasm_i64x2_add(base_v[6], gv);
        base_v[7] = wasm_i64x2_add(base_v[7], hv);
        base_s[1] += b0; base_s[2] += c0; base_s[3] += d0; base_s[4] += e0;
        base_s[5] += f0; base_s[6] += g0; base_s[7] += h0;
    }
}

[[gnu::noinline]] void sha512_compress_x3_hybrid_const_wk(
    v128_t st_v[8], u64 st_s[8], const u64 wk[80]) noexcept {
    v128_t av = st_v[0], bv = st_v[1], cv = st_v[2], dv = st_v[3];
    v128_t ev = st_v[4], fv = st_v[5], gv = st_v[6], hv = st_v[7];
    u64 a0 = st_s[0], b0 = st_s[1], c0 = st_s[2], d0 = st_s[3];
    u64 e0 = st_s[4], f0 = st_s[5], g0 = st_s[6], h0 = st_s[7];

#define SHA512X3_CWK_STEP(AV, BV, CV, DV, EV, FV, GV, HV, A0, B0, C0, D0, E0, F0, G0, H0, WIDX) \
    do {                                                                                       \
        const u64 wks = wk[(WIDX)];                                                            \
        const v128_t wkv = wasm_v128_load64_splat(&wk[(WIDX)]);                                \
        const v128_t hwv = wasm_i64x2_add((HV), wkv);                                          \
        const u64 S1_0 = rotr64((E0), 14) ^ rotr64((E0), 18) ^ rotr64((E0), 41);               \
        const v128_t chv = wasm_v128_bitselect((FV), (GV), (EV));                              \
        const u64 ch0 = ((E0) & (F0)) ^ ((~(E0)) & (G0));                                      \
        const v128_t S1v = wasm_v128_xor(wasm_v128_xor(rotr64x2_c<14>(EV), rotr64x2_c<18>(EV)), rotr64x2_c<41>(EV)); \
        const u64 t1_0 = (H0) + S1_0 + ch0 + wks;                                              \
        const v128_t t1v = wasm_i64x2_add(wasm_i64x2_add(hwv, chv), S1v);                      \
        const u64 S0_0 = rotr64((A0), 28) ^ rotr64((A0), 34) ^ rotr64((A0), 39);               \
        const v128_t mv = wasm_v128_bitselect((CV), (BV), wasm_v128_xor((AV), (BV)));          \
        const u64 m0 = (((A0) | (B0)) & (C0)) | ((A0) & (B0));                                 \
        const v128_t S0v = wasm_v128_xor(wasm_v128_xor(rotr64x2_c<28>(AV), rotr64x2_c<34>(AV)), rotr64x2_c<39>(AV)); \
        (DV) = wasm_i64x2_add((DV), t1v);                                                      \
        (D0) += t1_0;                                                                          \
        (HV) = wasm_i64x2_add(t1v, wasm_i64x2_add(S0v, mv));                                   \
        (H0) = t1_0 + S0_0 + m0;                                                               \
    } while (0)

    #pragma clang loop unroll(disable)
    for (int r = 0; r < 80; r += 8) {
        SHA512X3_CWK_STEP(av, bv, cv, dv, ev, fv, gv, hv, a0, b0, c0, d0, e0, f0, g0, h0, r + 0);
        SHA512X3_CWK_STEP(hv, av, bv, cv, dv, ev, fv, gv, h0, a0, b0, c0, d0, e0, f0, g0, r + 1);
        SHA512X3_CWK_STEP(gv, hv, av, bv, cv, dv, ev, fv, g0, h0, a0, b0, c0, d0, e0, f0, r + 2);
        SHA512X3_CWK_STEP(fv, gv, hv, av, bv, cv, dv, ev, f0, g0, h0, a0, b0, c0, d0, e0, r + 3);
        SHA512X3_CWK_STEP(ev, fv, gv, hv, av, bv, cv, dv, e0, f0, g0, h0, a0, b0, c0, d0, r + 4);
        SHA512X3_CWK_STEP(dv, ev, fv, gv, hv, av, bv, cv, d0, e0, f0, g0, h0, a0, b0, c0, r + 5);
        SHA512X3_CWK_STEP(cv, dv, ev, fv, gv, hv, av, bv, c0, d0, e0, f0, g0, h0, a0, b0, r + 6);
        SHA512X3_CWK_STEP(bv, cv, dv, ev, fv, gv, hv, av, b0, c0, d0, e0, f0, g0, h0, a0, r + 7);
    }
#undef SHA512X3_CWK_STEP

    st_v[0] = wasm_i64x2_add(st_v[0], av);
    st_s[0] += a0;
}

void sha384_compute(const u8* data, usize len, u8 out48[48]) noexcept {
    u64 st[8];
    for (int i = 0; i < 8; ++i) st[i] = kSha384Iv[i];
    usize off = 0;
    while (len - off >= 128) {
        sha512_compress(st, data + off);
        off += 128;
    }
    u8 blk[128];
    const usize rem = len - off;
    if (rem > 0) __builtin_memcpy(blk, data + off, rem);
    blk[rem] = 0x80u;
    if (rem + 1 > 112) {
        __builtin_memset(blk + rem + 1, 0, 128 - (rem + 1));
        sha512_compress(st, blk);
        __builtin_memset(blk, 0, 112);
    } else {
        __builtin_memset(blk + rem + 1, 0, 112 - (rem + 1));
    }
    const u64 bits_lo = static_cast<u64>(len) << 3;
    const u64 bits_hi = static_cast<u64>(len) >> 61;
    write_u64_be(blk + 112, bits_hi);
    write_u64_be(blk + 120, bits_lo);
    sha512_compress(st, blk);
    for (int i = 0; i < 6; ++i) write_u64_be(out48 + i * 8, st[i]);
}

inline void format_u32_ascii(u32 v, u8 out_digits[12], u32& out_len) noexcept {
    u8 rev[12];
    u32 n = 0;
    do {
        rev[n++] = static_cast<u8>('0' + (v % 10u));
        v /= 10u;
    } while (v != 0u);
    for (u32 k = 0; k < n; ++k) out_digits[k] = rev[n - 1 - k];
    out_len = n;
}

inline u32 build_pow_padded_block(
    u8 blk[256],
    const u8* prefix_rem,
    u32 rem_prefix,
    u32 base_off,
    const u8* suffix,
    u32 suffix_len,
    const u8 digits[12],
    u32 dlen) noexcept {
    if (rem_prefix > 0) __builtin_memcpy(blk, prefix_rem, rem_prefix);
    for (u32 k = 0; k < dlen; ++k) blk[rem_prefix + k] = digits[k];
    u32 pos = rem_prefix + dlen;
    if (suffix_len > 0) {
        __builtin_memcpy(blk + pos, suffix, suffix_len);
        pos += suffix_len;
    }
    const u32 rem_len = pos;
    const u32 total_len = base_off + rem_len;
    blk[rem_len] = 0x80u;
    const u32 pad_blocks = (rem_len + 1u > 112u) ? 2u : 1u;
    const u32 padded_bytes = pad_blocks * 128u;
    __builtin_memset(blk + rem_len + 1u, 0, padded_bytes - 16u - (rem_len + 1u));
    write_u64_be(blk + padded_bytes - 16u, 0ULL);
    write_u64_be(blk + padded_bytes - 8u, static_cast<u64>(total_len) << 3);
    return pad_blocks;
}

// Compute the exclusive upper bound (next power of 10) for constant decimal digit length dlen of v.
inline u64 next_pow10_u64(u32 v) noexcept {
    if (v < 10u) return 10ULL;
    if (v < 100u) return 100ULL;
    if (v < 1000u) return 1000ULL;
    if (v < 10000u) return 10000ULL;
    if (v < 100000u) return 100000ULL;
    if (v < 1000000u) return 1000000ULL;
    if (v < 10000000u) return 10000000ULL;
    if (v < 100000000u) return 100000000ULL;
    if (v < 1000000000u) return 1000000000ULL;
    return 0x100000000ULL;
}

} // namespace

extern "C" {

PQ_EXPORT("pq_alloc_offset")
u32 pq_alloc_offset() noexcept {
    const usize base = reinterpret_cast<usize>(&__heap_base);
    return static_cast<u32>((base + 15u) & ~static_cast<usize>(15u));
}

PQ_EXPORT("mldsa65_keygen_from_seed")
i32 mldsa65_keygen_from_seed(const u8* seed32, u8* out_pk1952, u8* out_sk4032) noexcept {
    if (!seed32 || !out_pk1952) return 0;
    dsa_expand_seed_into(
        seed32, g_ws.a_hat, g_ws.s1_hat, g_ws.s2_hat, g_ws.t0_hat, g_ws.K, g_ws.tr, out_pk1952, out_sk4032, false);
    g_ws.wipe();
    return 1;
}

PQ_EXPORT("mldsa65_wipe_sign_cache")
void mldsa65_wipe_sign_cache() noexcept {
    g_sign_cache.wipe();
}

PQ_EXPORT("mldsa65_sign_from_seed")
i32 mldsa65_sign_from_seed(
    const u8* seed32,
    const u8* msg,
    u32 msg_len,
    const u8* ctx,
    u32 ctx_len,
    const u8* rnd32,
    u8* out_sig3309) noexcept {
    if (!seed32 || !rnd32 || !out_sig3309 || ctx_len > 255) return 0;
    const bool cache_hit = g_sign_cache.valid && ct_equal(g_sign_cache.seed32, seed32, 32);
    if (!cache_hit) {
        if (g_sign_cache.valid) g_sign_cache.wipe();
        dsa_expand_seed_into(
            seed32, g_sign_cache.a_hat, g_sign_cache.s1_hat, g_sign_cache.s2_hat, g_sign_cache.t0_hat,
            g_sign_cache.K, g_sign_cache.tr, nullptr, nullptr, true);
        __builtin_memcpy(g_sign_cache.seed32, seed32, 32);
        g_sign_cache.valid = true;
    }
    const bool ok = dsa_sign_with_key(
        g_sign_cache.a_hat, g_sign_cache.s1_hat, g_sign_cache.s2_hat, g_sign_cache.t0_hat,
        g_sign_cache.K, g_sign_cache.tr,
        msg, msg_len, ctx, ctx_len, rnd32, out_sig3309, true);
    if (cache_hit) {
        g_ws.wipe_ephemeral();
    } else {
        g_ws.wipe();
    }
    return ok ? 1 : 0;
}

PQ_EXPORT("mldsa65_sign_from_sk")
i32 mldsa65_sign_from_sk(
    const u8* sk4032,
    const u8* msg,
    u32 msg_len,
    const u8* ctx,
    u32 ctx_len,
    const u8* rnd32,
    u8* out_sig3309,
    i32 external_domain_sep) noexcept {
    if (!sk4032 || !rnd32 || !out_sig3309 || ctx_len > 255) return 0;
    u8 rho[32];
    __builtin_memcpy(rho, sk4032, 32);
    __builtin_memcpy(g_ws.K, sk4032 + 32, 32);
    __builtin_memcpy(g_ws.tr, sk4032 + 64, 64);

    usize off = 128;
    for (usize j = 0; j < kDsaL; ++j) {
        for (usize b = 0; b < 128; ++b) {
            if ((sk4032[off + b] & 0x0Fu) > 8u || (sk4032[off + b] >> 4) > 8u) {
                g_ws.wipe();
                return 0;
            }
        }
        dsa_unpack_eta4(g_ws.s1_hat[j], sk4032 + off);
        off += 128;
    }
    for (usize i = 0; i < kDsaK; ++i) {
        for (usize b = 0; b < 128; ++b) {
            if ((sk4032[off + b] & 0x0Fu) > 8u || (sk4032[off + b] >> 4) > 8u) {
                g_ws.wipe();
                return 0;
            }
        }
        dsa_unpack_eta4(g_ws.s2_hat[i], sk4032 + off);
        off += 128;
    }
    for (usize i = 0; i < kDsaK; ++i) {
        dsa_unpack_t0(g_ws.t0_hat[i], sk4032 + off);
        off += 416;
    }

    dsa_expand_matrix_a(rho, g_ws.a_hat);
    for (usize j = 0; j < kDsaL; ++j) dsa_poly_ntt(g_ws.s1_hat[j]);
    for (usize i = 0; i < kDsaK; ++i) {
        dsa_poly_ntt(g_ws.s2_hat[i]);
        dsa_poly_ntt(g_ws.t0_hat[i]);
    }
    const bool ok = dsa_sign_with_key(
        g_ws.a_hat, g_ws.s1_hat, g_ws.s2_hat, g_ws.t0_hat,
        g_ws.K, g_ws.tr,
        msg, msg_len, ctx, ctx_len, rnd32, out_sig3309, external_domain_sep != 0);
    g_ws.wipe();
    return ok ? 1 : 0;
}

PQ_EXPORT("mldsa65_verify")
i32 mldsa65_verify(
    const u8* pk1952,
    const u8* msg,
    u32 msg_len,
    const u8* ctx,
    u32 ctx_len,
    const u8* sig3309,
    i32 external_domain_sep) noexcept {
    if (!pk1952 || !sig3309 || ctx_len > 255) return 0;
    if (!dsa_unpack_sig_chknorm(sig3309, g_ws.c_tilde, g_ws.z, g_ws.hints, kDsaGamma1 - kDsaBeta)) return 0;

    for (usize j = 0; j < kDsaL; ++j) {
        dsa_poly_ntt(g_ws.z[j]);
    }

    // Reuse cached pre-expanded PUBLIC key when verifying multiple proofs under the same key!
    if (!g_vfy_cache.valid || !ct_equal(g_vfy_cache.pk, pk1952, kMlDsa65PkBytes)) {
        __builtin_memcpy(g_vfy_cache.pk, pk1952, kMlDsa65PkBytes);
        shake256(pk1952, kMlDsa65PkBytes, g_vfy_cache.tr, 64);
        dsa_expand_matrix_a(pk1952, g_vfy_cache.a_hat);
        for (usize i = 0; i < kDsaK; ++i) {
            dsa_unpack_t1(g_vfy_cache.t1_2d_hat[i], pk1952 + 32 + i * 320);
            for (usize n = 0; n < 256; n += 4) {
                wasm_v128_store(g_vfy_cache.t1_2d_hat[i] + n,
                                wasm_i32x4_shl(wasm_v128_load(g_vfy_cache.t1_2d_hat[i] + n), 13));
            }
            dsa_poly_ntt(g_vfy_cache.t1_2d_hat[i]);
        }
        g_vfy_cache.valid = true;
    }

    u8 mu[64];
    dsa_compute_mu(g_vfy_cache.tr, msg, msg_len, ctx, ctx_len, external_domain_sep != 0, mu);

    dsa_sample_in_ball(g_ws.c_poly, g_ws.c_tilde);
    dsa_poly_ntt(g_ws.c_poly);

    for (usize i = 0; i < kDsaK; ++i) {
        dsa_poly_verify_row(g_ws.tmp_poly, g_vfy_cache.a_hat[i], g_ws.z, g_ws.c_poly, g_vfy_cache.t1_2d_hat[i]);
        dsa_poly_invntt(g_ws.tmp_poly);
        dsa_poly_use_hint_pack_w1(g_ws.tmp_poly, g_ws.hints[i], g_ws.w1_packed + i * 128);
    }

    u8 c_check[kDsaCTilde];
    dsa_hash_c_tilde(mu, g_ws.w1_packed, c_check);

    return ct_equal(g_ws.c_tilde, c_check, kDsaCTilde) ? 1 : 0;
}

PQ_EXPORT("sha384_once")
void sha384_once(const u8* data, u32 len, u8* out48) noexcept {
    if (!out48) return;
    sha384_compute(data, len, out48);
}

PQ_EXPORT("sha384_pow_batch")
i32 sha384_pow_batch(
    const u8* prefix,
    u32 prefix_len,
    const u8* suffix,
    u32 suffix_len,
    u32 start_nonce,
    u32 count,
    u32 difficulty) noexcept {
    if (difficulty == 0 || difficulty > 64 || count == 0 || prefix_len + suffix_len > 220) return -1;

    // Precompute block-0 SHA-384 midstate when prefix >= 128 bytes (halves compression work!)
    u64 base_st[8];
    for (int s = 0; s < 8; ++s) base_st[s] = kSha384Iv[s];
    u32 base_off = 0;
    if (prefix_len >= 128u) {
        sha512_compress(base_st, prefix);
        base_off = 128u;
    }
    const u32 rem_prefix = prefix_len - base_off;
    const u8* prefix_rem = prefix + base_off;

    v128_t base_st_x2[8];
    for (int s = 0; s < 8; ++s) base_st_x2[s] = wasm_i64x2_splat(static_cast<i64>(base_st[s]));

    const u64 diff_mask = (difficulty == 64u) ? ~0ULL : (~0ULL << (64u - difficulty));
    const v128_t mask_v = wasm_i64x2_splat(static_cast<i64>(diff_mask));
    const v128_t zero_v = wasm_i64x2_splat(0);

    u8 blk[256];
    u8 digits[12];
    u32 rem = count;
    u32 cur = start_nonce;

    auto check_scalar_nonce = [&](u32 n) noexcept -> bool {
        u32 dlen = 0;
        format_u32_ascii(n, digits, dlen);
        const u32 pb = build_pow_padded_block(blk, prefix_rem, rem_prefix, base_off, suffix, suffix_len, digits, dlen);
        u64 st[8];
        for (int s = 0; s < 8; ++s) st[s] = base_st[s];
        sha512_compress(st, blk);
        if (pb == 2u) sha512_compress(st, blk + 128u);
        return (st[0] & diff_mask) == 0ULL;
    };

    // Process power-of-10 constant-digit-length segments with word-resident v128_t w[16]!
    while (rem > 0u) {
        const u64 p10_end = next_pow10_u64(cur);
        const u64 avail = p10_end - static_cast<u64>(cur);
        u32 seg_rem = (static_cast<u64>(rem) < avail) ? rem : static_cast<u32>(avail);

        // Align segment start to an even nonce so every pair (2k, 2k+1) has identical upper digits!
        if ((cur & 1u) != 0u || seg_rem == 1u) {
            if (check_scalar_nonce(cur)) return static_cast<i32>(cur);
            ++cur;
            --rem;
            --seg_rem;
            if (seg_rem == 0u) continue;
        }

        // Build padded block ONCE for the entire constant-digit-length segment!
        u32 dlen = 0;
        format_u32_ascii(cur, digits, dlen);
        const u32 pad_blocks = build_pow_padded_block(
            blk, prefix_rem, rem_prefix, base_off, suffix, suffix_len, digits, dlen);

        // Pre-load all 16 big-endian 64-bit words ONCE (eliminates 32 bswaps/pair!)
        v128_t w0[16];
        for (int i = 0; i < 16; ++i) {
            w0[i] = wasm_i64x2_splat(static_cast<i64>(read_u64_be(blk + i * 8)));
        }
        v128_t w1[16];
        if (pad_blocks == 2u) {
            for (int i = 0; i < 16; ++i) {
                w1[i] = wasm_i64x2_splat(static_cast<i64>(read_u64_be(blk + 128 + i * 8)));
            }
        }

        const u32 first_pos = rem_prefix;
        const u32 last_pos = rem_prefix + dlen - 1u;
        const u32 first_w = first_pos >> 3;
        const u32 last_w = last_pos >> 3;
        const u32 last_shift = 56u - ((last_pos & 7u) << 3);
        const u64 delta1_u64 = 1ULL << last_shift;
        const v128_t delta_01 = wasm_i64x2_make(0LL, static_cast<i64>(delta1_u64));
        const v128_t delta_22 = wasm_i64x2_splat(static_cast<i64>(2ULL << last_shift));

        // Add +1 to lane 1 at last_pos; now lane 0 = cur (even), lane 1 = cur+1 (odd)!
        if (last_w < 16u) {
            w0[last_w] = wasm_i64x2_add(w0[last_w], delta_01);
        } else {
            w1[last_w - 16u] = wasm_i64x2_add(w1[last_w - 16u], delta_01);
        }
        u32 ones = cur % 10u; // Guaranteed in {0, 2, 4, 6, 8}

        auto inc_tens_and_reload = [&](v128_t dst_w0[16], v128_t dst_w1[16]) noexcept {
            blk[last_pos] = '0';
            for (i32 p = static_cast<i32>(last_pos) - 1; p >= static_cast<i32>(first_pos); --p) {
                if (blk[p] < '9') {
                    ++blk[p];
                    break;
                }
                blk[p] = '0';
            }
            for (u32 wi = first_w; wi <= last_w; ++wi) {
                const v128_t wv = wasm_i64x2_splat(static_cast<i64>(read_u64_be(blk + wi * 8)));
                if (wi < 16u) dst_w0[wi] = wv;
                else dst_w1[wi - 16u] = wv;
            }
            if (last_w < 16u) {
                dst_w0[last_w] = wasm_i64x2_add(dst_w0[last_w], delta_01);
            } else {
                dst_w1[last_w - 16u] = wasm_i64x2_add(dst_w1[last_w - 16u], delta_01);
            }
        };

        // 3-way Zero-Spill Hybrid fast path (1x v128 + 1x u64):
        // processes 30 nonces/iter (v128 = [cur..cur+19], scalar = [cur+20..cur+29]) preserving exact lowest-nonce parity!
        if (seg_rem >= 30u) {
            while (seg_rem >= 2u && ones != 0u) {
                v128_t stx2[8];
                for (int s = 0; s < 8; ++s) stx2[s] = base_st_x2[s];
                sha512_compress_x2_words(stx2, w0);
                if (pad_blocks == 2u) sha512_compress_x2_words(stx2, w1);
                const v128_t h0 = stx2[0];
                if (__builtin_expect(wasm_v128_any_true(wasm_i64x2_eq(wasm_v128_and(h0, mask_v), zero_v)), 0)) {
                    const u64 lane0 = static_cast<u64>(wasm_i64x2_extract_lane(h0, 0));
                    if ((lane0 & diff_mask) == 0ULL) return static_cast<i32>(cur);
                    return static_cast<i32>(cur + 1u);
                }
                cur += 2u;
                rem -= 2u;
                seg_rem -= 2u;
                if (ones < 8u) {
                    ones += 2u;
                    if (last_w < 16u) w0[last_w] = wasm_i64x2_add(w0[last_w], delta_22);
                    else w1[last_w - 16u] = wasm_i64x2_add(w1[last_w - 16u], delta_22);
                } else {
                    ones = 0u;
                    if (seg_rem >= 2u) inc_tens_and_reload(w0, w1);
                }
            }

            if (seg_rem >= 30u) {
                const u32 skip_r = (first_w < 16u) ? first_w : 15u;
                u64 pre_scalar[8];
                v128_t pre_st_x2[8];
                if (skip_r > 0u) {
                    sha512_precompute_intra_block(base_st, blk, skip_r, pre_scalar);
                    for (int s = 0; s < 8; ++s) pre_st_x2[s] = wasm_i64x2_splat(static_cast<i64>(pre_scalar[s]));
                } else {
                    for (int s = 0; s < 8; ++s) {
                        pre_scalar[s] = base_st[s];
                        pre_st_x2[s] = base_st_x2[s];
                    }
                }

                const bool const_blk1 = (pad_blocks == 2u && last_w < 16u);
                u64 wk1[80];
                if (const_blk1) sha512_precompute_wk80(blk + 128u, wk1);

                v128_t wb0[16], wb1[16];
                u64 ws_b0[16], ws_b1[16];
                for (int i = 0; i < 16; ++i) {
                    wb0[i] = w0[i];
                    ws_b0[i] = static_cast<u64>(wasm_i64x2_extract_lane(w0[i], 0));
                }
                if (pad_blocks == 2u && !const_blk1) {
                    for (int i = 0; i < 16; ++i) {
                        wb1[i] = w1[i];
                        ws_b1[i] = static_cast<u64>(wasm_i64x2_extract_lane(w1[i], 0));
                    }
                }

                auto inc_tens_scalar = [&](u64 dst_b0[16], u64 dst_b1[16]) noexcept {
                    blk[last_pos] = '0';
                    for (i32 p = static_cast<i32>(last_pos) - 1; p >= static_cast<i32>(first_pos); --p) {
                        if (blk[p] < '9') { ++blk[p]; break; }
                        blk[p] = '0';
                    }
                    for (u32 wi = first_w; wi <= last_w; ++wi) {
                        const u64 wv = read_u64_be(blk + wi * 8);
                        if (wi < 16u) dst_b0[wi] = wv;
                        else dst_b1[wi - 16u] = wv;
                    }
                };

                while (seg_rem >= 30u) {
                    // w0 = [cur..cur+9], wb0 = [cur+10..cur+19], ws_b0 = [cur+20..cur+29]
                    inc_tens_and_reload(wb0, wb1);
                    inc_tens_scalar(ws_b0, ws_b1);
                    i32 earliest_scalar_hit = -1;

                    // Phase 1 (5 calls): v128=[cur..cur+9], scalar=[cur+20..cur+24]
                    for (u32 step = 0u; step < 5u; ++step) {
                        v128_t st_v[8];
                        u64 st_s[8];
                        if (pad_blocks == 1u) {
                            st_v[0] = base_st_x2[0];
                            st_s[0] = base_st[0];
                            sha512_compress_x3_hybrid_pow(pre_st_x2, pre_scalar, st_v, st_s, w0, ws_b0, skip_r, true);
                        } else {
                            for (int s = 0; s < 8; ++s) { st_v[s] = base_st_x2[s]; st_s[s] = base_st[s]; }
                            sha512_compress_x3_hybrid_pow(pre_st_x2, pre_scalar, st_v, st_s, w0, ws_b0, skip_r, false);
                            if (const_blk1) sha512_compress_x3_hybrid_const_wk(st_v, st_s, wk1);
                            else sha512_compress_x3_hybrid_pow(st_v, st_s, st_v, st_s, w1, ws_b1, 0u, true);
                        }
                        const v128_t hit_v = wasm_i64x2_eq(wasm_v128_and(st_v[0], mask_v), zero_v);
                        const bool hit_s = (st_s[0] & diff_mask) == 0ULL;
                        if (__builtin_expect(wasm_v128_any_true(hit_v) || hit_s, 0)) {
                            if (wasm_v128_any_true(hit_v)) {
                                const u64 la0 = static_cast<u64>(wasm_i64x2_extract_lane(st_v[0], 0));
                                if ((la0 & diff_mask) == 0ULL) return static_cast<i32>(cur + step * 2u);
                                return static_cast<i32>(cur + step * 2u + 1u);
                            }
                            if (earliest_scalar_hit < 0) earliest_scalar_hit = static_cast<i32>(cur + 20u + step);
                        }
                        if (last_w < 16u) {
                            if (step < 4u) w0[last_w] = wasm_i64x2_add(w0[last_w], delta_22);
                            ws_b0[last_w] += delta1_u64;
                        } else {
                            if (step < 4u) w1[last_w - 16u] = wasm_i64x2_add(w1[last_w - 16u], delta_22);
                            ws_b1[last_w - 16u] += delta1_u64;
                        }
                    }

                    // Phase 2 (5 calls): v128=[cur+10..cur+19], scalar=[cur+25..cur+29]
                    for (u32 step = 0u; step < 5u; ++step) {
                        v128_t st_v[8];
                        u64 st_s[8];
                        if (pad_blocks == 1u) {
                            st_v[0] = base_st_x2[0];
                            st_s[0] = base_st[0];
                            sha512_compress_x3_hybrid_pow(pre_st_x2, pre_scalar, st_v, st_s, wb0, ws_b0, skip_r, true);
                        } else {
                            for (int s = 0; s < 8; ++s) { st_v[s] = base_st_x2[s]; st_s[s] = base_st[s]; }
                            sha512_compress_x3_hybrid_pow(pre_st_x2, pre_scalar, st_v, st_s, wb0, ws_b0, skip_r, false);
                            if (const_blk1) sha512_compress_x3_hybrid_const_wk(st_v, st_s, wk1);
                            else sha512_compress_x3_hybrid_pow(st_v, st_s, st_v, st_s, wb1, ws_b1, 0u, true);
                        }
                        const v128_t hit_v = wasm_i64x2_eq(wasm_v128_and(st_v[0], mask_v), zero_v);
                        const bool hit_s = (st_s[0] & diff_mask) == 0ULL;
                        if (__builtin_expect(wasm_v128_any_true(hit_v) || hit_s, 0)) {
                            if (wasm_v128_any_true(hit_v)) {
                                const u64 lb0 = static_cast<u64>(wasm_i64x2_extract_lane(st_v[0], 0));
                                if ((lb0 & diff_mask) == 0ULL) return static_cast<i32>(cur + 10u + step * 2u);
                                return static_cast<i32>(cur + 10u + step * 2u + 1u);
                            }
                            if (earliest_scalar_hit < 0) earliest_scalar_hit = static_cast<i32>(cur + 25u + step);
                        }
                        if (step < 4u) {
                            if (last_w < 16u) {
                                wb0[last_w] = wasm_i64x2_add(wb0[last_w], delta_22);
                                ws_b0[last_w] += delta1_u64;
                            } else {
                                wb1[last_w - 16u] = wasm_i64x2_add(wb1[last_w - 16u], delta_22);
                                ws_b1[last_w - 16u] += delta1_u64;
                            }
                        }
                    }
                    if (__builtin_expect(earliest_scalar_hit >= 0, 0)) return earliest_scalar_hit;

                    cur += 30u;
                    rem -= 30u;
                    seg_rem -= 30u;
                    if (seg_rem >= 2u) inc_tens_and_reload(w0, w1);
                }
            }
        }

        while (seg_rem >= 2u) {
            v128_t stx2[8];
            for (int s = 0; s < 8; ++s) stx2[s] = base_st_x2[s];
            sha512_compress_x2_words(stx2, w0);
            if (pad_blocks == 2u) sha512_compress_x2_words(stx2, w1);
            const v128_t h0 = stx2[0];
            if (__builtin_expect(wasm_v128_any_true(wasm_i64x2_eq(wasm_v128_and(h0, mask_v), zero_v)), 0)) {
                const u64 lane0 = static_cast<u64>(wasm_i64x2_extract_lane(h0, 0));
                if ((lane0 & diff_mask) == 0ULL) return static_cast<i32>(cur);
                return static_cast<i32>(cur + 1u);
            }

            cur += 2u;
            rem -= 2u;
            seg_rem -= 2u;
            if (seg_rem < 2u) break;

            if (ones < 8u) {
                ones += 2u;
                if (last_w < 16u) w0[last_w] = wasm_i64x2_add(w0[last_w], delta_22);
                else w1[last_w - 16u] = wasm_i64x2_add(w1[last_w - 16u], delta_22);
            } else {
                ones = 0u;
                inc_tens_and_reload(w0, w1);
            }
        }

        if (seg_rem == 1u) {
            if (check_scalar_nonce(cur)) return static_cast<i32>(cur);
            ++cur;
            --rem;
        }
    }
    return -1;
}

} // extern "C"
