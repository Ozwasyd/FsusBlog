module fsus.v1_crypto;

import std;
import fsus.types;
import fsus.crypto;
import fsus.json;

namespace fsus::v1_crypto {

namespace {

using u128 = unsigned __int128;

[[nodiscard]] std::uint64_t read_le64(const std::uint8_t* p) noexcept {
    std::uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v |= static_cast<std::uint64_t>(p[i]) << (8 * i);
    return v;
}

void write_le64(std::uint8_t* p, std::uint64_t v) noexcept {
    for (int i = 0; i < 8; ++i) p[i] = static_cast<std::uint8_t>((v >> (8 * i)) & 0xFFu);
}

void write_le32(std::uint8_t* p, std::uint32_t v) noexcept {
    p[0] = static_cast<std::uint8_t>(v & 0xFFu);
    p[1] = static_cast<std::uint8_t>((v >> 8) & 0xFFu);
    p[2] = static_cast<std::uint8_t>((v >> 16) & 0xFFu);
    p[3] = static_cast<std::uint8_t>((v >> 24) & 0xFFu);
}

// =============================================================================
// BLAKE2b (RFC 7693)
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

void blake2b_compress(std::array<std::uint64_t, 8>& h, const std::uint8_t block[128], u128 t, bool last) noexcept {
    std::array<std::uint64_t, 16> m{};
    for (int i = 0; i < 16; ++i) m[i] = read_le64(block + i * 8);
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
        G(0, 4, 8, 12, m[s[0]], m[s[1]]);
        G(1, 5, 9, 13, m[s[2]], m[s[3]]);
        G(2, 6, 10, 14, m[s[4]], m[s[5]]);
        G(3, 7, 11, 15, m[s[6]], m[s[7]]);
        G(0, 5, 10, 15, m[s[8]], m[s[9]]);
        G(1, 6, 11, 12, m[s[10]], m[s[11]]);
        G(2, 7, 8, 13, m[s[12]], m[s[13]]);
        G(3, 4, 9, 14, m[s[14]], m[s[15]]);
    }
    for (int i = 0; i < 8; ++i) h[i] ^= v[i] ^ v[i + 8];
}

// Argon2id helpers (RFC 9106)
struct Argon2Block {
    std::array<std::uint64_t, 128> v{};
};

[[nodiscard]] inline std::uint64_t f_blamka(std::uint64_t x, std::uint64_t y) noexcept {
    std::uint64_t xl = static_cast<std::uint32_t>(x);
    std::uint64_t yl = static_cast<std::uint32_t>(y);
    return x + y + 2ULL * xl * yl;
}

inline void gb_round(std::uint64_t& a, std::uint64_t& b, std::uint64_t& c, std::uint64_t& d) noexcept {
    a = f_blamka(a, b);
    d = std::rotr(d ^ a, 32);
    c = f_blamka(c, d);
    b = std::rotr(b ^ c, 24);
    a = f_blamka(a, b);
    d = std::rotr(d ^ a, 16);
    c = f_blamka(c, d);
    b = std::rotr(b ^ c, 63);
}

inline void blake2_p16(std::uint64_t* v[16]) noexcept {
    gb_round(*v[0], *v[4], *v[8], *v[12]);
    gb_round(*v[1], *v[5], *v[9], *v[13]);
    gb_round(*v[2], *v[6], *v[10], *v[14]);
    gb_round(*v[3], *v[7], *v[11], *v[15]);
    gb_round(*v[0], *v[5], *v[10], *v[15]);
    gb_round(*v[1], *v[6], *v[11], *v[12]);
    gb_round(*v[2], *v[7], *v[8], *v[13]);
    gb_round(*v[3], *v[4], *v[9], *v[14]);
}

[[nodiscard]] Argon2Block argon2_g(const Argon2Block& x, const Argon2Block& y) noexcept {
    Argon2Block r{};
    for (int i = 0; i < 128; ++i) r.v[i] = x.v[i] ^ y.v[i];
    Argon2Block z = r;
    // Row-wise P
    for (int row = 0; row < 8; ++row) {
        std::uint64_t* ptrs[16];
        for (int i = 0; i < 16; ++i) ptrs[i] = &z.v[row * 16 + i];
        blake2_p16(ptrs);
    }
    // Column-wise P
    for (int col = 0; col < 8; ++col) {
        std::uint64_t* ptrs[16];
        for (int row = 0; row < 8; ++row) {
            ptrs[2 * row] = &z.v[row * 16 + 2 * col];
            ptrs[2 * row + 1] = &z.v[row * 16 + 2 * col + 1];
        }
        blake2_p16(ptrs);
    }
    for (int i = 0; i < 128; ++i) z.v[i] ^= r.v[i];
    return z;
}

[[nodiscard]] std::vector<std::uint8_t> argon2_h_prime(std::uint32_t out_len, std::span<const std::uint8_t> input) {
    std::vector<std::uint8_t> buf(4 + input.size());
    write_le32(buf.data(), out_len);
    if (!input.empty()) std::memcpy(buf.data() + 4, input.data(), input.size());
    if (out_len <= 64) return blake2b(buf, out_len);

    std::vector<std::uint8_t> out;
    out.reserve(out_len);
    std::uint32_t r = (out_len + 31u) / 32u - 2u;
    auto vi = blake2b(buf, 64);
    out.insert(out.end(), vi.begin(), vi.begin() + 32);
    for (std::uint32_t i = 2; i <= r; ++i) {
        vi = blake2b(vi, 64);
        out.insert(out.end(), vi.begin(), vi.begin() + 32);
    }
    std::uint32_t rem = out_len - 32u * r;
    auto vlast = blake2b(vi, rem);
    out.insert(out.end(), vlast.begin(), vlast.end());
    return out;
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
// BN254 Field & Pairing Core (256-bit Montgomery Fp, Fp2, Fp6, Fp12, G1, G2)
// =============================================================================
using U256 = std::array<std::uint64_t, 4>;

// BN254 base field prime p = 0x30644e72e131a029b85045b68181585d97816a916871ca8d3c208c16d87cfd47
constexpr U256 kBn254P = {
    0x3c208c16d87cfd47ULL, 0x97816a916871ca8dULL, 0xb85045b68181585dULL, 0x30644e72e131a029ULL
};
// BN254 scalar field prime r = 0x30644e72e131a029b85045b68181585d2833e84879b9709143e1f593f0000001
constexpr U256 kBn254R = {
    0x43e1f593f0000001ULL, 0x2833e84879b97091ULL, 0xb85045b68181585dULL, 0x30644e72e131a029ULL
};
// 6*u + 2 = 29793968203157093288 = 0x19d797039be763ba8 (65 bits, bit 64 = 1, lower 64 bits below)
constexpr std::uint64_t kAteLoopLo = 0x9d797039be763ba8ULL;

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

[[nodiscard]] inline U256 u256_add_mod(const U256& a, const U256& b, const U256& mod) noexcept {
    U256 s{};
    u128 c = 0;
    for (int i = 0; i < 4; ++i) {
        c += static_cast<u128>(a[i]) + b[i];
        s[i] = static_cast<std::uint64_t>(c);
        c >>= 64;
    }
    if (c || u256_cmp(s, mod) >= 0) {
        std::uint64_t borrow = 0;
        for (int i = 0; i < 4; ++i) {
            u128 d = static_cast<u128>(s[i]) - mod[i] - borrow;
            s[i] = static_cast<std::uint64_t>(d);
            borrow = (d >> 127) ? 1 : 0;
        }
    }
    return s;
}

[[nodiscard]] inline U256 u256_sub_mod(const U256& a, const U256& b, const U256& mod) noexcept {
    U256 d{};
    std::uint64_t borrow = 0;
    for (int i = 0; i < 4; ++i) {
        u128 v = static_cast<u128>(a[i]) - b[i] - borrow;
        d[i] = static_cast<std::uint64_t>(v);
        borrow = (v >> 127) ? 1 : 0;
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
}

struct MontCtx {
    U256 mod{};
    std::uint64_t inv = 0; // -mod^-1 mod 2^64
    U256 r1{};             // 2^256 mod mod
    U256 r2{};             // 2^512 mod mod

    static MontCtx build(const U256& m) {
        MontCtx ctx{};
        ctx.mod = m;
        // Newton-Raphson for inv = -m[0]^-1 mod 2^64
        std::uint64_t x = 1;
        for (int i = 0; i < 6; ++i) x *= (2ULL - m[0] * x);
        ctx.inv = ~x + 1ULL; // -x mod 2^64

        BigUint bm;
        bm.limbs.assign(m.begin(), m.end());
        bm.trim();
        BigUint b256;
        b256.limbs.assign(5, 0);
        b256.limbs[4] = 1;
        BigUint br1 = BigUint::mod(b256, bm);
        BigUint br2 = BigUint::mod_mul(br1, br1, bm);
        for (std::size_t i = 0; i < std::min<std::size_t>(4, br1.limbs.size()); ++i) ctx.r1[i] = br1.limbs[i];
        for (std::size_t i = 0; i < std::min<std::size_t>(4, br2.limbs.size()); ++i) ctx.r2[i] = br2.limbs[i];
        return ctx;
    }

    [[nodiscard]] U256 mont_mul(const U256& a, const U256& b) const noexcept {
        std::uint64_t t[9] = {};
        for (int i = 0; i < 4; ++i) {
            u128 carry = 0;
            for (int j = 0; j < 4; ++j) {
                carry += static_cast<u128>(a[i]) * b[j] + t[i + j];
                t[i + j] = static_cast<std::uint64_t>(carry);
                carry >>= 64;
            }
            t[i + 4] = static_cast<std::uint64_t>(carry);
        }
        for (int i = 0; i < 4; ++i) {
            std::uint64_t u = t[i] * inv;
            u128 carry = 0;
            for (int j = 0; j < 4; ++j) {
                carry += static_cast<u128>(u) * mod[j] + t[i + j];
                t[i + j] = static_cast<std::uint64_t>(carry);
                carry >>= 64;
            }
            for (int k = i + 4; k < 9 && carry; ++k) {
                carry += t[k];
                t[k] = static_cast<std::uint64_t>(carry);
                carry >>= 64;
            }
        }
        U256 res = {t[4], t[5], t[6], t[7]};
        if (t[8] || u256_cmp(res, mod) >= 0) {
            std::uint64_t borrow = 0;
            for (int i = 0; i < 4; ++i) {
                u128 d = static_cast<u128>(res[i]) - mod[i] - borrow;
                res[i] = static_cast<std::uint64_t>(d);
                borrow = (d >> 127) ? 1 : 0;
            }
        }
        return res;
    }

    [[nodiscard]] U256 to_mont(const U256& a) const noexcept { return mont_mul(a, r2); }
    [[nodiscard]] U256 from_mont(const U256& a) const noexcept {
        constexpr U256 one = {1, 0, 0, 0};
        return mont_mul(a, one);
    }
};

const MontCtx& fp_ctx() {
    static const MontCtx ctx = MontCtx::build(kBn254P);
    return ctx;
}

const MontCtx& fr_ctx() {
    static const MontCtx ctx = MontCtx::build(kBn254R);
    return ctx;
}

// Montgomery Fp element
struct Fp {
    U256 m{}; // Montgomery representation

    static Fp zero() noexcept { return Fp{{0, 0, 0, 0}}; }
    static Fp one() noexcept { return Fp{fp_ctx().r1}; }
    static Fp from_std(const U256& v) noexcept { return Fp{fp_ctx().to_mont(v)}; }
    static Fp from_u64(std::uint64_t v) noexcept { return from_std({v, 0, 0, 0}); }
    [[nodiscard]] U256 to_std() const noexcept { return fp_ctx().from_mont(m); }
    [[nodiscard]] bool is_zero() const noexcept { return u256_is_zero(m); }
    bool operator==(const Fp&) const noexcept = default;
};

[[nodiscard]] inline Fp operator+(const Fp& a, const Fp& b) noexcept { return Fp{u256_add_mod(a.m, b.m, kBn254P)}; }
[[nodiscard]] inline Fp operator-(const Fp& a, const Fp& b) noexcept { return Fp{u256_sub_mod(a.m, b.m, kBn254P)}; }
[[nodiscard]] inline Fp operator-(const Fp& a) noexcept { return a.is_zero() ? a : Fp{u256_sub_mod(kBn254P, a.m, kBn254P)}; }
[[nodiscard]] inline Fp operator*(const Fp& a, const Fp& b) noexcept { return Fp{fp_ctx().mont_mul(a.m, b.m)}; }
[[nodiscard]] inline Fp fp_sqr(const Fp& a) noexcept { return a * a; }

[[nodiscard]] Fp fp_pow(const Fp& base, const U256& exp) noexcept {
    Fp r = Fp::one();
    Fp b = base;
    for (int limb = 0; limb < 4; ++limb) {
        std::uint64_t w = exp[limb];
        for (int bit = 0; bit < 64; ++bit) {
            if ((w >> bit) & 1ULL) r = r * b;
            b = fp_sqr(b);
        }
    }
    return r;
}

[[nodiscard]] Fp fp_inv(const Fp& a) noexcept {
    if (a.is_zero()) return Fp::zero();
    // Fermat's little theorem: a^(p-2) mod p
    constexpr U256 pm2 = {
        kBn254P[0] - 2ULL, kBn254P[1], kBn254P[2], kBn254P[3]
    };
    return fp_pow(a, pm2);
}

// Fp2 = Fp[u] / (u^2 + 1)
struct Fp2 {
    Fp c0{};
    Fp c1{};

    static Fp2 zero() noexcept { return {Fp::zero(), Fp::zero()}; }
    static Fp2 one() noexcept { return {Fp::one(), Fp::zero()}; }
    [[nodiscard]] bool is_zero() const noexcept { return c0.is_zero() && c1.is_zero(); }
    [[nodiscard]] Fp2 conj() const noexcept { return {c0, -c1}; }
    bool operator==(const Fp2&) const noexcept = default;
};

[[nodiscard]] inline Fp2 operator+(const Fp2& a, const Fp2& b) noexcept { return {a.c0 + b.c0, a.c1 + b.c1}; }
[[nodiscard]] inline Fp2 operator-(const Fp2& a, const Fp2& b) noexcept { return {a.c0 - b.c0, a.c1 - b.c1}; }
[[nodiscard]] inline Fp2 operator-(const Fp2& a) noexcept { return {-a.c0, -a.c1}; }
[[nodiscard]] inline Fp2 operator*(const Fp2& a, const Fp2& b) noexcept {
    Fp t0 = a.c0 * b.c0;
    Fp t1 = a.c1 * b.c1;
    Fp t2 = (a.c0 + a.c1) * (b.c0 + b.c1);
    return {t0 - t1, t2 - t0 - t1};
}
[[nodiscard]] inline Fp2 fp2_mul_fp(const Fp2& a, const Fp& s) noexcept { return {a.c0 * s, a.c1 * s}; }
[[nodiscard]] inline Fp2 fp2_sqr(const Fp2& a) noexcept {
    Fp ab = a.c0 * a.c1;
    return {(a.c0 + a.c1) * (a.c0 - a.c1), ab + ab};
}
[[nodiscard]] inline Fp2 fp2_inv(const Fp2& a) noexcept {
    Fp norm = fp_sqr(a.c0) + fp_sqr(a.c1);
    Fp inv_n = fp_inv(norm);
    return {a.c0 * inv_n, -(a.c1 * inv_n)};
}
// Multiply by xi = 9 + u
[[nodiscard]] inline Fp2 fp2_mul_xi(const Fp2& a) noexcept {
    Fp x0_2 = a.c0 + a.c0;
    Fp x0_4 = x0_2 + x0_2;
    Fp x0_8 = x0_4 + x0_4;
    Fp x0_9 = x0_8 + a.c0;

    Fp x1_2 = a.c1 + a.c1;
    Fp x1_4 = x1_2 + x1_2;
    Fp x1_8 = x1_4 + x1_4;
    Fp x1_9 = x1_8 + a.c1;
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

    static Fp6 zero() noexcept { return {Fp2::zero(), Fp2::zero(), Fp2::zero()}; }
    static Fp6 one() noexcept { return {Fp2::one(), Fp2::zero(), Fp2::zero()}; }
    bool operator==(const Fp6&) const noexcept = default;
};

[[nodiscard]] inline Fp6 operator+(const Fp6& a, const Fp6& b) noexcept { return {a.c0 + b.c0, a.c1 + b.c1, a.c2 + b.c2}; }
[[nodiscard]] inline Fp6 operator-(const Fp6& a, const Fp6& b) noexcept { return {a.c0 - b.c0, a.c1 - b.c1, a.c2 - b.c2}; }
[[nodiscard]] inline Fp6 operator-(const Fp6& a) noexcept { return {-a.c0, -a.c1, -a.c2}; }
[[nodiscard]] inline Fp6 fp6_mul_v(const Fp6& a) noexcept { return {fp2_mul_xi(a.c2), a.c0, a.c1}; }
[[nodiscard]] inline Fp6 operator*(const Fp6& a, const Fp6& b) noexcept {
    Fp2 v0 = a.c0 * b.c0;
    Fp2 v1 = a.c1 * b.c1;
    Fp2 v2 = a.c2 * b.c2;
    Fp2 c0 = v0 + fp2_mul_xi((a.c1 + a.c2) * (b.c1 + b.c2) - v1 - v2);
    Fp2 c1 = (a.c0 + a.c1) * (b.c0 + b.c1) - v0 - v1 + fp2_mul_xi(v2);
    Fp2 c2 = (a.c0 + a.c2) * (b.c0 + b.c2) - v0 + v1 - v2;
    return {c0, c1, c2};
}
[[nodiscard]] inline Fp6 fp6_inv(const Fp6& a) noexcept {
    Fp2 t0 = fp2_sqr(a.c0) - fp2_mul_xi(a.c1 * a.c2);
    Fp2 t1 = fp2_mul_xi(fp2_sqr(a.c2)) - a.c0 * a.c1;
    Fp2 t2 = fp2_sqr(a.c1) - a.c0 * a.c2;
    Fp2 norm = a.c0 * t0 + fp2_mul_xi(a.c2 * t1 + a.c1 * t2);
    Fp2 inv_n = fp2_inv(norm);
    return {t0 * inv_n, t1 * inv_n, t2 * inv_n};
}

// Fp12 = Fp6[w] / (w^2 - v)
struct Fp12 {
    Fp6 c0{}, c1{};

    static Fp12 one() noexcept { return {Fp6::one(), Fp6::zero()}; }
    [[nodiscard]] Fp12 conj() const noexcept { return {c0, -c1}; }
    bool operator==(const Fp12&) const noexcept = default;
};

[[nodiscard]] inline Fp12 operator*(const Fp12& a, const Fp12& b) noexcept {
    Fp6 v0 = a.c0 * b.c0;
    Fp6 v1 = a.c1 * b.c1;
    return {v0 + fp6_mul_v(v1), (a.c0 + a.c1) * (b.c0 + b.c1) - v0 - v1};
}
[[nodiscard]] inline Fp12 fp12_sqr(const Fp12& a) noexcept {
    Fp6 ab = a.c0 * a.c1;
    return {(a.c0 + a.c1) * (a.c0 + fp6_mul_v(a.c1)) - ab - fp6_mul_v(ab), ab + ab};
}
[[nodiscard]] inline Fp12 fp12_inv(const Fp12& a) noexcept {
    Fp6 norm = (a.c0 * a.c0) - fp6_mul_v(a.c1 * a.c1);
    Fp6 inv_n = fp6_inv(norm);
    return {a.c0 * inv_n, -(a.c1 * inv_n)};
}

struct Bn254PairingConsts {
    Fp2 g1, g2, g3, g4, g5; // xi^((p-1)/6 * k) for k=1..5
    Fp2 twist_b;            // 3 / (9 + u)
    BigUint hard_exp;       // (p^4 - p^2 + 1) / r

    static Bn254PairingConsts build() {
        Bn254PairingConsts c{};
        BigUint bp, br;
        bp.limbs.assign(kBn254P.begin(), kBn254P.end());
        bp.trim();
        br.limbs.assign(kBn254R.begin(), kBn254R.end());
        br.trim();

        BigUint pm1 = BigUint::sub(bp, BigUint(1));
        auto [q6, rem6] = BigUint::divmod(pm1, BigUint(6));
        (void)rem6;

        Fp2 xi = {Fp::from_u64(9), Fp::from_u64(1)};
        c.g1 = fp2_pow_big(xi, q6);
        c.g2 = fp2_sqr(c.g1);
        c.g3 = c.g2 * c.g1;
        c.g4 = fp2_sqr(c.g2);
        c.g5 = c.g4 * c.g1;

        c.twist_b = fp2_mul_fp(fp2_inv(xi), Fp::from_u64(3));

        BigUint p2 = BigUint::mul(bp, bp);
        BigUint p4 = BigUint::mul(p2, p2);
        BigUint phi12 = BigUint::add(BigUint::sub(p4, p2), BigUint(1));
        auto [q_hard, rem_hard] = BigUint::divmod(phi12, br);
        (void)rem_hard;
        c.hard_exp = std::move(q_hard);
        return c;
    }
};

const Bn254PairingConsts& pairing_consts() {
    static const Bn254PairingConsts c = Bn254PairingConsts::build();
    return c;
}

[[nodiscard]] Fp12 fp12_frob1(const Fp12& a) noexcept {
    const auto& c = pairing_consts();
    Fp6 n0{a.c0.c0.conj(), a.c0.c1.conj() * c.g2, a.c0.c2.conj() * c.g4};
    Fp6 n1{a.c1.c0.conj() * c.g1, a.c1.c1.conj() * c.g3, a.c1.c2.conj() * c.g5};
    return {n0, n1};
}

[[nodiscard]] Fp12 fp12_pow_big(const Fp12& base, const BigUint& exp) noexcept {
    Fp12 r = Fp12::one();
    Fp12 b = base;
    for (std::size_t i = 0; i < exp.bit_length(); ++i) {
        if (exp.get_bit(i)) r = r * b;
        b = fp12_sqr(b);
    }
    return r;
}

// Internal G1 / G2 affine points in Montgomery Fp/Fp2 for fast pairing & curve ops
struct G1M {
    Fp x{}, y{};
    bool inf = true;
};

struct G2M {
    Fp2 x{}, y{};
    bool inf = true;
};

[[nodiscard]] G1M to_g1m(const Bn254G1& p) noexcept {
    if (p.infinity) return G1M{};
    return G1M{Fp::from_std(p.x), Fp::from_std(p.y), false};
}

[[nodiscard]] Bn254G1 from_g1m(const G1M& p) noexcept {
    if (p.inf) return Bn254G1{};
    return Bn254G1{p.x.to_std(), p.y.to_std(), false};
}

[[nodiscard]] G2M to_g2m(const Bn254G2& p) noexcept {
    if (p.infinity) return G2M{};
    return G2M{{Fp::from_std(p.x.c0), Fp::from_std(p.x.c1)}, {Fp::from_std(p.y.c0), Fp::from_std(p.y.c1)}, false};
}

[[nodiscard]] Bn254G2 from_g2m(const G2M& p) noexcept {
    if (p.inf) return Bn254G2{};
    return Bn254G2{{p.x.c0.to_std(), p.x.c1.to_std()}, {p.y.c0.to_std(), p.y.c1.to_std()}, false};
}

[[nodiscard]] G1M g1m_add(const G1M& a, const G1M& b) noexcept {
    if (a.inf) return b;
    if (b.inf) return a;
    if (a.x == b.x) {
        if (a.y == b.y) {
            if (a.y.is_zero()) return G1M{};
            Fp x2 = fp_sqr(a.x);
            Fp num = x2 + x2 + x2;
            Fp den = a.y + a.y;
            Fp lam = num * fp_inv(den);
            Fp x3 = fp_sqr(lam) - a.x - a.x;
            Fp y3 = lam * (a.x - x3) - a.y;
            return {x3, y3, false};
        }
        return G1M{};
    }
    Fp lam = (b.y - a.y) * fp_inv(b.x - a.x);
    Fp x3 = fp_sqr(lam) - a.x - b.x;
    Fp y3 = lam * (a.x - x3) - a.y;
    return {x3, y3, false};
}

[[nodiscard]] G2M g2m_add(const G2M& a, const G2M& b) noexcept {
    if (a.inf) return b;
    if (b.inf) return a;
    if (a.x == b.x) {
        if (a.y == b.y) {
            if (a.y.is_zero()) return G2M{};
            Fp2 x2 = fp2_sqr(a.x);
            Fp2 num = x2 + x2 + x2;
            Fp2 den = a.y + a.y;
            Fp2 lam = num * fp2_inv(den);
            Fp2 x3 = fp2_sqr(lam) - a.x - a.x;
            Fp2 y3 = lam * (a.x - x3) - a.y;
            return {x3, y3, false};
        }
        return G2M{};
    }
    Fp2 lam = (b.y - a.y) * fp2_inv(b.x - a.x);
    Fp2 x3 = fp2_sqr(lam) - a.x - b.x;
    Fp2 y3 = lam * (a.x - x3) - a.y;
    return {x3, y3, false};
}

[[nodiscard]] G2M g2m_frob(const G2M& q) noexcept {
    if (q.inf) return q;
    const auto& c = pairing_consts();
    return {q.x.conj() * c.g2, q.y.conj() * c.g3, false};
}

// D-type twist line evaluation l_{T, R}(P) = yP - lam*xP*w + (lam*xT - yT)*v*w
[[nodiscard]] Fp12 eval_line_double(G2M& t, const G1M& p) noexcept {
    if (t.inf || t.y.is_zero()) {
        t = G2M{};
        return Fp12::one();
    }
    Fp2 x2 = fp2_sqr(t.x);
    Fp2 lam = (x2 + x2 + x2) * fp2_inv(t.y + t.y);
    Fp2 x3 = fp2_sqr(lam) - t.x - t.x;
    Fp2 y3 = lam * (t.x - x3) - t.y;
    Fp2 c10 = -(fp2_mul_fp(lam, p.x));
    Fp2 c11 = lam * t.x - t.y;
    t = {x3, y3, false};
    return {Fp6{{p.y, Fp::zero()}, Fp2::zero(), Fp2::zero()}, Fp6{c10, c11, Fp2::zero()}};
}

[[nodiscard]] Fp12 eval_line_add(G2M& t, const G2M& q, const G1M& p) noexcept {
    if (t.inf) {
        t = q;
        return Fp12::one();
    }
    if (q.inf) return Fp12::one();
    if (t.x == q.x) {
        if (t.y == q.y) return eval_line_double(t, p);
        t = G2M{};
        return Fp12::one();
    }
    Fp2 lam = (q.y - t.y) * fp2_inv(q.x - t.x);
    Fp2 x3 = fp2_sqr(lam) - t.x - q.x;
    Fp2 y3 = lam * (t.x - x3) - t.y;
    Fp2 c10 = -(fp2_mul_fp(lam, p.x));
    Fp2 c11 = lam * t.x - t.y;
    t = {x3, y3, false};
    return {Fp6{{p.y, Fp::zero()}, Fp2::zero(), Fp2::zero()}, Fp6{c10, c11, Fp2::zero()}};
}

[[nodiscard]] Fp12 bn254_miller_loop(const G1M& p, const G2M& q) noexcept {
    if (p.inf || q.inf) return Fp12::one();
    G2M t = q;
    Fp12 f = Fp12::one();
    // 6u + 2 = (kAteLoopHi << 64) | kAteLoopLo, MSB is bit 64 (value 1)
    for (int bit = 63; bit >= 0; --bit) {
        f = fp12_sqr(f) * eval_line_double(t, p);
        if ((kAteLoopLo >> bit) & 1ULL) {
            f = f * eval_line_add(t, q, p);
        }
    }
    G2M q1 = g2m_frob(q);
    G2M q2 = g2m_frob(q1);
    q2.y = -q2.y;
    f = f * eval_line_add(t, q1, p);
    f = f * eval_line_add(t, q2, p);
    return f;
}

[[nodiscard]] Fp12 bn254_final_exp(const Fp12& f) noexcept {
    // Easy part: f1 = f^(p^6 - 1), f2 = f1^(p^2 + 1)
    Fp12 f1 = f.conj() * fp12_inv(f);
    Fp12 f2 = fp12_frob1(fp12_frob1(f1)) * f1;
    // Hard part: f2^((p^4 - p^2 + 1) / r)
    return fp12_pow_big(f2, pairing_consts().hard_exp);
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
    BigUint ten(10);
    for (char c : dec) {
        if (c < '0' || c > '9') return std::nullopt;
        acc = add(mul(acc, ten), BigUint(static_cast<std::uint64_t>(c - '0')));
    }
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

namespace {

BigUint divide_remainder(const BigUint& dividend, const BigUint& divisor, BigUint* quotient) {
    if (divisor.is_zero()) throw std::runtime_error("BigUint division by zero");
    const int order = BigUint::cmp(dividend, divisor);
    if (order < 0) return dividend;
    if (order == 0) {
        if (quotient) quotient->limbs.push_back(1);
        return {};
    }

    // The highest n - 1 limbs already fit below an n-limb divisor. With a
    // seeded remainder, each remaining limb contributes all 64 bits.
    const auto prefix_limbs = divisor.limbs.size() - 1;
    const auto bits = prefix_limbs == 0 ? dividend.bit_length() : (dividend.limbs.size() - prefix_limbs) * 64;
    BigUint remainder;
    remainder.limbs.reserve(divisor.limbs.size() + 1);
    remainder.limbs.assign(dividend.limbs.end() - prefix_limbs, dividend.limbs.end());
    if (quotient) quotient->limbs.resize((bits + 63) / 64);
    for (std::size_t i = bits; i-- > 0;) {
        std::uint64_t carry = dividend.get_bit(i);
        for (auto& limb : remainder.limbs) {
            const auto next = limb >> 63;
            limb = (limb << 1) | carry;
            carry = next;
        }
        if (carry) remainder.limbs.push_back(carry);
        if (BigUint::cmp(remainder, divisor) >= 0) {
            subtract_in_place(remainder, divisor);
            if (quotient) quotient->limbs[i / 64] |= (1ULL << (i % 64));
        }
    }
    return remainder;
}

} // namespace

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

// Verification-only arithmetic on public values. Key generation, blinding
// and private signing continue to use the existing BigUint arithmetic.
class PublicMontgomery1024 {
    static constexpr std::size_t N = 16;
public:
    using Limbs = std::array<std::uint64_t, N>;

    explicit PublicMontgomery1024(const BigUint& modulus) {
        std::copy_n(modulus.limbs.begin(), N, modulus_.begin());
        // Newton iteration doubles the correct bits of the inverse of the odd low limb.
        std::uint64_t inverse = 1;
        for (int i = 0; i < 6; ++i) inverse *= 2 - modulus_[0] * inverse;
        inverse_ = 0 - inverse;
        BigUint radix_squared;
        radix_squared.limbs.assign(2 * N + 1, 0);
        radix_squared.limbs.back() = 1;
        r_squared_ = import(BigUint::mod(radix_squared, modulus));
    }

    [[nodiscard]] static bool supports(const BigUint& modulus) noexcept {
        return modulus.limbs.size() == N && modulus.limbs.back() != 0 && modulus.is_odd();
    }

    [[nodiscard]] static Limbs import(const BigUint& reduced) noexcept {
        Limbs limbs{};
        std::copy(reduced.limbs.begin(), reduced.limbs.end(), limbs.begin());
        return limbs;
    }

    [[nodiscard]] static BigUint export_standard(const Limbs& limbs) {
        BigUint value;
        value.limbs.assign(limbs.begin(), limbs.end());
        value.trim();
        return value;
    }

    [[nodiscard]] Limbs multiply(const Limbs& a, const Limbs& b) const noexcept {
        std::array<std::uint64_t, 2 * N + 1> wide{};
        for (std::size_t i = 0; i < N; ++i) {
            u128 carry = 0;
            for (std::size_t j = 0; j < N; ++j) {
                carry += static_cast<u128>(a[i]) * b[j] + wide[i + j];
                wide[i + j] = static_cast<std::uint64_t>(carry);
                carry >>= 64;
            }
            wide[i + N] = static_cast<std::uint64_t>(carry);
        }
        for (std::size_t i = 0; i < N; ++i) {
            const std::uint64_t q = wide[i] * inverse_;
            u128 carry = 0;
            for (std::size_t j = 0; j < N; ++j) {
                carry += static_cast<u128>(q) * modulus_[j] + wide[i + j];
                wide[i + j] = static_cast<std::uint64_t>(carry);
                carry >>= 64;
            }
            for (std::size_t j = i + N; j < wide.size(); ++j) {
                carry += wide[j];
                wide[j] = static_cast<std::uint64_t>(carry);
                carry >>= 64;
            }
        }

        // The REDC output is below twice the modulus. The extra limb is 0 or 1.
        Limbs difference{};
        std::uint64_t borrow = 0;
        for (std::size_t i = 0; i < N; ++i) {
            const auto d = static_cast<u128>(wide[i + N]) - modulus_[i] - borrow;
            difference[i] = static_cast<std::uint64_t>(d);
            borrow = static_cast<std::uint64_t>(d >> 127);
        }
        const std::uint64_t mask = hide_mask_from_optimizer(0 - (wide.back() | (1 - borrow)));
        Limbs reduced{};
        for (std::size_t i = 0; i < N; ++i) {
            reduced[i] = (difference[i] & mask) | (wide[i + N] & ~mask);
        }
        return reduced;
    }

    [[nodiscard]] BigUint power_65537(const BigUint& reduced_base) const {
        constexpr Limbs one{1};
        const auto base = multiply(import(reduced_base), r_squared_);
        auto squares = base;
        for (int i = 0; i < 16; ++i) squares = multiply(squares, squares);
        return export_standard(multiply(multiply(squares, base), one));
    }

private:
    Limbs modulus_{};
    Limbs r_squared_{};
    std::uint64_t inverse_ = 0;
};

} // namespace

BigUint BigUint::mod_pow(const BigUint& base, const BigUint& exp, const BigUint& m) {
    if (m.limbs.size() == 1 && m.limbs[0] == 1) return BigUint(0);
    BigUint r(1);
    BigUint b = mod(base, m);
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
        if (mod(n, BigUint(p)).is_zero()) return false;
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
        BigUint n = BigUint::mul(p, q);
        if (n.bit_length() < bits - 1) continue;
        BigUint phi = BigUint::mul(BigUint::sub(p, BigUint(1)), BigUint::sub(q, BigUint(1)));
        auto d = BigUint::mod_inv(e, phi);
        if (!d) continue;
        BlindRsaKeyPair kp;
        kp.pub.n = std::move(n);
        kp.pub.e = e;
        kp.pub.mod_bytes = (kp.pub.n.bit_length() + 7) / 8;
        kp.d = std::move(*d);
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
    BigUint z = BigUint::mod_pow(b, kp.d, kp.pub.n);
    return z.to_be_bytes(k);
}

namespace {

bool verify_rsa_pss(
    const BlindRsaPublicKey& pub,
    std::span<const std::uint8_t> message,
    std::span<const std::uint8_t> signature,
    bool allow_public_fast_path) {
    std::size_t n_bits = pub.n.bit_length();
    std::size_t k = pub.mod_bytes ? pub.mod_bytes : (n_bits + 7) / 8;
    if (signature.size() != k || n_bits < 512) return false;
    BigUint s = BigUint::from_be_bytes(signature);
    if (BigUint::cmp(s, pub.n) >= 0) return false;
    // s is already checked to be below n. Specialize only the public
    // 1024-bit issuer representation and the service's standard exponent.
    const bool fast = allow_public_fast_path && n_bits == 1024 && PublicMontgomery1024::supports(pub.n)
        && pub.e.limbs.size() == 1 && pub.e.limbs[0] == 65537;
    BigUint m = fast ? PublicMontgomery1024(pub.n).power_65537(s)
                     : BigUint::mod_pow(s, pub.e, pub.n);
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
    // Verify before releasing the unblinded signature with the original arithmetic.
    if (!verify_rsa_pss(pub, state.prepared_msg, sig, false)) return std::nullopt;
    return sig;
}

bool blind_rsa_verify(
    const BlindRsaPublicKey& pub,
    std::span<const std::uint8_t> message,
    std::span<const std::uint8_t> signature) {
    return verify_rsa_pss(pub, message, signature, true);
}

// =============================================================================
// 3. BLAKE2b & RFC 9106 Argon2id Implementation
// =============================================================================
std::vector<std::uint8_t> blake2b(
    std::span<const std::uint8_t> data,
    std::size_t out_len,
    std::span<const std::uint8_t> key) {
    if (out_len == 0 || out_len > 64 || key.size() > 64) {
        throw std::runtime_error("Invalid BLAKE2b output or key length.");
    }
    std::array<std::uint64_t, 8> h = kBlake2bIv;
    h[0] ^= 0x01010000ULL ^ (static_cast<std::uint64_t>(key.size()) << 8) ^ static_cast<std::uint64_t>(out_len);

    std::uint8_t buf[128] = {};
    std::size_t buf_len = 0;
    u128 t = 0;

    auto feed = [&](std::span<const std::uint8_t> chunk) {
        std::size_t off = 0;
        while (off < chunk.size()) {
            if (buf_len == 128) {
                t += 128;
                blake2b_compress(h, buf, t, false);
                buf_len = 0;
            }
            std::size_t take = std::min<std::size_t>(128 - buf_len, chunk.size() - off);
            std::memcpy(buf + buf_len, chunk.data() + off, take);
            buf_len += take;
            off += take;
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
    return std::vector<std::uint8_t>(raw, raw + out_len);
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

    std::vector<std::uint8_t> h0_in;
    auto push_u32 = [&](std::uint32_t v) {
        std::uint8_t b[4];
        write_le32(b, v);
        h0_in.insert(h0_in.end(), b, b + 4);
    };
    auto push_bytes = [&](std::span<const std::uint8_t> s) {
        push_u32(static_cast<std::uint32_t>(s.size()));
        h0_in.insert(h0_in.end(), s.begin(), s.end());
    };
    push_u32(p); push_u32(tag_len); push_u32(m); push_u32(t); push_u32(version); push_u32(type_id);
    push_bytes(password);
    push_bytes(salt);
    push_bytes(secret);
    push_bytes(associated_data);
    auto h0 = blake2b(h0_in, 64);

    const std::uint32_t m_prime = 4u * p * (m / (4u * p));
    const std::uint32_t q = m_prime / p;
    const std::uint32_t seg_len = q / 4u;

    std::vector<Argon2Block> mem(m_prime);
    auto blk_at = [&](std::uint32_t lane, std::uint32_t idx) -> Argon2Block& {
        return mem[static_cast<std::size_t>(lane) * q + idx];
    };

    std::uint8_t init_in[72];
    std::memcpy(init_in, h0.data(), 64);
    for (std::uint32_t lane = 0; lane < p; ++lane) {
        for (std::uint32_t idx = 0; idx < 2; ++idx) {
            write_le32(init_in + 64, idx);
            write_le32(init_in + 68, lane);
            auto raw = argon2_h_prime(1024, init_in);
            auto& b = blk_at(lane, idx);
            for (int w = 0; w < 128; ++w) b.v[w] = read_le64(raw.data() + w * 8);
        }
    }

    const Argon2Block zero_blk{};
    for (std::uint32_t pass = 0; pass < t; ++pass) {
        for (std::uint32_t slice = 0; slice < 4; ++slice) {
            const bool data_indep = (pass == 0 && slice < 2);
            for (std::uint32_t lane = 0; lane < p; ++lane) {
                Argon2Block addr_blk{}, in_blk{};
                if (data_indep) {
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
                        std::uint32_t pos_in_addr = index % 128;
                        if (pos_in_addr == 0 || (index == start_idx && in_blk.v[6] == 0)) {
                            in_blk.v[6] = (index / 128) + 1;
                            addr_blk = argon2_g(zero_blk, argon2_g(zero_blk, in_blk));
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

                    Argon2Block next_b = argon2_g(blk_at(lane, prev), blk_at(ref_lane, ref_idx));
                    if (pass == 0) {
                        blk_at(lane, cur) = next_b;
                    } else {
                        auto& dst = blk_at(lane, cur);
                        for (int w = 0; w < 128; ++w) dst.v[w] ^= next_b.v[w];
                    }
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
    return argon2_h_prime(tag_len, final_bytes);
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
    return Bn254Scalar{u256_add_mod(a.limbs, b.limbs, kBn254R)};
}

Bn254Scalar Bn254Scalar::mul(const Bn254Scalar& a, const Bn254Scalar& b) noexcept {
    const auto& ctx = fr_ctx();
    return Bn254Scalar{ctx.from_mont(ctx.mont_mul(ctx.to_mont(a.limbs), ctx.to_mont(b.limbs)))};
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

Bn254G1 Bn254G1::add(const Bn254G1& a, const Bn254G1& b) noexcept { return from_g1m(g1m_add(to_g1m(a), to_g1m(b))); }

Bn254G1 Bn254G1::neg(const Bn254G1& a) noexcept {
    if (a.infinity || u256_is_zero(a.y)) return a;
    return Bn254G1{a.x, u256_sub_mod(kBn254P, a.y, kBn254P), false};
}

Bn254G1 Bn254G1::mul(const Bn254G1& p, const Bn254Scalar& s) noexcept {
    G1M acc{};
    G1M cur = to_g1m(p);
    for (int limb = 0; limb < 4; ++limb) {
        std::uint64_t w = s.limbs[limb];
        for (int bit = 0; bit < 64; ++bit) {
            if ((w >> bit) & 1ULL) acc = g1m_add(acc, cur);
            cur = g1m_add(cur, cur);
        }
    }
    return from_g1m(acc);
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

Bn254G2 Bn254G2::add(const Bn254G2& a, const Bn254G2& b) noexcept { return from_g2m(g2m_add(to_g2m(a), to_g2m(b))); }

Bn254G2 Bn254G2::neg(const Bn254G2& a) noexcept {
    if (a.infinity) return a;
    U256 ny0 = u256_is_zero(a.y.c0) ? a.y.c0 : u256_sub_mod(kBn254P, a.y.c0, kBn254P);
    U256 ny1 = u256_is_zero(a.y.c1) ? a.y.c1 : u256_sub_mod(kBn254P, a.y.c1, kBn254P);
    return Bn254G2{a.x, {ny0, ny1}, false};
}

Bn254G2 Bn254G2::mul(const Bn254G2& p, const Bn254Scalar& s) noexcept {
    G2M acc{};
    G2M cur = to_g2m(p);
    for (int limb = 0; limb < 4; ++limb) {
        std::uint64_t w = s.limbs[limb];
        for (int bit = 0; bit < 64; ++bit) {
            if ((w >> bit) & 1ULL) acc = g2m_add(acc, cur);
            cur = g2m_add(cur, cur);
        }
    }
    return from_g2m(acc);
}

bool bn254_pairing_check(std::span<const std::pair<Bn254G1, Bn254G2>> pairs) {
    Fp12 acc = Fp12::one();
    for (const auto& [p, q] : pairs) {
        if (!p.is_on_curve() || !q.is_on_curve()) return false;
        if (p.infinity || q.infinity) continue;
        acc = acc * bn254_miller_loop(to_g1m(p), to_g2m(q));
    }
    return bn254_final_exp(acc) == Fp12::one();
}

bool groth16_verify(
    const Groth16VerifyingKey& vk,
    const Groth16Proof& proof,
    std::span<const Bn254Scalar> public_inputs) {
    if (vk.ic.size() != public_inputs.size() + 1) return false;
    if (!vk.alpha_g1.is_on_curve() || !vk.beta_g2.is_on_curve() ||
        !vk.gamma_g2.is_on_curve() || !vk.delta_g2.is_on_curve()) return false;
    if (!proof.a.is_on_curve() || !proof.b.is_on_curve() || !proof.c.is_on_curve()) return false;
    if (proof.a.infinity || proof.b.infinity || proof.c.infinity) return false;

    // Subgroup order check on untrusted proof.b (r * B == O)
    Bn254Scalar r_ord{kBn254R};
    if (!Bn254G2::mul(proof.b, r_ord).infinity) return false;

    Bn254G1 vk_x = vk.ic[0];
    if (!vk_x.is_on_curve()) return false;
    for (std::size_t i = 0; i < public_inputs.size(); ++i) {
        if (!vk.ic[i + 1].is_on_curve()) return false;
        vk_x = Bn254G1::add(vk_x, Bn254G1::mul(vk.ic[i + 1], public_inputs[i]));
    }

    std::array<std::pair<Bn254G1, Bn254G2>, 4> pairs = {{
        {proof.a, proof.b},
        {Bn254G1::neg(vk.alpha_g1), vk.beta_g2},
        {Bn254G1::neg(vk_x), vk.gamma_g2},
        {Bn254G1::neg(proof.c), vk.delta_g2},
    }};
    return bn254_pairing_check(pairs);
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
