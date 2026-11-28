module;

#if defined(__aarch64__) && defined(__ARM_FEATURE_CRC32)
#include <arm_acle.h>
#endif

module fsus.zip;

import std;
import fsus.types;

namespace fsus::zip {

namespace {

#if !(defined(__aarch64__) && defined(__ARM_FEATURE_CRC32))
consteval std::array<std::uint32_t, 8 * 256> build_crc32_slice8_table() noexcept {
    std::array<std::uint32_t, 8 * 256> tbl{};
    for (std::uint32_t i = 0; i < 256; ++i) {
        std::uint32_t c = i;
        for (int b = 0; b < 8; ++b) {
            c = (c >> 1) ^ ((c & 1u) ? 0xEDB88320u : 0u);
        }
        tbl[i] = c;
    }
    for (std::size_t idx = 256; idx < tbl.size(); ++idx) {
        std::uint32_t prev = tbl[idx - 256];
        tbl[idx] = (prev >> 8) ^ tbl[prev & 0xFFu];
    }
    return tbl;
}

alignas(64) constexpr std::array<std::uint32_t, 8 * 256> Crc32Table = build_crc32_slice8_table();
#endif

class BitWriter {
public:
    void write_bits(std::uint32_t bits, int count) {
        bit_buf_ |= (static_cast<std::uint64_t>(bits) << bit_cnt_);
        bit_cnt_ += count;
        while (bit_cnt_ >= 8) {
            out_.push_back(static_cast<std::uint8_t>(bit_buf_ & 0xFFu));
            bit_buf_ >>= 8;
            bit_cnt_ -= 8;
        }
    }

    void write_huffman_rev(std::uint16_t code, int len) {
        std::uint32_t rev = 0;
        for (int i = 0; i < len; ++i) {
            rev = (rev << 1) | ((code >> i) & 1u);
        }
        write_bits(rev, len);
    }

    void flush_byte_align() {
        if (bit_cnt_ > 0) {
            out_.push_back(static_cast<std::uint8_t>(bit_buf_ & 0xFFu));
            bit_buf_ = 0;
            bit_cnt_ = 0;
        }
    }

    std::vector<std::uint8_t>& buffer() noexcept { return out_; }

private:
    std::vector<std::uint8_t> out_;
    std::uint64_t bit_buf_ = 0;
    int bit_cnt_ = 0;
};

class BitReader {
public:
    explicit BitReader(std::span<const std::uint8_t> src) noexcept : src_(src) {}

    bool ensure(int n) noexcept {
        while (bit_cnt_ < n && pos_ < src_.size()) {
            bit_buf_ |= (static_cast<std::uint64_t>(src_[pos_++]) << bit_cnt_);
            bit_cnt_ += 8;
        }
        return bit_cnt_ >= n;
    }

    std::optional<std::uint32_t> read_bits(int n) noexcept {
        if (n == 0) return 0u;
        if (!ensure(n)) return std::nullopt;
        std::uint32_t v = static_cast<std::uint32_t>(bit_buf_ & ((1ULL << n) - 1ULL));
        bit_buf_ >>= n;
        bit_cnt_ -= n;
        return v;
    }

    std::uint32_t peek_bits(int n) noexcept {
        ensure(n);
        return static_cast<std::uint32_t>(bit_buf_ & ((1ULL << n) - 1ULL));
    }

    void drop_bits(int n) noexcept {
        bit_buf_ >>= n;
        bit_cnt_ -= n;
    }

    void align_to_byte() noexcept {
        int rem = bit_cnt_ & 7;
        bit_buf_ >>= rem;
        bit_cnt_ -= rem;
    }

    std::optional<std::span<const std::uint8_t>> read_aligned_bytes(std::size_t len) noexcept {
        align_to_byte();
        std::size_t buffered_bytes = static_cast<std::size_t>(bit_cnt_ / 8);
        if (pos_ < buffered_bytes) return std::nullopt;
        pos_ -= buffered_bytes;
        bit_buf_ = 0;
        bit_cnt_ = 0;
        if (pos_ + len > src_.size()) return std::nullopt;
        auto s = src_.subspan(pos_, len);
        pos_ += len;
        return s;
    }

private:
    std::span<const std::uint8_t> src_;
    std::size_t pos_ = 0;
    std::uint64_t bit_buf_ = 0;
    int bit_cnt_ = 0;
};

struct HuffTree {
    static constexpr int MaxBits = 15;
    std::array<std::uint16_t, 1 << 9> fast_sym{};
    std::array<std::uint8_t, 1 << 9> fast_len{};
    std::array<int, MaxBits + 1> counts{};
    std::array<std::uint16_t, 320> symbols{};

    bool build(std::span<const std::uint8_t> lengths) noexcept {
        counts.fill(0);
        fast_len.fill(0);
        for (std::uint8_t l : lengths) {
            if (l > MaxBits) return false;
            if (l > 0) counts[l]++;
        }
        int left = 1;
        for (int b = 1; b <= MaxBits; ++b) {
            left <<= 1;
            left -= counts[b];
            if (left < 0) return false;
        }
        std::array<int, MaxBits + 1> offs{};
        int sum = 0;
        for (int b = 1; b < MaxBits; ++b) {
            offs[b] = sum;
            sum += counts[b];
        }
        offs[MaxBits] = sum;

        std::array<int, MaxBits + 1> next_code{};
        int code = 0;
        for (int b = 1; b <= MaxBits; ++b) {
            code = (code + counts[b - 1]) << 1;
            next_code[b] = code;
        }

        for (std::size_t sym = 0; sym < lengths.size(); ++sym) {
            int l = lengths[sym];
            if (l == 0) continue;
            symbols[static_cast<std::size_t>(offs[l]++)] = static_cast<std::uint16_t>(sym);
            int c = next_code[l]++;
            if (l <= 9) {
                int rev = 0;
                for (int i = 0; i < l; ++i) rev |= (((c >> (l - 1 - i)) & 1) << i);
                for (int fill = rev; fill < (1 << 9); fill += (1 << l)) {
                    fast_sym[static_cast<std::size_t>(fill)] = static_cast<std::uint16_t>(sym);
                    fast_len[static_cast<std::size_t>(fill)] = static_cast<std::uint8_t>(l);
                }
            }
        }
        return true;
    }

    std::optional<std::uint16_t> decode(BitReader& br) const noexcept {
        std::uint32_t look = br.peek_bits(9);
        std::uint8_t fl = fast_len[look];
        if (fl != 0) {
            br.drop_bits(fl);
            return fast_sym[look];
        }
        int code = 0;
        int first = 0;
        int index = 0;
        for (int len = 1; len <= MaxBits; ++len) {
            auto bit = br.read_bits(1);
            if (!bit) return std::nullopt;
            code |= static_cast<int>(*bit);
            int count = counts[static_cast<std::size_t>(len)];
            if (code - count < first) {
                return symbols[static_cast<std::size_t>(index + (code - first))];
            }
            index += count;
            first += count;
            first <<= 1;
            code <<= 1;
        }
        return std::nullopt;
    }
};

constexpr std::array<std::uint16_t, 29> LenBase = {
    3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
    35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258
};
constexpr std::array<std::uint8_t, 29> LenExtra = {
    0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
    3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0
};
constexpr std::array<std::uint16_t, 30> DistBase = {
    1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
    257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577
};
constexpr std::array<std::uint8_t, 30> DistExtra = {
    0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
    7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13
};

consteval std::array<std::uint16_t, 288> build_fixed_lit_rev_codes() noexcept {
    std::array<std::uint16_t, 288> t{};
    auto rev_bits = [](std::uint16_t code, int len) consteval -> std::uint16_t {
        std::uint16_t r = 0;
        for (int i = 0; i < len; ++i) r = static_cast<std::uint16_t>((r << 1) | ((code >> i) & 1u));
        return r;
    };
    for (int sym = 0; sym <= 143; ++sym) t[static_cast<std::size_t>(sym)] = rev_bits(static_cast<std::uint16_t>(0x30 + sym), 8);
    for (int sym = 144; sym <= 255; ++sym) t[static_cast<std::size_t>(sym)] = rev_bits(static_cast<std::uint16_t>(0x190 + (sym - 144)), 9);
    for (int sym = 256; sym <= 279; ++sym) t[static_cast<std::size_t>(sym)] = rev_bits(static_cast<std::uint16_t>(sym - 256), 7);
    for (int sym = 280; sym <= 287; ++sym) t[static_cast<std::size_t>(sym)] = rev_bits(static_cast<std::uint16_t>(0xC0 + (sym - 280)), 8);
    return t;
}

consteval std::array<std::uint8_t, 288> build_fixed_lit_lens() noexcept {
    std::array<std::uint8_t, 288> t{};
    for (int sym = 0; sym <= 143; ++sym) t[static_cast<std::size_t>(sym)] = 8;
    for (int sym = 144; sym <= 255; ++sym) t[static_cast<std::size_t>(sym)] = 9;
    for (int sym = 256; sym <= 279; ++sym) t[static_cast<std::size_t>(sym)] = 7;
    for (int sym = 280; sym <= 287; ++sym) t[static_cast<std::size_t>(sym)] = 8;
    return t;
}

consteval std::array<std::uint8_t, 32> build_fixed_dist_rev5() noexcept {
    std::array<std::uint8_t, 32> t{};
    for (int d = 0; d < 32; ++d) {
        std::uint8_t r = 0;
        for (int i = 0; i < 5; ++i) r = static_cast<std::uint8_t>((r << 1) | ((d >> i) & 1));
        t[static_cast<std::size_t>(d)] = r;
    }
    return t;
}

inline constexpr auto FixedLitCodes = build_fixed_lit_rev_codes();
inline constexpr auto FixedLitLens = build_fixed_lit_lens();
inline constexpr auto FixedDistRev5 = build_fixed_dist_rev5();

inline void emit_fixed_lit(BitWriter& bw, std::uint16_t sym) {
    bw.write_bits(FixedLitCodes[sym], FixedLitLens[sym]);
}

void emit_fixed_match(BitWriter& bw, int length, int distance) {
    int lcode = 0;
    for (int i = 28; i >= 0; --i) {
        if (length >= LenBase[static_cast<std::size_t>(i)]) { lcode = i; break; }
    }
    emit_fixed_lit(bw, static_cast<std::uint16_t>(257 + lcode));
    if (LenExtra[static_cast<std::size_t>(lcode)] > 0) {
        bw.write_bits(static_cast<std::uint32_t>(length - LenBase[static_cast<std::size_t>(lcode)]),
                      LenExtra[static_cast<std::size_t>(lcode)]);
    }
    int dcode = 0;
    for (int i = 29; i >= 0; --i) {
        if (distance >= DistBase[static_cast<std::size_t>(i)]) { dcode = i; break; }
    }
    bw.write_bits(FixedDistRev5[static_cast<std::size_t>(dcode)], 5);
    if (DistExtra[static_cast<std::size_t>(dcode)] > 0) {
        bw.write_bits(static_cast<std::uint32_t>(distance - DistBase[static_cast<std::size_t>(dcode)]),
                      DistExtra[static_cast<std::size_t>(dcode)]);
    }
}

} // namespace

std::uint32_t crc32(std::span<const std::uint8_t> data, std::uint32_t seed) noexcept {
    std::uint32_t c = ~seed;
    const std::uint8_t* p = data.data();
    std::size_t len = data.size();
#if defined(__aarch64__) && defined(__ARM_FEATURE_CRC32)
    while (len >= 8) {
        c = __crc32d(c, read_u64_le(p));
        p += 8;
        len -= 8;
    }
    if (len >= 4) {
        c = __crc32w(c, read_u32_le(p));
        p += 4;
        len -= 4;
    }
    if (len >= 2) {
        c = __crc32h(c, read_u16_le(p));
        p += 2;
        len -= 2;
    }
    if (len >= 1) {
        c = __crc32b(c, *p);
    }
    return ~c;
#else
    while (len >= 8) {
        std::uint64_t block = read_u64_le(p) ^ static_cast<std::uint64_t>(c);
        c = Crc32Table[7 * 256 + (block & 0xFFu)]
          ^ Crc32Table[6 * 256 + ((block >> 8) & 0xFFu)]
          ^ Crc32Table[5 * 256 + ((block >> 16) & 0xFFu)]
          ^ Crc32Table[4 * 256 + ((block >> 24) & 0xFFu)]
          ^ Crc32Table[3 * 256 + ((block >> 32) & 0xFFu)]
          ^ Crc32Table[2 * 256 + ((block >> 40) & 0xFFu)]
          ^ Crc32Table[1 * 256 + ((block >> 48) & 0xFFu)]
          ^ Crc32Table[0 * 256 + ((block >> 56) & 0xFFu)];
        p += 8;
        len -= 8;
    }
    for (std::size_t i = 0; i < len; ++i) {
        c = (c >> 8) ^ Crc32Table[(c ^ p[i]) & 0xFFu];
    }
    return ~c;
#endif
}

std::uint32_t adler32(std::span<const std::uint8_t> data) noexcept {
    constexpr std::uint32_t Mod = 65521u;
    std::uint32_t s1 = 1, s2 = 0;
    std::size_t i = 0;
    while (i < data.size()) {
        std::size_t chunk = std::min<std::size_t>(data.size() - i, 5552);
        for (std::size_t k = 0; k < chunk; ++k) {
            s1 += data[i + k];
            s2 += s1;
        }
        s1 %= Mod;
        s2 %= Mod;
        i += chunk;
    }
    return (s2 << 16) | s1;
}

std::vector<std::uint8_t> deflate_raw(std::span<const std::uint8_t> input, int level) {
    BitWriter bw;
    if (level <= 0 || input.empty()) {
        std::size_t off = 0;
        do {
            std::size_t chunk = std::min<std::size_t>(input.size() - off, 65535);
            bool last = (off + chunk >= input.size());
            bw.write_bits(last ? 1u : 0u, 1);
            bw.write_bits(0u, 2); // stored block
            bw.flush_byte_align();
            auto& out = bw.buffer();
            std::uint8_t hdr[4];
            write_u16_le(hdr, static_cast<std::uint16_t>(chunk));
            write_u16_le(hdr + 2, static_cast<std::uint16_t>(~chunk));
            out.insert(out.end(), hdr, hdr + 4);
            if (chunk > 0) {
                out.insert(out.end(), input.begin() + static_cast<std::ptrdiff_t>(off),
                           input.begin() + static_cast<std::ptrdiff_t>(off + chunk));
            }
            off += chunk;
        } while (off < input.size());
        return std::move(bw.buffer());
    }

    // Fast LZ77 32 KiB sliding-window hash-chain matcher + RFC 1951 Fixed Huffman block
    bw.buffer().reserve(input.size() / 2 + 64);
    bw.write_bits(1u, 1); // BFINAL = 1
    bw.write_bits(1u, 2); // BTYPE = 01 (Fixed Huffman)

    constexpr std::size_t HashBits = 15;
    constexpr std::size_t HashSize = 1u << HashBits;
    std::vector<std::int32_t> head(HashSize, -1);
    std::vector<std::int32_t> prev(input.size(), -1);
    const int max_chain = (level <= 1) ? 4 : ((level >= 6) ? 64 : 16);
    const int lazy_skip_insert = (level <= 1) ? 16 : 258;

    auto hash3 = [&](std::size_t p) noexcept -> std::size_t {
        std::uint32_t v = (static_cast<std::uint32_t>(input[p]) << 16) |
                          (static_cast<std::uint32_t>(input[p + 1]) << 8) |
                          static_cast<std::uint32_t>(input[p + 2]);
        return ((v * 2654435761u) >> (32 - HashBits)) & (HashSize - 1);
    };

    const std::uint8_t* raw = input.data();
    const std::size_t n = input.size();
    std::size_t pos = 0;
    while (pos < n) {
        int best_len = 0;
        int best_dist = 0;
        if (pos + 3 <= n) {
            std::size_t h = hash3(pos);
            std::int32_t cur = head[h];
            prev[pos] = cur;
            head[h] = static_cast<std::int32_t>(pos);

            int chain = 0;
            const int max_len = static_cast<int>(std::min<std::size_t>(258, n - pos));
            while (cur >= 0 && chain < max_chain) {
                std::size_t dist = pos - static_cast<std::size_t>(cur);
                if (dist > 32768) break;
                const std::uint8_t* pcur = raw + static_cast<std::size_t>(cur);
                const std::uint8_t* ppos = raw + pos;
                if (pcur[best_len] == ppos[best_len]) {
                    int l = 0;
                    while (l + 8 <= max_len) {
                        std::uint64_t diff = read_u64_le(pcur + l) ^ read_u64_le(ppos + l);
                        if (diff != 0) {
                            l += std::countr_zero(diff) >> 3;
                            break;
                        }
                        l += 8;
                    }
                    while (l < max_len && pcur[l] == ppos[l]) ++l;
                    if (l >= 3 && l > best_len) {
                        best_len = l;
                        best_dist = static_cast<int>(dist);
                        if (l == max_len || (level <= 1 && l >= 32)) break;
                    }
                }
                cur = prev[static_cast<std::size_t>(cur)];
                ++chain;
            }
        }
        if (best_len >= 3) {
            emit_fixed_match(bw, best_len, best_dist);
            if (best_len <= lazy_skip_insert) {
                for (int k = 1; k < best_len; ++k) {
                    if (pos + static_cast<std::size_t>(k) + 3 <= n) {
                        std::size_t hk = hash3(pos + static_cast<std::size_t>(k));
                        prev[pos + static_cast<std::size_t>(k)] = head[hk];
                        head[hk] = static_cast<std::int32_t>(pos + static_cast<std::size_t>(k));
                    }
                }
            }
            pos += static_cast<std::size_t>(best_len);
        } else {
            emit_fixed_lit(bw, raw[pos]);
            ++pos;
        }
    }
    emit_fixed_lit(bw, 256); // End-of-block
    bw.flush_byte_align();
    return std::move(bw.buffer());
}

std::optional<std::vector<std::uint8_t>> inflate_raw(
    std::span<const std::uint8_t> compressed,
    std::size_t max_output_bytes) {
    BitReader br(compressed);
    std::vector<std::uint8_t> out;
    out.reserve(std::min<std::size_t>(compressed.size() * 2 + 64, 65536));

    bool final_block = false;
    while (!final_block) {
        auto bfinal = br.read_bits(1);
        auto btype = br.read_bits(2);
        if (!bfinal || !btype) return std::nullopt;
        final_block = (*bfinal == 1u);

        if (*btype == 0u) {
            auto hdr = br.read_aligned_bytes(4);
            if (!hdr) return std::nullopt;
            std::uint16_t len = read_u16_le(hdr->data());
            std::uint16_t nlen = read_u16_le(hdr->data() + 2);
            if ((len ^ nlen) != 0xFFFFu) return std::nullopt;
            if (out.size() + len > max_output_bytes) return std::nullopt;
            auto blk = br.read_aligned_bytes(len);
            if (!blk) return std::nullopt;
            out.insert(out.end(), blk->begin(), blk->end());
        } else if (*btype == 1u || *btype == 2u) {
            HuffTree lit_tree{}, dist_tree{};
            if (*btype == 1u) {
                std::array<std::uint8_t, 288> ll{};
                for (int i = 0; i <= 143; ++i) ll[static_cast<std::size_t>(i)] = 8;
                for (int i = 144; i <= 255; ++i) ll[static_cast<std::size_t>(i)] = 9;
                for (int i = 256; i <= 279; ++i) ll[static_cast<std::size_t>(i)] = 7;
                for (int i = 280; i <= 287; ++i) ll[static_cast<std::size_t>(i)] = 8;
                std::array<std::uint8_t, 32> dl{};
                dl.fill(5);
                if (!lit_tree.build(ll) || !dist_tree.build(dl)) return std::nullopt;
            } else {
                auto hlit = br.read_bits(5);
                auto hdist = br.read_bits(5);
                auto hclen = br.read_bits(4);
                if (!hlit || !hdist || !hclen) return std::nullopt;
                std::size_t num_lit = *hlit + 257;
                std::size_t num_dist = *hdist + 1;
                std::size_t num_clen = *hclen + 4;
                if (num_lit > 286 || num_dist > 30) return std::nullopt;

                static constexpr std::array<std::size_t, 19> Order = {
                    16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15
                };
                std::array<std::uint8_t, 19> clens{};
                for (std::size_t i = 0; i < num_clen; ++i) {
                    auto cl = br.read_bits(3);
                    if (!cl) return std::nullopt;
                    clens[Order[i]] = static_cast<std::uint8_t>(*cl);
                }
                HuffTree code_tree{};
                if (!code_tree.build(clens)) return std::nullopt;

                std::vector<std::uint8_t> all_lens;
                all_lens.reserve(num_lit + num_dist);
                while (all_lens.size() < num_lit + num_dist) {
                    auto sym = code_tree.decode(br);
                    if (!sym) return std::nullopt;
                    if (*sym < 16) {
                        all_lens.push_back(static_cast<std::uint8_t>(*sym));
                    } else if (*sym == 16) {
                        if (all_lens.empty()) return std::nullopt;
                        auto rep = br.read_bits(2);
                        if (!rep) return std::nullopt;
                        all_lens.insert(all_lens.end(), *rep + 3, all_lens.back());
                    } else if (*sym == 17) {
                        auto rep = br.read_bits(3);
                        if (!rep) return std::nullopt;
                        all_lens.insert(all_lens.end(), *rep + 3, 0);
                    } else if (*sym == 18) {
                        auto rep = br.read_bits(7);
                        if (!rep) return std::nullopt;
                        all_lens.insert(all_lens.end(), *rep + 11, 0);
                    } else {
                        return std::nullopt;
                    }
                    if (all_lens.size() > num_lit + num_dist) return std::nullopt;
                }
                std::span<const std::uint8_t> s_all(all_lens);
                if (!lit_tree.build(s_all.first(num_lit)) ||
                    !dist_tree.build(s_all.subspan(num_lit, num_dist))) {
                    return std::nullopt;
                }
            }

            while (true) {
                auto sym = lit_tree.decode(br);
                if (!sym) return std::nullopt;
                if (*sym < 256) {
                    if (out.size() + 1 > max_output_bytes) return std::nullopt;
                    out.push_back(static_cast<std::uint8_t>(*sym));
                } else if (*sym == 256) {
                    break;
                } else {
                    std::size_t lidx = *sym - 257;
                    if (lidx >= LenBase.size()) return std::nullopt;
                    auto lex = br.read_bits(LenExtra[lidx]);
                    if (!lex) return std::nullopt;
                    std::size_t length = LenBase[lidx] + *lex;

                    auto dsym = dist_tree.decode(br);
                    if (!dsym || *dsym >= DistBase.size()) return std::nullopt;
                    auto dex = br.read_bits(DistExtra[*dsym]);
                    if (!dex) return std::nullopt;
                    std::size_t dist = DistBase[*dsym] + *dex;
                    if (dist == 0 || dist > out.size()) return std::nullopt;
                    if (out.size() + length > max_output_bytes) return std::nullopt;

                    std::size_t src_idx = out.size() - dist;
                    for (std::size_t k = 0; k < length; ++k) {
                        out.push_back(out[src_idx + k]);
                    }
                }
            }
        } else {
            return std::nullopt;
        }
    }
    return out;
}

std::vector<std::uint8_t> zlib_compress(std::span<const std::uint8_t> input, int level) {
    auto def = deflate_raw(input, level);
    std::vector<std::uint8_t> out;
    out.reserve(def.size() + 6);
    out.push_back(0x78); // CM=8 (Deflate), CINFO=7 (32K window)
    out.push_back(0x9C); // FCHECK so 0x789C % 31 == 0
    out.insert(out.end(), def.begin(), def.end());
    std::uint8_t adl[4];
    write_u32_be(adl, adler32(input));
    out.insert(out.end(), adl, adl + 4);
    return out;
}

std::optional<std::vector<std::uint8_t>> zlib_decompress(
    std::span<const std::uint8_t> compressed,
    std::size_t max_output_bytes) {
    if (compressed.size() < 6) return std::nullopt;
    std::uint8_t cmf = compressed[0];
    std::uint8_t flg = compressed[1];
    if ((cmf & 0x0Fu) != 8u || ((cmf >> 4) > 7u)) return std::nullopt;
    if ((((static_cast<std::uint16_t>(cmf) << 8) | flg) % 31u) != 0u) return std::nullopt;
    if ((flg & 0x20u) != 0u) return std::nullopt; // preset dictionary not allowed
    auto raw = compressed.subspan(2, compressed.size() - 6);
    auto inflated = inflate_raw(raw, max_output_bytes);
    if (!inflated) return std::nullopt;
    std::uint32_t expected_adler = read_u32_be(compressed.data() + compressed.size() - 4);
    if (adler32(*inflated) != expected_adler) return std::nullopt;
    return inflated;
}

std::vector<std::uint8_t> gzip_compress(std::span<const std::uint8_t> input, int level) {
    auto def = deflate_raw(input, level);
    std::vector<std::uint8_t> out;
    out.reserve(def.size() + 18);
    static constexpr std::uint8_t hdr[10] = {0x1F, 0x8B, 0x08, 0x00, 0, 0, 0, 0, 0x00, 0x03};
    out.insert(out.end(), hdr, hdr + 10);
    out.insert(out.end(), def.begin(), def.end());
    std::uint8_t trl[8];
    write_u32_le(trl, crc32(input));
    write_u32_le(trl + 4, static_cast<std::uint32_t>(input.size()));
    out.insert(out.end(), trl, trl + 8);
    return out;
}

std::optional<std::vector<std::uint8_t>> gzip_decompress(
    std::span<const std::uint8_t> compressed,
    std::size_t max_output_bytes) {
    if (compressed.size() < 18 || compressed[0] != 0x1F || compressed[1] != 0x8B || compressed[2] != 0x08) {
        return std::nullopt;
    }
    std::uint8_t flg = compressed[3];
    std::size_t off = 10;
    if (flg & 0x04u) {
        if (off + 2 > compressed.size() - 8) return std::nullopt;
        std::uint16_t xlen = read_u16_le(compressed.data() + off);
        off += 2 + xlen;
    }
    if (flg & 0x08u) {
        while (off < compressed.size() - 8 && compressed[off] != 0) ++off;
        ++off;
    }
    if (flg & 0x10u) {
        while (off < compressed.size() - 8 && compressed[off] != 0) ++off;
        ++off;
    }
    if (flg & 0x02u) off += 2;
    if (off > compressed.size() - 8) return std::nullopt;
    auto inflated = inflate_raw(compressed.subspan(off, compressed.size() - 8 - off), max_output_bytes);
    if (!inflated) return std::nullopt;
    std::uint32_t expected_crc = read_u32_le(compressed.data() + compressed.size() - 8);
    std::uint32_t expected_isize = read_u32_le(compressed.data() + compressed.size() - 4);
    if (crc32(*inflated) != expected_crc ||
        static_cast<std::uint32_t>(inflated->size()) != expected_isize) {
        return std::nullopt;
    }
    return inflated;
}

std::vector<std::uint8_t> build_zip_archive(std::span<const ZipEntry> entries, int level) {
    struct CentralMeta {
        std::string path;
        std::uint16_t method = 0;
        std::uint32_t crc = 0;
        std::uint32_t comp_size = 0;
        std::uint32_t uncomp_size = 0;
        std::uint32_t local_offset = 0;
    };
    std::vector<std::uint8_t> out;
    std::vector<CentralMeta> central;
    central.reserve(entries.size());

    auto push_u16 = [&](std::uint16_t v) {
        std::uint8_t b[2]; write_u16_le(b, v); out.insert(out.end(), b, b + 2);
    };
    auto push_u32 = [&](std::uint32_t v) {
        std::uint8_t b[4]; write_u32_le(b, v); out.insert(out.end(), b, b + 4);
    };

    for (const auto& e : entries) {
        std::vector<std::uint8_t> payload;
        std::uint16_t method = 0;
        if (e.store_uncompressed || e.data.empty() || level <= 0) {
            payload = e.data;
            method = 0;
        } else {
            payload = deflate_raw(e.data, level);
            if (payload.size() >= e.data.size()) {
                payload = e.data;
                method = 0;
            } else {
                method = 8;
            }
        }
        CentralMeta meta{};
        meta.path = e.path;
        meta.method = method;
        meta.crc = crc32(e.data);
        meta.comp_size = static_cast<std::uint32_t>(payload.size());
        meta.uncomp_size = static_cast<std::uint32_t>(e.data.size());
        meta.local_offset = static_cast<std::uint32_t>(out.size());

        // Local file header (0x04034b50) with deterministic MS-DOS epoch 1980-01-01 00:00:00 (date=0x0021, time=0)
        push_u32(0x04034b50u);
        push_u16(20); // version needed 2.0
        push_u16(0x0800u); // UTF-8 filename flag
        push_u16(meta.method);
        push_u16(0);
        push_u16(0x0021u);
        push_u32(meta.crc);
        push_u32(meta.comp_size);
        push_u32(meta.uncomp_size);
        push_u16(static_cast<std::uint16_t>(meta.path.size()));
        push_u16(0);
        out.insert(out.end(), meta.path.begin(), meta.path.end());
        out.insert(out.end(), payload.begin(), payload.end());

        central.push_back(std::move(meta));
    }

    const std::uint32_t cd_offset = static_cast<std::uint32_t>(out.size());
    for (const auto& m : central) {
        push_u32(0x02014b50u);
        push_u16(20);
        push_u16(20);
        push_u16(0x0800u);
        push_u16(m.method);
        push_u16(0);
        push_u16(0x0021u);
        push_u32(m.crc);
        push_u32(m.comp_size);
        push_u32(m.uncomp_size);
        push_u16(static_cast<std::uint16_t>(m.path.size()));
        push_u16(0);
        push_u16(0);
        push_u16(0);
        push_u16(0);
        push_u32(0);
        push_u32(m.local_offset);
        out.insert(out.end(), m.path.begin(), m.path.end());
    }
    const std::uint32_t cd_size = static_cast<std::uint32_t>(out.size()) - cd_offset;

    // End of central directory record (0x06054b50)
    push_u32(0x06054b50u);
    push_u16(0);
    push_u16(0);
    push_u16(static_cast<std::uint16_t>(central.size()));
    push_u16(static_cast<std::uint16_t>(central.size()));
    push_u32(cd_size);
    push_u32(cd_offset);
    push_u16(0);
    return out;
}

std::optional<std::vector<ZipEntry>> read_zip_archive(
    std::span<const std::uint8_t> archive_bytes,
    std::size_t max_entries,
    std::size_t max_total_uncompressed) {
    if (archive_bytes.size() < 22) return std::nullopt;
    std::ptrdiff_t eocd = -1;
    const std::size_t min_search = (archive_bytes.size() > 65557) ? (archive_bytes.size() - 65557) : 0;
    for (std::size_t i = archive_bytes.size() - 22; ; --i) {
        if (read_u32_le(archive_bytes.data() + i) == 0x06054b50u) {
            eocd = static_cast<std::ptrdiff_t>(i);
            break;
        }
        if (i == min_search) break;
    }
    if (eocd < 0) return std::nullopt;
    const std::uint8_t* ep = archive_bytes.data() + eocd;
    std::uint16_t total_entries = read_u16_le(ep + 10);
    std::uint32_t cd_size = read_u32_le(ep + 12);
    std::uint32_t cd_off = read_u32_le(ep + 16);
    if (total_entries > max_entries || static_cast<std::uint64_t>(cd_off) + cd_size > static_cast<std::uint64_t>(eocd)) {
        return std::nullopt;
    }

    std::vector<ZipEntry> entries;
    entries.reserve(total_entries);
    std::size_t cur = cd_off;
    std::size_t cumulative_bytes = 0;

    for (std::uint16_t idx = 0; idx < total_entries; ++idx) {
        if (cur + 46 > cd_off + cd_size) return std::nullopt;
        const std::uint8_t* cp = archive_bytes.data() + cur;
        if (read_u32_le(cp) != 0x02014b50u) return std::nullopt;
        std::uint16_t method = read_u16_le(cp + 10);
        std::uint32_t expected_crc = read_u32_le(cp + 16);
        std::uint32_t comp_sz = read_u32_le(cp + 20);
        std::uint32_t uncomp_sz = read_u32_le(cp + 24);
        std::uint16_t name_len = read_u16_le(cp + 28);
        std::uint16_t extra_len = read_u16_le(cp + 30);
        std::uint16_t comment_len = read_u16_le(cp + 32);
        std::uint32_t local_off = read_u32_le(cp + 42);
        if (cur + 46 + name_len + extra_len + comment_len > cd_off + cd_size) return std::nullopt;

        std::string name(reinterpret_cast<const char*>(cp + 46), name_len);
        cur += 46 + name_len + extra_len + comment_len;
        if (name.empty() || name.front() == '/' || name.find("..") != std::string::npos || name.find('\\') != std::string::npos) {
            return std::nullopt;
        }
        if (cumulative_bytes + uncomp_sz > max_total_uncompressed) return std::nullopt;

        if (static_cast<std::uint64_t>(local_off) + 30 > cd_off) return std::nullopt;
        const std::uint8_t* lp = archive_bytes.data() + local_off;
        if (read_u32_le(lp) != 0x04034b50u) return std::nullopt;
        std::uint16_t lname_len = read_u16_le(lp + 26);
        std::uint16_t lextra_len = read_u16_le(lp + 28);
        std::size_t data_off = static_cast<std::size_t>(local_off) + 30 + lname_len + lextra_len;
        if (data_off + comp_sz > cd_off) return std::nullopt;
        auto raw_slice = archive_bytes.subspan(data_off, comp_sz);

        std::vector<std::uint8_t> data;
        if (method == 0) {
            if (comp_sz != uncomp_sz) return std::nullopt;
            data.assign(raw_slice.begin(), raw_slice.end());
        } else if (method == 8) {
            auto inf = inflate_raw(raw_slice, uncomp_sz);
            if (!inf || inf->size() != uncomp_sz) return std::nullopt;
            data = std::move(*inf);
        } else {
            return std::nullopt;
        }
        if (crc32(data) != expected_crc) return std::nullopt;
        cumulative_bytes += data.size();
        entries.push_back(ZipEntry{std::move(name), std::move(data), method == 0});
    }
    return entries;
}

} // namespace fsus::zip
