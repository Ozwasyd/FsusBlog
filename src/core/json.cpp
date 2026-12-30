module;

#if defined(__aarch64__) || defined(__ARM_NEON)
#include <arm_neon.h>
#elif defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#endif

module fsus.json;

import std;
import fsus.types;

namespace fsus::json {

namespace detail {
namespace {

constexpr std::size_t kNumSlabClasses = 7;
constexpr std::array<std::size_t, kNumSlabClasses> kSlabClassBytes = {
    64, 128, 256, 512, 1024, 2048, 4096
};
constexpr std::array<std::uint16_t, kNumSlabClasses> kSlabMaxCached = {
    128, 64, 64, 96, 32, 16, 8
};

struct SlabTlsState {
    std::array<void*, kNumSlabClasses> heads{};
    std::array<std::uint16_t, kNumSlabClasses> counts{};
    bool alive = false;
};

// Trivially-initialized POD pointer avoids per-call __cxa_guard / macOS TLS init wrapper.
thread_local SlabTlsState* g_slab_tls_ptr = nullptr;

struct SlabTlsOwner {
    SlabTlsState state{};
    SlabTlsOwner() noexcept {
        state.alive = true;
        g_slab_tls_ptr = &state;
    }
    ~SlabTlsOwner() noexcept {
        state.alive = false;
        g_slab_tls_ptr = nullptr;
        for (std::size_t c = 0; c < kNumSlabClasses; ++c) {
            void* node = state.heads[c];
            state.heads[c] = nullptr;
            state.counts[c] = 0;
            while (node) {
                void* next = nullptr;
                std::memcpy(&next, node, sizeof(void*));
                ::operator delete(node);
                node = next;
            }
        }
    }
};

[[gnu::noinline]] SlabTlsState* init_slab_tls() noexcept {
    thread_local SlabTlsOwner owner;
    return owner.state.alive ? &owner.state : nullptr;
}

[[nodiscard]] [[gnu::always_inline]] inline std::size_t slab_class_for(std::size_t bytes) noexcept {
    if (bytes <= 64) return 0;
    return static_cast<std::size_t>(std::bit_width(bytes - 1) - 6);
}

} // namespace

void* slab_alloc(std::size_t bytes) {
    if (bytes <= 4096) [[likely]] {
        SlabTlsState* tls = g_slab_tls_ptr;
        if (!tls) [[unlikely]] tls = init_slab_tls();
        const std::size_t c = slab_class_for(bytes);
        if (tls) [[likely]] {
            if (void* node = tls->heads[c]) [[likely]] {
                void* next = nullptr;
                std::memcpy(&next, node, sizeof(void*));
                tls->heads[c] = next;
                --tls->counts[c];
                return node;
            }
        }
        return ::operator new(kSlabClassBytes[c]);
    }
    return ::operator new(bytes);
}

void slab_free(void* p, std::size_t bytes) noexcept {
    if (bytes <= 4096) [[likely]] {
        SlabTlsState* tls = g_slab_tls_ptr;
        if (tls) [[likely]] {
            const std::size_t c = slab_class_for(bytes);
            if (tls->counts[c] < kSlabMaxCached[c]) [[likely]] {
                std::memcpy(p, &tls->heads[c], sizeof(void*));
                tls->heads[c] = p;
                ++tls->counts[c];
                return;
            }
        }
    }
    ::operator delete(p);
}

} // namespace detail

const Array& Value::as_array() const {
    static const Array kEmpty{};
    return (kind_ == Kind::Array) ? storage_.a : kEmpty;
}

const Object& Value::as_object() const {
    static const Object kEmpty{};
    return (kind_ == Kind::Object) ? storage_.o : kEmpty;
}

[[gnu::noinline]] void Value::destroy_container() noexcept {
    if (kind_ == Kind::Array) {
        std::destroy_at(&storage_.a);
    } else if (kind_ == Kind::Object) {
        std::destroy_at(&storage_.o);
    }
}

[[gnu::noinline]] void Value::copy_complex_from(const Value& o) {
    switch (o.kind_) {
        case Kind::String:
            std::construct_at(&storage_.s, o.storage_.s);
            kind_ = Kind::String;
            break;
        case Kind::Array:
            std::construct_at(&storage_.a, o.storage_.a);
            kind_ = Kind::Array;
            break;
        case Kind::Object:
            std::construct_at(&storage_.o, o.storage_.o);
            kind_ = Kind::Object;
            break;
        default:
            kind_ = Kind::Null;
            break;
    }
}

namespace {

#if defined(__x86_64__)
template<bool AsciiOnly, bool TrackHigh = false>
__attribute__((target("avx2")))
std::size_t scan_json_avx2(const char* data, std::size_t pos, std::size_t n,
                           bool* high = nullptr) noexcept {
    for (; pos + 32 <= n; pos += 32) {
        const auto v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + pos));
        const auto ctrl = AsciiOnly ? _mm256_cmpgt_epi8(_mm256_set1_epi8(32), v)
                                    : _mm256_cmpeq_epi8(_mm256_subs_epu8(v, _mm256_set1_epi8(31)), _mm256_setzero_si256());
        const auto hit = ctrl | _mm256_cmpeq_epi8(v, _mm256_set1_epi8('"')) | _mm256_cmpeq_epi8(v, _mm256_set1_epi8('\\'));
        const auto mask = static_cast<unsigned>(_mm256_movemask_epi8(hit));
        if constexpr (TrackHigh) {
            // Ignore high bytes at or beyond the first delimiter.
            const unsigned prefix = mask ? (mask & -mask) - 1u : ~0u;
            *high |= (static_cast<unsigned>(_mm256_movemask_epi8(v)) & prefix) != 0;
        }
        if (mask) return pos + std::countr_zero(mask);
    }
    for (; pos < n; ++pos) {
        const auto c = static_cast<unsigned char>(data[pos]);
        if (c < 32 || c == '"' || c == '\\' || (AsciiOnly && c >= 128)) break;
        if constexpr (TrackHigh) *high |= c >= 128;
    }
    return pos;
}

// This path only needs to know whether escaping is required. The caller has
// reserved the complete output span and discards speculative copies on a hit.
__attribute__((target("avx2"), always_inline))
inline __m256i copy_json_plain_block(char* dst, const char* data) noexcept {
    const auto v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data));
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst), v);
    return _mm256_cmpeq_epi8(_mm256_subs_epu8(v, _mm256_set1_epi8(31)), _mm256_setzero_si256()) |
        _mm256_cmpeq_epi8(v, _mm256_set1_epi8('"')) | _mm256_cmpeq_epi8(v, _mm256_set1_epi8('\\'));
}

__attribute__((target("avx2")))
bool copy_json_plain_avx2(char* dst, const char* data, std::size_t n) noexcept {
    auto acc = copy_json_plain_block(dst, data);
    std::size_t offset = 32;
    for (; offset + 32 <= n; offset += 32) acc |= copy_json_plain_block(dst + offset, data + offset);
    if (offset < n) acc |= copy_json_plain_block(dst + n - 32, data + n - 32);
    return _mm256_movemask_epi8(acc) == 0;
}

#endif

// Ultra-fast ASCII-string end scanner: stops at any byte < 0x20, >= 0x80, '"', or '\\'.
// Because signed int8_t(b) < 0x20 iff (b < 0x20 || b >= 0x80), ONE signed compare checks BOTH control & non-ASCII!
[[nodiscard]] inline std::size_t find_json_ascii_stop(const char* data, std::size_t pos, std::size_t n) noexcept {
#if defined(__aarch64__) || defined(__ARM_NEON)
    const int8x16_t v_ctrl = vdupq_n_s8(0x20);
    const uint8x16_t v_quot = vdupq_n_u8('"');
    const uint8x16_t v_bsl  = vdupq_n_u8('\\');
    while (pos + 16 <= n) {
        const uint8x16_t v = vld1q_u8(reinterpret_cast<const std::uint8_t*>(data + pos));
        const uint8x16_t is_ctrl_or_hi = vcltq_s8(vreinterpretq_s8_u8(v), v_ctrl);
        const uint8x16_t hit = vorrq_u8(vorrq_u8(is_ctrl_or_hi, vceqq_u8(v, v_quot)), vceqq_u8(v, v_bsl));
        const std::uint64_t mask = vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16(vreinterpretq_u16_u8(hit), 4)), 0);
        if (mask != 0) return pos + (static_cast<std::size_t>(std::countr_zero(mask)) >> 2);
        pos += 16;
    }
#elif (defined(__x86_64__) || defined(_M_X64)) && defined(__SSE2__)
    if (pos + 32 <= n && fsus::detail::has_avx2()) return scan_json_avx2<true>(data, pos, n);
    const __m128i v_ctrl = _mm_set1_epi8(0x20);
    const __m128i v_quot = _mm_set1_epi8('"');
    const __m128i v_bsl  = _mm_set1_epi8('\\');
    while (pos + 16 <= n) {
        const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(data + pos));
        const __m128i hit = _mm_or_si128(_mm_or_si128(_mm_cmpgt_epi8(v_ctrl, v), _mm_cmpeq_epi8(v, v_quot)), _mm_cmpeq_epi8(v, v_bsl));
        const unsigned mask = static_cast<unsigned>(_mm_movemask_epi8(hit));
        if (mask != 0) return pos + static_cast<std::size_t>(std::countr_zero(mask));
        pos += 16;
    }
#endif
    while (pos < n) {
        const auto c = static_cast<unsigned char>(data[pos]);
        if (static_cast<signed char>(c) < 0x20 || c == '"' || c == '\\') return pos;
        ++pos;
    }
    return n;
}

// Find first JSON-special byte (< 0x20, '"', or '\\') using 16-byte SIMD scan,
// and simultaneously track whether any non-ASCII byte (>= 0x80) was seen (fuses UTF-8 check!).
[[nodiscard]] inline std::size_t find_json_special_utf8(
    const char* data, std::size_t pos, std::size_t n, bool& saw_non_ascii) noexcept {
#if defined(__aarch64__) || defined(__ARM_NEON)
    const uint8x16_t v_ctrl = vdupq_n_u8(0x20u);
    const uint8x16_t v_quot = vdupq_n_u8('"');
    const uint8x16_t v_bsl  = vdupq_n_u8('\\');
    uint8x16_t high_or = vdupq_n_u8(0);
    while (pos + 16 <= n) {
        const uint8x16_t v = vld1q_u8(reinterpret_cast<const std::uint8_t*>(data + pos));
        const uint8x16_t hit = vorrq_u8(vorrq_u8(vcltq_u8(v, v_ctrl), vceqq_u8(v, v_quot)), vceqq_u8(v, v_bsl));
        const std::uint64_t mask = vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16(vreinterpretq_u16_u8(hit), 4)), 0);
        if (mask != 0) {
            const std::size_t idx = static_cast<std::size_t>(std::countr_zero(mask)) >> 2;
            if (!saw_non_ascii) {
                if (vmaxvq_u8(high_or) >= 0x80u) {
                    saw_non_ascii = true;
                } else {
                    for (std::size_t k = 0; k < idx; ++k) {
                        if (static_cast<unsigned char>(data[pos + k]) >= 0x80u) { saw_non_ascii = true; break; }
                    }
                }
            }
            return pos + idx;
        }
        high_or = vorrq_u8(high_or, v);
        pos += 16;
    }
    if (!saw_non_ascii && vmaxvq_u8(high_or) >= 0x80u) saw_non_ascii = true;
#elif (defined(__x86_64__) || defined(_M_X64)) && defined(__SSE2__)
    if (pos + 32 <= n && fsus::detail::has_avx2()) return scan_json_avx2<false, true>(data, pos, n, &saw_non_ascii);
    const __m128i v_quot = _mm_set1_epi8('"');
    const __m128i v_bsl  = _mm_set1_epi8('\\');
    const __m128i v_ctrl = _mm_set1_epi8(0x1F);
    const __m128i zero = _mm_setzero_si128();
    __m128i high_or = zero;
    while (pos + 16 <= n) {
        const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(data + pos));
        const __m128i is_ctrl = _mm_cmpeq_epi8(_mm_subs_epu8(v, v_ctrl), zero);
        const __m128i hit = _mm_or_si128(_mm_or_si128(is_ctrl, _mm_cmpeq_epi8(v, v_quot)), _mm_cmpeq_epi8(v, v_bsl));
        const unsigned mask = static_cast<unsigned>(_mm_movemask_epi8(hit));
        if (mask != 0) {
            const std::size_t idx = static_cast<std::size_t>(std::countr_zero(mask));
            if (!saw_non_ascii) {
                if (_mm_movemask_epi8(high_or) != 0) {
                    saw_non_ascii = true;
                } else {
                    for (std::size_t k = 0; k < idx; ++k) {
                        if (static_cast<unsigned char>(data[pos + k]) >= 0x80u) { saw_non_ascii = true; break; }
                    }
                }
            }
            return pos + idx;
        }
        high_or = _mm_or_si128(high_or, v);
        pos += 16;
    }
    if (!saw_non_ascii && _mm_movemask_epi8(high_or) != 0) saw_non_ascii = true;
#endif
    while (pos < n) {
        const auto c = static_cast<unsigned char>(data[pos]);
        if (c < 0x20u || c == '"' || c == '\\') return pos;
        if (c >= 0x80u) saw_non_ascii = true;
        ++pos;
    }
    return n;
}

// Find first JSON-special byte (< 0x20, '"', or '\\') for serialization.
[[nodiscard]] inline std::size_t find_json_special(const char* data, std::size_t pos, std::size_t n) noexcept {
#if defined(__aarch64__) || defined(__ARM_NEON)
    if (n - pos >= 16) {
        const uint8x16_t v_ctrl = vdupq_n_u8(0x20u);
        const uint8x16_t v_quot = vdupq_n_u8('"');
        const uint8x16_t v_bsl  = vdupq_n_u8('\\');
        while (pos + 16 <= n) {
            const uint8x16_t v = vld1q_u8(reinterpret_cast<const std::uint8_t*>(data + pos));
            const uint8x16_t hit = vorrq_u8(vorrq_u8(vcltq_u8(v, v_ctrl), vceqq_u8(v, v_quot)), vceqq_u8(v, v_bsl));
            const std::uint64_t mask = vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16(vreinterpretq_u16_u8(hit), 4)), 0);
            if (mask != 0) return pos + (static_cast<std::size_t>(std::countr_zero(mask)) >> 2);
            pos += 16;
        }
    }
#elif (defined(__x86_64__) || defined(_M_X64)) && defined(__SSE2__)
    if (pos + 32 <= n && fsus::detail::has_avx2()) return scan_json_avx2<false>(data, pos, n);
    if (n - pos >= 16) {
        const __m128i v_quot = _mm_set1_epi8('"');
        const __m128i v_bsl  = _mm_set1_epi8('\\');
        const __m128i v_ctrl = _mm_set1_epi8(0x1F);
        const __m128i zero = _mm_setzero_si128();
        while (pos + 16 <= n) {
            const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(data + pos));
            const __m128i is_ctrl = _mm_cmpeq_epi8(_mm_subs_epu8(v, v_ctrl), zero);
            const __m128i hit = _mm_or_si128(_mm_or_si128(is_ctrl, _mm_cmpeq_epi8(v, v_quot)), _mm_cmpeq_epi8(v, v_bsl));
            const unsigned mask = static_cast<unsigned>(_mm_movemask_epi8(hit));
            if (mask != 0) return pos + static_cast<std::size_t>(std::countr_zero(mask));
            pos += 16;
        }
    }
#endif
    while (pos < n) {
        const auto c = static_cast<unsigned char>(data[pos]);
        if (c < 0x20u || c == '"' || c == '\\') return pos;
        ++pos;
    }
    return n;
}

template <typename Str>
[[gnu::always_inline]] inline void assign_sso_inline(Str& dst, const char* p, std::size_t n) {
    if (n <= 22) [[likely]] {
        if (n > 0) {
            dst.resize_and_overwrite(n, [p](char* out, std::size_t len) noexcept {
                if (len >= 16) {
                    std::memcpy(out, p, 16);
                    std::memcpy(out + len - 16, p + len - 16, 16);
                } else if (len >= 8) {
                    std::memcpy(out, p, 8);
                    std::memcpy(out + len - 8, p + len - 8, 8);
                } else if (len >= 4) {
                    std::memcpy(out, p, 4);
                    std::memcpy(out + len - 4, p + len - 4, 4);
                } else {
                    out[0] = p[0];
                    if (len >= 2) out[1] = p[1];
                    if (len == 3) out[2] = p[2];
                }
                return len;
            });
        } else {
            dst.clear();
        }
        return;
    }
    dst.assign(p, n);
}

[[nodiscard]] [[gnu::always_inline]] inline std::uint64_t pack_short_key7(const char* p, std::size_t n) noexcept {
    std::uint64_t w = 0;
    if (n >= 4) {
        std::uint32_t lo, hi;
        std::memcpy(&lo, p, 4);
        std::memcpy(&hi, p + n - 4, 4);
        w = static_cast<std::uint64_t>(lo) | (static_cast<std::uint64_t>(hi) << ((n - 4) * 8));
    } else if (n >= 2) {
        std::uint16_t lo;
        std::memcpy(&lo, p, 2);
        w = lo;
        if (n == 3) w |= static_cast<std::uint64_t>(static_cast<unsigned char>(p[2])) << 16;
    } else if (n == 1) {
        w = static_cast<unsigned char>(p[0]);
    }
    return w | (static_cast<std::uint64_t>(n + 1) << 56);
}

inline std::uint64_t hash_key_sv(std::string_view sv) noexcept {
    const std::size_t n = sv.size();
    const char* p = sv.data();
    if (n <= 8) [[likely]] {
        std::uint64_t w = 0;
        if (n >= 4) {
            std::uint32_t lo, hi;
            std::memcpy(&lo, p, 4);
            std::memcpy(&hi, p + n - 4, 4);
            w = static_cast<std::uint64_t>(lo) | (static_cast<std::uint64_t>(hi) << 32);
        } else if (n > 0) {
            w = static_cast<unsigned char>(p[0]) |
                (static_cast<std::uint64_t>(static_cast<unsigned char>(p[n >> 1])) << 8) |
                (static_cast<std::uint64_t>(static_cast<unsigned char>(p[n - 1])) << 16);
        }
        std::uint64_t h = (w ^ (n * 0x9E3779B97F4A7C15ULL)) * 0xBF58476D1CE4E5B9ULL;
        return h ^ (h >> 31);
    }
    std::uint64_t h = 14695981039346656037ULL ^ n;
    std::size_t rem = n;
    while (rem >= 8) {
        std::uint64_t w;
        std::memcpy(&w, p, 8);
        h = (h ^ w) * 1099511628211ULL;
        p += 8;
        rem -= 8;
    }
    if (rem > 0) {
        std::uint64_t w;
        std::memcpy(&w, sv.data() + n - 8, 8);
        h = (h ^ w) * 1099511628211ULL;
    }
    return h ^ (h >> 33);
}

template <typename Str>
void append_utf8_codepoint(Str& out, std::uint32_t cp) {
    if (cp <= 0x7Fu) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FFu) {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0xFFFFu) {
        out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else {
        out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

struct JsonParseArena {
    std::vector<std::uint64_t> obj_hashes;
    std::vector<std::uint32_t> dup_ht_stage;
    std::string key_esc;
};

thread_local JsonParseArena* g_parse_arena_ptr = nullptr;

[[gnu::noinline]] JsonParseArena* init_parse_arena() {
    thread_local JsonParseArena arena;
    g_parse_arena_ptr = &arena;
    return &arena;
}

[[gnu::always_inline]] inline JsonParseArena& tls_parse_arena() {
    JsonParseArena* p = g_parse_arena_ptr;
    if (!p) [[unlikely]] p = init_parse_arena();
    return *p;
}

class Parser {
public:
    Parser(std::string_view src, ParseOptions opts)
        : data_(src.data()), size_(src.size()), opts_(opts), arena_(tls_parse_arena()) {}

    std::optional<Value> parse_root() {
        const std::size_t hash_base = arena_.obj_hashes.size();
        const std::size_t dup_base = arena_.dup_ht_stage.size();
        struct RootCleanup {
            JsonParseArena& a;
            std::size_t hb, db;
            ~RootCleanup() {
                if (a.obj_hashes.size() != hb) a.obj_hashes.resize(hb);
                if (a.dup_ht_stage.size() != db) a.dup_ht_stage.resize(db);
                if (hb == 0 && a.obj_hashes.capacity() > 16384) {
                    std::vector<std::uint64_t>().swap(a.obj_hashes);
                }
                if (db == 0 && a.dup_ht_stage.capacity() > 16384) {
                    std::vector<std::uint32_t>().swap(a.dup_ht_stage);
                }
            }
        } cleanup{arena_, hash_base, dup_base};

        skip_ws();
        Value val;
        if (!parse_value_into(val, 1)) return std::nullopt;
        skip_ws();
        if (pos_ != size_) return std::nullopt;
        return val;
    }

private:
    const char* data_;
    std::size_t size_;
    ParseOptions opts_;
    JsonParseArena& arena_;
    std::size_t pos_ = 0;

    inline void skip_ws() noexcept {
        if (pos_ < size_ && static_cast<unsigned char>(data_[pos_]) > ' ') [[likely]] return;
        while (pos_ < size_) {
            const char c = data_[pos_];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') ++pos_;
            else break;
        }
    }

    inline bool consume(std::string_view lit) noexcept {
        if (size_ - pos_ >= lit.size() && std::memcmp(data_ + pos_, lit.data(), lit.size()) == 0) {
            pos_ += lit.size();
            return true;
        }
        return false;
    }

    std::optional<std::uint16_t> parse_hex4() noexcept {
        if (pos_ + 4 > size_) return std::nullopt;
        std::uint16_t v = 0;
        for (int i = 0; i < 4; ++i) {
            const char c = data_[pos_++];
            int d = -1;
            if (c >= '0' && c <= '9') d = c - '0';
            else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
            if (d < 0) return std::nullopt;
            v = static_cast<std::uint16_t>((v << 4) | d);
        }
        return v;
    }

    // Zero-copy view for pure-ASCII unescaped strings (covers 95%+ of keys & values!)
    inline bool try_parse_ascii_string_view(std::string_view& out_sv) noexcept {
        if (pos_ >= size_ || data_[pos_] != '"') return false;
        const std::size_t start = pos_ + 1;
        const std::size_t stop = find_json_ascii_stop(data_, start, size_);
        if (stop < size_ && data_[stop] == '"') [[likely]] {
            out_sv = std::string_view(data_ + start, stop - start);
            pos_ = stop + 1;
            return true;
        }
        return false;
    }

    template <typename Str>
    bool parse_string_into(Str& out) {
        if (pos_ >= size_ || data_[pos_] != '"') return false;
        ++pos_;
        const std::size_t start = pos_;

        // Ultra-fast pure-ASCII unescaped path (covers 95%+ of keys & ASCII strings in 1 SIMD pass, 0 UTF-8 checks!)
        const std::size_t stop = find_json_ascii_stop(data_, pos_, size_);
        if (stop < size_ && data_[stop] == '"') [[likely]] {
            pos_ = stop + 1;
            out.assign(data_ + start, stop - start);
            return true;
        }

        // Non-ASCII or escape encountered: continue from `stop` with fused UTF-8 tracking
        bool saw_non_ascii = (stop < size_ && static_cast<unsigned char>(data_[stop]) >= 0x80u);
        const std::size_t first_special = saw_non_ascii
            ? find_json_special_utf8(data_, stop, size_, saw_non_ascii)
            : stop;
        if (first_special < size_ && data_[first_special] == '"') [[likely]] {
            const std::size_t len = first_special - start;
            if (saw_non_ascii && !is_valid_utf8(std::string_view(data_ + start, len))) return false;
            pos_ = first_special + 1;
            out.assign(data_ + start, len);
            return true;
        }

        out.clear();
        if (first_special > start) {
            const std::size_t len = first_special - start;
            if (saw_non_ascii && !is_valid_utf8(std::string_view(data_ + start, len))) return false;
            out.append(data_ + start, len);
        }
        pos_ = first_special;
        while (pos_ < size_) {
            bool chunk_non_ascii = false;
            const std::size_t next_sp = find_json_special_utf8(data_, pos_, size_, chunk_non_ascii);
            if (next_sp > pos_) {
                const std::size_t len = next_sp - pos_;
                if (chunk_non_ascii && !is_valid_utf8(std::string_view(data_ + pos_, len))) return false;
                out.append(data_ + pos_, len);
                pos_ = next_sp;
                if (pos_ >= size_) return false;
            }
            const char c = data_[pos_++];
            if (c == '"') return true;
            if (static_cast<unsigned char>(c) < 0x20u) return false;
            if (pos_ >= size_) return false;
            const char esc = data_[pos_++];
            switch (esc) {
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'u': {
                    auto u1 = parse_hex4();
                    if (!u1) return false;
                    if (*u1 >= 0xD800u && *u1 <= 0xDBFFu) {
                        if (!consume("\\u")) return false;
                        auto u2 = parse_hex4();
                        if (!u2 || *u2 < 0xDC00u || *u2 > 0xDFFFu) return false;
                        std::uint32_t cp = 0x10000u + (((*u1 - 0xD800u) << 10) | (*u2 - 0xDC00u));
                        append_utf8_codepoint(out, cp);
                    } else if (*u1 >= 0xDC00u && *u1 <= 0xDFFFu) {
                        return false;
                    } else {
                        append_utf8_codepoint(out, *u1);
                    }
                    break;
                }
                default:
                    return false;
            }
        }
        return false;
    }

    [[gnu::noinline]] bool parse_number_i64_edge(Value& out, std::size_t start) noexcept {
        std::int64_t iv = 0;
        auto [ptr, ec] = std::from_chars(data_ + start, data_ + pos_, iv);
        if (ec == std::errc{} && ptr == data_ + pos_) {
            out.set_i64(iv);
            return true;
        }
        return parse_number_strtod_slow(out, start);
    }

    [[gnu::noinline]] bool parse_number_strtod_slow(Value& out, std::size_t start) {
        const std::size_t n = pos_ - start;
        char stack_buf[64];
        std::string heap_buf;
        const char* cstr = nullptr;
        if (n < sizeof(stack_buf)) {
            std::memcpy(stack_buf, data_ + start, n);
            stack_buf[n] = '\0';
            cstr = stack_buf;
        } else {
            heap_buf.assign(data_ + start, n);
            cstr = heap_buf.c_str();
        }
        char* endp = nullptr;
        const double dv = std::strtod(cstr, &endp);
        if (!endp || static_cast<std::size_t>(endp - cstr) != n || !std::isfinite(dv)) return false;
        out.set_f64(dv);
        return true;
    }

    [[gnu::always_inline]] inline bool parse_number_into(Value& out) {
        static constexpr double kPow10[23] = {
            1e0,  1e1,  1e2,  1e3,  1e4,  1e5,  1e6,  1e7,
            1e8,  1e9,  1e10, 1e11, 1e12, 1e13, 1e14, 1e15,
            1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22
        };
        const std::size_t start = pos_;
        const char* const data = data_;
        const std::size_t size = size_;
        std::size_t p = pos_;
        const bool neg = (p < size && data[p] == '-');
        if (neg) ++p;
        if (p >= size) return false;

        std::uint64_t acc = 0;
        int int_digits = 0;
        int sig_digits = 0;
        if (data[p] == '0') {
            ++p;
            int_digits = 1;
        } else if (static_cast<unsigned>(static_cast<unsigned char>(data[p]) - '1') <= 8u) {
            while (p < size) {
                const unsigned d = static_cast<unsigned>(static_cast<unsigned char>(data[p]) - '0');
                if (d > 9u) break;
                if (int_digits < 19) acc = acc * 10ULL + d;
                ++int_digits;
                ++sig_digits;
                ++p;
            }
        } else {
            return false;
        }

        const char next_ch = (p < size) ? data[p] : '\0';
        if (next_ch != '.' && next_ch != 'e' && next_ch != 'E') [[likely]] {
            pos_ = p;
            if (int_digits <= 18) [[likely]] {
                out.init_i64(neg ? -static_cast<std::int64_t>(acc) : static_cast<std::int64_t>(acc));
                return true;
            }
            return parse_number_i64_edge(out, start);
        }

        int frac_digits = 0;
        bool fast_float = (sig_digits <= 15);
        if (next_ch == '.') {
            ++p;
            if (p >= size || static_cast<unsigned>(static_cast<unsigned char>(data[p]) - '0') > 9u) {
                return false;
            }
            while (p < size) {
                const unsigned d = static_cast<unsigned>(static_cast<unsigned char>(data[p]) - '0');
                if (d > 9u) break;
                if (fast_float) {
                    if (acc != 0 || d != 0) {
                        if (++sig_digits > 15) fast_float = false;
                    }
                    if (fast_float) {
                        acc = acc * 10ULL + d;
                        if (++frac_digits > 22) fast_float = false;
                    }
                }
                ++p;
            }
        }
        const bool has_exp = (p < size && (data[p] == 'e' || data[p] == 'E'));
        if (!has_exp && fast_float) [[likely]] {
            pos_ = p;
            const double dv = (frac_digits == 0)
                ? static_cast<double>(acc)
                : (static_cast<double>(acc) / kPow10[frac_digits]);
            out.init_f64(neg ? -dv : dv);
            return true;
        }
        if (has_exp) {
            ++p;
            if (p < size && (data[p] == '+' || data[p] == '-')) ++p;
            if (p >= size || static_cast<unsigned>(static_cast<unsigned char>(data[p]) - '0') > 9u) {
                return false;
            }
            while (p < size && static_cast<unsigned>(static_cast<unsigned char>(data[p]) - '0') <= 9u) {
                ++p;
            }
        }
        pos_ = p;
        return parse_number_strtod_slow(out, start);
    }

    [[gnu::always_inline]] inline bool parse_leaf_or_dispatch(Value& out, std::size_t depth) {
        skip_ws();
        if (pos_ >= size_) [[unlikely]] return false;
        const char c = data_[pos_];
        if (c == '"') {
            std::string_view sv;
            if (try_parse_ascii_string_view(sv)) [[likely]] {
                if (sv.size() <= 22) {
                    assign_sso_inline(out.init_string_empty(), sv.data(), sv.size());
                } else {
                    out.init_string(sv.data(), sv.size());
                }
                return true;
            }
            return parse_string_into(out.init_string_empty());
        }
        if (static_cast<unsigned>(static_cast<unsigned char>(c) - '0') <= 9u || c == '-') {
            return parse_number_into(out);
        }
        if (c == '{') {
            if (depth > opts_.max_depth) [[unlikely]] return false;
            return parse_object_into(out.init_object(), depth);
        }
        if (c == '[') {
            if (depth > opts_.max_depth) [[unlikely]] return false;
            return parse_array_into(out.init_array(), depth);
        }
        if (c == 't') {
            if (consume("true")) { out.init_bool(true); return true; }
            return false;
        }
        if (c == 'f') {
            if (consume("false")) { out.init_bool(false); return true; }
            return false;
        }
        if (c == 'n') {
            if (consume("null")) { return true; }
            return false;
        }
        return false;
    }

    [[gnu::noinline]] bool parse_object_dup_slow(
        const Object& obj, std::string_view key_sv,
        std::size_t hash_base, std::size_t dup_base,
        std::size_t& dup_size, std::size_t& dup_mask,
        const std::uint64_t* small_hashes, bool small_were_packed) {
        const std::size_t cur_cnt = obj.size();
        auto ht_insert = [&](std::size_t rel_idx, std::uint64_t h) noexcept {
            std::uint32_t* ht = arena_.dup_ht_stage.data() + dup_base;
            std::size_t slot = static_cast<std::size_t>(h) & dup_mask;
            while (ht[slot] != 0) slot = (slot + 1) & dup_mask;
            ht[slot] = static_cast<std::uint32_t>(rel_idx + 1);
        };
        if (dup_size == 0) {
            dup_size = 64uz;
            dup_mask = dup_size - 1;
            arena_.dup_ht_stage.resize(dup_base + dup_size);
            std::memset(arena_.dup_ht_stage.data() + dup_base, 0, dup_size * sizeof(std::uint32_t));
            arena_.obj_hashes.reserve(hash_base + cur_cnt + 1);
            for (std::size_t i = 0; i < cur_cnt; ++i) {
                const std::uint64_t hi = small_were_packed ? hash_key_sv(obj[i].first) : small_hashes[i];
                arena_.obj_hashes.push_back(hi);
                ht_insert(i, hi);
            }
        } else if (cur_cnt * 2 >= dup_size) {
            dup_size *= 2;
            dup_mask = dup_size - 1;
            arena_.dup_ht_stage.resize(dup_base + dup_size);
            std::memset(arena_.dup_ht_stage.data() + dup_base, 0, dup_size * sizeof(std::uint32_t));
            for (std::size_t i = 0; i < cur_cnt; ++i) {
                ht_insert(i, arena_.obj_hashes[hash_base + i]);
            }
        }
        const std::uint64_t kh = hash_key_sv(key_sv);
        std::uint32_t* ht = arena_.dup_ht_stage.data() + dup_base;
        std::size_t slot = static_cast<std::size_t>(kh) & dup_mask;
        while (ht[slot] != 0) {
            const std::size_t ex_idx = ht[slot] - 1;
            if (arena_.obj_hashes[hash_base + ex_idx] == kh && obj[ex_idx].first == key_sv) {
                return false;
            }
            slot = (slot + 1) & dup_mask;
        }
        ht[slot] = static_cast<std::uint32_t>(cur_cnt + 1);
        arena_.obj_hashes.push_back(kh);
        return true;
    }

    [[gnu::noinline]] bool parse_object_into(Object& obj, std::size_t depth) {
        ++pos_;
        skip_ws();
        if (pos_ < size_ && data_[pos_] == '}') {
            ++pos_;
            return true;
        }
        obj.reserve((depth > 1) ? 8uz : 4uz);
        std::uint64_t small_keys[16];
        const std::size_t hash_base = arena_.obj_hashes.size();
        const std::size_t dup_base = arena_.dup_ht_stage.size();
        std::size_t dup_size = 0;
        std::size_t dup_mask = 0;
        std::uint64_t bloom = 0;
        bool small_packed = true;
        bool key0_tracked = false;

        auto cleanup_obj = [&]() noexcept {
            if (dup_size != 0) {
                arena_.obj_hashes.resize(hash_base);
                arena_.dup_ht_stage.resize(dup_base);
            }
        };

        while (true) {
            skip_ws();
            std::string_view key_sv;
            const bool is_fast_key = try_parse_ascii_string_view(key_sv);
            if (!is_fast_key) [[unlikely]] {
                arena_.key_esc.clear();
                if (!parse_string_into(arena_.key_esc)) {
                    cleanup_obj();
                    return false;
                }
                key_sv = arena_.key_esc;
            }
            const std::size_t cur_cnt = obj.size();
            if (opts_.reject_duplicate_keys && cur_cnt != 0) {
                if (dup_size == 0 && cur_cnt < 16) [[likely]] {
                    if (!key0_tracked) {
                        const std::string_view k0 = obj[0].first;
                        if (k0.size() <= 7) [[likely]] {
                            small_keys[0] = pack_short_key7(k0.data(), k0.size());
                            small_packed = true;
                        } else {
                            const std::uint64_t h0 = hash_key_sv(k0);
                            small_keys[0] = h0;
                            bloom = (1ULL << (h0 & 63u)) | (1ULL << ((h0 >> 6) & 63u));
                            small_packed = false;
                        }
                        key0_tracked = true;
                    }
                    if (small_packed && key_sv.size() <= 7) [[likely]] {
                        const std::uint64_t pk = pack_short_key7(key_sv.data(), key_sv.size());
                        for (std::size_t i = 0; i < cur_cnt; ++i) {
                            if (small_keys[i] == pk) [[unlikely]] {
                                cleanup_obj();
                                return false;
                            }
                        }
                        small_keys[cur_cnt] = pk;
                    } else {
                        if (small_packed) {
                            bloom = 0;
                            for (std::size_t i = 0; i < cur_cnt; ++i) {
                                const std::uint64_t hi = hash_key_sv(obj[i].first);
                                small_keys[i] = hi;
                                bloom |= (1ULL << (hi & 63u)) | (1ULL << ((hi >> 6) & 63u));
                            }
                            small_packed = false;
                        }
                        const std::uint64_t kh = hash_key_sv(key_sv);
                        const std::uint64_t bit = (1ULL << (kh & 63u)) | (1ULL << ((kh >> 6) & 63u));
                        if ((bloom & bit) == bit) {
                            for (std::size_t i = 0; i < cur_cnt; ++i) {
                                if (small_keys[i] == kh && obj[i].first == key_sv) {
                                    cleanup_obj();
                                    return false;
                                }
                            }
                        }
                        bloom |= bit;
                        small_keys[cur_cnt] = kh;
                    }
                } else {
                    if (!parse_object_dup_slow(obj, key_sv, hash_base, dup_base, dup_size, dup_mask, small_keys, small_packed)) {
                        cleanup_obj();
                        return false;
                    }
                }
            }
            skip_ws();
            if (pos_ >= size_ || data_[pos_] != ':') {
                cleanup_obj();
                return false;
            }
            ++pos_;
            if (is_fast_key) [[likely]] {
                if (key_sv.size() <= 22) [[likely]] {
                    auto& slot = obj.emplace_back();
                    assign_sso_inline(slot.first, key_sv.data(), key_sv.size());
                } else {
                    obj.emplace_back(std::piecewise_construct,
                        std::forward_as_tuple(key_sv.data(), key_sv.size()),
                        std::forward_as_tuple());
                }
            } else {
                obj.emplace_back(std::move(arena_.key_esc), Value{});
            }
            if (!parse_leaf_or_dispatch(obj.back().second, depth + 1)) {
                cleanup_obj();
                return false;
            }
            skip_ws();
            if (pos_ >= size_) {
                cleanup_obj();
                return false;
            }
            if (data_[pos_] == '}') {
                ++pos_;
                cleanup_obj();
                return true;
            }
            if (data_[pos_] != ',') {
                cleanup_obj();
                return false;
            }
            ++pos_;
        }
    }

    [[gnu::noinline]] bool parse_array_into(Array& arr, std::size_t depth) {
        ++pos_;
        skip_ws();
        if (pos_ < size_ && data_[pos_] == ']') {
            ++pos_;
            return true;
        }
        arr.reserve(std::bit_ceil(std::clamp<std::size_t>((size_ - pos_) / 96, 8uz, 64uz)));
        while (true) {
            arr.emplace_back();
            if (!parse_leaf_or_dispatch(arr.back(), depth + 1)) {
                return false;
            }
            skip_ws();
            if (pos_ >= size_) {
                return false;
            }
            if (data_[pos_] == ']') {
                ++pos_;
                return true;
            }
            if (data_[pos_] != ',') {
                return false;
            }
            ++pos_;
        }
    }

    bool parse_value_into(Value& out, std::size_t depth) {
        if (depth > opts_.max_depth) [[unlikely]] return false;
        return parse_leaf_or_dispatch(out, depth);
    }
};

inline constexpr char kDigitPairs[201] =
    "0001020304050607080910111213141516171819"
    "2021222324252627282930313233343536373839"
    "4041424344454647484950515253545556575859"
    "6061626364656667686970717273747576777879"
    "8081828384858687888990919293949596979899";

consteval std::array<std::uint8_t, 256> build_json_escape_lut() noexcept {
    std::array<std::uint8_t, 256> t{};
    for (std::size_t i = 0; i < 0x20u; ++i) t[i] = 1;
    t[static_cast<std::size_t>('"')] = 1;
    t[static_cast<std::size_t>('\\')] = 1;
    return t;
}
alignas(64) constexpr auto kJsonEscapeLut = build_json_escape_lut();

#if !defined(__aarch64__) && !defined(__ARM_NEON) && !((defined(__x86_64__) || defined(_M_X64)) && defined(__SSE2__))
[[nodiscard]] [[gnu::always_inline]] inline bool swar_has_json_special8(std::uint64_t w) noexcept {
    const std::uint64_t lt20 = (w - 0x2020202020202020ULL) & ~w & 0x8080808080808080ULL;
    const std::uint64_t xq = w ^ 0x2222222222222222ULL;
    const std::uint64_t eq_q = (xq - 0x0101010101010101ULL) & ~xq & 0x8080808080808080ULL;
    const std::uint64_t xb = w ^ 0x5C5C5C5C5C5C5C5CULL;
    const std::uint64_t eq_b = (xb - 0x0101010101010101ULL) & ~xb & 0x8080808080808080ULL;
    return (lt20 | eq_q | eq_b) != 0ULL;
}

[[nodiscard]] [[gnu::always_inline]] inline bool swar_has_json_special4(std::uint32_t w) noexcept {
    const std::uint32_t lt20 = (w - 0x20202020U) & ~w & 0x80808080U;
    const std::uint32_t xq = w ^ 0x22222222U;
    const std::uint32_t eq_q = (xq - 0x01010101U) & ~xq & 0x80808080U;
    const std::uint32_t xb = w ^ 0x5C5C5C5CU;
    const std::uint32_t eq_b = (xb - 0x01010101U) & ~xb & 0x80808080U;
    return (lt20 | eq_q | eq_b) != 0U;
}
#endif

// Direct-to-std::string raw-pointer JSON output buffer (zero 8 KiB stack probe, zero double copy).
class JsonOut {
public:
    explicit JsonOut(std::string& out, std::size_t initial_cap = 512) : out_(out) {
        const std::size_t used = out_.size();
        const std::size_t cap = std::max<std::size_t>({out_.capacity(), used + initial_cap, used + 128});
        out_.resize_and_overwrite(cap, [](char*, std::size_t n) noexcept { return n; });
        base_ = out_.data();
        p_ = base_ + used;
        end_ = base_ + out_.size() - 64;
    }

    ~JsonOut() noexcept { flush(); }
    JsonOut(const JsonOut&) = delete;
    JsonOut& operator=(const JsonOut&) = delete;

    [[gnu::always_inline]] inline void flush() noexcept {
        if (base_) {
            out_.resize(static_cast<std::size_t>(p_ - base_));
            base_ = p_ = end_ = nullptr;
        }
    }

    [[nodiscard]] [[gnu::always_inline]] inline std::size_t avail() const noexcept {
        return (p_ < end_) ? static_cast<std::size_t>(end_ - p_) : 0uz;
    }

    [[gnu::always_inline]] inline void ensure_small() {
        if (p_ >= end_) [[unlikely]] grow(64);
    }

    [[gnu::always_inline]] inline void ensure(std::size_t extra) {
        if (avail() < extra) [[unlikely]] grow(extra);
    }

    [[gnu::always_inline]] inline void push(char c) {
        ensure_small();
        *p_++ = c;
    }

    [[gnu::always_inline]] inline void push_unchecked(char c) noexcept {
        *p_++ = c;
    }

    [[gnu::always_inline]] inline void append_lit(const char* s, std::size_t n) {
        ensure(n);
        std::memcpy(p_, s, n);
        p_ += n;
    }

    [[gnu::always_inline]] inline void append_i64(std::int64_t v) {
        ensure_small();
        std::uint64_t u;
        if (v < 0) [[unlikely]] {
            *p_++ = '-';
            u = static_cast<std::uint64_t>(-(v + 1)) + 1ULL;
        } else {
            u = static_cast<std::uint64_t>(v);
        }
        if (u < 100ULL) [[likely]] {
            if (u < 10ULL) {
                *p_++ = static_cast<char>('0' + u);
            } else {
                const std::size_t r = static_cast<std::size_t>(u) * 2;
                p_[0] = kDigitPairs[r];
                p_[1] = kDigitPairs[r + 1];
                p_ += 2;
            }
            return;
        }
        if (u < 10000ULL) [[likely]] {
            const std::uint64_t q = u / 100ULL;
            const std::size_t r1 = static_cast<std::size_t>(u - q * 100ULL) * 2;
            if (q < 10ULL) {
                p_[0] = static_cast<char>('0' + q);
                p_[1] = kDigitPairs[r1];
                p_[2] = kDigitPairs[r1 + 1];
                p_ += 3;
            } else {
                const std::size_t r0 = static_cast<std::size_t>(q) * 2;
                p_[0] = kDigitPairs[r0];
                p_[1] = kDigitPairs[r0 + 1];
                p_[2] = kDigitPairs[r1];
                p_[3] = kDigitPairs[r1 + 1];
                p_ += 4;
            }
            return;
        }
        append_u64_large(u);
    }

    [[gnu::noinline]] void append_u64_large(std::uint64_t u) {
        char tmp[24];
        char* tp = tmp + sizeof(tmp);
        while (u >= 100ULL) {
            const std::uint64_t q = u / 100ULL;
            const std::size_t r = static_cast<std::size_t>(u - q * 100ULL) * 2;
            u = q;
            tp -= 2;
            tp[0] = kDigitPairs[r];
            tp[1] = kDigitPairs[r + 1];
        }
        if (u >= 10ULL) {
            const std::size_t r = static_cast<std::size_t>(u) * 2;
            tp -= 2;
            tp[0] = kDigitPairs[r];
            tp[1] = kDigitPairs[r + 1];
        } else {
            *--tp = static_cast<char>('0' + u);
        }
        const std::size_t len = static_cast<std::size_t>((tmp + sizeof(tmp)) - tp);
        std::memcpy(p_, tp, len);
        p_ += len;
    }

    [[gnu::noinline]] void append_double_slow(double v) {
        ensure_small();
        auto [ptr, ec] = std::to_chars(p_, p_ + 32, v);
        if (ec == std::errc{}) [[likely]] {
            p_ = ptr;
        } else {
            const std::string s = std::format("{}", v);
            append_lit(s.data(), s.size());
        }
    }

    [[gnu::always_inline]] inline void append_double(double v) {
        ensure_small();
        if (!std::isfinite(v)) [[unlikely]] {
            std::memcpy(p_, "null", 4);
            p_ += 4;
            return;
        }
        if (v == 0.0) {
            if (std::signbit(v)) *p_++ = '-';
            *p_++ = '0';
            return;
        }
        const double av = std::abs(v);
        if (av < 100000.0) [[likely]] {
            const double tr = std::trunc(v);
            if (tr == v) {
                append_i64(static_cast<std::int64_t>(tr));
                return;
            }
            if (av >= 0.01) {
                const auto scaled = static_cast<std::uint64_t>(std::llround(av * 100.0));
                if (static_cast<double>(scaled) / 100.0 == av) [[likely]] {
                    if (v < 0.0) *p_++ = '-';
                    const std::uint64_t whole = scaled / 100ULL;
                    const std::uint64_t frac = scaled - whole * 100ULL;
                    append_i64(static_cast<std::int64_t>(whole));
                    *p_++ = '.';
                    const std::size_t r = static_cast<std::size_t>(frac) * 2;
                    *p_++ = kDigitPairs[r];
                    if (kDigitPairs[r + 1] != '0') *p_++ = kDigitPairs[r + 1];
                    return;
                }
            }
        }
        append_double_slow(v);
    }

    [[nodiscard]] [[gnu::always_inline]] static bool try_copy_short_plain(char* dst, const char* data, std::size_t n) noexcept {
        if (n >= 8) {
#if defined(__aarch64__) || defined(__ARM_NEON)
            const uint8x8_t v0 = vld1_u8(reinterpret_cast<const std::uint8_t*>(data));
            const uint8x8_t v1 = vld1_u8(reinterpret_cast<const std::uint8_t*>(data + n - 8));
            const uint8x8_t v_ctrl = vdup_n_u8(0x20u);
            const uint8x8_t v_quot = vdup_n_u8('"');
            const uint8x8_t v_bsl  = vdup_n_u8('\\');
            const uint8x8_t h0 = vorr_u8(vorr_u8(vclt_u8(v0, v_ctrl), vceq_u8(v0, v_quot)), vceq_u8(v0, v_bsl));
            const uint8x8_t h1 = vorr_u8(vorr_u8(vclt_u8(v1, v_ctrl), vceq_u8(v1, v_quot)), vceq_u8(v1, v_bsl));
            if (vmaxv_u8(vorr_u8(h0, h1)) != 0u) [[unlikely]] return false;
            vst1_u8(reinterpret_cast<std::uint8_t*>(dst), v0);
            vst1_u8(reinterpret_cast<std::uint8_t*>(dst + n - 8), v1);
            return true;
#elif (defined(__x86_64__) || defined(_M_X64)) && defined(__SSE2__)
            const auto v0 = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(data));
            const auto v1 = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(data + n - 8));
            const auto v = _mm_unpacklo_epi64(v0, v1);
            const auto hit = _mm_cmpeq_epi8(_mm_subs_epu8(v, _mm_set1_epi8(31)), _mm_setzero_si128()) |
                _mm_cmpeq_epi8(v, _mm_set1_epi8('"')) | _mm_cmpeq_epi8(v, _mm_set1_epi8('\\'));
            if (_mm_movemask_epi8(hit)) [[unlikely]] return false;
            _mm_storel_epi64(reinterpret_cast<__m128i*>(dst), v0);
            _mm_storel_epi64(reinterpret_cast<__m128i*>(dst + n - 8), v1);
            return true;
#else
            std::uint64_t w0, w1;
            std::memcpy(&w0, data, 8);
            std::memcpy(&w1, data + n - 8, 8);
            if (swar_has_json_special8(w0) || swar_has_json_special8(w1)) [[unlikely]] return false;
            std::memcpy(dst, &w0, 8);
            std::memcpy(dst + n - 8, &w1, 8);
            return true;
#endif
        }
        if (n >= 4) {
            std::uint32_t w0, w1;
            std::memcpy(&w0, data, 4);
            std::memcpy(&w1, data + n - 4, 4);
#if defined(__aarch64__) || defined(__ARM_NEON)
            const uint8x8_t v = vcreate_u8(static_cast<std::uint64_t>(w0) | (static_cast<std::uint64_t>(w1) << 32));
            const uint8x8_t hit = vorr_u8(
                vorr_u8(vclt_u8(v, vdup_n_u8(0x20u)), vceq_u8(v, vdup_n_u8('"'))),
                vceq_u8(v, vdup_n_u8('\\')));
            if (vmaxv_u8(hit) != 0u) [[unlikely]] return false;
#elif (defined(__x86_64__) || defined(_M_X64)) && defined(__SSE2__)
            const auto v = _mm_set_epi32(0, 0, static_cast<int>(w1), static_cast<int>(w0));
            const auto hit = _mm_cmpeq_epi8(_mm_subs_epu8(v, _mm_set1_epi8(31)), _mm_setzero_si128()) |
                _mm_cmpeq_epi8(v, _mm_set1_epi8('"')) | _mm_cmpeq_epi8(v, _mm_set1_epi8('\\'));
            if (_mm_movemask_epi8(hit) & 0xff) [[unlikely]] return false;
#else
            if (swar_has_json_special4(w0) || swar_has_json_special4(w1)) [[unlikely]] return false;
#endif
            std::memcpy(dst, &w0, 4);
            std::memcpy(dst + n - 4, &w1, 4);
            return true;
        }
        std::uint8_t dirty = 0;
        for (std::size_t i = 0; i < n; ++i) {
            const auto c = static_cast<unsigned char>(data[i]);
            dirty |= kJsonEscapeLut[c];
            dst[i] = static_cast<char>(c);
        }
        return dirty == 0;
    }

    [[gnu::always_inline]] inline void write_quoted_key_ensured(std::string_view raw) {
        const char* data = raw.data();
        const std::size_t n = raw.size();
        if (n < 16) [[likely]] {
            if (try_copy_short_plain(p_ + 1, data, n)) [[likely]] {
                p_[0] = '"';
                p_[n + 1] = '"';
                p_[n + 2] = ':';
                p_ += n + 3;
                return;
            }
        }
        write_quoted(raw);
        push(':');
    }

    [[gnu::always_inline]] inline void write_quoted(std::string_view raw) {
        const char* data = raw.data();
        const std::size_t n = raw.size();
        // Single-pass SWAR copy+scan for short strings (< 16 B, covers nearly all JSON keys!)
        if (n < 16) [[likely]] {
            ensure_small();
            if (try_copy_short_plain(p_ + 1, data, n)) [[likely]] {
                p_[0] = '"';
                p_[n + 1] = '"';
                p_ += n + 2;
                return;
            }
        } else if (n < 256) [[likely]] {
            ensure(n + 2);
#if defined(__aarch64__) || defined(__ARM_NEON)
            const uint8x16_t v_ctrl = vdupq_n_u8(0x20u);
            const uint8x16_t v_quot = vdupq_n_u8('"');
            const uint8x16_t v_bsl  = vdupq_n_u8('\\');
            char* dst = p_ + 1;
            uint8x16_t acc = vdupq_n_u8(0);
            std::size_t off = 0;
            for (; off + 16 <= n; off += 16) {
                const uint8x16_t v = vld1q_u8(reinterpret_cast<const std::uint8_t*>(data + off));
                vst1q_u8(reinterpret_cast<std::uint8_t*>(dst + off), v);
                acc = vorrq_u8(acc, vorrq_u8(vorrq_u8(vcltq_u8(v, v_ctrl), vceqq_u8(v, v_quot)), vceqq_u8(v, v_bsl)));
            }
            if (off < n) {
                const uint8x16_t v = vld1q_u8(reinterpret_cast<const std::uint8_t*>(data + n - 16));
                vst1q_u8(reinterpret_cast<std::uint8_t*>(dst + n - 16), v);
                acc = vorrq_u8(acc, vorrq_u8(vorrq_u8(vcltq_u8(v, v_ctrl), vceqq_u8(v, v_quot)), vceqq_u8(v, v_bsl)));
            }
            if (vmaxvq_u8(acc) == 0u) [[likely]] {
                p_[0] = '"';
                p_[n + 1] = '"';
                p_ += n + 2;
                return;
            }
#elif (defined(__x86_64__) || defined(_M_X64)) && defined(__SSE2__)
            if (n >= 32 && fsus::detail::has_avx2()) {
                if (copy_json_plain_avx2(p_ + 1, data, n)) {
                    p_[0] = '"';
                    p_[n + 1] = '"';
                    p_ += n + 2;
                    return;
                }
            } else {
                const __m128i v_quot = _mm_set1_epi8('"');
                const __m128i v_bsl  = _mm_set1_epi8('\\');
                const __m128i v_ctrl = _mm_set1_epi8(0x1F);
                const __m128i zero = _mm_setzero_si128();
                char* dst = p_ + 1;
                __m128i acc = zero;
                std::size_t off = 0;
                for (; off + 16 <= n; off += 16) {
                    const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(data + off));
                    _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + off), v);
                    const __m128i is_ctrl = _mm_cmpeq_epi8(_mm_subs_epu8(v, v_ctrl), zero);
                    acc = _mm_or_si128(acc, _mm_or_si128(_mm_or_si128(is_ctrl, _mm_cmpeq_epi8(v, v_quot)), _mm_cmpeq_epi8(v, v_bsl)));
                }
                if (off < n) {
                    const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(data + n - 16));
                    _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + n - 16), v);
                    const __m128i is_ctrl = _mm_cmpeq_epi8(_mm_subs_epu8(v, v_ctrl), zero);
                    acc = _mm_or_si128(acc, _mm_or_si128(_mm_or_si128(is_ctrl, _mm_cmpeq_epi8(v, v_quot)), _mm_cmpeq_epi8(v, v_bsl)));
                }
                if (_mm_movemask_epi8(acc) == 0) [[likely]] {
                    p_[0] = '"';
                    p_[n + 1] = '"';
                    p_ += n + 2;
                    return;
                }
            }
#else
            const std::size_t sp = find_json_special(data, 0, n);
            if (sp == n) [[likely]] {
                *p_++ = '"';
                std::memcpy(p_, data, n);
                p_ += n;
                *p_++ = '"';
                return;
            }
#endif
        }
        write_quoted_escaped_slow(data, n);
    }

    [[gnu::noinline]] void write_quoted_escaped_slow(const char* data, std::size_t n) {
        static constexpr char hex[] = "0123456789abcdef";
        push('"');
        std::size_t pos = 0;
        while (pos < n) {
            const std::size_t next_sp = find_json_special(data, pos, n);
            if (next_sp > pos) {
                append_lit(data + pos, next_sp - pos);
                pos = next_sp;
                if (pos >= n) break;
            }
            ensure_small();
            const auto ch = static_cast<unsigned char>(data[pos++]);
            switch (ch) {
                case '"':  *p_++ = '\\'; *p_++ = '"'; break;
                case '\\': *p_++ = '\\'; *p_++ = '\\'; break;
                case '\b': *p_++ = '\\'; *p_++ = 'b'; break;
                case '\f': *p_++ = '\\'; *p_++ = 'f'; break;
                case '\n': *p_++ = '\\'; *p_++ = 'n'; break;
                case '\r': *p_++ = '\\'; *p_++ = 'r'; break;
                case '\t': *p_++ = '\\'; *p_++ = 't'; break;
                default:
                    std::memcpy(p_, "\\u00", 4);
                    p_[4] = hex[ch >> 4];
                    p_[5] = hex[ch & 0x0f];
                    p_ += 6;
                    break;
            }
        }
        push('"');
    }

private:
    [[gnu::noinline]] void grow(std::size_t extra) {
        const std::size_t used = static_cast<std::size_t>(p_ - base_);
        const std::size_t new_cap = std::max<std::size_t>(used + extra + 128, used * 2 + 256);
        out_.resize_and_overwrite(new_cap, [](char*, std::size_t n) noexcept { return n; });
        base_ = out_.data();
        p_ = base_ + used;
        end_ = base_ + out_.size() - 64;
    }

    std::string& out_;
    char* base_ = nullptr;
    char* p_ = nullptr;
    char* end_ = nullptr;
};

void write_quoted_into(std::string& out, std::string_view raw) {
    static constexpr char hex[] = "0123456789abcdef";
    const char* const data = raw.data();
    const std::size_t n = raw.size();
    const std::size_t first_sp = find_json_special(data, 0, n);
    if (first_sp == n) [[likely]] {
        if (n <= 62) [[likely]] {
            char tmp[64];
            tmp[0] = '"';
            if (n > 0) std::memcpy(tmp + 1, data, n);
            tmp[n + 1] = '"';
            out.append(tmp, n + 2);
        } else {
            out.push_back('"');
            out.append(data, n);
            out.push_back('"');
        }
        return;
    }
    out.push_back('"');
    std::size_t pos = 0;
    std::size_t next_sp = first_sp;
    while (pos < n) {
        if (next_sp > pos) {
            out.append(data + pos, next_sp - pos);
            pos = next_sp;
            if (pos >= n) break;
        }
        const auto ch = static_cast<unsigned char>(data[pos++]);
        switch (ch) {
            case '"':  out.append("\\\"", 2); break;
            case '\\': out.append("\\\\", 2); break;
            case '\b': out.append("\\b", 2); break;
            case '\f': out.append("\\f", 2); break;
            case '\n': out.append("\\n", 2); break;
            case '\r': out.append("\\r", 2); break;
            case '\t': out.append("\\t", 2); break;
            default: {
                char esc[6] = {'\\', 'u', '0', '0', hex[ch >> 4], hex[ch & 0x0fu]};
                out.append(esc, 6);
                break;
            }
        }
        next_sp = find_json_special(data, pos, n);
    }
    out.push_back('"');
}

void stringify_array(JsonOut& jo, const Array& v);
void stringify_object(JsonOut& jo, const Object& v);

[[gnu::always_inline]] inline void stringify_leaf_or_dispatch(JsonOut& jo, const Value& val) {
    switch (val.kind()) {
        case Value::Kind::Null:
            jo.append_lit("null", 4);
            break;
        case Value::Kind::Bool:
            if (val.storage_.b) jo.append_lit("true", 4);
            else jo.append_lit("false", 5);
            break;
        case Value::Kind::Int:
            jo.append_i64(val.storage_.i);
            break;
        case Value::Kind::Double:
            jo.append_double(val.storage_.d);
            break;
        case Value::Kind::String:
            jo.write_quoted(val.storage_.s);
            break;
        case Value::Kind::Array:
            stringify_array(jo, val.storage_.a);
            break;
        case Value::Kind::Object:
            stringify_object(jo, val.storage_.o);
            break;
    }
}

[[gnu::noinline]] void stringify_array(JsonOut& jo, const Array& v) {
    jo.push('[');
    for (std::size_t i = 0; i < v.size(); ++i) {
        jo.ensure_small();
        if (i > 0) jo.push_unchecked(',');
        stringify_leaf_or_dispatch(jo, v[i]);
    }
    jo.push(']');
}

[[gnu::noinline]] void stringify_object(JsonOut& jo, const Object& v) {
    jo.push('{');
    for (std::size_t i = 0; i < v.size(); ++i) {
        jo.ensure_small();
        if (i > 0) jo.push_unchecked(',');
        jo.write_quoted_key_ensured(v[i].first);
        stringify_leaf_or_dispatch(jo, v[i].second);
    }
    jo.push('}');
}

} // namespace

std::optional<Value> parse(std::string_view json_text, ParseOptions opts) {
    return Parser(json_text, opts).parse_root();
}

std::optional<Value> parse(std::span<const std::uint8_t> utf8_bytes, ParseOptions opts) {
    return parse(std::string_view(reinterpret_cast<const char*>(utf8_bytes.data()), utf8_bytes.size()), opts);
}

std::string stringify(const Value& val) {
    std::size_t hint = 256;
    if (const auto* arr = val.if_array()) {
        hint = std::max<std::size_t>(256, arr->size() * 64);
    } else if (const auto* obj = val.if_object()) {
        hint = std::max<std::size_t>(256, obj->size() * 96);
        for (const auto& [k, v] : *obj) {
            if (const auto* sub = v.if_array()) {
                hint += sub->size() * 128;
            }
        }
    }
    std::string out;
    JsonOut jo(out, std::min<std::size_t>(hint, 1 << 20));
    stringify_leaf_or_dispatch(jo, val);
    jo.flush();
    return out;
}

void append_quoted_string(std::string& out, std::string_view raw) {
    write_quoted_into(out, raw);
}

std::string quote_string(std::string_view raw) {
    std::string out;
    out.reserve(raw.size() + 2);
    write_quoted_into(out, raw);
    return out;
}

} // namespace fsus::json
