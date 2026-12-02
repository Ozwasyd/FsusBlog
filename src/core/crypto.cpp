module;

#if defined(__aarch64__) || defined(__ARM_NEON)
#include <arm_neon.h>
#endif
#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#endif

module fsus.crypto;

import std;
import fsus.types;
import fsus.sys;
import fsus.json;

namespace fsus::crypto {

bool fixed_time_equals(std::span<const std::uint8_t> a, std::span<const std::uint8_t> b) noexcept {
    if (a.size() != b.size()) return false;
    volatile std::uint8_t diff = 0;
    for (std::size_t i = 0; i < a.size(); ++i) {
        diff = static_cast<std::uint8_t>(diff | (a[i] ^ b[i]));
    }
    return diff == 0;
}

void fill_random(std::span<std::uint8_t> out) {
    sys::fill_entropy(out);
}

std::vector<std::uint8_t> random_bytes(std::size_t count) {
    std::vector<std::uint8_t> out(count);
    if (count > 0) fill_random(out);
    return out;
}

// ============================================================================
// SHA-256 & SHA-512 & SHA-1
// ============================================================================
namespace {

alignas(64) constexpr std::array<std::uint32_t, 64> K256 = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
};

#if (defined(__x86_64__) || defined(_M_X64)) && (defined(__clang__) || defined(__GNUC__))
__attribute__((target("sha,sse4.1")))
void sha256_compress_blocks_shani(std::array<std::uint32_t, 8>& st, const std::uint8_t* blk, std::size_t nblocks) noexcept {
    const __m128i shuf_mask = _mm_set_epi64x(0x0c0d0e0f08090a0bLL, 0x0405060700010203LL);

    __m128i tmp = _mm_shuffle_epi32(_mm_loadu_si128(reinterpret_cast<const __m128i*>(st.data())), 0xB1);     // [C,D,A,B]
    __m128i st1 = _mm_shuffle_epi32(_mm_loadu_si128(reinterpret_cast<const __m128i*>(st.data() + 4)), 0x1B); // [E,F,G,H]
    __m128i st0 = _mm_alignr_epi8(tmp, st1, 8);                                                              // [A,B,E,F]
    st1 = _mm_blend_epi16(st1, tmp, 0xF0);                                                                   // [C,D,G,H]

    for (std::size_t b = 0; b < nblocks; ++b, blk += 64) {
        const __m128i abef_save = st0;
        const __m128i cdgh_save = st1;

        __m128i m0 = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(blk + 0)), shuf_mask);
        __m128i m1 = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(blk + 16)), shuf_mask);
        __m128i m2 = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(blk + 32)), shuf_mask);
        __m128i m3 = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(blk + 48)), shuf_mask);

        #define SHA256_SHANI_RND4(MSG, KIDX)                                                               \
            do {                                                                                           \
                __m128i t_ = _mm_add_epi32(                                                                \
                    (MSG), _mm_load_si128(reinterpret_cast<const __m128i*>(K256.data() + (KIDX))));        \
                st1 = _mm_sha256rnds2_epu32(st1, st0, t_);                                                 \
                t_ = _mm_shuffle_epi32(t_, 0x0E);                                                          \
                st0 = _mm_sha256rnds2_epu32(st0, st1, t_);                                                 \
            } while (0)

        // Rounds 0..15 with pipelined schedule preparation
        SHA256_SHANI_RND4(m0, 0);
        m0 = _mm_sha256msg1_epu32(m0, m1);
        SHA256_SHANI_RND4(m1, 4);
        m1 = _mm_sha256msg1_epu32(m1, m2);
        SHA256_SHANI_RND4(m2, 8);
        m0 = _mm_add_epi32(m0, _mm_alignr_epi8(m3, m2, 4));
        m0 = _mm_sha256msg2_epu32(m0, m3);
        m2 = _mm_sha256msg1_epu32(m2, m3);
        SHA256_SHANI_RND4(m3, 12);
        m1 = _mm_add_epi32(m1, _mm_alignr_epi8(m0, m3, 4));
        m1 = _mm_sha256msg2_epu32(m1, m0);

        for (std::size_t r = 16; r < 48; r += 16) {
            m3 = _mm_sha256msg1_epu32(m3, m0);
            SHA256_SHANI_RND4(m0, r);
            m2 = _mm_add_epi32(m2, _mm_alignr_epi8(m1, m0, 4));
            m2 = _mm_sha256msg2_epu32(m2, m1);

            m0 = _mm_sha256msg1_epu32(m0, m1);
            SHA256_SHANI_RND4(m1, r + 4);
            m3 = _mm_add_epi32(m3, _mm_alignr_epi8(m2, m1, 4));
            m3 = _mm_sha256msg2_epu32(m3, m2);

            m1 = _mm_sha256msg1_epu32(m1, m2);
            SHA256_SHANI_RND4(m2, r + 8);
            m0 = _mm_add_epi32(m0, _mm_alignr_epi8(m3, m2, 4));
            m0 = _mm_sha256msg2_epu32(m0, m3);

            m2 = _mm_sha256msg1_epu32(m2, m3);
            SHA256_SHANI_RND4(m3, r + 12);
            m1 = _mm_add_epi32(m1, _mm_alignr_epi8(m0, m3, 4));
            m1 = _mm_sha256msg2_epu32(m1, m0);
        }

        // Rounds 48..63 (no more message schedule needed after m3)
        m3 = _mm_sha256msg1_epu32(m3, m0);
        SHA256_SHANI_RND4(m0, 48);
        m2 = _mm_add_epi32(m2, _mm_alignr_epi8(m1, m0, 4));
        m2 = _mm_sha256msg2_epu32(m2, m1);
        SHA256_SHANI_RND4(m1, 52);
        m3 = _mm_add_epi32(m3, _mm_alignr_epi8(m2, m1, 4));
        m3 = _mm_sha256msg2_epu32(m3, m2);
        SHA256_SHANI_RND4(m2, 56);
        SHA256_SHANI_RND4(m3, 60);
        #undef SHA256_SHANI_RND4

        st0 = _mm_add_epi32(st0, abef_save);
        st1 = _mm_add_epi32(st1, cdgh_save);
    }

    tmp = _mm_shuffle_epi32(st0, 0x1B);                                      // [F,E,B,A]
    st1 = _mm_shuffle_epi32(st1, 0xB1);                                      // [D,C,H,G]
    st0 = _mm_blend_epi16(tmp, st1, 0xF0);                                   // [D,C,B,A]
    st1 = _mm_alignr_epi8(st1, tmp, 8);                                      // [H,G,F,E]
    _mm_storeu_si128(reinterpret_cast<__m128i*>(st.data()), st0);
    _mm_storeu_si128(reinterpret_cast<__m128i*>(st.data() + 4), st1);
}
#endif

void sha256_compress_blocks(std::array<std::uint32_t, 8>& st, const std::uint8_t* blk, std::size_t nblocks) noexcept {
    if (nblocks == 0) return;
#if defined(__aarch64__) && (defined(__ARM_FEATURE_SHA2) || defined(__ARM_FEATURE_CRYPTO))
    // Keep state (abcd, efgh) AND all 16 K256 round-constant vectors pinned in NEON registers
    // across the entire multi-block loop (eliminates all per-block state spills & 16 adrp/ldr K loads).
    uint32x4_t abcd = vld1q_u32(st.data());
    uint32x4_t efgh = vld1q_u32(st.data() + 4);

    const uint32x4_t k0  = vld1q_u32(K256.data() + 0);
    const uint32x4_t k1  = vld1q_u32(K256.data() + 4);
    const uint32x4_t k2  = vld1q_u32(K256.data() + 8);
    const uint32x4_t k3  = vld1q_u32(K256.data() + 12);
    const uint32x4_t k4  = vld1q_u32(K256.data() + 16);
    const uint32x4_t k5  = vld1q_u32(K256.data() + 20);
    const uint32x4_t k6  = vld1q_u32(K256.data() + 24);
    const uint32x4_t k7  = vld1q_u32(K256.data() + 28);
    const uint32x4_t k8  = vld1q_u32(K256.data() + 32);
    const uint32x4_t k9  = vld1q_u32(K256.data() + 36);
    const uint32x4_t k10 = vld1q_u32(K256.data() + 40);
    const uint32x4_t k11 = vld1q_u32(K256.data() + 44);
    const uint32x4_t k12 = vld1q_u32(K256.data() + 48);
    const uint32x4_t k13 = vld1q_u32(K256.data() + 52);
    const uint32x4_t k14 = vld1q_u32(K256.data() + 56);
    const uint32x4_t k15 = vld1q_u32(K256.data() + 60);

    auto round4 = [&](uint32x4_t t) noexcept {
        uint32x4_t prev = abcd;
        abcd = vsha256hq_u32(abcd, efgh, t);
        efgh = vsha256h2q_u32(efgh, prev, t);
    };

    for (std::size_t b = 0; b < nblocks; ++b, blk += 64) {
        const uint32x4_t abcd0 = abcd;
        const uint32x4_t efgh0 = efgh;

        uint32x4_t m0 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(blk + 0)));
        uint32x4_t m1 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(blk + 16)));
        uint32x4_t m2 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(blk + 32)));
        uint32x4_t m3 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(blk + 48)));

        // Software-pipelined message schedule: su0/su1 run 3-4 rounds ahead of sha256h/sha256h2
        uint32x4_t t0 = vaddq_u32(m0, k0);
        m0 = vsha256su0q_u32(m0, m1);
        round4(t0);
        uint32x4_t t1 = vaddq_u32(m1, k1);
        m0 = vsha256su1q_u32(m0, m2, m3);

        m1 = vsha256su0q_u32(m1, m2);
        round4(t1);
        t0 = vaddq_u32(m2, k2);
        m1 = vsha256su1q_u32(m1, m3, m0);

        m2 = vsha256su0q_u32(m2, m3);
        round4(t0);
        t1 = vaddq_u32(m3, k3);
        m2 = vsha256su1q_u32(m2, m0, m1);

        m3 = vsha256su0q_u32(m3, m0);
        round4(t1);
        t0 = vaddq_u32(m0, k4);
        m3 = vsha256su1q_u32(m3, m1, m2);

        m0 = vsha256su0q_u32(m0, m1);
        round4(t0);
        t1 = vaddq_u32(m1, k5);
        m0 = vsha256su1q_u32(m0, m2, m3);

        m1 = vsha256su0q_u32(m1, m2);
        round4(t1);
        t0 = vaddq_u32(m2, k6);
        m1 = vsha256su1q_u32(m1, m3, m0);

        m2 = vsha256su0q_u32(m2, m3);
        round4(t0);
        t1 = vaddq_u32(m3, k7);
        m2 = vsha256su1q_u32(m2, m0, m1);

        m3 = vsha256su0q_u32(m3, m0);
        round4(t1);
        t0 = vaddq_u32(m0, k8);
        m3 = vsha256su1q_u32(m3, m1, m2);

        m0 = vsha256su0q_u32(m0, m1);
        round4(t0);
        t1 = vaddq_u32(m1, k9);
        m0 = vsha256su1q_u32(m0, m2, m3);

        m1 = vsha256su0q_u32(m1, m2);
        round4(t1);
        t0 = vaddq_u32(m2, k10);
        m1 = vsha256su1q_u32(m1, m3, m0);

        m2 = vsha256su0q_u32(m2, m3);
        round4(t0);
        t1 = vaddq_u32(m3, k11);
        m2 = vsha256su1q_u32(m2, m0, m1);

        m3 = vsha256su0q_u32(m3, m0);
        round4(t1);
        t0 = vaddq_u32(m0, k12);
        m3 = vsha256su1q_u32(m3, m1, m2);

        round4(t0);
        t1 = vaddq_u32(m1, k13);
        round4(t1);
        t0 = vaddq_u32(m2, k14);
        round4(t0);
        t1 = vaddq_u32(m3, k15);
        round4(t1);

        abcd = vaddq_u32(abcd, abcd0);
        efgh = vaddq_u32(efgh, efgh0);
    }

    vst1q_u32(st.data(), abcd);
    vst1q_u32(st.data() + 4, efgh);
#else
#if (defined(__x86_64__) || defined(_M_X64)) && (defined(__clang__) || defined(__GNUC__))
    static const bool has_shani = __builtin_cpu_supports("sha") && __builtin_cpu_supports("sse4.1");
    if (has_shani) {
        sha256_compress_blocks_shani(st, blk, nblocks);
        return;
    }
#endif
    for (std::size_t bi = 0; bi < nblocks; ++bi, blk += 64) {
        std::uint32_t w[64];
        for (int i = 0; i < 16; ++i) w[i] = read_u32_be(blk + i * 4);
        for (int i = 16; i < 64; ++i) {
            std::uint32_t s0 = std::rotr(w[i - 15], 7) ^ std::rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            std::uint32_t s1 = std::rotr(w[i - 2], 17) ^ std::rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        auto [a, b, c, d, e, f, g, h] = st;
        for (int i = 0; i < 64; ++i) {
            std::uint32_t S1 = std::rotr(e, 6) ^ std::rotr(e, 11) ^ std::rotr(e, 25);
            std::uint32_t ch = (e & f) ^ ((~e) & g);
            std::uint32_t t1 = h + S1 + ch + K256[static_cast<std::size_t>(i)] + w[i];
            std::uint32_t S0 = std::rotr(a, 2) ^ std::rotr(a, 13) ^ std::rotr(a, 22);
            std::uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            std::uint32_t t2 = S0 + maj;
            h = g; g = f; f = e; e = d + t1;
            d = c; c = b; b = a; a = t1 + t2;
        }
        st[0] += a; st[1] += b; st[2] += c; st[3] += d;
        st[4] += e; st[5] += f; st[6] += g; st[7] += h;
    }
#endif
}

inline void sha256_compress(std::array<std::uint32_t, 8>& st, const std::uint8_t* blk) noexcept {
    sha256_compress_blocks(st, blk, 1);
}

void sha512_compress(std::array<std::uint64_t, 8>& st, const std::uint8_t* blk) noexcept {
    static constexpr std::array<std::uint64_t, 80> K = {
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
        0x4cc5d4becb3e42b6ULL, 0x597f299cfc657e2aULL, 0x5fcb6fab3ad6faecULL, 0x6c44198c4a475817ULL
    };
    std::uint64_t w[80];
    for (int i = 0; i < 16; ++i) w[i] = read_u64_be(blk + i * 8);
    for (int i = 16; i < 80; ++i) {
        std::uint64_t s0 = std::rotr(w[i - 15], 1) ^ std::rotr(w[i - 15], 8) ^ (w[i - 15] >> 7);
        std::uint64_t s1 = std::rotr(w[i - 2], 19) ^ std::rotr(w[i - 2], 61) ^ (w[i - 2] >> 6);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    auto [a, b, c, d, e, f, g, h] = st;
    for (int i = 0; i < 80; ++i) {
        std::uint64_t S1 = std::rotr(e, 14) ^ std::rotr(e, 18) ^ std::rotr(e, 41);
        std::uint64_t ch = (e & f) ^ ((~e) & g);
        std::uint64_t t1 = h + S1 + ch + K[static_cast<std::size_t>(i)] + w[i];
        std::uint64_t S0 = std::rotr(a, 28) ^ std::rotr(a, 34) ^ std::rotr(a, 39);
        std::uint64_t maj = (a & b) ^ (a & c) ^ (b & c);
        std::uint64_t t2 = S0 + maj;
        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }
    st[0] += a; st[1] += b; st[2] += c; st[3] += d;
    st[4] += e; st[5] += f; st[6] += g; st[7] += h;
}

} // namespace

void Sha256::reset() noexcept {
    state_ = {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
              0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};
    total_bytes_ = 0;
    buf_len_ = 0;
}

void Sha256::update(std::span<const std::uint8_t> data) noexcept {
    total_bytes_ += data.size();
    std::size_t off = 0;
    if (buf_len_ > 0) {
        std::size_t take = std::min<std::size_t>(64 - buf_len_, data.size());
        std::memcpy(block_.data() + buf_len_, data.data(), take);
        buf_len_ += take;
        off += take;
        if (buf_len_ == 64) {
            sha256_compress(state_, block_.data());
            buf_len_ = 0;
        }
    }
    const std::size_t full_blocks = (data.size() - off) >> 6;
    if (full_blocks > 0) {
        sha256_compress_blocks(state_, data.data() + off, full_blocks);
        off += full_blocks << 6;
    }
    if (off < data.size()) {
        buf_len_ = data.size() - off;
        std::memcpy(block_.data(), data.data() + off, buf_len_);
    }
}

std::array<std::uint8_t, 32> Sha256::finalize() noexcept {
    const std::uint64_t bit_len = total_bytes_ * 8ULL;
    block_[buf_len_++] = 0x80u;
    if (buf_len_ > 56) {
        std::memset(block_.data() + buf_len_, 0, 64 - buf_len_);
        sha256_compress(state_, block_.data());
        buf_len_ = 0;
    }
    std::memset(block_.data() + buf_len_, 0, 56 - buf_len_);
    write_u64_be(block_.data() + 56, bit_len);
    sha256_compress(state_, block_.data());

    std::array<std::uint8_t, 32> out{};
    for (int i = 0; i < 8; ++i) write_u32_be(out.data() + i * 4, state_[static_cast<std::size_t>(i)]);
    reset();
    return out;
}

std::array<std::uint8_t, 32> Sha256::hash(std::span<const std::uint8_t> data) noexcept {
    Sha256 h;
    h.update(data);
    return h.finalize();
}

void Sha512::reset() noexcept {
    state_ = {0x6a09e667f3bcc908ULL, 0xbb67ae8584caa73bULL, 0x3c6ef372fe94f82bULL, 0xa54ff53a5f1d36f1ULL,
              0x510e527fade682d1ULL, 0x9b05688c2b3e6c1fULL, 0x1f83d9abfb41bd6bULL, 0x5be0cd19137e2179ULL};
    total_lo_ = 0;
    total_hi_ = 0;
    buf_len_ = 0;
}

void Sha512::update(std::span<const std::uint8_t> data) noexcept {
    std::uint64_t old = total_lo_;
    total_lo_ += data.size();
    if (total_lo_ < old) ++total_hi_;
    std::size_t off = 0;
    if (buf_len_ > 0) {
        std::size_t take = std::min<std::size_t>(128 - buf_len_, data.size());
        std::memcpy(block_.data() + buf_len_, data.data(), take);
        buf_len_ += take;
        off += take;
        if (buf_len_ == 128) {
            sha512_compress(state_, block_.data());
            buf_len_ = 0;
        }
    }
    while (off + 128 <= data.size()) {
        sha512_compress(state_, data.data() + off);
        off += 128;
    }
    if (off < data.size()) {
        buf_len_ = data.size() - off;
        std::memcpy(block_.data(), data.data() + off, buf_len_);
    }
}

std::array<std::uint8_t, 64> Sha512::finalize() noexcept {
    std::uint64_t bits_hi = (total_hi_ << 3) | (total_lo_ >> 61);
    std::uint64_t bits_lo = total_lo_ << 3;
    block_[buf_len_++] = 0x80u;
    if (buf_len_ > 112) {
        std::memset(block_.data() + buf_len_, 0, 128 - buf_len_);
        sha512_compress(state_, block_.data());
        buf_len_ = 0;
    }
    std::memset(block_.data() + buf_len_, 0, 112 - buf_len_);
    write_u64_be(block_.data() + 112, bits_hi);
    write_u64_be(block_.data() + 120, bits_lo);
    sha512_compress(state_, block_.data());

    std::array<std::uint8_t, 64> out{};
    for (int i = 0; i < 8; ++i) write_u64_be(out.data() + i * 8, state_[static_cast<std::size_t>(i)]);
    reset();
    return out;
}

std::array<std::uint8_t, 64> Sha512::hash(std::span<const std::uint8_t> data) noexcept {
    Sha512 h;
    h.update(data);
    return h.finalize();
}

void Sha384::reset() noexcept {
    state_ = {0xcbbb9d5dc1059ed8ULL, 0x629a292a367cd507ULL, 0x9159015a3070dd17ULL, 0x152fecd8f70e5939ULL,
              0x67332667ffc00b31ULL, 0x8eb44a8768581511ULL, 0xdb0c2e0d64f98fa7ULL, 0x47b5481dbefa4fa4ULL};
    total_lo_ = 0;
    total_hi_ = 0;
    buf_len_ = 0;
}

void Sha384::update(std::span<const std::uint8_t> data) noexcept {
    std::uint64_t old = total_lo_;
    total_lo_ += data.size();
    if (total_lo_ < old) ++total_hi_;
    std::size_t off = 0;
    if (buf_len_ > 0) {
        std::size_t take = std::min<std::size_t>(128 - buf_len_, data.size());
        std::memcpy(block_.data() + buf_len_, data.data(), take);
        buf_len_ += take;
        off += take;
        if (buf_len_ == 128) {
            sha512_compress(state_, block_.data());
            buf_len_ = 0;
        }
    }
    while (off + 128 <= data.size()) {
        sha512_compress(state_, data.data() + off);
        off += 128;
    }
    if (off < data.size()) {
        buf_len_ = data.size() - off;
        std::memcpy(block_.data(), data.data() + off, buf_len_);
    }
}

std::array<std::uint8_t, 48> Sha384::finalize() noexcept {
    std::uint64_t bits_hi = (total_hi_ << 3) | (total_lo_ >> 61);
    std::uint64_t bits_lo = total_lo_ << 3;
    block_[buf_len_++] = 0x80u;
    if (buf_len_ > 112) {
        std::memset(block_.data() + buf_len_, 0, 128 - buf_len_);
        sha512_compress(state_, block_.data());
        buf_len_ = 0;
    }
    std::memset(block_.data() + buf_len_, 0, 112 - buf_len_);
    write_u64_be(block_.data() + 112, bits_hi);
    write_u64_be(block_.data() + 120, bits_lo);
    sha512_compress(state_, block_.data());

    std::array<std::uint8_t, 48> out{};
    for (int i = 0; i < 6; ++i) write_u64_be(out.data() + i * 8, state_[static_cast<std::size_t>(i)]);
    reset();
    return out;
}

std::array<std::uint8_t, 48> Sha384::hash(std::span<const std::uint8_t> data) noexcept {
    Sha384 h;
    h.update(data);
    return h.finalize();
}

std::array<std::uint8_t, 20> sha1(std::span<const std::uint8_t> data) noexcept {
    std::uint32_t h0 = 0x67452301u, h1 = 0xEFCDAB89u, h2 = 0x98BADCFEu, h3 = 0x10325476u, h4 = 0xC3D2E1F0u;
    auto compress = [&](const std::uint8_t* blk) {
        std::uint32_t w[80];
        for (int i = 0; i < 16; ++i) w[i] = read_u32_be(blk + i * 4);
        for (int i = 16; i < 80; ++i) w[i] = std::rotl(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        std::uint32_t a = h0, b = h1, c = h2, d = h3, e = h4;
        for (int i = 0; i < 80; ++i) {
            std::uint32_t f = 0, k = 0;
            if (i < 20) { f = (b & c) | ((~b) & d); k = 0x5A827999u; }
            else if (i < 40) { f = b ^ c ^ d; k = 0x6ED9EBA1u; }
            else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDCu; }
            else { f = b ^ c ^ d; k = 0xCA62C1D6u; }
            std::uint32_t t = std::rotl(a, 5) + f + e + k + w[i];
            e = d; d = c; c = std::rotl(b, 30); b = a; a = t;
        }
        h0 += a; h1 += b; h2 += c; h3 += d; h4 += e;
    };
    std::size_t off = 0;
    while (off + 64 <= data.size()) {
        compress(data.data() + off);
        off += 64;
    }
    std::uint8_t tail[128]{};
    std::size_t rem = data.size() - off;
    if (rem > 0) std::memcpy(tail, data.data() + off, rem);
    tail[rem] = 0x80u;
    std::size_t total_blk = (rem >= 56) ? 128 : 64;
    write_u64_be(tail + total_blk - 8, static_cast<std::uint64_t>(data.size()) * 8ULL);
    compress(tail);
    if (total_blk == 128) compress(tail + 64);

    std::array<std::uint8_t, 20> out{};
    write_u32_be(out.data() + 0, h0);
    write_u32_be(out.data() + 4, h1);
    write_u32_be(out.data() + 8, h2);
    write_u32_be(out.data() + 12, h3);
    write_u32_be(out.data() + 16, h4);
    return out;
}

std::array<std::uint8_t, 20> hmac_sha1(std::span<const std::uint8_t> key, std::span<const std::uint8_t> msg) noexcept {
    std::array<std::uint8_t, 64> kpad{};
    if (key.size() > 64) {
        auto hk = sha1(key);
        std::memcpy(kpad.data(), hk.data(), hk.size());
    } else if (!key.empty()) {
        std::memcpy(kpad.data(), key.data(), key.size());
    }
    std::vector<std::uint8_t> inner(64 + msg.size());
    for (int i = 0; i < 64; ++i) inner[static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(kpad[static_cast<std::size_t>(i)] ^ 0x36u);
    if (!msg.empty()) std::memcpy(inner.data() + 64, msg.data(), msg.size());
    auto ih = sha1(inner);

    std::array<std::uint8_t, 84> outer{};
    for (int i = 0; i < 64; ++i) outer[static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(kpad[static_cast<std::size_t>(i)] ^ 0x5Cu);
    std::memcpy(outer.data() + 64, ih.data(), 20);
    return sha1(outer);
}

std::array<std::uint8_t, 32> hmac_sha256(std::span<const std::uint8_t> key, std::span<const std::uint8_t> msg) noexcept {
    std::array<std::uint8_t, 64> kpad{};
    if (key.size() > 64) {
        auto hk = Sha256::hash(key);
        std::memcpy(kpad.data(), hk.data(), hk.size());
    } else if (!key.empty()) {
        std::memcpy(kpad.data(), key.data(), key.size());
    }
    std::array<std::uint8_t, 64> ipad{}, opad{};
    for (std::size_t i = 0; i < 64; ++i) {
        ipad[i] = static_cast<std::uint8_t>(kpad[i] ^ 0x36u);
        opad[i] = static_cast<std::uint8_t>(kpad[i] ^ 0x5Cu);
    }
    Sha256 inner;
    inner.update(ipad);
    inner.update(msg);
    auto ih = inner.finalize();

    Sha256 outer;
    outer.update(opad);
    outer.update(ih);
    return outer.finalize();
}

std::array<std::uint8_t, 48> hmac_sha384(std::span<const std::uint8_t> key, std::span<const std::uint8_t> msg) noexcept {
    std::array<std::uint8_t, 128> kpad{};
    if (key.size() > 128) {
        auto hk = Sha384::hash(key);
        std::memcpy(kpad.data(), hk.data(), hk.size());
    } else if (!key.empty()) {
        std::memcpy(kpad.data(), key.data(), key.size());
    }
    std::array<std::uint8_t, 128> ipad{}, opad{};
    for (std::size_t i = 0; i < 128; ++i) {
        ipad[i] = static_cast<std::uint8_t>(kpad[i] ^ 0x36u);
        opad[i] = static_cast<std::uint8_t>(kpad[i] ^ 0x5Cu);
    }
    Sha384 inner;
    inner.update(ipad);
    inner.update(msg);
    auto ih = inner.finalize();

    Sha384 outer;
    outer.update(opad);
    outer.update(ih);
    return outer.finalize();
}

std::array<std::uint8_t, 64> hmac_sha512(std::span<const std::uint8_t> key, std::span<const std::uint8_t> msg) noexcept {
    std::array<std::uint8_t, 128> kpad{};
    if (key.size() > 128) {
        auto hk = Sha512::hash(key);
        std::memcpy(kpad.data(), hk.data(), hk.size());
    } else if (!key.empty()) {
        std::memcpy(kpad.data(), key.data(), key.size());
    }
    std::array<std::uint8_t, 128> ipad{}, opad{};
    for (std::size_t i = 0; i < 128; ++i) {
        ipad[i] = static_cast<std::uint8_t>(kpad[i] ^ 0x36u);
        opad[i] = static_cast<std::uint8_t>(kpad[i] ^ 0x5Cu);
    }
    Sha512 inner;
    inner.update(ipad);
    inner.update(msg);
    auto ih = inner.finalize();

    Sha512 outer;
    outer.update(opad);
    outer.update(ih);
    return outer.finalize();
}

std::array<std::uint8_t, 32> pbkdf2_hmac_sha256(
    std::span<const std::uint8_t> password,
    std::span<const std::uint8_t> salt,
    std::uint32_t iterations) {
    // Pre-hash ipad/opad states ONCE outside the loop (eliminates 50% of SHA-256 compressions + all loop heap allocs)
    std::array<std::uint8_t, 64> kpad{};
    if (password.size() > 64) {
        auto hk = Sha256::hash(password);
        std::memcpy(kpad.data(), hk.data(), hk.size());
    } else if (!password.empty()) {
        std::memcpy(kpad.data(), password.data(), password.size());
    }
    std::array<std::uint8_t, 64> ipad{}, opad{};
    for (std::size_t i = 0; i < 64; ++i) {
        ipad[i] = static_cast<std::uint8_t>(kpad[i] ^ 0x36u);
        opad[i] = static_cast<std::uint8_t>(kpad[i] ^ 0x5Cu);
    }
    Sha256 ipad_base;
    ipad_base.update(ipad);
    Sha256 opad_base;
    opad_base.update(opad);

    std::array<std::uint8_t, 4> block_idx{};
    write_u32_be(block_idx.data(), 1u);

    auto fast_hmac = [&](std::span<const std::uint8_t> msg) noexcept -> std::array<std::uint8_t, 32> {
        Sha256 inner = ipad_base;
        inner.update(msg);
        auto ih = inner.finalize();
        Sha256 outer = opad_base;
        outer.update(ih);
        return outer.finalize();
    };

    Sha256 first_in = ipad_base;
    if (!salt.empty()) first_in.update(salt);
    first_in.update(block_idx);
    auto first_ih = first_in.finalize();
    Sha256 first_out = opad_base;
    first_out.update(first_ih);
    auto u = first_out.finalize();

    auto out = u;
    for (std::uint32_t iter = 2; iter <= iterations; ++iter) {
        u = fast_hmac(u);
        for (std::size_t i = 0; i < 32; ++i) out[i] ^= u[i];
    }
    return out;
}

std::array<std::uint8_t, 32> hkdf_extract_sha256(
    std::span<const std::uint8_t> salt,
    std::span<const std::uint8_t> ikm) noexcept {
    static constexpr std::array<std::uint8_t, 32> zeros{};
    return hmac_sha256(salt.empty() ? std::span<const std::uint8_t>(zeros) : salt, ikm);
}

void hkdf_expand_sha256(
    std::span<const std::uint8_t, 32> prk,
    std::span<const std::uint8_t> info,
    std::span<std::uint8_t> out) noexcept {
    if (out.empty()) return;
    std::array<std::uint8_t, 32> t{};
    std::array<std::uint8_t, 640> stack_msg{};
    std::size_t pos = 0;
    std::uint8_t counter = 1;
    while (pos < out.size()) {
        const std::size_t prev_len = (counter > 1) ? 32u : 0u;
        const std::size_t msg_len = prev_len + info.size() + 1;
        if (msg_len <= stack_msg.size()) {
            if (prev_len > 0) std::memcpy(stack_msg.data(), t.data(), 32);
            if (!info.empty()) std::memcpy(stack_msg.data() + prev_len, info.data(), info.size());
            stack_msg[prev_len + info.size()] = counter++;
            t = hmac_sha256(prk, std::span<const std::uint8_t>(stack_msg.data(), msg_len));
        } else {
            // Fallback for unusually large info spans
            std::array<std::uint8_t, 64> kpad{};
            std::memcpy(kpad.data(), prk.data(), 32);
            std::array<std::uint8_t, 64> ipad{}, opad{};
            for (std::size_t i = 0; i < 64; ++i) {
                ipad[i] = static_cast<std::uint8_t>(kpad[i] ^ 0x36u);
                opad[i] = static_cast<std::uint8_t>(kpad[i] ^ 0x5Cu);
            }
            Sha256 inner;
            inner.update(ipad);
            if (prev_len > 0) inner.update(t);
            if (!info.empty()) inner.update(info);
            const std::uint8_t c = counter++;
            inner.update(std::span<const std::uint8_t>(&c, 1));
            auto ih = inner.finalize();
            Sha256 outer;
            outer.update(opad);
            outer.update(ih);
            t = outer.finalize();
        }
        const std::size_t take = std::min<std::size_t>(32, out.size() - pos);
        std::memcpy(out.data() + pos, t.data(), take);
        pos += take;
    }
}

void hkdf_expand_label_sha256(
    std::span<const std::uint8_t, 32> secret,
    std::string_view label,
    std::span<const std::uint8_t> context,
    std::span<std::uint8_t> out) noexcept {
    // RFC 8446 §7.1 HkdfLabel: uint16 length || opaque label<7..255> ("tls13 " + label) || opaque context<0..255>
    const std::size_t full_label_len = 6 + label.size();
    if (full_label_len > 255 || context.size() > 255 || out.size() > 65535) return;
    std::array<std::uint8_t, 520> hkdf_label{};
    std::size_t n = 0;
    write_u16_be(hkdf_label.data(), static_cast<std::uint16_t>(out.size()));
    n += 2;
    hkdf_label[n++] = static_cast<std::uint8_t>(full_label_len);
    std::memcpy(hkdf_label.data() + n, "tls13 ", 6);
    n += 6;
    if (!label.empty()) {
        std::memcpy(hkdf_label.data() + n, label.data(), label.size());
        n += label.size();
    }
    hkdf_label[n++] = static_cast<std::uint8_t>(context.size());
    if (!context.empty()) {
        std::memcpy(hkdf_label.data() + n, context.data(), context.size());
        n += context.size();
    }
    hkdf_expand_sha256(secret, std::span<const std::uint8_t>(hkdf_label.data(), n), out);
}

std::array<std::uint8_t, 48> hkdf_extract_sha384(
    std::span<const std::uint8_t> salt,
    std::span<const std::uint8_t> ikm) noexcept {
    static constexpr std::array<std::uint8_t, 48> zeros{};
    return hmac_sha384(salt.empty() ? std::span<const std::uint8_t>(zeros) : salt, ikm);
}

void hkdf_expand_sha384(
    std::span<const std::uint8_t, 48> prk,
    std::span<const std::uint8_t> info,
    std::span<std::uint8_t> out) noexcept {
    if (out.empty()) return;
    std::array<std::uint8_t, 48> t{};
    std::array<std::uint8_t, 640> stack_msg{};
    std::size_t pos = 0;
    std::uint8_t counter = 1;
    while (pos < out.size()) {
        const std::size_t prev_len = (counter > 1) ? 48u : 0u;
        const std::size_t msg_len = prev_len + info.size() + 1;
        if (msg_len <= stack_msg.size()) {
            if (prev_len > 0) std::memcpy(stack_msg.data(), t.data(), 48);
            if (!info.empty()) std::memcpy(stack_msg.data() + prev_len, info.data(), info.size());
            stack_msg[prev_len + info.size()] = counter++;
            t = hmac_sha384(prk, std::span<const std::uint8_t>(stack_msg.data(), msg_len));
        } else {
            std::array<std::uint8_t, 128> kpad{};
            std::memcpy(kpad.data(), prk.data(), 48);
            std::array<std::uint8_t, 128> ipad{}, opad{};
            for (std::size_t i = 0; i < 128; ++i) {
                ipad[i] = static_cast<std::uint8_t>(kpad[i] ^ 0x36u);
                opad[i] = static_cast<std::uint8_t>(kpad[i] ^ 0x5Cu);
            }
            Sha384 inner;
            inner.update(ipad);
            if (prev_len > 0) inner.update(t);
            if (!info.empty()) inner.update(info);
            const std::uint8_t c = counter++;
            inner.update(std::span<const std::uint8_t>(&c, 1));
            auto ih = inner.finalize();
            Sha384 outer;
            outer.update(opad);
            outer.update(ih);
            t = outer.finalize();
        }
        const std::size_t take = std::min<std::size_t>(48, out.size() - pos);
        std::memcpy(out.data() + pos, t.data(), take);
        pos += take;
    }
}

void hkdf_expand_label_sha384(
    std::span<const std::uint8_t, 48> secret,
    std::string_view label,
    std::span<const std::uint8_t> context,
    std::span<std::uint8_t> out) noexcept {
    const std::size_t full_label_len = 6 + label.size();
    if (full_label_len > 255 || context.size() > 255 || out.size() > 65535) return;
    std::array<std::uint8_t, 520> hkdf_label{};
    std::size_t n = 0;
    write_u16_be(hkdf_label.data(), static_cast<std::uint16_t>(out.size()));
    n += 2;
    hkdf_label[n++] = static_cast<std::uint8_t>(full_label_len);
    std::memcpy(hkdf_label.data() + n, "tls13 ", 6);
    n += 6;
    if (!label.empty()) {
        std::memcpy(hkdf_label.data() + n, label.data(), label.size());
        n += label.size();
    }
    hkdf_label[n++] = static_cast<std::uint8_t>(context.size());
    if (!context.empty()) {
        std::memcpy(hkdf_label.data() + n, context.data(), context.size());
        n += context.size();
    }
    hkdf_expand_sha384(secret, std::span<const std::uint8_t>(hkdf_label.data(), n), out);
}

std::vector<std::uint8_t> hkdf_sha256(
    std::span<const std::uint8_t> ikm,
    std::span<const std::uint8_t> salt,
    std::span<const std::uint8_t> info,
    std::size_t length) {
    auto prk = hkdf_extract_sha256(salt, ikm);
    std::vector<std::uint8_t> okm(length);
    hkdf_expand_sha256(prk, info, okm);
    return okm;
}

// ============================================================================
// AES-256-GCM (NIST SP 800-38D):
// - ARM64 CE: hardware AESE key schedule + 4-block (64B) stitched AES-256-CTR
//   + 100% pure-NEON 4-way aggregated Karatsuba PMULL GHASH (1 reduction/64B,
//   zero SIMD<->GPR fmov bounces, single memory pass on seal)
// - x86_64 AES-NI + PCLMULQDQ: hardware AESKEYGENASSIST + 4-block stitched CTR
//   + 4-way aggregated Karatsuba Montgomery PCLMULQDQ GHASH (1 reduction/64B)
// - Portable constant-time scalar fallback for all other targets
// ============================================================================
namespace {

#if !(defined(__aarch64__) && defined(__ARM_FEATURE_CRYPTO)) && !((defined(__x86_64__) || defined(_M_X64)) && defined(__AES__))
constexpr std::array<std::uint8_t, 256> AesSbox = {
    0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,
    0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
    0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,
    0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
    0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,
    0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
    0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,
    0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
    0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,
    0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
    0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,
    0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
    0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,
    0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
    0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,
    0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16
};
#endif

#if defined(__aarch64__) && defined(__ARM_FEATURE_CRYPTO)

struct alignas(16) AesGcmArm64 {
    std::array<uint8x16_t, 15> rk{};
    // Precomputed bit-reflected powers H^1..H^4 and their Karatsuba half-XORs (zero GPR moves!)
    uint64x2_t h1{}, h2{}, h3{}, h4{};
    uint64x2_t h1x{}, h2x{}, h3x{}, h4x{};
    std::uint8_t rounds = 14;

    static inline uint32_t subword_hw(std::uint32_t w) noexcept {
        uint8x16_t v = vreinterpretq_u8_u32(vdupq_n_u32(w));
        return vgetq_lane_u32(vreinterpretq_u32_u8(vaeseq_u8(v, vdupq_n_u8(0))), 0);
    }

    static inline uint64x2_t karatsuba_xor(uint64x2_t v) noexcept {
        return veorq_u64(v, vextq_u64(v, v, 1));
    }

    static inline uint64x2_t reduce_256(uint64x2_t lo, uint64x2_t hi, uint64x2_t mid) noexcept {
        const uint64x2_t zero = vdupq_n_u64(0);
        const poly64x2_t kpoly = vreinterpretq_p64_u64(vdupq_n_u64(0x87ULL));
        mid = veorq_u64(veorq_u64(mid, lo), hi);
        uint64x2_t r_lo = veorq_u64(lo, vextq_u64(zero, mid, 1));
        uint64x2_t r_hi = veorq_u64(hi, vextq_u64(mid, zero, 1));

        // Reduce r3 (lane 1 of r_hi) mod x^128 + x^7 + x^2 + x + 1
        uint64x2_t t3 = vreinterpretq_u64_p128(vmull_high_p64(vreinterpretq_p64_u64(r_hi), kpoly));
        r_lo = veorq_u64(r_lo, vextq_u64(zero, t3, 1));
        r_hi = veorq_u64(r_hi, vextq_u64(t3, zero, 1));

        // Reduce r2 (lane 0 of r_hi)
        uint64x2_t t2 = vreinterpretq_u64_p128(vmull_p64(
            vgetq_lane_p64(vreinterpretq_p64_u64(r_hi), 0),
            vgetq_lane_p64(kpoly, 0)));
        return veorq_u64(r_lo, t2);
    }

    static inline uint64x2_t gmul_1(uint64x2_t a, uint64x2_t b, uint64x2_t bx) noexcept {
        const poly64x2_t pa = vreinterpretq_p64_u64(a);
        const poly64x2_t pb = vreinterpretq_p64_u64(b);
        const uint64x2_t ax = karatsuba_xor(a);
        uint64x2_t lo  = vreinterpretq_u64_p128(vmull_p64(vgetq_lane_p64(pa, 0), vgetq_lane_p64(pb, 0)));
        uint64x2_t hi  = vreinterpretq_u64_p128(vmull_high_p64(pa, pb));
        uint64x2_t mid = vreinterpretq_u64_p128(vmull_p64(
            vgetq_lane_p64(vreinterpretq_p64_u64(ax), 0),
            vgetq_lane_p64(vreinterpretq_p64_u64(bx), 0)));
        return reduce_256(lo, hi, mid);
    }

    inline uint64x2_t ghash_4blocks(uint64x2_t y, uint8x16_t b0, uint8x16_t b1, uint8x16_t b2, uint8x16_t b3) const noexcept {
        uint64x2_t a0 = veorq_u64(y, vreinterpretq_u64_u8(vrbitq_u8(b0)));
        uint64x2_t a1 = vreinterpretq_u64_u8(vrbitq_u8(b1));
        uint64x2_t a2 = vreinterpretq_u64_u8(vrbitq_u8(b2));
        uint64x2_t a3 = vreinterpretq_u64_u8(vrbitq_u8(b3));

        poly64x2_t p0 = vreinterpretq_p64_u64(a0);
        poly64x2_t p1 = vreinterpretq_p64_u64(a1);
        poly64x2_t p2 = vreinterpretq_p64_u64(a2);
        poly64x2_t p3 = vreinterpretq_p64_u64(a3);

        poly64x2_t q4 = vreinterpretq_p64_u64(h4);
        poly64x2_t q3 = vreinterpretq_p64_u64(h3);
        poly64x2_t q2 = vreinterpretq_p64_u64(h2);
        poly64x2_t q1 = vreinterpretq_p64_u64(h1);

        uint64x2_t lo = vreinterpretq_u64_p128(vmull_p64(vgetq_lane_p64(p0, 0), vgetq_lane_p64(q4, 0)));
        lo = veorq_u64(lo, vreinterpretq_u64_p128(vmull_p64(vgetq_lane_p64(p1, 0), vgetq_lane_p64(q3, 0))));
        lo = veorq_u64(lo, vreinterpretq_u64_p128(vmull_p64(vgetq_lane_p64(p2, 0), vgetq_lane_p64(q2, 0))));
        lo = veorq_u64(lo, vreinterpretq_u64_p128(vmull_p64(vgetq_lane_p64(p3, 0), vgetq_lane_p64(q1, 0))));

        uint64x2_t hi = vreinterpretq_u64_p128(vmull_high_p64(p0, q4));
        hi = veorq_u64(hi, vreinterpretq_u64_p128(vmull_high_p64(p1, q3)));
        hi = veorq_u64(hi, vreinterpretq_u64_p128(vmull_high_p64(p2, q2)));
        hi = veorq_u64(hi, vreinterpretq_u64_p128(vmull_high_p64(p3, q1)));

        uint64x2_t x0 = karatsuba_xor(a0);
        uint64x2_t x1 = karatsuba_xor(a1);
        uint64x2_t x2 = karatsuba_xor(a2);
        uint64x2_t x3 = karatsuba_xor(a3);

        uint64x2_t mid = vreinterpretq_u64_p128(vmull_p64(
            vgetq_lane_p64(vreinterpretq_p64_u64(x0), 0), vgetq_lane_p64(vreinterpretq_p64_u64(h4x), 0)));
        mid = veorq_u64(mid, vreinterpretq_u64_p128(vmull_p64(
            vgetq_lane_p64(vreinterpretq_p64_u64(x1), 0), vgetq_lane_p64(vreinterpretq_p64_u64(h3x), 0))));
        mid = veorq_u64(mid, vreinterpretq_u64_p128(vmull_p64(
            vgetq_lane_p64(vreinterpretq_p64_u64(x2), 0), vgetq_lane_p64(vreinterpretq_p64_u64(h2x), 0))));
        mid = veorq_u64(mid, vreinterpretq_u64_p128(vmull_p64(
            vgetq_lane_p64(vreinterpretq_p64_u64(x3), 0), vgetq_lane_p64(vreinterpretq_p64_u64(h1x), 0))));

        return reduce_256(lo, hi, mid);
    }

    void precompute_ghash() noexcept {
        uint8x16_t h_raw = encrypt_block_vec(vdupq_n_u8(0));
        h1 = vreinterpretq_u64_u8(vrbitq_u8(h_raw));
        h1x = karatsuba_xor(h1);
        h2 = gmul_1(h1, h1, h1x);
        h2x = karatsuba_xor(h2);
        h3 = gmul_1(h2, h1, h1x);
        h3x = karatsuba_xor(h3);
        h4 = gmul_1(h2, h2, h2x);
        h4x = karatsuba_xor(h4);
    }

    void init_aes128(std::span<const std::uint8_t, 16> key) noexcept {
        rounds = 10;
        alignas(16) std::uint32_t w[44]{};
        std::memcpy(w, key.data(), 16);
        std::uint32_t rcon = 1u;
        for (std::size_t i = 4; i < 44; ++i) {
            std::uint32_t t = w[i - 1];
            if ((i & 3u) == 0u) {
                t = subword_hw(std::rotr(t, 8)) ^ rcon;
                rcon = ((rcon << 1) ^ ((rcon & 0x80u) ? 0x1Bu : 0u)) & 0xFFu;
            }
            w[i] = w[i - 4] ^ t;
        }
        for (std::size_t r = 0; r <= 10; ++r) {
            rk[r] = vld1q_u8(reinterpret_cast<const std::uint8_t*>(w + r * 4));
        }
        precompute_ghash();
    }

    void init_aes256(std::span<const std::uint8_t, 32> key) noexcept {
        rounds = 14;
        alignas(16) std::uint32_t w[60]{};
        std::memcpy(w, key.data(), 32);
        std::uint32_t rcon = 1u;
        for (std::size_t i = 8; i < 60; ++i) {
            std::uint32_t t = w[i - 1];
            if ((i & 7u) == 0u) {
                t = subword_hw(std::rotr(t, 8)) ^ rcon;
                rcon = (rcon << 1) ^ ((rcon & 0x80u) ? 0x1Bu : 0u);
            } else if ((i & 7u) == 4u) {
                t = subword_hw(t);
            }
            w[i] = w[i - 8] ^ t;
        }
        for (std::size_t r = 0; r < 15; ++r) {
            rk[r] = vld1q_u8(reinterpret_cast<const std::uint8_t*>(w + r * 4));
        }
        precompute_ghash();
    }

    void store_to(std::array<std::uint8_t, 240>& rk_out, std::array<std::uint8_t, 128>& h_out) const noexcept {
        std::memcpy(rk_out.data(), rk.data(), 240);
        std::array<uint64x2_t, 8> hs{h1, h2, h3, h4, h1x, h2x, h3x, h4x};
        std::memcpy(h_out.data(), hs.data(), 128);
    }

    void load_from(const std::array<std::uint8_t, 240>& rk_in, const std::array<std::uint8_t, 128>& h_in, std::uint8_t r) noexcept {
        rounds = r;
        std::memcpy(rk.data(), rk_in.data(), 240);
        std::array<uint64x2_t, 8> hs{};
        std::memcpy(hs.data(), h_in.data(), 128);
        h1 = hs[0]; h2 = hs[1]; h3 = hs[2]; h4 = hs[3];
        h1x = hs[4]; h2x = hs[5]; h3x = hs[6]; h4x = hs[7];
    }

    [[nodiscard]] inline uint8x16_t encrypt_block_vec(uint8x16_t s) const noexcept {
        s = vaesmcq_u8(vaeseq_u8(s, rk[0]));
        s = vaesmcq_u8(vaeseq_u8(s, rk[1]));
        s = vaesmcq_u8(vaeseq_u8(s, rk[2]));
        s = vaesmcq_u8(vaeseq_u8(s, rk[3]));
        s = vaesmcq_u8(vaeseq_u8(s, rk[4]));
        s = vaesmcq_u8(vaeseq_u8(s, rk[5]));
        s = vaesmcq_u8(vaeseq_u8(s, rk[6]));
        s = vaesmcq_u8(vaeseq_u8(s, rk[7]));
        s = vaesmcq_u8(vaeseq_u8(s, rk[8]));
        if (rounds == 10) {
            s = vaeseq_u8(s, rk[9]);
            return veorq_u8(s, rk[10]);
        }
        s = vaesmcq_u8(vaeseq_u8(s, rk[9]));
        s = vaesmcq_u8(vaeseq_u8(s, rk[10]));
        s = vaesmcq_u8(vaeseq_u8(s, rk[11]));
        s = vaesmcq_u8(vaeseq_u8(s, rk[12]));
        s = vaeseq_u8(s, rk[13]);
        return veorq_u8(s, rk[14]);
    }

    inline uint64x2_t ghash_span(uint64x2_t y, std::span<const std::uint8_t> data) const noexcept {
        const std::uint8_t* p = data.data();
        std::size_t rem = data.size();
        while (rem >= 64) {
            y = ghash_4blocks(y, vld1q_u8(p), vld1q_u8(p + 16), vld1q_u8(p + 32), vld1q_u8(p + 48));
            p += 64;
            rem -= 64;
        }
        while (rem >= 16) {
            y = gmul_1(veorq_u64(y, vreinterpretq_u64_u8(vrbitq_u8(vld1q_u8(p)))), h1, h1x);
            p += 16;
            rem -= 16;
        }
        if (rem > 0) {
            alignas(16) std::uint8_t tail[16]{};
            std::memcpy(tail, p, rem);
            y = gmul_1(veorq_u64(y, vreinterpretq_u64_u8(vrbitq_u8(vld1q_u8(tail)))), h1, h1x);
        }
        return y;
    }

    template <bool HashDst, int Rounds>
    inline uint64x2_t gctr_4way_stitched(
        const std::uint8_t j0_bytes[16],
        std::span<const std::uint8_t> src,
        std::uint8_t* dst,
        uint64x2_t y) const noexcept {
        const uint32x4_t base_v = vreinterpretq_u32_u8(vld1q_u8(j0_bytes));
        std::uint32_t ctr = 1u;

        const uint8x16_t k0 = rk[0],  k1 = rk[1],  k2 = rk[2],  k3 = rk[3],  k4 = rk[4];
        const uint8x16_t k5 = rk[5],  k6 = rk[6],  k7 = rk[7],  k8 = rk[8],  k9 = rk[9];
        const uint8x16_t k10 = rk[10];

        const std::uint8_t* sp = src.data();
        std::uint8_t* dp = dst;
        std::size_t rem = src.size();

        while (rem >= 64) {
            uint8x16_t s0 = vreinterpretq_u8_u32(vsetq_lane_u32(std::byteswap(ctr + 1u), base_v, 3));
            uint8x16_t s1 = vreinterpretq_u8_u32(vsetq_lane_u32(std::byteswap(ctr + 2u), base_v, 3));
            uint8x16_t s2 = vreinterpretq_u8_u32(vsetq_lane_u32(std::byteswap(ctr + 3u), base_v, 3));
            uint8x16_t s3 = vreinterpretq_u8_u32(vsetq_lane_u32(std::byteswap(ctr + 4u), base_v, 3));
            ctr += 4u;

            #define AES_ROUND4_ARM(RK) \
                s0 = vaesmcq_u8(vaeseq_u8(s0, RK)); \
                s1 = vaesmcq_u8(vaeseq_u8(s1, RK)); \
                s2 = vaesmcq_u8(vaeseq_u8(s2, RK)); \
                s3 = vaesmcq_u8(vaeseq_u8(s3, RK))
            AES_ROUND4_ARM(k0); AES_ROUND4_ARM(k1); AES_ROUND4_ARM(k2); AES_ROUND4_ARM(k3);
            AES_ROUND4_ARM(k4); AES_ROUND4_ARM(k5); AES_ROUND4_ARM(k6); AES_ROUND4_ARM(k7);
            AES_ROUND4_ARM(k8);
            if constexpr (Rounds == 10) {
                s0 = veorq_u8(vaeseq_u8(s0, k9), k10);
                s1 = veorq_u8(vaeseq_u8(s1, k9), k10);
                s2 = veorq_u8(vaeseq_u8(s2, k9), k10);
                s3 = veorq_u8(vaeseq_u8(s3, k9), k10);
            } else {
                const uint8x16_t k11 = rk[11], k12 = rk[12], k13 = rk[13], k14 = rk[14];
                AES_ROUND4_ARM(k9); AES_ROUND4_ARM(k10); AES_ROUND4_ARM(k11); AES_ROUND4_ARM(k12);
                s0 = veorq_u8(vaeseq_u8(s0, k13), k14);
                s1 = veorq_u8(vaeseq_u8(s1, k13), k14);
                s2 = veorq_u8(vaeseq_u8(s2, k13), k14);
                s3 = veorq_u8(vaeseq_u8(s3, k13), k14);
            }
            #undef AES_ROUND4_ARM

            uint8x16_t o0 = veorq_u8(vld1q_u8(sp + 0),  s0);
            uint8x16_t o1 = veorq_u8(vld1q_u8(sp + 16), s1);
            uint8x16_t o2 = veorq_u8(vld1q_u8(sp + 32), s2);
            uint8x16_t o3 = veorq_u8(vld1q_u8(sp + 48), s3);

            vst1q_u8(dp + 0,  o0);
            vst1q_u8(dp + 16, o1);
            vst1q_u8(dp + 32, o2);
            vst1q_u8(dp + 48, o3);

            if constexpr (HashDst) {
                y = ghash_4blocks(y, o0, o1, o2, o3);
            }
            sp += 64;
            dp += 64;
            rem -= 64;
        }

        while (rem >= 16) {
            ++ctr;
            uint8x16_t s = encrypt_block_vec(vreinterpretq_u8_u32(vsetq_lane_u32(std::byteswap(ctr), base_v, 3)));
            uint8x16_t o = veorq_u8(vld1q_u8(sp), s);
            vst1q_u8(dp, o);
            if constexpr (HashDst) {
                y = gmul_1(veorq_u64(y, vreinterpretq_u64_u8(vrbitq_u8(o))), h1, h1x);
            }
            sp += 16;
            dp += 16;
            rem -= 16;
        }

        if (rem > 0) {
            ++ctr;
            alignas(16) std::uint8_t ek[16];
            vst1q_u8(ek, encrypt_block_vec(vreinterpretq_u8_u32(vsetq_lane_u32(std::byteswap(ctr), base_v, 3))));
            alignas(16) std::uint8_t tail[16]{};
            for (std::size_t i = 0; i < rem; ++i) {
                std::uint8_t b = static_cast<std::uint8_t>(sp[i] ^ ek[i]);
                dp[i] = b;
                tail[i] = b;
            }
            if constexpr (HashDst) {
                y = gmul_1(veorq_u64(y, vreinterpretq_u64_u8(vrbitq_u8(vld1q_u8(tail)))), h1, h1x);
            }
        }
        return y;
    }

    inline std::array<std::uint8_t, 16> finalize_tag(
        uint64x2_t y, std::size_t aad_len, std::size_t ct_len, const std::uint8_t j0_bytes[16]) const noexcept {
        alignas(16) std::uint8_t len_blk[16];
        write_u64_be(len_blk, static_cast<std::uint64_t>(aad_len) * 8ULL);
        write_u64_be(len_blk + 8, static_cast<std::uint64_t>(ct_len) * 8ULL);
        y = gmul_1(veorq_u64(y, vreinterpretq_u64_u8(vrbitq_u8(vld1q_u8(len_blk)))), h1, h1x);
        uint8x16_t s = vrbitq_u8(vreinterpretq_u8_u64(y));
        uint8x16_t ej0 = encrypt_block_vec(vld1q_u8(j0_bytes));
        std::array<std::uint8_t, 16> tag{};
        vst1q_u8(tag.data(), veorq_u8(s, ej0));
        return tag;
    }
};

#elif (defined(__x86_64__) || defined(_M_X64)) && defined(__AES__) && defined(__PCLMUL__)

struct alignas(16) AesGcmX86 {
    std::array<__m128i, 15> rk{};
    // Precomputed Montgomery-reflected powers H'^1..H'^4 and their Karatsuba half-XORs
    __m128i h1{}, h2{}, h3{}, h4{};
    __m128i h1x{}, h2x{}, h3x{}, h4x{};
    std::uint8_t rounds = 14;

    static inline __m128i bswap16_mask() noexcept {
        return _mm_set_epi8(0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15);
    }

    static inline __m128i karatsuba_xor(__m128i v) noexcept {
        return _mm_xor_si128(v, _mm_shuffle_epi32(v, 0x4E));
    }

    // 7-instruction Montgomery reduction of 256-bit (lo, hi) mod P*(t) = 1 + t^64 * 0xC200000000000000 + t^128
    static inline __m128i reduce_256(__m128i lo, __m128i hi, __m128i mid) noexcept {
        const __m128i poly = _mm_set_epi64x(static_cast<long long>(0xC200000000000000ULL), 1LL);
        mid = _mm_xor_si128(_mm_xor_si128(mid, lo), hi);
        lo = _mm_xor_si128(lo, _mm_slli_si128(mid, 8));
        hi = _mm_xor_si128(hi, _mm_srli_si128(mid, 8));

        __m128i p1 = _mm_clmulepi64_si128(lo, poly, 0x10);
        __m128i t1 = _mm_xor_si128(_mm_shuffle_epi32(lo, 0x4E), p1);
        __m128i p2 = _mm_clmulepi64_si128(t1, poly, 0x10);
        return _mm_xor_si128(_mm_xor_si128(hi, p2), _mm_shuffle_epi32(t1, 0x4E));
    }

    static inline __m128i gmul_1(__m128i a, __m128i b, __m128i bx) noexcept {
        __m128i lo  = _mm_clmulepi64_si128(a, b, 0x00);
        __m128i hi  = _mm_clmulepi64_si128(a, b, 0x11);
        __m128i mid = _mm_clmulepi64_si128(karatsuba_xor(a), bx, 0x00);
        return reduce_256(lo, hi, mid);
    }

    inline __m128i ghash_4blocks(__m128i y, __m128i b0, __m128i b1, __m128i b2, __m128i b3) const noexcept {
        const __m128i mask = bswap16_mask();
        __m128i a0 = _mm_xor_si128(y, _mm_shuffle_epi8(b0, mask));
        __m128i a1 = _mm_shuffle_epi8(b1, mask);
        __m128i a2 = _mm_shuffle_epi8(b2, mask);
        __m128i a3 = _mm_shuffle_epi8(b3, mask);

        __m128i lo = _mm_clmulepi64_si128(a0, h4, 0x00);
        lo = _mm_xor_si128(lo, _mm_clmulepi64_si128(a1, h3, 0x00));
        lo = _mm_xor_si128(lo, _mm_clmulepi64_si128(a2, h2, 0x00));
        lo = _mm_xor_si128(lo, _mm_clmulepi64_si128(a3, h1, 0x00));

        __m128i hi = _mm_clmulepi64_si128(a0, h4, 0x11);
        hi = _mm_xor_si128(hi, _mm_clmulepi64_si128(a1, h3, 0x11));
        hi = _mm_xor_si128(hi, _mm_clmulepi64_si128(a2, h2, 0x11));
        hi = _mm_xor_si128(hi, _mm_clmulepi64_si128(a3, h1, 0x11));

        __m128i mid = _mm_clmulepi64_si128(karatsuba_xor(a0), h4x, 0x00);
        mid = _mm_xor_si128(mid, _mm_clmulepi64_si128(karatsuba_xor(a1), h3x, 0x00));
        mid = _mm_xor_si128(mid, _mm_clmulepi64_si128(karatsuba_xor(a2), h2x, 0x00));
        mid = _mm_xor_si128(mid, _mm_clmulepi64_si128(karatsuba_xor(a3), h1x, 0x00));

        return reduce_256(lo, hi, mid);
    }

    static inline void keygen_assist1(__m128i& t1, __m128i t2) noexcept {
        t2 = _mm_shuffle_epi32(t2, 0xFF);
        __m128i t4 = _mm_slli_si128(t1, 4);
        t1 = _mm_xor_si128(t1, t4);
        t4 = _mm_slli_si128(t4, 4);
        t1 = _mm_xor_si128(t1, t4);
        t4 = _mm_slli_si128(t4, 4);
        t1 = _mm_xor_si128(t1, t4);
        t1 = _mm_xor_si128(t1, t2);
    }

    static inline void keygen_assist2(__m128i t1, __m128i& t3) noexcept {
        __m128i t2 = _mm_shuffle_epi32(_mm_aeskeygenassist_si128(t1, 0x00), 0xAA);
        __m128i t4 = _mm_slli_si128(t3, 4);
        t3 = _mm_xor_si128(t3, t4);
        t4 = _mm_slli_si128(t4, 4);
        t3 = _mm_xor_si128(t3, t4);
        t4 = _mm_slli_si128(t4, 4);
        t3 = _mm_xor_si128(t3, t4);
        t3 = _mm_xor_si128(t3, t2);
    }

    void precompute_ghash() noexcept {
        __m128i h_tilde = _mm_shuffle_epi8(encrypt_block_vec(_mm_setzero_si128()), bswap16_mask());
        __m128i carry = _mm_shuffle_epi32(_mm_srai_epi32(h_tilde, 31), 0xFF);
        __m128i shl1 = _mm_or_si128(_mm_slli_epi64(h_tilde, 1), _mm_slli_si128(_mm_srli_epi64(h_tilde, 63), 8));
        const __m128i red_poly = _mm_set_epi64x(static_cast<long long>(0xC200000000000000ULL), 1LL);
        h1 = _mm_xor_si128(shl1, _mm_and_si128(carry, red_poly));
        h1x = karatsuba_xor(h1);
        h2 = gmul_1(h1, h1, h1x);
        h2x = karatsuba_xor(h2);
        h3 = gmul_1(h2, h1, h1x);
        h3x = karatsuba_xor(h3);
        h4 = gmul_1(h2, h2, h2x);
        h4x = karatsuba_xor(h4);
    }

    void init_aes128(std::span<const std::uint8_t, 16> key) noexcept {
        rounds = 10;
        __m128i t1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(key.data()));
        rk[0] = t1;
        keygen_assist1(t1, _mm_aeskeygenassist_si128(t1, 0x01)); rk[1] = t1;
        keygen_assist1(t1, _mm_aeskeygenassist_si128(t1, 0x02)); rk[2] = t1;
        keygen_assist1(t1, _mm_aeskeygenassist_si128(t1, 0x04)); rk[3] = t1;
        keygen_assist1(t1, _mm_aeskeygenassist_si128(t1, 0x08)); rk[4] = t1;
        keygen_assist1(t1, _mm_aeskeygenassist_si128(t1, 0x10)); rk[5] = t1;
        keygen_assist1(t1, _mm_aeskeygenassist_si128(t1, 0x20)); rk[6] = t1;
        keygen_assist1(t1, _mm_aeskeygenassist_si128(t1, 0x40)); rk[7] = t1;
        keygen_assist1(t1, _mm_aeskeygenassist_si128(t1, 0x80)); rk[8] = t1;
        keygen_assist1(t1, _mm_aeskeygenassist_si128(t1, 0x1B)); rk[9] = t1;
        keygen_assist1(t1, _mm_aeskeygenassist_si128(t1, 0x36)); rk[10] = t1;
        precompute_ghash();
    }

    void init_aes256(std::span<const std::uint8_t, 32> key) noexcept {
        rounds = 14;
        __m128i t1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(key.data()));
        __m128i t3 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(key.data() + 16));
        rk[0] = t1;
        rk[1] = t3;
        keygen_assist1(t1, _mm_aeskeygenassist_si128(t3, 0x01)); rk[2] = t1;
        keygen_assist2(t1, t3);                                  rk[3] = t3;
        keygen_assist1(t1, _mm_aeskeygenassist_si128(t3, 0x02)); rk[4] = t1;
        keygen_assist2(t1, t3);                                  rk[5] = t3;
        keygen_assist1(t1, _mm_aeskeygenassist_si128(t3, 0x04)); rk[6] = t1;
        keygen_assist2(t1, t3);                                  rk[7] = t3;
        keygen_assist1(t1, _mm_aeskeygenassist_si128(t3, 0x08)); rk[8] = t1;
        keygen_assist2(t1, t3);                                  rk[9] = t3;
        keygen_assist1(t1, _mm_aeskeygenassist_si128(t3, 0x10)); rk[10] = t1;
        keygen_assist2(t1, t3);                                  rk[11] = t3;
        keygen_assist1(t1, _mm_aeskeygenassist_si128(t3, 0x20)); rk[12] = t1;
        keygen_assist2(t1, t3);                                  rk[13] = t3;
        keygen_assist1(t1, _mm_aeskeygenassist_si128(t3, 0x40)); rk[14] = t1;
        precompute_ghash();
    }

    void store_to(std::array<std::uint8_t, 240>& rk_out, std::array<std::uint8_t, 128>& h_out) const noexcept {
        std::memcpy(rk_out.data(), rk.data(), 240);
        std::array<__m128i, 8> hs{h1, h2, h3, h4, h1x, h2x, h3x, h4x};
        std::memcpy(h_out.data(), hs.data(), 128);
    }

    void load_from(const std::array<std::uint8_t, 240>& rk_in, const std::array<std::uint8_t, 128>& h_in, std::uint8_t r) noexcept {
        rounds = r;
        std::memcpy(rk.data(), rk_in.data(), 240);
        std::array<__m128i, 8> hs{};
        std::memcpy(hs.data(), h_in.data(), 128);
        h1 = hs[0]; h2 = hs[1]; h3 = hs[2]; h4 = hs[3];
        h1x = hs[4]; h2x = hs[5]; h3x = hs[6]; h4x = hs[7];
    }

    [[nodiscard]] inline __m128i encrypt_block_vec(__m128i s) const noexcept {
        s = _mm_xor_si128(s, rk[0]);
        for (std::size_t r = 1; r < rounds; ++r) s = _mm_aesenc_si128(s, rk[r]);
        return _mm_aesenclast_si128(s, rk[rounds]);
    }

    inline __m128i ghash_span(__m128i y, std::span<const std::uint8_t> data) const noexcept {
        const __m128i mask = bswap16_mask();
        const std::uint8_t* p = data.data();
        std::size_t rem = data.size();
        while (rem >= 64) {
            y = ghash_4blocks(y,
                _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 0)),
                _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 16)),
                _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 32)),
                _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 48)));
            p += 64;
            rem -= 64;
        }
        while (rem >= 16) {
            __m128i blk = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p)), mask);
            y = gmul_1(_mm_xor_si128(y, blk), h1, h1x);
            p += 16;
            rem -= 16;
        }
        if (rem > 0) {
            alignas(16) std::uint8_t tail[16]{};
            std::memcpy(tail, p, rem);
            __m128i blk = _mm_shuffle_epi8(_mm_load_si128(reinterpret_cast<const __m128i*>(tail)), mask);
            y = gmul_1(_mm_xor_si128(y, blk), h1, h1x);
        }
        return y;
    }

    template <bool HashDst, int Rounds>
    inline __m128i gctr_4way_stitched(
        const std::uint8_t j0_bytes[16],
        std::span<const std::uint8_t> src,
        std::uint8_t* dst,
        __m128i y) const noexcept {
        const __m128i swap_ctr = _mm_set_epi8(12, 13, 14, 15, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0);
        const __m128i inc1 = _mm_set_epi32(1, 0, 0, 0);
        const __m128i mask = bswap16_mask();
        __m128i ctr_le = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(j0_bytes)), swap_ctr);

        const std::uint8_t* sp = src.data();
        std::uint8_t* dp = dst;
        std::size_t rem = src.size();

        while (rem >= 64) {
            __m128i c0 = _mm_add_epi32(ctr_le, inc1);
            __m128i c1 = _mm_add_epi32(c0, inc1);
            __m128i c2 = _mm_add_epi32(c1, inc1);
            __m128i c3 = _mm_add_epi32(c2, inc1);
            ctr_le = c3;

            __m128i s0 = _mm_xor_si128(_mm_shuffle_epi8(c0, swap_ctr), rk[0]);
            __m128i s1 = _mm_xor_si128(_mm_shuffle_epi8(c1, swap_ctr), rk[0]);
            __m128i s2 = _mm_xor_si128(_mm_shuffle_epi8(c2, swap_ctr), rk[0]);
            __m128i s3 = _mm_xor_si128(_mm_shuffle_epi8(c3, swap_ctr), rk[0]);

            for (std::size_t r = 1; r < static_cast<std::size_t>(Rounds); ++r) {
                const __m128i kr = rk[r];
                s0 = _mm_aesenc_si128(s0, kr);
                s1 = _mm_aesenc_si128(s1, kr);
                s2 = _mm_aesenc_si128(s2, kr);
                s3 = _mm_aesenc_si128(s3, kr);
            }
            s0 = _mm_aesenclast_si128(s0, rk[Rounds]);
            s1 = _mm_aesenclast_si128(s1, rk[Rounds]);
            s2 = _mm_aesenclast_si128(s2, rk[Rounds]);
            s3 = _mm_aesenclast_si128(s3, rk[Rounds]);

            __m128i o0 = _mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(sp + 0)),  s0);
            __m128i o1 = _mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(sp + 16)), s1);
            __m128i o2 = _mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(sp + 32)), s2);
            __m128i o3 = _mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(sp + 48)), s3);

            _mm_storeu_si128(reinterpret_cast<__m128i*>(dp + 0),  o0);
            _mm_storeu_si128(reinterpret_cast<__m128i*>(dp + 16), o1);
            _mm_storeu_si128(reinterpret_cast<__m128i*>(dp + 32), o2);
            _mm_storeu_si128(reinterpret_cast<__m128i*>(dp + 48), o3);

            if constexpr (HashDst) {
                y = ghash_4blocks(y, o0, o1, o2, o3);
            }
            sp += 64;
            dp += 64;
            rem -= 64;
        }

        while (rem >= 16) {
            ctr_le = _mm_add_epi32(ctr_le, inc1);
            __m128i s = encrypt_block_vec(_mm_shuffle_epi8(ctr_le, swap_ctr));
            __m128i o = _mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(sp)), s);
            _mm_storeu_si128(reinterpret_cast<__m128i*>(dp), o);
            if constexpr (HashDst) {
                y = gmul_1(_mm_xor_si128(y, _mm_shuffle_epi8(o, mask)), h1, h1x);
            }
            sp += 16;
            dp += 16;
            rem -= 16;
        }

        if (rem > 0) {
            ctr_le = _mm_add_epi32(ctr_le, inc1);
            alignas(16) std::uint8_t ek[16];
            _mm_store_si128(reinterpret_cast<__m128i*>(ek), encrypt_block_vec(_mm_shuffle_epi8(ctr_le, swap_ctr)));
            alignas(16) std::uint8_t tail[16]{};
            for (std::size_t i = 0; i < rem; ++i) {
                std::uint8_t b = static_cast<std::uint8_t>(sp[i] ^ ek[i]);
                dp[i] = b;
                tail[i] = b;
            }
            if constexpr (HashDst) {
                y = gmul_1(_mm_xor_si128(y, _mm_shuffle_epi8(_mm_load_si128(reinterpret_cast<const __m128i*>(tail)), mask)), h1, h1x);
            }
        }
        return y;
    }

    inline std::array<std::uint8_t, 16> finalize_tag(
        __m128i y, std::size_t aad_len, std::size_t ct_len, const std::uint8_t j0_bytes[16]) const noexcept {
        alignas(16) std::uint8_t len_blk[16];
        write_u64_be(len_blk, static_cast<std::uint64_t>(aad_len) * 8ULL);
        write_u64_be(len_blk + 8, static_cast<std::uint64_t>(ct_len) * 8ULL);
        const __m128i mask = bswap16_mask();
        y = gmul_1(_mm_xor_si128(y, _mm_shuffle_epi8(_mm_load_si128(reinterpret_cast<const __m128i*>(len_blk)), mask)), h1, h1x);
        __m128i s = _mm_shuffle_epi8(y, mask);
        __m128i ej0 = encrypt_block_vec(_mm_loadu_si128(reinterpret_cast<const __m128i*>(j0_bytes)));
        std::array<std::uint8_t, 16> tag{};
        _mm_storeu_si128(reinterpret_cast<__m128i*>(tag.data()), _mm_xor_si128(s, ej0));
        return tag;
    }
};

#else

struct AesScheduleScalar {
    std::array<std::uint8_t, 240> rk{};
    std::uint8_t rounds = 14;

    void init_aes128(std::span<const std::uint8_t, 16> key) noexcept {
        rounds = 10;
        std::memcpy(rk.data(), key.data(), 16);
        std::uint8_t rcon = 1;
        for (std::size_t i = 4; i < 44; ++i) {
            std::uint8_t t[4];
            std::memcpy(t, &rk[(i - 1) * 4], 4);
            if (i % 4 == 0) {
                std::uint8_t tmp = t[0];
                t[0] = static_cast<std::uint8_t>(AesSbox[t[1]] ^ rcon);
                t[1] = AesSbox[t[2]];
                t[2] = AesSbox[t[3]];
                t[3] = AesSbox[tmp];
                rcon = static_cast<std::uint8_t>((rcon << 1) ^ ((rcon & 0x80u) ? 0x1Bu : 0u));
            }
            for (int k = 0; k < 4; ++k) {
                rk[i * 4 + static_cast<std::size_t>(k)] =
                    static_cast<std::uint8_t>(rk[(i - 4) * 4 + static_cast<std::size_t>(k)] ^ t[k]);
            }
        }
    }

    void init_aes256(std::span<const std::uint8_t, 32> key) noexcept {
        rounds = 14;
        std::memcpy(rk.data(), key.data(), 32);
        std::uint8_t rcon = 1;
        for (std::size_t i = 8; i < 60; ++i) {
            std::uint8_t t[4];
            std::memcpy(t, &rk[(i - 1) * 4], 4);
            if (i % 8 == 0) {
                std::uint8_t tmp = t[0];
                t[0] = static_cast<std::uint8_t>(AesSbox[t[1]] ^ rcon);
                t[1] = AesSbox[t[2]];
                t[2] = AesSbox[t[3]];
                t[3] = AesSbox[tmp];
                rcon = static_cast<std::uint8_t>((rcon << 1) ^ ((rcon & 0x80u) ? 0x1Bu : 0u));
            } else if (i % 8 == 4) {
                for (int k = 0; k < 4; ++k) t[k] = AesSbox[t[k]];
            }
            for (int k = 0; k < 4; ++k) {
                rk[i * 4 + static_cast<std::size_t>(k)] =
                    static_cast<std::uint8_t>(rk[(i - 8) * 4 + static_cast<std::size_t>(k)] ^ t[k]);
            }
        }
    }

    [[nodiscard]] std::array<std::uint8_t, 16> encrypt_block(std::span<const std::uint8_t, 16> in) const noexcept {
        std::array<std::uint8_t, 16> s{};
        for (std::size_t i = 0; i < 16; ++i) s[i] = in[i] ^ rk[i];
        auto xtime = [](std::uint8_t x) noexcept -> std::uint8_t {
            return static_cast<std::uint8_t>((x << 1) ^ ((x & 0x80u) ? 0x1Bu : 0u));
        };
        for (int round = 1; round <= static_cast<int>(rounds); ++round) {
            std::array<std::uint8_t, 16> t{};
            for (std::size_t i = 0; i < 16; ++i) t[i] = AesSbox[s[i]];
            s[0] = t[0]; s[1] = t[5]; s[2] = t[10]; s[3] = t[15];
            s[4] = t[4]; s[5] = t[9]; s[6] = t[14]; s[7] = t[3];
            s[8] = t[8]; s[9] = t[13]; s[10] = t[2]; s[11] = t[7];
            s[12] = t[12]; s[13] = t[1]; s[14] = t[6]; s[15] = t[11];
            if (round < static_cast<int>(rounds)) {
                for (std::size_t c = 0; c < 16; c += 4) {
                    std::uint8_t a0 = s[c], a1 = s[c + 1], a2 = s[c + 2], a3 = s[c + 3];
                    std::uint8_t all = a0 ^ a1 ^ a2 ^ a3;
                    s[c + 0] ^= all ^ xtime(a0 ^ a1);
                    s[c + 1] ^= all ^ xtime(a1 ^ a2);
                    s[c + 2] ^= all ^ xtime(a2 ^ a3);
                    s[c + 3] ^= all ^ xtime(a3 ^ a0);
                }
            }
            for (std::size_t i = 0; i < 16; ++i) {
                s[i] ^= rk[static_cast<std::size_t>(round) * 16 + i];
            }
        }
        return s;
    }
};

std::array<std::uint8_t, 16> ghash_mul(const std::array<std::uint8_t, 16>& x, const std::array<std::uint8_t, 16>& h) noexcept {
    std::uint64_t z_hi = 0, z_lo = 0;
    std::uint64_t v_hi = read_u64_be(h.data());
    std::uint64_t v_lo = read_u64_be(h.data() + 8);
    for (std::size_t i = 0; i < 16; ++i) {
        std::uint8_t byte = x[i];
        for (int bit = 7; bit >= 0; --bit) {
            std::uint64_t mask = -static_cast<std::uint64_t>((byte >> bit) & 1u);
            z_hi ^= (v_hi & mask);
            z_lo ^= (v_lo & mask);
            std::uint64_t lsb = v_lo & 1ULL;
            v_lo = (v_lo >> 1) | (v_hi << 63);
            v_hi = (v_hi >> 1) ^ (lsb ? 0xE100000000000000ULL : 0ULL);
        }
    }
    std::array<std::uint8_t, 16> out{};
    write_u64_be(out.data(), z_hi);
    write_u64_be(out.data() + 8, z_lo);
    return out;
}

std::array<std::uint8_t, 16> compute_ghash(
    const std::array<std::uint8_t, 16>& h,
    std::span<const std::uint8_t> aad,
    std::span<const std::uint8_t> ct) noexcept {
    std::array<std::uint8_t, 16> y{};
    auto absorb = [&](std::span<const std::uint8_t> data) {
        std::size_t off = 0;
        while (off + 16 <= data.size()) {
            for (std::size_t i = 0; i < 16; ++i) y[i] ^= data[off + i];
            y = ghash_mul(y, h);
            off += 16;
        }
        if (off < data.size()) {
            for (std::size_t i = 0; off + i < data.size(); ++i) y[i] ^= data[off + i];
            y = ghash_mul(y, h);
        }
    };
    absorb(aad);
    absorb(ct);
    std::array<std::uint8_t, 16> len_blk{};
    write_u64_be(len_blk.data(), static_cast<std::uint64_t>(aad.size()) * 8ULL);
    write_u64_be(len_blk.data() + 8, static_cast<std::uint64_t>(ct.size()) * 8ULL);
    for (std::size_t i = 0; i < 16; ++i) y[i] ^= len_blk[i];
    return ghash_mul(y, h);
}

void aes_gctr(
    const AesScheduleScalar& ks,
    std::array<std::uint8_t, 16> cb,
    std::span<const std::uint8_t> src,
    std::uint8_t* dst) noexcept {
    std::size_t off = 0;
    while (off < src.size()) {
        std::uint32_t ctr = read_u32_be(cb.data() + 12) + 1u;
        write_u32_be(cb.data() + 12, ctr);
        auto ek = ks.encrypt_block(cb);
        std::size_t chunk = std::min<std::size_t>(16, src.size() - off);
        for (std::size_t i = 0; i < chunk; ++i) dst[off + i] = src[off + i] ^ ek[i];
        off += chunk;
    }
}

#endif

} // namespace

void AesGcmContext::init_aes128(std::span<const std::uint8_t, 16> key) noexcept {
    rounds_ = 10;
#if defined(__aarch64__) && defined(__ARM_FEATURE_CRYPTO)
    AesGcmArm64 gcm;
    gcm.init_aes128(key);
    gcm.store_to(rk_, ghash_powers_);
#elif (defined(__x86_64__) || defined(_M_X64)) && defined(__AES__) && defined(__PCLMUL__)
    AesGcmX86 gcm;
    gcm.init_aes128(key);
    gcm.store_to(rk_, ghash_powers_);
#else
    AesScheduleScalar ks;
    ks.init_aes128(key);
    rk_ = ks.rk;
    std::array<std::uint8_t, 16> zero_blk{};
    auto h = ks.encrypt_block(zero_blk);
    std::memcpy(ghash_powers_.data(), h.data(), 16);
#endif
}

void AesGcmContext::init_aes256(std::span<const std::uint8_t, 32> key) noexcept {
    rounds_ = 14;
#if defined(__aarch64__) && defined(__ARM_FEATURE_CRYPTO)
    AesGcmArm64 gcm;
    gcm.init_aes256(key);
    gcm.store_to(rk_, ghash_powers_);
#elif (defined(__x86_64__) || defined(_M_X64)) && defined(__AES__) && defined(__PCLMUL__)
    AesGcmX86 gcm;
    gcm.init_aes256(key);
    gcm.store_to(rk_, ghash_powers_);
#else
    AesScheduleScalar ks;
    ks.init_aes256(key);
    rk_ = ks.rk;
    std::array<std::uint8_t, 16> zero_blk{};
    auto h = ks.encrypt_block(zero_blk);
    std::memcpy(ghash_powers_.data(), h.data(), 16);
#endif
}

std::array<std::uint8_t, 16> AesGcmContext::encrypt_block(std::span<const std::uint8_t, 16> in) const noexcept {
    std::array<std::uint8_t, 16> out{};
#if defined(__aarch64__) && defined(__ARM_FEATURE_CRYPTO)
    AesGcmArm64 gcm;
    gcm.load_from(rk_, ghash_powers_, rounds_);
    vst1q_u8(out.data(), gcm.encrypt_block_vec(vld1q_u8(in.data())));
#elif (defined(__x86_64__) || defined(_M_X64)) && defined(__AES__) && defined(__PCLMUL__)
    AesGcmX86 gcm;
    gcm.load_from(rk_, ghash_powers_, rounds_);
    _mm_storeu_si128(reinterpret_cast<__m128i*>(out.data()),
                     gcm.encrypt_block_vec(_mm_loadu_si128(reinterpret_cast<const __m128i*>(in.data()))));
#else
    AesScheduleScalar ks;
    ks.rk = rk_;
    ks.rounds = rounds_;
    out = ks.encrypt_block(in);
#endif
    return out;
}

void AesGcmContext::seal(
    std::span<const std::uint8_t, 12> nonce,
    std::span<const std::uint8_t> aad,
    std::span<const std::uint8_t> plaintext,
    std::uint8_t* dst_ciphertext,
    std::array<std::uint8_t, 16>& out_tag) const noexcept {
    alignas(16) std::uint8_t j0[16]{};
    std::memcpy(j0, nonce.data(), 12);
    j0[15] = 1;
#if defined(__aarch64__) && defined(__ARM_FEATURE_CRYPTO)
    AesGcmArm64 gcm;
    gcm.load_from(rk_, ghash_powers_, rounds_);
    uint64x2_t y = gcm.ghash_span(vdupq_n_u64(0), aad);
    if (!plaintext.empty()) {
        y = (rounds_ == 10)
            ? gcm.gctr_4way_stitched<true, 10>(j0, plaintext, dst_ciphertext, y)
            : gcm.gctr_4way_stitched<true, 14>(j0, plaintext, dst_ciphertext, y);
    }
    out_tag = gcm.finalize_tag(y, aad.size(), plaintext.size(), j0);
#elif (defined(__x86_64__) || defined(_M_X64)) && defined(__AES__) && defined(__PCLMUL__)
    AesGcmX86 gcm;
    gcm.load_from(rk_, ghash_powers_, rounds_);
    __m128i y = gcm.ghash_span(_mm_setzero_si128(), aad);
    if (!plaintext.empty()) {
        y = (rounds_ == 10)
            ? gcm.gctr_4way_stitched<true, 10>(j0, plaintext, dst_ciphertext, y)
            : gcm.gctr_4way_stitched<true, 14>(j0, plaintext, dst_ciphertext, y);
    }
    out_tag = gcm.finalize_tag(y, aad.size(), plaintext.size(), j0);
#else
    AesScheduleScalar ks;
    ks.rk = rk_;
    ks.rounds = rounds_;
    std::array<std::uint8_t, 16> h{};
    std::memcpy(h.data(), ghash_powers_.data(), 16);
    std::array<std::uint8_t, 16> j0_arr{};
    std::memcpy(j0_arr.data(), j0, 16);
    if (!plaintext.empty()) aes_gctr(ks, j0_arr, plaintext, dst_ciphertext);
    auto s = compute_ghash(h, aad, std::span<const std::uint8_t>(dst_ciphertext, plaintext.size()));
    auto ej0 = ks.encrypt_block(j0_arr);
    for (std::size_t i = 0; i < 16; ++i) out_tag[i] = s[i] ^ ej0[i];
#endif
}

bool AesGcmContext::open(
    std::span<const std::uint8_t, 12> nonce,
    std::span<const std::uint8_t> aad,
    std::span<const std::uint8_t> ciphertext,
    std::span<const std::uint8_t, 16> tag,
    std::uint8_t* dst_plaintext) const noexcept {
    alignas(16) std::uint8_t j0[16]{};
    std::memcpy(j0, nonce.data(), 12);
    j0[15] = 1;
#if defined(__aarch64__) && defined(__ARM_FEATURE_CRYPTO)
    AesGcmArm64 gcm;
    gcm.load_from(rk_, ghash_powers_, rounds_);
    uint64x2_t y = gcm.ghash_span(vdupq_n_u64(0), aad);
    y = gcm.ghash_span(y, ciphertext);
    auto expected_tag = gcm.finalize_tag(y, aad.size(), ciphertext.size(), j0);
    if (!fixed_time_equals(expected_tag, tag)) return false;
    if (!ciphertext.empty()) {
        if (rounds_ == 10) (void)gcm.gctr_4way_stitched<false, 10>(j0, ciphertext, dst_plaintext, vdupq_n_u64(0));
        else (void)gcm.gctr_4way_stitched<false, 14>(j0, ciphertext, dst_plaintext, vdupq_n_u64(0));
    }
    return true;
#elif (defined(__x86_64__) || defined(_M_X64)) && defined(__AES__) && defined(__PCLMUL__)
    AesGcmX86 gcm;
    gcm.load_from(rk_, ghash_powers_, rounds_);
    __m128i y = gcm.ghash_span(_mm_setzero_si128(), aad);
    y = gcm.ghash_span(y, ciphertext);
    auto expected_tag = gcm.finalize_tag(y, aad.size(), ciphertext.size(), j0);
    if (!fixed_time_equals(expected_tag, tag)) return false;
    if (!ciphertext.empty()) {
        if (rounds_ == 10) (void)gcm.gctr_4way_stitched<false, 10>(j0, ciphertext, dst_plaintext, _mm_setzero_si128());
        else (void)gcm.gctr_4way_stitched<false, 14>(j0, ciphertext, dst_plaintext, _mm_setzero_si128());
    }
    return true;
#else
    AesScheduleScalar ks;
    ks.rk = rk_;
    ks.rounds = rounds_;
    std::array<std::uint8_t, 16> h{};
    std::memcpy(h.data(), ghash_powers_.data(), 16);
    std::array<std::uint8_t, 16> j0_arr{};
    std::memcpy(j0_arr.data(), j0, 16);
    auto s = compute_ghash(h, aad, ciphertext);
    auto ej0 = ks.encrypt_block(j0_arr);
    std::array<std::uint8_t, 16> expected_tag{};
    for (std::size_t i = 0; i < 16; ++i) expected_tag[i] = s[i] ^ ej0[i];
    if (!fixed_time_equals(expected_tag, tag)) return false;
    if (!ciphertext.empty()) aes_gctr(ks, j0_arr, ciphertext, dst_plaintext);
    return true;
#endif
}

std::array<std::uint8_t, 16> aes128_ecb_block(
    std::span<const std::uint8_t, 16> key,
    std::span<const std::uint8_t, 16> in) noexcept {
    AesGcmContext ctx;
    ctx.init_aes128(key);
    return ctx.encrypt_block(in);
}

std::array<std::uint8_t, 16> aes256_ecb_block(
    std::span<const std::uint8_t, 32> key,
    std::span<const std::uint8_t, 16> in) noexcept {
    AesGcmContext ctx;
    ctx.init_aes256(key);
    return ctx.encrypt_block(in);
}

std::vector<std::uint8_t> aes128_gcm_seal(
    std::span<const std::uint8_t, 16> key,
    std::span<const std::uint8_t, 12> nonce,
    std::span<const std::uint8_t> plaintext,
    std::span<const std::uint8_t> aad,
    std::array<std::uint8_t, 16>& out_tag) {
    AesGcmContext ctx;
    ctx.init_aes128(key);
    std::vector<std::uint8_t> ct(plaintext.size());
    ctx.seal(nonce, aad, plaintext, ct.data(), out_tag);
    return ct;
}

std::optional<std::vector<std::uint8_t>> aes128_gcm_open(
    std::span<const std::uint8_t, 16> key,
    std::span<const std::uint8_t, 12> nonce,
    std::span<const std::uint8_t> ciphertext,
    std::span<const std::uint8_t> aad,
    std::span<const std::uint8_t, 16> tag) {
    AesGcmContext ctx;
    ctx.init_aes128(key);
    std::vector<std::uint8_t> pt(ciphertext.size());
    if (!ctx.open(nonce, aad, ciphertext, tag, pt.data())) return std::nullopt;
    return pt;
}

std::vector<std::uint8_t> aes256_gcm_seal(
    std::span<const std::uint8_t, 32> key,
    std::span<const std::uint8_t, 12> nonce,
    std::span<const std::uint8_t> plaintext,
    std::span<const std::uint8_t> aad,
    std::array<std::uint8_t, 16>& out_tag) {
    AesGcmContext ctx;
    ctx.init_aes256(key);
    std::vector<std::uint8_t> ct(plaintext.size());
    ctx.seal(nonce, aad, plaintext, ct.data(), out_tag);
    return ct;
}

std::optional<std::vector<std::uint8_t>> aes256_gcm_open(
    std::span<const std::uint8_t, 32> key,
    std::span<const std::uint8_t, 12> nonce,
    std::span<const std::uint8_t> ciphertext,
    std::span<const std::uint8_t> aad,
    std::span<const std::uint8_t, 16> tag) {
    AesGcmContext ctx;
    ctx.init_aes256(key);
    std::vector<std::uint8_t> pt(ciphertext.size());
    if (!ctx.open(nonce, aad, ciphertext, tag, pt.data())) return std::nullopt;
    return pt;
}

std::vector<std::uint8_t> seal_envelope(
    std::span<const std::uint8_t, 32> key,
    std::span<const std::uint8_t> plaintext,
    std::span<const std::uint8_t> aad) {
    std::array<std::uint8_t, 12> nonce{};
    fill_random(nonce);
    std::array<std::uint8_t, 16> tag{};
    auto ct = aes256_gcm_seal(key, nonce, plaintext, aad, tag);
    std::vector<std::uint8_t> out;
    out.reserve(12 + ct.size() + 16);
    out.insert(out.end(), nonce.begin(), nonce.end());
    out.insert(out.end(), ct.begin(), ct.end());
    out.insert(out.end(), tag.begin(), tag.end());
    return out;
}

std::optional<std::vector<std::uint8_t>> open_envelope(
    std::span<const std::uint8_t, 32> key,
    std::span<const std::uint8_t> envelope,
    std::span<const std::uint8_t> aad) {
    if (envelope.size() < 28) return std::nullopt;
    std::span<const std::uint8_t, 12> nonce(envelope.data(), 12);
    auto ct = envelope.subspan(12, envelope.size() - 28);
    std::span<const std::uint8_t, 16> tag(envelope.data() + envelope.size() - 16, 16);
    return aes256_gcm_open(key, nonce, ct, aad, tag);
}

// ============================================================================
// Big-Integer Arithmetic & ECDSA P-256 (secp256r1) + RSA-SHA256 + Ed25519
// ============================================================================
namespace {

// Arbitrary-precision unsigned integer (little-endian 32-bit limbs)
struct P256Prime;

struct BigUint {
    std::vector<std::uint32_t> limbs; // normalized: no trailing zero limbs

    void trim() {
        while (!limbs.empty() && limbs.back() == 0) limbs.pop_back();
    }

    [[nodiscard]] bool is_zero() const noexcept { return limbs.empty(); }

    static BigUint from_u32(std::uint32_t v) {
        BigUint r;
        if (v != 0) r.limbs.push_back(v);
        return r;
    }

    static BigUint from_be_bytes(std::span<const std::uint8_t> bytes) {
        BigUint r;
        std::size_t n = bytes.size();
        r.limbs.resize((n + 3) / 4, 0);
        for (std::size_t i = 0; i < n; ++i) {
            std::size_t rev = n - 1 - i;
            r.limbs[rev / 4] |= (static_cast<std::uint32_t>(bytes[i]) << ((rev % 4) * 8));
        }
        r.trim();
        return r;
    }

    [[nodiscard]] std::vector<std::uint8_t> to_be_bytes(std::size_t fixed_len) const {
        std::vector<std::uint8_t> out(fixed_len, 0);
        for (std::size_t i = 0; i < fixed_len; ++i) {
            std::size_t limb_idx = i / 4;
            if (limb_idx < limbs.size()) {
                out[fixed_len - 1 - i] = static_cast<std::uint8_t>((limbs[limb_idx] >> ((i % 4) * 8)) & 0xFFu);
            }
        }
        return out;
    }

    [[nodiscard]] bool test_bit(std::size_t bit) const noexcept {
        std::size_t li = bit / 32;
        if (li >= limbs.size()) return false;
        return ((limbs[li] >> (bit % 32)) & 1u) != 0;
    }

    [[nodiscard]] std::size_t bit_length() const noexcept {
        if (limbs.empty()) return 0;
        return (limbs.size() - 1) * 32 + (32 - static_cast<std::size_t>(std::countl_zero(limbs.back())));
    }

    [[nodiscard]] int cmp(const BigUint& o) const noexcept {
        if (limbs.size() != o.limbs.size()) return limbs.size() < o.limbs.size() ? -1 : 1;
        for (std::size_t i = limbs.size(); i > 0; --i) {
            if (limbs[i - 1] != o.limbs[i - 1]) return limbs[i - 1] < o.limbs[i - 1] ? -1 : 1;
        }
        return 0;
    }

    [[nodiscard]] BigUint add(const BigUint& o) const {
        BigUint r;
        std::size_t n = std::max(limbs.size(), o.limbs.size());
        r.limbs.resize(n, 0);
        std::uint64_t carry = 0;
        for (std::size_t i = 0; i < n; ++i) {
            std::uint64_t s = carry + (i < limbs.size() ? limbs[i] : 0ULL) + (i < o.limbs.size() ? o.limbs[i] : 0ULL);
            r.limbs[i] = static_cast<std::uint32_t>(s & 0xFFFFFFFFULL);
            carry = s >> 32;
        }
        if (carry) r.limbs.push_back(static_cast<std::uint32_t>(carry));
        r.trim();
        return r;
    }

    // Assumes *this >= o.
    void subtract_in_place(const BigUint& o) {
        std::uint64_t borrow = 0;
        for (std::size_t i = 0; i < limbs.size(); ++i) {
            const auto rhs = i < o.limbs.size() ? o.limbs[i] : 0u;
            const auto difference = static_cast<std::uint64_t>(limbs[i]) - rhs - borrow;
            limbs[i] = static_cast<std::uint32_t>(difference);
            borrow = difference >> 63;
        }
        trim();
    }

    [[nodiscard]] BigUint sub(const BigUint& o) const {
        auto result = *this;
        result.subtract_in_place(o);
        return result;
    }

    void multiply_into(const BigUint& o, std::span<std::uint32_t> out) const {
        for (std::size_t i = 0; i < limbs.size(); ++i) {
            std::uint64_t carry = 0;
            for (std::size_t j = 0; j < o.limbs.size(); ++j) {
                std::uint64_t cur = out[i + j] + static_cast<std::uint64_t>(limbs[i]) * o.limbs[j] + carry;
                out[i + j] = static_cast<std::uint32_t>(cur & 0xFFFFFFFFULL);
                carry = cur >> 32;
            }
            out[i + o.limbs.size()] += static_cast<std::uint32_t>(carry);
        }
    }

    [[nodiscard]] BigUint mul(const BigUint& o) const {
        if (is_zero() || o.is_zero()) return {};
        BigUint r;
        r.limbs.resize(limbs.size() + o.limbs.size());
        multiply_into(o, r.limbs);
        r.trim();
        return r;
    }

    void shl1_add_bit(bool bit) {
        std::uint32_t carry = bit ? 1u : 0u;
        for (auto& limb : limbs) {
            std::uint32_t next_carry = limb >> 31;
            limb = (limb << 1) | carry;
            carry = next_carry;
        }
        if (carry) limbs.push_back(carry);
    }

    [[nodiscard]] BigUint mod(const BigUint& m) const {
        if (m.is_zero() || cmp(m) < 0) return *this;
        // The highest n-1 limbs already fit below an n-limb modulus.
        const auto lower_limbs = limbs.size() - (m.limbs.size() - 1);
        BigUint rem{};
        rem.limbs.reserve(m.limbs.size() + 1);
        rem.limbs.assign(limbs.begin() + lower_limbs, limbs.end());
        for (std::size_t b = lower_limbs * 32; b > 0; --b) {
            rem.shl1_add_bit(test_bit(b - 1));
            if (rem.cmp(m) >= 0) rem.subtract_in_place(m);
        }
        return rem;
    }

    [[nodiscard]] BigUint add_mod(const BigUint& o, const BigUint& m) const {
        auto s = add(o);
        return s.cmp(m) >= 0 ? s.sub(m) : s;
    }

    [[nodiscard]] BigUint sub_mod(const BigUint& o, const BigUint& m) const {
        if (cmp(o) >= 0) return sub(o);
        return add(m).sub(o);
    }

    [[nodiscard]] BigUint mul_mod(const BigUint& o, const BigUint& m) const {
        return mul(o).mod(m);
    }

    [[nodiscard]] BigUint mul_mod(const BigUint& o, const P256Prime&) const;

    template<class Modulus>
    [[nodiscard]] BigUint pow_mod(const BigUint& exp, const Modulus& m) const {
        BigUint result = from_u32(1);
        BigUint base = mod(m);
        std::size_t bits = exp.bit_length();
        for (std::size_t i = 0; i < bits; ++i) {
            if (exp.test_bit(i)) result = result.mul_mod(base, m);
            if (i + 1 < bits) base = base.mul_mod(base, m);
        }
        return result;
    }

    template<class Modulus>
    [[nodiscard]] BigUint inv_mod_prime(const Modulus& p) const {
        return pow_mod(p.sub(from_u32(2)), p);
    }
};

// In radix B=2^32, p = B^8 - B^7 + B^6 + B^3 - 1.
constexpr std::array<std::uint32_t, 8> P256Modulus{
    0xffffffff, 0xffffffff, 0xffffffff, 0, 0, 0, 1, 0xffffffff,
};

struct P256Prime : BigUint {
    P256Prime() { limbs.assign(P256Modulus.begin(), P256Modulus.end()); }
};

[[nodiscard]] constexpr std::array<std::uint32_t, 8> p256_reduce(const std::array<std::uint32_t, 16>& product) noexcept {
    std::array<std::int64_t, 16> words;
    std::copy(product.begin(), product.end(), words.begin());
    // Replace B^i with four signed terms using B^8 = B^7 - B^6 - B^3 + 1 mod p.
    for (int i = 15; i >= 8; --i) {
        const auto high = words[i];
        words[i - 1] += high;
        words[i - 2] -= high;
        words[i - 5] -= high;
        words[i - 8] += high;
    }

    // Each round adds or subtracts the high word once per affected lane, so
    // after eight rounds |words[i]| <= 256(B-1). For R = B^8 the weighted
    // sum X has |X| <= 256(R-1). Since p > R/2, 0 <= X + 512p < 768R.
    std::int64_t carry = 0;
    for (std::size_t i = 0; i < 8; ++i) {
        const auto value = words[i] + 512LL * P256Modulus[i] + carry;
        words[i] = static_cast<std::uint32_t>(value);
        carry = value >> 32;
    }
    words[7] += carry;
    words[6] -= carry;
    words[3] -= carry;
    words[0] += carry;

    // The folded value is low + carry*(R-p), with carry <= 767 and
    // 0 < R-p < R/B. Therefore the value is nonnegative and below 2p.
    // Normalize value - p, whose top carry is either -1 or 0. Add p
    // back through a mask if and only if the subtraction underflowed.
    std::array<std::uint32_t, 8> result;
    carry = 0;
    for (std::size_t i = 0; i < 8; ++i) {
        const auto value = words[i] - P256Modulus[i] + carry;
        result[i] = static_cast<std::uint32_t>(value);
        carry = value >> 32;
    }
    const auto mask = static_cast<std::uint32_t>(carry);
    std::uint64_t add_carry = 0;
    for (std::size_t i = 0; i < 8; ++i) {
        const auto value = static_cast<std::uint64_t>(result[i]) + (P256Modulus[i] & mask) + add_carry;
        result[i] = static_cast<std::uint32_t>(value);
        add_carry = value >> 32;
    }
    return result;
}

static_assert([] {
    std::array<std::uint32_t, 16> wide{};
    constexpr std::array<std::uint32_t, 8> zero{};
    if (p256_reduce(wide) != zero) return false;
    std::copy(P256Modulus.begin(), P256Modulus.end(), wide.begin());
    if (p256_reduce(wide) != zero) return false;
    auto below = P256Modulus;
    --below[0];
    --wide[0];
    if (p256_reduce(wide) != below) return false;
    // (2^512 - 1) mod p in little-endian radix-2^32 limbs.
    wide.fill(0xffffffff);
    return p256_reduce(wide) == std::array<std::uint32_t, 8>{
        2, 0, 0xffffffff, 0xfffffffb, 0xfffffffe, 0xffffffff, 0xfffffffd, 4};
}());

BigUint BigUint::mul_mod(const BigUint& o, const P256Prime& prime) const {
    if (limbs.size() > 8 || o.limbs.size() > 8) return mul(o).mod(prime);
    std::array<std::uint32_t, 16> product{};
    multiply_into(o, product);
    const auto reduced = p256_reduce(product);
    BigUint result;
    result.limbs.assign(reduced.begin(), reduced.end());
    result.trim();
    return result;
}

// NIST P-256 constants
struct P256Curve {
    P256Prime p;
    BigUint a, b, n, gx, gy;

    static const P256Curve& instance() {
        static const P256Curve c = [] {
            P256Curve out{};
            out.a = out.p.sub(BigUint::from_u32(3));
            out.b = BigUint::from_be_bytes(*from_hex("5ac635d8aa3a93e7b3ebbd55769886bc651d06b0cc53b0f63bce3c3e27d2604b"));
            out.n = BigUint::from_be_bytes(*from_hex("ffffffff00000000ffffffffffffffffbce6faada7179e84f3b9cac2fc632551"));
            out.gx = BigUint::from_be_bytes(*from_hex("6b17d1f2e12c4247f8bce6e563a440f277037d812deb33a0f4a13945d898c296"));
            out.gy = BigUint::from_be_bytes(*from_hex("4fe342e2fe1a7f9b8ee7eb4a7c0f9e162bce33576b315ececbb6406837bf51f5"));
            return out;
        }();
        return c;
    }
};

struct P256Point {
    BigUint X, Y, Z; // Jacobian: x = X/Z^2, y = Y/Z^3; infinity when Z == 0

    [[nodiscard]] bool is_infinity() const noexcept { return Z.is_zero(); }

    static P256Point infinity() { return P256Point{}; }
    static P256Point from_affine(const BigUint& x, const BigUint& y) {
        return P256Point{x, y, BigUint::from_u32(1)};
    }
};

P256Point p256_double(const P256Point& P) {
    if (P.is_infinity() || P.Y.is_zero()) return P256Point::infinity();
    const auto& p = P256Curve::instance().p;
    BigUint z2 = P.Z.mul_mod(P.Z, p);
    BigUint m = P.X.sub_mod(z2, p).mul_mod(P.X.add_mod(z2, p), p);
    m = m.add_mod(m, p).add_mod(m, p); // 3*(X - Z^2)*(X + Z^2) since a = -3
    BigUint y2 = P.Y.mul_mod(P.Y, p);
    BigUint s = P.X.mul_mod(y2, p);
    s = s.add_mod(s, p);
    s = s.add_mod(s, p); // 4*X*Y^2
    BigUint x3 = m.mul_mod(m, p).sub_mod(s.add_mod(s, p), p);
    BigUint y4 = y2.mul_mod(y2, p);
    BigUint eight_y4 = y4.add_mod(y4, p);
    eight_y4 = eight_y4.add_mod(eight_y4, p);
    eight_y4 = eight_y4.add_mod(eight_y4, p);
    BigUint y3 = m.mul_mod(s.sub_mod(x3, p), p).sub_mod(eight_y4, p);
    BigUint z3 = P.Y.mul_mod(P.Z, p);
    z3 = z3.add_mod(z3, p);
    return P256Point{x3, y3, z3};
}

P256Point p256_add(const P256Point& P, const P256Point& Q) {
    if (P.is_infinity()) return Q;
    if (Q.is_infinity()) return P;
    const auto& p = P256Curve::instance().p;
    BigUint z1z1 = P.Z.mul_mod(P.Z, p);
    BigUint z2z2 = Q.Z.mul_mod(Q.Z, p);
    BigUint u1 = P.X.mul_mod(z2z2, p);
    BigUint u2 = Q.X.mul_mod(z1z1, p);
    BigUint s1 = P.Y.mul_mod(Q.Z, p).mul_mod(z2z2, p);
    BigUint s2 = Q.Y.mul_mod(P.Z, p).mul_mod(z1z1, p);
    if (u1.cmp(u2) == 0) {
        if (s1.cmp(s2) != 0) return P256Point::infinity();
        return p256_double(P);
    }
    BigUint h = u2.sub_mod(u1, p);
    BigUint r = s2.sub_mod(s1, p);
    BigUint hh = h.mul_mod(h, p);
    BigUint hhh = h.mul_mod(hh, p);
    BigUint v = u1.mul_mod(hh, p);
    BigUint x3 = r.mul_mod(r, p).sub_mod(hhh, p).sub_mod(v.add_mod(v, p), p);
    BigUint y3 = r.mul_mod(v.sub_mod(x3, p), p).sub_mod(s1.mul_mod(hhh, p), p);
    BigUint z3 = P.Z.mul_mod(Q.Z, p).mul_mod(h, p);
    return P256Point{x3, y3, z3};
}

P256Point p256_scalar_mul(const BigUint& k, const P256Point& base) {
    P256Point R = P256Point::infinity();
    P256Point addend = base;
    std::size_t bits = k.bit_length();
    for (std::size_t i = 0; i < bits; ++i) {
        if (k.test_bit(i)) R = p256_add(R, addend);
        if (i + 1 < bits) addend = p256_double(addend);
    }
    return R;
}

std::optional<std::pair<BigUint, BigUint>> p256_to_affine(const P256Point& P) {
    if (P.is_infinity()) return std::nullopt;
    const auto& p = P256Curve::instance().p;
    BigUint z_inv = P.Z.inv_mod_prime(p);
    BigUint z_inv2 = z_inv.mul_mod(z_inv, p);
    BigUint z_inv3 = z_inv2.mul_mod(z_inv, p);
    return std::make_pair(P.X.mul_mod(z_inv2, p), P.Y.mul_mod(z_inv3, p));
}

bool p256_is_on_curve(const BigUint& x, const BigUint& y) {
    const auto& c = P256Curve::instance();
    if (x.cmp(c.p) >= 0 || y.cmp(c.p) >= 0) return false;
    BigUint lhs = y.mul_mod(y, c.p);
    BigUint x2 = x.mul_mod(x, c.p);
    BigUint rhs = x2.mul_mod(x, c.p).add_mod(c.a.mul_mod(x, c.p), c.p).add_mod(c.b, c.p);
    return lhs.cmp(rhs) == 0;
}

// SPKI DER prefix for uncompressed EC P-256 public key (26 bytes + 65 bytes = 91 bytes)
constexpr std::array<std::uint8_t, 26> P256SpkiPrefix = {
    0x30, 0x59, 0x30, 0x13, 0x06, 0x07, 0x2A, 0x86, 0x48, 0xCE, 0x3D, 0x02, 0x01,
    0x06, 0x08, 0x2A, 0x86, 0x48, 0xCE, 0x3D, 0x03, 0x01, 0x07, 0x03, 0x42, 0x00
};

// PKCS#8 v1 DER prefix for EC P-256 private scalar (36 bytes + 32 bytes scalar)
constexpr std::array<std::uint8_t, 36> P256Pkcs8Prefix = {
    0x30, 0x41, 0x02, 0x01, 0x00, 0x30, 0x13, 0x06, 0x07, 0x2A, 0x86, 0x48, 0xCE, 0x3D, 0x02, 0x01,
    0x06, 0x08, 0x2A, 0x86, 0x48, 0xCE, 0x3D, 0x03, 0x01, 0x07, 0x04, 0x27, 0x30, 0x25, 0x02, 0x01,
    0x01, 0x04, 0x20, 0x00 // last byte overwritten: actually 35-byte prefix!
};

std::vector<std::uint8_t> der_encode_int32_bytes(std::span<const std::uint8_t, 32> be32) {
    std::size_t start = 0;
    while (start + 1 < 32 && be32[start] == 0) ++start;
    std::vector<std::uint8_t> out;
    out.push_back(0x02);
    bool need_pad = (be32[start] & 0x80u) != 0;
    out.push_back(static_cast<std::uint8_t>((32 - start) + (need_pad ? 1 : 0)));
    if (need_pad) out.push_back(0x00);
    out.insert(out.end(), be32.begin() + static_cast<std::ptrdiff_t>(start), be32.end());
    return out;
}

std::optional<std::array<std::uint8_t, 64>> der_decode_ecdsa_sig(std::span<const std::uint8_t> der) {
    if (der.size() < 8 || der[0] != 0x30) return std::nullopt;
    std::size_t pos = 1;
    std::size_t seq_len = der[pos++];
    if (seq_len & 0x80u) {
        std::size_t nbytes = seq_len & 0x7Fu;
        if (nbytes == 0 || nbytes > 2 || pos + nbytes > der.size()) return std::nullopt;
        seq_len = 0;
        for (std::size_t i = 0; i < nbytes; ++i) seq_len = (seq_len << 8) | der[pos++];
    }
    if (pos + seq_len != der.size()) return std::nullopt;

    auto read_int32 = [&](std::array<std::uint8_t, 32>& dst) -> bool {
        if (pos + 2 > der.size() || der[pos++] != 0x02) return false;
        std::size_t ilen = der[pos++];
        if (ilen == 0 || ilen > 33 || pos + ilen > der.size()) return false;
        auto slice = der.subspan(pos, ilen);
        pos += ilen;
        if ((slice[0] & 0x80u) != 0) return false;
        if (slice.size() > 1 && slice[0] == 0 && (slice[1] & 0x80u) == 0) return false;
        if (slice.size() == 33) {
            if (slice[0] != 0) return false;
            slice = slice.subspan(1);
        }
        dst.fill(0);
        std::memcpy(dst.data() + (32 - slice.size()), slice.data(), slice.size());
        return true;
    };

    std::array<std::uint8_t, 32> r{}, s{};
    if (!read_int32(r) || !read_int32(s) || pos != der.size()) return std::nullopt;
    std::array<std::uint8_t, 64> out{};
    std::memcpy(out.data(), r.data(), 32);
    std::memcpy(out.data() + 32, s.data(), 32);
    return out;
}

} // namespace

P256KeyPair p256_generate_keypair() {
    const auto& c = P256Curve::instance();
    while (true) {
        std::array<std::uint8_t, 32> raw{};
        fill_random(raw);
        BigUint d = BigUint::from_be_bytes(raw);
        if (d.is_zero() || d.cmp(c.n) >= 0) continue;
        if (auto kp = p256_load_pkcs8(raw)) return *kp;
    }
}

std::optional<std::array<std::uint8_t, 32>> p256_load_private_scalar(std::span<const std::uint8_t> pkcs8_or_pem) {
    std::vector<std::uint8_t> der;
    std::string_view sv(reinterpret_cast<const char*>(pkcs8_or_pem.data()), pkcs8_or_pem.size());
    if (sv.find("-----BEGIN") != std::string_view::npos) {
        std::string b64;
        std::size_t line_start = 0;
        while (line_start < sv.size()) {
            std::size_t nl = sv.find('\n', line_start);
            std::string_view line = (nl == std::string_view::npos) ? sv.substr(line_start) : sv.substr(line_start, nl - line_start);
            if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
            if (!line.empty() && !line.starts_with("-----")) b64.append(line);
            if (nl == std::string_view::npos) break;
            line_start = nl + 1;
        }
        auto dec = base64_decode(b64, false, true);
        if (!dec) return std::nullopt;
        der = std::move(*dec);
    } else {
        der.assign(pkcs8_or_pem.begin(), pkcs8_or_pem.end());
    }

    std::array<std::uint8_t, 32> scalar_bytes{};
    bool found = false;
    if (der.size() == 32) {
        std::memcpy(scalar_bytes.data(), der.data(), 32);
        found = true;
    } else {
        // Scan DER for OCTET STRING of length 32 (0x04 0x20 <32-byte private key>) following version 1 (0x02 0x01 0x01)
        for (std::size_t i = 0; i + 37 <= der.size(); ++i) {
            if (der[i] == 0x02 && der[i + 1] == 0x01 && der[i + 2] == 0x01 &&
                der[i + 3] == 0x04 && der[i + 4] == 0x20) {
                std::memcpy(scalar_bytes.data(), der.data() + i + 5, 32);
                found = true;
                break;
            }
        }
    }
    if (!found) return std::nullopt;

    const auto& c = P256Curve::instance();
    BigUint d = BigUint::from_be_bytes(scalar_bytes);
    if (d.is_zero() || d.cmp(c.n) >= 0) return std::nullopt;

    return scalar_bytes;
}

std::optional<P256KeyPair> p256_load_pkcs8(std::span<const std::uint8_t> pkcs8_or_pem) {
    auto scalar_bytes = p256_load_private_scalar(pkcs8_or_pem);
    if (!scalar_bytes) return std::nullopt;
    const auto& c = P256Curve::instance();
    const auto d = BigUint::from_be_bytes(*scalar_bytes);
    auto pub_pt = p256_scalar_mul(d, P256Point::from_affine(c.gx, c.gy));
    auto aff = p256_to_affine(pub_pt);
    if (!aff) return std::nullopt;

    P256KeyPair kp{};
    kp.private_scalar = *scalar_bytes;
    kp.uncompressed_public[0] = 0x04;
    auto xb = aff->first.to_be_bytes(32);
    auto yb = aff->second.to_be_bytes(32);
    std::memcpy(kp.uncompressed_public.data() + 1, xb.data(), 32);
    std::memcpy(kp.uncompressed_public.data() + 33, yb.data(), 32);
    kp.spki_der = p256_encode_spki(kp.uncompressed_public);

    kp.pkcs8_der.assign(P256Pkcs8Prefix.begin(), P256Pkcs8Prefix.begin() + 35);
    kp.pkcs8_der.insert(kp.pkcs8_der.end(), scalar_bytes->begin(), scalar_bytes->end());
    return kp;
}

std::optional<std::array<std::uint8_t, 65>> p256_parse_spki_public(std::span<const std::uint8_t> spki_der) {
    std::span<const std::uint8_t> pt_bytes;
    if (spki_der.size() == 65 && spki_der[0] == 0x04) {
        pt_bytes = spki_der;
    } else if (spki_der.size() == P256SpkiPrefix.size() + 65 &&
               std::equal(P256SpkiPrefix.begin(), P256SpkiPrefix.end(), spki_der.begin()) &&
               spki_der[P256SpkiPrefix.size()] == 0x04) {
        pt_bytes = spki_der.subspan(P256SpkiPrefix.size(), 65);
    } else {
        return std::nullopt;
    }
    BigUint x = BigUint::from_be_bytes(pt_bytes.subspan(1, 32));
    BigUint y = BigUint::from_be_bytes(pt_bytes.subspan(33, 32));
    if (!p256_is_on_curve(x, y)) return std::nullopt;
    std::array<std::uint8_t, 65> out{};
    std::memcpy(out.data(), pt_bytes.data(), 65);
    return out;
}

std::vector<std::uint8_t> p256_encode_spki(std::span<const std::uint8_t, 65> uncompressed_public) {
    std::vector<std::uint8_t> out(P256SpkiPrefix.begin(), P256SpkiPrefix.end());
    out.insert(out.end(), uncompressed_public.begin(), uncompressed_public.end());
    return out;
}

std::array<std::uint8_t, 64> p256_sign_p1363(
    std::span<const std::uint8_t, 32> private_scalar,
    std::span<const std::uint8_t> message) {
    const auto& c = P256Curve::instance();
    BigUint d = BigUint::from_be_bytes(private_scalar);
    auto h1 = Sha256::hash(message);
    BigUint z = BigUint::from_be_bytes(h1).mod(c.n);

    // RFC 6979 deterministic k generation over HMAC-SHA256
    std::array<std::uint8_t, 32> v{};
    v.fill(0x01);
    std::array<std::uint8_t, 32> k_hmac{};
    k_hmac.fill(0x00);

    auto zb = z.to_be_bytes(32);
    std::array<std::uint8_t, 97> seed_msg{};
    std::memcpy(seed_msg.data(), v.data(), 32);
    seed_msg[32] = 0x00;
    std::memcpy(seed_msg.data() + 33, private_scalar.data(), 32);
    std::memcpy(seed_msg.data() + 65, zb.data(), 32);
    k_hmac = hmac_sha256(k_hmac, seed_msg);
    v = hmac_sha256(k_hmac, v);
    std::memcpy(seed_msg.data(), v.data(), 32);
    seed_msg[32] = 0x01;
    k_hmac = hmac_sha256(k_hmac, seed_msg);
    v = hmac_sha256(k_hmac, v);

    while (true) {
        v = hmac_sha256(k_hmac, v);
        BigUint k = BigUint::from_be_bytes(v);
        if (!k.is_zero() && k.cmp(c.n) < 0) {
            auto R = p256_to_affine(p256_scalar_mul(k, P256Point::from_affine(c.gx, c.gy)));
            if (R) {
                BigUint r = R->first.mod(c.n);
                if (!r.is_zero()) {
                    BigUint k_inv = k.inv_mod_prime(c.n);
                    BigUint s = k_inv.mul_mod(z.add_mod(r.mul_mod(d, c.n), c.n), c.n);
                    if (!s.is_zero()) {
                        // Canonical low-S normalization
                        BigUint half_n = c.n;
                        if (s.add(s).cmp(c.n) > 0) s = c.n.sub(s);
                        std::array<std::uint8_t, 64> sig{};
                        auto rb = r.to_be_bytes(32);
                        auto sb = s.to_be_bytes(32);
                        std::memcpy(sig.data(), rb.data(), 32);
                        std::memcpy(sig.data() + 32, sb.data(), 32);
                        return sig;
                    }
                }
            }
        }
        std::array<std::uint8_t, 33> retry{};
        std::memcpy(retry.data(), v.data(), 32);
        retry[32] = 0x00;
        k_hmac = hmac_sha256(k_hmac, retry);
        v = hmac_sha256(k_hmac, v);
    }
}

std::vector<std::uint8_t> p256_sign_der(
    std::span<const std::uint8_t, 32> private_scalar,
    std::span<const std::uint8_t> message) {
    auto rs = p256_sign_p1363(private_scalar, message);
    auto r_der = der_encode_int32_bytes(std::span<const std::uint8_t, 32>(rs.data(), 32));
    auto s_der = der_encode_int32_bytes(std::span<const std::uint8_t, 32>(rs.data() + 32, 32));
    std::vector<std::uint8_t> out;
    out.push_back(0x30);
    out.push_back(static_cast<std::uint8_t>(r_der.size() + s_der.size()));
    out.insert(out.end(), r_der.begin(), r_der.end());
    out.insert(out.end(), s_der.begin(), s_der.end());
    return out;
}

bool p256_verify_p1363(
    std::span<const std::uint8_t, 65> uncompressed_public,
    std::span<const std::uint8_t> message,
    std::span<const std::uint8_t, 64> sig_r_s) {
    if (uncompressed_public[0] != 0x04) return false;
    const auto& c = P256Curve::instance();
    BigUint qx = BigUint::from_be_bytes(uncompressed_public.subspan(1, 32));
    BigUint qy = BigUint::from_be_bytes(uncompressed_public.subspan(33, 32));
    if (!p256_is_on_curve(qx, qy)) return false;

    BigUint r = BigUint::from_be_bytes(sig_r_s.subspan(0, 32));
    BigUint s = BigUint::from_be_bytes(sig_r_s.subspan(32, 32));
    if (r.is_zero() || r.cmp(c.n) >= 0 || s.is_zero() || s.cmp(c.n) >= 0) return false;

    auto digest = Sha256::hash(message);
    BigUint z = BigUint::from_be_bytes(digest).mod(c.n);
    BigUint w = s.inv_mod_prime(c.n);
    BigUint u1 = z.mul_mod(w, c.n);
    BigUint u2 = r.mul_mod(w, c.n);

    auto G = P256Point::from_affine(c.gx, c.gy);
    auto Q = P256Point::from_affine(qx, qy);
    auto R = p256_add(p256_scalar_mul(u1, G), p256_scalar_mul(u2, Q));
    auto aff = p256_to_affine(R);
    if (!aff) return false;
    return aff->first.mod(c.n).cmp(r) == 0;
}

bool p256_verify_der(
    std::span<const std::uint8_t, 65> uncompressed_public,
    std::span<const std::uint8_t> message,
    std::span<const std::uint8_t> der_sig) {
    auto rs = der_decode_ecdsa_sig(der_sig);
    if (!rs) return false;
    return p256_verify_p1363(uncompressed_public, message, *rs);
}

// ============================================================================
// Ed25519 (RFC 8032)
// ============================================================================
namespace {

struct Ed25519Domain {
    BigUint p, d, l, bx, by;

    static const Ed25519Domain& instance() {
        static const Ed25519Domain dom = [] {
            Ed25519Domain out{};
            out.p = BigUint::from_be_bytes(*from_hex("7fffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffed"));
            out.d = BigUint::from_be_bytes(*from_hex("52036cee2b6ffe738cc740797779e89800700a4d4141d8ab75eb4dca135978a3"));
            out.l = BigUint::from_be_bytes(*from_hex("1000000000000000000000000000000014def9dea2f79cd65812631a5cf5d3ed"));
            out.bx = BigUint::from_be_bytes(*from_hex("216936d3cd6e53fec0a4e231fdd6dc5c692cc7609525a7b2c9562d608f25d51a"));
            out.by = BigUint::from_be_bytes(*from_hex("6666666666666666666666666666666666666666666666666666666666666658"));
            return out;
        }();
        return dom;
    }
};

struct EdPoint {
    BigUint X, Y, Z, T; // Extended homogeneous: x=X/Z, y=Y/Z, x*y=T/Z
};

EdPoint ed_add(const EdPoint& P, const EdPoint& Q) {
    const auto& dom = Ed25519Domain::instance();
    const auto& p = dom.p;
    BigUint A = P.Y.sub_mod(P.X, p).mul_mod(Q.Y.sub_mod(Q.X, p), p);
    BigUint B = P.Y.add_mod(P.X, p).mul_mod(Q.Y.add_mod(Q.X, p), p);
    BigUint two_d = dom.d.add_mod(dom.d, p);
    BigUint C = P.T.mul_mod(two_d, p).mul_mod(Q.T, p);
    BigUint D = P.Z.add_mod(P.Z, p).mul_mod(Q.Z, p);
    BigUint E = B.sub_mod(A, p);
    BigUint F = D.sub_mod(C, p);
    BigUint G = D.add_mod(C, p);
    BigUint H = B.add_mod(A, p);
    return EdPoint{E.mul_mod(F, p), G.mul_mod(H, p), F.mul_mod(G, p), E.mul_mod(H, p)};
}

EdPoint ed_scalar_mul(const BigUint& s, EdPoint base) {
    const auto& p = Ed25519Domain::instance().p;
    EdPoint R{BigUint{}, BigUint::from_u32(1), BigUint::from_u32(1), BigUint{}};
    std::size_t bits = s.bit_length();
    for (std::size_t i = 0; i < bits; ++i) {
        if (s.test_bit(i)) R = ed_add(R, base);
        if (i + 1 < bits) base = ed_add(base, base);
    }
    (void)p;
    return R;
}

BigUint from_le_bytes(std::span<const std::uint8_t> le) {
    std::vector<std::uint8_t> be(le.rbegin(), le.rend());
    return BigUint::from_be_bytes(be);
}

std::array<std::uint8_t, 32> ed_encode_point(const EdPoint& P) {
    const auto& p = Ed25519Domain::instance().p;
    BigUint z_inv = P.Z.inv_mod_prime(p);
    BigUint x = P.X.mul_mod(z_inv, p);
    BigUint y = P.Y.mul_mod(z_inv, p);
    auto y_be = y.to_be_bytes(32);
    std::array<std::uint8_t, 32> out{};
    for (std::size_t i = 0; i < 32; ++i) out[i] = y_be[31 - i];
    if (x.test_bit(0)) out[31] |= 0x80u;
    return out;
}

std::optional<EdPoint> ed_decode_point(std::span<const std::uint8_t, 32> enc) {
    const auto& dom = Ed25519Domain::instance();
    const auto& p = dom.p;
    std::array<std::uint8_t, 32> y_le{};
    std::memcpy(y_le.data(), enc.data(), 32);
    bool x_sign = (y_le[31] & 0x80u) != 0;
    y_le[31] &= 0x7Fu;
    BigUint y = from_le_bytes(y_le);
    if (y.cmp(p) >= 0) return std::nullopt;

    BigUint y2 = y.mul_mod(y, p);
    BigUint u = y2.sub_mod(BigUint::from_u32(1), p);
    BigUint v = dom.d.mul_mod(y2, p).add_mod(BigUint::from_u32(1), p);
    // Candidate root x = u * v^3 * (u * v^7)^((p - 5)/8) mod p
    BigUint v3 = v.mul_mod(v, p).mul_mod(v, p);
    BigUint v7 = v3.mul_mod(v3, p).mul_mod(v, p);
    BigUint exp = p.sub(BigUint::from_u32(5));
    // Divide exp by 8:
    BigUint exp_div8;
    {
        auto eb = exp.to_be_bytes(32);
        std::uint8_t carry = 0;
        for (auto& b : eb) {
            std::uint8_t next = static_cast<std::uint8_t>(b & 0x07u);
            b = static_cast<std::uint8_t>((b >> 3) | (carry << 5));
            carry = next;
        }
        exp_div8 = BigUint::from_be_bytes(eb);
    }
    BigUint x = u.mul_mod(v3, p).mul_mod(u.mul_mod(v7, p).pow_mod(exp_div8, p), p);
    BigUint vx2 = v.mul_mod(x.mul_mod(x, p), p);
    if (vx2.cmp(u) != 0) {
        if (vx2.cmp(p.sub_mod(u, p)) != 0) return std::nullopt;
        // Multiply by sqrt(-1) = 2^((p-1)/4) mod p
        BigUint exp_m1_div4;
        auto eb = p.sub(BigUint::from_u32(1)).to_be_bytes(32);
        std::uint8_t carry = 0;
        for (auto& b : eb) {
            std::uint8_t next = static_cast<std::uint8_t>(b & 0x03u);
            b = static_cast<std::uint8_t>((b >> 2) | (carry << 6));
            carry = next;
        }
        exp_m1_div4 = BigUint::from_be_bytes(eb);
        BigUint sqrt_m1 = BigUint::from_u32(2).pow_mod(exp_m1_div4, p);
        x = x.mul_mod(sqrt_m1, p);
    }
    if (x.is_zero() && x_sign) return std::nullopt;
    if (x.test_bit(0) != x_sign) x = p.sub(x);
    return EdPoint{x, y, BigUint::from_u32(1), x.mul_mod(y, p)};
}

} // namespace

std::array<std::uint8_t, 32> ed25519_public_from_seed(std::span<const std::uint8_t, 32> seed) {
    const auto& dom = Ed25519Domain::instance();
    auto h = Sha512::hash(seed);
    h[0] &= 248u;
    h[31] &= 127u;
    h[31] |= 64u;
    BigUint s = from_le_bytes(std::span<const std::uint8_t>(h.data(), 32));
    EdPoint B{dom.bx, dom.by, BigUint::from_u32(1), dom.bx.mul_mod(dom.by, dom.p)};
    return ed_encode_point(ed_scalar_mul(s, B));
}

std::array<std::uint8_t, 64> ed25519_sign(
    std::span<const std::uint8_t, 32> seed,
    std::span<const std::uint8_t> message) {
    const auto& dom = Ed25519Domain::instance();
    auto h = Sha512::hash(seed);
    h[0] &= 248u;
    h[31] &= 127u;
    h[31] |= 64u;
    BigUint a = from_le_bytes(std::span<const std::uint8_t>(h.data(), 32));
    EdPoint B{dom.bx, dom.by, BigUint::from_u32(1), dom.bx.mul_mod(dom.by, dom.p)};
    auto A_enc = ed_encode_point(ed_scalar_mul(a, B));

    Sha512 rh;
    rh.update(std::span<const std::uint8_t>(h.data() + 32, 32));
    rh.update(message);
    auto r_digest = rh.finalize();
    BigUint r = from_le_bytes(r_digest).mod(dom.l);
    auto R_enc = ed_encode_point(ed_scalar_mul(r, B));

    Sha512 kh;
    kh.update(R_enc);
    kh.update(A_enc);
    kh.update(message);
    BigUint k = from_le_bytes(kh.finalize()).mod(dom.l);
    BigUint S = r.add_mod(k.mul_mod(a, dom.l), dom.l);

    auto s_be = S.to_be_bytes(32);
    std::array<std::uint8_t, 64> sig{};
    std::memcpy(sig.data(), R_enc.data(), 32);
    for (std::size_t i = 0; i < 32; ++i) sig[32 + i] = s_be[31 - i];
    return sig;
}

bool ed25519_verify(
    std::span<const std::uint8_t, 32> public_key,
    std::span<const std::uint8_t> message,
    std::span<const std::uint8_t, 64> signature) {
    const auto& dom = Ed25519Domain::instance();
    BigUint S = from_le_bytes(signature.subspan(32, 32));
    if (S.cmp(dom.l) >= 0) return false;

    auto A = ed_decode_point(public_key);
    auto R = ed_decode_point(std::span<const std::uint8_t, 32>(signature.data(), 32));
    if (!A || !R) return false;

    Sha512 kh;
    kh.update(signature.subspan(0, 32));
    kh.update(public_key);
    kh.update(message);
    BigUint k = from_le_bytes(kh.finalize()).mod(dom.l);

    EdPoint B{dom.bx, dom.by, BigUint::from_u32(1), dom.bx.mul_mod(dom.by, dom.p)};
    auto lhs = ed_encode_point(ed_scalar_mul(S, B));
    auto rhs = ed_encode_point(ed_add(*R, ed_scalar_mul(k, *A)));
    return fixed_time_equals(lhs, rhs);
}

// ============================================================================
// Constant-Time X25519 (RFC 7748, radix-2^51 Montgomery ladder) & P-256 ECDHE
// ============================================================================
namespace {

using Fe25519 = std::array<std::uint64_t, 5>;
constexpr std::uint64_t kMask51 = (1ULL << 51) - 1ULL;

inline void fe_carry(Fe25519& h) noexcept {
    h[1] += h[0] >> 51; h[0] &= kMask51;
    h[2] += h[1] >> 51; h[1] &= kMask51;
    h[3] += h[2] >> 51; h[2] &= kMask51;
    h[4] += h[3] >> 51; h[3] &= kMask51;
    h[0] += (h[4] >> 51) * 19ULL; h[4] &= kMask51;
    h[1] += h[0] >> 51; h[0] &= kMask51;
}

inline void fe_add(Fe25519& out, const Fe25519& a, const Fe25519& b) noexcept {
    for (std::size_t i = 0; i < 5; ++i) out[i] = a[i] + b[i];
    fe_carry(out);
}

inline void fe_sub(Fe25519& out, const Fe25519& a, const Fe25519& b) noexcept {
    // Add 4*p = 4*(2^255 - 19) bias so unsigned subtraction never underflows even for unreduced limbs < 2^52.
    out[0] = (a[0] + ((1ULL << 53) - 76ULL)) - b[0];
    out[1] = (a[1] + ((1ULL << 53) - 4ULL)) - b[1];
    out[2] = (a[2] + ((1ULL << 53) - 4ULL)) - b[2];
    out[3] = (a[3] + ((1ULL << 53) - 4ULL)) - b[3];
    out[4] = (a[4] + ((1ULL << 53) - 4ULL)) - b[4];
    fe_carry(out);
}

inline void fe_mul(Fe25519& out, const Fe25519& a, const Fe25519& b) noexcept {
    using u128 = unsigned __int128;
    const std::uint64_t b1_19 = b[1] * 19ULL;
    const std::uint64_t b2_19 = b[2] * 19ULL;
    const std::uint64_t b3_19 = b[3] * 19ULL;
    const std::uint64_t b4_19 = b[4] * 19ULL;

    u128 t0 = u128{a[0]} * b[0]  + u128{a[1]} * b4_19 + u128{a[2]} * b3_19 + u128{a[3]} * b2_19 + u128{a[4]} * b1_19;
    u128 t1 = u128{a[0]} * b[1]  + u128{a[1]} * b[0]  + u128{a[2]} * b4_19 + u128{a[3]} * b3_19 + u128{a[4]} * b2_19;
    u128 t2 = u128{a[0]} * b[2]  + u128{a[1]} * b[1]  + u128{a[2]} * b[0]  + u128{a[3]} * b4_19 + u128{a[4]} * b3_19;
    u128 t3 = u128{a[0]} * b[3]  + u128{a[1]} * b[2]  + u128{a[2]} * b[1]  + u128{a[3]} * b[0]  + u128{a[4]} * b4_19;
    u128 t4 = u128{a[0]} * b[4]  + u128{a[1]} * b[3]  + u128{a[2]} * b[2]  + u128{a[3]} * b[1]  + u128{a[4]} * b[0];

    t1 += t0 >> 51; out[0] = static_cast<std::uint64_t>(t0) & kMask51;
    t2 += t1 >> 51; out[1] = static_cast<std::uint64_t>(t1) & kMask51;
    t3 += t2 >> 51; out[2] = static_cast<std::uint64_t>(t2) & kMask51;
    t4 += t3 >> 51; out[3] = static_cast<std::uint64_t>(t3) & kMask51;
    out[0] += static_cast<std::uint64_t>(t4 >> 51) * 19ULL;
    out[4] = static_cast<std::uint64_t>(t4) & kMask51;
    out[1] += out[0] >> 51; out[0] &= kMask51;
}

inline void fe_sq(Fe25519& out, const Fe25519& a) noexcept {
    fe_mul(out, a, a);
}

inline void fe_mul_a24(Fe25519& out, const Fe25519& a) noexcept {
    using u128 = unsigned __int128;
    constexpr std::uint64_t kA24 = 121665ULL;
    u128 t0 = u128{a[0]} * kA24;
    u128 t1 = u128{a[1]} * kA24;
    u128 t2 = u128{a[2]} * kA24;
    u128 t3 = u128{a[3]} * kA24;
    u128 t4 = u128{a[4]} * kA24;
    t1 += t0 >> 51; out[0] = static_cast<std::uint64_t>(t0) & kMask51;
    t2 += t1 >> 51; out[1] = static_cast<std::uint64_t>(t1) & kMask51;
    t3 += t2 >> 51; out[2] = static_cast<std::uint64_t>(t2) & kMask51;
    t4 += t3 >> 51; out[3] = static_cast<std::uint64_t>(t3) & kMask51;
    out[0] += static_cast<std::uint64_t>(t4 >> 51) * 19ULL;
    out[4] = static_cast<std::uint64_t>(t4) & kMask51;
    out[1] += out[0] >> 51; out[0] &= kMask51;
}

inline void fe_cswap(Fe25519& a, Fe25519& b, std::uint64_t swap) noexcept {
    const std::uint64_t mask = 0ULL - (swap & 1ULL);
    for (std::size_t i = 0; i < 5; ++i) {
        const std::uint64_t t = mask & (a[i] ^ b[i]);
        a[i] ^= t;
        b[i] ^= t;
    }
}

inline void fe_invert(Fe25519& out, const Fe25519& z) noexcept {
    Fe25519 z2{}, z9{}, z11{}, t0{}, t1{}, t2{}, t3{};
    fe_sq(z2, z);                  // 2
    fe_sq(t0, z2);                 // 4
    fe_sq(t0, t0);                 // 8
    fe_mul(z9, t0, z);             // 9
    fe_mul(z11, z9, z2);           // 11
    fe_sq(t0, z11);                // 22
    fe_mul(t0, t0, z9);            // 2^5 - 1

    fe_sq(t1, t0); for (int i = 1; i < 5; ++i) fe_sq(t1, t1);
    fe_mul(t1, t1, t0);            // 2^10 - 1

    fe_sq(t2, t1); for (int i = 1; i < 10; ++i) fe_sq(t2, t2);
    fe_mul(t2, t2, t1);            // 2^20 - 1

    fe_sq(t3, t2); for (int i = 1; i < 20; ++i) fe_sq(t3, t3);
    fe_mul(t2, t3, t2);            // 2^40 - 1

    fe_sq(t2, t2); for (int i = 1; i < 10; ++i) fe_sq(t2, t2);
    fe_mul(t1, t2, t1);            // 2^50 - 1

    fe_sq(t2, t1); for (int i = 1; i < 50; ++i) fe_sq(t2, t2);
    fe_mul(t2, t2, t1);            // 2^100 - 1

    fe_sq(t3, t2); for (int i = 1; i < 100; ++i) fe_sq(t3, t3);
    fe_mul(t2, t3, t2);            // 2^200 - 1

    fe_sq(t2, t2); for (int i = 1; i < 50; ++i) fe_sq(t2, t2);
    fe_mul(t2, t2, t1);            // 2^250 - 1

    fe_sq(t2, t2); for (int i = 1; i < 5; ++i) fe_sq(t2, t2);
    fe_mul(out, t2, z11);          // 2^255 - 21 = p - 2
}

inline Fe25519 fe_from_bytes(std::span<const std::uint8_t, 32> in) noexcept {
    const std::uint64_t w0 = read_u64_le(in.data() + 0);
    const std::uint64_t w1 = read_u64_le(in.data() + 8);
    const std::uint64_t w2 = read_u64_le(in.data() + 16);
    const std::uint64_t w3 = read_u64_le(in.data() + 24) & ((1ULL << 63) - 1ULL); // RFC 7748 §5: clear MSB
    return Fe25519{
        w0 & kMask51,
        ((w0 >> 51) | (w1 << 13)) & kMask51,
        ((w1 >> 38) | (w2 << 26)) & kMask51,
        ((w2 >> 25) | (w3 << 39)) & kMask51,
        (w3 >> 12) & kMask51,
    };
}

inline std::array<std::uint8_t, 32> fe_to_bytes(Fe25519 h) noexcept {
    fe_carry(h);
    fe_carry(h);
    // Constant-time canonical reduction mod (2^255 - 19): test if h + 19 >= 2^255.
    Fe25519 t{};
    t[0] = h[0] + 19ULL;
    t[1] = h[1] + (t[0] >> 51); t[0] &= kMask51;
    t[2] = h[2] + (t[1] >> 51); t[1] &= kMask51;
    t[3] = h[3] + (t[2] >> 51); t[2] &= kMask51;
    t[4] = h[4] + (t[3] >> 51); t[3] &= kMask51;
    const std::uint64_t mask = 0ULL - (t[4] >> 51);
    t[4] &= kMask51;
    for (std::size_t i = 0; i < 5; ++i) {
        h[i] = (h[i] & ~mask) | (t[i] & mask);
    }
    const std::uint64_t w0 = h[0] | (h[1] << 51);
    const std::uint64_t w1 = (h[1] >> 13) | (h[2] << 38);
    const std::uint64_t w2 = (h[2] >> 26) | (h[3] << 25);
    const std::uint64_t w3 = (h[3] >> 39) | (h[4] << 12);
    std::array<std::uint8_t, 32> out{};
    write_u64_le(out.data() + 0, w0);
    write_u64_le(out.data() + 8, w1);
    write_u64_le(out.data() + 16, w2);
    write_u64_le(out.data() + 24, w3);
    return out;
}

std::array<std::uint8_t, 32> x25519_scalarmult(
    std::span<const std::uint8_t, 32> scalar_in,
    std::span<const std::uint8_t, 32> u_in) noexcept {
    std::array<std::uint8_t, 32> k{};
    std::memcpy(k.data(), scalar_in.data(), 32);
    k[0] &= 248u;
    k[31] &= 127u;
    k[31] |= 64u;

    const Fe25519 x1 = fe_from_bytes(u_in);
    Fe25519 x2{1, 0, 0, 0, 0};
    Fe25519 z2{0, 0, 0, 0, 0};
    Fe25519 x3 = x1;
    Fe25519 z3{1, 0, 0, 0, 0};

    std::uint64_t swap = 0;
    Fe25519 a{}, aa{}, b{}, bb{}, e{}, c{}, d{}, da{}, cb{}, t0{}, t1{};
    for (int t = 254; t >= 0; --t) {
        const std::uint64_t kt = (k[static_cast<std::size_t>(t >> 3)] >> (t & 7)) & 1u;
        swap ^= kt;
        fe_cswap(x2, x3, swap);
        fe_cswap(z2, z3, swap);
        swap = kt;

        fe_add(a, x2, z2);
        fe_sq(aa, a);
        fe_sub(b, x2, z2);
        fe_sq(bb, b);
        fe_sub(e, aa, bb);
        fe_add(c, x3, z3);
        fe_sub(d, x3, z3);
        fe_mul(da, d, a);
        fe_mul(cb, c, b);
        fe_add(t0, da, cb);
        fe_sq(x3, t0);
        fe_sub(t1, da, cb);
        fe_sq(t1, t1);
        fe_mul(z3, x1, t1);
        fe_mul(x2, aa, bb);
        fe_mul_a24(t0, e);
        fe_add(t0, aa, t0);
        fe_mul(z2, e, t0);
    }
    fe_cswap(x2, x3, swap);
    fe_cswap(z2, z3, swap);

    Fe25519 z2_inv{}, res{};
    fe_invert(z2_inv, z2);
    fe_mul(res, x2, z2_inv);
    return fe_to_bytes(res);
}

// Minimal ASN.1 DER encoder helpers for RFC 5280 self-signed X.509 v3 certificate generation
void der_append_len(std::vector<std::uint8_t>& out, std::size_t len) {
    if (len < 128) {
        out.push_back(static_cast<std::uint8_t>(len));
    } else if (len <= 0xFFu) {
        out.push_back(0x81u);
        out.push_back(static_cast<std::uint8_t>(len));
    } else {
        out.push_back(0x82u);
        out.push_back(static_cast<std::uint8_t>(len >> 8));
        out.push_back(static_cast<std::uint8_t>(len & 0xFFu));
    }
}

std::vector<std::uint8_t> der_wrap(std::uint8_t tag, std::span<const std::uint8_t> content) {
    std::vector<std::uint8_t> out;
    out.reserve(4 + content.size());
    out.push_back(tag);
    der_append_len(out, content.size());
    out.insert(out.end(), content.begin(), content.end());
    return out;
}

std::vector<std::uint8_t> der_concat(std::initializer_list<std::span<const std::uint8_t>> parts) {
    std::vector<std::uint8_t> out;
    for (auto p : parts) out.insert(out.end(), p.begin(), p.end());
    return out;
}

} // namespace

std::array<std::uint8_t, 32> x25519_public_from_private(std::span<const std::uint8_t, 32> private_key) noexcept {
    static constexpr std::array<std::uint8_t, 32> kBasepoint{9};
    return x25519_scalarmult(private_key, kBasepoint);
}

std::optional<std::array<std::uint8_t, 32>> x25519_shared_secret(
    std::span<const std::uint8_t, 32> private_key,
    std::span<const std::uint8_t, 32> peer_public) noexcept {
    auto shared = x25519_scalarmult(private_key, peer_public);
    // RFC 7748 §6.1: Reject all-zero output (low-order peer public key) in constant time.
    volatile std::uint8_t acc = 0;
    for (std::uint8_t b : shared) acc = static_cast<std::uint8_t>(acc | b);
    if (acc == 0) return std::nullopt;
    return shared;
}

std::optional<std::array<std::uint8_t, 32>> p256_ecdhe_shared_secret(
    std::span<const std::uint8_t, 32> private_scalar,
    std::span<const std::uint8_t, 65> peer_uncompressed_public) {
    if (peer_uncompressed_public[0] != 0x04) return std::nullopt;
    const auto& c = P256Curve::instance();
    const BigUint d = BigUint::from_be_bytes(private_scalar);
    if (d.is_zero() || d.cmp(c.n) >= 0) return std::nullopt;
    const BigUint px = BigUint::from_be_bytes(peer_uncompressed_public.subspan(1, 32));
    const BigUint py = BigUint::from_be_bytes(peer_uncompressed_public.subspan(33, 32));
    if (px.cmp(c.p) >= 0 || py.cmp(c.p) >= 0 || !p256_is_on_curve(px, py)) return std::nullopt;
    auto shared_pt = p256_scalar_mul(d, P256Point::from_affine(px, py));
    auto aff = p256_to_affine(shared_pt);
    if (!aff) return std::nullopt;
    auto x_be = aff->first.to_be_bytes(32);
    std::array<std::uint8_t, 32> out{};
    std::memcpy(out.data(), x_be.data(), 32);
    return out;
}

std::optional<std::vector<std::vector<std::uint8_t>>> load_pem_certificates(std::string_view pem) {
    constexpr std::string_view kBegin = "-----BEGIN CERTIFICATE-----";
    constexpr std::string_view kEnd = "-----END CERTIFICATE-----";
    std::vector<std::vector<std::uint8_t>> chain;
    std::size_t pos = 0;
    while (true) {
        const auto start = pem.find(kBegin, pos);
        if (start == std::string_view::npos) break;
        const auto body_start = start + kBegin.size();
        const auto stop = pem.find(kEnd, body_start);
        if (stop == std::string_view::npos) return std::nullopt;
        std::string b64;
        b64.reserve(stop - body_start);
        for (char ch : pem.substr(body_start, stop - body_start)) {
            if (ch != '\r' && ch != '\n' && ch != ' ' && ch != '\t') b64.push_back(ch);
        }
        auto der = base64_decode(b64, false, true);
        if (!der || der->size() < 16 || (*der)[0] != 0x30) return std::nullopt;
        chain.push_back(std::move(*der));
        pos = stop + kEnd.size();
        if (chain.size() > 8) return std::nullopt;
    }
    if (chain.empty()) return std::nullopt;
    return chain;
}

std::optional<std::array<std::uint8_t, 32>> load_tls_private_key(
    std::span<const std::uint8_t> pem_or_der,
    TlsKeyType& out_type) {
    std::vector<std::uint8_t> der;
    std::string_view sv(reinterpret_cast<const char*>(pem_or_der.data()), pem_or_der.size());
    if (sv.find("-----BEGIN") != std::string_view::npos) {
        std::string b64;
        std::size_t line_start = 0;
        while (line_start < sv.size()) {
            std::size_t nl = sv.find('\n', line_start);
            std::string_view line = (nl == std::string_view::npos) ? sv.substr(line_start) : sv.substr(line_start, nl - line_start);
            if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
            if (!line.empty() && !line.starts_with("-----")) b64.append(line);
            if (nl == std::string_view::npos) break;
            line_start = nl + 1;
        }
        auto dec = base64_decode(b64, false, true);
        if (!dec) return std::nullopt;
        der = std::move(*dec);
    } else {
        der.assign(pem_or_der.begin(), pem_or_der.end());
    }

    // Check Ed25519 PKCS#8 (RFC 8410): OID 1.3.101.112 (06 03 2B 65 70) + OCTET STRING(04 22 04 20 <seed>)
    static constexpr std::array<std::uint8_t, 5> kEd25519Oid{0x06, 0x03, 0x2B, 0x65, 0x70};
    for (std::size_t i = 0; i + kEd25519Oid.size() + 36 <= der.size(); ++i) {
        if (std::memcmp(der.data() + i, kEd25519Oid.data(), kEd25519Oid.size()) == 0) {
            for (std::size_t j = i + kEd25519Oid.size(); j + 36 <= der.size(); ++j) {
                if (der[j] == 0x04 && der[j + 1] == 0x22 && der[j + 2] == 0x04 && der[j + 3] == 0x20) {
                    std::array<std::uint8_t, 32> seed{};
                    std::memcpy(seed.data(), der.data() + j + 4, 32);
                    out_type = TlsKeyType::Ed25519;
                    return seed;
                }
            }
        }
    }

    // Fallback to P-256 PKCS#8 / SEC1 private scalar
    if (auto scalar = p256_load_private_scalar(pem_or_der)) {
        out_type = TlsKeyType::P256;
        return scalar;
    }
    return std::nullopt;
}

std::optional<TlsIdentity> load_tls_identity_pem(
    std::string_view cert_pem,
    std::span<const std::uint8_t> key_pem_or_der) {
    auto certs = load_pem_certificates(cert_pem);
    if (!certs) return std::nullopt;
    TlsKeyType kt = TlsKeyType::P256;
    auto key = load_tls_private_key(key_pem_or_der, kt);
    if (!key) return std::nullopt;
    TlsIdentity id{};
    id.key_type = kt;
    id.private_key = *key;
    id.cert_chain_der = std::move(*certs);
    return id;
}

std::string encode_der_cert_to_pem(std::span<const std::uint8_t> der) {
    const std::string b64 = base64_encode(der);
    std::string out = "-----BEGIN CERTIFICATE-----\n";
    for (std::size_t i = 0; i < b64.size(); i += 64) {
        out.append(b64.data() + i, std::min<std::size_t>(64, b64.size() - i));
        out.push_back('\n');
    }
    out += "-----END CERTIFICATE-----\n";
    return out;
}

TlsIdentity generate_self_signed_p256_identity(
    std::string_view common_name,
    std::span<const std::string_view> dns_sans,
    std::span<const std::array<std::uint8_t, 4>> ipv4_sans) {
    auto kp = p256_generate_keypair();

    // Version: [0] EXPLICIT INTEGER 2 (X.509 v3)
    const std::array<std::uint8_t, 3> v3_int{0x02, 0x01, 0x02};
    const auto version = der_wrap(0xA0u, v3_int);

    // Positive 16-byte random SerialNumber
    std::array<std::uint8_t, 16> serial_bytes{};
    fill_random(serial_bytes);
    serial_bytes[0] = static_cast<std::uint8_t>((serial_bytes[0] & 0x7Fu) | 0x40u);
    const auto serial = der_wrap(0x02u, serial_bytes);

    // SignatureAlgorithm: SEQUENCE { OID 1.2.840.10045.4.3.2 (ecdsa-with-SHA256) }
    static constexpr std::array<std::uint8_t, 10> kEcdsaSha256Oid{0x06, 0x08, 0x2A, 0x86, 0x48, 0xCE, 0x3D, 0x04, 0x03, 0x02};
    const auto sig_alg = der_wrap(0x30u, kEcdsaSha256Oid);

    // Name: SEQUENCE { SET { SEQUENCE { OID 2.5.4.3 (CN), UTF8String common_name } } }
    static constexpr std::array<std::uint8_t, 5> kCnOid{0x06, 0x03, 0x55, 0x04, 0x03};
    const std::string_view cn = common_name.empty() ? std::string_view("localhost") : common_name;
    const auto cn_str = der_wrap(0x0Cu, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(cn.data()), cn.size()));
    const auto atv = der_wrap(0x30u, der_concat({kCnOid, cn_str}));
    const auto rdn = der_wrap(0x31u, atv);
    const auto name = der_wrap(0x30u, rdn);

    // Validity: 2025-01-01 .. 2039-12-31 (UTCTime)
    constexpr std::string_view kNotBefore = "250101000000Z";
    constexpr std::string_view kNotAfter = "391231235959Z";
    const auto nb = der_wrap(0x17u, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(kNotBefore.data()), kNotBefore.size()));
    const auto na = der_wrap(0x17u, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(kNotAfter.data()), kNotAfter.size()));
    const auto validity = der_wrap(0x30u, der_concat({nb, na}));

    // Extensions [3]: BasicConstraints (CA:TRUE, critical), KeyUsage (digitalSignature|keyCertSign, critical),
    // ExtKeyUsage (serverAuth), SubjectAlternativeName (DNS + IPv4).
    static constexpr std::array<std::uint8_t, 3> kBoolTrue{0x01, 0x01, 0xFF};
    static constexpr std::array<std::uint8_t, 5> kBcOid{0x06, 0x03, 0x55, 0x1D, 0x13};
    const auto bc_val = der_wrap(0x04u, der_wrap(0x30u, kBoolTrue));
    const auto ext_bc = der_wrap(0x30u, der_concat({kBcOid, kBoolTrue, bc_val}));

    static constexpr std::array<std::uint8_t, 5> kKuOid{0x06, 0x03, 0x55, 0x1D, 0x0F};
    static constexpr std::array<std::uint8_t, 4> kKuBits{0x03, 0x02, 0x02, 0x84}; // digitalSignature(0) + keyCertSign(5)
    const auto ku_val = der_wrap(0x04u, kKuBits);
    const auto ext_ku = der_wrap(0x30u, der_concat({kKuOid, kBoolTrue, ku_val}));

    static constexpr std::array<std::uint8_t, 5> kEkuOid{0x06, 0x03, 0x55, 0x1D, 0x25};
    static constexpr std::array<std::uint8_t, 10> kServerAuthOid{0x06, 0x08, 0x2B, 0x06, 0x01, 0x05, 0x05, 0x07, 0x03, 0x01};
    const auto eku_val = der_wrap(0x04u, der_wrap(0x30u, kServerAuthOid));
    const auto ext_eku = der_wrap(0x30u, der_concat({kEkuOid, eku_val}));

    static constexpr std::array<std::uint8_t, 5> kSanOid{0x06, 0x03, 0x55, 0x1D, 0x11};
    std::vector<std::uint8_t> san_entries;
    if (dns_sans.empty() && ipv4_sans.empty()) {
        const std::string_view def_dns = "localhost";
        const auto d = der_wrap(0x82u, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(def_dns.data()), def_dns.size()));
        san_entries.insert(san_entries.end(), d.begin(), d.end());
        static constexpr std::array<std::uint8_t, 4> kLoopback4{127, 0, 0, 1};
        const auto ip = der_wrap(0x87u, kLoopback4);
        san_entries.insert(san_entries.end(), ip.begin(), ip.end());
    } else {
        for (std::string_view dns : dns_sans) {
            const auto d = der_wrap(0x82u, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(dns.data()), dns.size()));
            san_entries.insert(san_entries.end(), d.begin(), d.end());
        }
        for (const auto& ip4 : ipv4_sans) {
            const auto ip = der_wrap(0x87u, ip4);
            san_entries.insert(san_entries.end(), ip.begin(), ip.end());
        }
    }
    const auto san_val = der_wrap(0x04u, der_wrap(0x30u, san_entries));
    const auto ext_san = der_wrap(0x30u, der_concat({kSanOid, san_val}));
    const auto extensions = der_wrap(0xA3u, der_wrap(0x30u, der_concat({ext_bc, ext_ku, ext_eku, ext_san})));

    const auto tbs = der_wrap(0x30u, der_concat({version, serial, sig_alg, name, validity, name, kp.spki_der, extensions}));
    const auto sig_der = p256_sign_der(kp.private_scalar, tbs);
    std::vector<std::uint8_t> sig_bits;
    sig_bits.reserve(1 + sig_der.size());
    sig_bits.push_back(0x00u); // 0 unused bits
    sig_bits.insert(sig_bits.end(), sig_der.begin(), sig_der.end());
    const auto sig_bitstring = der_wrap(0x03u, sig_bits);
    auto cert_der = der_wrap(0x30u, der_concat({tbs, sig_alg, sig_bitstring}));

    TlsIdentity id{};
    id.key_type = TlsKeyType::P256;
    id.private_key = kp.private_scalar;
    id.cert_chain_der.push_back(std::move(cert_der));
    return id;
}

bool rsa_pkcs1_sha256_verify(
    std::span<const std::uint8_t> modulus_be,
    std::span<const std::uint8_t> exponent_be,
    std::span<const std::uint8_t> message,
    std::span<const std::uint8_t> signature) {
    while (!modulus_be.empty() && modulus_be[0] == 0) modulus_be = modulus_be.subspan(1);
    if (modulus_be.size() < 256 || modulus_be.size() > 512 || signature.size() != modulus_be.size()) {
        return false;
    }
    BigUint n = BigUint::from_be_bytes(modulus_be);
    BigUint e = BigUint::from_be_bytes(exponent_be);
    BigUint s = BigUint::from_be_bytes(signature);
    if (n.is_zero() || !n.test_bit(0) || e.cmp(BigUint::from_u32(3)) < 0 || s.cmp(n) >= 0) return false;

    BigUint m = s.pow_mod(e, n);
    auto em = m.to_be_bytes(modulus_be.size());

    // DigestInfo prefix for SHA-256 (19 bytes) + 32-byte digest = 51 bytes
    static constexpr std::array<std::uint8_t, 19> Sha256DigestInfo = {
        0x30, 0x31, 0x30, 0x0d, 0x06, 0x09, 0x60, 0x86, 0x48, 0x01,
        0x65, 0x03, 0x04, 0x02, 0x01, 0x05, 0x00, 0x04, 0x20
    };
    const std::size_t t_len = Sha256DigestInfo.size() + 32;
    if (em.size() < t_len + 11) return false;

    std::vector<std::uint8_t> expected(em.size(), 0xFFu);
    expected[0] = 0x00;
    expected[1] = 0x01;
    expected[em.size() - t_len - 1] = 0x00;
    std::memcpy(expected.data() + (em.size() - t_len), Sha256DigestInfo.data(), Sha256DigestInfo.size());
    auto digest = Sha256::hash(message);
    std::memcpy(expected.data() + (em.size() - 32), digest.data(), 32);
    return fixed_time_equals(em, expected);
}

// ============================================================================
// TOTP (RFC 6238) & Base32
// ============================================================================
std::string base32_encode(std::span<const std::uint8_t> bytes) {
    static constexpr char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ234567";
    std::string out;
    std::uint32_t buf = 0;
    int bits = 0;
    for (std::uint8_t b : bytes) {
        buf = (buf << 8) | b;
        bits += 8;
        while (bits >= 5) {
            bits -= 5;
            out.push_back(alphabet[(buf >> bits) & 0x1Fu]);
        }
    }
    if (bits > 0) {
        out.push_back(alphabet[(buf << (5 - bits)) & 0x1Fu]);
    }
    return out;
}

std::optional<std::vector<std::uint8_t>> base32_decode(std::string_view text) {
    std::vector<std::uint8_t> out;
    std::uint32_t buf = 0;
    int bits = 0;
    for (char c : text) {
        if (c == '=' || c == ' ' || c == '-') continue;
        int v = -1;
        if (c >= 'A' && c <= 'Z') v = c - 'A';
        else if (c >= 'a' && c <= 'z') v = c - 'a';
        else if (c >= '2' && c <= '7') v = c - '2' + 26;
        if (v < 0) return std::nullopt;
        buf = (buf << 5) | static_cast<std::uint32_t>(v);
        bits += 5;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<std::uint8_t>((buf >> bits) & 0xFFu));
        }
    }
    return out;
}

std::uint32_t totp_compute(std::span<const std::uint8_t> secret, std::int64_t unix_seconds, int digits, int step_seconds) {
    std::uint64_t counter = static_cast<std::uint64_t>(unix_seconds / step_seconds);
    std::array<std::uint8_t, 8> msg{};
    write_u64_be(msg.data(), counter);
    auto mac = hmac_sha1(secret, msg);
    std::size_t offset = mac[19] & 0x0Fu;
    std::uint32_t bin_code = ((static_cast<std::uint32_t>(mac[offset] & 0x7Fu) << 24) |
                              (static_cast<std::uint32_t>(mac[offset + 1]) << 16) |
                              (static_cast<std::uint32_t>(mac[offset + 2]) << 8) |
                              static_cast<std::uint32_t>(mac[offset + 3]));
    std::uint32_t mod = 1;
    for (int i = 0; i < digits; ++i) mod *= 10u;
    return bin_code % mod;
}

bool totp_verify(std::span<const std::uint8_t> secret, std::string_view code, std::int64_t unix_seconds, int window_steps) {
    if (code.size() != 6) return false;
    std::uint32_t user_code = 0;
    for (char c : code) {
        if (c < '0' || c > '9') return false;
        user_code = user_code * 10u + static_cast<std::uint32_t>(c - '0');
    }
    for (int step = -window_steps; step <= window_steps; ++step) {
        if (totp_compute(secret, unix_seconds + static_cast<std::int64_t>(step) * 30LL) == user_code) {
            return true;
        }
    }
    return false;
}

// ============================================================================
// Minimal Strict CBOR & COSE WebAuthn Verifier
// ============================================================================
namespace {

struct CborItem {
    enum class Kind : std::uint8_t { Int, Bytes, Text, Array, Map, Bool, Null };
    Kind kind = Kind::Null;
    std::int64_t int_val = 0;
    std::vector<std::uint8_t> bytes_val;
    std::string text_val;
    std::vector<CborItem> array_val;
    std::vector<std::pair<CborItem, CborItem>> map_val;

    const CborItem* find_int_key(std::int64_t k) const noexcept {
        if (kind != Kind::Map) return nullptr;
        for (const auto& [mk, mv] : map_val) {
            if (mk.kind == Kind::Int && mk.int_val == k) return &mv;
        }
        return nullptr;
    }
    const CborItem* find_text_key(std::string_view k) const noexcept {
        if (kind != Kind::Map) return nullptr;
        for (const auto& [mk, mv] : map_val) {
            if (mk.kind == Kind::Text && mk.text_val == k) return &mv;
        }
        return nullptr;
    }
};

std::optional<CborItem> decode_cbor_item(std::span<const std::uint8_t>& rem, int depth = 0) {
    if (depth > 16 || rem.empty()) return std::nullopt;
    std::uint8_t ib = rem[0];
    rem = rem.subspan(1);
    std::uint8_t major = ib >> 5;
    std::uint8_t ai = ib & 0x1Fu;

    auto read_arg = [&]() -> std::optional<std::uint64_t> {
        if (ai < 24) return ai;
        if (ai == 24) { if (rem.size() < 1) return std::nullopt; auto v = rem[0]; rem = rem.subspan(1); return v; }
        if (ai == 25) { if (rem.size() < 2) return std::nullopt; auto v = read_u16_be(rem.data()); rem = rem.subspan(2); return v; }
        if (ai == 26) { if (rem.size() < 4) return std::nullopt; auto v = read_u32_be(rem.data()); rem = rem.subspan(4); return v; }
        if (ai == 27) { if (rem.size() < 8) return std::nullopt; auto v = read_u64_be(rem.data()); rem = rem.subspan(8); return v; }
        return std::nullopt;
    };

    auto arg = read_arg();
    if (!arg) return std::nullopt;

    CborItem item{};
    switch (major) {
        case 0:
            if (*arg > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) return std::nullopt;
            item.kind = CborItem::Kind::Int;
            item.int_val = static_cast<std::int64_t>(*arg);
            return item;
        case 1:
            if (*arg > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) return std::nullopt;
            item.kind = CborItem::Kind::Int;
            item.int_val = -1 - static_cast<std::int64_t>(*arg);
            return item;
        case 2:
            if (*arg > rem.size()) return std::nullopt;
            item.kind = CborItem::Kind::Bytes;
            item.bytes_val.assign(rem.begin(), rem.begin() + static_cast<std::ptrdiff_t>(*arg));
            rem = rem.subspan(*arg);
            return item;
        case 3: {
            if (*arg > rem.size()) return std::nullopt;
            auto slice = rem.first(*arg);
            if (!is_valid_utf8(slice)) return std::nullopt;
            item.kind = CborItem::Kind::Text;
            item.text_val.assign(reinterpret_cast<const char*>(slice.data()), slice.size());
            rem = rem.subspan(*arg);
            return item;
        }
        case 4:
            if (*arg > 1024) return std::nullopt;
            item.kind = CborItem::Kind::Array;
            item.array_val.reserve(*arg);
            for (std::uint64_t i = 0; i < *arg; ++i) {
                auto elem = decode_cbor_item(rem, depth + 1);
                if (!elem) return std::nullopt;
                item.array_val.push_back(std::move(*elem));
            }
            return item;
        case 5:
            if (*arg > 1024) return std::nullopt;
            item.kind = CborItem::Kind::Map;
            item.map_val.reserve(*arg);
            for (std::uint64_t i = 0; i < *arg; ++i) {
                auto k = decode_cbor_item(rem, depth + 1);
                auto v = decode_cbor_item(rem, depth + 1);
                if (!k || !v) return std::nullopt;
                item.map_val.emplace_back(std::move(*k), std::move(*v));
            }
            return item;
        case 7:
            if (ai == 20 || ai == 21) {
                item.kind = CborItem::Kind::Bool;
                item.int_val = (ai == 21) ? 1 : 0;
                return item;
            }
            if (ai == 22) {
                item.kind = CborItem::Kind::Null;
                return item;
            }
            return std::nullopt;
        default:
            return std::nullopt;
    }
}

bool verify_client_data_json(
    std::span<const std::uint8_t> client_data_json,
    std::string_view expected_type,
    std::string_view expected_origin,
    std::span<const std::uint8_t> expected_challenge) {
    auto doc = json::parse(client_data_json, json::ParseOptions{.max_depth = 8, .reject_duplicate_keys = false});
    if (!doc || !doc->is_object()) return false;
    const auto* t = doc->find("type");
    const auto* c = doc->find("challenge");
    const auto* o = doc->find("origin");
    if (!t || !t->is_string() || t->as_str() != expected_type) return false;
    if (!o || !o->is_string() || o->as_str() != expected_origin) return false;
    if (!c || !c->is_string()) return false;
    auto chall = base64url_decode(c->as_str());
    if (!chall || !fixed_time_equals(*chall, expected_challenge)) return false;
    if (const auto* cross = doc->find("crossOrigin"); cross && cross->is_bool() && cross->as_bool()) return false;
    return true;
}

bool verify_cose_signature(
    std::span<const std::uint8_t> cose_key_bytes,
    std::span<const std::uint8_t> signed_data,
    std::span<const std::uint8_t> sig) {
    std::span<const std::uint8_t> rem = cose_key_bytes;
    auto key_map = decode_cbor_item(rem);
    if (!key_map || !rem.empty() || key_map->kind != CborItem::Kind::Map) return false;
    const auto* kty = key_map->find_int_key(1);
    const auto* alg = key_map->find_int_key(3);
    if (!kty || !alg || kty->kind != CborItem::Kind::Int || alg->kind != CborItem::Kind::Int) return false;

    if (kty->int_val == 2 && alg->int_val == -7) {
        // EC2 ES256 (P-256)
        const auto* crv = key_map->find_int_key(-1);
        const auto* x = key_map->find_int_key(-2);
        const auto* y = key_map->find_int_key(-3);
        if (!crv || crv->int_val != 1 || !x || !y ||
            x->bytes_val.size() != 32 || y->bytes_val.size() != 32) return false;
        std::array<std::uint8_t, 65> pub{};
        pub[0] = 0x04;
        std::memcpy(pub.data() + 1, x->bytes_val.data(), 32);
        std::memcpy(pub.data() + 33, y->bytes_val.data(), 32);
        return p256_verify_der(pub, signed_data, sig);
    }
    if (kty->int_val == 1 && alg->int_val == -8) {
        // OKP EdDSA (Ed25519)
        const auto* crv = key_map->find_int_key(-1);
        const auto* x = key_map->find_int_key(-2);
        if (!crv || crv->int_val != 6 || !x || x->bytes_val.size() != 32 || sig.size() != 64) return false;
        return ed25519_verify(
            std::span<const std::uint8_t, 32>(x->bytes_val.data(), 32),
            signed_data,
            std::span<const std::uint8_t, 64>(sig.data(), 64));
    }
    if (kty->int_val == 3 && alg->int_val == -257) {
        // RSA RS256
        const auto* n = key_map->find_int_key(-1);
        const auto* e = key_map->find_int_key(-2);
        if (!n || !e || n->bytes_val.empty() || e->bytes_val.empty()) return false;
        return rsa_pkcs1_sha256_verify(n->bytes_val, e->bytes_val, signed_data, sig);
    }
    return false;
}

} // namespace

std::optional<WebAuthnAttestationResult> verify_webauthn_registration(
    std::string_view expected_rp_id,
    std::string_view expected_origin,
    std::span<const std::uint8_t> expected_challenge,
    std::span<const std::uint8_t> raw_id,
    std::span<const std::uint8_t> client_data_json,
    std::span<const std::uint8_t> attestation_object_cbor,
    bool require_user_verification) {
    if (!verify_client_data_json(client_data_json, "webauthn.create", expected_origin, expected_challenge)) {
        return std::nullopt;
    }
    std::span<const std::uint8_t> rem = attestation_object_cbor;
    auto att_obj = decode_cbor_item(rem);
    if (!att_obj || !rem.empty() || att_obj->kind != CborItem::Kind::Map) return std::nullopt;

    const auto* auth_data_item = att_obj->find_text_key("authData");
    if (!auth_data_item || auth_data_item->kind != CborItem::Kind::Bytes) return std::nullopt;
    std::span<const std::uint8_t> ad = auth_data_item->bytes_val;
    if (ad.size() < 55) return std::nullopt;

    auto rp_hash = Sha256::hash(expected_rp_id);
    if (!fixed_time_equals(ad.first(32), rp_hash)) return std::nullopt;

    std::uint8_t flags = ad[32];
    bool up = (flags & 0x01u) != 0;
    bool uv = (flags & 0x04u) != 0;
    bool be = (flags & 0x08u) != 0;
    bool bs = (flags & 0x10u) != 0;
    bool at = (flags & 0x40u) != 0;
    if (!up || (require_user_verification && !uv) || !at || (bs && !be)) return std::nullopt;

    std::uint32_t sign_count = read_u32_be(ad.data() + 33);
    Uuid aaguid{};
    std::memcpy(aaguid.bytes.data(), ad.data() + 37, 16);
    std::uint16_t cred_len = read_u16_be(ad.data() + 53);
    if (cred_len == 0 || cred_len > 1023 || ad.size() < 55u + cred_len) return std::nullopt;

    auto cred_id = ad.subspan(55, cred_len);
    if (!raw_id.empty() && !fixed_time_equals(cred_id, raw_id)) return std::nullopt;

    std::span<const std::uint8_t> cose_tail = ad.subspan(55 + cred_len);
    std::span<const std::uint8_t> cose_parse_rem = cose_tail;
    auto cose_key = decode_cbor_item(cose_parse_rem);
    if (!cose_key || cose_key->kind != CborItem::Kind::Map) return std::nullopt;
    std::size_t cose_len = cose_tail.size() - cose_parse_rem.size();
    auto cose_slice = cose_tail.first(cose_len);

    // Validate COSE key is well-formed ES256 / EdDSA / RS256
    const auto* kty = cose_key->find_int_key(1);
    const auto* alg = cose_key->find_int_key(3);
    if (!kty || !alg) return std::nullopt;
    if (alg->int_val == -7) {
        const auto* x = cose_key->find_int_key(-2);
        const auto* y = cose_key->find_int_key(-3);
        if (!x || !y || x->bytes_val.size() != 32 || y->bytes_val.size() != 32) return std::nullopt;
        if (!p256_is_on_curve(BigUint::from_be_bytes(x->bytes_val), BigUint::from_be_bytes(y->bytes_val))) {
            return std::nullopt;
        }
    } else if (alg->int_val == -8) {
        const auto* x = cose_key->find_int_key(-2);
        if (!x || x->bytes_val.size() != 32) return std::nullopt;
    } else if (alg->int_val == -257) {
        const auto* n = cose_key->find_int_key(-1);
        const auto* e = cose_key->find_int_key(-2);
        if (!n || !e || n->bytes_val.size() < 256) return std::nullopt;
    } else {
        return std::nullopt;
    }

    WebAuthnAttestationResult res{};
    res.credential_id.assign(cred_id.begin(), cred_id.end());
    res.cose_public_key.assign(cose_slice.begin(), cose_slice.end());
    res.sign_count = sign_count;
    res.aaguid = aaguid;
    res.user_verified = uv;
    res.backup_eligible = be;
    res.backup_state = bs;
    return res;
}

std::optional<WebAuthnAssertionResult> verify_webauthn_assertion(
    std::string_view expected_rp_id,
    std::string_view expected_origin,
    std::span<const std::uint8_t> expected_challenge,
    std::span<const std::uint8_t> stored_cose_public_key,
    std::uint32_t stored_sign_count,
    std::span<const std::uint8_t> authenticator_data,
    std::span<const std::uint8_t> client_data_json,
    std::span<const std::uint8_t> signature,
    bool require_user_verification) {
    if (authenticator_data.size() < 37) return std::nullopt;
    if (!verify_client_data_json(client_data_json, "webauthn.get", expected_origin, expected_challenge)) {
        return std::nullopt;
    }
    auto rp_hash = Sha256::hash(expected_rp_id);
    if (!fixed_time_equals(authenticator_data.first(32), rp_hash)) return std::nullopt;

    std::uint8_t flags = authenticator_data[32];
    bool up = (flags & 0x01u) != 0;
    bool uv = (flags & 0x04u) != 0;
    bool be = (flags & 0x08u) != 0;
    bool bs = (flags & 0x10u) != 0;
    if (!up || (require_user_verification && !uv) || (bs && !be)) return std::nullopt;

    std::uint32_t new_count = read_u32_be(authenticator_data.data() + 33);
    // Strict counter rollback rejection matching V2 PasskeyStore (even if new_count == 0 when stored_sign_count > 0!)
    if ((stored_sign_count > 0 || new_count > 0) && new_count <= stored_sign_count) {
        return std::nullopt;
    }

    auto client_hash = Sha256::hash(client_data_json);
    std::vector<std::uint8_t> signed_payload;
    signed_payload.reserve(authenticator_data.size() + 32);
    signed_payload.insert(signed_payload.end(), authenticator_data.begin(), authenticator_data.end());
    signed_payload.insert(signed_payload.end(), client_hash.begin(), client_hash.end());

    if (!verify_cose_signature(stored_cose_public_key, signed_payload, signature)) {
        return std::nullopt;
    }

    return WebAuthnAssertionResult{
        .sign_count = new_count,
        .user_verified = uv,
        .backup_eligible = be,
        .backup_state = bs,
    };
}

bool verify_leading_zero_bits(std::span<const std::uint8_t, 32> digest, std::uint32_t difficulty_bits) noexcept {
    if (difficulty_bits > 256) return false;
    std::uint32_t full_bytes = difficulty_bits / 8;
    std::uint32_t rem_bits = difficulty_bits % 8;
    for (std::uint32_t i = 0; i < full_bytes; ++i) {
        if (digest[i] != 0) return false;
    }
    if (rem_bits > 0) {
        std::uint8_t mask = static_cast<std::uint8_t>(0xFFu << (8u - rem_bits));
        if ((digest[full_bytes] & mask) != 0) return false;
    }
    return true;
}

} // namespace fsus::crypto
