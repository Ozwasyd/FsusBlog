module;

#if defined(__aarch64__) && defined(__ARM_FEATURE_CRC32)
#include <arm_acle.h>
#endif
#if defined(__aarch64__) || defined(__ARM_NEON)
#include <arm_neon.h>
#endif
#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#endif

module fsus.zip;

import std;
import fsus.types;

namespace fsus::zip {

namespace {

// Exact compile-time GF(2) exponentiation mod IEEE 802.3 CRC-32 polynomial (0xEDB88320):
// Returns reflected 32-bit polynomial (x^exp mod P(x)) where bit 31 = x^0, bit 0 = x^31.
[[maybe_unused]] consteval std::uint32_t crc32_xpow_refl(std::size_t exp) noexcept {
    // Fast O(log exp) GF(2) squaring via 32x32 bit-matrix multiplication
    auto gf2_mul = [](std::uint32_t a, std::uint32_t b) consteval noexcept -> std::uint32_t {
        std::uint32_t res = 0;
        for (int i = 0; i < 32; ++i) {
            if (a & 0x80000000u) res ^= b;
            a <<= 1;
            b = (b >> 1) ^ ((b & 1u) ? 0xEDB88320u : 0u);
        }
        return res;
    };
    std::uint32_t res = 0x80000000u; // x^0
    std::uint32_t base = 0x40000000u; // x^1
    while (exp > 0) {
        if (exp & 1uz) res = gf2_mul(res, base);
        base = gf2_mul(base, base);
        exp >>= 1;
    }
    return res;
}

#if defined(__aarch64__) && defined(__ARM_FEATURE_CRC32)
inline std::uint32_t crc32_arm_serial(std::uint32_t c, const std::uint8_t* p, std::size_t len) noexcept {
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
    return c;
}
#endif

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

inline std::uint32_t crc32_slice8_raw(std::uint32_t c, const std::uint8_t* p, std::size_t len) noexcept {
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
    return c;
}
#endif

// Raw-pointer 4 KiB chunked bit writer (eliminates per-word vector::resize zero-fill in tight LZ77 loops).
class BitWriter {
public:
    explicit BitWriter(std::vector<std::uint8_t>& out) noexcept
        : out_(out), ptr_(chunk_), end_(chunk_ + sizeof(chunk_) - 24) {}

    inline void write_aligned_bytes(const std::uint8_t* src, std::size_t n) {
        if (static_cast<std::size_t>((chunk_ + sizeof(chunk_)) - ptr_) < n) [[unlikely]] {
            flush_chunk();
            if (n > sizeof(chunk_)) {
                out_.insert(out_.end(), src, src + n);
                return;
            }
        }
        std::memcpy(ptr_, src, n);
        ptr_ += n;
        if (ptr_ >= end_) [[unlikely]] flush_chunk();
    }

    inline void write_bits(std::uint64_t bits, int count) {
#if defined(__aarch64__) || defined(_M_ARM64) || defined(__x86_64__) || defined(_M_X64)
        const int old_count = bit_cnt_;
        bit_buf_ |= bits << old_count;
        bit_cnt_ += count;
        if (bit_cnt_ >= 64) {
            write_u64_le(ptr_, bit_buf_);
            ptr_ += 8;
            if (ptr_ >= end_) [[unlikely]] flush_chunk();
            // Each token is narrower than 64 bits, so old_count is nonzero when it crosses a word.
            bit_buf_ = bits >> (64 - old_count);
            bit_cnt_ -= 64;
        }
#else
        bit_buf_ |= bits << bit_cnt_;
        bit_cnt_ += count;
        if (bit_cnt_ >= 32) {
            write_u32_le(ptr_, static_cast<std::uint32_t>(bit_buf_));
            ptr_ += 4;
            if (ptr_ >= end_) [[unlikely]] flush_chunk();
            bit_buf_ >>= 32;
            bit_cnt_ -= 32;
        }
#endif
    }

    void align_to_byte_buffered() {
        while (bit_cnt_ >= 8) {
            *ptr_++ = static_cast<std::uint8_t>(bit_buf_ & 0xFFu);
            bit_buf_ >>= 8;
            bit_cnt_ -= 8;
        }
        if (bit_cnt_ > 0) {
            *ptr_++ = static_cast<std::uint8_t>(bit_buf_ & 0xFFu);
            bit_buf_ = 0;
            bit_cnt_ = 0;
        }
    }

    void flush_byte_align() {
        align_to_byte_buffered();
        flush_chunk();
    }

    // ZIP consumes each aligned entry before reusing the writer's stack frame.
    // Only an entry that spilled into out_ needs a contiguous heap buffer.
    std::span<const std::uint8_t> finish_view() & {
        if (out_.empty()) return {chunk_, ptr_};
        finish();
        return out_;
    }

    void finish() {
        if (ptr_ != chunk_) {
            if (out_.empty()) {
                out_.assign(chunk_, ptr_);
            } else {
                out_.insert(out_.end(), chunk_, ptr_);
            }
            ptr_ = chunk_;
        }
    }

    std::vector<std::uint8_t>& buffer() noexcept { return out_; }

    // Register-resident state transfer for hot LZ77 compression loops (avoids alias reloads on every symbol).
    void export_state(std::uint8_t*& ptr, std::uint8_t*& end, std::uint64_t& buf, int& cnt) noexcept {
        ptr = ptr_;
        end = end_;
        buf = bit_buf_;
        cnt = bit_cnt_;
    }
    void import_state(std::uint8_t* ptr, std::uint64_t buf, int cnt) noexcept {
        ptr_ = ptr;
        bit_buf_ = buf;
        bit_cnt_ = cnt;
    }
    std::uint8_t* flush_reg_chunk(std::uint8_t* ptr) {
        ptr_ = ptr;
        flush_chunk();
        return ptr_;
    }

private:
    void flush_chunk() {
        if (ptr_ != chunk_) {
            out_.insert(out_.end(), chunk_, ptr_);
            ptr_ = chunk_;
        }
    }

    std::vector<std::uint8_t>& out_;
    alignas(16) std::uint8_t chunk_[3072];
    std::uint8_t* ptr_;
    std::uint8_t* end_;
    std::uint64_t bit_buf_ = 0;
    int bit_cnt_ = 0;
};

class BitReader {
public:
    explicit BitReader(std::span<const std::uint8_t> src) noexcept : src_(src) {}

    inline void refill() noexcept {
        if (pos_ + 8 <= src_.size()) [[likely]] {
            bit_buf_ |= read_u64_le(src_.data() + pos_) << bit_cnt_;
            const int consumed_bytes = (63 - bit_cnt_) >> 3;
            pos_ += static_cast<std::size_t>(consumed_bytes);
            bit_cnt_ += consumed_bytes << 3;
            return;
        }
        while (bit_cnt_ <= 55 && pos_ < src_.size()) {
            bit_buf_ |= (static_cast<std::uint64_t>(src_[pos_++]) << bit_cnt_);
            bit_cnt_ += 8;
        }
    }

    inline bool ensure(int n) noexcept {
        if (bit_cnt_ < n) refill();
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

    inline std::uint32_t peek_bits(int n) noexcept {
        if (bit_cnt_ < n) refill();
        return static_cast<std::uint32_t>(bit_buf_ & ((1ULL << n) - 1ULL));
    }

    [[nodiscard]] inline int avail_bits() const noexcept { return bit_cnt_; }

    inline void drop_bits(int n) noexcept {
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

    // Export/import raw register state for unchecked inner inflate loop
    const std::uint8_t* data() const noexcept { return src_.data(); }
    std::size_t size() const noexcept { return src_.size(); }
    std::size_t pos() const noexcept { return pos_; }
    std::uint64_t raw_buf() const noexcept { return bit_buf_; }
    int raw_cnt() const noexcept { return bit_cnt_; }
    void sync(std::size_t new_pos, std::uint64_t new_buf, int new_cnt) noexcept {
        pos_ = new_pos;
        bit_buf_ = new_buf;
        bit_cnt_ = new_cnt;
    }

private:
    std::span<const std::uint8_t> src_;
    std::size_t pos_ = 0;
    std::uint64_t bit_buf_ = 0;
    int bit_cnt_ = 0;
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

// Fused Huffman entry tags for 11-bit lit/len LUT and 9-bit dist LUT (with O(1) 2-level subtable!)
inline constexpr std::uint32_t kHuffLitFlag = 0x80000000u; // [bits:8][byte:8]
inline constexpr std::uint32_t kHuffLenFlag = 0x40000000u; // [huff_bits:8][extra_bits:8][base_len:13]
inline constexpr std::uint32_t kHuffEobFlag = 0x20000000u; // [bits:8]
inline constexpr std::uint32_t kHuffSubFlag = 0x10000000u; // lit_lut: [sub_bits:8][sub_off:20]
inline constexpr std::uint32_t kDistSubFlag = 0x80000000u; // dist_lut: bit 31 is always 0 for DistBase <= 24577 (0x6001)

struct HuffTree {
    static constexpr int MaxBits = 15;
    static constexpr int FastBits = 10;
    static constexpr int FastSize = 1 << FastBits;
    static constexpr int LitLutBits = 11;
    static constexpr int LitLutSize = 1 << LitLutBits;
    static constexpr int DistLutBits = 9;
    static constexpr int DistLutSize = 1 << DistLutBits;

    std::array<std::uint16_t, FastSize> fast_sym{};
    std::array<std::uint8_t, FastSize> fast_len{};
    std::array<int, MaxBits + 1> counts{};
    std::array<std::uint16_t, 320> symbols{};
    // Fused decode LUTs (populated by build_lit / build_dist) + reusable O(1) 2nd-level subtable
    std::array<std::uint32_t, LitLutSize> lit_lut{};
    std::array<std::uint32_t, DistLutSize> dist_lut{};
    std::vector<std::uint32_t> sub_lut;

    bool build_core(std::span<const std::uint8_t> lengths, int mode) noexcept {
        counts.fill(0);
        if (mode == 0) fast_len.fill(0);
        else if (mode == 1) { lit_lut.fill(0); sub_lut.clear(); }
        else { dist_lut.fill(0); sub_lut.clear(); }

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

        const int lut_bits = (mode == 1) ? LitLutBits : ((mode == 2) ? DistLutBits : FastBits);
        const int lut_size = 1 << lut_bits;
        const int lut_mask = lut_size - 1;

        struct LongSym {
            std::uint16_t sym;
            std::uint16_t rev_full;
            std::uint8_t len;
        };
        std::array<LongSym, 320> long_syms{};
        std::size_t n_long = 0;
        std::array<std::uint8_t, LitLutSize> root_sub_bits{};

        auto make_entry = [mode](std::size_t sym, int bits) noexcept -> std::uint32_t {
            if (mode == 1) {
                if (sym < 256) {
                    return kHuffLitFlag | static_cast<std::uint32_t>(bits) | (static_cast<std::uint32_t>(sym) << 8);
                }
                if (sym == 256) {
                    return kHuffEobFlag | static_cast<std::uint32_t>(bits);
                }
                if (sym - 257 < LenBase.size()) {
                    const std::size_t li = sym - 257;
                    return kHuffLenFlag | static_cast<std::uint32_t>(bits) |
                           (static_cast<std::uint32_t>(LenExtra[li]) << 8) |
                           (static_cast<std::uint32_t>(LenBase[li]) << 16);
                }
                return 0u;
            }
            if (sym < DistBase.size()) {
                return static_cast<std::uint32_t>(bits) |
                       (static_cast<std::uint32_t>(DistExtra[sym]) << 8) |
                       (static_cast<std::uint32_t>(DistBase[sym]) << 16);
            }
            return 0u;
        };

        for (std::size_t sym = 0; sym < lengths.size(); ++sym) {
            int l = lengths[sym];
            if (l == 0) continue;
            symbols[static_cast<std::size_t>(offs[l]++)] = static_cast<std::uint16_t>(sym);
            int c = next_code[l]++;
            int rev = 0;
            for (int i = 0; i < l; ++i) rev |= (((c >> (l - 1 - i)) & 1) << i);
            if (l <= lut_bits) {
                const int step = 1 << l;
                if (mode == 0) {
                    for (int fill = rev; fill < lut_size; fill += step) {
                        fast_sym[static_cast<std::size_t>(fill)] = static_cast<std::uint16_t>(sym);
                        fast_len[static_cast<std::size_t>(fill)] = static_cast<std::uint8_t>(l);
                    }
                } else {
                    const std::uint32_t entry = make_entry(sym, l);
                    if (entry != 0) {
                        auto* lut = (mode == 1) ? lit_lut.data() : dist_lut.data();
                        for (int fill = rev; fill < lut_size; fill += step) {
                            lut[static_cast<std::size_t>(fill)] = entry;
                        }
                    }
                }
            } else if (mode != 0 && n_long < long_syms.size()) {
                const int root_idx = rev & lut_mask;
                const auto sb = static_cast<std::uint8_t>(l - lut_bits);
                if (sb > root_sub_bits[static_cast<std::size_t>(root_idx)]) {
                    root_sub_bits[static_cast<std::size_t>(root_idx)] = sb;
                }
                long_syms[n_long++] = LongSym{
                    static_cast<std::uint16_t>(sym),
                    static_cast<std::uint16_t>(rev),
                    static_cast<std::uint8_t>(l),
                };
            }
        }

        if (mode != 0 && n_long > 0) {
            auto* lut = (mode == 1) ? lit_lut.data() : dist_lut.data();
            const std::uint32_t sub_flag = (mode == 1) ? kHuffSubFlag : kDistSubFlag;
            std::size_t total_sub = 0;
            for (int r = 0; r < lut_size; ++r) {
                const std::uint8_t sb = root_sub_bits[static_cast<std::size_t>(r)];
                if (sb > 0) {
                    lut[static_cast<std::size_t>(r)] =
                        sub_flag | static_cast<std::uint32_t>(sb) | (static_cast<std::uint32_t>(total_sub) << 8);
                    total_sub += (1uz << sb);
                }
            }
            sub_lut.assign(total_sub, 0u);
            for (std::size_t i = 0; i < n_long; ++i) {
                const LongSym& ls = long_syms[i];
                const int root_idx = ls.rev_full & lut_mask;
                const std::uint32_t re = lut[static_cast<std::size_t>(root_idx)];
                const int sb = static_cast<int>(re & 0xFFu);
                const std::size_t soff = static_cast<std::size_t>((re >> 8) & 0xFFFFFu);
                const int sub_len = static_cast<int>(ls.len) - lut_bits;
                const int sub_rev = static_cast<int>(ls.rev_full) >> lut_bits;
                const int sub_size = 1 << sb;
                const int step = 1 << sub_len;
                const std::uint32_t entry = make_entry(ls.sym, sub_len);
                if (entry != 0) {
                    for (int fill = sub_rev; fill < sub_size; fill += step) {
                        sub_lut[soff + static_cast<std::size_t>(fill)] = entry;
                    }
                }
            }
        }
        return true;
    }

    bool build(std::span<const std::uint8_t> lengths) noexcept { return build_core(lengths, 0); }
    bool build_lit(std::span<const std::uint8_t> lengths) noexcept { return build_core(lengths, 1); }
    bool build_dist(std::span<const std::uint8_t> lengths) noexcept { return build_core(lengths, 2); }

    inline std::optional<std::uint16_t> decode_slow(BitReader& br) const noexcept {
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

    inline std::optional<std::uint16_t> decode(BitReader& br) const noexcept {
        const std::uint32_t look = br.peek_bits(FastBits);
        const std::uint8_t fl = fast_len[look];
        if (fl != 0 && br.avail_bits() >= fl) [[likely]] {
            br.drop_bits(fl);
            return fast_sym[look];
        }
        return decode_slow(br);
    }
};

struct FixedHuffPair {
    HuffTree lit{};
    HuffTree dist{};
    FixedHuffPair() noexcept {
        std::array<std::uint8_t, 288> ll{};
        for (int i = 0; i <= 143; ++i) ll[static_cast<std::size_t>(i)] = 8;
        for (int i = 144; i <= 255; ++i) ll[static_cast<std::size_t>(i)] = 9;
        for (int i = 256; i <= 279; ++i) ll[static_cast<std::size_t>(i)] = 7;
        for (int i = 280; i <= 287; ++i) ll[static_cast<std::size_t>(i)] = 8;
        std::array<std::uint8_t, 32> dl{};
        dl.fill(5);
        (void)lit.build_lit(ll);
        (void)dist.build_dist(dl);
    }
};

const FixedHuffPair& fixed_huff_trees() noexcept {
    static const FixedHuffPair kFixed{};
    return kFixed;
}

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

consteval std::array<std::uint8_t, 259> build_len_code_lut() noexcept {
    std::array<std::uint8_t, 259> lut{};
    for (int len = 3; len <= 258; ++len) {
        for (int i = 28; i >= 0; --i) {
            if (len >= LenBase[static_cast<std::size_t>(i)]) {
                lut[static_cast<std::size_t>(len)] = static_cast<std::uint8_t>(i);
                break;
            }
        }
    }
    return lut;
}

consteval std::array<std::uint8_t, 512> build_dist_code_lut() noexcept {
    std::array<std::uint8_t, 512> lut{};
    for (int d = 1; d <= 256; ++d) {
        for (int i = 29; i >= 0; --i) {
            if (d >= DistBase[static_cast<std::size_t>(i)]) {
                lut[static_cast<std::size_t>(d - 1)] = static_cast<std::uint8_t>(i);
                break;
            }
        }
    }
    for (int hi = 0; hi < 256; ++hi) {
        int d = (hi << 7) + 1;
        for (int i = 29; i >= 0; --i) {
            if (d >= DistBase[static_cast<std::size_t>(i)]) {
                lut[static_cast<std::size_t>(256 + hi)] = static_cast<std::uint8_t>(i);
                break;
            }
        }
    }
    return lut;
}

inline constexpr auto FixedLitCodes = build_fixed_lit_rev_codes();
inline constexpr auto FixedLitLens = build_fixed_lit_lens();
inline constexpr auto FixedDistRev5 = build_fixed_dist_rev5();

consteval std::array<std::uint32_t, 259> build_packed_lengths() noexcept {
    const auto codes = build_len_code_lut();
    std::array<std::uint32_t, 259> packed{};
    for (std::size_t len = 3; len <= 258; ++len) {
        const auto code = codes[len];
        const auto sym = 257 + code;
        const auto bits = FixedLitLens[sym];
        packed[len] = FixedLitCodes[sym] | ((len - LenBase[code]) << bits)
                    | (static_cast<std::uint32_t>(bits + LenExtra[code]) << 16);
    }
    return packed;
}
inline constexpr auto PackedLength = build_packed_lengths();

inline constexpr auto LenCodeLut = build_len_code_lut();
inline constexpr auto DistCodeLut = build_dist_code_lut();

#if defined(__aarch64__) || defined(_M_ARM64) || defined(__x86_64__) || defined(_M_X64)
// Distances 1–256 need at most 11 bits: keep the encoded word and its width together.
consteval std::array<std::uint16_t, 256> build_near_distances() noexcept {
    std::array<std::uint16_t, 256> packed{};
    const auto codes = build_dist_code_lut();
    for (unsigned i = 0; i < packed.size(); ++i) {
        const auto code = codes[i];
        packed[i] = FixedDistRev5[code] | ((i + 1 - DistBase[code]) << 5) | ((5u + DistExtra[code]) << 11);
    }
    return packed;
}
inline constexpr auto NearDistance = build_near_distances();
#endif

} // namespace

#if (defined(__x86_64__) || defined(_M_X64)) && defined(__PCLMUL__)
inline std::uint32_t crc32_x64_reduce_128(__m128i x) noexcept {
    constexpr std::uint64_t kFold64 = static_cast<std::uint64_t>(crc32_xpow_refl(64 + 32)) << 1;
    constexpr std::uint64_t kFold32 = static_cast<std::uint64_t>(crc32_xpow_refl(32 + 32)) << 1;
    constexpr std::uint64_t kMu     = 0x1F7011641ULL;
    constexpr std::uint64_t kPoly   = 0x1DB710641ULL;
    const __m128i mask32 = _mm_set_epi32(0, 0, 0, -1);
    const __m128i k56 = _mm_set_epi64x(static_cast<long long>(kFold32), static_cast<long long>(kFold64));
    const __m128i kmp = _mm_set_epi64x(static_cast<long long>(kPoly), static_cast<long long>(kMu));
    const __m128i t1 = _mm_xor_si128(_mm_clmulepi64_si128(x, k56, 0x00), _mm_srli_si128(x, 8));
    const __m128i t2 = _mm_xor_si128(_mm_clmulepi64_si128(_mm_and_si128(t1, mask32), k56, 0x10), _mm_srli_si128(t1, 4));
    const __m128i q  = _mm_and_si128(_mm_clmulepi64_si128(_mm_and_si128(t2, mask32), kmp, 0x00), mask32);
    const __m128i p  = _mm_xor_si128(_mm_clmulepi64_si128(q, kmp, 0x10), t2);
    return static_cast<std::uint32_t>(_mm_extract_epi32(p, 1));
}

// Put 4..15 bytes at the high end of a zero-padded block. Both loads stay
// in the input span, even for an unaligned record at the end of a page.
template<unsigned Half>
inline std::uint32_t crc32_short(std::uint32_t c, const std::uint8_t* p, std::size_t len) noexcept {
    alignas(16) static constexpr auto order = [] {
        std::array<std::array<std::uint8_t, 16>, Half> m{};
        for (unsigned tail = 0; tail < Half; ++tail) {
            m[tail].fill(0x80);
            for (unsigned i = 0; i < Half; ++i) m[tail][16 - Half - tail + i] = static_cast<std::uint8_t>(i);
            for (unsigned i = 0; i < tail; ++i) m[tail][16 - tail + i] = static_cast<std::uint8_t>(2 * Half - tail + i);
        }
        return m;
    }();
    __m128i x;
    if constexpr (Half == 8) {
        x = _mm_set_epi64x(read_u64_le(p + len - 8), read_u64_le(p) ^ c);
    } else {
        x = _mm_set_epi32(0, 0, read_u32_le(p + len - 4), read_u32_le(p) ^ c);
    }
    const auto shuffle = _mm_load_si128(reinterpret_cast<const __m128i*>(order[len - Half].data()));
    return ~crc32_x64_reduce_128(_mm_shuffle_epi8(x, shuffle));
}

template<unsigned Bits>
inline __m128i crc32_coeff() noexcept {
    return _mm_set_epi64x(std::uint64_t{crc32_xpow_refl(Bits - 32)} << 1,
                          std::uint64_t{crc32_xpow_refl(Bits + 32)} << 1);
}

// SSE4.2 CRC32 computes Castagnoli. ZIP and gzip require the IEEE polynomial.
// Fold the final 1..15 bytes into the pending block before reducing it. The
// overlapping load always ends at the last byte of the caller's span.
inline std::uint32_t crc32_finish(__m128i x, const std::uint8_t* p, std::size_t len) noexcept {
    const auto k = crc32_coeff<128>();
    while (len >= 16) {
        x = _mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p)),
            _mm_xor_si128(_mm_clmulepi64_si128(x, k, 0), _mm_clmulepi64_si128(x, k, 0x11)));
        p += 16;
        len -= 16;
    }
    if (len != 0) {
        alignas(16) static constexpr std::uint8_t shifts[] = {
            128,128,128,128,128,128,128,128,128,128,128,128,128,128,128,128,
            0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,
            128,128,128,128,128,128,128,128,128,128,128,128,128,128,128,128
        };
        auto left = _mm_loadu_si128(reinterpret_cast<const __m128i*>(shifts + len));
        auto right = _mm_loadu_si128(reinterpret_cast<const __m128i*>(shifts + 16 + len));
        auto suffix = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + len - 16));
        auto a = _mm_shuffle_epi8(x, left);
        auto b = _mm_blendv_epi8(_mm_shuffle_epi8(x, right), suffix, right);
        x = _mm_xor_si128(b, _mm_xor_si128(_mm_clmulepi64_si128(a, k, 0), _mm_clmulepi64_si128(a, k, 0x11)));
    }
    return ~crc32_x64_reduce_128(x);
}

#if defined(__clang__) || defined(__GNUC__)
template<unsigned Bits>
__attribute__((target("avx2,avx512f,vpclmulqdq")))
inline __m512i crc32_fold512(__m512i x, __m512i next) noexcept {
    const auto k = _mm512_broadcast_i32x4(crc32_coeff<Bits>());
    return _mm512_ternarylogic_epi64(next, _mm512_clmulepi64_epi128(x, k, 0),
                                    _mm512_clmulepi64_epi128(x, k, 0x11), 0x96);
}

__attribute__((target("avx2,avx512f,vpclmulqdq")))
std::uint32_t crc32_x64_fold512(std::uint32_t seed, const std::uint8_t* p, std::size_t len) noexcept {
    auto a = _mm512_xor_si512(_mm512_loadu_si512(p), _mm512_zextsi128_si512(_mm_cvtsi32_si128(seed)));
    auto b = _mm512_loadu_si512(p + 64);
    auto c = _mm512_loadu_si512(p + 128);
    auto d = _mm512_loadu_si512(p + 192);
    p += 256;
    len -= 256;
    while (len >= 256) {
        a = crc32_fold512<2048>(a, _mm512_loadu_si512(p));
        b = crc32_fold512<2048>(b, _mm512_loadu_si512(p + 64));
        c = crc32_fold512<2048>(c, _mm512_loadu_si512(p + 128));
        d = crc32_fold512<2048>(d, _mm512_loadu_si512(p + 192));
        p += 256;
        len -= 256;
    }
    a = crc32_fold512<1536>(a, d) ^ crc32_fold512<1024>(b, {}) ^ crc32_fold512<512>(c, {});
    while (len >= 64) {
        a = crc32_fold512<512>(a, _mm512_loadu_si512(p));
        p += 64;
        len -= 64;
    }
    auto k = _mm512_zextsi128_si512(crc32_coeff<384>());
    k = _mm512_inserti32x4(k, crc32_coeff<256>(), 1);
    k = _mm512_inserti32x4(k, crc32_coeff<128>(), 2);
    auto merged = _mm512_mask_mov_epi64(_mm512_clmulepi64_epi128(a, k, 0) ^
                                        _mm512_clmulepi64_epi128(a, k, 0x11), 0xc0, a);
    auto half = _mm512_castsi512_si256(merged) ^ _mm512_extracti64x4_epi64(merged, 1);
    return crc32_finish(_mm256_castsi256_si128(half) ^ _mm256_extracti128_si256(half, 1), p, len);
}

__attribute__((target("avx2,vpclmulqdq")))
std::uint32_t crc32_x64_fold_vpclmul(std::uint32_t c, const std::uint8_t* p, std::size_t len) noexcept {
    constexpr std::uint64_t kFold1024Lo = static_cast<std::uint64_t>(crc32_xpow_refl(1024 + 32)) << 1;
    constexpr std::uint64_t kFold1024Hi = static_cast<std::uint64_t>(crc32_xpow_refl(960 + 32)) << 1;
    constexpr std::uint64_t kFold512Lo  = static_cast<std::uint64_t>(crc32_xpow_refl(512 + 32)) << 1;
    constexpr std::uint64_t kFold512Hi  = static_cast<std::uint64_t>(crc32_xpow_refl(448 + 32)) << 1;
    constexpr std::uint64_t kFold384Lo  = static_cast<std::uint64_t>(crc32_xpow_refl(384 + 32)) << 1;
    constexpr std::uint64_t kFold384Hi  = static_cast<std::uint64_t>(crc32_xpow_refl(320 + 32)) << 1;
    constexpr std::uint64_t kFold256Lo  = static_cast<std::uint64_t>(crc32_xpow_refl(256 + 32)) << 1;
    constexpr std::uint64_t kFold256Hi  = static_cast<std::uint64_t>(crc32_xpow_refl(192 + 32)) << 1;
    constexpr std::uint64_t kFold128Lo  = static_cast<std::uint64_t>(crc32_xpow_refl(128 + 32)) << 1;
    constexpr std::uint64_t kFold128Hi  = static_cast<std::uint64_t>(crc32_xpow_refl(64 + 32)) << 1;

    const __m256i rk1024 = _mm256_broadcastsi128_si256(_mm_set_epi64x(static_cast<long long>(kFold1024Hi), static_cast<long long>(kFold1024Lo)));
    const __m256i rk512  = _mm256_broadcastsi128_si256(_mm_set_epi64x(static_cast<long long>(kFold512Hi),  static_cast<long long>(kFold512Lo)));

    __m256i y0 = _mm256_xor_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + 0)),
                                  _mm256_zextsi128_si256(_mm_cvtsi32_si128(static_cast<int>(c))));
    __m256i y1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + 32));
    __m256i y2 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + 64));
    __m256i y3 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + 96));
    p += 128;
    len -= 128;

    #define VPCLMUL_FOLD256(ACC, NEXT, RK) \
        _mm256_xor_si256((NEXT), _mm256_xor_si256(_mm256_clmulepi64_epi128((ACC), (RK), 0x00), \
                                                  _mm256_clmulepi64_epi128((ACC), (RK), 0x11)))

    while (len >= 128) {
        y0 = VPCLMUL_FOLD256(y0, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + 0)),  rk1024);
        y1 = VPCLMUL_FOLD256(y1, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + 32)), rk1024);
        y2 = VPCLMUL_FOLD256(y2, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + 64)), rk1024);
        y3 = VPCLMUL_FOLD256(y3, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + 96)), rk1024);
        p += 128;
        len -= 128;
    }

    // Fold 8 blocks (y0..y3) -> 4 blocks (y0, y1) using rk512
    y0 = VPCLMUL_FOLD256(y0, y2, rk512);
    y1 = VPCLMUL_FOLD256(y1, y3, rk512);
    while (len >= 64) {
        y0 = VPCLMUL_FOLD256(y0, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + 0)),  rk512);
        y1 = VPCLMUL_FOLD256(y1, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + 32)), rk512);
        p += 64;
        len -= 64;
    }
    #undef VPCLMUL_FOLD256

    const __m128i x0 = _mm256_castsi256_si128(y0);
    const __m128i x1 = _mm256_extracti128_si256(y0, 1);
    const __m128i x2 = _mm256_castsi256_si128(y1);
    const __m128i x3 = _mm256_extracti128_si256(y1, 1);

    const __m128i rk384 = _mm_set_epi64x(static_cast<long long>(kFold384Hi), static_cast<long long>(kFold384Lo));
    const __m128i rk256 = _mm_set_epi64x(static_cast<long long>(kFold256Hi), static_cast<long long>(kFold256Lo));
    const __m128i rk128 = _mm_set_epi64x(static_cast<long long>(kFold128Hi), static_cast<long long>(kFold128Lo));
    __m128i x = _mm_xor_si128(
        _mm_xor_si128(_mm_xor_si128(_mm_clmulepi64_si128(x0, rk384, 0x00), _mm_clmulepi64_si128(x0, rk384, 0x11)),
                      _mm_xor_si128(_mm_clmulepi64_si128(x1, rk256, 0x00), _mm_clmulepi64_si128(x1, rk256, 0x11))),
        _mm_xor_si128(x3, _mm_xor_si128(_mm_clmulepi64_si128(x2, rk128, 0x00), _mm_clmulepi64_si128(x2, rk128, 0x11))));
    return crc32_finish(x, p, len);
}
#endif

inline std::uint32_t crc32_x64_fold_sse(std::uint32_t c, const std::uint8_t* p, std::size_t len) noexcept {
    constexpr std::uint64_t kFold1024Lo = static_cast<std::uint64_t>(crc32_xpow_refl(1024 + 32)) << 1;
    constexpr std::uint64_t kFold1024Hi = static_cast<std::uint64_t>(crc32_xpow_refl(960 + 32)) << 1;
    constexpr std::uint64_t kFold512Lo  = static_cast<std::uint64_t>(crc32_xpow_refl(512 + 32)) << 1;
    constexpr std::uint64_t kFold512Hi  = static_cast<std::uint64_t>(crc32_xpow_refl(448 + 32)) << 1;
    constexpr std::uint64_t kFold384Lo  = static_cast<std::uint64_t>(crc32_xpow_refl(384 + 32)) << 1;
    constexpr std::uint64_t kFold384Hi  = static_cast<std::uint64_t>(crc32_xpow_refl(320 + 32)) << 1;
    constexpr std::uint64_t kFold256Lo  = static_cast<std::uint64_t>(crc32_xpow_refl(256 + 32)) << 1;
    constexpr std::uint64_t kFold256Hi  = static_cast<std::uint64_t>(crc32_xpow_refl(192 + 32)) << 1;
    constexpr std::uint64_t kFold128Lo  = static_cast<std::uint64_t>(crc32_xpow_refl(128 + 32)) << 1;
    constexpr std::uint64_t kFold128Hi  = static_cast<std::uint64_t>(crc32_xpow_refl(64 + 32)) << 1;

    const __m128i rk1024 = _mm_set_epi64x(static_cast<long long>(kFold1024Hi), static_cast<long long>(kFold1024Lo));
    const __m128i rk512  = _mm_set_epi64x(static_cast<long long>(kFold512Hi),  static_cast<long long>(kFold512Lo));
    const __m128i rk128  = _mm_set_epi64x(static_cast<long long>(kFold128Hi),  static_cast<long long>(kFold128Lo));

    __m128i x0 = _mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 0)), _mm_cvtsi32_si128(static_cast<int>(c)));
    __m128i x1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 16));
    __m128i x2 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 32));
    __m128i x3 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 48));
    p += 64;
    len -= 64;

    auto fold = [](__m128i acc, __m128i next_blk, __m128i rk) noexcept -> __m128i {
        __m128i lo = _mm_clmulepi64_si128(acc, rk, 0x00);
        __m128i hi = _mm_clmulepi64_si128(acc, rk, 0x11);
        return _mm_xor_si128(next_blk, _mm_xor_si128(lo, hi));
    };

    if (len >= 128) {
        __m128i x4 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 0));
        __m128i x5 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 16));
        __m128i x6 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 32));
        __m128i x7 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 48));
        p += 64;
        len -= 64;
        while (len >= 128) {
            x0 = fold(x0, _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 0)),   rk1024);
            x1 = fold(x1, _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 16)),  rk1024);
            x2 = fold(x2, _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 32)),  rk1024);
            x3 = fold(x3, _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 48)),  rk1024);
            x4 = fold(x4, _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 64)),  rk1024);
            x5 = fold(x5, _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 80)),  rk1024);
            x6 = fold(x6, _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 96)),  rk1024);
            x7 = fold(x7, _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 112)), rk1024);
            p += 128;
            len -= 128;
        }
        x0 = fold(x0, x4, rk512);
        x1 = fold(x1, x5, rk512);
        x2 = fold(x2, x6, rk512);
        x3 = fold(x3, x7, rk512);
    }

    while (len >= 64) {
        x0 = fold(x0, _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 0)),  rk512);
        x1 = fold(x1, _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 16)), rk512);
        x2 = fold(x2, _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 32)), rk512);
        x3 = fold(x3, _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 48)), rk512);
        p += 64;
        len -= 64;
    }

    const __m128i rk384 = _mm_set_epi64x(static_cast<long long>(kFold384Hi), static_cast<long long>(kFold384Lo));
    const __m128i rk256 = _mm_set_epi64x(static_cast<long long>(kFold256Hi), static_cast<long long>(kFold256Lo));
    const auto zero = _mm_setzero_si128();
    __m128i x = _mm_xor_si128(
        _mm_xor_si128(fold(x0, zero, rk384), fold(x1, zero, rk256)),
        fold(x2, x3, rk128));
    return crc32_finish(x, p, len);
}
#endif

#if defined(__aarch64__) && defined(__ARM_FEATURE_CRC32) && defined(__ARM_FEATURE_CRYPTO)
template <std::size_t ShiftBits>
inline uint64x2_t crc32_arm_pmull_fold(uint64x2_t acc, uint64x2_t next_blk) noexcept {
    constexpr std::uint64_t kLo = static_cast<std::uint64_t>(crc32_xpow_refl(ShiftBits + 32)) << 1;
    constexpr std::uint64_t kHi = static_cast<std::uint64_t>(crc32_xpow_refl(ShiftBits - 64 + 32)) << 1;
    const poly64x2_t rk = vreinterpretq_p64_u64(uint64x2_t{kLo, kHi});
    const poly64x2_t pa = vreinterpretq_p64_u64(acc);
    const uint64x2_t lo = vreinterpretq_u64_p128(vmull_p64(vgetq_lane_p64(pa, 0), vgetq_lane_p64(rk, 0)));
    const uint64x2_t hi = vreinterpretq_u64_p128(vmull_high_p64(pa, rk));
    return veorq_u64(next_blk, veorq_u64(lo, hi));
}
#endif

std::uint32_t crc32(std::span<const std::uint8_t> data, std::uint32_t seed) noexcept {
    std::uint32_t c = ~seed;
    const std::uint8_t* p = data.data();
    std::size_t len = data.size();
#if defined(__aarch64__) && defined(__ARM_FEATURE_CRC32)
    if (len < 64) return ~crc32_arm_serial(c, p, len);
#if defined(__ARM_FEATURE_CRYPTO)
    // 8-way NEON PMULL folding (128 B/iter) + 2-instruction hardware __crc32d reduction (saturates ASIMD PMULL + memory BW!)
    auto load16 = [](const std::uint8_t* ptr) noexcept -> uint64x2_t {
        return vreinterpretq_u64_u8(vld1q_u8(ptr));
    };
    uint64x2_t s0 = veorq_u64(load16(p + 0), uint64x2_t{static_cast<std::uint64_t>(c), 0ULL});
    uint64x2_t s1 = load16(p + 16);
    uint64x2_t s2 = load16(p + 32);
    uint64x2_t s3 = load16(p + 48);
    p += 64;
    len -= 64;

    if (len >= 128) {
        uint64x2_t s4 = load16(p + 0);
        uint64x2_t s5 = load16(p + 16);
        uint64x2_t s6 = load16(p + 32);
        uint64x2_t s7 = load16(p + 48);
        p += 64;
        len -= 64;
        while (len >= 128) {
            s0 = crc32_arm_pmull_fold<1024>(s0, load16(p + 0));
            s1 = crc32_arm_pmull_fold<1024>(s1, load16(p + 16));
            s2 = crc32_arm_pmull_fold<1024>(s2, load16(p + 32));
            s3 = crc32_arm_pmull_fold<1024>(s3, load16(p + 48));
            s4 = crc32_arm_pmull_fold<1024>(s4, load16(p + 64));
            s5 = crc32_arm_pmull_fold<1024>(s5, load16(p + 80));
            s6 = crc32_arm_pmull_fold<1024>(s6, load16(p + 96));
            s7 = crc32_arm_pmull_fold<1024>(s7, load16(p + 112));
            p += 128;
            len -= 128;
        }
        s0 = crc32_arm_pmull_fold<512>(s0, s4);
        s1 = crc32_arm_pmull_fold<512>(s1, s5);
        s2 = crc32_arm_pmull_fold<512>(s2, s6);
        s3 = crc32_arm_pmull_fold<512>(s3, s7);
    }

    while (len >= 64) {
        s0 = crc32_arm_pmull_fold<512>(s0, load16(p + 0));
        s1 = crc32_arm_pmull_fold<512>(s1, load16(p + 16));
        s2 = crc32_arm_pmull_fold<512>(s2, load16(p + 32));
        s3 = crc32_arm_pmull_fold<512>(s3, load16(p + 48));
        p += 64;
        len -= 64;
    }

    const uint64x2_t zero = vdupq_n_u64(0);
    uint64x2_t x = veorq_u64(
        crc32_arm_pmull_fold<384>(s0, s3),
        veorq_u64(crc32_arm_pmull_fold<256>(s1, zero), crc32_arm_pmull_fold<128>(s2, zero)));
    while (len >= 16) {
        x = crc32_arm_pmull_fold<128>(x, load16(p));
        p += 16;
        len -= 16;
    }
    c = __crc32d(0u, vgetq_lane_u64(x, 0));
    c = __crc32d(c, vgetq_lane_u64(x, 1));
#endif
    return ~crc32_arm_serial(c, p, len);
#elif (defined(__x86_64__) || defined(_M_X64)) && defined(__PCLMUL__)
    if (len < 16) {
        if (len >= 8) return crc32_short<8>(c, p, len);
        if (len >= 4) return crc32_short<4>(c, p, len);
        return ~crc32_slice8_raw(c, p, len);
    }
    if (len < 64) {
        const auto x = _mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p)), _mm_cvtsi32_si128(c));
        return crc32_finish(x, p + 16, len - 16);
    }
#if defined(__clang__) || defined(__GNUC__)
    if (len >= 128) {
        static const bool has_vpclmul = []() noexcept -> bool {
            __builtin_cpu_init();
            return __builtin_cpu_supports("avx2") && __builtin_cpu_supports("vpclmulqdq");
        }();
        if (has_vpclmul) {
            if (len >= 256 && __builtin_cpu_supports("avx512f")) return crc32_x64_fold512(c, p, len);
            return crc32_x64_fold_vpclmul(c, p, len);
        }
    }
#endif
    return crc32_x64_fold_sse(c, p, len);
#else
    return ~crc32_slice8_raw(c, p, len);
#endif
}

#if (defined(__x86_64__) || defined(_M_X64)) && (defined(__clang__) || defined(__GNUC__))
[[gnu::noinline]] __attribute__((target("avx2")))
static void adler32_avx2(std::uint32_t& s1, std::uint32_t& s2, const std::uint8_t*& p, std::size_t& rem) noexcept {
    constexpr std::uint32_t Mod = 65521u;
    const __m256i zero = _mm256_setzero_si256();
    const __m256i weights = _mm256_setr_epi8(
        32, 31, 30, 29, 28, 27, 26, 25, 24, 23, 22, 21, 20, 19, 18, 17,
        16, 15, 14, 13, 12, 11, 10,  9,  8,  7,  6,  5,  4,  3,  2,  1);
    const __m256i ones = _mm256_set1_epi16(1);
    while (rem >= 32) {
        // Max 1-lane wsum per block = (32+31+30+29)*255 = 31110; 1024 blocks -> 31.8M << 2^31.
        const std::size_t blocks = std::min<std::size_t>(rem >> 5, 1024);
        __m256i run = zero;
        __m256i prev = zero;
        __m256i v_wsum = zero;
        for (std::size_t b = 0; b < blocks; ++b, p += 32) {
            prev = _mm256_add_epi64(prev, run);
            const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p));
            run = _mm256_add_epi64(run, _mm256_sad_epu8(v, zero));
            v_wsum = _mm256_add_epi32(v_wsum, _mm256_madd_epi16(_mm256_maddubs_epi16(v, weights), ones));
        }
        const __m128i run_sum = _mm_add_epi64(_mm256_castsi256_si128(run), _mm256_extracti128_si256(run, 1));
        const std::uint64_t s1_run = static_cast<std::uint64_t>(_mm_cvtsi128_si64(_mm_add_epi64(run_sum, _mm_srli_si128(run_sum, 8))));
        const __m128i prev_sum = _mm_add_epi64(_mm256_castsi256_si128(prev), _mm256_extracti128_si256(prev, 1));
        const std::uint64_t sum_prev_s1 = static_cast<std::uint64_t>(_mm_cvtsi128_si64(_mm_add_epi64(prev_sum, _mm_srli_si128(prev_sum, 8))));
        const __m128i w128 = _mm_add_epi32(_mm256_castsi256_si128(v_wsum), _mm256_extracti128_si256(v_wsum, 1));
        const __m128i w64 = _mm_add_epi32(w128, _mm_srli_si128(w128, 8));
        const std::uint32_t wsum = static_cast<std::uint32_t>(_mm_cvtsi128_si32(_mm_add_epi32(w64, _mm_srli_si128(w64, 4))));
        const std::uint64_t s2_wide = static_cast<std::uint64_t>(s2)
            + 32ULL * (static_cast<std::uint64_t>(blocks) * s1 + sum_prev_s1) + wsum;
        s1 = static_cast<std::uint32_t>((static_cast<std::uint64_t>(s1) + s1_run) % Mod);
        s2 = static_cast<std::uint32_t>(s2_wide % Mod);
        rem -= blocks << 5;
    }
}

[[gnu::noinline]] __attribute__((target("avx512f,avx512bw")))
static void adler32_avx512(std::uint32_t& s1, std::uint32_t& s2, const std::uint8_t*& p, std::size_t& rem) noexcept {
    constexpr std::uint32_t Mod = 65521u;
    const __m512i zero = _mm512_setzero_si512();
    const __m512i weights = _mm512_set_epi8(
        1,  2,  3,  4,  5,  6,  7,  8,  9, 10, 11, 12, 13, 14, 15, 16,
        17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32,
        33, 34, 35, 36, 37, 38, 39, 40, 41, 42, 43, 44, 45, 46, 47, 48,
        49, 50, 51, 52, 53, 54, 55, 56, 57, 58, 59, 60, 61, 62, 63, 64);
    const __m512i ones = _mm512_set1_epi16(1);
    while (rem >= 64) {
        // 512 * 64 B = 32 KiB per reduction; max weighted sum 512 * 2080 * 255 fits in signed 32-bit lanes.
        const std::size_t blocks = std::min<std::size_t>(rem >> 6, 512);
        __m512i run = zero;
        __m512i prev = zero;
        __m512i v_wsum = zero;
        for (std::size_t b = 0; b < blocks; ++b, p += 64) {
            prev = _mm512_add_epi64(prev, run);
            const __m512i v = _mm512_loadu_si512(p);
            run = _mm512_add_epi64(run, _mm512_sad_epu8(v, zero));
            v_wsum = _mm512_add_epi32(v_wsum, _mm512_madd_epi16(_mm512_maddubs_epi16(v, weights), ones));
        }
        const std::uint64_t s1_run = static_cast<std::uint64_t>(_mm512_reduce_add_epi64(run));
        const std::uint64_t sum_prev_s1 = static_cast<std::uint64_t>(_mm512_reduce_add_epi64(prev));
        const std::uint32_t wsum = static_cast<std::uint32_t>(_mm512_reduce_add_epi32(v_wsum));
        const std::uint64_t s2_wide = static_cast<std::uint64_t>(s2)
            + 64ULL * (static_cast<std::uint64_t>(blocks) * s1 + sum_prev_s1) + wsum;
        s1 = static_cast<std::uint32_t>((static_cast<std::uint64_t>(s1) + s1_run) % Mod);
        s2 = static_cast<std::uint32_t>(s2_wide % Mod);
        rem -= blocks << 6;
    }
    _mm256_zeroupper();
}
#endif

std::uint32_t adler32(std::span<const std::uint8_t> data) noexcept {
    constexpr std::uint32_t Mod = 65521u;
    std::uint32_t s1 = 1, s2 = 0;
    const std::uint8_t* p = data.data();
    std::size_t rem = data.size();

#if defined(__aarch64__) || defined(__ARM_NEON)
#if defined(__aarch64__) && defined(__ARM_FEATURE_DOTPROD)
    if (rem >= 64) {
        const uint8x16_t ones = vdupq_n_u8(1);
        static constexpr std::uint8_t kW0[16] = {64, 63, 62, 61, 60, 59, 58, 57, 56, 55, 54, 53, 52, 51, 50, 49};
        static constexpr std::uint8_t kW1[16] = {48, 47, 46, 45, 44, 43, 42, 41, 40, 39, 38, 37, 36, 35, 34, 33};
        static constexpr std::uint8_t kW2[16] = {32, 31, 30, 29, 28, 27, 26, 25, 24, 23, 22, 21, 20, 19, 18, 17};
        static constexpr std::uint8_t kW3[16] = {16, 15, 14, 13, 12, 11, 10,  9,  8,  7,  6,  5,  4,  3,  2,  1};
        const uint8x16_t w0 = vld1q_u8(kW0);
        const uint8x16_t w1 = vld1q_u8(kW1);
        const uint8x16_t w2 = vld1q_u8(kW2);
        const uint8x16_t w3 = vld1q_u8(kW3);
        while (rem >= 64) {
            // 512 * 64B = 32 KiB per reduction; max lane prev = 533M << 2^32, horizontal sum widened to u64.
            const std::size_t blocks = std::min<std::size_t>(rem >> 6, 512);
            uint32x4_t prev = vdupq_n_u32(0);
            uint32x4_t run = vdupq_n_u32(0);
            uint32x4_t wsum = vdupq_n_u32(0);
            for (std::size_t b = 0; b < blocks; ++b, p += 64) {
                prev = vaddq_u32(prev, run);
                const uint8x16_t v0 = vld1q_u8(p + 0);
                const uint8x16_t v1 = vld1q_u8(p + 16);
                const uint8x16_t v2 = vld1q_u8(p + 32);
                const uint8x16_t v3 = vld1q_u8(p + 48);
                run  = vdotq_u32(run,  v0, ones);
                wsum = vdotq_u32(wsum, v0, w0);
                run  = vdotq_u32(run,  v1, ones);
                wsum = vdotq_u32(wsum, v1, w1);
                run  = vdotq_u32(run,  v2, ones);
                wsum = vdotq_u32(wsum, v2, w2);
                run  = vdotq_u32(run,  v3, ones);
                wsum = vdotq_u32(wsum, v3, w3);
            }
            const std::uint64_t sum_prev = vaddvq_u64(vpaddlq_u32(prev));
            const std::uint64_t sum_run  = vaddvq_u64(vpaddlq_u32(run));
            const std::uint64_t sum_w    = vaddvq_u64(vpaddlq_u32(wsum));
            const std::uint64_t s2_wide = static_cast<std::uint64_t>(s2)
                + 64ULL * (static_cast<std::uint64_t>(blocks) * s1 + sum_prev)
                + sum_w;
            s1 = static_cast<std::uint32_t>((static_cast<std::uint64_t>(s1) + sum_run) % Mod);
            s2 = static_cast<std::uint32_t>(s2_wide % Mod);
            rem -= blocks << 6;
        }
    }
#elif defined(__aarch64__)
    // Keep column totals and inter-block sums in vectors; only reduce after a full batch.
    if (rem >= 128) {
        const uint16x8_t w_lo{16, 15, 14, 13, 12, 11, 10, 9};
        const uint16x8_t w_hi{8, 7, 6, 5, 4, 3, 2, 1};
        while (rem >= 16) {
            const std::size_t blocks = std::min<std::size_t>(rem >> 4, 255);
            uint32x4_t prev = vdupq_n_u32(0);
            uint32x4_t run = vdupq_n_u32(0);
            uint16x8_t col_lo = vdupq_n_u16(0);
            uint16x8_t col_hi = vdupq_n_u16(0);
            for (std::size_t b = 0; b < blocks; ++b, p += 16) {
                const uint8x16_t v = vld1q_u8(p);
                prev = vaddq_u32(prev, run);
                run = vpadalq_u16(run, vpaddlq_u8(v));
                col_lo = vaddw_u8(col_lo, vget_low_u8(v));
                col_hi = vaddw_high_u8(col_hi, v);
            }
            auto weights = vmull_u16(vget_low_u16(col_lo), vget_low_u16(w_lo));
            weights = vmlal_high_u16(weights, col_lo, w_lo);
            weights = vmlal_u16(weights, vget_low_u16(col_hi), vget_low_u16(w_hi));
            weights = vmlal_high_u16(weights, col_hi, w_hi);
            const std::uint64_t s2_wide = static_cast<std::uint64_t>(s2)
                + 16ULL * (static_cast<std::uint64_t>(blocks) * s1 + vaddvq_u32(prev))
                + vaddvq_u32(weights);
            s1 = static_cast<std::uint32_t>((static_cast<std::uint64_t>(s1) + vaddvq_u32(run)) % Mod);
            s2 = static_cast<std::uint32_t>(s2_wide % Mod);
            rem -= blocks << 4;
        }
    }
#endif
    static constexpr std::uint8_t kWeights[16] = {16, 15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1};
    const uint8x16_t vw = vld1q_u8(kWeights);
    const uint8x8_t vw_lo = vget_low_u8(vw);
    const uint8x8_t vw_hi = vget_high_u8(vw);
    while (rem >= 16) {
        const std::size_t blocks = std::min<std::size_t>(rem >> 4, 173); // 173 * 16 = 2768 B (zero u32 overflow)
        std::uint64_t sum_prev_s1 = 0;
        uint32x4_t v_s1 = vdupq_n_u32(0);
        uint32x4_t v_wsum = vdupq_n_u32(0);
        for (std::size_t b = 0; b < blocks; ++b, p += 16) {
            sum_prev_s1 += vaddvq_u32(v_s1);
            uint8x16_t v = vld1q_u8(p);
            uint16x8_t psum = vpaddlq_u8(v);
            v_s1 = vpadalq_u16(v_s1, psum);
            uint16x8_t wlo = vmull_u8(vget_low_u8(v), vw_lo);
            uint16x8_t whi = vmull_u8(vget_high_u8(v), vw_hi);
            v_wsum = vpadalq_u16(v_wsum, wlo);
            v_wsum = vpadalq_u16(v_wsum, whi);
        }
        std::uint64_t s2_wide = static_cast<std::uint64_t>(s2)
            + 16ULL * (static_cast<std::uint64_t>(blocks) * s1 + sum_prev_s1)
            + vaddvq_u32(v_wsum);
        s1 = static_cast<std::uint32_t>((static_cast<std::uint64_t>(s1) + vaddvq_u32(v_s1)) % Mod);
        s2 = static_cast<std::uint32_t>(s2_wide % Mod);
        rem -= blocks << 4;
    }
#elif (defined(__x86_64__) || defined(_M_X64)) && defined(__SSE2__)
#if defined(__clang__) || defined(__GNUC__)
    if (rem >= 64) {
        static const bool has_avx512bw = []() noexcept -> bool {
            __builtin_cpu_init();
            return __builtin_cpu_supports("avx512bw") != 0;
        }();
        static const bool has_avx2 = []() noexcept -> bool {
            __builtin_cpu_init();
            return __builtin_cpu_supports("avx2") != 0;
        }();
        if (has_avx512bw) adler32_avx512(s1, s2, p, rem);
        else if (has_avx2) adler32_avx2(s1, s2, p, rem);
    }
#endif
#if defined(__SSSE3__)
    // PMADDUBSW's largest pair is 255 * (16 + 15), well below signed 16-bit saturation.
    if (rem >= 16) {
        const __m128i zero = _mm_setzero_si128();
        const __m128i weights = _mm_setr_epi8(16, 15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1);
        const __m128i ones = _mm_set1_epi16(1);
        if (data.size() == 16) {
            // One vector cannot reach the modulus, even for sixteen bytes of 0xFF.
            const auto v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p));
            const auto sad = _mm_sad_epu8(v, zero);
            const auto sum = _mm_cvtsi128_si32(_mm_add_epi64(sad, _mm_srli_si128(sad, 8)));
            const auto weighted = _mm_madd_epi16(_mm_maddubs_epi16(v, weights), ones);
            const auto half = _mm_add_epi32(weighted, _mm_srli_si128(weighted, 8));
            const auto wsum = _mm_cvtsi128_si32(_mm_add_epi32(half, _mm_srli_si128(half, 4)));
            return (static_cast<std::uint32_t>(16 + wsum) << 16) | static_cast<std::uint32_t>(1 + sum);
        }
        while (rem >= 16) {
            const std::size_t blocks = std::min<std::size_t>(rem >> 4, 347);
            __m128i run = zero;
            __m128i prev = zero;
            __m128i v_wsum = _mm_setzero_si128();
            for (std::size_t b = 0; b < blocks; ++b, p += 16) {
                prev = _mm_add_epi64(prev, run);
                const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p));
                run = _mm_add_epi64(run, _mm_sad_epu8(v, zero));
                v_wsum = _mm_add_epi32(v_wsum, _mm_madd_epi16(_mm_maddubs_epi16(v, weights), ones));
            }
            const auto sum_lanes = [](__m128i v) {
                return static_cast<std::uint64_t>(_mm_cvtsi128_si64(_mm_add_epi64(v, _mm_srli_si128(v, 8))));
            };
            const auto s1_run = sum_lanes(run);
            const auto sum_prev_s1 = sum_lanes(prev);
            __m128i h1 = _mm_add_epi32(v_wsum, _mm_srli_si128(v_wsum, 8));
            __m128i h2 = _mm_add_epi32(h1, _mm_srli_si128(h1, 4));
            std::uint32_t wsum = static_cast<std::uint32_t>(_mm_cvtsi128_si32(h2));
            std::uint64_t s2_wide = static_cast<std::uint64_t>(s2)
                + 16ULL * (static_cast<std::uint64_t>(blocks) * s1 + sum_prev_s1) + wsum;
            s1 = static_cast<std::uint32_t>((static_cast<std::uint64_t>(s1) + s1_run) % Mod);
            s2 = static_cast<std::uint32_t>(s2_wide % Mod);
            rem -= blocks << 4;
        }
    }
#else
    const __m128i zero = _mm_setzero_si128();
    const __m128i w_lo = _mm_setr_epi16(16, 15, 14, 13, 12, 11, 10, 9);
    const __m128i w_hi = _mm_setr_epi16(8, 7, 6, 5, 4, 3, 2, 1);
    while (rem >= 16) {
        const std::size_t blocks = std::min<std::size_t>(rem >> 4, 173);
        std::uint64_t s1_run = 0;
        std::uint64_t sum_prev_s1 = 0;
        __m128i v_wsum = _mm_setzero_si128();
        for (std::size_t b = 0; b < blocks; ++b, p += 16) {
            sum_prev_s1 += s1_run;
            __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p));
            __m128i sad = _mm_sad_epu8(v, zero);
            s1_run += static_cast<std::uint64_t>(_mm_cvtsi128_si64(sad))
                    + static_cast<std::uint64_t>(_mm_cvtsi128_si64(_mm_srli_si128(sad, 8)));
            __m128i vlo = _mm_unpacklo_epi8(v, zero);
            __m128i vhi = _mm_unpackhi_epi8(v, zero);
            v_wsum = _mm_add_epi32(v_wsum, _mm_madd_epi16(vlo, w_lo));
            v_wsum = _mm_add_epi32(v_wsum, _mm_madd_epi16(vhi, w_hi));
        }
        __m128i h1 = _mm_add_epi32(v_wsum, _mm_srli_si128(v_wsum, 8));
        __m128i h2 = _mm_add_epi32(h1, _mm_srli_si128(h1, 4));
        std::uint32_t wsum = static_cast<std::uint32_t>(_mm_cvtsi128_si32(h2));
        std::uint64_t s2_wide = static_cast<std::uint64_t>(s2)
            + 16ULL * (static_cast<std::uint64_t>(blocks) * s1 + sum_prev_s1) + wsum;
        s1 = static_cast<std::uint32_t>((static_cast<std::uint64_t>(s1) + s1_run) % Mod);
        s2 = static_cast<std::uint32_t>(s2_wide % Mod);
        rem -= blocks << 4;
    }
#endif
#endif
    while (rem > 0) {
        std::size_t chunk = std::min<std::size_t>(rem, 5552);
        for (std::size_t k = 0; k < chunk; ++k) {
            s1 += p[k];
            s2 += s1;
        }
        s1 %= Mod;
        s2 %= Mod;
        p += chunk;
        rem -= chunk;
    }
    return (s2 << 16) | s1;
}

namespace {

struct DeflateWorkspace {
    // Two 128 KiB tables hold 32-bit sliding-epoch positions, plus a reusable 128 KiB adaptive token ring.
    // Advancing base by a 32 KiB-aligned stride + 32 KiB makes all previous-call entries fail dist < 32768 automatically.
    std::array<std::uint32_t, 1u << 15> slots{};
    std::array<std::uint32_t, 32768> prev{};
    std::array<std::uint32_t, 32768> tokens{};
    std::uint32_t base = 32768u;
};

DeflateWorkspace& deflate_workspace() noexcept {
    thread_local DeflateWorkspace workspace;
    return workspace;
}

#if defined(__x86_64__)
__attribute__((target("avx2")))
int extend_match_avx2(const std::uint8_t* a, const std::uint8_t* b, int limit) noexcept {
    int i = 8;
    while (i + 64 <= limit) {
        const auto lo = _mm256_cmpeq_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(a + i)),
                                          _mm256_loadu_si256(reinterpret_cast<const __m256i*>(b + i)));
        const auto hi = _mm256_cmpeq_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(a + i + 32)),
                                          _mm256_loadu_si256(reinterpret_cast<const __m256i*>(b + i + 32)));
        if (_mm256_movemask_epi8(lo & hi) != -1) {
            const auto mask = static_cast<std::uint32_t>(_mm256_movemask_epi8(lo)) |
                              (static_cast<std::uint64_t>(_mm256_movemask_epi8(hi)) << 32);
            return i + std::countr_zero(~mask);
        }
        i += 64;
    }
    if (i + 32 <= limit) {
        const auto eq = _mm256_cmpeq_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(a + i)),
                                          _mm256_loadu_si256(reinterpret_cast<const __m256i*>(b + i)));
        i += std::countr_zero(~static_cast<unsigned>(_mm256_movemask_epi8(eq)));
    }
    return i;
}

__attribute__((target("avx512f,avx512bw")))
int extend_match_avx512(const std::uint8_t* a, const std::uint8_t* b, int limit) noexcept {
    int i = 8;
    while (i + 64 <= limit) {
        const auto eq = _mm512_cmpeq_epi8_mask(
            _mm512_loadu_si512(a + i), _mm512_loadu_si512(b + i));
        if (eq != ~0ULL) {
            _mm256_zeroupper();
            return i + std::countr_zero(~static_cast<std::uint64_t>(eq));
        }
        i += 64;
    }
    _mm256_zeroupper();
    if (i + 32 <= limit) {
        const auto eq = _mm256_cmpeq_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(a + i)),
                                          _mm256_loadu_si256(reinterpret_cast<const __m256i*>(b + i)));
        i += std::countr_zero(~static_cast<unsigned>(_mm256_movemask_epi8(eq)));
    }
    return i;
}
#endif

template<bool FastLevel, class EmitLiteral, class EmitMatch>
[[gnu::always_inline]] inline void emit_lz77_tokens(std::span<const std::uint8_t> input,
                                                   int max_chain_param,
                                                   int lazy_skip_param,
                                                   EmitLiteral emit_literal,
                                                   EmitMatch emit_match) {
    const std::size_t n = input.size();
    const std::uint8_t* const raw = input.data();

    constexpr std::size_t HashBits = 15;
    constexpr std::size_t WinMask = 32767u;
    auto& tls = deflate_workspace();
    const std::size_t stride = ((n + 32767uz) & ~32767uz) + 32768uz;
    if (stride > 0x70000000uz || tls.base > 0xF0000000u - static_cast<std::uint32_t>(stride)) [[unlikely]] {
        tls.slots.fill(0u);
        tls.prev.fill(0u);
        tls.base = 32768u;
    }
    const std::uint32_t base = tls.base;
    tls.base = base + static_cast<std::uint32_t>(stride);
    std::uint32_t* const slots = tls.slots.data();
    std::uint32_t* const prev = tls.prev.data();

    auto hash3_fast = [](const std::uint8_t* p) noexcept -> std::size_t {
        const std::uint32_t v = read_u32_le(p) & 0x00FFFFFFu;
        return static_cast<std::size_t>((v * 2654435761u) >> (32 - HashBits));
    };

    auto hash3_safe = [raw, n](std::size_t p) noexcept -> std::size_t {
        const std::uint32_t v = (p + 4 <= n)
            ? (read_u32_le(raw + p) & 0x00FFFFFFu)
            : (static_cast<std::uint32_t>(raw[p]) |
               (static_cast<std::uint32_t>(raw[p + 1]) << 8) |
               (static_cast<std::uint32_t>(raw[p + 2]) << 16));
        return static_cast<std::size_t>((v * 2654435761u) >> (32 - HashBits));
    };

    auto extend_match_after_8 = [](const std::uint8_t* pcur, const std::uint8_t* ppos, int max_len) noexcept -> int {
        int l = 8;
#if defined(__aarch64__) || defined(__ARM_NEON)
        while (l + 64 <= max_len) {
            const uint8x16_t d0 = veorq_u8(vld1q_u8(pcur + l),      vld1q_u8(ppos + l));
            const uint8x16_t d1 = veorq_u8(vld1q_u8(pcur + l + 16), vld1q_u8(ppos + l + 16));
            const uint8x16_t d2 = veorq_u8(vld1q_u8(pcur + l + 32), vld1q_u8(ppos + l + 32));
            const uint8x16_t d3 = veorq_u8(vld1q_u8(pcur + l + 48), vld1q_u8(ppos + l + 48));
            const uint8x16_t lo = vorrq_u8(d0, d1);
            const uint8x16_t hi = vorrq_u8(d2, d3);
            if (vmaxvq_u8(vorrq_u8(lo, hi)) == 0) {
                l += 64;
                continue;
            }
            if (vmaxvq_u8(lo) != 0) {
                const uint64x2_t u0 = vreinterpretq_u64_u8(d0);
                const std::uint64_t q0 = vgetq_lane_u64(u0, 0);
                if (q0 != 0) return l + (std::countr_zero(q0) >> 3);
                const std::uint64_t q1 = vgetq_lane_u64(u0, 1);
                if (q1 != 0) return l + 8 + (std::countr_zero(q1) >> 3);
                const uint64x2_t u1 = vreinterpretq_u64_u8(d1);
                const std::uint64_t q2 = vgetq_lane_u64(u1, 0);
                if (q2 != 0) return l + 16 + (std::countr_zero(q2) >> 3);
                const std::uint64_t q3 = vgetq_lane_u64(u1, 1);
                return l + 24 + (std::countr_zero(q3) >> 3);
            }
            const uint64x2_t u2 = vreinterpretq_u64_u8(d2);
            const std::uint64_t q4 = vgetq_lane_u64(u2, 0);
            if (q4 != 0) return l + 32 + (std::countr_zero(q4) >> 3);
            const std::uint64_t q5 = vgetq_lane_u64(u2, 1);
            if (q5 != 0) return l + 40 + (std::countr_zero(q5) >> 3);
            const uint64x2_t u3 = vreinterpretq_u64_u8(d3);
            const std::uint64_t q6 = vgetq_lane_u64(u3, 0);
            if (q6 != 0) return l + 48 + (std::countr_zero(q6) >> 3);
            const std::uint64_t q7 = vgetq_lane_u64(u3, 1);
            return l + 56 + (std::countr_zero(q7) >> 3);
        }
        while (l + 32 <= max_len) {
            const uint8x16_t d0 = veorq_u8(vld1q_u8(pcur + l), vld1q_u8(ppos + l));
            const uint8x16_t d1 = veorq_u8(vld1q_u8(pcur + l + 16), vld1q_u8(ppos + l + 16));
            if (vmaxvq_u8(vorrq_u8(d0, d1)) == 0) {
                l += 32;
                continue;
            }
            const uint64x2_t u0 = vreinterpretq_u64_u8(d0);
            const std::uint64_t q0 = vgetq_lane_u64(u0, 0);
            if (q0 != 0) return l + (std::countr_zero(q0) >> 3);
            const std::uint64_t q1 = vgetq_lane_u64(u0, 1);
            if (q1 != 0) return l + 8 + (std::countr_zero(q1) >> 3);
            const uint64x2_t u1 = vreinterpretq_u64_u8(d1);
            const std::uint64_t q2 = vgetq_lane_u64(u1, 0);
            if (q2 != 0) return l + 16 + (std::countr_zero(q2) >> 3);
            const std::uint64_t q3 = vgetq_lane_u64(u1, 1);
            return l + 24 + (std::countr_zero(q3) >> 3);
        }
#elif defined(__SSE2__)
#if defined(__x86_64__)
        if (max_len >= 40 && __builtin_cpu_supports("avx512bw")) {
            l = extend_match_avx512(pcur, ppos, max_len);
            if (l == max_len || pcur[l] != ppos[l]) return l;
        } else if (max_len >= 40 && __builtin_cpu_supports("avx2")) {
            l = extend_match_avx2(pcur, ppos, max_len);
            if (l == max_len || pcur[l] != ppos[l]) return l;
        }
#endif
        while (l + 16 <= max_len) {
            const __m128i eq = _mm_cmpeq_epi8(
                _mm_loadu_si128(reinterpret_cast<const __m128i*>(pcur + l)),
                _mm_loadu_si128(reinterpret_cast<const __m128i*>(ppos + l)));
            const unsigned mm = static_cast<unsigned>(_mm_movemask_epi8(eq)) ^ 0xFFFFu;
            if (mm != 0) return l + static_cast<int>(std::countr_zero(mm));
            l += 16;
        }
#endif
        while (l + 8 <= max_len) {
            const std::uint64_t diff = read_u64_le(pcur + l) ^ read_u64_le(ppos + l);
            if (diff != 0) return l + (std::countr_zero(diff) >> 3);
            l += 8;
        }
        while (l < max_len && pcur[l] == ppos[l]) ++l;
        return l;
    };

    const int max_chain = FastLevel ? 4 : max_chain_param;
    const int lazy_skip_insert = FastLevel ? 16 : lazy_skip_param;
    std::size_t pos = 0;

    // Branch-reduced hot loop: pos + 8 <= n guarantees 4-byte hash read and 8-byte SWAR match reads are in bounds.
    const std::size_t fast_limit = (n >= 8) ? (n - 8) : 0;
    while (pos <= fast_limit && n >= 8) {
        const std::uint8_t* const ppos = raw + pos;
        const std::size_t h = hash3_fast(ppos);
        const std::uint32_t pos_abs = base + static_cast<std::uint32_t>(pos);
        std::uint32_t cur = slots[h];
        prev[pos & WinMask] = cur;
        slots[h] = pos_abs;

        int best_len = 0;
        int best_dist = 0;
        if ((pos_abs - cur) - 1u < 32767u) {
            const int max_len = static_cast<int>(std::min<std::size_t>(258, n - pos));
            const std::uint64_t pos_w0 = read_u64_le(ppos);
            int chain = 0;
            while (chain < max_chain) {
                const std::uint32_t dist = pos_abs - cur;
                if (dist - 1u >= 32767u) break;
                const std::uint8_t* const pcur = ppos - dist;
                if (best_len == 0 || pcur[best_len] == ppos[best_len]) {
                    const std::uint64_t diff0 = read_u64_le(pcur) ^ pos_w0;
                    if ((diff0 & 0x00FFFFFFULL) == 0) {
                        const int l = (diff0 != 0) ? (std::countr_zero(diff0) >> 3) : extend_match_after_8(pcur, ppos, max_len);
                        if (l > best_len) {
                            best_len = l;
                            best_dist = static_cast<int>(dist);
                            if (l == max_len || (FastLevel && l >= 32)) break;
                        }
                    }
                }
                const std::uint32_t next_cur = prev[cur & WinMask];
                if (next_cur >= cur) break;
                cur = next_cur;
                ++chain;
            }
        }

        if (best_len >= 3) {
            emit_match(best_len, best_dist);
            if (best_len <= lazy_skip_insert) {
                if (pos + static_cast<std::size_t>(best_len) + 4 <= n) [[likely]] {
                    for (int k = 1; k < best_len; ++k) {
                        const std::size_t pk = pos + static_cast<std::size_t>(k);
                        const std::size_t hk = hash3_fast(raw + pk);
                        prev[pk & WinMask] = slots[hk];
                        slots[hk] = base + static_cast<std::uint32_t>(pk);
                    }
                } else {
                    for (int k = 1; k < best_len; ++k) {
                        const std::size_t pk = pos + static_cast<std::size_t>(k);
                        if (pk + 3 <= n) {
                            const std::size_t hk = hash3_safe(pk);
                            prev[pk & WinMask] = slots[hk];
                            slots[hk] = base + static_cast<std::uint32_t>(pk);
                        }
                    }
                }
            }
            pos += static_cast<std::size_t>(best_len);
        } else {
            emit_literal(raw[pos]);
            ++pos;
        }
    }

    // Tail loop (remaining < 8 bytes)
    while (pos < n) {
        int best_len = 0;
        int best_dist = 0;
        if (pos + 3 <= n) {
            const std::size_t h = hash3_safe(pos);
            const std::uint32_t pos_abs = base + static_cast<std::uint32_t>(pos);
            std::uint32_t cur = slots[h];
            prev[pos & WinMask] = cur;
            slots[h] = pos_abs;

            if ((pos_abs - cur) - 1u < 32767u) {
                const int max_len = static_cast<int>(n - pos);
                const std::uint8_t* const ppos = raw + pos;
                const std::uint16_t head2 = read_u16_le(ppos);
                const std::uint8_t b2 = ppos[2];
                int chain = 0;
                while (chain < max_chain) {
                    const std::uint32_t dist = pos_abs - cur;
                    if (dist - 1u >= 32767u) break;
                    const std::uint8_t* const pcur = ppos - dist;
                    if (pcur[best_len] == ppos[best_len] && read_u16_le(pcur) == head2 && pcur[2] == b2) {
                        int l = 3;
                        while (l < max_len && pcur[l] == ppos[l]) ++l;
                        if (l > best_len) {
                            best_len = l;
                            best_dist = static_cast<int>(dist);
                            if (l == max_len) break;
                        }
                    }
                    const std::uint32_t next_cur = prev[cur & WinMask];
                    if (next_cur >= cur) break;
                    cur = next_cur;
                    ++chain;
                }
            }
        }
        if (best_len >= 3) {
            emit_match(best_len, best_dist);
            if (best_len <= lazy_skip_insert) {
                for (int k = 1; k < best_len; ++k) {
                    const std::size_t pk = pos + static_cast<std::size_t>(k);
                    if (pk + 3 <= n) {
                        const std::size_t hk = hash3_safe(pk);
                        prev[pk & WinMask] = slots[hk];
                        slots[hk] = base + static_cast<std::uint32_t>(pk);
                    }
                }
            }
            pos += static_cast<std::size_t>(best_len);
        } else {
            emit_literal(raw[pos]);
            ++pos;
        }
    }
}

[[gnu::always_inline]] inline void deflate_raw_bw(BitWriter& bw, std::span<const std::uint8_t> input, int level) {
    if (level <= 0 || input.empty()) {
        std::vector<std::uint8_t>& out = bw.buffer();
        std::size_t off = 0;
        do {
            std::size_t chunk = std::min<std::size_t>(input.size() - off, 65535);
            bool last = (off + chunk >= input.size());
            bw.write_bits(last ? 1u : 0u, 1);
            bw.write_bits(0u, 2); // stored block
            bw.flush_byte_align();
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
        return;
    }

    // Fast LZ77 + RFC 1951 Fixed Huffman block
    bw.write_bits(1u, 1); // BFINAL = 1
    bw.write_bits(1u, 2); // BTYPE = 01 (Fixed Huffman)

    // Register-resident BitWriter hot state (eliminates C++ pointer-aliasing reloads on every symbol).
    std::uint8_t* out_ptr = nullptr;
    std::uint8_t* out_end = nullptr;
    std::uint64_t bit_buf = 0;
    int bit_cnt = 0;
    bw.export_state(out_ptr, out_end, bit_buf, bit_cnt);

    auto write_bits_reg = [&] [[gnu::always_inline]] (std::uint64_t bits, int count) {
#if defined(__aarch64__) || defined(_M_ARM64) || defined(__x86_64__) || defined(_M_X64)
        const int old_count = bit_cnt;
        bit_buf |= bits << old_count;
        bit_cnt += count;
        if (bit_cnt >= 64) {
            write_u64_le(out_ptr, bit_buf);
            out_ptr += 8;
            if (out_ptr >= out_end) [[unlikely]] out_ptr = bw.flush_reg_chunk(out_ptr);
            bit_buf = bits >> (64 - old_count);
            bit_cnt -= 64;
        }
#else
        bit_buf |= bits << bit_cnt;
        bit_cnt += count;
        if (bit_cnt >= 32) {
            write_u32_le(out_ptr, static_cast<std::uint32_t>(bit_buf));
            out_ptr += 4;
            if (out_ptr >= out_end) [[unlikely]] out_ptr = bw.flush_reg_chunk(out_ptr);
            bit_buf >>= 32;
            bit_cnt -= 32;
        }
#endif
    };

    auto emit_lit_reg = [&] [[gnu::always_inline]] (std::uint16_t sym) {
        write_bits_reg(FixedLitCodes[sym], FixedLitLens[sym]);
    };

    auto emit_match_reg = [&] [[gnu::always_inline]] (int length, int distance) {
        const auto token = PackedLength[static_cast<std::size_t>(length)];
#if defined(__aarch64__) || defined(_M_ARM64) || defined(__x86_64__) || defined(_M_X64)
        std::uint64_t dword;
        int width;
        if (distance <= 256) {
            const auto near_token = NearDistance[static_cast<std::size_t>(distance - 1)];
            dword = near_token & 0x7ffu;
            width = near_token >> 11;
        } else {
            const auto d = static_cast<std::size_t>(distance - 1);
            const auto dcode = DistCodeLut[256 + (d >> 7)];
            dword = FixedDistRev5[dcode] | (static_cast<std::uint64_t>(distance - DistBase[dcode]) << 5);
            width = 5 + DistExtra[dcode];
        }
        const int prefix_bits = static_cast<int>(token >> 16);
        write_bits_reg((token & 0xffffu) | (dword << prefix_bits), prefix_bits + width);
#else
        const std::size_t dcode = (distance <= 256)
            ? DistCodeLut[static_cast<std::size_t>(distance - 1)]
            : DistCodeLut[static_cast<std::size_t>(256 + ((distance - 1) >> 7))];
        const int dex = DistExtra[dcode];
        const std::uint64_t dword = static_cast<std::uint64_t>(FixedDistRev5[dcode]) |
                                    (static_cast<std::uint64_t>(distance - DistBase[dcode]) << 5);
        const int prefix_bits = static_cast<int>(token >> 16);
        write_bits_reg((token & 0xffffu) | (dword << prefix_bits), prefix_bits + 5 + dex);
#endif
    };

    if (level <= 1) {
        emit_lz77_tokens<true>(input, 4, 16, emit_lit_reg, emit_match_reg);
    } else {
        emit_lz77_tokens<false>(input, level >= 6 ? 64 : 16, 258, emit_lit_reg, emit_match_reg);
    }

    emit_lit_reg(256); // End-of-block
    bw.import_state(out_ptr, bit_buf, bit_cnt);
    bw.align_to_byte_buffered();
}

void deflate_raw_into(std::vector<std::uint8_t>& out, std::span<const std::uint8_t> input, int level) {
    BitWriter bw(out);
    deflate_raw_bw(bw, input, level);
    bw.finish();
}

template<std::size_t N>
struct HuffmanCodes {
    std::array<std::uint8_t, N> lengths{};
    std::array<std::uint16_t, N> codes;
    std::size_t alphabet_size = 1;
};

constexpr std::uint16_t reverse_code(unsigned code, int length) noexcept {
    return static_cast<std::uint16_t>(__builtin_bitreverse16(static_cast<std::uint16_t>(code)) >> (16 - length));
}

template<std::size_t N, int MaxBits = HuffTree::MaxBits>
void build_huffman_codes(const std::array<unsigned, N>& frequencies, HuffmanCodes<N>& tree) {
    constexpr int max_bits = MaxBits;
    std::array<std::uint16_t, N> symbols;
    std::size_t leaves = 0;
    for (std::size_t sym = 0; sym < N; ++sym) {
        if (frequencies[sym] == 0) continue;
        symbols[leaves++] = static_cast<std::uint16_t>(sym);
        tree.alphabet_size = sym + 1;
    }
    if (leaves <= 1) {
        // DEFLATE permits one one-bit distance code, including an unused dummy for all-literal blocks.
        const auto sym = leaves == 0 ? 0 : symbols[0];
        tree.lengths[sym] = 1;
        tree.codes[sym] = 0;
        return;
    }

    auto used = std::span(symbols).first(leaves);
    std::ranges::sort(used, [&](std::uint16_t a, std::uint16_t b) {
        if (frequencies[a] != frequencies[b]) return frequencies[a] < frequencies[b];
        return a < b;
    });
    // The sorted leaf queue and the monotonically increasing parent queue build the tree in linear time.
    std::array<unsigned, 2 * N - 1> weights;
    std::array<std::uint16_t, 2 * N - 1> parents;
    for (std::size_t i = 0; i < leaves; ++i) weights[i] = frequencies[symbols[i]];
    std::size_t leaf = 0;
    std::size_t branch = leaves;
    std::size_t end = leaves;
    auto take = [&] {
        if (leaf < leaves && (branch == end || weights[leaf] <= weights[branch])) return leaf++;
        return branch++;
    };
    while (end < 2 * leaves - 1) {
        const auto a = take();
        const auto b = take();
        parents[a] = parents[b] = static_cast<std::uint16_t>(end);
        weights[end++] = weights[a] + weights[b];
    }

    std::array<std::uint16_t, 2 * N - 1> depths;
    std::array<int, N> counts{};
    depths[end - 1] = 0;
    int deepest = 0;
    for (std::size_t i = end - 1; i-- > 0;) {
        const int depth = depths[parents[i]] + 1;
        depths[i] = static_cast<std::uint16_t>(depth);
        if (i >= leaves) continue;
        ++counts[depth];
        deepest = std::max(deepest, depth);
    }
    // Replace two deepest siblings with their parent, and split a shorter leaf to preserve the Kraft sum.
    for (int depth = deepest; depth > max_bits; --depth) {
        while (counts[depth] != 0) {
            int split = depth - 2;
            while (counts[split] == 0) --split;
            counts[depth] -= 2;
            ++counts[depth - 1];
            --counts[split];
            counts[split + 1] += 2;
        }
    }

    std::size_t index = 0;
    for (int bits = max_bits; bits > 0; --bits) {
        for (int count = counts[bits]; count > 0; --count) {
            tree.lengths[symbols[index++]] = static_cast<std::uint8_t>(bits);
        }
    }
    std::array<unsigned, max_bits + 1> next{};
    for (int bits = 1; bits <= max_bits; ++bits) next[bits] = (next[bits - 1] + counts[bits - 1]) << 1;
    // Canonical codes of equal width are ordered by symbol.
    for (std::size_t sym = 0; sym < tree.alphabet_size; ++sym) {
        const int bits = tree.lengths[sym];
        if (bits != 0) tree.codes[sym] = reverse_code(next[bits]++, bits);
    }
}

// Literal or match in four bytes: literal/length symbol (9), length extra (5),
// distance symbol (5), distance extra (13). Length and distance extras never change on replay.
constexpr unsigned kTokenSymbolMask = 0x1ffu;
constexpr std::size_t kEntropyBlockTokens = 32 * 1024;

[[nodiscard]] std::uint32_t pack_match(int length, int distance) noexcept {
    const unsigned len = LenCodeLut[static_cast<std::size_t>(length)];
    const auto index = static_cast<std::size_t>(distance - 1);
    const auto dist = DistCodeLut[index < 256 ? index : 256 + (index >> 7)];
    return (257u + len) | (static_cast<unsigned>(length - LenBase[len]) << 9) |
           (static_cast<unsigned>(dist) << 14) | (static_cast<unsigned>(distance - DistBase[dist]) << 19);
}

constexpr std::array<std::uint16_t, 30> FixedDistCodes = [] {
    std::array<std::uint16_t, 30> out{};
    for (std::size_t i = 0; i < 30; ++i) out[i] = FixedDistRev5[i];
    return out;
}();

constexpr std::array<std::uint8_t, 30> FixedDistLens = {
    5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5,
    5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5,
};

constexpr std::array<std::uint8_t, 19> kRfc1951ClOrder = {
    16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15,
};

void write_entropy_block(BitWriter& writer, std::span<const std::uint32_t> tokens, bool final) {
    std::array<unsigned, 286> literal_counts{};
    std::array<unsigned, 30> distance_counts{};
    for (const auto token : tokens) {
        ++literal_counts[token & kTokenSymbolMask];
        if (token > 255) ++distance_counts[(token >> 14) & 31u];
    }
    literal_counts[256] = 1;
    HuffmanCodes<286> literal;
    HuffmanCodes<30> distance;
    build_huffman_codes(literal_counts, literal);
    build_huffman_codes(distance_counts, distance);

    // Encode dynamic code lengths with RFC 1951 RLE (symbols 16/17/18) and compare against flat 4-bit header.
    const std::size_t hlit = literal.alphabet_size;
    const std::size_t hdist = distance.alphabet_size;
    const std::size_t total_lens = hlit + hdist;
    std::array<std::uint8_t, 286 + 30> all_lens{};
    std::memcpy(all_lens.data(), literal.lengths.data(), hlit);
    std::memcpy(all_lens.data() + hlit, distance.lengths.data(), hdist);

    struct RleOp { std::uint8_t sym; std::uint8_t extra; std::uint8_t extra_bits; };
    std::array<RleOp, 286 + 30> rle_ops{};
    std::size_t rle_cnt = 0;
    std::array<unsigned, 19> cl_counts{};
    unsigned rle_extra_bits = 0;
    for (std::size_t i = 0; i < total_lens; ) {
        const std::uint8_t v = all_lens[i];
        std::size_t run = 1;
        while (i + run < total_lens && all_lens[i + run] == v) ++run;
        if (v == 0) {
            while (run >= 11) {
                const std::size_t take = std::min<std::size_t>(run, 138);
                rle_ops[rle_cnt++] = {18, static_cast<std::uint8_t>(take - 11), 7};
                ++cl_counts[18];
                rle_extra_bits += 7;
                run -= take;
                i += take;
            }
            if (run >= 3) {
                rle_ops[rle_cnt++] = {17, static_cast<std::uint8_t>(run - 3), 3};
                ++cl_counts[17];
                rle_extra_bits += 3;
                i += run;
            } else {
                while (run-- > 0) {
                    rle_ops[rle_cnt++] = {0, 0, 0};
                    ++cl_counts[0];
                    ++i;
                }
            }
        } else {
            rle_ops[rle_cnt++] = {v, 0, 0};
            ++cl_counts[v];
            ++i;
            --run;
            while (run >= 3) {
                const std::size_t take = std::min<std::size_t>(run, 6);
                rle_ops[rle_cnt++] = {16, static_cast<std::uint8_t>(take - 3), 2};
                ++cl_counts[16];
                rle_extra_bits += 2;
                run -= take;
                i += take;
            }
            while (run-- > 0) {
                rle_ops[rle_cnt++] = {v, 0, 0};
                ++cl_counts[v];
                ++i;
            }
        }
    }
    HuffmanCodes<19> cl_tree;
    build_huffman_codes<19, 7>(cl_counts, cl_tree);
    std::size_t hclen = 19;
    while (hclen > 4 && cl_tree.lengths[kRfc1951ClOrder[hclen - 1]] == 0) --hclen;
    unsigned rle_hdr_bits = 5 + 5 + 4 + static_cast<unsigned>(hclen * 3) + rle_extra_bits;
    for (std::size_t s = 0; s < 19; ++s) rle_hdr_bits += cl_counts[s] * cl_tree.lengths[s];
    const unsigned flat_hdr_bits = 5 + 5 + 4 + 19 * 3 + static_cast<unsigned>(4 * total_lens);
    const bool use_rle = rle_hdr_bits < flat_hdr_bits;

    // BFINAL and BTYPE are shared. The extra-bit payloads also cancel between fixed and dynamic.
    unsigned fixed_bits = 0;
    unsigned dynamic_bits = use_rle ? rle_hdr_bits : flat_hdr_bits;
    for (std::size_t sym = 0; sym < hlit; ++sym) {
        fixed_bits += literal_counts[sym] * FixedLitLens[sym];
        dynamic_bits += literal_counts[sym] * literal.lengths[sym];
    }
    for (std::size_t sym = 0; sym < hdist; ++sym) {
        fixed_bits += distance_counts[sym] * 5;
        dynamic_bits += distance_counts[sym] * distance.lengths[sym];
    }
    const bool dynamic = dynamic_bits < fixed_bits;
    writer.write_bits(static_cast<unsigned>(final) | (dynamic ? 4u : 2u), 3);

    const std::uint16_t* literal_codes = FixedLitCodes.data();
    const std::uint8_t* literal_lengths = FixedLitLens.data();
    const std::uint16_t* dist_codes = FixedDistCodes.data();
    const std::uint8_t* dist_lengths = FixedDistLens.data();
    if (dynamic) {
        writer.write_bits(hlit - 257, 5);
        writer.write_bits(hdist - 1, 5);
        if (use_rle) {
            writer.write_bits(hclen - 4, 4);
            for (std::size_t i = 0; i < hclen; ++i) {
                writer.write_bits(cl_tree.lengths[kRfc1951ClOrder[i]], 3);
            }
            for (std::size_t i = 0; i < rle_cnt; ++i) {
                const auto& op = rle_ops[i];
                writer.write_bits(cl_tree.codes[op.sym], cl_tree.lengths[op.sym]);
                if (op.extra_bits != 0) writer.write_bits(op.extra, op.extra_bits);
            }
        } else {
            writer.write_bits(15, 4); // HCLEN = 19.
            writer.write_bits(0, 9);
            for (int i = 0; i < 16; ++i) writer.write_bits(4, 3);
            for (std::size_t i = 0; i < total_lens; ++i) writer.write_bits(reverse_code(all_lens[i], 4), 4);
        }
        literal_codes = literal.codes.data();
        literal_lengths = literal.lengths.data();
        dist_codes = distance.codes.data();
        dist_lengths = distance.lengths.data();
    }

    // Register-resident BitWriter hot loop (zero pointer-aliasing memory reloads, zero per-match dynamic branches!).
    std::uint8_t* out_ptr = nullptr;
    std::uint8_t* out_end = nullptr;
    std::uint64_t bit_buf = 0;
    int bit_cnt = 0;
    writer.export_state(out_ptr, out_end, bit_buf, bit_cnt);

    auto write_bits_reg = [&] [[gnu::always_inline]] (std::uint64_t bits, int count) {
#if defined(__aarch64__) || defined(_M_ARM64) || defined(__x86_64__) || defined(_M_X64)
        const int old_count = bit_cnt;
        bit_buf |= bits << old_count;
        bit_cnt += count;
        if (bit_cnt >= 64) {
            write_u64_le(out_ptr, bit_buf);
            out_ptr += 8;
            if (out_ptr >= out_end) [[unlikely]] out_ptr = writer.flush_reg_chunk(out_ptr);
            bit_buf = bits >> (64 - old_count);
            bit_cnt -= 64;
        }
#else
        bit_buf |= bits << bit_cnt;
        bit_cnt += count;
        if (bit_cnt >= 32) {
            write_u32_le(out_ptr, static_cast<std::uint32_t>(bit_buf));
            out_ptr += 4;
            if (out_ptr >= out_end) [[unlikely]] out_ptr = writer.flush_reg_chunk(out_ptr);
            bit_buf >>= 32;
            bit_cnt -= 32;
        }
#endif
    };

    for (auto token : tokens) {
        const auto sym = token & kTokenSymbolMask;
        const int width = literal_lengths[sym];
        if (sym < 256) {
            write_bits_reg(literal_codes[sym], width);
            continue;
        }
        const auto dist = (token >> 14) & 31u;
        const int length_bits = width + LenExtra[sym - 257];
        const int distance_width = dist_lengths[dist];
        const int distance_bits = distance_width + DistExtra[dist];
        const std::uint64_t length_word = static_cast<std::uint64_t>(literal_codes[sym]) |
                                          (static_cast<std::uint64_t>((token >> 9) & 31u) << width);
        const std::uint64_t distance_word = static_cast<std::uint64_t>(dist_codes[dist]) |
                                            (static_cast<std::uint64_t>(token >> 19) << distance_width);
#if defined(__aarch64__) || defined(_M_ARM64) || defined(__x86_64__) || defined(_M_X64)
        write_bits_reg(length_word | (distance_word << length_bits), length_bits + distance_bits);
#else
        write_bits_reg(length_word, length_bits);
        write_bits_reg(distance_word, distance_bits);
#endif
    }
    write_bits_reg(literal_codes[256], literal_lengths[256]);
    writer.import_state(out_ptr, bit_buf, bit_cnt);
}

void deflate_adaptive_bw(BitWriter& writer, std::span<const std::uint8_t> input, int level) {
    // Reuse thread-local 128 KiB token buffer (zero 128 KiB malloc/free per adaptive gzip call!).
    std::uint32_t* const tokens = deflate_workspace().tokens.data();
    const std::size_t capacity = std::min(kEntropyBlockTokens, input.size());
    std::size_t size = 0;
    auto emit = [&](std::uint32_t token) {
        if (size == capacity) [[unlikely]] {
            write_entropy_block(writer, {tokens, size}, false);
            size = 0;
        }
        tokens[size++] = token;
    };
    auto emit_match = [&](int length, int distance) { emit(pack_match(length, distance)); };
    if (level <= 1) {
        emit_lz77_tokens<true>(input, 4, 16, emit, emit_match);
    } else {
        emit_lz77_tokens<false>(input, level >= 6 ? 64 : 16, 258, emit, emit_match);
    }
    write_entropy_block(writer, {tokens, size}, true);
    writer.align_to_byte_buffered();
}

// Reusable per-thread dynamic-Huffman workspace so fixed-Huffman inflate (BTYPE=1)
// never zero-initializes 28 KiB of HuffTree tables on the stack!
struct DynHuffScratch {
    HuffTree lit;
    HuffTree dist;
    HuffTree code;
};

inline DynHuffScratch& tls_dyn_huff() noexcept {
    thread_local DynHuffScratch scratch;
    return scratch;
}

// Zero-zero-fill output buffer with 64B wild-copy slack (reuses 128 KiB TLS buffer for small/medium payloads)
struct RawInflateBuf {
    std::uint8_t* data = nullptr;
    std::size_t len = 0;
    std::size_t cap = 0;
    bool using_tls = false;
    std::unique_ptr<std::uint8_t[]> heap;

    static std::unique_ptr<std::uint8_t[]>& tls_storage(std::size_t& tls_cap) noexcept {
        thread_local std::size_t s_cap = 0;
        thread_local std::unique_ptr<std::uint8_t[]> s_buf;
        if (!s_buf) {
            s_cap = InflateScratchCapacity;
            s_buf = std::make_unique_for_overwrite<std::uint8_t[]>(s_cap + 64);
        }
        tls_cap = s_cap;
        return s_buf;
    }

    void init(std::size_t hint) {
        std::size_t tcap = 0;
        auto& tbuf = tls_storage(tcap);
        if (hint <= tcap) {
            data = tbuf.get();
            cap = tcap;
            using_tls = true;
        } else {
            cap = hint;
            heap = std::make_unique_for_overwrite<std::uint8_t[]>(cap + 64);
            data = heap.get();
            using_tls = false;
        }
    }

    bool ensure(std::size_t need, std::size_t max_out) {
        if (need <= cap) return true;
        if (need > max_out) return false;
        std::size_t new_cap = std::max(need, cap * 2);
        if (new_cap > max_out) new_cap = max_out;
        auto next = std::make_unique_for_overwrite<std::uint8_t[]>(new_cap + 64);
        if (len > 0) std::memcpy(next.get(), data, len);
        heap = std::move(next);
        data = heap.get();
        cap = new_cap;
        using_tls = false;
        return true;
    }
};

bool inflate_raw_into_buf(
    std::span<const std::uint8_t> compressed,
    std::size_t max_output_bytes,
    RawInflateBuf& out) {
    BitReader br(compressed);
    out.init(std::min<std::size_t>(std::max<std::size_t>(compressed.size() * 3 + 512, 4096),
                                   std::max<std::size_t>(max_output_bytes, 4096)));

    bool final_block = false;
    while (!final_block) {
        auto bfinal = br.read_bits(1);
        auto btype = br.read_bits(2);
        if (!bfinal || !btype) return false;
        final_block = (*bfinal == 1u);

        if (*btype == 0u) {
            auto hdr = br.read_aligned_bytes(4);
            if (!hdr) return false;
            std::uint16_t len = read_u16_le(hdr->data());
            std::uint16_t nlen = read_u16_le(hdr->data() + 2);
            if ((len ^ nlen) != 0xFFFFu) return false;
            if (out.len + len > max_output_bytes) return false;
            auto blk = br.read_aligned_bytes(len);
            if (!blk) return false;
            if (!out.ensure(out.len + len, max_output_bytes)) return false;
            if (len > 0) {
                std::memcpy(out.data + out.len, blk->data(), len);
                out.len += len;
            }
        } else if (*btype == 1u || *btype == 2u) {
            const HuffTree* lit_ptr = nullptr;
            const HuffTree* dist_ptr = nullptr;
            if (*btype == 1u) {
                const auto& fp = fixed_huff_trees();
                lit_ptr = &fp.lit;
                dist_ptr = &fp.dist;
            } else {
                auto hlit = br.read_bits(5);
                auto hdist = br.read_bits(5);
                auto hclen = br.read_bits(4);
                if (!hlit || !hdist || !hclen) return false;
                std::size_t num_lit = *hlit + 257;
                std::size_t num_dist = *hdist + 1;
                std::size_t num_clen = *hclen + 4;
                if (num_lit > 286 || num_dist > 30) return false;

                static constexpr std::array<std::size_t, 19> Order = {
                    16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15
                };
                std::array<std::uint8_t, 19> clens{};
                for (std::size_t i = 0; i < num_clen; ++i) {
                    auto cl = br.read_bits(3);
                    if (!cl) return false;
                    clens[Order[i]] = static_cast<std::uint8_t>(*cl);
                }
                DynHuffScratch& dyn = tls_dyn_huff();
                if (!dyn.code.build(clens)) return false;

                std::array<std::uint8_t, 320> all_lens{};
                std::size_t lens_n = 0;
                const std::size_t total_lens = num_lit + num_dist;
                while (lens_n < total_lens) {
                    auto sym = dyn.code.decode(br);
                    if (!sym) return false;
                    if (*sym < 16) {
                        all_lens[lens_n++] = static_cast<std::uint8_t>(*sym);
                    } else if (*sym == 16) {
                        if (lens_n == 0) return false;
                        auto rep = br.read_bits(2);
                        if (!rep) return false;
                        const std::size_t cnt = *rep + 3;
                        if (lens_n + cnt > total_lens) return false;
                        std::memset(all_lens.data() + lens_n, all_lens[lens_n - 1], cnt);
                        lens_n += cnt;
                    } else if (*sym == 17) {
                        auto rep = br.read_bits(3);
                        if (!rep) return false;
                        const std::size_t cnt = *rep + 3;
                        if (lens_n + cnt > total_lens) return false;
                        std::memset(all_lens.data() + lens_n, 0, cnt);
                        lens_n += cnt;
                    } else if (*sym == 18) {
                        auto rep = br.read_bits(7);
                        if (!rep) return false;
                        const std::size_t cnt = *rep + 11;
                        if (lens_n + cnt > total_lens) return false;
                        std::memset(all_lens.data() + lens_n, 0, cnt);
                        lens_n += cnt;
                    } else {
                        return false;
                    }
                }
                std::span<const std::uint8_t> s_all(all_lens.data(), total_lens);
                if (!dyn.lit.build_lit(s_all.first(num_lit)) ||
                    !dyn.dist.build_dist(s_all.subspan(num_lit, num_dist))) {
                    return false;
                }
                lit_ptr = &dyn.lit;
                dist_ptr = &dyn.dist;
            }

            const HuffTree& lit_tree = *lit_ptr;
            const HuffTree& dist_tree = *dist_ptr;
            const std::uint32_t* const lit_lut = lit_tree.lit_lut.data();
            const std::uint32_t* const lit_sub = lit_tree.sub_lut.data();
            const std::uint32_t* const dist_lut = dist_tree.dist_lut.data();
            const std::uint32_t* const dist_sub = dist_tree.sub_lut.data();
            constexpr std::uint64_t kLitMask = HuffTree::LitLutSize - 1;
            constexpr std::uint64_t kDistMask = HuffTree::DistLutSize - 1;
            const std::uint8_t* const in_base = br.data();
            const std::uint8_t* const in_end = in_base + br.size();

            // Unchecked fast loop + safe tail fallback
            while (true) {
                // Grow proactively if approaching capacity while max_output_bytes allows
                if (out.len + 320 > out.cap && out.cap < max_output_bytes) {
                    if (!out.ensure(std::min<std::size_t>(out.len + 4096, max_output_bytes), max_output_bytes)) {
                        return false;
                    }
                }

                const std::size_t safe_lim = std::min(out.cap, max_output_bytes);
                if (br.pos() + 16 <= br.size() && out.len + 328 <= safe_lim) [[likely]] {
                    const std::uint8_t* in_ptr = in_base + br.pos();
                    const std::uint8_t* const in_fast_end = in_end - 16;
                    std::uint8_t* op = out.data + out.len;
                    std::uint8_t* const op_fast_end = out.data + safe_lim - 328;
                    std::uint8_t* const out_base = out.data;
                    std::uint64_t bit_buf = br.raw_buf();
                    int bit_cnt = br.raw_cnt();

                    bool block_done = false;
                    while (in_ptr <= in_fast_end && op <= op_fast_end) {
                        // Branchless 64-bit refill: guarantees bit_cnt in [56, 63]
                        // Enough for 4 x 11-bit literals (44 bits) OR 15+5+15+13 = 48 bits for a full match!
                        bit_buf |= read_u64_le(in_ptr) << bit_cnt;
                        in_ptr += (63 - bit_cnt) >> 3;
                        bit_cnt |= 56;

                        std::uint32_t e = lit_lut[bit_buf & kLitMask];
                        if (e & kHuffLitFlag) {
                            *op++ = static_cast<std::uint8_t>(e >> 8);
                            const int n1 = static_cast<int>(e & 0xFFu);
                            bit_buf >>= n1;
                            bit_cnt -= n1;

                            // Unroll up to 4 back-to-back literals per 64-bit refill!
                            e = lit_lut[bit_buf & kLitMask];
                            if (e & kHuffLitFlag) {
                                *op++ = static_cast<std::uint8_t>(e >> 8);
                                const int n2 = static_cast<int>(e & 0xFFu);
                                bit_buf >>= n2;
                                bit_cnt -= n2;

                                e = lit_lut[bit_buf & kLitMask];
                                if (e & kHuffLitFlag) {
                                    *op++ = static_cast<std::uint8_t>(e >> 8);
                                    const int n3 = static_cast<int>(e & 0xFFu);
                                    bit_buf >>= n3;
                                    bit_cnt -= n3;

                                    e = lit_lut[bit_buf & kLitMask];
                                    if (e & kHuffLitFlag) {
                                        *op++ = static_cast<std::uint8_t>(e >> 8);
                                        const int n4 = static_cast<int>(e & 0xFFu);
                                        bit_buf >>= n4;
                                        bit_cnt -= n4;
                                        continue;
                                    }
                                    // Refill before decoding non-literal so >= 48 bits are guaranteed!
                                    bit_buf |= read_u64_le(in_ptr) << bit_cnt;
                                    in_ptr += (63 - bit_cnt) >> 3;
                                    bit_cnt |= 56;
                                }
                            }
                            if (bit_cnt < 48) {
                                bit_buf |= read_u64_le(in_ptr) << bit_cnt;
                                in_ptr += (63 - bit_cnt) >> 3;
                                bit_cnt |= 56;
                            }
                        }

                        if (e & kHuffSubFlag) [[unlikely]] {
                            // O(1) 2nd-level subtable decode for 12..15-bit dynamic lit/len codes!
                            bit_buf >>= HuffTree::LitLutBits;
                            bit_cnt -= HuffTree::LitLutBits;
                            const int sb = static_cast<int>(e & 0xFFu);
                            const std::size_t soff = static_cast<std::size_t>((e >> 8) & 0xFFFFFu);
                            e = lit_sub[soff + (bit_buf & ((1ULL << sb) - 1ULL))];
                            if (e == 0) [[unlikely]] return false;
                            if (e & kHuffLitFlag) {
                                *op++ = static_cast<std::uint8_t>(e >> 8);
                                const int nb = static_cast<int>(e & 0xFFu);
                                bit_buf >>= nb;
                                bit_cnt -= nb;
                                continue;
                            }
                        }

                        if (e & kHuffLenFlag) [[likely]] {
                            const int hl = static_cast<int>(e & 0xFFu);
                            const int ex = static_cast<int>((e >> 8) & 0xFFu);
                            bit_buf >>= hl;
                            const std::size_t length = static_cast<std::size_t>((e >> 16) & 0x1FFu) +
                                static_cast<std::size_t>(bit_buf & ((1ULL << ex) - 1ULL));
                            bit_buf >>= ex;
                            bit_cnt -= (hl + ex);

                            std::uint32_t de = dist_lut[bit_buf & kDistMask];
                            if (de & kDistSubFlag) [[unlikely]] {
                                bit_buf >>= HuffTree::DistLutBits;
                                bit_cnt -= HuffTree::DistLutBits;
                                const int dsb = static_cast<int>(de & 0xFFu);
                                const std::size_t dsoff = static_cast<std::size_t>((de >> 8) & 0xFFFFFu);
                                de = dist_sub[dsoff + (bit_buf & ((1ULL << dsb) - 1ULL))];
                            }
                            if (de == 0) [[unlikely]] return false;
                            const int dhl = static_cast<int>(de & 0xFFu);
                            const int dex = static_cast<int>((de >> 8) & 0xFFu);
                            bit_buf >>= dhl;
                            const std::size_t dist = static_cast<std::size_t>(de >> 16) +
                                static_cast<std::size_t>(bit_buf & ((1ULL << dex) - 1ULL));
                            bit_buf >>= dex;
                            bit_cnt -= (dhl + dex);

                            if (dist == 0 || dist > static_cast<std::size_t>(op - out_base)) [[unlikely]] {
                                return false;
                            }

                            std::uint8_t* dst = op;
                            const std::uint8_t* src = op - dist;
                            op += length;
                            if (length <= 16 && dist >= 16) [[likely]] {
                                std::memcpy(dst, src, 16);
                            } else if (dist >= 64) [[likely]] {
                                do {
                                    std::memcpy(dst, src, 64);
                                    dst += 64;
                                    src += 64;
                                } while (dst < op);
                            } else if (dist >= 32) {
                                do {
                                    std::memcpy(dst, src, 32);
                                    dst += 32;
                                    src += 32;
                                } while (dst < op);
                            } else if (dist >= 16) {
                                do {
                                    std::memcpy(dst, src, 16);
                                    dst += 16;
                                    src += 16;
                                } while (dst < op);
                            } else if (dist == 1) {
                                const std::uint64_t fill8 = static_cast<std::uint64_t>(src[0]) * 0x0101010101010101ULL;
                                do {
                                    write_u64_le(dst, fill8);
                                    write_u64_le(dst + 8, fill8);
                                    dst += 16;
                                } while (dst < op);
                            } else if (dist >= 8) {
                                do {
                                    std::memcpy(dst, src, 8);
                                    dst += 8;
                                    src += 8;
                                } while (dst < op);
                            } else if (dist == 2) {
                                const std::uint64_t fill8 = static_cast<std::uint64_t>(read_u16_le(src)) * 0x0001000100010001ULL;
                                do {
                                    write_u64_le(dst, fill8);
                                    write_u64_le(dst + 8, fill8);
                                    dst += 16;
                                } while (dst < op);
                            } else if (dist == 4) {
                                const std::uint64_t fill8 = static_cast<std::uint64_t>(read_u32_le(src)) * 0x0000000100000001ULL;
                                do {
                                    write_u64_le(dst, fill8);
                                    write_u64_le(dst + 8, fill8);
                                    dst += 16;
                                } while (dst < op);
                            } else {
                                const std::size_t step = (dist == 3) ? 9uz : (dist * 2uz);
                                for (std::size_t i = 0; i < step; ++i) dst[i] = src[i];
                                for (std::size_t i = step; i < length; i += 8) {
                                    std::memcpy(dst + i, dst + (i - step), 8);
                                }
                            }
                        } else if (e & kHuffEobFlag) {
                            const int nb = static_cast<int>(e & 0xFFu);
                            bit_buf >>= nb;
                            bit_cnt -= nb;
                            block_done = true;
                            break;
                        } else {
                            return false;
                        }
                    }

                    br.sync(static_cast<std::size_t>(in_ptr - in_base), bit_buf, bit_cnt);
                    out.len = static_cast<std::size_t>(op - out_base);
                    if (block_done) break;
                    if (out.len + 320 > out.cap && out.cap < max_output_bytes) continue;
                }

                // Safe bounds-checked single-symbol step (tail of stream, near max_output_bytes, or >11-bit Huffman code)
                br.refill();
                const std::uint32_t look = static_cast<std::uint32_t>(br.raw_buf() & kLitMask);
                const std::uint32_t e = lit_lut[look];
                std::uint16_t sym = 0;
                if (e != 0 && !(e & kHuffSubFlag) && br.avail_bits() >= static_cast<int>(e & 0xFFu)) {
                    const int nb = static_cast<int>(e & 0xFFu);
                    br.drop_bits(nb);
                    if (e & kHuffLitFlag) {
                        if (out.len + 1 > max_output_bytes) return false;
                        if (!out.ensure(out.len + 1, max_output_bytes)) return false;
                        out.data[out.len++] = static_cast<std::uint8_t>(e >> 8);
                        continue;
                    }
                    if (e & kHuffEobFlag) break;
                    // Length symbol directly decoded from lit_lut
                    const int ex = static_cast<int>((e >> 8) & 0xFFu);
                    auto lex = br.read_bits(ex);
                    if (!lex) return false;
                    const std::size_t length = static_cast<std::size_t>((e >> 16) & 0x1FFu) + *lex;

                    br.refill();
                    const std::uint32_t de = dist_lut[br.raw_buf() & kDistMask];
                    std::size_t dist = 0;
                    if (de != 0 && !(de & kDistSubFlag) && br.avail_bits() >= static_cast<int>(de & 0xFFu)) {
                        br.drop_bits(static_cast<int>(de & 0xFFu));
                        auto dex = br.read_bits(static_cast<int>((de >> 8) & 0xFFu));
                        if (!dex) return false;
                        dist = static_cast<std::size_t>(de >> 16) + *dex;
                    } else {
                        auto dsym = dist_tree.decode_slow(br);
                        if (!dsym || *dsym >= DistBase.size()) return false;
                        auto dex = br.read_bits(DistExtra[*dsym]);
                        if (!dex) return false;
                        dist = DistBase[*dsym] + *dex;
                    }
                    if (dist == 0 || dist > out.len || out.len + length > max_output_bytes) return false;
                    if (!out.ensure(out.len + length, max_output_bytes)) return false;
                    std::uint8_t* dst = out.data + out.len;
                    const std::uint8_t* src = dst - dist;
                    if (dist >= length) std::memcpy(dst, src, length);
                    else if (dist == 1) std::memset(dst, src[0], length);
                    else for (std::size_t i = 0; i < length; ++i) dst[i] = src[i];
                    out.len += length;
                    continue;
                }

                auto slow_sym = lit_tree.decode_slow(br);
                if (!slow_sym) return false;
                sym = *slow_sym;
                if (sym < 256) {
                    if (out.len + 1 > max_output_bytes) return false;
                    if (!out.ensure(out.len + 1, max_output_bytes)) return false;
                    out.data[out.len++] = static_cast<std::uint8_t>(sym);
                } else if (sym == 256) {
                    break;
                } else {
                    const std::size_t lidx = sym - 257;
                    if (lidx >= LenBase.size()) return false;
                    auto lex = br.read_bits(LenExtra[lidx]);
                    if (!lex) return false;
                    const std::size_t length = LenBase[lidx] + *lex;

                    auto dsym = dist_tree.decode_slow(br);
                    if (!dsym || *dsym >= DistBase.size()) return false;
                    auto dex = br.read_bits(DistExtra[*dsym]);
                    if (!dex) return false;
                    const std::size_t dist = DistBase[*dsym] + *dex;
                    if (dist == 0 || dist > out.len || out.len + length > max_output_bytes) return false;
                    if (!out.ensure(out.len + length, max_output_bytes)) return false;
                    std::uint8_t* dst = out.data + out.len;
                    const std::uint8_t* src = dst - dist;
                    if (dist >= length) std::memcpy(dst, src, length);
                    else if (dist == 1) std::memset(dst, src[0], length);
                    else for (std::size_t i = 0; i < length; ++i) dst[i] = src[i];
                    out.len += length;
                }
            }
        } else {
            return false;
        }
    }
    return true;
}

} // namespace

std::vector<std::uint8_t> deflate_raw(std::span<const std::uint8_t> input, int level) {
    std::vector<std::uint8_t> out;
    deflate_raw_into(out, input, level);
    return out;
}

std::optional<std::vector<std::uint8_t>> inflate_raw(
    std::span<const std::uint8_t> compressed,
    std::size_t max_output_bytes) {
    RawInflateBuf out;
    if (!inflate_raw_into_buf(compressed, max_output_bytes, out)) return std::nullopt;
    return std::vector<std::uint8_t>(out.data, out.data + out.len);
}

std::vector<std::uint8_t> zlib_compress(std::span<const std::uint8_t> input, int level) {
    std::vector<std::uint8_t> out;
    BitWriter bw(out);
    static constexpr std::uint8_t hdr[2] = {0x78, 0x9C}; // CM=8 (Deflate), CINFO=7 (32K window), FCHECK
    bw.write_aligned_bytes(hdr, 2);
    deflate_raw_bw(bw, input, level);
    std::uint8_t trl[4];
    write_u32_be(trl, adler32(input));
    bw.write_aligned_bytes(trl, 4);
    bw.finish();
    return out;
}

namespace {

[[gnu::always_inline]] inline bool valid_zlib_header(std::span<const std::uint8_t> compressed) noexcept {
    if (compressed.size() < 6) return false;
    std::uint8_t cmf = compressed[0];
    std::uint8_t flg = compressed[1];
    if ((cmf & 0x0Fu) != 8u || ((cmf >> 4) > 7u)) return false;
    if ((((static_cast<std::uint16_t>(cmf) << 8) | flg) % 31u) != 0u) return false;
    return (flg & 0x20u) == 0u; // preset dictionary not allowed
}

// The caller must validate the enclosing zlib header before slicing the payload.
[[gnu::always_inline]] inline bool checked_zlib_payload(
    std::span<const std::uint8_t> compressed,
    std::size_t max_output_bytes,
    RawInflateBuf& out) {
    if (!inflate_raw_into_buf(compressed.subspan(2, compressed.size() - 6), max_output_bytes, out)) {
        return false;
    }
    const std::uint32_t expected_adler = read_u32_be(compressed.data() + compressed.size() - 4);
    return adler32(std::span<const std::uint8_t>(out.data, out.len)) == expected_adler;
}

} // namespace

std::optional<std::vector<std::uint8_t>> zlib_decompress(
    std::span<const std::uint8_t> compressed,
    std::size_t max_output_bytes) {
    if (!valid_zlib_header(compressed)) return std::nullopt;
    RawInflateBuf out;
    if (!checked_zlib_payload(compressed, max_output_bytes, out)) return std::nullopt;
    return std::vector<std::uint8_t>(out.data, out.data + out.len);
}

std::optional<ZlibExactOutput> zlib_decompress_exact(
    std::span<const std::uint8_t> compressed,
    std::size_t expected_output_bytes,
    std::size_t max_output_bytes) {
    if (expected_output_bytes > max_output_bytes) return std::nullopt;
    if (expected_output_bytes <= InflateScratchCapacity) {
        // Keep the existing vector-returning path when no heap transfer is guaranteed.
        auto small = zlib_decompress(compressed, max_output_bytes);
        if (!small || small->size() != expected_output_bytes) return std::nullopt;
        return std::optional<ZlibExactOutput>(std::in_place, std::move(*small));
    }
    if (!valid_zlib_header(compressed)) return std::nullopt;
    RawInflateBuf out;
    // Retain the ordinary input-derived allocation hint and bounded growth;
    // do not allocate the full untrusted declared size before inflating.
    if (!checked_zlib_payload(compressed, max_output_bytes, out) ||
        out.len != expected_output_bytes || !out.heap) return std::nullopt;
    // Valid output larger than scratch necessarily owns heap storage.
    return std::optional<ZlibExactOutput>(std::in_place,
        std::unique_ptr<const std::uint8_t[]>(std::move(out.heap)), out.len);
}

namespace {

template<bool Adaptive, bool StoredPrefix = false>
std::vector<std::uint8_t> write_gzip(std::span<const std::uint8_t> input, int level, std::size_t prefix_size = 0) {
    // Stage gzip header + DEFLATE stream + CRC32/ISIZE trailer inside BitWriter's 4 KiB stack chunk
    // so payloads whose compressed output fits <= 4 KiB perform ONE exact-sized vector allocation!
    std::vector<std::uint8_t> out;
    BitWriter bw(out);
    static constexpr std::uint8_t hdr[10] = {0x1F, 0x8B, 0x08, 0x00, 0, 0, 0, 0, 0x00, 0x03};
    bw.write_aligned_bytes(hdr, sizeof(hdr));
    auto body = input;
    if constexpr (StoredPrefix) {
        // BFINAL and BTYPE are zero. The rest of the first byte pads to the stored block's LEN.
        std::uint8_t stored[GzipStoredPrefixOffset - sizeof(hdr)]{};
        write_u16_le(stored + 1, static_cast<std::uint16_t>(prefix_size));
        write_u16_le(stored + 3, static_cast<std::uint16_t>(~prefix_size));
        bw.write_aligned_bytes(stored, sizeof(stored));
        bw.write_aligned_bytes(input.data(), prefix_size);
        body = input.subspan(prefix_size);
    }
    if constexpr (Adaptive) deflate_adaptive_bw(bw, body, level);
    else deflate_raw_bw(bw, body, level);
    std::uint8_t trl[GzipTrailerSize];
    write_u32_le(trl, crc32(input));
    write_u32_le(trl + 4, static_cast<std::uint32_t>(input.size()));
    bw.write_aligned_bytes(trl, sizeof(trl));
    bw.finish();
    return out;
}

} // namespace

std::vector<std::uint8_t> gzip_compress(std::span<const std::uint8_t> input, int level) {
    return write_gzip<false>(input, level);
}

std::vector<std::uint8_t> gzip_compress_adaptive(std::span<const std::uint8_t> input, int level) {
    if (level <= 0 || input.empty()) return gzip_compress(input, level);
    return write_gzip<true>(input, level);
}

std::vector<std::uint8_t> gzip_compress_adaptive_with_stored_prefix(
    std::span<const std::uint8_t> input, std::size_t prefix_size) {
    if (prefix_size == 0 || prefix_size >= input.size() || prefix_size > std::numeric_limits<std::uint16_t>::max()) {
        return {};
    }
    return write_gzip<true, true>(input, 1, prefix_size);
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
    RawInflateBuf out;
    if (!inflate_raw_into_buf(compressed.subspan(off, compressed.size() - 8 - off), max_output_bytes, out)) {
        return std::nullopt;
    }
    const std::uint32_t expected_crc = read_u32_le(compressed.data() + compressed.size() - 8);
    const std::uint32_t expected_isize = read_u32_le(compressed.data() + compressed.size() - 4);
    if (static_cast<std::uint32_t>(out.len) != expected_isize ||
        crc32(std::span<const std::uint8_t>(out.data, out.len)) != expected_crc) {
        return std::nullopt;
    }
    return std::vector<std::uint8_t>(out.data, out.data + out.len);
}

namespace {

// Share one compression loop across generated and materialized archives.
[[gnu::noinline]] std::span<const std::uint8_t> deflate_entry(BitWriter& writer, std::span<const std::uint8_t> input, int level) {
    deflate_raw_bw(writer, input, level);
    return writer.finish_view();
}

struct ZipWriteEntry {
    std::string_view path;
    std::span<const std::uint8_t> data;
    bool store_uncompressed = false;
};

template<bool Generated = false, class ReadEntry>
std::vector<std::uint8_t> build_zip_archive_impl(std::size_t count, int level, ReadEntry read_entry,
                                                std::size_t reserve_hint = 0, std::stop_token stop = {},
                                                const std::function<bool(std::size_t)>& fits = {}) {
    struct CentralMeta {
        std::string_view path;
        std::uint16_t method = 0;
        std::uint32_t crc = 0;
        std::uint32_t comp_size = 0;
        std::uint32_t uncomp_size = 0;
        std::uint32_t local_offset = 0;
    };
    std::vector<std::uint8_t> out;
    std::vector<CentralMeta> central;
    central.reserve(count);
    constexpr std::size_t reserve_trigger = 8 * 1024 * 1024;
    std::size_t raw_seen = 0;
    std::size_t central_bytes = 22;

    // The local header and central directory share the same 24 bytes
    // starting at the version needed to extract. Both headers start zeroed.
    auto write_fields = [](std::uint8_t* dst, const CentralMeta& entry) {
        write_u16_le(dst, 20);
        write_u16_le(dst + 2, 0x0800u); // UTF-8 filename
        write_u16_le(dst + 4, entry.method);
        write_u16_le(dst + 8, 0x0021u); // 1980-01-01 at midnight
        write_u32_le(dst + 10, entry.crc);
        write_u32_le(dst + 14, entry.comp_size);
        write_u32_le(dst + 18, entry.uncomp_size);
        write_u16_le(dst + 22, static_cast<std::uint16_t>(entry.path.size()));
    };

    for (std::size_t i = 0; i < count; ++i) {
        if constexpr (Generated) {
            if (stop.stop_requested()) return {};
        }
        const auto e = read_entry(i);
        std::vector<std::uint8_t> payload;
        BitWriter writer(payload);
        auto bytes = e.data;
        std::uint16_t method = 0;
        if (!e.store_uncompressed && !bytes.empty() && level > 0) {
            const auto compressed = deflate_entry(writer, e.data, level);
            if (compressed.size() < bytes.size()) {
                bytes = compressed;
                method = 8;
            }
        }
        if constexpr (Generated) {
            const auto next_size = out.size() + 30 + e.path.size() + bytes.size();
            central_bytes += 46 + e.path.size();
            // This is a lower bound on the finished archive: no guesses about
            // how much later entries will compress. The send charge still wins races.
            if (fits && !fits(next_size + central_bytes)) return {};
            if (reserve_hint != 0) {
                raw_seen += e.data.size();
                if (next_size >= reserve_trigger && next_size >= raw_seen / 2) {
                    if (reserve_hint > out.capacity() && (!fits || fits(reserve_hint))) {
                        try {
                            out.reserve(reserve_hint);
                        } catch (const std::bad_alloc&) {
                            // A speculative reservation must not prevent normal growth.
                        }
                    }
                    reserve_hint = 0;
                }
            }
        }

        CentralMeta meta{};
        meta.path = e.path;
        meta.method = method;
        meta.crc = crc32(e.data);
        meta.comp_size = static_cast<std::uint32_t>(bytes.size());
        meta.uncomp_size = static_cast<std::uint32_t>(e.data.size());
        meta.local_offset = static_cast<std::uint32_t>(out.size());

        std::array<std::uint8_t, 30> local{};
        write_u32_le(local.data(), 0x04034b50u);
        write_fields(local.data() + 4, meta);
        out.insert(out.end(), local.begin(), local.end());
        out.insert(out.end(), meta.path.begin(), meta.path.end());
        out.insert(out.end(), bytes.begin(), bytes.end());

        central.push_back(std::move(meta));
    }

    if constexpr (Generated) {
        if (stop.stop_requested()) return {};
    }
    const std::uint32_t cd_offset = static_cast<std::uint32_t>(out.size());
    for (const auto& m : central) {
        std::array<std::uint8_t, 46> header{};
        write_u32_le(header.data(), 0x02014b50u);
        write_u16_le(header.data() + 4, 20); // version made by
        write_fields(header.data() + 6, m);
        write_u32_le(header.data() + 42, m.local_offset);
        out.insert(out.end(), header.begin(), header.end());
        out.insert(out.end(), m.path.begin(), m.path.end());
    }
    const std::uint32_t cd_size = static_cast<std::uint32_t>(out.size()) - cd_offset;

    // End of central directory record (0x06054b50)
    std::array<std::uint8_t, 22> footer{};
    write_u32_le(footer.data(), 0x06054b50u);
    write_u16_le(footer.data() + 8, static_cast<std::uint16_t>(central.size()));
    write_u16_le(footer.data() + 10, static_cast<std::uint16_t>(central.size()));
    write_u32_le(footer.data() + 12, cd_size);
    write_u32_le(footer.data() + 16, cd_offset);
    out.insert(out.end(), footer.begin(), footer.end());
    return out;
}

} // namespace

std::vector<std::uint8_t> build_zip_archive(std::span<const ZipEntry> entries, int level) {
    return build_zip_archive_impl(entries.size(), level, [&](std::size_t i) {
        const auto& e = entries[i];
        return ZipWriteEntry{e.path, e.data, e.store_uncompressed};
    });
}

std::vector<std::uint8_t> build_zip_archive_generated(
    std::span<const std::string> paths,
    const std::function<std::span<const std::uint8_t>(std::size_t, std::vector<std::uint8_t>&)>& read_entry,
    int level, std::size_t output_reserve_hint, std::stop_token stop,
    const std::function<bool(std::size_t)>& fits) {
    std::vector<std::uint8_t> scratch;
    return build_zip_archive_impl<true>(paths.size(), level, [&](std::size_t i) {
        scratch.clear();
        return ZipWriteEntry{paths[i], read_entry(i, scratch)};
    }, output_reserve_hint <= 128 * 1024 * 1024 ? output_reserve_hint : 0, stop, fits);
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
