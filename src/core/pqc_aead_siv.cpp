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

namespace fsus::pqc {

namespace {

// =============================================================================
// Hardware-Accelerated 4-Way Karatsuba POLYVAL (RFC 8452 §3)
// P(x) = x^128 + x^127 + x^126 + x^121 + 1 -> Montgomery Q = 0xC200000000000000
// =============================================================================
#if defined(__aarch64__) && (defined(__ARM_FEATURE_CRYPTO) || defined(__ARM_FEATURE_AES))

inline uint8x16_t polyval_reduce_neon(poly128_t lo, poly128_t mid, poly128_t hi) noexcept {
    // Combine Karatsuba terms: [c3, c2, c1, c0]
    uint64x2_t vlo = vreinterpretq_u64_p128(lo);
    uint64x2_t vmid = vreinterpretq_u64_p128(mid);
    uint64x2_t vhi = vreinterpretq_u64_p128(hi);
    uint64_t c0 = vgetq_lane_u64(vlo, 0);
    uint64_t c1 = vgetq_lane_u64(vlo, 1) ^ vgetq_lane_u64(vmid, 0);
    uint64_t c2 = vgetq_lane_u64(vmid, 1) ^ vgetq_lane_u64(vhi, 0);
    uint64_t c3 = vgetq_lane_u64(vhi, 1);

    constexpr poly64_t kQ = 0xC200000000000000ULL;
    uint64x2_t t1 = vreinterpretq_u64_p128(vmull_p64(static_cast<poly64_t>(c0), kQ));
    c1 ^= vgetq_lane_u64(t1, 0);
    c2 ^= vgetq_lane_u64(t1, 1) ^ c0;

    uint64x2_t t2 = vreinterpretq_u64_p128(vmull_p64(static_cast<poly64_t>(c1), kQ));
    c2 ^= vgetq_lane_u64(t2, 0);
    c3 ^= vgetq_lane_u64(t2, 1) ^ c1;

    uint64x2_t res = vcombine_u64(vcreate_u64(c2), vcreate_u64(c3));
    return vreinterpretq_u8_u64(res);
}

inline uint8x16_t polyval_mul_neon(uint8x16_t a, uint8x16_t b) noexcept {
    poly64x2_t pa = vreinterpretq_p64_u8(a);
    poly64x2_t pb = vreinterpretq_p64_u8(b);
    poly64_t a0 = vgetq_lane_p64(pa, 0), a1 = vgetq_lane_p64(pa, 1);
    poly64_t b0 = vgetq_lane_p64(pb, 0), b1 = vgetq_lane_p64(pb, 1);
    poly128_t lo = vmull_p64(a0, b0);
    poly128_t hi = vmull_p64(a1, b1);
    poly128_t mid = vmull_p64(a0 ^ a1, b0 ^ b1) ^ lo ^ hi;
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

#else

void polyval_mul_scalar(std::uint8_t s[16], const std::uint8_t h[16]) noexcept {
    // Constant-time GF(2^128) POLYVAL dot(s, h) = s * h * x^-128 mod (x^128+x^127+x^126+x^121+1)
    auto clmul64 = [](std::uint64_t a, std::uint64_t b, std::uint64_t& out_lo, std::uint64_t& out_hi) noexcept {
        std::uint64_t lo = 0, hi = 0;
        for (int i = 0; i < 64; ++i) {
            const std::uint64_t mask = 0ULL - ((b >> i) & 1ULL);
            lo ^= (a << i) & mask;
            if (i > 0) hi ^= (a >> (64 - i)) & mask;
        }
        out_lo = lo;
        out_hi = hi;
    };
    const std::uint64_t a0 = read_u64_le(s), a1 = read_u64_le(s + 8);
    const std::uint64_t b0 = read_u64_le(h), b1 = read_u64_le(h + 8);
    std::uint64_t lo0, lo1, hi0, hi1, m0, m1;
    clmul64(a0, b0, lo0, lo1);
    clmul64(a1, b1, hi0, hi1);
    clmul64(a0 ^ a1, b0 ^ b1, m0, m1);
    m0 ^= lo0 ^ hi0;
    m1 ^= lo1 ^ hi1;
    std::uint64_t c0 = lo0, c1 = lo1 ^ m0, c2 = m1 ^ hi0, c3 = hi1;
    constexpr std::uint64_t kQ = 0xC200000000000000ULL;
    std::uint64_t t0, t1;
    clmul64(c0, kQ, t0, t1);
    c1 ^= t0;
    c2 ^= t1 ^ c0;
    clmul64(c1, kQ, t0, t1);
    c2 ^= t0;
    c3 ^= t1 ^ c1;
    write_u64_le(s, c2);
    write_u64_le(s + 8, c3);
}

#endif

// 8-way batched POLYVAL state (precomputes H^1..H^8 once per message for >4 GB/s)
struct PolyvalState {
    std::array<std::uint8_t, 16> s{};
    std::array<std::uint8_t, 16> h[8]{}; // h[0]=H^1 .. h[7]=H^8

    void init(std::span<const std::uint8_t, 16> key) noexcept {
        s.fill(0);
        std::memcpy(h[0].data(), key.data(), 16);
#if defined(__aarch64__) && (defined(__ARM_FEATURE_CRYPTO) || defined(__ARM_FEATURE_AES))
        uint8x16_t h1 = vld1q_u8(key.data());
        uint8x16_t h2 = polyval_mul_neon(h1, h1);
        uint8x16_t h3 = polyval_mul_neon(h2, h1);
        uint8x16_t h4 = polyval_mul_neon(h2, h2);
        uint8x16_t h5 = polyval_mul_neon(h4, h1);
        uint8x16_t h6 = polyval_mul_neon(h4, h2);
        uint8x16_t h7 = polyval_mul_neon(h4, h3);
        uint8x16_t h8 = polyval_mul_neon(h4, h4);
        vst1q_u8(h[1].data(), h2);
        vst1q_u8(h[2].data(), h3);
        vst1q_u8(h[3].data(), h4);
        vst1q_u8(h[4].data(), h5);
        vst1q_u8(h[5].data(), h6);
        vst1q_u8(h[6].data(), h7);
        vst1q_u8(h[7].data(), h8);
#elif (defined(__x86_64__) || defined(_M_X64)) && defined(__PCLMUL__)
        __m128i h1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(key.data()));
        __m128i h2 = polyval_mul_pclmul(h1, h1);
        __m128i h3 = polyval_mul_pclmul(h2, h1);
        __m128i h4 = polyval_mul_pclmul(h2, h2);
        __m128i h5 = polyval_mul_pclmul(h4, h1);
        __m128i h6 = polyval_mul_pclmul(h4, h2);
        __m128i h7 = polyval_mul_pclmul(h4, h3);
        __m128i h8 = polyval_mul_pclmul(h4, h4);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(h[1].data()), h2);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(h[2].data()), h3);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(h[3].data()), h4);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(h[4].data()), h5);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(h[5].data()), h6);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(h[6].data()), h7);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(h[7].data()), h8);
#else
        for (int i = 1; i < 8; ++i) {
            std::memcpy(h[i].data(), h[i - 1].data(), 16);
            polyval_mul_scalar(h[i].data(), h[0].data());
        }
#endif
    }

    void update_block(const std::uint8_t blk[16]) noexcept {
#if defined(__aarch64__) && (defined(__ARM_FEATURE_CRYPTO) || defined(__ARM_FEATURE_AES))
        uint8x16_t cur = veorq_u8(vld1q_u8(s.data()), vld1q_u8(blk));
        vst1q_u8(s.data(), polyval_mul_neon(cur, vld1q_u8(h[0].data())));
#elif (defined(__x86_64__) || defined(_M_X64)) && defined(__PCLMUL__)
        __m128i cur = _mm_xor_si128(
            _mm_loadu_si128(reinterpret_cast<const __m128i*>(s.data())),
            _mm_loadu_si128(reinterpret_cast<const __m128i*>(blk)));
        _mm_storeu_si128(
            reinterpret_cast<__m128i*>(s.data()),
            polyval_mul_pclmul(cur, _mm_loadu_si128(reinterpret_cast<const __m128i*>(h[0].data()))));
#else
        for (int i = 0; i < 16; ++i) s[i] ^= blk[i];
        polyval_mul_scalar(s.data(), h[0].data());
#endif
    }

    void update_padded(std::span<const std::uint8_t> data) noexcept {
        std::size_t off = 0;
#if defined(__aarch64__) && (defined(__ARM_FEATURE_CRYPTO) || defined(__ARM_FEATURE_AES))
        if (data.size() >= 128) {
            uint8x16_t cur = vld1q_u8(s.data());
            poly64_t h0[8], h1[8], hx[8];
            for (int k = 0; k < 8; ++k) {
                const poly64x2_t ph = vreinterpretq_p64_u8(vld1q_u8(h[7 - k].data()));
                h0[k] = vgetq_lane_p64(ph, 0);
                h1[k] = vgetq_lane_p64(ph, 1);
                hx[k] = h0[k] ^ h1[k];
            }
            while (off + 128 <= data.size()) {
                poly64x2_t x0 = vreinterpretq_p64_u8(veorq_u8(cur, vld1q_u8(data.data() + off + 0)));
                poly64_t a0 = vgetq_lane_p64(x0, 0), a1 = vgetq_lane_p64(x0, 1);
                poly128_t lo  = vmull_p64(a0, h0[0]);
                poly128_t hi  = vmull_p64(a1, h1[0]);
                poly128_t mid = vmull_p64(a0 ^ a1, hx[0]);
                for (int k = 1; k < 8; ++k) {
                    const poly64x2_t xk = vreinterpretq_p64_u8(vld1q_u8(data.data() + off + k * 16));
                    const poly64_t b0 = vgetq_lane_p64(xk, 0), b1 = vgetq_lane_p64(xk, 1);
                    lo  ^= vmull_p64(b0, h0[k]);
                    hi  ^= vmull_p64(b1, h1[k]);
                    mid ^= vmull_p64(b0 ^ b1, hx[k]);
                }
                cur = polyval_reduce_neon(lo, mid ^ lo ^ hi, hi);
                off += 128;
            }
            vst1q_u8(s.data(), cur);
        }
#elif (defined(__x86_64__) || defined(_M_X64)) && defined(__PCLMUL__)
        if (data.size() >= 128) {
            __m128i cur = _mm_loadu_si128(reinterpret_cast<const __m128i*>(s.data()));
            __m128i hv[8], hxv[8];
            for (int k = 0; k < 8; ++k) {
                hv[k] = _mm_loadu_si128(reinterpret_cast<const __m128i*>(h[7 - k].data()));
                hxv[k] = _mm_xor_si128(hv[k], _mm_srli_si128(hv[k], 8));
            }
            while (off + 128 <= data.size()) {
                __m128i x0 = _mm_xor_si128(cur, _mm_loadu_si128(reinterpret_cast<const __m128i*>(data.data() + off)));
                __m128i lo  = _mm_clmulepi64_si128(x0, hv[0], 0x00);
                __m128i hi  = _mm_clmulepi64_si128(x0, hv[0], 0x11);
                __m128i mid = _mm_clmulepi64_si128(_mm_xor_si128(x0, _mm_srli_si128(x0, 8)), hxv[0], 0x00);
                for (int k = 1; k < 8; ++k) {
                    __m128i xk = _mm_loadu_si128(reinterpret_cast<const __m128i*>(data.data() + off + k * 16));
                    lo  = _mm_xor_si128(lo,  _mm_clmulepi64_si128(xk, hv[k], 0x00));
                    hi  = _mm_xor_si128(hi,  _mm_clmulepi64_si128(xk, hv[k], 0x11));
                    mid = _mm_xor_si128(mid, _mm_clmulepi64_si128(_mm_xor_si128(xk, _mm_srli_si128(xk, 8)), hxv[k], 0x00));
                }
                mid = _mm_xor_si128(mid, _mm_xor_si128(lo, hi));
                cur = polyval_reduce_pclmul(lo, mid, hi);
                off += 128;
            }
            _mm_storeu_si128(reinterpret_cast<__m128i*>(s.data()), cur);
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
        sec::secure_zero(h, sizeof(h));
    }
};

// Fast 4-way pipelined AES-256-CTR (RFC 8452 little-endian 32-bit counter increment on bytes [0..3])
struct Aes256CtrEngine {
    alignas(16) std::array<std::uint8_t, 240> rk{};
    crypto::AesGcmContext fallback{};

    void init(std::span<const std::uint8_t, 32> key) noexcept {
        fallback.init_aes256(key);
#if (defined(__aarch64__) && (defined(__ARM_FEATURE_CRYPTO) || defined(__ARM_FEATURE_AES))) || \
    ((defined(__x86_64__) || defined(_M_X64)) && defined(__AES__))
        // Expand AES-256 15 round keys into rk (240 bytes)
        static constexpr std::array<std::uint8_t, 256> kSbox = {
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
            0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16,
        };
        static constexpr std::array<std::uint8_t, 8> kRcon = {0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80};
        std::memcpy(rk.data(), key.data(), 32);
        std::size_t rcon_i = 0;
        for (std::size_t i = 8; i < 60; ++i) {
            std::uint8_t t[4];
            std::memcpy(t, rk.data() + (i - 1) * 4, 4);
            if ((i & 7) == 0) {
                std::uint8_t tmp = t[0];
                t[0] = kSbox[t[1]] ^ kRcon[rcon_i++];
                t[1] = kSbox[t[2]];
                t[2] = kSbox[t[3]];
                t[3] = kSbox[tmp];
            } else if ((i & 7) == 4) {
                for (int j = 0; j < 4; ++j) t[j] = kSbox[t[j]];
            }
            for (int j = 0; j < 4; ++j) {
                rk[i * 4 + j] = rk[(i - 8) * 4 + j] ^ t[j];
            }
        }
#endif
    }

    void xor_ctr(std::span<const std::uint8_t, 16> init_ctr, const std::uint8_t* src, std::uint8_t* dst, std::size_t len) const noexcept {
        std::array<std::uint8_t, 16> ctr{};
        std::memcpy(ctr.data(), init_ctr.data(), 16);
        std::uint32_t c32 = read_u32_le(ctr.data());
        std::size_t off = 0;

#if defined(__aarch64__) && (defined(__ARM_FEATURE_CRYPTO) || defined(__ARM_FEATURE_AES))
        uint8x16_t k[15];
        for (int r = 0; r < 15; ++r) k[r] = vld1q_u8(rk.data() + r * 16);
        uint32x4_t base_v = vreinterpretq_u32_u8(vld1q_u8(ctr.data()));
        static constexpr std::uint32_t kInc1[4] = {1, 0, 0, 0};
        static constexpr std::uint32_t kInc2[4] = {2, 0, 0, 0};
        static constexpr std::uint32_t kInc3[4] = {3, 0, 0, 0};
        static constexpr std::uint32_t kInc4[4] = {4, 0, 0, 0};
        static constexpr std::uint32_t kInc5[4] = {5, 0, 0, 0};
        static constexpr std::uint32_t kInc6[4] = {6, 0, 0, 0};
        static constexpr std::uint32_t kInc7[4] = {7, 0, 0, 0};
        static constexpr std::uint32_t kInc8[4] = {8, 0, 0, 0};
        const uint32x4_t i1 = vld1q_u32(kInc1), i2 = vld1q_u32(kInc2), i3 = vld1q_u32(kInc3), i4 = vld1q_u32(kInc4);
        const uint32x4_t i5 = vld1q_u32(kInc5), i6 = vld1q_u32(kInc6), i7 = vld1q_u32(kInc7), i8 = vld1q_u32(kInc8);
        while (off + 128 <= len) {
            uint8x16_t s0 = vreinterpretq_u8_u32(base_v);
            uint8x16_t s1 = vreinterpretq_u8_u32(vaddq_u32(base_v, i1));
            uint8x16_t s2 = vreinterpretq_u8_u32(vaddq_u32(base_v, i2));
            uint8x16_t s3 = vreinterpretq_u8_u32(vaddq_u32(base_v, i3));
            uint8x16_t s4 = vreinterpretq_u8_u32(vaddq_u32(base_v, i4));
            uint8x16_t s5 = vreinterpretq_u8_u32(vaddq_u32(base_v, i5));
            uint8x16_t s6 = vreinterpretq_u8_u32(vaddq_u32(base_v, i6));
            uint8x16_t s7 = vreinterpretq_u8_u32(vaddq_u32(base_v, i7));
            base_v = vaddq_u32(base_v, i8);
            c32 += 8;
            for (int r = 0; r < 13; ++r) {
                const uint8x16_t kr = k[r];
                s0 = vaesmcq_u8(vaeseq_u8(s0, kr));
                s1 = vaesmcq_u8(vaeseq_u8(s1, kr));
                s2 = vaesmcq_u8(vaeseq_u8(s2, kr));
                s3 = vaesmcq_u8(vaeseq_u8(s3, kr));
                s4 = vaesmcq_u8(vaeseq_u8(s4, kr));
                s5 = vaesmcq_u8(vaeseq_u8(s5, kr));
                s6 = vaesmcq_u8(vaeseq_u8(s6, kr));
                s7 = vaesmcq_u8(vaeseq_u8(s7, kr));
            }
            const uint8x16_t k13 = k[13], k14 = k[14];
            vst1q_u8(dst + off +   0, veorq_u8(veorq_u8(vaeseq_u8(s0, k13), k14), vld1q_u8(src + off +   0)));
            vst1q_u8(dst + off +  16, veorq_u8(veorq_u8(vaeseq_u8(s1, k13), k14), vld1q_u8(src + off +  16)));
            vst1q_u8(dst + off +  32, veorq_u8(veorq_u8(vaeseq_u8(s2, k13), k14), vld1q_u8(src + off +  32)));
            vst1q_u8(dst + off +  48, veorq_u8(veorq_u8(vaeseq_u8(s3, k13), k14), vld1q_u8(src + off +  48)));
            vst1q_u8(dst + off +  64, veorq_u8(veorq_u8(vaeseq_u8(s4, k13), k14), vld1q_u8(src + off +  64)));
            vst1q_u8(dst + off +  80, veorq_u8(veorq_u8(vaeseq_u8(s5, k13), k14), vld1q_u8(src + off +  80)));
            vst1q_u8(dst + off +  96, veorq_u8(veorq_u8(vaeseq_u8(s6, k13), k14), vld1q_u8(src + off +  96)));
            vst1q_u8(dst + off + 112, veorq_u8(veorq_u8(vaeseq_u8(s7, k13), k14), vld1q_u8(src + off + 112)));
            off += 128;
        }
#elif (defined(__x86_64__) || defined(_M_X64)) && defined(__AES__)
        __m128i k[15];
        for (int r = 0; r < 15; ++r) k[r] = _mm_loadu_si128(reinterpret_cast<const __m128i*>(rk.data() + r * 16));
        while (off + 64 <= len) {
            std::array<std::uint8_t, 16> b0 = ctr, b1 = ctr, b2 = ctr, b3 = ctr;
            write_u32_le(b0.data(), c32 + 0);
            write_u32_le(b1.data(), c32 + 1);
            write_u32_le(b2.data(), c32 + 2);
            write_u32_le(b3.data(), c32 + 3);
            c32 += 4;
            __m128i s0 = _mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(b0.data())), k[0]);
            __m128i s1 = _mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(b1.data())), k[0]);
            __m128i s2 = _mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(b2.data())), k[0]);
            __m128i s3 = _mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(b3.data())), k[0]);
            for (int r = 1; r < 14; ++r) {
                s0 = _mm_aesenc_si128(s0, k[r]);
                s1 = _mm_aesenc_si128(s1, k[r]);
                s2 = _mm_aesenc_si128(s2, k[r]);
                s3 = _mm_aesenc_si128(s3, k[r]);
            }
            s0 = _mm_aesenclast_si128(s0, k[14]);
            s1 = _mm_aesenclast_si128(s1, k[14]);
            s2 = _mm_aesenclast_si128(s2, k[14]);
            s3 = _mm_aesenclast_si128(s3, k[14]);
            _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + off + 0),  _mm_xor_si128(s0, _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + off + 0))));
            _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + off + 16), _mm_xor_si128(s1, _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + off + 16))));
            _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + off + 32), _mm_xor_si128(s2, _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + off + 32))));
            _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + off + 48), _mm_xor_si128(s3, _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + off + 48))));
            off += 64;
        }
#endif
        while (off < len) {
            write_u32_le(ctr.data(), c32++);
            auto ks = fallback.encrypt_block(ctr);
            const std::size_t take = std::min<std::size_t>(16, len - off);
            for (std::size_t i = 0; i < take; ++i) dst[off + i] = src[off + i] ^ ks[i];
            sec::secure_zero(ks);
            off += take;
        }
        sec::secure_zero(ctr);
    }

    void wipe() noexcept {
        sec::secure_zero(rk);
        sec::secure_zero(&fallback, sizeof(fallback));
    }
};

void derive_siv_subkeys(
    const crypto::AesGcmContext& kgen,
    std::span<const std::uint8_t, 12> nonce,
    sec::SecretBytes<16>& out_auth_key,
    sec::SecretBytes<32>& out_enc_key) noexcept {
    std::array<std::uint8_t, 16> blk{};
    std::memcpy(blk.data() + 4, nonce.data(), 12);
    for (std::uint32_t c = 0; c < 6; ++c) {
        write_u32_le(blk.data(), c);
        auto enc = kgen.encrypt_block(blk);
        if (c < 2) {
            std::memcpy(out_auth_key.data() + c * 8, enc.data(), 8);
        } else {
            std::memcpy(out_enc_key.data() + (c - 2) * 8, enc.data(), 8);
        }
        sec::secure_zero(enc);
    }
}

} // namespace

void Aes256GcmSivContext::init(std::span<const std::uint8_t, 32> key) noexcept {
    kgen_aes_.init_aes256(key);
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

    Aes256CtrEngine ctr{};
    ctr.init(enc_key.cspan());
    out_tag = ctr.fallback.encrypt_block(s);

    std::array<std::uint8_t, 16> init_ctr = out_tag;
    init_ctr[15] |= 0x80u;
    if (!plaintext.empty()) {
        ctr.xor_ctr(init_ctr, plaintext.data(), dst_ciphertext, plaintext.size());
    }

    pv.wipe();
    ctr.wipe();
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

    Aes256CtrEngine ctr{};
    ctr.init(enc_key.cspan());
    std::array<std::uint8_t, 16> init_ctr{};
    std::memcpy(init_ctr.data(), tag.data(), 16);
    init_ctr[15] |= 0x80u;
    if (!ciphertext.empty()) {
        ctr.xor_ctr(init_ctr, ciphertext.data(), dst_plaintext, ciphertext.size());
    }

    PolyvalState pv{};
    pv.init(auth_key.cspan());
    pv.update_padded(aad);
    pv.update_padded(std::span<const std::uint8_t>(dst_plaintext, ciphertext.size()));
    std::array<std::uint8_t, 16> len_blk{};
    write_u64_le(len_blk.data() + 0, static_cast<std::uint64_t>(aad.size()) * 8ULL);
    write_u64_le(len_blk.data() + 8, static_cast<std::uint64_t>(ciphertext.size()) * 8ULL);
    pv.update_block(len_blk.data());

    std::array<std::uint8_t, 16> s = pv.s;
    for (std::size_t i = 0; i < 12; ++i) s[i] ^= nonce[i];
    s[15] &= 0x7Fu;
    auto expected_tag = ctr.fallback.encrypt_block(s);

    const bool ok = sec::ct_equal(expected_tag, tag);
    if (!ok && !ciphertext.empty()) {
        sec::secure_zero(dst_plaintext, ciphertext.size());
    }

    pv.wipe();
    ctr.wipe();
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

std::vector<std::uint8_t> build_env_v3_aad(
    std::span<const std::uint8_t> header_bytes,
    std::span<const std::uint8_t> user_aad) {
    static constexpr std::string_view kDomain = "fsus:envelope:v3:";
    std::vector<std::uint8_t> out;
    out.reserve(kDomain.size() + header_bytes.size() + user_aad.size());
    out.insert(out.end(), kDomain.begin(), kDomain.end());
    out.insert(out.end(), header_bytes.begin(), header_bytes.end());
    out.insert(out.end(), user_aad.begin(), user_aad.end());
    return out;
}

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

    auto full_aad = build_env_v3_aad(std::span<const std::uint8_t>(out.data(), hdr_len), aad);
    sec::SecretBytes<32> dek{};
    derive_envelope_v3_dek(kek, salt, full_aad, dek);

    Aes256GcmSivContext ctx;
    ctx.init(dek.cspan());
    std::array<std::uint8_t, 16> tag{};
    ctx.seal(nonce, full_aad, plaintext, out.data() + hdr_len, tag);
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

    auto full_aad = build_env_v3_aad(envelope.first(hdr_len), aad);
    sec::SecretBytes<32> dek{};
    derive_envelope_v3_dek(*kek_opt, salt, full_aad, dek);
    sec::secure_zero(*kek_opt);

    Aes256GcmSivContext ctx;
    ctx.init(dek.cspan());
    std::vector<std::uint8_t> pt(ct_len);
    if (!ctx.open(nonce, full_aad, ct, tag, pt.data())) {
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
