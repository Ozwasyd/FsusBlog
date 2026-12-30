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

    void clear_keep_cap(std::size_t max_keep_slots = 4096) {
        if (slots_.size() > max_keep_slots) {
            slots_.assign(256, Slot{});
        } else if (!slots_.empty()) {
            if constexpr (std::is_trivially_copyable_v<V>) {
                std::memset(slots_.data(), 0, slots_.size() * sizeof(Slot));
            } else {
                std::fill(slots_.begin(), slots_.end(), Slot{});
            }
        }
        size_ = 0;
        used_ = 0;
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

template <typename V>
struct OverlayTombstoneTrait;

template <>
struct OverlayTombstoneTrait<std::uint32_t> {
    static constexpr std::uint32_t value = 0u;
};

template <>
struct OverlayTombstoneTrait<std::pair<std::uint32_t, std::uint32_t>> {
    static constexpr std::pair<std::uint32_t, std::uint32_t> value{
        std::numeric_limits<std::uint32_t>::max(),
        std::numeric_limits<std::uint32_t>::max()};
};

// Copy-on-Write / Overlay flat U32 map for O(1) incremental LSM generation snapshots.
// Full/compacted builds keep `delta_` empty (1 predictable branch on lookup).
// 1-doc incremental rebuilds share immutable `base_` via std::shared_ptr refcount (O(1))
// and record only changed keys in `delta_` (auto-compacting into a fresh `base_` when
// `delta_` reaches kMaxDeltaEntries).
template <typename V>
class SharedOverlayU32Map {
public:
    static constexpr std::size_t kMaxDeltaEntries = 256;
    static constexpr V kTombstone = OverlayTombstoneTrait<V>::value;

    SharedOverlayU32Map() = default;

    void fork_from(const SharedOverlayU32Map& prev) {
        mutable_base_.reset();
        if (prev.delta_.size() >= kMaxDeltaEntries) {
            auto merged = std::make_shared<FlatU32Map<V>>();
            if (prev.base_) *merged = *prev.base_;
            prev.delta_.for_each([&](std::uint32_t k, const V& v) {
                if (v == kTombstone) merged->erase(k);
                else merged->insert_or_assign(k, v);
            });
            base_ = std::move(merged);
            delta_ = {};
            live_size_ = base_->size();
        } else {
            base_ = prev.base_;
            delta_ = prev.delta_;
            live_size_ = prev.live_size_;
        }
    }

    void reserve_fresh(std::size_t expected) {
        if (!mutable_base_) {
            auto fresh = std::make_shared<FlatU32Map<V>>();
            fresh->reserve(expected);
            mutable_base_ = std::move(fresh);
            base_ = mutable_base_;
            delta_ = {};
            live_size_ = 0;
        } else {
            mutable_base_->reserve(expected);
        }
    }

    void insert_or_assign_fresh(std::uint32_t key, V val) {
        if (!mutable_base_) reserve_fresh(16);
        mutable_base_->insert_or_assign(key, std::move(val));
        live_size_ = mutable_base_->size();
    }

    V& emplace_or_get_fresh(std::uint32_t key, V default_val = {}) {
        if (!mutable_base_) reserve_fresh(16);
        V& ref = mutable_base_->emplace_or_get(key, std::move(default_val));
        live_size_ = mutable_base_->size();
        return ref;
    }

    void seal_fresh() noexcept {
        mutable_base_.reset();
    }

    [[nodiscard]] inline const V* find(std::uint32_t key) const noexcept {
        if (!delta_.empty()) [[unlikely]] {
            if (const V* dv = delta_.find(key)) {
                return (*dv == kTombstone) ? nullptr : dv;
            }
        }
        return base_ ? base_->find(key) : nullptr;
    }

    void overlay_insert_or_assign(std::uint32_t key, V val) {
        const bool was_live = (find(key) != nullptr);
        delta_.insert_or_assign(key, std::move(val));
        if (!was_live) ++live_size_;
    }

    void overlay_erase(std::uint32_t key) {
        if (find(key) == nullptr) return;
        delta_.insert_or_assign(key, kTombstone);
        --live_size_;
    }

    void overlay_inc_u32(std::uint32_t key)
        requires std::same_as<V, std::uint32_t>
    {
        if (auto* dv = delta_.find_mut(key)) {
            if ((*dv)++ == 0u) ++live_size_;
            return;
        }
        std::uint32_t base_v = 0u;
        if (base_) {
            if (const auto* bv = base_->find(key)) base_v = *bv;
        }
        delta_.insert_or_assign(key, base_v + 1u);
        if (base_v == 0u) ++live_size_;
    }

    void overlay_dec_u32(std::uint32_t key)
        requires std::same_as<V, std::uint32_t>
    {
        if (auto* dv = delta_.find_mut(key)) {
            if (*dv > 0u) {
                if (--(*dv) == 0u) --live_size_;
            }
            return;
        }
        if (base_) {
            if (const auto* bv = base_->find(key); bv && *bv > 0u) {
                const std::uint32_t nv = *bv - 1u;
                delta_.insert_or_assign(key, nv);
                if (nv == 0u) --live_size_;
            }
        }
    }

    [[nodiscard]] std::size_t size() const noexcept { return live_size_; }
    [[nodiscard]] bool empty() const noexcept { return live_size_ == 0; }

private:
    std::shared_ptr<const FlatU32Map<V>> base_;
    std::shared_ptr<FlatU32Map<V>> mutable_base_;
    FlatU32Map<V> delta_;
    std::size_t live_size_ = 0;
};

// =============================================================================
// 65,536-entry Compact 128 KiB Flat BMP Normalization Table (fuses V1
// TextNormalizer single-array O(1) lookup for fullwidth ASCII + Unicode 17
// case folding + SC/TC CJK folding in half the L2 footprint!).
// =============================================================================
struct AnalyzerTables {
    static constexpr std::uint16_t kFallbackSentinel = 0xFFFFu;

    // For cp <= 0xFFFF: if bmp_map[cp] != kFallbackSentinel, maps directly to
    // single BMP char32_t in 1 L1/L2 hit (128 KiB total). Multi-char folds and
    // rare BMP->supplementary mappings fall back to bmp_fallback[cp].
    std::vector<std::uint16_t> bmp_map;
    std::unordered_map<std::uint16_t, std::u32string> bmp_fallback;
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
            if (mapped < kFallbackSentinel) {
                t.bmp_map[cp] = static_cast<std::uint16_t>(mapped);
            } else {
                t.bmp_map[cp] = kFallbackSentinel;
                t.bmp_fallback.emplace(static_cast<std::uint16_t>(cp), std::u32string(1, static_cast<char32_t>(mapped)));
            }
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

        // Bake TC->SC & CaseFolding into the compact 128 KiB BMP table
        for (const auto& [kcp, vcp] : raw_tc_to_sc) {
            if (kcp < 65536) {
                if (vcp < kFallbackSentinel) {
                    t.bmp_map[static_cast<std::size_t>(kcp)] = static_cast<std::uint16_t>(vcp);
                } else {
                    t.bmp_map[static_cast<std::size_t>(kcp)] = kFallbackSentinel;
                    t.bmp_fallback[static_cast<std::uint16_t>(kcp)] = std::u32string(1, vcp);
                }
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
                if (chained.size() == 1 && chained[0] < kFallbackSentinel) {
                    t.bmp_map[static_cast<std::size_t>(src)] = static_cast<std::uint16_t>(chained[0]);
                    t.bmp_fallback.erase(static_cast<std::uint16_t>(src));
                } else {
                    t.bmp_map[static_cast<std::size_t>(src)] = kFallbackSentinel;
                    t.bmp_fallback[static_cast<std::uint16_t>(src)] = std::move(chained);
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
            const std::uint16_t entry = bmp_map[static_cast<std::size_t>(cp)];
            if (entry != kFallbackSentinel) {
                out.push_back(static_cast<char32_t>(entry));
                return;
            }
            if (auto it = bmp_fallback.find(static_cast<std::uint16_t>(cp)); it != bmp_fallback.end()) {
                out.append(it->second.data(), it->second.size());
                return;
            }
            out.push_back(cp);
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

[[nodiscard]] inline std::uint8_t encode_utf8_cp_stack(char32_t cp, char out[4]) noexcept {
    if (cp < 0x80) {
        out[0] = static_cast<char>(cp);
        return 1;
    }
    if (cp < 0x800) {
        out[0] = static_cast<char>(0xC0 | (cp >> 6));
        out[1] = static_cast<char>(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        out[0] = static_cast<char>(0xE0 | (cp >> 12));
        out[1] = static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out[2] = static_cast<char>(0x80 | (cp & 0x3F));
        return 3;
    }
    out[0] = static_cast<char>(0xF0 | (cp >> 18));
    out[1] = static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
    out[2] = static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
    out[3] = static_cast<char>(0x80 | (cp & 0x3F));
    return 4;
}

struct TokenizeScratch {
    struct MappedChar {
        char32_t cp;
        std::size_t byte_start;
        std::size_t byte_end;
    };
    std::string word_scratch;
    std::vector<MappedChar> cjk_overflow;
    std::u32string folded_buf;

    TokenizeScratch() {
        word_scratch.reserve(128);
        folded_buf.reserve(4);
    }

    void reset() {
        word_scratch.clear();
        cjk_overflow.clear();
        if (cjk_overflow.capacity() > 512) std::vector<MappedChar>{}.swap(cjk_overflow);
        folded_buf.clear();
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

consteval std::array<std::uint8_t, 256> build_ascii_word_fold_lut() noexcept {
    std::array<std::uint8_t, 256> t{};
    for (int c = 'a'; c <= 'z'; ++c) t[static_cast<std::size_t>(c)] = static_cast<std::uint8_t>(c);
    for (int c = 'A'; c <= 'Z'; ++c) t[static_cast<std::size_t>(c)] = static_cast<std::uint8_t>(c - 'A' + 'a');
    for (int c = '0'; c <= '9'; ++c) t[static_cast<std::size_t>(c)] = static_cast<std::uint8_t>(c);
    for (std::size_t c = 128; c < 256; ++c) t[c] = 0xFFu;
    return t;
}

alignas(64) constexpr auto AsciiWordFoldLut = build_ascii_word_fold_lut();

#if defined(__x86_64__)
// Only consume ASCII alphanumerics. The caller still rewinds a mixed word
// to its original byte offset before switching to the UTF-8 tokenizer.
__attribute__((target("avx2")))
std::size_t fold_word_avx2(const std::uint8_t* src, std::size_t len, char* dst) noexcept {
    std::size_t pos = 0;
    for (; pos + 32 <= len; pos += 32) {
        const auto v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src + pos));
        const auto lo = v | _mm256_set1_epi8(32);
        const auto alpha = _mm256_cmpgt_epi8(lo, _mm256_set1_epi8('a' - 1))
                         & _mm256_cmpgt_epi8(_mm256_set1_epi8('z' + 1), lo);
        const auto digit = _mm256_cmpgt_epi8(v, _mm256_set1_epi8('0' - 1))
                         & _mm256_cmpgt_epi8(_mm256_set1_epi8('9' + 1), v);
        const auto stop = ~static_cast<unsigned>(_mm256_movemask_epi8(alpha | digit));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + pos), lo);
        if (stop) return pos + std::countr_zero(stop);
    }
    return pos;
}
#endif

void tokenize_text_into(std::string_view text, bool is_query, int& io_pos, std::vector<TokenSpan>& tokens) {
    tokens.clear();
    const auto& tables = AnalyzerTables::instance();

    // Single-pass ASCII-first fast path: avoids redundant full-text ASCII pre-scan
    // AND skips BMP table + TokenizeScratch completely for pure-ASCII text or leading ASCII spans!
    const std::size_t want = text.size() / 5 + 8;
    if (tokens.capacity() < want) tokens.reserve(want);
    char word_buf[128];
    const auto* p = reinterpret_cast<const std::uint8_t*>(text.data());
    const std::size_t n = text.size();
    std::size_t i = 0;
    while (i < n && tokens.size() < 32768) {
        const std::uint8_t fc = AsciiWordFoldLut[p[i]];
        if (fc == 0) { ++i; continue; }
        if (fc == 0xFFu) [[unlikely]] break;
        const std::size_t start = i;
        std::size_t wlen = 0;
        bool hit_non_ascii = false;
#if defined(__x86_64__)
        if (n - i >= 32 && fsus::detail::has_avx2()) {
            wlen = fold_word_avx2(p + i, std::min(n - i, sizeof word_buf), word_buf);
            i += wlen;
        }
#endif
        while (i < n && wlen < 128) {
            const std::uint8_t lc = AsciiWordFoldLut[p[i]];
            if (lc == 0) break;
            if (lc == 0xFFu) [[unlikely]] { hit_non_ascii = true; break; }
            word_buf[wlen++] = static_cast<char>(lc);
            ++i;
        }
        if (hit_non_ascii) [[unlikely]] {
            i = start; // Rewind to start of mixed ASCII+UTF-8 word (e.g., "café").
            break;
        }
        if (wlen > 0) {
            const std::uint32_t h = hash_term(std::string_view(word_buf, wlen));
            tokens.push_back(TokenSpan{
                h, io_pos++, 1, start, i, tables.is_stopword(h)
            });
        }
    }
    if (i >= n || tokens.size() >= 32768) [[likely]] return;

    // Streaming non-ASCII / CJK tokenizer starting right at the first non-ASCII byte `i`
    using MappedChar = TokenizeScratch::MappedChar;
    thread_local TokenizeScratch tscratch;
    tscratch.reset();

    const std::size_t want_utf8 = text.size() / 4 + 8;
    if (tokens.capacity() < want_utf8) tokens.reserve(want_utf8);

    std::string& word_scratch = tscratch.word_scratch;
    bool in_word = false;
    std::size_t word_byte_start = 0;
    std::size_t word_byte_end = 0;

    std::array<MappedChar, 64> cjk_stack{};
    std::size_t cjk_n = 0;
    std::vector<MappedChar>& cjk_overflow = tscratch.cjk_overflow;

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
            char cur_buf[4];
            std::uint8_t cur_len = encode_utf8_cp_stack(run[0].cp, cur_buf);
            if (run_len == 1) {
                std::uint32_t h = hash_term(std::string_view(cur_buf, cur_len));
                tokens.push_back(TokenSpan{
                    h, io_pos++, 1, run[0].byte_start, run[0].byte_end, tables.is_stopword(h)
                });
            } else {
                for (std::size_t k = 0; k < run_len; ++k) {
                    if (!is_query) {
                        std::uint32_t uh = hash_term(std::string_view(cur_buf, cur_len));
                        tokens.push_back(TokenSpan{
                            uh, io_pos + static_cast<int>(k), 1,
                            run[k].byte_start, run[k].byte_end, tables.is_stopword(uh)
                        });
                    }
                    if (k + 1 < run_len) {
                        char next_buf[4];
                        const std::uint8_t next_len = encode_utf8_cp_stack(run[k + 1].cp, next_buf);
                        char bi_buf[8];
                        std::memcpy(bi_buf, cur_buf, cur_len);
                        std::memcpy(bi_buf + cur_len, next_buf, next_len);
                        std::uint32_t bh = hash_term(std::string_view(bi_buf, static_cast<std::size_t>(cur_len + next_len)));
                        tokens.push_back(TokenSpan{
                            bh, io_pos + static_cast<int>(k), 2,
                            run[k].byte_start, run[k + 1].byte_end, false
                        });
                        std::memcpy(cur_buf, next_buf, next_len);
                        cur_len = next_len;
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

    std::size_t idx = i;
    std::u32string& folded_buf = tscratch.folded_buf;
    while (idx < text.size() && tokens.size() < 32768) {
        const std::size_t start_b = idx;
        const auto b0 = static_cast<std::uint8_t>(text[idx]);
        if (b0 < 0x80) [[likely]] {
            ++idx;
            const char32_t fcp = (b0 >= 'A' && b0 <= 'Z') ? static_cast<char32_t>(b0 + 32) : static_cast<char32_t>(b0);
            consume_cp(fcp, start_b, idx);
            continue;
        }
        const char32_t raw_cp = next_utf8_cp(text, idx);
        const std::size_t end_b = idx;
        if (raw_cp < 65536) {
            const std::uint16_t entry = tables.bmp_map[static_cast<std::size_t>(raw_cp)];
            if (entry != AnalyzerTables::kFallbackSentinel) [[likely]] {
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
}

template <typename OnToken>
void stream_utf8_tokens(std::string_view text, bool is_query, OnToken&& on_token) {
    const auto& tables = AnalyzerTables::instance();
    using MappedChar = TokenizeScratch::MappedChar;
    thread_local TokenizeScratch tscratch;
    tscratch.reset();

    std::string& word_scratch = tscratch.word_scratch;
    bool in_word = false;
    std::size_t word_byte_start = 0;
    std::size_t word_byte_end = 0;

    std::array<MappedChar, 64> cjk_stack{};
    std::size_t cjk_n = 0;
    std::vector<MappedChar>& cjk_overflow = tscratch.cjk_overflow;

    std::size_t emitted = 0;
    bool stopped = false;

    auto emit = [&](std::uint32_t h, std::size_t bs, std::size_t be) {
        if (stopped || emitted >= 32768) { stopped = true; return; }
        ++emitted;
        if (!on_token(h, bs, be)) stopped = true;
    };

    auto flush_word = [&]() {
        if (!in_word) return;
        in_word = false;
        if (!word_scratch.empty() && !stopped) {
            emit(hash_term(word_scratch), word_byte_start, word_byte_end);
        }
        word_scratch.clear();
    };

    auto flush_cjk = [&]() {
        const std::size_t run_len = cjk_overflow.empty() ? cjk_n : cjk_overflow.size();
        if (run_len == 0) return;
        const MappedChar* run = cjk_overflow.empty() ? cjk_stack.data() : cjk_overflow.data();
        if (!stopped) {
            char cur_buf[4];
            std::uint8_t cur_len = encode_utf8_cp_stack(run[0].cp, cur_buf);
            if (run_len == 1) {
                emit(hash_term(std::string_view(cur_buf, cur_len)), run[0].byte_start, run[0].byte_end);
            } else {
                for (std::size_t k = 0; k < run_len && !stopped; ++k) {
                    if (!is_query) {
                        emit(hash_term(std::string_view(cur_buf, cur_len)), run[k].byte_start, run[k].byte_end);
                    }
                    if (k + 1 < run_len && !stopped) {
                        char next_buf[4];
                        const std::uint8_t next_len = encode_utf8_cp_stack(run[k + 1].cp, next_buf);
                        char bi_buf[8];
                        std::memcpy(bi_buf, cur_buf, cur_len);
                        std::memcpy(bi_buf + cur_len, next_buf, next_len);
                        emit(hash_term(std::string_view(bi_buf, static_cast<std::size_t>(cur_len + next_len))),
                             run[k].byte_start, run[k + 1].byte_end);
                        std::memcpy(cur_buf, next_buf, next_len);
                        cur_len = next_len;
                    }
                }
            }
        }
        cjk_n = 0;
        cjk_overflow.clear();
    };

    auto consume_cp = [&](char32_t cp, std::size_t start_b, std::size_t end_b) {
        if (is_word_cp(cp)) {
            if (cjk_n > 0 || !cjk_overflow.empty()) flush_cjk();
            if (stopped) return;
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
                flush_word();
                if (stopped) return;
                in_word = true;
                word_byte_start = start_b;
                word_byte_end = end_b;
                append_utf8_cp(word_scratch, cp);
            }
        } else if (is_cjk_cp(cp)) {
            if (in_word) flush_word();
            if (stopped) return;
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
    std::u32string& folded_buf = tscratch.folded_buf;
    while (idx < text.size() && !stopped) {
        const std::size_t start_b = idx;
        const auto b0 = static_cast<std::uint8_t>(text[idx]);
        if (b0 < 0x80) [[likely]] {
            ++idx;
            const char32_t fcp = (b0 >= 'A' && b0 <= 'Z') ? static_cast<char32_t>(b0 + 32) : static_cast<char32_t>(b0);
            consume_cp(fcp, start_b, idx);
            continue;
        }
        const char32_t raw_cp = next_utf8_cp(text, idx);
        const std::size_t end_b = idx;
        if (raw_cp < 65536) {
            const std::uint16_t entry = tables.bmp_map[static_cast<std::size_t>(raw_cp)];
            if (entry != AnalyzerTables::kFallbackSentinel) [[likely]] {
                consume_cp(static_cast<char32_t>(entry), start_b, end_b);
                continue;
            }
        }
        folded_buf.clear();
        tables.fold_append(raw_cp, folded_buf);
        for (char32_t fcp : folded_buf) {
            consume_cp(fcp, start_b, end_b);
            if (stopped) break;
        }
    }
    if (!stopped) {
        flush_word();
        flush_cjk();
    }
}

[[nodiscard]] std::vector<TokenSpan> tokenize_text(std::string_view text, bool is_query, int& io_pos) {
    std::vector<TokenSpan> tokens;
    tokenize_text_into(text, is_query, io_pos, tokens);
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

// Lean search document metadata: avoids cloning ArticleRightsSummary (5 strings), body_html, and cover_url!
struct SearchDocRecord {
    std::int32_t id = 0;
    std::int64_t revision = 1;
    std::int32_t revision_no = 1;
    std::int64_t published_generation = 1;
    std::int32_t publication_no = 1;
    std::int32_t views = 0;
    std::int64_t created_at_ms = 0;
    std::int64_t published_at_ms = 0;
    std::int32_t category_id = 0;
    std::string category_name;
    std::shared_ptr<const PublishedRevisionText> revision_text;
    std::vector<ArticleTag> tags;

    [[nodiscard]] std::string_view title() const noexcept {
        return revision_text ? std::string_view(revision_text->title) : std::string_view{};
    }
    [[nodiscard]] std::string_view body_markdown() const noexcept {
        return revision_text ? std::string_view(revision_text->body_markdown) : std::string_view{};
    }
    [[nodiscard]] std::string_view summary() const noexcept {
        return revision_text ? std::string_view(revision_text->summary) : std::string_view{};
    }

    [[nodiscard]] static SearchDocRecord from_published(const PublishedArticleRecord& a) {
        SearchDocRecord out;
        out.id = a.id;
        out.revision = a.revision;
        out.revision_no = a.revision_no;
        out.published_generation = a.published_generation;
        out.publication_no = a.publication_no;
        out.views = a.views;
        out.created_at_ms = a.created_at_ms;
        out.published_at_ms = a.published_at_ms;
        out.category_id = a.category_id;
        out.category_name = a.category_name;
        out.revision_text = a.revision_text;
        out.tags = a.tags;
        return out;
    }
};

// Keep byte comparison and hashing on the same ordered fields.
template <typename Rec>
[[nodiscard]] auto search_doc_header_fields(const Rec& a) noexcept {
    return std::tuple{
        a.id, a.revision, a.published_generation, a.published_at_ms, a.category_id,
        std::string_view{a.category_name},
    };
}

template <typename Rec>
[[nodiscard]] auto search_doc_text_fields(const Rec& a) noexcept {
    return std::tuple{a.title(), a.summary(), a.body_markdown()};
}

[[nodiscard]] bool same_search_doc(const PublishedArticleRecord& a, const SearchDocRecord& b) noexcept {
    return search_doc_header_fields(a) == search_doc_header_fields(b) &&
           (a.revision_text == b.revision_text || search_doc_text_fields(a) == search_doc_text_fields(b)) &&
           std::ranges::equal(a.tags, b.tags, [](const ArticleTag& x, const ArticleTag& y) {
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
    const auto feed_fields = [&](auto... fields) { (feed(fields), ...); };
    std::apply(feed_fields, search_doc_header_fields(a));
    std::apply(feed_fields, search_doc_text_fields(a));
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

struct CorpusTermAcc {
    std::uint32_t hash = 0;
    float weight = 0.0f;
    int title_tf = 0;
    int meta_tf = 0;
    int body_tf = 0;
    std::uint16_t pos_count = 0;
    std::uint32_t pos_cursor = 0;
};

struct EncodedCorpusTerm {
    std::size_t offset;
    std::uint32_t hash;
    std::uint32_t size;
};

struct AnalyzedDoc {
    std::array<std::uint8_t, 32> fingerprint{};
    SearchDocRecord article;
    std::string plain_body;
    float doc_len = 1.0f;
    std::vector<std::pair<std::uint32_t, float>> term_weights;
    // FSPK corpus stats (computed once per changed document, reused across generations!)
    std::vector<EncodedCorpusTerm> corpus_terms;
    std::vector<std::uint8_t> corpus_posting_payload;
    int corpus_doc_length = 1;
    std::size_t corpus_estimated_bytes = 0;
    bool has_corpus = false;
};

struct AnalyzeScratch {
    std::vector<TokenSpan> toks;
    FlatU32Map<float> wmap;
    FlatU32Map<std::uint32_t> corpus_term_idx;
    std::vector<CorpusTermAcc> corpus_accs;
    std::vector<std::pair<std::uint32_t, CorpusPosition>> flat_positions;
    std::vector<CorpusPosition> pos_slab;

    void prepare(bool need_corpus) {
        toks.clear();
        if (toks.capacity() > 4096) std::vector<TokenSpan>{}.swap(toks);
        if (!need_corpus) {
            wmap.clear_keep_cap();
            if (wmap.empty()) wmap.reserve(64);
        } else {
            corpus_term_idx.clear_keep_cap();
            if (corpus_term_idx.empty()) corpus_term_idx.reserve(64);
            corpus_accs.clear();
            if (corpus_accs.capacity() > 2048) std::vector<CorpusTermAcc>{}.swap(corpus_accs);
            else if (corpus_accs.capacity() < 64) corpus_accs.reserve(64);
            flat_positions.clear();
            if (flat_positions.capacity() > 8192) std::vector<std::pair<std::uint32_t, CorpusPosition>>{}.swap(flat_positions);
            else if (flat_positions.capacity() < 128) flat_positions.reserve(128);
        }
    }
};

[[nodiscard]] std::shared_ptr<AnalyzedDoc> analyze_article_once(
    const PublishedArticleRecord& a,
    const std::array<std::uint8_t, 32>& fp,
    bool need_corpus_data) {
    thread_local AnalyzeScratch scratch;
    scratch.prepare(need_corpus_data);

    auto doc = std::make_shared<AnalyzedDoc>();
    doc->fingerprint = fp;
    doc->has_corpus = need_corpus_data;
    doc->article = SearchDocRecord::from_published(a);

    // Zero-copy span extraction: headings & code blocks are slices of ext.body_text (0 heap std::string allocs!)
    auto ext = markdown::extract_for_search_spans(a.body_markdown());

    auto& corpus_term_idx = scratch.corpus_term_idx;
    auto& corpus_accs = scratch.corpus_accs;
    auto& flat_positions = scratch.flat_positions;
    auto& wmap = scratch.wmap;
    auto& tks = scratch.toks;
    int total_toks = 0;
    int corpus_total_len = 0;
    int max_pos_end = 0;
    std::size_t pos_count = 0;

    bool used_wmap = !need_corpus_data;
    auto ingest = [&](std::string_view s, float weight, bool record_corpus, std::uint8_t wire_field) {
        if (s.empty()) return;
        int pos = 0;
        tokenize_text_into(s, false, pos, tks);
        total_toks += pos;
        if (need_corpus_data && record_corpus) corpus_total_len += pos;
        if (need_corpus_data && record_corpus && !used_wmap) {
            for (const auto& tk : tks) {
                std::uint32_t& tidx = corpus_term_idx.emplace_or_get(tk.hash32, std::numeric_limits<std::uint32_t>::max());
                if (tidx == std::numeric_limits<std::uint32_t>::max()) {
                    tidx = static_cast<std::uint32_t>(corpus_accs.size());
                    corpus_accs.push_back(CorpusTermAcc{tk.hash32, 0.0f, 0, 0, 0, 0, 0});
                }
                auto& f = corpus_accs[tidx];
                if (!tk.is_stopword) f.weight += weight;
                if (wire_field == 1) ++f.title_tf;
                else if (wire_field == 4) ++f.body_tf;
                else ++f.meta_tf;
                if (!tk.is_stopword && (wire_field == 1 || wire_field == 4) && f.pos_count < 256) {
                    flat_positions.emplace_back(tidx, CorpusPosition{tk.position, wire_field, tk.width});
                    ++f.pos_count;
                    max_pos_end = std::max(max_pos_end, tk.position + tk.width);
                    ++pos_count;
                }
            }
            return;
        }
        for (const auto& tk : tks) {
            if (!tk.is_stopword) wmap.emplace_or_get(tk.hash32, 0.0f) += weight;
            if (need_corpus_data && record_corpus) {
                std::uint32_t& tidx = corpus_term_idx.emplace_or_get(tk.hash32, std::numeric_limits<std::uint32_t>::max());
                if (tidx == std::numeric_limits<std::uint32_t>::max()) {
                    tidx = static_cast<std::uint32_t>(corpus_accs.size());
                    corpus_accs.push_back(CorpusTermAcc{tk.hash32, 0.0f, 0, 0, 0, 0, 0});
                }
                auto& f = corpus_accs[tidx];
                if (wire_field == 1) ++f.title_tf;
                else if (wire_field == 4) ++f.body_tf;
                else ++f.meta_tf;
                if (!tk.is_stopword && (wire_field == 1 || wire_field == 4) && f.pos_count < 256) {
                    flat_positions.emplace_back(tidx, CorpusPosition{tk.position, wire_field, tk.width});
                    ++f.pos_count;
                    max_pos_end = std::max(max_pos_end, tk.position + tk.width);
                    ++pos_count;
                }
            }
        }
    };

    ingest(a.title(), 4.5f, true, 1);
    ingest(a.summary(), 2.2f, true, 0);
    if (a.category_id > 0) ingest(a.category_name, 3.0f, true, 0);
    for (const auto& t : a.tags) ingest(t.name, 3.0f, true, 0);
    if (!ext.body_text.empty()) {
        int body_pos = 0;
        tokenize_text_into(ext.body_text, false, body_pos, tks);
        if (tks.size() < 32768 || (ext.heading_spans.empty() && ext.code_block_spans.empty())) [[likely]] {
            // Single-pass body + heading + code-block ingestion (exact parity with separate span passes!)
            total_toks += body_pos;
            if (need_corpus_data) corpus_total_len += body_pos;
            std::size_t hi = 0;
            std::size_t ci = 0;
            const std::size_t hn = ext.heading_spans.size();
            const std::size_t cn = ext.code_block_spans.size();
            int extra_pos = 0;
            for (const auto& tk : tks) {
                float w = 1.0f;
                while (hi < hn && static_cast<std::size_t>(ext.heading_spans[hi].offset) + ext.heading_spans[hi].length <= tk.byte_start) {
                    ++hi;
                }
                while (ci < cn && static_cast<std::size_t>(ext.code_block_spans[ci].offset) + ext.code_block_spans[ci].length <= tk.byte_start) {
                    ++ci;
                }
                if (hi < hn && tk.byte_start >= ext.heading_spans[hi].offset &&
                    tk.byte_end <= static_cast<std::size_t>(ext.heading_spans[hi].offset) + ext.heading_spans[hi].length) {
                    w = 3.5f; // 1.0f body + 2.5f heading
                    if (tk.width == 1) ++extra_pos;
                } else if (ci < cn && tk.byte_start >= ext.code_block_spans[ci].offset &&
                           tk.byte_end <= static_cast<std::size_t>(ext.code_block_spans[ci].offset) + ext.code_block_spans[ci].length) {
                    w = 2.4f; // 1.0f body + 1.4f code block
                    if (tk.width == 1) ++extra_pos;
                }
                if (need_corpus_data) {
                    std::uint32_t& tidx = corpus_term_idx.emplace_or_get(tk.hash32, std::numeric_limits<std::uint32_t>::max());
                    if (tidx == std::numeric_limits<std::uint32_t>::max()) {
                        tidx = static_cast<std::uint32_t>(corpus_accs.size());
                        corpus_accs.push_back(CorpusTermAcc{tk.hash32, 0.0f, 0, 0, 0, 0, 0});
                    }
                    auto& f = corpus_accs[tidx];
                    if (!tk.is_stopword) f.weight += w;
                    ++f.body_tf;
                    if (!tk.is_stopword && f.pos_count < 256) {
                        flat_positions.emplace_back(tidx, CorpusPosition{tk.position, 4, tk.width});
                        ++f.pos_count;
                        max_pos_end = std::max(max_pos_end, tk.position + tk.width);
                        ++pos_count;
                    }
                } else if (!tk.is_stopword) {
                    wmap.emplace_or_get(tk.hash32, 0.0f) += w;
                }
            }
            total_toks += extra_pos;
        } else {
            // Giant document >= 32768 tokens: preserve exact per-pass 32768 token cap semantics
            if (!used_wmap) {
                wmap.clear_keep_cap();
                if (wmap.empty()) wmap.reserve(corpus_accs.size() + 64);
                for (const auto& acc : corpus_accs) {
                    if (acc.weight > 0.0f) wmap.emplace_or_get(acc.hash, 0.0f) += acc.weight;
                }
                used_wmap = true;
            }
            for (const auto& h : ext.heading_spans) ingest(ext.slice(h), 2.5f, false, 0);
            for (const auto& c : ext.code_block_spans) ingest(ext.slice(c), 1.4f, false, 0);
            ingest(ext.body_text, 1.0f, true, 4);
        }
    }

    doc->doc_len = static_cast<float>(std::max(1, total_toks));
    if (used_wmap) {
        doc->term_weights.reserve(wmap.size());
        wmap.for_each([&](std::uint32_t h, float w) {
            doc->term_weights.emplace_back(h, w);
        });
    } else {
        doc->term_weights.reserve(corpus_accs.size());
        for (const auto& acc : corpus_accs) {
            if (acc.weight > 0.0f) doc->term_weights.emplace_back(acc.hash, acc.weight);
        }
    }

    if (need_corpus_data) {
        // Bucket flat_positions into a single contiguous reusable slab in O(P) without per-term vector allocations!
        std::uint32_t running_pos = 0;
        for (auto& acc : corpus_accs) {
            acc.pos_cursor = running_pos;
            running_pos += acc.pos_count;
        }
        auto& pos_slab = scratch.pos_slab;
        if (pos_slab.capacity() > 8192 && running_pos <= 2048) std::vector<CorpusPosition>{}.swap(pos_slab);
        pos_slab.resize(running_pos);
        for (const auto& [tidx, cp] : flat_positions) {
            pos_slab[corpus_accs[tidx].pos_cursor++] = cp;
        }

        // Frequencies and positions do not depend on shard membership. Encode
        // each document's posting suffix once; only ID deltas are page-local.
        doc->corpus_terms.reserve(corpus_accs.size());
        auto& encoded = doc->corpus_posting_payload;
        encoded.reserve(corpus_accs.size() * 4 + pos_count * 3);
        for (const auto& acc : corpus_accs) {
            const std::uint32_t pstart = acc.pos_cursor - acc.pos_count;
            auto* pbegin = pos_slab.data() + pstart;
            auto* pend = pos_slab.data() + acc.pos_cursor;
            if (acc.pos_count > 1) {
                std::sort(pbegin, pend);
                pend = std::unique(pbegin, pend);
            }
            const auto unique_n = static_cast<std::uint32_t>(pend - pbegin);
            const auto offset = encoded.size();
            encoded.push_back(quantize_tf(acc.title_tf));
            encoded.push_back(quantize_tf(acc.meta_tf));
            encoded.push_back(quantize_tf(acc.body_tf));
            write_varint(encoded, unique_n);
            int prior_off = 0;
            for (const auto* it = pbegin; it != pend; ++it) {
                write_varint(encoded, static_cast<std::uint32_t>(it->offset - prior_off));
                write_varint(encoded, static_cast<std::uint32_t>(it->width));
                write_varint(encoded, static_cast<std::uint32_t>(it->field));
                prior_off = it->offset;
            }
            // At most 256 positions with three 32-bit varints each.
            doc->corpus_terms.push_back({offset, acc.hash, static_cast<std::uint32_t>(encoded.size() - offset)});
        }
        doc->corpus_doc_length = std::max(1, std::max(corpus_total_len, max_pos_end));
        std::size_t text_bytes = a.title().size() + a.summary().size() +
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
    explicit DenseTermSlots(std::size_t expected_terms = 0) {
        std::size_t cap = 64;
        const std::size_t target = (expected_terms * 4) / 3 + 1;
        while (cap < target && cap < (1uz << 24)) cap <<= 1;
        slots_.resize(cap);
    }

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
    std::vector<Slot> slots_;

    static Slot& locate(std::span<Slot> table, std::uint32_t hash) noexcept {
        const auto mask = table.size() - 1;
        const auto mixed = static_cast<std::uint32_t>(hash * 0x9e3779b1u);
        std::size_t i = (mixed ^ (mixed >> 16)) & mask;
        while (table[i].run_plus_one && table[i].hash != hash) i = (i + 1) & mask;
        return table[i];
    }
};

inline void write_varint_ptr(std::uint8_t*& dst, std::uint32_t v) noexcept {
    while (v >= 0x80u) {
        *dst++ = static_cast<std::uint8_t>((v & 0x7Fu) | 0x80u);
        v >>= 7;
    }
    *dst++ = static_cast<std::uint8_t>(v);
}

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
    std::size_t payload_bytes = 0;
    std::size_t posting_count = 0;
    for (const auto* d : docs) {
        payload_bytes += d->corpus_posting_payload.size();
        posting_count += d->corpus_terms.size();
    }
    const std::size_t est_terms = std::min(posting_count, std::max<std::size_t>(docs.size() * 16, 64));
    DenseTermSlots slots(est_terms);
    std::vector<TermRun> runs;
    runs.reserve(est_terms);
    std::vector<std::uint64_t> ordered_terms;
    ordered_terms.reserve(est_terms);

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
    // 4-pass 8-bit LSD radix sort on unique 32-bit Murmur3 term hashes (O(T) vs O(T log T)).
    if (ordered_terms.size() >= 512) {
        std::array<std::array<std::uint32_t, 256>, 4> hist{};
        for (const std::uint64_t k : ordered_terms) {
            const std::uint32_t h = static_cast<std::uint32_t>(k >> 32);
            ++hist[0][h & 0xFFu];
            ++hist[1][(h >> 8) & 0xFFu];
            ++hist[2][(h >> 16) & 0xFFu];
            ++hist[3][h >> 24];
        }
        std::vector<std::uint64_t> tmp(ordered_terms.size());
        std::uint64_t* src = ordered_terms.data();
        std::uint64_t* dst = tmp.data();
        const std::size_t nt = ordered_terms.size();
        for (int pass = 0; pass < 4; ++pass) {
            auto& h = hist[static_cast<std::size_t>(pass)];
            std::uint32_t sum = 0;
            bool skip = false;
            for (std::uint32_t& c : h) {
                if (c == nt) { skip = true; break; }
                const std::uint32_t prev = sum;
                sum += c;
                c = prev;
            }
            if (skip) continue;
            const int shift = 32 + pass * 8;
            for (std::size_t i = 0; i < nt; ++i) {
                const std::uint64_t k = src[i];
                dst[h[(k >> shift) & 0xFFu]++] = k;
            }
            std::swap(src, dst);
        }
        if (src != ordered_terms.data()) {
            ordered_terms.swap(tmp);
        }
    } else {
        std::ranges::sort(ordered_terms);
    }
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

    // Build strings & dictionaries first so we know exact section offsets and can stream postings
    // directly into pkg (eliminating temporary posting_bytes & term_rows vectors + 1 full-shard memset/memcpy!).
    std::vector<std::uint8_t> strings_blob;
    auto append_str = [&](std::string_view sv) -> std::pair<std::int32_t, std::uint16_t> {
        if (sv.empty()) return {0, 0};
        auto off = static_cast<std::int32_t>(strings_blob.size());
        const auto* ptr = reinterpret_cast<const std::uint8_t*>(sv.data());
        strings_blob.insert(strings_blob.end(), ptr, ptr + sv.size());
        return {off, static_cast<std::uint16_t>(sv.size())};
    };

    std::vector<std::pair<std::int32_t, std::string_view>> cat_entries;
    std::vector<std::pair<std::int32_t, std::string_view>> tag_entries;
    FlatIntMap<std::int32_t, std::uint16_t> cat_seen;
    FlatIntMap<std::int32_t, std::uint16_t> tag_seen;
    cat_seen.reserve(32);
    tag_seen.reserve(64);
    for (const auto* d : docs) {
        if (d->article.category_id > 0 && !cat_seen.contains(d->article.category_id)) {
            cat_seen.emplace(d->article.category_id, 0u);
            cat_entries.emplace_back(d->article.category_id, d->article.category_name);
        }
        for (const auto& t : d->article.tags) {
            if (!tag_seen.contains(t.id)) {
                tag_seen.emplace(t.id, 0u);
                tag_entries.emplace_back(t.id, t.name);
            }
        }
    }
    std::ranges::sort(cat_entries, {}, &std::pair<std::int32_t, std::string_view>::first);
    std::ranges::sort(tag_entries, {}, &std::pair<std::int32_t, std::string_view>::first);

    struct DictEntry {
        std::int32_t id;
        std::pair<std::int32_t, std::uint16_t> slice;
    };
    std::vector<DictEntry> categories;
    categories.reserve(cat_entries.size());
    FlatIntMap<std::int32_t, std::uint16_t> cat_idx;
    cat_idx.reserve(cat_entries.size());
    for (const auto& [cid, cname] : cat_entries) {
        cat_idx.emplace(cid, static_cast<std::uint16_t>(categories.size()));
        categories.push_back(DictEntry{cid, append_str(cname)});
    }

    std::vector<DictEntry> tags;
    tags.reserve(tag_entries.size());
    FlatIntMap<std::int32_t, std::uint16_t> tag_idx;
    tag_idx.reserve(tag_entries.size());
    for (const auto& [tid, tname] : tag_entries) {
        tag_idx.emplace(tid, static_cast<std::uint16_t>(tags.size()));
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
        doc_slices[i] = DocSlices{append_str(a.title()), append_str(a.summary())};
        for (const auto& t : a.tags) tag_refs.push_back(tag_idx[t.id]);
        sum_doc_len += static_cast<double>(docs[i]->corpus_doc_length);
    }

    auto varint_len = [](std::uint32_t v) noexcept -> std::size_t {
        if (v < (1u << 7)) return 1u;
        if (v < (1u << 14)) return 2u;
        if (v < (1u << 21)) return 3u;
        if (v < (1u << 28)) return 4u;
        return 5u;
    };
    std::size_t posting_total_bytes = payload_bytes;
    for (const auto key : ordered_terms) {
        const auto& run = runs[static_cast<std::uint32_t>(key)];
        const auto plist = std::span(postings).subspan(run.cursor - run.count, run.count);
        posting_total_bytes += varint_len(static_cast<std::uint32_t>(plist.size()));
        std::int32_t prev_id = 0;
        for (const auto& p : plist) {
            posting_total_bytes += varint_len(static_cast<std::uint32_t>(p.article_id - prev_id));
            prev_id = p.article_id;
        }
    }

    const std::size_t term_count = ordered_terms.size();
    const std::size_t term_start = layouts::SearchShardHeaderSize;
    const std::size_t doc_start = align8(term_start + term_count * layouts::SearchTermRecordSize);
    const std::size_t cat_start = align8(doc_start + docs.size() * layouts::SearchDocumentRecordSize);
    const std::size_t tag_start = align8(cat_start + categories.size() * layouts::SearchDictionaryRecordSize);
    const std::size_t tag_ref_start = align8(tag_start + tags.size() * layouts::SearchDictionaryRecordSize);
    const std::size_t string_start = align8(tag_ref_start + tag_refs.size() * 2);
    const std::size_t posting_start = align8(string_start + strings_blob.size());
    const std::size_t shard_size = posting_start + posting_total_bytes;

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
        static_cast<std::int32_t>(term_count),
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
        static_cast<std::int32_t>(posting_total_bytes),
    };
    for (std::size_t i = 0; i < hdr_fields.size(); ++i) {
        write_i32_le(shard + i * 4, hdr_fields[i]);
    }
    float avgdl = docs.empty() ? 1.0f : static_cast<float>(sum_doc_len / static_cast<double>(docs.size()));
    write_u32_le(shard + 68, std::bit_cast<std::uint32_t>(avgdl));

    // Lazy stack IDF LUT (exact double->float formula; eliminates >99% of std::log calls).
    std::array<float, 257> idf_lut;
    idf_lut.fill(-1.0f);
    const double n_docs_d = static_cast<double>(docs.size());

    // Stream postings directly into pkg + write 20B SearchTermRecord in-place in a single pass.
    std::uint8_t* const pbase = shard + posting_start;
    std::uint8_t* pcur = pbase;
    for (std::size_t ti = 0; ti < term_count; ++ti) {
        const auto key = ordered_terms[ti];
        const auto hash = static_cast<std::uint32_t>(key >> 32);
        const auto& run = runs[static_cast<std::uint32_t>(key)];
        const auto plist = std::span(postings).subspan(run.cursor - run.count, run.count);
        const auto start = static_cast<std::int32_t>(pcur - pbase);
        const std::size_t df = plist.size();
        write_varint_ptr(pcur, static_cast<std::uint32_t>(df));
        std::int32_t prev_id = 0;
        bool has_pos = false;
        for (const auto& p : plist) {
            write_varint_ptr(pcur, static_cast<std::uint32_t>(p.article_id - prev_id));
            prev_id = p.article_id;
            std::memcpy(pcur, p.payload, p.size);
            pcur += p.size;
            // The position-count varint starts immediately after the three
            // frequency bytes. Its first byte is zero only for count zero.
            has_pos |= p.payload[3] != 0;
        }
        float idf = 0.0f;
        if (df < idf_lut.size()) {
            idf = idf_lut[df];
            if (idf < 0.0f) {
                idf = static_cast<float>(std::log(1.0 + (n_docs_d - static_cast<double>(df) + 0.5) /
                                                        (static_cast<double>(df) + 0.5)));
                idf_lut[df] = idf;
            }
        } else {
            idf = static_cast<float>(std::log(1.0 + (n_docs_d - static_cast<double>(df) + 0.5) /
                                                    (static_cast<double>(df) + 0.5)));
        }
        std::uint8_t* r = shard + term_start + ti * layouts::SearchTermRecordSize;
        write_u32_le(r + 0, hash);
        write_u32_le(r + 4, std::bit_cast<std::uint32_t>(idf));
        write_i32_le(r + 8, start);
        write_i32_le(r + 12, static_cast<std::int32_t>(pcur - pbase) - start);
        write_i32_le(r + 16, has_pos ? 1 : 0);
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
    return pkg;
}

// =============================================================================
// Block-Max WAND 64-Doc Skip Block Inverted Segment (SoA LSM immutable segment)
// =============================================================================
constexpr std::size_t kBlockDocs = 64;
constexpr double kBm25K1 = 1.2;
constexpr double kBm25B = 0.75;

struct TermPostingsBlock {
    std::uint32_t posting_offset = 0;
    std::uint32_t posting_count = 0;
    std::uint32_t block_offset = 0;
    float max_tf_norm = 0.0f;
};

[[nodiscard]] inline std::pair<std::uint64_t, std::uint64_t> hash_doc_taxonomy_128(
    std::string_view category_name,
    std::span<const ArticleTag> tags) noexcept {
    if (category_name.empty() && tags.empty()) return {0ULL, 0ULL};
    std::uint64_t h0 = 0x9E3779B97F4A7C15ULL ^ (static_cast<std::uint64_t>(category_name.size()) << 32) ^ tags.size();
    std::uint64_t h1 = 0xBF58476D1CE4E5B9ULL ^ (static_cast<std::uint64_t>(tags.size()) << 32) ^ category_name.size();
    auto mix_bytes = [&](const char* p, std::size_t n) noexcept {
        std::size_t i = 0;
        while (i + 8 <= n) {
            std::uint64_t w;
            std::memcpy(&w, p + i, 8);
            h0 = (h0 ^ w) * 0x94D049BB133111EBULL;
            h1 = std::rotl(h1 ^ w, 27) * 0xBF58476D1CE4E5B9ULL;
            i += 8;
        }
        if (i < n) {
            std::uint64_t w = 0;
            std::memcpy(&w, p + i, n - i);
            h0 = (h0 ^ w) * 0x94D049BB133111EBULL;
            h1 = std::rotl(h1 ^ w, 27) * 0xBF58476D1CE4E5B9ULL;
        }
        h0 ^= (h0 >> 31) ^ n;
        h1 ^= (h1 >> 29) ^ (n * 0x9E3779B97F4A7C15ULL);
    };
    if (!category_name.empty()) mix_bytes(category_name.data(), category_name.size());
    for (const auto& t : tags) {
        const std::uint64_t tid = static_cast<std::uint64_t>(static_cast<std::uint32_t>(t.id));
        h0 = (h0 ^ tid) * 0x94D049BB133111EBULL;
        h1 = std::rotl(h1 ^ (tid * 0x9E3779B97F4A7C15ULL), 19) * 0xBF58476D1CE4E5B9ULL;
        mix_bytes(t.name.data(), t.name.size());
    }
    return {h0 ^ (h0 >> 33), h1 ^ (h1 >> 31)};
}

// Compact 64-byte contiguous per-doc metadata for sequential L1/L2 incremental LSM classification
// (eliminates pointer-chasing 1,500+ scattered AnalyzedDoc heap nodes on warm rebuilds — including tagged docs!).
struct DocQuickMeta {
    std::int32_t id = 0;
    std::int32_t category_id = 0;
    std::int64_t revision = 0;
    std::int64_t published_generation = 0;
    std::int64_t published_at_ms = 0;
    const PublishedRevisionText* revision_text_ptr = nullptr;
    float doc_len = 1.0f;
    std::uint16_t tag_count = 0;
    std::uint8_t cat_len = 0;
    std::uint8_t has_corpus = 0;
    std::uint64_t tax_h0 = 0;
    std::uint64_t tax_h1 = 0;

    [[nodiscard]] static DocQuickMeta from_doc(const AnalyzedDoc& d) noexcept {
        DocQuickMeta m;
        m.id = d.article.id;
        m.category_id = d.article.category_id;
        m.revision = d.article.revision;
        m.published_generation = d.article.published_generation;
        m.published_at_ms = d.article.published_at_ms;
        m.revision_text_ptr = d.article.revision_text.get();
        m.doc_len = d.doc_len;
        m.tag_count = static_cast<std::uint16_t>(std::min<std::size_t>(d.article.tags.size(), 65535u));
        const std::size_t cl = d.article.category_name.size();
        m.cat_len = static_cast<std::uint8_t>(std::min<std::size_t>(cl, 255u));
        m.has_corpus = d.has_corpus ? 1u : 0u;
        const auto [th0, th1] = hash_doc_taxonomy_128(d.article.category_name, d.article.tags);
        m.tax_h0 = th0;
        m.tax_h1 = th1;
        return m;
    }
};
static_assert(sizeof(DocQuickMeta) == 64);

struct SearchSegment {
    std::vector<std::shared_ptr<const AnalyzedDoc>> docs;
    std::vector<const AnalyzedDoc*> doc_ptrs;
    std::vector<DocQuickMeta> doc_meta;
    FlatU32Map<TermPostingsBlock> postings;
    // Structure-of-Arrays postings & skip blocks (16 doc IDs per 64B cache line!)
    std::vector<std::uint32_t> posting_doc_ids;
    std::vector<float> posting_tf_norms; // precomputed ((tf * (k1+1)) / (tf + k1*(1 - b + b*(dl/avgdl))))
    std::vector<std::uint32_t> block_max_docs;
    std::vector<float> block_max_tf_norms;
    float built_avgdl = 1.0f;
    bool docs_in_latest_order = false;

    static inline constexpr std::uint32_t kZeroDocId = 0u;

    [[nodiscard]] std::span<const std::uint32_t> term_doc_ids(const TermPostingsBlock& term) const noexcept {
        if (posting_doc_ids.empty()) return std::span<const std::uint32_t>(&kZeroDocId, term.posting_count);
        return std::span(posting_doc_ids).subspan(term.posting_offset, term.posting_count);
    }

    [[nodiscard]] std::span<const float> term_tf_norms(const TermPostingsBlock& term) const noexcept {
        if (posting_tf_norms.empty()) return std::span<const float>(&term.max_tf_norm, term.posting_count);
        return std::span(posting_tf_norms).subspan(term.posting_offset, term.posting_count);
    }

    [[nodiscard]] std::size_t term_block_count(const TermPostingsBlock& term) const noexcept {
        return (term.posting_count + kBlockDocs - 1) / kBlockDocs;
    }
};

struct LiveSegmentRef {
    std::shared_ptr<const SearchSegment> seg;
    std::vector<std::uint64_t> alive_bits; // 64-bit word tombstone bitset (1 = live, 0 = dead)
    std::size_t live_count = 0;

    [[nodiscard]] inline bool is_alive(std::uint32_t local_doc) const noexcept {
        return ((alive_bits[local_doc >> 6] >> (local_doc & 63u)) & 1ULL) != 0ULL;
    }

    [[nodiscard]] inline std::uint32_t count_alive_inclusive(std::uint32_t lo, std::uint32_t hi) const noexcept {
        const std::size_t w0 = lo >> 6;
        const std::size_t w1 = hi >> 6;
        const std::uint64_t mask0 = ~0ULL << (lo & 63u);
        const std::uint64_t mask1 = ~0ULL >> (63u - (hi & 63u));
        if (w0 == w1) {
            return static_cast<std::uint32_t>(std::popcount(alive_bits[w0] & (mask0 & mask1)));
        }
        std::uint32_t cnt = static_cast<std::uint32_t>(std::popcount(alive_bits[w0] & mask0)) +
                            static_cast<std::uint32_t>(std::popcount(alive_bits[w1] & mask1));
        for (std::size_t w = w0 + 1; w < w1; ++w) {
            cnt += static_cast<std::uint32_t>(std::popcount(alive_bits[w]));
        }
        return cnt;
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
    seg->doc_ptrs.resize(seg->docs.size());
    seg->doc_meta.resize(seg->docs.size());
    for (std::size_t i = 0; i < seg->docs.size(); ++i) {
        const AnalyzedDoc* d = seg->docs[i].get();
        seg->doc_ptrs[i] = d;
        seg->doc_meta[i] = DocQuickMeta::from_doc(*d);
    }
    seg->built_avgdl = std::max(1.0f, global_avgdl);
    // Local document IDs follow input order, which may differ from publication order.
    seg->docs_in_latest_order = std::ranges::is_sorted(seg->doc_ptrs, std::greater<>{}, [](const AnalyzedDoc* doc) {
        return std::pair(doc->article.published_at_ms, doc->article.id);
    });

    // Compact 1-doc delta segment path: every term maps solely to local doc 0 with tf_norm == max_tf_norm,
    // eliminating all 4 posting/block-max heap vectors, DenseTermSlots, and posting_runs!
    if (seg->doc_ptrs.size() == 1) {
        const auto& d = *seg->doc_ptrs[0];
        const std::size_t n_terms = d.term_weights.size();
        seg->postings.reserve(n_terms);
        const double norm = kBm25K1 * (1.0 - kBm25B + kBm25B * (static_cast<double>(d.doc_len) / static_cast<double>(seg->built_avgdl)));
        for (std::size_t i = 0; i < n_terms; ++i) {
            const auto [term_h, tf] = d.term_weights[i];
            const float tf_factor = static_cast<float>((static_cast<double>(tf) * (kBm25K1 + 1.0)) / (static_cast<double>(tf) + norm));
            seg->postings.insert_or_assign(term_h, TermPostingsBlock{
                .posting_offset = 0u,
                .posting_count = 1u,
                .block_offset = 0u,
                .max_tf_norm = tf_factor,
            });
        }
        return seg;
    }

    std::size_t total_postings = 0;
    for (const AnalyzedDoc* doc : seg->doc_ptrs) total_postings += doc->term_weights.size();
    std::vector<std::uint32_t> posting_runs;
    posting_runs.reserve(total_postings);
    struct TermRun {
        TermPostingsBlock term;
        std::uint32_t hash;
    };
    const std::size_t est_seg_terms = std::min(total_postings, std::max<std::size_t>(seg->doc_ptrs.size() * 24, 64));
    std::vector<TermRun> terms;
    terms.reserve(est_seg_terms);
    {
        DenseTermSlots slots(est_seg_terms);
        for (const AnalyzedDoc* doc : seg->doc_ptrs) {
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
    seg->posting_doc_ids.resize(total_postings);
    seg->posting_tf_norms.resize(total_postings);
    seg->block_max_docs.resize(block_offset);
    seg->block_max_tf_norms.resize(block_offset);

    // Scatter in input document order using the recorded run IDs. This keeps
    // both each term's postings and block-max metadata in contiguous SoA storage.
    auto run_id = posting_runs.begin();
    for (std::uint32_t local_idx = 0; local_idx < static_cast<std::uint32_t>(seg->doc_ptrs.size()); ++local_idx) {
        const auto& d = *seg->doc_ptrs[local_idx];
        const float norm_f = static_cast<float>(kBm25K1) *
            (1.0f - static_cast<float>(kBm25B) + static_cast<float>(kBm25B) * (static_cast<float>(d.doc_len) / seg->built_avgdl));
        constexpr float k1_plus_1_f = static_cast<float>(kBm25K1 + 1.0);
        for (const auto& [_, tf] : d.term_weights) {
            const float tf_f = static_cast<float>(tf);
            const float tf_factor = (tf_f * k1_plus_1_f) / (tf_f + norm_f);
            auto& term = terms[*run_id++].term;
            const std::uint32_t dst = term.posting_offset++;
            seg->posting_doc_ids[dst] = local_idx;
            seg->posting_tf_norms[dst] = tf_factor;
        }
    }

    seg->postings.reserve(terms.size());
    for (auto& [term, hash] : terms) {
        term.posting_offset -= term.posting_count;
        const auto doc_ids = seg->term_doc_ids(term);
        const auto tf_norms = seg->term_tf_norms(term);
        std::uint32_t* bmax_doc = seg->block_max_docs.data() + term.block_offset;
        float* bmax_tf = seg->block_max_tf_norms.data() + term.block_offset;
        for (std::size_t start = 0; start < doc_ids.size(); start += kBlockDocs) {
            const auto end = std::min(doc_ids.size(), start + kBlockDocs);
            float block_max = 0.0f;
            for (std::size_t k = start; k < end; ++k) {
                if (tf_norms[k] > block_max) block_max = tf_norms[k];
            }
            if (block_max > term.max_tf_norm) term.max_tf_norm = block_max;
            *bmax_doc++ = doc_ids[end - 1];
            *bmax_tf++ = block_max;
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

struct AsciiQueryFilter {
    std::uint64_t first_mask = 0;
    std::uint64_t len_mask = 0;
    bool enabled = false;
};

[[nodiscard]] constexpr std::uint64_t ascii_word_bit(std::uint8_t folded_ch) noexcept {
    if (folded_ch >= 'a') return 1ULL << (10u + static_cast<unsigned>(folded_ch - 'a'));
    return 1ULL << static_cast<unsigned>(folded_ch - '0');
}

[[nodiscard]] constexpr std::uint64_t ascii_len_bit(std::size_t wlen) noexcept {
    return (wlen < 64u) ? (1ULL << static_cast<unsigned>(wlen)) : 1ULL;
}

[[nodiscard]] inline bool query_hashes_contains(std::span<const std::uint32_t> qhashes, std::uint32_t h) noexcept {
    for (std::uint32_t q : qhashes) {
        if (q == h) return true;
    }
    return false;
}

// Trivial POD byte-range (uninitialized on stack -> eliminates 20 KiB/query _bzero overhead!)
struct ByteRange {
    std::uint32_t start;
    std::uint32_t end;
};

[[gnu::noinline]] void populate_utf16_highlights_slow(
    std::string_view snippet,
    std::span<const ByteRange> merged,
    SmallHighlights& dst) noexcept {
    std::array<std::int32_t, 336> byte_to_u16;
    byte_to_u16.fill(-1);
    std::size_t bi = 0;
    std::int32_t u16 = 0;
    while (bi < snippet.size()) {
        byte_to_u16[bi] = u16;
        const auto b = static_cast<std::uint8_t>(snippet[bi]);
        if (b < 0x80) { bi += 1; u16 += 1; }
        else if ((b & 0xE0) == 0xC0) { bi += 2; u16 += 1; }
        else if ((b & 0xF0) == 0xE0) { bi += 3; u16 += 1; }
        else { bi += 4; u16 += 2; }
    }
    byte_to_u16[snippet.size()] = u16;
    for (const auto [rs, re] : merged) {
        if (dst.size() >= wire::limits::PublicSearchMaxHighlights) break;
        if (rs < byte_to_u16.size() && re < byte_to_u16.size()) {
            const std::int32_t us = byte_to_u16[rs];
            const std::int32_t ue = byte_to_u16[re];
            if (us >= 0 && ue > us) {
                dst.push_back(wire::PublicSearchHighlight{us, ue});
            }
        }
    }
}

[[gnu::noinline]] bool try_extract_field_utf8_slow(
    std::string_view src,
    wire::PublicSearchSnippetField fkind,
    std::span<const std::uint32_t> query_hashes,
    SearchHit& dst_hit) {
    constexpr std::size_t window_bytes = 320;
    const auto window_start = [](std::size_t first) noexcept { return first > 80 ? first - 80 : 0; };

    ByteRange stack_matched[64];
    std::size_t match_n = 0;
    std::vector<ByteRange> overflow_matched;
    auto record_match = [&](std::size_t bs, std::size_t be) {
        const ByteRange br{static_cast<std::uint32_t>(bs), static_cast<std::uint32_t>(be)};
        if (match_n < 64 && overflow_matched.empty()) [[likely]] {
            stack_matched[match_n++] = br;
        } else {
            if (overflow_matched.empty()) overflow_matched.assign(stack_matched, stack_matched + 64);
            overflow_matched.push_back(br);
        }
    };

    std::size_t scan_end = src.size();
    stream_utf8_tokens(src, false, [&](std::uint32_t h32, std::size_t bs, std::size_t be) -> bool {
        if (bs >= scan_end) return false;
        if (be > bs && query_hashes_contains(query_hashes, h32)) {
            if (match_n == 0) {
                std::size_t ws = window_start(bs);
                while (ws > 0 && (static_cast<std::uint8_t>(src[ws]) & 0xC0u) == 0x80u) --ws;
                scan_end = std::min(src.size(), ws + window_bytes + 16);
            }
            record_match(bs, be);
        }
        return true;
    });

    std::span<ByteRange> matched = overflow_matched.empty()
        ? std::span<ByteRange>(stack_matched, match_n)
        : std::span<ByteRange>(overflow_matched);
    if (matched.empty()) return false;
    if (matched.size() > 1) {
        std::sort(matched.begin(), matched.end(), [](const ByteRange& a, const ByteRange& b) noexcept {
            return (a.start != b.start) ? (a.start < b.start) : (a.end < b.end);
        });
    }

    std::size_t win_start = window_start(matched[0].start);
    while (win_start > 0 && (static_cast<std::uint8_t>(src[win_start]) & 0xC0u) == 0x80u) --win_start;
    std::size_t win_end = std::min(src.size(), win_start + window_bytes);
    while (win_end > win_start && win_end < src.size() && (static_cast<std::uint8_t>(src[win_end]) & 0xC0u) == 0x80u) --win_end;

    ByteRange merged[64];
    std::size_t merged_n = 0;
    for (const auto [ms, me] : matched) {
        if (ms < win_start || me > win_end) continue;
        const std::uint32_t rs = static_cast<std::uint32_t>(ms - win_start);
        const std::uint32_t re = static_cast<std::uint32_t>(me - win_start);
        if (merged_n == 0 || rs > merged[merged_n - 1].end) {
            if (merged_n < 64) merged[merged_n++] = {rs, re};
        } else {
            merged[merged_n - 1].end = std::max(merged[merged_n - 1].end, re);
        }
    }
    if (merged_n == 0) return false;

    const std::size_t win_len = win_end - win_start;
    const char* sptr = src.data() + win_start;
    dst_hit.snippet.resize_and_overwrite(win_len, [sptr](char* dptr, std::size_t n) noexcept {
        for (std::size_t ci = 0; ci < n; ++ci) {
            const char ch = sptr[ci];
            dptr[ci] = (ch == '\r' || ch == '\n' || ch == '\t' || ch == '\0') ? ' ' : ch;
        }
        return n;
    });
    dst_hit.highlights.clear();
    populate_utf16_highlights_slow(dst_hit.snippet, std::span<const ByteRange>(merged, merged_n), dst_hit.highlights);
    if (dst_hit.highlights.empty()) {
        dst_hit.snippet.clear();
        return false;
    }
    dst_hit.snippet_field = fkind;
    return true;
}

inline bool try_extract_field_into(
    std::string_view src,
    wire::PublicSearchSnippetField fkind,
    std::span<const std::uint32_t> query_hashes,
    const AsciiQueryFilter& qfilter,
    SearchHit& dst_hit) {
    if (src.empty()) return false;

    constexpr std::size_t window_bytes = 320;
    const auto window_start = [](std::size_t first) noexcept { return first > 80 ? first - 80 : 0; };

    // Single-pass ASCII word-scanner + inline non-ASCII bailout (eliminates upfront full-field is_pure_ascii_swar pass!).
    ByteRange stack_matched[64];
    std::size_t match_n = 0;
    const auto* const p = reinterpret_cast<const std::uint8_t*>(src.data());
    const std::size_t n = src.size();
    std::size_t i = 0;
    std::size_t scan_end = n;
    while (i < scan_end) {
        const std::uint8_t raw0 = p[i];
        if (raw0 >= 0x80u) [[unlikely]] {
            return try_extract_field_utf8_slow(src, fkind, query_hashes, dst_hit);
        }
        const std::uint8_t fc = AsciiWordFoldLut[raw0];
        if (fc == 0) { ++i; continue; }
        const std::size_t start = i;
        if (qfilter.enabled && ((qfilter.first_mask & ascii_word_bit(fc)) == 0ULL)) {
            const std::size_t wlim = std::min(n, start + 128);
            ++i;
            while (i < wlim) {
                const std::uint8_t lc = AsciiWordFoldLut[p[i]];
                if (lc == 0) break;
                if (lc == 0xFFu) [[unlikely]] {
                    return try_extract_field_utf8_slow(src, fkind, query_hashes, dst_hit);
                }
                ++i;
            }
            continue;
        }
        std::uint32_t h = 0;
        std::uint32_t word4 = fc;
        std::size_t wlen = 1;
        ++i;
        while (i < n && wlen < 128) {
            const std::uint8_t lc = AsciiWordFoldLut[p[i]];
            if (lc == 0) break;
            if (lc == 0xFFu) [[unlikely]] {
                return try_extract_field_utf8_slow(src, fkind, query_hashes, dst_hit);
            }
            word4 |= static_cast<std::uint32_t>(lc) << ((wlen & 3u) * 8u);
            ++wlen;
            if ((wlen & 3u) == 0u) {
                h = std::rotl(h ^ murmur3_mix(word4), 13) * 5u + 0xe6546b64u;
                word4 = 0;
            }
            ++i;
        }
        if (!qfilter.enabled || ((qfilter.len_mask & ascii_len_bit(wlen)) != 0ULL)) {
            h ^= murmur3_mix(word4) ^ static_cast<std::uint32_t>(wlen);
            h = (h ^ (h >> 16)) * 0x85ebca6bu;
            h = (h ^ (h >> 13)) * 0xc2b2ae35u;
            h ^= (h >> 16);
            if (query_hashes_contains(query_hashes, h)) {
                if (match_n == 0) scan_end = std::min(n, window_start(start) + window_bytes);
                if (match_n < 64) {
                    stack_matched[match_n++] = {static_cast<std::uint32_t>(start), static_cast<std::uint32_t>(i)};
                }
            }
        }
    }

    if (match_n == 0) return false;
    const std::size_t win_start = window_start(stack_matched[0].start);
    const std::size_t win_end = std::min(n, win_start + window_bytes);
    if (win_end < n && (p[win_end] & 0xC0u) == 0x80u) [[unlikely]] {
        return try_extract_field_utf8_slow(src, fkind, query_hashes, dst_hit);
    }

    dst_hit.highlights.clear();
    for (std::size_t mi = 0; mi < match_n; ++mi) {
        const auto [ms, me] = stack_matched[mi];
        if (ms < win_start || me > win_end) continue;
        const std::int32_t rs = static_cast<std::int32_t>(ms - win_start);
        const std::int32_t re = static_cast<std::int32_t>(me - win_start);
        if (re <= rs) continue;
        if (!dst_hit.highlights.empty() && rs <= dst_hit.highlights[dst_hit.highlights.size() - 1].end) {
            auto& prev = dst_hit.highlights[dst_hit.highlights.size() - 1];
            if (re > prev.end) prev.end = re;
        } else if (dst_hit.highlights.size() < wire::limits::PublicSearchMaxHighlights) {
            dst_hit.highlights.push_back(wire::PublicSearchHighlight{rs, re});
        }
    }
    if (dst_hit.highlights.empty()) return false;

    const std::size_t win_len = win_end - win_start;
    const char* const sptr = src.data() + win_start;
    dst_hit.snippet.resize_and_overwrite(win_len, [sptr](char* dptr, std::size_t len) noexcept {
        std::size_t ci = 0;
#if defined(__aarch64__) || defined(__ARM_NEON)
        const uint8x16_t v_cr = vdupq_n_u8('\r');
        const uint8x16_t v_lf = vdupq_n_u8('\n');
        const uint8x16_t v_tb = vdupq_n_u8('\t');
        const uint8x16_t v_nu = vdupq_n_u8('\0');
        const uint8x16_t v_sp = vdupq_n_u8(' ');
        for (; ci + 16 <= len; ci += 16) {
            const uint8x16_t v = vld1q_u8(reinterpret_cast<const std::uint8_t*>(sptr + ci));
            const uint8x16_t m = vorrq_u8(vorrq_u8(vceqq_u8(v, v_cr), vceqq_u8(v, v_lf)),
                                          vorrq_u8(vceqq_u8(v, v_tb), vceqq_u8(v, v_nu)));
            vst1q_u8(reinterpret_cast<std::uint8_t*>(dptr + ci), vbslq_u8(m, v_sp, v));
        }
#elif defined(__SSE2__) || defined(__x86_64__) || defined(_M_X64)
        if (len >= 32 && fsus::detail::has_avx2()) {
            [&]() __attribute__((target("avx2"))) {
                for (; ci + 32 <= len; ci += 32) {
                    const auto v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(sptr + ci));
                    const auto m = _mm256_cmpeq_epi8(v, _mm256_set1_epi8('\r')) | _mm256_cmpeq_epi8(v, _mm256_set1_epi8('\n'))
                                 | _mm256_cmpeq_epi8(v, _mm256_set1_epi8('\t')) | _mm256_cmpeq_epi8(v, _mm256_setzero_si256());
                    _mm256_storeu_si256(reinterpret_cast<__m256i*>(dptr + ci), _mm256_blendv_epi8(v, _mm256_set1_epi8(' '), m));
                }
            }();
        }
        const __m128i v_cr = _mm_set1_epi8('\r');
        const __m128i v_lf = _mm_set1_epi8('\n');
        const __m128i v_tb = _mm_set1_epi8('\t');
        const __m128i v_nu = _mm_setzero_si128();
        const __m128i v_sp = _mm_set1_epi8(' ');
        for (; ci + 16 <= len; ci += 16) {
            const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(sptr + ci));
            const __m128i m = _mm_or_si128(_mm_or_si128(_mm_cmpeq_epi8(v, v_cr), _mm_cmpeq_epi8(v, v_lf)),
                                           _mm_or_si128(_mm_cmpeq_epi8(v, v_tb), _mm_cmpeq_epi8(v, v_nu)));
            const __m128i outv = _mm_or_si128(_mm_and_si128(m, v_sp), _mm_andnot_si128(m, v));
            _mm_storeu_si128(reinterpret_cast<__m128i*>(dptr + ci), outv);
        }
#endif
        for (; ci < len; ++ci) {
            const char ch = sptr[ci];
            dptr[ci] = (ch == '\r' || ch == '\n' || ch == '\t' || ch == '\0') ? ' ' : ch;
        }
        return len;
    });
    dst_hit.snippet_field = fkind;
    return true;
}

inline void extract_snippet_and_highlights_into(
    const SearchDocRecord& a,
    std::string_view plain_body,
    std::span<const std::uint32_t> query_hashes,
    const AsciiQueryFilter& qfilter,
    SearchHit& dst_hit) {
    if (try_extract_field_into(a.summary(), wire::PublicSearchSnippetField::Summary, query_hashes, qfilter, dst_hit)) return;
    if (try_extract_field_into(plain_body, wire::PublicSearchSnippetField::Body, query_hashes, qfilter, dst_hit)) return;
    (void)try_extract_field_into(a.title(), wire::PublicSearchSnippetField::Title, query_hashes, qfilter, dst_hit);
}

// =============================================================================
// 16-Shard Wait-Free RCU Read + Bounded LRU + SingleFlight Search Result Cache
// (512 entries / 8 MiB): zero-lock wait-free hits on reactor & worker threads!
// =============================================================================
struct BoundedSearchFrameCache {
    using Frame = PublicSearchEngine::CachedFrame;
    static constexpr std::size_t NumShards = 16;
    static constexpr std::size_t MaxEntries = 512;
    static constexpr std::size_t MaxBytes = 8 * 1024 * 1024;
    static constexpr std::size_t MaxEntriesPerShard = MaxEntries / NumShards;
    static constexpr std::size_t MaxBytesPerShard = MaxBytes / NumShards;

    struct LruNode {
        std::size_t hash = 0;
        std::shared_ptr<const std::string> key;
        std::shared_ptr<const Frame> value;
        std::size_t retained_bytes = 0;
    };

    struct PublishedEntry {
        std::shared_ptr<const std::string> key;
        std::shared_ptr<const Frame> value;
    };

    struct ShardSnap {
        alignas(64) std::array<std::size_t, MaxEntriesPerShard> hashes{};
        std::size_t count = 0;
        std::array<PublishedEntry, MaxEntriesPerShard> entries{};
    };

    struct InFlight {
        std::mutex mu;
        std::condition_variable cv;
        bool done = false;
        std::shared_ptr<const Frame> value;
        std::exception_ptr err;
    };

    struct alignas(kCacheLine) Shard {
        WaitFreeStripedRcu<ShardSnap, 16, 8> rcu;
        FastParkingMutex mu;
        std::list<LruNode> lru;
        std::unordered_map<std::string_view, std::list<LruNode>::iterator, TransparentStringHash, std::equal_to<>> index;
        std::unordered_map<std::string, std::shared_ptr<InFlight>, TransparentStringHash, std::equal_to<>> pending;
        std::size_t total_bytes = 0;
    };

    std::array<Shard, NumShards> shards_{};

    static void evict_oldest(Shard& sh) {
        auto& victim = sh.lru.back();
        sh.total_bytes -= victim.retained_bytes;
        sh.index.erase(std::string_view(*victim.key));
        sh.lru.pop_back();
    }

    static void publish_snapshot_locked(Shard& sh) {
        auto snap = std::make_shared<ShardSnap>();
        std::size_t n = 0;
        for (const auto& node : sh.lru) {
            if (n >= MaxEntriesPerShard) break;
            snap->hashes[n] = node.hash;
            snap->entries[n] = PublishedEntry{node.key, node.value};
            ++n;
        }
        snap->count = n;
        sh.rcu.store(std::move(snap));
    }

    [[nodiscard]] static std::shared_ptr<const Frame> lookup_waitfree(
        const Shard& sh, std::size_t h, std::string_view key) noexcept {
        auto g = sh.rcu.read_guard();
        const auto* snap = g.get();
        if (!snap) return nullptr;
        const std::size_t n = snap->count;
        for (std::size_t i = 0; i < n; ++i) {
            if (snap->hashes[i] == h && *snap->entries[i].key == key) [[likely]] {
                return snap->entries[i].value;
            }
        }
        return nullptr;
    }

    bool charge_gzip(std::string_view key, const Frame& frame, std::size_t capacity) {
        if (capacity > MaxBytesPerShard - frame.raw.capacity()) return false;
        const std::size_t h = std::hash<std::string_view>{}(key);
        Shard& sh = shards_[h & (NumShards - 1)];
        std::lock_guard lk(sh.mu);
        const auto found = sh.index.find(key);
        if (found == sh.index.end() || found->second->value.get() != &frame) {
            return false;
        }
        const auto entry = found->second;
        sh.lru.splice(sh.lru.begin(), sh.lru, entry);
        bool evicted = false;
        while (sh.total_bytes + capacity > MaxBytesPerShard) {
            evict_oldest(sh);
            evicted = true;
        }
        entry->retained_bytes += capacity;
        sh.total_bytes += capacity;
        if (evicted) publish_snapshot_locked(sh);
        return true;
    }

    std::shared_ptr<const Frame> try_get_nonblocking(std::string_view key) noexcept {
        const std::size_t h = std::hash<std::string_view>{}(key);
        return lookup_waitfree(shards_[h & (NumShards - 1)], h, key);
    }

    [[nodiscard]] const Frame* borrow_frame_nonblocking(std::string_view key, RcuBorrowPin& pin) noexcept {
        const std::size_t h = std::hash<std::string_view>{}(key);
        const Shard& sh = shards_[h & (NumShards - 1)];
        auto g = sh.rcu.read_guard();
        const auto* snap = g.get();
        if (!snap) return nullptr;
        const std::size_t n = snap->count;
        for (std::size_t i = 0; i < n; ++i) {
            if (snap->hashes[i] == h && *snap->entries[i].key == key) [[likely]] {
                pin = g.detach_pin();
                return snap->entries[i].value.get();
            }
        }
        return nullptr;
    }

    template <typename ComputeFn>
    std::shared_ptr<const Frame> get_or_compute(std::string_view key, ComputeFn&& compute_fn) {
        const std::size_t h = std::hash<std::string_view>{}(key);
        Shard& sh = shards_[h & (NumShards - 1)];
        if (auto hit = lookup_waitfree(sh, h, key)) [[likely]] {
            return hit;
        }
        std::shared_ptr<InFlight> flight;
        bool is_leader = false;
        {
            std::lock_guard lk(sh.mu);
            if (auto it = sh.index.find(key); it != sh.index.end()) {
                if (it->second != sh.lru.begin()) {
                    sh.lru.splice(sh.lru.begin(), sh.lru, it->second);
                }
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

        std::shared_ptr<const Frame> produced;
        std::exception_ptr captured;
        try {
            auto computed = compute_fn();
            if constexpr (requires { computed.first; computed.second; }) {
                produced = std::make_shared<Frame>(std::move(computed.first), true, computed.second);
            } else {
                produced = std::make_shared<Frame>(std::move(computed), true);
            }
        } catch (...) {
            captured = std::current_exception();
        }

        {
            std::lock_guard lk(sh.mu);
            if (auto pit = sh.pending.find(key); pit != sh.pending.end()) {
                sh.pending.erase(pit);
            }
            if (produced && produced->raw.capacity() <= MaxBytesPerShard) {
                if (auto it = sh.index.find(key); it == sh.index.end()) {
                    const auto capacity = produced->raw.capacity();
                    while (sh.lru.size() >= MaxEntriesPerShard || sh.total_bytes + capacity > MaxBytesPerShard) {
                        evict_oldest(sh);
                    }
                    sh.total_bytes += capacity;
                    auto owned_key = std::make_shared<const std::string>(key);
                    sh.lru.push_front(LruNode{h, owned_key, produced, capacity});
                    sh.index.emplace(std::string_view(*owned_key), sh.lru.begin());
                    publish_snapshot_locked(sh);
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

struct WideSpoolFile {
    sys::FileFd fd;
    std::uint64_t length = 0;
};

struct SharedPageRecord {
    std::shared_ptr<const PageCacheKey> key;
    std::shared_ptr<const std::vector<std::uint8_t>> ram_bytes; // empty when spooled to disk
    std::shared_ptr<const std::vector<std::uint8_t>> gzip_bytes; // precompressed level-1 gzip for resident corpus pages
    std::shared_ptr<const WideSpoolFile> spool;
    std::uint64_t spool_offset = 0;
    std::size_t byte_length = 0;
    std::array<std::uint8_t, 32> sha256{};
    std::string sha256_hex;
    std::string quoted_etag;
};

[[nodiscard]] bool read_spooled_page(const SharedPageRecord& page, std::span<std::uint8_t> output,
                                     std::size_t offset = 0) {
    return page.spool && page.spool->fd.pread_exact(output, page.spool_offset + offset) == output.size();
}

[[nodiscard]] std::shared_ptr<const WideSpoolFile> write_wide_spool(
    std::span<SharedPageRecord> pages, const std::shared_ptr<const WideSpoolFile>& previous_base,
    std::uint64_t logical_bytes) {
    std::uint64_t reused_base_bytes = 0;
    if (previous_base) {
        for (const auto& page : pages) {
            if (page.spool == previous_base) reused_base_bytes += page.byte_length;
        }
    }
    constexpr std::uint64_t retained_slack = 32 * 1024 * 1024;
    const auto physical_limit = std::min<std::uint64_t>(wire::limits::SearchWideCorpusTotalBytes,
                                                        logical_bytes + retained_slack);
    const bool keep_base = previous_base && reused_base_bytes * 2 >= logical_bytes &&
        previous_base->length + (logical_bytes - reused_base_bytes) <= physical_limit;
    if (keep_base && reused_base_bytes == logical_bytes) return previous_base;

    // Pack fresh pages and live slices of the old delta into one new file. A
    // consolidation also copies the still-live base slices, without reencoding.
    auto output = std::make_shared<WideSpoolFile>();
    output->fd = sys::FileFd::create_unlinked_temp();
    constexpr std::size_t copy_chunk = 256 * 1024;
    std::unique_ptr<std::uint8_t[]> buffer;
    for (auto& page : pages) {
        if (keep_base && page.spool == previous_base) continue;
        if (page.ram_bytes) {
            output->fd.pwrite_all(*page.ram_bytes, output->length);
        } else {
            if (!buffer) buffer = std::make_unique_for_overwrite<std::uint8_t[]>(copy_chunk);
            for (std::size_t off = 0; off < page.byte_length;) {
                auto chunk = std::span(buffer.get(), std::min(copy_chunk, page.byte_length - off));
                if (!read_spooled_page(page, chunk, off)) throw std::runtime_error("Short read copying a wide search shard");
                output->fd.pwrite_all(chunk, output->length + off);
                off += chunk.size();
            }
        }
        page.spool = output;
        page.spool_offset = output->length;
        output->length += page.byte_length;
    }
    return keep_base ? previous_base : std::shared_ptr<const WideSpoolFile>(std::move(output));
}

inline std::pair<std::size_t, std::size_t> common_prefix_suffix_swar(
    std::span<const std::uint8_t> prev,
    std::span<const std::uint8_t> target) noexcept {
    const std::size_t min_len = std::min(prev.size(), target.size());
    std::size_t prefix = 0;
    while (prefix + 8 <= min_len &&
           read_u64_le(prev.data() + prefix) == read_u64_le(target.data() + prefix)) {
        prefix += 8;
    }
    while (prefix < min_len && prev[prefix] == target[prefix]) ++prefix;

    std::size_t suffix = 0;
    const std::size_t max_suffix = min_len - prefix;
    while (suffix + 8 <= max_suffix &&
           read_u64_le(prev.data() + prev.size() - suffix - 8) ==
               read_u64_le(target.data() + target.size() - suffix - 8)) {
        suffix += 8;
    }
    while (suffix < max_suffix &&
           prev[prev.size() - 1 - suffix] == target[target.size() - 1 - suffix]) {
        ++suffix;
    }
    return {prefix, suffix};
}

} // namespace

// =============================================================================
// FSPT v4 Binary Delta Patch (common prefix + common suffix compact diff)
// =============================================================================
std::optional<std::vector<std::uint8_t>> create_fspk_delta_patch(
    std::span<const std::uint8_t> previous_bytes,
    std::span<const std::uint8_t> target_bytes,
    std::size_t max_patch_bytes) {
    if (previous_bytes.empty() || target_bytes.empty()) return std::nullopt;
    const auto [prefix, suffix] = previous_bytes.data() == target_bytes.data()
        ? std::pair{std::min(previous_bytes.size(), target_bytes.size()), std::size_t{0}}
        : common_prefix_suffix_swar(previous_bytes, target_bytes);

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

    // LSM Segmented Inverted Index + O(1) CoW Overlay Open-Addressed Lookups
    std::vector<LiveSegmentRef> segments;
    SharedOverlayU32Map<std::pair<std::uint32_t, std::uint32_t>> doc_loc_by_id; // uint32_t(article_id) -> (seg_idx, local_doc)
    SharedOverlayU32Map<std::uint32_t> global_df; // term_hash -> live global df across all segments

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

    // Wide FSPK v4 Corpus (shared RAM or an immutable base and optional delta).
    std::vector<SharedPageRecord> wide_pages;
    std::shared_ptr<const WideSpoolFile> wide_base_spool;
    std::uint64_t wide_logical_bytes = 0;
    std::vector<std::uint8_t> wide_manifest_aeds;
    std::vector<std::uint8_t> wide_manifest_gzip;
    std::string wide_manifest_digest_hex;

    // Bounded LRU + SingleFlight encoded search result cache (lazily allocated on first cached-frame lookup)
    mutable std::once_flag frame_cache_once;
    mutable std::unique_ptr<BoundedSearchFrameCache> frame_cache;
    mutable std::atomic<BoundedSearchFrameCache*> frame_cache_ptr{nullptr};

    [[nodiscard]] BoundedSearchFrameCache& ensure_frame_cache() const {
        std::call_once(frame_cache_once, [this]() {
            frame_cache = std::make_unique<BoundedSearchFrameCache>();
            frame_cache_ptr.store(frame_cache.get(), std::memory_order_release);
        });
        return *frame_cache;
    }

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
    // Contiguous DocQuickMeta scan avoids pointer-chasing 1,500+ scattered AnalyzedDoc heap nodes!
    std::vector<const AnalyzedDoc*> all_live_ptrs;
    if (need_corpus) all_live_ptrs.assign(articles.size(), nullptr);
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
    double total_len = 0.0;

    const LiveSegmentRef* const prev_seg0 =
        (prev_impl && !duplicate_previous_ids && !prev_impl->segments.empty()) ? &prev_impl->segments[0] : nullptr;
    const DocQuickMeta* const seg0_meta = prev_seg0 ? prev_seg0->seg->doc_meta.data() : nullptr;
    const std::size_t seg0_n = prev_seg0 ? prev_seg0->seg->doc_meta.size() : 0uz;
    std::size_t seg0_cursor = 0;

    auto quick_matches_exact = [](const PublishedArticleRecord& a, const DocQuickMeta& m,
                                  const SearchSegment& seg, std::uint32_t li, bool need_c) noexcept -> bool {
        if (need_c && !m.has_corpus) return false;
        if (a.id != m.id || a.revision != m.revision || a.published_generation != m.published_generation ||
            a.published_at_ms != m.published_at_ms || a.category_id != m.category_id ||
            a.tags.size() != m.tag_count) {
            return false;
        }
        if (a.revision_text.get() == m.revision_text_ptr &&
            a.category_name.size() == m.cat_len) [[likely]] {
            if (m.tag_count == 0 && m.cat_len == 0) [[likely]] return true;
            const auto [th0, th1] = hash_doc_taxonomy_128(a.category_name, a.tags);
            return th0 == m.tax_h0 && th1 == m.tax_h1;
        }
        return same_search_doc(a, seg.doc_ptrs[li]->article);
    };

    const bool seg0_all_alive = prev_seg0 && prev_seg0->live_count == seg0_n;
    if (seg0_all_alive && !duplicate_previous_ids) [[likely]] {
        // Ultra-fast sequential L1/L2 classification loop: 64-doc word-block fast path (supports both need_corpus=true/false)!
        auto& dst0 = carried[0];
        std::uint64_t* const bits0 = dst0.alive_bits.data();
        const SearchSegment& prev_seg_ref = *prev_seg0->seg;
        const AnalyzedDoc* const* const prev_ptrs0 = prev_seg_ref.doc_ptrs.data();
        const PublishedArticleRecord* const art_ptr = articles.data();
        const std::size_t art_n = articles.size();
        double tl = 0.0;
        std::size_t cur_word_idx = 0;
        std::uint64_t cur_word = 0;
        std::size_t seg0_reused = 0;

        std::size_t i = 0;
        while (i < art_n) {
            // Word-aligned 64-doc block scan when aligned to seg0_cursor: 1 bitset store per 64 docs!
            if ((seg0_cursor & 63u) == 0u && i + 64 <= art_n && seg0_cursor + 64 <= seg0_n) [[likely]] {
                if (cur_word != 0ULL) {
                    bits0[cur_word_idx] |= cur_word;
                    cur_word = 0ULL;
                }
                const std::size_t wi = seg0_cursor >> 6;
                std::uint64_t wmask = 0ULL;
                std::size_t blk_reused = 0;
                const DocQuickMeta* const mbase = seg0_meta + seg0_cursor;
                const PublishedArticleRecord* const abase = art_ptr + i;
                bool aligned_ok = true;
                for (std::size_t k = 0; k < 64; ++k) {
                    const PublishedArticleRecord& a = abase[k];
                    const DocQuickMeta& meta = mbase[k];
                    if (meta.id != a.id) [[unlikely]] {
                        bits0[wi] |= wmask;
                        cur_word_idx = wi;
                        seg0_reused += blk_reused;
                        reused_cnt += blk_reused;
                        i += k;
                        seg0_cursor += k;
                        aligned_ok = false;
                        break;
                    }
                    const std::uint32_t pli = static_cast<std::uint32_t>(seg0_cursor + k);
                    if (quick_matches_exact(a, meta, prev_seg_ref, pli, need_corpus)) [[likely]] {
                        if (need_corpus) all_live_ptrs[i + k] = prev_ptrs0[pli];
                        wmask |= (1ULL << k);
                        tl += meta.doc_len;
                        ++blk_reused;
                    } else {
                        pending.push_back(i + k);
                    }
                }
                if (aligned_ok) [[likely]] {
                    bits0[wi] |= wmask;
                    cur_word_idx = wi + 1;
                    seg0_reused += blk_reused;
                    reused_cnt += blk_reused;
                    i += 64;
                    seg0_cursor += 64;
                    continue;
                }
            }

            const PublishedArticleRecord& a = art_ptr[i];
            if (seg0_cursor < seg0_n && seg0_meta[seg0_cursor].id == a.id) [[likely]] {
                const std::uint32_t pli = static_cast<std::uint32_t>(seg0_cursor++);
                const DocQuickMeta& meta = seg0_meta[pli];
                if (quick_matches_exact(a, meta, prev_seg_ref, pli, need_corpus)) [[likely]] {
                    if (need_corpus) all_live_ptrs[i] = prev_ptrs0[pli];
                    const std::size_t wi = pli >> 6;
                    if (wi != cur_word_idx) {
                        bits0[cur_word_idx] |= cur_word;
                        cur_word_idx = wi;
                        cur_word = 0;
                    }
                    cur_word |= (1ULL << (pli & 63u));
                    tl += meta.doc_len;
                    ++seg0_reused;
                    ++reused_cnt;
                    ++i;
                    continue;
                }
                pending.push_back(i);
                ++i;
                continue;
            }
            if (const auto* loc = prev_impl->doc_loc_by_id.find(static_cast<std::uint32_t>(a.id))) {
                const std::uint32_t psi = loc->first;
                const std::uint32_t pli = loc->second;
                if (psi == 0) seg0_cursor = static_cast<std::size_t>(pli) + 1;
                const SearchSegment& prev_seg = *prev_impl->segments[psi].seg;
                const DocQuickMeta& meta = prev_seg.doc_meta[pli];
                if (quick_matches_exact(a, meta, prev_seg, pli, need_corpus)) {
                    if (need_corpus) all_live_ptrs[i] = prev_seg.doc_ptrs[pli];
                    tl += meta.doc_len;
                    if (psi == 0) {
                        const std::size_t wi = pli >> 6;
                        if (wi != cur_word_idx) {
                            bits0[cur_word_idx] |= cur_word;
                            cur_word_idx = wi;
                            cur_word = 0;
                        }
                        if (((bits0[wi] | cur_word) & (1ULL << (pli & 63u))) == 0ULL) {
                            cur_word |= (1ULL << (pli & 63u));
                            ++seg0_reused;
                        }
                    } else {
                        carried[psi].mark_alive(pli);
                    }
                    ++reused_cnt;
                    ++i;
                    continue;
                }
            }
            pending.push_back(i);
            ++i;
        }
        if (cur_word != 0ULL) bits0[cur_word_idx] |= cur_word;
        dst0.live_count += seg0_reused;
        total_len = tl;
    } else {
        for (std::size_t i = 0; i < articles.size(); ++i) {
            const auto& a = articles[i];
            if (prev_impl) {
                while (seg0_cursor < seg0_n && !prev_seg0->is_alive(static_cast<std::uint32_t>(seg0_cursor))) {
                    ++seg0_cursor;
                }
                std::uint32_t psi = 0;
                std::uint32_t pli = 0;
                bool found_prev = false;
                if (seg0_cursor < seg0_n && seg0_meta[seg0_cursor].id == a.id) [[likely]] {
                    psi = 0;
                    pli = static_cast<std::uint32_t>(seg0_cursor);
                    found_prev = true;
                    ++seg0_cursor;
                } else if (const auto* loc = prev_impl->doc_loc_by_id.find(static_cast<std::uint32_t>(a.id))) {
                    psi = loc->first;
                    pli = loc->second;
                    found_prev = true;
                    if (psi == 0) seg0_cursor = static_cast<std::size_t>(pli) + 1;
                }
                if (found_prev) {
                    const SearchSegment& prev_seg = *prev_impl->segments[psi].seg;
                    const DocQuickMeta& meta = prev_seg.doc_meta[pli];
                    if (quick_matches_exact(a, meta, prev_seg, pli, need_corpus)) {
                        if (need_corpus) all_live_ptrs[i] = prev_seg.doc_ptrs[pli];
                        total_len += meta.doc_len;
                        if (duplicate_previous_ids) reused_ids.insert(a.id);
                        else carried[psi].mark_alive(pli);
                        ++reused_cnt;
                        continue;
                    }
                }
            }
            pending.push_back(i);
        }
    }

    // The analyzer tables are immutable. Initialize on the caller so workers
    // don't all contend on the first static lookup during a cold start.
    std::vector<std::shared_ptr<const AnalyzedDoc>> pending_docs(pending.size());
    if (pending.size() >= 32 && analysis_workers != 1) (void)AnalyzerTables::instance();
    sys::run_bounded_cpu_batch(pending.size(), analysis_workers, [&](std::size_t i) {
        const auto slot = pending[i];
        const auto& article = articles[slot];
        const std::array<std::uint8_t, 32> fp = need_corpus
            ? compute_search_doc_fingerprint(article)
            : std::array<std::uint8_t, 32>{};
        auto analyzed = analyze_article_once(article, fp, need_corpus);
        if (need_corpus) all_live_ptrs[slot] = analyzed.get();
        pending_docs[i] = std::move(analyzed);
    });

    for (const auto& doc : pending_docs) total_len += doc->doc_len;
    const auto analyzed_cnt = pending.size();

    next->live_doc_count = articles.size();
    next->avgdl = articles.empty() ? 1.0f : static_cast<float>(total_len / static_cast<double>(articles.size()));

    // 2. LSM Segmented Index Update: keep immutable segments with 64-bit tombstone bitsets; compact when needed
    bool used_incremental_delta = false;
    if (reused_cnt > 0) {
        if (duplicate_previous_ids) {
            for (std::size_t si = 0; si < carried.size(); ++si) {
                const auto& previous_segment = prev_impl->segments[si];
                auto& ref = carried[si];
                for (std::uint32_t li = 0; li < static_cast<std::uint32_t>(ref.seg->doc_ptrs.size()); ++li) {
                    if (previous_segment.is_alive(li) && reused_ids.contains(ref.seg->doc_ptrs[li]->article.id)) {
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

            // O(words + changed_docs) incremental global_df (and doc_loc_by_id) via CoW overlay + 64-bit tombstone diff!
            next->global_df.fork_from(prev_impl->global_df);
            if (can_delta_doc_loc) {
                next->doc_loc_by_id.fork_from(prev_impl->doc_loc_by_id);
            }
            // Collect dead docs first so 1-doc updates can cancel unchanged terms without churning global_df.delta_!
            const AnalyzedDoc* single_dead_doc = nullptr;
            std::size_t dead_doc_cnt = 0;
            std::vector<const AnalyzedDoc*> multi_dead_docs;
            for (std::size_t si = 0; si < prev_impl->segments.size(); ++si) {
                const auto& prev_seg = prev_impl->segments[si];
                const auto& cur_bits = carried[si].alive_bits;
                const auto& sdocs = prev_seg.seg->doc_ptrs;
                const std::size_t nwords = prev_seg.alive_bits.size();
                for (std::size_t w = 0; w < nwords; ++w) {
                    std::uint64_t died = prev_seg.alive_bits[w] & ~cur_bits[w];
                    while (died != 0ULL) {
                        const std::uint32_t bit = static_cast<std::uint32_t>(std::countr_zero(died));
                        died &= (died - 1ULL);
                        const std::uint32_t li = static_cast<std::uint32_t>((w << 6) | bit);
                        if (li >= sdocs.size()) continue;
                        const AnalyzedDoc* dead_doc = sdocs[li];
                        if (dead_doc_cnt == 0) single_dead_doc = dead_doc;
                        else {
                            if (dead_doc_cnt == 1) multi_dead_docs.push_back(single_dead_doc);
                            multi_dead_docs.push_back(dead_doc);
                        }
                        ++dead_doc_cnt;
                    }
                }
            }

            std::erase_if(carried, [](const LiveSegmentRef& ref) { return ref.live_count == 0; });

            if (dead_doc_cnt == 1 && pending_docs.size() == 1 &&
                single_dead_doc->term_weights.size() <= 96 && pending_docs[0]->term_weights.size() <= 96) [[likely]] {
                // Fast 1-doc edit DF diff: cancel shared terms in registers/L1 (64-slot table when <= 32 terms, uninitialized ht_k!)
                const auto& old_tw = single_dead_doc->term_weights;
                const auto& new_tw = pending_docs[0]->term_weights;
                auto run_df_diff = [&]<std::size_t Slots, unsigned Shift>() {
                    constexpr std::size_t Mask = Slots - 1;
                    std::uint32_t ht_k[Slots];
                    std::uint8_t ht_st[Slots]{}; // 0=empty, 1=old_only, 2=matched
                    for (const auto& [th, _] : old_tw) {
                        std::size_t sl = (th * 2654435761u) >> Shift;
                        while (ht_st[sl] != 0) sl = (sl + 1) & Mask;
                        ht_k[sl] = th;
                        ht_st[sl] = 1;
                    }
                    for (const auto& [th, _] : new_tw) {
                        std::size_t sl = (th * 2654435761u) >> Shift;
                        bool matched = false;
                        while (ht_st[sl] != 0) {
                            if (ht_k[sl] == th) {
                                ht_st[sl] = 2;
                                matched = true;
                                break;
                            }
                            sl = (sl + 1) & Mask;
                        }
                        if (!matched) next->global_df.overlay_inc_u32(th);
                    }
                    for (std::size_t sl = 0; sl < Slots; ++sl) {
                        if (ht_st[sl] == 1) next->global_df.overlay_dec_u32(ht_k[sl]);
                    }
                };
                if (old_tw.size() <= 32) {
                    run_df_diff.template operator()<64, 26>();
                } else {
                    run_df_diff.template operator()<256, 24>();
                }
                const std::uint32_t delta_si = static_cast<std::uint32_t>(carried.size());
                if (can_delta_doc_loc) {
                    const std::uint32_t dead_id = static_cast<std::uint32_t>(single_dead_doc->article.id);
                    const std::uint32_t new_id = static_cast<std::uint32_t>(pending_docs[0]->article.id);
                    // Fuse erase + insert when updating the same article ID (zero redundant tombstone!)
                    if (dead_id != new_id) {
                        next->doc_loc_by_id.overlay_erase(dead_id);
                    }
                    next->doc_loc_by_id.overlay_insert_or_assign(new_id, {delta_si, 0u});
                }
                carried.push_back(build_live_segment(std::move(pending_docs), next->avgdl));
            } else {
                if (dead_doc_cnt == 1) {
                    if (can_delta_doc_loc) {
                        next->doc_loc_by_id.overlay_erase(static_cast<std::uint32_t>(single_dead_doc->article.id));
                    }
                    for (const auto& [term_h, _] : single_dead_doc->term_weights) {
                        next->global_df.overlay_dec_u32(term_h);
                    }
                } else {
                    for (const AnalyzedDoc* dead_doc : multi_dead_docs) {
                        if (can_delta_doc_loc) {
                            next->doc_loc_by_id.overlay_erase(static_cast<std::uint32_t>(dead_doc->article.id));
                        }
                        for (const auto& [term_h, _] : dead_doc->term_weights) {
                            next->global_df.overlay_dec_u32(term_h);
                        }
                    }
                }
                if (!pending_docs.empty()) {
                    const std::uint32_t delta_si = static_cast<std::uint32_t>(carried.size());
                    for (std::uint32_t li = 0; li < static_cast<std::uint32_t>(pending_docs.size()); ++li) {
                        const auto& new_doc = *pending_docs[li];
                        if (can_delta_doc_loc) {
                            next->doc_loc_by_id.overlay_insert_or_assign(static_cast<std::uint32_t>(new_doc.article.id), {delta_si, li});
                        }
                        for (const auto& [term_h, _] : new_doc.term_weights) {
                            next->global_df.overlay_inc_u32(term_h);
                        }
                    }
                    carried.push_back(build_live_segment(std::move(pending_docs), next->avgdl));
                }
            }
            next->segments = std::move(carried);

            if (!can_delta_doc_loc) {
                next->doc_loc_by_id.reserve_fresh(next->live_doc_count);
                for (std::uint32_t si = 0; si < static_cast<std::uint32_t>(next->segments.size()); ++si) {
                    const auto& sref = next->segments[si];
                    for (std::uint32_t li = 0; li < static_cast<std::uint32_t>(sref.seg->doc_ptrs.size()); ++li) {
                        if (!sref.is_alive(li)) continue;
                        next->doc_loc_by_id.insert_or_assign_fresh(static_cast<std::uint32_t>(sref.seg->doc_ptrs[li]->article.id), {si, li});
                    }
                }
                next->doc_loc_by_id.seal_fresh();
            }
        }
    }

    if (!used_incremental_delta) {
        if (!articles.empty()) {
            // Fresh or compacted single clean segment
            if (reused_cnt == 0) {
                next->segments.push_back(build_live_segment(std::move(pending_docs), next->avgdl));
            } else {
                std::vector<std::shared_ptr<const AnalyzedDoc>> compacted;
                compacted.reserve(articles.size());
                std::size_t pi = 0;
                for (std::size_t i = 0; i < articles.size(); ++i) {
                    if (pi < pending.size() && pending[pi] == i) {
                        compacted.push_back(std::move(pending_docs[pi++]));
                    } else {
                        const auto* loc = prev_impl->doc_loc_by_id.find(static_cast<std::uint32_t>(articles[i].id));
                        compacted.push_back(prev_impl->segments[loc->first].seg->docs[loc->second]);
                    }
                }
                next->segments.push_back(build_live_segment(std::move(compacted), next->avgdl));
            }
        }

        // Build O(1) article_id -> (seg_idx, local_doc) & live global term df table
        next->doc_loc_by_id.reserve_fresh(next->live_doc_count);
        for (std::uint32_t si = 0; si < static_cast<std::uint32_t>(next->segments.size()); ++si) {
            const auto& sref = next->segments[si];
            for (std::uint32_t li = 0; li < static_cast<std::uint32_t>(sref.seg->doc_ptrs.size()); ++li) {
                if (!sref.is_alive(li)) continue;
                next->doc_loc_by_id.insert_or_assign_fresh(static_cast<std::uint32_t>(sref.seg->doc_ptrs[li]->article.id), {si, li});
            }
            // Accumulate live df per term across segments
            const bool all_alive = (sref.live_count == sref.seg->docs.size());
            next->global_df.reserve_fresh(sref.seg->postings.size());
            sref.seg->postings.for_each([&](std::uint32_t term_h, const TermPostingsBlock& tp) {
                if (all_alive) {
                    next->global_df.emplace_or_get_fresh(term_h, 0u) += tp.posting_count;
                } else {
                    std::uint32_t live_in_seg = 0;
                    for (std::uint32_t doc_id : sref.seg->term_doc_ids(tp)) {
                        if (sref.is_alive(doc_id)) ++live_in_seg;
                    }
                    if (live_in_seg > 0) next->global_df.emplace_or_get_fresh(term_h, 0u) += live_in_seg;
                }
            });
        }
        next->doc_loc_by_id.seal_fresh();
        next->global_df.seal_fresh();
    }

    // 3. FSPK v4 Local & Wide Corpus Builder (Zero-copy shared pages + Cross-Gen Reuse + 32 MiB Disk Spool + FSPT Delta)
    std::size_t reused_pages = 0;
    const bool exact_corpus_reuse =
        need_corpus && prev_impl && pending.empty() &&
        reused_cnt == articles.size() && reused_cnt == prev_impl->live_doc_count &&
        !duplicate_previous_ids && prev_impl->generation == generation &&
        (!build_local_corpus || !prev_impl->local_pages.empty()) &&
        (!build_wide_corpus || (!prev_impl->wide_pages.empty() && !prev_impl->wide_base_spool &&
                                prev_impl->wide_logical_bytes <= wide_ram_cap_bytes));
    if (exact_corpus_reuse) {
        if (build_local_corpus) {
            next->local_prefix_sha = prev_impl->local_prefix_sha;
            next->local_etag = prev_impl->local_etag;
            next->local_pages = prev_impl->local_pages;
            next->v2_page_patches.resize(next->local_pages.size());
        }
        if (build_wide_corpus) {
            next->wide_manifest_aeds = prev_impl->wide_manifest_aeds;
            next->wide_manifest_gzip = prev_impl->wide_manifest_gzip;
            next->wide_manifest_digest_hex = prev_impl->wide_manifest_digest_hex;
            next->wide_pages = prev_impl->wide_pages;
            next->wide_logical_bytes = prev_impl->wide_logical_bytes;
        }
        reused_pages = build_wide_corpus ? next->wide_pages.size() : next->local_pages.size();
    } else if (need_corpus) {
        std::vector<const AnalyzedDoc*> asc = std::move(all_live_ptrs);
        std::sort(asc.begin(), asc.end(), [](const AnalyzedDoc* x, const AnalyzedDoc* y) {
            return x->article.id < y->article.id;
        });

        struct PreviousPage {
            const SharedPageRecord* resident = nullptr;
            const SharedPageRecord* disk = nullptr;
        };
        std::unordered_map<std::int32_t, PreviousPage> prev_pages_by_first_id;
        if (prev_impl) {
            if (!prev_impl->local_pages.empty() || !prev_impl->wide_base_spool) {
                const auto& resident = prev_impl->local_pages.empty() ? prev_impl->wide_pages : prev_impl->local_pages;
                for (const auto& page : resident) {
                    if (page.ram_bytes && page.key && !page.key->docs.empty()) {
                        prev_pages_by_first_id.try_emplace(page.key->docs.front().first, PreviousPage{&page});
                    }
                }
            }
            if (prev_impl->wide_base_spool) {
                for (const auto& page : prev_impl->wide_pages) {
                    if (!page.spool || !page.key || page.key->docs.empty()) continue;
                    auto& previous = prev_pages_by_first_id[page.key->docs.front().first];
                    if (!previous.disk) previous.disk = &page;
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
        auto gzip_eligible = [](std::size_t size) noexcept {
            return size >= 1024 && size <= 4 * 1024 * 1024;
        };
        const auto precompress_local = [&](SharedPageRecord& page) {
            if (!gzip_eligible(page.byte_length)) return;
            auto gz = zip::gzip_compress(*page.ram_bytes, 1);
            if (gz.size() + 64 < page.byte_length) {
                page.gzip_bytes = std::make_shared<std::vector<std::uint8_t>>(std::move(gz));
            }
        };
        auto slice_matches_key = [](DocSlice slice, const PageCacheKey& k) noexcept {
            if (k.docs.size() != slice.size()) return false;
            for (std::size_t idx = 0; idx < slice.size(); ++idx) {
                if (k.docs[idx].first != slice[idx]->article.id ||
                    k.docs[idx].second != slice[idx]->fingerprint) {
                    return false;
                }
            }
            return true;
        };
        std::vector<std::size_t> pages_to_prepare;
        for (std::size_t i = 0; i < slices.size(); ++i) {
            auto& rec = built_pages[i];
            const auto slice = slices[i];
            if (!slice.empty()) {
                if (auto it = prev_pages_by_first_id.find(slice.front()->article.id);
                    it != prev_pages_by_first_id.end()) {
                    const auto matched = [&](const SharedPageRecord* page) {
                        return page && slice_matches_key(slice, *page->key) ? page : nullptr;
                    };
                    const auto* resident = matched(it->second.resident);
                    const auto* disk = matched(it->second.disk);
                    if (resident || disk) {
                        rec = *(resident ? resident : disk);
                        if (disk) {
                            rec.spool = disk->spool;
                            rec.spool_offset = disk->spool_offset;
                        }
                        if ((may_build_local || build_wide_corpus) &&
                            !rec.gzip_bytes && gzip_eligible(rec.byte_length)) {
                            pages_to_prepare.push_back(i);
                        }
                        ++reused_pages;
                        continue;
                    }
                }
            }
            auto new_key = std::make_shared<PageCacheKey>();
            new_key->docs.reserve(slice.size());
            for (const auto* d : slice) new_key->docs.emplace_back(d->article.id, d->fingerprint);
            rec.key = std::move(new_key);
            pages_to_prepare.push_back(i);
        }

        // Encode and hash raw pages before deciding whether the local corpus fits.
        sys::run_heavy_cpu_batch(pages_to_prepare.size(), analysis_workers, [&](std::size_t job) {
            const auto i = pages_to_prepare[job];
            auto& rec = built_pages[i];
            if (rec.ram_bytes) return;
            auto raw = std::make_shared<std::vector<std::uint8_t>>(encode_fspk_v4_shard(slices[i]));
            rec.byte_length = raw->size();
            rec.sha256 = crypto::Sha256::hash(*raw);
            rec.sha256_hex = to_lower_hex(rec.sha256);
            rec.quoted_etag = std::format("\"{}\"", rec.sha256_hex);
            rec.ram_bytes = std::move(raw);
        });

        page_metas.reserve(built_pages.size());
        for (std::size_t i = 0; i < built_pages.size(); ++i) {
            const auto slice = slices[i];
            const auto& rec = built_pages[i];
            page_metas.push_back(PageMeta{
                static_cast<std::int32_t>(i + 1),
                static_cast<std::int32_t>(slice.size()),
                slice.empty() ? 0 : slice.front()->article.id,
                slice.empty() ? 0 : slice.back()->article.id,
                running_offset,
                static_cast<std::int32_t>(rec.byte_length),
                rec.sha256,
            });
            running_offset += static_cast<std::int64_t>(rec.byte_length);
        }

        const auto logical_bytes = static_cast<std::uint64_t>(running_offset);
        const bool keep_local = may_build_local && logical_bytes <= wire::limits::SearchCorpusTotalBytes;
        const bool keep_wide = build_wide_corpus && built_pages.size() <= wire::limits::SearchWideCorpusMaxPages &&
            logical_bytes <= wire::limits::SearchWideCorpusTotalBytes;
        const bool spool_wide = keep_wide && logical_bytes > wide_ram_cap_bytes;

        // Local pages and wide pages share one gzip copy. Disk-spooled wide
        // pages keep that gzip after the raw bytes move to the spool file.
        if (keep_local || keep_wide) {
            if (!keep_local) pages_to_prepare.clear();
            std::vector<char> queued(built_pages.size(), 0);
            for (const auto i : pages_to_prepare) queued[i] = 1;
            for (std::size_t i = 0; i < built_pages.size(); ++i) {
                const auto& page = built_pages[i];
                // A wide-only disk-backed page can keep its immutable slice
                // without materializing raw bytes merely to discard them below.
                // Local output, resident wide output, or missing profitable
                // gzip candidates still require the raw representation.
                const bool missing_raw = !page.ram_bytes;
                const bool need_raw = missing_raw && (keep_local || !spool_wide || !page.spool);
                const bool need_gzip = !page.gzip_bytes && gzip_eligible(page.byte_length);
                if ((need_raw || need_gzip) && !queued[i]) {
                    pages_to_prepare.push_back(i);
                    queued[i] = 1;
                    // Previously queued pages were encoded in the first batch,
                    // so only newly queued missing-raw pages require a pread.
                    if (missing_raw) next->stats.wide_raw_restore_bytes += page.byte_length;
                }
            }
            sys::run_heavy_cpu_batch(pages_to_prepare.size(), analysis_workers, [&](std::size_t job) {
                auto& page = built_pages[pages_to_prepare[job]];
                if (!page.ram_bytes) {
                    auto raw = std::make_shared<std::vector<std::uint8_t>>(page.byte_length);
                    if (!read_spooled_page(page, *raw)) throw std::runtime_error("Short read restoring a wide search shard");
                    page.ram_bytes = std::move(raw);
                }
                if ((keep_local || keep_wide) && !page.gzip_bytes) precompress_local(page);
            });
        }

        // Local FSPK corpus (shares std::shared_ptr buffers with wide — ZERO deep copy!)
        if (keep_local) {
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
            for (auto& page : next->local_pages) page.spool.reset();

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
                    const auto [prefix, suffix] = common_prefix_suffix_swar(basis, target);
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

        if (keep_wide) {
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
            next->wide_logical_bytes = logical_bytes;

            if (spool_wide) {
                // Equal manifest digests bind the entire logical layout and
                // page contents even when the generation or page keys differ.
                if (prev_impl && prev_impl->wide_base_spool &&
                    prev_impl->wide_pages.size() == built_pages.size() &&
                    prev_impl->wide_manifest_digest_hex == next->wide_manifest_digest_hex) {
                    next->wide_base_spool = prev_impl->wide_base_spool;
                    for (std::size_t i = 0; i < built_pages.size(); ++i) {
                        built_pages[i].spool = prev_impl->wide_pages[i].spool;
                        built_pages[i].spool_offset = prev_impl->wide_pages[i].spool_offset;
                    }
                } else {
                    next->wide_base_spool = write_wide_spool(
                        built_pages, prev_impl ? prev_impl->wide_base_spool : nullptr, logical_bytes);
                }
                next->stats.wide_spooled_to_disk = true;
            }
            for (auto& page : built_pages) {
                if (spool_wide) {
                    page.ram_bytes.reset();
                } else {
                    page.spool.reset();
                }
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

    // Compact stack query hashes (8 inline slots -> zero heap allocs & smaller frame on typical queries!)
    std::uint32_t stack_qhashes[8];
    std::size_t qhash_n = 0;
    std::vector<std::uint32_t> overflow_qhashes;

    auto add_unique_hash = [&](std::uint32_t h) {
        if (overflow_qhashes.empty()) {
            for (std::size_t i = 0; i < qhash_n; ++i) {
                if (stack_qhashes[i] == h) return;
            }
            if (qhash_n < 8) {
                stack_qhashes[qhash_n++] = h;
                return;
            }
            overflow_qhashes.assign(stack_qhashes, stack_qhashes + 8);
        } else {
            if (std::find(overflow_qhashes.begin(), overflow_qhashes.end(), h) != overflow_qhashes.end()) return;
        }
        overflow_qhashes.push_back(h);
    };

    AsciiQueryFilter ascii_qfilter{};
    if (is_pure_ascii_swar(query_text)) [[likely]] {
        const auto& tables = AnalyzerTables::instance();
        std::uint32_t all_ascii_h[8];
        std::size_t all_ascii_n = 0;
        std::uint64_t nonstop_first = 0, nonstop_len = 0;
        std::uint64_t all_first = 0, all_len = 0;
        bool all_overflow = false;
        const auto* p = reinterpret_cast<const std::uint8_t*>(query_text.data());
        const std::size_t n = query_text.size();
        std::size_t i = 0;
        while (i < n) {
            const std::uint8_t fc = AsciiWordFoldLut[p[i]];
            if (fc == 0) { ++i; continue; }
            std::uint32_t h = 0;
            std::uint32_t word4 = fc;
            std::size_t wlen = 1;
            ++i;
            while (i < n && wlen < 128) {
                const std::uint8_t lc = AsciiWordFoldLut[p[i]];
                if (lc == 0) break;
                word4 |= static_cast<std::uint32_t>(lc) << ((wlen & 3u) * 8u);
                ++wlen;
                if ((wlen & 3u) == 0u) {
                    h = std::rotl(h ^ murmur3_mix(word4), 13) * 5u + 0xe6546b64u;
                    word4 = 0;
                }
                ++i;
            }
            h ^= murmur3_mix(word4) ^ static_cast<std::uint32_t>(wlen);
            h = (h ^ (h >> 16)) * 0x85ebca6bu;
            h = (h ^ (h >> 13)) * 0xc2b2ae35u;
            h ^= (h >> 16);
            const std::uint64_t fb = ascii_word_bit(fc);
            const std::uint64_t lb = ascii_len_bit(wlen);
            if (all_ascii_n < 8) {
                all_ascii_h[all_ascii_n++] = h;
                all_first |= fb;
                all_len |= lb;
            } else {
                all_overflow = true;
            }
            if (!tables.is_stopword(h)) {
                add_unique_hash(h);
                nonstop_first |= fb;
                nonstop_len |= lb;
            }
        }
        if (qhash_n == 0 && overflow_qhashes.empty()) {
            for (std::size_t k = 0; k < all_ascii_n; ++k) add_unique_hash(all_ascii_h[k]);
            if (!all_overflow && all_ascii_n > 0) {
                ascii_qfilter = {all_first, all_len, true};
            }
        } else {
            ascii_qfilter = {nonstop_first, nonstop_len, true};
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
        ? std::span<const std::uint32_t>(stack_qhashes, qhash_n)
        : std::span<const std::uint32_t>(overflow_qhashes);
    if (unique_hashes.empty()) return out;

    const double N = static_cast<double>(impl_->live_doc_count);
    const std::uint32_t required_primary = static_cast<std::uint32_t>(unique_hashes.size());
    const std::size_t top_k = std::min<std::size_t>(offset + page_size + 1, 512);

    struct QueryTerm {
        std::uint32_t hash;
        double idf;
        std::uint32_t global_df;
    };
    QueryTerm stack_qterms[8];
    std::size_t qterm_n = 0;
    std::vector<QueryTerm> overflow_qterms;
    for (std::uint32_t h : unique_hashes) {
        const auto* dfp = impl_->global_df.find(h);
        if (!dfp || *dfp == 0) continue;
        double df = static_cast<double>(*dfp);
        double idf = std::log(1.0 + (N - df + 0.5) / (df + 0.5));
        QueryTerm qt{h, idf, *dfp};
        if (qterm_n < 8 && overflow_qterms.empty()) {
            stack_qterms[qterm_n++] = qt;
        } else {
            if (overflow_qterms.empty()) overflow_qterms.assign(stack_qterms, stack_qterms + 8);
            overflow_qterms.push_back(qt);
        }
    }
    std::span<QueryTerm> qterms = overflow_qterms.empty()
        ? std::span<QueryTerm>(stack_qterms, qterm_n)
        : std::span<QueryTerm>(overflow_qterms);
    if (qterms.empty()) return out;

    // Sort query terms rarest first (inline 2-term swap avoids __introsort call!)
    if (qterms.size() == 2) {
        if (qterms[1].global_df < qterms[0].global_df) std::swap(qterms[0], qterms[1]);
    } else if (qterms.size() > 2) {
        std::sort(qterms.begin(), qterms.end(), [](const QueryTerm& a, const QueryTerm& b) {
            return a.global_df < b.global_df;
        });
    }

    const bool has_filter = category_id.has_value() || tag_id.has_value();
    const bool exact_single_latest = sort_latest && !has_filter && qterms.size() == 1;
    auto passes_filter = [&](const SearchDocRecord& a) noexcept -> bool {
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
        const AnalyzedDoc* doc;
        double score;
        std::int64_t published_at_ms;
        std::int32_t article_id;
        wire::PublicSearchMatchTier tier;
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

    // Stack-backed Top-K min-heap kept compact (<1 KiB total frame to avoid __chkstk_darwin probes).
    HeapItem stack_heap[16];
    std::vector<HeapItem> overflow_heap;
    HeapItem* heap_ptr = stack_heap;
    std::size_t heap_sz = 0;
    if (top_k > 16) [[unlikely]] {
        overflow_heap.resize(top_k);
        heap_ptr = overflow_heap.data();
    }
    // Single-pass root replacement sift-down (halves comparisons vs std::pop_heap + std::push_heap!).
    auto replace_heap_root = [&](HeapItem item) noexcept {
        std::size_t idx = 0;
        const std::size_t half = heap_sz >> 1;
        while (idx < half) {
            std::size_t child = (idx << 1) + 1;
            const std::size_t right = child + 1;
            // ranks_ahead(a, b) == true means `a` is BETTER than `b`; root is WORST of top-K (max-heap on ranks_ahead -> worst at top).
            if (right < heap_sz && ranks_ahead(heap_ptr[child], heap_ptr[right])) {
                child = right;
            }
            if (!ranks_ahead(item, heap_ptr[child])) break;
            heap_ptr[idx] = heap_ptr[child];
            idx = child;
        }
        heap_ptr[idx] = item;
    };
    auto push_top_k = [&](const AnalyzedDoc* d, double score, wire::PublicSearchMatchTier tier) noexcept {
        HeapItem item{d, score, d->article.published_at_ms, d->article.id, tier};
        if (heap_sz < top_k) {
            heap_ptr[heap_sz++] = item;
            std::push_heap(heap_ptr, heap_ptr + heap_sz, ranks_ahead);
        } else if (ranks_ahead(item, heap_ptr[0])) {
            replace_heap_root(item);
        }
    };
    // Contiguous DocQuickMeta Top-K push (zero scattered AnalyzedDoc pointer chase on score evaluation!)
    auto push_top_k_meta = [&](const AnalyzedDoc* const* docs, const DocQuickMeta* metas,
                               std::uint32_t doc_idx, double score, wire::PublicSearchMatchTier tier) noexcept {
        const DocQuickMeta& m = metas[doc_idx];
        HeapItem item{docs[doc_idx], score, m.published_at_ms, m.id, tier};
        if (heap_sz < top_k) {
            heap_ptr[heap_sz++] = item;
            std::push_heap(heap_ptr, heap_ptr + heap_sz, ranks_ahead);
        } else if (ranks_ahead(item, heap_ptr[0])) {
            replace_heap_root(item);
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

    // Flat pointer-cached SoA Block-Max WAND cursor (16 doc IDs per 64B cache line!)
    static constexpr std::uint32_t kSentinelDoc = std::numeric_limits<std::uint32_t>::max();
    struct SegTermCursor {
        const std::uint32_t* doc_ids;
        const float* tf_norms;
        const std::uint32_t* blk_max_docs;
        const float* blk_max_tf;
        std::size_t n_ps;
        std::size_t n_bs;
        double idf;
        double max_score;
        std::size_t pos;
        std::size_t blk;
        std::uint32_t cur_doc;

        [[nodiscard]] inline bool exhausted() const noexcept { return cur_doc == kSentinelDoc; }
        [[nodiscard]] inline float tf_norm() const noexcept { return tf_norms[pos]; }
        [[nodiscard]] inline double current_block_max() const noexcept { return static_cast<double>(blk_max_tf[blk]) * idf; }
        [[nodiscard]] inline std::uint32_t current_block_end_doc() const noexcept { return blk_max_docs[blk]; }

        inline void step_one() noexcept {
            ++pos;
            if (pos < n_ps) [[likely]] {
                cur_doc = doc_ids[pos];
                blk = pos >> 6; // kBlockDocs == 64
            } else {
                cur_doc = kSentinelDoc;
            }
        }

        inline void advance_by(std::size_t delta) noexcept {
            pos += delta;
            if (pos < n_ps) [[likely]] {
                cur_doc = doc_ids[pos];
                blk = pos >> 6;
            } else {
                pos = n_ps;
                cur_doc = kSentinelDoc;
            }
        }

        inline void advance_to(std::uint32_t target) noexcept {
            if (cur_doc >= target) return;
            // Fast next-block check + exponential galloping search over SoA 64-doc skip blocks
            if (blk_max_docs[blk] < target) {
                ++blk;
                if (blk < n_bs && blk_max_docs[blk] < target) {
                    std::size_t step = 1;
                    while (blk + step < n_bs && blk_max_docs[blk + step] < target) {
                        blk += step;
                        step <<= 1;
                    }
                    std::size_t lo_b = blk + 1;
                    const std::size_t hi_b = std::min(n_bs, blk + step + 1);
                    std::size_t len_b = hi_b - lo_b;
                    while (len_b > 1) {
                        const std::size_t half = len_b >> 1;
                        const std::size_t mid = lo_b + half;
                        lo_b = (blk_max_docs[mid] < target) ? mid : lo_b;
                        len_b -= half;
                    }
                    if (lo_b < hi_b && blk_max_docs[lo_b] < target) ++lo_b;
                    blk = lo_b;
                }
            }
            if (blk >= n_bs) {
                pos = n_ps;
                cur_doc = kSentinelDoc;
                return;
            }
            std::size_t lo = std::max(pos + 1, blk << 6);
            const std::size_t hi = std::min(n_ps, (blk + 1) << 6);
            if (lo < hi && doc_ids[lo] < target) {
                ++lo;
                std::size_t len = hi - lo;
                while (len > 1) {
                    const std::size_t half = len >> 1;
                    const std::size_t mid = lo + half;
                    lo = (doc_ids[mid] < target) ? mid : lo;
                    len -= half;
                }
                if (lo < hi && doc_ids[lo] < target) ++lo;
            }
            pos = lo;
            if (pos < n_ps) {
                cur_doc = doc_ids[pos];
                blk = pos >> 6;
            } else {
                cur_doc = kSentinelDoc;
            }
        }
    };

    for (const auto& sref : impl_->segments) {
        if (sref.live_count == 0) continue;
        const auto& seg = *sref.seg;
        const AnalyzedDoc* const* seg_docs = seg.doc_ptrs.data();
        const DocQuickMeta* const seg_meta = seg.doc_meta.data();
        const bool all_alive = (sref.live_count == seg.docs.size());
        const bool compact_single = seg.posting_doc_ids.empty();

        SegTermCursor stack_cursors[8];
        std::size_t active_n = 0;
        std::vector<SegTermCursor> overflow_cursors;
        for (const auto& qt : qterms) {
            const auto* tpb_ptr = seg.postings.find(qt.hash);
            if (!tpb_ptr) continue;
            const auto& tpb = *tpb_ptr;
            const std::uint32_t* dptr = compact_single ? &SearchSegment::kZeroDocId : (seg.posting_doc_ids.data() + tpb.posting_offset);
            const float* tptr = compact_single ? &tpb.max_tf_norm : (seg.posting_tf_norms.data() + tpb.posting_offset);
            const std::uint32_t* bdptr = compact_single ? &SearchSegment::kZeroDocId : (seg.block_max_docs.data() + tpb.block_offset);
            const float* btptr = compact_single ? &tpb.max_tf_norm : (seg.block_max_tf_norms.data() + tpb.block_offset);
            const std::size_t n_bs = seg.term_block_count(tpb);
            SegTermCursor cur{
                dptr,
                tptr,
                bdptr,
                btptr,
                tpb.posting_count,
                n_bs,
                qt.idf,
                static_cast<double>(tpb.max_tf_norm) * qt.idf,
                0,
                0,
                dptr[0],
            };
            if (active_n < 8 && overflow_cursors.empty()) {
                stack_cursors[active_n++] = cur;
            } else {
                if (overflow_cursors.empty()) overflow_cursors.assign(stack_cursors, stack_cursors + 8);
                overflow_cursors.push_back(cur);
                active_n = overflow_cursors.size();
            }
        }
        if (active_n == 0) continue;
        SegTermCursor* cursors = overflow_cursors.empty() ? stack_cursors : overflow_cursors.data();

        // Adaptive Fast Path 1: Single-term Block-Max 64-doc block skipping + SoA SIMD filter
        if (active_n == 1) {
            const auto& cur = cursors[0];
            const double idf = cur.idf;
            const auto tier = (1 >= required_primary)
                                  ? wire::PublicSearchMatchTier::Primary
                                  : wire::PublicSearchMatchTier::Relaxed;
            if (exact_single_latest && seg.docs_in_latest_order) {
                // The segment cannot contribute another Top-K result after its first K live matches.
                std::size_t selected = 0;
                for (std::size_t k = 0; k < cur.n_ps; ++k) {
                    const std::uint32_t d_id = cur.doc_ids[k];
                    if (!all_alive && !sref.is_alive(d_id)) continue;
                    push_top_k_meta(seg_docs, seg_meta, d_id, static_cast<double>(cur.tf_norms[k]) * idf, tier);
                    if (++selected == top_k) break;
                }
                continue;
            }

            auto& tier_count = tier == wire::PublicSearchMatchTier::Primary ? primary_matched : relaxed_matched;
            const bool can_count_ranked_blocks =
                !sort_latest && !has_filter && idf > 0.0 && seg.docs_in_latest_order;
            const std::size_t nblocks = cur.n_bs;
            for (std::size_t b = 0; b < nblocks; ++b) {
                double thresh = current_primary_threshold();
                if (idf > 0.0 && thresh > 0.0 && tier == wire::PublicSearchMatchTier::Primary &&
                    static_cast<double>(cur.blk_max_tf[b]) * idf < thresh - 1e-9) {
                    pruned_any_block = true;
                    continue; // Skip entire 64-doc block in 1 check!
                }
                const std::size_t s = b << 6;
                const std::size_t e = std::min(cur.n_ps, s + kBlockDocs);
                if (can_count_ranked_blocks && heap_sz == top_k && tier == heap_ptr[0].tier &&
                    static_cast<double>(cur.blk_max_tf[b]) * idf <= heap_ptr[0].score + 1e-12) {
                    const DocQuickMeta& newest = seg_meta[cur.doc_ids[s]];
                    const auto& cutoff = heap_ptr[0];
                    if (std::tie(newest.published_at_ms, newest.id) <=
                        std::tie(cutoff.published_at_ms, cutoff.article_id)) {
                        // The block cannot improve the heap, but its live matches still count.
                        std::int32_t count = static_cast<std::int32_t>(e - s);
                        if (!all_alive) {
                            if (cur.doc_ids[e - 1] - cur.doc_ids[s] == static_cast<std::uint32_t>(e - 1 - s)) {
                                count = static_cast<std::int32_t>(sref.count_alive_inclusive(cur.doc_ids[s], cur.doc_ids[e - 1]));
                            } else {
                                count = 0;
                                for (std::size_t k = s; k < e; ++k) count += sref.is_alive(cur.doc_ids[k]);
                            }
                        }
                        total_matched += count;
                        tier_count += count;
                        continue;
                    }
                }
                // Zero-pointer-chase SIMD scan when unfiltered, all_alive, heap full, and positive IDF!
                if (!sort_latest && !has_filter && all_alive && idf > 0.0 && heap_sz == top_k &&
                    tier == heap_ptr[0].tier) {
                    const std::int32_t blk_cnt = static_cast<std::int32_t>(e - s);
                    total_matched += blk_cnt;
                    tier_count += blk_cnt;
                    // Conservative float threshold slightly below exact double threshold to never miss tie-breaks
                    const double cut_d = heap_ptr[0].score - 1e-8;
                    [[maybe_unused]] const float min_tf = (cut_d > 0.0) ? static_cast<float>(cut_d / idf) : 0.0f;
                    std::size_t k = s;
#if defined(__aarch64__) || defined(__ARM_NEON)
                    alignas(16) static constexpr std::uint32_t kLaneBits[4] = {1u, 2u, 4u, 8u};
                    const float32x4_t vmin = vdupq_n_f32(min_tf);
                    const uint32x4_t vbits = vld1q_u32(kLaneBits);
                    for (; k + 4 <= e; k += 4) {
                        const uint32x4_t cmp = vcgeq_f32(vld1q_f32(cur.tf_norms + k), vmin);
                        if (vmaxvq_u32(cmp) == 0u) continue;
                        std::uint32_t mask = vaddvq_u32(vandq_u32(cmp, vbits));
                        while (mask != 0u) {
                            const unsigned j = static_cast<unsigned>(std::countr_zero(mask));
                            mask &= mask - 1u;
                            const double sc = static_cast<double>(cur.tf_norms[k + j]) * idf;
                            if (sc >= heap_ptr[0].score - 1e-9) {
                                push_top_k_meta(seg_docs, seg_meta, cur.doc_ids[k + j], sc, tier);
                            }
                        }
                    }
#elif defined(__x86_64__) || defined(_M_X64)
                    if (k + 8 <= e && fsus::detail::has_avx2()) {
                        [&]() __attribute__((target("avx2"))) {
                            const auto cut = _mm256_set1_ps(min_tf);
                            for (; k + 8 <= e; k += 8) {
                                const auto scores = _mm256_loadu_ps(cur.tf_norms + k);
                                unsigned mask = _mm256_movemask_ps(_mm256_cmp_ps(scores, cut, _CMP_GE_OQ));
                                while (mask) {
                                    const auto idx = k + std::countr_zero(mask);
                                    mask &= mask - 1;
                                    const double sc = static_cast<double>(cur.tf_norms[idx]) * idf;
                                    if (sc >= heap_ptr[0].score - 1e-9)
                                        push_top_k_meta(seg_docs, seg_meta, cur.doc_ids[idx], sc, tier);
                                }
                            }
                        }();
                    }
                    const __m128 vmin = _mm_set1_ps(min_tf);
                    for (; k + 4 <= e; k += 4) {
                        std::uint32_t mask = static_cast<std::uint32_t>(_mm_movemask_ps(_mm_cmpge_ps(_mm_loadu_ps(cur.tf_norms + k), vmin)));
                        if (mask == 0u) continue;
                        while (mask != 0u) {
                            const unsigned j = static_cast<unsigned>(std::countr_zero(mask));
                            mask &= mask - 1u;
                            const double sc = static_cast<double>(cur.tf_norms[k + j]) * idf;
                            if (sc >= heap_ptr[0].score - 1e-9) {
                                push_top_k_meta(seg_docs, seg_meta, cur.doc_ids[k + j], sc, tier);
                            }
                        }
                    }
#endif
                    for (; k < e; ++k) {
                        const double sc = static_cast<double>(cur.tf_norms[k]) * idf;
                        if (sc >= heap_ptr[0].score - 1e-9) {
                            push_top_k_meta(seg_docs, seg_meta, cur.doc_ids[k], sc, tier);
                        }
                    }
                    continue;
                }
                for (std::size_t k = s; k < e; ++k) {
                    const std::uint32_t d_id = cur.doc_ids[k];
                    if (!all_alive && !sref.is_alive(d_id)) continue;
                    const double sc = static_cast<double>(cur.tf_norms[k]) * idf;
                    if (!has_filter) {
                        ++total_matched;
                        ++tier_count;
                        if (!sort_latest && heap_sz == top_k) {
                            if (tier == wire::PublicSearchMatchTier::Relaxed &&
                                heap_ptr[0].tier == wire::PublicSearchMatchTier::Primary) continue;
                            if (tier == heap_ptr[0].tier && sc < heap_ptr[0].score - 1e-9) continue;
                        }
                        push_top_k_meta(seg_docs, seg_meta, d_id, sc, tier);
                    } else {
                        const AnalyzedDoc* d = seg_docs[d_id];
                        if (!passes_filter(d->article)) continue;
                        ++total_matched;
                        ++tier_count;
                        push_top_k(d, sc, tier);
                    }
                }
            }
            continue;
        }

        // Adaptive Fast Path 2: Specialized Register-Resident 2-Term Block-Max WAND
        // Eliminates 64B cursor struct swaps & enables O(1) dense / SoA sparse exact-count rank-only skips!
        if (active_n == 2) {
            SegTermCursor c0 = cursors[0];
            SegTermCursor c1 = cursors[1];
            const double idf0 = c0.idf;
            const double idf1 = c1.idf;

            if (sort_latest && !has_filter && seg.docs_in_latest_order) {
                // Local document IDs are newest-first. Only the first K live union
                // matches can enter the global heap, but all matches must be counted.
                const auto count_matches = [&](std::uint32_t matched, std::int32_t count) noexcept {
                    total_matched += count;
                    if (matched >= required_primary) primary_matched += count;
                    else relaxed_matched += count;
                };
                std::size_t selected = 0;
                while (selected < top_k && (!c0.exhausted() || !c1.exhausted())) {
                    const std::uint32_t doc = std::min(c0.cur_doc, c1.cur_doc);
                    const bool m0 = c0.cur_doc == doc;
                    const bool m1 = c1.cur_doc == doc;
                    const std::uint32_t matched = static_cast<std::uint32_t>(m0) + static_cast<std::uint32_t>(m1);
                    if (all_alive || sref.is_alive(doc)) {
                        const double score = m0 && m1
                            ? static_cast<double>(c0.tf_norm()) * idf0 + static_cast<double>(c1.tf_norm()) * idf1
                            : m0 ? static_cast<double>(c0.tf_norm()) * idf0 : static_cast<double>(c1.tf_norm()) * idf1;
                        const auto tier = matched >= required_primary
                            ? wire::PublicSearchMatchTier::Primary
                            : wire::PublicSearchMatchTier::Relaxed;
                        count_matches(matched, 1);
                        push_top_k_meta(seg_docs, seg_meta, doc, score, tier);
                        ++selected;
                    }
                    if (m0) c0.step_one();
                    if (m1) c1.step_one();
                }

                // Do not load the tf_norms or article metadata in the count-only
                // suffix. A contiguous pair can be counted by interval arithmetic
                // (and the existing live-bitset popcount for retired documents).
                const auto contiguous = [](const SegTermCursor& c) noexcept {
                    return !c.exhausted() &&
                        c.doc_ids[c.n_ps - 1] - c.cur_doc == c.n_ps - c.pos - 1;
                };
                const auto count_interval = [&](std::uint32_t lo, std::uint32_t hi) noexcept {
                    return static_cast<std::int32_t>(all_alive ? hi - lo + 1 : sref.count_alive_inclusive(lo, hi));
                };
                if (contiguous(c0) && contiguous(c1)) {
                    const auto end0 = c0.doc_ids[c0.n_ps - 1];
                    const auto end1 = c1.doc_ids[c1.n_ps - 1];
                    const auto lo = std::max(c0.cur_doc, c1.cur_doc);
                    const auto hi = std::min(end0, end1);
                    const std::int32_t both = lo <= hi ? count_interval(lo, hi) : 0;
                    count_matches(2, both);
                    count_matches(1, count_interval(c0.cur_doc, end0) - both);
                    count_matches(1, count_interval(c1.cur_doc, end1) - both);
                    continue;
                }
                std::size_t p0 = c0.pos;
                std::size_t p1 = c1.pos;
                while (p0 < c0.n_ps && p1 < c1.n_ps) {
                    const std::uint32_t d0 = c0.doc_ids[p0];
                    const std::uint32_t d1 = c1.doc_ids[p1];
                    if (d0 == d1) {
                        if (all_alive || sref.is_alive(d0)) count_matches(2, 1);
                        ++p0;
                        ++p1;
                    } else if (d0 < d1) {
                        if (all_alive || sref.is_alive(d0)) count_matches(1, 1);
                        ++p0;
                    } else {
                        if (all_alive || sref.is_alive(d1)) count_matches(1, 1);
                        ++p1;
                    }
                }
                const auto count_tail = [&](const SegTermCursor& c, std::size_t pos) noexcept {
                    if (pos == c.n_ps) return;
                    if (all_alive) {
                        count_matches(1, static_cast<std::int32_t>(c.n_ps - pos));
                    } else if (c.doc_ids[c.n_ps - 1] - c.doc_ids[pos] == c.n_ps - pos - 1) {
                        count_matches(1, count_interval(c.doc_ids[pos], c.doc_ids[c.n_ps - 1]));
                    } else {
                        std::int32_t live = 0;
                        for (; pos < c.n_ps; ++pos) live += sref.is_alive(c.doc_ids[pos]);
                        count_matches(1, live);
                    }
                };
                count_tail(c0, p0);
                count_tail(c1, p1);
                continue;
            }

            const bool can_match_primary = (2 >= required_primary);
            const bool both_idf_pos = (idf0 > 0.0 && idf1 > 0.0);
            const double max_pair_ub = c0.max_score + c1.max_score;
            std::uint32_t checked_blk_until = 0;
            bool checked_blk_valid = false;
            double checked_blk_ub = 0.0;

            while (!c0.exhausted() && !c1.exhausted()) {
                const double thresh = current_primary_threshold();
                if (thresh > 0.0 && can_match_primary) {
                    if (both_idf_pos && max_pair_ub < thresh - 1e-9) {
                        pruned_any_block = true;
                        break;
                    }
                    if (c0.cur_doc != c1.cur_doc) {
                        if (c0.cur_doc < c1.cur_doc) c0.advance_to(c1.cur_doc);
                        else c1.advance_to(c0.cur_doc);
                        checked_blk_valid = false;
                        continue;
                    }
                    const std::uint32_t cand_doc = c0.cur_doc;
                    if (both_idf_pos) {
                        if (!checked_blk_valid || cand_doc > checked_blk_until) [[unlikely]] {
                            checked_blk_ub = c0.current_block_max() + c1.current_block_max();
                            checked_blk_until = std::min(c0.current_block_end_doc(), c1.current_block_end_doc());
                            checked_blk_valid = true;
                        }
                        if (checked_blk_ub < thresh - 1e-9) {
                            pruned_any_block = true;
                            const std::uint32_t skip_to = (checked_blk_until < kSentinelDoc) ? (checked_blk_until + 1) : checked_blk_until;
                            const std::uint32_t target = std::max(cand_doc + 1, skip_to);
                            c0.advance_to(target);
                            c1.advance_to(target);
                            checked_blk_valid = false;
                            continue;
                        }
                        // Rank-only exact-count block skip: when max block score cannot exceed heap cutoff
                        // and segment is newest-first, no doc in [cand_doc..checked_blk_until] can enter Top-K!
                        if (seg.docs_in_latest_order && !has_filter && checked_blk_ub <= thresh + 1e-12) {
                            const auto& newest = seg_docs[cand_doc]->article;
                            const auto& cutoff = heap_ptr[0];
                            if (std::tie(newest.published_at_ms, newest.id) <=
                                std::tie(cutoff.published_at_ms, cutoff.article_id)) {
                                // Whole-segment O(1) finish when global max_pair_ub <= thresh and both lists are contiguous to end!
                                if (max_pair_ub <= thresh + 1e-12 &&
                                    (c0.doc_ids[c0.n_ps - 1] - cand_doc == static_cast<std::uint32_t>((c0.n_ps - 1) - c0.pos)) &&
                                    (c1.doc_ids[c1.n_ps - 1] - cand_doc == static_cast<std::uint32_t>((c1.n_ps - 1) - c1.pos))) {
                                    const std::uint32_t run_len = static_cast<std::uint32_t>(std::min(c0.n_ps - c0.pos, c1.n_ps - c1.pos));
                                    const std::int32_t live = all_alive
                                        ? static_cast<std::int32_t>(run_len)
                                        : static_cast<std::int32_t>(sref.count_alive_inclusive(cand_doc, cand_doc + run_len - 1));
                                    total_matched += live;
                                    primary_matched += live;
                                    break;
                                }
                                const std::size_t e0 = std::min(c0.n_ps, (c0.blk + 1) << 6);
                                const std::size_t e1 = std::min(c1.n_ps, (c1.blk + 1) << 6);
                                if ((c0.doc_ids[e0 - 1] - cand_doc == static_cast<std::uint32_t>((e0 - 1) - c0.pos)) &&
                                    (c1.doc_ids[e1 - 1] - cand_doc == static_cast<std::uint32_t>((e1 - 1) - c1.pos))) {
                                    // Both posting ranges are contiguous -> O(1) exact intersection!
                                    const std::uint32_t run_len = checked_blk_until - cand_doc + 1;
                                    const std::int32_t live = all_alive
                                        ? static_cast<std::int32_t>(run_len)
                                        : static_cast<std::int32_t>(sref.count_alive_inclusive(cand_doc, checked_blk_until));
                                    total_matched += live;
                                    primary_matched += live;
                                    c0.advance_by(run_len);
                                    c1.advance_by(run_len);
                                    checked_blk_valid = false;
                                    continue;
                                }
                                // Vectorized 4x4 SIMD sparse SoA doc_id intersection with zero float / AnalyzedDoc loads!
                                std::size_t p0 = c0.pos;
                                std::size_t p1 = c1.pos;
                                const std::uint32_t* d0_arr = c0.doc_ids;
                                const std::uint32_t* d1_arr = c1.doc_ids;
                                auto trim_end = [checked_blk_until](const std::uint32_t* arr, std::size_t lo, std::size_t hi) noexcept {
                                    if (lo < hi && arr[hi - 1] > checked_blk_until) {
                                        std::size_t len = hi - lo;
                                        while (len > 1) {
                                            const std::size_t half = len >> 1;
                                            const std::size_t mid = lo + half;
                                            lo = (arr[mid] <= checked_blk_until) ? mid : lo;
                                            len -= half;
                                        }
                                        if (lo < hi && arr[lo] <= checked_blk_until) ++lo;
                                        return lo;
                                    }
                                    return hi;
                                };
                                const std::size_t lim0 = trim_end(d0_arr, p0, e0);
                                const std::size_t lim1 = trim_end(d1_arr, p1, e1);
                                std::int32_t live = 0;
#if defined(__aarch64__) || defined(__ARM_NEON)
                                alignas(16) static constexpr std::uint32_t kLaneBitsI[4] = {1u, 2u, 4u, 8u};
                                const uint32x4_t vbits_i = vld1q_u32(kLaneBitsI);
                                while (p0 + 4 <= lim0 && p1 + 4 <= lim1) {
                                    const uint32x4_t a = vld1q_u32(d0_arr + p0);
                                    const uint32x4_t b = vld1q_u32(d1_arr + p1);
                                    uint32x4_t m = vceqq_u32(a, vdupq_laneq_u32(b, 0));
                                    m = vorrq_u32(m, vceqq_u32(a, vdupq_laneq_u32(b, 1)));
                                    m = vorrq_u32(m, vceqq_u32(a, vdupq_laneq_u32(b, 2)));
                                    m = vorrq_u32(m, vceqq_u32(a, vdupq_laneq_u32(b, 3)));
                                    if (all_alive) {
                                        live -= vaddvq_s32(vreinterpretq_s32_u32(m));
                                    } else if (vmaxvq_u32(m) != 0u) {
                                        std::uint32_t mask = vaddvq_u32(vandq_u32(m, vbits_i));
                                        while (mask != 0u) {
                                            const unsigned j = static_cast<unsigned>(std::countr_zero(mask));
                                            mask &= mask - 1u;
                                            if (sref.is_alive(d0_arr[p0 + j])) ++live;
                                        }
                                    }
                                    const std::uint32_t a_last = d0_arr[p0 + 3];
                                    const std::uint32_t b_last = d1_arr[p1 + 3];
                                    p0 += (a_last <= b_last) ? 4 : 0;
                                    p1 += (b_last <= a_last) ? 4 : 0;
                                }
#elif defined(__x86_64__) || defined(_M_X64)
                                if (p0 + 8 <= lim0 && p1 + 8 <= lim1 && fsus::detail::has_avx2()) {
                                    [&]() __attribute__((target("avx2"))) {
                                        while (p0 + 8 <= lim0 && p1 + 8 <= lim1) {
                                            const auto a = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(d0_arr + p0));
                                            auto hits = _mm256_setzero_si256();
                                            #pragma clang loop unroll(full)
                                            for (int lane = 0; lane < 8; ++lane)
                                                hits |= _mm256_cmpeq_epi32(a, _mm256_set1_epi32(d1_arr[p1 + lane]));
                                            unsigned mask = _mm256_movemask_ps(_mm256_castsi256_ps(hits));
                                            if (all_alive) live += std::popcount(mask);
                                            else while (mask) {
                                                if (sref.is_alive(d0_arr[p0 + std::countr_zero(mask)])) ++live;
                                                mask &= mask - 1;
                                            }
                                            const auto last0 = d0_arr[p0 + 7], last1 = d1_arr[p1 + 7];
                                            if (last0 <= last1) p0 += 8;
                                            if (last1 <= last0) p1 += 8;
                                        }
                                    }();
                                }
                                while (p0 + 4 <= lim0 && p1 + 4 <= lim1) {
                                    const __m128i a = _mm_loadu_si128(reinterpret_cast<const __m128i*>(d0_arr + p0));
                                    const __m128i b = _mm_loadu_si128(reinterpret_cast<const __m128i*>(d1_arr + p1));
                                    __m128i m = _mm_cmpeq_epi32(a, _mm_shuffle_epi32(b, _MM_SHUFFLE(0, 0, 0, 0)));
                                    m = _mm_or_si128(m, _mm_cmpeq_epi32(a, _mm_shuffle_epi32(b, _MM_SHUFFLE(1, 1, 1, 1))));
                                    m = _mm_or_si128(m, _mm_cmpeq_epi32(a, _mm_shuffle_epi32(b, _MM_SHUFFLE(2, 2, 2, 2))));
                                    m = _mm_or_si128(m, _mm_cmpeq_epi32(a, _mm_shuffle_epi32(b, _MM_SHUFFLE(3, 3, 3, 3))));
                                    std::uint32_t mask = static_cast<std::uint32_t>(_mm_movemask_ps(_mm_castsi128_ps(m)));
                                    if (all_alive) {
                                        live += std::popcount(mask);
                                    } else {
                                        while (mask != 0u) {
                                            const unsigned j = static_cast<unsigned>(std::countr_zero(mask));
                                            mask &= mask - 1u;
                                            if (sref.is_alive(d0_arr[p0 + j])) ++live;
                                        }
                                    }
                                    const std::uint32_t a_last = d0_arr[p0 + 3];
                                    const std::uint32_t b_last = d1_arr[p1 + 3];
                                    p0 += (a_last <= b_last) ? 4 : 0;
                                    p1 += (b_last <= a_last) ? 4 : 0;
                                }
#endif
                                while (p0 < lim0 && p1 < lim1) {
                                    const std::uint32_t v0 = d0_arr[p0];
                                    const std::uint32_t v1 = d1_arr[p1];
                                    if (v0 == v1) {
                                        if (all_alive || sref.is_alive(v0)) ++live;
                                        ++p0;
                                        ++p1;
                                    } else if (v0 < v1) {
                                        ++p0;
                                    } else {
                                        ++p1;
                                    }
                                }
                                total_matched += live;
                                primary_matched += live;
                                c0.pos = lim0;
                                if (lim0 < c0.n_ps) { c0.cur_doc = d0_arr[lim0]; c0.blk = lim0 >> 6; } else c0.cur_doc = kSentinelDoc;
                                c1.pos = lim1;
                                if (lim1 < c1.n_ps) { c1.cur_doc = d1_arr[lim1]; c1.blk = lim1 >> 6; } else c1.cur_doc = kSentinelDoc;
                                checked_blk_valid = false;
                                continue;
                            }
                        }
                    }
                    const double score = static_cast<double>(c0.tf_norm()) * idf0 + static_cast<double>(c1.tf_norm()) * idf1;
                    c0.step_one();
                    c1.step_one();
                    if (all_alive || sref.is_alive(cand_doc)) [[likely]] {
                        if (!has_filter) [[likely]] {
                            ++total_matched;
                            ++primary_matched;
                            if (score >= thresh - 1e-9) {
                                push_top_k_meta(seg_docs, seg_meta, cand_doc, score, wire::PublicSearchMatchTier::Primary);
                            }
                        } else {
                            const AnalyzedDoc* d = seg_docs[cand_doc];
                            if (passes_filter(d->article)) {
                                ++total_matched;
                                ++primary_matched;
                                if (score >= thresh - 1e-9) {
                                    push_top_k(d, score, wire::PublicSearchMatchTier::Primary);
                                }
                            }
                        }
                    }
                    continue;
                }

                // Standard 2-term DAAT union step
                std::uint32_t cand_doc = 0;
                double score = 0.0;
                std::uint32_t matched_terms = 0;
                if (c0.cur_doc == c1.cur_doc) {
                    cand_doc = c0.cur_doc;
                    score = static_cast<double>(c0.tf_norm()) * idf0 + static_cast<double>(c1.tf_norm()) * idf1;
                    matched_terms = 2;
                    c0.step_one();
                    c1.step_one();
                } else if (c0.cur_doc < c1.cur_doc) {
                    cand_doc = c0.cur_doc;
                    score = static_cast<double>(c0.tf_norm()) * idf0;
                    matched_terms = 1;
                    c0.step_one();
                } else {
                    cand_doc = c1.cur_doc;
                    score = static_cast<double>(c1.tf_norm()) * idf1;
                    matched_terms = 1;
                    c1.step_one();
                }
                if (!all_alive && !sref.is_alive(cand_doc)) continue;
                const auto tier = (matched_terms >= required_primary)
                                      ? wire::PublicSearchMatchTier::Primary
                                      : wire::PublicSearchMatchTier::Relaxed;
                if (!has_filter) {
                    ++total_matched;
                    if (tier == wire::PublicSearchMatchTier::Primary) ++primary_matched;
                    else ++relaxed_matched;
                    if (!sort_latest && heap_sz == top_k) {
                        if (tier == wire::PublicSearchMatchTier::Relaxed &&
                            heap_ptr[0].tier == wire::PublicSearchMatchTier::Primary) continue;
                        if (tier == heap_ptr[0].tier && score < heap_ptr[0].score - 1e-9) continue;
                    }
                    push_top_k_meta(seg_docs, seg_meta, cand_doc, score, tier);
                } else {
                    const AnalyzedDoc* d = seg_docs[cand_doc];
                    if (!passes_filter(d->article)) continue;
                    ++total_matched;
                    if (tier == wire::PublicSearchMatchTier::Primary) ++primary_matched;
                    else ++relaxed_matched;
                    push_top_k(d, score, tier);
                }
            }

            // Drain any remaining single cursor if we are not in strict primary-pruning mode
            if (!c0.exhausted() || !c1.exhausted()) {
                if (current_primary_threshold() > 0.0 && can_match_primary) {
                    pruned_any_block = true;
                } else {
                    SegTermCursor& rem = c0.exhausted() ? c1 : c0;
                    const double rem_idf = rem.idf;
                    const auto rem_tier = (1 >= required_primary)
                                              ? wire::PublicSearchMatchTier::Primary
                                              : wire::PublicSearchMatchTier::Relaxed;
                    while (!rem.exhausted()) {
                        const std::uint32_t cand_doc = rem.cur_doc;
                        const double score = static_cast<double>(rem.tf_norm()) * rem_idf;
                        rem.step_one();
                        if (!all_alive && !sref.is_alive(cand_doc)) continue;
                        if (!has_filter) {
                            ++total_matched;
                            if (rem_tier == wire::PublicSearchMatchTier::Primary) ++primary_matched;
                            else ++relaxed_matched;
                            if (!sort_latest && heap_sz == top_k) {
                                if (rem_tier == wire::PublicSearchMatchTier::Relaxed &&
                                    heap_ptr[0].tier == wire::PublicSearchMatchTier::Primary) continue;
                                if (rem_tier == heap_ptr[0].tier && score < heap_ptr[0].score - 1e-9) continue;
                            }
                            push_top_k_meta(seg_docs, seg_meta, cand_doc, score, rem_tier);
                        } else {
                            const AnalyzedDoc* d = seg_docs[cand_doc];
                            if (!passes_filter(d->article)) continue;
                            ++total_matched;
                            if (rem_tier == wire::PublicSearchMatchTier::Primary) ++primary_matched;
                            else ++relaxed_matched;
                            push_top_k(d, score, rem_tier);
                        }
                    }
                }
            }
            continue;
        }

        // Adaptive Fast Path 3: General Multi-Term (3+ terms) Document-at-a-Time (DAAT) Block-Max WAND
        // Sorts compact 8-byte (cur_doc, idx) OrderSlots instead of copying 88-byte SegTermCursor structs!
        const bool can_match_primary = (active_n >= required_primary);
        bool all_idf_pos = true;
        for (std::size_t ci = 0; ci < active_n; ++ci) {
            if (cursors[ci].idf <= 0.0) { all_idf_pos = false; break; }
        }
        struct OrderSlot {
            std::uint32_t cur_doc;
            std::uint32_t idx;
        };
        OrderSlot stack_order[32];
        std::vector<OrderSlot> overflow_order;
        OrderSlot* order = stack_order;
        if (active_n > 32) {
            overflow_order.resize(active_n);
            order = overflow_order.data();
        }
        for (std::size_t ci = 0; ci < active_n; ++ci) {
            order[ci] = OrderSlot{cursors[ci].cur_doc, static_cast<std::uint32_t>(ci)};
        }

        std::uint32_t checked_blk_until = 0;
        bool checked_blk_valid = false;
        double checked_blk_ub = 0.0;

        while (active_n > 0) {
            // Compact any exhausted cursors in-place on 8-byte OrderSlots
            for (std::size_t ci = active_n; ci > 0; --ci) {
                if (order[ci - 1].cur_doc == kSentinelDoc) [[unlikely]] {
                    if (ci - 1 != active_n - 1) order[ci - 1] = order[active_n - 1];
                    --active_n;
                    checked_blk_valid = false;
                }
            }
            if (active_n == 0) break;

            // Inline insertion sort 8-byte OrderSlots by cur_doc (zero 88-byte cursor copies or indirections!)
            for (std::size_t ci = 1; ci < active_n; ++ci) {
                const OrderSlot key = order[ci];
                std::size_t cj = ci;
                while (cj > 0 && order[cj - 1].cur_doc > key.cur_doc) {
                    order[cj] = order[cj - 1];
                    --cj;
                }
                order[cj] = key;
            }

            const double thresh = current_primary_threshold();
            if (thresh > 0.0 && can_match_primary) {
                // Once heap is full of Primary hits, Relaxed hits can never beat them — run strict Block-Max WAND!
                if (active_n < required_primary) {
                    pruned_any_block = true;
                    break;
                }
                const std::uint32_t max_doc = order[active_n - 1].cur_doc;
                if (order[0].cur_doc < max_doc) {
                    if (all_idf_pos) {
                        double ub = 0.0;
                        for (std::size_t ci = 0; ci < active_n; ++ci) ub += cursors[order[ci].idx].max_score;
                        if (ub < thresh - 1e-9) {
                            pruned_any_block = true;
                            break;
                        }
                    }
                    for (std::size_t ci = 0; ci < active_n; ++ci) {
                        auto& c = cursors[order[ci].idx];
                        c.advance_to(max_doc);
                        order[ci].cur_doc = c.cur_doc;
                    }
                    checked_blk_valid = false;
                    continue;
                }
                // All cursors aligned at `cand_doc` — recompute 64-doc block-max UB ONLY on block boundary transitions!
                const std::uint32_t cand_doc = order[0].cur_doc;
                if (all_idf_pos) {
                    if (!checked_blk_valid || cand_doc > checked_blk_until) [[unlikely]] {
                        double block_ub = 0.0;
                        std::uint32_t min_blk_end = kSentinelDoc;
                        for (std::size_t ci = 0; ci < active_n; ++ci) {
                            const auto& c = cursors[order[ci].idx];
                            block_ub += c.current_block_max();
                            min_blk_end = std::min(min_blk_end, c.current_block_end_doc());
                        }
                        checked_blk_ub = block_ub;
                        checked_blk_until = min_blk_end;
                        checked_blk_valid = true;
                    }
                    if (checked_blk_ub < thresh - 1e-9) {
                        pruned_any_block = true;
                        const std::uint32_t skip_to = (checked_blk_until < kSentinelDoc) ? (checked_blk_until + 1) : checked_blk_until;
                        const std::uint32_t target = std::max(cand_doc + 1, skip_to);
                        for (std::size_t ci = 0; ci < active_n; ++ci) {
                            auto& c = cursors[order[ci].idx];
                            c.advance_to(target);
                            order[ci].cur_doc = c.cur_doc;
                        }
                        checked_blk_valid = false;
                        continue;
                    }
                }
                // Evaluate candidate doc
                double score = 0.0;
                for (std::size_t ci = 0; ci < active_n; ++ci) {
                    auto& c = cursors[order[ci].idx];
                    score += static_cast<double>(c.tf_norm()) * c.idf;
                    c.step_one();
                    order[ci].cur_doc = c.cur_doc;
                }
                if (all_alive || sref.is_alive(cand_doc)) [[likely]] {
                    if (!has_filter) [[likely]] {
                        ++total_matched;
                        ++primary_matched;
                        if (score >= thresh - 1e-9) {
                            push_top_k_meta(seg_docs, seg_meta, cand_doc, score, wire::PublicSearchMatchTier::Primary);
                        }
                    } else {
                        const AnalyzedDoc* d = seg_docs[cand_doc];
                        if (passes_filter(d->article)) {
                            ++total_matched;
                            ++primary_matched;
                            if (score >= thresh - 1e-9) {
                                push_top_k(d, score, wire::PublicSearchMatchTier::Primary);
                            }
                        }
                    }
                }
                continue;
            }

            // Standard DAAT union pass (collects both Primary and Relaxed while heap has room or exact mode active)
            const std::uint32_t cand_doc = order[0].cur_doc;
            double score = 0.0;
            std::uint32_t matched_terms = 0;
            for (std::size_t ci = 0; ci < active_n; ++ci) {
                if (order[ci].cur_doc == cand_doc) {
                    auto& c = cursors[order[ci].idx];
                    score += static_cast<double>(c.tf_norm()) * c.idf;
                    ++matched_terms;
                    c.step_one();
                    order[ci].cur_doc = c.cur_doc;
                } else {
                    break;
                }
            }
            if (!all_alive && !sref.is_alive(cand_doc)) continue;
            auto tier = (matched_terms >= required_primary)
                            ? wire::PublicSearchMatchTier::Primary
                            : wire::PublicSearchMatchTier::Relaxed;
            if (!has_filter) {
                ++total_matched;
                if (tier == wire::PublicSearchMatchTier::Primary) ++primary_matched;
                else ++relaxed_matched;
                if (!sort_latest && heap_sz == top_k) {
                    if (tier == wire::PublicSearchMatchTier::Relaxed &&
                        heap_ptr[0].tier == wire::PublicSearchMatchTier::Primary) continue;
                    if (tier == heap_ptr[0].tier && score < heap_ptr[0].score - 1e-9) continue;
                }
                push_top_k_meta(seg_docs, seg_meta, cand_doc, score, tier);
            } else {
                const AnalyzedDoc* d = seg_docs[cand_doc];
                if (!passes_filter(d->article)) continue;
                ++total_matched;
                if (tier == wire::PublicSearchMatchTier::Primary) ++primary_matched;
                else ++relaxed_matched;
                push_top_k(d, score, tier);
            }
        }
    }

    // Sort only the tiny Top-K heap (inline insertion sort for <= 16 avoids __introsort call!)
    if (heap_sz <= 16) [[likely]] {
        for (std::size_t i = 1; i < heap_sz; ++i) {
            HeapItem key = heap_ptr[i];
            std::size_t j = i;
            while (j > 0 && ranks_ahead(key, heap_ptr[j - 1])) {
                heap_ptr[j] = heap_ptr[j - 1];
                --j;
            }
            heap_ptr[j] = key;
        }
    } else {
        std::sort(heap_ptr, heap_ptr + heap_sz, ranks_ahead);
    }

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
        out.page_hits.resize(take_n);
        // Lazy snippet & UTF-16 highlight extraction directly into SearchHit (zero intermediate allocs/moves!)
        for (std::size_t i = 0; i < take_n; ++i) {
            const auto& hi = heap_ptr[offset + i];
            auto& hit = out.page_hits[i];
            hit.article_id = hi.doc->article.id;
            hit.score = hi.score;
            hit.match_tier = hi.tier;
            extract_snippet_and_highlights_into(hi.doc->article, hi.doc->plain_body, unique_hashes, ascii_qfilter, hit);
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

PublicSearchEngine::CachedFrame::CachedFrame(
    std::vector<std::uint8_t> frame, bool in_cache, std::uint32_t search_total)
    : raw(std::move(frame)),
      may_cache_gzip(in_cache && raw.capacity() <= BoundedSearchFrameCache::MaxBytesPerShard / 2),
      search_total(search_total) {}

std::shared_ptr<const PublicSearchEngine::CachedFrame> PublicSearchEngine::try_get_cached_frame_nonblocking(
    std::string_view cache_key) const noexcept {
    if (!impl_) return nullptr;
    auto* cache = impl_->frame_cache_ptr.load(std::memory_order_acquire);
    if (!cache) return nullptr;
    return cache->try_get_nonblocking(cache_key);
}

PublicSearchEngine::CachedFrameBorrow PublicSearchEngine::try_borrow_cached_frame_nonblocking(
    std::string_view cache_key) const noexcept {
    CachedFrameBorrow out;
    if (!impl_) return out;
    auto* cache = impl_->frame_cache_ptr.load(std::memory_order_acquire);
    if (!cache) return out;
    out.frame_ = cache->borrow_frame_nonblocking(cache_key, out.pin_);
    return out;
}

std::shared_ptr<const PublicSearchEngine::CachedFrame> PublicSearchEngine::get_or_compute_cached_frame(
    std::string_view cache_key,
    const std::function<std::vector<std::uint8_t>()>& compute_fn) const {
    if (!impl_) return std::make_shared<CachedFrame>(compute_fn(), false);
    return impl_->ensure_frame_cache().get_or_compute(cache_key, compute_fn);
}

std::shared_ptr<const PublicSearchEngine::CachedFrame> PublicSearchEngine::get_or_compute_cached_frame(
    std::string_view cache_key,
    const std::function<std::pair<std::vector<std::uint8_t>, std::uint32_t>()>& compute_fn) const {
    if (!impl_) {
        auto computed = compute_fn();
        return std::make_shared<CachedFrame>(std::move(computed.first), false, computed.second);
    }
    return impl_->ensure_frame_cache().get_or_compute(cache_key, compute_fn);
}

void PublicSearchEngine::prepare_cached_frame_gzip(std::string_view cache_key, const CachedFrame& frame) const {
    if (!impl_ || !frame.may_cache_gzip) return;
    std::call_once(frame.gzip_once_, [&]() {
        auto gzip = zip::gzip_compress(frame.raw, 1);
        if (gzip.size() + 64 < frame.raw.size()) {
            if (frame.raw.capacity() + gzip.capacity() > BoundedSearchFrameCache::MaxBytesPerShard) {
                gzip.shrink_to_fit();
            }
            if (!impl_->ensure_frame_cache().charge_gzip(cache_key, frame, gzip.capacity())) return;
            frame.gzip_ = std::move(gzip);
        }
        frame.gzip_resolved_.store(true, std::memory_order_release);
    });
}

std::vector<std::uint8_t> PublicSearchEngine::encode_legacy_fas4_frame(
    std::int64_t /*generation*/,
    std::span<const SearchHit> hits,
    std::span<const PublishedArticleRecord> all_articles) const {
    using namespace wire;
    struct HitMetaView {
        std::int32_t id = 0;
        std::int32_t views = 0;
        std::int64_t created_at_ms = 0;
        std::int32_t category_id = 0;
        std::int64_t revision = 1;
        std::int32_t revision_no = 1;
        std::int64_t published_generation = 1;
        std::int32_t publication_no = 1;
        std::string_view title;
        std::string_view summary;
        std::string_view category_name;
        std::span<const ArticleTag> tags;

        static HitMetaView from(const SearchDocRecord& r) noexcept {
            return {r.id, r.views, r.created_at_ms, r.category_id, r.revision, r.revision_no,
                    r.published_generation, r.publication_no, r.title(), r.summary(),
                    r.category_name, r.tags};
        }
        static HitMetaView from(const PublishedArticleRecord& r) noexcept {
            return {r.id, r.views, r.created_at_ms, r.category_id, r.revision, r.revision_no,
                    r.published_generation, r.publication_no, r.title(), r.summary(),
                    r.category_name, r.tags};
        }
    };
    // O(1) article lookup via impl_->doc_loc_by_id (eliminates per-request O(N) unordered_map rebuild!)
    std::vector<HitMetaView> matched;
    matched.reserve(hits.size());
    std::size_t var_bytes = 0;

    std::unordered_map<std::int32_t, const PublishedArticleRecord*> fallback_map;
    for (const auto& h : hits) {
        std::optional<HitMetaView> v;
        if (impl_) {
            if (const auto* d = impl_->find_doc(h.article_id)) v = HitMetaView::from(d->article);
        }
        if (!v) {
            if (fallback_map.empty() && !all_articles.empty()) {
                fallback_map.reserve(all_articles.size());
                for (const auto& ar : all_articles) fallback_map[ar.id] = &ar;
            }
            if (auto it = fallback_map.find(h.article_id); it != fallback_map.end()) {
                v = HitMetaView::from(*it->second);
            }
        }
        if (!v) continue;
        var_bytes += v->summary.size() + v->tags.size() * layouts::ArticleSearchTagPodSize;
        matched.push_back(*v);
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
    for (const auto& a : matched) {
        const auto summary = a.summary;
        std::uint8_t* rec = bytes + off;
        write_i32_le(rec + layouts::ArticleIdOffset, a.id);
        write_i32_le(rec + layouts::ArticleViewsOffset, a.views);
        write_i64_le(rec + layouts::ArticleCreatedAtOffset, a.created_at_ms);
        write_i32_le(rec + layouts::ArticleCategoryIdOffset, a.category_id);
        copy_utf8_trunc(rec + layouts::ArticleSearchTitleOffset, layouts::ArticleSearchTitleBytes, a.title);
        if (a.category_id > 0) {
            copy_utf8_trunc(rec + layouts::ArticleSearchCategoryOffset, layouts::ArticleSearchCategoryBytes, a.category_name);
        }
        write_i32_le(rec + layouts::ArticleSearchSummaryOffset, 0);
        write_i32_le(rec + layouts::ArticleSearchSummaryOffset + 4, static_cast<std::int32_t>(summary.size()));
        rec[layouts::ArticleSearchDeletedOffset + 1] = 1;
        off += layouts::ArticleSearchItemPodSize;

        write_i32_le(bytes + off, static_cast<std::int32_t>(a.tags.size()));
        off += 4;
        for (const auto& t : a.tags) {
            std::uint8_t* trec = bytes + off;
            write_i32_le(trec + 0, t.id);
            copy_utf8_trunc(trec + 4, layouts::ArticleSearchTagPodSize - 4, t.name);
            off += layouts::ArticleSearchTagPodSize;
        }

        write_i32_le(bytes + off, static_cast<std::int32_t>(summary.size()));
        off += 4;
        if (!summary.empty()) {
            std::memcpy(bytes + off, summary.data(), summary.size());
            off += summary.size();
        }

        std::uint8_t* coord = bytes + off;
        write_i64_le(coord + 0, a.revision);
        write_i32_le(coord + 8, a.revision_no > 0 ? a.revision_no : static_cast<std::int32_t>(a.revision));
        write_i64_le(coord + 12, a.published_generation);
        write_i32_le(coord + 20, a.publication_no > 0 ? a.publication_no : 1);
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

    // Resolve matched article views with zero string/vector copies
    struct ResolvedHit {
        const SearchHit* hit = nullptr;
        std::int32_t id = 0;
        std::int64_t revision = 1;
        std::int32_t revision_no = 1;
        std::int64_t published_generation = 1;
        std::int32_t publication_no = 1;
        std::int64_t published_at_ms = 0;
        std::int64_t created_at_ms = 0;
        std::int32_t views = 0;
        std::int32_t category_id = 0;
        std::string_view category_name;
        std::string_view title;
        std::string_view summary;
        std::span<const ArticleTag> tags;

        static ResolvedHit from(const SearchHit* h, const SearchDocRecord& r) noexcept {
            return {h, r.id, r.revision, r.revision_no, r.published_generation, r.publication_no,
                    r.published_at_ms, r.created_at_ms, r.views, r.category_id,
                    r.category_name, r.title(), r.summary(), r.tags};
        }
        static ResolvedHit from(const SearchHit* h, const PublishedArticleRecord& r) noexcept {
            return {h, r.id, r.revision, r.revision_no, r.published_generation, r.publication_no,
                    r.published_at_ms, r.created_at_ms, r.views, r.category_id,
                    r.category_name, r.title(), r.summary(), r.tags};
        }
    };
    std::array<ResolvedHit, 32> stack_resolved{};
    std::size_t resolved_n = 0;
    std::vector<ResolvedHit> overflow_resolved;

    std::unordered_map<std::int32_t, const PublishedArticleRecord*> fallback_map;
    std::int32_t prim = 0;
    std::int32_t relx = 0;
    std::size_t est_bytes = 64 + next_cursor.size();
    for (const auto& h : page_hits) {
        std::optional<ResolvedHit> rh;
        if (impl_) {
            if (const auto* d = impl_->find_doc(h.article_id)) rh = ResolvedHit::from(&h, d->article);
        }
        if (!rh) {
            if (fallback_map.empty() && !all_articles.empty()) {
                fallback_map.reserve(all_articles.size());
                for (const auto& ar : all_articles) fallback_map[ar.id] = &ar;
            }
            if (auto it = fallback_map.find(h.article_id); it != fallback_map.end()) {
                rh = ResolvedHit::from(&h, *it->second);
            }
        }
        if (!rh) continue;
        if (h.match_tier == PublicSearchMatchTier::Primary) ++prim;
        else ++relx;
        est_bytes += 96 + rh->category_name.size() + rh->title.size() + rh->summary.size() +
                     h.snippet.size() + rh->tags.size() * 20 + h.highlights.size() * 8;
        if (resolved_n < stack_resolved.size() && overflow_resolved.empty()) {
            stack_resolved[resolved_n++] = *rh;
        } else {
            if (overflow_resolved.empty()) overflow_resolved.assign(stack_resolved.begin(), stack_resolved.end());
            overflow_resolved.push_back(*rh);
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

    for (const auto& a : resolved) {
        const auto& h = *a.hit;
        const auto title = a.title;
        const std::int32_t rev_no = a.revision_no > 0 ? a.revision_no : static_cast<std::int32_t>(a.revision);
        const std::int32_t pub_no = a.publication_no > 0 ? a.publication_no : 1;
        const std::string_view cat_name = (a.category_id > 0) ? a.category_name : std::string_view{};
        if (a.id <= 0 || a.revision <= 0 || rev_no <= 0 || a.published_generation <= 0 || pub_no <= 0) {
            throw ProtocolError("Invalid public search hit coordinates.");
        }
        if (a.views < 0 || a.category_id < 0 || ((a.category_id == 0) != cat_name.empty()) ||
            title.empty() || title.contains('\0')) {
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
        w.text(title, limits::TitleBytes)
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

std::span<const std::uint8_t> PublicSearchEngine::wide_shard_page_gzip(std::size_t page_index) const noexcept {
    if (!impl_ || page_index >= impl_->wide_pages.size() || !impl_->wide_pages[page_index].gzip_bytes) return {};
    return *impl_->wide_pages[page_index].gzip_bytes;
}

std::optional<WideSpoolSlice> PublicSearchEngine::wide_shard_spool_slice(std::size_t page_index) const noexcept {
    if (!impl_ || page_index >= impl_->wide_pages.size()) return std::nullopt;
    const auto& pg = impl_->wide_pages[page_index];
    if (!pg.spool) return std::nullopt;
    return WideSpoolSlice{pg.spool->fd.native(), pg.spool_offset, pg.byte_length};
}

std::optional<std::vector<std::uint8_t>> PublicSearchEngine::read_wide_shard_page_bytes(std::size_t page_index) const {
    if (!impl_ || page_index >= impl_->wide_pages.size()) return std::nullopt;
    const auto& pg = impl_->wide_pages[page_index];
    if (pg.ram_bytes) return *pg.ram_bytes;
    if (!pg.spool) return std::nullopt;
    std::vector<std::uint8_t> buf(pg.byte_length);
    if (!read_spooled_page(pg, buf)) return std::nullopt;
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
