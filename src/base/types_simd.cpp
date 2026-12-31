module;

#if defined(__aarch64__) || defined(__ARM_NEON)
#include <arm_neon.h>
#elif (defined(__x86_64__) || defined(_M_X64)) && defined(__SSSE3__)
#include <immintrin.h>
#include <cpuid.h>
#endif

module fsus.types;

import std;

namespace fsus::detail {

#if defined(__x86_64__)
const bool kX86FindCrAvx2 = has_avx2();

bool crlf_use_avx2() noexcept { return kX86FindCrAvx2; }

static bool valid_text_use_avx512() noexcept {
    static const bool enabled = []() noexcept -> bool {
        unsigned eax = 0, ebx = 0, ecx = 0, edx = 0;
        if (__get_cpuid(0, &eax, &ebx, &ecx, &edx) &&
            ebx == 0x68747541u && edx == 0x69746e65u && ecx == 0x444d4163u) {
            return false;
        }
        __builtin_cpu_init();
        return __builtin_cpu_supports("avx512f") != 0 && __builtin_cpu_supports("avx512bw") != 0;
    }();
    return enabled;
}

__attribute__((target("avx512f,avx512bw")))
static bool valid_text_avx512(std::string_view text, ByteRule rule) noexcept {
    const auto limit = _mm512_set1_epi8(rule == ByteRule::Path ? 0x20 : 0x1f);
    const auto del = _mm512_set1_epi8(0x7f);
    const auto tab = _mm512_set1_epi8('\t');
    const auto hash = _mm512_set1_epi8('#');
    while (text.size() >= 64) {
        const auto v = _mm512_loadu_si512(text.data());
        auto bad = _mm512_cmpeq_epi8_mask(_mm512_max_epu8(v, limit), limit) | _mm512_cmpeq_epi8_mask(v, del);
        if (rule == ByteRule::FieldValue) bad &= ~_mm512_cmpeq_epi8_mask(v, tab);
        if (rule == ByteRule::Path) bad |= _mm512_cmpeq_epi8_mask(v, hash);
        if (bad) {
            _mm256_zeroupper();
            return false;
        }
        text.remove_prefix(64);
    }
    for (unsigned char c : text) {
        if (c == 0x7f || (c < 0x20 && !(rule == ByteRule::FieldValue && c == '\t'))) {
            _mm256_zeroupper();
            return false;
        }
        if (rule == ByteRule::Path && (c == ' ' || c == '#')) {
            _mm256_zeroupper();
            return false;
        }
    }
    _mm256_zeroupper();
    return true;
}

__attribute__((target("avx2")))
bool valid_text_avx2(std::string_view text, ByteRule rule) noexcept {
    if (text.size() >= 128 && valid_text_use_avx512()) return valid_text_avx512(text, rule);
    const auto limit = _mm256_set1_epi8(rule == ByteRule::Path ? 0x20 : 0x1f);
    const auto del = _mm256_set1_epi8(0x7f);
    while (text.size() >= 32) {
        const auto v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(text.data()));
        auto bad = _mm256_cmpeq_epi8(_mm256_max_epu8(v, limit), limit) | _mm256_cmpeq_epi8(v, del);
        if (rule == ByteRule::FieldValue) bad &= ~_mm256_cmpeq_epi8(v, _mm256_set1_epi8('\t'));
        if (rule == ByteRule::Path) bad |= _mm256_cmpeq_epi8(v, _mm256_set1_epi8('#'));
        if (_mm256_movemask_epi8(bad)) {
            _mm256_zeroupper();
            return false;
        }
        text.remove_prefix(32);
    }
    for (unsigned char c : text) {
        if (c == 0x7f || (c < 0x20 && !(rule == ByteRule::FieldValue && c == '\t'))) {
            _mm256_zeroupper();
            return false;
        }
        if (rule == ByteRule::Path && (c == ' ' || c == '#')) {
            _mm256_zeroupper();
            return false;
        }
    }
    _mm256_zeroupper();
    return true;
}
#endif

namespace {

// Keiser-Lemire (RFC 3629) 3-table SIMD UTF-8 validation tables.
alignas(16) constexpr std::uint8_t kUtf8T1Hi[16] = {
    0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02,
    0x02, 0x02, 0x02, 0x02, 0x11, 0x01, 0x0D, 0xE1,
};
alignas(16) constexpr std::uint8_t kUtf8T1Lo[16] = {
    0x97, 0x13, 0x03, 0x03, 0x23, 0x43, 0x43, 0x43,
    0x43, 0x43, 0x43, 0x43, 0x43, 0x4B, 0x43, 0x43,
};
alignas(16) constexpr std::uint8_t kUtf8T2Hi[16] = {
    0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
    0xD6, 0x76, 0x7A, 0x7A, 0x01, 0x01, 0x01, 0x01,
};
alignas(16) constexpr std::uint8_t kUtf8IncompleteMask[16] = {
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xEF, 0xDF, 0xBF,
};
#if defined(__aarch64__) || defined(__ARM_NEON)
alignas(16) constexpr std::uint8_t kUtf8E0_02[16] = {
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02, 0x02,
};
alignas(16) constexpr std::uint8_t kUtf8F0_02[16] = {
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02,
};
#endif
alignas(16) constexpr std::uint8_t kHexDigitsLut[16] = {
    '0', '1', '2', '3', '4', '5', '6', '7',
    '8', '9', 'a', 'b', 'c', 'd', 'e', 'f',
};
alignas(16) constexpr std::uint8_t kB64StdTbl[64] = {
    'A','B','C','D','E','F','G','H','I','J','K','L','M','N','O','P',
    'Q','R','S','T','U','V','W','X','Y','Z','a','b','c','d','e','f',
    'g','h','i','j','k','l','m','n','o','p','q','r','s','t','u','v',
    'w','x','y','z','0','1','2','3','4','5','6','7','8','9','+','/',
};
alignas(16) constexpr std::uint8_t kB64UrlTbl[64] = {
    'A','B','C','D','E','F','G','H','I','J','K','L','M','N','O','P',
    'Q','R','S','T','U','V','W','X','Y','Z','a','b','c','d','e','f',
    'g','h','i','j','k','l','m','n','o','p','q','r','s','t','u','v',
    'w','x','y','z','0','1','2','3','4','5','6','7','8','9','-','_',
};

#if defined(__aarch64__) || defined(__ARM_NEON)
consteval std::array<std::uint8_t, 64> make_b64_lo64_lut(bool url_safe) noexcept {
    std::array<std::uint8_t, 64> t{};
    // Covers ASCII [0x2B .. 0x6A]; stores (value + 1), 0 == invalid.
    for (std::size_t i = 0; i < 64; ++i) {
        const std::uint8_t c = static_cast<std::uint8_t>(0x2Bu + i);
        if (c >= 'A' && c <= 'Z') t[i] = static_cast<std::uint8_t>((c - 'A') + 1u);
        else if (c >= 'a' && c <= 'j') t[i] = static_cast<std::uint8_t>((c - 'a' + 26u) + 1u);
        else if (c >= '0' && c <= '9') t[i] = static_cast<std::uint8_t>((c - '0' + 52u) + 1u);
        else if (!url_safe && c == '+') t[i] = 63u;
        else if (!url_safe && c == '/') t[i] = 64u;
        else if (url_safe && c == '-') t[i] = 63u;
        else if (url_safe && c == '_') t[i] = 64u;
    }
    return t;
}

alignas(16) constexpr auto kB64DecLo64Std = make_b64_lo64_lut(false);
alignas(16) constexpr auto kB64DecLo64Url = make_b64_lo64_lut(true);
// Covers ASCII [0x6B .. 0x7A] ('k'..'z'); stores (value + 1) = 37..52.
alignas(16) constexpr std::uint8_t kB64DecHi16[16] = {
    37, 38, 39, 40, 41, 42, 43, 44, 45, 46, 47, 48, 49, 50, 51, 52,
};
alignas(16) constexpr std::uint8_t kHexDecDigit16[16] = {
    1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 0, 0, 0, 0, 0, 0,
};
alignas(16) constexpr std::uint8_t kHexDecAlpha16[16] = {
    11, 12, 13, 14, 15, 16, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
};
#endif

} // namespace

#if defined(__aarch64__) || defined(__ARM_NEON)

template <bool RejectNul>
bool validate_utf8_arm64(std::span<const std::uint8_t> data) noexcept {
    const std::uint8_t* ptr = data.data();
    std::size_t rem = data.size();

    // Fast 64-byte + 16-byte ASCII prefix bypass BEFORE loading the 8 UTF-8 LUT vectors
    while (rem >= 64) {
        const uint8x16_t a = vld1q_u8(ptr);
        const uint8x16_t b = vld1q_u8(ptr + 16);
        const uint8x16_t c = vld1q_u8(ptr + 32);
        const uint8x16_t d = vld1q_u8(ptr + 48);
        if constexpr (RejectNul) {
            if (vminvq_u8(vminq_u8(vminq_u8(a, b), vminq_u8(c, d))) == 0u) return false;
        }
        if (vmaxvq_u8(vorrq_u8(vorrq_u8(a, b), vorrq_u8(c, d))) < 0x80u) {
            ptr += 64;
            rem -= 64;
            continue;
        }
        break;
    }
    if (rem < 64) {
        if (try_ascii_swar_short<RejectNul>(ptr, rem)) [[likely]] return true;
    }

    const uint8x16_t t1_hi = vld1q_u8(kUtf8T1Hi);
    const uint8x16_t t1_lo = vld1q_u8(kUtf8T1Lo);
    const uint8x16_t t2_hi = vld1q_u8(kUtf8T2Hi);
    const uint8x16_t tbl_e0 = vld1q_u8(kUtf8E0_02);
    const uint8x16_t tbl_f0 = vld1q_u8(kUtf8F0_02);
    const uint8x16_t inc_mask = vld1q_u8(kUtf8IncompleteMask);
    const uint8x16_t lo_nib_mask = vdupq_n_u8(0x0Fu);
    const uint8x16_t k02 = vdupq_n_u8(0x02u);
    const uint8x16_t zero = vdupq_n_u8(0u);

    // Commuted Keiser-Lemire state: for all ASCII bytes (including initial 0x00),
    // t1 = t1_hi[0..7] & t1_lo[*] = 0x02, e0 = 0x00, f0 = 0x00.
    uint8x16_t prev = zero;
    uint8x16_t t1_prev = k02;
    uint8x16_t e0_prev = zero;
    uint8x16_t f0_prev = zero;
    uint8x16_t err = zero;

    auto step_utf8_vec = [&](uint8x16_t curr) noexcept -> uint8x16_t {
        const uint8x16_t hi = vshrq_n_u8(curr, 4);
        const uint8x16_t lo = vandq_u8(curr, lo_nib_mask);
        const uint8x16_t t1 = vandq_u8(vqtbl1q_u8(t1_hi, hi), vqtbl1q_u8(t1_lo, lo));
        const uint8x16_t t2 = vqtbl1q_u8(t2_hi, hi);
        const uint8x16_t e0 = vqtbl1q_u8(tbl_e0, hi);
        const uint8x16_t f0 = vqtbl1q_u8(tbl_f0, hi);
        const uint8x16_t sc = vandq_u8(vextq_u8(t1_prev, t1, 15), t2);
        const uint8x16_t m2 = vextq_u8(e0_prev, e0, 14);
        const uint8x16_t m3 = vextq_u8(f0_prev, f0, 13);
        t1_prev = t1;
        e0_prev = e0;
        f0_prev = f0;
#if defined(__ARM_FEATURE_SHA3)
        // Exact RFC 3629 equivalence: m2==0x02 && m3==0x02 implies input[i-3]>=0xF0 and input[i-2]>=0xE0,
        // which already set bit 0 (0x01) in err at position i-2 (never cleared by bit 1 m2/m3).
        return veor3q_u8(sc, m2, m3);
#else
        return veorq_u8(sc, vorrq_u8(m2, m3));
#endif
    };

    auto check_block = [&](uint8x16_t curr) noexcept {
        if constexpr (RejectNul) {
            err = vorrq_u8(err, vceqzq_u8(curr));
        }
        if (vmaxvq_u8(curr) < 0x80u) {
            err = vorrq_u8(err, vqsubq_u8(prev, inc_mask));
            prev = curr;
            t1_prev = k02;
            e0_prev = zero;
            f0_prev = zero;
            return;
        }
        err = vorrq_u8(err, step_utf8_vec(curr));
        prev = curr;
    };

    // 64-byte (4x16B) unrolled commuted Keiser-Lemire main loop: 55 NEON ops/64B under FEAT_SHA3!
    // Outer 4 KiB chunking eliminates per-64B ascii_hint / bitmask branches and dead prev copies.
    while (rem >= 64) {
        std::size_t chunk_iters = std::min<std::size_t>(rem >> 6, 64uz);
        uint8x16_t v3_last = prev;
        do {
            const uint8x16_t v0 = vld1q_u8(ptr);
            const uint8x16_t v1 = vld1q_u8(ptr + 16);
            const uint8x16_t v2 = vld1q_u8(ptr + 32);
            const uint8x16_t v3 = vld1q_u8(ptr + 48);
            if constexpr (RejectNul) {
                err = vorrq_u8(err, vceqzq_u8(vminq_u8(vminq_u8(v0, v1), vminq_u8(v2, v3))));
            }
            const uint8x16_t e0 = step_utf8_vec(v0);
            const uint8x16_t e1 = step_utf8_vec(v1);
            const uint8x16_t e2 = step_utf8_vec(v2);
            const uint8x16_t e3 = step_utf8_vec(v3);
            err = vorrq_u8(err, vorrq_u8(vorrq_u8(e0, e1), vorrq_u8(e2, e3)));
            v3_last = v3;
            ptr += 64;
            rem -= 64;
        } while (--chunk_iters != 0);
        prev = v3_last;
        // Opportunistic re-entry into fast 64B ASCII skip if chunk ended on pure ASCII
        if (rem >= 64 && vmaxvq_u8(prev) < 0x80u) [[unlikely]] {
            while (rem >= 64) {
                const uint8x16_t a = vld1q_u8(ptr);
                const uint8x16_t b = vld1q_u8(ptr + 16);
                const uint8x16_t c = vld1q_u8(ptr + 32);
                const uint8x16_t d = vld1q_u8(ptr + 48);
                if constexpr (RejectNul) {
                    err = vorrq_u8(err, vceqzq_u8(vminq_u8(vminq_u8(a, b), vminq_u8(c, d))));
                }
                if (vmaxvq_u8(vorrq_u8(vorrq_u8(a, b), vorrq_u8(c, d))) < 0x80u) {
                    err = vorrq_u8(err, vqsubq_u8(prev, inc_mask));
                    prev = d;
                    t1_prev = k02;
                    e0_prev = zero;
                    f0_prev = zero;
                    ptr += 64;
                    rem -= 64;
                    continue;
                }
                break;
            }
        }
    }

    while (rem >= 16) {
        check_block(vld1q_u8(ptr));
        ptr += 16;
        rem -= 16;
    }

    if (rem > 0) {
        alignas(16) std::uint8_t tail[16];
        std::memset(tail, RejectNul ? 0x20 : 0x00, 16);
        std::memcpy(tail, ptr, rem);
        check_block(vld1q_u8(tail));
    }
    // Flush any incomplete trailing multibyte sequence at the very end of prev
    err = vorrq_u8(err, vqsubq_u8(prev, inc_mask));
    return vmaxvq_u8(err) == 0u;
}

bool validate_utf8_simd(std::span<const std::uint8_t> data) noexcept {
    return validate_utf8_arm64<false>(data);
}

bool validate_utf8_no_nul_simd(std::span<const std::uint8_t> data) noexcept {
    return validate_utf8_arm64<true>(data);
}

void to_lower_hex_simd(char* dst, const std::uint8_t* src, std::size_t n) noexcept {
    const uint8x16_t lut = vld1q_u8(kHexDigitsLut);
    const uint8x16_t mask = vdupq_n_u8(0x0Fu);
    std::size_t i = 0;
    for (; i + 16 <= n; i += 16) {
        const uint8x16_t v = vld1q_u8(src + i);
        const uint8x16_t hi = vqtbl1q_u8(lut, vshrq_n_u8(v, 4));
        const uint8x16_t lo = vqtbl1q_u8(lut, vandq_u8(v, mask));
        const uint8x16_t out0 = vzip1q_u8(hi, lo);
        const uint8x16_t out1 = vzip2q_u8(hi, lo);
        vst1q_u8(reinterpret_cast<std::uint8_t*>(dst + i * 2), out0);
        vst1q_u8(reinterpret_cast<std::uint8_t*>(dst + i * 2 + 16), out1);
    }
    for (; i < n; ++i) {
        const std::uint16_t pair = HexPairLut[src[i]];
        std::memcpy(dst + i * 2, &pair, 2);
    }
}

bool from_hex_simd(std::uint8_t* dst, const std::uint8_t* src, std::size_t out_len, bool lower_only) noexcept {
    const uint8x16_t lut_dig = vld1q_u8(kHexDecDigit16);
    const uint8x16_t lut_alp = vld1q_u8(kHexDecAlpha16);
    const uint8x16_t k0 = vdupq_n_u8('0');
    const uint8x16_t ka = vdupq_n_u8('a');
    const uint8x16_t kA = vdupq_n_u8('A');
    const uint8x16_t k1 = vdupq_n_u8(1);
    uint8x16_t min_raw = vdupq_n_u8(0xFFu);

    auto map_hex = [&](uint8x16_t c) noexcept -> uint8x16_t {
        uint8x16_t r = vorrq_u8(vqtbl1q_u8(lut_dig, vsubq_u8(c, k0)),
                                vqtbl1q_u8(lut_alp, vsubq_u8(c, ka)));
        if (!lower_only) {
            r = vorrq_u8(r, vqtbl1q_u8(lut_alp, vsubq_u8(c, kA)));
        }
        return r;
    };

    std::size_t i = 0;
    for (; i + 16 <= out_len; i += 16) {
        const uint8x16x2_t pair = vld2q_u8(src + i * 2);
        const uint8x16_t rhi = map_hex(pair.val[0]);
        const uint8x16_t rlo = map_hex(pair.val[1]);
        min_raw = vminq_u8(min_raw, vminq_u8(rhi, rlo));
        const uint8x16_t hi = vsubq_u8(rhi, k1);
        const uint8x16_t lo = vsubq_u8(rlo, k1);
        vst1q_u8(dst + i, vorrq_u8(vshlq_n_u8(hi, 4), lo));
    }
    if (vminvq_u8(min_raw) == 0u) [[unlikely]] return false;
    const auto& tbl = lower_only ? HexDecodeLower : HexDecodeAny;
    for (; i < out_len; ++i) {
        const std::uint8_t hi = tbl[src[i * 2]];
        const std::uint8_t lo = tbl[src[i * 2 + 1]];
        if (((hi | lo) & 0xF0u) != 0) [[unlikely]] return false;
        dst[i] = static_cast<std::uint8_t>((hi << 4) | lo);
    }
    return true;
}

void base64_encode_simd(char* dst, const std::uint8_t* src, std::size_t full_triplets, bool url_safe) noexcept {
    const std::uint8_t* raw_tbl = url_safe ? kB64UrlTbl : kB64StdTbl;
    const uint8x16x4_t lut = {{
        vld1q_u8(raw_tbl + 0),
        vld1q_u8(raw_tbl + 16),
        vld1q_u8(raw_tbl + 32),
        vld1q_u8(raw_tbl + 48),
    }};
    const uint8x16_t mask3f = vdupq_n_u8(0x3Fu);

    std::size_t i = 0;
    for (; i + 16 <= full_triplets; i += 16) {
        const uint8x16x3_t in = vld3q_u8(src);
        const uint8x16_t a = in.val[0];
        const uint8x16_t b = in.val[1];
        const uint8x16_t c = in.val[2];
        const uint8x16_t i0 = vshrq_n_u8(a, 2);
        const uint8x16_t i1 = vandq_u8(vorrq_u8(vshlq_n_u8(a, 4), vshrq_n_u8(b, 4)), mask3f);
        const uint8x16_t i2 = vandq_u8(vorrq_u8(vshlq_n_u8(b, 2), vshrq_n_u8(c, 6)), mask3f);
        const uint8x16_t i3 = vandq_u8(c, mask3f);
        const uint8x16x4_t out = {{
            vqtbl4q_u8(lut, i0),
            vqtbl4q_u8(lut, i1),
            vqtbl4q_u8(lut, i2),
            vqtbl4q_u8(lut, i3),
        }};
        vst4q_u8(reinterpret_cast<std::uint8_t*>(dst), out);
        src += 48;
        dst += 64;
    }
    if (i + 8 <= full_triplets) {
        const uint8x8x3_t in = vld3_u8(src);
        const uint8x8_t a = in.val[0];
        const uint8x8_t b = in.val[1];
        const uint8x8_t c = in.val[2];
        const uint8x8_t m3f = vdup_n_u8(0x3Fu);
        const uint8x8_t i0 = vshr_n_u8(a, 2);
        const uint8x8_t i1 = vand_u8(vorr_u8(vshl_n_u8(a, 4), vshr_n_u8(b, 4)), m3f);
        const uint8x8_t i2 = vand_u8(vorr_u8(vshl_n_u8(b, 2), vshr_n_u8(c, 6)), m3f);
        const uint8x8_t i3 = vand_u8(c, m3f);
        const uint8x8x4_t out = {{
            vqtbl4_u8(lut, i0),
            vqtbl4_u8(lut, i1),
            vqtbl4_u8(lut, i2),
            vqtbl4_u8(lut, i3),
        }};
        vst4_u8(reinterpret_cast<std::uint8_t*>(dst), out);
        src += 24;
        dst += 32;
        i += 8;
    }
    const char* ctbl = reinterpret_cast<const char*>(raw_tbl);
    for (; i < full_triplets; ++i) {
        const std::uint32_t v = (std::uint32_t{src[0]} << 16) | (std::uint32_t{src[1]} << 8) | std::uint32_t{src[2]};
        dst[0] = ctbl[(v >> 18) & 0x3Fu];
        dst[1] = ctbl[(v >> 12) & 0x3Fu];
        dst[2] = ctbl[(v >> 6) & 0x3Fu];
        dst[3] = ctbl[v & 0x3Fu];
        src += 3;
        dst += 4;
    }
}

bool base64_decode_simd(std::uint8_t* dst, const std::uint8_t* src, std::size_t quads, bool url_safe) noexcept {
    const std::uint8_t* lo_ptr = url_safe ? kB64DecLo64Url.data() : kB64DecLo64Std.data();
    const uint8x16x4_t lut_lo = {{
        vld1q_u8(lo_ptr + 0),
        vld1q_u8(lo_ptr + 16),
        vld1q_u8(lo_ptr + 32),
        vld1q_u8(lo_ptr + 48),
    }};
    const uint8x16_t lut_hi = vld1q_u8(kB64DecHi16);
    const uint8x16_t k2B = vdupq_n_u8(0x2Bu);
    const uint8x16_t k6B = vdupq_n_u8(0x6Bu);
    const uint8x16_t k1 = vdupq_n_u8(1u);
    uint8x16_t min_raw = vdupq_n_u8(0xFFu);

    auto map_b64 = [&](uint8x16_t c) noexcept -> uint8x16_t {
        return vorrq_u8(vqtbl4q_u8(lut_lo, vsubq_u8(c, k2B)),
                        vqtbl1q_u8(lut_hi, vsubq_u8(c, k6B)));
    };

    std::size_t q = 0;
    for (; q + 16 <= quads; q += 16) {
        const uint8x16x4_t in = vld4q_u8(src);
        const uint8x16_t r0 = map_b64(in.val[0]);
        const uint8x16_t r1 = map_b64(in.val[1]);
        const uint8x16_t r2 = map_b64(in.val[2]);
        const uint8x16_t r3 = map_b64(in.val[3]);
        min_raw = vminq_u8(min_raw, vminq_u8(vminq_u8(r0, r1), vminq_u8(r2, r3)));
        const uint8x16_t v0 = vsubq_u8(r0, k1);
        const uint8x16_t v1 = vsubq_u8(r1, k1);
        const uint8x16_t v2 = vsubq_u8(r2, k1);
        const uint8x16_t v3 = vsubq_u8(r3, k1);
        const uint8x16x3_t out = {{
            vorrq_u8(vshlq_n_u8(v0, 2), vshrq_n_u8(v1, 4)),
            vorrq_u8(vshlq_n_u8(v1, 4), vshrq_n_u8(v2, 2)),
            vorrq_u8(vshlq_n_u8(v2, 6), v3),
        }};
        vst3q_u8(dst, out);
        src += 64;
        dst += 48;
    }
    if (vminvq_u8(min_raw) == 0u) [[unlikely]] return false;
    const auto& tbl = url_safe ? B64DecodeUrl : B64DecodeStd;
    for (; q < quads; ++q) {
        const std::uint8_t a = tbl[src[0]];
        const std::uint8_t b = tbl[src[1]];
        const std::uint8_t c = tbl[src[2]];
        const std::uint8_t d = tbl[src[3]];
        if (((a | b | c | d) & 0xC0u) != 0) [[unlikely]] return false;
        const std::uint32_t v = (std::uint32_t{a} << 18) | (std::uint32_t{b} << 12) |
                                (std::uint32_t{c} << 6) | std::uint32_t{d};
        dst[0] = static_cast<std::uint8_t>(v >> 16);
        dst[1] = static_cast<std::uint8_t>(v >> 8);
        dst[2] = static_cast<std::uint8_t>(v);
        src += 4;
        dst += 3;
    }
    return true;
}

std::size_t find_crlfcrlf_simd(const char* data, std::size_t len) noexcept {
    const auto* p = reinterpret_cast<const std::uint8_t*>(data);
    const uint8x16_t cr = vdupq_n_u8('\r');
    std::size_t i = 0;
    while (i + 19 <= len) {
        const uint8x16_t v0 = vld1q_u8(p + i);
        const uint8x16_t v2 = vld1q_u8(p + i + 2);
        const uint8x16_t eq = vandq_u8(vceqq_u8(v0, cr), vceqq_u8(v2, cr));
        const uint8x8_t packed = vshrn_n_u16(vreinterpretq_u16_u8(eq), 4);
        std::uint64_t mask = vget_lane_u64(vreinterpret_u64_u8(packed), 0);
        while (mask != 0) {
            const std::size_t bit = static_cast<std::size_t>(std::countr_zero(mask)) >> 2;
            const std::size_t pos = i + bit;
            if (p[pos + 1] == '\n' && p[pos + 3] == '\n') return pos;
            mask &= ~(0xFULL << (bit * 4));
        }
        i += 16;
    }
    for (; i + 4 <= len; ++i) {
        if (p[i] == '\r' && p[i + 1] == '\n' && p[i + 2] == '\r' && p[i + 3] == '\n') return i;
    }
    return std::string_view::npos;
}

std::size_t find_crlf_simd(const char* data, std::size_t len) noexcept {
    const auto* p = reinterpret_cast<const std::uint8_t*>(data);
    const uint8x16_t cr = vdupq_n_u8('\r');
    std::size_t i = 0;
    while (i + 17 <= len) {
        const uint8x16_t v = vld1q_u8(p + i);
        const uint8x16_t eq = vceqq_u8(v, cr);
        const uint8x8_t packed = vshrn_n_u16(vreinterpretq_u16_u8(eq), 4);
        std::uint64_t mask = vget_lane_u64(vreinterpret_u64_u8(packed), 0);
        while (mask != 0) {
            const std::size_t bit = static_cast<std::size_t>(std::countr_zero(mask)) >> 2;
            const std::size_t pos = i + bit;
            if (pos + 1 < len && p[pos + 1] == '\n') return pos;
            mask &= ~(0xFULL << (bit * 4));
        }
        i += 16;
    }
    for (; i + 2 <= len; ++i) {
        if (p[i] == '\r' && p[i + 1] == '\n') return i;
    }
    return std::string_view::npos;
}

#elif (defined(__x86_64__) || defined(_M_X64)) && defined(__SSSE3__)

#if defined(__clang__) || defined(__GNUC__)
template <bool RejectNul>
__attribute__((target("avx2")))
bool validate_utf8_avx2(std::span<const std::uint8_t> data) noexcept {
    const std::uint8_t* ptr = data.data();
    std::size_t rem = data.size();

    // Fast 64-byte ASCII prefix bypass BEFORE loading the 9 YMM LUT constants
    const __m256i zero = _mm256_setzero_si256();
    while (rem >= 64) {
        const __m256i a = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr));
        const __m256i b = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr + 32));
        if constexpr (RejectNul) {
            if (_mm256_movemask_epi8(_mm256_cmpeq_epi8(_mm256_min_epu8(a, b), zero)) != 0) return false;
        }
        if (_mm256_movemask_epi8(_mm256_or_si256(a, b)) == 0) {
            ptr += 64;
            rem -= 64;
            continue;
        }
        break;
    }
    if (rem < 64) {
        if (try_ascii_swar_short<RejectNul>(ptr, rem)) [[likely]] return true;
    }

    const __m256i t1_hi = _mm256_broadcastsi128_si256(_mm_load_si128(reinterpret_cast<const __m128i*>(kUtf8T1Hi)));
    const __m256i t1_lo = _mm256_broadcastsi128_si256(_mm_load_si128(reinterpret_cast<const __m128i*>(kUtf8T1Lo)));
    const __m256i t2_hi = _mm256_broadcastsi128_si256(_mm_load_si128(reinterpret_cast<const __m128i*>(kUtf8T2Hi)));
    const __m256i inc_mask = _mm256_set_m128i(
        _mm_load_si128(reinterpret_cast<const __m128i*>(kUtf8IncompleteMask)), _mm_set1_epi8(-1));
    const __m256i lo_nib_mask = _mm256_set1_epi8(0x0F);
    const __m256i kDF = _mm256_set1_epi8(static_cast<char>(0xDF));
    const __m256i kEF = _mm256_set1_epi8(static_cast<char>(0xEF));
    const __m256i k02 = _mm256_set1_epi8(0x02);

    __m256i prev = zero;
    __m256i err = zero;

    #define AVX2_CHECK32(P, C, EOUT)                                                                 \
        do {                                                                                         \
            const __m256i hi_lo_ = _mm256_permute2x128_si256((P), (C), 0x21);                        \
            const __m256i prev1_ = _mm256_alignr_epi8((C), hi_lo_, 15);                              \
            const __m256i prev2_ = _mm256_alignr_epi8((C), hi_lo_, 14);                              \
            const __m256i prev3_ = _mm256_alignr_epi8((C), hi_lo_, 13);                              \
            const __m256i p1_hi_ = _mm256_and_si256(_mm256_srli_epi16(prev1_, 4), lo_nib_mask);      \
            const __m256i p1_lo_ = _mm256_and_si256(prev1_, lo_nib_mask);                            \
            const __m256i c_hi_  = _mm256_and_si256(_mm256_srli_epi16((C), 4), lo_nib_mask);         \
            const __m256i sc_ = _mm256_and_si256(                                                    \
                _mm256_and_si256(_mm256_shuffle_epi8(t1_hi, p1_hi_), _mm256_shuffle_epi8(t1_lo, p1_lo_)), \
                _mm256_shuffle_epi8(t2_hi, c_hi_));                                                  \
            const __m256i is23_ = _mm256_or_si256(_mm256_subs_epu8(prev2_, kDF), _mm256_subs_epu8(prev3_, kEF)); \
            const __m256i must23_ = _mm256_andnot_si256(_mm256_cmpeq_epi8(is23_, zero), k02);        \
            (EOUT) = _mm256_xor_si256(sc_, must23_);                                                 \
        } while (0)

    // 128-byte (4x32B) unrolled adaptive ASCII/UTF-8 main loop (eliminates per-64B movemask on CJK runs)
    bool ascii_hint = false;
    while (rem >= 128) {
        const __m256i v0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr));
        const __m256i v1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr + 32));
        const __m256i v2 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr + 64));
        const __m256i v3 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr + 96));
        if constexpr (RejectNul) {
            const __m256i mn = _mm256_min_epu8(_mm256_min_epu8(v0, v1), _mm256_min_epu8(v2, v3));
            err = _mm256_or_si256(err, _mm256_cmpeq_epi8(mn, zero));
        }
        if (ascii_hint) [[unlikely]] {
            const __m256i u = _mm256_or_si256(_mm256_or_si256(v0, v1), _mm256_or_si256(v2, v3));
            if (_mm256_movemask_epi8(u) == 0) {
                err = _mm256_or_si256(err, _mm256_subs_epu8(prev, inc_mask));
                prev = v3;
                ptr += 128;
                rem -= 128;
                continue;
            }
            ascii_hint = false;
        }
        __m256i e0, e1, e2, e3;
        AVX2_CHECK32(prev, v0, e0);
        AVX2_CHECK32(v0, v1, e1);
        AVX2_CHECK32(v1, v2, e2);
        AVX2_CHECK32(v2, v3, e3);
        err = _mm256_or_si256(err, _mm256_or_si256(_mm256_or_si256(e0, e1), _mm256_or_si256(e2, e3)));
        prev = v3;
        ptr += 128;
        rem -= 128;
        if (((rem & 3968uz) == 0uz) && _mm256_movemask_epi8(v3) == 0) [[unlikely]] {
            ascii_hint = true;
        }
    }

    while (rem >= 64) {
        const __m256i v0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr));
        const __m256i v1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr + 32));
        if constexpr (RejectNul) {
            err = _mm256_or_si256(err, _mm256_cmpeq_epi8(_mm256_min_epu8(v0, v1), zero));
        }
        if (_mm256_movemask_epi8(_mm256_or_si256(v0, v1)) == 0) {
            err = _mm256_or_si256(err, _mm256_subs_epu8(prev, inc_mask));
        } else {
            __m256i e0, e1;
            AVX2_CHECK32(prev, v0, e0);
            AVX2_CHECK32(v0, v1, e1);
            err = _mm256_or_si256(err, _mm256_or_si256(e0, e1));
        }
        prev = v1;
        ptr += 64;
        rem -= 64;
    }

    if (rem >= 32) {
        const __m256i v0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr));
        if constexpr (RejectNul) {
            err = _mm256_or_si256(err, _mm256_cmpeq_epi8(v0, zero));
        }
        if (_mm256_movemask_epi8(v0) == 0) {
            err = _mm256_or_si256(err, _mm256_subs_epu8(prev, inc_mask));
        } else {
            __m256i e0;
            AVX2_CHECK32(prev, v0, e0);
            err = _mm256_or_si256(err, e0);
        }
        prev = v0;
        ptr += 32;
        rem -= 32;
    }

    if (rem > 0) {
        alignas(32) std::uint8_t tail[32];
        std::memset(tail, RejectNul ? 0x20 : 0x00, 32);
        std::memcpy(tail, ptr, rem);
        const __m256i v0 = _mm256_load_si256(reinterpret_cast<const __m256i*>(tail));
        if constexpr (RejectNul) {
            err = _mm256_or_si256(err, _mm256_cmpeq_epi8(v0, zero));
        }
        __m256i e0;
        AVX2_CHECK32(prev, v0, e0);
        err = _mm256_or_si256(err, e0);
        prev = v0;
    }
    #undef AVX2_CHECK32

    err = _mm256_or_si256(err, _mm256_subs_epu8(prev, inc_mask));
    return _mm256_testz_si256(err, err) != 0;
}

__attribute__((target("avx512f,avx512bw"), always_inline))
inline __m512i utf8_prev_avx512(__m512i prev, __m512i curr, unsigned n) noexcept {
    __m512i pred = _mm512_castsi128_si512(_mm512_extracti32x4_epi32(prev, 3));
    pred = _mm512_inserti32x4(pred, _mm512_extracti32x4_epi32(curr, 0), 1);
    pred = _mm512_inserti32x4(pred, _mm512_extracti32x4_epi32(curr, 1), 2);
    pred = _mm512_inserti32x4(pred, _mm512_extracti32x4_epi32(curr, 2), 3);
    if (n == 1) {
        return _mm512_mask_blend_epi8(0x0001000100010001ULL, _mm512_bslli_epi128(curr, 1),
                                      _mm512_bsrli_epi128(pred, 15));
    }
    if (n == 2) {
        return _mm512_mask_blend_epi8(0x0003000300030003ULL, _mm512_bslli_epi128(curr, 2),
                                      _mm512_bsrli_epi128(pred, 14));
    }
    return _mm512_mask_blend_epi8(0x0007000700070007ULL, _mm512_bslli_epi128(curr, 3),
                                  _mm512_bsrli_epi128(pred, 13));
}

__attribute__((target("avx512f,avx512bw"), always_inline))
inline __m512i utf8_check64_avx512(__m512i prev, __m512i curr, __m512i t1_hi, __m512i t1_lo,
                                   __m512i t2_hi, __m512i lo_nib, __m512i kDF, __m512i kEF,
                                   __m512i k02) noexcept {
    const __m512i prev1 = utf8_prev_avx512(prev, curr, 1);
    const __m512i prev2 = utf8_prev_avx512(prev, curr, 2);
    const __m512i prev3 = utf8_prev_avx512(prev, curr, 3);
    const __m512i p1_hi = _mm512_and_si512(_mm512_srli_epi16(prev1, 4), lo_nib);
    const __m512i p1_lo = _mm512_and_si512(prev1, lo_nib);
    const __m512i c_hi = _mm512_and_si512(_mm512_srli_epi16(curr, 4), lo_nib);
    const __m512i sc = _mm512_and_si512(
        _mm512_and_si512(_mm512_shuffle_epi8(t1_hi, p1_hi), _mm512_shuffle_epi8(t1_lo, p1_lo)),
        _mm512_shuffle_epi8(t2_hi, c_hi));
    const __m512i is23 = _mm512_or_si512(_mm512_subs_epu8(prev2, kDF), _mm512_subs_epu8(prev3, kEF));
    const __m512i must23 = _mm512_maskz_mov_epi8(_mm512_test_epi8_mask(is23, is23), k02);
    return _mm512_xor_si512(sc, must23);
}

template <bool RejectNul>
__attribute__((target("avx512f,avx512bw")))
bool validate_utf8_avx512(std::span<const std::uint8_t> data) noexcept {
    const std::uint8_t* ptr = data.data();
    std::size_t rem = data.size();

    while (rem >= 128) {
        const __m512i a = _mm512_loadu_si512(ptr);
        const __m512i b = _mm512_loadu_si512(ptr + 64);
        if constexpr (RejectNul) {
            if (_mm512_cmpeq_epi8_mask(_mm512_min_epu8(a, b), _mm512_setzero_si512()) != 0) {
                _mm256_zeroupper();
                return false;
            }
        }
        if ((_mm512_movepi8_mask(a) | _mm512_movepi8_mask(b)) == 0) {
            ptr += 128;
            rem -= 128;
            continue;
        }
        break;
    }
    if (rem < 64) {
        _mm256_zeroupper();
        if (try_ascii_swar_short<RejectNul>(ptr, rem)) [[likely]] return true;
    }

    const __m512i zero = _mm512_setzero_si512();
    const __m512i t1_hi = _mm512_broadcast_i32x4(_mm_load_si128(reinterpret_cast<const __m128i*>(kUtf8T1Hi)));
    const __m512i t1_lo = _mm512_broadcast_i32x4(_mm_load_si128(reinterpret_cast<const __m128i*>(kUtf8T1Lo)));
    const __m512i t2_hi = _mm512_broadcast_i32x4(_mm_load_si128(reinterpret_cast<const __m128i*>(kUtf8T2Hi)));
    __m512i inc_mask = _mm512_set1_epi8(static_cast<char>(0xFF));
    inc_mask = _mm512_inserti32x4(inc_mask, _mm_load_si128(reinterpret_cast<const __m128i*>(kUtf8IncompleteMask)), 3);
    const __m512i lo_nib = _mm512_set1_epi8(0x0F);
    const __m512i kDF = _mm512_set1_epi8(static_cast<char>(0xDF));
    const __m512i kEF = _mm512_set1_epi8(static_cast<char>(0xEF));
    const __m512i k02 = _mm512_set1_epi8(0x02);

    __m512i prev = zero;
    __m512i err = zero;
    bool ascii_hint = false;
    while (rem >= 128) {
        const __m512i v0 = _mm512_loadu_si512(ptr);
        const __m512i v1 = _mm512_loadu_si512(ptr + 64);
        if constexpr (RejectNul) {
            err = _mm512_or_si512(err, _mm512_movm_epi8(_mm512_cmpeq_epi8_mask(v0, zero)));
            err = _mm512_or_si512(err, _mm512_movm_epi8(_mm512_cmpeq_epi8_mask(v1, zero)));
        }
        if (ascii_hint) [[unlikely]] {
            if ((_mm512_movepi8_mask(v0) | _mm512_movepi8_mask(v1)) == 0) {
                err = _mm512_or_si512(err, _mm512_subs_epu8(prev, inc_mask));
                prev = v1;
                ptr += 128;
                rem -= 128;
                continue;
            }
            ascii_hint = false;
        }
        err = _mm512_or_si512(err, utf8_check64_avx512(prev, v0, t1_hi, t1_lo, t2_hi, lo_nib, kDF, kEF, k02));
        err = _mm512_or_si512(err, utf8_check64_avx512(v0, v1, t1_hi, t1_lo, t2_hi, lo_nib, kDF, kEF, k02));
        prev = v1;
        ptr += 128;
        rem -= 128;
        if (((rem & 3968uz) == 0uz) && _mm512_movepi8_mask(v1) == 0) [[unlikely]] {
            ascii_hint = true;
        }
    }

    while (rem >= 64) {
        const __m512i v0 = _mm512_loadu_si512(ptr);
        if constexpr (RejectNul) {
            err = _mm512_or_si512(err, _mm512_movm_epi8(_mm512_cmpeq_epi8_mask(v0, zero)));
        }
        if (_mm512_movepi8_mask(v0) == 0) {
            err = _mm512_or_si512(err, _mm512_subs_epu8(prev, inc_mask));
        } else {
            err = _mm512_or_si512(err, utf8_check64_avx512(prev, v0, t1_hi, t1_lo, t2_hi, lo_nib, kDF, kEF, k02));
        }
        prev = v0;
        ptr += 64;
        rem -= 64;
    }

    if (rem > 0) {
        alignas(64) std::uint8_t tail[64];
        std::memset(tail, RejectNul ? 0x20 : 0x00, 64);
        std::memcpy(tail, ptr, rem);
        const __m512i v0 = _mm512_load_si512(tail);
        if constexpr (RejectNul) {
            err = _mm512_or_si512(err, _mm512_movm_epi8(_mm512_cmpeq_epi8_mask(v0, zero)));
        }
        err = _mm512_or_si512(err, utf8_check64_avx512(prev, v0, t1_hi, t1_lo, t2_hi, lo_nib, kDF, kEF, k02));
        prev = v0;
    }

    err = _mm512_or_si512(err, _mm512_subs_epu8(prev, inc_mask));
    const bool ok = _mm512_test_epi8_mask(err, err) == 0;
    _mm256_zeroupper();
    return ok;
}

__attribute__((target("avx2")))
void to_lower_hex_avx2(char* dst, const std::uint8_t* src, std::size_t n) noexcept {
    const __m256i lut = _mm256_broadcastsi128_si256(_mm_load_si128(reinterpret_cast<const __m128i*>(kHexDigitsLut)));
    const __m256i mask = _mm256_set1_epi8(0x0F);
    std::size_t i = 0;
    for (; i + 32 <= n; i += 32) {
        const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src + i));
        const __m256i hi = _mm256_shuffle_epi8(lut, _mm256_and_si256(_mm256_srli_epi16(v, 4), mask));
        const __m256i lo = _mm256_shuffle_epi8(lut, _mm256_and_si256(v, mask));
        const __m256i u0 = _mm256_unpacklo_epi8(hi, lo);
        const __m256i u1 = _mm256_unpackhi_epi8(hi, lo);
        const __m256i out0 = _mm256_permute2x128_si256(u0, u1, 0x20);
        const __m256i out1 = _mm256_permute2x128_si256(u0, u1, 0x31);
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + i * 2), out0);
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + i * 2 + 32), out1);
    }
    for (; i < n; ++i) {
        const std::uint16_t pair = HexPairLut[src[i]];
        std::memcpy(dst + i * 2, &pair, 2);
    }
}

__attribute__((target("avx512f,avx512bw")))
void to_lower_hex_avx512(char* dst, const std::uint8_t* src, std::size_t n) noexcept {
    const __m512i lut = _mm512_broadcast_i32x4(_mm_load_si128(reinterpret_cast<const __m128i*>(kHexDigitsLut)));
    const __m512i mask = _mm512_set1_epi8(0x0F);
    const __m512i idx0 = _mm512_setr_epi64(0, 1, 8, 9, 2, 3, 10, 11);
    const __m512i idx1 = _mm512_setr_epi64(4, 5, 12, 13, 6, 7, 14, 15);
    std::size_t i = 0;
    for (; i + 64 <= n; i += 64) {
        const __m512i v = _mm512_loadu_si512(src + i);
        const __m512i hi = _mm512_shuffle_epi8(lut, _mm512_and_si512(_mm512_srli_epi16(v, 4), mask));
        const __m512i lo = _mm512_shuffle_epi8(lut, _mm512_and_si512(v, mask));
        const __m512i u0 = _mm512_unpacklo_epi8(hi, lo);
        const __m512i u1 = _mm512_unpackhi_epi8(hi, lo);
        const __m512i out0 = _mm512_permutex2var_epi64(u0, idx0, u1);
        const __m512i out1 = _mm512_permutex2var_epi64(u0, idx1, u1);
        _mm512_storeu_si512(dst + i * 2, out0);
        _mm512_storeu_si512(dst + i * 2 + 64, out1);
    }
    _mm256_zeroupper();
    if (n - i >= 32) {
        to_lower_hex_avx2(dst + i * 2, src + i, n - i);
        return;
    }
    for (; i < n; ++i) {
        const std::uint16_t pair = HexPairLut[src[i]];
        std::memcpy(dst + i * 2, &pair, 2);
    }
}
#endif

template <bool RejectNul>
bool validate_utf8_x86(std::span<const std::uint8_t> data) noexcept {
#if defined(__clang__) || defined(__GNUC__)
    if (data.size() >= 64) {
        static const bool has_avx512bw = []() noexcept -> bool {
            unsigned eax = 0, ebx = 0, ecx = 0, edx = 0;
            if (__get_cpuid(0, &eax, &ebx, &ecx, &edx) &&
                ebx == 0x68747541u && edx == 0x69746e65u && ecx == 0x444d4163u) {
                return false;
            }
            __builtin_cpu_init();
            return __builtin_cpu_supports("avx512f") != 0 && __builtin_cpu_supports("avx512bw") != 0;
        }();
        static const bool has_avx2 = []() noexcept -> bool {
            __builtin_cpu_init();
            return __builtin_cpu_supports("avx2") != 0;
        }();
        if (has_avx512bw) return validate_utf8_avx512<RejectNul>(data);
        if (has_avx2) return validate_utf8_avx2<RejectNul>(data);
    }
#endif
    const std::uint8_t* ptr = data.data();
    std::size_t rem = data.size();

    const __m128i t1_hi = _mm_load_si128(reinterpret_cast<const __m128i*>(kUtf8T1Hi));
    const __m128i t1_lo = _mm_load_si128(reinterpret_cast<const __m128i*>(kUtf8T1Lo));
    const __m128i t2_hi = _mm_load_si128(reinterpret_cast<const __m128i*>(kUtf8T2Hi));
    const __m128i inc_mask = _mm_load_si128(reinterpret_cast<const __m128i*>(kUtf8IncompleteMask));
    const __m128i lo_nib_mask = _mm_set1_epi8(0x0F);
    const __m128i kDF = _mm_set1_epi8(static_cast<char>(0xDF));
    const __m128i kEF = _mm_set1_epi8(static_cast<char>(0xEF));
    const __m128i k02 = _mm_set1_epi8(0x02);
    const __m128i zero = _mm_setzero_si128();

    __m128i prev = zero;
    __m128i err = zero;

    auto check_utf8_raw = [&](__m128i p, __m128i curr) noexcept -> __m128i {
        const __m128i prev1 = _mm_alignr_epi8(curr, p, 15);
        const __m128i prev2 = _mm_alignr_epi8(curr, p, 14);
        const __m128i prev3 = _mm_alignr_epi8(curr, p, 13);

        const __m128i p1_hi = _mm_and_si128(_mm_srli_epi16(prev1, 4), lo_nib_mask);
        const __m128i p1_lo = _mm_and_si128(prev1, lo_nib_mask);
        const __m128i c_hi  = _mm_and_si128(_mm_srli_epi16(curr, 4), lo_nib_mask);

        const __m128i sc = _mm_and_si128(
            _mm_and_si128(_mm_shuffle_epi8(t1_hi, p1_hi), _mm_shuffle_epi8(t1_lo, p1_lo)),
            _mm_shuffle_epi8(t2_hi, c_hi));
        const __m128i is23 = _mm_or_si128(_mm_subs_epu8(prev2, kDF), _mm_subs_epu8(prev3, kEF));
        const __m128i must23 = _mm_andnot_si128(_mm_cmpeq_epi8(is23, zero), k02);
        return _mm_xor_si128(sc, must23);
    };

    auto check_block = [&](__m128i curr) noexcept {
        if constexpr (RejectNul) {
            err = _mm_or_si128(err, _mm_cmpeq_epi8(curr, zero));
        }
        if (_mm_movemask_epi8(curr) == 0) {
            err = _mm_or_si128(err, _mm_subs_epu8(prev, inc_mask));
            prev = curr;
            return;
        }
        err = _mm_or_si128(err, check_utf8_raw(prev, curr));
        prev = curr;
    };

    while (rem >= 64) {
        const __m128i v0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(ptr));
        const __m128i v1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(ptr + 16));
        const __m128i v2 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(ptr + 32));
        const __m128i v3 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(ptr + 48));
        if constexpr (RejectNul) {
            err = _mm_or_si128(err, _mm_cmpeq_epi8(_mm_min_epu8(_mm_min_epu8(v0, v1), _mm_min_epu8(v2, v3)), zero));
        }
        if (_mm_movemask_epi8(_mm_or_si128(_mm_or_si128(v0, v1), _mm_or_si128(v2, v3))) == 0) {
            err = _mm_or_si128(err, _mm_subs_epu8(prev, inc_mask));
        } else {
            const __m128i e0 = check_utf8_raw(prev, v0);
            const __m128i e1 = check_utf8_raw(v0, v1);
            const __m128i e2 = check_utf8_raw(v1, v2);
            const __m128i e3 = check_utf8_raw(v2, v3);
            err = _mm_or_si128(err, _mm_or_si128(_mm_or_si128(e0, e1), _mm_or_si128(e2, e3)));
        }
        prev = v3;
        ptr += 64;
        rem -= 64;
    }

    while (rem >= 16) {
        check_block(_mm_loadu_si128(reinterpret_cast<const __m128i*>(ptr)));
        ptr += 16;
        rem -= 16;
    }

    if (rem > 0) {
        alignas(16) std::uint8_t tail[16];
        std::memset(tail, RejectNul ? 0x20 : 0x00, 16);
        std::memcpy(tail, ptr, rem);
        check_block(_mm_load_si128(reinterpret_cast<const __m128i*>(tail)));
    }
    err = _mm_or_si128(err, _mm_subs_epu8(prev, inc_mask));
    return _mm_movemask_epi8(_mm_cmpeq_epi8(err, zero)) == 0xFFFF;
}

bool validate_utf8_simd(std::span<const std::uint8_t> data) noexcept {
    return validate_utf8_x86<false>(data);
}

bool validate_utf8_no_nul_simd(std::span<const std::uint8_t> data) noexcept {
    return validate_utf8_x86<true>(data);
}

void to_lower_hex_simd(char* dst, const std::uint8_t* src, std::size_t n) noexcept {
#if defined(__clang__) || defined(__GNUC__)
    if (n >= 32) {
        static const bool has_avx512bw = []() noexcept -> bool {
            unsigned eax = 0, ebx = 0, ecx = 0, edx = 0;
            if (__get_cpuid(0, &eax, &ebx, &ecx, &edx) &&
                ebx == 0x68747541u && edx == 0x69746e65u && ecx == 0x444d4163u) {
                return false;
            }
            __builtin_cpu_init();
            return __builtin_cpu_supports("avx512f") != 0 && __builtin_cpu_supports("avx512bw") != 0;
        }();
        static const bool has_avx2 = []() noexcept -> bool {
            __builtin_cpu_init();
            return __builtin_cpu_supports("avx2") != 0;
        }();
        if (n >= 128 && has_avx512bw) { to_lower_hex_avx512(dst, src, n); return; }
        if (has_avx2) { to_lower_hex_avx2(dst, src, n); return; }
    }
#endif
    const __m128i lut = _mm_load_si128(reinterpret_cast<const __m128i*>(kHexDigitsLut));
    const __m128i mask = _mm_set1_epi8(0x0F);
    std::size_t i = 0;
    for (; i + 16 <= n; i += 16) {
        const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + i));
        const __m128i hi = _mm_shuffle_epi8(lut, _mm_and_si128(_mm_srli_epi16(v, 4), mask));
        const __m128i lo = _mm_shuffle_epi8(lut, _mm_and_si128(v, mask));
        const __m128i out0 = _mm_unpacklo_epi8(hi, lo);
        const __m128i out1 = _mm_unpackhi_epi8(hi, lo);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + i * 2), out0);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + i * 2 + 16), out1);
    }
    for (; i < n; ++i) {
        const std::uint16_t pair = HexPairLut[src[i]];
        std::memcpy(dst + i * 2, &pair, 2);
    }
}

__attribute__((target("avx2")))
static bool hex_blocks_avx2(std::uint8_t* dst, const std::uint8_t* src, std::size_t n, bool lower_only) noexcept {
    for (std::size_t i = 0; i < n; i += 16) {
        const auto v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src + 2 * i));
        const auto d = _mm256_sub_epi8(v, _mm256_set1_epi8('0'));
        const auto f = _mm256_sub_epi8(lower_only ? v : v | _mm256_set1_epi8(32), _mm256_set1_epi8('a'));
        const auto digit = _mm256_cmpeq_epi8(_mm256_min_epu8(d, _mm256_set1_epi8(9)), d);
        const auto alpha = _mm256_cmpeq_epi8(_mm256_min_epu8(f, _mm256_set1_epi8(5)), f);
        if (_mm256_movemask_epi8(alpha | digit) != -1) return false;
        const auto nib = _mm256_blendv_epi8(d, _mm256_add_epi8(f, _mm256_set1_epi8(10)), alpha);
        const auto words = _mm256_maddubs_epi16(nib, _mm256_set1_epi16(0x0110));
        const auto out = _mm_packus_epi16(_mm256_castsi256_si128(words), _mm256_extracti128_si256(words, 1));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + i), out);
    }
    return true;
}

__attribute__((target("avx512f,avx512bw")))
static bool hex_blocks_avx512(std::uint8_t* dst, const std::uint8_t* src, std::size_t n, bool lower_only) noexcept {
    const auto k0 = _mm512_set1_epi8('0');
    const auto ka = _mm512_set1_epi8('a');
    const auto k9 = _mm512_set1_epi8(9);
    const auto k5 = _mm512_set1_epi8(5);
    const auto k32 = _mm512_set1_epi8(32);
    const auto k10 = _mm512_set1_epi8(10);
    const auto kPack = _mm512_set1_epi16(0x0110);
    for (std::size_t i = 0; i < n; i += 32) {
        const auto v = _mm512_loadu_si512(src + 2 * i);
        const auto d = _mm512_sub_epi8(v, k0);
        const auto f = _mm512_sub_epi8(lower_only ? v : _mm512_or_si512(v, k32), ka);
        const auto digit = _mm512_cmpeq_epi8_mask(_mm512_min_epu8(d, k9), d);
        const auto alpha = _mm512_cmpeq_epi8_mask(_mm512_min_epu8(f, k5), f);
        if ((digit | alpha) != ~__mmask64{0}) {
            _mm256_zeroupper();
            return false;
        }
        const auto nib = _mm512_mask_blend_epi8(alpha, d, _mm512_add_epi8(f, k10));
        const auto words = _mm512_maddubs_epi16(nib, kPack);
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + i), _mm512_cvtepi16_epi8(words));
    }
    _mm256_zeroupper();
    return true;
}

bool from_hex_simd(std::uint8_t* dst, const std::uint8_t* src, std::size_t out_len, bool lower_only) noexcept {
    const __m128i kOff0 = _mm_set1_epi8(static_cast<char>('0' + 128));
    const __m128i kOffa = _mm_set1_epi8(static_cast<char>('a' + 128));
    const __m128i kOffA = _mm_set1_epi8(static_cast<char>('A' + 128));
    const __m128i kLim10 = _mm_set1_epi8(static_cast<char>(10 - 128));
    const __m128i kLim6 = _mm_set1_epi8(static_cast<char>(6 - 128));
    const __m128i k0 = _mm_set1_epi8('0');
    const __m128i ka10 = _mm_set1_epi8('a' - 10);
    const __m128i kA10 = _mm_set1_epi8('A' - 10);
    const __m128i kPackNib = _mm_set1_epi16(0x0110);

    std::size_t i = 0;
    if (out_len >= 32) {
        static const bool has_avx512bw = []() noexcept -> bool {
            unsigned eax = 0, ebx = 0, ecx = 0, edx = 0;
            if (__get_cpuid(0, &eax, &ebx, &ecx, &edx) &&
                ebx == 0x68747541u && edx == 0x69746e65u && ecx == 0x444d4163u) {
                return false;
            }
            __builtin_cpu_init();
            return __builtin_cpu_supports("avx512f") != 0 && __builtin_cpu_supports("avx512bw") != 0;
        }();
        if (has_avx512bw) {
            i = out_len & ~std::size_t{31};
            if (!hex_blocks_avx512(dst, src, i, lower_only)) return false;
        }
    }
    if (out_len - i >= 16 && has_avx2()) {
        const std::size_t n = (out_len - i) & ~std::size_t{15};
        if (!hex_blocks_avx2(dst + i, src + 2 * i, n, lower_only)) return false;
        i += n;
    }
    for (; i + 8 <= out_len; i += 8) {
        const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + i * 2));
        const __m128i is_dig = _mm_cmpgt_epi8(kLim10, _mm_sub_epi8(v, kOff0));
        const __m128i is_lo = _mm_cmpgt_epi8(kLim6, _mm_sub_epi8(v, kOffa));
        __m128i valid = _mm_or_si128(is_dig, is_lo);
        __m128i nib = _mm_or_si128(_mm_and_si128(is_dig, _mm_sub_epi8(v, k0)),
                                   _mm_and_si128(is_lo, _mm_sub_epi8(v, ka10)));
        if (!lower_only) {
            const __m128i is_hi = _mm_cmpgt_epi8(kLim6, _mm_sub_epi8(v, kOffA));
            valid = _mm_or_si128(valid, is_hi);
            nib = _mm_or_si128(nib, _mm_and_si128(is_hi, _mm_sub_epi8(v, kA10)));
        }
        if (_mm_movemask_epi8(valid) != 0xFFFF) [[unlikely]] return false;
        const __m128i bytes16 = _mm_maddubs_epi16(nib, kPackNib);
        const __m128i packed = _mm_packus_epi16(bytes16, bytes16);
        _mm_storel_epi64(reinterpret_cast<__m128i*>(dst + i), packed);
    }
    const auto& tbl = lower_only ? HexDecodeLower : HexDecodeAny;
    for (; i < out_len; ++i) {
        const std::uint8_t hi = tbl[src[i * 2]];
        const std::uint8_t lo = tbl[src[i * 2 + 1]];
        if (((hi | lo) & 0xF0u) != 0) [[unlikely]] return false;
        dst[i] = static_cast<std::uint8_t>((hi << 4) | lo);
    }
    return true;
}

__attribute__((target("avx2")))
static void base64_encode_blocks_avx2(char* dst, const std::uint8_t* src, std::size_t triplets, bool url_safe) noexcept {
    // Overlap the two 16-byte input loads by eight bytes. Lane 1 starts
    // at input byte 12, so even the final 24-byte block has no overread.
    const auto shuf = _mm256_setr_epi8(
        1,0,2,1,4,3,5,4,7,6,8,7,10,9,11,10,
        5,4,6,5,8,7,9,8,11,10,12,11,14,13,15,14);
    const auto mask0 = _mm256_set1_epi32(0x0FC0FC00);
    const auto mul0 = _mm256_set1_epi32(0x04000040);
    const auto mask1 = _mm256_set1_epi32(0x003F03F0);
    const auto mul1 = _mm256_set1_epi32(0x01000010);
    const auto k51 = _mm256_set1_epi8(51);
    const auto k26 = _mm256_set1_epi8(26);
    const auto k13 = _mm256_set1_epi8(13);
    const auto lut = _mm256_broadcastsi128_si256(url_safe
        ? _mm_setr_epi8(71,-4,-4,-4,-4,-4,-4,-4,-4,-4,-4,-17,32,65,0,0)
        : _mm_setr_epi8(71,-4,-4,-4,-4,-4,-4,-4,-4,-4,-4,-19,-16,65,0,0));
    for (std::size_t q = 0; q < triplets; q += 8) {
        const auto lo = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src));
        auto hi = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + 8));
        // Force the second load to materialize in an XMM register. The
        // memory-form VINSERTI128 faulted at an exact guard-page boundary
        // on the Haswell compatibility emulator despite its m128 operand.
        asm volatile("" : "+x"(hi));
        const auto in = _mm256_shuffle_epi8(_mm256_inserti128_si256(_mm256_castsi128_si256(lo), hi, 1), shuf);
        const auto t0 = _mm256_mulhi_epu16(_mm256_and_si256(in, mask0), mul0);
        const auto t1 = _mm256_mullo_epi16(_mm256_and_si256(in, mask1), mul1);
        const auto idx = _mm256_or_si256(t0, t1);
        const auto res = _mm256_subs_epu8(idx, k51);
        const auto less = _mm256_cmpgt_epi8(k26, idx);
        const auto lut_idx = _mm256_or_si256(res, _mm256_and_si256(less, k13));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst), _mm256_add_epi8(idx, _mm256_shuffle_epi8(lut, lut_idx)));
        src += 24;
        dst += 32;
    }
}

__attribute__((target("avx512f,avx512bw,avx512vbmi")))
static void base64_encode_blocks_avx512(char* dst, const std::uint8_t* src, std::size_t triplets, bool url_safe) noexcept {
    // 48 input bytes expand to 64 six-bit indices. The masked load never
    // reads past the exact 48-byte block, including at a guard-page edge.
    alignas(64) static constexpr std::uint8_t expand_bytes[64] = {
        1, 0, 2, 1, 4, 3, 5, 4, 7, 6, 8, 7, 10, 9, 11, 10,
        13, 12, 14, 13, 16, 15, 17, 16, 19, 18, 20, 19, 22, 21, 23, 22,
        25, 24, 26, 25, 28, 27, 29, 28, 31, 30, 32, 31, 34, 33, 35, 34,
        37, 36, 38, 37, 40, 39, 41, 40, 43, 42, 44, 43, 46, 45, 47, 46};
    const auto expand = _mm512_load_si512(expand_bytes);
    const auto mask0 = _mm512_set1_epi32(0x0FC0FC00);
    const auto mul0 = _mm512_set1_epi32(0x04000040);
    const auto mask1 = _mm512_set1_epi32(0x003F03F0);
    const auto mul1 = _mm512_set1_epi32(0x01000010);
    const auto k51 = _mm512_set1_epi8(51);
    const auto k26 = _mm512_set1_epi8(26);
    const auto k13 = _mm512_set1_epi8(13);
    const auto lut = _mm512_broadcast_i32x4(url_safe
        ? _mm_setr_epi8(71, -4, -4, -4, -4, -4, -4, -4, -4, -4, -4, -17, 32, 65, 0, 0)
        : _mm_setr_epi8(71, -4, -4, -4, -4, -4, -4, -4, -4, -4, -4, -19, -16, 65, 0, 0));
    for (std::size_t q = 0; q < triplets; q += 16) {
        const auto raw = _mm512_maskz_loadu_epi8(0x0000FFFFFFFFFFFFULL, src);
        const auto in = _mm512_permutexvar_epi8(expand, raw);
        const auto t0 = _mm512_mulhi_epu16(_mm512_and_si512(in, mask0), mul0);
        const auto t1 = _mm512_mullo_epi16(_mm512_and_si512(in, mask1), mul1);
        const auto idx = _mm512_or_si512(t0, t1);
        const auto res = _mm512_subs_epu8(idx, k51);
        const auto less = _mm512_cmpgt_epi8_mask(k26, idx);
        const auto lut_idx = _mm512_or_si512(res, _mm512_maskz_mov_epi8(less, k13));
        _mm512_storeu_si512(dst, _mm512_add_epi8(idx, _mm512_shuffle_epi8(lut, lut_idx)));
        src += 48;
        dst += 64;
    }
    _mm256_zeroupper();
}

void base64_encode_simd(char* dst, const std::uint8_t* src, std::size_t full_triplets, bool url_safe) noexcept {
    std::size_t i = 0;
    // The wide helper consumes exactly 24 bytes per iteration, so an
    // eight-triplet block can bypass the SSE setup and scalar tail entirely.
    if (full_triplets >= 48) {
        static const bool has_avx512vbmi = []() noexcept -> bool {
            unsigned eax = 0, ebx = 0, ecx = 0, edx = 0;
            if (__get_cpuid(0, &eax, &ebx, &ecx, &edx) &&
                ebx == 0x68747541u && edx == 0x69746e65u && ecx == 0x444d4163u) {
                return false;
            }
            __builtin_cpu_init();
            return __builtin_cpu_supports("avx512f") != 0 &&
                   __builtin_cpu_supports("avx512bw") != 0 &&
                   __builtin_cpu_supports("avx512vbmi") != 0;
        }();
        if (has_avx512vbmi) {
            i = full_triplets & ~std::size_t{15};
            base64_encode_blocks_avx512(dst, src, i, url_safe);
            if (i == full_triplets) return;
            src += i * 3;
            dst += i * 4;
        }
    }
    if (full_triplets - i >= 8 && has_avx2()) {
        const std::size_t n = (full_triplets - i) & ~std::size_t{7};
        base64_encode_blocks_avx2(dst, src, n, url_safe);
        i += n;
        if (i == full_triplets) return;
        src += n * 3;
        dst += n * 4;
    }
    const __m128i shuf = _mm_setr_epi8(1, 0, 2, 1, 4, 3, 5, 4, 7, 6, 8, 7, 10, 9, 11, 10);
    const __m128i mask0 = _mm_set1_epi32(0x0FC0FC00);
    const __m128i mul0 = _mm_set1_epi32(0x04000040);
    const __m128i mask1 = _mm_set1_epi32(0x003F03F0);
    const __m128i mul1 = _mm_set1_epi32(0x01000010);
    const __m128i k51 = _mm_set1_epi8(51);
    const __m128i k26 = _mm_set1_epi8(26);
    const __m128i k13 = _mm_set1_epi8(13);
    const __m128i lut = url_safe
        ? _mm_setr_epi8(71, -4, -4, -4, -4, -4, -4, -4, -4, -4, -4, -17, 32, 65, 0, 0)
        : _mm_setr_epi8(71, -4, -4, -4, -4, -4, -4, -4, -4, -4, -4, -19, -16, 65, 0, 0);

    for (; i + 6 <= full_triplets; i += 4) {
        const __m128i in = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(src)), shuf);
        const __m128i t0 = _mm_mulhi_epu16(_mm_and_si128(in, mask0), mul0);
        const __m128i t1 = _mm_mullo_epi16(_mm_and_si128(in, mask1), mul1);
        const __m128i idx = _mm_or_si128(t0, t1);
        const __m128i res = _mm_subs_epu8(idx, k51);
        const __m128i less = _mm_cmpgt_epi8(k26, idx);
        const __m128i lut_idx = _mm_or_si128(res, _mm_and_si128(less, k13));
        const __m128i ascii = _mm_add_epi8(idx, _mm_shuffle_epi8(lut, lut_idx));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst), ascii);
        src += 12;
        dst += 16;
    }
    const char* ctbl = reinterpret_cast<const char*>(url_safe ? kB64UrlTbl : kB64StdTbl);
    for (; i < full_triplets; ++i) {
        const std::uint32_t v = (std::uint32_t{src[0]} << 16) | (std::uint32_t{src[1]} << 8) | std::uint32_t{src[2]};
        dst[0] = ctbl[(v >> 18) & 0x3Fu];
        dst[1] = ctbl[(v >> 12) & 0x3Fu];
        dst[2] = ctbl[(v >> 6) & 0x3Fu];
        dst[3] = ctbl[v & 0x3Fu];
        src += 3;
        dst += 4;
    }
}

__attribute__((target("avx2")))
static bool base64_blocks_avx2(std::uint8_t* dst, const std::uint8_t* src, std::size_t quads, bool url_safe) noexcept {
    const __m256i kOffA = _mm256_set1_epi8(static_cast<char>('A' + 128));
    const __m256i kOffa = _mm256_set1_epi8(static_cast<char>('a' + 128));
    const __m256i kOff0 = _mm256_set1_epi8(static_cast<char>('0' + 128));
    const __m256i kLim26 = _mm256_set1_epi8(static_cast<char>(26 - 128));
    const __m256i kLim10 = _mm256_set1_epi8(static_cast<char>(10 - 128));
    const __m256i kA = _mm256_set1_epi8('A');
    const __m256i ka26 = _mm256_set1_epi8('a' - 26);
    const __m256i k052 = _mm256_set1_epi8(static_cast<char>(52 - '0'));
    const __m256i kC62 = _mm256_set1_epi8(url_safe ? '-' : '+');
    const __m256i kC63 = _mm256_set1_epi8(url_safe ? '_' : '/');
    const __m256i kV62 = _mm256_set1_epi8(62);
    const __m256i kV63 = _mm256_set1_epi8(63);
    const __m256i kMul1 = _mm256_set1_epi32(0x01400140);
    const __m256i kMul2 = _mm256_set1_epi32(0x00011000);
    const __m256i kPack = _mm256_broadcastsi128_si256(_mm_setr_epi8(2, 1, 0, 6, 5, 4, 10, 9, 8, 14, 13, 12, -1, -1, -1, -1));

    for (std::size_t q = 0; q < quads; q += 8) {
        const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src));
        const __m256i is_up = _mm256_cmpgt_epi8(kLim26, _mm256_sub_epi8(v, kOffA));
        const __m256i is_lo = _mm256_cmpgt_epi8(kLim26, _mm256_sub_epi8(v, kOffa));
        const __m256i is_dg = _mm256_cmpgt_epi8(kLim10, _mm256_sub_epi8(v, kOff0));
        const __m256i is_62 = _mm256_cmpeq_epi8(v, kC62);
        const __m256i is_63 = _mm256_cmpeq_epi8(v, kC63);
        const __m256i valid = _mm256_or_si256(_mm256_or_si256(_mm256_or_si256(is_up, is_lo), _mm256_or_si256(is_dg, is_62)), is_63);
        if (_mm256_movemask_epi8(valid) != -1) [[unlikely]] return false;
        const __m256i vals = _mm256_or_si256(
            _mm256_or_si256(_mm256_and_si256(is_up, _mm256_sub_epi8(v, kA)),
                         _mm256_and_si256(is_lo, _mm256_sub_epi8(v, ka26))),
            _mm256_or_si256(_mm256_and_si256(is_dg, _mm256_add_epi8(v, k052)),
                         _mm256_or_si256(_mm256_and_si256(is_62, kV62), _mm256_and_si256(is_63, kV63))));
        const __m256i merged = _mm256_maddubs_epi16(vals, kMul1);
        const __m256i packed = _mm256_madd_epi16(merged, kMul2);
        // Remove both four-byte holes without writing past the 24-byte output.
        const auto bytes = _mm256_permutevar8x32_epi32(_mm256_shuffle_epi8(packed, kPack),
                                                       _mm256_setr_epi32(0,1,2,4,5,6,3,7));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst), _mm256_castsi256_si128(bytes));
        _mm_storel_epi64(reinterpret_cast<__m128i*>(dst + 16), _mm256_extracti128_si256(bytes, 1));
        src += 32;
        dst += 24;
    }
    return true;
}

__attribute__((target("avx512f,avx512bw")))
static bool base64_blocks_avx512(std::uint8_t* dst, const std::uint8_t* src, std::size_t quads, bool url_safe) noexcept {
    const __m512i kOffA = _mm512_set1_epi8(static_cast<char>('A' + 128));
    const __m512i kOffa = _mm512_set1_epi8(static_cast<char>('a' + 128));
    const __m512i kOff0 = _mm512_set1_epi8(static_cast<char>('0' + 128));
    const __m512i kLim26 = _mm512_set1_epi8(static_cast<char>(26 - 128));
    const __m512i kLim10 = _mm512_set1_epi8(static_cast<char>(10 - 128));
    const __m512i kA = _mm512_set1_epi8('A');
    const __m512i ka26 = _mm512_set1_epi8('a' - 26);
    const __m512i k052 = _mm512_set1_epi8(static_cast<char>(52 - '0'));
    const __m512i kC62 = _mm512_set1_epi8(url_safe ? '-' : '+');
    const __m512i kC63 = _mm512_set1_epi8(url_safe ? '_' : '/');
    const __m512i kV62 = _mm512_set1_epi8(62);
    const __m512i kV63 = _mm512_set1_epi8(63);
    const __m512i kMul1 = _mm512_set1_epi32(0x01400140);
    const __m512i kMul2 = _mm512_set1_epi32(0x00011000);
    const __m512i kPack = _mm512_broadcast_i32x4(_mm_setr_epi8(2, 1, 0, 6, 5, 4, 10, 9, 8, 14, 13, 12, -1, -1, -1, -1));
    const __m512i compact = _mm512_setr_epi32(0, 1, 2, 4, 5, 6, 8, 9, 10, 12, 13, 14, 3, 7, 11, 15);

    for (std::size_t q = 0; q < quads; q += 16) {
        const __m512i v = _mm512_loadu_si512(src);
        const __mmask64 is_up = _mm512_cmpgt_epi8_mask(kLim26, _mm512_sub_epi8(v, kOffA));
        const __mmask64 is_lo = _mm512_cmpgt_epi8_mask(kLim26, _mm512_sub_epi8(v, kOffa));
        const __mmask64 is_dg = _mm512_cmpgt_epi8_mask(kLim10, _mm512_sub_epi8(v, kOff0));
        const __mmask64 is_62 = _mm512_cmpeq_epi8_mask(v, kC62);
        const __mmask64 is_63 = _mm512_cmpeq_epi8_mask(v, kC63);
        if ((is_up | is_lo | is_dg | is_62 | is_63) != ~__mmask64{0}) {
            _mm256_zeroupper();
            return false;
        }
        const __m512i vals = _mm512_or_si512(
            _mm512_or_si512(_mm512_maskz_mov_epi8(is_up, _mm512_sub_epi8(v, kA)),
                            _mm512_maskz_mov_epi8(is_lo, _mm512_sub_epi8(v, ka26))),
            _mm512_or_si512(_mm512_maskz_mov_epi8(is_dg, _mm512_add_epi8(v, k052)),
                            _mm512_or_si512(_mm512_maskz_mov_epi8(is_62, kV62),
                                            _mm512_maskz_mov_epi8(is_63, kV63))));
        const __m512i merged = _mm512_maddubs_epi16(vals, kMul1);
        const __m512i packed = _mm512_madd_epi16(merged, kMul2);
        const __m512i bytes = _mm512_permutexvar_epi32(compact, _mm512_shuffle_epi8(packed, kPack));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst), _mm512_castsi512_si256(bytes));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + 32), _mm512_extracti32x4_epi32(bytes, 2));
        src += 64;
        dst += 48;
    }
    _mm256_zeroupper();
    return true;
}

bool base64_decode_simd(std::uint8_t* dst, const std::uint8_t* src, std::size_t quads, bool url_safe) noexcept {
    const __m128i kOffA = _mm_set1_epi8(static_cast<char>('A' + 128));
    const __m128i kOffa = _mm_set1_epi8(static_cast<char>('a' + 128));
    const __m128i kOff0 = _mm_set1_epi8(static_cast<char>('0' + 128));
    const __m128i kLim26 = _mm_set1_epi8(static_cast<char>(26 - 128));
    const __m128i kLim10 = _mm_set1_epi8(static_cast<char>(10 - 128));
    const __m128i kA = _mm_set1_epi8('A');
    const __m128i ka26 = _mm_set1_epi8('a' - 26);
    const __m128i k052 = _mm_set1_epi8(static_cast<char>(52 - '0'));
    const __m128i kC62 = _mm_set1_epi8(url_safe ? '-' : '+');
    const __m128i kC63 = _mm_set1_epi8(url_safe ? '_' : '/');
    const __m128i kV62 = _mm_set1_epi8(62);
    const __m128i kV63 = _mm_set1_epi8(63);
    const __m128i kMul1 = _mm_set1_epi32(0x01400140);
    const __m128i kMul2 = _mm_set1_epi32(0x00011000);
    const __m128i kPack = _mm_setr_epi8(2, 1, 0, 6, 5, 4, 10, 9, 8, 14, 13, 12, -1, -1, -1, -1);

    std::size_t q = 0;
    if (quads >= 64) {
        static const bool has_avx512bw = []() noexcept -> bool {
            unsigned eax = 0, ebx = 0, ecx = 0, edx = 0;
            if (__get_cpuid(0, &eax, &ebx, &ecx, &edx) &&
                ebx == 0x68747541u && edx == 0x69746e65u && ecx == 0x444d4163u) {
                return false;
            }
            __builtin_cpu_init();
            return __builtin_cpu_supports("avx512f") != 0 && __builtin_cpu_supports("avx512bw") != 0;
        }();
        if (has_avx512bw) {
            q = quads & ~std::size_t{15};
            if (!base64_blocks_avx512(dst, src, q, url_safe)) return false;
            src += q * 4;
            dst += q * 3;
        }
    }
    if (quads - q >= 8 && has_avx2()) {
        const std::size_t n = (quads - q) & ~std::size_t{7};
        if (!base64_blocks_avx2(dst, src, n, url_safe)) return false;
        q += n;
        src += n * 4;
        dst += n * 3;
    }
    for (; q + 6 <= quads; q += 4) {
        const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src));
        const __m128i is_up = _mm_cmpgt_epi8(kLim26, _mm_sub_epi8(v, kOffA));
        const __m128i is_lo = _mm_cmpgt_epi8(kLim26, _mm_sub_epi8(v, kOffa));
        const __m128i is_dg = _mm_cmpgt_epi8(kLim10, _mm_sub_epi8(v, kOff0));
        const __m128i is_62 = _mm_cmpeq_epi8(v, kC62);
        const __m128i is_63 = _mm_cmpeq_epi8(v, kC63);
        const __m128i valid = _mm_or_si128(_mm_or_si128(_mm_or_si128(is_up, is_lo), _mm_or_si128(is_dg, is_62)), is_63);
        if (_mm_movemask_epi8(valid) != 0xFFFF) [[unlikely]] return false;
        const __m128i vals = _mm_or_si128(
            _mm_or_si128(_mm_and_si128(is_up, _mm_sub_epi8(v, kA)),
                         _mm_and_si128(is_lo, _mm_sub_epi8(v, ka26))),
            _mm_or_si128(_mm_and_si128(is_dg, _mm_add_epi8(v, k052)),
                         _mm_or_si128(_mm_and_si128(is_62, kV62), _mm_and_si128(is_63, kV63))));
        const __m128i merged = _mm_maddubs_epi16(vals, kMul1);
        const __m128i packed = _mm_madd_epi16(merged, kMul2);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst), _mm_shuffle_epi8(packed, kPack));
        src += 16;
        dst += 12;
    }
    const auto& tbl = url_safe ? B64DecodeUrl : B64DecodeStd;
    for (; q < quads; ++q) {
        const std::uint8_t a = tbl[src[0]];
        const std::uint8_t b = tbl[src[1]];
        const std::uint8_t c = tbl[src[2]];
        const std::uint8_t d = tbl[src[3]];
        if (((a | b | c | d) & 0xC0u) != 0) [[unlikely]] return false;
        const std::uint32_t v = (std::uint32_t{a} << 18) | (std::uint32_t{b} << 12) |
                                (std::uint32_t{c} << 6) | std::uint32_t{d};
        dst[0] = static_cast<std::uint8_t>(v >> 16);
        dst[1] = static_cast<std::uint8_t>(v >> 8);
        dst[2] = static_cast<std::uint8_t>(v);
        src += 4;
        dst += 3;
    }
    return true;
}

#if defined(__clang__) || defined(__GNUC__)
__attribute__((target("avx2")))
std::size_t find_crlfcrlf_avx2(const char* data, std::size_t len) noexcept {
    const auto* p = reinterpret_cast<const std::uint8_t*>(data);
    const __m256i cr = _mm256_set1_epi8('\r');
    std::size_t i = 0;
    while (i + 67 <= len) {
        const __m256i a0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + i));
        const __m256i a2 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + i + 2));
        const __m256i b0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + i + 32));
        const __m256i b2 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + i + 34));
        unsigned mask0 = static_cast<unsigned>(_mm256_movemask_epi8(
            _mm256_and_si256(_mm256_cmpeq_epi8(a0, cr), _mm256_cmpeq_epi8(a2, cr))));
        unsigned mask1 = static_cast<unsigned>(_mm256_movemask_epi8(
            _mm256_and_si256(_mm256_cmpeq_epi8(b0, cr), _mm256_cmpeq_epi8(b2, cr))));
        while (mask0 != 0) {
            const std::size_t bit = static_cast<std::size_t>(std::countr_zero(mask0));
            const std::size_t pos = i + bit;
            if (p[pos + 1] == '\n' && p[pos + 3] == '\n') {
                _mm256_zeroupper();
                return pos;
            }
            mask0 &= (mask0 - 1u);
        }
        while (mask1 != 0) {
            const std::size_t bit = static_cast<std::size_t>(std::countr_zero(mask1));
            const std::size_t pos = i + 32 + bit;
            if (p[pos + 1] == '\n' && p[pos + 3] == '\n') {
                _mm256_zeroupper();
                return pos;
            }
            mask1 &= (mask1 - 1u);
        }
        i += 64;
    }
    while (i + 35 <= len) {
        const __m256i v0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + i));
        const __m256i v2 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + i + 2));
        unsigned mask = static_cast<unsigned>(_mm256_movemask_epi8(
            _mm256_and_si256(_mm256_cmpeq_epi8(v0, cr), _mm256_cmpeq_epi8(v2, cr))));
        while (mask != 0) {
            const std::size_t bit = static_cast<std::size_t>(std::countr_zero(mask));
            const std::size_t pos = i + bit;
            if (p[pos + 1] == '\n' && p[pos + 3] == '\n') {
                _mm256_zeroupper();
                return pos;
            }
            mask &= (mask - 1u);
        }
        i += 32;
    }
    const __m128i cr128 = _mm_set1_epi8('\r');
    while (i + 19 <= len) {
        const __m128i v0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i));
        const __m128i v2 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i + 2));
        unsigned mask = static_cast<unsigned>(_mm_movemask_epi8(
            _mm_and_si128(_mm_cmpeq_epi8(v0, cr128), _mm_cmpeq_epi8(v2, cr128))));
        while (mask != 0) {
            const std::size_t bit = static_cast<std::size_t>(std::countr_zero(mask));
            const std::size_t pos = i + bit;
            if (p[pos + 1] == '\n' && p[pos + 3] == '\n') {
                _mm256_zeroupper();
                return pos;
            }
            mask &= (mask - 1u);
        }
        i += 16;
    }
    for (; i + 4 <= len; ++i) {
        if (p[i] == '\r' && p[i + 1] == '\n' && p[i + 2] == '\r' && p[i + 3] == '\n') {
            _mm256_zeroupper();
            return i;
        }
    }
    _mm256_zeroupper();
    return std::string_view::npos;
}

__attribute__((target("avx2")))
std::size_t find_crlf_avx2(const char* data, std::size_t len) noexcept {
    const auto* p = reinterpret_cast<const std::uint8_t*>(data);
    const __m256i cr = _mm256_set1_epi8('\r');
    std::size_t i = 0;
    while (i + 65 <= len) {
        const __m256i v0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + i));
        const __m256i v1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + i + 32));
        unsigned mask0 = static_cast<unsigned>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(v0, cr)));
        unsigned mask1 = static_cast<unsigned>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(v1, cr)));
        while (mask0 != 0) {
            const std::size_t bit = static_cast<std::size_t>(std::countr_zero(mask0));
            const std::size_t pos = i + bit;
            if (pos + 1 < len && p[pos + 1] == '\n') {
                _mm256_zeroupper();
                return pos;
            }
            mask0 &= (mask0 - 1u);
        }
        while (mask1 != 0) {
            const std::size_t bit = static_cast<std::size_t>(std::countr_zero(mask1));
            const std::size_t pos = i + 32 + bit;
            if (pos + 1 < len && p[pos + 1] == '\n') {
                _mm256_zeroupper();
                return pos;
            }
            mask1 &= (mask1 - 1u);
        }
        i += 64;
    }
    while (i + 33 <= len) {
        const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + i));
        unsigned mask = static_cast<unsigned>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(v, cr)));
        while (mask != 0) {
            const std::size_t bit = static_cast<std::size_t>(std::countr_zero(mask));
            const std::size_t pos = i + bit;
            if (pos + 1 < len && p[pos + 1] == '\n') {
                _mm256_zeroupper();
                return pos;
            }
            mask &= (mask - 1u);
        }
        i += 32;
    }
    const __m128i cr128 = _mm_set1_epi8('\r');
    while (i + 17 <= len) {
        const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i));
        unsigned mask = static_cast<unsigned>(_mm_movemask_epi8(_mm_cmpeq_epi8(v, cr128)));
        while (mask != 0) {
            const std::size_t bit = static_cast<std::size_t>(std::countr_zero(mask));
            const std::size_t pos = i + bit;
            if (pos + 1 < len && p[pos + 1] == '\n') {
                _mm256_zeroupper();
                return pos;
            }
            mask &= (mask - 1u);
        }
        i += 16;
    }
    for (; i + 2 <= len; ++i) {
        if (p[i] == '\r' && p[i + 1] == '\n') {
            _mm256_zeroupper();
            return i;
        }
    }
    _mm256_zeroupper();
    return std::string_view::npos;
}
#endif

std::size_t find_crlfcrlf_simd(const char* data, std::size_t len) noexcept {
    const auto* p = reinterpret_cast<const std::uint8_t*>(data);
    const __m128i cr = _mm_set1_epi8('\r');
    std::size_t i = 0;
    while (i + 19 <= len) {
        const __m128i v0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i));
        const __m128i v2 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i + 2));
        const __m128i eq = _mm_and_si128(_mm_cmpeq_epi8(v0, cr), _mm_cmpeq_epi8(v2, cr));
        unsigned mask = static_cast<unsigned>(_mm_movemask_epi8(eq));
        while (mask != 0) {
            const std::size_t bit = static_cast<std::size_t>(std::countr_zero(mask));
            const std::size_t pos = i + bit;
            if (p[pos + 1] == '\n' && p[pos + 3] == '\n') return pos;
            mask &= (mask - 1u);
        }
        i += 16;
    }
    for (; i + 4 <= len; ++i) {
        if (p[i] == '\r' && p[i + 1] == '\n' && p[i + 2] == '\r' && p[i + 3] == '\n') return i;
    }
    return std::string_view::npos;
}

std::size_t find_crlf_simd(const char* data, std::size_t len) noexcept {
    const auto* p = reinterpret_cast<const std::uint8_t*>(data);
    const __m128i cr = _mm_set1_epi8('\r');
    std::size_t i = 0;
    while (i + 17 <= len) {
        const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i));
        unsigned mask = static_cast<unsigned>(_mm_movemask_epi8(_mm_cmpeq_epi8(v, cr)));
        while (mask != 0) {
            const std::size_t bit = static_cast<std::size_t>(std::countr_zero(mask));
            const std::size_t pos = i + bit;
            if (pos + 1 < len && p[pos + 1] == '\n') return pos;
            mask &= (mask - 1u);
        }
        i += 16;
    }
    for (; i + 2 <= len; ++i) {
        if (p[i] == '\r' && p[i + 1] == '\n') return i;
    }
    return std::string_view::npos;
}

#endif

} // namespace fsus::detail
