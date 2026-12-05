// Freestanding zero-dependency C++23 WebAssembly kernel for FsusBlogV3 frontend PQC.
// Implements FIPS 202 (Keccak-f[1600], SHAKE128/256), FIPS 204 (ML-DSA-65 keygen/sign/verify),
// and FIPS 180-4 (SHA-384 + batched SHA-384 Proof-of-Work solver).
// Compiled via: tools/build_wasm.py -> web/src/Contracts/pq-crypto.generated.ts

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

void* memcpy(void* dst, const void* src, usize n) {
    auto* d = static_cast<u8*>(dst);
    const auto* s = static_cast<const u8*>(src);
    for (usize i = 0; i < n; ++i) d[i] = s[i];
    return dst;
}

void* memset(void* dst, int v, usize n) {
    auto* d = static_cast<u8*>(dst);
    const u8 b = static_cast<u8>(v);
    for (usize i = 0; i < n; ++i) d[i] = b;
    return dst;
}

} // extern "C"

namespace {

inline void secure_zero(void* ptr, usize n) noexcept {
    volatile u8* p = static_cast<volatile u8*>(ptr);
    for (usize i = 0; i < n; ++i) p[i] = 0;
}

inline u32 ct_eq_u32(u32 a, u32 b) noexcept {
    u32 d = a ^ b;
    return 1u ^ ((d | (0u - d)) >> 31);
}

inline u32 ct_lt_u32(u32 a, u32 b) noexcept {
    u64 diff = static_cast<u64>(a) - static_cast<u64>(b);
    return static_cast<u32>(diff >> 63);
}

inline u32 ct_ge_u32(u32 a, u32 b) noexcept {
    return 1u ^ ct_lt_u32(a, b);
}

inline u32 ct_is_nonzero_u32(u32 a) noexcept {
    return (a | (0u - a)) >> 31;
}

inline bool ct_equal(const u8* a, const u8* b, usize n) noexcept {
    u32 diff = 0;
    for (usize i = 0; i < n; ++i) diff |= static_cast<u32>(a[i] ^ b[i]);
    return diff == 0;
}

inline u64 rotl64(u64 x, int r) noexcept {
    return (x << r) | (x >> (64 - r));
}

inline u64 rotr64(u64 x, int r) noexcept {
    return (x >> r) | (x << (64 - r));
}

inline u64 read_u64_le(const u8* p) noexcept {
    return static_cast<u64>(p[0]) |
           (static_cast<u64>(p[1]) << 8) |
           (static_cast<u64>(p[2]) << 16) |
           (static_cast<u64>(p[3]) << 24) |
           (static_cast<u64>(p[4]) << 32) |
           (static_cast<u64>(p[5]) << 40) |
           (static_cast<u64>(p[6]) << 48) |
           (static_cast<u64>(p[7]) << 56);
}

inline u64 read_u64_be(const u8* p) noexcept {
    return (static_cast<u64>(p[0]) << 56) |
           (static_cast<u64>(p[1]) << 48) |
           (static_cast<u64>(p[2]) << 40) |
           (static_cast<u64>(p[3]) << 32) |
           (static_cast<u64>(p[4]) << 24) |
           (static_cast<u64>(p[5]) << 16) |
           (static_cast<u64>(p[6]) << 8) |
           static_cast<u64>(p[7]);
}

inline void write_u64_be(u8* p, u64 v) noexcept {
    p[0] = static_cast<u8>(v >> 56);
    p[1] = static_cast<u8>(v >> 48);
    p[2] = static_cast<u8>(v >> 40);
    p[3] = static_cast<u8>(v >> 32);
    p[4] = static_cast<u8>(v >> 24);
    p[5] = static_cast<u8>(v >> 16);
    p[6] = static_cast<u8>(v >> 8);
    p[7] = static_cast<u8>(v);
}

// =============================================================================
// 1. FIPS 202: Keccak-f[1600] & SHAKE128 / SHAKE256
// =============================================================================
constexpr u64 kKeccakRc[24] = {
    0x0000000000000001ULL, 0x0000000000008082ULL, 0x800000000000808aULL, 0x8000000080008000ULL,
    0x000000000000808bULL, 0x0000000080000001ULL, 0x8000000080008081ULL, 0x8000000000008009ULL,
    0x000000000000008aULL, 0x0000000000000088ULL, 0x0000000080008009ULL, 0x000000008000000aULL,
    0x000000008000808bULL, 0x800000000000008bULL, 0x8000000000008089ULL, 0x8000000000008003ULL,
    0x8000000000008002ULL, 0x8000000000000080ULL, 0x000000000000800aULL, 0x800000008000000aULL,
    0x8000000080008081ULL, 0x8000000000008080ULL, 0x0000000080000001ULL, 0x8000000080008008ULL,
};

constexpr int kKeccakRho[24] = {
    1,  3,  6,  10, 15, 21, 28, 36, 45, 55, 2,  14,
    27, 41, 56, 8,  25, 43, 62, 18, 39, 61, 20, 44,
};

constexpr int kKeccakPi[24] = {
    10, 7,  11, 17, 18, 3, 5,  16, 8,  21, 24, 4,
    15, 23, 19, 13, 12, 2, 20, 14, 22, 9,  6,  1,
};

void keccak_f1600(u64 st[25]) noexcept {
    u64 bc[5];
    for (int r = 0; r < 24; ++r) {
        for (int i = 0; i < 5; ++i) {
            bc[i] = st[i] ^ st[i + 5] ^ st[i + 10] ^ st[i + 15] ^ st[i + 20];
        }
        for (int i = 0; i < 5; ++i) {
            const u64 t = bc[(i + 4) % 5] ^ rotl64(bc[(i + 1) % 5], 1);
            for (int j = 0; j < 25; j += 5) st[j + i] ^= t;
        }
        u64 t = st[1];
        for (int i = 0; i < 24; ++i) {
            const int j = kKeccakPi[i];
            bc[0] = st[j];
            st[j] = rotl64(t, kKeccakRho[i]);
            t = bc[0];
        }
        for (int j = 0; j < 25; j += 5) {
            for (int i = 0; i < 5; ++i) bc[i] = st[j + i];
            for (int i = 0; i < 5; ++i) {
                st[j + i] ^= (~bc[(i + 1) % 5]) & bc[(i + 2) % 5];
            }
        }
        st[0] ^= kKeccakRc[r];
    }
}

struct KeccakSponge {
    u64 state[25];
    usize rate;
    usize pos;
    u8 domain_sep;
    bool finalized;

    void init(usize rate_bytes, u8 dom = 0x1Fu) noexcept {
        memset(state, 0, sizeof(state));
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
            memcpy(out + off, sb + pos, take);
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
// 2. FIPS 204: ML-DSA-65 (NIST Level-3 Digital Signature Algorithm)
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

constexpr usize kMlDsa65PkBytes  = 1952;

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

struct DsaZetas {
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

inline i32 dsa_mont_reduce(i64 a) noexcept {
    const i32 t = static_cast<i32>(static_cast<u32>(a) * kDsaQInv);
    return static_cast<i32>((a - static_cast<i64>(t) * kDsaQ) >> 32);
}

inline i32 dsa_reduce32(i32 a) noexcept {
    const i32 t = (a + (1 << 22)) >> 23;
    return a - t * kDsaQ;
}

inline i32 dsa_freeze(i32 a) noexcept {
    i32 r = dsa_reduce32(a);
    r += (r >> 31) & kDsaQ;
    r -= kDsaQ;
    r += (r >> 31) & kDsaQ;
    return r;
}

void dsa_poly_ntt(i32 a[256]) noexcept {
    usize k = 0;
    for (usize len = 128; len >= 1; len >>= 1) {
        for (usize start = 0; start < 256; start += 2 * len) {
            const i32 z = kDsaZetas.z[++k];
            for (usize j = start; j < start + len; ++j) {
                const i32 t = dsa_mont_reduce(static_cast<i64>(z) * a[j + len]);
                a[j + len] = a[j] - t;
                a[j] = a[j] + t;
            }
        }
    }
}

void dsa_poly_invntt(i32 a[256]) noexcept {
    usize k = 256;
    for (usize len = 1; len < 256; len <<= 1) {
        for (usize start = 0; start < 256; start += 2 * len) {
            const i32 z = -kDsaZetas.z[--k];
            for (usize j = start; j < start + len; ++j) {
                const i32 t = a[j];
                a[j] = t + a[j + len];
                a[j + len] = dsa_mont_reduce(static_cast<i64>(z) * (t - a[j + len]));
            }
        }
    }
    for (int i = 0; i < 256; ++i) {
        a[i] = dsa_mont_reduce(static_cast<i64>(kDsaMontF) * a[i]);
    }
}

void dsa_poly_pointwise_acc(i32 r[256], const i32 a[256], const i32 b[256], bool acc) noexcept {
    for (int i = 0; i < 256; ++i) {
        const i32 prod = dsa_mont_reduce(static_cast<i64>(a[i]) * b[i]);
        r[i] = acc ? (r[i] + prod) : prod;
    }
}

void dsa_poly_reduce(i32 a[256]) noexcept {
    for (int i = 0; i < 256; ++i) a[i] = dsa_reduce32(a[i]);
}

inline void dsa_power2round(i32 a_canon, i32& a1, i32& a0) noexcept {
    a1 = (a_canon + (1 << 12) - 1) >> 13;
    a0 = a_canon - (a1 << 13);
}

inline void dsa_decompose(i32 a_canon, i32& a1, i32& a0) noexcept {
    i32 h = (a_canon + 127) >> 7;
    h = (h * 1025 + (1 << 21)) >> 22;
    h &= 15;
    i32 lo = a_canon - h * (2 * kDsaGamma2);
    lo -= (((kDsaQ - 1) / 2 - lo) >> 31) & kDsaQ;
    a1 = h;
    a0 = lo;
}

inline i32 dsa_use_hint(i32 a_canon, u8 hint) noexcept {
    i32 a1 = 0, a0 = 0;
    dsa_decompose(a_canon, a1, a0);
    if (hint == 0) return a1;
    if (a0 > 0) return (a1 + 1) & 15;
    return (a1 - 1) & 15;
}

bool dsa_poly_chknorm(const i32 a[256], i32 bound) noexcept {
    if (bound > (kDsaQ - 1) / 8) return true;
    u32 bad = 0;
    for (int i = 0; i < 256; ++i) {
        i32 t = a[i] >> 31;
        t = a[i] - (t & (2 * a[i]));
        bad |= ct_ge_u32(static_cast<u32>(t), static_cast<u32>(bound));
    }
    return bad != 0u;
}

usize dsa_rej_uniform(i32* dst, usize filled, const u8* buf, usize len) noexcept {
    usize pos = 0;
    while (filled < 256 && pos + 3 <= len) {
        const u32 t = static_cast<u32>(buf[pos]) |
                      (static_cast<u32>(buf[pos + 1]) << 8) |
                      (static_cast<u32>(buf[pos + 2] & 0x7Fu) << 16);
        pos += 3;
        if (t < static_cast<u32>(kDsaQ)) dst[filled++] = static_cast<i32>(t);
    }
    return filled;
}

void dsa_expand_matrix_a(const u8 rho[32], i32 a_hat[6][5][256]) noexcept {
    u8 seed[34];
    memcpy(seed, rho, 32);
    u8 blk[168];
    for (u8 r = 0; r < kDsaK; ++r) {
        for (u8 s = 0; s < kDsaL; ++s) {
            seed[32] = s;
            seed[33] = r;
            KeccakSponge sp;
            sp.init(168, 0x1Fu);
            sp.absorb(seed, 34);
            usize ctr = 0;
            while (ctr < 256) {
                sp.squeeze(blk, 168);
                ctr = dsa_rej_uniform(a_hat[r][s], ctr, blk, 168);
            }
            sp.wipe();
        }
    }
    secure_zero(seed, sizeof(seed));
    secure_zero(blk, sizeof(blk));
}

usize dsa_rej_eta4(i32* dst, usize filled, const u8* buf, usize len) noexcept {
    for (usize pos = 0; pos < len && filled < 256; ++pos) {
        const u32 t0 = buf[pos] & 0x0Fu;
        const u32 t1 = buf[pos] >> 4;
        if (t0 < 9u) dst[filled++] = 4 - static_cast<i32>(t0);
        if (filled < 256 && t1 < 9u) dst[filled++] = 4 - static_cast<i32>(t1);
    }
    return filled;
}

void dsa_expand_s_eta4(const u8 rho_prime[64], i32 s1[5][256], i32 s2[6][256]) noexcept {
    u8 seed[66];
    memcpy(seed, rho_prime, 64);
    u8 blk[136];
    for (u16 nonce = 0; nonce < 11; ++nonce) {
        seed[64] = static_cast<u8>(nonce & 0xFFu);
        seed[65] = static_cast<u8>(nonce >> 8);
        KeccakSponge sp;
        sp.init(136, 0x1Fu);
        sp.absorb(seed, 66);
        i32* dst = (nonce < 5) ? s1[nonce] : s2[nonce - 5];
        usize ctr = 0;
        while (ctr < 256) {
            sp.squeeze(blk, 136);
            ctr = dsa_rej_eta4(dst, ctr, blk, 136);
        }
        sp.wipe();
    }
    secure_zero(seed, sizeof(seed));
    secure_zero(blk, sizeof(blk));
}

void dsa_pack_t1(u8* out320, const i32 p[256]) noexcept {
    for (usize i = 0; i < 64; ++i) {
        const u32 a0 = static_cast<u32>(p[4 * i + 0]);
        const u32 a1 = static_cast<u32>(p[4 * i + 1]);
        const u32 a2 = static_cast<u32>(p[4 * i + 2]);
        const u32 a3 = static_cast<u32>(p[4 * i + 3]);
        out320[5 * i + 0] = static_cast<u8>(a0);
        out320[5 * i + 1] = static_cast<u8>((a0 >> 8) | (a1 << 2));
        out320[5 * i + 2] = static_cast<u8>((a1 >> 6) | (a2 << 4));
        out320[5 * i + 3] = static_cast<u8>((a2 >> 4) | (a3 << 6));
        out320[5 * i + 4] = static_cast<u8>(a3 >> 2);
    }
}

void dsa_unpack_t1(i32 p[256], const u8* in320) noexcept {
    for (usize i = 0; i < 64; ++i) {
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
    for (usize i = 0; i < 128; ++i) {
        const u8 t0 = static_cast<u8>(kDsaEta - p[2 * i + 0]);
        const u8 t1 = static_cast<u8>(kDsaEta - p[2 * i + 1]);
        out128[i] = static_cast<u8>(t0 | (t1 << 4));
    }
}

void dsa_unpack_eta4(i32 p[256], const u8* in128) noexcept {
    for (usize i = 0; i < 128; ++i) {
        p[2 * i + 0] = kDsaEta - static_cast<i32>(in128[i] & 0x0Fu);
        p[2 * i + 1] = kDsaEta - static_cast<i32>(in128[i] >> 4);
    }
}

void dsa_pack_z20(u8* out640, const i32 p[256]) noexcept {
    for (usize i = 0; i < 128; ++i) {
        const u32 t0 = static_cast<u32>(kDsaGamma1 - p[2 * i + 0]);
        const u32 t1 = static_cast<u32>(kDsaGamma1 - p[2 * i + 1]);
        out640[5 * i + 0] = static_cast<u8>(t0);
        out640[5 * i + 1] = static_cast<u8>(t0 >> 8);
        out640[5 * i + 2] = static_cast<u8>((t0 >> 16) | (t1 << 4));
        out640[5 * i + 3] = static_cast<u8>(t1 >> 4);
        out640[5 * i + 4] = static_cast<u8>(t1 >> 12);
    }
}

void dsa_unpack_z20(i32 p[256], const u8* in640) noexcept {
    for (usize i = 0; i < 128; ++i) {
        const u8* s = in640 + 5 * i;
        const u32 t0 = (static_cast<u32>(s[0]) | (static_cast<u32>(s[1]) << 8) | (static_cast<u32>(s[2]) << 16)) & 0xFFFFFu;
        const u32 t1 = ((static_cast<u32>(s[2]) >> 4) | (static_cast<u32>(s[3]) << 4) | (static_cast<u32>(s[4]) << 12)) & 0xFFFFFu;
        p[2 * i + 0] = kDsaGamma1 - static_cast<i32>(t0);
        p[2 * i + 1] = kDsaGamma1 - static_cast<i32>(t1);
    }
}

void dsa_pack_w1(u8* out128, const i32 p[256]) noexcept {
    for (usize i = 0; i < 128; ++i) {
        out128[i] = static_cast<u8>((p[2 * i + 0] & 0x0F) | ((p[2 * i + 1] & 0x0F) << 4));
    }
}

void dsa_expand_mask_l5(const u8 rho_pp[64], u16 kappa, i32 y[5][256]) noexcept {
    u8 seed[66];
    memcpy(seed, rho_pp, 64);
    u8 buf[640];
    for (usize j = 0; j < kDsaL; ++j) {
        const u16 n = static_cast<u16>(kappa + j);
        seed[64] = static_cast<u8>(n & 0xFFu);
        seed[65] = static_cast<u8>(n >> 8);
        shake256(seed, 66, buf, 640);
        dsa_unpack_z20(y[j], buf);
    }
    secure_zero(seed, sizeof(seed));
    secure_zero(buf, sizeof(buf));
}

void dsa_sample_in_ball(i32 c[256], const u8 c_tilde[kDsaCTilde]) noexcept {
    memset(c, 0, 256 * sizeof(i32));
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
    memcpy(out, c_tilde, kDsaCTilde);
    for (usize i = 0; i < kDsaL; ++i) {
        dsa_pack_z20(out + kDsaCTilde + i * 640, z[i]);
    }
    u8* hbuf = out + kDsaCTilde + kDsaL * 640;
    memset(hbuf, 0, kDsaOmega + kDsaK);
    usize k = 0;
    for (usize i = 0; i < kDsaK; ++i) {
        for (usize j = 0; j < 256; ++j) {
            if (h[i][j] != 0) hbuf[k++] = static_cast<u8>(j);
        }
        hbuf[kDsaOmega + i] = static_cast<u8>(k);
    }
}

bool dsa_unpack_sig(const u8* sig, u8 c_tilde[kDsaCTilde], i32 z[5][256], u8 h[6][256]) noexcept {
    memcpy(c_tilde, sig, kDsaCTilde);
    for (usize i = 0; i < kDsaL; ++i) {
        dsa_unpack_z20(z[i], sig + kDsaCTilde + i * 640);
    }
    const u8* hbuf = sig + kDsaCTilde + kDsaL * 640;
    memset(h, 0, kDsaK * 256);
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

// Static scratchpad in BSS (single-threaded Wasm instance, zero stack bloat, wiped after every secret op!)
struct DsaWorkspace {
    i32 a_hat[6][5][256];
    i32 s1[5][256];
    i32 s2[6][256];
    i32 s1_hat[5][256];
    i32 s2_hat[6][256];
    i32 t0_hat[6][256];
    i32 t1_2d_hat[6][256];
    i32 y[5][256];
    i32 y_hat[5][256];
    i32 w[6][256];
    i32 w1[6][256];
    i32 w0[6][256];
    i32 z[5][256];
    i32 h_poly[6][256];
    i32 ct0[6][256];
    i32 c_poly[256];
    i32 tmp_poly[256];
    i32 t1_poly[256];
    u8 K[32];
    u8 tr[64];
    u8 pk[kMlDsa65PkBytes];
    u8 w1_packed[kDsaK * 128];
    u8 hints[6][256];
    u8 c_tilde[kDsaCTilde];

    void wipe() noexcept {
        secure_zero(this, sizeof(*this));
    }
};

DsaWorkspace g_ws;

bool dsa_sign_loaded_ws(
    const u8* msg,
    usize msg_len,
    const u8* ctx,
    usize ctx_len,
    const u8 rnd[32],
    u8* out_sig,
    bool external_domain_sep) noexcept {
    if (ctx_len > 255) return false;

    u8 mu[64];
    dsa_compute_mu(g_ws.tr, msg, msg_len, ctx, ctx_len, external_domain_sep, mu);

    u8 krm[128];
    memcpy(krm, g_ws.K, 32);
    memcpy(krm + 32, rnd, 32);
    memcpy(krm + 64, mu, 64);
    u8 rho_pp[64];
    shake256(krm, 128, rho_pp, 64);
    secure_zero(krm, sizeof(krm));

    u16 kappa = 0;
    bool ok = false;
    for (int attempt = 0; attempt < 1024; ++attempt) {
        dsa_expand_mask_l5(rho_pp, kappa, g_ws.y);
        kappa = static_cast<u16>(kappa + kDsaL);

        memcpy(g_ws.y_hat, g_ws.y, sizeof(g_ws.y));
        for (usize j = 0; j < kDsaL; ++j) dsa_poly_ntt(g_ws.y_hat[j]);

        for (usize i = 0; i < kDsaK; ++i) {
            dsa_poly_pointwise_acc(g_ws.w[i], g_ws.a_hat[i][0], g_ws.y_hat[0], false);
            for (usize j = 1; j < kDsaL; ++j) {
                dsa_poly_pointwise_acc(g_ws.w[i], g_ws.a_hat[i][j], g_ws.y_hat[j], true);
            }
            dsa_poly_reduce(g_ws.w[i]);
            dsa_poly_invntt(g_ws.w[i]);
            for (int n = 0; n < 256; ++n) {
                dsa_decompose(dsa_freeze(g_ws.w[i][n]), g_ws.w1[i][n], g_ws.w0[i][n]);
            }
            dsa_pack_w1(g_ws.w1_packed + i * 128, g_ws.w1[i]);
        }

        KeccakSponge ch_xof;
        ch_xof.init(136, 0x1Fu);
        ch_xof.absorb(mu, 64);
        ch_xof.absorb(g_ws.w1_packed, kDsaK * 128);
        ch_xof.squeeze(g_ws.c_tilde, kDsaCTilde);
        ch_xof.wipe();

        dsa_sample_in_ball(g_ws.c_poly, g_ws.c_tilde);
        dsa_poly_ntt(g_ws.c_poly);

        bool reject = false;
        for (usize j = 0; j < kDsaL; ++j) {
            dsa_poly_pointwise_acc(g_ws.z[j], g_ws.c_poly, g_ws.s1_hat[j], false);
            dsa_poly_invntt(g_ws.z[j]);
            for (int n = 0; n < 256; ++n) g_ws.z[j][n] = dsa_reduce32(g_ws.z[j][n] + g_ws.y[j][n]);
            if (dsa_poly_chknorm(g_ws.z[j], kDsaGamma1 - kDsaBeta)) {
                reject = true;
                break;
            }
        }
        if (reject) continue;

        for (usize i = 0; i < kDsaK; ++i) {
            dsa_poly_pointwise_acc(g_ws.h_poly[i], g_ws.c_poly, g_ws.s2_hat[i], false);
            dsa_poly_invntt(g_ws.h_poly[i]);
            for (int n = 0; n < 256; ++n) g_ws.h_poly[i][n] = dsa_reduce32(g_ws.w0[i][n] - g_ws.h_poly[i][n]);
            if (dsa_poly_chknorm(g_ws.h_poly[i], kDsaGamma2 - kDsaBeta)) {
                reject = true;
                break;
            }
        }
        if (reject) continue;

        usize hint_weight = 0;
        for (usize i = 0; i < kDsaK; ++i) {
            dsa_poly_pointwise_acc(g_ws.ct0[i], g_ws.c_poly, g_ws.t0_hat[i], false);
            dsa_poly_invntt(g_ws.ct0[i]);
            dsa_poly_reduce(g_ws.ct0[i]);
            if (dsa_poly_chknorm(g_ws.ct0[i], kDsaGamma2)) {
                reject = true;
                break;
            }
            for (int n = 0; n < 256; ++n) {
                const i32 v = g_ws.h_poly[i][n] + g_ws.ct0[i][n];
                constexpr u32 kBias = 1u << 25;
                const u32 vu = static_cast<u32>(v) + kBias;
                const u32 hi_out = ct_lt_u32(kBias + static_cast<u32>(kDsaGamma2), vu);
                const u32 lo_out = ct_lt_u32(vu, kBias - static_cast<u32>(kDsaGamma2));
                const u32 eq_neg = ct_eq_u32(static_cast<u32>(v), static_cast<u32>(-kDsaGamma2)) &
                                   ct_is_nonzero_u32(static_cast<u32>(g_ws.w1[i][n]));
                const u8 hb = static_cast<u8>((hi_out | lo_out | eq_neg) & 1u);
                g_ws.hints[i][n] = hb;
                hint_weight += hb;
            }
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

    secure_zero(rho_pp, sizeof(rho_pp));
    secure_zero(mu, sizeof(mu));
    return ok;
}

void dsa_expand_seed_into_ws(const u8 seed32[32], u8* out_pk_opt, u8* out_sk_opt) noexcept {
    u8 xi_dom[34];
    memcpy(xi_dom, seed32, 32);
    xi_dom[32] = static_cast<u8>(kDsaK);
    xi_dom[33] = static_cast<u8>(kDsaL);
    u8 seedbuf[128];
    shake256(xi_dom, 34, seedbuf, 128);
    secure_zero(xi_dom, sizeof(xi_dom));

    u8 rho[32];
    u8 rho_prime[64];
    memcpy(rho, seedbuf, 32);
    memcpy(rho_prime, seedbuf + 32, 64);
    memcpy(g_ws.K, seedbuf + 96, 32);
    secure_zero(seedbuf, sizeof(seedbuf));

    dsa_expand_matrix_a(rho, g_ws.a_hat);
    dsa_expand_s_eta4(rho_prime, g_ws.s1, g_ws.s2);
    secure_zero(rho_prime, sizeof(rho_prime));

    memcpy(g_ws.s1_hat, g_ws.s1, sizeof(g_ws.s1));
    for (usize j = 0; j < kDsaL; ++j) dsa_poly_ntt(g_ws.s1_hat[j]);

    memcpy(g_ws.pk, rho, 32);
    for (usize i = 0; i < kDsaK; ++i) {
        dsa_poly_pointwise_acc(g_ws.tmp_poly, g_ws.a_hat[i][0], g_ws.s1_hat[0], false);
        for (usize j = 1; j < kDsaL; ++j) {
            dsa_poly_pointwise_acc(g_ws.tmp_poly, g_ws.a_hat[i][j], g_ws.s1_hat[j], true);
        }
        dsa_poly_reduce(g_ws.tmp_poly);
        dsa_poly_invntt(g_ws.tmp_poly);
        for (int n = 0; n < 256; ++n) {
            const i32 canon = dsa_freeze(g_ws.tmp_poly[n] + g_ws.s2[i][n]);
            dsa_power2round(canon, g_ws.t1_poly[n], g_ws.t0_hat[i][n]);
        }
        dsa_pack_t1(g_ws.pk + 32 + i * 320, g_ws.t1_poly);
    }

    shake256(g_ws.pk, kMlDsa65PkBytes, g_ws.tr, 64);
    if (out_pk_opt != nullptr) memcpy(out_pk_opt, g_ws.pk, kMlDsa65PkBytes);

    if (out_sk_opt != nullptr) {
        usize off = 0;
        memcpy(out_sk_opt + off, rho, 32); off += 32;
        memcpy(out_sk_opt + off, g_ws.K, 32); off += 32;
        memcpy(out_sk_opt + off, g_ws.tr, 64); off += 64;
        for (usize j = 0; j < kDsaL; ++j) { dsa_pack_eta4(out_sk_opt + off, g_ws.s1[j]); off += 128; }
        for (usize i = 0; i < kDsaK; ++i) { dsa_pack_eta4(out_sk_opt + off, g_ws.s2[i]); off += 128; }
        for (usize i = 0; i < kDsaK; ++i) { dsa_pack_t0(out_sk_opt + off, g_ws.t0_hat[i]); off += 416; }
    }

    // Prepare NTT(s2) and NTT(t0) for direct signing without repacking
    memcpy(g_ws.s2_hat, g_ws.s2, sizeof(g_ws.s2));
    for (usize i = 0; i < kDsaK; ++i) {
        dsa_poly_ntt(g_ws.s2_hat[i]);
        dsa_poly_ntt(g_ws.t0_hat[i]);
    }
}

// =============================================================================
// 3. FIPS 180-4: SHA-384 & Batched SHA-384 Proof-of-Work Solver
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

void sha512_compress(u64 state[8], const u8 blk[128]) noexcept {
    u64 w[80];
    for (int i = 0; i < 16; ++i) w[i] = read_u64_be(blk + i * 8);
    for (int i = 16; i < 80; ++i) {
        const u64 s0 = rotr64(w[i - 15], 1) ^ rotr64(w[i - 15], 8) ^ (w[i - 15] >> 7);
        const u64 s1 = rotr64(w[i - 2], 19) ^ rotr64(w[i - 2], 61) ^ (w[i - 2] >> 6);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    u64 a = state[0], b = state[1], c = state[2], d = state[3];
    u64 e = state[4], f = state[5], g = state[6], h = state[7];
    for (int i = 0; i < 80; ++i) {
        const u64 S1 = rotr64(e, 14) ^ rotr64(e, 18) ^ rotr64(e, 41);
        const u64 ch = (e & f) ^ ((~e) & g);
        const u64 t1 = h + S1 + ch + kSha512K[i] + w[i];
        const u64 S0 = rotr64(a, 28) ^ rotr64(a, 34) ^ rotr64(a, 39);
        const u64 maj = (a & b) ^ (a & c) ^ (b & c);
        const u64 t2 = S0 + maj;
        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }
    state[0] += a; state[1] += b; state[2] += c; state[3] += d;
    state[4] += e; state[5] += f; state[6] += g; state[7] += h;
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
    if (rem > 0) memcpy(blk, data + off, rem);
    blk[rem] = 0x80u;
    if (rem + 1 > 112) {
        memset(blk + rem + 1, 0, 128 - (rem + 1));
        sha512_compress(st, blk);
        memset(blk, 0, 112);
    } else {
        memset(blk + rem + 1, 0, 112 - (rem + 1));
    }
    const u64 bits_lo = static_cast<u64>(len) << 3;
    const u64 bits_hi = static_cast<u64>(len) >> 61;
    write_u64_be(blk + 112, bits_hi);
    write_u64_be(blk + 120, bits_lo);
    sha512_compress(st, blk);
    for (int i = 0; i < 6; ++i) write_u64_be(out48 + i * 8, st[i]);
}

inline u32 leading_zero_bits_u64(u64 x) noexcept {
    return x == 0ULL ? 64u : static_cast<u32>(__builtin_clzll(x));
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
    dsa_expand_seed_into_ws(seed32, out_pk1952, out_sk4032);
    g_ws.wipe();
    return 1;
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
    dsa_expand_seed_into_ws(seed32, nullptr, nullptr);
    const bool ok = dsa_sign_loaded_ws(msg, msg_len, ctx, ctx_len, rnd32, out_sig3309, true);
    g_ws.wipe();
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
    memcpy(rho, sk4032, 32);
    memcpy(g_ws.K, sk4032 + 32, 32);
    memcpy(g_ws.tr, sk4032 + 64, 64);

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
    const bool ok = dsa_sign_loaded_ws(msg, msg_len, ctx, ctx_len, rnd32, out_sig3309, external_domain_sep != 0);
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
    if (!dsa_unpack_sig(sig3309, g_ws.c_tilde, g_ws.z, g_ws.hints)) return 0;

    for (usize j = 0; j < kDsaL; ++j) {
        if (dsa_poly_chknorm(g_ws.z[j], kDsaGamma1 - kDsaBeta)) return 0;
        dsa_poly_ntt(g_ws.z[j]);
    }

    u8 rho[32];
    memcpy(rho, pk1952, 32);
    shake256(pk1952, kMlDsa65PkBytes, g_ws.tr, 64);
    dsa_expand_matrix_a(rho, g_ws.a_hat);
    for (usize i = 0; i < kDsaK; ++i) {
        dsa_unpack_t1(g_ws.t1_2d_hat[i], pk1952 + 32 + i * 320);
        for (int n = 0; n < 256; ++n) g_ws.t1_2d_hat[i][n] <<= 13;
        dsa_poly_ntt(g_ws.t1_2d_hat[i]);
    }

    u8 mu[64];
    dsa_compute_mu(g_ws.tr, msg, msg_len, ctx, ctx_len, external_domain_sep != 0, mu);

    dsa_sample_in_ball(g_ws.c_poly, g_ws.c_tilde);
    dsa_poly_ntt(g_ws.c_poly);

    for (usize i = 0; i < kDsaK; ++i) {
        dsa_poly_pointwise_acc(g_ws.tmp_poly, g_ws.a_hat[i][0], g_ws.z[0], false);
        for (usize j = 1; j < kDsaL; ++j) {
            dsa_poly_pointwise_acc(g_ws.tmp_poly, g_ws.a_hat[i][j], g_ws.z[j], true);
        }
        dsa_poly_pointwise_acc(g_ws.t1_poly, g_ws.c_poly, g_ws.t1_2d_hat[i], false);
        for (int n = 0; n < 256; ++n) g_ws.tmp_poly[n] = dsa_reduce32(g_ws.tmp_poly[n] - g_ws.t1_poly[n]);
        dsa_poly_invntt(g_ws.tmp_poly);
        for (int n = 0; n < 256; ++n) {
            g_ws.w1[i][n] = dsa_use_hint(dsa_freeze(g_ws.tmp_poly[n]), g_ws.hints[i][n]);
        }
        dsa_pack_w1(g_ws.w1_packed + i * 128, g_ws.w1[i]);
    }

    u8 c_check[kDsaCTilde];
    KeccakSponge ch_xof;
    ch_xof.init(136, 0x1Fu);
    ch_xof.absorb(mu, 64);
    ch_xof.absorb(g_ws.w1_packed, kDsaK * 128);
    ch_xof.squeeze(c_check, kDsaCTilde);
    ch_xof.wipe();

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
    u8 buf[256];
    if (prefix_len > 0) memcpy(buf, prefix, prefix_len);
    for (u32 i = 0; i < count; ++i) {
        const u32 nonce = start_nonce + i;
        u8 digits[12];
        u32 dlen = 0;
        u32 v = nonce;
        do {
            digits[dlen++] = static_cast<u8>('0' + (v % 10u));
            v /= 10u;
        } while (v != 0u);
        u32 pos = prefix_len;
        for (u32 k = dlen; k > 0; --k) buf[pos++] = digits[k - 1];
        if (suffix_len > 0) {
            memcpy(buf + pos, suffix, suffix_len);
            pos += suffix_len;
        }
        // Fast 1- or 2-block SHA-384
        u64 st[8];
        for (int s = 0; s < 8; ++s) st[s] = kSha384Iv[s];
        const u32 total_len = pos;
        buf[pos] = 0x80u;
        const u32 pad_blocks = (total_len + 1u > 112u) ? 2u : 1u;
        const u32 padded_bytes = pad_blocks * 128u;
        memset(buf + total_len + 1u, 0, padded_bytes - 16u - (total_len + 1u));
        write_u64_be(buf + padded_bytes - 16u, 0ULL);
        write_u64_be(buf + padded_bytes - 8u, static_cast<u64>(total_len) << 3);
        sha512_compress(st, buf);
        if (pad_blocks == 2u) sha512_compress(st, buf + 128u);
        if (leading_zero_bits_u64(st[0]) >= difficulty) {
            return static_cast<i32>(nonce);
        }
    }
    return -1;
}

} // extern "C"
