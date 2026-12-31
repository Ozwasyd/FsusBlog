module;

#if defined(__aarch64__) || defined(__ARM_NEON)
#include <arm_neon.h>
#elif (defined(__x86_64__) || defined(_M_X64)) && defined(__SSSE3__)
#include <immintrin.h>
#endif

module fsus.image;

import std;
import fsus.types;
import fsus.zip;
import fsus.crypto;

namespace fsus::image {

std::string_view content_type_for(MediaFormat format) noexcept {
    switch (format) {
        case MediaFormat::Png: return "image/png";
        case MediaFormat::Jpeg: return "image/jpeg";
        case MediaFormat::Webp: return "image/webp";
    }
    return "application/octet-stream";
}

namespace {

bool ends_with_ci(std::string_view str, std::string_view suffix) noexcept {
    if (str.size() < suffix.size()) return false;
    auto tail = str.substr(str.size() - suffix.size());
    for (std::size_t i = 0; i < suffix.size(); ++i) {
        char a = tail[i];
        char b = suffix[i];
        if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = static_cast<char>(b - 'A' + 'a');
        if (a != b) return false;
    }
    return true;
}

void validate_image_name(std::string_view name) {
    if (name.empty() || name.size() > 255 || !is_valid_utf8(name) || utf16_length(name) > 255) {
        throw BusinessError(Rejection::Invalid, "Invalid image name.");
    }
    if (name.front() == ' ' || name.back() == ' ' || name.front() == '\t' || name.back() == '\t') {
        throw BusinessError(Rejection::Invalid, "Invalid image name.");
    }
    for (unsigned char c : name) {
        if (c < 0x20u || c == 0x7Fu || c == '/' || c == '\\') {
            throw BusinessError(Rejection::Invalid, "Invalid image name.");
        }
    }
}

bool valid_dimensions(int w, int h) noexcept {
    return w >= 1 && w <= MaxDimension && h >= 1 && h <= MaxDimension &&
           static_cast<std::int64_t>(w) * static_cast<std::int64_t>(h) <= MaxPixels;
}

std::uint8_t clamp_u8(int v) noexcept {
    return static_cast<std::uint8_t>(v < 0 ? 0 : (v > 255 ? 255 : v));
}

std::uint8_t paeth_predictor(int a, int b, int c) noexcept {
    int p = a + b - c;
    int pa = std::abs(p - a);
    int pb = std::abs(p - b);
    int pc = std::abs(p - c);
    if (pa <= pb && pa <= pc) return static_cast<std::uint8_t>(a);
    if (pb <= pc) return static_cast<std::uint8_t>(b);
    return static_cast<std::uint8_t>(c);
}

} // namespace

MediaFormat validate_format_and_name(std::string_view name, std::string_view content_type, bool allow_webp) {
    validate_image_name(name);
    if (content_type == "image/png" && ends_with_ci(name, ".png")) return MediaFormat::Png;
    if (content_type == "image/jpeg" && (ends_with_ci(name, ".jpg") || ends_with_ci(name, ".jpeg"))) return MediaFormat::Jpeg;
    if (allow_webp && content_type == "image/webp" && ends_with_ci(name, ".webp")) return MediaFormat::Webp;
    throw BadHttpRequestError(
        allow_webp ? "Use a PNG, JPEG, or static WebP file with a matching extension."
                   : "Use a PNG or JPEG file with a matching extension.",
        415);
}

bool matches_published_magic(std::span<const std::uint8_t> bytes, MediaFormat format) noexcept {
    if (format == MediaFormat::Png) {
        static constexpr std::uint8_t png_sig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
        return bytes.size() >= 24 && std::equal(png_sig, png_sig + 8, bytes.begin());
    }
    if (format == MediaFormat::Jpeg) {
        return bytes.size() >= 4 && bytes[0] == 0xFF && bytes[1] == 0xD8 &&
               bytes[bytes.size() - 2] == 0xFF && bytes[bytes.size() - 1] == 0xD9;
    }
    if (format == MediaFormat::Webp) {
        if (bytes.size() < 20) return false;
        if (!(bytes[0] == 'R' && bytes[1] == 'I' && bytes[2] == 'F' && bytes[3] == 'F' &&
              bytes[8] == 'W' && bytes[9] == 'E' && bytes[10] == 'B' && bytes[11] == 'P')) {
            return false;
        }
        std::uint32_t riff_len = read_u32_le(bytes.data() + 4);
        if (static_cast<std::uint64_t>(riff_len) + 8 != bytes.size()) return false;
        // Reject animated WebP ('ANIM' / 'ANMF' or VP8X animation bit 0x02)
        std::size_t off = 12;
        while (off + 8 <= bytes.size()) {
            std::string_view tag(reinterpret_cast<const char*>(bytes.data() + off), 4);
            std::uint32_t clen = read_u32_le(bytes.data() + off + 4);
            if (tag == "ANIM" || tag == "ANMF") return false;
            if (tag == "VP8X" && clen >= 4 && off + 12 <= bytes.size()) {
                if ((bytes[off + 8] & 0x02u) != 0) return false;
            }
            std::size_t padded = static_cast<std::size_t>(clen) + (clen & 1u);
            if (off + 8 + padded > bytes.size()) return false;
            off += 8 + padded;
        }
        return true;
    }
    return false;
}

// ============================================================================
// Pure C++23 PNG Decoder & Encoder
// ============================================================================
#if (defined(__x86_64__) || defined(_M_X64)) && defined(__SSSE3__)
[[nodiscard]] inline bool image_has_avx512bw() noexcept {
#if defined(__AVX512BW__)
    return true;
#else
    static const bool enabled = []() noexcept {
        __builtin_cpu_init();
        return __builtin_cpu_supports("avx512f") && __builtin_cpu_supports("avx512bw");
    }();
    return enabled;
#endif
}

__attribute__((target("avx512f,avx512bw")))
std::size_t png_sub_encode_avx512(const std::uint8_t* row, std::uint8_t* dst, std::size_t x,
                                  std::size_t row_bytes) noexcept {
    for (; x + 64 <= row_bytes; x += 64) {
        const auto v = _mm512_loadu_si512(row + x);
        const auto left = _mm512_loadu_si512(row + x - 4);
        _mm512_storeu_si512(dst + x, _mm512_sub_epi8(v, left));
    }
    _mm256_zeroupper();
    return x;
}

__attribute__((target("avx512f,avx512bw")))
std::size_t png_up_unfilter_avx512(const std::uint8_t* fdata, const std::uint8_t* prev,
                                   std::uint8_t* cur, std::size_t x, std::size_t stride) noexcept {
    for (; x + 64 <= stride; x += 64) {
        const auto v = _mm512_loadu_si512(fdata + x);
        const auto up = _mm512_loadu_si512(prev + x);
        _mm512_storeu_si512(cur + x, _mm512_add_epi8(v, up));
    }
    _mm256_zeroupper();
    return x;
}

__attribute__((target("avx512f,avx512bw")))
std::size_t png_sub_unfilter_avx512(const std::uint8_t* fdata, std::uint8_t* cur,
                                    std::size_t x, std::size_t stride) noexcept {
    __m128i prev = _mm_setzero_si128();
    if (x >= 4) {
        std::uint32_t px = 0;
        std::memcpy(&px, cur + x - 4, 4);
        prev = _mm_cvtsi32_si128(static_cast<int>(px));
    }
    for (; x + 64 <= stride; x += 64) {
        auto v = _mm512_loadu_si512(fdata + x);
        v = _mm512_add_epi8(v, _mm512_bslli_epi128(v, 4));
        v = _mm512_add_epi8(v, _mm512_bslli_epi128(v, 8));
        const auto lane0 = _mm512_extracti32x4_epi32(v, 0);
        const auto lane1 = _mm512_extracti32x4_epi32(v, 1);
        const auto lane2 = _mm512_extracti32x4_epi32(v, 2);
        const auto lane3 = _mm512_extracti32x4_epi32(v, 3);
        const auto last0 = _mm_srli_si128(lane0, 12);
        const auto last1 = _mm_srli_si128(lane1, 12);
        const auto last2 = _mm_srli_si128(lane2, 12);
        const auto last3 = _mm_srli_si128(lane3, 12);
        const auto c0 = prev;
        const auto c1 = _mm_add_epi8(c0, last0);
        const auto c2 = _mm_add_epi8(c1, last1);
        const auto c3 = _mm_add_epi8(c2, last2);
        prev = _mm_add_epi8(c3, last3);
        auto addv = _mm512_castsi128_si512(_mm_shuffle_epi32(c0, 0));
        addv = _mm512_inserti32x4(addv, _mm_shuffle_epi32(c1, 0), 1);
        addv = _mm512_inserti32x4(addv, _mm_shuffle_epi32(c2, 0), 2);
        addv = _mm512_inserti32x4(addv, _mm_shuffle_epi32(c3, 0), 3);
        _mm512_storeu_si512(cur + x, _mm512_add_epi8(v, addv));
    }
    _mm256_zeroupper();
    return x;
}

#endif

std::optional<RgbaBitmap> decode_png(std::span<const std::uint8_t> bytes) {
    static constexpr std::uint8_t sig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    if (bytes.size() < 33 || !std::equal(sig, sig + 8, bytes.begin())) return std::nullopt;

    std::size_t pos = 8;
    bool seen_ihdr = false, seen_iend = false;
    int width = 0, height = 0;
    std::uint8_t bit_depth = 0, color_type = 0, interlace = 0;
    std::vector<std::uint8_t> plte;
    std::vector<std::uint8_t> trns;
    std::span<const std::uint8_t> single_idat;
    std::vector<std::uint8_t> idat_multi;
    int idat_chunks = 0;

    while (pos + 12 <= bytes.size()) {
        std::uint32_t len = read_u32_be(bytes.data() + pos);
        if (pos + 12 + len > bytes.size()) return std::nullopt;
        std::span<const std::uint8_t> type_and_data = bytes.subspan(pos + 4, 4 + len);
        std::uint32_t expected_crc = read_u32_be(bytes.data() + pos + 8 + len);
        if (zip::crc32(type_and_data) != expected_crc) return std::nullopt;

        std::string_view type(reinterpret_cast<const char*>(bytes.data() + pos + 4), 4);
        auto data = bytes.subspan(pos + 8, len);
        pos += 12 + len;

        if (!seen_ihdr && type != "IHDR") return std::nullopt;
        if (type == "IHDR") {
            if (seen_ihdr || len != 13) return std::nullopt;
            seen_ihdr = true;
            width = static_cast<int>(read_u32_be(data.data()));
            height = static_cast<int>(read_u32_be(data.data() + 4));
            bit_depth = data[8];
            color_type = data[9];
            std::uint8_t comp = data[10], filt = data[11];
            interlace = data[12];
            if (!valid_dimensions(width, height) || comp != 0 || filt != 0 || interlace > 1) return std::nullopt;
            bool ok_depth = false;
            switch (color_type) {
                case 0: ok_depth = (bit_depth == 1 || bit_depth == 2 || bit_depth == 4 || bit_depth == 8 || bit_depth == 16); break;
                case 2: ok_depth = (bit_depth == 8 || bit_depth == 16); break;
                case 3: ok_depth = (bit_depth == 1 || bit_depth == 2 || bit_depth == 4 || bit_depth == 8); break;
                case 4: ok_depth = (bit_depth == 8 || bit_depth == 16); break;
                case 6: ok_depth = (bit_depth == 8 || bit_depth == 16); break;
                default: ok_depth = false; break;
            }
            if (!ok_depth) return std::nullopt;
        } else if (type == "acTL" || type == "fcTL") {
            return std::nullopt; // Reject APNG multi-frame animations per MediaImages.cs
        } else if (type == "eXIf") {
            // Check EXIF orientation if present; reject if non-TopLeft
            for (std::size_t i = 0; i + 12 <= data.size(); ++i) {
                if ((data[i] == 0x01 && data[i + 1] == 0x12) || (data[i] == 0x12 && data[i + 1] == 0x01)) {
                    bool le = (data[0] == 'I');
                    std::uint16_t orient = le ? read_u16_le(data.data() + i + 8) : read_u16_be(data.data() + i + 8);
                    if (orient != 1) return std::nullopt;
                }
            }
        } else if (type == "PLTE") {
            if (len == 0 || len % 3 != 0 || len > 768) return std::nullopt;
            plte.assign(data.begin(), data.end());
        } else if (type == "tRNS") {
            trns.assign(data.begin(), data.end());
        } else if (type == "IDAT") {
            if (idat_chunks == 0) {
                single_idat = data;
            } else {
                if (idat_chunks == 1) {
                    idat_multi.reserve(single_idat.size() + data.size());
                    idat_multi.insert(idat_multi.end(), single_idat.begin(), single_idat.end());
                }
                idat_multi.insert(idat_multi.end(), data.begin(), data.end());
            }
            ++idat_chunks;
        } else if (type == "IEND") {
            if (len != 0) return std::nullopt;
            seen_iend = true;
            break;
        }
    }

    const std::span<const std::uint8_t> idat_span = (idat_chunks == 1) ? single_idat : std::span<const std::uint8_t>(idat_multi);
    if (!seen_ihdr || !seen_iend || pos != bytes.size() || idat_span.empty()) return std::nullopt;
    if (color_type == 3 && plte.empty()) return std::nullopt;
    if (interlace != 0) return std::nullopt; // Standard non-interlaced fast path (strict validation)

    const int channels = (color_type == 0) ? 1 : (color_type == 2) ? 3 : (color_type == 3) ? 1 : (color_type == 4) ? 2 : 4;
    const std::size_t bits_per_pixel = static_cast<std::size_t>(channels) * bit_depth;
    const std::size_t bpp = (bits_per_pixel + 7) / 8;
    const std::size_t stride = (static_cast<std::size_t>(width) * bits_per_pixel + 7) / 8;
    const std::size_t raw_expected = static_cast<std::size_t>(height) * (1 + stride);

    const auto raw = zip::zlib_decompress_exact(idat_span, raw_expected, raw_expected + 16);
    if (!raw) return std::nullopt;
    const auto* raw_data = raw->data();

    const bool direct_rgba8 = (bit_depth == 8 && color_type == 6);
    std::vector<std::uint8_t> cur_row(direct_rgba8 ? 0 : stride, 0);
    std::vector<std::uint8_t> prev_row(stride, 0);
    RgbaBitmap bmp{width, height, std::vector<std::uint8_t>(static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4)};

    for (int y = 0; y < height; ++y) {
        const std::uint8_t* src = raw_data + static_cast<std::size_t>(y) * (1 + stride);
        std::uint8_t filter = src[0];
        const std::uint8_t* fdata = src + 1;
        std::uint8_t* dst = bmp.pixels.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(width) * 4;
        std::uint8_t* cur = direct_rgba8 ? dst : cur_row.data();
        const std::uint8_t* prev = (direct_rgba8 && y > 0) ? (dst - stride) : prev_row.data();

        switch (filter) {
            case 0:
                std::memcpy(cur, fdata, stride);
                break;
            case 1: {
                std::size_t x = 0;
#if defined(__aarch64__) || defined(__ARM_NEON)
                if (bpp == 4 && stride >= 16) {
                    const uint8x16_t zero = vdupq_n_u8(0);
                    uint8x16_t carry = zero;
                    for (; x + 16 <= stride; x += 16) {
                        uint8x16_t v = vaddq_u8(vld1q_u8(fdata + x), carry);
                        v = vaddq_u8(v, vextq_u8(zero, v, 12));
                        v = vaddq_u8(v, vextq_u8(zero, v, 8));
                        vst1q_u8(cur + x, v);
                        carry = vextq_u8(v, zero, 12);
                    }
                } else if (bpp == 3 && stride >= 16) {
                    // 24-bit RGB8 PNG Sub unfilter via NEON (4 pixels = 12 bytes/iter, safe +4 guard!)
                    static constexpr std::uint8_t kCarry3Mask[16] = {
                        0xFF, 0xFF, 0xFF, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0
                    };
                    const uint8x16_t zero = vdupq_n_u8(0);
                    const uint8x16_t carry_mask = vld1q_u8(kCarry3Mask);
                    uint8x16_t carry = zero;
                    for (; x + 16 <= stride; x += 12) {
                        uint8x16_t v = vaddq_u8(vld1q_u8(fdata + x), carry);
                        v = vaddq_u8(v, vextq_u8(zero, v, 13));
                        v = vaddq_u8(v, vextq_u8(zero, v, 10));
                        vst1_u8(cur + x, vget_low_u8(v));
                        const std::uint32_t hi4 = vgetq_lane_u32(vreinterpretq_u32_u8(v), 2);
                        std::memcpy(cur + x + 8, &hi4, 4);
                        carry = vandq_u8(vextq_u8(v, zero, 9), carry_mask);
                    }
                }
#elif (defined(__x86_64__) || defined(_M_X64)) && defined(__SSSE3__)
                if (bpp == 4 && stride >= 16) {
                    __m128i carry = _mm_setzero_si128();
                    if (stride >= 512 && image_has_avx512bw()) {
                        x = png_sub_unfilter_avx512(fdata, cur, x, stride);
                        if (x >= 4) {
                            std::uint32_t px = 0;
                            std::memcpy(&px, cur + x - 4, 4);
                            carry = _mm_cvtsi32_si128(static_cast<int>(px));
                        }
                    }
                    if (stride >= 32 && fsus::detail::has_avx2()) {
                        [&]() __attribute__((target("avx2"))) {
                            auto prev_pixel = _mm256_setzero_si256();
                            if (x >= 4) {
                                std::uint32_t px = 0;
                                std::memcpy(&px, cur + x - 4, 4);
                                prev_pixel = _mm256_broadcastd_epi32(_mm_cvtsi32_si128(static_cast<int>(px)));
                            }
                            for (; x + 32 <= stride; x += 32) {
                                auto v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(fdata + x));
                                v = _mm256_add_epi8(v, _mm256_slli_si256(v, 4));
                                v = _mm256_add_epi8(v, _mm256_slli_si256(v, 8));
                                // Each lane computed its own prefix. Propagate pixel 3 to the high lane.
                                const auto mid = _mm256_permute2x128_si256(v, v, 0x08);
                                v = _mm256_add_epi8(v, _mm256_shuffle_epi32(mid, 0xff));
                                v = _mm256_add_epi8(v, prev_pixel);
                                _mm256_storeu_si256(reinterpret_cast<__m256i*>(cur + x), v);
                                prev_pixel = _mm256_permutevar8x32_epi32(v, _mm256_set1_epi32(7));
                            }
                            carry = _mm_cvtsi32_si128(_mm256_extract_epi32(prev_pixel, 0));
                        }();
                    }
                    for (; x + 16 <= stride; x += 16) {
                        __m128i v = _mm_add_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(fdata + x)), carry);
                        v = _mm_add_epi8(v, _mm_slli_si128(v, 4));
                        v = _mm_add_epi8(v, _mm_slli_si128(v, 8));
                        _mm_storeu_si128(reinterpret_cast<__m128i*>(cur + x), v);
                        carry = _mm_srli_si128(v, 12);
                    }
                } else if (bpp == 3 && stride >= 16) {
                    const __m128i carry_shuf = _mm_setr_epi8(9, 10, 11, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1);
                    __m128i carry = _mm_setzero_si128();
                    for (; x + 16 <= stride; x += 12) {
                        __m128i v = _mm_add_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(fdata + x)), carry);
                        v = _mm_add_epi8(v, _mm_slli_si128(v, 3));
                        v = _mm_add_epi8(v, _mm_slli_si128(v, 6));
                        _mm_storel_epi64(reinterpret_cast<__m128i*>(cur + x), v);
                        const std::uint32_t hi4 = static_cast<std::uint32_t>(_mm_cvtsi128_si32(_mm_srli_si128(v, 8)));
                        std::memcpy(cur + x + 8, &hi4, 4);
                        carry = _mm_shuffle_epi8(v, carry_shuf);
                    }
                }
#endif
                for (; x < bpp && x < stride; ++x) cur[x] = fdata[x];
                for (; x < stride; ++x) {
                    cur[x] = static_cast<std::uint8_t>(fdata[x] + cur[x - bpp]);
                }
                break;
            }
            case 2: {
                std::size_t x = 0;
#if defined(__aarch64__) || defined(__ARM_NEON)
                for (; x + 16 <= stride; x += 16) {
                    vst1q_u8(cur + x, vaddq_u8(vld1q_u8(fdata + x), vld1q_u8(prev + x)));
                }
#elif (defined(__x86_64__) || defined(_M_X64)) && defined(__SSSE3__)
                if (stride >= 512 && image_has_avx512bw()) {
                    x = png_up_unfilter_avx512(fdata, prev, cur, x, stride);
                }
                if (stride >= 32 && fsus::detail::has_avx2()) {
                    [&]() __attribute__((target("avx2"))) {
                        for (; x + 32 <= stride; x += 32) {
                            const auto v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(fdata + x));
                            const auto up = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(prev + x));
                            _mm256_storeu_si256(reinterpret_cast<__m256i*>(cur + x), _mm256_add_epi8(v, up));
                        }
                    }();
                }
                for (; x + 16 <= stride; x += 16) {
                    _mm_storeu_si128(reinterpret_cast<__m128i*>(cur + x),
                        _mm_add_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(fdata + x)),
                                     _mm_loadu_si128(reinterpret_cast<const __m128i*>(prev + x))));
                }
#endif
                for (; x < stride; ++x) {
                    cur[x] = static_cast<std::uint8_t>(fdata[x] + prev[x]);
                }
                break;
            }
            case 3: {
                std::size_t x = 0;
                for (; x < bpp && x < stride; ++x) {
                    cur[x] = static_cast<std::uint8_t>(fdata[x] + (prev[x] >> 1));
                }
#if defined(__aarch64__) || defined(__ARM_NEON)
                if (bpp == 4 && x == 4 && stride >= 8) {
                    uint32x2_t a32 = vdup_n_u32(0);
                    a32 = vld1_lane_u32(reinterpret_cast<const std::uint32_t*>(cur), a32, 0);
                    uint8x8_t a = vreinterpret_u8_u32(a32);
                    uint32x2_t f32 = vdup_n_u32(0), b32 = vdup_n_u32(0);
                    for (; x + 4 <= stride; x += 4) {
                        f32 = vld1_lane_u32(reinterpret_cast<const std::uint32_t*>(fdata + x), f32, 0);
                        b32 = vld1_lane_u32(reinterpret_cast<const std::uint32_t*>(prev + x), b32, 0);
                        a = vadd_u8(vreinterpret_u8_u32(f32), vhadd_u8(a, vreinterpret_u8_u32(b32)));
                        vst1_lane_u32(reinterpret_cast<std::uint32_t*>(cur + x), vreinterpret_u32_u8(a), 0);
                    }
                } else if (bpp == 3 && x == 3 && stride >= 7) {
                    std::uint32_t a32 = 0;
                    std::memcpy(&a32, cur, 3);
                    uint8x8_t a = vreinterpret_u8_u32(vdup_n_u32(a32));
                    uint32x2_t f32 = vdup_n_u32(0), b32 = vdup_n_u32(0);
                    for (; x + 4 <= stride; x += 3) {
                        f32 = vld1_lane_u32(reinterpret_cast<const std::uint32_t*>(fdata + x), f32, 0);
                        b32 = vld1_lane_u32(reinterpret_cast<const std::uint32_t*>(prev + x), b32, 0);
                        a = vadd_u8(vreinterpret_u8_u32(f32), vhadd_u8(a, vreinterpret_u8_u32(b32)));
                        const std::uint32_t out32 = vget_lane_u32(vreinterpret_u32_u8(a), 0);
                        std::memcpy(cur + x, &out32, 3);
                    }
                }
#elif (defined(__x86_64__) || defined(_M_X64)) && defined(__SSSE3__)
                if ((bpp == 4 || bpp == 3) && x == bpp && stride >= bpp + 4) {
                    const __m128i k7F = _mm_set1_epi8(0x7F);
                    std::uint32_t a32 = 0;
                    std::memcpy(&a32, cur, bpp);
                    __m128i a = _mm_cvtsi32_si128(static_cast<int>(a32));
                    for (; x + 4 <= stride; x += bpp) {
                        std::uint32_t f32 = 0, b32 = 0;
                        std::memcpy(&f32, fdata + x, 4);
                        std::memcpy(&b32, prev + x, 4);
                        const __m128i f = _mm_cvtsi32_si128(static_cast<int>(f32));
                        const __m128i b = _mm_cvtsi32_si128(static_cast<int>(b32));
                        const __m128i avg = _mm_add_epi8(
                            _mm_and_si128(a, b),
                            _mm_and_si128(_mm_srli_epi16(_mm_xor_si128(a, b), 1), k7F));
                        a = _mm_add_epi8(f, avg);
                        const std::uint32_t out32 = static_cast<std::uint32_t>(_mm_cvtsi128_si32(a));
                        std::memcpy(cur + x, &out32, bpp);
                    }
                }
#endif
                for (; x < stride; ++x) {
                    cur[x] = static_cast<std::uint8_t>(fdata[x] + ((static_cast<int>(cur[x - bpp]) + static_cast<int>(prev[x])) >> 1));
                }
                break;
            }
            case 4: {
                std::size_t x = 0;
                for (; x < bpp && x < stride; ++x) {
                    cur[x] = static_cast<std::uint8_t>(fdata[x] + prev[x]);
                }
#if defined(__aarch64__) || defined(__ARM_NEON)
                if ((bpp == 4 || bpp == 3) && x == bpp && stride >= bpp + 4) {
                    uint32x2_t a32 = vdup_n_u32(0), c32 = vdup_n_u32(0);
                    if (bpp == 4) {
                        a32 = vld1_lane_u32(reinterpret_cast<const std::uint32_t*>(cur), a32, 0);
                        c32 = vld1_lane_u32(reinterpret_cast<const std::uint32_t*>(prev), c32, 0);
                    } else {
                        std::uint32_t ta = 0, tc = 0;
                        std::memcpy(&ta, cur, 3);
                        std::memcpy(&tc, prev, 3);
                        a32 = vdup_n_u32(ta);
                        c32 = vdup_n_u32(tc);
                    }
                    uint8x8_t a8 = vreinterpret_u8_u32(a32);
                    int16x4_t a16 = vreinterpret_s16_u16(vget_low_u16(vmovl_u8(a8)));
                    int16x4_t c16 = vreinterpret_s16_u16(vget_low_u16(vmovl_u8(vreinterpret_u8_u32(c32))));
                    uint32x2_t f32 = vdup_n_u32(0), b32 = vdup_n_u32(0);
                    for (; x + 4 <= stride; x += bpp) {
                        f32 = vld1_lane_u32(reinterpret_cast<const std::uint32_t*>(fdata + x), f32, 0);
                        b32 = vld1_lane_u32(reinterpret_cast<const std::uint32_t*>(prev + x), b32, 0);
                        const int16x4_t b16 = vreinterpret_s16_u16(vget_low_u16(vmovl_u8(vreinterpret_u8_u32(b32))));
                        const int16x4_t da = vsub_s16(b16, c16);
                        const int16x4_t db = vsub_s16(a16, c16);
                        const int16x4_t pa = vabs_s16(da);
                        const int16x4_t pb = vabs_s16(db);
                        const int16x4_t pc = vabs_s16(vadd_s16(da, db));
                        const uint16x4_t use_a = vand_u16(vcle_s16(pa, pb), vcle_s16(pa, pc));
                        const uint16x4_t use_b = vcle_s16(pb, pc);
                        const int16x4_t pred16 = vbsl_s16(use_a, a16, vbsl_s16(use_b, b16, c16));
                        const uint8x8_t pred8 = vmovn_u16(vcombine_u16(vreinterpret_u16_s16(pred16), vreinterpret_u16_s16(pred16)));
                        a8 = vadd_u8(vreinterpret_u8_u32(f32), pred8);
                        a16 = vreinterpret_s16_u16(vget_low_u16(vmovl_u8(a8)));
                        c16 = b16;
                        if (bpp == 4) {
                            vst1_lane_u32(reinterpret_cast<std::uint32_t*>(cur + x), vreinterpret_u32_u8(a8), 0);
                        } else {
                            const std::uint32_t out32 = vget_lane_u32(vreinterpret_u32_u8(a8), 0);
                            std::memcpy(cur + x, &out32, 3);
                        }
                    }
                }
#elif (defined(__x86_64__) || defined(_M_X64)) && defined(__SSSE3__)
                if ((bpp == 4 || bpp == 3) && x == bpp && stride >= bpp + 4) {
                    const __m128i zero = _mm_setzero_si128();
                    std::uint32_t a32 = 0, c32 = 0;
                    std::memcpy(&a32, cur, bpp);
                    std::memcpy(&c32, prev, bpp);
                    __m128i a8 = _mm_cvtsi32_si128(static_cast<int>(a32));
                    __m128i c8 = _mm_cvtsi32_si128(static_cast<int>(c32));
                    for (; x + 4 <= stride; x += bpp) {
                        std::uint32_t f32 = 0, b32 = 0;
                        std::memcpy(&f32, fdata + x, 4);
                        std::memcpy(&b32, prev + x, 4);
                        const __m128i f8 = _mm_cvtsi32_si128(static_cast<int>(f32));
                        const __m128i b8 = _mm_cvtsi32_si128(static_cast<int>(b32));
                        const __m128i a16 = _mm_unpacklo_epi8(a8, zero);
                        const __m128i b16 = _mm_unpacklo_epi8(b8, zero);
                        const __m128i c16 = _mm_unpacklo_epi8(c8, zero);
                        const __m128i da = _mm_sub_epi16(b16, c16);
                        const __m128i db = _mm_sub_epi16(a16, c16);
                        const __m128i pa = _mm_abs_epi16(da);
                        const __m128i pb = _mm_abs_epi16(db);
                        const __m128i pc = _mm_abs_epi16(_mm_add_epi16(da, db));
                        const __m128i not_a = _mm_or_si128(_mm_cmpgt_epi16(pa, pb), _mm_cmpgt_epi16(pa, pc));
                        const __m128i not_b = _mm_cmpgt_epi16(pb, pc);
                        const __m128i bc = _mm_or_si128(_mm_andnot_si128(not_b, b16), _mm_and_si128(not_b, c16));
                        const __m128i pred16 = _mm_or_si128(_mm_andnot_si128(not_a, a16), _mm_and_si128(not_a, bc));
                        a8 = _mm_add_epi8(f8, _mm_packus_epi16(pred16, pred16));
                        c8 = b8;
                        const std::uint32_t out32 = static_cast<std::uint32_t>(_mm_cvtsi128_si32(a8));
                        std::memcpy(cur + x, &out32, bpp);
                    }
                }
#endif
                for (; x < stride; ++x) {
                    cur[x] = static_cast<std::uint8_t>(fdata[x] + paeth_predictor(cur[x - bpp], prev[x], prev[x - bpp]));
                }
                break;
            }
            default:
                return std::nullopt;
        }

        if (direct_rgba8) {
            // Already decoded directly into bmp.pixels!
        } else if (bit_depth == 8 && color_type == 2 && trns.size() != 6) {
            int x = 0;
#if defined(__aarch64__) || defined(__ARM_NEON)
            const uint8x16_t alpha255 = vdupq_n_u8(255);
            for (; x + 16 <= width; x += 16) {
                const uint8x16x3_t rgb = vld3q_u8(cur + static_cast<std::size_t>(x) * 3);
                const uint8x16x4_t rgba = {{rgb.val[0], rgb.val[1], rgb.val[2], alpha255}};
                vst4q_u8(dst + static_cast<std::size_t>(x) * 4, rgba);
            }
#elif (defined(__x86_64__) || defined(_M_X64)) && defined(__SSSE3__)
            const __m128i rgb_to_rgba = _mm_setr_epi8(0, 1, 2, -1, 3, 4, 5, -1, 6, 7, 8, -1, 9, 10, 11, -1);
            const __m128i alpha_mask = _mm_set1_epi32(static_cast<int>(0xFF000000u));
            if (width >= 16 && fsus::detail::has_avx2()) {
                [&]() __attribute__((target("avx2"))) {
                    const auto permute = _mm256_broadcastsi128_si256(rgb_to_rgba);
                    const auto alpha = _mm256_broadcastsi128_si256(alpha_mask);
                    for (; x + 16 <= width; x += 16) {
                        const auto* p = cur + x * 3;
                        const auto a = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p));
                        const auto b = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 16));
                        const auto c = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 32));
                        const auto lo = _mm256_set_m128i(_mm_alignr_epi8(b, a, 12), a);
                        const auto hi = _mm256_set_m128i(_mm_srli_si128(c, 4), _mm_alignr_epi8(c, b, 8));
                        _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + x * 4), alpha | _mm256_shuffle_epi8(lo, permute));
                        _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + x * 4 + 32), alpha | _mm256_shuffle_epi8(hi, permute));
                    }
                }();
            }
            for (; x + 6 <= width; x += 4) {
                const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(cur + static_cast<std::size_t>(x) * 3));
                _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + static_cast<std::size_t>(x) * 4),
                                 _mm_or_si128(_mm_shuffle_epi8(v, rgb_to_rgba), alpha_mask));
            }
#endif
            for (; x < width; ++x) {
                std::size_t si = static_cast<std::size_t>(x) * 3;
                std::size_t di = static_cast<std::size_t>(x) * 4;
                dst[di + 0] = cur[si + 0];
                dst[di + 1] = cur[si + 1];
                dst[di + 2] = cur[si + 2];
                dst[di + 3] = 255;
            }
        } else {
            for (int x = 0; x < width; ++x) {
                std::uint8_t r = 0, g = 0, b = 0, a = 255;
                if (bit_depth == 8) {
                    if (color_type == 2) {
                        r = cur[static_cast<std::size_t>(x) * 3 + 0];
                        g = cur[static_cast<std::size_t>(x) * 3 + 1];
                        b = cur[static_cast<std::size_t>(x) * 3 + 2];
                        if (trns.size() == 6 && r == trns[1] && g == trns[3] && b == trns[5]) a = 0;
                    } else if (color_type == 0) {
                        r = g = b = cur[static_cast<std::size_t>(x)];
                        if (trns.size() == 2 && r == trns[1]) a = 0;
                    } else if (color_type == 4) {
                        r = g = b = cur[static_cast<std::size_t>(x) * 2 + 0];
                        a = cur[static_cast<std::size_t>(x) * 2 + 1];
                    } else if (color_type == 3) {
                        std::size_t idx = cur[static_cast<std::size_t>(x)];
                        if (idx * 3 + 2 >= plte.size()) return std::nullopt;
                        r = plte[idx * 3 + 0];
                        g = plte[idx * 3 + 1];
                        b = plte[idx * 3 + 2];
                        if (idx < trns.size()) a = trns[idx];
                    }
                } else if (bit_depth == 16) {
                    // Downsample 16-bit big-endian channel MSB to 8-bit RGBA8888
                    if (color_type == 6) {
                        r = cur[static_cast<std::size_t>(x) * 8 + 0];
                        g = cur[static_cast<std::size_t>(x) * 8 + 2];
                        b = cur[static_cast<std::size_t>(x) * 8 + 4];
                        a = cur[static_cast<std::size_t>(x) * 8 + 6];
                    } else if (color_type == 2) {
                        r = cur[static_cast<std::size_t>(x) * 6 + 0];
                        g = cur[static_cast<std::size_t>(x) * 6 + 2];
                        b = cur[static_cast<std::size_t>(x) * 6 + 4];
                    } else if (color_type == 4) {
                        r = g = b = cur[static_cast<std::size_t>(x) * 4 + 0];
                        a = cur[static_cast<std::size_t>(x) * 4 + 2];
                    } else {
                        r = g = b = cur[static_cast<std::size_t>(x) * 2 + 0];
                    }
                } else {
                    // Sub-byte bit depths (1, 2, 4)
                    int per_byte = 8 / bit_depth;
                    int shift = (per_byte - 1 - (x % per_byte)) * bit_depth;
                    int mask = (1 << bit_depth) - 1;
                    int sample = (cur[static_cast<std::size_t>(x / per_byte)] >> shift) & mask;
                    if (color_type == 3) {
                        if (static_cast<std::size_t>(sample) * 3 + 2 >= plte.size()) return std::nullopt;
                        r = plte[static_cast<std::size_t>(sample) * 3 + 0];
                        g = plte[static_cast<std::size_t>(sample) * 3 + 1];
                        b = plte[static_cast<std::size_t>(sample) * 3 + 2];
                        if (static_cast<std::size_t>(sample) < trns.size()) a = trns[static_cast<std::size_t>(sample)];
                    } else {
                        r = g = b = static_cast<std::uint8_t>((sample * 255) / mask);
                    }
                }
                dst[x * 4 + 0] = r;
                dst[x * 4 + 1] = g;
                dst[x * 4 + 2] = b;
                dst[x * 4 + 3] = a;
            }
        }
        if (!direct_rgba8) std::swap(cur_row, prev_row);
    }
    return bmp;
}

std::vector<std::uint8_t> encode_png(const RgbaBitmap& bmp) {
    static constexpr std::uint8_t sig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    std::vector<std::uint8_t> out(sig, sig + 8);

    auto write_chunk = [&](std::string_view type, std::span<const std::uint8_t> data) {
        std::uint8_t len_be[4];
        write_u32_be(len_be, static_cast<std::uint32_t>(data.size()));
        out.insert(out.end(), len_be, len_be + 4);
        std::size_t type_pos = out.size();
        out.insert(out.end(), type.begin(), type.end());
        out.insert(out.end(), data.begin(), data.end());
        std::uint32_t crc = zip::crc32(std::span<const std::uint8_t>(out.data() + type_pos, 4 + data.size()));
        std::uint8_t crc_be[4];
        write_u32_be(crc_be, crc);
        out.insert(out.end(), crc_be, crc_be + 4);
    };

    std::array<std::uint8_t, 13> ihdr{};
    write_u32_be(ihdr.data(), static_cast<std::uint32_t>(bmp.width));
    write_u32_be(ihdr.data() + 4, static_cast<std::uint32_t>(bmp.height));
    ihdr[8] = 8; // 8-bit
    ihdr[9] = 6; // RGBA
    write_chunk("IHDR", ihdr);

    const std::size_t row_bytes = static_cast<std::size_t>(bmp.width) * 4;
    std::vector<std::uint8_t> raw(static_cast<std::size_t>(bmp.height) * (1 + row_bytes));
    std::uint8_t* dst_raw = raw.data();
    for (int y = 0; y < bmp.height; ++y) {
        *dst_raw++ = 1; // Sub filter for crisp compression
        const std::uint8_t* row = bmp.pixels.data() + static_cast<std::size_t>(y) * row_bytes;
        const std::size_t prefix = std::min<std::size_t>(4, row_bytes);
        for (std::size_t x = 0; x < prefix; ++x) {
            dst_raw[x] = row[x];
        }
        std::size_t x = prefix;
#if defined(__aarch64__) || defined(__ARM_NEON)
        for (; x + 16 <= row_bytes; x += 16) {
            vst1q_u8(dst_raw + x, vsubq_u8(vld1q_u8(row + x), vld1q_u8(row + x - 4)));
        }
#elif (defined(__x86_64__) || defined(_M_X64)) && defined(__SSSE3__)
        if (row_bytes >= 68 && image_has_avx512bw()) {
            x = png_sub_encode_avx512(row, dst_raw, x, row_bytes);
        }
        if (row_bytes >= 36 && fsus::detail::has_avx2()) {
            [&]() __attribute__((target("avx2"))) {
                for (; x + 32 <= row_bytes; x += 32) {
                    const auto v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(row + x));
                    const auto left = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(row + x - 4));
                    _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst_raw + x), _mm256_sub_epi8(v, left));
                }
            }();
        }
        for (; x + 16 <= row_bytes; x += 16) {
            _mm_storeu_si128(reinterpret_cast<__m128i*>(dst_raw + x),
                _mm_sub_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(row + x)),
                             _mm_loadu_si128(reinterpret_cast<const __m128i*>(row + x - 4))));
        }
#endif
        for (; x < row_bytes; ++x) {
            dst_raw[x] = static_cast<std::uint8_t>(row[x] - row[x - 4]);
        }
        dst_raw += row_bytes;
    }
    auto compressed = zip::zlib_compress(raw, 6);
    write_chunk("IDAT", compressed);
    write_chunk("IEND", {});
    return out;
}

// ============================================================================
// Pure C++23 JPEG Decoder & Q90 Baseline Encoder
// ============================================================================
namespace {

constexpr std::array<int, 64> ZigZag = {
     0,  1,  8, 16,  9,  2,  3, 10,
    17, 24, 32, 25, 18, 11,  4,  5,
    12, 19, 26, 33, 40, 48, 41, 34,
    27, 20, 13,  6,  7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36,
    29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46,
    53, 60, 61, 54, 47, 55, 62, 63
};

consteval std::array<std::uint8_t, 64> make_zigzag_transposed() noexcept {
    std::array<std::uint8_t, 64> zt{};
    for (std::size_t i = 0; i < 64; ++i) {
        const int orig = ZigZag[i];
        zt[i] = static_cast<std::uint8_t>((orig & 7) * 8 + (orig >> 3));
    }
    return zt;
}
inline constexpr std::array<std::uint8_t, 64> ZigZag_T = make_zigzag_transposed();

struct JpegHuffBase {
    static constexpr int FastBits = 9;
    static constexpr int FastSize = 1 << FastBits;
    bool present = false;
    std::array<int, 17> min_code;
    std::array<int, 17> max_code;
    std::array<int, 17> val_ptr;
    alignas(64) std::array<std::uint16_t, FastSize> fast_lut;
    std::array<std::uint8_t, 256> vals;
};

struct JpegDcHuffTable : JpegHuffBase {
    static constexpr int FastDcBits = 10;
    static constexpr int FastDcSize = 1 << FastDcBits;
    // Fused DC Huffman + extra-bits 10-bit LUT: (signed_diff << 4) | total_bits; 0 -> miss.
    alignas(64) std::array<std::int16_t, FastDcSize> fast_dc;
};

struct JpegAcHuffTable : JpegHuffBase {
    static constexpr int FastAcBits = 11;
    static constexpr int FastAcSize = 1 << FastAcBits;
    // Fused AC Huffman + extra-bits 11-bit LUT: (signed_val << 16) | (run << 4) | total_bits;
    // val == 0 && run == 0 -> EOB; val == 0 && run == 15 -> ZRL; 0 -> miss.
    alignas(64) std::array<std::int32_t, FastAcSize> fast_ac;
};

struct JpegQtEntry {
    std::int16_t q;
    std::uint8_t zzt;
    std::uint8_t hi_flags; // bit 0: zzt >= 32 (Pass 1 rows 4..7); bit 1: (zzt & 7) >= 4 (Pass 2 rows 4..7)
};

inline constexpr std::uint8_t kAnnexKBitsDcLum[16] = {0,1,5,1,1,1,1,1,1,0,0,0,0,0,0,0};
inline constexpr std::uint8_t kAnnexKValDcLum[12] = {0,1,2,3,4,5,6,7,8,9,10,11};
inline constexpr std::uint8_t kAnnexKBitsDcChr[16] = {0,3,1,1,1,1,1,1,1,1,1,0,0,0,0,0};
inline constexpr std::uint8_t kAnnexKValDcChr[12] = {0,1,2,3,4,5,6,7,8,9,10,11};
inline constexpr std::uint8_t kAnnexKBitsAcLum[16] = {0,2,1,3,3,2,4,3,5,5,4,4,0,0,1,0x7d};
inline constexpr std::uint8_t kAnnexKValAcLum[162] = {
    0x01,0x02,0x03,0x00,0x04,0x11,0x05,0x12,0x21,0x31,0x41,0x06,0x13,0x51,0x61,0x07,
    0x22,0x71,0x14,0x32,0x81,0x91,0xa1,0x08,0x23,0x42,0xb1,0xc1,0x15,0x52,0xd1,0xf0,
    0x24,0x33,0x62,0x72,0x82,0x09,0x0a,0x16,0x17,0x18,0x19,0x1a,0x25,0x26,0x27,0x28,
    0x29,0x2a,0x34,0x35,0x36,0x37,0x38,0x39,0x3a,0x43,0x44,0x45,0x46,0x47,0x48,0x49,
    0x4a,0x53,0x54,0x55,0x56,0x57,0x58,0x59,0x5a,0x63,0x64,0x65,0x66,0x67,0x68,0x69,
    0x6a,0x73,0x74,0x75,0x76,0x77,0x78,0x79,0x7a,0x83,0x84,0x85,0x86,0x87,0x88,0x89,
    0x8a,0x92,0x93,0x94,0x95,0x96,0x97,0x98,0x99,0x9a,0xa2,0xa3,0xa4,0xa5,0xa6,0xa7,
    0xa8,0xa9,0xaa,0xb2,0xb3,0xb4,0xb5,0xb6,0xb7,0xb8,0xb9,0xba,0xc2,0xc3,0xc4,0xc5,
    0xc6,0xc7,0xc8,0xc9,0xca,0xd2,0xd3,0xd4,0xd5,0xd6,0xd7,0xd8,0xd9,0xda,0xe1,0xe2,
    0xe3,0xe4,0xe5,0xe6,0xe7,0xe8,0xe9,0xea,0xf1,0xf2,0xf3,0xf4,0xf5,0xf6,0xf7,0xf8,
    0xf9,0xfa
};
inline constexpr std::uint8_t kAnnexKBitsAcChr[16] = {0,2,1,2,4,4,3,4,7,5,4,4,0,1,2,0x77};
inline constexpr std::uint8_t kAnnexKValAcChr[162] = {
    0x00,0x01,0x02,0x03,0x11,0x04,0x05,0x21,0x31,0x06,0x12,0x41,0x51,0x07,0x61,0x71,
    0x13,0x22,0x32,0x81,0x08,0x14,0x42,0x91,0xa1,0xb1,0xc1,0x09,0x23,0x33,0x52,0xf0,
    0x15,0x62,0x72,0xd1,0x0a,0x16,0x24,0x34,0xe1,0x25,0xf1,0x17,0x18,0x19,0x1a,0x26,
    0x27,0x28,0x29,0x2a,0x35,0x36,0x37,0x38,0x39,0x3a,0x43,0x44,0x45,0x46,0x47,0x48,
    0x49,0x4a,0x53,0x54,0x55,0x56,0x57,0x58,0x59,0x5a,0x63,0x64,0x65,0x66,0x67,0x68,
    0x69,0x6a,0x73,0x74,0x75,0x76,0x77,0x78,0x79,0x7a,0x82,0x83,0x84,0x85,0x86,0x87,
    0x88,0x89,0x8a,0x92,0x93,0x94,0x95,0x96,0x97,0x98,0x99,0x9a,0xa2,0xa3,0xa4,0xa5,
    0xa6,0xa7,0xa8,0xa9,0xaa,0xb2,0xb3,0xb4,0xb5,0xb6,0xb7,0xb8,0xb9,0xba,0xc2,0xc3,
    0xc4,0xc5,0xc6,0xc7,0xc8,0xc9,0xca,0xd2,0xd3,0xd4,0xd5,0xd6,0xd7,0xd8,0xd9,0xda,
    0xe2,0xe3,0xe4,0xe5,0xe6,0xe7,0xe8,0xe9,0xea,0xf2,0xf3,0xf4,0xf5,0xf6,0xf7,0xf8,
    0xf9,0xfa
};

[[gnu::noinline, nodiscard]] bool build_jpeg_huff_table(
    JpegHuffBase& ht, JpegDcHuffTable* dc_opt, JpegAcHuffTable* ac_opt,
    const std::uint8_t bits16[16], const std::uint8_t* vals, int total_syms) noexcept {
    ht.present = true;
    if (dc_opt) dc_opt->fast_dc.fill(0);
    if (ac_opt) ac_opt->fast_ac.fill(0);
    if (total_syms > 0) std::memcpy(ht.vals.data(), vals, static_cast<std::size_t>(total_syms));
    int code = 0, k = 0;
    int filled_end = 0;
    for (int i = 1; i <= 16; ++i) {
        const int count = bits16[i - 1];
        if (count == 0) {
            ht.max_code[static_cast<std::size_t>(i)] = -1;
        } else {
            ht.val_ptr[static_cast<std::size_t>(i)] = k;
            ht.min_code[static_cast<std::size_t>(i)] = code;
            if (i <= JpegHuffBase::FastBits) {
                const int shift = JpegHuffBase::FastBits - i;
                const int span = 1 << shift;
                if (((code + count) << shift) > JpegHuffBase::FastSize) return false;
                for (int j = 0; j < count; ++j) {
                    const int base = (code + j) << shift;
                    const std::uint8_t sym = ht.vals[static_cast<std::size_t>(k + j)];
                    const std::uint16_t packed = static_cast<std::uint16_t>((static_cast<unsigned>(i) << 8) | sym);
                    std::fill_n(ht.fast_lut.data() + base, span, packed);
                }
                filled_end = (code + count) << shift;
            }
            if (dc_opt && i <= JpegDcHuffTable::FastDcBits) {
                if (((code + count) << (JpegDcHuffTable::FastDcBits - i)) > JpegDcHuffTable::FastDcSize) return false;
                for (int j = 0; j < count; ++j) {
                    const std::uint8_t sym = ht.vals[static_cast<std::size_t>(k + j)];
                    if (sym > 11) continue;
                    if (sym == 0) {
                        const int sh = JpegDcHuffTable::FastDcBits - i;
                        const int base = (code + j) << sh;
                        std::fill_n(dc_opt->fast_dc.data() + base, 1 << sh, static_cast<std::int16_t>(i));
                    } else if (i + sym <= JpegDcHuffTable::FastDcBits) {
                        const int total = i + sym;
                        const int rem_sh = JpegDcHuffTable::FastDcBits - total;
                        const int rem_span = 1 << rem_sh;
                        const int half = 1 << (sym - 1);
                        const int neg_off = ((-1) << sym) + 1;
                        const int code_shifted = (code + j) << sym;
                        for (int extra = 0; extra < (1 << sym); ++extra) {
                            const int sv = (extra < half) ? (extra + neg_off) : extra;
                            const std::int16_t packed = static_cast<std::int16_t>(
                                (static_cast<std::uint16_t>(sv) << 4) | static_cast<std::uint16_t>(total));
                            const int base = (code_shifted | extra) << rem_sh;
                            std::fill_n(dc_opt->fast_dc.data() + base, rem_span, packed);
                        }
                    }
                }
            }
            if (ac_opt && i <= JpegAcHuffTable::FastAcBits) {
                if (((code + count) << (JpegAcHuffTable::FastAcBits - i)) > JpegAcHuffTable::FastAcSize) return false;
                for (int j = 0; j < count; ++j) {
                    const std::uint8_t sym = ht.vals[static_cast<std::size_t>(k + j)];
                    const int run = sym >> 4;
                    const int s = sym & 0x0F;
                    if (s == 0) {
                        if (run == 0 || run == 15) {
                            const int sh = JpegAcHuffTable::FastAcBits - i;
                            const int base = (code + j) << sh;
                            const std::int32_t packed = static_cast<std::int32_t>((run << 4) | i);
                            std::fill_n(ac_opt->fast_ac.data() + base, 1 << sh, packed);
                        }
                    } else if (i + s <= JpegAcHuffTable::FastAcBits) {
                        const int total = i + s;
                        const int rem_sh = JpegAcHuffTable::FastAcBits - total;
                        const int rem_span = 1 << rem_sh;
                        const int half = 1 << (s - 1);
                        const int neg_off = ((-1) << s) + 1;
                        const int code_shifted = (code + j) << s;
                        for (int extra = 0; extra < (1 << s); ++extra) {
                            const int sv = (extra < half) ? (extra + neg_off) : extra;
                            const std::int32_t packed = static_cast<std::int32_t>(
                                (static_cast<std::uint32_t>(sv) << 16) |
                                static_cast<std::uint32_t>((run << 4) | total));
                            const int base = (code_shifted | extra) << rem_sh;
                            std::fill_n(ac_opt->fast_ac.data() + base, rem_span, packed);
                        }
                    }
                }
            }
            code += count - 1;
            ht.max_code[static_cast<std::size_t>(i)] = code;
            k += count;
            code += 1;
        }
        code <<= 1;
    }
    if (filled_end < JpegHuffBase::FastSize) {
        std::fill_n(ht.fast_lut.data() + filled_end, JpegHuffBase::FastSize - filled_end, std::uint16_t{0});
    }
    return true;
}

[[maybe_unused]] [[gnu::always_inline]] inline void zero_coef16_32(std::int16_t coef[64]) noexcept {
#if defined(__aarch64__) || defined(__ARM_NEON)
    const int16x8_t z = vdupq_n_s16(0);
    vst1q_s16(coef + 0,  z); vst1q_s16(coef + 8,  z);
    vst1q_s16(coef + 16, z); vst1q_s16(coef + 24, z);
#elif (defined(__x86_64__) || defined(_M_X64)) && defined(__SSSE3__)
    const __m128i z = _mm_setzero_si128();
    _mm_store_si128(reinterpret_cast<__m128i*>(coef + 0),  z);
    _mm_store_si128(reinterpret_cast<__m128i*>(coef + 8),  z);
    _mm_store_si128(reinterpret_cast<__m128i*>(coef + 16), z);
    _mm_store_si128(reinterpret_cast<__m128i*>(coef + 24), z);
#else
    std::memset(coef, 0, 32 * sizeof(std::int16_t));
#endif
}

[[maybe_unused]] [[gnu::always_inline]] inline void zero_coef16_64(std::int16_t coef[64]) noexcept {
#if defined(__aarch64__) || defined(__ARM_NEON)
    const int16x8_t z = vdupq_n_s16(0);
    vst1q_s16(coef + 0,  z); vst1q_s16(coef + 8,  z);
    vst1q_s16(coef + 16, z); vst1q_s16(coef + 24, z);
    vst1q_s16(coef + 32, z); vst1q_s16(coef + 40, z);
    vst1q_s16(coef + 48, z); vst1q_s16(coef + 56, z);
#elif (defined(__x86_64__) || defined(_M_X64)) && defined(__SSSE3__)
    const __m128i z = _mm_setzero_si128();
    _mm_store_si128(reinterpret_cast<__m128i*>(coef + 0),  z);
    _mm_store_si128(reinterpret_cast<__m128i*>(coef + 8),  z);
    _mm_store_si128(reinterpret_cast<__m128i*>(coef + 16), z);
    _mm_store_si128(reinterpret_cast<__m128i*>(coef + 24), z);
    _mm_store_si128(reinterpret_cast<__m128i*>(coef + 32), z);
    _mm_store_si128(reinterpret_cast<__m128i*>(coef + 40), z);
    _mm_store_si128(reinterpret_cast<__m128i*>(coef + 48), z);
    _mm_store_si128(reinterpret_cast<__m128i*>(coef + 56), z);
#else
    std::memset(coef, 0, 64 * sizeof(std::int16_t));
#endif
}

constexpr std::int64_t dct_descale(std::int64_t x, int n) noexcept {
    return (x + (std::int64_t{1} << (n - 1))) >> n;
}

// 13-bit integer Loeffler-Ligtenberg-Moschytz (LLM) 8x8 IDCT (IJG jidctint scaling).
// Uses 64-bit intermediates to prevent overflow on extreme crafted quantization tables.
[[gnu::noinline]] void idct_8x8_safe(const std::array<int, 64>& coef, std::array<std::uint8_t, 64>& out) noexcept {
    constexpr int ConstBits = 13;
    constexpr int Pass1Bits = 2;
    constexpr std::int64_t F_0_298 =  2446;
    constexpr std::int64_t F_0_390 =  3196;
    constexpr std::int64_t F_0_541 =  4433;
    constexpr std::int64_t F_0_765 =  6270;
    constexpr std::int64_t F_0_899 =  7373;
    constexpr std::int64_t F_1_175 =  9633;
    constexpr std::int64_t F_1_501 = 12299;
    constexpr std::int64_t F_1_847 = 15137;
    constexpr std::int64_t F_1_961 = 16069;
    constexpr std::int64_t F_2_053 = 16819;
    constexpr std::int64_t F_2_562 = 20995;
    constexpr std::int64_t F_3_072 = 25172;

    std::int64_t ws[64];

    // Pass 1: rows
    for (int y = 0; y < 8; ++y) {
        const int* c = coef.data() + y * 8;
        std::int64_t* w = ws + y * 8;
        if ((c[1] | c[2] | c[3] | c[4] | c[5] | c[6] | c[7]) == 0) {
            const std::int64_t dc = static_cast<std::int64_t>(c[0]) << Pass1Bits;
            w[0] = dc; w[1] = dc; w[2] = dc; w[3] = dc;
            w[4] = dc; w[5] = dc; w[6] = dc; w[7] = dc;
            continue;
        }
        std::int64_t z2 = c[2], z3 = c[6];
        std::int64_t z1 = (z2 + z3) * F_0_541;
        std::int64_t tmp2 = z1 + z3 * (-F_1_847);
        std::int64_t tmp3 = z1 + z2 * F_0_765;

        z2 = c[0]; z3 = c[4];
        std::int64_t tmp0 = (z2 + z3) << ConstBits;
        std::int64_t tmp1 = (z2 - z3) << ConstBits;
        std::int64_t tmp10 = tmp0 + tmp3;
        std::int64_t tmp13 = tmp0 - tmp3;
        std::int64_t tmp11 = tmp1 + tmp2;
        std::int64_t tmp12 = tmp1 - tmp2;

        tmp0 = c[7]; tmp1 = c[5]; tmp2 = c[3]; tmp3 = c[1];
        z1 = tmp0 + tmp3; z2 = tmp1 + tmp2; z3 = tmp0 + tmp2;
        std::int64_t z4 = tmp1 + tmp3;
        std::int64_t z5 = (z3 + z4) * F_1_175;
        tmp0 *= F_0_298;
        tmp1 *= F_2_053;
        tmp2 *= F_3_072;
        tmp3 *= F_1_501;
        z1 *= -F_0_899;
        z2 *= -F_2_562;
        z3 *= -F_1_961;
        z4 *= -F_0_390;
        z3 += z5;
        z4 += z5;
        tmp0 += z1 + z3;
        tmp1 += z2 + z4;
        tmp2 += z2 + z3;
        tmp3 += z1 + z4;

        w[0] = dct_descale(tmp10 + tmp3, ConstBits - Pass1Bits);
        w[7] = dct_descale(tmp10 - tmp3, ConstBits - Pass1Bits);
        w[1] = dct_descale(tmp11 + tmp2, ConstBits - Pass1Bits);
        w[6] = dct_descale(tmp11 - tmp2, ConstBits - Pass1Bits);
        w[2] = dct_descale(tmp12 + tmp1, ConstBits - Pass1Bits);
        w[5] = dct_descale(tmp12 - tmp1, ConstBits - Pass1Bits);
        w[3] = dct_descale(tmp13 + tmp0, ConstBits - Pass1Bits);
        w[4] = dct_descale(tmp13 - tmp0, ConstBits - Pass1Bits);
    }

    // Pass 2: columns
    for (int x = 0; x < 8; ++x) {
        const std::int64_t* w = ws + x;
        if ((w[8] | w[16] | w[24] | w[32] | w[40] | w[48] | w[56]) == 0) {
            const std::uint8_t dc = clamp_u8(static_cast<int>(dct_descale(w[0], Pass1Bits + 3)) + 128);
            out[static_cast<std::size_t>(0 * 8 + x)] = dc;
            out[static_cast<std::size_t>(1 * 8 + x)] = dc;
            out[static_cast<std::size_t>(2 * 8 + x)] = dc;
            out[static_cast<std::size_t>(3 * 8 + x)] = dc;
            out[static_cast<std::size_t>(4 * 8 + x)] = dc;
            out[static_cast<std::size_t>(5 * 8 + x)] = dc;
            out[static_cast<std::size_t>(6 * 8 + x)] = dc;
            out[static_cast<std::size_t>(7 * 8 + x)] = dc;
            continue;
        }
        std::int64_t z2 = w[16], z3 = w[48];
        std::int64_t z1 = (z2 + z3) * F_0_541;
        std::int64_t tmp2 = z1 + z3 * (-F_1_847);
        std::int64_t tmp3 = z1 + z2 * F_0_765;

        std::int64_t tmp0 = (w[0] + w[32]) << ConstBits;
        std::int64_t tmp1 = (w[0] - w[32]) << ConstBits;
        std::int64_t tmp10 = tmp0 + tmp3;
        std::int64_t tmp13 = tmp0 - tmp3;
        std::int64_t tmp11 = tmp1 + tmp2;
        std::int64_t tmp12 = tmp1 - tmp2;

        tmp0 = w[56]; tmp1 = w[40]; tmp2 = w[24]; tmp3 = w[8];
        z1 = tmp0 + tmp3; z2 = tmp1 + tmp2; z3 = tmp0 + tmp2;
        std::int64_t z4 = tmp1 + tmp3;
        std::int64_t z5 = (z3 + z4) * F_1_175;
        tmp0 *= F_0_298;
        tmp1 *= F_2_053;
        tmp2 *= F_3_072;
        tmp3 *= F_1_501;
        z1 *= -F_0_899;
        z2 *= -F_2_562;
        z3 *= -F_1_961;
        z4 *= -F_0_390;
        z3 += z5;
        z4 += z5;
        tmp0 += z1 + z3;
        tmp1 += z2 + z4;
        tmp2 += z2 + z3;
        tmp3 += z1 + z4;

        constexpr int FinalShift = ConstBits + Pass1Bits + 3;
        out[static_cast<std::size_t>(0 * 8 + x)] = clamp_u8(static_cast<int>(dct_descale(tmp10 + tmp3, FinalShift)) + 128);
        out[static_cast<std::size_t>(7 * 8 + x)] = clamp_u8(static_cast<int>(dct_descale(tmp10 - tmp3, FinalShift)) + 128);
        out[static_cast<std::size_t>(1 * 8 + x)] = clamp_u8(static_cast<int>(dct_descale(tmp11 + tmp2, FinalShift)) + 128);
        out[static_cast<std::size_t>(6 * 8 + x)] = clamp_u8(static_cast<int>(dct_descale(tmp11 - tmp2, FinalShift)) + 128);
        out[static_cast<std::size_t>(2 * 8 + x)] = clamp_u8(static_cast<int>(dct_descale(tmp12 + tmp1, FinalShift)) + 128);
        out[static_cast<std::size_t>(5 * 8 + x)] = clamp_u8(static_cast<int>(dct_descale(tmp12 - tmp1, FinalShift)) + 128);
        out[static_cast<std::size_t>(3 * 8 + x)] = clamp_u8(static_cast<int>(dct_descale(tmp13 + tmp0, FinalShift)) + 128);
        out[static_cast<std::size_t>(4 * 8 + x)] = clamp_u8(static_cast<int>(dct_descale(tmp13 - tmp0, FinalShift)) + 128);
    }
}

// Q15 Loeffler-LLM constants (exact round(c * 32768), fit in int16_t for vqrdmulhq_s16 / _mm_mulhrs_epi16)
inline constexpr std::int16_t kLoefflerC1      = 32138; // cos(1*pi/16)
inline constexpr std::int16_t kLoefflerS1      =  6393; // sin(1*pi/16)
inline constexpr std::int16_t kLoefflerC3      = 27246; // cos(3*pi/16)
inline constexpr std::int16_t kLoefflerS3      = 18205; // sin(3*pi/16)
inline constexpr std::int16_t kLoefflerSq2M1   = 13573; // sqrt(2) - 1
inline constexpr std::int16_t kLoefflerSq2C6   = 17734; // sqrt(2) * cos(6*pi/16)
inline constexpr std::int16_t kLoefflerSq2S6M1 = 10045; // sqrt(2) * sin(6*pi/16) - 1

// Compile-time Q90 quantization tables + exact reciprocals (0 runtime divisions!)
struct Q90QuantTable {
    alignas(16) std::array<std::uint16_t, 64> q_raw{};
    alignas(16) std::array<std::uint16_t, 64> q4{};     // q * 4 (rounding bias before >> 3)
    alignas(16) std::array<std::uint16_t, 64> recip{};  // ceil(65536 / q) for exact ((v + q4) >> 3) * recip >> 16
    alignas(16) std::array<std::uint16_t, 64> q4_t{};   // Transposed layout for zero-2nd-transpose SIMD FDCT!
    alignas(16) std::array<std::uint16_t, 64> recip_t{};
    alignas(16) std::array<std::int16_t, 64> recip15_t{}; // ceil(32768 / q) for exact 1-op vqdmulhq_s16!
};

consteval Q90QuantTable make_q90_table(const std::array<int, 64>& base) noexcept {
    Q90QuantTable t{};
    for (std::size_t i = 0; i < 64; ++i) {
        int q = (base[i] * 20 + 50) / 100;
        if (q < 1) q = 1;
        if (q > 255) q = 255;
        t.q_raw[i] = static_cast<std::uint16_t>(q);
        t.q4[i] = static_cast<std::uint16_t>(q * 4);
        t.recip[i] = static_cast<std::uint16_t>((65536u + static_cast<unsigned>(q) - 1u) / static_cast<unsigned>(q));
        const std::size_t it = (i & 7uz) * 8uz + (i >> 3);
        t.q4_t[it] = t.q4[i];
        t.recip_t[it] = t.recip[i];
        t.recip15_t[it] = static_cast<std::int16_t>((32768u + static_cast<unsigned>(q) - 1u) / static_cast<unsigned>(q));
    }
    return t;
}

inline constexpr std::array<int, 64> kJpegBaseLum = {
    16,11,10,16,24,40,51,61, 12,12,14,19,26,58,60,55,
    14,13,16,24,40,57,69,56, 14,17,22,29,51,87,80,62,
    18,22,37,56,68,109,103,77, 24,35,55,64,81,104,113,92,
    49,64,78,87,103,121,120,101, 72,92,95,98,112,100,103,99
};
inline constexpr std::array<int, 64> kJpegBaseChr = {
    17,18,24,47,99,99,99,99, 18,21,26,66,99,99,99,99,
    24,26,56,99,99,99,99,99, 47,66,99,99,99,99,99,99,
    99,99,99,99,99,99,99,99, 99,99,99,99,99,99,99,99,
    99,99,99,99,99,99,99,99, 99,99,99,99,99,99,99,99
};
inline constexpr Q90QuantTable kQ90Lum = make_q90_table(kJpegBaseLum);
inline constexpr Q90QuantTable kQ90Chr = make_q90_table(kJpegBaseChr);

#if defined(__aarch64__) || defined(__ARM_NEON)

[[gnu::always_inline]] inline void transpose_8x8_s16_neon(
    int16x8_t& r0, int16x8_t& r1, int16x8_t& r2, int16x8_t& r3,
    int16x8_t& r4, int16x8_t& r5, int16x8_t& r6, int16x8_t& r7) noexcept {
    // Stage 1: 16-bit pairs
    int16x8_t a0 = vtrn1q_s16(r0, r1), a1 = vtrn2q_s16(r0, r1);
    int16x8_t a2 = vtrn1q_s16(r2, r3), a3 = vtrn2q_s16(r2, r3);
    int16x8_t a4 = vtrn1q_s16(r4, r5), a5 = vtrn2q_s16(r4, r5);
    int16x8_t a6 = vtrn1q_s16(r6, r7), a7 = vtrn2q_s16(r6, r7);
    // Stage 2: 32-bit quads
    int32x4_t b0 = vtrn1q_s32(vreinterpretq_s32_s16(a0), vreinterpretq_s32_s16(a2));
    int32x4_t b2 = vtrn2q_s32(vreinterpretq_s32_s16(a0), vreinterpretq_s32_s16(a2));
    int32x4_t b1 = vtrn1q_s32(vreinterpretq_s32_s16(a1), vreinterpretq_s32_s16(a3));
    int32x4_t b3 = vtrn2q_s32(vreinterpretq_s32_s16(a1), vreinterpretq_s32_s16(a3));
    int32x4_t b4 = vtrn1q_s32(vreinterpretq_s32_s16(a4), vreinterpretq_s32_s16(a6));
    int32x4_t b6 = vtrn2q_s32(vreinterpretq_s32_s16(a4), vreinterpretq_s32_s16(a6));
    int32x4_t b5 = vtrn1q_s32(vreinterpretq_s32_s16(a5), vreinterpretq_s32_s16(a7));
    int32x4_t b7 = vtrn2q_s32(vreinterpretq_s32_s16(a5), vreinterpretq_s32_s16(a7));
    // Stage 3: 64-bit halves
    r0 = vreinterpretq_s16_s64(vtrn1q_s64(vreinterpretq_s64_s32(b0), vreinterpretq_s64_s32(b4)));
    r4 = vreinterpretq_s16_s64(vtrn2q_s64(vreinterpretq_s64_s32(b0), vreinterpretq_s64_s32(b4)));
    r1 = vreinterpretq_s16_s64(vtrn1q_s64(vreinterpretq_s64_s32(b1), vreinterpretq_s64_s32(b5)));
    r5 = vreinterpretq_s16_s64(vtrn2q_s64(vreinterpretq_s64_s32(b1), vreinterpretq_s64_s32(b5)));
    r2 = vreinterpretq_s16_s64(vtrn1q_s64(vreinterpretq_s64_s32(b2), vreinterpretq_s64_s32(b6)));
    r6 = vreinterpretq_s16_s64(vtrn2q_s64(vreinterpretq_s64_s32(b2), vreinterpretq_s64_s32(b6)));
    r3 = vreinterpretq_s16_s64(vtrn1q_s64(vreinterpretq_s64_s32(b3), vreinterpretq_s64_s32(b7)));
    r7 = vreinterpretq_s16_s64(vtrn2q_s64(vreinterpretq_s64_s32(b3), vreinterpretq_s64_s32(b7)));
}

[[gnu::always_inline]] inline void fdct_1d_8col_neon(
    int16x8_t& x0, int16x8_t& x1, int16x8_t& x2, int16x8_t& x3,
    int16x8_t& x4, int16x8_t& x5, int16x8_t& x6, int16x8_t& x7) noexcept {
    const int16x8_t c1 = vdupq_n_s16(kLoefflerC1);
    const int16x8_t s1 = vdupq_n_s16(kLoefflerS1);
    const int16x8_t c3 = vdupq_n_s16(kLoefflerC3);
    const int16x8_t s3 = vdupq_n_s16(kLoefflerS3);
    const int16x8_t sq2m1 = vdupq_n_s16(kLoefflerSq2M1);
    const int16x8_t sq2c6 = vdupq_n_s16(kLoefflerSq2C6);
    const int16x8_t sq2s6m1 = vdupq_n_s16(kLoefflerSq2S6M1);

    const int16x8_t v0 = vaddq_s16(x0, x7), v7 = vsubq_s16(x0, x7);
    const int16x8_t v1 = vaddq_s16(x1, x6), v6 = vsubq_s16(x1, x6);
    const int16x8_t v2 = vaddq_s16(x2, x5), v5 = vsubq_s16(x2, x5);
    const int16x8_t v3 = vaddq_s16(x3, x4), v4 = vsubq_s16(x3, x4);

    const int16x8_t t0 = vaddq_s16(v0, v3), t3 = vsubq_s16(v0, v3);
    const int16x8_t t1 = vaddq_s16(v1, v2), t2 = vsubq_s16(v1, v2);
    x0 = vaddq_s16(t0, t1);
    x4 = vsubq_s16(t0, t1);
    x2 = vaddq_s16(vaddq_s16(t3, vqrdmulhq_s16(t3, sq2s6m1)), vqrdmulhq_s16(t2, sq2c6));
    x6 = vsubq_s16(vqrdmulhq_s16(t3, sq2c6), vaddq_s16(t2, vqrdmulhq_s16(t2, sq2s6m1)));

    const int16x8_t a4 = vaddq_s16(vqrdmulhq_s16(v4, c3), vqrdmulhq_s16(v7, s3));
    const int16x8_t a7 = vsubq_s16(vqrdmulhq_s16(v7, c3), vqrdmulhq_s16(v4, s3));
    const int16x8_t a5 = vaddq_s16(vqrdmulhq_s16(v5, c1), vqrdmulhq_s16(v6, s1));
    const int16x8_t a6 = vsubq_s16(vqrdmulhq_s16(v6, c1), vqrdmulhq_s16(v5, s1));

    const int16x8_t b7 = vaddq_s16(a7, a5), b5 = vsubq_s16(a7, a5);
    const int16x8_t b4 = vaddq_s16(a4, a6), b6 = vsubq_s16(a4, a6);
    x1 = vaddq_s16(b7, b4);
    x7 = vsubq_s16(b7, b4);
    x3 = vaddq_s16(b5, vqrdmulhq_s16(b5, sq2m1));
    x5 = vaddq_s16(b6, vqrdmulhq_s16(b6, sq2m1));
}

[[gnu::always_inline]] inline void idct_1d_8col_neon(
    int16x8_t& y0, int16x8_t& y1, int16x8_t& y2, int16x8_t& y3,
    int16x8_t& y4, int16x8_t& y5, int16x8_t& y6, int16x8_t& y7) noexcept {
    const int16x8_t c1 = vdupq_n_s16(kLoefflerC1);
    const int16x8_t s1 = vdupq_n_s16(kLoefflerS1);
    const int16x8_t c3 = vdupq_n_s16(kLoefflerC3);
    const int16x8_t s3 = vdupq_n_s16(kLoefflerS3);
    const int16x8_t sq2m1 = vdupq_n_s16(kLoefflerSq2M1);
    const int16x8_t sq2c6 = vdupq_n_s16(kLoefflerSq2C6);
    const int16x8_t sq2s6m1 = vdupq_n_s16(kLoefflerSq2S6M1);

    const int16x8_t t0 = vaddq_s16(y0, y4), t1 = vsubq_s16(y0, y4);
    const int16x8_t t3 = vaddq_s16(vaddq_s16(y2, vqrdmulhq_s16(y2, sq2s6m1)), vqrdmulhq_s16(y6, sq2c6));
    const int16x8_t t2 = vsubq_s16(vqrdmulhq_s16(y2, sq2c6), vaddq_s16(y6, vqrdmulhq_s16(y6, sq2s6m1)));
    const int16x8_t s0 = vaddq_s16(t0, t3), s3_ = vsubq_s16(t0, t3);
    const int16x8_t s1_ = vaddq_s16(t1, t2), s2 = vsubq_s16(t1, t2);

    const int16x8_t b7 = vaddq_s16(y1, y7), b4 = vsubq_s16(y1, y7);
    const int16x8_t b5 = vaddq_s16(y3, vqrdmulhq_s16(y3, sq2m1));
    const int16x8_t b6 = vaddq_s16(y5, vqrdmulhq_s16(y5, sq2m1));
    const int16x8_t a7 = vaddq_s16(b7, b5), a5 = vsubq_s16(b7, b5);
    const int16x8_t a4 = vaddq_s16(b4, b6), a6 = vsubq_s16(b4, b6);

    const int16x8_t v7 = vaddq_s16(vqrdmulhq_s16(a7, c3), vqrdmulhq_s16(a4, s3));
    const int16x8_t v4 = vsubq_s16(vqrdmulhq_s16(a4, c3), vqrdmulhq_s16(a7, s3));
    const int16x8_t v6 = vaddq_s16(vqrdmulhq_s16(a6, c1), vqrdmulhq_s16(a5, s1));
    const int16x8_t v5 = vsubq_s16(vqrdmulhq_s16(a5, c1), vqrdmulhq_s16(a6, s1));

    y0 = vaddq_s16(s0, v7);  y7 = vsubq_s16(s0, v7);
    y1 = vaddq_s16(s1_, v6); y6 = vsubq_s16(s1_, v6);
    y2 = vaddq_s16(s2, v5);  y5 = vsubq_s16(s2, v5);
    y3 = vaddq_s16(s3_, v4); y4 = vsubq_s16(s3_, v4);
}

[[gnu::always_inline]] inline void idct_1d_8col_neon_top4(
    int16x8_t& y0, int16x8_t& y1, int16x8_t& y2, int16x8_t& y3,
    int16x8_t& y4, int16x8_t& y5, int16x8_t& y6, int16x8_t& y7) noexcept {
    const int16x8_t c1 = vdupq_n_s16(kLoefflerC1);
    const int16x8_t s1 = vdupq_n_s16(kLoefflerS1);
    const int16x8_t c3 = vdupq_n_s16(kLoefflerC3);
    const int16x8_t s3 = vdupq_n_s16(kLoefflerS3);
    const int16x8_t sq2m1 = vdupq_n_s16(kLoefflerSq2M1);
    const int16x8_t sq2c6 = vdupq_n_s16(kLoefflerSq2C6);
    const int16x8_t sq2s6m1 = vdupq_n_s16(kLoefflerSq2S6M1);

    const int16x8_t t3 = vaddq_s16(y2, vqrdmulhq_s16(y2, sq2s6m1));
    const int16x8_t t2 = vqrdmulhq_s16(y2, sq2c6);
    const int16x8_t s0 = vaddq_s16(y0, t3), s3_ = vsubq_s16(y0, t3);
    const int16x8_t s1_ = vaddq_s16(y0, t2), s2 = vsubq_s16(y0, t2);

    const int16x8_t b5 = vaddq_s16(y3, vqrdmulhq_s16(y3, sq2m1));
    const int16x8_t a7 = vaddq_s16(y1, b5), a5 = vsubq_s16(y1, b5);

    const int16x8_t v7 = vaddq_s16(vqrdmulhq_s16(a7, c3), vqrdmulhq_s16(y1, s3));
    const int16x8_t v4 = vsubq_s16(vqrdmulhq_s16(y1, c3), vqrdmulhq_s16(a7, s3));
    const int16x8_t v6 = vaddq_s16(vqrdmulhq_s16(y1, c1), vqrdmulhq_s16(a5, s1));
    const int16x8_t v5 = vsubq_s16(vqrdmulhq_s16(a5, c1), vqrdmulhq_s16(y1, s1));

    y0 = vaddq_s16(s0, v7);  y7 = vsubq_s16(s0, v7);
    y1 = vaddq_s16(s1_, v6); y6 = vsubq_s16(s1_, v6);
    y2 = vaddq_s16(s2, v5);  y5 = vsubq_s16(s2, v5);
    y3 = vaddq_s16(s3_, v4); y4 = vsubq_s16(s3_, v4);
}

[[gnu::always_inline]] inline void idct_1d_4col_neon(
    int16x4_t& y0, int16x4_t& y1, int16x4_t& y2, int16x4_t& y3,
    int16x4_t& y4, int16x4_t& y5, int16x4_t& y6, int16x4_t& y7) noexcept {
    const int16x4_t c1 = vdup_n_s16(kLoefflerC1);
    const int16x4_t s1 = vdup_n_s16(kLoefflerS1);
    const int16x4_t c3 = vdup_n_s16(kLoefflerC3);
    const int16x4_t s3 = vdup_n_s16(kLoefflerS3);
    const int16x4_t sq2m1 = vdup_n_s16(kLoefflerSq2M1);
    const int16x4_t sq2c6 = vdup_n_s16(kLoefflerSq2C6);
    const int16x4_t sq2s6m1 = vdup_n_s16(kLoefflerSq2S6M1);

    const int16x4_t t0 = vadd_s16(y0, y4), t1 = vsub_s16(y0, y4);
    const int16x4_t t3 = vadd_s16(vadd_s16(y2, vqrdmulh_s16(y2, sq2s6m1)), vqrdmulh_s16(y6, sq2c6));
    const int16x4_t t2 = vsub_s16(vqrdmulh_s16(y2, sq2c6), vadd_s16(y6, vqrdmulh_s16(y6, sq2s6m1)));
    const int16x4_t s0 = vadd_s16(t0, t3), s3_ = vsub_s16(t0, t3);
    const int16x4_t s1_ = vadd_s16(t1, t2), s2 = vsub_s16(t1, t2);

    const int16x4_t b7 = vadd_s16(y1, y7), b4 = vsub_s16(y1, y7);
    const int16x4_t b5 = vadd_s16(y3, vqrdmulh_s16(y3, sq2m1));
    const int16x4_t b6 = vadd_s16(y5, vqrdmulh_s16(y5, sq2m1));
    const int16x4_t a7 = vadd_s16(b7, b5), a5 = vsub_s16(b7, b5);
    const int16x4_t a4 = vadd_s16(b4, b6), a6 = vsub_s16(b4, b6);

    const int16x4_t v7 = vadd_s16(vqrdmulh_s16(a7, c3), vqrdmulh_s16(a4, s3));
    const int16x4_t v4 = vsub_s16(vqrdmulh_s16(a4, c3), vqrdmulh_s16(a7, s3));
    const int16x4_t v6 = vadd_s16(vqrdmulh_s16(a6, c1), vqrdmulh_s16(a5, s1));
    const int16x4_t v5 = vsub_s16(vqrdmulh_s16(a5, c1), vqrdmulh_s16(a6, s1));

    y0 = vadd_s16(s0, v7);  y7 = vsub_s16(s0, v7);
    y1 = vadd_s16(s1_, v6); y6 = vsub_s16(s1_, v6);
    y2 = vadd_s16(s2, v5);  y5 = vsub_s16(s2, v5);
    y3 = vadd_s16(s3_, v4); y4 = vsub_s16(s3_, v4);
}

[[gnu::always_inline]] inline void idct_1d_4col_neon_top4(
    int16x4_t& y0, int16x4_t& y1, int16x4_t& y2, int16x4_t& y3,
    int16x4_t& y4, int16x4_t& y5, int16x4_t& y6, int16x4_t& y7) noexcept {
    const int16x4_t c1 = vdup_n_s16(kLoefflerC1);
    const int16x4_t s1 = vdup_n_s16(kLoefflerS1);
    const int16x4_t c3 = vdup_n_s16(kLoefflerC3);
    const int16x4_t s3 = vdup_n_s16(kLoefflerS3);
    const int16x4_t sq2m1 = vdup_n_s16(kLoefflerSq2M1);
    const int16x4_t sq2c6 = vdup_n_s16(kLoefflerSq2C6);
    const int16x4_t sq2s6m1 = vdup_n_s16(kLoefflerSq2S6M1);

    const int16x4_t t3 = vadd_s16(y2, vqrdmulh_s16(y2, sq2s6m1));
    const int16x4_t t2 = vqrdmulh_s16(y2, sq2c6);
    const int16x4_t s0 = vadd_s16(y0, t3), s3_ = vsub_s16(y0, t3);
    const int16x4_t s1_ = vadd_s16(y0, t2), s2 = vsub_s16(y0, t2);

    const int16x4_t b5 = vadd_s16(y3, vqrdmulh_s16(y3, sq2m1));
    const int16x4_t a7 = vadd_s16(y1, b5), a5 = vsub_s16(y1, b5);

    const int16x4_t v7 = vadd_s16(vqrdmulh_s16(a7, c3), vqrdmulh_s16(y1, s3));
    const int16x4_t v4 = vsub_s16(vqrdmulh_s16(y1, c3), vqrdmulh_s16(a7, s3));
    const int16x4_t v6 = vadd_s16(vqrdmulh_s16(y1, c1), vqrdmulh_s16(a5, s1));
    const int16x4_t v5 = vsub_s16(vqrdmulh_s16(a5, c1), vqrdmulh_s16(y1, s1));

    y0 = vadd_s16(s0, v7);  y7 = vsub_s16(s0, v7);
    y1 = vadd_s16(s1_, v6); y6 = vsub_s16(s1_, v6);
    y2 = vadd_s16(s2, v5);  y5 = vsub_s16(s2, v5);
    y3 = vadd_s16(s3_, v4); y4 = vsub_s16(s3_, v4);
}

[[gnu::always_inline]] inline void transpose_8x4_to_4x8_s16_neon(
    int16x4_t d0, int16x4_t d1, int16x4_t d2, int16x4_t d3,
    int16x4_t d4, int16x4_t d5, int16x4_t d6, int16x4_t d7,
    int16x8_t& r0, int16x8_t& r1, int16x8_t& r2, int16x8_t& r3) noexcept {
    const int16x4_t a0 = vtrn1_s16(d0, d1), a1 = vtrn2_s16(d0, d1);
    const int16x4_t a2 = vtrn1_s16(d2, d3), a3 = vtrn2_s16(d2, d3);
    const int16x4_t a4 = vtrn1_s16(d4, d5), a5 = vtrn2_s16(d4, d5);
    const int16x4_t a6 = vtrn1_s16(d6, d7), a7 = vtrn2_s16(d6, d7);

    const int16x4_t b0 = vreinterpret_s16_s32(vtrn1_s32(vreinterpret_s32_s16(a0), vreinterpret_s32_s16(a2)));
    const int16x4_t b2 = vreinterpret_s16_s32(vtrn2_s32(vreinterpret_s32_s16(a0), vreinterpret_s32_s16(a2)));
    const int16x4_t b1 = vreinterpret_s16_s32(vtrn1_s32(vreinterpret_s32_s16(a1), vreinterpret_s32_s16(a3)));
    const int16x4_t b3 = vreinterpret_s16_s32(vtrn2_s32(vreinterpret_s32_s16(a1), vreinterpret_s32_s16(a3)));
    const int16x4_t b4 = vreinterpret_s16_s32(vtrn1_s32(vreinterpret_s32_s16(a4), vreinterpret_s32_s16(a6)));
    const int16x4_t b6 = vreinterpret_s16_s32(vtrn2_s32(vreinterpret_s32_s16(a4), vreinterpret_s32_s16(a6)));
    const int16x4_t b5 = vreinterpret_s16_s32(vtrn1_s32(vreinterpret_s32_s16(a5), vreinterpret_s32_s16(a7)));
    const int16x4_t b7 = vreinterpret_s16_s32(vtrn2_s32(vreinterpret_s32_s16(a5), vreinterpret_s32_s16(a7)));

    r0 = vcombine_s16(b0, b4);
    r1 = vcombine_s16(b1, b5);
    r2 = vcombine_s16(b2, b6);
    r3 = vcombine_s16(b3, b7);
}

// coef_t is stored TRANSPOSED (scattered via ZigZag_T): Pass 1 -> single transpose -> Pass 2 -> directly row-major!
// Sparse on BOTH Pass 1 (bit 0: rows 4..7) AND Pass 2 (bit 1: cols 4..7) + 8x4 half-transpose!
[[gnu::always_inline]] inline void idct_8x8_simd_s16_rows_t(
    const std::int16_t coef_t[64], std::uint8_t hi_flags, int16x8_t out_rows[8]) noexcept {
    int16x8_t r0, r1, r2, r3, r4, r5, r6, r7;
    if ((hi_flags & 2u) == 0u) [[likely]] {
        // Columns 4..7 of coef_t are all zero -> 4-lane Pass 1 + 8x4 transpose + top4 Pass 2!
        int16x4_t d0 = vshl_n_s16(vld1_s16(coef_t + 0),  1);
        int16x4_t d1 = vshl_n_s16(vld1_s16(coef_t + 8),  1);
        int16x4_t d2 = vshl_n_s16(vld1_s16(coef_t + 16), 1);
        int16x4_t d3 = vshl_n_s16(vld1_s16(coef_t + 24), 1);
        int16x4_t d4, d5, d6, d7;
        if ((hi_flags & 1u) == 0u) [[likely]] {
            idct_1d_4col_neon_top4(d0, d1, d2, d3, d4, d5, d6, d7);
        } else {
            d4 = vshl_n_s16(vld1_s16(coef_t + 32), 1);
            d5 = vshl_n_s16(vld1_s16(coef_t + 40), 1);
            d6 = vshl_n_s16(vld1_s16(coef_t + 48), 1);
            d7 = vshl_n_s16(vld1_s16(coef_t + 56), 1);
            idct_1d_4col_neon(d0, d1, d2, d3, d4, d5, d6, d7);
        }
        d0 = vrshr_n_s16(d0, 1); d1 = vrshr_n_s16(d1, 1);
        d2 = vrshr_n_s16(d2, 1); d3 = vrshr_n_s16(d3, 1);
        d4 = vrshr_n_s16(d4, 1); d5 = vrshr_n_s16(d5, 1);
        d6 = vrshr_n_s16(d6, 1); d7 = vrshr_n_s16(d7, 1);
        transpose_8x4_to_4x8_s16_neon(d0, d1, d2, d3, d4, d5, d6, d7, r0, r1, r2, r3);
        idct_1d_8col_neon_top4(r0, r1, r2, r3, r4, r5, r6, r7);
    } else {
        r0 = vshlq_n_s16(vld1q_s16(coef_t + 0),  1);
        r1 = vshlq_n_s16(vld1q_s16(coef_t + 8),  1);
        r2 = vshlq_n_s16(vld1q_s16(coef_t + 16), 1);
        r3 = vshlq_n_s16(vld1q_s16(coef_t + 24), 1);
        if ((hi_flags & 1u) == 0u) [[likely]] {
            idct_1d_8col_neon_top4(r0, r1, r2, r3, r4, r5, r6, r7);
        } else {
            r4 = vshlq_n_s16(vld1q_s16(coef_t + 32), 1);
            r5 = vshlq_n_s16(vld1q_s16(coef_t + 40), 1);
            r6 = vshlq_n_s16(vld1q_s16(coef_t + 48), 1);
            r7 = vshlq_n_s16(vld1q_s16(coef_t + 56), 1);
            idct_1d_8col_neon(r0, r1, r2, r3, r4, r5, r6, r7);
        }
        r0 = vrshrq_n_s16(r0, 1); r1 = vrshrq_n_s16(r1, 1);
        r2 = vrshrq_n_s16(r2, 1); r3 = vrshrq_n_s16(r3, 1);
        r4 = vrshrq_n_s16(r4, 1); r5 = vrshrq_n_s16(r5, 1);
        r6 = vrshrq_n_s16(r6, 1); r7 = vrshrq_n_s16(r7, 1);
        transpose_8x8_s16_neon(r0, r1, r2, r3, r4, r5, r6, r7);
        // Pass 2 on columns produces row-major output directly (0 second transpose!)
        idct_1d_8col_neon(r0, r1, r2, r3, r4, r5, r6, r7);
    }
    out_rows[0] = vrshrq_n_s16(r0, 3);
    out_rows[1] = vrshrq_n_s16(r1, 3);
    out_rows[2] = vrshrq_n_s16(r2, 3);
    out_rows[3] = vrshrq_n_s16(r3, 3);
    out_rows[4] = vrshrq_n_s16(r4, 3);
    out_rows[5] = vrshrq_n_s16(r5, 3);
    out_rows[6] = vrshrq_n_s16(r6, 3);
    out_rows[7] = vrshrq_n_s16(r7, 3);
}

[[gnu::noinline]] void idct_8x8_simd_s16_t(const std::int16_t coef_t[64], std::uint8_t hi_flags, std::uint8_t out[64]) noexcept {
    int16x8_t rows[8];
    idct_8x8_simd_s16_rows_t(coef_t, hi_flags, rows);
    const int16x8_t bias = vdupq_n_s16(128);
    vst1_u8(out + 0,  vqmovun_s16(vaddq_s16(rows[0], bias)));
    vst1_u8(out + 8,  vqmovun_s16(vaddq_s16(rows[1], bias)));
    vst1_u8(out + 16, vqmovun_s16(vaddq_s16(rows[2], bias)));
    vst1_u8(out + 24, vqmovun_s16(vaddq_s16(rows[3], bias)));
    vst1_u8(out + 32, vqmovun_s16(vaddq_s16(rows[4], bias)));
    vst1_u8(out + 40, vqmovun_s16(vaddq_s16(rows[5], bias)));
    vst1_u8(out + 48, vqmovun_s16(vaddq_s16(rows[6], bias)));
    vst1_u8(out + 56, vqmovun_s16(vaddq_s16(rows[7], bias)));
}

// Fused 4:4:4 YCbCr(int16 centered at 0) -> RGBA8 row (zero comp_blocks u8 store/reload roundtrip!)
[[gnu::always_inline]] inline void ycbcr16_to_rgba_row_neon(
    int16x8_t y_raw, int16x8_t cb_raw, int16x8_t cr_raw, std::uint8_t* rgba_out) noexcept {
    const int16x8_t c128 = vdupq_n_s16(128);
    const int16x8_t c127 = vdupq_n_s16(127);
    const int16x8_t cm128 = vdupq_n_s16(-128);
    const int16x8_t y16  = vaddq_s16(vmaxq_s16(vminq_s16(y_raw, c127), cm128), c128);
    const int16x8_t cb16 = vmaxq_s16(vminq_s16(cb_raw, c127), cm128);
    const int16x8_t cr16 = vmaxq_s16(vminq_s16(cr_raw, c127), cm128);
    const int16x8_t r16  = vaddq_s16(y16, vrshrq_n_s16(vmulq_n_s16(cr16, 179), 7));
    const int16x8_t g16  = vsubq_s16(y16, vrshrq_n_s16(vmlaq_n_s16(vmulq_n_s16(cb16, 44), cr16, 91), 7));
    const int16x8_t b16  = vaddq_s16(y16, vrshrq_n_s16(vmulq_n_s16(cb16, 227), 7));
    uint8x8x4_t px;
    px.val[0] = vqmovun_s16(r16);
    px.val[1] = vqmovun_s16(g16);
    px.val[2] = vqmovun_s16(b16);
    px.val[3] = vdup_n_u8(255);
    vst4_u8(rgba_out, px);
}

// 2-MCU (16-pixel) fused YCbCr(int16) -> RGBA8 store via single 64-byte vst4q_u8!
[[gnu::always_inline]] inline void ycbcr16_to_rgba_row16_neon(
    int16x8_t y0, int16x8_t cb0, int16x8_t cr0,
    int16x8_t y1, int16x8_t cb1, int16x8_t cr1,
    std::uint8_t* rgba_out) noexcept {
    const int16x8_t c128 = vdupq_n_s16(128);
    const int16x8_t c127 = vdupq_n_s16(127);
    const int16x8_t cm128 = vdupq_n_s16(-128);
    const int16x8_t ya  = vaddq_s16(vmaxq_s16(vminq_s16(y0, c127), cm128), c128);
    const int16x8_t cba = vmaxq_s16(vminq_s16(cb0, c127), cm128);
    const int16x8_t cra = vmaxq_s16(vminq_s16(cr0, c127), cm128);
    const int16x8_t ra  = vaddq_s16(ya, vrshrq_n_s16(vmulq_n_s16(cra, 179), 7));
    const int16x8_t ga  = vsubq_s16(ya, vrshrq_n_s16(vmlaq_n_s16(vmulq_n_s16(cba, 44), cra, 91), 7));
    const int16x8_t ba  = vaddq_s16(ya, vrshrq_n_s16(vmulq_n_s16(cba, 227), 7));

    const int16x8_t yb  = vaddq_s16(vmaxq_s16(vminq_s16(y1, c127), cm128), c128);
    const int16x8_t cbb = vmaxq_s16(vminq_s16(cb1, c127), cm128);
    const int16x8_t crb = vmaxq_s16(vminq_s16(cr1, c127), cm128);
    const int16x8_t rb  = vaddq_s16(yb, vrshrq_n_s16(vmulq_n_s16(crb, 179), 7));
    const int16x8_t gb  = vsubq_s16(yb, vrshrq_n_s16(vmlaq_n_s16(vmulq_n_s16(cbb, 44), crb, 91), 7));
    const int16x8_t bb  = vaddq_s16(yb, vrshrq_n_s16(vmulq_n_s16(cbb, 227), 7));

    uint8x16x4_t px;
    px.val[0] = vqmovun_high_s16(vqmovun_s16(ra), rb);
    px.val[1] = vqmovun_high_s16(vqmovun_s16(ga), gb);
    px.val[2] = vqmovun_high_s16(vqmovun_s16(ba), bb);
    px.val[3] = vdupq_n_u8(255);
    vst4q_u8(rgba_out, px);
}

// Compile-time vqtbl4q_u8 byte permutation tables for 8x8 int16 ZigZag gather (0 memory spills!)
struct NeonZzTables {
    alignas(16) std::array<std::array<std::uint8_t, 16>, 8> lo{};
    alignas(16) std::array<std::array<std::uint8_t, 16>, 8> hi{};
};

consteval NeonZzTables make_neon_zz_tables_transposed() noexcept {
    NeonZzTables t{};
    for (std::size_t c = 0; c < 8; ++c) {
        for (std::size_t e = 0; e < 8; ++e) {
            const int orig = ZigZag[c * 8 + e];
            // Fold the 2nd 8x8 transpose directly into vqtbl4q_u8 gather indices!
            const int src = (orig & 7) * 8 + (orig >> 3);
            if (src < 32) {
                t.lo[c][e * 2 + 0] = static_cast<std::uint8_t>(src * 2);
                t.lo[c][e * 2 + 1] = static_cast<std::uint8_t>(src * 2 + 1);
                t.hi[c][e * 2 + 0] = 0xFFu;
                t.hi[c][e * 2 + 1] = 0xFFu;
            } else {
                t.lo[c][e * 2 + 0] = 0xFFu;
                t.lo[c][e * 2 + 1] = 0xFFu;
                t.hi[c][e * 2 + 0] = static_cast<std::uint8_t>((src - 32) * 2);
                t.hi[c][e * 2 + 1] = static_cast<std::uint8_t>((src - 32) * 2 + 1);
            }
        }
    }
    return t;
}

inline constexpr NeonZzTables kNeonZzTbl = make_neon_zz_tables_transposed();

// Returns 64-bit non-zero bitmask over out_zz[0..63] (bit k == 1 iff out_zz[k] != 0)
[[nodiscard]] inline std::uint64_t fdct_quant_8x8_neon(
    int16x8_t r0, int16x8_t r1, int16x8_t r2, int16x8_t r3,
    int16x8_t r4, int16x8_t r5, int16x8_t r6, int16x8_t r7,
    const Q90QuantTable& qt, std::int16_t out_zz[64]) noexcept {
    // Pass 1 (scale << 1) on columns, transpose, Pass 2 on rows -> stays transposed;
    // quantize via transposed qt.{q4_t,recip_t} and gather via transposed kNeonZzTbl (eliminates 2nd transpose!).
    r0 = vshlq_n_s16(r0, 1); r1 = vshlq_n_s16(r1, 1);
    r2 = vshlq_n_s16(r2, 1); r3 = vshlq_n_s16(r3, 1);
    r4 = vshlq_n_s16(r4, 1); r5 = vshlq_n_s16(r5, 1);
    r6 = vshlq_n_s16(r6, 1); r7 = vshlq_n_s16(r7, 1);
    fdct_1d_8col_neon(r0, r1, r2, r3, r4, r5, r6, r7);
    transpose_8x8_s16_neon(r0, r1, r2, r3, r4, r5, r6, r7);
    fdct_1d_8col_neon(r0, r1, r2, r3, r4, r5, r6, r7);

    // Bit-exact 1-instruction vqdmulhq_s16 quantization (0 divisions, -96 NEON ops/MCU!):
    // Verified exhaustively for all Q90 q in [2..24] and u in [0..2048].
    auto quant_row = [&](int16x8_t v, std::size_t off) noexcept -> int16x8_t {
        v = vrshrq_n_s16(v, 1);
        const int16x8_t sign = vshrq_n_s16(v, 15);
        const int16x8_t absv = vabsq_s16(v);
        const int16x8_t q4v = vreinterpretq_s16_u16(vld1q_u16(qt.q4_t.data() + off));
        const int16x8_t rec15 = vld1q_s16(qt.recip15_t.data() + off);
        const int16x8_t u = vshrq_n_s16(vaddq_s16(absv, q4v), 3);
        const int16x8_t mag = vqdmulhq_s16(u, rec15);
        return vsubq_s16(veorq_s16(mag, sign), sign);
    };
    const int16x8_t qr0 = quant_row(r0, 0),  qr1 = quant_row(r1, 8);
    const int16x8_t qr2 = quant_row(r2, 16), qr3 = quant_row(r3, 24);
    const int16x8_t qr4 = quant_row(r4, 32), qr5 = quant_row(r5, 40);
    const int16x8_t qr6 = quant_row(r6, 48), qr7 = quant_row(r7, 56);
    const uint8x16x4_t lo_tbl = {{vreinterpretq_u8_s16(qr0), vreinterpretq_u8_s16(qr1),
                                  vreinterpretq_u8_s16(qr2), vreinterpretq_u8_s16(qr3)}};

    // 64-bit non-zero bitmask helper (3-stage vpaddq_u8 -> single NEON->GPR move)
    static constexpr std::uint8_t kBitWeights[16] = {
        1, 2, 4, 8, 16, 32, 64, 128, 1, 2, 4, 8, 16, 32, 64, 128
    };
    const uint8x16_t bw = vld1q_u8(kBitWeights);
    auto nz16 = [&](int16x8_t lo, int16x8_t hi) noexcept -> uint8x16_t {
        const uint16x8_t nlo = vtstq_u16(vreinterpretq_u16_s16(lo), vreinterpretq_u16_s16(lo));
        const uint16x8_t nhi = vtstq_u16(vreinterpretq_u16_s16(hi), vreinterpretq_u16_s16(hi));
        return vandq_u8(vcombine_u8(vmovn_u16(nlo), vmovn_u16(nhi)), bw);
    };

    const uint16x8_t hi_or = vreinterpretq_u16_s16(vorrq_s16(vorrq_s16(qr4, qr5), vorrq_s16(qr6, qr7)));
    if (vmaxvq_u16(hi_or) == 0u) [[likely]] {
        const int16x8_t r123_or = vorrq_s16(vorrq_s16(qr1, qr2), qr3);
        const int16x8_t lo_or = vorrq_s16(qr0, r123_or);
        if (vgetq_lane_u64(vreinterpretq_u64_s16(lo_or), 1) == 0ULL) [[likely]] {
            // Top-left 4x4 quadrant only (row < 4 && col < 4): every ZigZag index > 24 is identically 0!
            const std::uint64_t r0_lo = vgetq_lane_u64(vreinterpretq_u64_s16(qr0), 0);
            const std::uint64_t r123_lo = vgetq_lane_u64(vreinterpretq_u64_s16(r123_or), 0);
            if (((r0_lo >> 16) | r123_lo) == 0ULL) {
                // DC-only block: 0 TBLs, 0 vector stores, 0 bitmask ops (100% bit-exact!)
                out_zz[0] = static_cast<std::int16_t>(r0_lo);
                return out_zz[0] != 0 ? 1ULL : 0ULL;
            }
            const int16x8_t z0 = vreinterpretq_s16_u8(vqtbl4q_u8(lo_tbl, vld1q_u8(kNeonZzTbl.lo[0].data())));
            const int16x8_t z1 = vreinterpretq_s16_u8(vqtbl4q_u8(lo_tbl, vld1q_u8(kNeonZzTbl.lo[1].data())));
            const int16x8_t z2 = vreinterpretq_s16_u8(vqtbl4q_u8(lo_tbl, vld1q_u8(kNeonZzTbl.lo[2].data())));
            const std::int16_t zz24 = vgetq_lane_s16(qr3, 3);
            vst1q_s16(out_zz + 0,  z0);
            vst1q_s16(out_zz + 8,  z1);
            vst1q_s16(out_zz + 16, z2);
            out_zz[24] = zz24;
            const uint8x16_t p0 = vpaddq_u8(nz16(z0, z1), nz16(z2, vdupq_n_s16(0)));
            const uint8x16_t q0 = vpaddq_u8(p0, p0);
            const uint8x16_t m64 = vpaddq_u8(q0, q0);
            std::uint64_t mask = static_cast<std::uint64_t>(vgetq_lane_u32(vreinterpretq_u32_u8(m64), 0));
            if (zz24 != 0) mask |= (1ULL << 24);
            return mask;
        }
        const int16x8_t z0 = vreinterpretq_s16_u8(vqtbl4q_u8(lo_tbl, vld1q_u8(kNeonZzTbl.lo[0].data())));
        const int16x8_t z1 = vreinterpretq_s16_u8(vqtbl4q_u8(lo_tbl, vld1q_u8(kNeonZzTbl.lo[1].data())));
        const int16x8_t z2 = vreinterpretq_s16_u8(vqtbl4q_u8(lo_tbl, vld1q_u8(kNeonZzTbl.lo[2].data())));
        const int16x8_t z3 = vreinterpretq_s16_u8(vqtbl4q_u8(lo_tbl, vld1q_u8(kNeonZzTbl.lo[3].data())));
        const int16x8_t z4 = vreinterpretq_s16_u8(vqtbl4q_u8(lo_tbl, vld1q_u8(kNeonZzTbl.lo[4].data())));
        const int16x8_t z5 = vreinterpretq_s16_u8(vqtbl4q_u8(lo_tbl, vld1q_u8(kNeonZzTbl.lo[5].data())));
        const int16x8_t z6 = vreinterpretq_s16_u8(vqtbl4q_u8(lo_tbl, vld1q_u8(kNeonZzTbl.lo[6].data())));
        vst1q_s16(out_zz + 0,  z0); vst1q_s16(out_zz + 8,  z1);
        vst1q_s16(out_zz + 16, z2); vst1q_s16(out_zz + 24, z3);
        vst1q_s16(out_zz + 32, z4); vst1q_s16(out_zz + 40, z5);
        vst1q_s16(out_zz + 48, z6);
        const uint8x16_t p0 = vpaddq_u8(nz16(z0, z1), nz16(z2, z3));
        const uint8x16_t p1 = vpaddq_u8(nz16(z4, z5), nz16(z6, vdupq_n_s16(0)));
        const uint8x16_t q0 = vpaddq_u8(p0, p1);
        const uint8x16_t m64 = vpaddq_u8(q0, q0);
        return vgetq_lane_u64(vreinterpretq_u64_u8(m64), 0);
    }

    const uint8x16x4_t hi_tbl = {{vreinterpretq_u8_s16(qr4), vreinterpretq_u8_s16(qr5),
                                  vreinterpretq_u8_s16(qr6), vreinterpretq_u8_s16(qr7)}};
    const int16x8_t z0 = vreinterpretq_s16_u8(vqtbl4q_u8(lo_tbl, vld1q_u8(kNeonZzTbl.lo[0].data())));
    const int16x8_t z1 = vreinterpretq_s16_u8(vorrq_u8(vqtbl4q_u8(lo_tbl, vld1q_u8(kNeonZzTbl.lo[1].data())),
                                                       vqtbl4q_u8(hi_tbl, vld1q_u8(kNeonZzTbl.hi[1].data()))));
    const int16x8_t z2 = vreinterpretq_s16_u8(vorrq_u8(vqtbl4q_u8(lo_tbl, vld1q_u8(kNeonZzTbl.lo[2].data())),
                                                       vqtbl4q_u8(hi_tbl, vld1q_u8(kNeonZzTbl.hi[2].data()))));
    const int16x8_t z3 = vreinterpretq_s16_u8(vorrq_u8(vqtbl4q_u8(lo_tbl, vld1q_u8(kNeonZzTbl.lo[3].data())),
                                                       vqtbl4q_u8(hi_tbl, vld1q_u8(kNeonZzTbl.hi[3].data()))));
    const int16x8_t z4 = vreinterpretq_s16_u8(vorrq_u8(vqtbl4q_u8(lo_tbl, vld1q_u8(kNeonZzTbl.lo[4].data())),
                                                       vqtbl4q_u8(hi_tbl, vld1q_u8(kNeonZzTbl.hi[4].data()))));
    const int16x8_t z5 = vreinterpretq_s16_u8(vorrq_u8(vqtbl4q_u8(lo_tbl, vld1q_u8(kNeonZzTbl.lo[5].data())),
                                                       vqtbl4q_u8(hi_tbl, vld1q_u8(kNeonZzTbl.hi[5].data()))));
    const int16x8_t z6 = vreinterpretq_s16_u8(vorrq_u8(vqtbl4q_u8(lo_tbl, vld1q_u8(kNeonZzTbl.lo[6].data())),
                                                       vqtbl4q_u8(hi_tbl, vld1q_u8(kNeonZzTbl.hi[6].data()))));
    const int16x8_t z7 = vreinterpretq_s16_u8(vqtbl4q_u8(hi_tbl, vld1q_u8(kNeonZzTbl.hi[7].data())));

    vst1q_s16(out_zz + 0,  z0); vst1q_s16(out_zz + 8,  z1);
    vst1q_s16(out_zz + 16, z2); vst1q_s16(out_zz + 24, z3);
    vst1q_s16(out_zz + 32, z4); vst1q_s16(out_zz + 40, z5);
    vst1q_s16(out_zz + 48, z6); vst1q_s16(out_zz + 56, z7);

    const uint8x16_t p0 = vpaddq_u8(nz16(z0, z1), nz16(z2, z3));
    const uint8x16_t p1 = vpaddq_u8(nz16(z4, z5), nz16(z6, z7));
    const uint8x16_t q0 = vpaddq_u8(p0, p1);
    const uint8x16_t m64 = vpaddq_u8(q0, q0);
    return vgetq_lane_u64(vreinterpretq_u64_u8(m64), 0);
}

#elif (defined(__x86_64__) || defined(_M_X64)) && defined(__SSSE3__)

inline void transpose_8x8_s16_sse(
    __m128i& r0, __m128i& r1, __m128i& r2, __m128i& r3,
    __m128i& r4, __m128i& r5, __m128i& r6, __m128i& r7) noexcept {
    __m128i a0 = _mm_unpacklo_epi16(r0, r1), a1 = _mm_unpackhi_epi16(r0, r1);
    __m128i a2 = _mm_unpacklo_epi16(r2, r3), a3 = _mm_unpackhi_epi16(r2, r3);
    __m128i a4 = _mm_unpacklo_epi16(r4, r5), a5 = _mm_unpackhi_epi16(r4, r5);
    __m128i a6 = _mm_unpacklo_epi16(r6, r7), a7 = _mm_unpackhi_epi16(r6, r7);

    __m128i b0 = _mm_unpacklo_epi32(a0, a2), b1 = _mm_unpackhi_epi32(a0, a2);
    __m128i b2 = _mm_unpacklo_epi32(a1, a3), b3 = _mm_unpackhi_epi32(a1, a3);
    __m128i b4 = _mm_unpacklo_epi32(a4, a6), b5 = _mm_unpackhi_epi32(a4, a6);
    __m128i b6 = _mm_unpacklo_epi32(a5, a7), b7 = _mm_unpackhi_epi32(a5, a7);

    r0 = _mm_unpacklo_epi64(b0, b4); r1 = _mm_unpackhi_epi64(b0, b4);
    r2 = _mm_unpacklo_epi64(b1, b5); r3 = _mm_unpackhi_epi64(b1, b5);
    r4 = _mm_unpacklo_epi64(b2, b6); r5 = _mm_unpackhi_epi64(b2, b6);
    r6 = _mm_unpacklo_epi64(b3, b7); r7 = _mm_unpackhi_epi64(b3, b7);
}

inline void fdct_1d_8col_sse(
    __m128i& x0, __m128i& x1, __m128i& x2, __m128i& x3,
    __m128i& x4, __m128i& x5, __m128i& x6, __m128i& x7) noexcept {
    const __m128i c1 = _mm_set1_epi16(kLoefflerC1);
    const __m128i s1 = _mm_set1_epi16(kLoefflerS1);
    const __m128i c3 = _mm_set1_epi16(kLoefflerC3);
    const __m128i s3 = _mm_set1_epi16(kLoefflerS3);
    const __m128i sq2m1 = _mm_set1_epi16(kLoefflerSq2M1);
    const __m128i sq2c6 = _mm_set1_epi16(kLoefflerSq2C6);
    const __m128i sq2s6m1 = _mm_set1_epi16(kLoefflerSq2S6M1);

    const __m128i v0 = _mm_add_epi16(x0, x7), v7 = _mm_sub_epi16(x0, x7);
    const __m128i v1 = _mm_add_epi16(x1, x6), v6 = _mm_sub_epi16(x1, x6);
    const __m128i v2 = _mm_add_epi16(x2, x5), v5 = _mm_sub_epi16(x2, x5);
    const __m128i v3 = _mm_add_epi16(x3, x4), v4 = _mm_sub_epi16(x3, x4);

    const __m128i t0 = _mm_add_epi16(v0, v3), t3 = _mm_sub_epi16(v0, v3);
    const __m128i t1 = _mm_add_epi16(v1, v2), t2 = _mm_sub_epi16(v1, v2);
    x0 = _mm_add_epi16(t0, t1);
    x4 = _mm_sub_epi16(t0, t1);
    x2 = _mm_add_epi16(_mm_add_epi16(t3, _mm_mulhrs_epi16(t3, sq2s6m1)), _mm_mulhrs_epi16(t2, sq2c6));
    x6 = _mm_sub_epi16(_mm_mulhrs_epi16(t3, sq2c6), _mm_add_epi16(t2, _mm_mulhrs_epi16(t2, sq2s6m1)));

    const __m128i a4 = _mm_add_epi16(_mm_mulhrs_epi16(v4, c3), _mm_mulhrs_epi16(v7, s3));
    const __m128i a7 = _mm_sub_epi16(_mm_mulhrs_epi16(v7, c3), _mm_mulhrs_epi16(v4, s3));
    const __m128i a5 = _mm_add_epi16(_mm_mulhrs_epi16(v5, c1), _mm_mulhrs_epi16(v6, s1));
    const __m128i a6 = _mm_sub_epi16(_mm_mulhrs_epi16(v6, c1), _mm_mulhrs_epi16(v5, s1));

    const __m128i b7 = _mm_add_epi16(a7, a5), b5 = _mm_sub_epi16(a7, a5);
    const __m128i b4 = _mm_add_epi16(a4, a6), b6 = _mm_sub_epi16(a4, a6);
    x1 = _mm_add_epi16(b7, b4);
    x7 = _mm_sub_epi16(b7, b4);
    x3 = _mm_add_epi16(b5, _mm_mulhrs_epi16(b5, sq2m1));
    x5 = _mm_add_epi16(b6, _mm_mulhrs_epi16(b6, sq2m1));
}

inline void idct_1d_8col_sse(
    __m128i& y0, __m128i& y1, __m128i& y2, __m128i& y3,
    __m128i& y4, __m128i& y5, __m128i& y6, __m128i& y7) noexcept {
    const __m128i c1 = _mm_set1_epi16(kLoefflerC1);
    const __m128i s1 = _mm_set1_epi16(kLoefflerS1);
    const __m128i c3 = _mm_set1_epi16(kLoefflerC3);
    const __m128i s3 = _mm_set1_epi16(kLoefflerS3);
    const __m128i sq2m1 = _mm_set1_epi16(kLoefflerSq2M1);
    const __m128i sq2c6 = _mm_set1_epi16(kLoefflerSq2C6);
    const __m128i sq2s6m1 = _mm_set1_epi16(kLoefflerSq2S6M1);

    const __m128i t0 = _mm_add_epi16(y0, y4), t1 = _mm_sub_epi16(y0, y4);
    const __m128i t3 = _mm_add_epi16(_mm_add_epi16(y2, _mm_mulhrs_epi16(y2, sq2s6m1)), _mm_mulhrs_epi16(y6, sq2c6));
    const __m128i t2 = _mm_sub_epi16(_mm_mulhrs_epi16(y2, sq2c6), _mm_add_epi16(y6, _mm_mulhrs_epi16(y6, sq2s6m1)));
    const __m128i s0 = _mm_add_epi16(t0, t3), s3_ = _mm_sub_epi16(t0, t3);
    const __m128i s1_ = _mm_add_epi16(t1, t2), s2 = _mm_sub_epi16(t1, t2);

    const __m128i b7 = _mm_add_epi16(y1, y7), b4 = _mm_sub_epi16(y1, y7);
    const __m128i b5 = _mm_add_epi16(y3, _mm_mulhrs_epi16(y3, sq2m1));
    const __m128i b6 = _mm_add_epi16(y5, _mm_mulhrs_epi16(y5, sq2m1));
    const __m128i a7 = _mm_add_epi16(b7, b5), a5 = _mm_sub_epi16(b7, b5);
    const __m128i a4 = _mm_add_epi16(b4, b6), a6 = _mm_sub_epi16(b4, b6);

    const __m128i v7 = _mm_add_epi16(_mm_mulhrs_epi16(a7, c3), _mm_mulhrs_epi16(a4, s3));
    const __m128i v4 = _mm_sub_epi16(_mm_mulhrs_epi16(a4, c3), _mm_mulhrs_epi16(a7, s3));
    const __m128i v6 = _mm_add_epi16(_mm_mulhrs_epi16(a6, c1), _mm_mulhrs_epi16(a5, s1));
    const __m128i v5 = _mm_sub_epi16(_mm_mulhrs_epi16(a5, c1), _mm_mulhrs_epi16(a6, s1));

    y0 = _mm_add_epi16(s0, v7);  y7 = _mm_sub_epi16(s0, v7);
    y1 = _mm_add_epi16(s1_, v6); y6 = _mm_sub_epi16(s1_, v6);
    y2 = _mm_add_epi16(s2, v5);  y5 = _mm_sub_epi16(s2, v5);
    y3 = _mm_add_epi16(s3_, v4); y4 = _mm_sub_epi16(s3_, v4);
}

inline void idct_1d_8col_sse_top4(
    __m128i& y0, __m128i& y1, __m128i& y2, __m128i& y3,
    __m128i& y4, __m128i& y5, __m128i& y6, __m128i& y7) noexcept {
    const __m128i c1 = _mm_set1_epi16(kLoefflerC1);
    const __m128i s1 = _mm_set1_epi16(kLoefflerS1);
    const __m128i c3 = _mm_set1_epi16(kLoefflerC3);
    const __m128i s3 = _mm_set1_epi16(kLoefflerS3);
    const __m128i sq2m1 = _mm_set1_epi16(kLoefflerSq2M1);
    const __m128i sq2c6 = _mm_set1_epi16(kLoefflerSq2C6);
    const __m128i sq2s6m1 = _mm_set1_epi16(kLoefflerSq2S6M1);

    const __m128i t3 = _mm_add_epi16(y2, _mm_mulhrs_epi16(y2, sq2s6m1));
    const __m128i t2 = _mm_mulhrs_epi16(y2, sq2c6);
    const __m128i s0 = _mm_add_epi16(y0, t3), s3_ = _mm_sub_epi16(y0, t3);
    const __m128i s1_ = _mm_add_epi16(y0, t2), s2 = _mm_sub_epi16(y0, t2);

    const __m128i b5 = _mm_add_epi16(y3, _mm_mulhrs_epi16(y3, sq2m1));
    const __m128i a7 = _mm_add_epi16(y1, b5), a5 = _mm_sub_epi16(y1, b5);

    const __m128i v7 = _mm_add_epi16(_mm_mulhrs_epi16(a7, c3), _mm_mulhrs_epi16(y1, s3));
    const __m128i v4 = _mm_sub_epi16(_mm_mulhrs_epi16(y1, c3), _mm_mulhrs_epi16(a7, s3));
    const __m128i v6 = _mm_add_epi16(_mm_mulhrs_epi16(y1, c1), _mm_mulhrs_epi16(a5, s1));
    const __m128i v5 = _mm_sub_epi16(_mm_mulhrs_epi16(a5, c1), _mm_mulhrs_epi16(y1, s1));

    y0 = _mm_add_epi16(s0, v7);  y7 = _mm_sub_epi16(s0, v7);
    y1 = _mm_add_epi16(s1_, v6); y6 = _mm_sub_epi16(s1_, v6);
    y2 = _mm_add_epi16(s2, v5);  y5 = _mm_sub_epi16(s2, v5);
    y3 = _mm_add_epi16(s3_, v4); y4 = _mm_sub_epi16(s3_, v4);
}

[[gnu::always_inline]] inline void idct_8x8_simd_s16_rows_t_sse(
    const std::int16_t coef_t[64], std::uint8_t row_mask, __m128i out_rows[8]) noexcept {
    __m128i r0 = _mm_slli_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(coef_t + 0)),  1);
    __m128i r1 = _mm_slli_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(coef_t + 8)),  1);
    __m128i r2 = _mm_slli_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(coef_t + 16)), 1);
    __m128i r3 = _mm_slli_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(coef_t + 24)), 1);
    __m128i r4, r5, r6, r7;

    if ((row_mask & 1u) == 0u) [[likely]] {
        idct_1d_8col_sse_top4(r0, r1, r2, r3, r4, r5, r6, r7);
    } else {
        r4 = _mm_slli_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(coef_t + 32)), 1);
        r5 = _mm_slli_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(coef_t + 40)), 1);
        r6 = _mm_slli_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(coef_t + 48)), 1);
        r7 = _mm_slli_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(coef_t + 56)), 1);
        idct_1d_8col_sse(r0, r1, r2, r3, r4, r5, r6, r7);
    }
    const __m128i one = _mm_set1_epi16(1);
    r0 = _mm_srai_epi16(_mm_add_epi16(r0, one), 1); r1 = _mm_srai_epi16(_mm_add_epi16(r1, one), 1);
    r2 = _mm_srai_epi16(_mm_add_epi16(r2, one), 1); r3 = _mm_srai_epi16(_mm_add_epi16(r3, one), 1);
    r4 = _mm_srai_epi16(_mm_add_epi16(r4, one), 1); r5 = _mm_srai_epi16(_mm_add_epi16(r5, one), 1);
    r6 = _mm_srai_epi16(_mm_add_epi16(r6, one), 1); r7 = _mm_srai_epi16(_mm_add_epi16(r7, one), 1);
    transpose_8x8_s16_sse(r0, r1, r2, r3, r4, r5, r6, r7);
    // Pass 2 on columns leaves output directly row-major (eliminates 2nd transpose!)
    if ((row_mask & 2u) == 0u) [[likely]] {
        idct_1d_8col_sse_top4(r0, r1, r2, r3, r4, r5, r6, r7);
    } else {
        idct_1d_8col_sse(r0, r1, r2, r3, r4, r5, r6, r7);
    }
    const __m128i bias4 = _mm_set1_epi16(4);
    out_rows[0] = _mm_srai_epi16(_mm_add_epi16(r0, bias4), 3);
    out_rows[1] = _mm_srai_epi16(_mm_add_epi16(r1, bias4), 3);
    out_rows[2] = _mm_srai_epi16(_mm_add_epi16(r2, bias4), 3);
    out_rows[3] = _mm_srai_epi16(_mm_add_epi16(r3, bias4), 3);
    out_rows[4] = _mm_srai_epi16(_mm_add_epi16(r4, bias4), 3);
    out_rows[5] = _mm_srai_epi16(_mm_add_epi16(r5, bias4), 3);
    out_rows[6] = _mm_srai_epi16(_mm_add_epi16(r6, bias4), 3);
    out_rows[7] = _mm_srai_epi16(_mm_add_epi16(r7, bias4), 3);
}

[[gnu::noinline]] void idct_8x8_simd_s16_t(const std::int16_t coef_t[64], std::uint8_t row_mask, std::uint8_t out[64]) noexcept {
    __m128i rows[8];
    idct_8x8_simd_s16_rows_t_sse(coef_t, row_mask, rows);
    const __m128i b128 = _mm_set1_epi16(128);
    _mm_storeu_si128(reinterpret_cast<__m128i*>(out +  0), _mm_packus_epi16(_mm_add_epi16(rows[0], b128), _mm_add_epi16(rows[1], b128)));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(out + 16), _mm_packus_epi16(_mm_add_epi16(rows[2], b128), _mm_add_epi16(rows[3], b128)));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(out + 32), _mm_packus_epi16(_mm_add_epi16(rows[4], b128), _mm_add_epi16(rows[5], b128)));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(out + 48), _mm_packus_epi16(_mm_add_epi16(rows[6], b128), _mm_add_epi16(rows[7], b128)));
}

// Fused 8-pixel YCbCr(int16 centered at 0) -> RGBA8 row (zero comp_blocks u8 store/reload roundtrip!)
[[gnu::always_inline]] inline void ycbcr16_to_rgba_row_sse(
    __m128i y_raw, __m128i cb_raw, __m128i cr_raw, std::uint8_t* rgba_out) noexcept {
    const __m128i c128  = _mm_set1_epi16(128);
    const __m128i c127  = _mm_set1_epi16(127);
    const __m128i cm128 = _mm_set1_epi16(-128);
    const __m128i y16   = _mm_add_epi16(_mm_max_epi16(_mm_min_epi16(y_raw,  c127), cm128), c128);
    const __m128i cb16  = _mm_max_epi16(_mm_min_epi16(cb_raw, c127), cm128);
    const __m128i cr16  = _mm_max_epi16(_mm_min_epi16(cr_raw, c127), cm128);
    const __m128i r64   = _mm_set1_epi16(64);
    const __m128i r16   = _mm_add_epi16(y16, _mm_srai_epi16(_mm_add_epi16(_mm_mullo_epi16(cr16, _mm_set1_epi16(179)), r64), 7));
    const __m128i g_d   = _mm_add_epi16(_mm_mullo_epi16(cb16, _mm_set1_epi16(44)), _mm_mullo_epi16(cr16, _mm_set1_epi16(91)));
    const __m128i g16   = _mm_sub_epi16(y16, _mm_srai_epi16(_mm_add_epi16(g_d, r64), 7));
    const __m128i b16   = _mm_add_epi16(y16, _mm_srai_epi16(_mm_add_epi16(_mm_mullo_epi16(cb16, _mm_set1_epi16(227)), r64), 7));
    const __m128i r8 = _mm_packus_epi16(r16, r16);
    const __m128i g8 = _mm_packus_epi16(g16, g16);
    const __m128i b8 = _mm_packus_epi16(b16, b16);
    const __m128i a8 = _mm_set1_epi8(-1);
    const __m128i rg = _mm_unpacklo_epi8(r8, g8);
    const __m128i ba = _mm_unpacklo_epi8(b8, a8);
    _mm_storeu_si128(reinterpret_cast<__m128i*>(rgba_out),      _mm_unpacklo_epi16(rg, ba));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(rgba_out + 16), _mm_unpackhi_epi16(rg, ba));
}

// Fused 16-pixel (2-MCU or 4:2:0) YCbCr(int16 centered at 0) -> RGBA8 (single packus per channel!)
[[gnu::always_inline]] inline void ycbcr16_to_rgba_row16_sse(
    __m128i y0, __m128i cb0, __m128i cr0,
    __m128i y1, __m128i cb1, __m128i cr1,
    std::uint8_t* rgba_out) noexcept {
    const __m128i c128  = _mm_set1_epi16(128);
    const __m128i c127  = _mm_set1_epi16(127);
    const __m128i cm128 = _mm_set1_epi16(-128);
    const __m128i r64   = _mm_set1_epi16(64);
    const __m128i w179  = _mm_set1_epi16(179);
    const __m128i w44   = _mm_set1_epi16(44);
    const __m128i w91   = _mm_set1_epi16(91);
    const __m128i w227  = _mm_set1_epi16(227);

    const __m128i ya  = _mm_add_epi16(_mm_max_epi16(_mm_min_epi16(y0,  c127), cm128), c128);
    const __m128i cba = _mm_max_epi16(_mm_min_epi16(cb0, c127), cm128);
    const __m128i cra = _mm_max_epi16(_mm_min_epi16(cr0, c127), cm128);
    const __m128i ra  = _mm_add_epi16(ya, _mm_srai_epi16(_mm_add_epi16(_mm_mullo_epi16(cra, w179), r64), 7));
    const __m128i ga  = _mm_sub_epi16(ya, _mm_srai_epi16(_mm_add_epi16(_mm_add_epi16(_mm_mullo_epi16(cba, w44), _mm_mullo_epi16(cra, w91)), r64), 7));
    const __m128i ba  = _mm_add_epi16(ya, _mm_srai_epi16(_mm_add_epi16(_mm_mullo_epi16(cba, w227), r64), 7));

    const __m128i yb  = _mm_add_epi16(_mm_max_epi16(_mm_min_epi16(y1,  c127), cm128), c128);
    const __m128i cbb = _mm_max_epi16(_mm_min_epi16(cb1, c127), cm128);
    const __m128i crb = _mm_max_epi16(_mm_min_epi16(cr1, c127), cm128);
    const __m128i rb  = _mm_add_epi16(yb, _mm_srai_epi16(_mm_add_epi16(_mm_mullo_epi16(crb, w179), r64), 7));
    const __m128i gb  = _mm_sub_epi16(yb, _mm_srai_epi16(_mm_add_epi16(_mm_add_epi16(_mm_mullo_epi16(cbb, w44), _mm_mullo_epi16(crb, w91)), r64), 7));
    const __m128i bb  = _mm_add_epi16(yb, _mm_srai_epi16(_mm_add_epi16(_mm_mullo_epi16(cbb, w227), r64), 7));

    const __m128i r8 = _mm_packus_epi16(ra, rb);
    const __m128i g8 = _mm_packus_epi16(ga, gb);
    const __m128i b8 = _mm_packus_epi16(ba, bb);
    const __m128i a8 = _mm_set1_epi8(-1);
    const __m128i rg_lo = _mm_unpacklo_epi8(r8, g8);
    const __m128i ba_lo = _mm_unpacklo_epi8(b8, a8);
    const __m128i rg_hi = _mm_unpackhi_epi8(r8, g8);
    const __m128i ba_hi = _mm_unpackhi_epi8(b8, a8);
    _mm_storeu_si128(reinterpret_cast<__m128i*>(rgba_out +  0), _mm_unpacklo_epi16(rg_lo, ba_lo));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(rgba_out + 16), _mm_unpackhi_epi16(rg_lo, ba_lo));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(rgba_out + 32), _mm_unpacklo_epi16(rg_hi, ba_hi));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(rgba_out + 48), _mm_unpackhi_epi16(rg_hi, ba_hi));
}

__attribute__((target("avx2")))
inline void ycbcr16_to_rgba_row16_avx2(
    __m128i y0, __m128i cb0, __m128i cr0,
    __m128i y1, __m128i cb1, __m128i cr1,
    std::uint8_t* rgba_out) noexcept {
    const __m256i c128  = _mm256_set1_epi16(128);
    const __m256i c127  = _mm256_set1_epi16(127);
    const __m256i cm128 = _mm256_set1_epi16(-128);
    const __m256i r64   = _mm256_set1_epi16(64);
    const __m256i w179  = _mm256_set1_epi16(179);
    const __m256i w44   = _mm256_set1_epi16(44);
    const __m256i w91   = _mm256_set1_epi16(91);
    const __m256i w227  = _mm256_set1_epi16(227);
    const __m256i y  = _mm256_inserti128_si256(_mm256_castsi128_si256(y0), y1, 1);
    const __m256i cb = _mm256_inserti128_si256(_mm256_castsi128_si256(cb0), cb1, 1);
    const __m256i cr = _mm256_inserti128_si256(_mm256_castsi128_si256(cr0), cr1, 1);
    const __m256i y16  = _mm256_add_epi16(_mm256_max_epi16(_mm256_min_epi16(y,  c127), cm128), c128);
    const __m256i cb16 = _mm256_max_epi16(_mm256_min_epi16(cb, c127), cm128);
    const __m256i cr16 = _mm256_max_epi16(_mm256_min_epi16(cr, c127), cm128);
    const __m256i r16  = _mm256_add_epi16(y16, _mm256_srai_epi16(_mm256_add_epi16(_mm256_mullo_epi16(cr16, w179), r64), 7));
    const __m256i g16  = _mm256_sub_epi16(y16, _mm256_srai_epi16(_mm256_add_epi16(_mm256_add_epi16(_mm256_mullo_epi16(cb16, w44), _mm256_mullo_epi16(cr16, w91)), r64), 7));
    const __m256i b16  = _mm256_add_epi16(y16, _mm256_srai_epi16(_mm256_add_epi16(_mm256_mullo_epi16(cb16, w227), r64), 7));
    const __m128i ra = _mm256_castsi256_si128(r16);
    const __m128i rb = _mm256_extracti128_si256(r16, 1);
    const __m128i ga = _mm256_castsi256_si128(g16);
    const __m128i gb = _mm256_extracti128_si256(g16, 1);
    const __m128i ba = _mm256_castsi256_si128(b16);
    const __m128i bb = _mm256_extracti128_si256(b16, 1);
    const __m128i r8 = _mm_packus_epi16(ra, rb);
    const __m128i g8 = _mm_packus_epi16(ga, gb);
    const __m128i b8 = _mm_packus_epi16(ba, bb);
    const __m128i a8 = _mm_set1_epi8(-1);
    const __m128i rg_lo = _mm_unpacklo_epi8(r8, g8);
    const __m128i ba_lo = _mm_unpacklo_epi8(b8, a8);
    const __m128i rg_hi = _mm_unpackhi_epi8(r8, g8);
    const __m128i ba_hi = _mm_unpackhi_epi8(b8, a8);
    _mm_storeu_si128(reinterpret_cast<__m128i*>(rgba_out +  0), _mm_unpacklo_epi16(rg_lo, ba_lo));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(rgba_out + 16), _mm_unpackhi_epi16(rg_lo, ba_lo));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(rgba_out + 32), _mm_unpacklo_epi16(rg_hi, ba_hi));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(rgba_out + 48), _mm_unpackhi_epi16(rg_hi, ba_hi));
}

[[gnu::always_inline]] inline void ycbcr16_to_rgba_row16(
    __m128i y0, __m128i cb0, __m128i cr0,
    __m128i y1, __m128i cb1, __m128i cr1,
    std::uint8_t* rgba_out) noexcept {
    if (fsus::detail::has_avx2()) {
        ycbcr16_to_rgba_row16_avx2(y0, cb0, cr0, y1, cb1, cr1, rgba_out);
        return;
    }
    ycbcr16_to_rgba_row16_sse(y0, cb0, cr0, y1, cb1, cr1, rgba_out);
}

__attribute__((target("avx2")))
inline void ycbcr16_u8_to_rgba_row16_avx2(
    const std::uint8_t* y_ptr, const std::uint8_t* cb_ptr, const std::uint8_t* cr_ptr,
    std::uint8_t* rgba_out) noexcept {
    const __m256i c128 = _mm256_set1_epi16(128);
    const __m256i y16  = _mm256_cvtepu8_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(y_ptr)));
    const __m256i cb16 = _mm256_sub_epi16(_mm256_cvtepu8_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(cb_ptr))), c128);
    const __m256i cr16 = _mm256_sub_epi16(_mm256_cvtepu8_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(cr_ptr))), c128);
    const __m256i r64  = _mm256_set1_epi16(64);
    const __m256i r16  = _mm256_add_epi16(y16, _mm256_srai_epi16(_mm256_add_epi16(_mm256_mullo_epi16(cr16, _mm256_set1_epi16(179)), r64), 7));
    const __m256i g_d  = _mm256_add_epi16(_mm256_mullo_epi16(cb16, _mm256_set1_epi16(44)), _mm256_mullo_epi16(cr16, _mm256_set1_epi16(91)));
    const __m256i g16  = _mm256_sub_epi16(y16, _mm256_srai_epi16(_mm256_add_epi16(g_d, r64), 7));
    const __m256i b16  = _mm256_add_epi16(y16, _mm256_srai_epi16(_mm256_add_epi16(_mm256_mullo_epi16(cb16, _mm256_set1_epi16(227)), r64), 7));
    const __m128i r8 = _mm_packus_epi16(_mm256_castsi256_si128(r16), _mm256_extracti128_si256(r16, 1));
    const __m128i g8 = _mm_packus_epi16(_mm256_castsi256_si128(g16), _mm256_extracti128_si256(g16, 1));
    const __m128i b8 = _mm_packus_epi16(_mm256_castsi256_si128(b16), _mm256_extracti128_si256(b16, 1));
    const __m128i a8 = _mm_set1_epi8(-1);
    const __m128i rg_lo = _mm_unpacklo_epi8(r8, g8);
    const __m128i ba_lo = _mm_unpacklo_epi8(b8, a8);
    const __m128i rg_hi = _mm_unpackhi_epi8(r8, g8);
    const __m128i ba_hi = _mm_unpackhi_epi8(b8, a8);
    _mm_storeu_si128(reinterpret_cast<__m128i*>(rgba_out +  0), _mm_unpacklo_epi16(rg_lo, ba_lo));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(rgba_out + 16), _mm_unpackhi_epi16(rg_lo, ba_lo));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(rgba_out + 32), _mm_unpacklo_epi16(rg_hi, ba_hi));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(rgba_out + 48), _mm_unpackhi_epi16(rg_hi, ba_hi));
}

inline void ycbcr8_to_rgba_row(
    const std::uint8_t* y_ptr, const std::uint8_t* cb_ptr, const std::uint8_t* cr_ptr,
    std::uint8_t* rgba_out) noexcept;

[[gnu::always_inline]] inline void ycbcr16_u8_to_rgba_row16(
    const std::uint8_t* y_ptr, const std::uint8_t* cb_ptr, const std::uint8_t* cr_ptr,
    std::uint8_t* rgba_out) noexcept {
    if (fsus::detail::has_avx2()) {
        ycbcr16_u8_to_rgba_row16_avx2(y_ptr, cb_ptr, cr_ptr, rgba_out);
        return;
    }
    ycbcr8_to_rgba_row(y_ptr, cb_ptr, cr_ptr, rgba_out);
    ycbcr8_to_rgba_row(y_ptr + 8, cb_ptr + 8, cr_ptr + 8, rgba_out + 32);
}

inline std::uint64_t pack_quantized_sse(
    __m128i qr0, __m128i qr1, __m128i qr2, __m128i qr3,
    __m128i qr4, __m128i qr5, __m128i qr6, __m128i qr7, std::int16_t out_zz[64]) noexcept {
    const auto zero = _mm_setzero_si128();
    auto nz16 = [&](std::size_t off) noexcept -> std::uint64_t {
        const __m128i a = _mm_cmpeq_epi16(_mm_load_si128(reinterpret_cast<const __m128i*>(out_zz + off)), zero);
        const __m128i b = _mm_cmpeq_epi16(_mm_load_si128(reinterpret_cast<const __m128i*>(out_zz + off + 8)), zero);
        const std::uint32_t zmask = static_cast<std::uint32_t>(_mm_movemask_epi8(_mm_packs_epi16(a, b)));
        return static_cast<std::uint64_t>((~zmask) & 0xFFFFu);
    };

    alignas(16) std::int16_t qbuf[64];
    const __m128i hi_or = _mm_or_si128(_mm_or_si128(qr4, qr5), _mm_or_si128(qr6, qr7));
    if (_mm_movemask_epi8(_mm_cmpeq_epi16(hi_or, zero)) == 0xFFFF) [[likely]] {
        const __m128i r123_or = _mm_or_si128(_mm_or_si128(qr1, qr2), qr3);
        const __m128i lo_or = _mm_or_si128(qr0, r123_or);
        if ((_mm_movemask_epi8(_mm_cmpeq_epi16(lo_or, zero)) & 0xFF00) == 0xFF00) [[likely]] {
            // Top-left 4x4 quadrant only (every ZigZag index > 24 is identically 0!)
            const std::uint64_t r0_lo = static_cast<std::uint64_t>(_mm_cvtsi128_si64(qr0));
            const std::uint64_t r123_lo = static_cast<std::uint64_t>(_mm_cvtsi128_si64(r123_or));
            if (((r0_lo >> 16) | r123_lo) == 0ULL) {
                // DC-only block: 0 stack spills, 0 zigzag gathers, 0 mask ops!
                out_zz[0] = static_cast<std::int16_t>(r0_lo);
                return out_zz[0] != 0 ? 1ULL : 0ULL;
            }
            _mm_store_si128(reinterpret_cast<__m128i*>(qbuf +  0), qr0);
            _mm_store_si128(reinterpret_cast<__m128i*>(qbuf +  8), qr1);
            _mm_store_si128(reinterpret_cast<__m128i*>(qbuf + 16), qr2);
            _mm_store_si128(reinterpret_cast<__m128i*>(qbuf + 24), qr3);
            // Gather only the 16 (row<4, col<4) entries (ZigZag indices 0..9, 11..13, 17..18, 24);
            // the remaining slots in 0..23 are known 0 (avoid reading uninitialized qbuf[32..63]!).
            out_zz[0]  = qbuf[0];  out_zz[1]  = qbuf[8];  out_zz[2]  = qbuf[1];  out_zz[3]  = qbuf[2];
            out_zz[4]  = qbuf[9];  out_zz[5]  = qbuf[16]; out_zz[6]  = qbuf[24]; out_zz[7]  = qbuf[17];
            out_zz[8]  = qbuf[10]; out_zz[9]  = qbuf[3];  out_zz[10] = 0;        out_zz[11] = qbuf[11];
            out_zz[12] = qbuf[18]; out_zz[13] = qbuf[25]; out_zz[14] = 0;        out_zz[15] = 0;
            out_zz[16] = 0;        out_zz[17] = qbuf[26]; out_zz[18] = qbuf[19]; out_zz[19] = 0;
            out_zz[20] = 0;        out_zz[21] = 0;        out_zz[22] = 0;        out_zz[23] = 0;
            const std::int16_t zz24 = qbuf[27];
            out_zz[24] = zz24;
            std::uint64_t mask = nz16(0);
            if (out_zz[17] != 0) mask |= (1ULL << 17);
            if (out_zz[18] != 0) mask |= (1ULL << 18);
            if (zz24 != 0) mask |= (1ULL << 24);
            return mask;
        }
        // Columns 4..7 are all zero: ZigZag indices 56..63 are identically 0!
        _mm_store_si128(reinterpret_cast<__m128i*>(qbuf +  0), qr0);
        _mm_store_si128(reinterpret_cast<__m128i*>(qbuf +  8), qr1);
        _mm_store_si128(reinterpret_cast<__m128i*>(qbuf + 16), qr2);
        _mm_store_si128(reinterpret_cast<__m128i*>(qbuf + 24), qr3);
        _mm_store_si128(reinterpret_cast<__m128i*>(qbuf + 32), zero);
        _mm_store_si128(reinterpret_cast<__m128i*>(qbuf + 40), zero);
        _mm_store_si128(reinterpret_cast<__m128i*>(qbuf + 48), zero);
        _mm_store_si128(reinterpret_cast<__m128i*>(qbuf + 56), zero);
        for (std::size_t i = 0; i < 56; ++i) out_zz[i] = qbuf[ZigZag_T[i]];
        const __m128i a3 = _mm_cmpeq_epi16(_mm_load_si128(reinterpret_cast<const __m128i*>(out_zz + 48)), zero);
        const std::uint32_t m48_55 = static_cast<std::uint32_t>(~_mm_movemask_epi8(_mm_packs_epi16(a3, zero))) & 0xFFu;
        return nz16(0) | (nz16(16) << 16) | (nz16(32) << 32) | (static_cast<std::uint64_t>(m48_55) << 48);
    }

    _mm_store_si128(reinterpret_cast<__m128i*>(qbuf +  0), qr0);
    _mm_store_si128(reinterpret_cast<__m128i*>(qbuf +  8), qr1);
    _mm_store_si128(reinterpret_cast<__m128i*>(qbuf + 16), qr2);
    _mm_store_si128(reinterpret_cast<__m128i*>(qbuf + 24), qr3);
    _mm_store_si128(reinterpret_cast<__m128i*>(qbuf + 32), qr4);
    _mm_store_si128(reinterpret_cast<__m128i*>(qbuf + 40), qr5);
    _mm_store_si128(reinterpret_cast<__m128i*>(qbuf + 48), qr6);
    _mm_store_si128(reinterpret_cast<__m128i*>(qbuf + 56), qr7);
    for (std::size_t i = 0; i < 64; ++i) out_zz[i] = qbuf[ZigZag_T[i]];
    return nz16(0) | (nz16(16) << 16) | (nz16(32) << 32) | (nz16(48) << 48);
}

[[nodiscard]] inline std::uint64_t fdct_quant_8x8_sse(
    __m128i r0, __m128i r1, __m128i r2, __m128i r3,
    __m128i r4, __m128i r5, __m128i r6, __m128i r7,
    const Q90QuantTable& qt, std::int16_t out_zz[64]) noexcept {
    r0 = _mm_slli_epi16(r0, 1); r1 = _mm_slli_epi16(r1, 1);
    r2 = _mm_slli_epi16(r2, 1); r3 = _mm_slli_epi16(r3, 1);
    r4 = _mm_slli_epi16(r4, 1); r5 = _mm_slli_epi16(r5, 1);
    r6 = _mm_slli_epi16(r6, 1); r7 = _mm_slli_epi16(r7, 1);
    fdct_1d_8col_sse(r0, r1, r2, r3, r4, r5, r6, r7);
    transpose_8x8_s16_sse(r0, r1, r2, r3, r4, r5, r6, r7);
    fdct_1d_8col_sse(r0, r1, r2, r3, r4, r5, r6, r7);
    // Keep transposed: quantize via qt.{q4_t,recip_t} and gather via ZigZag_T (eliminates 2nd transpose!)

    const __m128i one = _mm_set1_epi16(1);
    auto quant_row = [&](__m128i v, std::size_t off) noexcept -> __m128i {
        v = _mm_srai_epi16(_mm_add_epi16(v, one), 1);
        const __m128i sign = _mm_srai_epi16(v, 15);
        const __m128i absv = _mm_abs_epi16(v);
        const __m128i q4v = _mm_load_si128(reinterpret_cast<const __m128i*>(qt.q4_t.data() + off));
        const __m128i rec = _mm_load_si128(reinterpret_cast<const __m128i*>(qt.recip_t.data() + off));
        const __m128i u = _mm_srli_epi16(_mm_add_epi16(absv, q4v), 3);
        const __m128i mag = _mm_mulhi_epu16(u, rec);
        return _mm_sub_epi16(_mm_xor_si128(mag, sign), sign);
    };
    const __m128i qr0 = quant_row(r0,  0), qr1 = quant_row(r1,  8);
    const __m128i qr2 = quant_row(r2, 16), qr3 = quant_row(r3, 24);
    const __m128i qr4 = quant_row(r4, 32), qr5 = quant_row(r5, 40);
    const __m128i qr6 = quant_row(r6, 48), qr7 = quant_row(r7, 56);

    return pack_quantized_sse(qr0, qr1, qr2, qr3, qr4, qr5, qr6, qr7, out_zz);
}

// Two independent 8x8 blocks occupy the low and high lanes. All shuffles
// stay lane-local, including the transpose between the two Loeffler passes.
__attribute__((target("avx2"), always_inline))
inline void transpose_8x8_s16_pair(
    __m256i& r0, __m256i& r1, __m256i& r2, __m256i& r3,
    __m256i& r4, __m256i& r5, __m256i& r6, __m256i& r7) noexcept {
    __m256i a0 = _mm256_unpacklo_epi16(r0, r1), a1 = _mm256_unpackhi_epi16(r0, r1);
    __m256i a2 = _mm256_unpacklo_epi16(r2, r3), a3 = _mm256_unpackhi_epi16(r2, r3);
    __m256i a4 = _mm256_unpacklo_epi16(r4, r5), a5 = _mm256_unpackhi_epi16(r4, r5);
    __m256i a6 = _mm256_unpacklo_epi16(r6, r7), a7 = _mm256_unpackhi_epi16(r6, r7);

    __m256i b0 = _mm256_unpacklo_epi32(a0, a2), b1 = _mm256_unpackhi_epi32(a0, a2);
    __m256i b2 = _mm256_unpacklo_epi32(a1, a3), b3 = _mm256_unpackhi_epi32(a1, a3);
    __m256i b4 = _mm256_unpacklo_epi32(a4, a6), b5 = _mm256_unpackhi_epi32(a4, a6);
    __m256i b6 = _mm256_unpacklo_epi32(a5, a7), b7 = _mm256_unpackhi_epi32(a5, a7);

    r0 = _mm256_unpacklo_epi64(b0, b4); r1 = _mm256_unpackhi_epi64(b0, b4);
    r2 = _mm256_unpacklo_epi64(b1, b5); r3 = _mm256_unpackhi_epi64(b1, b5);
    r4 = _mm256_unpacklo_epi64(b2, b6); r5 = _mm256_unpackhi_epi64(b2, b6);
    r6 = _mm256_unpacklo_epi64(b3, b7); r7 = _mm256_unpackhi_epi64(b3, b7);
}

__attribute__((target("avx2"), always_inline))
inline void fdct_1d_8col_pair(
    __m256i& x0, __m256i& x1, __m256i& x2, __m256i& x3,
    __m256i& x4, __m256i& x5, __m256i& x6, __m256i& x7) noexcept {
    const __m256i c1 = _mm256_set1_epi16(kLoefflerC1);
    const __m256i s1 = _mm256_set1_epi16(kLoefflerS1);
    const __m256i c3 = _mm256_set1_epi16(kLoefflerC3);
    const __m256i s3 = _mm256_set1_epi16(kLoefflerS3);
    const __m256i sq2m1 = _mm256_set1_epi16(kLoefflerSq2M1);
    const __m256i sq2c6 = _mm256_set1_epi16(kLoefflerSq2C6);
    const __m256i sq2s6m1 = _mm256_set1_epi16(kLoefflerSq2S6M1);

    const __m256i v0 = _mm256_add_epi16(x0, x7), v7 = _mm256_sub_epi16(x0, x7);
    const __m256i v1 = _mm256_add_epi16(x1, x6), v6 = _mm256_sub_epi16(x1, x6);
    const __m256i v2 = _mm256_add_epi16(x2, x5), v5 = _mm256_sub_epi16(x2, x5);
    const __m256i v3 = _mm256_add_epi16(x3, x4), v4 = _mm256_sub_epi16(x3, x4);

    const __m256i t0 = _mm256_add_epi16(v0, v3), t3 = _mm256_sub_epi16(v0, v3);
    const __m256i t1 = _mm256_add_epi16(v1, v2), t2 = _mm256_sub_epi16(v1, v2);
    x0 = _mm256_add_epi16(t0, t1);
    x4 = _mm256_sub_epi16(t0, t1);
    x2 = _mm256_add_epi16(_mm256_add_epi16(t3, _mm256_mulhrs_epi16(t3, sq2s6m1)), _mm256_mulhrs_epi16(t2, sq2c6));
    x6 = _mm256_sub_epi16(_mm256_mulhrs_epi16(t3, sq2c6), _mm256_add_epi16(t2, _mm256_mulhrs_epi16(t2, sq2s6m1)));

    const __m256i a4 = _mm256_add_epi16(_mm256_mulhrs_epi16(v4, c3), _mm256_mulhrs_epi16(v7, s3));
    const __m256i a7 = _mm256_sub_epi16(_mm256_mulhrs_epi16(v7, c3), _mm256_mulhrs_epi16(v4, s3));
    const __m256i a5 = _mm256_add_epi16(_mm256_mulhrs_epi16(v5, c1), _mm256_mulhrs_epi16(v6, s1));
    const __m256i a6 = _mm256_sub_epi16(_mm256_mulhrs_epi16(v6, c1), _mm256_mulhrs_epi16(v5, s1));

    const __m256i b7 = _mm256_add_epi16(a7, a5), b5 = _mm256_sub_epi16(a7, a5);
    const __m256i b4 = _mm256_add_epi16(a4, a6), b6 = _mm256_sub_epi16(a4, a6);
    x1 = _mm256_add_epi16(b7, b4);
    x7 = _mm256_sub_epi16(b7, b4);
    x3 = _mm256_add_epi16(b5, _mm256_mulhrs_epi16(b5, sq2m1));
    x5 = _mm256_add_epi16(b6, _mm256_mulhrs_epi16(b6, sq2m1));
}

__attribute__((target("avx2"), always_inline))
inline void idct_1d_8col_pair(
    __m256i& y0, __m256i& y1, __m256i& y2, __m256i& y3,
    __m256i& y4, __m256i& y5, __m256i& y6, __m256i& y7) noexcept {
    const __m256i c1 = _mm256_set1_epi16(kLoefflerC1);
    const __m256i s1 = _mm256_set1_epi16(kLoefflerS1);
    const __m256i c3 = _mm256_set1_epi16(kLoefflerC3);
    const __m256i s3 = _mm256_set1_epi16(kLoefflerS3);
    const __m256i sq2m1 = _mm256_set1_epi16(kLoefflerSq2M1);
    const __m256i sq2c6 = _mm256_set1_epi16(kLoefflerSq2C6);
    const __m256i sq2s6m1 = _mm256_set1_epi16(kLoefflerSq2S6M1);

    const __m256i t0 = _mm256_add_epi16(y0, y4), t1 = _mm256_sub_epi16(y0, y4);
    const __m256i t3 = _mm256_add_epi16(_mm256_add_epi16(y2, _mm256_mulhrs_epi16(y2, sq2s6m1)), _mm256_mulhrs_epi16(y6, sq2c6));
    const __m256i t2 = _mm256_sub_epi16(_mm256_mulhrs_epi16(y2, sq2c6), _mm256_add_epi16(y6, _mm256_mulhrs_epi16(y6, sq2s6m1)));
    const __m256i s0 = _mm256_add_epi16(t0, t3), s3_ = _mm256_sub_epi16(t0, t3);
    const __m256i s1_ = _mm256_add_epi16(t1, t2), s2 = _mm256_sub_epi16(t1, t2);

    const __m256i b7 = _mm256_add_epi16(y1, y7), b4 = _mm256_sub_epi16(y1, y7);
    const __m256i b5 = _mm256_add_epi16(y3, _mm256_mulhrs_epi16(y3, sq2m1));
    const __m256i b6 = _mm256_add_epi16(y5, _mm256_mulhrs_epi16(y5, sq2m1));
    const __m256i a7 = _mm256_add_epi16(b7, b5), a5 = _mm256_sub_epi16(b7, b5);
    const __m256i a4 = _mm256_add_epi16(b4, b6), a6 = _mm256_sub_epi16(b4, b6);

    const __m256i v7 = _mm256_add_epi16(_mm256_mulhrs_epi16(a7, c3), _mm256_mulhrs_epi16(a4, s3));
    const __m256i v4 = _mm256_sub_epi16(_mm256_mulhrs_epi16(a4, c3), _mm256_mulhrs_epi16(a7, s3));
    const __m256i v6 = _mm256_add_epi16(_mm256_mulhrs_epi16(a6, c1), _mm256_mulhrs_epi16(a5, s1));
    const __m256i v5 = _mm256_sub_epi16(_mm256_mulhrs_epi16(a5, c1), _mm256_mulhrs_epi16(a6, s1));

    y0 = _mm256_add_epi16(s0, v7);  y7 = _mm256_sub_epi16(s0, v7);
    y1 = _mm256_add_epi16(s1_, v6); y6 = _mm256_sub_epi16(s1_, v6);
    y2 = _mm256_add_epi16(s2, v5);  y5 = _mm256_sub_epi16(s2, v5);
    y3 = _mm256_add_epi16(s3_, v4); y4 = _mm256_sub_epi16(s3_, v4);
}

__attribute__((target("avx2")))
void idct_pair(const std::int16_t* left, const std::int16_t* right, __m128i* a, __m128i* b) noexcept {
    __m256i r[8];
    for (int i = 0; i < 8; ++i) {
        const auto lo = _mm_loadu_si128(reinterpret_cast<const __m128i*>(left + i * 8));
        const auto hi = _mm_loadu_si128(reinterpret_cast<const __m128i*>(right + i * 8));
        r[i] = _mm256_slli_epi16(_mm256_set_m128i(hi, lo), 1);
    }
    idct_1d_8col_pair(r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7]);
    for (auto& row : r) row = _mm256_srai_epi16(_mm256_add_epi16(row, _mm256_set1_epi16(1)), 1);
    transpose_8x8_s16_pair(r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7]);
    idct_1d_8col_pair(r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7]);
    for (int i = 0; i < 8; ++i) {
        const auto row = _mm256_srai_epi16(_mm256_add_epi16(r[i], _mm256_set1_epi16(4)), 3);
        a[i] = _mm256_castsi256_si128(row);
        b[i] = _mm256_extracti128_si256(row, 1);
    }
}

__attribute__((target("avx2")))
void encode_pair(const std::uint8_t* row, std::size_t stride, std::int16_t zz[6][64], std::uint64_t nz[6]) noexcept {
    __m256i planes[3][8];
    for (int i = 0; i < 8; ++i, row += stride) {
        const auto a = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(row));
        const auto b = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(row + 32));
        const auto mask = _mm256_set1_epi32(255);
        const auto r = _mm256_permute4x64_epi64(_mm256_packus_epi32(a & mask, b & mask), 0xd8);
        const auto g = _mm256_permute4x64_epi64(_mm256_packus_epi32(_mm256_srli_epi32(a, 8) & mask, _mm256_srli_epi32(b, 8) & mask), 0xd8);
        const auto bl = _mm256_permute4x64_epi64(_mm256_packus_epi32(_mm256_srli_epi32(a, 16) & mask, _mm256_srli_epi32(b, 16) & mask), 0xd8);
        const auto bias = _mm256_set1_epi16(128);
        const auto y = _mm256_add_epi16(_mm256_mullo_epi16(r, _mm256_set1_epi16(77)), _mm256_mullo_epi16(g, _mm256_set1_epi16(150)));
        const auto cb = _mm256_add_epi16(_mm256_mullo_epi16(r, _mm256_set1_epi16(43)), _mm256_mullo_epi16(g, _mm256_set1_epi16(85)));
        const auto cr = _mm256_add_epi16(_mm256_mullo_epi16(g, _mm256_set1_epi16(107)), _mm256_mullo_epi16(bl, _mm256_set1_epi16(21)));
        const auto ysum = _mm256_add_epi16(y, _mm256_add_epi16(_mm256_mullo_epi16(bl, _mm256_set1_epi16(29)), bias));
        const auto c127 = _mm256_set1_epi16(127);
        planes[0][i] = _mm256_sub_epi16(_mm256_srli_epi16(ysum, 8), bias);
        planes[1][i] = _mm256_srai_epi16(_mm256_add_epi16(_mm256_sub_epi16(_mm256_slli_epi16(bl, 7), cb), c127), 8);
        planes[2][i] = _mm256_srai_epi16(_mm256_add_epi16(_mm256_sub_epi16(_mm256_slli_epi16(r, 7), cr), c127), 8);
    }
    for (int plane = 0; plane < 3; ++plane) {
        auto& r = planes[plane];
        for (auto& v : r) v = _mm256_slli_epi16(v, 1);
        fdct_1d_8col_pair(r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7]);
        transpose_8x8_s16_pair(r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7]);
        fdct_1d_8col_pair(r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7]);
        const auto& qt = plane ? kQ90Chr : kQ90Lum;
        __m128i halves[2][8];
        for (int i = 0; i < 8; ++i) {
            const auto v = _mm256_srai_epi16(_mm256_add_epi16(r[i], _mm256_set1_epi16(1)), 1);
            const auto q = _mm256_broadcastsi128_si256(_mm_load_si128(reinterpret_cast<const __m128i*>(qt.q4_t.data() + 8 * i)));
            const auto rec = _mm256_broadcastsi128_si256(_mm_load_si128(reinterpret_cast<const __m128i*>(qt.recip_t.data() + 8 * i)));
            const auto u = _mm256_srli_epi16(_mm256_add_epi16(_mm256_abs_epi16(v), q), 3);
            const auto signed_q = _mm256_sign_epi16(_mm256_mulhi_epu16(u, rec), v);
            halves[0][i] = _mm256_castsi256_si128(signed_q);
            halves[1][i] = _mm256_extracti128_si256(signed_q, 1);
        }
        for (int side = 0; side < 2; ++side) {
            const auto& h = halves[side];
            const auto k = plane + side * 3;
            nz[k] = pack_quantized_sse(h[0], h[1], h[2], h[3], h[4], h[5], h[6], h[7], zz[k]);
        }
    }
}

#else

// 13-bit scalar Loeffler-LLM 8x8 FDCT with reciprocal-multiply quantization (portable fallback).
[[nodiscard]] std::uint64_t fdct_quant_8x8_scalar(
    const std::array<int, 64>& blk, const Q90QuantTable& qt, std::int16_t out_zz[64]) noexcept {
    constexpr int ConstBits = 13;
    constexpr int Pass1Bits = 2;
    constexpr std::int64_t F_0_298 =  2446;
    constexpr std::int64_t F_0_390 =  3196;
    constexpr std::int64_t F_0_541 =  4433;
    constexpr std::int64_t F_0_765 =  6270;
    constexpr std::int64_t F_0_899 =  7373;
    constexpr std::int64_t F_1_175 =  9633;
    constexpr std::int64_t F_1_501 = 12299;
    constexpr std::int64_t F_1_847 = 15137;
    constexpr std::int64_t F_1_961 = 16069;
    constexpr std::int64_t F_2_053 = 16819;
    constexpr std::int64_t F_2_562 = 20995;
    constexpr std::int64_t F_3_072 = 25172;

    std::int64_t ws[64];
    for (int y = 0; y < 8; ++y) {
        const int* d = blk.data() + y * 8;
        std::int64_t* w = ws + y * 8;
        std::int64_t tmp0 = d[0] + d[7], tmp7 = d[0] - d[7];
        std::int64_t tmp1 = d[1] + d[6], tmp6 = d[1] - d[6];
        std::int64_t tmp2 = d[2] + d[5], tmp5 = d[2] - d[5];
        std::int64_t tmp3 = d[3] + d[4], tmp4 = d[3] - d[4];
        std::int64_t tmp10 = tmp0 + tmp3, tmp13 = tmp0 - tmp3;
        std::int64_t tmp11 = tmp1 + tmp2, tmp12 = tmp1 - tmp2;
        w[0] = (tmp10 + tmp11) << Pass1Bits;
        w[4] = (tmp10 - tmp11) << Pass1Bits;
        std::int64_t z1 = (tmp12 + tmp13) * F_0_541;
        w[2] = dct_descale(z1 + tmp13 * F_0_765, ConstBits - Pass1Bits);
        w[6] = dct_descale(z1 + tmp12 * (-F_1_847), ConstBits - Pass1Bits);
        z1 = tmp4 + tmp7;
        std::int64_t z2 = tmp5 + tmp6, z3 = tmp4 + tmp6, z4 = tmp5 + tmp7;
        std::int64_t z5 = (z3 + z4) * F_1_175;
        tmp4 *= F_0_298; tmp5 *= F_2_053; tmp6 *= F_3_072; tmp7 *= F_1_501;
        z1 *= -F_0_899; z2 *= -F_2_562; z3 *= -F_1_961; z4 *= -F_0_390;
        z3 += z5; z4 += z5;
        w[7] = dct_descale(tmp4 + z1 + z3, ConstBits - Pass1Bits);
        w[5] = dct_descale(tmp5 + z2 + z4, ConstBits - Pass1Bits);
        w[3] = dct_descale(tmp6 + z2 + z3, ConstBits - Pass1Bits);
        w[1] = dct_descale(tmp7 + z1 + z4, ConstBits - Pass1Bits);
    }

    int dct[64];
    for (int x = 0; x < 8; ++x) {
        const std::int64_t* w = ws + x;
        std::int64_t tmp0 = w[0]  + w[56], tmp7 = w[0]  - w[56];
        std::int64_t tmp1 = w[8]  + w[48], tmp6 = w[8]  - w[48];
        std::int64_t tmp2 = w[16] + w[40], tmp5 = w[16] - w[40];
        std::int64_t tmp3 = w[24] + w[32], tmp4 = w[24] - w[32];
        std::int64_t tmp10 = tmp0 + tmp3, tmp13 = tmp0 - tmp3;
        std::int64_t tmp11 = tmp1 + tmp2, tmp12 = tmp1 - tmp2;
        dct[0 * 8 + x] = static_cast<int>(dct_descale(tmp10 + tmp11, Pass1Bits));
        dct[4 * 8 + x] = static_cast<int>(dct_descale(tmp10 - tmp11, Pass1Bits));
        std::int64_t z1 = (tmp12 + tmp13) * F_0_541;
        dct[2 * 8 + x] = static_cast<int>(dct_descale(z1 + tmp13 * F_0_765, ConstBits + Pass1Bits));
        dct[6 * 8 + x] = static_cast<int>(dct_descale(z1 + tmp12 * (-F_1_847), ConstBits + Pass1Bits));
        z1 = tmp4 + tmp7;
        std::int64_t z2 = tmp5 + tmp6, z3 = tmp4 + tmp6, z4 = tmp5 + tmp7;
        std::int64_t z5 = (z3 + z4) * F_1_175;
        tmp4 *= F_0_298; tmp5 *= F_2_053; tmp6 *= F_3_072; tmp7 *= F_1_501;
        z1 *= -F_0_899; z2 *= -F_2_562; z3 *= -F_1_961; z4 *= -F_0_390;
        z3 += z5; z4 += z5;
        dct[7 * 8 + x] = static_cast<int>(dct_descale(tmp4 + z1 + z3, ConstBits + Pass1Bits));
        dct[5 * 8 + x] = static_cast<int>(dct_descale(tmp5 + z2 + z4, ConstBits + Pass1Bits));
        dct[3 * 8 + x] = static_cast<int>(dct_descale(tmp6 + z2 + z3, ConstBits + Pass1Bits));
        dct[1 * 8 + x] = static_cast<int>(dct_descale(tmp7 + z1 + z4, ConstBits + Pass1Bits));
    }

    std::uint64_t nz_mask = 0;
    for (std::size_t i = 0; i < 64; ++i) {
        const std::size_t idx = static_cast<std::size_t>(ZigZag[i]);
        const int v = dct[idx];
        const unsigned av = static_cast<unsigned>(v >= 0 ? v : -v);
        const unsigned q = (((av + qt.q4[idx]) >> 3) * qt.recip[idx]) >> 16;
        const std::int16_t qv = static_cast<std::int16_t>(v >= 0 ? static_cast<int>(q) : -static_cast<int>(q));
        out_zz[i] = qv;
        if (qv != 0) nz_mask |= (1ULL << i);
    }
    return nz_mask;
}
#endif

// SIMD 8-pixel YCbCr -> RGBA row conversion (NEON vst4_u8 / SSE2 packus)
inline void ycbcr8_to_rgba_row(
    const std::uint8_t* y_ptr, const std::uint8_t* cb_ptr, const std::uint8_t* cr_ptr,
    std::uint8_t* rgba_out) noexcept {
#if defined(__aarch64__) || defined(__ARM_NEON)
    const int16x8_t y16  = vreinterpretq_s16_u16(vmovl_u8(vld1_u8(y_ptr)));
    const int16x8_t cb16 = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vld1_u8(cb_ptr))), vdupq_n_s16(128));
    const int16x8_t cr16 = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vld1_u8(cr_ptr))), vdupq_n_s16(128));
    const int16x8_t r16  = vaddq_s16(y16, vrshrq_n_s16(vmulq_n_s16(cr16, 179), 7));
    const int16x8_t g16  = vsubq_s16(y16, vrshrq_n_s16(vaddq_s16(vmulq_n_s16(cb16, 44), vmulq_n_s16(cr16, 91)), 7));
    const int16x8_t b16  = vaddq_s16(y16, vrshrq_n_s16(vmulq_n_s16(cb16, 227), 7));
    uint8x8x4_t px;
    px.val[0] = vqmovun_s16(r16);
    px.val[1] = vqmovun_s16(g16);
    px.val[2] = vqmovun_s16(b16);
    px.val[3] = vdup_n_u8(255);
    vst4_u8(rgba_out, px);
#elif (defined(__x86_64__) || defined(_M_X64)) && defined(__SSSE3__)
    const __m128i zero = _mm_setzero_si128();
    const __m128i y16  = _mm_unpacklo_epi8(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(y_ptr)), zero);
    const __m128i c128 = _mm_set1_epi16(128);
    const __m128i cb16 = _mm_sub_epi16(_mm_unpacklo_epi8(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(cb_ptr)), zero), c128);
    const __m128i cr16 = _mm_sub_epi16(_mm_unpacklo_epi8(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(cr_ptr)), zero), c128);
    const __m128i r64  = _mm_set1_epi16(64);
    const __m128i r16  = _mm_add_epi16(y16, _mm_srai_epi16(_mm_add_epi16(_mm_mullo_epi16(cr16, _mm_set1_epi16(179)), r64), 7));
    const __m128i g_d  = _mm_add_epi16(_mm_mullo_epi16(cb16, _mm_set1_epi16(44)), _mm_mullo_epi16(cr16, _mm_set1_epi16(91)));
    const __m128i g16  = _mm_sub_epi16(y16, _mm_srai_epi16(_mm_add_epi16(g_d, r64), 7));
    const __m128i b16  = _mm_add_epi16(y16, _mm_srai_epi16(_mm_add_epi16(_mm_mullo_epi16(cb16, _mm_set1_epi16(227)), r64), 7));
    const __m128i r8 = _mm_packus_epi16(r16, r16);
    const __m128i g8 = _mm_packus_epi16(g16, g16);
    const __m128i b8 = _mm_packus_epi16(b16, b16);
    const __m128i a8 = _mm_set1_epi8(-1);
    const __m128i rg = _mm_unpacklo_epi8(r8, g8);
    const __m128i ba = _mm_unpacklo_epi8(b8, a8);
    _mm_storeu_si128(reinterpret_cast<__m128i*>(rgba_out),      _mm_unpacklo_epi16(rg, ba));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(rgba_out + 16), _mm_unpackhi_epi16(rg, ba));
#else
    for (int px = 0; px < 8; ++px) {
        const int y_val = y_ptr[px];
        const int cb = static_cast<int>(cb_ptr[px]) - 128;
        const int cr = static_cast<int>(cr_ptr[px]) - 128;
        rgba_out[px * 4 + 0] = clamp_u8(y_val + ((91881 * cr + 32768) >> 16));
        rgba_out[px * 4 + 1] = clamp_u8(y_val + ((-22554 * cb - 46802 * cr + 32768) >> 16));
        rgba_out[px * 4 + 2] = clamp_u8(y_val + ((116130 * cb + 32768) >> 16));
        rgba_out[px * 4 + 3] = 255;
    }
#endif
}

bool check_exif_orientation_topleft(std::span<const std::uint8_t> app1) noexcept {
    if (app1.size() < 14 || std::memcmp(app1.data(), "Exif\0\0", 6) != 0) return true;
    auto tiff = app1.subspan(6);
    bool le = false;
    if (tiff[0] == 'I' && tiff[1] == 'I') le = true;
    else if (tiff[0] == 'M' && tiff[1] == 'M') le = false;
    else return false;
    auto r16 = [&](std::size_t o) { return le ? read_u16_le(tiff.data() + o) : read_u16_be(tiff.data() + o); };
    auto r32 = [&](std::size_t o) { return le ? read_u32_le(tiff.data() + o) : read_u32_be(tiff.data() + o); };
    if (r16(2) != 42) return false;
    std::uint32_t ifd_off = r32(4);
    if (ifd_off + 2 > tiff.size()) return true;
    std::uint16_t count = r16(ifd_off);
    for (std::uint16_t i = 0; i < count; ++i) {
        std::size_t e = ifd_off + 2 + static_cast<std::size_t>(i) * 12;
        if (e + 12 > tiff.size()) break;
        if (r16(e) == 0x0112u) {
            std::uint16_t orient = r16(e + 8);
            return orient == 1;
        }
    }
    return true;
}

struct JpegRefillState {
    std::uint64_t bit_buf;
    int bit_cnt;
    const std::uint8_t* ptr;
    std::uint8_t stuff_bits;
    bool hit_marker;
};

[[gnu::noinline]] JpegRefillState jpeg_refill_slow(
    std::uint64_t bit_buf, int bit_cnt, const std::uint8_t* ptr, const std::uint8_t* end,
    std::uint8_t stuff_bits, bool hit_marker) noexcept {
    while (bit_cnt <= 56 && !hit_marker && ptr < end) {
        const std::uint8_t b = *ptr;
        if (b != 0xFFu) [[likely]] {
            ++ptr;
            bit_buf = (bit_buf << 8) | b;
            bit_cnt += 8;
            stuff_bits = static_cast<std::uint8_t>(stuff_bits << 1);
        } else {
            if (ptr + 1 >= end) {
                hit_marker = true;
                break;
            }
            if (ptr[1] == 0x00u) {
                ptr += 2;
                bit_buf = (bit_buf << 8) | 0xFFu;
                bit_cnt += 8;
                stuff_bits = static_cast<std::uint8_t>((stuff_bits << 1) | 1u);
            } else {
                hit_marker = true;
                break;
            }
        }
    }
    return JpegRefillState{bit_buf, bit_cnt, ptr, stuff_bits, hit_marker};
}

struct JpegEncSym {
    std::uint16_t code = 0;
    std::uint8_t len = 0;
    std::uint8_t pad = 0;
};
struct JpegEncHuff {
    alignas(64) std::array<JpegEncSym, 256> sym{};
};

[[gnu::noinline]] std::uint8_t* jpeg_put_stuffed_u32(std::uint8_t* op, std::uint32_t w) noexcept {
    const std::uint8_t b0 = static_cast<std::uint8_t>(w >> 24);
    *op++ = b0; if (b0 == 0xFFu) *op++ = 0x00u;
    const std::uint8_t b1 = static_cast<std::uint8_t>(w >> 16);
    *op++ = b1; if (b1 == 0xFFu) *op++ = 0x00u;
    const std::uint8_t b2 = static_cast<std::uint8_t>(w >> 8);
    *op++ = b2; if (b2 == 0xFFu) *op++ = 0x00u;
    const std::uint8_t b3 = static_cast<std::uint8_t>(w);
    *op++ = b3; if (b3 == 0xFFu) *op++ = 0x00u;
    return op;
}

[[gnu::always_inline]] inline void jpeg_put_bits(
    std::uint64_t& bit_buf, int& bit_cnt, std::uint8_t*& op,
    std::uint32_t val, int nbits) noexcept {
    bit_buf = (bit_buf << nbits) | static_cast<std::uint64_t>(val);
    bit_cnt += nbits;
    if (bit_cnt >= 32) [[likely]] {
        bit_cnt -= 32;
        const std::uint32_t w = static_cast<std::uint32_t>(bit_buf >> bit_cnt);
        const std::uint32_t nw = ~w;
        if (((nw - 0x01010101u) & ~nw & 0x80808080u) == 0u) [[likely]] {
            write_u32_be(op, w);
            op += 4;
        } else {
            op = jpeg_put_stuffed_u32(op, w);
        }
    }
}

[[gnu::always_inline]] inline void jpeg_encode_block(
    std::uint64_t& bit_buf, int& bit_cnt, std::uint8_t*& op,
    const std::int16_t zz[64], std::uint64_t nz_mask, int& prev_dc,
    const JpegEncHuff& dc_h, const JpegEncHuff& ac_h) noexcept {
    std::uint64_t bb = bit_buf;
    int bc = bit_cnt;
    std::uint8_t* p = op;

    const int diff = static_cast<int>(zz[0]) - prev_dc;
    prev_dc = zz[0];
    const int mask = diff >> 31;
    const std::uint32_t abs_d = static_cast<std::uint32_t>((diff ^ mask) - mask);
    if (abs_d == 0) {
        const JpegEncSym s0 = dc_h.sym[0];
        jpeg_put_bits(bb, bc, p, s0.code, s0.len);
    } else {
        const int cat = 32 - std::countl_zero(abs_d);
        const JpegEncSym sc = dc_h.sym[static_cast<std::size_t>(cat)];
        const std::uint32_t mag = static_cast<std::uint32_t>(diff + mask) & ((1u << cat) - 1u);
        jpeg_put_bits(bb, bc, p, (static_cast<std::uint32_t>(sc.code) << cat) | mag, sc.len + cat);
    }
    std::uint64_t ac_mask = nz_mask & ~1ULL;
    if (ac_mask == 0ULL) {
        const JpegEncSym eob = ac_h.sym[0x00];
        jpeg_put_bits(bb, bc, p, eob.code, eob.len);
        bit_buf = bb;
        bit_cnt = bc;
        op = p;
        return;
    }
    int prev_k = 0;
    while (ac_mask != 0ULL) {
        const int k = std::countr_zero(ac_mask);
        ac_mask &= (ac_mask - 1ULL);
        int run = k - prev_k - 1;
        prev_k = k;
        while (run >= 16) [[unlikely]] {
            const JpegEncSym zrl = ac_h.sym[0xF0];
            jpeg_put_bits(bb, bc, p, zrl.code, zrl.len);
            run -= 16;
        }
        const int v = zz[k];
        const int vm = v >> 31;
        const std::uint32_t av = static_cast<std::uint32_t>((v ^ vm) - vm);
        const int acat = 32 - std::countl_zero(av);
        const JpegEncSym sa = ac_h.sym[static_cast<std::size_t>((run << 4) | acat)];
        const std::uint32_t mag = static_cast<std::uint32_t>(v + vm) & ((1u << acat) - 1u);
        jpeg_put_bits(bb, bc, p, (static_cast<std::uint32_t>(sa.code) << acat) | mag, sa.len + acat);
    }
    if (prev_k < 63) {
        const JpegEncSym eob = ac_h.sym[0x00];
        jpeg_put_bits(bb, bc, p, eob.code, eob.len);
    }
    bit_buf = bb;
    bit_cnt = bc;
    op = p;
}

#if defined(__aarch64__) || defined(__ARM_NEON) || ((defined(__x86_64__) || defined(_M_X64)) && defined(__SSSE3__))
enum class Jpeg444Status : std::uint8_t { Ok = 0, Fallback = 1, Error = 2 };

[[gnu::noinline]] JpegRefillState jpeg_refill_slow_left(
    std::uint64_t bit_buf, int bit_cnt, const std::uint8_t* ptr, const std::uint8_t* end,
    std::uint8_t stuff_bits, bool hit_marker) noexcept {
    while (bit_cnt <= 56 && !hit_marker && ptr < end) {
        const std::uint8_t b = *ptr;
        if (b != 0xFFu) [[likely]] {
            ++ptr;
            bit_buf |= static_cast<std::uint64_t>(b) << (56 - bit_cnt);
            bit_cnt += 8;
            stuff_bits = static_cast<std::uint8_t>(stuff_bits << 1);
        } else {
            if (ptr + 1 >= end) {
                hit_marker = true;
                break;
            }
            if (ptr[1] == 0x00u) {
                ptr += 2;
                bit_buf |= std::uint64_t{0xFFu} << (56 - bit_cnt);
                bit_cnt += 8;
                stuff_bits = static_cast<std::uint8_t>((stuff_bits << 1) | 1u);
            } else {
                hit_marker = true;
                break;
            }
        }
    }
    return JpegRefillState{bit_buf, bit_cnt, ptr, stuff_bits, hit_marker};
}

struct JpegHuffWalkResult {
    JpegRefillState st;
    int sym;
};

[[gnu::noinline]] JpegHuffWalkResult jpeg_huff_walk_left(
    const JpegHuffBase& ht,
    JpegRefillState st,
    const std::uint8_t* bend) noexcept {
    int code = 0;
    for (int l = 1; l <= 16; ++l) {
        if (st.bit_cnt == 0) {
            st = jpeg_refill_slow_left(st.bit_buf, st.bit_cnt, st.ptr, bend, st.stuff_bits, st.hit_marker);
            if (st.bit_cnt == 0) return {st, -1};
        }
        code = (code << 1) | static_cast<int>(st.bit_buf >> 63);
        st.bit_buf <<= 1;
        --st.bit_cnt;
        if (code <= ht.max_code[static_cast<std::size_t>(l)]) {
            const int idx = ht.val_ptr[static_cast<std::size_t>(l)] +
                            (code - ht.min_code[static_cast<std::size_t>(l)]);
            return {st, static_cast<int>(ht.vals[static_cast<std::size_t>(idx)])};
        }
    }
    return {st, -1};
}

#if defined(__aarch64__) || defined(__ARM_NEON)
[[gnu::noinline]] void idct_8x8_safe_from_s16_t_simd(
    const std::int16_t coef_t[64], int16x8_t out_rows[8]) noexcept {
    std::array<int, 64> coef32;
    for (std::size_t j = 0; j < 64; ++j) coef32[(j & 7uz) * 8uz + (j >> 3)] = coef_t[j];
    std::array<std::uint8_t, 64> tmp_u8;
    idct_8x8_safe(coef32, tmp_u8);
    const int16x8_t bias = vdupq_n_s16(128);
    for (int r = 0; r < 8; ++r) {
        out_rows[r] = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vld1_u8(tmp_u8.data() + r * 8))), bias);
    }
}
using JpegSimdRow = int16x8_t;
#else
[[gnu::noinline]] void idct_8x8_safe_from_s16_t_simd(
    const std::int16_t coef_t[64], __m128i out_rows[8]) noexcept {
    std::array<int, 64> coef32;
    for (std::size_t j = 0; j < 64; ++j) coef32[(j & 7uz) * 8uz + (j >> 3)] = coef_t[j];
    std::array<std::uint8_t, 64> tmp_u8;
    idct_8x8_safe(coef32, tmp_u8);
    const __m128i zero = _mm_setzero_si128();
    const __m128i bias = _mm_set1_epi16(128);
    for (int r = 0; r < 8; ++r) {
        const __m128i u8v = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(tmp_u8.data() + r * 8));
        out_rows[r] = _mm_sub_epi16(_mm_unpacklo_epi8(u8v, zero), bias);
    }
}
using JpegSimdRow = __m128i;
#endif

template <bool Is420>
[[gnu::noinline, nodiscard]] Jpeg444Status decode_jpeg_fast_simd(
    const std::uint8_t* bdata, const std::uint8_t* bend, std::size_t& pos,
    int width, int height, int restart_interval, std::uint8_t* pixels,
    const JpegDcHuffTable* const dc_h[3],
    const JpegAcHuffTable* const ac_h[3],
    const JpegQtEntry* const qent[3]) noexcept {
    // MSB-first left-aligned 64-bit bit buffer:
    // peek(N) = bit_buf >> (64 - N) (1 shift, 0 sub, 0 mask!); consume(len) = bit_buf <<= len; bit_cnt -= len;
    std::uint64_t bit_buf = 0;
    int bit_cnt = 0;
    std::uint8_t stuff_bits = 0;
    bool hit_marker = false;
    const std::uint8_t* bptr = bdata + pos;

    auto refill = [&]() noexcept {
        if (!hit_marker && bptr + 8 <= bend) [[likely]] {
            const std::uint64_t w = read_u64_be(bptr);
            if (((~w - 0x0101010101010101ULL) & w & 0x8080808080808080ULL) == 0ULL) [[likely]] {
                const int nb = (63 - bit_cnt) >> 3;
                const int nbits = nb << 3;
                bit_buf |= (w & (~0ULL << (64 - nbits))) >> bit_cnt;
                bit_cnt += nbits;
                bptr += nb;
                stuff_bits = static_cast<std::uint8_t>(stuff_bits << nb);
                return;
            }
        }
        const JpegRefillState st = jpeg_refill_slow_left(bit_buf, bit_cnt, bptr, bend, stuff_bits, hit_marker);
        bit_buf = st.bit_buf;
        bit_cnt = st.bit_cnt;
        bptr = st.ptr;
        stuff_bits = st.stuff_bits;
        hit_marker = st.hit_marker;
    };

    auto extend_val = [](int v, int bits) noexcept -> int {
        return (v < (1 << (bits - 1))) ? (v + ((-1) << bits) + 1) : v;
    };

    alignas(16) std::int16_t coef16[64];
    zero_coef16_64(coef16);
    int dc_pred[3] = {0, 0, 0};

    const int mcus_x = Is420 ? ((width + 15) >> 4) : ((width + 7) >> 3);
    const int mcus_y = Is420 ? ((height + 15) >> 4) : ((height + 7) >> 3);
    const int full_mcus_x = Is420 ? (width >> 4) : (width >> 3);
    const std::size_t row_bytes = static_cast<std::size_t>(width) * 4;

    static constexpr int kCompIdx[6] = {
        Is420 ? 0 : 0, Is420 ? 0 : 1, Is420 ? 0 : 2,
        Is420 ? 0 : 0, Is420 ? 1 : 1, Is420 ? 2 : 2,
    };
    JpegSimdRow blks[6][8];
    int mcu_counter = 0;

    for (int my = 0; my < mcus_y; ++my) {
        const int y_lim = Is420 ? std::min(16, height - my * 16) : std::min(8, height - my * 8);
        std::uint8_t* const strip_base = pixels + static_cast<std::size_t>(my * (Is420 ? 16 : 8)) * row_bytes;
        int mx = 0;
        while (mx < mcus_x) {
            if (restart_interval > 0 && mcu_counter > 0 && (mcu_counter % restart_interval) == 0) [[unlikely]] {
                const int extra_bytes = bit_cnt >> 3;
                for (int ri = 0; ri < extra_bytes; ++ri) {
                    bptr -= ((stuff_bits >> ri) & 1u) ? 2uz : 1uz;
                }
                bit_buf = 0;
                bit_cnt = 0;
                stuff_bits = 0;
                hit_marker = false;
                if (bptr + 2 > bend || bptr[0] != 0xFF || (bptr[1] & 0xF8u) != 0xD0u) [[unlikely]] {
                    return Jpeg444Status::Error;
                }
                bptr += 2;
                dc_pred[0] = 0;
                dc_pred[1] = 0;
                dc_pred[2] = 0;
            }
            const bool pair_mcu = !Is420 && (mx + 1 < full_mcus_x) &&
                (restart_interval == 0 || ((mcu_counter + 1) % restart_interval) != 0);
            const int n_blks = (Is420 || pair_mcu) ? 6 : 3;
            mcu_counter += pair_mcu ? 2 : 1;
#if defined(__x86_64__) && defined(__SSSE3__)
            alignas(16) std::int16_t pending_coef[64];
            int pending = -1;
            std::uint8_t pending_flags = 0;
            const bool pair_same_comp = pair_mcu && fsus::detail::has_avx2();
            alignas(16) std::int16_t pending_comp_coef[3][64];
            std::uint8_t pending_comp_flags[3]{};
            bool pending_comp_ac[3]{};
#endif
            for (int bi = 0; bi < n_blks; ++bi) {
                const int ci = kCompIdx[bi];
                const JpegDcHuffTable& dch = *dc_h[ci];
                const JpegAcHuffTable& ach = *ac_h[ci];
                const JpegQtEntry* const qt = qent[ci];

                if (bit_cnt < 24) refill();
                if (bit_cnt >= JpegDcHuffTable::FastDcBits) [[likely]] {
                    const std::int16_t fd = dch.fast_dc[bit_buf >> (64 - JpegDcHuffTable::FastDcBits)];
                    if (fd != 0) [[likely]] {
                        const int nb = fd & 15;
                        bit_buf <<= nb;
                        bit_cnt -= nb;
                        dc_pred[ci] += (fd >> 4);
                        goto dc_done;
                    }
                }
                {
                    int s_dc = -1;
                    if (bit_cnt >= JpegHuffBase::FastBits) [[likely]] {
                        const std::uint16_t entry = dch.fast_lut[bit_buf >> (64 - JpegHuffBase::FastBits)];
                        if (entry != 0) [[likely]] {
                            const int nb = static_cast<int>(entry >> 8);
                            bit_buf <<= nb;
                            bit_cnt -= nb;
                            s_dc = static_cast<int>(entry & 0xFFu);
                        }
                    }
                    if (s_dc < 0) [[unlikely]] {
                        const JpegHuffWalkResult wr = jpeg_huff_walk_left(
                            dch, JpegRefillState{bit_buf, bit_cnt, bptr, stuff_bits, hit_marker}, bend);
                        bit_buf = wr.st.bit_buf; bit_cnt = wr.st.bit_cnt; bptr = wr.st.ptr;
                        stuff_bits = wr.st.stuff_bits; hit_marker = wr.st.hit_marker;
                        s_dc = wr.sym;
                    }
                    if (s_dc < 0 || s_dc > 11) [[unlikely]] return Jpeg444Status::Error;
                    if (s_dc > 0) {
                        if (bit_cnt < s_dc) [[unlikely]] {
                            refill();
                            if (bit_cnt < s_dc) [[unlikely]] return Jpeg444Status::Error;
                        }
                        const int diff_bits = static_cast<int>(bit_buf >> (64 - s_dc));
                        bit_buf <<= s_dc;
                        bit_cnt -= s_dc;
                        dc_pred[ci] += extend_val(diff_bits, s_dc);
                    }
                }
            dc_done:
                const int dc_val = dc_pred[ci] * static_cast<int>(qt[0].q);
                std::uint64_t abs_sum = static_cast<std::uint64_t>(dc_val >= 0 ? dc_val : -dc_val);
                bool has_ac = false;
                std::uint8_t hi_flags = 0;
                int k = 1;
                const std::int32_t* const fast_ac = ach.fast_ac.data();
                while (k < 64) {
                    if (bit_cnt < 24) refill();
                    if (bit_cnt >= JpegAcHuffTable::FastAcBits) [[likely]] {
                        const std::int32_t fa = fast_ac[bit_buf >> (64 - JpegAcHuffTable::FastAcBits)];
                        if (fa != 0) [[likely]] {
                            const int nb = fa & 15;
                            bit_buf <<= nb;
                            bit_cnt -= nb;
                            const int val = fa >> 16;
                            if (val != 0) [[likely]] {
                                k += (fa >> 4) & 15;
                                if (k >= 64) [[unlikely]] return Jpeg444Status::Error;
                                const JpegQtEntry qe = qt[k];
                                const int ac_val = val * static_cast<int>(qe.q);
                                if (ac_val < -32768 || ac_val > 32767) [[unlikely]] return Jpeg444Status::Fallback;
                                has_ac = true;
                                abs_sum += static_cast<std::uint64_t>(ac_val >= 0 ? ac_val : -ac_val);
                                coef16[qe.zzt] = static_cast<std::int16_t>(ac_val);
                                hi_flags |= qe.hi_flags;
                                ++k;
                                continue;
                            }
                            if ((fa & 0xF0) == 0) break; // EOB
                            k += 16;                     // ZRL
                            continue;
                        }
                    }
                    int rs = -1;
                    if (bit_cnt >= JpegHuffBase::FastBits) [[likely]] {
                        const std::uint16_t entry = ach.fast_lut[bit_buf >> (64 - JpegHuffBase::FastBits)];
                        if (entry != 0) [[likely]] {
                            const int nb = static_cast<int>(entry >> 8);
                            bit_buf <<= nb;
                            bit_cnt -= nb;
                            rs = static_cast<int>(entry & 0xFFu);
                        }
                    }
                    if (rs < 0) [[unlikely]] {
                        const JpegHuffWalkResult wr = jpeg_huff_walk_left(
                            ach, JpegRefillState{bit_buf, bit_cnt, bptr, stuff_bits, hit_marker}, bend);
                        bit_buf = wr.st.bit_buf; bit_cnt = wr.st.bit_cnt; bptr = wr.st.ptr;
                        stuff_bits = wr.st.stuff_bits; hit_marker = wr.st.hit_marker;
                        rs = wr.sym;
                        if (rs < 0) [[unlikely]] return Jpeg444Status::Error;
                    }
                    const int r = rs >> 4;
                    const int s = rs & 0x0F;
                    if (s == 0) {
                        if (r == 15) { k += 16; continue; }
                        break;
                    }
                    k += r;
                    if (k >= 64) [[unlikely]] return Jpeg444Status::Error;
                    if (bit_cnt < s) [[unlikely]] {
                        refill();
                        if (bit_cnt < s) [[unlikely]] return Jpeg444Status::Error;
                    }
                    const int ac_bits = static_cast<int>(bit_buf >> (64 - s));
                    bit_buf <<= s;
                    bit_cnt -= s;
                    const JpegQtEntry qe = qt[k];
                    const int ac_val = extend_val(ac_bits, s) * static_cast<int>(qe.q);
                    if (ac_val < -32768 || ac_val > 32767) [[unlikely]] return Jpeg444Status::Fallback;
                    has_ac = true;
                    abs_sum += static_cast<std::uint64_t>(ac_val >= 0 ? ac_val : -ac_val);
                    coef16[qe.zzt] = static_cast<std::int16_t>(ac_val);
                    hi_flags |= qe.hi_flags;
                    ++k;
                }

                if (!has_ac) {
                    const std::int16_t fv = static_cast<std::int16_t>(std::clamp((dc_val + 4) >> 3, -128, 127));
#if defined(__aarch64__) || defined(__ARM_NEON)
                    const JpegSimdRow v = vdupq_n_s16(fv);
#else
                    const JpegSimdRow v = _mm_set1_epi16(fv);
#endif
                    blks[bi][0] = v; blks[bi][1] = v; blks[bi][2] = v; blks[bi][3] = v;
                    blks[bi][4] = v; blks[bi][5] = v; blks[bi][6] = v; blks[bi][7] = v;
#if defined(__x86_64__) && defined(__SSSE3__)
                    if (pair_same_comp && bi >= 3 && pending_comp_ac[bi % 3]) {
                        idct_8x8_simd_s16_rows_t_sse(
                            pending_comp_coef[bi % 3], pending_comp_flags[bi % 3], blks[bi % 3]);
                        pending_comp_ac[bi % 3] = false;
                    }
#endif
                } else {
                    if (dc_val < -32768 || dc_val > 32767) [[unlikely]] return Jpeg444Status::Fallback;
                    coef16[0] = static_cast<std::int16_t>(dc_val);
                    if (abs_sum <= 5000u) [[likely]] {
#if defined(__aarch64__) || defined(__ARM_NEON)
                        idct_8x8_simd_s16_rows_t(coef16, hi_flags, blks[bi]);
#else
                        if (pair_same_comp) {
                            const int ci_pair = bi % 3;
                            if (bi < 3) {
                                std::memcpy(pending_comp_coef[ci_pair], coef16, sizeof pending_comp_coef[ci_pair]);
                                pending_comp_flags[ci_pair] = hi_flags;
                                pending_comp_ac[ci_pair] = true;
                            } else if (pending_comp_ac[ci_pair] && (pending_comp_flags[ci_pair] || hi_flags)) {
                                idct_pair(pending_comp_coef[ci_pair], coef16, blks[ci_pair], blks[bi]);
                                pending_comp_ac[ci_pair] = false;
                            } else {
                                if (pending_comp_ac[ci_pair]) {
                                    idct_8x8_simd_s16_rows_t_sse(
                                        pending_comp_coef[ci_pair], pending_comp_flags[ci_pair], blks[ci_pair]);
                                    pending_comp_ac[ci_pair] = false;
                                }
                                idct_8x8_simd_s16_rows_t_sse(coef16, hi_flags, blks[bi]);
                            }
                        } else if (pending >= 0) {
                            idct_pair(pending_coef, coef16, blks[pending], blks[bi]);
                            pending = -1;
                        } else if (bi + 1 < n_blks && hi_flags && fsus::detail::has_avx2()) {
                            std::memcpy(pending_coef, coef16, sizeof pending_coef);
                            pending = bi;
                            pending_flags = hi_flags;
                        } else {
                            idct_8x8_simd_s16_rows_t_sse(coef16, hi_flags, blks[bi]);
                        }
#endif
                    } else {
#if defined(__x86_64__) && defined(__SSSE3__)
                        if (pair_same_comp && bi >= 3 && pending_comp_ac[bi % 3]) {
                            idct_8x8_simd_s16_rows_t_sse(
                                pending_comp_coef[bi % 3], pending_comp_flags[bi % 3], blks[bi % 3]);
                            pending_comp_ac[bi % 3] = false;
                        }
#endif
                        idct_8x8_safe_from_s16_t_simd(coef16, blks[bi]);
                    }
                    if ((hi_flags & 1u) == 0u) [[likely]] {
                        zero_coef16_32(coef16);
                    } else {
                        zero_coef16_64(coef16);
                    }
                }
            }

#if defined(__x86_64__) && defined(__SSSE3__)
            if (pending >= 0) idct_8x8_simd_s16_rows_t_sse(pending_coef, pending_flags, blks[pending]);
            if (pair_same_comp) {
                for (int ci_pair = 0; ci_pair < 3; ++ci_pair) {
                    if (pending_comp_ac[ci_pair]) {
                        idct_8x8_simd_s16_rows_t_sse(
                            pending_comp_coef[ci_pair], pending_comp_flags[ci_pair], blks[ci_pair]);
                    }
                }
            }
#endif
            if constexpr (Is420) {
                std::uint8_t* row = strip_base + static_cast<std::size_t>(mx * 16) * 4;
                if (mx < full_mcus_x) [[likely]] {
                    for (int cy = 0; cy * 2 < y_lim; ++cy) {
                        const int py0 = cy * 2;
                        const int by = (cy >> 2) * 2;
                        const int ly0 = py0 & 7;
#if defined(__aarch64__) || defined(__ARM_NEON)
                        const JpegSimdRow cb_l = vzip1q_s16(blks[4][cy], blks[4][cy]);
                        const JpegSimdRow cb_r = vzip2q_s16(blks[4][cy], blks[4][cy]);
                        const JpegSimdRow cr_l = vzip1q_s16(blks[5][cy], blks[5][cy]);
                        const JpegSimdRow cr_r = vzip2q_s16(blks[5][cy], blks[5][cy]);
                        ycbcr16_to_rgba_row16_neon(
                            blks[by][ly0], cb_l, cr_l, blks[by + 1][ly0], cb_r, cr_r, row);
                        row += row_bytes;
                        if (py0 + 1 < y_lim) [[likely]] {
                            ycbcr16_to_rgba_row16_neon(
                                blks[by][ly0 + 1], cb_l, cr_l, blks[by + 1][ly0 + 1], cb_r, cr_r, row);
                            row += row_bytes;
                        }
#else
                        const JpegSimdRow cb_l = _mm_unpacklo_epi16(blks[4][cy], blks[4][cy]);
                        const JpegSimdRow cb_r = _mm_unpackhi_epi16(blks[4][cy], blks[4][cy]);
                        const JpegSimdRow cr_l = _mm_unpacklo_epi16(blks[5][cy], blks[5][cy]);
                        const JpegSimdRow cr_r = _mm_unpackhi_epi16(blks[5][cy], blks[5][cy]);
                        ycbcr16_to_rgba_row16(
                            blks[by][ly0], cb_l, cr_l, blks[by + 1][ly0], cb_r, cr_r, row);
                        row += row_bytes;
                        if (py0 + 1 < y_lim) [[likely]] {
                            ycbcr16_to_rgba_row16(
                                blks[by][ly0 + 1], cb_l, cr_l, blks[by + 1][ly0 + 1], cb_r, cr_r, row);
                            row += row_bytes;
                        }
#endif
                    }
                } else {
                    const std::size_t tail_bytes = static_cast<std::size_t>(width - mx * 16) * 4;
                    alignas(16) std::uint8_t tmp[64];
                    for (int cy = 0; cy * 2 < y_lim; ++cy) {
                        const int py0 = cy * 2;
                        const int by = (cy >> 2) * 2;
                        const int ly0 = py0 & 7;
#if defined(__aarch64__) || defined(__ARM_NEON)
                        const JpegSimdRow cb_l = vzip1q_s16(blks[4][cy], blks[4][cy]);
                        const JpegSimdRow cb_r = vzip2q_s16(blks[4][cy], blks[4][cy]);
                        const JpegSimdRow cr_l = vzip1q_s16(blks[5][cy], blks[5][cy]);
                        const JpegSimdRow cr_r = vzip2q_s16(blks[5][cy], blks[5][cy]);
                        ycbcr16_to_rgba_row16_neon(
                            blks[by][ly0], cb_l, cr_l, blks[by + 1][ly0], cb_r, cr_r, tmp);
                        std::memcpy(row, tmp, tail_bytes);
                        row += row_bytes;
                        if (py0 + 1 < y_lim) {
                            ycbcr16_to_rgba_row16_neon(
                                blks[by][ly0 + 1], cb_l, cr_l, blks[by + 1][ly0 + 1], cb_r, cr_r, tmp);
                            std::memcpy(row, tmp, tail_bytes);
                            row += row_bytes;
                        }
#else
                        const JpegSimdRow cb_l = _mm_unpacklo_epi16(blks[4][cy], blks[4][cy]);
                        const JpegSimdRow cb_r = _mm_unpackhi_epi16(blks[4][cy], blks[4][cy]);
                        const JpegSimdRow cr_l = _mm_unpacklo_epi16(blks[5][cy], blks[5][cy]);
                        const JpegSimdRow cr_r = _mm_unpackhi_epi16(blks[5][cy], blks[5][cy]);
                        ycbcr16_to_rgba_row16(
                            blks[by][ly0], cb_l, cr_l, blks[by + 1][ly0], cb_r, cr_r, tmp);
                        std::memcpy(row, tmp, tail_bytes);
                        row += row_bytes;
                        if (py0 + 1 < y_lim) {
                            ycbcr16_to_rgba_row16(
                                blks[by][ly0 + 1], cb_l, cr_l, blks[by + 1][ly0 + 1], cb_r, cr_r, tmp);
                            std::memcpy(row, tmp, tail_bytes);
                            row += row_bytes;
                        }
#endif
                    }
                }
                ++mx;
            } else {
                std::uint8_t* row = strip_base + static_cast<std::size_t>(mx * 8) * 4;
                if (pair_mcu) [[likely]] {
                    for (int py = 0; py < y_lim; ++py, row += row_bytes) {
#if defined(__aarch64__) || defined(__ARM_NEON)
                        ycbcr16_to_rgba_row16_neon(
                            blks[0][py], blks[1][py], blks[2][py],
                            blks[3][py], blks[4][py], blks[5][py], row);
#else
                        ycbcr16_to_rgba_row16(
                            blks[0][py], blks[1][py], blks[2][py],
                            blks[3][py], blks[4][py], blks[5][py], row);
#endif
                    }
                    mx += 2;
                } else if (mx < full_mcus_x) {
                    for (int py = 0; py < y_lim; ++py, row += row_bytes) {
#if defined(__aarch64__) || defined(__ARM_NEON)
                        ycbcr16_to_rgba_row_neon(blks[0][py], blks[1][py], blks[2][py], row);
#else
                        ycbcr16_to_rgba_row_sse(blks[0][py], blks[1][py], blks[2][py], row);
#endif
                    }
                    ++mx;
                } else {
                    const std::size_t tail_bytes = static_cast<std::size_t>(width - mx * 8) * 4;
                    alignas(16) std::uint8_t tmp[32];
                    for (int py = 0; py < y_lim; ++py, row += row_bytes) {
#if defined(__aarch64__) || defined(__ARM_NEON)
                        ycbcr16_to_rgba_row_neon(blks[0][py], blks[1][py], blks[2][py], tmp);
#else
                        ycbcr16_to_rgba_row_sse(blks[0][py], blks[1][py], blks[2][py], tmp);
#endif
                        std::memcpy(row, tmp, tail_bytes);
                    }
                    ++mx;
                }
            }
        }
    }

    const int extra_bytes = bit_cnt >> 3;
    for (int ri = 0; ri < extra_bytes; ++ri) {
        bptr -= ((stuff_bits >> ri) & 1u) ? 2uz : 1uz;
    }
    pos = static_cast<std::size_t>(bptr - bdata);
    return Jpeg444Status::Ok;
}
#endif

} // namespace

std::optional<RgbaBitmap> decode_jpeg(std::span<const std::uint8_t> bytes) {
    if (bytes.size() < 4 || bytes[0] != 0xFF || bytes[1] != 0xD8) return std::nullopt;
    std::size_t pos = 2;

    // Precomputed static Annex K Huffman tables (0 stack init, 0 DHT rebuild on standard JPEGs!)
    static const JpegDcHuffTable kStdDcLum = []() {
        JpegDcHuffTable t{};
        (void)build_jpeg_huff_table(t, &t, nullptr, kAnnexKBitsDcLum, kAnnexKValDcLum, 12);
        return t;
    }();
    static const JpegDcHuffTable kStdDcChr = []() {
        JpegDcHuffTable t{};
        (void)build_jpeg_huff_table(t, &t, nullptr, kAnnexKBitsDcChr, kAnnexKValDcChr, 12);
        return t;
    }();
    static const JpegAcHuffTable kStdAcLum = []() {
        JpegAcHuffTable t{};
        (void)build_jpeg_huff_table(t, nullptr, &t, kAnnexKBitsAcLum, kAnnexKValAcLum, 162);
        return t;
    }();
    static const JpegAcHuffTable kStdAcChr = []() {
        JpegAcHuffTable t{};
        (void)build_jpeg_huff_table(t, nullptr, &t, kAnnexKBitsAcChr, kAnnexKValAcChr, 162);
        return t;
    }();

    std::array<std::array<int, 64>, 4> qtables_zz; // DQT directly in ZigZag order (zero dependent indirection!)
    std::array<std::array<JpegQtEntry, 64>, 4> qentries;
    std::array<bool, 4> q_all_s16{};
    std::array<bool, 4> qpresent{};
    std::array<const JpegDcHuffTable*, 4> dc_huff_ptr{nullptr, nullptr, nullptr, nullptr};
    std::array<const JpegAcHuffTable*, 4> ac_huff_ptr{nullptr, nullptr, nullptr, nullptr};
    std::array<std::unique_ptr<JpegDcHuffTable>, 4> custom_dc_huff;
    std::array<std::unique_ptr<JpegAcHuffTable>, 4> custom_ac_huff;

    struct Comp {
        std::uint8_t id = 0;
        int h = 1, v = 1;
        int qid = 0;
        int dc_id = 0, ac_id = 0;
        int dc_pred = 0;
    };
    std::array<Comp, 3> comps{};
    std::size_t ncomps = 0;
    int width = 0, height = 0;
    int max_h = 1, max_v = 1;
    std::uint16_t restart_interval = 0;
    bool decoded_pixels = false;
    RgbaBitmap bmp{};

    while (pos + 2 <= bytes.size()) {
        if (bytes[pos] != 0xFF) return std::nullopt;
        while (pos < bytes.size() && bytes[pos] == 0xFF) ++pos;
        if (pos >= bytes.size()) return std::nullopt;
        std::uint8_t marker = bytes[pos++];
        if (marker == 0xD9) {
            if (!decoded_pixels || pos != bytes.size()) return std::nullopt;
            return bmp;
        }
        if (marker == 0x00 || (marker >= 0xD0 && marker <= 0xD8)) continue;
        if (pos + 2 > bytes.size()) return std::nullopt;
        std::uint16_t seg_len = read_u16_be(bytes.data() + pos);
        if (seg_len < 2 || pos + seg_len > bytes.size()) return std::nullopt;
        auto seg = bytes.subspan(pos + 2, seg_len - 2);
        pos += seg_len;

        if (marker == 0xE1) {
            if (!check_exif_orientation_topleft(seg)) return std::nullopt;
        } else if (marker == 0xDB) {
            std::size_t o = 0;
            while (o < seg.size()) {
                std::uint8_t pq_tq = seg[o++];
                int pq = pq_tq >> 4;
                int tq = pq_tq & 0x0F;
                if (tq > 3 || pq > 1) return std::nullopt;
                std::size_t need = (pq == 0) ? 64 : 128;
                if (o + need > seg.size()) return std::nullopt;
                auto& qt = qtables_zz[static_cast<std::size_t>(tq)];
                auto& qe = qentries[static_cast<std::size_t>(tq)];
                bool all_s16 = true;
                for (std::size_t i = 0; i < 64; ++i) {
                    int qv = (pq == 0) ? seg[o + i] : read_u16_be(seg.data() + o + i * 2);
                    if (qv <= 0) return std::nullopt;
                    qt[i] = qv;
                    if (qv > 32767) all_s16 = false;
                    const std::uint8_t zzt = ZigZag_T[i];
                    const std::uint8_t hf = static_cast<std::uint8_t>(
                        ((zzt >= 32u) ? 1u : 0u) | (((zzt & 7u) >= 4u) ? 2u : 0u));
                    qe[i] = JpegQtEntry{static_cast<std::int16_t>(qv), zzt, hf};
                }
                q_all_s16[static_cast<std::size_t>(tq)] = all_s16;
                qpresent[static_cast<std::size_t>(tq)] = true;
                o += need;
            }
        } else if (marker == 0xC4) {
            std::size_t o = 0;
            while (o + 17 <= seg.size()) {
                std::uint8_t tc_th = seg[o++];
                int tc = tc_th >> 4;
                int th = tc_th & 0x0F;
                if (tc > 1 || th > 3) return std::nullopt;
                const std::uint8_t* bits16 = seg.data() + o;
                int total_syms = 0;
                for (int i = 0; i < 16; ++i) total_syms += bits16[i];
                o += 16;
                if (total_syms > 256 || o + static_cast<std::size_t>(total_syms) > seg.size()) return std::nullopt;
                const std::uint8_t* vals_ptr = seg.data() + o;
                o += static_cast<std::size_t>(total_syms);

                if (tc == 0) {
                    if (total_syms == 12 &&
                        std::memcmp(bits16, kAnnexKBitsDcLum, 16) == 0 &&
                        std::memcmp(vals_ptr, kAnnexKValDcLum, 12) == 0) {
                        dc_huff_ptr[static_cast<std::size_t>(th)] = &kStdDcLum;
                    } else if (total_syms == 12 &&
                               std::memcmp(bits16, kAnnexKBitsDcChr, 16) == 0 &&
                               std::memcmp(vals_ptr, kAnnexKValDcChr, 12) == 0) {
                        dc_huff_ptr[static_cast<std::size_t>(th)] = &kStdDcChr;
                    } else {
                        auto& slot = custom_dc_huff[static_cast<std::size_t>(th)];
                        if (!slot) slot = std::make_unique<JpegDcHuffTable>();
                        if (!build_jpeg_huff_table(*slot, slot.get(), nullptr, bits16, vals_ptr, total_syms)) return std::nullopt;
                        dc_huff_ptr[static_cast<std::size_t>(th)] = slot.get();
                    }
                } else {
                    if (total_syms == 162 &&
                        std::memcmp(bits16, kAnnexKBitsAcLum, 16) == 0 &&
                        std::memcmp(vals_ptr, kAnnexKValAcLum, 162) == 0) {
                        ac_huff_ptr[static_cast<std::size_t>(th)] = &kStdAcLum;
                    } else if (total_syms == 162 &&
                               std::memcmp(bits16, kAnnexKBitsAcChr, 16) == 0 &&
                               std::memcmp(vals_ptr, kAnnexKValAcChr, 162) == 0) {
                        ac_huff_ptr[static_cast<std::size_t>(th)] = &kStdAcChr;
                    } else {
                        auto& slot = custom_ac_huff[static_cast<std::size_t>(th)];
                        if (!slot) slot = std::make_unique<JpegAcHuffTable>();
                        if (!build_jpeg_huff_table(*slot, nullptr, slot.get(), bits16, vals_ptr, total_syms)) return std::nullopt;
                        ac_huff_ptr[static_cast<std::size_t>(th)] = slot.get();
                    }
                }
            }
            if (o != seg.size()) return std::nullopt;
        } else if (marker == 0xDD) {
            if (seg.size() != 2) return std::nullopt;
            restart_interval = read_u16_be(seg.data());
        } else if (marker == 0xC0) {
            // Baseline DCT SOF0
            if (seg.size() < 6 || seg[0] != 8) return std::nullopt;
            height = read_u16_be(seg.data() + 1);
            width = read_u16_be(seg.data() + 3);
            int ncomp = seg[5];
            if (!valid_dimensions(width, height) || (ncomp != 1 && ncomp != 3) ||
                seg.size() != static_cast<std::size_t>(6 + ncomp * 3)) return std::nullopt;
            ncomps = static_cast<std::size_t>(ncomp);
            max_h = 1; max_v = 1;
            for (int i = 0; i < ncomp; ++i) {
                auto& ci = comps[static_cast<std::size_t>(i)];
                ci = Comp{};
                ci.id = seg[static_cast<std::size_t>(6 + i * 3)];
                std::uint8_t hv = seg[static_cast<std::size_t>(7 + i * 3)];
                ci.h = hv >> 4;
                ci.v = hv & 0x0F;
                ci.qid = seg[static_cast<std::size_t>(8 + i * 3)];
                if (ci.h < 1 || ci.h > 2 || ci.v < 1 || ci.v > 2 || ci.qid > 3) return std::nullopt;
                max_h = std::max(max_h, ci.h);
                max_v = std::max(max_v, ci.v);
            }
        } else if (marker == 0xDA) {
            // Start of Scan (SOS)
            if (ncomps == 0 || seg.size() < 1 + ncomps * 2 + 3) return std::nullopt;
            int ns = seg[0];
            if (static_cast<std::size_t>(ns) != ncomps) return std::nullopt;
            for (int i = 0; i < ns; ++i) {
                std::uint8_t cid = seg[static_cast<std::size_t>(1 + i * 2)];
                std::uint8_t td_ta = seg[static_cast<std::size_t>(2 + i * 2)];
                bool matched = false;
                for (std::size_t ci = 0; ci < ncomps; ++ci) {
                    auto& c = comps[ci];
                    if (c.id == cid) {
                        c.dc_id = td_ta >> 4;
                        c.ac_id = td_ta & 0x0F;
                        if (c.dc_id > 3 || c.ac_id > 3 ||
                            !dc_huff_ptr[static_cast<std::size_t>(c.dc_id)] ||
                            !ac_huff_ptr[static_cast<std::size_t>(c.ac_id)] ||
                            !qpresent[static_cast<std::size_t>(c.qid)]) return std::nullopt;
                        matched = true;
                        break;
                    }
                }
                if (!matched) return std::nullopt;
            }

            // Register-resident 64-bit bitstream reader: inline 64-bit SWAR 0xFF-free fast refill + 10-bit fused AC LUT
            std::uint64_t bit_buf = 0;
            int bit_cnt = 0;
            std::uint8_t stuff_bits = 0; // bit 0 = newest buffered byte was 0xFF 0x00 (2 source bytes)
            bool hit_marker = false;
            const std::uint8_t* const bdata = bytes.data();
            const std::uint8_t* const bend = bdata + bytes.size();
            const std::uint8_t* bptr = bdata + pos;

            #define JPEG_REFILL() \
                do { \
                    if (bit_cnt <= 24 && !hit_marker && bptr + 8 <= bend) [[likely]] { \
                        const std::uint64_t w_ = read_u64_be(bptr); \
                        if (((~w_ - 0x0101010101010101ULL) & w_ & 0x8080808080808080ULL) == 0ULL) [[likely]] { \
                            const int nb_ = (63 - bit_cnt) >> 3; \
                            const int nbits_ = nb_ << 3; \
                            bit_buf = (bit_buf << nbits_) | (w_ >> (64 - nbits_)); \
                            bit_cnt += nbits_; \
                            bptr += nb_; \
                            stuff_bits = static_cast<std::uint8_t>(stuff_bits << nb_); \
                            break; \
                        } \
                    } \
                    const JpegRefillState st_ = jpeg_refill_slow(bit_buf, bit_cnt, bptr, bend, stuff_bits, hit_marker); \
                    bit_buf = st_.bit_buf; \
                    bit_cnt = st_.bit_cnt; \
                    bptr = st_.ptr; \
                    stuff_bits = st_.stuff_bits; \
                    hit_marker = st_.hit_marker; \
                } while (0)

            #define JPEG_RESET_REWIND() \
                do { \
                    const int extra_bytes_ = bit_cnt >> 3; \
                    for (int ri_ = 0; ri_ < extra_bytes_; ++ri_) { \
                        bptr -= ((stuff_bits >> ri_) & 1u) ? 2uz : 1uz; \
                    } \
                    bit_buf = 0; \
                    bit_cnt = 0; \
                    stuff_bits = 0; \
                    hit_marker = false; \
                } while (0)

            auto extend_val = [](int v, int bits) noexcept -> int {
                return (v < (1 << (bits - 1))) ? (v + ((-1) << bits) + 1) : v;
            };

            const int mcu_w = max_h * 8;
            const int mcu_h = max_v * 8;
            const int mcus_x = (width + mcu_w - 1) / mcu_w;
            const int mcus_y = (height + mcu_h - 1) / mcu_h;
            bmp = RgbaBitmap{width, height, std::vector<std::uint8_t>(static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4)};

            const bool is_444 = (ncomps == 3 && max_h == 1 && max_v == 1);
            const bool is_420 = (ncomps == 3 && max_h == 2 && max_v == 2 &&
                                 comps[0].h == 2 && comps[0].v == 2 &&
                                 comps[1].h == 1 && comps[1].v == 1 &&
                                 comps[2].h == 1 && comps[2].v == 1);

#if defined(__aarch64__) || defined(__ARM_NEON) || ((defined(__x86_64__) || defined(_M_X64)) && defined(__SSSE3__))
            if ((is_444 || is_420) &&
                q_all_s16[static_cast<std::size_t>(comps[0].qid)] &&
                q_all_s16[static_cast<std::size_t>(comps[1].qid)] &&
                q_all_s16[static_cast<std::size_t>(comps[2].qid)]) [[likely]] {
                const JpegDcHuffTable* const dc_ptrs[3] = {
                    dc_huff_ptr[static_cast<std::size_t>(comps[0].dc_id)],
                    dc_huff_ptr[static_cast<std::size_t>(comps[1].dc_id)],
                    dc_huff_ptr[static_cast<std::size_t>(comps[2].dc_id)],
                };
                const JpegAcHuffTable* const ac_ptrs[3] = {
                    ac_huff_ptr[static_cast<std::size_t>(comps[0].ac_id)],
                    ac_huff_ptr[static_cast<std::size_t>(comps[1].ac_id)],
                    ac_huff_ptr[static_cast<std::size_t>(comps[2].ac_id)],
                };
                const JpegQtEntry* const q_ptrs[3] = {
                    qentries[static_cast<std::size_t>(comps[0].qid)].data(),
                    qentries[static_cast<std::size_t>(comps[1].qid)].data(),
                    qentries[static_cast<std::size_t>(comps[2].qid)].data(),
                };
                const Jpeg444Status st_fast = is_420
                    ? decode_jpeg_fast_simd<true>(
                          bdata, bend, pos, width, height, restart_interval, bmp.pixels.data(), dc_ptrs, ac_ptrs, q_ptrs)
                    : decode_jpeg_fast_simd<false>(
                          bdata, bend, pos, width, height, restart_interval, bmp.pixels.data(), dc_ptrs, ac_ptrs, q_ptrs);
                if (st_fast == Jpeg444Status::Ok) [[likely]] {
                    decoded_pixels = true;
                    continue;
                }
                if (st_fast == Jpeg444Status::Error) return std::nullopt;
                // Fallback: crafted extreme DQT block exceeded int16 IDCT bound; decode via general safe path.
            }
#endif

            int mcu_counter = 0;
#if defined(__aarch64__) || defined(__ARM_NEON) || ((defined(__x86_64__) || defined(_M_X64)) && defined(__SSSE3__))
            JpegSimdRow pending_fused_rows[3][8];
            bool pending_fused_pair = false;
            int pending_fused_mx = 0;
            int pending_fused_y_lim = 0;
#endif
            for (int my = 0; my < mcus_y; ++my) {
                for (int mx = 0; mx < mcus_x; ++mx) {
                    if (restart_interval > 0 && mcu_counter > 0 && (mcu_counter % restart_interval) == 0) {
                        JPEG_RESET_REWIND();
                        if (bptr + 2 > bend || bptr[0] != 0xFF || (bptr[1] & 0xF8u) != 0xD0u) {
                            return std::nullopt;
                        }
                        bptr += 2;
                        for (std::size_t ci = 0; ci < ncomps; ++ci) comps[ci].dc_pred = 0;
                    }
                    ++mcu_counter;

                    const int y_lim = std::min(mcu_h, height - my * mcu_h);
                    const int x_lim = std::min(mcu_w, width - mx * mcu_w);
#if defined(__aarch64__) || defined(__ARM_NEON) || ((defined(__x86_64__) || defined(_M_X64)) && defined(__SSSE3__))
                    JpegSimdRow fused_rows[3][8];
                    bool fused_ok = is_444 && x_lim == 8;
#endif
                    // Up to 3 components, up to 2x2 blocks per component in MCU
                    alignas(16) std::array<std::array<std::array<std::uint8_t, 64>, 4>, 3> comp_blocks;
                    for (std::size_t ci = 0; ci < ncomps; ++ci) {
                        auto& c = comps[ci];
                        int bidx = 0;
                        const auto& dch = *dc_huff_ptr[static_cast<std::size_t>(c.dc_id)];
                        const auto& ach = *ac_huff_ptr[static_cast<std::size_t>(c.ac_id)];
                        const auto& qtbl = qtables_zz[static_cast<std::size_t>(c.qid)];
                        for (int bv = 0; bv < c.v; ++bv) {
                            for (int bh = 0; bh < c.h; ++bh) {
                                alignas(16) std::int16_t coef16[64];
                                zero_coef16_64(coef16);
                                std::array<int, 64> coef32;
                                bool use_safe = false;
                                std::uint32_t abs_sum = 0;
                                std::uint8_t hi_flags = 0u;

                                // Decode DC Huffman symbol (fused 10-bit fast_dc LUT -> 9-bit fast_lut -> 16-bit walk)
                                if (bit_cnt < 24) JPEG_REFILL();
                                if (bit_cnt >= JpegDcHuffTable::FastDcBits) [[likely]] {
                                    const std::int16_t fd = dch.fast_dc[
                                        (bit_buf >> (bit_cnt - JpegDcHuffTable::FastDcBits)) & (JpegDcHuffTable::FastDcSize - 1)];
                                    if (fd != 0) [[likely]] {
                                        bit_cnt -= (fd & 15);
                                        c.dc_pred += (fd >> 4);
                                        goto dc_val_done;
                                    }
                                }
                                {
                                    std::uint8_t s_dc = 0;
                                    if (bit_cnt >= JpegHuffBase::FastBits) [[likely]] {
                                        const std::uint16_t entry = dch.fast_lut[
                                            (bit_buf >> (bit_cnt - JpegHuffBase::FastBits)) & (JpegHuffBase::FastSize - 1)];
                                        if (entry != 0) [[likely]] {
                                            bit_cnt -= static_cast<int>(entry >> 8);
                                            s_dc = static_cast<std::uint8_t>(entry);
                                            goto dc_sym_done;
                                        }
                                    }
                                    {
                                        int code = 0;
                                        bool ok = false;
                                        for (int l = 1; l <= 16; ++l) {
                                            if (bit_cnt == 0) {
                                                JPEG_REFILL();
                                                if (bit_cnt == 0) [[unlikely]] return std::nullopt;
                                            }
                                            --bit_cnt;
                                            code = (code << 1) | static_cast<int>((bit_buf >> bit_cnt) & 1u);
                                            if (code <= dch.max_code[static_cast<std::size_t>(l)]) {
                                                const int idx = dch.val_ptr[static_cast<std::size_t>(l)] +
                                                                (code - dch.min_code[static_cast<std::size_t>(l)]);
                                                s_dc = dch.vals[static_cast<std::size_t>(idx)];
                                                ok = true;
                                                break;
                                            }
                                        }
                                        if (!ok) return std::nullopt;
                                    }
                                dc_sym_done:
                                    if (s_dc > 11) [[unlikely]] return std::nullopt;
                                    if (s_dc > 0) {
                                        if (bit_cnt < s_dc) [[unlikely]] {
                                            JPEG_REFILL();
                                            if (bit_cnt < s_dc) [[unlikely]] return std::nullopt;
                                        }
                                        bit_cnt -= s_dc;
                                        const int diff_bits = static_cast<int>((bit_buf >> bit_cnt) & ((1ULL << s_dc) - 1ULL));
                                        c.dc_pred += extend_val(diff_bits, s_dc);
                                    }
                                }
                            dc_val_done:
                                const int dc_val = c.dc_pred * qtbl[0];
                                abs_sum = static_cast<std::uint32_t>(dc_val >= 0 ? dc_val : -dc_val);
                                if (abs_sum > 5000u) [[unlikely]] {
                                    use_safe = true;
                                    coef32.fill(0);
                                    coef32[0] = dc_val;
                                } else {
                                    coef16[0] = static_cast<std::int16_t>(dc_val);
                                }

                                bool has_ac = false;
                                int k = 1;
                                if (!use_safe) [[likely]] {
                                    // Fast AC decode loop: fused 10-bit fast_ac LUT + transposed ZigZag_T scatter!
                                    while (k < 64) {
                                        if (bit_cnt < 24) JPEG_REFILL();
                                        if (bit_cnt >= JpegAcHuffTable::FastAcBits) [[likely]] {
                                            const std::int32_t fa = ach.fast_ac[
                                                (bit_buf >> (bit_cnt - JpegAcHuffTable::FastAcBits)) & (JpegAcHuffTable::FastAcSize - 1)];
                                            if (fa != 0) [[likely]] {
                                                bit_cnt -= (fa & 15);
                                                const int val = fa >> 16;
                                                if (val == 0) {
                                                    if ((fa & 0xF0) == 0) break; // EOB
                                                    k += 16;                     // ZRL
                                                    continue;
                                                }
                                                k += (fa >> 4) & 15;
                                                if (k >= 64) [[unlikely]] return std::nullopt;
                                                const int ac_val = val * qtbl[static_cast<std::size_t>(k)];
                                                const std::uint8_t zzt = ZigZag_T[static_cast<std::size_t>(k)];
                                                has_ac = true;
                                                abs_sum += static_cast<std::uint32_t>(ac_val >= 0 ? ac_val : -ac_val);
                                                if (abs_sum > 5000u) [[unlikely]] {
                                                    use_safe = true;
                                                    for (std::size_t j = 0; j < 64; ++j) {
                                                        coef32[(j & 7uz) * 8uz + (j >> 3)] = coef16[j];
                                                    }
                                                    coef32[static_cast<std::size_t>(ZigZag[static_cast<std::size_t>(k)])] = ac_val;
                                                    ++k;
                                                    break;
                                                }
                                                coef16[zzt] = static_cast<std::int16_t>(ac_val);
                                                hi_flags |= static_cast<std::uint8_t>(((zzt >= 32u) ? 1u : 0u) | (((zzt & 7u) >= 4u) ? 2u : 0u));
                                                ++k;
                                                continue;
                                            }
                                        }
                                        // Fallback: 9-bit fast_lut or 16-bit Huffman walk
                                        std::uint8_t rs = 0;
                                        if (bit_cnt >= JpegDcHuffTable::FastBits) [[likely]] {
                                            const std::uint16_t entry = ach.fast_lut[
                                                (bit_buf >> (bit_cnt - JpegDcHuffTable::FastBits)) & (JpegDcHuffTable::FastSize - 1)];
                                            if (entry != 0) [[likely]] {
                                                bit_cnt -= static_cast<int>(entry >> 8);
                                                rs = static_cast<std::uint8_t>(entry);
                                                goto ac_sym_fast_done;
                                            }
                                        }
                                        {
                                            int code = 0;
                                            bool ok = false;
                                            for (int l = 1; l <= 16; ++l) {
                                                if (bit_cnt == 0) {
                                                    JPEG_REFILL();
                                                    if (bit_cnt == 0) [[unlikely]] return std::nullopt;
                                                }
                                                --bit_cnt;
                                                code = (code << 1) | static_cast<int>((bit_buf >> bit_cnt) & 1u);
                                                if (code <= ach.max_code[static_cast<std::size_t>(l)]) {
                                                    const int idx = ach.val_ptr[static_cast<std::size_t>(l)] +
                                                                    (code - ach.min_code[static_cast<std::size_t>(l)]);
                                                    rs = ach.vals[static_cast<std::size_t>(idx)];
                                                    ok = true;
                                                    break;
                                                }
                                            }
                                            if (!ok) return std::nullopt;
                                        }
                                    ac_sym_fast_done:
                                        const int r = rs >> 4;
                                        const int s = rs & 0x0F;
                                        if (s == 0) {
                                            if (r == 15) { k += 16; continue; }
                                            break;
                                        }
                                        k += r;
                                        if (k >= 64) [[unlikely]] return std::nullopt;
                                        if (bit_cnt < s) [[unlikely]] {
                                            JPEG_REFILL();
                                            if (bit_cnt < s) [[unlikely]] return std::nullopt;
                                        }
                                        bit_cnt -= s;
                                        const int ac_bits = static_cast<int>((bit_buf >> bit_cnt) & ((1ULL << s) - 1ULL));
                                        const int ac_val = extend_val(ac_bits, s) * qtbl[static_cast<std::size_t>(k)];
                                        const std::uint8_t zzt = ZigZag_T[static_cast<std::size_t>(k)];
                                        has_ac = true;
                                        abs_sum += static_cast<std::uint32_t>(ac_val >= 0 ? ac_val : -ac_val);
                                        if (abs_sum > 5000u) [[unlikely]] {
                                            use_safe = true;
                                            for (std::size_t j = 0; j < 64; ++j) {
                                                coef32[(j & 7uz) * 8uz + (j >> 3)] = coef16[j];
                                            }
                                            coef32[static_cast<std::size_t>(ZigZag[static_cast<std::size_t>(k)])] = ac_val;
                                            ++k;
                                            break;
                                        }
                                        coef16[zzt] = static_cast<std::int16_t>(ac_val);
                                        hi_flags |= static_cast<std::uint8_t>(((zzt >= 32u) ? 1u : 0u) | (((zzt & 7u) >= 4u) ? 2u : 0u));
                                        ++k;
                                    }
                                }
                                if (use_safe) [[unlikely]] {
                                    // Safe 32-bit AC continuation for extreme/crafted DQT blocks
                                    while (k < 64) {
                                        if (bit_cnt < 24) JPEG_REFILL();
                                        std::uint8_t rs = 0;
                                        if (bit_cnt >= JpegDcHuffTable::FastBits) {
                                            const std::uint16_t entry = ach.fast_lut[
                                                (bit_buf >> (bit_cnt - JpegDcHuffTable::FastBits)) & (JpegDcHuffTable::FastSize - 1)];
                                            if (entry != 0) {
                                                bit_cnt -= static_cast<int>(entry >> 8);
                                                rs = static_cast<std::uint8_t>(entry);
                                                goto ac_sym_safe_done;
                                            }
                                        }
                                        {
                                            int code = 0;
                                            bool ok = false;
                                            for (int l = 1; l <= 16; ++l) {
                                                if (bit_cnt == 0) {
                                                    JPEG_REFILL();
                                                    if (bit_cnt == 0) return std::nullopt;
                                                }
                                                --bit_cnt;
                                                code = (code << 1) | static_cast<int>((bit_buf >> bit_cnt) & 1u);
                                                if (code <= ach.max_code[static_cast<std::size_t>(l)]) {
                                                    const int idx = ach.val_ptr[static_cast<std::size_t>(l)] +
                                                                    (code - ach.min_code[static_cast<std::size_t>(l)]);
                                                    rs = ach.vals[static_cast<std::size_t>(idx)];
                                                    ok = true;
                                                    break;
                                                }
                                            }
                                            if (!ok) return std::nullopt;
                                        }
                                    ac_sym_safe_done:
                                        const int r = rs >> 4;
                                        const int s = rs & 0x0F;
                                        if (s == 0) {
                                            if (r == 15) { k += 16; continue; }
                                            break;
                                        }
                                        k += r;
                                        if (k >= 64) return std::nullopt;
                                        if (bit_cnt < s) {
                                            JPEG_REFILL();
                                            if (bit_cnt < s) return std::nullopt;
                                        }
                                        bit_cnt -= s;
                                        const int ac_bits = static_cast<int>((bit_buf >> bit_cnt) & ((1ULL << s) - 1ULL));
                                        coef32[static_cast<std::size_t>(ZigZag[static_cast<std::size_t>(k)])] =
                                            extend_val(ac_bits, s) * qtbl[static_cast<std::size_t>(k)];
                                        has_ac = true;
                                        ++k;
                                    }
                                }

#if defined(__aarch64__) || defined(__ARM_NEON) || ((defined(__x86_64__) || defined(_M_X64)) && defined(__SSSE3__))
                                if (fused_ok) {
                                    if (!has_ac) {
                                        const std::int16_t fv = static_cast<std::int16_t>(
                                            std::clamp((dc_val + 4) >> 3, -128, 127));
#if defined(__aarch64__) || defined(__ARM_NEON)
                                        const int16x8_t v = vdupq_n_s16(fv);
#else
                                        const __m128i v = _mm_set1_epi16(fv);
#endif
                                        for (int r = 0; r < 8; ++r) fused_rows[ci][r] = v;
                                        continue;
                                    }
                                    if (!use_safe) [[likely]] {
#if defined(__aarch64__) || defined(__ARM_NEON)
                                        idct_8x8_simd_s16_rows_t(coef16, hi_flags, fused_rows[ci]);
#else
                                        idct_8x8_simd_s16_rows_t_sse(coef16, hi_flags, fused_rows[ci]);
#endif
                                        continue;
                                    }
                                    // Extremely rare crafted block in 4:4:4: materialize prior fused components to u8
#if defined(__aarch64__) || defined(__ARM_NEON)
                                    const int16x8_t bias = vdupq_n_s16(128);
#else
                                    const __m128i bias = _mm_set1_epi16(128);
#endif
                                    for (std::size_t prev_ci = 0; prev_ci < ci; ++prev_ci) {
                                        auto& pb = comp_blocks[prev_ci][0];
                                        for (int r = 0; r < 8; ++r) {
#if defined(__aarch64__) || defined(__ARM_NEON)
                                            vst1_u8(pb.data() + r * 8, vqmovun_s16(vaddq_s16(fused_rows[prev_ci][r], bias)));
#else
                                            const auto shifted = _mm_add_epi16(fused_rows[prev_ci][r], bias);
                                            _mm_storel_epi64(reinterpret_cast<__m128i*>(pb.data() + r * 8),
                                                             _mm_packus_epi16(shifted, shifted));
#endif
                                        }
                                    }
                                    fused_ok = false;
                                }
#endif
                                auto& dst_blk = comp_blocks[ci][static_cast<std::size_t>(bidx++)];
                                if (!has_ac) {
                                    const std::uint8_t flat = clamp_u8(((dc_val + 4) >> 3) + 128);
                                    std::memset(dst_blk.data(), flat, 64);
                                } else if (!use_safe) {
#if defined(__aarch64__) || defined(__ARM_NEON) || ((defined(__x86_64__) || defined(_M_X64)) && defined(__SSSE3__))
                                    idct_8x8_simd_s16_t(coef16, hi_flags, dst_blk.data());
#else
                                    for (std::size_t j = 0; j < 64; ++j) coef32[(j & 7uz) * 8uz + (j >> 3)] = coef16[j];
                                    idct_8x8_safe(coef32, dst_blk);
#endif
                                } else {
                                    idct_8x8_safe(coef32, dst_blk);
                                }
                            }
                        }
                    }

#if defined(__aarch64__) || defined(__ARM_NEON) || ((defined(__x86_64__) || defined(_M_X64)) && defined(__SSSE3__))
                    if (fused_ok) [[likely]] {
                        const bool next_restarts = restart_interval > 0 &&
                            (mcu_counter % restart_interval) == 0;
                        const bool can_pair_next = !pending_fused_pair && mx + 1 < mcus_x &&
                            (width - (mx + 1) * 8) >= 8 && !next_restarts;
                        if (can_pair_next) {
                            for (int ci = 0; ci < 3; ++ci) {
                                for (int py = 0; py < 8; ++py) pending_fused_rows[ci][py] = fused_rows[ci][py];
                            }
                            pending_fused_pair = true;
                            pending_fused_mx = mx;
                            pending_fused_y_lim = y_lim;
                            continue;
                        }
                        if (pending_fused_pair) {
                            std::uint8_t* row = bmp.pixels.data() +
                                (static_cast<std::size_t>(my * 8) * static_cast<std::size_t>(width) +
                                 static_cast<std::size_t>(pending_fused_mx * 8)) * 4;
                            const std::size_t row_bytes = static_cast<std::size_t>(width) * 4;
                            const int pair_lim = std::min(pending_fused_y_lim, y_lim);
                            for (int py = 0; py < pair_lim; ++py, row += row_bytes) {
#if defined(__aarch64__) || defined(__ARM_NEON)
                                ycbcr16_to_rgba_row16_neon(
                                    pending_fused_rows[0][py], pending_fused_rows[1][py], pending_fused_rows[2][py],
                                    fused_rows[0][py], fused_rows[1][py], fused_rows[2][py], row);
#else
                                ycbcr16_to_rgba_row16(
                                    pending_fused_rows[0][py], pending_fused_rows[1][py], pending_fused_rows[2][py],
                                    fused_rows[0][py], fused_rows[1][py], fused_rows[2][py], row);
#endif
                            }
                            pending_fused_pair = false;
                            continue;
                        }
                        std::uint8_t* row = bmp.pixels.data() +
                            (static_cast<std::size_t>(my * 8) * static_cast<std::size_t>(width) + static_cast<std::size_t>(mx * 8)) * 4;
                        const std::size_t row_bytes = static_cast<std::size_t>(width) * 4;
                        for (int py = 0; py < y_lim; ++py, row += row_bytes) {
#if defined(__aarch64__) || defined(__ARM_NEON)
                            ycbcr16_to_rgba_row_neon(fused_rows[0][py], fused_rows[1][py], fused_rows[2][py], row);
#else
                            ycbcr16_to_rgba_row_sse(fused_rows[0][py], fused_rows[1][py], fused_rows[2][py], row);
#endif
                        }
                        continue;
                    }
                    if (pending_fused_pair) {
                        std::uint8_t* row = bmp.pixels.data() +
                            (static_cast<std::size_t>(my * 8) * static_cast<std::size_t>(width) +
                             static_cast<std::size_t>(pending_fused_mx * 8)) * 4;
                        const std::size_t row_bytes = static_cast<std::size_t>(width) * 4;
                        for (int py = 0; py < pending_fused_y_lim; ++py, row += row_bytes) {
#if defined(__aarch64__) || defined(__ARM_NEON)
                            ycbcr16_to_rgba_row_neon(
                                pending_fused_rows[0][py], pending_fused_rows[1][py], pending_fused_rows[2][py], row);
#else
                            ycbcr16_to_rgba_row_sse(
                                pending_fused_rows[0][py], pending_fused_rows[1][py], pending_fused_rows[2][py], row);
#endif
                        }
                        pending_fused_pair = false;
                    }
#endif
                    if (is_444) {
                        const auto& yblk = comp_blocks[0][0];
                        const auto& cbblk = comp_blocks[1][0];
                        const auto& crblk = comp_blocks[2][0];
                        if (x_lim == 8) [[likely]] {
                            for (int py = 0; py < y_lim; ++py) {
                                const int iy = my * 8 + py;
                                std::uint8_t* row = bmp.pixels.data() +
                                    (static_cast<std::size_t>(iy) * static_cast<std::size_t>(width) + static_cast<std::size_t>(mx * 8)) * 4;
                                const std::size_t r8 = static_cast<std::size_t>(py * 8);
                                ycbcr8_to_rgba_row(yblk.data() + r8, cbblk.data() + r8, crblk.data() + r8, row);
                            }
                        } else {
                            for (int py = 0; py < y_lim; ++py) {
                                const int iy = my * 8 + py;
                                std::uint8_t* row = bmp.pixels.data() +
                                    (static_cast<std::size_t>(iy) * static_cast<std::size_t>(width) + static_cast<std::size_t>(mx * 8)) * 4;
                                const std::size_t r8 = static_cast<std::size_t>(py * 8);
                                for (int px = 0; px < x_lim; ++px) {
                                    const std::size_t idx = r8 + static_cast<std::size_t>(px);
                                    const int y_val = yblk[idx];
                                    const int cb = static_cast<int>(cbblk[idx]) - 128;
                                    const int cr = static_cast<int>(crblk[idx]) - 128;
                                    row[px * 4 + 0] = clamp_u8(y_val + ((91881 * cr + 32768) >> 16));
                                    row[px * 4 + 1] = clamp_u8(y_val + ((-22554 * cb - 46802 * cr + 32768) >> 16));
                                    row[px * 4 + 2] = clamp_u8(y_val + ((116130 * cb + 32768) >> 16));
                                    row[px * 4 + 3] = 255;
                                }
                            }
                        }
                    } else if (is_420) {
                        const auto& cbblk = comp_blocks[1][0];
                        const auto& crblk = comp_blocks[2][0];
                        for (int py = 0; py < y_lim; ++py) {
                            const int iy = my * 16 + py;
                            std::uint8_t* row = bmp.pixels.data() +
                                (static_cast<std::size_t>(iy) * static_cast<std::size_t>(width) + static_cast<std::size_t>(mx * 16)) * 4;
                            const int by_off = (py >> 3) * 2;
                            const int ly8 = (py & 7) * 8;
                            const int cy8 = (py >> 1) * 8;
                            if (x_lim == 16) [[likely]] {
                                alignas(16) std::uint8_t cb16[16], cr16[16];
#if defined(__aarch64__) || defined(__ARM_NEON)
                                const uint8x8_t cb8 = vld1_u8(cbblk.data() + cy8);
                                const uint8x8_t cr8 = vld1_u8(crblk.data() + cy8);
                                vst1_u8(cb16,     vzip1_u8(cb8, cb8));
                                vst1_u8(cb16 + 8, vzip2_u8(cb8, cb8));
                                vst1_u8(cr16,     vzip1_u8(cr8, cr8));
                                vst1_u8(cr16 + 8, vzip2_u8(cr8, cr8));
#elif (defined(__x86_64__) || defined(_M_X64)) && defined(__SSSE3__)
                                const __m128i cb8 = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(cbblk.data() + cy8));
                                const __m128i cr8 = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(crblk.data() + cy8));
                                _mm_store_si128(reinterpret_cast<__m128i*>(cb16), _mm_unpacklo_epi8(cb8, cb8));
                                _mm_store_si128(reinterpret_cast<__m128i*>(cr16), _mm_unpacklo_epi8(cr8, cr8));
#else
                                for (int c = 0; c < 8; ++c) {
                                    cb16[c * 2] = cb16[c * 2 + 1] = cbblk[static_cast<std::size_t>(cy8 + c)];
                                    cr16[c * 2] = cr16[c * 2 + 1] = crblk[static_cast<std::size_t>(cy8 + c)];
                                }
#endif
                                alignas(16) std::uint8_t y16[16];
                                std::memcpy(y16, comp_blocks[0][static_cast<std::size_t>(by_off)].data() + ly8, 8);
                                std::memcpy(y16 + 8, comp_blocks[0][static_cast<std::size_t>(by_off + 1)].data() + ly8, 8);
#if (defined(__x86_64__) || defined(_M_X64)) && defined(__SSSE3__)
                                ycbcr16_u8_to_rgba_row16(y16, cb16, cr16, row);
#else
                                ycbcr8_to_rgba_row(y16, cb16, cr16, row);
                                ycbcr8_to_rgba_row(y16 + 8, cb16 + 8, cr16 + 8, row + 32);
#endif
                            } else {
                                for (int px = 0; px < x_lim; ++px) {
                                    const int y_val = comp_blocks[0][static_cast<std::size_t>(by_off + (px >> 3))][static_cast<std::size_t>(ly8 + (px & 7))];
                                    const std::size_t cidx = static_cast<std::size_t>(cy8 + (px >> 1));
                                    const int cb = static_cast<int>(cbblk[cidx]) - 128;
                                    const int cr = static_cast<int>(crblk[cidx]) - 128;
                                    row[px * 4 + 0] = clamp_u8(y_val + ((91881 * cr + 32768) >> 16));
                                    row[px * 4 + 1] = clamp_u8(y_val + ((-22554 * cb - 46802 * cr + 32768) >> 16));
                                    row[px * 4 + 2] = clamp_u8(y_val + ((116130 * cb + 32768) >> 16));
                                    row[px * 4 + 3] = 255;
                                }
                            }
                        }
                    } else {
                        for (int py = 0; py < y_lim; ++py) {
                            const int iy = my * mcu_h + py;
                            for (int px = 0; px < x_lim; ++px) {
                                const int ix = mx * mcu_w + px;
                                auto sample_comp = [&](std::size_t ci) noexcept -> int {
                                    const auto& c = comps[ci];
                                    int cx = (px * c.h) / max_h;
                                    int cy = (py * c.v) / max_v;
                                    int bx = cx / 8, by = cy / 8;
                                    return comp_blocks[ci][static_cast<std::size_t>(by * c.h + bx)][static_cast<std::size_t>((cy % 8) * 8 + (cx % 8))];
                                };
                                std::uint8_t r = 0, g = 0, b = 0;
                                if (ncomps == 1) {
                                    r = g = b = static_cast<std::uint8_t>(sample_comp(0));
                                } else {
                                    const int y_val = sample_comp(0);
                                    const int cb = sample_comp(1) - 128;
                                    const int cr = sample_comp(2) - 128;
                                    r = clamp_u8(y_val + ((91881 * cr + 32768) >> 16));
                                    g = clamp_u8(y_val + ((-22554 * cb - 46802 * cr + 32768) >> 16));
                                    b = clamp_u8(y_val + ((116130 * cb + 32768) >> 16));
                                }
                                std::size_t off = (static_cast<std::size_t>(iy) * static_cast<std::size_t>(width) + static_cast<std::size_t>(ix)) * 4;
                                bmp.pixels[off + 0] = r;
                                bmp.pixels[off + 1] = g;
                                bmp.pixels[off + 2] = b;
                                bmp.pixels[off + 3] = 255;
                            }
                        }
                    }
                }
#if defined(__aarch64__) || defined(__ARM_NEON) || ((defined(__x86_64__) || defined(_M_X64)) && defined(__SSSE3__))
                if (pending_fused_pair) {
                    std::uint8_t* row = bmp.pixels.data() +
                        (static_cast<std::size_t>(my * 8) * static_cast<std::size_t>(width) +
                         static_cast<std::size_t>(pending_fused_mx * 8)) * 4;
                    const std::size_t row_bytes = static_cast<std::size_t>(width) * 4;
                    for (int py = 0; py < pending_fused_y_lim; ++py, row += row_bytes) {
#if defined(__aarch64__) || defined(__ARM_NEON)
                        ycbcr16_to_rgba_row_neon(
                            pending_fused_rows[0][py], pending_fused_rows[1][py], pending_fused_rows[2][py], row);
#else
                        ycbcr16_to_rgba_row_sse(
                            pending_fused_rows[0][py], pending_fused_rows[1][py], pending_fused_rows[2][py], row);
#endif
                    }
                    pending_fused_pair = false;
                }
#endif
            }
#if defined(__aarch64__) || defined(__ARM_NEON) || ((defined(__x86_64__) || defined(_M_X64)) && defined(__SSSE3__))
            if (pending_fused_pair) {
                const int my = mcus_y - 1;
                std::uint8_t* row = bmp.pixels.data() +
                    (static_cast<std::size_t>(my * 8) * static_cast<std::size_t>(width) +
                     static_cast<std::size_t>(pending_fused_mx * 8)) * 4;
                const std::size_t row_bytes = static_cast<std::size_t>(width) * 4;
                for (int py = 0; py < pending_fused_y_lim; ++py, row += row_bytes) {
#if defined(__aarch64__) || defined(__ARM_NEON)
                    ycbcr16_to_rgba_row_neon(
                        pending_fused_rows[0][py], pending_fused_rows[1][py], pending_fused_rows[2][py], row);
#else
                    ycbcr16_to_rgba_row_sse(
                        pending_fused_rows[0][py], pending_fused_rows[1][py], pending_fused_rows[2][py], row);
#endif
                }
                pending_fused_pair = false;
            }
#endif
            JPEG_RESET_REWIND();
            pos = static_cast<std::size_t>(bptr - bdata);
            #undef JPEG_REFILL
            #undef JPEG_RESET_REWIND
            decoded_pixels = true;
        }
    }
    return std::nullopt;
}

std::vector<std::uint8_t> encode_jpeg_q90(const RgbaBitmap& bmp) {
    auto build_enc = [](std::span<const std::uint8_t, 16> bits, std::span<const std::uint8_t> vals) {
        JpegEncHuff eh{};
        std::uint16_t c = 0;
        std::size_t idx = 0;
        for (int l = 1; l <= 16; ++l) {
            for (int k = 0; k < bits[static_cast<std::size_t>(l - 1)]; ++k) {
                std::uint8_t s = vals[idx++];
                eh.sym[s].code = c++;
                eh.sym[s].len = static_cast<std::uint8_t>(l);
            }
            c <<= 1;
        }
        return eh;
    };
    static const JpegEncHuff eh_dc_lum = build_enc(kAnnexKBitsDcLum, kAnnexKValDcLum);
    static const JpegEncHuff eh_dc_chr = build_enc(kAnnexKBitsDcChr, kAnnexKValDcChr);
    static const JpegEncHuff eh_ac = build_enc(kAnnexKBitsAcLum, kAnnexKValAcLum);

    struct JpegQ90HeaderTemplate {
        std::array<std::uint8_t, 619> bytes{};
        std::size_t height_off = 0;
        std::size_t width_off = 0;
    };
    static constexpr JpegQ90HeaderTemplate kJpegHeader = []() consteval {
        JpegQ90HeaderTemplate h{};
        std::size_t p = 0;
        auto pb = [&](std::uint8_t v) { h.bytes[p++] = v; };
        auto pu16 = [&](std::uint16_t v) { h.bytes[p++] = static_cast<std::uint8_t>(v >> 8); h.bytes[p++] = static_cast<std::uint8_t>(v & 0xFFu); };
        // SOI + APP0 JFIF (20 B)
        constexpr std::uint8_t soi_jfif[20] = {
            0xFF, 0xD8,
            0xFF, 0xE0, 0x00, 0x10, 'J', 'F', 'I', 'F', 0x00, 0x01, 0x01, 0x00, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00
        };
        for (std::uint8_t b : soi_jfif) pb(b);
        // DQT (134 B)
        pb(0xFF); pb(0xDB); pu16(2 + 65 * 2);
        pb(0x00);
        for (int zz : ZigZag) pb(static_cast<std::uint8_t>(kQ90Lum.q_raw[static_cast<std::size_t>(zz)]));
        pb(0x01);
        for (int zz : ZigZag) pb(static_cast<std::uint8_t>(kQ90Chr.q_raw[static_cast<std::size_t>(zz)]));
        // SOF0 4:4:4 YCbCr (19 B)
        pb(0xFF); pb(0xC0); pu16(17);
        pb(8);
        h.height_off = p; pu16(0);
        h.width_off = p; pu16(0);
        pb(3);
        pb(1); pb(0x11); pb(0);
        pb(2); pb(0x11); pb(1);
        pb(3); pb(0x11); pb(1);
        // DHT (33 + 33 + 183 + 183 = 432 B)
        auto emit_dht = [&](std::uint8_t tc_th, const auto& bits, const auto& vals) {
            pb(0xFF); pb(0xC4);
            pu16(static_cast<std::uint16_t>(3 + 16 + std::size(vals)));
            pb(tc_th);
            for (std::uint8_t b : bits) pb(b);
            for (std::uint8_t v : vals) pb(v);
        };
        emit_dht(0x00, kAnnexKBitsDcLum, kAnnexKValDcLum);
        emit_dht(0x01, kAnnexKBitsDcChr, kAnnexKValDcChr);
        emit_dht(0x10, kAnnexKBitsAcLum, kAnnexKValAcLum);
        emit_dht(0x11, kAnnexKBitsAcLum, kAnnexKValAcLum);
        // SOS (14 B)
        pb(0xFF); pb(0xDA); pu16(12);
        pb(3);
        pb(1); pb(0x00);
        pb(2); pb(0x11);
        pb(3); pb(0x11);
        pb(0); pb(63); pb(0);
        if (p != h.bytes.size()) throw "header size mismatch";
        return h;
    }();

    std::vector<std::uint8_t> out;
    out.reserve(static_cast<std::size_t>(bmp.width) * static_cast<std::size_t>(bmp.height) + 1024);
    out.insert(out.end(), kJpegHeader.bytes.begin(), kJpegHeader.bytes.end());
    write_u16_be(out.data() + kJpegHeader.height_off, static_cast<std::uint16_t>(bmp.height));
    write_u16_be(out.data() + kJpegHeader.width_off, static_cast<std::uint16_t>(bmp.width));

    // Thread-local 16 KiB staging chunk: zero stack probe (___chkstk_darwin), single flush for typical images
    alignas(64) static thread_local std::uint8_t chunk[16384];
    std::uint8_t* op = chunk;
    std::uint8_t* const op_limit = chunk + sizeof(chunk) - 2816;
    auto flush_chunk = [&]() {
        if (op != chunk) {
            out.insert(out.end(), chunk, op);
            op = chunk;
        }
    };

    std::uint64_t bit_buf = 0;
    int bit_cnt = 0;

    const std::size_t row_stride = static_cast<std::size_t>(bmp.width) * 4;
    const std::uint8_t* const px_base = bmp.pixels.data();
    int dc_y = 0, dc_cb = 0, dc_cr = 0;
    for (int by = 0; by < bmp.height; by += 8) {
        const bool full_y = (by + 8 <= bmp.height);
        int bx = 0;
#if defined(__aarch64__) || defined(__ARM_NEON)
        const uint8x8_t c77 = vdup_n_u8(77), c150 = vdup_n_u8(150), c29 = vdup_n_u8(29);
        const uint8x8_t c43 = vdup_n_u8(43), c85  = vdup_n_u8(85);
        const uint8x8_t c107 = vdup_n_u8(107), c21 = vdup_n_u8(21);
        const uint8x16_t c77q = vdupq_n_u8(77), c150q = vdupq_n_u8(150), c29q = vdupq_n_u8(29);
        const uint8x16_t c43q = vdupq_n_u8(43), c85q  = vdupq_n_u8(85);
        const uint8x16_t c107q = vdupq_n_u8(107), c21q = vdupq_n_u8(21);
        const uint16x8_t u128 = vdupq_n_u16(128);
        const int16x8_t s128 = vdupq_n_s16(128);
        const int16x8_t s127 = vdupq_n_s16(127);
        // 2-MCU (16x8) vld4q_u8 horizontal strip: halves ld4 instructions (100% bit-exact!)
        if (full_y) [[likely]] {
            for (; bx + 16 <= bmp.width; bx += 16) {
                if (op >= op_limit) [[unlikely]] flush_chunk();
                int16x8_t yr0[8], cbr0[8], crr0[8], yr1[8], cbr1[8], crr1[8];
                const std::uint8_t* row_p = px_base + static_cast<std::size_t>(by) * row_stride + static_cast<std::size_t>(bx) * 4;
                for (int y = 0; y < 8; ++y, row_p += row_stride) {
                    const uint8x16x4_t px = vld4q_u8(row_p);
                    const uint8x8_t rlo = vget_low_u8(px.val[0]), glo = vget_low_u8(px.val[1]), blo = vget_low_u8(px.val[2]);
                    const uint16x8_t ysum0 = vmlal_u8(vmlal_u8(vmlal_u8(u128, rlo, c77), glo, c150), blo, c29);
                    yr0[y] = vsubq_s16(vreinterpretq_s16_u16(vshrq_n_u16(ysum0, 8)), s128);
                    const int16x8_t b128_0 = vreinterpretq_s16_u16(vshll_n_u8(blo, 7));
                    const int16x8_t rg_cb0 = vreinterpretq_s16_u16(vmlal_u8(vmull_u8(rlo, c43), glo, c85));
                    cbr0[y] = vshrq_n_s16(vaddq_s16(vsubq_s16(b128_0, rg_cb0), s127), 8);
                    const int16x8_t r128_0 = vreinterpretq_s16_u16(vshll_n_u8(rlo, 7));
                    const int16x8_t gb_cr0 = vreinterpretq_s16_u16(vmlal_u8(vmull_u8(glo, c107), blo, c21));
                    crr0[y] = vshrq_n_s16(vaddq_s16(vsubq_s16(r128_0, gb_cr0), s127), 8);

                    const uint16x8_t ysum1 = vmlal_high_u8(vmlal_high_u8(vmlal_high_u8(u128, px.val[0], c77q), px.val[1], c150q), px.val[2], c29q);
                    yr1[y] = vsubq_s16(vreinterpretq_s16_u16(vshrq_n_u16(ysum1, 8)), s128);
                    const int16x8_t b128_1 = vreinterpretq_s16_u16(vshll_high_n_u8(px.val[2], 7));
                    const int16x8_t rg_cb1 = vreinterpretq_s16_u16(vmlal_high_u8(vmull_high_u8(px.val[0], c43q), px.val[1], c85q));
                    cbr1[y] = vshrq_n_s16(vaddq_s16(vsubq_s16(b128_1, rg_cb1), s127), 8);
                    const int16x8_t r128_1 = vreinterpretq_s16_u16(vshll_high_n_u8(px.val[0], 7));
                    const int16x8_t gb_cr1 = vreinterpretq_s16_u16(vmlal_high_u8(vmull_high_u8(px.val[1], c107q), px.val[2], c21q));
                    crr1[y] = vshrq_n_s16(vaddq_s16(vsubq_s16(r128_1, gb_cr1), s127), 8);
                }
                alignas(16) std::int16_t zz[64];
                const int16x8_t* const blk_rows[6] = {yr0, cbr0, crr0, yr1, cbr1, crr1};
                const decltype(kQ90Lum)* const blk_qt[6] = {&kQ90Lum, &kQ90Chr, &kQ90Chr, &kQ90Lum, &kQ90Chr, &kQ90Chr};
                int* const blk_dc[6] = {&dc_y, &dc_cb, &dc_cr, &dc_y, &dc_cb, &dc_cr};
                const JpegEncHuff* const blk_dch[6] = {&eh_dc_lum, &eh_dc_chr, &eh_dc_chr, &eh_dc_lum, &eh_dc_chr, &eh_dc_chr};
                for (int bi = 0; bi < 6; ++bi) {
                    const int16x8_t* const r = blk_rows[bi];
                    const std::uint64_t nz = fdct_quant_8x8_neon(r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7], *blk_qt[bi], zz);
                    jpeg_encode_block(bit_buf, bit_cnt, op, zz, nz, *blk_dc[bi], *blk_dch[bi], eh_ac);
                }
            }
        }
#elif defined(__x86_64__) && defined(__SSSE3__)
        if (full_y && fsus::detail::has_avx2()) {
            for (; bx + 16 <= bmp.width; bx += 16) {
                alignas(32) std::int16_t zz[6][64];
                std::uint64_t nz[6];
                encode_pair(px_base + by * row_stride + bx * 4, row_stride, zz, nz);
                for (int j : {0, 3}) {
                    if (op >= op_limit) [[unlikely]] flush_chunk();
                    jpeg_encode_block(bit_buf, bit_cnt, op, zz[j], nz[j], dc_y, eh_dc_lum, eh_ac);
                    jpeg_encode_block(bit_buf, bit_cnt, op, zz[j + 1], nz[j + 1], dc_cb, eh_dc_chr, eh_ac);
                    jpeg_encode_block(bit_buf, bit_cnt, op, zz[j + 2], nz[j + 2], dc_cr, eh_dc_chr, eh_ac);
                }
            }
        }
#endif
        for (; bx < bmp.width; bx += 8) {
            if (op >= op_limit) [[unlikely]] flush_chunk();
            alignas(16) std::int16_t zz_y[64], zz_cb[64], zz_cr[64];
            const bool full_blk = full_y && (bx + 8 <= bmp.width);
#if defined(__aarch64__) || defined(__ARM_NEON)
            int16x8_t yr[8], cbr[8], crr[8];
            if (full_blk) [[likely]] {
                const std::uint8_t* row_p = px_base + static_cast<std::size_t>(by) * row_stride + static_cast<std::size_t>(bx) * 4;
                for (int y = 0; y < 8; ++y, row_p += row_stride) {
                    const uint8x8x4_t px = vld4_u8(row_p);
                    const uint16x8_t ysum = vmlal_u8(vmlal_u8(vmlal_u8(u128, px.val[0], c77), px.val[1], c150), px.val[2], c29);
                    yr[y] = vsubq_s16(vreinterpretq_s16_u16(vshrq_n_u16(ysum, 8)), s128);
                    const int16x8_t b128 = vreinterpretq_s16_u16(vshll_n_u8(px.val[2], 7));
                    const int16x8_t rg_cb = vreinterpretq_s16_u16(vmlal_u8(vmull_u8(px.val[0], c43), px.val[1], c85));
                    cbr[y] = vshrq_n_s16(vaddq_s16(vsubq_s16(b128, rg_cb), s127), 8);
                    const int16x8_t r128 = vreinterpretq_s16_u16(vshll_n_u8(px.val[0], 7));
                    const int16x8_t gb_cr = vreinterpretq_s16_u16(vmlal_u8(vmull_u8(px.val[1], c107), px.val[2], c21));
                    crr[y] = vshrq_n_s16(vaddq_s16(vsubq_s16(r128, gb_cr), s127), 8);
                }
            } else {
                alignas(16) std::int16_t by_s[64], bcb_s[64], bcr_s[64];
                for (int y = 0; y < 8; ++y) {
                    const int sy = std::min(by + y, bmp.height - 1);
                    const std::uint8_t* row_p = px_base + static_cast<std::size_t>(sy) * row_stride;
                    for (int x = 0; x < 8; ++x) {
                        const int sx = std::min(bx + x, bmp.width - 1);
                        const std::uint8_t* p = row_p + static_cast<std::size_t>(sx) * 4;
                        const int r = p[0], g = p[1], b = p[2];
                        const std::size_t i = static_cast<std::size_t>(y * 8 + x);
                        by_s[i]  = static_cast<std::int16_t>(((77 * r + 150 * g + 29 * b + 128) >> 8) - 128);
                        bcb_s[i] = static_cast<std::int16_t>((128 * b - 43 * r - 85 * g + 127) >> 8);
                        bcr_s[i] = static_cast<std::int16_t>((128 * r - 107 * g - 21 * b + 127) >> 8);
                    }
                    yr[y] = vld1q_s16(by_s + y * 8);
                    cbr[y] = vld1q_s16(bcb_s + y * 8);
                    crr[y] = vld1q_s16(bcr_s + y * 8);
                }
            }
            const std::uint64_t nz_y  = fdct_quant_8x8_neon(yr[0],  yr[1],  yr[2],  yr[3],  yr[4],  yr[5],  yr[6],  yr[7],  kQ90Lum, zz_y);
            const std::uint64_t nz_cb = fdct_quant_8x8_neon(cbr[0], cbr[1], cbr[2], cbr[3], cbr[4], cbr[5], cbr[6], cbr[7], kQ90Chr, zz_cb);
            const std::uint64_t nz_cr = fdct_quant_8x8_neon(crr[0], crr[1], crr[2], crr[3], crr[4], crr[5], crr[6], crr[7], kQ90Chr, zz_cr);
#elif (defined(__x86_64__) || defined(_M_X64)) && defined(__SSSE3__)
            __m128i yr[8], cbr[8], crr[8];
            if (full_blk) [[likely]] {
                const __m128i shuf_r = _mm_setr_epi8(0, 4, 8, 12, -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1);
                const __m128i shuf_g = _mm_setr_epi8(1, 5, 9, 13, -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1);
                const __m128i shuf_b = _mm_setr_epi8(2, 6, 10, 14, -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1);
                const __m128i zero = _mm_setzero_si128();
                const __m128i w77 = _mm_set1_epi16(77), w150 = _mm_set1_epi16(150), w29 = _mm_set1_epi16(29);
                const __m128i w43 = _mm_set1_epi16(43), w85 = _mm_set1_epi16(85);
                const __m128i w107 = _mm_set1_epi16(107), w21 = _mm_set1_epi16(21);
                const __m128i c128 = _mm_set1_epi16(128), c127 = _mm_set1_epi16(127);
                const std::uint8_t* row_p = px_base + static_cast<std::size_t>(by) * row_stride + static_cast<std::size_t>(bx) * 4;
                for (int y = 0; y < 8; ++y, row_p += row_stride) {
                    const __m128i p0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(row_p));
                    const __m128i p1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(row_p + 16));
                    const __m128i r16 = _mm_unpacklo_epi8(_mm_unpacklo_epi32(_mm_shuffle_epi8(p0, shuf_r), _mm_shuffle_epi8(p1, shuf_r)), zero);
                    const __m128i g16 = _mm_unpacklo_epi8(_mm_unpacklo_epi32(_mm_shuffle_epi8(p0, shuf_g), _mm_shuffle_epi8(p1, shuf_g)), zero);
                    const __m128i b16 = _mm_unpacklo_epi8(_mm_unpacklo_epi32(_mm_shuffle_epi8(p0, shuf_b), _mm_shuffle_epi8(p1, shuf_b)), zero);
                    const __m128i ysum = _mm_add_epi16(_mm_add_epi16(_mm_mullo_epi16(r16, w77), _mm_mullo_epi16(g16, w150)),
                                                       _mm_add_epi16(_mm_mullo_epi16(b16, w29), c128));
                    yr[y] = _mm_sub_epi16(_mm_srli_epi16(ysum, 8), c128);
                    const __m128i cbs = _mm_sub_epi16(_mm_slli_epi16(b16, 7),
                                                      _mm_add_epi16(_mm_mullo_epi16(r16, w43), _mm_mullo_epi16(g16, w85)));
                    cbr[y] = _mm_srai_epi16(_mm_add_epi16(cbs, c127), 8);
                    const __m128i crs = _mm_sub_epi16(_mm_slli_epi16(r16, 7),
                                                      _mm_add_epi16(_mm_mullo_epi16(g16, w107), _mm_mullo_epi16(b16, w21)));
                    crr[y] = _mm_srai_epi16(_mm_add_epi16(crs, c127), 8);
                }
            } else {
                alignas(16) std::int16_t by_s[64], bcb_s[64], bcr_s[64];
                for (int y = 0; y < 8; ++y) {
                    const int sy = std::min(by + y, bmp.height - 1);
                    const std::uint8_t* row_p = px_base + static_cast<std::size_t>(sy) * row_stride;
                    for (int x = 0; x < 8; ++x) {
                        const int sx = std::min(bx + x, bmp.width - 1);
                        const std::uint8_t* p = row_p + static_cast<std::size_t>(sx) * 4;
                        const int r = p[0], g = p[1], b = p[2];
                        const std::size_t i = static_cast<std::size_t>(y * 8 + x);
                        by_s[i]  = static_cast<std::int16_t>(((77 * r + 150 * g + 29 * b + 128) >> 8) - 128);
                        bcb_s[i] = static_cast<std::int16_t>((128 * b - 43 * r - 85 * g + 127) >> 8);
                        bcr_s[i] = static_cast<std::int16_t>((128 * r - 107 * g - 21 * b + 127) >> 8);
                    }
                    yr[y]  = _mm_load_si128(reinterpret_cast<const __m128i*>(by_s + y * 8));
                    cbr[y] = _mm_load_si128(reinterpret_cast<const __m128i*>(bcb_s + y * 8));
                    crr[y] = _mm_load_si128(reinterpret_cast<const __m128i*>(bcr_s + y * 8));
                }
            }
            const std::uint64_t nz_y  = fdct_quant_8x8_sse(yr[0],  yr[1],  yr[2],  yr[3],  yr[4],  yr[5],  yr[6],  yr[7],  kQ90Lum, zz_y);
            const std::uint64_t nz_cb = fdct_quant_8x8_sse(cbr[0], cbr[1], cbr[2], cbr[3], cbr[4], cbr[5], cbr[6], cbr[7], kQ90Chr, zz_cb);
            const std::uint64_t nz_cr = fdct_quant_8x8_sse(crr[0], crr[1], crr[2], crr[3], crr[4], crr[5], crr[6], crr[7], kQ90Chr, zz_cr);
#else
            (void)full_blk;
            std::array<int, 64> blk_y{}, blk_cb{}, blk_cr{};
            for (int y = 0; y < 8; ++y) {
                const int sy = std::min(by + y, bmp.height - 1);
                const std::uint8_t* row_p = px_base + static_cast<std::size_t>(sy) * row_stride;
                for (int x = 0; x < 8; ++x) {
                    const int sx = std::min(bx + x, bmp.width - 1);
                    const std::uint8_t* p = row_p + static_cast<std::size_t>(sx) * 4;
                    const int r = p[0], g = p[1], b = p[2];
                    const std::size_t i = static_cast<std::size_t>(y * 8 + x);
                    blk_y[i]  = ((19595 * r + 38470 * g +  7471 * b + 32768) >> 16) - 128;
                    blk_cb[i] = ((-11059 * r - 21709 * g + 32768 * b + 32768) >> 16);
                    blk_cr[i] = (( 32768 * r - 27439 * g -  5329 * b + 32768) >> 16);
                }
            }
            const std::uint64_t nz_y  = fdct_quant_8x8_scalar(blk_y, kQ90Lum, zz_y);
            const std::uint64_t nz_cb = fdct_quant_8x8_scalar(blk_cb, kQ90Chr, zz_cb);
            const std::uint64_t nz_cr = fdct_quant_8x8_scalar(blk_cr, kQ90Chr, zz_cr);
#endif
            jpeg_encode_block(bit_buf, bit_cnt, op, zz_y, nz_y, dc_y, eh_dc_lum, eh_ac);
            jpeg_encode_block(bit_buf, bit_cnt, op, zz_cb, nz_cb, dc_cb, eh_dc_chr, eh_ac);
            jpeg_encode_block(bit_buf, bit_cnt, op, zz_cr, nz_cr, dc_cr, eh_dc_chr, eh_ac);
        }
    }

    // Drain remaining bytes in bit_buf (0..31 bits)
    if (op >= op_limit) flush_chunk();
    while (bit_cnt >= 8) {
        bit_cnt -= 8;
        const std::uint8_t b = static_cast<std::uint8_t>((bit_buf >> bit_cnt) & 0xFFu);
        *op++ = b;
        if (b == 0xFFu) *op++ = 0x00u;
    }
    if (bit_cnt > 0) {
        const std::uint8_t pad = static_cast<std::uint8_t>((1u << (8 - bit_cnt)) - 1u);
        const std::uint8_t b = static_cast<std::uint8_t>(((bit_buf << (8 - bit_cnt)) | pad) & 0xFFu);
        *op++ = b;
        if (b == 0xFFu) *op++ = 0x00u;
    }
    *op++ = 0xFF;
    *op++ = 0xD9;
    flush_chunk();
    return out;
}

// ============================================================================
// Pure C++23 Static WebP (VP8L Lossless Decoder & Encoder)
// ============================================================================
namespace {

consteval std::array<std::uint8_t, 256> build_bitrev8_lut() noexcept {
    std::array<std::uint8_t, 256> t{};
    for (std::size_t i = 0; i < 256; ++i) {
        std::uint8_t v = static_cast<std::uint8_t>(i);
        v = static_cast<std::uint8_t>(((v & 0xF0u) >> 4) | ((v & 0x0Fu) << 4));
        v = static_cast<std::uint8_t>(((v & 0xCCu) >> 2) | ((v & 0x33u) << 2));
        v = static_cast<std::uint8_t>(((v & 0xAAu) >> 1) | ((v & 0x55u) << 1));
        t[i] = v;
    }
    return t;
}

alignas(64) constexpr auto kBitRev8 = build_bitrev8_lut();

class Vp8lBitWriter {
public:
    void reserve(std::size_t bytes) { out_.reserve(bytes); }
    void put(std::uint32_t v, int n) {
        buf_ |= (static_cast<std::uint64_t>(v) << cnt_);
        cnt_ += n;
        while (cnt_ >= 8) {
            out_.push_back(static_cast<std::uint8_t>(buf_ & 0xFFu));
            buf_ >>= 8;
            cnt_ -= 8;
        }
    }
    [[nodiscard]] std::span<const std::uint8_t> bytes() const noexcept { return out_; }
    [[nodiscard]] std::uint64_t tail_bits() const noexcept { return buf_; }
    [[nodiscard]] int tail_cnt() const noexcept { return cnt_; }
private:
    std::vector<std::uint8_t> out_;
    std::uint64_t buf_ = 0;
    int cnt_ = 0;
};

class Vp8lBitReader {
public:
    explicit Vp8lBitReader(std::span<const std::uint8_t> s) noexcept
        : data_(s.data()), size_(s.size()) {}

    inline void refill() noexcept {
        if (cnt_ <= 56 && pos_ + 8 <= size_) [[likely]] {
            std::uint64_t w = 0;
            std::memcpy(&w, data_ + pos_, 8);
            const int free_bytes = (64 - cnt_) >> 3;
            buf_ |= (w << cnt_);
            pos_ += static_cast<std::size_t>(free_bytes);
            cnt_ += free_bytes << 3;
            return;
        }
        while (cnt_ <= 56 && pos_ < size_) {
            buf_ |= (static_cast<std::uint64_t>(data_[pos_++]) << cnt_);
            cnt_ += 8;
        }
    }

    [[nodiscard]] inline std::uint64_t peek() const noexcept { return buf_; }
    [[nodiscard]] inline int bits_avail() const noexcept { return cnt_; }
    [[nodiscard]] inline std::size_t bytes_left() const noexcept { return size_ - pos_; }
    [[nodiscard]] inline const std::uint8_t* raw_ptr() const noexcept { return data_ + pos_; }
    inline void sync_state(std::uint64_t buf, int cnt, const std::uint8_t* p) noexcept {
        buf_ = buf;
        cnt_ = cnt;
        pos_ = static_cast<std::size_t>(p - data_);
    }
    inline void consume(int n) noexcept {
        buf_ >>= n;
        cnt_ -= n;
    }

    std::optional<std::uint32_t> get(int n) noexcept {
        if (n == 0) return 0u;
        if (cnt_ < n) refill();
        if (cnt_ < n) return std::nullopt;
        const std::uint32_t v = static_cast<std::uint32_t>(buf_ & ((1ULL << n) - 1ULL));
        buf_ >>= n;
        cnt_ -= n;
        return v;
    }
private:
    const std::uint8_t* data_ = nullptr;
    std::size_t size_ = 0;
    std::size_t pos_ = 0;
    std::uint64_t buf_ = 0;
    int cnt_ = 0;
};

struct Vp8lPrefixCode {
    static constexpr int kFastBits = 10;
    static constexpr std::size_t kFastSize = 1uz << kFastBits;
    static constexpr std::uint32_t kFastMask = static_cast<std::uint32_t>(kFastSize - 1uz);

    bool single_symbol = false;
    std::uint16_t single_val = 0;
    std::array<int, 16> counts{};
    std::vector<std::uint16_t> symbols;
    // Packed entry: (len << 16) | sym; len == 0 means slow path (len > kFastBits or invalid).
    std::array<std::uint32_t, kFastSize> fast_lut{};

    bool build(std::span<const std::uint8_t> code_lengths) {
        counts.fill(0);
        fast_lut.fill(0);
        int non_zero = 0;
        std::uint16_t last_sym = 0;
        for (std::size_t i = 0; i < code_lengths.size(); ++i) {
            std::uint8_t l = code_lengths[i];
            if (l > 15) return false;
            if (l > 0) {
                counts[l]++;
                ++non_zero;
                last_sym = static_cast<std::uint16_t>(i);
            }
        }
        if (non_zero == 0) return false;
        if (non_zero == 1) {
            single_symbol = true;
            single_val = last_sym;
            return true;
        }
        single_symbol = false;
        std::array<int, 16> offs{};
        int sum = 0;
        for (int b = 1; b <= 15; ++b) {
            offs[static_cast<std::size_t>(b)] = sum;
            sum += counts[static_cast<std::size_t>(b)];
        }
        symbols.assign(static_cast<std::size_t>(sum), 0);
        for (std::size_t sym = 0; sym < code_lengths.size(); ++sym) {
            std::uint8_t l = code_lengths[sym];
            if (l > 0) symbols[static_cast<std::size_t>(offs[l]++)] = static_cast<std::uint16_t>(sym);
        }

        // Populate 10-bit LSB-first fast decode LUT (99%+ single-load symbol decode!)
        int code = 0;
        int idx = 0;
        for (int len = 1; len <= 15; ++len) {
            const int c = counts[static_cast<std::size_t>(len)];
            if (len <= kFastBits) {
                const std::uint32_t step = 1u << len;
                for (int k = 0; k < c; ++k) {
                    const std::uint32_t sym = symbols[static_cast<std::size_t>(idx + k)];
                    // Reverse the `len` MSB-first bits of `code` into LSB-first stream order
                    std::uint32_t rev = 0;
                    const std::uint32_t cv = static_cast<std::uint32_t>(code);
                    for (int b = 0; b < len; ++b) {
                        rev = (rev << 1) | ((cv >> b) & 1u);
                    }
                    const std::uint32_t entry = (static_cast<std::uint32_t>(len) << 16) | sym;
                    for (std::uint32_t fill = rev; fill < kFastSize; fill += step) {
                        fast_lut[fill] = entry;
                    }
                    ++code;
                }
            } else {
                code += c;
            }
            idx += c;
            code <<= 1;
        }
        return true;
    }

    inline std::optional<std::uint16_t> read_sym(Vp8lBitReader& br) const noexcept {
        if (single_symbol) return single_val;
        if (br.bits_avail() < 15) br.refill();
        const std::uint32_t entry = fast_lut[br.peek() & kFastMask];
        const int flen = static_cast<int>(entry >> 16);
        if (flen > 0 && br.bits_avail() >= flen) [[likely]] {
            br.consume(flen);
            return static_cast<std::uint16_t>(entry & 0xFFFFu);
        }
        int code = 0, first = 0, index = 0;
        for (int len = 1; len <= 15; ++len) {
            auto b = br.get(1);
            if (!b) return std::nullopt;
            code |= static_cast<int>(*b);
            int c = counts[static_cast<std::size_t>(len)];
            if (code - c < first) {
                return symbols[static_cast<std::size_t>(index + (code - first))];
            }
            index += c;
            first = (first + c) << 1;
            code <<= 1;
        }
        return std::nullopt;
    }
};

std::optional<Vp8lPrefixCode> read_vp8l_prefix_code(Vp8lBitReader& br, std::size_t alphabet_size) {
    auto simple = br.get(1);
    if (!simple) return std::nullopt;
    Vp8lPrefixCode out{};
    if (*simple == 1u) {
        auto num_syms_bit = br.get(1);
        auto first_is_8bits = br.get(1);
        if (!num_syms_bit || !first_is_8bits) return std::nullopt;
        auto s0 = br.get(*first_is_8bits ? 8 : 1);
        if (!s0 || *s0 >= alphabet_size) return std::nullopt;
        if (*num_syms_bit == 0u) {
            out.single_symbol = true;
            out.single_val = static_cast<std::uint16_t>(*s0);
            return out;
        }
        auto s1 = br.get(8);
        if (!s1 || *s1 >= alphabet_size || *s1 == *s0) return std::nullopt;
        std::vector<std::uint8_t> lens(alphabet_size, 0);
        lens[*s0] = 1;
        lens[*s1] = 1;
        if (!out.build(lens)) return std::nullopt;
        return out;
    }

    auto num_cl = br.get(4);
    if (!num_cl) return std::nullopt;
    std::size_t k_cl = *num_cl + 4;
    static constexpr std::array<std::size_t, 19> ClOrder = {
        17, 18, 0, 1, 2, 3, 4, 5, 16, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15
    };
    std::array<std::uint8_t, 19> cl_lens{};
    for (std::size_t i = 0; i < k_cl; ++i) {
        auto v = br.get(3);
        if (!v) return std::nullopt;
        cl_lens[ClOrder[i]] = static_cast<std::uint8_t>(*v);
    }
    Vp8lPrefixCode cl_code{};
    if (!cl_code.build(cl_lens)) return std::nullopt;

    auto use_max = br.get(1);
    if (!use_max) return std::nullopt;
    std::size_t max_symbol = alphabet_size;
    if (*use_max == 1u) {
        auto lb = br.get(3);
        if (!lb) return std::nullopt;
        int nbits = 2 + 2 * static_cast<int>(*lb);
        auto ms = br.get(nbits);
        if (!ms) return std::nullopt;
        max_symbol = std::min<std::size_t>(alphabet_size, 2 + *ms);
    }

    std::vector<std::uint8_t> lens(alphabet_size, 0);
    std::uint8_t prev_non_zero = 8;
    std::size_t i = 0;
    std::size_t symbols_read = 0;
    while (i < alphabet_size && symbols_read < max_symbol) {
        auto sym = cl_code.read_sym(br);
        if (!sym) return std::nullopt;
        ++symbols_read;
        if (*sym < 16) {
            lens[i++] = static_cast<std::uint8_t>(*sym);
            if (*sym != 0) prev_non_zero = static_cast<std::uint8_t>(*sym);
        } else if (*sym == 16) {
            auto ex = br.get(2);
            if (!ex) return std::nullopt;
            std::size_t rep = 3 + *ex;
            if (i + rep > alphabet_size) return std::nullopt;
            for (std::size_t k = 0; k < rep; ++k) lens[i++] = prev_non_zero;
        } else if (*sym == 17) {
            auto ex = br.get(3);
            if (!ex) return std::nullopt;
            std::size_t rep = 3 + *ex;
            if (i + rep > alphabet_size) return std::nullopt;
            i += rep;
        } else {
            auto ex = br.get(7);
            if (!ex) return std::nullopt;
            std::size_t rep = 11 + *ex;
            if (i + rep > alphabet_size) return std::nullopt;
            i += rep;
        }
    }
    if (!out.build(lens)) return std::nullopt;
    return out;
}

} // namespace

std::optional<RgbaBitmap> decode_static_webp(std::span<const std::uint8_t> bytes) {
    if (!matches_published_magic(bytes, MediaFormat::Webp)) return std::nullopt;
    std::size_t off = 12;
    while (off + 8 <= bytes.size()) {
        std::string_view tag(reinterpret_cast<const char*>(bytes.data() + off), 4);
        std::uint32_t clen = read_u32_le(bytes.data() + off + 4);
        auto chunk = bytes.subspan(off + 8, clen);
        off += 8 + clen + (clen & 1u);

        if (tag == "EXIF") {
            std::vector<std::uint8_t> fake_app1{'E', 'x', 'i', 'f', 0, 0};
            fake_app1.insert(fake_app1.end(), chunk.begin(), chunk.end());
            if (!check_exif_orientation_topleft(fake_app1)) return std::nullopt;
        } else if (tag == "VP8L") {
            if (chunk.size() < 5 || chunk[0] != 0x2Fu) return std::nullopt;
            Vp8lBitReader br(chunk.subspan(1));
            auto w_m1 = br.get(14);
            auto h_m1 = br.get(14);
            auto alpha_used = br.get(1);
            auto ver = br.get(3);
            if (!w_m1 || !h_m1 || !alpha_used || !ver || *ver != 0u) return std::nullopt;
            int width = static_cast<int>(*w_m1) + 1;
            int height = static_cast<int>(*h_m1) + 1;
            if (!valid_dimensions(width, height)) return std::nullopt;

            bool subtract_green = false;
            while (true) {
                auto has_xform = br.get(1);
                if (!has_xform) return std::nullopt;
                if (*has_xform == 0u) break;
                auto xtype = br.get(2);
                if (!xtype) return std::nullopt;
                if (*xtype == 2u) {
                    subtract_green = true;
                } else {
                    return std::nullopt; // Unsupported complex VP8L sub-image transform
                }
            }

            auto use_cc = br.get(1);
            if (!use_cc) return std::nullopt;
            int cc_bits = 0;
            std::vector<std::uint32_t> color_cache;
            if (*use_cc == 1u) {
                auto cb = br.get(4);
                if (!cb || *cb < 1 || *cb > 11) return std::nullopt;
                cc_bits = static_cast<int>(*cb);
                color_cache.assign(1u << cc_bits, 0u);
            }
            auto use_meta = br.get(1);
            if (!use_meta || *use_meta != 0u) return std::nullopt;

            std::size_t g_alpha_size = 256 + 24 + (cc_bits > 0 ? (1u << cc_bits) : 0u);
            auto h_g = read_vp8l_prefix_code(br, g_alpha_size);
            auto h_r = read_vp8l_prefix_code(br, 256);
            auto h_b = read_vp8l_prefix_code(br, 256);
            auto h_a = read_vp8l_prefix_code(br, 256);
            auto h_d = read_vp8l_prefix_code(br, 40);
            if (!h_g || !h_r || !h_b || !h_a || !h_d) return std::nullopt;

            auto decode_prefix_len_or_dist = [&](int sym) -> std::optional<int> {
                if (sym < 4) return sym + 1;
                int extra_bits = (sym - 2) >> 1;
                int offset = (2 + (sym & 1)) << extra_bits;
                auto ex = br.get(extra_bits);
                if (!ex) return std::nullopt;
                return offset + static_cast<int>(*ex) + 1;
            };

            const std::size_t num_px = static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
            // Single-allocation in-place decode buffer: decode packed BGRA directly into bmp.pixels, then swizzle in-place!
            RgbaBitmap bmp{width, height, std::vector<std::uint8_t>(num_px * 4)};
            std::uint8_t* const argb_bytes = bmp.pixels.data();
            auto store_px = [&](std::size_t p_idx, std::uint32_t px) noexcept {
                std::memcpy(argb_bytes + p_idx * 4, &px, 4);
            };
            auto load_px = [&](std::size_t p_idx) noexcept -> std::uint32_t {
                std::uint32_t px = 0;
                std::memcpy(&px, argb_bytes + p_idx * 4, 4);
                return px;
            };
            auto insert_cc = [&](std::uint32_t px) {
                if (cc_bits > 0) {
                    std::uint32_t key = (0x1e35a7bdu * px) >> (32 - cc_bits);
                    color_cache[key] = px;
                }
            };

            std::size_t idx = 0;
            const bool a_single = h_a->single_symbol;
            const std::uint32_t a_const_shifted = static_cast<std::uint32_t>(h_a->single_val) << 24;
            const bool r_single = h_r->single_symbol;
            const std::uint32_t r_const_shifted = static_cast<std::uint32_t>(h_r->single_val) << 16;
            const bool b_single = h_b->single_symbol;
            const std::uint32_t b_const = static_cast<std::uint32_t>(h_b->single_val);
            const std::uint32_t* const lut_g = h_g->fast_lut.data();
            const std::uint32_t* const lut_r = h_r->fast_lut.data();
            const std::uint32_t* const lut_b = h_b->fast_lut.data();
            const std::uint32_t* const lut_a = h_a->fast_lut.data();
            const std::uint32_t cc_shift = cc_bits > 0 ? static_cast<std::uint32_t>(32 - cc_bits) : 0u;

            while (idx < num_px) {
                // Register-resident unchecked fast path for literal pixels when >= 16 raw bytes remain
                // and all 4 channel symbols hit the 10-bit LUT (single 64-bit refill/pixel, zero std::optional!)
                if (!h_g->single_symbol && br.bytes_left() >= 16) {
                    const std::uint8_t* p = br.raw_ptr();
                    const std::uint8_t* const safe_end = p + (br.bytes_left() - 16);
                    std::uint64_t bbuf = br.peek();
                    int bcnt = br.bits_avail();
                    auto run_lit_loop = [&]<bool HasCC>() {
                        while (idx < num_px && p < safe_end) {
                            if (bcnt < 40) {
                                std::uint64_t w = 0;
                                std::memcpy(&w, p, 8);
                                const int fb = (64 - bcnt) >> 3;
                                bbuf |= (w << bcnt);
                                p += fb;
                                bcnt += fb << 3;
                            }
                            const std::uint32_t eg = lut_g[bbuf & Vp8lPrefixCode::kFastMask];
                            const int lg = static_cast<int>(eg >> 16);
                            const std::uint32_t gsym = eg & 0xFFFFu;
                            if (lg == 0 || gsym >= 256u) break;
                            const std::uint64_t b1 = bbuf >> lg;
                            std::uint32_t r_sh = r_const_shifted;
                            int lr = 0;
                            if (!r_single) {
                                const std::uint32_t er = lut_r[b1 & Vp8lPrefixCode::kFastMask];
                                lr = static_cast<int>(er >> 16);
                                if (lr == 0) break;
                                r_sh = (er & 0xFFFFu) << 16;
                            }
                            const std::uint64_t b2 = b1 >> lr;
                            std::uint32_t b_val = b_const;
                            int lb = 0;
                            if (!b_single) {
                                const std::uint32_t eb = lut_b[b2 & Vp8lPrefixCode::kFastMask];
                                lb = static_cast<int>(eb >> 16);
                                if (lb == 0) break;
                                b_val = eb & 0xFFFFu;
                            }
                            const std::uint64_t b3 = b2 >> lb;
                            std::uint32_t a_sh = a_const_shifted;
                            int la = 0;
                            if (!a_single) {
                                const std::uint32_t ea = lut_a[b3 & Vp8lPrefixCode::kFastMask];
                                la = static_cast<int>(ea >> 16);
                                if (la == 0) break;
                                a_sh = (ea & 0xFFFFu) << 24;
                            }
                            bbuf = b3 >> la;
                            bcnt -= (lg + lr + lb + la);
                            const std::uint32_t px = a_sh | r_sh | (gsym << 8) | b_val;
                            store_px(idx++, px);
                            if constexpr (HasCC) {
                                color_cache[(0x1e35a7bdu * px) >> cc_shift] = px;
                            }
                        }
                    };
                    if (cc_bits > 0) run_lit_loop.template operator()<true>();
                    else run_lit_loop.template operator()<false>();
                    br.sync_state(bbuf, bcnt, p);
                    if (idx >= num_px) break;
                }
                auto gsym = h_g->read_sym(br);
                if (!gsym) return std::nullopt;
                if (*gsym < 256) {
                    auto r = h_r->read_sym(br);
                    auto b = h_b->read_sym(br);
                    auto a = h_a->read_sym(br);
                    if (!r || !b || !a) return std::nullopt;
                    std::uint32_t px = (static_cast<std::uint32_t>(*a) << 24) |
                                       (static_cast<std::uint32_t>(*r) << 16) |
                                       (static_cast<std::uint32_t>(*gsym) << 8) |
                                       static_cast<std::uint32_t>(*b);
                    store_px(idx++, px);
                    insert_cc(px);
                } else if (*gsym < 280) {
                    auto len = decode_prefix_len_or_dist(*gsym - 256);
                    auto dsym = h_d->read_sym(br);
                    if (!len || !dsym) return std::nullopt;
                    auto dist_code = decode_prefix_len_or_dist(*dsym);
                    if (!dist_code) return std::nullopt;
                    // VP8L plane-to-linear distance mapping for codes > 120, plus 120 2D offsets
                    static constexpr int kDistMap[120][2] = {
                        {0,1},{1,0},{1,1},{-1,1},{0,2},{2,0},{1,2},{-1,2},{2,1},{-2,1},{2,2},{-2,2},
                        {0,3},{3,0},{1,3},{-1,3},{3,1},{-3,1},{2,3},{-2,3},{3,2},{-3,2},{0,4},{4,0},
                        {1,4},{-1,4},{4,1},{-4,1},{3,3},{-3,3},{2,4},{-2,4},{4,2},{-4,2},{0,5},{3,4},
                        {-3,4},{4,3},{-4,3},{5,0},{1,5},{-1,5},{5,1},{-5,1},{2,5},{-2,5},{5,2},{-5,2},
                        {4,4},{-4,4},{3,5},{-3,5},{5,3},{-5,3},{0,6},{6,0},{1,6},{-1,6},{6,1},{-6,1},
                        {2,6},{-2,6},{6,2},{-6,2},{4,5},{-4,5},{5,4},{-5,4},{3,6},{-3,6},{6,3},{-6,3},
                        {0,7},{7,0},{1,7},{-1,7},{5,5},{-5,5},{7,1},{-7,1},{4,6},{-4,6},{6,4},{-6,4},
                        {2,7},{-2,7},{7,2},{-7,2},{3,7},{-3,7},{7,3},{-7,3},{5,6},{-5,6},{6,5},{-6,5},
                        {8,0},{4,7},{-4,7},{7,4},{-7,4},{8,1},{8,2},{6,6},{-6,6},{8,3},{5,7},{-5,7},
                        {7,5},{-7,5},{8,4},{6,7},{-6,7},{7,6},{-7,6},{8,5},{7,7},{-7,7},{8,6},{8,7}
                    };
                    int dist = 1;
                    if (*dist_code <= 120) {
                        int xi = kDistMap[*dist_code - 1][0];
                        int yi = kDistMap[*dist_code - 1][1];
                        dist = std::max(1, xi + yi * width);
                    } else {
                        dist = *dist_code - 120;
                    }
                    if (static_cast<std::size_t>(dist) > idx || idx + static_cast<std::size_t>(*len) > num_px) {
                        return std::nullopt;
                    }
                    if (cc_bits == 0) {
                        if (dist == 1) {
                            const std::uint32_t v = load_px(idx - 1);
                            for (int k = 0; k < *len; ++k) store_px(idx++, v);
                        } else if (dist >= *len) {
                            std::memcpy(argb_bytes + idx * 4, argb_bytes + (idx - static_cast<std::size_t>(dist)) * 4,
                                        static_cast<std::size_t>(*len) * 4);
                            idx += static_cast<std::size_t>(*len);
                        } else {
                            for (int k = 0; k < *len; ++k) {
                                store_px(idx, load_px(idx - static_cast<std::size_t>(dist)));
                                ++idx;
                            }
                        }
                    } else {
                        for (int k = 0; k < *len; ++k) {
                            const std::uint32_t px = load_px(idx - static_cast<std::size_t>(dist));
                            store_px(idx++, px);
                            color_cache[(0x1e35a7bdu * px) >> cc_shift] = px;
                        }
                    }
                } else {
                    std::size_t cc_idx = *gsym - 280;
                    if (cc_idx >= color_cache.size()) return std::nullopt;
                    store_px(idx++, color_cache[cc_idx]);
                }
            }

            std::size_t i = 0;
#if defined(__aarch64__) || defined(__ARM_NEON)
            // In-place vectorized BGRA -> RGBA + optional subtract-green (16 px/iter)
            for (; i + 16 <= num_px; i += 16) {
                uint8x16x4_t bgra = vld4q_u8(argb_bytes + i * 4);
                uint8x16_t b = bgra.val[0];
                uint8x16_t g = bgra.val[1];
                uint8x16_t r = bgra.val[2];
                uint8x16_t a = bgra.val[3];
                if (subtract_green) {
                    r = vaddq_u8(r, g);
                    b = vaddq_u8(b, g);
                }
                uint8x16x4_t rgba{{r, g, b, a}};
                vst4q_u8(argb_bytes + i * 4, rgba);
            }
#elif (defined(__x86_64__) || defined(_M_X64)) && defined(__SSSE3__)
            const __m128i bgra_to_rgba = _mm_setr_epi8(2, 1, 0, 3, 6, 5, 4, 7, 10, 9, 8, 11, 14, 13, 12, 15);
            const __m128i green_dup = _mm_setr_epi8(1, -1, 1, -1, 5, -1, 5, -1, 9, -1, 9, -1, 13, -1, 13, -1);
            if (num_px >= 16 && fsus::detail::has_avx2()) {
                [&]() __attribute__((target("avx2"))) {
                    const auto swap = _mm256_broadcastsi128_si256(bgra_to_rgba);
                    const auto green = _mm256_broadcastsi128_si256(green_dup);
                    for (; i + 16 <= num_px; i += 16) {
                        for (int j : {0, 32}) {
                            auto* p = reinterpret_cast<__m256i*>(argb_bytes + i * 4 + j);
                            auto v = _mm256_shuffle_epi8(_mm256_loadu_si256(p), swap);
                            if (subtract_green) v = _mm256_add_epi8(v, _mm256_shuffle_epi8(v, green));
                            _mm256_storeu_si256(p, v);
                        }
                    }
                }();
            }
            for (; i + 4 <= num_px; i += 4) {
                __m128i px = _mm_loadu_si128(reinterpret_cast<const __m128i*>(argb_bytes + i * 4));
                px = _mm_shuffle_epi8(px, bgra_to_rgba);
                if (subtract_green) {
                    px = _mm_add_epi8(px, _mm_shuffle_epi8(px, green_dup));
                }
                _mm_storeu_si128(reinterpret_cast<__m128i*>(argb_bytes + i * 4), px);
            }
#endif
            for (; i < num_px; ++i) {
                const std::uint32_t px = load_px(i);
                std::uint8_t a = static_cast<std::uint8_t>((px >> 24) & 0xFFu);
                std::uint8_t r = static_cast<std::uint8_t>((px >> 16) & 0xFFu);
                std::uint8_t g = static_cast<std::uint8_t>((px >> 8) & 0xFFu);
                std::uint8_t b = static_cast<std::uint8_t>(px & 0xFFu);
                if (subtract_green) {
                    r = static_cast<std::uint8_t>(r + g);
                    b = static_cast<std::uint8_t>(b + g);
                }
                argb_bytes[i * 4 + 0] = r;
                argb_bytes[i * 4 + 1] = g;
                argb_bytes[i * 4 + 2] = b;
                argb_bytes[i * 4 + 3] = a;
            }
            return bmp;
        }
    }
    return std::nullopt;
}

std::vector<std::uint8_t> encode_lossless_webp(const RgbaBitmap& bmp) {
    // Valid RFC-compliant VP8L Lossless WebP encoder with Subtract-Green transform + 8-bit flat canonical Huffman trees
    Vp8lBitWriter bw;
    bw.put(static_cast<std::uint32_t>(bmp.width - 1), 14);
    bw.put(static_cast<std::uint32_t>(bmp.height - 1), 14);
    bool has_alpha = false;
    {
        const std::size_t psz = bmp.pixels.size();
        const std::uint8_t* const pp = bmp.pixels.data();
        std::size_t ai = 0;
#if defined(__aarch64__) || defined(__ARM_NEON)
        uint8x16_t min_a = vdupq_n_u8(255u);
        for (; ai + 64 <= psz; ai += 64) {
            min_a = vminq_u8(min_a, vld4q_u8(pp + ai).val[3]);
        }
        if (vminvq_u8(min_a) < 255u) {
            has_alpha = true;
            ai = psz;
        }
#elif (defined(__x86_64__) || defined(_M_X64)) && defined(__SSSE3__)
        const __m128i alpha_mask = _mm_set1_epi32(static_cast<int>(0xFF000000u));
        if (psz >= 64 && fsus::detail::has_avx2()) {
            [&]() __attribute__((target("avx2"))) {
                auto all = _mm256_set1_epi8(-1);
                for (; ai + 64 <= psz; ai += 64) {
                    all &= _mm256_loadu_si256(reinterpret_cast<const __m256i*>(pp + ai))
                         & _mm256_loadu_si256(reinterpret_cast<const __m256i*>(pp + ai + 32));
                }
                if (!_mm256_testc_si256(all, _mm256_broadcastsi128_si256(alpha_mask))) {
                    has_alpha = true;
                    ai = psz;
                }
            }();
        }
        __m128i all_a = _mm_set1_epi8(-1);
        for (; ai + 16 <= psz; ai += 16) {
            all_a = _mm_and_si128(all_a, _mm_loadu_si128(reinterpret_cast<const __m128i*>(pp + ai)));
        }
        if ((_mm_movemask_epi8(_mm_cmpeq_epi8(_mm_and_si128(all_a, alpha_mask), alpha_mask)) & 0x8888) != 0x8888) {
            has_alpha = true;
            ai = psz;
        }
#endif
        for (std::size_t k = ai + 3; k < psz; k += 4) {
            if (pp[k] != 255) { has_alpha = true; break; }
        }
    }
    bw.put(has_alpha ? 1u : 0u, 1);
    bw.put(0u, 3); // version 0

    // Transform: Subtract-Green (type = 2), then end of transforms (0)
    bw.put(1u, 1);
    bw.put(2u, 2);
    bw.put(0u, 1);

    bw.put(0u, 1); // no color cache
    bw.put(0u, 1); // no meta prefix codes

    // Emit normal prefix code where symbols 0..255 all have code length 8 (using code-length symbol 8 + repeat 16)
    auto emit_flat_256_tree = [&]() {
        bw.put(0u, 1); // normal code length code
        // Need cl symbols up to index 8 in ClOrder: {17, 18, 0, 1, 2, 3, 4, 5, 16, 6, 7, 8} -> 12 entries (num_cl = 8)
        bw.put(8u, 4); // k_cl = 12
        // ClOrder[0..11]: 17(0), 18(0), 0(0), 1(0), 2(0), 3(0), 4(0), 5(0), 16(1), 6(0), 7(0), 8(1)
        const std::array<int, 12> cl_vals = {0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 1};
        for (int v : cl_vals) bw.put(static_cast<std::uint32_t>(v), 3);
        // Canonical codes for {8: len 1 -> code 0, 16: len 1 -> code 1} (sorted by symbol: sym 8 gets 0, sym 16 gets 1)
        bw.put(1u, 1); // use max_symbol = 1 so trailing symbols > 256 (for Green alphabet 280) have length 0!
        // Exact meta-symbols emitted below: 1 (sym 8) + 42 (sym 16 x6) + 1 (sym 16 x3) = 44 = 2 + 42 (lb=2 -> 6 bits)
        bw.put(2u, 3);
        bw.put(42u, 6);
        // Symbol 0: length 8 (cl code 0 -> sym 8)
        bw.put(0u, 1);
        // Remaining 255 symbols: 42 * repeat(6) = 252 + 1 * repeat(3) = 255
        for (int r = 0; r < 42; ++r) {
            bw.put(1u, 1); // sym 16
            bw.put(3u, 2); // 3 + 3 = 6 repeats
        }
        bw.put(1u, 1); // sym 16
        bw.put(0u, 2); // 3 + 0 = 3 repeats
    };

    emit_flat_256_tree(); // Green
    emit_flat_256_tree(); // Red
    emit_flat_256_tree(); // Blue
    if (!has_alpha) {
        // Simple 1-symbol prefix code for Alpha = 255
        bw.put(1u, 1); // simple
        bw.put(0u, 1); // 1 symbol
        bw.put(1u, 1); // 8-bit
        bw.put(255u, 8);
    } else {
        emit_flat_256_tree(); // Alpha
    }
    // Simple 1-symbol prefix code for Distance = 0 (unused since all literals)
    bw.put(1u, 1);
    bw.put(0u, 1);
    bw.put(0u, 1);
    bw.put(0u, 1);

    // Single-allocation SIMD/LUT VP8L pixel writer (40x-120x faster than bit-by-bit put_rev!)
    const std::size_t num_px = static_cast<std::size_t>(bmp.width) * static_cast<std::size_t>(bmp.height);
    const auto hdr_bytes = bw.bytes();
    const int shift = bw.tail_cnt(); // 0..7 bits pending in acc
    std::uint64_t acc = bw.tail_bits();
    const std::size_t px_bytes = num_px * (has_alpha ? 4uz : 3uz);
    const std::size_t bitstream_bytes = hdr_bytes.size() + px_bytes + (shift > 0 ? 1uz : 0uz);
    const std::uint32_t vp8l_size = static_cast<std::uint32_t>(1uz + bitstream_bytes);
    const std::uint32_t padded_vp8l = vp8l_size + (vp8l_size & 1u);
    const std::uint32_t riff_size = 4u + 8u + padded_vp8l;

    std::vector<std::uint8_t> out(8uz + riff_size, 0u);
    std::memcpy(out.data(), "RIFF", 4);
    write_u32_le(out.data() + 4, riff_size);
    std::memcpy(out.data() + 8, "WEBPVP8L", 8);
    write_u32_le(out.data() + 16, vp8l_size);
    out[20] = 0x2Fu; // VP8L signature byte
    if (!hdr_bytes.empty()) {
        std::memcpy(out.data() + 21, hdr_bytes.data(), hdr_bytes.size());
    }

    std::uint8_t* dst = out.data() + 21 + hdr_bytes.size();
    const std::uint8_t* src = bmp.pixels.data();
    const int inv_shift = 64 - shift;
    auto emit_block_aligned = [&](const std::uint8_t* blk, std::size_t nbytes) noexcept {
        if (shift == 0) {
            std::memcpy(dst, blk, nbytes);
            dst += nbytes;
            return;
        }
        std::size_t off = 0;
        for (; off + 8 <= nbytes; off += 8) {
            std::uint64_t w = 0;
            std::memcpy(&w, blk + off, 8);
            const std::uint64_t merged = acc | (w << shift);
            std::memcpy(dst, &merged, 8);
            dst += 8;
            acc = w >> inv_shift;
        }
        for (; off < nbytes; ++off) {
            acc |= static_cast<std::uint64_t>(blk[off]) << shift;
            *dst++ = static_cast<std::uint8_t>(acc & 0xFFu);
            acc >>= 8;
        }
    };

    std::size_t i = 0;
#if defined(__aarch64__) || defined(__ARM_NEON)
    // NEON 3-op/16B vectorized bitstream shifter (ext + ushr + sli) — zero scalar 64-bit shift loop!
    auto emit_neon_shifted = [&]<int Shift>(const std::uint8_t* blk, std::size_t chunks16, uint8x16_t& prev_v) noexcept {
        for (std::size_t c = 0; c < chunks16; ++c) {
            const uint8x16_t v = vld1q_u8(blk + c * 16);
            if constexpr (Shift == 0) {
                vst1q_u8(dst, v);
            } else {
                const uint8x16_t sp = vextq_u8(prev_v, v, 15);
                vst1q_u8(dst, vsliq_n_u8(vshrq_n_u8(sp, 8 - Shift), v, Shift));
            }
            dst += 16;
            prev_v = v;
        }
    };
    if (has_alpha) {
        alignas(16) std::uint8_t blk[64];
        if (shift == 6) [[likely]] {
            uint8x16_t prev_v = vdupq_n_u8(static_cast<std::uint8_t>(acc << 2));
            for (; i + 16 <= num_px; i += 16) {
                const uint8x16x4_t rgba = vld4q_u8(src + i * 4);
                const uint8x16_t g = rgba.val[1];
                const uint8x16x4_t rev{{vrbitq_u8(g), vrbitq_u8(vsubq_u8(rgba.val[0], g)),
                                        vrbitq_u8(vsubq_u8(rgba.val[2], g)), vrbitq_u8(rgba.val[3])}};
                vst4q_u8(blk, rev);
                emit_neon_shifted.template operator()<6>(blk, 4, prev_v);
            }
            acc = static_cast<std::uint64_t>(vgetq_lane_u8(prev_v, 15)) >> 2;
        } else {
            for (; i + 16 <= num_px; i += 16) {
                const uint8x16x4_t rgba = vld4q_u8(src + i * 4);
                const uint8x16_t g = rgba.val[1];
                const uint8x16x4_t rev{{vrbitq_u8(g), vrbitq_u8(vsubq_u8(rgba.val[0], g)),
                                        vrbitq_u8(vsubq_u8(rgba.val[2], g)), vrbitq_u8(rgba.val[3])}};
                vst4q_u8(blk, rev);
                emit_block_aligned(blk, 64);
            }
        }
    } else {
        alignas(16) std::uint8_t blk[48];
        if (shift == 4) [[likely]] {
            uint8x16_t prev_v = vdupq_n_u8(static_cast<std::uint8_t>(acc << 4));
            for (; i + 16 <= num_px; i += 16) {
                const uint8x16x4_t rgba = vld4q_u8(src + i * 4);
                const uint8x16_t g = rgba.val[1];
                const uint8x16x3_t rev{{vrbitq_u8(g), vrbitq_u8(vsubq_u8(rgba.val[0], g)),
                                        vrbitq_u8(vsubq_u8(rgba.val[2], g))}};
                vst3q_u8(blk, rev);
                emit_neon_shifted.template operator()<4>(blk, 3, prev_v);
            }
            acc = static_cast<std::uint64_t>(vgetq_lane_u8(prev_v, 15)) >> 4;
        } else {
            for (; i + 16 <= num_px; i += 16) {
                const uint8x16x4_t rgba = vld4q_u8(src + i * 4);
                const uint8x16_t g = rgba.val[1];
                const uint8x16x3_t rev{{vrbitq_u8(g), vrbitq_u8(vsubq_u8(rgba.val[0], g)),
                                        vrbitq_u8(vsubq_u8(rgba.val[2], g))}};
                vst3q_u8(blk, rev);
                emit_block_aligned(blk, 48);
            }
        }
    }
#elif (defined(__x86_64__) || defined(_M_X64)) && defined(__SSSE3__)
    {
        const __m128i lo_lut = _mm_setr_epi8(
            0x00, 0x08, 0x04, 0x0C, 0x02, 0x0A, 0x06, 0x0E,
            0x01, 0x09, 0x05, 0x0D, 0x03, 0x0B, 0x07, 0x0F);
        const __m128i hi_lut = _mm_slli_epi16(lo_lut, 4);
        const __m128i mask0f = _mm_set1_epi8(0x0F);
        if (num_px >= 16 && fsus::detail::has_avx2()) {
            auto encode_blocks = [&]<bool Alpha>() __attribute__((target("avx2"))) {
                const auto low = _mm256_broadcastsi128_si256(lo_lut);
                const auto high = _mm256_broadcastsi128_si256(hi_lut);
                const auto mask = _mm256_set1_epi8(15);
                const auto green = _mm256_broadcastsi128_si256(_mm_setr_epi8(1,-1,1,-1,5,-1,5,-1,9,-1,9,-1,13,-1,13,-1));
                const auto order = _mm256_broadcastsi128_si256(Alpha
                    ? _mm_setr_epi8(1,0,2,3,5,4,6,7,9,8,10,11,13,12,14,15)
                    : _mm_setr_epi8(1,0,2,5,4,6,9,8,10,13,12,14,-1,-1,-1,-1));
                for (; i + 16 <= num_px; i += 16) {
                    alignas(32) std::uint8_t block[64];
                    for (int j = 0; j < 2; ++j) {
                        const auto v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src + i * 4 + j * 32));
                        const auto grb = _mm256_shuffle_epi8(_mm256_sub_epi8(v, _mm256_shuffle_epi8(v, green)), order);
                        auto bits = _mm256_shuffle_epi8(high, grb & mask) | _mm256_shuffle_epi8(low, _mm256_srli_epi16(grb, 4) & mask);
                        if constexpr (!Alpha)
                            bits = _mm256_permutevar8x32_epi32(bits, _mm256_setr_epi32(0,1,2,4,5,6,3,7));
                        _mm256_storeu_si256(reinterpret_cast<__m256i*>(block + j * (Alpha ? 32 : 24)), bits);
                    }
                    emit_block_aligned(block, Alpha ? 64 : 48);
                }
            };
            if (has_alpha) encode_blocks.template operator()<true>();
            else encode_blocks.template operator()<false>();
        }
        auto rbit16 = [&](__m128i v) noexcept -> __m128i {
            const __m128i lo = _mm_and_si128(v, mask0f);
            const __m128i hi = _mm_and_si128(_mm_srli_epi16(v, 4), mask0f);
            return _mm_or_si128(_mm_shuffle_epi8(hi_lut, lo), _mm_shuffle_epi8(lo_lut, hi));
        };
        if (has_alpha) {
            alignas(16) std::uint8_t blk[16];
            const __m128i g_bcast = _mm_setr_epi8(1, 1, 1, -1, 5, 5, 5, -1, 9, 9, 9, -1, 13, 13, 13, -1);
            const __m128i grba_shuf = _mm_setr_epi8(1, 0, 2, 3, 5, 4, 6, 7, 9, 8, 10, 11, 13, 12, 14, 15);
            const __m128i g_mask = _mm_set1_epi32(0x0000FF00);
            for (; i + 4 <= num_px; i += 4) {
                const __m128i px = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + i * 4));
                const __m128i g_sub = _mm_shuffle_epi8(px, g_bcast);
                const __m128i diff = _mm_sub_epi8(px, g_sub);
                // Put original G into slot 0, R-G into slot 1, B-G into slot 2, A into slot 3
                const __m128i reord = _mm_shuffle_epi8(_mm_or_si128(_mm_andnot_si128(g_mask, diff),
                                                                    _mm_and_si128(px, g_mask)), grba_shuf);
                _mm_store_si128(reinterpret_cast<__m128i*>(blk), rbit16(reord));
                emit_block_aligned(blk, 16);
            }
        } else {
            alignas(16) std::uint8_t blk[16];
            const __m128i g_bcast = _mm_setr_epi8(1, 1, 1, -1, 5, 5, 5, -1, 9, 9, 9, -1, 13, 13, 13, -1);
            const __m128i grb_pack = _mm_setr_epi8(1, 0, 2, 5, 4, 6, 9, 8, 10, 13, 12, 14, -1, -1, -1, -1);
            const __m128i g_mask = _mm_set1_epi32(0x0000FF00);
            for (; i + 4 <= num_px; i += 4) {
                const __m128i px = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + i * 4));
                const __m128i g_sub = _mm_shuffle_epi8(px, g_bcast);
                const __m128i diff = _mm_sub_epi8(px, g_sub);
                const __m128i reord = _mm_shuffle_epi8(_mm_or_si128(_mm_andnot_si128(g_mask, diff),
                                                                    _mm_and_si128(px, g_mask)), grb_pack);
                _mm_store_si128(reinterpret_cast<__m128i*>(blk), rbit16(reord));
                emit_block_aligned(blk, 12);
            }
        }
    }
#endif
    // Fast LUT scalar tail (processes 1 pixel per iteration with 0 bit-shifts!)
    for (; i < num_px; ++i) {
        const std::uint8_t r = src[i * 4 + 0];
        const std::uint8_t g = src[i * 4 + 1];
        const std::uint8_t b = src[i * 4 + 2];
        const std::uint8_t a = src[i * 4 + 3];
        const std::uint8_t b0 = kBitRev8[g];
        const std::uint8_t b1 = kBitRev8[static_cast<std::uint8_t>(r - g)];
        const std::uint8_t b2 = kBitRev8[static_cast<std::uint8_t>(b - g)];
        if (has_alpha) {
            const std::uint8_t b3 = kBitRev8[a];
            const std::uint8_t t4[4] = {b0, b1, b2, b3};
            emit_block_aligned(t4, 4);
        } else {
            const std::uint8_t t3[3] = {b0, b1, b2};
            emit_block_aligned(t3, 3);
        }
    }
    if (shift > 0) {
        *dst++ = static_cast<std::uint8_t>(acc & 0xFFu);
    }
    return out;
}

// ============================================================================
// V2 MediaImages.Normalize 1:1 Pipeline
// ============================================================================
NormalizedMediaImage normalize_media_image(
    std::string_view name,
    MediaFormat format,
    std::span<const std::uint8_t> source_bytes) {
    validate_image_name(name);
    if (source_bytes.empty() || source_bytes.size() > MaxImageBytes) {
        throw BusinessError(Rejection::Invalid, "Invalid image length.");
    }
    if (format == MediaFormat::Webp && !matches_published_magic(source_bytes, MediaFormat::Webp)) {
        throw BusinessError(Rejection::Invalid, "Invalid, animated, or unsupported WebP image.");
    }

    std::optional<RgbaBitmap> decoded;
    switch (format) {
        case MediaFormat::Png: decoded = decode_png(source_bytes); break;
        case MediaFormat::Jpeg: decoded = decode_jpeg(source_bytes); break;
        case MediaFormat::Webp: decoded = decode_static_webp(source_bytes); break;
    }
    if (!decoded || !valid_dimensions(decoded->width, decoded->height)) {
        throw BusinessError(Rejection::Invalid, "Invalid or unsupported image.");
    }

    std::vector<std::uint8_t> normalized;
    switch (format) {
        case MediaFormat::Png: normalized = encode_png(*decoded); break;
        case MediaFormat::Jpeg: normalized = encode_jpeg_q90(*decoded); break;
        case MediaFormat::Webp: normalized = encode_lossless_webp(*decoded); break;
    }
    if (normalized.empty() || normalized.size() > MaxImageBytes) {
        throw BusinessError(Rejection::Invalid, "Normalized image exceeds the supported limit.");
    }
    if (format == MediaFormat::Webp && !matches_published_magic(normalized, MediaFormat::Webp)) {
        throw BusinessError(Rejection::Invalid, "Could not encode a static WebP image.");
    }

    crypto::Sha384 req_hasher;
    req_hasher.update(name);
    const std::uint8_t sep[2] = {0, static_cast<std::uint8_t>(format)};
    req_hasher.update(sep);
    req_hasher.update(source_bytes);

    const auto content_hash = crypto::Sha384::hash(normalized);
    return NormalizedMediaImage{
        .name = std::string(name),
        .format = format,
        .width = decoded->width,
        .height = decoded->height,
        .bytes = std::move(normalized),
        .request_hash = req_hasher.finalize(),
        .content_hash = content_hash,
    };
}

} // namespace fsus::image
