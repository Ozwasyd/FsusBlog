module;

#if defined(__aarch64__) || defined(__ARM_NEON)
#include <arm_neon.h>
#endif
#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#endif

module fsus.contracts;

import std;
import fsus.types;
import fsus.resources;
import fsus.sys;
import fsus.json;
import fsus.crypto;
import fsus.zip;
import fsus.markdown;
import fsus.aeds;

namespace fsus::contracts {

namespace {

[[nodiscard]] inline std::uint32_t murmur3_mix(std::uint32_t value) noexcept {
    return std::rotl(value * 0xcc9e2d51u, 15) * 0x1b873593u;
}

[[nodiscard]] inline std::uint32_t hash_utf8_bytes(std::span<const std::uint8_t> bytes) noexcept {
    std::uint32_t h = 0;
    std::size_t off = 0;
    while (bytes.size() - off >= 4) {
        h = std::rotl(h ^ murmur3_mix(read_u32_le(bytes.data() + off)), 13) * 5u + 0xe6546b64u;
        off += 4;
    }
    std::uint32_t tail = 0;
    for (std::size_t i = 0; off + i < bytes.size(); ++i) {
        tail |= static_cast<std::uint32_t>(bytes[off + i]) << (8 * i);
    }
    h ^= murmur3_mix(tail) ^ static_cast<std::uint32_t>(bytes.size());
    h = (h ^ (h >> 16)) * 0x85ebca6bu;
    h = (h ^ (h >> 13)) * 0xc2b2ae35u;
    return h ^ (h >> 16);
}

[[nodiscard]] inline std::uint32_t hash_term(std::string_view sv) noexcept {
    return hash_utf8_bytes(std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(sv.data()), sv.size()));
}

inline void append_utf8_cp(std::string& out, char32_t cp) {
    if (cp <= 0x7F) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FF) {
        out.push_back(static_cast<char>(0xC0 | ((cp >> 6) & 0x1F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0xFFFF) {
        out.push_back(static_cast<char>(0xE0 | ((cp >> 12) & 0x0F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0x10FFFF) {
        out.push_back(static_cast<char>(0xF0 | ((cp >> 18) & 0x07)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

[[nodiscard]] inline char32_t next_utf8_cp(std::string_view sv, std::size_t& idx) noexcept {
    if (idx >= sv.size()) return U'\0';
    auto b0 = static_cast<std::uint8_t>(sv[idx]);
    if (b0 < 0x80) { ++idx; return b0; }
    if ((b0 & 0xE0) == 0xC0 && idx + 1 < sv.size()) {
        char32_t cp = ((b0 & 0x1Fu) << 6) | (static_cast<std::uint8_t>(sv[idx + 1]) & 0x3Fu);
        idx += 2;
        return cp;
    }
    if ((b0 & 0xF0) == 0xE0 && idx + 2 < sv.size()) {
        char32_t cp = ((b0 & 0x0Fu) << 12) |
                      ((static_cast<std::uint8_t>(sv[idx + 1]) & 0x3Fu) << 6) |
                      (static_cast<std::uint8_t>(sv[idx + 2]) & 0x3Fu);
        idx += 3;
        return cp;
    }
    if ((b0 & 0xF8) == 0xF0 && idx + 3 < sv.size()) {
        char32_t cp = ((b0 & 0x07u) << 18) |
                      ((static_cast<std::uint8_t>(sv[idx + 1]) & 0x3Fu) << 12) |
                      ((static_cast<std::uint8_t>(sv[idx + 2]) & 0x3Fu) << 6) |
                      (static_cast<std::uint8_t>(sv[idx + 3]) & 0x3Fu);
        idx += 4;
        return cp;
    }
    ++idx;
    return U'\uFFFD';
}

[[nodiscard]] constexpr bool is_cjk_cp(char32_t cp) noexcept {
    return (cp >= 0x3400 && cp <= 0x4DBF) ||
           (cp >= 0x4E00 && cp <= 0x9FFF) ||
           (cp >= 0xF900 && cp <= 0xFAFF) ||
           (cp >= 0x3040 && cp <= 0x30FF) ||
           (cp >= 0xAC00 && cp <= 0xD7AF) ||
           (cp >= 0x20000 && cp <= 0x2EBEF);
}

[[nodiscard]] constexpr bool is_word_cp(char32_t cp) noexcept {
    if (cp < 0x80) {
        return (cp >= 'a' && cp <= 'z') || (cp >= 'A' && cp <= 'Z') || (cp >= '0' && cp <= '9');
    }
    if (is_cjk_cp(cp)) return false;
    return (cp >= 0x00C0 && cp <= 0x024F) || (cp >= 0x0370 && cp <= 0x052F);
}

// =============================================================================
// Compact Flat Open-Addressed Hash Map for 32-bit Keys (zero per-node allocs,
// L1/L2 cache-friendly linear probing, single-memcpy clone for LSM snapshots).
// =============================================================================
template <typename V>
class FlatU32Map {
public:
    struct Slot {
        std::uint32_t key = 0;
        std::uint8_t state = 0; // 0 = empty, 1 = occupied, 2 = tombstone
        V val{};
    };

    FlatU32Map() = default;

    void reserve(std::size_t expected) {
        if (expected == 0) return;
        const std::size_t min_cap = std::max<std::size_t>(16, std::bit_ceil((expected * 10) / 6 + 1));
        if (min_cap > slots_.size()) rehash(min_cap);
    }

    [[nodiscard]] const V* find(std::uint32_t key) const noexcept {
        if (slots_.empty()) return nullptr;
        const std::size_t mask = slots_.size() - 1;
        std::size_t i = hash_idx(key, mask);
        for (;;) {
            const Slot& s = slots_[i];
            if (s.state == 0) return nullptr;
            if (s.state == 1 && s.key == key) return &s.val;
            i = (i + 1) & mask;
        }
    }

    [[nodiscard]] V* find_mut(std::uint32_t key) noexcept {
        if (slots_.empty()) return nullptr;
        const std::size_t mask = slots_.size() - 1;
        std::size_t i = hash_idx(key, mask);
        for (;;) {
            Slot& s = slots_[i];
            if (s.state == 0) return nullptr;
            if (s.state == 1 && s.key == key) return &s.val;
            i = (i + 1) & mask;
        }
    }

    V& emplace_or_get(std::uint32_t key, V default_val = {}) {
        ensure_for_insert();
        const std::size_t mask = slots_.size() - 1;
        std::size_t i = hash_idx(key, mask);
        std::size_t first_tomb = slots_.size();
        for (;;) {
            Slot& s = slots_[i];
            if (s.state == 0) {
                std::size_t target = (first_tomb != slots_.size()) ? first_tomb : i;
                Slot& dst = slots_[target];
                if (dst.state == 0) ++used_;
                dst.key = key;
                dst.state = 1;
                dst.val = std::move(default_val);
                ++size_;
                return dst.val;
            }
            if (s.state == 1 && s.key == key) return s.val;
            if (s.state == 2 && first_tomb == slots_.size()) first_tomb = i;
            i = (i + 1) & mask;
        }
    }

    void insert_or_assign(std::uint32_t key, V val) {
        ensure_for_insert();
        const std::size_t mask = slots_.size() - 1;
        std::size_t i = hash_idx(key, mask);
        std::size_t first_tomb = slots_.size();
        for (;;) {
            Slot& s = slots_[i];
            if (s.state == 0) {
                std::size_t target = (first_tomb != slots_.size()) ? first_tomb : i;
                Slot& dst = slots_[target];
                if (dst.state == 0) ++used_;
                dst.key = key;
                dst.state = 1;
                dst.val = std::move(val);
                ++size_;
                return;
            }
            if (s.state == 1 && s.key == key) {
                s.val = std::move(val);
                return;
            }
            if (s.state == 2 && first_tomb == slots_.size()) first_tomb = i;
            i = (i + 1) & mask;
        }
    }

    bool erase(std::uint32_t key) noexcept {
        if (slots_.empty()) return false;
        const std::size_t mask = slots_.size() - 1;
        std::size_t i = hash_idx(key, mask);
        for (;;) {
            Slot& s = slots_[i];
            if (s.state == 0) return false;
            if (s.state == 1 && s.key == key) {
                s.state = 2;
                --size_;
                return true;
            }
            i = (i + 1) & mask;
        }
    }

    template <typename Fn>
    void for_each(Fn&& fn) const {
        for (const Slot& s : slots_) {
            if (s.state == 1) fn(s.key, s.val);
        }
    }

    [[nodiscard]] std::size_t size() const noexcept { return size_; }
    [[nodiscard]] bool empty() const noexcept { return size_ == 0; }

private:
    static inline std::size_t hash_idx(std::uint32_t key, std::size_t mask) noexcept {
        const std::uint32_t x = key * 0x9E3779B1u;
        return static_cast<std::size_t>(x ^ (x >> 16)) & mask;
    }

    void ensure_for_insert() {
        if (slots_.empty()) {
            rehash(16);
        } else if ((used_ + 1) * 10 >= slots_.size() * 7) {
            const std::size_t next_cap = (size_ * 2 >= slots_.size()) ? (slots_.size() * 2) : slots_.size();
            rehash(next_cap);
        }
    }

    void rehash(std::size_t new_cap) {
        std::vector<Slot> grown(new_cap);
        const std::size_t mask = new_cap - 1;
        for (Slot& s : slots_) {
            if (s.state != 1) continue;
            std::size_t i = hash_idx(s.key, mask);
            while (grown[i].state != 0) i = (i + 1) & mask;
            grown[i] = std::move(s);
        }
        slots_.swap(grown);
        used_ = size_;
    }

    std::vector<Slot> slots_;
    std::size_t size_ = 0;
    std::size_t used_ = 0;
};

// =============================================================================
// 65,536-entry Flat BMP Normalization Table (fuses V1 TextNormalizer single-array
// O(1) lookup for fullwidth ASCII + Unicode 17 case folding + SC/TC CJK folding!)
// =============================================================================
struct AnalyzerTables {
    static constexpr std::uint32_t kMultiFlag = 0x80000000u;

    // For cp <= 0xFFFF: if (bmp_map[cp] & kMultiFlag) == 0, maps directly to single char32_t in 1 cache hit!
    // Otherwise lower bits index into multi_folds[idx].
    std::vector<std::uint32_t> bmp_map;
    std::vector<std::u32string> multi_folds;
    std::unordered_map<char32_t, std::u32string> supp_case_fold;
    std::unordered_map<char32_t, char32_t> supp_tc_to_sc;
    alignas(64) std::array<std::uint32_t, 16> stopword_hashes{};

    [[nodiscard]] inline bool is_stopword(std::uint32_t h) const noexcept {
#if defined(__aarch64__) || defined(__ARM_NEON)
        const uint32x4_t target = vdupq_n_u32(h);
        const uint32x4_t m0 = vceqq_u32(vld1q_u32(stopword_hashes.data() + 0), target);
        const uint32x4_t m1 = vceqq_u32(vld1q_u32(stopword_hashes.data() + 4), target);
        const uint32x4_t m2 = vceqq_u32(vld1q_u32(stopword_hashes.data() + 8), target);
        const uint32x4_t m3 = vceqq_u32(vld1q_u32(stopword_hashes.data() + 12), target);
        return vmaxvq_u32(vorrq_u32(vorrq_u32(m0, m1), vorrq_u32(m2, m3))) != 0u;
#elif defined(__x86_64__) || defined(_M_X64)
        const __m128i target = _mm_set1_epi32(static_cast<int>(h));
        const __m128i m0 = _mm_cmpeq_epi32(_mm_load_si128(reinterpret_cast<const __m128i*>(stopword_hashes.data() + 0)), target);
        const __m128i m1 = _mm_cmpeq_epi32(_mm_load_si128(reinterpret_cast<const __m128i*>(stopword_hashes.data() + 4)), target);
        const __m128i m2 = _mm_cmpeq_epi32(_mm_load_si128(reinterpret_cast<const __m128i*>(stopword_hashes.data() + 8)), target);
        const __m128i m3 = _mm_cmpeq_epi32(_mm_load_si128(reinterpret_cast<const __m128i*>(stopword_hashes.data() + 12)), target);
        return _mm_movemask_epi8(_mm_or_si128(_mm_or_si128(m0, m1), _mm_or_si128(m2, m3))) != 0;
#else
        for (std::uint32_t sw : stopword_hashes) {
            if (sw == h) return true;
        }
        return false;
#endif
    }

    static const AnalyzerTables& instance() {
        static const AnalyzerTables tbl = build();
        return tbl;
    }

    static AnalyzerTables build() {
        AnalyzerTables t;
        t.bmp_map.resize(65536);
        for (std::uint32_t cp = 0; cp < 65536; ++cp) {
            std::uint32_t mapped = cp;
            if (cp >= 0xFF01 && cp <= 0xFF5E) mapped = cp - 0xFF01 + 0x0021;
            else if (cp == 0x3000) mapped = U' ';
            if (mapped >= U'A' && mapped <= U'Z') mapped = mapped - U'A' + U'a';
            t.bmp_map[cp] = mapped;
        }

        std::unordered_map<char32_t, std::u32string> raw_case_fold;
        std::unordered_map<char32_t, char32_t> raw_tc_to_sc;

        // Parse Unicode 17 CaseFolding.txt ("XXXX; [CF]; YYYY...; # ...")
        std::string_view cf = resources::unicode17_case_folding_txt();
        std::size_t pos = 0;
        while (pos < cf.size()) {
            std::size_t nl = cf.find('\n', pos);
            std::string_view line = (nl == std::string_view::npos) ? cf.substr(pos) : cf.substr(pos, nl - pos);
            pos = (nl == std::string_view::npos) ? cf.size() : nl + 1;
            if (line.empty() || line[0] == '#') continue;
            auto s1 = line.find(';');
            if (s1 == std::string_view::npos) continue;
            auto s2 = line.find(';', s1 + 1);
            if (s2 == std::string_view::npos) continue;
            auto s3 = line.find(';', s2 + 1);
            if (s3 == std::string_view::npos) continue;

            std::string_view status = line.substr(s1 + 1, s2 - s1 - 1);
            while (!status.empty() && status.front() == ' ') status.remove_prefix(1);
            while (!status.empty() && status.back() == ' ') status.remove_suffix(1);
            if (status != "C" && status != "F") continue;

            std::uint32_t src_cp = 0;
            std::string_view src_hex = line.substr(0, s1);
            std::from_chars(src_hex.data(), src_hex.data() + src_hex.size(), src_cp, 16);

            std::string_view dst_part = line.substr(s2 + 1, s3 - s2 - 1);
            std::u32string mapped;
            std::size_t dp = 0;
            while (dp < dst_part.size()) {
                while (dp < dst_part.size() && dst_part[dp] == ' ') ++dp;
                if (dp >= dst_part.size()) break;
                std::size_t sp = dst_part.find(' ', dp);
                std::string_view h = (sp == std::string_view::npos) ? dst_part.substr(dp) : dst_part.substr(dp, sp - dp);
                std::uint32_t dcp = 0;
                std::from_chars(h.data(), h.data() + h.size(), dcp, 16);
                if (dcp > 0) mapped.push_back(static_cast<char32_t>(dcp));
                dp = (sp == std::string_view::npos) ? dst_part.size() : sp + 1;
            }
            if (src_cp > 0 && !mapped.empty()) {
                raw_case_fold.emplace(static_cast<char32_t>(src_cp), std::move(mapped));
            }
        }

        // Parse search-sc-tc-map.json
        if (auto sc_json = json::parse(resources::search_sc_tc_map_json())) {
            if (sc_json->is_object()) {
                auto map_pair = [&](std::string_view k, std::string_view v) {
                    std::size_t ki = 0, vi = 0;
                    char32_t kcp = next_utf8_cp(k, ki);
                    char32_t vcp = next_utf8_cp(v, vi);
                    if (kcp > 0 && vcp > 0 && ki == k.size() && vi == v.size()) {
                        raw_tc_to_sc[kcp] = vcp;
                    }
                };
                for (const auto& [k, val] : sc_json->as_object()) {
                    if (val.is_string()) {
                        map_pair(k, val.as_str());
                    } else if (val.is_object()) {
                        for (const auto& [ik, iv] : val.as_object()) {
                            if (iv.is_string()) map_pair(ik, iv.as_str());
                        }
                    }
                }
            }
        }

        // Bake TC->SC & CaseFolding into the flat 65,536-entry BMP table
        for (const auto& [kcp, vcp] : raw_tc_to_sc) {
            if (kcp < 65536) {
                t.bmp_map[static_cast<std::size_t>(kcp)] = static_cast<std::uint32_t>(vcp);
            } else {
                t.supp_tc_to_sc[kcp] = vcp;
            }
        }
        for (const auto& [src, dst] : raw_case_fold) {
            std::u32string chained;
            chained.reserve(dst.size());
            for (char32_t fc : dst) {
                if (auto tc = raw_tc_to_sc.find(fc); tc != raw_tc_to_sc.end()) chained.push_back(tc->second);
                else chained.push_back(fc);
            }
            if (src < 65536) {
                if (chained.size() == 1) {
                    t.bmp_map[static_cast<std::size_t>(src)] = static_cast<std::uint32_t>(chained[0]);
                } else {
                    std::uint32_t idx = static_cast<std::uint32_t>(t.multi_folds.size());
                    t.multi_folds.push_back(std::move(chained));
                    t.bmp_map[static_cast<std::size_t>(src)] = kMultiFlag | idx;
                }
            } else {
                t.supp_case_fold.emplace(src, std::move(chained));
            }
        }

        static constexpr std::array<std::string_view, 15> kStopwords = {
            "the", "and", "for", "with", "that", "this", "from", "are", "was", "were", "的", "了", "和", "是", "在"
        };
        for (std::size_t i = 0; i < kStopwords.size(); ++i) {
            t.stopword_hashes[i] = hash_term(kStopwords[i]);
        }
        t.stopword_hashes[15] = t.stopword_hashes[0]; // pad lane 15 with valid stopword for branchless 16-lane SIMD
        return t;
    }

    inline void fold_append(char32_t cp, std::u32string& out) const {
        if (cp < 65536) {
            std::uint32_t entry = bmp_map[static_cast<std::size_t>(cp)];
            if ((entry & kMultiFlag) == 0) {
                out.push_back(static_cast<char32_t>(entry));
                return;
            }
            const auto& multi = multi_folds[entry & ~kMultiFlag];
            out.append(multi.data(), multi.size());
            return;
        }
        if (auto it = supp_case_fold.find(cp); it != supp_case_fold.end()) {
            out.append(it->second.data(), it->second.size());
            return;
        }
        if (auto tc = supp_tc_to_sc.find(cp); tc != supp_tc_to_sc.end()) {
            out.push_back(tc->second);
            return;
        }
        out.push_back(cp);
    }
};

struct TokenSpan {
    std::uint32_t hash32 = 0;
    int position = 0;
    int width = 1;
    std::size_t byte_start = 0;
    std::size_t byte_end = 0;
    bool is_stopword = false;
};

[[nodiscard]] inline bool is_pure_ascii_swar(std::string_view sv) noexcept {
    const auto* p = reinterpret_cast<const std::uint8_t*>(sv.data());
    std::size_t i = 0;
    const std::size_t n = sv.size();
    while (i + 8 <= n) {
        std::uint64_t w;
        std::memcpy(&w, p + i, 8);
        if ((w & 0x8080808080808080ULL) != 0) return false;
        i += 8;
    }
    for (; i < n; ++i) {
        if ((p[i] & 0x80u) != 0) return false;
    }
    return true;
}

consteval std::array<std::uint8_t, 128> build_ascii_word_fold_lut() noexcept {
    std::array<std::uint8_t, 128> t{};
    for (int c = 'a'; c <= 'z'; ++c) t[static_cast<std::size_t>(c)] = static_cast<std::uint8_t>(c);
    for (int c = 'A'; c <= 'Z'; ++c) t[static_cast<std::size_t>(c)] = static_cast<std::uint8_t>(c - 'A' + 'a');
    for (int c = '0'; c <= '9'; ++c) t[static_cast<std::size_t>(c)] = static_cast<std::uint8_t>(c);
    return t;
}

alignas(64) constexpr auto AsciiWordFoldLut = build_ascii_word_fold_lut();

[[nodiscard]] std::vector<TokenSpan> tokenize_text(std::string_view text, bool is_query, int& io_pos) {
    const auto& tables = AnalyzerTables::instance();

    // Pure-ASCII zero-MappedChar fast path (skips 256 KiB BMP table lookups & MappedChar vector alloc!)
    if (is_pure_ascii_swar(text)) [[likely]] {
        std::vector<TokenSpan> tokens;
        tokens.reserve(text.size() / 5 + 8);
        char word_buf[128];
        const auto* p = reinterpret_cast<const std::uint8_t*>(text.data());
        const std::size_t n = text.size();
        std::size_t i = 0;
        while (i < n && tokens.size() < 32768) {
            std::uint8_t fc = AsciiWordFoldLut[p[i]];
            if (fc == 0) { ++i; continue; }
            std::size_t start = i;
            std::size_t wlen = 0;
            while (i < n && wlen < 128) {
                std::uint8_t lc = AsciiWordFoldLut[p[i]];
                if (lc == 0) break;
                word_buf[wlen++] = static_cast<char>(lc);
                ++i;
            }
            if (wlen > 0) {
                std::uint32_t h = hash_term(std::string_view(word_buf, wlen));
                tokens.push_back(TokenSpan{
                    h, io_pos++, 1, start, i, tables.is_stopword(h)
                });
            }
        }
        return tokens;
    }

    // Streaming non-ASCII / CJK tokenizer (zero full-document MappedChar vector allocation!)
    struct MappedChar {
        char32_t cp;
        std::size_t byte_start;
        std::size_t byte_end;
    };

    std::vector<TokenSpan> tokens;
    tokens.reserve(text.size() / 4 + 8);

    std::string word_scratch;
    word_scratch.reserve(128);
    bool in_word = false;
    std::size_t word_byte_start = 0;
    std::size_t word_byte_end = 0;

    std::array<MappedChar, 64> cjk_stack{};
    std::size_t cjk_n = 0;
    std::vector<MappedChar> cjk_overflow;
    std::string cjk_scratch;
    cjk_scratch.reserve(16);

    auto flush_word = [&]() {
        if (!in_word) return;
        in_word = false;
        if (!word_scratch.empty() && tokens.size() < 32768) {
            std::uint32_t h = hash_term(word_scratch);
            tokens.push_back(TokenSpan{
                h, io_pos++, 1, word_byte_start, word_byte_end, tables.is_stopword(h)
            });
        }
        word_scratch.clear();
    };

    auto flush_cjk = [&]() {
        const std::size_t run_len = cjk_overflow.empty() ? cjk_n : cjk_overflow.size();
        if (run_len == 0) return;
        const MappedChar* run = cjk_overflow.empty() ? cjk_stack.data() : cjk_overflow.data();
        if (tokens.size() < 32768) {
            if (run_len == 1) {
                cjk_scratch.clear();
                append_utf8_cp(cjk_scratch, run[0].cp);
                std::uint32_t h = hash_term(cjk_scratch);
                tokens.push_back(TokenSpan{
                    h, io_pos++, 1, run[0].byte_start, run[0].byte_end, tables.is_stopword(h)
                });
            } else {
                for (std::size_t k = 0; k < run_len; ++k) {
                    if (!is_query) {
                        cjk_scratch.clear();
                        append_utf8_cp(cjk_scratch, run[k].cp);
                        std::uint32_t uh = hash_term(cjk_scratch);
                        tokens.push_back(TokenSpan{
                            uh, io_pos + static_cast<int>(k), 1,
                            run[k].byte_start, run[k].byte_end, tables.is_stopword(uh)
                        });
                    }
                    if (k + 1 < run_len) {
                        cjk_scratch.clear();
                        append_utf8_cp(cjk_scratch, run[k].cp);
                        append_utf8_cp(cjk_scratch, run[k + 1].cp);
                        std::uint32_t bh = hash_term(cjk_scratch);
                        tokens.push_back(TokenSpan{
                            bh, io_pos + static_cast<int>(k), 2,
                            run[k].byte_start, run[k + 1].byte_end, false
                        });
                    }
                }
                io_pos += static_cast<int>(run_len);
            }
        }
        cjk_n = 0;
        cjk_overflow.clear();
    };

    auto consume_cp = [&](char32_t cp, std::size_t start_b, std::size_t end_b) {
        if (is_word_cp(cp)) {
            if (cjk_n > 0 || !cjk_overflow.empty()) flush_cjk();
            if (!in_word) {
                in_word = true;
                word_byte_start = start_b;
                word_byte_end = end_b;
                word_scratch.clear();
                append_utf8_cp(word_scratch, cp);
            } else if (word_scratch.size() < 128) {
                append_utf8_cp(word_scratch, cp);
                word_byte_end = end_b;
            } else {
                // Exact parity with original: word run caps at 128 bytes and splits into a new token
                flush_word();
                in_word = true;
                word_byte_start = start_b;
                word_byte_end = end_b;
                append_utf8_cp(word_scratch, cp);
            }
        } else if (is_cjk_cp(cp)) {
            if (in_word) flush_word();
            if (cjk_overflow.empty()) {
                if (cjk_n < cjk_stack.size()) {
                    cjk_stack[cjk_n++] = {cp, start_b, end_b};
                } else {
                    cjk_overflow.assign(cjk_stack.begin(), cjk_stack.end());
                    cjk_overflow.push_back({cp, start_b, end_b});
                }
            } else {
                cjk_overflow.push_back({cp, start_b, end_b});
            }
        } else {
            if (in_word) flush_word();
            if (cjk_n > 0 || !cjk_overflow.empty()) flush_cjk();
        }
    };

    std::size_t idx = 0;
    std::u32string folded_buf;
    folded_buf.reserve(4);
    while (idx < text.size() && tokens.size() < 32768) {
        std::size_t start_b = idx;
        char32_t raw_cp = next_utf8_cp(text, idx);
        std::size_t end_b = idx;
        if (raw_cp < 65536) {
            std::uint32_t entry = tables.bmp_map[static_cast<std::size_t>(raw_cp)];
            if ((entry & AnalyzerTables::kMultiFlag) == 0) {
                consume_cp(static_cast<char32_t>(entry), start_b, end_b);
                continue;
            }
        }
        folded_buf.clear();
        tables.fold_append(raw_cp, folded_buf);
        for (char32_t fcp : folded_buf) {
            consume_cp(fcp, start_b, end_b);
        }
    }
    flush_word();
    flush_cjk();
    return tokens;
}

inline void write_varint(std::vector<std::uint8_t>& out, std::uint32_t v) {
    while (v >= 128u) {
        out.push_back(static_cast<std::uint8_t>(v | 128u));
        v >>= 7;
    }
    out.push_back(static_cast<std::uint8_t>(v));
}

[[nodiscard]] constexpr std::uint8_t quantize_tf(int v) noexcept {
    if (v <= 10) return static_cast<std::uint8_t>(v);
    if (v <= 12) return 11;
    if (v <= 15) return 12;
    if (v <= 20) return 13;
    if (v <= 30) return 14;
    if (v <= 50) return 15;
    if (v <= 100) return 16;
    return 17;
}

[[nodiscard]] constexpr std::size_t align8(std::size_t v) noexcept {
    return (v + 7uz) & ~7uz;
}

// Keep byte comparison and hashing on the same ordered fields (tag descriptions
// and other presentation-only fields do not affect the indexed document).
[[nodiscard]] auto search_doc_header_fields(const PublishedArticleRecord& a) noexcept {
    return std::tuple{
        a.id, a.revision, a.published_generation, a.published_at_ms, a.category_id,
        std::string_view{a.category_name}, std::string_view{a.title}, std::string_view{a.summary},
    };
}

[[nodiscard]] bool same_search_doc(const PublishedArticleRecord& a, const PublishedArticleRecord& b) noexcept {
    return search_doc_header_fields(a) == search_doc_header_fields(b) &&
           a.body_markdown == b.body_markdown &&
           std::ranges::equal(a.tags, b.tags, [](const TagItem& x, const TagItem& y) {
               return x.id == y.id && x.name == y.name;
           });
}

[[nodiscard]] std::array<std::uint8_t, 32> compute_search_doc_fingerprint(const PublishedArticleRecord& a) noexcept {
    crypto::Sha256 h;
    auto feed_i32 = [&](std::int32_t v) {
        std::uint8_t b[4]; write_i32_le(b, v); h.update(b);
    };
    auto feed = [&](auto v) {
        using T = decltype(v);
        if constexpr (std::is_same_v<T, std::int32_t>) {
            feed_i32(v);
        } else if constexpr (std::is_same_v<T, std::int64_t>) {
            std::uint8_t b[8]; write_i64_le(b, v); h.update(b);
        } else {
            static_assert(std::is_same_v<T, std::string_view>);
            feed_i32(static_cast<std::int32_t>(v.size()));
            if (!v.empty()) h.update(v);
        }
    };
    std::apply([&](auto... fields) { (feed(fields), ...); }, search_doc_header_fields(a));
    feed(std::string_view{a.body_markdown});
    feed_i32(static_cast<std::int32_t>(a.tags.size()));
    for (const auto& t : a.tags) {
        feed_i32(t.id);
        feed(std::string_view{t.name});
    }
    return h.finalize();
}

struct CorpusPosition {
    int offset = 0;
    std::uint8_t field = 0; // 1=Title, 4=Body
    int width = 1;
    bool operator==(const CorpusPosition&) const noexcept = default;
    auto operator<=>(const CorpusPosition&) const noexcept = default;
};

struct CorpusFreq {
    int title_tf = 0;
    int meta_tf = 0;
    int body_tf = 0;
    std::vector<CorpusPosition> positions;
};

struct EncodedCorpusTerm {
    std::size_t offset;
    std::uint32_t hash;
    std::uint32_t size;
};

struct AnalyzedDoc {
    std::array<std::uint8_t, 32> fingerprint{};
    PublishedArticleRecord article;
    std::string plain_body;
    float doc_len = 1.0f;
    std::vector<std::pair<std::uint32_t, float>> term_weights;
    // FSPK corpus stats (computed once per changed document, reused across generations!)
    std::vector<EncodedCorpusTerm> corpus_terms;
    std::vector<std::uint8_t> corpus_posting_payload;
    int corpus_doc_length = 1;
    std::size_t corpus_estimated_bytes = 0;
};

[[nodiscard]] std::shared_ptr<AnalyzedDoc> analyze_article_once(
    const PublishedArticleRecord& a,
    const std::array<std::uint8_t, 32>& fp,
    bool need_corpus_data) {
    auto doc = std::make_shared<AnalyzedDoc>();
    doc->fingerprint = fp;
    doc->article = a;

    auto ext = markdown::extract_for_search(a.body_markdown);

    std::unordered_map<std::uint32_t, CorpusFreq> corpus_terms;
    FlatU32Map<float> wmap;
    wmap.reserve(64);
    int total_toks = 0;
    int corpus_total_len = 0;
    int max_pos_end = 0;
    std::size_t pos_count = 0;

    auto ingest = [&](std::string_view s, float weight, bool record_corpus, std::uint8_t wire_field) {
        if (s.empty()) return;
        int pos = 0;
        auto tks = tokenize_text(s, false, pos);
        total_toks += pos;
        if (need_corpus_data && record_corpus) corpus_total_len += pos;
        for (const auto& tk : tks) {
            if (!tk.is_stopword) wmap.emplace_or_get(tk.hash32, 0.0f) += weight;
            if (need_corpus_data && record_corpus) {
                auto& f = corpus_terms[tk.hash32];
                if (wire_field == 1) ++f.title_tf;
                else if (wire_field == 4) ++f.body_tf;
                else ++f.meta_tf;
                if (!tk.is_stopword && (wire_field == 1 || wire_field == 4) && f.positions.size() < 256) {
                    f.positions.push_back(CorpusPosition{tk.position, wire_field, tk.width});
                    max_pos_end = std::max(max_pos_end, tk.position + tk.width);
                    ++pos_count;
                }
            }
        }
    };

    ingest(a.title, 4.5f, true, 1);
    ingest(a.summary, 2.2f, true, 0);
    if (a.category_id > 0) ingest(a.category_name, 3.0f, true, 0);
    for (const auto& t : a.tags) ingest(t.name, 3.0f, true, 0);
    for (const auto& h : ext.headings) ingest(h, 2.5f, false, 0);
    for (const auto& c : ext.code_blocks) ingest(c, 1.4f, false, 0);
    ingest(ext.body_text, 1.0f, true, 4);

    doc->doc_len = static_cast<float>(std::max(1, total_toks));
    doc->term_weights.reserve(wmap.size());
    wmap.for_each([&](std::uint32_t h, float w) {
        doc->term_weights.emplace_back(h, w);
    });

    if (need_corpus_data) {
        // Frequencies and positions do not depend on shard membership. Encode
        // each document's posting suffix once; only ID deltas are page-local.
        doc->corpus_terms.reserve(corpus_terms.size());
        auto& encoded = doc->corpus_posting_payload;
        encoded.reserve(corpus_terms.size() * 4 + pos_count * 3);
        for (auto& [hash, freq] : corpus_terms) {
            auto& positions = freq.positions;
            if (positions.size() > 1) {
                std::sort(positions.begin(), positions.end());
                positions.erase(std::unique(positions.begin(), positions.end()), positions.end());
            }
            const auto offset = encoded.size();
            encoded.push_back(quantize_tf(freq.title_tf));
            encoded.push_back(quantize_tf(freq.meta_tf));
            encoded.push_back(quantize_tf(freq.body_tf));
            write_varint(encoded, static_cast<std::uint32_t>(positions.size()));
            int prior_off = 0;
            for (const auto& cp : positions) {
                write_varint(encoded, static_cast<std::uint32_t>(cp.offset - prior_off));
                write_varint(encoded, static_cast<std::uint32_t>(cp.width));
                write_varint(encoded, static_cast<std::uint32_t>(cp.field));
                prior_off = cp.offset;
            }
            // At most 256 positions with three 32-bit varints each.
            doc->corpus_terms.push_back({offset, hash, static_cast<std::uint32_t>(encoded.size() - offset)});
        }
        doc->corpus_doc_length = std::max(1, std::max(corpus_total_len, max_pos_end));
        std::size_t text_bytes = a.title.size() + a.summary.size() +
                                 (a.category_id > 0 ? 16 + a.category_name.size() : 0);
        for (const auto& t : a.tags) text_bytes += 18 + t.name.size();
        doc->corpus_estimated_bytes = wire::layouts::SearchDocumentRecordSize + text_bytes +
                                      doc->corpus_terms.size() * 40 + pos_count * 7;
    }

    doc->plain_body = std::move(ext.body_text);
    return doc;
}

// Build-time mapping from a term hash to the dense run assigned on first use.
class DenseTermSlots {
public:
    [[nodiscard]] std::uint32_t find_or_insert(std::uint32_t hash, std::uint32_t next_index) {
        auto* slot = &locate(slots_, hash);
        if (slot->run_plus_one) return slot->run_plus_one - 1;
        if (next_index >= slots_.size() * 3 / 4) {
            std::vector<Slot> grown(slots_.size() * 2);
            for (const auto& occupied : slots_) {
                if (occupied.run_plus_one) locate(grown, occupied.hash) = occupied;
            }
            slots_.swap(grown);
            slot = &locate(slots_, hash);
        }
        *slot = {hash, next_index + 1};
        return next_index;
    }

private:
    struct Slot {
        std::uint32_t hash = 0;
        std::uint32_t run_plus_one = 0; // zero denotes an empty slot, not an empty hash
    };
    std::vector<Slot> slots_ = std::vector<Slot>(64);

    static Slot& locate(std::span<Slot> table, std::uint32_t hash) noexcept {
        const auto mask = table.size() - 1;
        const auto mixed = static_cast<std::uint32_t>(hash * 0x9e3779b1u);
        std::size_t i = (mixed ^ (mixed >> 16)) & mask;
        while (table[i].run_plus_one && table[i].hash != hash) i = (i + 1) & mask;
        return table[i];
    }
};

// Encodes one FSPK v4 / FHS2 v4 shard package directly from AnalyzedDoc pointers (zero copy!)
[[nodiscard]] std::vector<std::uint8_t> encode_fspk_v4_shard(std::span<const AnalyzedDoc* const> docs) {
    using namespace wire;
    struct PostingItem {
        std::int32_t article_id;
        std::uint32_t size;
        const std::uint8_t* payload;
    };
    // Page estimation charges at least 40 bytes per posting, bounding all
    // counts, dense indices and cursors well below uint32_t.
    struct TermRun {
        std::uint32_t cursor = 0;
        std::uint32_t count = 0;
    };
    DenseTermSlots slots;
    std::vector<TermRun> runs;
    std::vector<std::uint64_t> ordered_terms;

    std::size_t payload_bytes = 0;
    std::size_t posting_count = 0;
    for (const auto* d : docs) {
        payload_bytes += d->corpus_posting_payload.size();
        posting_count += d->corpus_terms.size();
    }
    std::vector<std::uint32_t> posting_runs;
    posting_runs.reserve(posting_count);
    for (const auto* d : docs) {
        for (const auto& term : d->corpus_terms) {
            const auto index = slots.find_or_insert(term.hash, static_cast<std::uint32_t>(runs.size()));
            if (index == runs.size()) {
                ordered_terms.push_back((std::uint64_t{term.hash} << 32) | index);
                runs.push_back({0, 1});
            } else {
                ++runs[index].count;
            }
            posting_runs.push_back(index);
        }
    }
    std::ranges::sort(ordered_terms);
    std::uint32_t item_count = 0;
    for (auto key : ordered_terms) {
        auto& run = runs[static_cast<std::uint32_t>(key)];
        run.cursor = item_count;
        item_count += run.count;
    }
    std::vector<PostingItem> postings(posting_count);
    // The recorded dense indices are in the same order as the document walk.
    // Scattering therefore does not have to hash or probe the term again.
    auto run_id = posting_runs.begin();
    for (const auto* d : docs) {
        for (const auto& term : d->corpus_terms) {
            auto& run = runs[*run_id++];
            postings[run.cursor++] =
                PostingItem{d->article.id, term.size, d->corpus_posting_payload.data() + term.offset};
        }
    }

    struct TermRow {
        std::uint32_t hash;
        float idf;
        std::int32_t offset;
        std::int32_t length;
        bool has_positions;
    };
    std::vector<TermRow> term_rows;
    term_rows.reserve(runs.size());
    std::vector<std::uint8_t> posting_bytes;
    posting_bytes.reserve(payload_bytes + item_count * 2 + runs.size());

    for (const auto key : ordered_terms) {
        const auto hash = static_cast<std::uint32_t>(key >> 32);
        const auto& run = runs[static_cast<std::uint32_t>(key)];
        const auto plist = std::span(postings).subspan(run.cursor - run.count, run.count);
        auto start = static_cast<std::int32_t>(posting_bytes.size());
        write_varint(posting_bytes, static_cast<std::uint32_t>(plist.size()));
        std::int32_t prev_id = 0;
        bool has_pos = false;
        for (const auto& p : plist) {
            write_varint(posting_bytes, static_cast<std::uint32_t>(p.article_id - prev_id));
            prev_id = p.article_id;
            posting_bytes.insert(posting_bytes.end(), p.payload, p.payload + p.size);
            // The position-count varint starts immediately after the three
            // frequency bytes. Its first byte is zero only for count zero.
            has_pos |= p.payload[3] != 0;
        }
        float idf = static_cast<float>(std::log(1.0 + (static_cast<double>(docs.size()) - static_cast<double>(plist.size()) + 0.5) /
                                                      (static_cast<double>(plist.size()) + 0.5)));
        term_rows.push_back(TermRow{
            hash, idf, start, static_cast<std::int32_t>(posting_bytes.size()) - start, has_pos
        });
    }

    std::vector<std::uint8_t> strings_blob;
    auto append_str = [&](std::string_view sv) -> std::pair<std::int32_t, std::uint16_t> {
        if (sv.empty()) return {0, 0};
        auto off = static_cast<std::int32_t>(strings_blob.size());
        const auto* ptr = reinterpret_cast<const std::uint8_t*>(sv.data());
        strings_blob.insert(strings_blob.end(), ptr, ptr + sv.size());
        return {off, static_cast<std::uint16_t>(sv.size())};
    };

    std::map<std::int32_t, std::string_view> cat_map;
    std::map<std::int32_t, std::string_view> tag_map;
    for (const auto* d : docs) {
        if (d->article.category_id > 0) cat_map.emplace(d->article.category_id, d->article.category_name);
        for (const auto& t : d->article.tags) tag_map.emplace(t.id, t.name);
    }

    struct DictEntry {
        std::int32_t id;
        std::pair<std::int32_t, std::uint16_t> slice;
    };
    std::vector<DictEntry> categories;
    std::unordered_map<std::int32_t, std::uint16_t> cat_idx;
    for (const auto& [cid, cname] : cat_map) {
        cat_idx[cid] = static_cast<std::uint16_t>(categories.size());
        categories.push_back(DictEntry{cid, append_str(cname)});
    }

    std::vector<DictEntry> tags;
    std::unordered_map<std::int32_t, std::uint16_t> tag_idx;
    for (const auto& [tid, tname] : tag_map) {
        tag_idx[tid] = static_cast<std::uint16_t>(tags.size());
        tags.push_back(DictEntry{tid, append_str(tname)});
    }

    struct DocSlices {
        std::pair<std::int32_t, std::uint16_t> title;
        std::pair<std::int32_t, std::uint16_t> summary;
    };
    std::vector<DocSlices> doc_slices(docs.size());
    std::vector<std::uint16_t> tag_refs;
    double sum_doc_len = 0.0;
    for (std::size_t i = 0; i < docs.size(); ++i) {
        const auto& a = docs[i]->article;
        doc_slices[i] = DocSlices{append_str(a.title), append_str(a.summary)};
        for (const auto& t : a.tags) tag_refs.push_back(tag_idx[t.id]);
        sum_doc_len += static_cast<double>(docs[i]->corpus_doc_length);
    }

    const std::size_t term_start = layouts::SearchShardHeaderSize;
    const std::size_t doc_start = align8(term_start + term_rows.size() * layouts::SearchTermRecordSize);
    const std::size_t cat_start = align8(doc_start + docs.size() * layouts::SearchDocumentRecordSize);
    const std::size_t tag_start = align8(cat_start + categories.size() * layouts::SearchDictionaryRecordSize);
    const std::size_t tag_ref_start = align8(tag_start + tags.size() * layouts::SearchDictionaryRecordSize);
    const std::size_t string_start = align8(tag_ref_start + tag_refs.size() * 2);
    const std::size_t posting_start = align8(string_start + strings_blob.size());
    const std::size_t shard_size = posting_start + posting_bytes.size();

    std::vector<std::uint8_t> pkg(layouts::SearchPackagePayloadOffset + shard_size, 0);
    write_u32_le(pkg.data() + 0, layouts::SearchPackageMagic);
    write_u32_le(pkg.data() + 4, layouts::SearchArtifactVersion);
    write_i32_le(pkg.data() + 8, 1);
    write_i32_le(pkg.data() + layouts::SearchPackageEntryOffset + 8, static_cast<std::int32_t>(layouts::SearchPackagePayloadOffset));
    write_i32_le(pkg.data() + layouts::SearchPackageEntryOffset + 12, static_cast<std::int32_t>(shard_size));

    std::uint8_t* shard = pkg.data() + layouts::SearchPackagePayloadOffset;
    const std::array<std::int32_t, 17> hdr_fields = {
        static_cast<std::int32_t>(layouts::SearchShardMagic),
        static_cast<std::int32_t>(layouts::SearchArtifactVersion),
        0,
        1,
        static_cast<std::int32_t>(term_rows.size()),
        static_cast<std::int32_t>(docs.size()),
        static_cast<std::int32_t>(categories.size()),
        static_cast<std::int32_t>(tags.size()),
        static_cast<std::int32_t>(tag_refs.size()),
        static_cast<std::int32_t>(term_start),
        static_cast<std::int32_t>(doc_start),
        static_cast<std::int32_t>(cat_start),
        static_cast<std::int32_t>(tag_start),
        static_cast<std::int32_t>(tag_ref_start),
        static_cast<std::int32_t>(string_start),
        static_cast<std::int32_t>(posting_start),
        static_cast<std::int32_t>(posting_bytes.size()),
    };
    for (std::size_t i = 0; i < hdr_fields.size(); ++i) {
        write_i32_le(shard + i * 4, hdr_fields[i]);
    }
    float avgdl = docs.empty() ? 1.0f : static_cast<float>(sum_doc_len / static_cast<double>(docs.size()));
    write_u32_le(shard + 68, std::bit_cast<std::uint32_t>(avgdl));

    for (std::size_t i = 0; i < term_rows.size(); ++i) {
        std::uint8_t* r = shard + term_start + i * layouts::SearchTermRecordSize;
        write_u32_le(r + 0, term_rows[i].hash);
        write_u32_le(r + 4, std::bit_cast<std::uint32_t>(term_rows[i].idf));
        write_i32_le(r + 8, term_rows[i].offset);
        write_i32_le(r + 12, term_rows[i].length);
        write_i32_le(r + 16, term_rows[i].has_positions ? 1 : 0);
    }

    std::int32_t tag_off = 0;
    for (std::size_t i = 0; i < docs.size(); ++i) {
        const auto* d = docs[i];
        const auto& a = d->article;
        std::uint8_t* r = shard + doc_start + i * layouts::SearchDocumentRecordSize;
        write_i32_le(r + 0, a.id);
        write_u16_le(r + 4, a.category_id > 0 ? cat_idx[a.category_id] : static_cast<std::uint16_t>(0xFFFFu));
        write_u16_le(r + 6, static_cast<std::uint16_t>(a.tags.size()));
        write_i32_le(r + 8, tag_off);
        write_i32_le(r + 20, d->corpus_doc_length);
        write_i64_le(r + 24, a.published_at_ms);
        write_i32_le(r + 32, doc_slices[i].title.first);
        write_u16_le(r + 36, doc_slices[i].title.second);
        write_i32_le(r + 40, doc_slices[i].summary.first);
        write_u16_le(r + 44, doc_slices[i].summary.second);
        write_i64_le(r + 52, a.revision);
        write_i32_le(r + 60, a.revision_no > 0 ? a.revision_no : static_cast<std::int32_t>(a.revision));
        write_i64_le(r + 64, a.published_generation);
        write_i32_le(r + 72, a.publication_no > 0 ? a.publication_no : 1);
        tag_off += static_cast<std::int32_t>(a.tags.size());
    }

    for (std::size_t i = 0; i < categories.size(); ++i) {
        std::uint8_t* r = shard + cat_start + i * layouts::SearchDictionaryRecordSize;
        write_i32_le(r + 0, categories[i].id);
        write_i32_le(r + 4, categories[i].slice.first);
        write_u16_le(r + 8, categories[i].slice.second);
    }
    for (std::size_t i = 0; i < tags.size(); ++i) {
        std::uint8_t* r = shard + tag_start + i * layouts::SearchDictionaryRecordSize;
        write_i32_le(r + 0, tags[i].id);
        write_i32_le(r + 4, tags[i].slice.first);
        write_u16_le(r + 8, tags[i].slice.second);
    }
    for (std::size_t i = 0; i < tag_refs.size(); ++i) {
        write_u16_le(shard + tag_ref_start + i * 2, tag_refs[i]);
    }
    if (!strings_blob.empty()) std::memcpy(shard + string_start, strings_blob.data(), strings_blob.size());
    if (!posting_bytes.empty()) std::memcpy(shard + posting_start, posting_bytes.data(), posting_bytes.size());
    return pkg;
}

// =============================================================================
// Block-Max WAND 64-Doc Skip Block Inverted Segment (LSM immutable segment)
// =============================================================================
constexpr std::size_t kBlockDocs = 64;
constexpr double kBm25K1 = 1.2;
constexpr double kBm25B = 0.75;

struct SegmentPosting {
    std::uint32_t local_doc = 0;
    float tf_norm_factor = 0.0f; // precomputed ((tf * (k1+1)) / (tf + k1*(1 - b + b*(dl/avgdl))))!
};

struct BlockMeta {
    std::uint32_t max_doc = 0;
    float max_tf_norm = 0.0f;
};

struct TermPostingsBlock {
    std::uint32_t posting_offset = 0;
    std::uint32_t posting_count = 0;
    std::uint32_t block_offset = 0;
    float max_tf_norm = 0.0f;
};

struct SearchSegment {
    std::vector<std::shared_ptr<const AnalyzedDoc>> docs;
    FlatU32Map<TermPostingsBlock> postings;
    std::vector<SegmentPosting> posting_storage;
    std::vector<BlockMeta> block_storage;
    float built_avgdl = 1.0f;
    bool docs_in_latest_order = false;

    [[nodiscard]] std::span<const SegmentPosting> term_postings(const TermPostingsBlock& term) const noexcept {
        return std::span(posting_storage).subspan(term.posting_offset, term.posting_count);
    }

    [[nodiscard]] std::span<const BlockMeta> term_blocks(const TermPostingsBlock& term) const noexcept {
        return std::span(block_storage).subspan(term.block_offset, (term.posting_count + kBlockDocs - 1) / kBlockDocs);
    }
};

struct LiveSegmentRef {
    std::shared_ptr<const SearchSegment> seg;
    std::vector<std::uint64_t> alive_bits; // 64-bit word tombstone bitset (1 = live, 0 = dead)
    std::size_t live_count = 0;

    [[nodiscard]] inline bool is_alive(std::uint32_t local_doc) const noexcept {
        return ((alive_bits[local_doc >> 6] >> (local_doc & 63u)) & 1ULL) != 0ULL;
    }

    void mark_alive(std::uint32_t local_doc) noexcept {
        std::uint64_t& w = alive_bits[local_doc >> 6];
        std::uint64_t mask = 1ULL << (local_doc & 63u);
        if ((w & mask) == 0ULL) {
            w |= mask;
            ++live_count;
        }
    }
};

[[nodiscard]] std::shared_ptr<SearchSegment> build_immutable_segment(
    std::vector<std::shared_ptr<const AnalyzedDoc>> docs,
    float global_avgdl) {
    auto seg = std::make_shared<SearchSegment>();
    seg->docs = std::move(docs);
    seg->built_avgdl = std::max(1.0f, global_avgdl);
    // Local document IDs follow input order, which may differ from publication order.
    seg->docs_in_latest_order = std::ranges::is_sorted(seg->docs, std::greater<>{}, [](const auto& doc) {
        return std::pair(doc->article.published_at_ms, doc->article.id);
    });

    std::size_t total_postings = 0;
    for (const auto& doc : seg->docs) total_postings += doc->term_weights.size();
    std::vector<std::uint32_t> posting_runs;
    posting_runs.reserve(total_postings);
    struct TermRun {
        TermPostingsBlock term;
        std::uint32_t hash;
    };
    std::vector<TermRun> terms;
    {
        DenseTermSlots slots;
        for (const auto& doc : seg->docs) {
            for (const auto& [term_h, _] : doc->term_weights) {
                const auto index = slots.find_or_insert(term_h, static_cast<std::uint32_t>(terms.size()));
                if (index == terms.size()) terms.push_back({{}, term_h});
                ++terms[index].term.posting_count;
                posting_runs.push_back(index);
            }
        }
    }

    std::uint32_t posting_offset = 0;
    std::uint32_t block_offset = 0;
    for (auto& [term, _] : terms) {
        term.posting_offset = posting_offset;
        term.block_offset = block_offset;
        posting_offset += term.posting_count;
        block_offset += static_cast<std::uint32_t>((term.posting_count + kBlockDocs - 1) / kBlockDocs);
    }
    seg->posting_storage.resize(total_postings);
    seg->block_storage.resize(block_offset);

    // Scatter in input document order using the recorded run IDs. This keeps
    // both each term's postings and block-max metadata in contiguous storage.
    auto run_id = posting_runs.begin();
    for (std::uint32_t local_idx = 0; local_idx < static_cast<std::uint32_t>(seg->docs.size()); ++local_idx) {
        const auto& d = *seg->docs[local_idx];
        const double norm = kBm25K1 * (1.0 - kBm25B + kBm25B * (static_cast<double>(d.doc_len) / static_cast<double>(seg->built_avgdl)));
        for (const auto& [_, tf] : d.term_weights) {
            float tf_factor = static_cast<float>((static_cast<double>(tf) * (kBm25K1 + 1.0)) / (static_cast<double>(tf) + norm));
            auto& term = terms[*run_id++].term;
            seg->posting_storage[term.posting_offset++] = {local_idx, tf_factor};
        }
    }

    seg->postings.reserve(terms.size());
    for (auto& [term, hash] : terms) {
        term.posting_offset -= term.posting_count;
        const auto postings = seg->term_postings(term);
        auto* block = seg->block_storage.data() + term.block_offset;
        for (std::size_t start = 0; start < postings.size(); start += kBlockDocs) {
            const auto end = std::min(postings.size(), start + kBlockDocs);
            float block_max = 0.0f;
            for (const auto& posting : postings.subspan(start, end - start)) {
                if (posting.tf_norm_factor > block_max) block_max = posting.tf_norm_factor;
            }
            if (block_max > term.max_tf_norm) term.max_tf_norm = block_max;
            *block++ = {postings[end - 1].local_doc, block_max};
        }
        seg->postings.insert_or_assign(hash, term);
    }
    return seg;
}

[[nodiscard]] LiveSegmentRef build_live_segment(
    std::vector<std::shared_ptr<const AnalyzedDoc>> docs,
    float avgdl) {
    auto seg = build_immutable_segment(std::move(docs), avgdl);
    const auto count = seg->docs.size();
    return {std::move(seg), std::vector<std::uint64_t>((count + 63) / 64, ~0ULL), count};
}

struct SnippetResult {
    wire::PublicSearchSnippetField field = wire::PublicSearchSnippetField::None;
    std::string snippet;
    std::vector<wire::PublicSearchHighlight> highlights;
};

[[nodiscard]] inline bool query_hashes_contains(std::span<const std::uint32_t> qhashes, std::uint32_t h) noexcept {
    for (std::uint32_t q : qhashes) {
        if (q == h) return true;
    }
    return false;
}

[[nodiscard]] SnippetResult extract_snippet_and_highlights(
    const PublishedArticleRecord& a,
    std::string_view plain_body,
    std::span<const std::uint32_t> query_hashes) {
    constexpr std::size_t window_bytes = 320;
    const auto window_start = [](std::size_t first) { return first > 80 ? first - 80 : 0; };
    auto try_field = [&](std::string_view src, wire::PublicSearchSnippetField fkind) -> std::optional<SnippetResult> {
        if (src.empty()) return std::nullopt;

        std::array<std::pair<std::size_t, std::size_t>, 64> stack_matched{};
        std::size_t match_n = 0;
        std::vector<std::pair<std::size_t, std::size_t>> overflow_matched;
        const bool ascii_src = is_pure_ascii_swar(src);

        auto record_match = [&](std::size_t bs, std::size_t be) {
            if (match_n < stack_matched.size() && overflow_matched.empty()) [[likely]] {
                stack_matched[match_n++] = {bs, be};
            } else {
                if (overflow_matched.empty()) {
                    overflow_matched.assign(stack_matched.begin(), stack_matched.end());
                }
                overflow_matched.emplace_back(bs, be);
            }
        };

        if (ascii_src) [[likely]] {
            // ASCII words arrive in byte order, so the first match fixes the snippet window.
            char word_buf[128];
            const auto* p = reinterpret_cast<const std::uint8_t*>(src.data());
            const std::size_t n = src.size();
            std::size_t i = 0;
            std::size_t scan_end = n;
            while (i < scan_end) {
                if (AsciiWordFoldLut[p[i]] == 0) { ++i; continue; }
                std::size_t start = i;
                std::size_t wlen = 0;
                while (i < n && wlen < 128) {
                    std::uint8_t lc = AsciiWordFoldLut[p[i]];
                    if (lc == 0) break;
                    word_buf[wlen++] = static_cast<char>(lc);
                    ++i;
                }
                if (wlen > 0 && query_hashes_contains(query_hashes, hash_term(std::string_view(word_buf, wlen)))) {
                    if (match_n == 0) scan_end = std::min(n, window_start(start) + window_bytes);
                    record_match(start, i);
                }
            }
        } else {
            int dummy_pos = 0;
            auto toks = tokenize_text(src, false, dummy_pos);
            for (const auto& tk : toks) {
                if (query_hashes_contains(query_hashes, tk.hash32) && tk.byte_end > tk.byte_start) {
                    record_match(tk.byte_start, tk.byte_end);
                }
            }
        }

        std::span<std::pair<std::size_t, std::size_t>> matched = overflow_matched.empty()
            ? std::span<std::pair<std::size_t, std::size_t>>(stack_matched.data(), match_n)
            : std::span<std::pair<std::size_t, std::size_t>>(overflow_matched);
        if (matched.empty()) return std::nullopt;
        if (!ascii_src && matched.size() > 1) {
            std::sort(matched.begin(), matched.end());
        }

        std::size_t win_start = window_start(matched[0].first);
        if (!ascii_src) {
            while (win_start > 0 && (static_cast<std::uint8_t>(src[win_start]) & 0xC0u) == 0x80u) --win_start;
        }
        std::size_t win_end = std::min(src.size(), win_start + window_bytes);
        if (!ascii_src) {
            while (win_end > win_start && win_end < src.size() && (static_cast<std::uint8_t>(src[win_end]) & 0xC0u) == 0x80u) --win_end;
        }

        std::string_view slice = src.substr(win_start, win_end - win_start);
        std::string clean(slice);
        for (char& ch : clean) {
            if (ch == '\r' || ch == '\n' || ch == '\t' || ch == '\0') ch = ' ';
        }

        std::array<std::pair<std::size_t, std::size_t>, 64> merged{};
        std::size_t merged_n = 0;
        for (auto [ms, me] : matched) {
            if (ms < win_start || me > win_end) continue;
            std::size_t rs = ms - win_start;
            std::size_t re = me - win_start;
            if (merged_n == 0 || rs > merged[merged_n - 1].second) {
                if (merged_n < merged.size()) merged[merged_n++] = {rs, re};
            } else {
                merged[merged_n - 1].second = std::max(merged[merged_n - 1].second, re);
            }
        }
        if (merged_n == 0) return std::nullopt;

        SnippetResult res;
        res.field = fkind;
        res.snippet = std::move(clean);
        res.highlights.reserve(std::min<std::size_t>(merged_n, wire::limits::PublicSearchMaxHighlights));

        if (ascii_src) [[likely]] {
            // For pure ASCII, UTF-16 code-unit offset == byte offset! Zero mapping table needed!
            for (std::size_t mi = 0; mi < merged_n && res.highlights.size() < wire::limits::PublicSearchMaxHighlights; ++mi) {
                auto [rs, re] = merged[mi];
                if (re > rs && re <= res.snippet.size()) {
                    res.highlights.push_back(wire::PublicSearchHighlight{
                        static_cast<std::int32_t>(rs), static_cast<std::int32_t>(re)
                    });
                }
            }
        } else {
            // Stack-allocated byte -> UTF-16 table (win_end - win_start <= 320 always!)
            std::array<std::int32_t, 336> byte_to_u16{};
            byte_to_u16.fill(-1);
            std::size_t bi = 0;
            std::int32_t u16 = 0;
            while (bi < res.snippet.size()) {
                byte_to_u16[bi] = u16;
                auto b = static_cast<std::uint8_t>(res.snippet[bi]);
                if (b < 0x80) { bi += 1; u16 += 1; }
                else if ((b & 0xE0) == 0xC0) { bi += 2; u16 += 1; }
                else if ((b & 0xF0) == 0xE0) { bi += 3; u16 += 1; }
                else { bi += 4; u16 += 2; }
            }
            byte_to_u16[res.snippet.size()] = u16;
            for (std::size_t mi = 0; mi < merged_n && res.highlights.size() < wire::limits::PublicSearchMaxHighlights; ++mi) {
                auto [rs, re] = merged[mi];
                if (rs < byte_to_u16.size() && re < byte_to_u16.size()) {
                    std::int32_t us = byte_to_u16[rs];
                    std::int32_t ue = byte_to_u16[re];
                    if (us >= 0 && ue > us) {
                        res.highlights.push_back(wire::PublicSearchHighlight{us, ue});
                    }
                }
            }
        }
        if (res.highlights.empty()) return std::nullopt;
        return res;
    };

    if (auto r = try_field(a.summary, wire::PublicSearchSnippetField::Summary)) return *r;
    if (auto r = try_field(plain_body, wire::PublicSearchSnippetField::Body)) return *r;
    if (auto r = try_field(a.title, wire::PublicSearchSnippetField::Title)) return *r;
    return SnippetResult{};
}

// =============================================================================
// 16-Shard Bounded LRU + SingleFlight Public Search Result Cache (512 entries / 8 MiB)
// with zero-allocation transparent string_view lookup across index & pending maps.
// =============================================================================
struct BoundedSearchFrameCache {
    static constexpr std::size_t NumShards = 16;
    static constexpr std::size_t MaxEntries = 512;
    static constexpr std::size_t MaxBytes = 8 * 1024 * 1024;
    static constexpr std::size_t MaxEntriesPerShard = MaxEntries / NumShards;
    static constexpr std::size_t MaxBytesPerShard = MaxBytes / NumShards;

    struct LruNode {
        std::string key;
        std::shared_ptr<const std::vector<std::uint8_t>> value;
    };

    struct InFlight {
        std::mutex mu;
        std::condition_variable cv;
        bool done = false;
        std::shared_ptr<const std::vector<std::uint8_t>> value;
        std::exception_ptr err;
    };

    struct alignas(64) Shard {
        std::mutex mu;
        std::list<LruNode> lru;
        std::unordered_map<std::string_view, std::list<LruNode>::iterator> index;
        std::unordered_map<std::string, std::shared_ptr<InFlight>, TransparentStringHash, std::equal_to<>> pending;
        std::size_t total_bytes = 0;
    };

    std::array<Shard, NumShards> shards_{};

    std::shared_ptr<const std::vector<std::uint8_t>> get_or_compute(
        std::string_view key,
        const std::function<std::vector<std::uint8_t>()>& compute_fn) {
        Shard& sh = shards_[std::hash<std::string_view>{}(key) & (NumShards - 1)];
        std::shared_ptr<InFlight> flight;
        bool is_leader = false;
        {
            std::lock_guard lk(sh.mu);
            if (auto it = sh.index.find(key); it != sh.index.end()) {
                sh.lru.splice(sh.lru.begin(), sh.lru, it->second);
                return it->second->value;
            }
            if (auto pit = sh.pending.find(key); pit != sh.pending.end()) {
                flight = pit->second;
            } else {
                flight = std::make_shared<InFlight>();
                sh.pending.emplace(std::string(key), flight);
                is_leader = true;
            }
        }

        if (!is_leader) {
            std::unique_lock flk(flight->mu);
            flight->cv.wait(flk, [&]() { return flight->done; });
            if (flight->err) std::rethrow_exception(flight->err);
            return flight->value;
        }

        std::shared_ptr<const std::vector<std::uint8_t>> produced;
        std::exception_ptr captured;
        try {
            produced = std::make_shared<std::vector<std::uint8_t>>(compute_fn());
        } catch (...) {
            captured = std::current_exception();
        }

        {
            std::lock_guard lk(sh.mu);
            if (auto pit = sh.pending.find(key); pit != sh.pending.end()) {
                sh.pending.erase(pit);
            }
            if (produced && produced->size() <= MaxBytesPerShard) {
                if (auto it = sh.index.find(key); it == sh.index.end()) {
                    while ((sh.lru.size() >= MaxEntriesPerShard || sh.total_bytes + produced->size() > MaxBytesPerShard) && !sh.lru.empty()) {
                        auto& victim = sh.lru.back();
                        sh.total_bytes -= victim.value->size();
                        sh.index.erase(victim.key);
                        sh.lru.pop_back();
                    }
                    sh.total_bytes += produced->size();
                    sh.lru.push_front(LruNode{std::string(key), produced});
                    sh.index.emplace(std::string_view(sh.lru.front().key), sh.lru.begin());
                }
            }
        }

        {
            std::lock_guard flk(flight->mu);
            flight->value = produced;
            flight->err = captured;
            flight->done = true;
        }
        flight->cv.notify_all();
        if (captured) std::rethrow_exception(captured);
        return produced;
    }
};

struct PageCacheKey {
    std::vector<std::pair<std::int32_t, std::array<std::uint8_t, 32>>> docs;
    bool operator==(const PageCacheKey&) const noexcept = default;
};

struct SharedPageRecord {
    PageCacheKey key;
    std::shared_ptr<const std::vector<std::uint8_t>> ram_bytes; // empty when spooled to disk
    std::shared_ptr<const std::vector<std::uint8_t>> gzip_bytes; // precompressed level-1 gzip for zero-CPU reactor send
    std::uint64_t spool_offset = 0;
    std::size_t byte_length = 0;
    std::array<std::uint8_t, 32> sha256{};
    std::string sha256_hex;
    std::string quoted_etag;
};

} // namespace

// =============================================================================
// FSPT v4 Binary Delta Patch (common prefix + common suffix compact diff)
// =============================================================================
std::optional<std::vector<std::uint8_t>> create_fspk_delta_patch(
    std::span<const std::uint8_t> previous_bytes,
    std::span<const std::uint8_t> target_bytes,
    std::size_t max_patch_bytes) {
    if (previous_bytes.empty() || target_bytes.empty()) return std::nullopt;
    const std::size_t min_len = std::min(previous_bytes.size(), target_bytes.size());
    std::size_t prefix = 0;
    while (prefix + 8 <= min_len &&
           read_u64_le(previous_bytes.data() + prefix) == read_u64_le(target_bytes.data() + prefix)) {
        prefix += 8;
    }
    while (prefix < min_len && previous_bytes[prefix] == target_bytes[prefix]) ++prefix;

    std::size_t suffix = 0;
    const std::size_t max_suffix = min_len - prefix;
    while (suffix < max_suffix &&
           previous_bytes[previous_bytes.size() - 1 - suffix] == target_bytes[target_bytes.size() - 1 - suffix]) {
        ++suffix;
    }

    const std::size_t mid_len = target_bytes.size() - prefix - suffix;
    const std::size_t patch_len = 24 + mid_len;
    const std::size_t budget = std::min<std::size_t>(max_patch_bytes, target_bytes.size() / 2);
    if (patch_len > budget) return std::nullopt;

    std::vector<std::uint8_t> patch(patch_len);
    patch[0] = 'F'; patch[1] = 'S'; patch[2] = 'P'; patch[3] = 'T';
    write_u32_le(patch.data() + 4, wire::layouts::SearchArtifactVersion);
    write_u32_le(patch.data() + 8, static_cast<std::uint32_t>(target_bytes.size()));
    write_u32_le(patch.data() + 12, static_cast<std::uint32_t>(prefix));
    write_u32_le(patch.data() + 16, static_cast<std::uint32_t>(suffix));
    write_u32_le(patch.data() + 20, static_cast<std::uint32_t>(mid_len));
    if (mid_len > 0) {
        std::memcpy(patch.data() + 24, target_bytes.data() + prefix, mid_len);
    }
    return patch;
}

std::optional<std::vector<std::uint8_t>> apply_fspk_delta_patch(
    std::span<const std::uint8_t> previous_bytes,
    std::span<const std::uint8_t> patch_bytes,
    std::size_t max_output_bytes) {
    if (patch_bytes.size() < 24) return std::nullopt;
    if (patch_bytes[0] != 'F' || patch_bytes[1] != 'S' || patch_bytes[2] != 'P' || patch_bytes[3] != 'T') {
        return std::nullopt;
    }
    if (read_u32_le(patch_bytes.data() + 4) != wire::layouts::SearchArtifactVersion) return std::nullopt;
    std::uint32_t target_len = read_u32_le(patch_bytes.data() + 8);
    std::uint32_t prefix = read_u32_le(patch_bytes.data() + 12);
    std::uint32_t suffix = read_u32_le(patch_bytes.data() + 16);
    std::uint32_t mid_len = read_u32_le(patch_bytes.data() + 20);
    if (target_len > max_output_bytes || patch_bytes.size() != 24 + static_cast<std::size_t>(mid_len)) {
        return std::nullopt;
    }
    if (static_cast<std::size_t>(prefix) + static_cast<std::size_t>(suffix) > previous_bytes.size() ||
        static_cast<std::size_t>(prefix) + static_cast<std::size_t>(mid_len) + static_cast<std::size_t>(suffix) != target_len) {
        return std::nullopt;
    }
    std::vector<std::uint8_t> out(target_len);
    if (prefix > 0) std::memcpy(out.data(), previous_bytes.data(), prefix);
    if (mid_len > 0) std::memcpy(out.data() + prefix, patch_bytes.data() + 24, mid_len);
    if (suffix > 0) {
        std::memcpy(out.data() + prefix + mid_len, previous_bytes.data() + (previous_bytes.size() - suffix), suffix);
    }
    return out;
}

struct PublicSearchEngine::Impl {
    std::int64_t generation = 1;
    float avgdl = 1.0f;
    std::size_t live_doc_count = 0;

    // LSM Segmented Inverted Index + O(1) Flat Open-Addressed Lookups
    std::vector<LiveSegmentRef> segments;
    FlatU32Map<std::pair<std::uint32_t, std::uint32_t>> doc_loc_by_id; // uint32_t(article_id) -> (seg_idx, local_doc)
    FlatU32Map<std::uint32_t> global_df; // term_hash -> live global df across all segments

    // Local FSPK v4 Corpus (shared zero-copy buffers) + FSPT v4 Delta Patch from previous generation
    // Unfinalized SHA-256 states for the ordered concatenation through each
    // local page. These belong to this immutable generation.
    std::vector<crypto::Sha256> local_prefix_sha;
    std::vector<SharedPageRecord> local_pages;
    std::string local_etag;
    std::string prev_local_etag;
    std::vector<std::uint8_t> local_delta_patch;
    struct V2PagePatchEntry {
        std::int64_t base_generation = 0;
        std::string base_etag;
        std::string target_digest_hex;
        std::vector<std::uint8_t> patch_bytes;
    };
    std::vector<std::optional<V2PagePatchEntry>> v2_page_patches;

    // Wide FSPK v4 Corpus (either shared RAM buffers OR unlinked 0600 disk-spool file when > 32 MiB!)
    std::vector<SharedPageRecord> wide_pages;
    std::shared_ptr<const sys::FileFd> wide_spool_fd;
    std::vector<std::uint8_t> wide_manifest_aeds;
    std::vector<std::uint8_t> wide_manifest_gzip;
    std::string wide_manifest_digest_hex;

    // Bounded LRU + SingleFlight encoded search result cache
    mutable BoundedSearchFrameCache frame_cache;

    SearchBuildStats stats{};

    [[nodiscard]] const AnalyzedDoc* find_doc(std::int32_t article_id) const noexcept {
        const auto* loc = doc_loc_by_id.find(static_cast<std::uint32_t>(article_id));
        if (!loc) return nullptr;
        const auto [si, li] = *loc;
        if (si >= segments.size() || li >= segments[si].seg->docs.size()) return nullptr;
        return segments[si].seg->docs[li].get();
    }
};

PublicSearchEngine::PublicSearchEngine() : impl_(std::make_unique<Impl>()) {}
PublicSearchEngine::~PublicSearchEngine() = default;
PublicSearchEngine::PublicSearchEngine(PublicSearchEngine&&) noexcept = default;
PublicSearchEngine& PublicSearchEngine::operator=(PublicSearchEngine&&) noexcept = default;

void PublicSearchEngine::build(
    std::int64_t generation,
    std::span<const PublishedArticleRecord> articles,
    bool build_local_corpus,
    bool build_wide_corpus) {
    build_incremental(generation, articles, nullptr, build_local_corpus, build_wide_corpus, 32 * 1024 * 1024);
}

void PublicSearchEngine::build_incremental(
    std::int64_t generation,
    std::span<const PublishedArticleRecord> articles,
    const PublicSearchEngine* previous,
    bool build_local_corpus,
    bool build_wide_corpus,
    std::size_t wide_ram_cap_bytes,
    std::size_t analysis_workers) {
    auto next = std::make_unique<Impl>();
    next->generation = generation;
    const bool need_corpus = build_local_corpus || build_wide_corpus;

    const Impl* prev_impl = (previous && previous->impl_) ? previous->impl_.get() : nullptr;

    // 1. Classify in input order; only new or changed documents need tokenization.
    std::vector<std::shared_ptr<const AnalyzedDoc>> all_live_docs(articles.size());
    std::vector<std::size_t> pending;
    std::vector<LiveSegmentRef> carried;
    std::size_t previous_live_slots = 0;
    if (prev_impl) {
        carried.reserve(prev_impl->segments.size() + 1);
        for (const auto& segment : prev_impl->segments) {
            carried.push_back({segment.seg, std::vector<std::uint64_t>(segment.alive_bits.size()), 0});
            previous_live_slots += segment.live_count;
        }
    }

    // A lookup names one slot. With duplicate IDs, preserve every live slot
    // whose ID was reused, including slots the lookup does not name.
    const bool duplicate_previous_ids = prev_impl && previous_live_slots != prev_impl->doc_loc_by_id.size();
    std::unordered_set<std::int32_t> reused_ids;
    if (duplicate_previous_ids) reused_ids.reserve(articles.size());
    std::size_t reused_cnt = 0;

    for (std::size_t i = 0; i < articles.size(); ++i) {
        const auto& a = articles[i];
        if (prev_impl) {
            if (const auto* loc = prev_impl->doc_loc_by_id.find(static_cast<std::uint32_t>(a.id))) {
                const auto [psi, pli] = *loc;
                const auto& prev_doc = prev_impl->segments[psi].seg->docs[pli];
                if ((!need_corpus || !prev_doc->corpus_terms.empty() || a.title.empty()) &&
                    same_search_doc(a, prev_doc->article)) {
                    all_live_docs[i] = prev_doc;
                    if (duplicate_previous_ids) reused_ids.insert(a.id);
                    else carried[psi].mark_alive(pli);
                    ++reused_cnt;
                    continue;
                }
            }
        }
        pending.push_back(i);
    }

    // The analyzer tables are immutable. Initialize on the caller so workers
    // don't all contend on the first static lookup during a cold start.
    if (pending.size() >= 32 && analysis_workers != 1) (void)AnalyzerTables::instance();
    sys::run_bounded_cpu_batch(pending.size(), analysis_workers, [&](std::size_t i) {
        const auto slot = pending[i];
        const auto& article = articles[slot];
        all_live_docs[slot] = analyze_article_once(article, compute_search_doc_fingerprint(article), need_corpus);
    });

    // Keep input order for the floating-point reduction, LSM and corpus assembly.
    double total_len = 0.0;
    for (const auto& doc : all_live_docs) total_len += doc->doc_len;
    const auto analyzed_cnt = pending.size();

    next->live_doc_count = all_live_docs.size();
    next->avgdl = all_live_docs.empty() ? 1.0f : static_cast<float>(total_len / static_cast<double>(all_live_docs.size()));

    // 2. LSM Segmented Index Update: keep immutable segments with 64-bit tombstone bitsets; compact when needed
    bool used_incremental_delta = false;
    if (reused_cnt > 0) {
        if (duplicate_previous_ids) {
            for (std::size_t si = 0; si < carried.size(); ++si) {
                const auto& previous_segment = prev_impl->segments[si];
                auto& ref = carried[si];
                for (std::uint32_t li = 0; li < static_cast<std::uint32_t>(ref.seg->docs.size()); ++li) {
                    if (previous_segment.is_alive(li) && reused_ids.contains(ref.seg->docs[li]->article.id)) {
                        ref.mark_alive(li);
                    }
                }
            }
        }

        // Evaluate compaction criteria before compacting empty carried segments so we can bit-diff alive_bits directly
        std::size_t live_carried_segs = 0;
        std::size_t total_slots = pending.size();
        std::size_t dead_slots = 0;
        float first_live_avgdl = next->avgdl;
        bool found_first_live = false;
        for (const auto& ref : carried) {
            if (ref.live_count == 0) continue;
            if (!found_first_live) {
                first_live_avgdl = ref.seg->built_avgdl;
                found_first_live = true;
            }
            ++live_carried_segs;
            total_slots += ref.seg->docs.size();
            dead_slots += ref.seg->docs.size() - ref.live_count;
        }
        const std::size_t final_seg_count = live_carried_segs + (pending.empty() ? 0uz : 1uz);
        const float drift = std::abs(first_live_avgdl - next->avgdl) / std::max(1.0f, next->avgdl);

        if (final_seg_count <= 6 && dead_slots * 4 <= total_slots && drift <= 0.20f) {
            used_incremental_delta = true;
            const bool erased_any_carried = (live_carried_segs != carried.size());
            const bool can_delta_doc_loc = !erased_any_carried && !duplicate_previous_ids;

            // O(words + changed_docs) incremental global_df (and doc_loc_by_id) via 64-bit tombstone bitset diff!
            next->global_df = prev_impl->global_df;
            if (can_delta_doc_loc) {
                next->doc_loc_by_id = prev_impl->doc_loc_by_id;
            }
            for (std::size_t si = 0; si < prev_impl->segments.size(); ++si) {
                const auto& prev_seg = prev_impl->segments[si];
                const auto& cur_bits = carried[si].alive_bits;
                const auto& sdocs = prev_seg.seg->docs;
                const std::size_t nwords = prev_seg.alive_bits.size();
                for (std::size_t w = 0; w < nwords; ++w) {
                    std::uint64_t died = prev_seg.alive_bits[w] & ~cur_bits[w];
                    while (died != 0ULL) {
                        const std::uint32_t bit = static_cast<std::uint32_t>(std::countr_zero(died));
                        died &= (died - 1ULL);
                        const std::uint32_t li = static_cast<std::uint32_t>((w << 6) | bit);
                        if (li >= sdocs.size()) continue;
                        const auto& dead_doc = *sdocs[li];
                        if (can_delta_doc_loc) {
                            next->doc_loc_by_id.erase(static_cast<std::uint32_t>(dead_doc.article.id));
                        }
                        for (const auto& [term_h, _] : dead_doc.term_weights) {
                            if (auto* dfp = next->global_df.find_mut(term_h); dfp && *dfp > 0) {
                                if (--(*dfp) == 0) next->global_df.erase(term_h);
                            }
                        }
                    }
                }
            }

            std::erase_if(carried, [](const LiveSegmentRef& ref) { return ref.live_count == 0; });

            if (!pending.empty()) {
                std::vector<std::shared_ptr<const AnalyzedDoc>> new_delta_docs;
                new_delta_docs.reserve(pending.size());
                for (const auto slot : pending) new_delta_docs.push_back(all_live_docs[slot]);
                const std::uint32_t delta_si = static_cast<std::uint32_t>(carried.size());
                for (std::uint32_t li = 0; li < static_cast<std::uint32_t>(new_delta_docs.size()); ++li) {
                    const auto& new_doc = *new_delta_docs[li];
                    if (can_delta_doc_loc) {
                        next->doc_loc_by_id.insert_or_assign(static_cast<std::uint32_t>(new_doc.article.id), {delta_si, li});
                    }
                    for (const auto& [term_h, _] : new_doc.term_weights) {
                        ++next->global_df.emplace_or_get(term_h, 0u);
                    }
                }
                carried.push_back(build_live_segment(std::move(new_delta_docs), next->avgdl));
            }
            next->segments = std::move(carried);

            if (!can_delta_doc_loc) {
                next->doc_loc_by_id.reserve(next->live_doc_count);
                for (std::uint32_t si = 0; si < static_cast<std::uint32_t>(next->segments.size()); ++si) {
                    const auto& sref = next->segments[si];
                    for (std::uint32_t li = 0; li < static_cast<std::uint32_t>(sref.seg->docs.size()); ++li) {
                        if (!sref.is_alive(li)) continue;
                        next->doc_loc_by_id.insert_or_assign(static_cast<std::uint32_t>(sref.seg->docs[li]->article.id), {si, li});
                    }
                }
            }
        }
    }

    if (!used_incremental_delta) {
        if (!all_live_docs.empty()) {
            // Fresh or compacted single clean segment
            next->segments.push_back(build_live_segment(all_live_docs, next->avgdl));
        }

        // Build O(1) article_id -> (seg_idx, local_doc) & live global term df table
        next->doc_loc_by_id.reserve(next->live_doc_count);
        for (std::uint32_t si = 0; si < static_cast<std::uint32_t>(next->segments.size()); ++si) {
            const auto& sref = next->segments[si];
            for (std::uint32_t li = 0; li < static_cast<std::uint32_t>(sref.seg->docs.size()); ++li) {
                if (!sref.is_alive(li)) continue;
                next->doc_loc_by_id.insert_or_assign(static_cast<std::uint32_t>(sref.seg->docs[li]->article.id), {si, li});
            }
            // Accumulate live df per term across segments
            const bool all_alive = (sref.live_count == sref.seg->docs.size());
            next->global_df.reserve(sref.seg->postings.size());
            sref.seg->postings.for_each([&](std::uint32_t term_h, const TermPostingsBlock& tp) {
                if (all_alive) {
                    next->global_df.emplace_or_get(term_h, 0u) += tp.posting_count;
                } else {
                    std::uint32_t live_in_seg = 0;
                    for (const auto& sp : sref.seg->term_postings(tp)) {
                        if (sref.is_alive(sp.local_doc)) ++live_in_seg;
                    }
                    if (live_in_seg > 0) next->global_df.emplace_or_get(term_h, 0u) += live_in_seg;
                }
            });
        }
    }

    // 3. FSPK v4 Local & Wide Corpus Builder (Zero-copy shared pages + Cross-Gen Reuse + 32 MiB Disk Spool + FSPT Delta)
    std::size_t reused_pages = 0;
    if (need_corpus) {
        std::vector<const AnalyzedDoc*> asc;
        asc.reserve(all_live_docs.size());
        for (const auto& sp : all_live_docs) asc.push_back(sp.get());
        std::sort(asc.begin(), asc.end(), [](const AnalyzedDoc* x, const AnalyzedDoc* y) {
            return x->article.id < y->article.id;
        });

        // Index previous RAM pages by first doc ID for O(1) cross-generation reuse check
        std::unordered_map<std::int32_t, const SharedPageRecord*> prev_pages_by_first_id;
        if (prev_impl) {
            const auto& prev_src = !prev_impl->local_pages.empty() ? prev_impl->local_pages : prev_impl->wide_pages;
            for (const auto& pp : prev_src) {
                if (pp.ram_bytes && !pp.key.docs.empty()) {
                    prev_pages_by_first_id.emplace(pp.key.docs.front().first, &pp);
                }
            }
        }

        std::vector<SharedPageRecord> built_pages;
        struct PageMeta {
            std::int32_t number;
            std::int32_t doc_count;
            std::int32_t first_id;
            std::int32_t last_id;
            std::int64_t offset;
            std::int32_t length;
            std::array<std::uint8_t, 32> sha;
        };
        std::vector<PageMeta> page_metas;
        std::int64_t running_offset = 0;

        using DocSlice = std::span<const AnalyzedDoc* const>;
        std::vector<DocSlice> slices;
        if (asc.empty()) {
            slices.emplace_back();
        } else {
            std::size_t start = 0;
            std::size_t projected = 0;
            for (std::size_t i = 0; i < asc.size(); ++i) {
                const std::size_t count_in_page = i - start;
                if (count_in_page > 0 &&
                    (count_in_page >= wire::limits::SearchIndexPageSize ||
                     projected + asc[i]->corpus_estimated_bytes > wire::limits::SearchCorpusPageBytes - 512)) {
                    slices.emplace_back(asc.data() + start, count_in_page);
                    start = i;
                    projected = 0;
                }
                projected += asc[i]->corpus_estimated_bytes;
            }
            slices.emplace_back(asc.data() + start, asc.size() - start);
        }

        built_pages.resize(slices.size());
        const bool may_build_local = build_local_corpus &&
            slices.size() <= wire::limits::SearchCorpusMaxPages;
        const bool previous_had_local = prev_impl && !prev_impl->local_pages.empty();
        auto gzip_eligible = [](std::size_t size) noexcept {
            return size >= 1024 && size <= 4 * 1024 * 1024;
        };
        std::vector<std::size_t> pages_to_prepare;
        for (std::size_t i = 0; i < slices.size(); ++i) {
            auto& rec = built_pages[i];
            rec.key.docs.reserve(slices[i].size());
            for (const auto* d : slices[i]) rec.key.docs.emplace_back(d->article.id, d->fingerprint);

            if (!rec.key.docs.empty()) {
                if (auto pit = prev_pages_by_first_id.find(rec.key.docs.front().first);
                    pit != prev_pages_by_first_id.end() && pit->second->key == rec.key) {
                    rec.ram_bytes = pit->second->ram_bytes;
                    if (may_build_local) rec.gzip_bytes = pit->second->gzip_bytes;
                    rec.byte_length = pit->second->byte_length;
                    rec.sha256 = pit->second->sha256;
                    rec.sha256_hex = pit->second->sha256_hex;
                    rec.quoted_etag = pit->second->quoted_etag;
                    ++reused_pages;
                    // Resident wide pages may never have needed compression.
                    if (may_build_local && !previous_had_local && !rec.gzip_bytes && gzip_eligible(rec.byte_length)) {
                        pages_to_prepare.push_back(i);
                    }
                    continue;
                }
            }
            pages_to_prepare.push_back(i);
        }

        // Only reuse disk pages when neither corpus needs resident bytes.
        if (build_wide_corpus && prev_impl && prev_impl->wide_spool_fd &&
            !built_pages.empty() && prev_impl->wide_pages.size() == built_pages.size()) {
            const auto& last = prev_impl->wide_pages.back();
            const auto size = last.spool_offset + last.byte_length;
            const bool local_would_fit = may_build_local &&
                size <= wire::limits::SearchCorpusTotalBytes;
            if (!local_would_fit && size > wide_ram_cap_bytes &&
                std::ranges::equal(built_pages, prev_impl->wide_pages, {}, &SharedPageRecord::key,
                                   &SharedPageRecord::key)) {
                built_pages = prev_impl->wide_pages;
                reused_pages = built_pages.size();
                pages_to_prepare.clear();
            }
        }

        // Wide shard responses do not use precompressed pages. Only a local corpus
        // needs page gzip; offsets and digests keep the same order either way.
        sys::run_bounded_cpu_batch(pages_to_prepare.size(), analysis_workers, [&](std::size_t job) {
            const auto i = pages_to_prepare[job];
            auto& rec = built_pages[i];
            if (!rec.ram_bytes) {
                auto raw = std::make_shared<std::vector<std::uint8_t>>(encode_fspk_v4_shard(slices[i]));
                rec.byte_length = raw->size();
                rec.sha256 = crypto::Sha256::hash(*raw);
                rec.sha256_hex = to_lower_hex(rec.sha256);
                rec.quoted_etag = std::format("\"{}\"", rec.sha256_hex);
                rec.ram_bytes = std::move(raw);
            }
            if (may_build_local && gzip_eligible(rec.byte_length)) {
                auto gz = zip::gzip_compress(*rec.ram_bytes, 1);
                if (gz.size() + 64 < rec.byte_length) {
                    rec.gzip_bytes = std::make_shared<std::vector<std::uint8_t>>(std::move(gz));
                }
            }
        });

        page_metas.reserve(built_pages.size());
        for (std::size_t i = 0; i < built_pages.size(); ++i) {
            const auto slice = slices[i];
            auto& rec = built_pages[i];
            page_metas.push_back(PageMeta{
                static_cast<std::int32_t>(i + 1),
                static_cast<std::int32_t>(slice.size()),
                slice.empty() ? 0 : slice.front()->article.id,
                slice.empty() ? 0 : slice.back()->article.id,
                running_offset,
                static_cast<std::int32_t>(rec.byte_length),
                rec.sha256,
            });
            rec.spool_offset = static_cast<std::uint64_t>(running_offset);
            running_offset += static_cast<std::int64_t>(rec.byte_length);
        }

        // Local FSPK corpus (shares std::shared_ptr buffers with wide — ZERO deep copy!)
        if (may_build_local &&
            static_cast<std::uint64_t>(running_offset) <= wire::limits::SearchCorpusTotalBytes) {
            auto& prefix = next->local_prefix_sha;
            prefix.reserve(built_pages.size());
            std::size_t reused_prefix = 0;
            if (prev_impl) {
                const std::size_t common = std::min(built_pages.size(), prev_impl->local_prefix_sha.size());
                while (reused_prefix < common && built_pages[reused_prefix].ram_bytes &&
                       built_pages[reused_prefix].ram_bytes == prev_impl->local_pages[reused_prefix].ram_bytes) {
                    ++reused_prefix;
                }
                prefix.insert(prefix.end(), prev_impl->local_prefix_sha.begin(),
                              prev_impl->local_prefix_sha.begin() + reused_prefix);
            }

            if (prev_impl && reused_prefix == built_pages.size() && reused_prefix == prev_impl->local_pages.size()) {
                next->local_etag = prev_impl->local_etag;
            } else {
                crypto::Sha256 all_sha;
                if (!prefix.empty()) all_sha = prefix.back();
                for (std::size_t p = reused_prefix; p < built_pages.size(); ++p) {
                    const auto& bytes = built_pages[p].ram_bytes;
                    if (bytes) all_sha.update(*bytes);
                    prefix.push_back(all_sha);
                }
                next->local_etag = std::format("\"{}\"", to_lower_hex(all_sha.finalize()));
            }
            next->local_pages = built_pages; // copies only shared_ptr handles!

            // Compute FSPT v4 binary delta patch against previous generation's local page 0 (V3 header)
            if (prev_impl && !prev_impl->local_pages.empty() && !next->local_pages.empty() &&
                prev_impl->local_pages[0].ram_bytes && next->local_pages[0].ram_bytes &&
                prev_impl->local_etag != next->local_etag) {
                if (auto patch = create_fspk_delta_patch(*prev_impl->local_pages[0].ram_bytes,
                                                         *next->local_pages[0].ram_bytes)) {
                    next->prev_local_etag = prev_impl->local_etag;
                    next->local_delta_patch = std::move(*patch);
                    next->stats.has_local_delta_patch = true;
                }
            }
            // Compute V2 SearchCorpusPatch (108B FSPT v4 header) for continuation pages (page >= 2)
            next->v2_page_patches.resize(next->local_pages.size());
            if (prev_impl && prev_impl->generation != next->generation) {
                const std::size_t shared_pages = std::min(prev_impl->local_pages.size(), next->local_pages.size());
                for (std::size_t pi = 1; pi < shared_pages; ++pi) {
                    const auto& prev_pg = prev_impl->local_pages[pi];
                    const auto& cur_pg = next->local_pages[pi];
                    if (!prev_pg.ram_bytes || !cur_pg.ram_bytes || prev_pg.sha256 == cur_pg.sha256) continue;
                    const auto& basis = *prev_pg.ram_bytes;
                    const auto& target = *cur_pg.ram_bytes;
                    if (basis.empty() || target.empty() ||
                        basis.size() > wire::limits::SearchCorpusPatchPageBytes ||
                        target.size() > wire::limits::SearchCorpusPatchPageBytes) continue;
                    const std::size_t common = std::min(basis.size(), target.size());
                    std::size_t prefix = 0;
                    while (prefix < common && basis[prefix] == target[prefix]) ++prefix;
                    std::size_t suffix = 0;
                    while (suffix < common - prefix &&
                           basis[basis.size() - 1 - suffix] == target[target.size() - 1 - suffix]) ++suffix;
                    const std::size_t lit_len = target.size() - prefix - suffix;
                    const std::size_t patch_len = wire::layouts::SearchCorpusPatchHeaderSize + lit_len;
                    const std::size_t budget = std::min<std::size_t>(wire::limits::SearchCorpusPatchBytes, target.size() / 2);
                    if (patch_len > budget) continue;
                    std::vector<std::uint8_t> patch(patch_len);
                    write_u32_le(patch.data() + 0, wire::layouts::SearchCorpusPatchMagic);
                    write_u32_le(patch.data() + 4, wire::layouts::SearchCorpusPatchVersion);
                    write_i64_le(patch.data() + 8, prev_impl->generation);
                    write_i64_le(patch.data() + 16, next->generation);
                    write_i32_le(patch.data() + 24, static_cast<std::int32_t>(pi + 1));
                    write_i32_le(patch.data() + 28, static_cast<std::int32_t>(basis.size()));
                    write_i32_le(patch.data() + 32, static_cast<std::int32_t>(target.size()));
                    write_i32_le(patch.data() + 36, static_cast<std::int32_t>(prefix));
                    write_i32_le(patch.data() + 40, static_cast<std::int32_t>(suffix));
                    std::memcpy(patch.data() + 44, prev_pg.sha256.data(), 32);
                    std::memcpy(patch.data() + 76, cur_pg.sha256.data(), 32);
                    if (lit_len > 0) std::memcpy(patch.data() + wire::layouts::SearchCorpusPatchHeaderSize, target.data() + prefix, lit_len);
                    next->v2_page_patches[pi] = Impl::V2PagePatchEntry{
                        prev_impl->generation,
                        prev_pg.quoted_etag,
                        cur_pg.sha256_hex,
                        std::move(patch),
                    };
                }
            }
        }

        // Wide FSPK corpus: keep shared RAM buffers under wide_ram_cap_bytes (32 MiB),
        // or spool out of RAM into an unlinked 0600 temp file (`OpenUnlinked`) when exceeding budget!
        if (build_wide_corpus && built_pages.size() <= wire::limits::SearchWideCorpusMaxPages &&
            static_cast<std::uint64_t>(running_offset) <= wire::limits::SearchWideCorpusTotalBytes) {
            using namespace wire;
            const std::size_t payload_sz =
                layouts::SearchWideManifestHeaderSize + page_metas.size() * layouts::SearchWideManifestPageRecordSize;
            std::vector<std::uint8_t> mframe(Aeds::HeaderSize + payload_sz, 0);
            std::uint8_t* payload = mframe.data() + Aeds::HeaderSize;
            std::uint8_t* entries = payload + layouts::SearchWideManifestHeaderSize;

            for (std::size_t i = 0; i < page_metas.size(); ++i) {
                const auto& pm = page_metas[i];
                std::uint8_t* ent = entries + i * layouts::SearchWideManifestPageRecordSize;
                write_i32_le(ent + 0, pm.number);
                write_i32_le(ent + 4, pm.doc_count);
                write_i32_le(ent + 8, pm.first_id);
                write_i32_le(ent + 12, pm.last_id);
                write_i64_le(ent + 16, pm.offset);
                write_i32_le(ent + 24, pm.length);
                std::memcpy(ent + 28, pm.sha.data(), 32);
            }

            std::uint8_t totals[16];
            write_i32_le(totals + 0, static_cast<std::int32_t>(asc.size()));
            write_i32_le(totals + 4, static_cast<std::int32_t>(page_metas.size()));
            write_i64_le(totals + 8, running_offset);

            crypto::Sha256 msha;
            static constexpr std::string_view kManifestPrefix = "public-search-fspk-manifest-v1\0";
            msha.update(std::span<const std::uint8_t>(
                reinterpret_cast<const std::uint8_t*>(kManifestPrefix.data()), kManifestPrefix.size()));
            msha.update(totals);
            msha.update(std::span<const std::uint8_t>(entries, page_metas.size() * layouts::SearchWideManifestPageRecordSize));
            auto mdigest = msha.finalize();

            write_i32_le(payload + 0, static_cast<std::int32_t>(layouts::SearchWideManifestVersion));
            write_i64_le(payload + 4, generation);
            std::memcpy(payload + 12, totals, 16);
            std::memcpy(payload + 28, mdigest.data(), 32);

            Aeds::seal_in_place(mframe, FrameType::PublicSearchWideManifest);
            if (mframe.size() >= 1024 && mframe.size() <= 4 * 1024 * 1024) {
                auto gz = zip::gzip_compress(mframe, 1);
                if (gz.size() + 64 < mframe.size()) next->wide_manifest_gzip = std::move(gz);
            }
            next->wide_manifest_aeds = std::move(mframe);
            next->wide_manifest_digest_hex = to_lower_hex(mdigest);

            if (static_cast<std::size_t>(running_offset) > wide_ram_cap_bytes && running_offset > 0) {
                // The digest binds the ordered page lengths, offsets and SHA-256
                // values, not the versioned manifest's generation field.
                if (prev_impl && prev_impl->wide_spool_fd &&
                    prev_impl->wide_manifest_digest_hex == next->wide_manifest_digest_hex) {
                    next->wide_spool_fd = prev_impl->wide_spool_fd;
                } else {
                    auto fd = sys::FileFd::create_unlinked_temp();
                    for (const auto& pg : built_pages) {
                        if (pg.ram_bytes && !pg.ram_bytes->empty()) {
                            fd.pwrite_all(*pg.ram_bytes, pg.spool_offset);
                        }
                    }
                    next->wide_spool_fd = std::make_shared<const sys::FileFd>(std::move(fd));
                }
                for (auto& pg : built_pages) pg.ram_bytes.reset();
                next->stats.wide_spooled_to_disk = true;
            }
            next->wide_pages = std::move(built_pages);
        }
    }

    next->stats.total_docs = next->live_doc_count;
    next->stats.reused_docs = reused_cnt;
    next->stats.analyzed_docs = analyzed_cnt;
    next->stats.segment_count = next->segments.size();
    next->stats.reused_fspk_pages = reused_pages;
    impl_ = std::move(next);
}

// =============================================================================
// Adaptive Block-Max WAND Top-K Engine with 64-Doc Skip Blocks & Lazy Snippets
// =============================================================================
SearchPageResult PublicSearchEngine::search_page(
    std::string_view query_text,
    std::optional<std::int32_t> category_id,
    std::optional<std::int32_t> tag_id,
    bool sort_latest,
    std::size_t offset,
    std::size_t page_size) const {
    SearchPageResult out{};
    if (!impl_ || impl_->live_doc_count == 0 || page_size == 0) return out;

    // Stack-only unique query hashes (ZERO heap allocs on pure-ASCII queries!)
    std::array<std::uint32_t, 32> stack_qhashes{};
    std::size_t qhash_n = 0;
    std::vector<std::uint32_t> overflow_qhashes;

    auto add_unique_hash = [&](std::uint32_t h) {
        if (overflow_qhashes.empty()) {
            for (std::size_t i = 0; i < qhash_n; ++i) {
                if (stack_qhashes[i] == h) return;
            }
            if (qhash_n < stack_qhashes.size()) {
                stack_qhashes[qhash_n++] = h;
                return;
            }
            overflow_qhashes.assign(stack_qhashes.begin(), stack_qhashes.end());
        } else {
            if (std::find(overflow_qhashes.begin(), overflow_qhashes.end(), h) != overflow_qhashes.end()) return;
        }
        overflow_qhashes.push_back(h);
    };

    if (is_pure_ascii_swar(query_text)) [[likely]] {
        const auto& tables = AnalyzerTables::instance();
        std::array<std::uint32_t, 32> all_ascii_h{};
        std::size_t all_ascii_n = 0;
        char word_buf[128];
        const auto* p = reinterpret_cast<const std::uint8_t*>(query_text.data());
        const std::size_t n = query_text.size();
        std::size_t i = 0;
        while (i < n) {
            if (AsciiWordFoldLut[p[i]] == 0) { ++i; continue; }
            std::size_t wlen = 0;
            while (i < n && wlen < 128) {
                std::uint8_t lc = AsciiWordFoldLut[p[i]];
                if (lc == 0) break;
                word_buf[wlen++] = static_cast<char>(lc);
                ++i;
            }
            if (wlen > 0) {
                std::uint32_t h = hash_term(std::string_view(word_buf, wlen));
                if (all_ascii_n < all_ascii_h.size()) all_ascii_h[all_ascii_n++] = h;
                if (!tables.is_stopword(h)) add_unique_hash(h);
            }
        }
        if (qhash_n == 0 && overflow_qhashes.empty()) {
            for (std::size_t k = 0; k < all_ascii_n; ++k) add_unique_hash(all_ascii_h[k]);
        }
    } else {
        int qpos = 0;
        auto raw_qtokens = tokenize_text(query_text, true, qpos);
        for (const auto& tk : raw_qtokens) {
            if (!tk.is_stopword) add_unique_hash(tk.hash32);
        }
        if (qhash_n == 0 && overflow_qhashes.empty()) {
            for (const auto& tk : raw_qtokens) add_unique_hash(tk.hash32);
        }
    }
    std::span<const std::uint32_t> unique_hashes = overflow_qhashes.empty()
        ? std::span<const std::uint32_t>(stack_qhashes.data(), qhash_n)
        : std::span<const std::uint32_t>(overflow_qhashes);
    if (unique_hashes.empty()) return out;

    const double N = static_cast<double>(impl_->live_doc_count);
    const std::uint32_t required_primary = static_cast<std::uint32_t>(unique_hashes.size());
    const std::size_t top_k = std::min<std::size_t>(offset + page_size + 1, 512);

    struct QueryTerm {
        std::uint32_t hash = 0;
        double idf = 0.0;
        std::uint32_t global_df = 0;
    };
    std::array<QueryTerm, 32> stack_qterms{};
    std::size_t qterm_n = 0;
    std::vector<QueryTerm> overflow_qterms;
    for (std::uint32_t h : unique_hashes) {
        const auto* dfp = impl_->global_df.find(h);
        if (!dfp || *dfp == 0) continue;
        double df = static_cast<double>(*dfp);
        double idf = std::log(1.0 + (N - df + 0.5) / (df + 0.5));
        QueryTerm qt{h, idf, *dfp};
        if (qterm_n < stack_qterms.size() && overflow_qterms.empty()) {
            stack_qterms[qterm_n++] = qt;
        } else {
            if (overflow_qterms.empty()) overflow_qterms.assign(stack_qterms.begin(), stack_qterms.end());
            overflow_qterms.push_back(qt);
        }
    }
    std::span<QueryTerm> qterms = overflow_qterms.empty()
        ? std::span<QueryTerm>(stack_qterms.data(), qterm_n)
        : std::span<QueryTerm>(overflow_qterms);
    if (qterms.empty()) return out;

    // Sort query terms rarest first (optimal for WAND pivot jumps & skip-block pruning)
    if (qterms.size() > 1) {
        std::sort(qterms.begin(), qterms.end(), [](const QueryTerm& a, const QueryTerm& b) {
            return a.global_df < b.global_df;
        });
    }

    const bool has_filter = category_id.has_value() || tag_id.has_value();
    const bool exact_single_latest = sort_latest && !has_filter && qterms.size() == 1;
    auto passes_filter = [&](const PublishedArticleRecord& a) noexcept -> bool {
        if (category_id.has_value() && a.category_id != *category_id) return false;
        if (tag_id.has_value()) {
            for (const auto& t : a.tags) {
                if (t.id == *tag_id) return true;
            }
            return false;
        }
        return true;
    };

    // Inline tie-breaker fields (published_at_ms, article_id) right inside HeapItem -> ZERO pointer chases in heap ops!
    struct HeapItem {
        const AnalyzedDoc* doc = nullptr;
        double score = 0.0;
        std::int64_t published_at_ms = 0;
        std::int32_t article_id = 0;
        wire::PublicSearchMatchTier tier = wire::PublicSearchMatchTier::Primary;
    };

    auto ranks_ahead = [sort_latest](const HeapItem& a, const HeapItem& b) noexcept -> bool {
        if (sort_latest) {
            if (a.published_at_ms != b.published_at_ms) return a.published_at_ms > b.published_at_ms;
            return a.article_id > b.article_id;
        }
        if (a.tier != b.tier) return static_cast<int>(a.tier) < static_cast<int>(b.tier);
        if (std::abs(a.score - b.score) > 1e-9) return a.score > b.score;
        if (a.published_at_ms != b.published_at_ms) return a.published_at_ms > b.published_at_ms;
        return a.article_id > b.article_id;
    };

    // Stack-backed Top-K min-heap for common page sizes (top_k <= 64 -> ZERO heap alloc!)
    HeapItem stack_heap[64];
    std::vector<HeapItem> overflow_heap;
    HeapItem* heap_ptr = stack_heap;
    std::size_t heap_sz = 0;
    if (top_k > 64) [[unlikely]] {
        overflow_heap.resize(top_k);
        heap_ptr = overflow_heap.data();
    }
    auto push_top_k = [&](const AnalyzedDoc* d, double score, wire::PublicSearchMatchTier tier) noexcept {
        HeapItem item{d, score, d->article.published_at_ms, d->article.id, tier};
        if (heap_sz < top_k) {
            heap_ptr[heap_sz++] = item;
            std::push_heap(heap_ptr, heap_ptr + heap_sz, ranks_ahead);
        } else if (ranks_ahead(item, heap_ptr[0])) {
            std::pop_heap(heap_ptr, heap_ptr + heap_sz, ranks_ahead);
            heap_ptr[heap_sz - 1] = item;
            std::push_heap(heap_ptr, heap_ptr + heap_sz, ranks_ahead);
        }
    };

    // Only prune when relevance-sorted and total postings are large enough to justify LowerBound skipping
    std::size_t total_df_work = 0;
    for (const auto& qt : qterms) total_df_work += qt.global_df;
    const bool allow_bmw_pruning = (!sort_latest && total_df_work > 512 && top_k <= 256);

    std::int32_t total_matched = 0;
    std::int32_t primary_matched = 0;
    std::int32_t relaxed_matched = 0;
    bool pruned_any_block = false;

    auto current_primary_threshold = [&]() noexcept -> double {
        if (!allow_bmw_pruning || heap_sz < top_k) return -1.0;
        if (heap_ptr[0].tier != wire::PublicSearchMatchTier::Primary) return -1.0;
        return heap_ptr[0].score;
    };

    // Flat pointer-cached Block-Max WAND cursor (cached cur_doc + raw pointers -> zero double-indirection!)
    static constexpr std::uint32_t kSentinelDoc = std::numeric_limits<std::uint32_t>::max();
    struct SegTermCursor {
        const SegmentPosting* ps = nullptr;
        const BlockMeta* bs = nullptr;
        std::size_t n_ps = 0;
        std::size_t n_bs = 0;
        double idf = 0.0;
        double max_score = 0.0;
        std::size_t pos = 0;
        std::size_t blk = 0;
        std::uint32_t cur_doc = kSentinelDoc;

        [[nodiscard]] inline bool exhausted() const noexcept { return cur_doc == kSentinelDoc; }
        [[nodiscard]] inline float tf_norm() const noexcept { return ps[pos].tf_norm_factor; }
        [[nodiscard]] inline double current_block_max() const noexcept { return static_cast<double>(bs[blk].max_tf_norm) * idf; }
        [[nodiscard]] inline std::uint32_t current_block_end_doc() const noexcept { return bs[blk].max_doc; }

        inline void step_one() noexcept {
            ++pos;
            if (pos < n_ps) [[likely]] {
                cur_doc = ps[pos].local_doc;
                blk = pos >> 6; // kBlockDocs == 64
            } else {
                cur_doc = kSentinelDoc;
            }
        }

        inline void advance_to(std::uint32_t target) noexcept {
            if (cur_doc >= target) return;
            // Fast next-block check + exponential galloping search over 64-doc skip blocks
            if (bs[blk].max_doc < target) {
                ++blk;
                if (blk < n_bs && bs[blk].max_doc < target) {
                    std::size_t step = 1;
                    while (blk + step < n_bs && bs[blk + step].max_doc < target) {
                        blk += step;
                        step <<= 1;
                    }
                    std::size_t lo_b = blk + 1;
                    std::size_t hi_b = std::min(n_bs, blk + step + 1);
                    while (lo_b < hi_b) {
                        std::size_t mid = lo_b + ((hi_b - lo_b) >> 1);
                        if (bs[mid].max_doc < target) lo_b = mid + 1;
                        else hi_b = mid;
                    }
                    blk = lo_b;
                }
            }
            if (blk >= n_bs) {
                pos = n_ps;
                cur_doc = kSentinelDoc;
                return;
            }
            std::size_t lo = std::max(pos + 1, blk << 6);
            std::size_t hi = std::min(n_ps, (blk + 1) << 6);
            if (lo < hi && ps[lo].local_doc < target) {
                ++lo;
                while (lo < hi) {
                    std::size_t mid = lo + ((hi - lo) >> 1);
                    if (ps[mid].local_doc < target) lo = mid + 1;
                    else hi = mid;
                }
            }
            pos = lo;
            if (pos < n_ps) {
                cur_doc = ps[pos].local_doc;
                blk = pos >> 6;
            } else {
                cur_doc = kSentinelDoc;
            }
        }
    };

    for (const auto& sref : impl_->segments) {
        if (sref.live_count == 0) continue;
        const auto& seg = *sref.seg;
        const auto* seg_docs = seg.docs.data();

        std::array<SegTermCursor, 32> stack_cursors{};
        std::size_t active_n = 0;
        std::vector<SegTermCursor> overflow_cursors;
        for (const auto& qt : qterms) {
            const auto* tpb_ptr = seg.postings.find(qt.hash);
            if (!tpb_ptr) continue;
            const auto& tpb = *tpb_ptr;
            const auto postings = seg.term_postings(tpb);
            const auto blocks = seg.term_blocks(tpb);
            SegTermCursor cur{
                postings.data(),
                blocks.data(),
                postings.size(),
                blocks.size(),
                qt.idf,
                static_cast<double>(tpb.max_tf_norm) * qt.idf,
                0,
                0,
                postings.front().local_doc,
            };
            if (active_n < stack_cursors.size() && overflow_cursors.empty()) {
                stack_cursors[active_n++] = cur;
            } else {
                if (overflow_cursors.empty()) overflow_cursors.assign(stack_cursors.begin(), stack_cursors.end());
                overflow_cursors.push_back(cur);
                active_n = overflow_cursors.size();
            }
        }
        if (active_n == 0) continue;
        SegTermCursor* cursors = overflow_cursors.empty() ? stack_cursors.data() : overflow_cursors.data();

        // Adaptive Fast Path 1: Single-term Block-Max 64-doc block skipping
        if (active_n == 1) {
            const auto& cur = cursors[0];
            const double idf = cur.idf;
            const auto tier = (1 >= required_primary)
                                  ? wire::PublicSearchMatchTier::Primary
                                  : wire::PublicSearchMatchTier::Relaxed;
            if (exact_single_latest && seg.docs_in_latest_order) {
                // The segment cannot contribute another Top-K result after its first K live matches.
                std::size_t selected = 0;
                for (const auto& posting : std::span(cur.ps, cur.n_ps)) {
                    if (!sref.is_alive(posting.local_doc)) continue;
                    push_top_k(seg_docs[posting.local_doc].get(),
                               static_cast<double>(posting.tf_norm_factor) * idf, tier);
                    if (++selected == top_k) break;
                }
                continue;
            }

            auto& tier_count = tier == wire::PublicSearchMatchTier::Primary ? primary_matched : relaxed_matched;
            const bool can_count_ranked_blocks =
                !sort_latest && !has_filter && idf > 0.0 && seg.docs_in_latest_order;
            const bool all_alive = sref.live_count == seg.docs.size();
            const std::size_t nblocks = cur.n_bs;
            for (std::size_t b = 0; b < nblocks; ++b) {
                double thresh = current_primary_threshold();
                if (thresh > 0.0 && tier == wire::PublicSearchMatchTier::Primary &&
                    static_cast<double>(cur.bs[b].max_tf_norm) * idf < thresh - 1e-9) {
                    pruned_any_block = true;
                    continue; // Skip entire 64-doc block in 1 check!
                }
                std::size_t s = b << 6;
                std::size_t e = std::min(cur.n_ps, s + kBlockDocs);
                if (can_count_ranked_blocks && heap_sz == top_k && tier == heap_ptr[0].tier &&
                    static_cast<double>(cur.bs[b].max_tf_norm) * idf == heap_ptr[0].score) {
                    const auto& newest = seg_docs[cur.ps[s].local_doc]->article;
                    const auto& cutoff = heap_ptr[0];
                    if (std::tie(newest.published_at_ms, newest.id) <=
                        std::tie(cutoff.published_at_ms, cutoff.article_id)) {
                        // The block cannot improve the heap, but its live matches still count.
                        std::int32_t count = static_cast<std::int32_t>(e - s);
                        if (!all_alive) {
                            count = 0;
                            for (std::size_t k = s; k < e; ++k) count += sref.is_alive(cur.ps[k].local_doc);
                        }
                        total_matched += count;
                        tier_count += count;
                        continue;
                    }
                }
                for (std::size_t k = s; k < e; ++k) {
                    const auto& sp = cur.ps[k];
                    if (!sref.is_alive(sp.local_doc)) continue;
                    const AnalyzedDoc* d = seg_docs[sp.local_doc].get();
                    if (has_filter && !passes_filter(d->article)) continue;
                    ++total_matched;
                    ++tier_count;
                    push_top_k(d, static_cast<double>(sp.tf_norm_factor) * idf, tier);
                }
            }
            continue;
        }

        // Adaptive Fast Path 2: Multi-term Document-at-a-Time (DAAT) Block-Max WAND
        // Block-granularity UB caching (checks block_ub ONCE per 64-doc block boundary instead of every doc!)
        const bool can_match_primary = (active_n >= required_primary);
        std::uint32_t checked_blk_until = 0;
        bool checked_blk_valid = false;
        double checked_blk_ub = 0.0;

        while (active_n > 0) {
            // Compact any exhausted cursors in-place (zero std::erase_if!)
            for (std::size_t ci = active_n; ci > 0; --ci) {
                if (cursors[ci - 1].exhausted()) [[unlikely]] {
                    if (ci - 1 != active_n - 1) cursors[ci - 1] = cursors[active_n - 1];
                    --active_n;
                    checked_blk_valid = false;
                }
            }
            if (active_n == 0) break;

            // Inline sort active cursors by cached cur_doc (1 compare for 2-term queries!)
            if (active_n == 2) [[likely]] {
                if (cursors[1].cur_doc < cursors[0].cur_doc) std::swap(cursors[0], cursors[1]);
            } else {
                for (std::size_t ci = 1; ci < active_n; ++ci) {
                    SegTermCursor key = cursors[ci];
                    std::size_t cj = ci;
                    while (cj > 0 && cursors[cj - 1].cur_doc > key.cur_doc) {
                        cursors[cj] = cursors[cj - 1];
                        --cj;
                    }
                    cursors[cj] = key;
                }
            }

            const double thresh = current_primary_threshold();
            if (thresh > 0.0 && can_match_primary) {
                // Once heap is full of Primary hits, Relaxed hits can never beat them — run strict Block-Max WAND!
                if (active_n < required_primary) {
                    pruned_any_block = true;
                    break;
                }
                const std::uint32_t max_doc = cursors[active_n - 1].cur_doc;
                if (cursors[0].cur_doc < max_doc) {
                    double ub = 0.0;
                    for (std::size_t ci = 0; ci < active_n; ++ci) ub += cursors[ci].max_score;
                    if (ub < thresh - 1e-9) {
                        pruned_any_block = true;
                        break;
                    }
                    for (std::size_t ci = 0; ci < active_n; ++ci) cursors[ci].advance_to(max_doc);
                    checked_blk_valid = false;
                    continue;
                }
                // All cursors aligned at `cand_doc` — recompute 64-doc block-max UB ONLY on block boundary transitions!
                const std::uint32_t cand_doc = cursors[0].cur_doc;
                if (!checked_blk_valid || cand_doc > checked_blk_until) [[unlikely]] {
                    double block_ub = 0.0;
                    std::uint32_t min_blk_end = kSentinelDoc;
                    for (std::size_t ci = 0; ci < active_n; ++ci) {
                        block_ub += cursors[ci].current_block_max();
                        min_blk_end = std::min(min_blk_end, cursors[ci].current_block_end_doc());
                    }
                    checked_blk_ub = block_ub;
                    checked_blk_until = min_blk_end;
                    checked_blk_valid = true;
                }
                if (checked_blk_ub < thresh - 1e-9) {
                    pruned_any_block = true;
                    std::uint32_t skip_to = (checked_blk_until < kSentinelDoc) ? (checked_blk_until + 1) : checked_blk_until;
                    std::uint32_t target = std::max(cand_doc + 1, skip_to);
                    for (std::size_t ci = 0; ci < active_n; ++ci) cursors[ci].advance_to(target);
                    checked_blk_valid = false;
                    continue;
                }
                // Evaluate candidate doc
                double score = 0.0;
                for (std::size_t ci = 0; ci < active_n; ++ci) {
                    score += static_cast<double>(cursors[ci].tf_norm()) * cursors[ci].idf;
                    cursors[ci].step_one();
                }
                if (sref.is_alive(cand_doc)) [[likely]] {
                    const AnalyzedDoc* d = seg_docs[cand_doc].get();
                    if (!has_filter || passes_filter(d->article)) [[likely]] {
                        ++total_matched;
                        ++primary_matched;
                        if (score >= thresh - 1e-9) {
                            push_top_k(d, score, wire::PublicSearchMatchTier::Primary);
                        }
                    }
                }
                continue;
            }

            // Standard DAAT union pass (collects both Primary and Relaxed while heap has room or exact mode active)
            const std::uint32_t cand_doc = cursors[0].cur_doc;
            double score = 0.0;
            std::uint32_t matched_terms = 0;
            for (std::size_t ci = 0; ci < active_n; ++ci) {
                if (cursors[ci].cur_doc == cand_doc) {
                    score += static_cast<double>(cursors[ci].tf_norm()) * cursors[ci].idf;
                    ++matched_terms;
                    cursors[ci].step_one();
                } else {
                    break;
                }
            }
            if (!sref.is_alive(cand_doc)) continue;
            const AnalyzedDoc* d = seg_docs[cand_doc].get();
            if (has_filter && !passes_filter(d->article)) continue;
            auto tier = (matched_terms >= required_primary)
                            ? wire::PublicSearchMatchTier::Primary
                            : wire::PublicSearchMatchTier::Relaxed;
            ++total_matched;
            if (tier == wire::PublicSearchMatchTier::Primary) ++primary_matched;
            else ++relaxed_matched;
            push_top_k(d, score, tier);
        }
    }

    // Sort only the tiny Top-K heap (<= offset + page_size + 1) — never the full corpus!
    std::sort(heap_ptr, heap_ptr + heap_sz, ranks_ahead);

    if (exact_single_latest) {
        // One posting per matching document. The live DF already accounts for tombstones.
        total_matched = static_cast<std::int32_t>(qterms.front().global_df);
        primary_matched = required_primary == 1 ? total_matched : 0;
        relaxed_matched = total_matched - primary_matched;
    }
    out.total_matches = total_matched;
    out.primary_count = primary_matched;
    out.relaxed_count = relaxed_matched;
    out.total_relation = pruned_any_block
                             ? wire::PublicSearchTotalRelation::LowerBound
                             : wire::PublicSearchTotalRelation::Exact;

    if (offset < heap_sz) {
        std::size_t take_n = std::min(page_size, heap_sz - offset);
        out.has_more = (offset + take_n < heap_sz) || (static_cast<std::size_t>(total_matched) > offset + take_n);
        out.page_hits.reserve(take_n);
        // Lazy snippet & UTF-16 highlight extraction ONLY for the final visible page slice!
        for (std::size_t i = 0; i < take_n; ++i) {
            const auto& hi = heap_ptr[offset + i];
            auto snip = extract_snippet_and_highlights(hi.doc->article, hi.doc->plain_body, unique_hashes);
            out.page_hits.push_back(SearchHit{
                hi.doc->article.id,
                hi.score,
                hi.tier,
                snip.field,
                std::move(snip.snippet),
                std::move(snip.highlights),
            });
        }
    }
    return out;
}

std::vector<SearchHit> PublicSearchEngine::search(
    std::string_view query_text,
    std::optional<std::int32_t> category_id,
    std::optional<std::int32_t> tag_id,
    std::size_t limit) const {
    return search_page(query_text, category_id, tag_id, false, 0, limit).page_hits;
}

std::shared_ptr<const std::vector<std::uint8_t>> PublicSearchEngine::get_or_compute_cached_frame(
    std::string_view cache_key,
    const std::function<std::vector<std::uint8_t>()>& compute_fn) const {
    if (!impl_) return std::make_shared<std::vector<std::uint8_t>>(compute_fn());
    return impl_->frame_cache.get_or_compute(cache_key, compute_fn);
}

std::vector<std::uint8_t> PublicSearchEngine::encode_legacy_fas4_frame(
    std::int64_t /*generation*/,
    std::span<const SearchHit> hits,
    std::span<const PublishedArticleRecord> all_articles) const {
    using namespace wire;
    // O(1) article lookup via impl_->doc_loc_by_id (eliminates per-request O(N) unordered_map rebuild!)
    std::vector<const PublishedArticleRecord*> matched;
    matched.reserve(hits.size());
    std::size_t var_bytes = 0;

    std::unordered_map<std::int32_t, const PublishedArticleRecord*> fallback_map;
    for (const auto& h : hits) {
        const PublishedArticleRecord* a = nullptr;
        if (impl_) {
            if (const auto* d = impl_->find_doc(h.article_id)) a = &d->article;
        }
        if (!a) {
            if (fallback_map.empty() && !all_articles.empty()) {
                fallback_map.reserve(all_articles.size());
                for (const auto& ar : all_articles) fallback_map[ar.id] = &ar;
            }
            if (auto it = fallback_map.find(h.article_id); it != fallback_map.end()) a = it->second;
        }
        if (!a) continue;
        matched.push_back(a);
        var_bytes += a->summary.size() + a->tags.size() * layouts::ArticleSearchTagPodSize;
    }

    constexpr std::size_t kItemFixed = layouts::ArticleSearchItemPodSize + 8 + layouts::ArticlePublicationCoordinateBytes;
    const std::size_t total_len = 12 + matched.size() * kItemFixed + var_bytes;
    if (total_len > limits::MaxPayloadBytes) throw ProtocolError("FAS4 search payload exceeds byte limit");

    // Single-buffer in-place AEDS framing!
    std::vector<std::uint8_t> frame(Aeds::HeaderSize + total_len, 0);
    std::uint8_t* bytes = frame.data() + Aeds::HeaderSize;
    write_u32_le(bytes + 0, layouts::ArticleSearchV4Magic);
    write_u32_le(bytes + 4, layouts::ArticleSearchV4Version);
    write_i32_le(bytes + 8, static_cast<std::int32_t>(matched.size()));

    auto copy_utf8_trunc = [](std::uint8_t* dst, std::size_t cap, std::string_view src) {
        std::size_t len = std::min(cap, src.size());
        while (len < src.size() && len > 0 && (static_cast<std::uint8_t>(src[len]) & 0xC0u) == 0x80u) --len;
        if (len > 0) std::memcpy(dst, src.data(), len);
    };

    std::size_t off = 12;
    for (const auto* a : matched) {
        std::uint8_t* rec = bytes + off;
        write_i32_le(rec + layouts::ArticleIdOffset, a->id);
        write_i32_le(rec + layouts::ArticleViewsOffset, a->views);
        write_i64_le(rec + layouts::ArticleCreatedAtOffset, a->created_at_ms);
        write_i32_le(rec + layouts::ArticleCategoryIdOffset, a->category_id);
        copy_utf8_trunc(rec + layouts::ArticleSearchTitleOffset, layouts::ArticleSearchTitleBytes, a->title);
        if (a->category_id > 0) {
            copy_utf8_trunc(rec + layouts::ArticleSearchCategoryOffset, layouts::ArticleSearchCategoryBytes, a->category_name);
        }
        write_i32_le(rec + layouts::ArticleSearchSummaryOffset, 0);
        write_i32_le(rec + layouts::ArticleSearchSummaryOffset + 4, static_cast<std::int32_t>(a->summary.size()));
        rec[layouts::ArticleSearchDeletedOffset + 1] = 1;
        off += layouts::ArticleSearchItemPodSize;

        write_i32_le(bytes + off, static_cast<std::int32_t>(a->tags.size()));
        off += 4;
        for (const auto& t : a->tags) {
            std::uint8_t* trec = bytes + off;
            write_i32_le(trec + 0, t.id);
            copy_utf8_trunc(trec + 4, layouts::ArticleSearchTagPodSize - 4, t.name);
            off += layouts::ArticleSearchTagPodSize;
        }

        write_i32_le(bytes + off, static_cast<std::int32_t>(a->summary.size()));
        off += 4;
        if (!a->summary.empty()) {
            std::memcpy(bytes + off, a->summary.data(), a->summary.size());
            off += a->summary.size();
        }

        std::uint8_t* coord = bytes + off;
        write_i64_le(coord + 0, a->revision);
        write_i32_le(coord + 8, a->revision_no > 0 ? a->revision_no : static_cast<std::int32_t>(a->revision));
        write_i64_le(coord + 12, a->published_generation);
        write_i32_le(coord + 20, a->publication_no > 0 ? a->publication_no : 1);
        off += layouts::ArticlePublicationCoordinateBytes;
    }

    Aeds::seal_in_place(frame, FrameType::ArticleSearch);
    return frame;
}

std::vector<std::uint8_t> PublicSearchEngine::encode_public_search_v2_frame(
    std::int64_t generation,
    std::int32_t total_matches,
    std::span<const SearchHit> page_hits,
    std::span<const PublishedArticleRecord> all_articles,
    std::string_view next_cursor,
    wire::PublicSearchTotalRelation total_relation,
    std::int32_t exact_primary_count,
    std::int32_t exact_relaxed_count) const {
    using namespace wire;

    // Resolve matched article pointers with zero string/vector copies
    struct ResolvedHit {
        const SearchHit* hit;
        const PublishedArticleRecord* article;
    };
    std::array<ResolvedHit, 32> stack_resolved{};
    std::size_t resolved_n = 0;
    std::vector<ResolvedHit> overflow_resolved;

    std::unordered_map<std::int32_t, const PublishedArticleRecord*> fallback_map;
    std::int32_t prim = 0;
    std::int32_t relx = 0;
    std::size_t est_bytes = 64 + next_cursor.size();
    for (const auto& h : page_hits) {
        const PublishedArticleRecord* ap = nullptr;
        if (impl_) {
            if (const auto* d = impl_->find_doc(h.article_id)) ap = &d->article;
        }
        if (!ap) {
            if (fallback_map.empty() && !all_articles.empty()) {
                fallback_map.reserve(all_articles.size());
                for (const auto& ar : all_articles) fallback_map[ar.id] = &ar;
            }
            if (auto it = fallback_map.find(h.article_id); it != fallback_map.end()) ap = it->second;
        }
        if (!ap) continue;
        if (h.match_tier == PublicSearchMatchTier::Primary) ++prim;
        else ++relx;
        est_bytes += 96 + ap->category_name.size() + ap->title.size() + ap->summary.size() +
                     h.snippet.size() + ap->tags.size() * 20 + h.highlights.size() * 8;
        ResolvedHit rh{&h, ap};
        if (resolved_n < stack_resolved.size() && overflow_resolved.empty()) {
            stack_resolved[resolved_n++] = rh;
        } else {
            if (overflow_resolved.empty()) overflow_resolved.assign(stack_resolved.begin(), stack_resolved.end());
            overflow_resolved.push_back(rh);
            resolved_n = overflow_resolved.size();
        }
    }
    std::span<const ResolvedHit> resolved = overflow_resolved.empty()
        ? std::span<const ResolvedHit>(stack_resolved.data(), resolved_n)
        : std::span<const ResolvedHit>(overflow_resolved);

    std::int32_t primary_count = 0;
    std::int32_t relaxed_count = 0;
    if (exact_primary_count >= 0 && exact_relaxed_count >= 0 &&
        exact_primary_count + exact_relaxed_count == total_matches) {
        primary_count = exact_primary_count;
        relaxed_count = exact_relaxed_count;
    } else if (total_matches >= prim + relx) {
        primary_count = prim + (total_matches - (prim + relx));
        relaxed_count = relx;
    } else {
        primary_count = total_matches;
        relaxed_count = 0;
    }

    // Preserve exact PublicSearchResult validation invariants before direct single-buffer streaming
    if (generation < 0 || total_matches < 0 || primary_count < 0 || relaxed_count < 0) {
        throw ProtocolError("Invalid public search counts.");
    }
    if (!next_cursor.empty() && !is_base64url_chars(next_cursor)) {
        throw ProtocolError("Invalid public search cursor encoding.");
    }
    if (total_matches < static_cast<std::int32_t>(resolved.size())) {
        throw ProtocolError("Public search total count is smaller than returned page.");
    }
    const std::int64_t tier_sum = static_cast<std::int64_t>(primary_count) + static_cast<std::int64_t>(relaxed_count);
    if (total_relation == PublicSearchTotalRelation::Exact ? (tier_sum != total_matches) : (tier_sum > total_matches)) {
        throw ProtocolError("Public search tier counts disagree with total.");
    }
    if (resolved.size() > limits::PublicSearchMaxPageSize) {
        throw ProtocolError("AEDS collection exceeds its item limit");
    }

    Writer w = Writer::for_aeds_frame(est_bytes);
    w.i64(generation)
     .i32(static_cast<std::int32_t>(limits::SearchFas4Profile))
     .i32(static_cast<std::int32_t>(limits::SearchAnalyzerVersion))
     .i32(total_matches)
     .u8(static_cast<std::uint8_t>(total_relation))
     .i32(primary_count)
     .i32(relaxed_count)
     .boolean(!next_cursor.empty())
     .text(next_cursor, limits::PublicSearchCursorMaxBytes)
     .i32(static_cast<std::int32_t>(resolved.size()));

    for (const auto& [hp, ap] : resolved) {
        const auto& h = *hp;
        const auto& a = *ap;
        const std::int32_t rev_no = a.revision_no > 0 ? a.revision_no : static_cast<std::int32_t>(a.revision);
        const std::int32_t pub_no = a.publication_no > 0 ? a.publication_no : 1;
        const std::string_view cat_name = (a.category_id > 0) ? std::string_view(a.category_name) : std::string_view{};
        if (a.id <= 0 || a.revision <= 0 || rev_no <= 0 || a.published_generation <= 0 || pub_no <= 0) {
            throw ProtocolError("Invalid public search hit coordinates.");
        }
        if (a.views < 0 || a.category_id < 0 || ((a.category_id == 0) != cat_name.empty()) ||
            a.title.empty() || a.title.contains('\0')) {
            throw ProtocolError("Invalid public search hit metadata.");
        }
        if (a.tags.size() > limits::TaxonomyTagCount || h.highlights.size() > limits::PublicSearchMaxHighlights) {
            throw ProtocolError("AEDS collection exceeds its item limit");
        }
        if (h.snippet_field == PublicSearchSnippetField::None && (!h.snippet.empty() || !h.highlights.empty())) {
            throw ProtocolError("Public search hit with SnippetField.None must not carry snippet or highlights.");
        }
        w.i32(a.id)
         .i64(a.revision)
         .i32(rev_no)
         .i64(a.published_generation)
         .i32(pub_no)
         .i64(a.published_at_ms)
         .i64(a.created_at_ms)
         .i32(a.views)
         .i32(a.category_id)
         .text(cat_name, limits::TaxonomyNameBytes)
         .i32(static_cast<std::int32_t>(a.tags.size()));
        for (std::size_t ti = 0; ti < a.tags.size(); ++ti) {
            const auto& t = a.tags[ti];
            if (t.id <= 0 || t.name.empty() || t.name.contains('\0')) {
                throw ProtocolError("Invalid or duplicate public search hit tag.");
            }
            for (std::size_t tj = 0; tj < ti; ++tj) {
                if (a.tags[tj].id == t.id) throw ProtocolError("Invalid or duplicate public search hit tag.");
            }
            w.i32(t.id).text(t.name, limits::TaxonomyNameBytes);
        }
        w.text(a.title, limits::TitleBytes)
         .text(a.summary, limits::PublicSearchSummaryBytes)
         .u8(static_cast<std::uint8_t>(h.match_tier))
         .u8(static_cast<std::uint8_t>(h.snippet_field))
         .text(h.snippet, limits::PublicSearchSnippetMaxBytes)
         .i32(static_cast<std::int32_t>(h.highlights.size()));
        for (const auto& hl : h.highlights) {
            w.i32(hl.start).i32(hl.end);
        }
    }
    return Aeds::seal_writer(std::move(w), FrameType::PublicSearchResult);
}

std::span<const std::uint8_t> PublicSearchEngine::local_fspk_package() const noexcept {
    if (!impl_ || impl_->local_pages.empty() || !impl_->local_pages[0].ram_bytes) return {};
    return *impl_->local_pages[0].ram_bytes;
}

std::string_view PublicSearchEngine::local_fspk_etag() const noexcept {
    return impl_ ? std::string_view(impl_->local_etag) : std::string_view{};
}

std::size_t PublicSearchEngine::local_fspk_page_count() const noexcept {
    return impl_ ? impl_->local_pages.size() : 0;
}

std::span<const std::uint8_t> PublicSearchEngine::local_fspk_page(std::size_t page_index) const noexcept {
    if (!impl_ || page_index >= impl_->local_pages.size() || !impl_->local_pages[page_index].ram_bytes) return {};
    return *impl_->local_pages[page_index].ram_bytes;
}

std::span<const std::uint8_t> PublicSearchEngine::local_fspk_page_gzip(std::size_t page_index) const noexcept {
    if (!impl_ || page_index >= impl_->local_pages.size() || !impl_->local_pages[page_index].gzip_bytes) return {};
    return *impl_->local_pages[page_index].gzip_bytes;
}

std::string_view PublicSearchEngine::local_fspk_page_etag(std::size_t page_index) const noexcept {
    if (!impl_ || page_index >= impl_->local_pages.size()) return {};
    return impl_->local_pages[page_index].quoted_etag;
}

std::optional<std::span<const std::uint8_t>> PublicSearchEngine::local_fspk_delta_for(std::string_view previous_etag) const noexcept {
    if (!impl_ || impl_->local_delta_patch.empty() || previous_etag.empty()) return std::nullopt;
    if (impl_->prev_local_etag == previous_etag) {
        return std::span<const std::uint8_t>(impl_->local_delta_patch);
    }
    return std::nullopt;
}

std::optional<PublicSearchEngine::V2CorpusPatchView> PublicSearchEngine::local_fspk_v2_patch_for(
    std::size_t page_index,
    std::int64_t base_generation,
    std::string_view if_none_match_etag) const noexcept {
    if (!impl_ || page_index >= impl_->v2_page_patches.size() || !impl_->v2_page_patches[page_index].has_value()) {
        return std::nullopt;
    }
    const auto& entry = *impl_->v2_page_patches[page_index];
    if (entry.base_generation != base_generation || entry.base_etag != if_none_match_etag) {
        return std::nullopt;
    }
    return V2CorpusPatchView{entry.patch_bytes, entry.target_digest_hex};
}

std::span<const std::uint8_t> PublicSearchEngine::wide_manifest_frame() const noexcept {
    if (!impl_) return {};
    return impl_->wide_manifest_aeds;
}

std::span<const std::uint8_t> PublicSearchEngine::wide_manifest_frame_gzip() const noexcept {
    if (!impl_) return {};
    return impl_->wide_manifest_gzip;
}

std::string_view PublicSearchEngine::wide_manifest_digest() const noexcept {
    return impl_ ? std::string_view(impl_->wide_manifest_digest_hex) : std::string_view{};
}

std::size_t PublicSearchEngine::wide_shard_page_count() const noexcept {
    return impl_ ? impl_->wide_pages.size() : 0;
}

std::optional<std::span<const std::uint8_t>> PublicSearchEngine::wide_shard_page(std::size_t page_index) const noexcept {
    if (!impl_ || page_index >= impl_->wide_pages.size()) return std::nullopt;
    const auto& pg = impl_->wide_pages[page_index];
    if (!pg.ram_bytes) return std::nullopt;
    return std::span<const std::uint8_t>(*pg.ram_bytes);
}

std::optional<WideSpoolSlice> PublicSearchEngine::wide_shard_spool_slice(std::size_t page_index) const noexcept {
    if (!impl_ || page_index >= impl_->wide_pages.size() || !impl_->wide_spool_fd) return std::nullopt;
    const auto& pg = impl_->wide_pages[page_index];
    if (pg.ram_bytes) return std::nullopt;
    return WideSpoolSlice{impl_->wide_spool_fd->native(), pg.spool_offset, pg.byte_length};
}

std::optional<std::vector<std::uint8_t>> PublicSearchEngine::read_wide_shard_page_bytes(std::size_t page_index) const {
    if (!impl_ || page_index >= impl_->wide_pages.size()) return std::nullopt;
    const auto& pg = impl_->wide_pages[page_index];
    if (pg.ram_bytes) return *pg.ram_bytes;
    if (!impl_->wide_spool_fd) return std::nullopt;
    std::vector<std::uint8_t> buf(pg.byte_length);
    if (pg.byte_length > 0 && impl_->wide_spool_fd->pread_exact(buf, pg.spool_offset) != pg.byte_length) {
        return std::nullopt;
    }
    return buf;
}

std::string_view PublicSearchEngine::wide_shard_page_sha256(std::size_t page_index) const noexcept {
    if (!impl_ || page_index >= impl_->wide_pages.size()) return {};
    return impl_->wide_pages[page_index].sha256_hex;
}

SearchBuildStats PublicSearchEngine::build_stats() const noexcept {
    return impl_ ? impl_->stats : SearchBuildStats{};
}

} // namespace fsus::contracts
