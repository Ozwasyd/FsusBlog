module;

#if defined(__aarch64__) || defined(__ARM_NEON)
#include <arm_neon.h>
#if defined(__ARM_FEATURE_CRC32)
#include <arm_acle.h>
#endif
#elif defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#endif

module fsus.lua;

import std;
import fsus.types;
import fsus.json;

namespace fsus::lua {

namespace {

constexpr std::array<std::string_view, 29> kV1Hooks = {
    "markdown.render.before",
    "markdown.render.after",
    "article.publish.before",
    "article.publish.after",
    "article.update.before",
    "article.update.after",
    "article.delete.before",
    "article.delete.after",
    "article.read.before",
    "article.read.after",
    "comment.submit.before",
    "comment.submit.after",
    "comment.moderate.before",
    "comment.moderate.after",
    "comment.anonymous.before",
    "comment.anonymous.after",
    "search.query.before",
    "search.query.after",
    "feed.generate.before",
    "feed.generate.after",
    "sitemap.generate.after",
    "waf.request.inspect",
    "waf.risk.score",
    "auth.login.after",
    "auth.logout.after",
    "theme.render.head",
    "theme.render.footer",
    "telemetry.rum.ingest",
    "cron.tick",
};

constexpr std::array<std::string_view, 17> kV1Caps = {
    "markdown.read",
    "markdown.transform",
    "article.meta.read",
    "article.meta.write",
    "comment.read",
    "comment.filter",
    "comment.moderate",
    "search.query",
    "feed.transform",
    "theme.inject.head",
    "theme.inject.footer",
    "waf.inspect",
    "waf.score",
    "telemetry.read",
    "config.read",
    "cache.read",
    "audit.emit",
};

struct LuaError : std::runtime_error {
    bool uncatchable = false;
    explicit LuaError(std::string_view m, bool uncatch = false)
        : std::runtime_error(std::string(m)), uncatchable(uncatch) {}
};

[[nodiscard]] inline std::uint64_t deadline_ticks_from_ms(int ms) noexcept {
    static const std::uint64_t kTicksPerSec = fast_monotonic_ticks_per_sec();
    const std::uint64_t delta = (static_cast<std::uint64_t>(ms) * kTicksPerSec + 999ULL) / 1000ULL;
    return fast_monotonic_ticks() + delta;
}

struct LuaLimits {
    std::uint64_t deadline_ticks = 0;
    std::size_t steps = 0;
    std::size_t approx_bytes = 0;
    std::size_t depth = 0;

    inline void tick(std::size_t mem = 0) {
        if (++steps > MaxLuaInstructions) [[unlikely]] throw LuaError("Lua instruction quota exceeded", true);
        approx_bytes += mem;
        if (approx_bytes > MaxLuaMemoryBytes) [[unlikely]] throw LuaError("Lua memory quota exceeded", true);
        if ((steps & 255u) == 0 && fast_monotonic_ticks() > deadline_ticks) [[unlikely]] throw LuaError("Lua timeout exceeded", true);
    }
};

struct LuaVal;
struct LuaTable;
struct LuaFn;
struct LuaGlobals;
struct LuaProto;
struct LuaArena;

enum class ValTag : std::uint8_t {
    Nil = 0,
    Bool = 1,
    Num = 2,
    Str = 3,
    Table = 4,
    Fn = 5,
};

// 8-byte IEEE-754 NaN-boxed LuaVal with Int32 fast subtype (halves register & array_part footprint!):
//   bits < 0xFFF8_0000_0000_0000 : IEEE-754 double (canonical NaN = 0x7FF8_0000_0000_0000)
//   0xFFF9_0000_0000_0000        : Nil
//   0xFFF9_0000_0000_0002        : Bool false  (truthy() == ((bits & ~2ULL) != kValNil)!)
//   0xFFF9_0000_0000_0003        : Bool true
//   0xFFFB_XXXX_XXXX_XXXX        : const std::string* (48-bit pointer)
//   0xFFFC_XXXX_XXXX_XXXX        : LuaTable*          (48-bit pointer)
//   0xFFFD_XXXX_XXXX_XXXX        : LuaFn*             (48-bit pointer)
//   0xFFFF_0000_XXXX_XXXX        : Int32 (top 16 bits all-1s -> both_int(a,b) == ((a & b) >= kTagInt)!)
struct LuaVal {
    static constexpr std::uint64_t kCanonNaN = 0x7FF8000000000000ULL;
    static constexpr std::uint64_t kTagMask  = 0xFFFF000000000000ULL;
    static constexpr std::uint64_t kPtrMask  = 0x0000FFFFFFFFFFFFULL;
    static constexpr std::uint64_t kTagMin   = 0xFFF8000000000000ULL;
    static constexpr std::uint64_t kValNil   = 0xFFF9000000000000ULL;
    static constexpr std::uint64_t kValFalse = 0xFFF9000000000002ULL;
    static constexpr std::uint64_t kValTrue  = 0xFFF9000000000003ULL;
    static constexpr std::uint64_t kTagStr   = 0xFFFB000000000000ULL;
    static constexpr std::uint64_t kTagTable = 0xFFFC000000000000ULL;
    static constexpr std::uint64_t kTagFn    = 0xFFFD000000000000ULL;
    static constexpr std::uint64_t kTagInt   = 0xFFFF000000000000ULL;

    std::uint64_t bits_ = kValNil;

    constexpr LuaVal() noexcept = default;
    constexpr explicit LuaVal(bool b) noexcept : bits_(b ? kValTrue : kValFalse) {}
    explicit LuaVal(double d) noexcept { set_num(d); }
    explicit LuaVal(const std::string* s) noexcept { set_str(s); }
    explicit LuaVal(LuaTable* t) noexcept { set_table(t); }
    explicit LuaVal(LuaFn* f) noexcept { set_fn(f); }
    LuaVal(const char*) = delete;

    [[nodiscard]] static constexpr LuaVal from_int(std::int32_t i) noexcept {
        LuaVal v;
        v.bits_ = kTagInt | static_cast<std::uint32_t>(i);
        return v;
    }

    [[nodiscard]] static inline bool both_int(LuaVal a, LuaVal b) noexcept {
        return (a.bits_ & b.bits_) >= kTagInt;
    }

    [[nodiscard]] inline std::uint64_t raw_bits() const noexcept { return bits_; }

    [[nodiscard]] inline bool is_nil() const noexcept { return bits_ == kValNil; }
    [[nodiscard]] inline bool is_bool() const noexcept { return (bits_ & ~1ULL) == kValFalse; }
    [[nodiscard]] inline bool is_int() const noexcept { return bits_ >= kTagInt; }
    [[nodiscard]] inline bool is_double() const noexcept { return bits_ < kTagMin; }
    [[nodiscard]] inline bool is_num() const noexcept {
        return (bits_ + 0x0001000000000000ULL) < kValNil;
    }
    [[nodiscard]] inline bool is_str() const noexcept { return (bits_ & kTagMask) == kTagStr; }
    [[nodiscard]] inline bool is_table() const noexcept { return (bits_ & kTagMask) == kTagTable; }
    [[nodiscard]] inline bool is_fn() const noexcept { return (bits_ & kTagMask) == kTagFn; }

    inline void set_int(std::int32_t i) noexcept { bits_ = kTagInt | static_cast<std::uint32_t>(i); }
    inline void set_num(double d) noexcept {
        const std::uint64_t b = std::bit_cast<std::uint64_t>(d);
        bits_ = (std::isnan(d) || b >= kTagMin) ? kCanonNaN : b;
    }
    inline void set_num_fast(double d) noexcept {
        const std::uint64_t b = std::bit_cast<std::uint64_t>(d);
        bits_ = (b >= kTagMin) ? kCanonNaN : b;
    }
    inline void set_bool(bool b) noexcept { bits_ = b ? kValTrue : kValFalse; }
    inline void set_nil() noexcept { bits_ = kValNil; }
    inline void set_str(const std::string* s) noexcept {
        bits_ = kTagStr | (reinterpret_cast<std::uintptr_t>(s) & kPtrMask);
    }
    inline void set_table(LuaTable* t) noexcept {
        bits_ = kTagTable | (reinterpret_cast<std::uintptr_t>(t) & kPtrMask);
    }
    inline void set_fn(LuaFn* f) noexcept {
        bits_ = kTagFn | (reinterpret_cast<std::uintptr_t>(f) & kPtrMask);
    }

    [[nodiscard]] inline bool as_bool_unchecked() const noexcept { return (bits_ & 1ULL) != 0ULL; }
    [[nodiscard]] inline std::int32_t as_int_unchecked() const noexcept {
        return static_cast<std::int32_t>(static_cast<std::uint32_t>(bits_));
    }
    [[nodiscard]] inline double as_double_unchecked() const noexcept { return std::bit_cast<double>(bits_); }
    [[nodiscard]] inline double as_num_unchecked() const noexcept {
        return is_int() ? static_cast<double>(as_int_unchecked()) : as_double_unchecked();
    }
    [[nodiscard]] inline const std::string* as_str_ptr_unchecked() const noexcept {
        return reinterpret_cast<const std::string*>(static_cast<std::uintptr_t>(bits_ & kPtrMask));
    }
    [[nodiscard]] inline const std::string& as_str_unchecked() const noexcept { return *as_str_ptr_unchecked(); }
    [[nodiscard]] inline LuaTable* as_table_unchecked() const noexcept {
        return reinterpret_cast<LuaTable*>(static_cast<std::uintptr_t>(bits_ & kPtrMask));
    }
    [[nodiscard]] inline LuaFn* as_fn_unchecked() const noexcept {
        return reinterpret_cast<LuaFn*>(static_cast<std::uintptr_t>(bits_ & kPtrMask));
    }

    [[nodiscard]] inline bool truthy() const noexcept {
        return (bits_ & ~2ULL) != kValNil;
    }

    [[nodiscard]] std::optional<double> try_as_num() const noexcept {
        if (is_num()) return as_num_unchecked();
        if (is_str()) {
            const std::string& s = as_str_unchecked();
            if (s.empty()) return std::nullopt;
            char* end = nullptr;
            double d = std::strtod(s.c_str(), &end);
            if (end && *end == '\0' && end != s.c_str()) return d;
        }
        return std::nullopt;
    }

    [[nodiscard]] inline double as_num() const {
        if (is_num()) [[likely]] return as_num_unchecked();
        if (auto d = try_as_num()) return *d;
        throw LuaError("Expected number");
    }

    [[nodiscard]] std::string to_str() const {
        if (is_int()) return std::to_string(as_int_unchecked());
        if (is_double()) {
            const double d = as_double_unchecked();
            if (std::floor(d) == d && std::abs(d) < 1e15) {
                return std::to_string(static_cast<std::int64_t>(d));
            }
            return std::format("{}", d);
        }
        if (is_str()) return as_str_unchecked();
        if (is_nil()) return "nil";
        if (is_bool()) return as_bool_unchecked() ? "true" : "false";
        if (is_table()) return "table";
        if (is_fn()) return "function";
        return "nil";
    }
};
static_assert(sizeof(LuaVal) == 8 && std::is_trivially_copyable_v<LuaVal>);

struct AstLit {
    ValTag tag = ValTag::Nil;
    bool b = false;
    double num = 0.0;
    std::string str;

    AstLit() = default;
    explicit AstLit(bool v) : tag(ValTag::Bool), b(v) {}
    explicit AstLit(double v) : tag(ValTag::Num), num(v) {}
    explicit AstLit(std::string v) : tag(ValTag::Str), str(std::move(v)) {}

    [[nodiscard]] bool is_nil() const noexcept { return tag == ValTag::Nil; }
    [[nodiscard]] bool is_bool() const noexcept { return tag == ValTag::Bool; }
    [[nodiscard]] bool is_num() const noexcept { return tag == ValTag::Num; }
    [[nodiscard]] bool is_str() const noexcept { return tag == ValTag::Str; }
};

[[nodiscard]] inline bool lua_eq(const LuaVal& a, const LuaVal& b) noexcept {
    if (a.raw_bits() == b.raw_bits()) {
        return !a.is_double() || a.as_double_unchecked() == b.as_double_unchecked();
    }
    if (a.is_num() && b.is_num()) {
        return a.as_num_unchecked() == b.as_num_unchecked();
    }
    if (a.is_str() && b.is_str()) {
        return a.as_str_unchecked() == b.as_str_unchecked();
    }
    return false;
}

struct LuaKeyHash {
    using is_transparent = void;

    [[nodiscard]] std::size_t operator()(std::string_view sv) const noexcept {
        return TransparentStringHash{}(sv) ^ 0x9e3779b97f4a7c15ULL;
    }

    [[nodiscard]] std::size_t operator()(const LuaVal& k) const noexcept {
        if (k.is_str()) return (*this)(std::string_view(k.as_str_unchecked()));
        if (k.is_num()) {
            const double d = k.as_num_unchecked();
            const double norm = (d == 0.0) ? 0.0 : d;
            std::uint64_t bits = std::bit_cast<std::uint64_t>(norm);
            bits ^= bits >> 33;
            bits *= 0xff51afd7ed558ccdULL;
            bits ^= bits >> 33;
            return static_cast<std::size_t>(bits) ^ 0x517cc1b727220a95ULL;
        }
        if (k.is_bool()) return k.as_bool_unchecked() ? 0x10001ULL : 0x10000ULL;
        if (k.is_table()) return std::hash<const void*>{}(k.as_table_unchecked()) ^ 0x20000ULL;
        if (k.is_fn()) return std::hash<const void*>{}(k.as_fn_unchecked()) ^ 0x30000ULL;
        return 0;
    }
};

struct LuaKeyEq {
    using is_transparent = void;

    [[nodiscard]] bool operator()(const LuaVal& a, const LuaVal& b) const noexcept {
        return lua_eq(a, b);
    }
    [[nodiscard]] bool operator()(const LuaVal& a, std::string_view b) const noexcept {
        return a.is_str() && a.as_str_unchecked() == b;
    }
    [[nodiscard]] bool operator()(std::string_view a, const LuaVal& b) const noexcept {
        return b.is_str() && a == b.as_str_unchecked();
    }
};

struct FlatValArray {
    LuaVal* ptr = nullptr;
    std::uint32_t len = 0;
    std::uint32_t cap = 0;

    FlatValArray() noexcept = default;
    ~FlatValArray() noexcept { delete[] ptr; }
    FlatValArray(const FlatValArray&) = delete;
    FlatValArray& operator=(const FlatValArray&) = delete;
    FlatValArray(FlatValArray&& o) noexcept : ptr(o.ptr), len(o.len), cap(o.cap) {
        o.ptr = nullptr; o.len = 0; o.cap = 0;
    }
    FlatValArray& operator=(FlatValArray&& o) noexcept {
        if (this != &o) {
            delete[] ptr;
            ptr = o.ptr; len = o.len; cap = o.cap;
            o.ptr = nullptr; o.len = 0; o.cap = 0;
        }
        return *this;
    }
    [[nodiscard]] std::size_t size() const noexcept { return len; }
    [[nodiscard]] std::size_t capacity() const noexcept { return cap; }
    [[nodiscard]] bool empty() const noexcept { return len == 0; }
    void clear() noexcept { len = 0; }
    void release() noexcept { delete[] ptr; ptr = nullptr; len = 0; cap = 0; }
    [[nodiscard]] LuaVal& operator[](std::size_t i) noexcept { return ptr[i]; }
    [[nodiscard]] const LuaVal& operator[](std::size_t i) const noexcept { return ptr[i]; }
    [[nodiscard]] LuaVal& back() noexcept { return ptr[len - 1]; }
    void pop_back() noexcept { --len; }
    void reserve(std::size_t n) {
        if (n <= cap) return;
        std::uint32_t new_cap = cap ? cap : 16u;
        while (new_cap < n) new_cap = new_cap <= (1u << 30) ? (new_cap * 2u) : static_cast<std::uint32_t>(n);
        auto* np = new LuaVal[new_cap];
        if (len > 0) std::memcpy(np, ptr, static_cast<std::size_t>(len) * sizeof(LuaVal));
        delete[] ptr;
        ptr = np;
        cap = new_cap;
    }
    void push_back(LuaVal v) {
        if (len == cap) [[unlikely]] reserve(static_cast<std::size_t>(len) + 1uz);
        ptr[len++] = v;
    }
};

struct alignas(64) LuaTable {
    static constexpr std::size_t kMaxEntries = 65536;
    static constexpr std::uint32_t kEmptyBucket = 0xFFFFFFFFu;
    static constexpr std::uint32_t kTombstoneBucket = 0xFFFFFFFEu;
    static constexpr std::uint8_t kFlagMt         = 1u << 0;
    static constexpr std::uint8_t kFlagRo         = 1u << 1;
    static constexpr std::uint8_t kFlagHash       = 1u << 2;
    static constexpr std::uint8_t kFlagArrayHoles = 1u << 3;
    // Hot fields packed in first 48 bytes (single L1d cache line for op_GetTable / op_SetTable)
    FlatValArray array_part; // 1-indexed positive integers: key i -> array_part[i - 1]
    std::uint32_t array_holes = 0; // count of nil holes strictly inside [0, array_part.len)
    LuaTable* metatable = nullptr;
    std::uint8_t fast_flags = 0; // bit 0: has_mt, bit 1: read_only, bit 2: !hash_entries.empty(), bit 3: array_holes!=0
    bool read_only = false;
    std::vector<std::pair<LuaVal, LuaVal>> hash_entries;
    // Flat open-addressed power-of-2 hash index (zero per-key malloc/free node chasing!)
    std::vector<std::uint32_t> hash_buckets;
    std::size_t hash_used_slots = 0; // live + tombstones

    inline void set_metatable(LuaTable* mt) noexcept {
        metatable = mt;
        if (mt != nullptr) fast_flags |= kFlagMt;
        else fast_flags &= static_cast<std::uint8_t>(~kFlagMt);
    }

    inline void set_read_only(bool ro) noexcept {
        read_only = ro;
        if (ro) fast_flags |= kFlagRo;
        else fast_flags &= static_cast<std::uint8_t>(~kFlagRo);
    }

    void reset_for_reuse(std::size_t reserve_arr = 0) {
        array_part.clear();
        if (reserve_arr > array_part.capacity()) array_part.reserve(reserve_arr);
        array_holes = 0;
        hash_entries.clear();
        if (!hash_buckets.empty()) hash_buckets.clear();
        hash_used_slots = 0;
        metatable = nullptr;
        fast_flags = 0;
        read_only = false;
    }

    [[nodiscard]] static inline std::size_t try_array_index(const LuaVal& key) noexcept {
        if (key.is_int()) [[likely]] {
            const std::int32_t i = key.as_int_unchecked();
            return (i >= 1 && i <= static_cast<std::int32_t>(kMaxEntries)) ? static_cast<std::size_t>(i) : 0uz;
        }
        if (key.is_double()) {
            const double d = key.as_double_unchecked();
            if (d >= 1.0 && d <= static_cast<double>(kMaxEntries)) {
                auto i = static_cast<std::size_t>(d);
                if (static_cast<double>(i) == d) return i;
            }
        }
        return 0;
    }

    [[nodiscard]] std::size_t total_size() const noexcept {
        return static_cast<std::size_t>(array_part.len - array_holes) + hash_entries.size();
    }

    static constexpr std::size_t kSmallHashLimit = 8;

    void rehash_buckets(std::size_t min_cap) {
        std::size_t cap = 32;
        while (cap < min_cap) cap <<= 1;
        hash_buckets.assign(cap, kEmptyBucket);
        const std::size_t mask = cap - 1;
        for (std::size_t i = 0; i < hash_entries.size(); ++i) {
            std::size_t slot = LuaKeyHash{}(hash_entries[i].first) & mask;
            while (hash_buckets[slot] != kEmptyBucket) slot = (slot + 1) & mask;
            hash_buckets[slot] = static_cast<std::uint32_t>(i);
        }
        hash_used_slots = hash_entries.size();
    }

    [[nodiscard]] std::size_t find_bucket_sv(std::string_view key) const noexcept {
        const std::size_t mask = hash_buckets.size() - 1;
        std::size_t slot = LuaKeyHash{}(key) & mask;
        while (true) {
            const std::uint32_t b = hash_buckets[slot];
            if (b == kEmptyBucket) return hash_buckets.size();
            if (b != kTombstoneBucket) {
                const auto& k = hash_entries[b].first;
                if (k.is_str() && k.as_str_unchecked() == key) return slot;
            }
            slot = (slot + 1) & mask;
        }
    }

    [[nodiscard]] std::size_t find_bucket_val(const LuaVal& key) const noexcept {
        const std::size_t mask = hash_buckets.size() - 1;
        std::size_t slot = LuaKeyHash{}(key) & mask;
        while (true) {
            const std::uint32_t b = hash_buckets[slot];
            if (b == kEmptyBucket) return hash_buckets.size();
            if (b != kTombstoneBucket && lua_eq(hash_entries[b].first, key)) return slot;
            slot = (slot + 1) & mask;
        }
    }

    void insert_bucket_entry(std::size_t entry_idx) {
        if (hash_buckets.empty() || (hash_used_slots + 1) * 10 >= hash_buckets.size() * 7) {
            rehash_buckets(std::max<std::size_t>(32, hash_entries.size() * 2 + 8));
            return;
        }
        const std::size_t mask = hash_buckets.size() - 1;
        std::size_t slot = LuaKeyHash{}(hash_entries[entry_idx].first) & mask;
        while (hash_buckets[slot] != kEmptyBucket && hash_buckets[slot] != kTombstoneBucket) {
            slot = (slot + 1) & mask;
        }
        if (hash_buckets[slot] == kEmptyBucket) ++hash_used_slots;
        hash_buckets[slot] = static_cast<std::uint32_t>(entry_idx);
    }

    [[nodiscard]] LuaVal rawget_sv(std::string_view key) const {
        if (hash_entries.empty()) return LuaVal{};
        if (hash_buckets.empty()) {
            for (const auto& [k, v] : hash_entries) {
                if (k.is_str() && k.as_str_unchecked() == key) return v;
            }
            return LuaVal{};
        }
        const std::size_t slot = find_bucket_sv(key);
        if (slot < hash_buckets.size()) return hash_entries[hash_buckets[slot]].second;
        return LuaVal{};
    }

    [[nodiscard]] LuaVal rawget(const LuaVal& key) const {
        if (key.is_nil()) return LuaVal{};
        if (const std::size_t idx = try_array_index(key); idx != 0) {
            if (idx <= array_part.size()) return array_part[idx - 1];
            if (hash_entries.empty()) return LuaVal{};
        }
        if (hash_entries.empty()) return LuaVal{};
        if (hash_buckets.empty()) {
            for (const auto& [k, v] : hash_entries) {
                if (lua_eq(k, key)) return v;
            }
            return LuaVal{};
        }
        const std::size_t slot = find_bucket_val(key);
        if (slot < hash_buckets.size()) return hash_entries[hash_buckets[slot]].second;
        return LuaVal{};
    }

    void promote_hash_index() {
        rehash_buckets(hash_entries.size() * 2 + 8);
    }

    void erase_hash_idx(std::size_t idx) {
        const std::size_t last = hash_entries.size() - 1;
        if (!hash_buckets.empty()) {
            const std::size_t del_slot = find_bucket_val(hash_entries[idx].first);
            if (del_slot < hash_buckets.size()) hash_buckets[del_slot] = kTombstoneBucket;
            if (idx != last) {
                const std::size_t moved_slot = find_bucket_val(hash_entries[last].first);
                hash_entries[idx] = hash_entries[last];
                if (moved_slot < hash_buckets.size()) hash_buckets[moved_slot] = static_cast<std::uint32_t>(idx);
            }
        } else if (idx != last) {
            hash_entries[idx] = hash_entries[last];
        }
        hash_entries.pop_back();
        if (hash_entries.empty()) fast_flags &= static_cast<std::uint8_t>(~kFlagHash);
    }

    void absorb_contiguous_hash_keys() {
        while (!hash_entries.empty() && array_part.size() < kMaxEntries) {
            LuaVal next_k{static_cast<double>(array_part.size() + 1)};
            std::size_t hidx = hash_entries.size();
            if (hash_buckets.empty()) {
                for (std::size_t i = 0; i < hash_entries.size(); ++i) {
                    if (lua_eq(hash_entries[i].first, next_k)) { hidx = i; break; }
                }
            } else {
                const std::size_t slot = find_bucket_val(next_k);
                if (slot < hash_buckets.size()) hidx = hash_buckets[slot];
            }
            if (hidx == hash_entries.size()) break;
            LuaVal moved_val = hash_entries[hidx].second;
            erase_hash_idx(hidx);
            array_part.push_back(moved_val);
        }
    }

    void rawset(const LuaVal& key, LuaVal val) {
        if (read_only) [[unlikely]] throw LuaError("Cannot modify read-only stdlib table");
        if (key.is_nil()) [[unlikely]] throw LuaError("table index is nil");
        if (key.is_num()) {
            if (key.is_double() && std::isnan(key.as_double_unchecked())) [[unlikely]] throw LuaError("table index is NaN");
            const std::size_t idx = try_array_index(key);
            if (idx != 0) {
                if (idx == array_part.size() + 1) [[likely]] {
                    if (val.is_nil()) return;
                    if (total_size() >= kMaxEntries) [[unlikely]] throw LuaError("Table size limit exceeded");
                    array_part.push_back(val);
                    if (!hash_entries.empty()) [[unlikely]] absorb_contiguous_hash_keys();
                    return;
                }
                if (idx <= array_part.size()) {
                    const bool was_nil = array_part[idx - 1].is_nil();
                    if (val.is_nil()) {
                        if (!was_nil) {
                            array_part[idx - 1].set_nil();
                            ++array_holes;
                            while (!array_part.empty() && array_part.back().is_nil()) {
                                array_part.pop_back();
                                --array_holes;
                            }
                            if (array_holes != 0) fast_flags |= kFlagArrayHoles;
                            else fast_flags &= static_cast<std::uint8_t>(~kFlagArrayHoles);
                        }
                    } else {
                        if (was_nil) {
                            if (total_size() >= kMaxEntries) [[unlikely]] throw LuaError("Table size limit exceeded");
                            --array_holes;
                            if (array_holes == 0) fast_flags &= static_cast<std::uint8_t>(~kFlagArrayHoles);
                        }
                        array_part[idx - 1] = val;
                    }
                    return;
                }
            }
        }
        if (hash_buckets.empty()) {
            for (std::size_t i = 0; i < hash_entries.size(); ++i) {
                if (lua_eq(hash_entries[i].first, key)) {
                    if (val.is_nil()) erase_hash_idx(i);
                    else hash_entries[i].second = val;
                    return;
                }
            }
            if (!val.is_nil()) {
                if (total_size() >= kMaxEntries) [[unlikely]] throw LuaError("Table size limit exceeded");
                hash_entries.emplace_back(key, val);
                fast_flags |= kFlagHash;
                if (hash_entries.size() > kSmallHashLimit) promote_hash_index();
            }
            return;
        }
        if (const std::size_t slot = find_bucket_val(key); slot < hash_buckets.size()) {
            const std::size_t idx = hash_buckets[slot];
            if (val.is_nil()) {
                erase_hash_idx(idx);
            } else {
                hash_entries[idx].second = val;
            }
            return;
        }
        if (!val.is_nil()) {
            if (total_size() >= kMaxEntries) [[unlikely]] throw LuaError("Table size limit exceeded");
            const std::size_t new_idx = hash_entries.size();
            hash_entries.emplace_back(key, val);
            fast_flags |= kFlagHash;
            insert_bucket_entry(new_idx);
        }
    }

    void rawset_sv(std::string_view key, LuaVal val, LuaArena& arena);

    [[nodiscard]] std::int64_t array_len() const noexcept {
        if (array_holes == 0) {
            return static_cast<std::int64_t>(array_part.size());
        }
        std::size_t n = 0;
        while (n < array_part.size() && !array_part[n].is_nil()) ++n;
        return static_cast<std::int64_t>(n);
    }

    [[nodiscard]] std::pair<LuaVal, LuaVal> next_pair(const LuaVal& prev_key) const {
        auto first_hash = [&]() -> std::pair<LuaVal, LuaVal> {
            if (hash_entries.empty()) return {LuaVal{}, LuaVal{}};
            return hash_entries[0];
        };
        if (prev_key.is_nil()) {
            for (std::size_t i = 0; i < array_part.size(); ++i) {
                if (!array_part[i].is_nil()) return {LuaVal{static_cast<double>(i + 1)}, array_part[i]};
            }
            return first_hash();
        }
        if (const std::size_t idx = try_array_index(prev_key); idx != 0 && idx <= array_part.size()) {
            for (std::size_t i = idx; i < array_part.size(); ++i) {
                if (!array_part[i].is_nil()) return {LuaVal{static_cast<double>(i + 1)}, array_part[i]};
            }
            return first_hash();
        }
        if (hash_buckets.empty()) {
            for (std::size_t i = 0; i < hash_entries.size(); ++i) {
                if (lua_eq(hash_entries[i].first, prev_key)) {
                    if (i + 1 < hash_entries.size()) return hash_entries[i + 1];
                    return {LuaVal{}, LuaVal{}};
                }
            }
            return {LuaVal{}, LuaVal{}};
        }
        if (const std::size_t slot = find_bucket_val(prev_key); slot < hash_buckets.size()) {
            const std::size_t next_i = static_cast<std::size_t>(hash_buckets[slot]) + 1;
            if (next_i < hash_entries.size()) return hash_entries[next_i];
        }
        return {LuaVal{}, LuaVal{}};
    }
};

struct NativeResultSink {
    LuaVal inline_buf[8]{};
    std::size_t count = 0;
    std::vector<LuaVal> overflow;

    inline void push(const LuaVal& v) {
        if (count < 8 && overflow.empty()) [[likely]] {
            inline_buf[count++] = v;
        } else {
            if (overflow.empty()) {
                overflow.reserve(16);
                overflow.insert(overflow.end(), inline_buf, inline_buf + count);
            }
            overflow.push_back(v);
            ++count;
        }
    }

    inline void set1(const LuaVal& v) noexcept {
        inline_buf[0] = v;
        count = 1;
    }

    inline void set2(const LuaVal& v0, const LuaVal& v1) noexcept {
        inline_buf[0] = v0;
        inline_buf[1] = v1;
        count = 2;
    }

    inline void set3(const LuaVal& v0, const LuaVal& v1, const LuaVal& v2) noexcept {
        inline_buf[0] = v0;
        inline_buf[1] = v1;
        inline_buf[2] = v2;
        count = 3;
    }

    [[nodiscard]] inline const LuaVal* data() const noexcept {
        return overflow.empty() ? inline_buf : overflow.data();
    }
};

using NativeFn = void(*)(LuaLimits&, LuaGlobals&, std::span<const LuaVal>, NativeResultSink&);

struct LuaFn {
    const LuaProto* proto = nullptr;
    std::vector<LuaVal*> upvals;
    NativeFn native = nullptr;
    std::uint8_t native_kind = 0;    // 1 = ipairs_iter, 2 = pairs_next
    std::uint8_t fast_leaf_call1 = 0;// 1 iff !native && proto && num_boxes==0 && !is_vararg && num_params==1
};

#if (defined(__x86_64__) || defined(_M_X64)) && !defined(__AVX2__)
__attribute__((target("avx2")))
inline void ascii_lower_avx2(char* p, std::size_t n, std::size_t& i) noexcept {
    const __m256i v_sub = _mm256_set1_epi8(static_cast<char>(128 + 'A'));
    const __m256i v_lim = _mm256_set1_epi8(static_cast<char>(-128 + 26));
    const __m256i v_32 = _mm256_set1_epi8(0x20);
    for (; i + 32 <= n; i += 32) {
        const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + i));
        const __m256i mask = _mm256_cmpgt_epi8(v_lim, _mm256_sub_epi8(v, v_sub));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(p + i), _mm256_or_si256(v, _mm256_and_si256(mask, v_32)));
    }
    _mm256_zeroupper();
}

__attribute__((target("avx2")))
inline void ascii_upper_avx2(char* p, std::size_t n, std::size_t& i) noexcept {
    const __m256i v_sub = _mm256_set1_epi8(static_cast<char>(128 + 'a'));
    const __m256i v_lim = _mm256_set1_epi8(static_cast<char>(-128 + 26));
    const __m256i v_32 = _mm256_set1_epi8(0x20);
    for (; i + 32 <= n; i += 32) {
        const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + i));
        const __m256i mask = _mm256_cmpgt_epi8(v_lim, _mm256_sub_epi8(v, v_sub));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(p + i), _mm256_andnot_si256(_mm256_and_si256(mask, v_32), v));
    }
    _mm256_zeroupper();
}
#endif

inline void ascii_lower_inplace(char* p, std::size_t n) noexcept {
    std::size_t i = 0;
#if (defined(__x86_64__) || defined(_M_X64)) && !defined(__AVX2__)
    if (n >= 32 && fsus::detail::has_avx2()) ascii_lower_avx2(p, n, i);
#endif
#if defined(__aarch64__) || defined(__ARM_NEON)
    const uint8x16_t v_A = vdupq_n_u8(static_cast<std::uint8_t>('A'));
    const uint8x16_t v_Z = vdupq_n_u8(static_cast<std::uint8_t>('Z'));
    const uint8x16_t v_32 = vdupq_n_u8(0x20u);
    for (; i + 16 <= n; i += 16) {
        const uint8x16_t v = vld1q_u8(reinterpret_cast<const std::uint8_t*>(p + i));
        const uint8x16_t mask = vandq_u8(vcgeq_u8(v, v_A), vcleq_u8(v, v_Z));
        vst1q_u8(reinterpret_cast<std::uint8_t*>(p + i), vorrq_u8(v, vandq_u8(mask, v_32)));
    }
#elif (defined(__x86_64__) || defined(_M_X64)) && defined(__SSE2__)
    const __m128i v_sub = _mm_set1_epi8(static_cast<char>(128 + 'A'));
    const __m128i v_lim = _mm_set1_epi8(static_cast<char>(-128 + 26));
    const __m128i v_32 = _mm_set1_epi8(0x20);
    for (; i + 16 <= n; i += 16) {
        const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i));
        const __m128i mask = _mm_cmplt_epi8(_mm_sub_epi8(v, v_sub), v_lim);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(p + i), _mm_or_si128(v, _mm_and_si128(mask, v_32)));
    }
#endif
    for (; i < n; ++i) {
        if (p[i] >= 'A' && p[i] <= 'Z') p[i] = static_cast<char>(p[i] + 32);
    }
}

inline void ascii_upper_inplace(char* p, std::size_t n) noexcept {
    std::size_t i = 0;
#if (defined(__x86_64__) || defined(_M_X64)) && !defined(__AVX2__)
    if (n >= 32 && fsus::detail::has_avx2()) ascii_upper_avx2(p, n, i);
#endif
#if defined(__aarch64__) || defined(__ARM_NEON)
    const uint8x16_t v_a = vdupq_n_u8(static_cast<std::uint8_t>('a'));
    const uint8x16_t v_z = vdupq_n_u8(static_cast<std::uint8_t>('z'));
    const uint8x16_t v_32 = vdupq_n_u8(0x20u);
    for (; i + 16 <= n; i += 16) {
        const uint8x16_t v = vld1q_u8(reinterpret_cast<const std::uint8_t*>(p + i));
        const uint8x16_t mask = vandq_u8(vcgeq_u8(v, v_a), vcleq_u8(v, v_z));
        vst1q_u8(reinterpret_cast<std::uint8_t*>(p + i), vbicq_u8(v, vandq_u8(mask, v_32)));
    }
#elif (defined(__x86_64__) || defined(_M_X64)) && defined(__SSE2__)
    const __m128i v_sub = _mm_set1_epi8(static_cast<char>(128 + 'a'));
    const __m128i v_lim = _mm_set1_epi8(static_cast<char>(-128 + 26));
    const __m128i v_32 = _mm_set1_epi8(0x20);
    for (; i + 16 <= n; i += 16) {
        const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i));
        const __m128i mask = _mm_cmplt_epi8(_mm_sub_epi8(v, v_sub), v_lim);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(p + i), _mm_andnot_si128(_mm_and_si128(mask, v_32), v));
    }
#endif
    for (; i < n; ++i) {
        if (p[i] >= 'a' && p[i] <= 'z') p[i] = static_cast<char>(p[i] - 32);
    }
}

struct LuaArena {
    template <typename T, std::size_t SlabSize>
    struct SlabPool {
        struct Slab { std::array<T, SlabSize> items{}; };
        std::vector<std::unique_ptr<Slab>> slabs;
        std::size_t used = 0;

        T* alloc_raw() {
            const std::size_t s = used / SlabSize;
            const std::size_t o = used % SlabSize;
            if (s >= slabs.size()) [[unlikely]] {
                slabs.push_back(std::make_unique<Slab>());
            }
            ++used;
            return &slabs[s]->items[o];
        }

        void reset() noexcept {
            if (slabs.size() > 1) slabs.resize(1);
            used = 0;
        }
    };

    SlabPool<LuaTable, 64> tables;
    SlabPool<LuaFn, 64> fns;
    SlabPool<LuaVal, 128> boxes;
    SlabPool<std::string, 128> strings;
    std::size_t active_depth = 0;

    LuaTable* new_table(std::size_t reserve_arr = 0) {
        LuaTable* t = tables.alloc_raw();
        t->reset_for_reuse(reserve_arr);
        return t;
    }

    LuaFn* new_fn(const LuaProto* proto = nullptr, NativeFn native = nullptr, std::uint8_t native_kind = 0) {
        LuaFn* f = fns.alloc_raw();
        f->proto = proto;
        f->upvals.clear();
        f->native = native;
        f->native_kind = native_kind;
        f->fast_leaf_call1 = 0;
        return f;
    }

    LuaVal* new_box(LuaVal init = LuaVal{}) {
        LuaVal* b = boxes.alloc_raw();
        *b = init;
        return b;
    }

    const std::string* new_string(std::string_view sv) {
        std::string* s = strings.alloc_raw();
        s->assign(sv.data(), sv.size());
        return s;
    }

    const std::string* new_string(const char* cstr) {
        return new_string(std::string_view(cstr));
    }

    const std::string* new_string(std::string&& str) {
        std::string* s = strings.alloc_raw();
        *s = std::move(str);
        return s;
    }

    void reset() noexcept {
        if (!tables.slabs.empty()) {
            const std::size_t n = std::min<std::size_t>(tables.used, 64);
            for (std::size_t i = 0; i < n; ++i) {
                auto& t = tables.slabs[0]->items[i];
                if (t.array_part.capacity() > 1024) t.array_part.release();
                else t.array_part.clear();
                if (t.hash_entries.capacity() > 256) {
                    std::vector<std::pair<LuaVal, LuaVal>>().swap(t.hash_entries);
                    std::vector<std::uint32_t>().swap(t.hash_buckets);
                } else {
                    t.hash_entries.clear();
                    if (!t.hash_buckets.empty()) t.hash_buckets.clear();
                }
                t.hash_used_slots = 0;
                t.array_holes = 0;
                t.metatable = nullptr;
                t.fast_flags = 0;
                t.read_only = false;
            }
        }
        if (!fns.slabs.empty()) {
            const std::size_t n = std::min<std::size_t>(fns.used, 64);
            for (std::size_t i = 0; i < n; ++i) {
                auto& f = fns.slabs[0]->items[i];
                if (f.upvals.capacity() > 64) std::vector<LuaVal*>().swap(f.upvals);
                else f.upvals.clear();
            }
        }
        if (!strings.slabs.empty()) {
            const std::size_t n = std::min<std::size_t>(strings.used, 128);
            for (std::size_t i = 0; i < n; ++i) {
                auto& s = strings.slabs[0]->items[i];
                if (s.capacity() > 1024) std::string().swap(s);
            }
        }
        tables.reset();
        fns.reset();
        boxes.reset();
        strings.reset();
    }
};

// Unified thread-local runtime (single TLV lookup for Arena + CompiledChunkCache + VmStackPool!)
struct LuaThreadRuntime;
inline LuaThreadRuntime& tls_lua_runtime();

void LuaTable::rawset_sv(std::string_view key, LuaVal val, LuaArena& arena) {
    if (read_only) [[unlikely]] throw LuaError("Cannot modify read-only stdlib table");
    if (hash_buckets.empty()) {
        for (std::size_t i = 0; i < hash_entries.size(); ++i) {
            if (hash_entries[i].first.is_str() && hash_entries[i].first.as_str_unchecked() == key) {
                if (val.is_nil()) erase_hash_idx(i);
                else hash_entries[i].second = val;
                return;
            }
        }
        if (!val.is_nil()) {
            if (total_size() >= kMaxEntries) [[unlikely]] throw LuaError("Table size limit exceeded");
            hash_entries.emplace_back(LuaVal{arena.new_string(key)}, val);
            fast_flags |= kFlagHash;
            if (hash_entries.size() > kSmallHashLimit) promote_hash_index();
        }
        return;
    }
    if (const std::size_t slot = find_bucket_sv(key); slot < hash_buckets.size()) {
        const std::size_t idx = hash_buckets[slot];
        if (val.is_nil()) {
            erase_hash_idx(idx);
        } else {
            hash_entries[idx].second = val;
        }
        return;
    }
    if (!val.is_nil()) {
        if (total_size() >= kMaxEntries) [[unlikely]] throw LuaError("Table size limit exceeded");
        const std::size_t new_idx = hash_entries.size();
        hash_entries.emplace_back(LuaVal{arena.new_string(key)}, val);
        fast_flags |= kFlagHash;
        insert_bucket_entry(new_idx);
    }
}

const LuaTable& sandbox_stdlib();

// Per-invocation zero-alloc globals overlay backed by immutable shared stdlib singleton
struct LuaGlobals {
    mutable const LuaTable* stdlib = nullptr;
    LuaTable* overlay = nullptr;
    std::vector<std::string> shadowed_nil; // tracks rare stdlib keys explicitly assigned nil
    LuaArena& arena;

    [[nodiscard]] LuaVal get(std::string_view key) const {
        if (overlay) {
            LuaVal v = overlay->rawget_sv(key);
            if (!v.is_nil()) return v;
        }
        if (!shadowed_nil.empty()) [[unlikely]] {
            for (const auto& s : shadowed_nil) {
                if (s == key) return LuaVal{};
            }
        }
        if (!stdlib) [[unlikely]] stdlib = &sandbox_stdlib();
        return stdlib->rawget_sv(key);
    }

    void set(std::string_view key, LuaVal val) {
        if (val.is_nil()) {
            if (overlay) overlay->rawset_sv(key, LuaVal{}, arena);
            if (!stdlib) [[unlikely]] stdlib = &sandbox_stdlib();
            if (!stdlib->rawget_sv(key).is_nil()) {
                for (const auto& s : shadowed_nil) if (s == key) return;
                shadowed_nil.emplace_back(key);
            }
            return;
        }
        if (!shadowed_nil.empty()) [[unlikely]] {
            std::erase_if(shadowed_nil, [&](const std::string& s) { return s == key; });
        }
        if (!overlay) overlay = arena.new_table();
        overlay->rawset_sv(key, val, arena);
    }
};

// =============================================================================
// Bytecode Instruction Set & Compiled Function Prototype (LuaProto)
// =============================================================================
constexpr std::uint16_t kMulti = 0xFFFFu;

enum class Op : std::uint8_t {
    LoadNil,     // R[a..a+b-1] = nil
    LoadBool,    // R[a] = bool(b)
    LoadK,       // R[a] = K[b]
    Move,        // R[a] = R[b]

    GetGlobal,   // R[a] = globals.get(names[b])
    SetGlobal,   // globals.set(names[b], R[a])

    NewBox,      // boxes[a] = make_shared<LuaVal>(b == kMulti ? nil : R[b])
    LoadBox,     // R[a] = *boxes[b]
    StoreBox,    // *boxes[a] = R[b]
    GetUpval,    // R[a] = *upvals[b]
    SetUpval,    // *upvals[a] = R[b]

    NewTable,    // R[a] = new LuaTable (reserve b array)
    GetTable,    // R[a] = table_get(R[b], R[c])
    GetTableAdd, // R[a] = R[a] + table_get(R[b], R[c])
    GetField,    // R[a] = table_get_sv(R[b], names[c])
    SetTable,    // table_set(R[a], R[b], R[c])
    SetField,    // table_set_sv(R[a], names[b], R[c])
    SetList,     // append R[a+1..a+b] (or open_top if b==kMulti) into R[a] starting at 1-based index c

    Add, Sub, Mul, Div, IDiv, Mod, Pow,
    BAnd, BOr, BXor, Shl, Shr,
    Concat,

    AddK, SubK, MulK, ModK, // R[a] = R[b] op K[c] (fast numeric const ops)
    AddImm, SubImm, MulImm, // R[a] = R[b] op int16_t(c) (zero consts[] load!)

    Not, Neg, BNot, Len,

    Eq, Neq, Lt, Le, Gt, Ge,
    EqK,         // R[a] = lua_eq(R[b], K[c])

    Jmp,         // pc += sbx
    JmpFalse,    // if (!R[a].truthy()) pc += sbx
    JmpTrue,     // if (R[a].truthy()) pc += sbx
    JmpFalseKeep,// if (!R[a].truthy()) pc += sbx (for `and` short-circuit)
    JmpTrueKeep, // if (R[a].truthy()) pc += sbx (for `or` short-circuit)

    ForPrep,     // R[a]=cur, R[a+1]=stop, R[a+2]=step, R[a+3]=var; if done pc += sbx
    ForLoop,     // cur += step; if continuing { R[a+3]=cur; pc += sbx; }
    ForLoop1,    // cur += 1.0; if cur <= stop { R[a+3]=cur; pc += sbx; }
    ForLoop1Fast,// cur += 1; if cur <= stop { pc += sbx; } (loop var aliased directly to R[a]!)
    TForCall,    // R[a]=iter, R[a+1]=state, R[a+2]=ctrl; flags=nvars; calls iter -> R[a+3..]; if nil pc += sbx else ctrl=R[a+3]

    Closure,     // R[a] = make closure from sub_protos[b]
    Vararg,      // R[a..a+b-1] = varargs (or open_top if b==kMulti)
    MethodPrep,  // R[a+1] = R[b]; R[a] = method_get(R[b], names[c])
    Call,        // call R[a](R[a+1..a+b]) -> c results into R[a..a+c-1] (b/c may be kMulti)
    Call1,       // R[a] = R[b](R[c]) (direct 1-arg 1-result call with zero setup/teardown Move!)
    JmpNeqK,     // if (!lua_eq(R[a], K[b])) pc += int16_t(c)
    JmpNeqImm,   // if (!lua_eq(R[a], int16_t(b))) pc += int16_t(c)
    JmpEqImm,    // if (lua_eq(R[a], int16_t(b))) pc += int16_t(c)
    JmpModNeq0,  // if (lua_mod(R[a], K[b]) != 0.0) pc += int16_t(c)
    RetAddImm,   // return R[a] + int16_t(b)
    RetMulImm,   // return R[a] * int16_t(b)
    Return,      // return R[a..a+b-1] (b may be kMulti)
};

struct Instr {
    Op op = Op::LoadNil;
    std::uint8_t flags = 0;
    std::uint16_t a = 0;
    std::uint16_t b = 0;
    std::uint16_t c = 0;

    [[nodiscard]] inline std::int32_t sbx() const noexcept {
        return static_cast<std::int32_t>((static_cast<std::uint32_t>(c) << 16) | b);
    }
    inline void set_sbx(std::int32_t v) noexcept {
        const auto u = static_cast<std::uint32_t>(v);
        b = static_cast<std::uint16_t>(u & 0xFFFFu);
        c = static_cast<std::uint16_t>(u >> 16);
    }
};
static_assert(sizeof(Instr) == 8);

struct UpvalDesc {
    bool from_box = false; // true => enclosing frame's boxes[idx], false => enclosing closure's upvals[idx]
    std::uint16_t idx = 0;
};

struct FastModK {
    std::uint64_t c = 0; // Lemire fastmod multiplier ceil(2^64 / d)
    std::uint32_t d = 0; // Positive integer divisor in [2, 2^31 - 1], else 0
};

[[nodiscard]] inline FastModK make_fastmod_k(const LuaVal& v) noexcept {
    if (v.is_num()) {
        const double rd = v.as_num_unchecked();
        if (rd >= 2.0 && rd <= 2147483647.0) {
            const auto d = static_cast<std::uint32_t>(rd);
            if (static_cast<double>(d) == rd) {
                return FastModK{(~0ULL / d) + 1ULL, d};
            }
        }
    }
    return FastModK{};
}

#if defined(__clang__) && __has_attribute(preserve_none)
#define LUA_PRESERVE_NONE __attribute__((preserve_none))
#else
#define LUA_PRESERVE_NONE
#endif

struct LuaVmState;
struct ThreadedInstr;

using LuaOpHandler = void (LUA_PRESERVE_NONE *)(
    const ThreadedInstr* ip,
    LuaVal* regs,
    const LuaVal* consts,
    std::ptrdiff_t steps_rem,
    std::uint64_t ins_raw,
    LuaVmState* st);

struct ThreadedInstr {
    LuaOpHandler fn = nullptr;
    std::uint64_t raw = 0;
};
static_assert(sizeof(ThreadedInstr) == 16);

[[nodiscard]] const LuaOpHandler* lua_op_table() noexcept;

struct LuaProto {
    std::vector<Instr> code;
    std::vector<ThreadedInstr> threaded;
    std::vector<LuaVal> consts;
    std::vector<FastModK> const_fastmod;
    std::deque<std::string> const_strings; // pointer-stable backing storage for string constants in consts
    std::vector<std::string> names;
    std::vector<std::shared_ptr<const LuaProto>> sub_protos;
    std::vector<UpvalDesc> upval_descs;
    std::vector<std::pair<std::uint16_t, std::uint16_t>> param_boxes; // (param_reg, box_slot) for captured params
    std::uint16_t num_params = 0;
    std::uint16_t max_regs = 0;
    std::uint16_t num_boxes = 0;
    bool is_vararg = false;
};

// =============================================================================
// AST & Lexer & Parser (identical grammar to prior version)
// =============================================================================
struct Expr;
struct Stmt;
using ExprPtr = std::shared_ptr<Expr>;
using StmtPtr = std::shared_ptr<Stmt>;

struct Expr {
    enum class Kind : std::uint8_t {
        Lit, Ident, Vararg, Unary, Binary, Call, MethodCall, Index, TableLit, FnLit
    } kind = Kind::Lit;
    AstLit lit;
    std::string op_or_name;
    ExprPtr lhs, rhs;
    std::vector<ExprPtr> args;
    std::vector<std::pair<ExprPtr, ExprPtr>> table_fields; // key (null => array), val
    std::vector<std::string> fn_params;
    bool fn_vararg = false;
    std::vector<StmtPtr> fn_body;
};

struct Stmt {
    enum class Kind : std::uint8_t {
        LocalAssign, Assign, ExprCall, If, While, Repeat, ForNum, ForIn, Return, Break, DoBlock
    } kind = Kind::DoBlock;
    std::vector<std::string> names;
    std::vector<ExprPtr> targets;
    std::vector<ExprPtr> values;
    ExprPtr cond, start_e, stop_e, step_e;
    std::vector<StmtPtr> body;
    std::vector<std::pair<ExprPtr, std::vector<StmtPtr>>> elseifs;
    std::vector<StmtPtr> else_body;
};

enum class TokKind : std::uint8_t {
    Eof, Num, Str, Ident, Punct,
    And, Break, Do, Else, Elseif, End, False, For, Function, If, In, Local, Nil, Not, Or, Repeat, Return, Then, True, Until, While
};

struct Tok {
    TokKind kind = TokKind::Eof;
    std::string text;
};

[[nodiscard]] std::vector<Tok> lex_lua(std::string_view src) {
    std::vector<Tok> out;
    out.reserve(src.size() / 4 + 8);
    std::size_t i = 0, n = src.size();
    while (i < n) {
        char c = src[i];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') { ++i; continue; }
        if (c == '-' && i + 1 < n && src[i + 1] == '-') {
            i += 2;
            if (i + 1 < n && src[i] == '[' && src[i + 1] == '[') {
                i += 2;
                auto close = src.find("]]", i);
                i = (close == std::string_view::npos) ? n : close + 2;
            } else {
                while (i < n && src[i] != '\n') ++i;
            }
            continue;
        }
        if (c == '[' && i + 1 < n && src[i + 1] == '[') {
            i += 2;
            if (i < n && src[i] == '\n') ++i;
            auto close = src.find("]]", i);
            if (close == std::string_view::npos) throw LuaError("Unterminated long string");
            out.push_back({TokKind::Str, std::string(src.substr(i, close - i))});
            i = close + 2;
            continue;
        }
        if (c == '"' || c == '\'') {
            char q = c; ++i;
            std::string s;
            while (i < n && src[i] != q) {
                if (src[i] == '\\' && i + 1 < n) {
                    ++i;
                    char e = src[i++];
                    if (e == 'n') s.push_back('\n');
                    else if (e == 'r') s.push_back('\r');
                    else if (e == 't') s.push_back('\t');
                    else if (e == '\\') s.push_back('\\');
                    else if (e == '"') s.push_back('"');
                    else if (e == '\'') s.push_back('\'');
                    else s.push_back(e);
                } else {
                    s.push_back(src[i++]);
                }
            }
            if (i >= n) throw LuaError("Unterminated string");
            ++i;
            out.push_back({TokKind::Str, std::move(s)});
            continue;
        }
        if ((c >= '0' && c <= '9') || (c == '.' && i + 1 < n && src[i + 1] >= '0' && src[i + 1] <= '9')) {
            std::size_t st = i;
            if (c == '0' && i + 1 < n && (src[i + 1] == 'x' || src[i + 1] == 'X')) {
                i += 2;
                while (i < n && std::isxdigit(static_cast<unsigned char>(src[i]))) ++i;
            } else {
                while (i < n && ((src[i] >= '0' && src[i] <= '9') || src[i] == '.')) ++i;
                if (i < n && (src[i] == 'e' || src[i] == 'E')) {
                    ++i;
                    if (i < n && (src[i] == '+' || src[i] == '-')) ++i;
                    while (i < n && src[i] >= '0' && src[i] <= '9') ++i;
                }
            }
            out.push_back({TokKind::Num, std::string(src.substr(st, i - st))});
            continue;
        }
        if (std::isalpha(static_cast<unsigned char>(c)) || c == '_') {
            std::size_t st = i;
            while (i < n && (std::isalnum(static_cast<unsigned char>(src[i])) || src[i] == '_')) ++i;
            std::string id(src.substr(st, i - st));
            TokKind k = TokKind::Ident;
            if (id == "and") k = TokKind::And;
            else if (id == "break") k = TokKind::Break;
            else if (id == "do") k = TokKind::Do;
            else if (id == "else") k = TokKind::Else;
            else if (id == "elseif") k = TokKind::Elseif;
            else if (id == "end") k = TokKind::End;
            else if (id == "false") k = TokKind::False;
            else if (id == "for") k = TokKind::For;
            else if (id == "function") k = TokKind::Function;
            else if (id == "if") k = TokKind::If;
            else if (id == "in") k = TokKind::In;
            else if (id == "local") k = TokKind::Local;
            else if (id == "nil") k = TokKind::Nil;
            else if (id == "not") k = TokKind::Not;
            else if (id == "or") k = TokKind::Or;
            else if (id == "repeat") k = TokKind::Repeat;
            else if (id == "return") k = TokKind::Return;
            else if (id == "then") k = TokKind::Then;
            else if (id == "true") k = TokKind::True;
            else if (id == "until") k = TokKind::Until;
            else if (id == "while") k = TokKind::While;
            out.push_back({k, std::move(id)});
            continue;
        }
        if (i + 2 < n && src.substr(i, 3) == "...") { out.push_back({TokKind::Punct, "..."}); i += 3; continue; }
        if (i + 1 < n) {
            std::string_view two = src.substr(i, 2);
            if (two == "==" || two == "~=" || two == "<=" || two == ">=" || two == ".." || two == "//" || two == "<<" || two == ">>") {
                out.push_back({TokKind::Punct, std::string(two)});
                i += 2;
                continue;
            }
        }
        out.push_back({TokKind::Punct, std::string(1, src[i++])});
    }
    out.push_back({TokKind::Eof, ""});
    return out;
}

class LuaParser {
public:
    explicit LuaParser(std::vector<Tok> toks) : t_(std::move(toks)) {}

    std::vector<StmtPtr> parse_chunk() {
        auto stmts = parse_block({TokKind::Eof});
        if (peek().kind != TokKind::Eof) throw LuaError("Unexpected token: " + peek().text);
        return stmts;
    }

private:
    std::vector<Tok> t_;
    std::size_t p_ = 0;

    const Tok& peek(std::size_t off = 0) const { return (p_ + off < t_.size()) ? t_[p_ + off] : t_.back(); }
    const Tok& next() { return t_[p_ < t_.size() - 1 ? p_++ : p_]; }
    bool eat(TokKind k) { if (peek().kind == k) { ++p_; return true; } return false; }
    bool eat_p(std::string_view s) { if (peek().kind == TokKind::Punct && peek().text == s) { ++p_; return true; } return false; }
    void req(TokKind k, std::string_view msg) { if (!eat(k)) throw LuaError(msg); }
    void req_p(std::string_view s) { if (!eat_p(s)) throw LuaError(std::format("Expected '{}'", s)); }

    std::vector<StmtPtr> parse_block(std::initializer_list<TokKind> stops) {
        std::vector<StmtPtr> stmts;
        while (true) {
            while (eat_p(";")) {}
            bool stop = false;
            for (auto sk : stops) if (peek().kind == sk) { stop = true; break; }
            if (stop || peek().kind == TokKind::Eof) break;
            stmts.push_back(parse_stmt());
        }
        return stmts;
    }

    ExprPtr parse_fn_body(bool inject_self = false) {
        auto fn = std::make_shared<Expr>();
        fn->kind = Expr::Kind::FnLit;
        if (inject_self) fn->fn_params.push_back("self");
        req_p("(");
        if (!eat_p(")")) {
            while (true) {
                if (eat_p("...")) { fn->fn_vararg = true; req_p(")"); break; }
                if (peek().kind != TokKind::Ident) throw LuaError("Expected parameter name");
                fn->fn_params.push_back(next().text);
                if (eat_p(")")) break;
                req_p(",");
            }
        }
        fn->fn_body = parse_block({TokKind::End});
        req(TokKind::End, "Expected 'end' to close function");
        return fn;
    }

    StmtPtr parse_stmt() {
        if (eat(TokKind::Local)) {
            if (eat(TokKind::Function)) {
                if (peek().kind != TokKind::Ident) throw LuaError("Expected local function name");
                std::string fname = next().text;
                auto s = std::make_shared<Stmt>();
                s->kind = Stmt::Kind::LocalAssign;
                s->names.push_back(fname);
                s->values.push_back(parse_fn_body(false));
                return s;
            }
            auto s = std::make_shared<Stmt>();
            s->kind = Stmt::Kind::LocalAssign;
            while (true) {
                if (peek().kind != TokKind::Ident) throw LuaError("Expected variable name");
                s->names.push_back(next().text);
                if (!eat_p(",")) break;
            }
            if (eat_p("=")) {
                while (true) {
                    s->values.push_back(parse_expr());
                    if (!eat_p(",")) break;
                }
            }
            return s;
        }
        if (eat(TokKind::Function)) {
            if (peek().kind != TokKind::Ident) throw LuaError("Expected function name");
            auto target = std::make_shared<Expr>();
            target->kind = Expr::Kind::Ident;
            target->op_or_name = next().text;
            bool is_method = false;
            while (eat_p(".")) {
                auto idx = std::make_shared<Expr>();
                idx->kind = Expr::Kind::Index;
                idx->lhs = target;
                auto k = std::make_shared<Expr>(); k->kind = Expr::Kind::Lit; k->lit = AstLit{next().text};
                idx->rhs = k;
                target = idx;
            }
            if (eat_p(":")) {
                is_method = true;
                auto idx = std::make_shared<Expr>();
                idx->kind = Expr::Kind::Index;
                idx->lhs = target;
                auto k = std::make_shared<Expr>(); k->kind = Expr::Kind::Lit; k->lit = AstLit{next().text};
                idx->rhs = k;
                target = idx;
            }
            auto s = std::make_shared<Stmt>();
            s->kind = Stmt::Kind::Assign;
            s->targets.push_back(target);
            s->values.push_back(parse_fn_body(is_method));
            return s;
        }
        if (eat(TokKind::If)) {
            auto s = std::make_shared<Stmt>();
            s->kind = Stmt::Kind::If;
            s->cond = parse_expr();
            req(TokKind::Then, "Expected 'then'");
            s->body = parse_block({TokKind::Elseif, TokKind::Else, TokKind::End});
            while (eat(TokKind::Elseif)) {
                auto ec = parse_expr();
                req(TokKind::Then, "Expected 'then'");
                auto eb = parse_block({TokKind::Elseif, TokKind::Else, TokKind::End});
                s->elseifs.emplace_back(std::move(ec), std::move(eb));
            }
            if (eat(TokKind::Else)) s->else_body = parse_block({TokKind::End});
            req(TokKind::End, "Expected 'end'");
            return s;
        }
        if (eat(TokKind::While)) {
            auto s = std::make_shared<Stmt>();
            s->kind = Stmt::Kind::While;
            s->cond = parse_expr();
            req(TokKind::Do, "Expected 'do'");
            s->body = parse_block({TokKind::End});
            req(TokKind::End, "Expected 'end'");
            return s;
        }
        if (eat(TokKind::Repeat)) {
            auto s = std::make_shared<Stmt>();
            s->kind = Stmt::Kind::Repeat;
            s->body = parse_block({TokKind::Until});
            req(TokKind::Until, "Expected 'until'");
            s->cond = parse_expr();
            return s;
        }
        if (eat(TokKind::Do)) {
            auto s = std::make_shared<Stmt>();
            s->kind = Stmt::Kind::DoBlock;
            s->body = parse_block({TokKind::End});
            req(TokKind::End, "Expected 'end'");
            return s;
        }
        if (eat(TokKind::For)) {
            if (peek().kind != TokKind::Ident) throw LuaError("Expected loop variable");
            std::string first_var = next().text;
            if (eat_p("=")) {
                auto s = std::make_shared<Stmt>();
                s->kind = Stmt::Kind::ForNum;
                s->names.push_back(first_var);
                s->start_e = parse_expr();
                req_p(",");
                s->stop_e = parse_expr();
                if (eat_p(",")) s->step_e = parse_expr();
                req(TokKind::Do, "Expected 'do'");
                s->body = parse_block({TokKind::End});
                req(TokKind::End, "Expected 'end'");
                return s;
            }
            auto s = std::make_shared<Stmt>();
            s->kind = Stmt::Kind::ForIn;
            s->names.push_back(first_var);
            while (eat_p(",")) s->names.push_back(next().text);
            req(TokKind::In, "Expected 'in'");
            while (true) {
                s->values.push_back(parse_expr());
                if (!eat_p(",")) break;
            }
            req(TokKind::Do, "Expected 'do'");
            s->body = parse_block({TokKind::End});
            req(TokKind::End, "Expected 'end'");
            return s;
        }
        if (eat(TokKind::Return)) {
            auto s = std::make_shared<Stmt>();
            s->kind = Stmt::Kind::Return;
            auto k = peek().kind;
            if (k != TokKind::End && k != TokKind::Else && k != TokKind::Elseif && k != TokKind::Until && k != TokKind::Eof && !(k == TokKind::Punct && peek().text == ";")) {
                while (true) {
                    s->values.push_back(parse_expr());
                    if (!eat_p(",")) break;
                }
            }
            eat_p(";");
            return s;
        }
        if (eat(TokKind::Break)) {
            auto s = std::make_shared<Stmt>();
            s->kind = Stmt::Kind::Break;
            return s;
        }

        auto first = parse_suffixed();
        if (eat_p(",") || (peek().kind == TokKind::Punct && peek().text == "=")) {
            auto s = std::make_shared<Stmt>();
            s->kind = Stmt::Kind::Assign;
            s->targets.push_back(first);
            while (peek().kind != TokKind::Punct || peek().text != "=") {
                s->targets.push_back(parse_suffixed());
                if (!eat_p(",")) break;
            }
            req_p("=");
            while (true) {
                s->values.push_back(parse_expr());
                if (!eat_p(",")) break;
            }
            return s;
        }
        auto s = std::make_shared<Stmt>();
        s->kind = Stmt::Kind::ExprCall;
        s->cond = first;
        return s;
    }

    ExprPtr parse_expr(int min_prec = 1) {
        auto left = parse_unary();
        while (true) {
            int prec = 0;
            bool right_assoc = false;
            std::string op;
            const auto& tk = peek();
            if (tk.kind == TokKind::Or) { prec = 1; op = "or"; }
            else if (tk.kind == TokKind::And) { prec = 2; op = "and"; }
            else if (tk.kind == TokKind::Punct) {
                if (tk.text == "==" || tk.text == "~=" || tk.text == "<" || tk.text == "<=" || tk.text == ">" || tk.text == ">=") { prec = 3; op = tk.text; }
                else if (tk.text == "|") { prec = 4; op = tk.text; }
                else if (tk.text == "~") { prec = 5; op = tk.text; }
                else if (tk.text == "&") { prec = 6; op = tk.text; }
                else if (tk.text == "<<" || tk.text == ">>") { prec = 7; op = tk.text; }
                else if (tk.text == "..") { prec = 8; right_assoc = true; op = tk.text; }
                else if (tk.text == "+" || tk.text == "-") { prec = 9; op = tk.text; }
                else if (tk.text == "*" || tk.text == "/" || tk.text == "//" || tk.text == "%") { prec = 10; op = tk.text; }
                else if (tk.text == "^") { prec = 12; right_assoc = true; op = tk.text; }
            }
            if (prec < min_prec) break;
            ++p_;
            auto right = parse_expr(right_assoc ? prec : prec + 1);
            auto bin = std::make_shared<Expr>();
            bin->kind = Expr::Kind::Binary;
            bin->op_or_name = std::move(op);
            bin->lhs = std::move(left);
            bin->rhs = std::move(right);
            left = std::move(bin);
        }
        return left;
    }

    ExprPtr parse_unary() {
        if (eat(TokKind::Not) || eat_p("-") || eat_p("#") || eat_p("~")) {
            std::string op = t_[p_ - 1].text;
            auto u = std::make_shared<Expr>();
            u->kind = Expr::Kind::Unary;
            u->op_or_name = std::move(op);
            u->lhs = parse_expr(11);
            return u;
        }
        return parse_suffixed();
    }

    ExprPtr parse_suffixed() {
        auto e = parse_primary();
        while (true) {
            if (eat_p(".")) {
                auto idx = std::make_shared<Expr>();
                idx->kind = Expr::Kind::Index;
                idx->lhs = std::move(e);
                auto k = std::make_shared<Expr>(); k->kind = Expr::Kind::Lit; k->lit = AstLit{next().text};
                idx->rhs = std::move(k);
                e = std::move(idx);
            } else if (eat_p("[")) {
                auto idx = std::make_shared<Expr>();
                idx->kind = Expr::Kind::Index;
                idx->lhs = std::move(e);
                idx->rhs = parse_expr();
                req_p("]");
                e = std::move(idx);
            } else if (eat_p(":")) {
                std::string mname = next().text;
                auto call = std::make_shared<Expr>();
                call->kind = Expr::Kind::MethodCall;
                call->lhs = std::move(e);
                call->op_or_name = std::move(mname);
                call->args = parse_call_args();
                e = std::move(call);
            } else if ((peek().kind == TokKind::Punct && (peek().text == "(" || peek().text == "{")) || peek().kind == TokKind::Str) {
                auto call = std::make_shared<Expr>();
                call->kind = Expr::Kind::Call;
                call->lhs = std::move(e);
                call->args = parse_call_args();
                e = std::move(call);
            } else {
                break;
            }
        }
        return e;
    }

    std::vector<ExprPtr> parse_call_args() {
        std::vector<ExprPtr> args;
        if (eat_p("(")) {
            if (!eat_p(")")) {
                while (true) {
                    args.push_back(parse_expr());
                    if (eat_p(")")) break;
                    req_p(",");
                }
            }
        } else if (peek().kind == TokKind::Str) {
            auto s = std::make_shared<Expr>(); s->kind = Expr::Kind::Lit; s->lit = AstLit{next().text};
            args.push_back(std::move(s));
        } else if (peek().kind == TokKind::Punct && peek().text == "{") {
            args.push_back(parse_table_lit());
        } else {
            throw LuaError("Expected call arguments");
        }
        return args;
    }

    ExprPtr parse_table_lit() {
        req_p("{");
        auto tbl = std::make_shared<Expr>();
        tbl->kind = Expr::Kind::TableLit;
        while (!eat_p("}")) {
            if (eat_p("[")) {
                auto k = parse_expr();
                req_p("]");
                req_p("=");
                auto v = parse_expr();
                tbl->table_fields.emplace_back(std::move(k), std::move(v));
            } else if (peek().kind == TokKind::Ident && peek(1).kind == TokKind::Punct && peek(1).text == "=") {
                auto k = std::make_shared<Expr>(); k->kind = Expr::Kind::Lit; k->lit = AstLit{next().text};
                req_p("=");
                auto v = parse_expr();
                tbl->table_fields.emplace_back(std::move(k), std::move(v));
            } else {
                tbl->table_fields.emplace_back(nullptr, parse_expr());
            }
            if (!eat_p(",") && !eat_p(";")) {
                req_p("}");
                break;
            }
        }
        return tbl;
    }

    ExprPtr parse_primary() {
        const auto& tk = peek();
        if (eat(TokKind::Nil)) { auto e = std::make_shared<Expr>(); e->kind = Expr::Kind::Lit; return e; }
        if (eat(TokKind::True)) { auto e = std::make_shared<Expr>(); e->kind = Expr::Kind::Lit; e->lit = AstLit{true}; return e; }
        if (eat(TokKind::False)) { auto e = std::make_shared<Expr>(); e->kind = Expr::Kind::Lit; e->lit = AstLit{false}; return e; }
        if (tk.kind == TokKind::Num) {
            std::string s = next().text;
            double d = std::strtod(s.c_str(), nullptr);
            auto e = std::make_shared<Expr>(); e->kind = Expr::Kind::Lit; e->lit = AstLit{d}; return e;
        }
        if (tk.kind == TokKind::Str) {
            auto e = std::make_shared<Expr>(); e->kind = Expr::Kind::Lit; e->lit = AstLit{next().text}; return e;
        }
        if (eat_p("...")) { auto e = std::make_shared<Expr>(); e->kind = Expr::Kind::Vararg; return e; }
        if (eat(TokKind::Function)) return parse_fn_body(false);
        if (tk.kind == TokKind::Punct && tk.text == "{") return parse_table_lit();
        if (eat_p("(")) {
            auto inner = parse_expr();
            req_p(")");
            return inner;
        }
        if (tk.kind == TokKind::Ident) {
            auto e = std::make_shared<Expr>(); e->kind = Expr::Kind::Ident; e->op_or_name = next().text; return e;
        }
        throw LuaError("Unexpected token in Lua expression: " + tk.text);
    }
};

// =============================================================================
// Bytecode Compiler (AST -> Register-Frame LuaProto with Lexical Upvalue Boxes)
// =============================================================================
[[nodiscard]] bool is_multi_expr(const Expr& e) noexcept {
    return e.kind == Expr::Kind::Call || e.kind == Expr::Kind::MethodCall || e.kind == Expr::Kind::Vararg;
}

struct FlatNameSet {
    std::vector<std::string_view> items;
    void insert(std::string_view s) {
        for (std::string_view x : items) {
            if (x == s) return;
        }
        items.push_back(s);
    }
    [[nodiscard]] bool contains(std::string_view s) const noexcept {
        for (std::string_view x : items) {
            if (x == s) return true;
        }
        return false;
    }
};

void collect_nested_fn_idents_expr(const Expr& e, bool inside_fn, FlatNameSet& out);
void collect_nested_fn_idents_stmts(std::span<const StmtPtr> stmts, bool inside_fn, FlatNameSet& out);

void collect_nested_fn_idents_expr(const Expr& e, bool inside_fn, FlatNameSet& out) {
    switch (e.kind) {
        case Expr::Kind::Ident:
            if (inside_fn) out.insert(e.op_or_name);
            break;
        case Expr::Kind::FnLit:
            collect_nested_fn_idents_stmts(e.fn_body, true, out);
            break;
        case Expr::Kind::Unary:
            if (e.lhs) collect_nested_fn_idents_expr(*e.lhs, inside_fn, out);
            break;
        case Expr::Kind::Binary:
        case Expr::Kind::Index:
            if (e.lhs) collect_nested_fn_idents_expr(*e.lhs, inside_fn, out);
            if (e.rhs) collect_nested_fn_idents_expr(*e.rhs, inside_fn, out);
            break;
        case Expr::Kind::Call:
        case Expr::Kind::MethodCall:
            if (e.lhs) collect_nested_fn_idents_expr(*e.lhs, inside_fn, out);
            for (const auto& a : e.args) collect_nested_fn_idents_expr(*a, inside_fn, out);
            break;
        case Expr::Kind::TableLit:
            for (const auto& [k, v] : e.table_fields) {
                if (k) collect_nested_fn_idents_expr(*k, inside_fn, out);
                if (v) collect_nested_fn_idents_expr(*v, inside_fn, out);
            }
            break;
        default: break;
    }
}

void collect_nested_fn_idents_stmts(std::span<const StmtPtr> stmts, bool inside_fn, FlatNameSet& out) {
    for (const auto& s : stmts) {
        for (const auto& t : s->targets) collect_nested_fn_idents_expr(*t, inside_fn, out);
        for (const auto& v : s->values) collect_nested_fn_idents_expr(*v, inside_fn, out);
        if (s->cond) collect_nested_fn_idents_expr(*s->cond, inside_fn, out);
        if (s->start_e) collect_nested_fn_idents_expr(*s->start_e, inside_fn, out);
        if (s->stop_e) collect_nested_fn_idents_expr(*s->stop_e, inside_fn, out);
        if (s->step_e) collect_nested_fn_idents_expr(*s->step_e, inside_fn, out);
        collect_nested_fn_idents_stmts(s->body, inside_fn, out);
        for (const auto& [ec, eb] : s->elseifs) {
            if (ec) collect_nested_fn_idents_expr(*ec, inside_fn, out);
            collect_nested_fn_idents_stmts(eb, inside_fn, out);
        }
        collect_nested_fn_idents_stmts(s->else_body, inside_fn, out);
    }
}

[[nodiscard]] inline bool try_exact_i16(const AstLit& lit, std::int16_t& out) noexcept {
    if (!lit.is_num()) return false;
    const double d = lit.num;
    if (d >= -32768.0 && d <= 32767.0 && std::trunc(d) == d && !(d == 0.0 && std::signbit(d))) {
        out = static_cast<std::int16_t>(d);
        return true;
    }
    return false;
}

void collect_assigned_names_stmts(std::span<const StmtPtr> stmts, FlatNameSet& out) {
    for (const auto& s : stmts) {
        if (s->kind == Stmt::Kind::Assign) {
            for (const auto& t : s->targets) {
                if (t->kind == Expr::Kind::Ident) out.insert(t->op_or_name);
            }
        }
        collect_assigned_names_stmts(s->body, out);
        for (const auto& [ec, eb] : s->elseifs) {
            (void)ec;
            collect_assigned_names_stmts(eb, out);
        }
        collect_assigned_names_stmts(s->else_body, out);
    }
}

[[nodiscard]] bool stmts_assign_var(std::span<const StmtPtr> stmts, std::string_view name) noexcept {
    for (const auto& s : stmts) {
        if (s->kind == Stmt::Kind::Assign) {
            for (const auto& t : s->targets) {
                if (t->kind == Expr::Kind::Ident && t->op_or_name == name) return true;
            }
        }
        if (stmts_assign_var(s->body, name)) return true;
        for (const auto& [ec, eb] : s->elseifs) {
            (void)ec;
            if (stmts_assign_var(eb, name)) return true;
        }
        if (stmts_assign_var(s->else_body, name)) return true;
    }
    return false;
}

[[nodiscard]] bool is_inlineable_leaf_expr(
    const Expr& e, std::span<const std::string_view> allowed, std::string_view fn_name) noexcept {
    switch (e.kind) {
        case Expr::Kind::Lit:
            return true;
        case Expr::Kind::Ident: {
            if (e.op_or_name == fn_name) return false;
            for (auto a : allowed) if (a == e.op_or_name) return true;
            return false;
        }
        case Expr::Kind::Unary:
            return e.lhs && is_inlineable_leaf_expr(*e.lhs, allowed, fn_name);
        case Expr::Kind::Binary:
        case Expr::Kind::Index:
            return e.lhs && e.rhs &&
                   is_inlineable_leaf_expr(*e.lhs, allowed, fn_name) &&
                   is_inlineable_leaf_expr(*e.rhs, allowed, fn_name);
        default:
            return false; // Reject Call, MethodCall, FnLit, TableLit, Vararg
    }
}

[[nodiscard]] bool is_inlineable_leaf_stmts(
    std::span<const StmtPtr> stmts, std::vector<std::string_view>& allowed,
    std::string_view fn_name, std::string_view param_name, bool& param_assigned, std::size_t& stmt_budget) noexcept {
    for (const auto& sp : stmts) {
        if (++stmt_budget > 8) return false;
        const Stmt& s = *sp;
        switch (s.kind) {
            case Stmt::Kind::LocalAssign:
                if (s.names.size() != 1 || s.values.size() > 1) return false;
                if (s.values.size() == 1 && !is_inlineable_leaf_expr(*s.values[0], allowed, fn_name)) return false;
                allowed.push_back(s.names[0]);
                break;
            case Stmt::Kind::Assign:
                if (s.targets.size() != 1 || s.values.size() != 1) return false;
                if (s.targets[0]->kind != Expr::Kind::Ident) return false;
                if (!is_inlineable_leaf_expr(*s.targets[0], allowed, fn_name)) return false;
                if (!is_inlineable_leaf_expr(*s.values[0], allowed, fn_name)) return false;
                if (s.targets[0]->op_or_name == param_name) param_assigned = true;
                break;
            case Stmt::Kind::DoBlock: {
                const std::size_t mark = allowed.size();
                if (!is_inlineable_leaf_stmts(s.body, allowed, fn_name, param_name, param_assigned, stmt_budget)) return false;
                allowed.resize(mark);
                break;
            }
            case Stmt::Kind::If: {
                if (!s.cond || !is_inlineable_leaf_expr(*s.cond, allowed, fn_name)) return false;
                const std::size_t m0 = allowed.size();
                if (!is_inlineable_leaf_stmts(s.body, allowed, fn_name, param_name, param_assigned, stmt_budget)) return false;
                allowed.resize(m0);
                for (const auto& [ec, eb] : s.elseifs) {
                    if (!ec || !is_inlineable_leaf_expr(*ec, allowed, fn_name)) return false;
                    const std::size_t me = allowed.size();
                    if (!is_inlineable_leaf_stmts(eb, allowed, fn_name, param_name, param_assigned, stmt_budget)) return false;
                    allowed.resize(me);
                }
                if (!s.else_body.empty()) {
                    const std::size_t me = allowed.size();
                    if (!is_inlineable_leaf_stmts(s.else_body, allowed, fn_name, param_name, param_assigned, stmt_budget)) return false;
                    allowed.resize(me);
                }
                break;
            }
            case Stmt::Kind::Return:
                if (s.values.size() > 1) return false;
                if (s.values.size() == 1 && !is_inlineable_leaf_expr(*s.values[0], allowed, fn_name)) return false;
                break;
            default:
                return false;
        }
    }
    return true;
}

[[nodiscard]] bool check_inlineable_leaf_fn(
    const Expr& fn_expr, std::string_view fn_name, bool& param_assigned_out) noexcept {
    if (fn_expr.fn_vararg || fn_expr.fn_params.size() != 1 || fn_expr.fn_body.empty() || fn_expr.fn_body.size() > 8) {
        return false;
    }
    param_assigned_out = false;
    std::vector<std::string_view> allowed;
    allowed.reserve(8);
    allowed.push_back(fn_expr.fn_params[0]);
    std::size_t budget = 0;
    return is_inlineable_leaf_stmts(fn_expr.fn_body, allowed, fn_name, fn_expr.fn_params[0], param_assigned_out, budget);
}

// Checks whether `name` only ever appears as the callee of direct 1-arg non-multi calls
// in `stmts` (never escapes as a value, never reassigned, never referenced in nested closures).
bool is_lua_expr_only_direct_1arg(const Expr& e, std::string_view name) noexcept;
bool is_lua_stmts_only_direct_1arg(std::span<const StmtPtr> stmts, std::string_view name) noexcept;

bool is_lua_expr_only_direct_1arg(const Expr& e, std::string_view name) noexcept {
    switch (e.kind) {
        case Expr::Kind::Lit:
        case Expr::Kind::Vararg:
            return true;
        case Expr::Kind::Ident:
            return e.op_or_name != name;
        case Expr::Kind::Unary:
            return is_lua_expr_only_direct_1arg(*e.lhs, name);
        case Expr::Kind::Binary:
            return is_lua_expr_only_direct_1arg(*e.lhs, name) && is_lua_expr_only_direct_1arg(*e.rhs, name);
        case Expr::Kind::Index:
            return is_lua_expr_only_direct_1arg(*e.lhs, name) && is_lua_expr_only_direct_1arg(*e.rhs, name);
        case Expr::Kind::TableLit:
            for (const auto& [k, v] : e.table_fields) {
                if (k && !is_lua_expr_only_direct_1arg(*k, name)) return false;
                if (!is_lua_expr_only_direct_1arg(*v, name)) return false;
            }
            return true;
        case Expr::Kind::MethodCall:
            if (!is_lua_expr_only_direct_1arg(*e.lhs, name)) return false;
            for (const auto& a : e.args) {
                if (!is_lua_expr_only_direct_1arg(*a, name)) return false;
            }
            return true;
        case Expr::Kind::Call: {
            const bool is_direct = (e.lhs->kind == Expr::Kind::Ident && e.lhs->op_or_name == name);
            if (is_direct) {
                if (e.args.size() != 1) return false;
                const Expr::Kind ak = e.args[0]->kind;
                if (ak == Expr::Kind::Vararg || ak == Expr::Kind::Call || ak == Expr::Kind::MethodCall) return false;
            } else {
                if (!is_lua_expr_only_direct_1arg(*e.lhs, name)) return false;
            }
            for (const auto& a : e.args) {
                if (!is_lua_expr_only_direct_1arg(*a, name)) return false;
            }
            return true;
        }
        case Expr::Kind::FnLit:
            // Conservatively bail if any nested closure could capture or reference `name`.
            return false;
    }
    return false;
}

bool is_lua_stmts_only_direct_1arg(std::span<const StmtPtr> stmts, std::string_view name) noexcept {
    for (const auto& sp : stmts) {
        const Stmt& s = *sp;
        switch (s.kind) {
            case Stmt::Kind::LocalAssign: {
                for (const auto& v : s.values) {
                    if (!is_lua_expr_only_direct_1arg(*v, name)) return false;
                }
                for (const auto& ln : s.names) {
                    if (ln == name) return true; // shadowed for rest of block
                }
                break;
            }
            case Stmt::Kind::Assign:
                for (const auto& t : s.targets) {
                    if (!is_lua_expr_only_direct_1arg(*t, name)) return false;
                }
                for (const auto& v : s.values) {
                    if (!is_lua_expr_only_direct_1arg(*v, name)) return false;
                }
                break;
            case Stmt::Kind::ExprCall:
                // ExprCall discards result (nres == 0), so compile_call will NOT inline it!
                if (s.cond->kind == Expr::Kind::Call && s.cond->lhs->kind == Expr::Kind::Ident &&
                    s.cond->lhs->op_or_name == name) {
                    return false;
                }
                if (!is_lua_expr_only_direct_1arg(*s.cond, name)) return false;
                break;
            case Stmt::Kind::DoBlock:
                if (!is_lua_stmts_only_direct_1arg(s.body, name)) return false;
                break;
            case Stmt::Kind::If:
                if (!is_lua_expr_only_direct_1arg(*s.cond, name)) return false;
                if (!is_lua_stmts_only_direct_1arg(s.body, name)) return false;
                for (const auto& [ec, eb] : s.elseifs) {
                    if (!is_lua_expr_only_direct_1arg(*ec, name)) return false;
                    if (!is_lua_stmts_only_direct_1arg(eb, name)) return false;
                }
                if (!is_lua_stmts_only_direct_1arg(s.else_body, name)) return false;
                break;
            case Stmt::Kind::While:
            case Stmt::Kind::Repeat:
                if (!is_lua_expr_only_direct_1arg(*s.cond, name)) return false;
                if (!is_lua_stmts_only_direct_1arg(s.body, name)) return false;
                break;
            case Stmt::Kind::ForNum:
                if (!is_lua_expr_only_direct_1arg(*s.start_e, name)) return false;
                if (!is_lua_expr_only_direct_1arg(*s.stop_e, name)) return false;
                if (s.step_e && !is_lua_expr_only_direct_1arg(*s.step_e, name)) return false;
                if (s.names[0] != name && !is_lua_stmts_only_direct_1arg(s.body, name)) return false;
                break;
            case Stmt::Kind::ForIn: {
                for (const auto& v : s.values) {
                    if (!is_lua_expr_only_direct_1arg(*v, name)) return false;
                }
                bool shadowed = false;
                for (const auto& vn : s.names) if (vn == name) shadowed = true;
                if (!shadowed && !is_lua_stmts_only_direct_1arg(s.body, name)) return false;
                break;
            }
            case Stmt::Kind::Return:
                // Multi-value return tail calls (nres == kMulti) won't inline; only 1-value non-multi return inlines.
                for (std::size_t vi = 0; vi < s.values.size(); ++vi) {
                    const auto& v = *s.values[vi];
                    if (s.values.size() > 1 && vi + 1 == s.values.size() &&
                        v.kind == Expr::Kind::Call && v.lhs->kind == Expr::Kind::Ident && v.lhs->op_or_name == name) {
                        return false;
                    }
                    if (!is_lua_expr_only_direct_1arg(v, name)) return false;
                }
                break;
            case Stmt::Kind::Break:
                break;
        }
    }
    return true;
}

struct LuaCompiler {
    LuaCompiler* parent = nullptr;
    std::shared_ptr<LuaProto> proto = std::make_shared<LuaProto>();
    FlatNameSet captured_names;
    FlatNameSet assigned_names;

    struct LocalVar {
        std::string name;
        std::uint16_t slot = 0; // register if !boxed, else box index
        bool boxed = false;
        const Expr* inline_leaf = nullptr;
        bool inline_leaf_param_assigned = false;
    };
    std::vector<LocalVar> locals;
    std::vector<std::uint16_t> scope_marks;
    std::vector<std::uint16_t> reg_marks;
    std::uint16_t next_reg = 0;

    struct InlineReturnCtx {
        std::uint16_t dst = 0;
        bool at_tail = false;
        std::vector<std::size_t> end_jmps;
    };
    InlineReturnCtx* inline_ret = nullptr;

    struct LoopCtx {
        std::vector<std::size_t> break_jmps;
    };
    std::vector<LoopCtx> loops;

    std::uint16_t alloc_reg() {
        std::uint16_t r = next_reg++;
        if (next_reg > proto->max_regs) proto->max_regs = next_reg;
        return r;
    }

    std::uint16_t alloc_regs(std::uint16_t count) {
        std::uint16_t base = next_reg;
        next_reg = static_cast<std::uint16_t>(next_reg + count);
        if (next_reg > proto->max_regs) proto->max_regs = next_reg;
        return base;
    }

    std::uint16_t add_const_val(LuaVal v) {
        for (std::size_t i = 0; i < proto->consts.size(); ++i) {
            if (proto->consts[i].raw_bits() == v.raw_bits()) return static_cast<std::uint16_t>(i);
        }
        auto idx = static_cast<std::uint16_t>(proto->consts.size());
        proto->consts.push_back(v);
        proto->const_fastmod.push_back(make_fastmod_k(v));
        return idx;
    }

    std::uint16_t add_const(const AstLit& lit) {
        switch (lit.tag) {
            case ValTag::Nil: return add_const_val(LuaVal{});
            case ValTag::Bool: return add_const_val(LuaVal{lit.b});
            case ValTag::Num: {
                const double d = lit.num;
                if (d >= -2147483648.0 && d <= 2147483647.0 && std::trunc(d) == d && !(d == 0.0 && std::signbit(d))) {
                    return add_const_val(LuaVal::from_int(static_cast<std::int32_t>(d)));
                }
                return add_const_val(LuaVal{d});
            }
            case ValTag::Str: {
                for (std::size_t i = 0; i < proto->consts.size(); ++i) {
                    if (proto->consts[i].is_str() && proto->consts[i].as_str_unchecked() == lit.str) {
                        return static_cast<std::uint16_t>(i);
                    }
                }
                proto->const_strings.push_back(lit.str);
                auto idx = static_cast<std::uint16_t>(proto->consts.size());
                proto->consts.push_back(LuaVal{&proto->const_strings.back()});
                proto->const_fastmod.push_back(FastModK{});
                return idx;
            }
            default: return add_const_val(LuaVal{});
        }
    }

    std::uint16_t add_name(std::string_view name) {
        for (std::size_t i = 0; i < proto->names.size(); ++i) {
            if (proto->names[i] == name) return static_cast<std::uint16_t>(i);
        }
        auto idx = static_cast<std::uint16_t>(proto->names.size());
        proto->names.emplace_back(name);
        return idx;
    }

    std::size_t emit(Op op, std::uint16_t a = 0, std::uint16_t b = 0, std::uint16_t c = 0, std::uint8_t flags = 0) {
        std::size_t idx = proto->code.size();
        proto->code.push_back(Instr{op, flags, a, b, c});
        return idx;
    }

    std::size_t emit_jmp(Op op, std::uint16_t a = 0, std::uint8_t flags = 0) {
        return emit(op, a, 0, 0, flags);
    }

    void patch_jmp(std::size_t jmp_pc, std::size_t target_pc) {
        std::int32_t offset = static_cast<std::int32_t>(target_pc) - static_cast<std::int32_t>(jmp_pc + 1);
        const Op op = proto->code[jmp_pc].op;
        if (op == Op::JmpNeqK || op == Op::JmpNeqImm || op == Op::JmpEqImm || op == Op::JmpModNeq0) {
            if (offset < -32768 || offset > 32767) throw LuaError("Branch offset out of range");
            proto->code[jmp_pc].c = static_cast<std::uint16_t>(static_cast<std::int16_t>(offset));
        } else {
            proto->code[jmp_pc].set_sbx(offset);
        }
    }

    std::size_t emit_cond_jmp_false(const Expr& cond) {
        const std::uint16_t saved = next_reg;
        if (cond.kind == Expr::Kind::Binary && cond.op_or_name == "==" &&
            cond.rhs->kind == Expr::Kind::Lit) {
            if (cond.rhs->lit.is_num() && cond.rhs->lit.num == 0.0 &&
                cond.lhs->kind == Expr::Kind::Binary && cond.lhs->op_or_name == "%" &&
                cond.lhs->rhs->kind == Expr::Kind::Lit && cond.lhs->rhs->lit.is_num()) {
                std::uint16_t lr = compile_expr_any(*cond.lhs->lhs);
                std::uint16_t ki = add_const(cond.lhs->rhs->lit);
                next_reg = saved;
                return emit(Op::JmpModNeq0, lr, ki, 0);
            }
            std::int16_t imm16 = 0;
            if (try_exact_i16(cond.rhs->lit, imm16)) {
                std::uint16_t lr = compile_expr_any(*cond.lhs);
                next_reg = saved;
                return emit(Op::JmpNeqImm, lr, static_cast<std::uint16_t>(imm16), 0);
            }
            if (cond.rhs->lit.is_num() || cond.rhs->lit.is_nil() || cond.rhs->lit.is_bool() || cond.rhs->lit.is_str()) {
                std::uint16_t lr = compile_expr_any(*cond.lhs);
                std::uint16_t ki = add_const(cond.rhs->lit);
                next_reg = saved;
                return emit(Op::JmpNeqK, lr, ki, 0);
            }
        }
        std::uint16_t cr = compile_expr_any(cond);
        next_reg = saved;
        return emit_jmp(Op::JmpFalse, cr);
    }

    void push_scope() {
        scope_marks.push_back(static_cast<std::uint16_t>(locals.size()));
        reg_marks.push_back(next_reg);
    }

    void pop_scope() {
        locals.resize(scope_marks.back());
        scope_marks.pop_back();
        next_reg = reg_marks.back();
        reg_marks.pop_back();
    }

    LocalVar& declare_local(const std::string& name) {
        const bool boxed = captured_names.contains(name);
        if (boxed) {
            std::uint16_t bidx = proto->num_boxes++;
            locals.push_back(LocalVar{name, bidx, true});
            return locals.back();
        }
        std::uint16_t r = alloc_reg();
        locals.push_back(LocalVar{name, r, false});
        return locals.back();
    }

    enum class VarKind : std::uint8_t { LocalReg, LocalBox, Upval, Global };
    struct ResolvedVar {
        VarKind kind = VarKind::Global;
        std::uint16_t idx = 0;
    };

    std::optional<std::uint16_t> resolve_upval_in_parent(const std::string& name) {
        if (!parent) return std::nullopt;
        for (std::size_t i = parent->locals.size(); i > 0; --i) {
            const auto& lv = parent->locals[i - 1];
            if (lv.name == name) {
                // Guaranteed boxed by conservative captured_names pre-scan!
                return add_upval_desc(UpvalDesc{true, lv.slot});
            }
        }
        if (auto puv = parent->resolve_upval_in_parent(name)) {
            return add_upval_desc(UpvalDesc{false, *puv});
        }
        return std::nullopt;
    }

    std::uint16_t add_upval_desc(UpvalDesc d) {
        for (std::size_t i = 0; i < proto->upval_descs.size(); ++i) {
            if (proto->upval_descs[i].from_box == d.from_box && proto->upval_descs[i].idx == d.idx) {
                return static_cast<std::uint16_t>(i);
            }
        }
        auto idx = static_cast<std::uint16_t>(proto->upval_descs.size());
        proto->upval_descs.push_back(d);
        return idx;
    }

    ResolvedVar resolve_var(const std::string& name) {
        for (std::size_t i = locals.size(); i > 0; --i) {
            const auto& lv = locals[i - 1];
            if (lv.name == name) {
                return ResolvedVar{lv.boxed ? VarKind::LocalBox : VarKind::LocalReg, lv.slot};
            }
        }
        if (auto uv = resolve_upval_in_parent(name)) {
            return ResolvedVar{VarKind::Upval, *uv};
        }
        return ResolvedVar{VarKind::Global, add_name(name)};
    }

    // Compile expression into `dst` (single value). If `dst == kMulti`, allocates or returns an existing local register!
    std::uint16_t compile_expr_any(const Expr& e) {
        if (e.kind == Expr::Kind::Ident) {
            auto rv = resolve_var(e.op_or_name);
            if (rv.kind == VarKind::LocalReg) return rv.idx;
        }
        std::uint16_t r = alloc_reg();
        compile_expr_to(e, r);
        return r;
    }

    void compile_expr_to(const Expr& e, std::uint16_t dst) {
        const std::uint16_t saved = next_reg;
        switch (e.kind) {
            case Expr::Kind::Lit:
                if (e.lit.is_nil()) emit(Op::LoadNil, dst, 1);
                else if (e.lit.is_bool()) emit(Op::LoadBool, dst, e.lit.b ? 1 : 0);
                else emit(Op::LoadK, dst, add_const(e.lit));
                return;
            case Expr::Kind::Ident: {
                auto rv = resolve_var(e.op_or_name);
                if (rv.kind == VarKind::LocalReg) {
                    if (rv.idx != dst) emit(Op::Move, dst, rv.idx);
                } else if (rv.kind == VarKind::LocalBox) {
                    emit(Op::LoadBox, dst, rv.idx);
                } else if (rv.kind == VarKind::Upval) {
                    emit(Op::GetUpval, dst, rv.idx);
                } else {
                    emit(Op::GetGlobal, dst, rv.idx);
                }
                return;
            }
            case Expr::Kind::Vararg:
                emit(Op::Vararg, dst, 1);
                return;
            case Expr::Kind::FnLit: {
                LuaCompiler child;
                child.parent = this;
                auto cp = child.compile_function(e.fn_params, e.fn_vararg, e.fn_body);
                auto pidx = static_cast<std::uint16_t>(proto->sub_protos.size());
                proto->sub_protos.push_back(std::move(cp));
                emit(Op::Closure, dst, pidx);
                return;
            }
            case Expr::Kind::TableLit: {
                std::uint16_t arr_cnt = 0;
                for (const auto& [k, _] : e.table_fields) if (!k) ++arr_cnt;
                emit(Op::NewTable, dst, arr_cnt);
                std::uint16_t arr_idx = 1;
                for (std::size_t fi = 0; fi < e.table_fields.size(); ++fi) {
                    const auto& [k, v] = e.table_fields[fi];
                    next_reg = saved;
                    if (!k) {
                        const bool last_multi = (fi + 1 == e.table_fields.size()) && is_multi_expr(*v);
                        if (last_multi) {
                            std::uint16_t base = alloc_reg(); // dummy slot so args sit at base+1? No, SetList reads R[base+1..]
                            // Put table in R[base], evaluate multi at R[base+1]
                            if (dst + 1 == next_reg) {
                                // dst is top register: evaluate directly at dst+1!
                                std::uint16_t mr = alloc_reg();
                                compile_expr_multi(*v, mr);
                                emit(Op::SetList, dst, kMulti, arr_idx);
                            } else {
                                emit(Op::Move, base, dst);
                                std::uint16_t mr = alloc_reg();
                                compile_expr_multi(*v, mr);
                                emit(Op::SetList, base, kMulti, arr_idx);
                            }
                        } else {
                            std::uint16_t kr = alloc_reg();
                            emit(Op::LoadK, kr, add_const_val(LuaVal{static_cast<double>(arr_idx++)}));
                            std::uint16_t vr = compile_expr_any(*v);
                            emit(Op::SetTable, dst, kr, vr);
                        }
                    } else if (k->kind == Expr::Kind::Lit && k->lit.is_str()) {
                        std::uint16_t vr = compile_expr_any(*v);
                        emit(Op::SetField, dst, add_name(k->lit.str), vr);
                    } else {
                        std::uint16_t kr = compile_expr_any(*k);
                        std::uint16_t vr = compile_expr_any(*v);
                        emit(Op::SetTable, dst, kr, vr);
                    }
                }
                next_reg = saved;
                return;
            }
            case Expr::Kind::Index: {
                std::uint16_t obj_r = compile_expr_any(*e.lhs);
                if (e.rhs->kind == Expr::Kind::Lit && e.rhs->lit.is_str()) {
                    emit(Op::GetField, dst, obj_r, add_name(e.rhs->lit.str));
                } else {
                    std::uint16_t key_r = compile_expr_any(*e.rhs);
                    emit(Op::GetTable, dst, obj_r, key_r);
                }
                next_reg = saved;
                return;
            }
            case Expr::Kind::Call:
                compile_call(e, dst, 1);
                next_reg = saved;
                return;
            case Expr::Kind::MethodCall:
                compile_method_call(e, dst, 1);
                next_reg = saved;
                return;
            case Expr::Kind::Unary: {
                std::uint16_t sr = compile_expr_any(*e.lhs);
                if (e.op_or_name == "not") emit(Op::Not, dst, sr);
                else if (e.op_or_name == "-") emit(Op::Neg, dst, sr);
                else if (e.op_or_name == "~") emit(Op::BNot, dst, sr);
                else if (e.op_or_name == "#") emit(Op::Len, dst, sr);
                else emit(Op::LoadNil, dst, 1);
                next_reg = saved;
                return;
            }
            case Expr::Kind::Binary: {
                const auto& op = e.op_or_name;
                if (op == "and") {
                    compile_expr_to(*e.lhs, dst);
                    std::size_t j = emit_jmp(Op::JmpFalseKeep, dst);
                    compile_expr_to(*e.rhs, dst);
                    patch_jmp(j, proto->code.size());
                    next_reg = saved;
                    return;
                }
                if (op == "or") {
                    compile_expr_to(*e.lhs, dst);
                    std::size_t j = emit_jmp(Op::JmpTrueKeep, dst);
                    compile_expr_to(*e.rhs, dst);
                    patch_jmp(j, proto->code.size());
                    next_reg = saved;
                    return;
                }
                std::uint16_t lr = compile_expr_any(*e.lhs);
                // Specialized immediate-int16 and immediate-constant opcodes for hot arithmetic & equality
                if (e.rhs->kind == Expr::Kind::Lit && e.rhs->lit.is_num()) {
                    std::int16_t imm16 = 0;
                    if (try_exact_i16(e.rhs->lit, imm16)) {
                        if (op == "+") { emit(Op::AddImm, dst, lr, static_cast<std::uint16_t>(imm16)); next_reg = saved; return; }
                        if (op == "-") { emit(Op::SubImm, dst, lr, static_cast<std::uint16_t>(imm16)); next_reg = saved; return; }
                        if (op == "*") { emit(Op::MulImm, dst, lr, static_cast<std::uint16_t>(imm16)); next_reg = saved; return; }
                    }
                    if (op == "+") { emit(Op::AddK, dst, lr, add_const(e.rhs->lit)); next_reg = saved; return; }
                    if (op == "-") { emit(Op::SubK, dst, lr, add_const(e.rhs->lit)); next_reg = saved; return; }
                    if (op == "*") { emit(Op::MulK, dst, lr, add_const(e.rhs->lit)); next_reg = saved; return; }
                    if (op == "%") { emit(Op::ModK, dst, lr, add_const(e.rhs->lit)); next_reg = saved; return; }
                    if (op == "==") { emit(Op::EqK, dst, lr, add_const(e.rhs->lit)); next_reg = saved; return; }
                }
                if (op == "==" && e.rhs->kind == Expr::Kind::Lit && (e.rhs->lit.is_nil() || e.rhs->lit.is_bool() || e.rhs->lit.is_str())) {
                    emit(Op::EqK, dst, lr, add_const(e.rhs->lit));
                    next_reg = saved;
                    return;
                }
                std::uint16_t rr = compile_expr_any(*e.rhs);
                Op bop = Op::Add;
                if (op == "+") bop = Op::Add;
                else if (op == "-") bop = Op::Sub;
                else if (op == "*") bop = Op::Mul;
                else if (op == "/") bop = Op::Div;
                else if (op == "//") bop = Op::IDiv;
                else if (op == "%") bop = Op::Mod;
                else if (op == "^") bop = Op::Pow;
                else if (op == "&") bop = Op::BAnd;
                else if (op == "|") bop = Op::BOr;
                else if (op == "~") bop = Op::BXor;
                else if (op == "<<") bop = Op::Shl;
                else if (op == ">>") bop = Op::Shr;
                else if (op == "..") bop = Op::Concat;
                else if (op == "==") bop = Op::Eq;
                else if (op == "~=") bop = Op::Neq;
                else if (op == "<") bop = Op::Lt;
                else if (op == "<=") bop = Op::Le;
                else if (op == ">") bop = Op::Gt;
                else if (op == ">=") bop = Op::Ge;
                else throw LuaError("Unsupported binary operator: " + op);
                emit(bop, dst, lr, rr);
                next_reg = saved;
                return;
            }
        }
    }

    // Compile expression into `base` with `nres` results (or `kMulti` setting open_top)
    void compile_expr_n(const Expr& e, std::uint16_t base, std::uint16_t nres) {
        const std::uint16_t saved = next_reg;
        if (e.kind == Expr::Kind::Call) {
            compile_call(e, base, nres);
            next_reg = saved;
            return;
        }
        if (e.kind == Expr::Kind::MethodCall) {
            compile_method_call(e, base, nres);
            next_reg = saved;
            return;
        }
        if (e.kind == Expr::Kind::Vararg) {
            emit(Op::Vararg, base, nres);
            next_reg = saved;
            return;
        }
        if (e.kind == Expr::Kind::Binary && (e.op_or_name == "and" || e.op_or_name == "or") && nres == kMulti) {
            compile_expr_to(*e.lhs, base);
            std::size_t j = emit_jmp(e.op_or_name == "and" ? Op::JmpFalseKeep : Op::JmpTrueKeep, base);
            compile_expr_n(*e.rhs, base, kMulti);
            std::size_t jend = emit_jmp(Op::Jmp);
            patch_jmp(j, proto->code.size());
            emit(Op::Move, base, base, 0, 1); // flags==1 => set open_top = base + 1
            patch_jmp(jend, proto->code.size());
            next_reg = saved;
            return;
        }
        compile_expr_to(e, base);
        if (nres == kMulti) {
            emit(Op::Move, base, base, 0, 1); // set open_top = base + 1
        } else if (nres > 1) {
            emit(Op::LoadNil, static_cast<std::uint16_t>(base + 1), static_cast<std::uint16_t>(nres - 1));
        }
        next_reg = saved;
    }

    void compile_expr_multi(const Expr& e, std::uint16_t base) {
        compile_expr_n(e, base, kMulti);
    }

    void compile_call(const Expr& e, std::uint16_t dst, std::uint16_t nres) {
        const std::uint16_t saved = next_reg;
        // Compile-time inlining for immutable, non-captured, pure tiny 1-arg leaf local functions
        if (nres == 1 && e.args.size() == 1 && !is_multi_expr(*e.args[0]) &&
            e.lhs->kind == Expr::Kind::Ident && inline_ret == nullptr) {
            const LocalVar* leaf_lv = nullptr;
            for (std::size_t li = locals.size(); li > 0; --li) {
                if (locals[li - 1].name == e.lhs->op_or_name) {
                    if (!locals[li - 1].boxed && locals[li - 1].inline_leaf != nullptr) {
                        leaf_lv = &locals[li - 1];
                    }
                    break;
                }
            }
            if (leaf_lv != nullptr) {
                const Expr& fn_e = *leaf_lv->inline_leaf;
                const bool param_mut = leaf_lv->inline_leaf_param_assigned;
                push_scope();
                std::uint16_t arg_r = 0;
                if (!param_mut && e.args[0]->kind == Expr::Kind::Ident) {
                    auto arv = resolve_var(e.args[0]->op_or_name);
                    if (arv.kind == VarKind::LocalReg) {
                        arg_r = arv.idx;
                    } else {
                        arg_r = alloc_reg();
                        compile_expr_to(*e.args[0], arg_r);
                    }
                } else {
                    arg_r = alloc_reg();
                    compile_expr_to(*e.args[0], arg_r);
                }
                locals.push_back(LocalVar{fn_e.fn_params[0], arg_r, false});
                if (fn_e.fn_body.size() == 1 && fn_e.fn_body[0]->kind == Stmt::Kind::Return) {
                    const auto& ret_s = *fn_e.fn_body[0];
                    if (ret_s.values.empty()) emit(Op::LoadNil, dst, 1);
                    else compile_expr_to(*ret_s.values[0], dst);
                } else {
                    InlineReturnCtx ctx{dst, false, {}};
                    inline_ret = &ctx;
                    for (std::size_t bi = 0; bi < fn_e.fn_body.size(); ++bi) {
                        ctx.at_tail = (bi + 1 == fn_e.fn_body.size());
                        compile_stmt(*fn_e.fn_body[bi]);
                    }
                    inline_ret = nullptr;
                    if (fn_e.fn_body.back()->kind != Stmt::Kind::Return) {
                        emit(Op::LoadNil, dst, 1);
                    }
                    for (std::size_t rj : ctx.end_jmps) patch_jmp(rj, proto->code.size());
                }
                pop_scope();
                next_reg = saved;
                return;
            }
        }
        // Direct 1-arg 1-result Call1: zero setup/teardown Move instructions and safe for dst aliasing!
        if (nres == 1 && e.args.size() == 1 && !is_multi_expr(*e.args[0])) {
            const std::uint16_t fn_r = compile_expr_any(*e.lhs);
            const std::uint16_t arg_r = compile_expr_any(*e.args[0]);
            emit(Op::Call1, dst, fn_r, arg_r);
            next_reg = saved;
            return;
        }
        // Allocate contiguous call window [call_base .. call_base + nargs]
        std::uint16_t call_base = (nres == kMulti || dst >= saved) ? dst : next_reg;
        if (call_base + 1 + e.args.size() > next_reg) {
            next_reg = static_cast<std::uint16_t>(call_base + 1 + e.args.size());
            if (next_reg > proto->max_regs) proto->max_regs = next_reg;
        }
        compile_expr_to(*e.lhs, call_base);
        const std::size_t n = e.args.size();
        bool open_last = (n > 0 && is_multi_expr(*e.args[n - 1]));
        for (std::size_t i = 0; i < n; ++i) {
            auto arg_r = static_cast<std::uint16_t>(call_base + 1 + i);
            if (i + 1 == n && open_last) {
                compile_expr_multi(*e.args[i], arg_r);
            } else {
                compile_expr_to(*e.args[i], arg_r);
            }
        }
        emit(Op::Call, call_base, open_last ? kMulti : static_cast<std::uint16_t>(n), nres);
        if (call_base != dst && nres != 0 && nres != kMulti) {
            if (nres == 1) {
                emit(Op::Move, dst, call_base);
            } else {
                for (std::uint16_t i = 0; i < nres; ++i) {
                    emit(Op::Move, static_cast<std::uint16_t>(dst + i), static_cast<std::uint16_t>(call_base + i));
                }
            }
        }
        next_reg = saved;
    }

    void compile_method_call(const Expr& e, std::uint16_t dst, std::uint16_t nres) {
        const std::uint16_t saved = next_reg;
        std::uint16_t call_base = (nres == kMulti || dst >= saved) ? dst : next_reg;
        if (call_base + 2 + e.args.size() > next_reg) {
            next_reg = static_cast<std::uint16_t>(call_base + 2 + e.args.size());
            if (next_reg > proto->max_regs) proto->max_regs = next_reg;
        }
        std::uint16_t recv_r = compile_expr_any(*e.lhs);
        emit(Op::MethodPrep, call_base, recv_r, add_name(e.op_or_name));
        const std::size_t n = e.args.size();
        bool open_last = (n > 0 && is_multi_expr(*e.args[n - 1]));
        for (std::size_t i = 0; i < n; ++i) {
            auto arg_r = static_cast<std::uint16_t>(call_base + 2 + i);
            if (i + 1 == n && open_last) {
                compile_expr_multi(*e.args[i], arg_r);
            } else {
                compile_expr_to(*e.args[i], arg_r);
            }
        }
        emit(Op::Call, call_base, open_last ? kMulti : static_cast<std::uint16_t>(n + 1), nres);
        if (call_base != dst && nres != 0 && nres != kMulti) {
            if (nres == 1) {
                emit(Op::Move, dst, call_base);
            } else {
                for (std::uint16_t i = 0; i < nres; ++i) {
                    emit(Op::Move, static_cast<std::uint16_t>(dst + i), static_cast<std::uint16_t>(call_base + i));
                }
            }
        }
        next_reg = saved;
    }

    void store_to_target(const Expr& tgt, std::uint16_t val_r) {
        const std::uint16_t saved = next_reg;
        if (tgt.kind == Expr::Kind::Ident) {
            auto rv = resolve_var(tgt.op_or_name);
            if (rv.kind == VarKind::LocalReg) {
                if (rv.idx != val_r) emit(Op::Move, rv.idx, val_r);
            } else if (rv.kind == VarKind::LocalBox) {
                emit(Op::StoreBox, rv.idx, val_r);
            } else if (rv.kind == VarKind::Upval) {
                emit(Op::SetUpval, rv.idx, val_r);
            } else {
                emit(Op::SetGlobal, val_r, rv.idx);
            }
            return;
        }
        if (tgt.kind == Expr::Kind::Index) {
            std::uint16_t obj_r = compile_expr_any(*tgt.lhs);
            if (tgt.rhs->kind == Expr::Kind::Lit && tgt.rhs->lit.is_str()) {
                emit(Op::SetField, obj_r, add_name(tgt.rhs->lit.str), val_r);
            } else {
                std::uint16_t key_r = compile_expr_any(*tgt.rhs);
                emit(Op::SetTable, obj_r, key_r, val_r);
            }
            next_reg = saved;
            return;
        }
        throw LuaError("Invalid assignment target");
    }

    void compile_stmts(std::span<const StmtPtr> stmts) {
        for (std::size_t si = 0; si < stmts.size(); ++si) {
            compile_stmt(*stmts[si], stmts.subspan(si + 1));
        }
    }

    void compile_stmt(const Stmt& s, std::span<const StmtPtr> trailing = {}) {
        switch (s.kind) {
            case Stmt::Kind::LocalAssign: {
                // Fast single-variable local (handles `local function f(...)` recursion too!)
                if (s.names.size() == 1 && s.values.size() <= 1) {
                    const bool is_local_fn = (s.values.size() == 1 && s.values[0]->kind == Expr::Kind::FnLit);
                    if (is_local_fn) {
                        // Declare local BEFORE compiling function body so recursive self-calls resolve!
                        auto& lv = declare_local(s.names[0]);
                        const std::size_t lv_idx = locals.size() - 1;
                        if (lv.boxed) {
                            emit(Op::NewBox, lv.slot, kMulti);
                            const std::uint16_t saved = next_reg;
                            std::uint16_t tr = alloc_reg();
                            compile_expr_to(*s.values[0], tr);
                            emit(Op::StoreBox, lv.slot, tr);
                            next_reg = saved;
                        } else {
                            bool param_mut = false;
                            const bool inlineable = !assigned_names.contains(s.names[0]) &&
                                check_inlineable_leaf_fn(*s.values[0], s.names[0], param_mut);
                            if (inlineable) {
                                locals[lv_idx].inline_leaf = s.values[0].get();
                                locals[lv_idx].inline_leaf_param_assigned = param_mut;
                            }
                            // Dead closure elision: if every use in the enclosing block is a direct
                            // 1-arg inlined call, skip compiling sub_proto and emitting Op::Closure!
                            if (!inlineable || !is_lua_stmts_only_direct_1arg(trailing, s.names[0])) {
                                compile_expr_to(*s.values[0], lv.slot);
                            }
                        }
                        return;
                    }
                    const std::uint16_t saved = next_reg;
                    std::uint16_t init_r = alloc_reg();
                    if (s.values.empty()) emit(Op::LoadNil, init_r, 1);
                    else compile_expr_to(*s.values[0], init_r);
                    next_reg = saved;
                    const auto lv = declare_local(s.names[0]);
                    if (lv.boxed) {
                        emit(Op::NewBox, lv.slot, init_r);
                    } else if (lv.slot != init_r) {
                        emit(Op::Move, lv.slot, init_r);
                    }
                    return;
                }
                // Multi-local assignment
                const std::size_t n_names = s.names.size();
                const std::size_t n_vals = s.values.size();
                std::uint16_t base = alloc_regs(static_cast<std::uint16_t>(n_names));
                if (n_vals == 0) {
                    emit(Op::LoadNil, base, static_cast<std::uint16_t>(n_names));
                } else {
                    for (std::size_t i = 0; i < n_vals; ++i) {
                        if (i + 1 == n_vals && i < n_names) {
                            auto need = static_cast<std::uint16_t>(n_names - i);
                            compile_expr_n(*s.values[i], static_cast<std::uint16_t>(base + i), need);
                        } else if (i < n_names) {
                            compile_expr_to(*s.values[i], static_cast<std::uint16_t>(base + i));
                        } else {
                            const std::uint16_t saved = next_reg;
                            std::uint16_t discard = alloc_reg();
                            compile_expr_to(*s.values[i], discard);
                            next_reg = saved;
                        }
                    }
                }
                // Bind names to the evaluated slots (boxing any captured ones)
                for (std::size_t i = 0; i < n_names; ++i) {
                    auto src_r = static_cast<std::uint16_t>(base + i);
                    if (captured_names.contains(s.names[i])) {
                        std::uint16_t bidx = proto->num_boxes++;
                        emit(Op::NewBox, bidx, src_r);
                        locals.push_back(LocalVar{s.names[i], bidx, true});
                    } else {
                        locals.push_back(LocalVar{s.names[i], src_r, false});
                    }
                }
                return;
            }
            case Stmt::Kind::Assign: {
                const std::uint16_t saved = next_reg;
                if (s.targets.size() == 1 && s.values.size() == 1) {
                    const auto& tgt = *s.targets[0];
                    if (tgt.kind == Expr::Kind::Ident) {
                        auto rv = resolve_var(tgt.op_or_name);
                        if (rv.kind == VarKind::LocalReg) {
                            // Superinstruction: acc = acc + tbl[idx] (or tbl[idx] + acc) -> Op::GetTableAdd!
                            const auto& rhs = *s.values[0];
                            if (rhs.kind == Expr::Kind::Binary && rhs.op_or_name == "+") {
                                const Expr* idx_e = nullptr;
                                if (rhs.lhs->kind == Expr::Kind::Ident && rhs.lhs->op_or_name == tgt.op_or_name &&
                                    rhs.rhs->kind == Expr::Kind::Index &&
                                    !(rhs.rhs->rhs->kind == Expr::Kind::Lit && rhs.rhs->rhs->lit.is_str())) {
                                    idx_e = rhs.rhs.get();
                                } else if (rhs.rhs->kind == Expr::Kind::Ident && rhs.rhs->op_or_name == tgt.op_or_name &&
                                           rhs.lhs->kind == Expr::Kind::Index &&
                                           !(rhs.lhs->rhs->kind == Expr::Kind::Lit && rhs.lhs->rhs->lit.is_str())) {
                                    idx_e = rhs.lhs.get();
                                }
                                if (idx_e != nullptr) {
                                    const std::uint16_t obj_r = compile_expr_any(*idx_e->lhs);
                                    const std::uint16_t key_r = compile_expr_any(*idx_e->rhs);
                                    emit(Op::GetTableAdd, rv.idx, obj_r, key_r);
                                    next_reg = saved;
                                    return;
                                }
                            }
                            compile_expr_to(*s.values[0], rv.idx);
                            next_reg = saved;
                            return;
                        }
                    }
                    std::uint16_t vr = compile_expr_any(*s.values[0]);
                    store_to_target(tgt, vr);
                    next_reg = saved;
                    return;
                }
                const std::size_t n_tgts = s.targets.size();
                const std::size_t n_vals = s.values.size();
                std::uint16_t base = alloc_regs(static_cast<std::uint16_t>(n_tgts));
                for (std::size_t i = 0; i < n_vals; ++i) {
                    if (i + 1 == n_vals && i < n_tgts) {
                        compile_expr_n(*s.values[i], static_cast<std::uint16_t>(base + i), static_cast<std::uint16_t>(n_tgts - i));
                    } else if (i < n_tgts) {
                        compile_expr_to(*s.values[i], static_cast<std::uint16_t>(base + i));
                    } else {
                        std::uint16_t disc = alloc_reg();
                        compile_expr_to(*s.values[i], disc);
                    }
                }
                if (n_vals < n_tgts && n_vals == 0) {
                    emit(Op::LoadNil, base, static_cast<std::uint16_t>(n_tgts));
                }
                for (std::size_t i = 0; i < n_tgts; ++i) {
                    store_to_target(*s.targets[i], static_cast<std::uint16_t>(base + i));
                }
                next_reg = saved;
                return;
            }
            case Stmt::Kind::ExprCall: {
                const std::uint16_t saved = next_reg;
                if (s.cond->kind == Expr::Kind::Call) compile_call(*s.cond, saved, 0);
                else if (s.cond->kind == Expr::Kind::MethodCall) compile_method_call(*s.cond, saved, 0);
                else {
                    std::uint16_t r = alloc_reg();
                    compile_expr_to(*s.cond, r);
                }
                next_reg = saved;
                return;
            }
            case Stmt::Kind::DoBlock:
                push_scope();
                compile_stmts(s.body);
                pop_scope();
                return;
            case Stmt::Kind::If: {
                // Inverted single-instruction break guard: `if x == imm16 then break end` -> Op::JmpEqImm!
                if (s.elseifs.empty() && s.else_body.empty() &&
                    s.body.size() == 1 && s.body[0]->kind == Stmt::Kind::Break && !loops.empty() &&
                    s.cond->kind == Expr::Kind::Binary && s.cond->op_or_name == "==" &&
                    s.cond->rhs->kind == Expr::Kind::Lit) {
                    std::int16_t imm16 = 0;
                    if (try_exact_i16(s.cond->rhs->lit, imm16)) {
                        const std::uint16_t saved = next_reg;
                        const std::uint16_t lr = compile_expr_any(*s.cond->lhs);
                        next_reg = saved;
                        loops.back().break_jmps.push_back(emit(Op::JmpEqImm, lr, static_cast<std::uint16_t>(imm16), 0));
                        return;
                    }
                }
                const bool prev_tail = inline_ret ? inline_ret->at_tail : false;
                if (inline_ret) inline_ret->at_tail = false;
                std::vector<std::size_t> end_jmps;
                std::size_t jf = emit_cond_jmp_false(*s.cond);
                push_scope();
                compile_stmts(s.body);
                pop_scope();
                if (!s.elseifs.empty() || !s.else_body.empty()) {
                    end_jmps.push_back(emit_jmp(Op::Jmp));
                }
                patch_jmp(jf, proto->code.size());
                for (const auto& [ec, eb] : s.elseifs) {
                    std::size_t ejf = emit_cond_jmp_false(*ec);
                    push_scope();
                    compile_stmts(eb);
                    pop_scope();
                    end_jmps.push_back(emit_jmp(Op::Jmp));
                    patch_jmp(ejf, proto->code.size());
                }
                if (!s.else_body.empty()) {
                    push_scope();
                    compile_stmts(s.else_body);
                    pop_scope();
                }
                for (std::size_t ej : end_jmps) patch_jmp(ej, proto->code.size());
                if (inline_ret) inline_ret->at_tail = prev_tail;
                return;
            }
            case Stmt::Kind::While: {
                const std::size_t loop_start = proto->code.size();
                std::size_t jf = emit_cond_jmp_false(*s.cond);
                loops.emplace_back();
                push_scope();
                compile_stmts(s.body);
                pop_scope();
                std::size_t jback = emit_jmp(Op::Jmp);
                patch_jmp(jback, loop_start);
                const std::size_t loop_end = proto->code.size();
                patch_jmp(jf, loop_end);
                for (std::size_t bj : loops.back().break_jmps) patch_jmp(bj, loop_end);
                loops.pop_back();
                return;
            }
            case Stmt::Kind::Repeat: {
                const std::size_t loop_start = proto->code.size();
                loops.emplace_back();
                push_scope();
                compile_stmts(s.body);
                const std::uint16_t saved = next_reg;
                std::uint16_t cr = compile_expr_any(*s.cond);
                next_reg = saved;
                std::size_t jback = emit_jmp(Op::JmpFalse, cr);
                patch_jmp(jback, loop_start);
                pop_scope();
                const std::size_t loop_end = proto->code.size();
                for (std::size_t bj : loops.back().break_jmps) patch_jmp(bj, loop_end);
                loops.pop_back();
                return;
            }
            case Stmt::Kind::ForNum: {
                push_scope();
                std::uint16_t base = alloc_regs(4); // cur, stop, step, var
                compile_expr_to(*s.start_e, base);
                compile_expr_to(*s.stop_e, static_cast<std::uint16_t>(base + 1));
                if (s.step_e) compile_expr_to(*s.step_e, static_cast<std::uint16_t>(base + 2));
                else emit(Op::LoadK, static_cast<std::uint16_t>(base + 2), add_const_val(LuaVal{1.0}));

                const bool boxed = captured_names.contains(s.names[0]);
                const bool fast_single_reg = (!boxed && !s.step_e && !stmts_assign_var(s.body, s.names[0]));
                std::size_t jprep = emit_jmp(Op::ForPrep, base, fast_single_reg ? 1u : 0u);
                const std::size_t body_start = proto->code.size();
                loops.emplace_back();
                push_scope();
                if (boxed) {
                    std::uint16_t bidx = proto->num_boxes++;
                    emit(Op::NewBox, bidx, static_cast<std::uint16_t>(base + 3));
                    locals.push_back(LocalVar{s.names[0], bidx, true});
                } else if (fast_single_reg) {
                    locals.push_back(LocalVar{s.names[0], base, false});
                } else {
                    locals.push_back(LocalVar{s.names[0], static_cast<std::uint16_t>(base + 3), false});
                }
                compile_stmts(s.body);
                pop_scope();
                std::size_t jloop = emit_jmp(s.step_e ? Op::ForLoop : (fast_single_reg ? Op::ForLoop1Fast : Op::ForLoop1), base);
                patch_jmp(jloop, body_start);
                const std::size_t loop_end = proto->code.size();
                patch_jmp(jprep, loop_end);
                for (std::size_t bj : loops.back().break_jmps) patch_jmp(bj, loop_end);
                loops.pop_back();
                pop_scope();
                return;
            }
            case Stmt::Kind::ForIn: {
                push_scope();
                const auto nvars = static_cast<std::uint16_t>(s.names.size());
                std::uint16_t base = alloc_regs(static_cast<std::uint16_t>(3 + nvars)); // iter, state, ctrl, vars...
                emit(Op::LoadNil, base, 3);
                for (std::size_t i = 0; i < s.values.size() && i < 3; ++i) {
                    if (i + 1 == s.values.size()) {
                        compile_expr_n(*s.values[i], static_cast<std::uint16_t>(base + i), static_cast<std::uint16_t>(3 - i));
                    } else {
                        compile_expr_to(*s.values[i], static_cast<std::uint16_t>(base + i));
                    }
                }
                const std::size_t loop_start = proto->code.size();
                std::size_t jcall = emit_jmp(Op::TForCall, base, static_cast<std::uint8_t>(nvars));
                loops.emplace_back();
                push_scope();
                for (std::uint16_t vi = 0; vi < nvars; ++vi) {
                    auto vr = static_cast<std::uint16_t>(base + 3 + vi);
                    if (captured_names.contains(s.names[vi])) {
                        std::uint16_t bidx = proto->num_boxes++;
                        emit(Op::NewBox, bidx, vr);
                        locals.push_back(LocalVar{s.names[vi], bidx, true});
                    } else {
                        locals.push_back(LocalVar{s.names[vi], vr, false});
                    }
                }
                compile_stmts(s.body);
                pop_scope();
                std::size_t jback = emit_jmp(Op::Jmp);
                patch_jmp(jback, loop_start);
                const std::size_t loop_end = proto->code.size();
                patch_jmp(jcall, loop_end);
                for (std::size_t bj : loops.back().break_jmps) patch_jmp(bj, loop_end);
                loops.pop_back();
                pop_scope();
                return;
            }
            case Stmt::Kind::Return: {
                const std::uint16_t saved = next_reg;
                if (inline_ret != nullptr) {
                    if (s.values.empty()) emit(Op::LoadNil, inline_ret->dst, 1);
                    else compile_expr_to(*s.values[0], inline_ret->dst);
                    if (!inline_ret->at_tail) {
                        inline_ret->end_jmps.push_back(emit_jmp(Op::Jmp));
                    }
                    next_reg = saved;
                    return;
                }
                if (s.values.empty()) {
                    emit(Op::Return, 0, 0);
                    return;
                }
                if (s.values.size() == 1 && !is_multi_expr(*s.values[0]) &&
                    !(s.values[0]->kind == Expr::Kind::Binary &&
                      (s.values[0]->op_or_name == "and" || s.values[0]->op_or_name == "or"))) {
                    const auto& v = *s.values[0];
                    if (v.kind == Expr::Kind::Binary && (v.op_or_name == "+" || v.op_or_name == "*") &&
                        v.rhs->kind == Expr::Kind::Lit) {
                        std::int16_t imm16 = 0;
                        if (try_exact_i16(v.rhs->lit, imm16)) {
                            const std::uint16_t lr = compile_expr_any(*v.lhs);
                            emit(v.op_or_name == "+" ? Op::RetAddImm : Op::RetMulImm, lr, static_cast<std::uint16_t>(imm16), 0);
                            next_reg = saved;
                            return;
                        }
                    }
                    std::uint16_t r = compile_expr_any(*s.values[0]);
                    emit(Op::Return, r, 1);
                    next_reg = saved;
                    return;
                }
                const std::size_t n = s.values.size();
                const auto& last_e = *s.values[n - 1];
                const bool open_last = is_multi_expr(last_e) ||
                    (last_e.kind == Expr::Kind::Binary && (last_e.op_or_name == "and" || last_e.op_or_name == "or"));
                std::uint16_t base = alloc_regs(static_cast<std::uint16_t>(n));
                for (std::size_t i = 0; i < n; ++i) {
                    if (i + 1 == n && open_last) {
                        compile_expr_multi(*s.values[i], static_cast<std::uint16_t>(base + i));
                    } else {
                        compile_expr_to(*s.values[i], static_cast<std::uint16_t>(base + i));
                    }
                }
                emit(Op::Return, base, open_last ? kMulti : static_cast<std::uint16_t>(n));
                next_reg = saved;
                return;
            }
            case Stmt::Kind::Break: {
                if (loops.empty()) throw LuaError("break outside loop");
                loops.back().break_jmps.push_back(emit_jmp(Op::Jmp));
                return;
            }
        }
    }

    std::shared_ptr<const LuaProto> compile_function(
        const std::vector<std::string>& params,
        bool is_vararg,
        std::span<const StmtPtr> body) {
        proto->num_params = static_cast<std::uint16_t>(params.size());
        proto->is_vararg = is_vararg;
        collect_nested_fn_idents_stmts(body, false, captured_names);
        collect_assigned_names_stmts(body, assigned_names);
        // Parameters always start in registers 0..num_params-1 (zero-copy call convention!)
        for (std::uint16_t i = 0; i < proto->num_params; ++i) {
            std::uint16_t pr = alloc_reg();
            if (captured_names.contains(params[i])) {
                std::uint16_t bidx = proto->num_boxes++;
                proto->param_boxes.emplace_back(pr, bidx);
                locals.push_back(LocalVar{params[i], bidx, true});
            } else {
                locals.push_back(LocalVar{params[i], pr, false});
            }
        }
        compile_stmts(body);
        emit(Op::Return, 0, 0);
        const LuaOpHandler* const tbl = lua_op_table();
        proto->threaded.reserve(proto->code.size());
        for (const Instr& ins : proto->code) {
            proto->threaded.push_back(ThreadedInstr{
                tbl[static_cast<std::size_t>(ins.op)],
                std::bit_cast<std::uint64_t>(ins),
            });
        }
        return proto;
    }
};

// =============================================================================
// Thread-Local 64-Slot Compiled Chunk Cache (zero-mutex, bounded memory)
// =============================================================================
struct CompiledChunkCache {
    static constexpr std::size_t kSlots = 64;
    struct Entry {
        std::uint64_t hash = 0;
        std::string source;
        std::shared_ptr<const LuaProto> proto;
    };
    std::array<Entry, kSlots> slots{};

    [[nodiscard]] static inline std::uint64_t fast_source_hash(std::string_view sv) noexcept {
        const char* p = sv.data();
        std::size_t n = sv.size();
#if defined(__aarch64__) && defined(__ARM_FEATURE_CRC32)
        std::uint32_t c0 = static_cast<std::uint32_t>(n ^ 0x9E3779B9u);
        std::uint32_t c1 = 0x85EBCA6Bu;
        while (n >= 16) {
            std::uint64_t w0, w1;
            std::memcpy(&w0, p, 8);
            std::memcpy(&w1, p + 8, 8);
            c0 = __crc32cd(c0, w0);
            c1 = __crc32cd(c1, w1);
            p += 16;
            n -= 16;
        }
        if (n >= 8) {
            std::uint64_t w0;
            std::memcpy(&w0, p, 8);
            c0 = __crc32cd(c0, w0);
            p += 8;
            n -= 8;
        }
        if (n >= 4) {
            std::uint32_t w4;
            std::memcpy(&w4, p, 4);
            c1 = __crc32cw(c1, w4);
            p += 4;
            n -= 4;
        }
        while (n > 0) {
            c0 = __crc32cb(c0, static_cast<std::uint8_t>(*p++));
            --n;
        }
        std::uint64_t h = (static_cast<std::uint64_t>(c0) << 32) | c1;
        h ^= (h >> 30);
        h *= 0xBF58476D1CE4E5B9ULL;
        h ^= (h >> 27);
        return h == 0 ? 1ULL : h;
#elif (defined(__x86_64__) || defined(_M_X64)) && defined(__SSE4_2__)
        std::uint64_t c0 = static_cast<std::uint64_t>(n) ^ 0x9E3779B97F4A7C15ULL;
        std::uint64_t c1 = 0x85EBCA6B85EBCA6BULL;
        while (n >= 16) {
            std::uint64_t w0, w1;
            std::memcpy(&w0, p, 8);
            std::memcpy(&w1, p + 8, 8);
            c0 = _mm_crc32_u64(c0, w0);
            c1 = _mm_crc32_u64(c1, w1);
            p += 16;
            n -= 16;
        }
        if (n >= 8) {
            std::uint64_t w0;
            std::memcpy(&w0, p, 8);
            c0 = _mm_crc32_u64(c0, w0);
            p += 8;
            n -= 8;
        }
        while (n > 0) {
            c0 = _mm_crc32_u8(static_cast<std::uint32_t>(c0), static_cast<std::uint8_t>(*p++));
            --n;
        }
        std::uint64_t h = (c0 << 32) ^ c1;
        h ^= (h >> 30);
        h *= 0xBF58476D1CE4E5B9ULL;
        h ^= (h >> 27);
        return h == 0 ? 1ULL : h;
#else
        std::uint64_t h = 0x9E3779B97F4A7C15ULL ^ (static_cast<std::uint64_t>(n) * 0xBF58476D1CE4E5B9ULL);
        while (n >= 8) {
            std::uint64_t w;
            std::memcpy(&w, p, 8);
            h ^= w;
            h *= 0x94D049BB133111EBULL;
            h ^= (h >> 31);
            p += 8;
            n -= 8;
        }
        std::uint64_t tail = 0;
        if (n > 0) std::memcpy(&tail, p, n);
        h ^= tail;
        h *= 0xBF58476D1CE4E5B9ULL;
        h ^= (h >> 27);
        return h == 0 ? 1ULL : h;
#endif
    }

    // Returns non-owning const LuaProto* on cached hit (zero atomic shared_ptr refcount traffic!).
    // For oversized (> 64 KiB) uncached scripts, keeps ownership in `overflow_owner`.
    const LuaProto* get_or_compile_ptr(std::string_view source, std::shared_ptr<const LuaProto>& overflow_owner) {
        const std::uint64_t h = fast_source_hash(source);
        Entry& e = slots[h & (kSlots - 1)];
        if (e.hash == h && e.proto && e.source.size() == source.size() &&
            std::memcmp(e.source.data(), source.data(), source.size()) == 0) [[likely]] {
            return e.proto.get();
        }
        auto toks = lex_lua(source);
        LuaParser parser(std::move(toks));
        auto stmts = parser.parse_chunk();
        LuaCompiler comp;
        auto proto = comp.compile_function({}, false, stmts);
        if (source.size() <= 65536) {
            e.hash = h;
            e.source.assign(source);
            e.proto = std::move(proto);
            return e.proto.get();
        }
        overflow_owner = std::move(proto);
        return overflow_owner.get();
    }
};

// =============================================================================
// Register-Frame Bytecode Virtual Machine (Zero Heap Allocs per Call/Loop!)
// =============================================================================
std::vector<LuaVal> invoke_lua(const LuaVal& callee, std::span<const LuaVal> args, LuaLimits& lim, LuaGlobals& globals);
LuaVal invoke_lua_one(const LuaVal& callee, std::span<const LuaVal> args, LuaLimits& lim, LuaGlobals& globals);

[[nodiscard]] inline double lua_mod(double ld, double rd) noexcept {
    if (ld >= 0.0 && rd > 0.0 && ld < 4503599627370496.0 && rd < 4503599627370496.0) [[likely]] {
        const auto li = static_cast<std::int64_t>(ld);
        const auto ri = static_cast<std::int64_t>(rd);
        if (static_cast<double>(li) == ld && static_cast<double>(ri) == rd) [[likely]] {
            return static_cast<double>(li % ri);
        }
    }
    return ld - std::floor(ld / rd) * rd;
}

[[nodiscard]] inline std::int64_t lua_to_i64_exact(double d) {
    if (!std::isfinite(d) || d < -9223372036854775808.0 || d >= 9223372036854775808.0 || std::trunc(d) != d) [[unlikely]] {
        throw LuaError("number has no integer representation");
    }
    return static_cast<std::int64_t>(d);
}

[[nodiscard]] inline std::int64_t clamp_lua_str_index(double d, std::int64_t lim_lo, std::int64_t lim_hi) noexcept {
    if (!std::isfinite(d)) {
        if (std::isnan(d)) return 0;
        return d < 0.0 ? lim_lo : lim_hi;
    }
    if (d <= static_cast<double>(lim_lo)) return lim_lo;
    if (d >= static_cast<double>(lim_hi)) return lim_hi;
    return static_cast<std::int64_t>(d);
}

LuaVal table_get_sv(const LuaVal& obj, std::string_view key, LuaLimits& lim, LuaGlobals& globals) {
    if (obj.is_table()) [[likely]] {
        const auto& t = *obj.as_table_unchecked();
        LuaVal v = t.rawget_sv(key);
        if (!v.is_nil()) return v;
        if (t.metatable) {
            LuaVal idx = t.metatable->rawget_sv("__index");
            if (idx.is_table()) return table_get_sv(idx, key, lim, globals);
            if (idx.is_fn()) {
                std::array<LuaVal, 2> a = {obj, LuaVal{globals.arena.new_string(key)}};
                return invoke_lua_one(idx, a, lim, globals);
            }
        }
        return LuaVal{};
    }
    if (obj.is_str()) {
        return table_get_sv(globals.get("string"), key, lim, globals);
    }
    throw LuaError("Attempt to index non-table value");
}

LuaVal table_get(const LuaVal& obj, const LuaVal& key, LuaLimits& lim, LuaGlobals& globals) {
    if (obj.is_table()) [[likely]] {
        const auto& t = *obj.as_table_unchecked();
        LuaVal v = t.rawget(key);
        if (!v.is_nil()) return v;
        if (t.metatable) {
            LuaVal idx = t.metatable->rawget_sv("__index");
            if (idx.is_table()) return table_get(idx, key, lim, globals);
            if (idx.is_fn()) {
                std::array<LuaVal, 2> a = {obj, key};
                return invoke_lua_one(idx, a, lim, globals);
            }
        }
        return LuaVal{};
    }
    if (obj.is_str()) {
        return table_get(globals.get("string"), key, lim, globals);
    }
    throw LuaError("Attempt to index non-table value");
}

void table_set(const LuaVal& obj, const LuaVal& key, LuaVal val, LuaLimits& lim, LuaGlobals& globals) {
    if (!obj.is_table()) [[unlikely]] throw LuaError("Attempt to index non-table value");
    auto& t = *obj.as_table_unchecked();
    if (t.metatable && t.rawget(key).is_nil()) [[unlikely]] {
        LuaVal ni = t.metatable->rawget_sv("__newindex");
        if (ni.is_fn()) {
            std::array<LuaVal, 3> a = {obj, key, val};
            (void)invoke_lua(ni, a, lim, globals);
            return;
        }
    }
    t.rawset(key, val);
}

void table_set_sv(const LuaVal& obj, std::string_view key, LuaVal val, LuaLimits& lim, LuaGlobals& globals) {
    if (!obj.is_table()) [[unlikely]] throw LuaError("Attempt to index non-table value");
    auto& t = *obj.as_table_unchecked();
    if (t.metatable && t.rawget_sv(key).is_nil()) [[unlikely]] {
        LuaVal ni = t.metatable->rawget_sv("__newindex");
        if (ni.is_fn()) {
            std::array<LuaVal, 3> a = {obj, LuaVal{globals.arena.new_string(key)}, val};
            (void)invoke_lua(ni, a, lim, globals);
            return;
        }
    }
    t.rawset_sv(key, val, globals.arena);
}

struct VmFrame {
    const LuaProto* proto = nullptr;
    const LuaFn* fn = nullptr;
    const ThreadedInstr* ret_ip = nullptr;
    LuaVal* regs = nullptr;
    const LuaVal* consts = nullptr;
    std::size_t base = 0;
    std::uint16_t ret_slot = 0; // caller register offset where return values go
    std::uint16_t want_res = 0; // number of return values caller wants (or kMulti)
    std::uint8_t fast_ret1 = 0; // 1 iff !entry_cf && want_res == 1 && num_boxes == 0 && !is_vararg
    std::size_t open_top = 0;
    std::uint64_t owned_str_mask = 0;
    std::vector<LuaVal*> boxes;
    std::vector<LuaVal> varargs;
};

struct VmStackPool {
    std::vector<LuaVal> stack;
    std::array<VmFrame, MaxLuaRecursionDepth + 6> frames{};
    std::size_t active_top = 0;
    std::size_t active_fp = 0;
    VmStackPool() { stack.assign(256, LuaVal{}); }
};

struct LuaThreadRuntime {
    LuaArena arena;
    CompiledChunkCache cache;
    VmStackPool pool;
};

thread_local LuaThreadRuntime* g_lua_rt_ptr = nullptr;

[[gnu::noinline]] LuaThreadRuntime* init_lua_runtime() {
    thread_local LuaThreadRuntime rt;
    g_lua_rt_ptr = &rt;
    return &rt;
}

[[gnu::always_inline]] inline LuaThreadRuntime& tls_lua_runtime() {
    LuaThreadRuntime* p = g_lua_rt_ptr;
    if (!p) [[unlikely]] p = init_lua_runtime();
    return *p;
}

struct LuaArenaScope {
    LuaThreadRuntime& rt;
    LuaArena& arena;
    LuaArenaScope() : rt(tls_lua_runtime()), arena(rt.arena) { ++arena.active_depth; }
    ~LuaArenaScope() {
        if (--arena.active_depth == 0) arena.reset();
    }
};

// =============================================================================
// Register-Pinned [[clang::musttail]] 62-Opcode Zero-Frame Leaf Dispatch Kernel
// Keeps (ip, regs, consts, steps_rem, ins_raw, st) strictly in hardware registers;
// every hot opcode tail-calls its cold path so LLVM emits ZERO stack prologue/spills!
// =============================================================================
struct LuaVmState {
    std::uint64_t owned_str_mask = 0; // offset 0: hot L1d check for string ownership
    VmFrame* cf = nullptr;            // offset 8
    const LuaProto* pr = nullptr;     // offset 16
    const FastModK* fastmod = nullptr;// offset 24
    LuaVal* stack_end = nullptr;      // offset 32
    LuaVal* high_water_ptr = nullptr; // offset 40
    VmFrame* frames_limit = nullptr;  // offset 48
    VmFrame* entry_cf = nullptr;      // offset 56
    VmFrame* max_cf_used = nullptr;   // offset 64
    VmFrame* frames_base = nullptr;   // offset 72
    LuaVal* stack_base = nullptr;     // offset 80
    VmStackPool* pool = nullptr;
    LuaArena* arena = nullptr;
    LuaLimits* lim = nullptr;
    LuaGlobals* globals = nullptr;
    std::size_t entry_depth = 0;
    std::ptrdiff_t step_batch = 0;
    std::ptrdiff_t steps_rem = 0;
    LuaVal ret_single{};
    std::vector<LuaVal>* ret_multi = nullptr;

    [[nodiscard]] inline std::size_t cur_fp() const noexcept {
        return static_cast<std::size_t>(cf - frames_base);
    }

    [[nodiscard]] inline std::size_t high_water_count() const noexcept {
        const auto diff = reinterpret_cast<std::uintptr_t>(high_water_ptr) -
                          reinterpret_cast<std::uintptr_t>(stack_base);
        return static_cast<std::size_t>(diff / sizeof(LuaVal));
    }

    inline void sync_depth() noexcept {
        lim->depth = entry_depth + static_cast<std::size_t>(cf - entry_cf);
    }

    inline void refresh_stack_ptrs() noexcept {
        LuaVal* sb = pool->stack.data();
        if (sb != stack_base) [[unlikely]] {
            const std::size_t hw = high_water_count();
            stack_base = sb;
            high_water_ptr = sb + hw;
        }
        stack_end = stack_base + pool->stack.size();
        if (cf != nullptr) {
            for (VmFrame* f = frames_base; f <= cf; ++f) f->regs = stack_base + f->base;
        }
    }

    inline void ensure_stack(std::size_t needed) {
        if (needed > pool->stack.size()) [[unlikely]] {
            if (needed > 32768) throw LuaError("Lua stack overflow", true);
            const std::size_t hw = high_water_count();
            pool->stack.resize(std::max(pool->stack.size() * 2, needed + 64), LuaVal{});
            stack_base = pool->stack.data();
            stack_end = stack_base + pool->stack.size();
            high_water_ptr = stack_base + std::max(hw, needed);
            if (cf != nullptr) {
                for (VmFrame* f = frames_base; f <= cf; ++f) f->regs = stack_base + f->base;
            }
            return;
        }
        LuaVal* need_ptr = stack_base + needed;
        if (need_ptr > high_water_ptr) high_water_ptr = need_ptr;
    }

    inline std::ptrdiff_t reload_steps() noexcept {
        if (lim->steps >= MaxLuaInstructions) [[unlikely]] {
            steps_rem = 1;
            step_batch = 1;
            return 1;
        }
        const std::ptrdiff_t batch = static_cast<std::ptrdiff_t>(
            std::min<std::size_t>(4096uz, (MaxLuaInstructions - lim->steps) + 1uz));
        steps_rem = batch;
        step_batch = batch;
        return batch;
    }

    inline void sync_steps(std::ptrdiff_t cur_rem) noexcept {
        const std::ptrdiff_t used = step_batch - cur_rem;
        if (used > 0) lim->steps += static_cast<std::size_t>(used);
        steps_rem = cur_rem;
        step_batch = cur_rem;
        sync_depth();
        const std::size_t fp = cur_fp();
        pool->active_top = cf->base + cf->proto->max_regs;
        pool->active_fp = fp + 1;
    }

    void init_frame(std::size_t fidx, const LuaFn* fn, std::size_t base, std::size_t nargs,
                    std::uint16_t ret_slot, std::uint16_t want_res, const LuaVal* ext_args) {
        VmFrame* fp_ptr = frames_base + fidx;
        if (fp_ptr > max_cf_used) max_cf_used = fp_ptr;
        VmFrame& f = *fp_ptr;
        const LuaProto* fpr = fn->proto;
        f.proto = fpr;
        f.fn = fn;
        f.ret_ip = fpr->threaded.data();
        f.consts = fpr->consts.data();
        f.base = base;
        f.ret_slot = ret_slot;
        f.want_res = want_res;
        f.fast_ret1 = (fp_ptr != entry_cf && want_res == 1 && fpr->num_boxes == 0 && !fpr->is_vararg) ? 1u : 0u;
        f.open_top = base;
        f.owned_str_mask = 0;
        ensure_stack(base + fpr->max_regs + 4);
        f.regs = stack_base + base;
        if (ext_args != nullptr) {
            const std::size_t copy_n = std::min<std::size_t>(nargs, fpr->num_params);
            for (std::size_t i = 0; i < copy_n; ++i) stack_base[base + i] = ext_args[i];
        }
        for (std::size_t i = nargs; i < fpr->num_params; ++i) stack_base[base + i].set_nil();
        if (fpr->is_vararg && nargs > fpr->num_params) [[unlikely]] {
            const std::size_t vn = nargs - fpr->num_params;
            f.varargs.resize(vn);
            if (ext_args != nullptr) {
                for (std::size_t i = 0; i < vn; ++i) f.varargs[i] = ext_args[fpr->num_params + i];
            } else {
                for (std::size_t i = 0; i < vn; ++i) f.varargs[i] = stack_base[base + fpr->num_params + i];
            }
        } else if (!f.varargs.empty()) [[unlikely]] {
            f.varargs.clear();
        }
        if (fpr->num_boxes > 0) [[unlikely]] {
            f.boxes.resize(fpr->num_boxes);
            for (const auto& [pr_reg, bidx] : fpr->param_boxes) {
                f.boxes[bidx] = arena->new_box(stack_base[base + pr_reg]);
            }
        } else if (!f.boxes.empty()) [[unlikely]] {
            f.boxes.clear();
        }
        pool->active_top = base + fpr->max_regs;
        pool->active_fp = fidx + 1;
    }
};

#if defined(__clang__) && __has_cpp_attribute(clang::musttail)
#define LUA_MUSTTAIL [[clang::musttail]]
#else
#define LUA_MUSTTAIL
#endif

#define LUA_DISPATCH_ARGS \
    const ThreadedInstr* ip, LuaVal* regs, const LuaVal* consts, std::ptrdiff_t steps_rem, std::uint64_t ins_raw, LuaVmState* st

#define LUA_NEXT()                                                                    \
    do {                                                                              \
        const ThreadedInstr next_ = *ip;                                              \
        LUA_MUSTTAIL return next_.fn(ip + 1, regs, consts, steps_rem, next_.raw, st); \
    } while (0)

[[gnu::always_inline]] inline void lua_clear_owned(LuaVmState* st, std::uint16_t r) noexcept {
    if (st->owned_str_mask != 0ULL) [[unlikely]] {
        if (r < 64) st->owned_str_mask &= ~(1ULL << r);
    }
}

[[gnu::always_inline]] inline void lua_set_owned(LuaVmState* st, std::uint16_t r) noexcept {
    if (r < 64) st->owned_str_mask |= (1ULL << r);
}

[[gnu::noinline, gnu::cold]] void lua_throw_error(LuaVmState* st, std::ptrdiff_t steps_rem, const char* msg, bool uncatchable = false) {
    st->sync_steps(steps_rem);
    throw LuaError(msg, uncatchable);
}

[[gnu::noinline, gnu::cold]] std::ptrdiff_t lua_slow_step_check(LuaVmState* st, std::ptrdiff_t steps_rem) {
    st->sync_steps(steps_rem);
    if (st->lim->steps > MaxLuaInstructions) [[unlikely]] throw LuaError("Lua instruction quota exceeded", true);
    if (fast_monotonic_ticks() > st->lim->deadline_ticks) [[unlikely]] throw LuaError("Lua timeout exceeded", true);
    return st->reload_steps();
}

[[gnu::noinline, gnu::cold]] static void LUA_PRESERVE_NONE op_StepCheck_slow(LUA_DISPATCH_ARGS) {
    (void)ins_raw;
    steps_rem = lua_slow_step_check(st, steps_rem);
    LUA_NEXT();
}

[[gnu::noinline]] void lua_append_val(std::string& dst, const LuaVal& v) {
    if (v.is_str()) {
        dst.append(v.as_str_unchecked());
    } else if (v.is_int()) {
        char buf[16];
        auto [p, ec] = std::to_chars(buf, buf + sizeof(buf), v.as_int_unchecked());
        (void)ec;
        dst.append(buf, static_cast<std::size_t>(p - buf));
    } else if (v.is_double()) {
        const double d = v.as_double_unchecked();
        if (std::floor(d) == d && std::abs(d) < 1e15) {
            char buf[32];
            auto [p, ec] = std::to_chars(buf, buf + sizeof(buf), static_cast<std::int64_t>(d));
            (void)ec;
            dst.append(buf, static_cast<std::size_t>(p - buf));
        } else {
            dst.append(v.to_str());
        }
    } else {
        dst.append(v.to_str());
    }
}

[[gnu::noinline]] static void LUA_PRESERVE_NONE op_GetTable_slow(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const LuaVal obj = regs[ins.b];
    const LuaVal key = regs[ins.c];
    if (obj.is_table() && key.is_double()) {
        const auto& t = *obj.as_table_unchecked();
        const double dk = key.as_double_unchecked();
        if (dk >= 1.0 && dk <= static_cast<double>(t.array_part.size())) {
            const auto idx = static_cast<std::size_t>(dk);
            if (static_cast<double>(idx) == dk && !t.array_part[idx - 1].is_nil()) {
                regs[ins.a] = t.array_part[idx - 1];
                LUA_NEXT();
            }
        }
    }
    st->cf->ret_ip = ip;
    st->sync_steps(steps_rem);
    const LuaVal val = table_get(obj, key, *st->lim, *st->globals);
    steps_rem = st->reload_steps();
    st->refresh_stack_ptrs();
    regs = st->cf->regs;
    regs[ins.a] = val;
    LUA_NEXT();
}

[[gnu::noinline]] static void LUA_PRESERVE_NONE op_GetField_slow(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const LuaVal obj = regs[ins.b];
    if (obj.is_table()) [[likely]] {
        const auto& t = *obj.as_table_unchecked();
        if (!t.metatable) [[likely]] {
            regs[ins.a] = t.rawget_sv(st->pr->names[ins.c]);
            LUA_NEXT();
        }
    }
    st->cf->ret_ip = ip;
    st->sync_steps(steps_rem);
    const LuaVal val = table_get_sv(obj, st->pr->names[ins.c], *st->lim, *st->globals);
    steps_rem = st->reload_steps();
    st->refresh_stack_ptrs();
    regs = st->cf->regs;
    regs[ins.a] = val;
    LUA_NEXT();
}

[[gnu::noinline]] static void LUA_PRESERVE_NONE op_SetTable_slow(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const LuaVal obj = regs[ins.a];
    const LuaVal key = regs[ins.b];
    const LuaVal val = regs[ins.c];
    if (obj.is_table()) {
        auto& t = *obj.as_table_unchecked();
        if (!t.metatable && !t.read_only) {
            t.rawset(key, val);
            LUA_NEXT();
        }
    }
    st->cf->ret_ip = ip;
    st->sync_steps(steps_rem);
    table_set(obj, key, val, *st->lim, *st->globals);
    steps_rem = st->reload_steps();
    st->refresh_stack_ptrs();
    regs = st->cf->regs;
    LUA_NEXT();
}

[[gnu::noinline]] static void LUA_PRESERVE_NONE op_SetField_slow(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const LuaVal obj = regs[ins.a];
    const LuaVal val = regs[ins.c];
    if (obj.is_table()) {
        auto& t = *obj.as_table_unchecked();
        if (!t.metatable && !t.read_only) {
            t.rawset_sv(st->pr->names[ins.b], val, *st->arena);
            LUA_NEXT();
        }
    }
    st->cf->ret_ip = ip;
    st->sync_steps(steps_rem);
    table_set_sv(obj, st->pr->names[ins.b], val, *st->lim, *st->globals);
    steps_rem = st->reload_steps();
    st->refresh_stack_ptrs();
    regs = st->cf->regs;
    LUA_NEXT();
}

[[gnu::noinline]] static void LUA_PRESERVE_NONE op_GetTableAdd_slow(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    st->cf->ret_ip = ip;
    st->sync_steps(steps_rem);
    const LuaVal v = table_get(regs[ins.b], regs[ins.c], *st->lim, *st->globals);
    st->refresh_stack_ptrs();
    regs = st->cf->regs;
    lua_clear_owned(st, ins.a);
    const LuaVal la = regs[ins.a];
    if (LuaVal::both_int(la, v)) {
        std::int32_t r;
        if (!__builtin_add_overflow(la.as_int_unchecked(), v.as_int_unchecked(), &r)) {
            regs[ins.a].set_int(r);
        } else {
            regs[ins.a].set_num_fast(static_cast<double>(la.as_int_unchecked()) + static_cast<double>(v.as_int_unchecked()));
        }
    } else {
        regs[ins.a].set_num(la.as_num() + v.as_num());
    }
    steps_rem = st->reload_steps();
    LUA_NEXT();
}

[[gnu::noinline]] static void LUA_PRESERVE_NONE op_Arith_slow(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    st->sync_steps(steps_rem);
    const double lv = regs[ins.b].as_num();
    const double rv = (ins.op == Op::AddImm || ins.op == Op::SubImm || ins.op == Op::MulImm)
        ? static_cast<double>(static_cast<std::int16_t>(ins.c))
        : ((ins.op == Op::AddK || ins.op == Op::SubK || ins.op == Op::MulK || ins.op == Op::ModK)
            ? consts[ins.c].as_num_unchecked()
            : regs[ins.c].as_num());
    double out = 0.0;
    switch (ins.op) {
        case Op::Add: case Op::AddK: case Op::AddImm: out = lv + rv; break;
        case Op::Sub: case Op::SubK: case Op::SubImm: out = lv - rv; break;
        case Op::Mul: case Op::MulK: case Op::MulImm: out = lv * rv; break;
        case Op::Div: out = lv / rv; break;
        case Op::IDiv: out = std::floor(lv / rv); break;
        case Op::Mod: case Op::ModK: out = lua_mod(lv, rv); break;
        case Op::Pow: out = std::pow(lv, rv); break;
        default: break;
    }
    regs[ins.a].set_num(out);
    steps_rem = st->reload_steps();
    LUA_NEXT();
}

[[gnu::noinline]] static void LUA_PRESERVE_NONE op_Neg_slow(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    st->sync_steps(steps_rem);
    regs[ins.a].set_num(-regs[ins.b].as_num());
    steps_rem = st->reload_steps();
    LUA_NEXT();
}

[[gnu::noinline, gnu::cold]] static void LUA_PRESERVE_NONE op_Len_slow(LUA_DISPATCH_ARGS) {
    (void)ip; (void)regs; (void)consts; (void)ins_raw;
    lua_throw_error(st, steps_rem, "Attempt to get length of unsupported type");
}

[[gnu::noinline]] static void LUA_PRESERVE_NONE op_Cmp_slow(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const LuaVal lb = regs[ins.b];
    const LuaVal rc = regs[ins.c];
    bool res = false;
    if (lb.is_str() && rc.is_str()) {
        const auto& ls = lb.as_str_unchecked();
        const auto& rs = rc.as_str_unchecked();
        switch (ins.op) {
            case Op::Lt: res = ls < rs; break;
            case Op::Le: res = ls <= rs; break;
            case Op::Gt: res = ls > rs; break;
            case Op::Ge: res = ls >= rs; break;
            default: break;
        }
    } else {
        try {
            const double ld = lb.as_num();
            const double rd = rc.as_num();
            switch (ins.op) {
                case Op::Lt: res = ld < rd; break;
                case Op::Le: res = ld <= rd; break;
                case Op::Gt: res = ld > rd; break;
                case Op::Ge: res = ld >= rd; break;
                default: break;
            }
        } catch (...) {
            st->sync_steps(steps_rem);
            throw;
        }
    }
    regs[ins.a].set_bool(res);
    LUA_NEXT();
}

[[gnu::noinline]] static void LUA_PRESERVE_NONE op_Eq_slow(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    if (ins.op == Op::EqK) {
        regs[ins.a].set_bool(lua_eq(regs[ins.b], consts[ins.c]));
    } else if (ins.op == Op::Neq) {
        regs[ins.a].set_bool(!lua_eq(regs[ins.b], regs[ins.c]));
    } else {
        regs[ins.a].set_bool(lua_eq(regs[ins.b], regs[ins.c]));
    }
    LUA_NEXT();
}

[[gnu::noinline]] static void LUA_PRESERVE_NONE op_JmpNeqK_slow(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    if (!lua_eq(regs[ins.a], consts[ins.b])) ip += static_cast<std::int16_t>(ins.c);
    LUA_NEXT();
}

[[gnu::noinline]] static void LUA_PRESERVE_NONE op_JmpModNeq0_slow(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const LuaVal la = regs[ins.a];
    const FastModK fm = st->fastmod[ins.b];
    double ld;
    try {
        ld = la.is_num() ? la.as_num_unchecked() : la.as_num();
    } catch (...) {
        st->sync_steps(steps_rem);
        throw;
    }
    bool eq0;
    if (fm.d != 0 && ld >= 0.0 && ld < 2147483648.0) [[likely]] {
        const auto li = static_cast<std::uint32_t>(ld);
        if (static_cast<double>(li) == ld) eq0 = (fm.c * static_cast<std::uint64_t>(li)) < fm.c;
        else eq0 = (lua_mod(ld, consts[ins.b].as_num_unchecked()) == 0.0);
    } else {
        eq0 = (lua_mod(ld, consts[ins.b].as_num_unchecked()) == 0.0);
    }
    if (!eq0) ip += static_cast<std::int16_t>(ins.c);
    LUA_NEXT();
}

[[gnu::noinline]] static void LUA_PRESERVE_NONE op_ForPrep_slow(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    double cur, stop, step;
    try {
        cur = regs[ins.a].as_num();
        stop = regs[ins.a + 1].as_num();
        step = regs[ins.a + 2].as_num();
    } catch (...) {
        st->sync_steps(steps_rem);
        throw;
    }
    if (step == 0.0) [[unlikely]] {
        st->sync_steps(steps_rem);
        throw LuaError("'for' step is zero");
    }
    auto exact_i32 = [](double d, std::int32_t& out) noexcept -> bool {
        if (d >= -2147483648.0 && d <= 2147483647.0 && std::trunc(d) == d && !(d == 0.0 && std::signbit(d))) {
            out = static_cast<std::int32_t>(d);
            return true;
        }
        return false;
    };
    std::int32_t ic, is, ist;
    if (exact_i32(cur, ic) && exact_i32(stop, is) && exact_i32(step, ist)) [[likely]] {
        regs[ins.a].set_int(ic);
        regs[ins.a + 1].set_int(is);
        regs[ins.a + 2].set_int(ist);
        if ((ist > 0 && ic <= is) || (ist < 0 && ic >= is)) [[likely]] {
            regs[ins.a + 3].set_int(ic);
        } else {
            ip += ins.sbx();
        }
        LUA_NEXT();
    }
    regs[ins.a].set_num(cur);
    regs[ins.a + 1].set_num(stop);
    regs[ins.a + 2].set_num(step);
    if ((step > 0.0 && cur <= stop) || (step < 0.0 && cur >= stop)) [[likely]] {
        regs[ins.a + 3].set_num(cur);
    } else {
        ip += ins.sbx();
    }
    LUA_NEXT();
}

[[gnu::noinline]] static void LUA_PRESERVE_NONE op_ForLoop1_slow(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const double cur = regs[ins.a].as_num_unchecked() + 1.0;
    regs[ins.a].set_num(cur);
    if (cur <= regs[ins.a + 1].as_num_unchecked()) [[likely]] {
        regs[ins.a + 3] = regs[ins.a];
        const std::int32_t off = ins.sbx();
        ip += off;
        steps_rem -= (static_cast<std::ptrdiff_t>(-off) + 1);
        if (steps_rem <= 0) [[unlikely]] steps_rem = lua_slow_step_check(st, steps_rem);
    }
    LUA_NEXT();
}

[[gnu::noinline]] static void LUA_PRESERVE_NONE op_ForLoop_slow(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    double cur = regs[ins.a].as_num_unchecked();
    const double stop = regs[ins.a + 1].as_num_unchecked();
    const double step = regs[ins.a + 2].as_num_unchecked();
    cur += step;
    regs[ins.a].set_num(cur);
    if ((step > 0.0) ? (cur <= stop) : (cur >= stop)) [[likely]] {
        regs[ins.a + 3] = regs[ins.a];
        const std::int32_t off = ins.sbx();
        ip += off;
        steps_rem -= (static_cast<std::ptrdiff_t>(-off) + 1);
        if (steps_rem <= 0) [[unlikely]] steps_rem = lua_slow_step_check(st, steps_rem);
    }
    LUA_NEXT();
}

[[gnu::noinline]] static void LUA_PRESERVE_NONE op_Call_slow(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const LuaVal callee = regs[ins.a];
    if (!callee.is_fn()) [[unlikely]] lua_throw_error(st, steps_rem, "Attempt to call non-function value");
    VmFrame* cf = st->cf;
    const std::size_t nargs = (ins.b == kMulti)
        ? ((cf->open_top > cf->base + ins.a + 1) ? (cf->open_top - (cf->base + ins.a + 1)) : 0)
        : ins.b;
    if (st->owned_str_mask != 0ULL) [[unlikely]] {
        for (std::size_t k = 0; k <= nargs && (ins.a + k) < 64; ++k) {
            st->owned_str_mask &= ~(1ULL << (ins.a + k));
        }
        if (ins.c == kMulti) {
            if (ins.a < 64) st->owned_str_mask &= ((1ULL << ins.a) - 1ULL);
        } else {
            for (std::uint16_t k = 0; k < ins.c && (ins.a + k) < 64; ++k) {
                st->owned_str_mask &= ~(1ULL << (ins.a + k));
            }
        }
    }
    const LuaFn* fn = callee.as_fn_unchecked();
    if (fn->native) {
        {
            st->sync_depth();
            if (++st->lim->depth > MaxLuaRecursionDepth) {
                st->sync_steps(steps_rem);
                throw LuaError("Lua recursion depth exceeded", true);
            }
            struct DepthGuard { std::size_t& d; ~DepthGuard() { --d; } } dg{st->lim->depth};
            cf->ret_ip = ip;
            st->sync_steps(steps_rem);
            st->lim->depth = st->entry_depth + static_cast<std::size_t>(cf - st->entry_cf) + 1uz;
            st->pool->active_top = std::max(st->pool->active_top, cf->base + ins.a + 1 + nargs);
            NativeResultSink nres;
            if (nargs <= 6) {
                std::array<LuaVal, 6> sargs;
                for (std::size_t i = 0; i < nargs; ++i) sargs[i] = regs[ins.a + 1 + i];
                fn->native(*st->lim, *st->globals, std::span<const LuaVal>(sargs.data(), nargs), nres);
            } else {
                std::vector<LuaVal> vargs(regs + ins.a + 1, regs + ins.a + 1 + nargs);
                fn->native(*st->lim, *st->globals, vargs, nres);
            }
            steps_rem = st->reload_steps();
            st->pool->active_top = cf->base + st->pr->max_regs;
            st->refresh_stack_ptrs();
            LuaVal* new_regs = cf->regs;
            const LuaVal* rdata = nres.data();
            if (ins.c == kMulti) {
                st->ensure_stack(cf->base + ins.a + nres.count + 4);
                new_regs = cf->regs;
                for (std::size_t i = 0; i < nres.count; ++i) new_regs[ins.a + i] = rdata[i];
                cf->open_top = cf->base + ins.a + nres.count;
            } else {
                for (std::uint16_t i = 0; i < ins.c; ++i) {
                    if (i < nres.count) new_regs[ins.a + i] = rdata[i];
                    else new_regs[ins.a + i].set_nil();
                }
            }
            regs = new_regs;
        }
        LUA_NEXT();
    }
    VmFrame* nf = cf + 1;
    if (nf >= st->frames_limit) [[unlikely]] {
        lua_throw_error(st, steps_rem, "Lua recursion depth exceeded", true);
    }
    steps_rem -= 4;
    if (steps_rem <= 0) [[unlikely]] steps_rem = lua_slow_step_check(st, steps_rem);
    const LuaProto* cpr = fn->proto;
    cf->ret_ip = ip;
    cf->owned_str_mask = st->owned_str_mask;
    const std::size_t new_base = cf->base + ins.a + 1;
    const std::size_t new_fp = static_cast<std::size_t>(nf - st->frames_base);
    st->init_frame(new_fp, fn, new_base, nargs, ins.a, ins.c, nullptr);
    st->cf = nf;
    st->pr = cpr;
    st->fastmod = cpr->const_fastmod.data();
    st->owned_str_mask = 0;
    ip = cpr->threaded.data();
    consts = nf->consts;
    regs = nf->regs;
    LUA_NEXT();
}

[[gnu::noinline]] static void LUA_PRESERVE_NONE op_Call1_slow(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const LuaVal callee = regs[ins.b];
    const LuaVal arg0 = regs[ins.c];
    if (!callee.is_fn()) [[unlikely]] lua_throw_error(st, steps_rem, "Attempt to call non-function value");
    if (st->owned_str_mask != 0ULL) [[unlikely]] {
        if (ins.a < 64) st->owned_str_mask &= ~(1ULL << ins.a);
        if (ins.b < 64) st->owned_str_mask &= ~(1ULL << ins.b);
        if (ins.c < 64) st->owned_str_mask &= ~(1ULL << ins.c);
    }
    const LuaFn* fn = callee.as_fn_unchecked();
    VmFrame* cf = st->cf;
    if (fn->native) {
        {
            st->sync_depth();
            if (++st->lim->depth > MaxLuaRecursionDepth) {
                st->sync_steps(steps_rem);
                throw LuaError("Lua recursion depth exceeded", true);
            }
            struct DepthGuard { std::size_t& d; ~DepthGuard() { --d; } } dg{st->lim->depth};
            cf->ret_ip = ip;
            st->sync_steps(steps_rem);
            st->lim->depth = st->entry_depth + static_cast<std::size_t>(cf - st->entry_cf) + 1uz;
            NativeResultSink nres;
            std::array<LuaVal, 1> sargs{arg0};
            fn->native(*st->lim, *st->globals, sargs, nres);
            steps_rem = st->reload_steps();
            st->pool->active_top = cf->base + st->pr->max_regs;
            st->refresh_stack_ptrs();
            regs = cf->regs;
            regs[ins.a] = (nres.count >= 1) ? nres.data()[0] : LuaVal{};
        }
        LUA_NEXT();
    }
    VmFrame* nf = cf + 1;
    if (nf >= st->frames_limit) [[unlikely]] {
        lua_throw_error(st, steps_rem, "Lua recursion depth exceeded", true);
    }
    steps_rem -= 4;
    if (steps_rem <= 0) [[unlikely]] steps_rem = lua_slow_step_check(st, steps_rem);
    const LuaProto* cpr = fn->proto;
    cf->ret_ip = ip;
    cf->owned_str_mask = st->owned_str_mask;
    const std::size_t new_base = cf->base + st->pr->max_regs;
    const std::size_t new_fp = static_cast<std::size_t>(nf - st->frames_base);
    st->init_frame(new_fp, fn, new_base, 1, ins.a, 1, &arg0);
    st->cf = nf;
    st->pr = cpr;
    st->fastmod = cpr->const_fastmod.data();
    st->owned_str_mask = 0;
    ip = cpr->threaded.data();
    consts = nf->consts;
    regs = nf->regs;
    LUA_NEXT();
}

[[gnu::noinline]] static void LUA_PRESERVE_NONE op_Return_slow(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    st->owned_str_mask = 0;
    VmFrame* cf = st->cf;
    const std::size_t nret = (ins.b == kMulti)
        ? ((cf->open_top > cf->base + ins.a) ? (cf->open_top - (cf->base + ins.a)) : 0)
        : ins.b;
    if (cf == st->entry_cf) {
        st->sync_steps(steps_rem);
        if (st->ret_multi != nullptr) {
            st->ret_multi->reserve(nret);
            for (std::size_t i = 0; i < nret; ++i) st->ret_multi->push_back(regs[ins.a + i]);
        } else {
            st->ret_single = (nret >= 1) ? regs[ins.a] : LuaVal{};
        }
        return;
    }
    const std::uint16_t ret_slot = cf->ret_slot;
    const std::uint16_t want = cf->want_res;
    const std::size_t ret_src_base = cf->base + ins.a;
    if (st->pr->num_boxes != 0) cf->boxes.clear();
    if (st->pr->is_vararg) cf->varargs.clear();
    VmFrame* caller = cf - 1;
    st->owned_str_mask = caller->owned_str_mask;
    LuaVal* cregs = caller->regs;
    if (want == kMulti) {
        if (st->owned_str_mask != 0ULL && ret_slot < 64) {
            st->owned_str_mask &= ((1ULL << ret_slot) - 1ULL);
        }
        st->ensure_stack(caller->base + ret_slot + nret + 4);
        cregs = caller->regs;
        const LuaVal* src = st->stack_base + ret_src_base;
        for (std::size_t i = 0; i < nret; ++i) cregs[ret_slot + i] = src[i];
        caller->open_top = caller->base + ret_slot + nret;
    } else if (want > 0) {
        const LuaVal* src = st->stack_base + ret_src_base;
        for (std::uint16_t i = 0; i < want; ++i) {
            lua_clear_owned(st, static_cast<std::uint16_t>(ret_slot + i));
            cregs[ret_slot + i] = (i < nret) ? src[i] : LuaVal{};
        }
    }
    const LuaProto* caller_pr = caller->proto;
    st->cf = caller;
    st->pr = caller_pr;
    st->fastmod = caller_pr->const_fastmod.data();
    ip = caller->ret_ip;
    consts = caller->consts;
    regs = cregs;
    LUA_NEXT();
}

[[gnu::noinline]] static void LUA_PRESERVE_NONE op_RetArithImm_slow(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    st->sync_steps(steps_rem);
    const double lv = regs[ins.a].as_num();
    const double rv = static_cast<double>(static_cast<std::int16_t>(ins.b));
    LuaVal res;
    res.set_num(ins.op == Op::RetAddImm ? (lv + rv) : (lv * rv));
    st->owned_str_mask = 0;
    VmFrame* cf = st->cf;
    if (cf == st->entry_cf) {
        if (st->ret_multi != nullptr) st->ret_multi->push_back(res);
        else st->ret_single = res;
        return;
    }
    const std::uint16_t ret_slot = cf->ret_slot;
    const std::uint16_t want = cf->want_res;
    if (st->pr->num_boxes != 0) cf->boxes.clear();
    if (st->pr->is_vararg) cf->varargs.clear();
    VmFrame* caller = cf - 1;
    st->owned_str_mask = caller->owned_str_mask;
    LuaVal* cregs = caller->regs;
    if (want == kMulti) {
        if (st->owned_str_mask != 0ULL && ret_slot < 64) {
            st->owned_str_mask &= ((1ULL << ret_slot) - 1ULL);
        }
        st->ensure_stack(caller->base + ret_slot + 5);
        cregs = caller->regs;
        cregs[ret_slot] = res;
        caller->open_top = caller->base + ret_slot + 1;
    } else if (want > 0) {
        lua_clear_owned(st, ret_slot);
        cregs[ret_slot] = res;
        for (std::uint16_t i = 1; i < want; ++i) {
            lua_clear_owned(st, static_cast<std::uint16_t>(ret_slot + i));
            cregs[ret_slot + i].set_nil();
        }
    }
    const LuaProto* caller_pr = caller->proto;
    st->cf = caller;
    st->pr = caller_pr;
    st->fastmod = caller_pr->const_fastmod.data();
    steps_rem = st->reload_steps();
    ip = caller->ret_ip;
    consts = caller->consts;
    regs = cregs;
    LUA_NEXT();
}

// --- Register-Pinned Zero-Frame Direct-Threaded Opcode Handlers ---
static void LUA_PRESERVE_NONE op_LoadNil(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    for (std::uint16_t i = 0; i < ins.b; ++i) {
        lua_clear_owned(st, static_cast<std::uint16_t>(ins.a + i));
        regs[ins.a + i].set_nil();
    }
    LUA_NEXT();
}
static void LUA_PRESERVE_NONE op_LoadBool(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    lua_clear_owned(st, ins.a);
    regs[ins.a].set_bool(ins.b != 0);
    LUA_NEXT();
}
static void LUA_PRESERVE_NONE op_LoadK(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    lua_clear_owned(st, ins.a);
    regs[ins.a] = consts[ins.b];
    LUA_NEXT();
}
static void LUA_PRESERVE_NONE op_Move(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    if (ins.a != ins.b) {
        if (st->owned_str_mask != 0ULL) [[unlikely]] {
            if (ins.a < 64) st->owned_str_mask &= ~(1ULL << ins.a);
            if (ins.b < 64) st->owned_str_mask &= ~(1ULL << ins.b);
        }
        regs[ins.a] = regs[ins.b];
    }
    if (ins.flags != 0) [[unlikely]] st->cf->open_top = st->cf->base + ins.a + 1;
    LUA_NEXT();
}
static void LUA_PRESERVE_NONE op_GetGlobal(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    lua_clear_owned(st, ins.a);
    regs[ins.a] = st->globals->get(st->pr->names[ins.b]);
    LUA_NEXT();
}
static void LUA_PRESERVE_NONE op_SetGlobal(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    lua_clear_owned(st, ins.a);
    st->globals->set(st->pr->names[ins.b], regs[ins.a]);
    LUA_NEXT();
}
static void LUA_PRESERVE_NONE op_NewBox(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    if (ins.b != kMulti) lua_clear_owned(st, ins.b);
    st->cf->boxes[ins.a] = st->arena->new_box(ins.b == kMulti ? LuaVal{} : regs[ins.b]);
    LUA_NEXT();
}
static void LUA_PRESERVE_NONE op_LoadBox(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    lua_clear_owned(st, ins.a);
    regs[ins.a] = *st->cf->boxes[ins.b];
    LUA_NEXT();
}
static void LUA_PRESERVE_NONE op_StoreBox(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    lua_clear_owned(st, ins.b);
    *st->cf->boxes[ins.a] = regs[ins.b];
    LUA_NEXT();
}
static void LUA_PRESERVE_NONE op_GetUpval(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    lua_clear_owned(st, ins.a);
    regs[ins.a] = *st->cf->fn->upvals[ins.b];
    LUA_NEXT();
}
static void LUA_PRESERVE_NONE op_SetUpval(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    lua_clear_owned(st, ins.b);
    *st->cf->fn->upvals[ins.a] = regs[ins.b];
    LUA_NEXT();
}
static void LUA_PRESERVE_NONE op_NewTable(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    lua_clear_owned(st, ins.a);
    LuaTable* tbl = st->arena->new_table(ins.b);
    st->lim->approx_bytes += 32;
    if (st->lim->approx_bytes > MaxLuaMemoryBytes) [[unlikely]] {
        lua_throw_error(st, steps_rem, "Lua memory quota exceeded", true);
    }
    --steps_rem;
    regs[ins.a].set_table(tbl);
    if (steps_rem <= 0) [[unlikely]] {
        LUA_MUSTTAIL return op_StepCheck_slow(ip, regs, consts, steps_rem, ins_raw, st);
    }
    LUA_NEXT();
}
static void LUA_PRESERVE_NONE op_GetTable(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    lua_clear_owned(st, ins.a);
    const LuaVal obj = regs[ins.b];
    const LuaVal key = regs[ins.c];
    if (obj.is_table() && key.is_int()) [[likely]] {
        const auto& t = *obj.as_table_unchecked();
        const std::uint32_t idx0 = static_cast<std::uint32_t>(key.as_int_unchecked()) - 1u;
        if (idx0 < t.array_part.len) [[likely]] {
            const LuaVal v = t.array_part.ptr[idx0];
            if (!v.is_nil()) [[likely]] {
                regs[ins.a] = v;
                LUA_NEXT();
            }
        }
    }
    LUA_MUSTTAIL return op_GetTable_slow(ip, regs, consts, steps_rem, ins_raw, st);
}
static void LUA_PRESERVE_NONE op_GetTableAdd(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const LuaVal obj = regs[ins.b];
    const LuaVal key = regs[ins.c];
    const LuaVal acc = regs[ins.a];
    if (obj.is_table() && key.is_int()) [[likely]] {
        const auto& t = *obj.as_table_unchecked();
        const std::uint32_t idx0 = static_cast<std::uint32_t>(key.as_int_unchecked()) - 1u;
        if (idx0 < t.array_part.len) [[likely]] {
            const LuaVal v = t.array_part.ptr[idx0];
            if (LuaVal::both_int(acc, v)) [[likely]] {
                std::int32_t r;
                if (!__builtin_add_overflow(acc.as_int_unchecked(), v.as_int_unchecked(), &r)) [[likely]] {
                    regs[ins.a].set_int(r);
                    LUA_NEXT();
                }
                regs[ins.a].set_num_fast(static_cast<double>(acc.as_int_unchecked()) + static_cast<double>(v.as_int_unchecked()));
                LUA_NEXT();
            }
            if (acc.is_num() && v.is_num()) [[likely]] {
                regs[ins.a].set_num(acc.as_num_unchecked() + v.as_num_unchecked());
                LUA_NEXT();
            }
        }
    }
    LUA_MUSTTAIL return op_GetTableAdd_slow(ip, regs, consts, steps_rem, ins_raw, st);
}
static void LUA_PRESERVE_NONE op_GetField(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    lua_clear_owned(st, ins.a);
    LUA_MUSTTAIL return op_GetField_slow(ip, regs, consts, steps_rem, ins_raw, st);
}
static void LUA_PRESERVE_NONE op_SetTable(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    if (st->owned_str_mask != 0ULL) [[unlikely]] {
        if (ins.b < 64) st->owned_str_mask &= ~(1ULL << ins.b);
        if (ins.c < 64) st->owned_str_mask &= ~(1ULL << ins.c);
    }
    const LuaVal obj = regs[ins.a];
    const LuaVal key = regs[ins.b];
    const LuaVal val = regs[ins.c];
    if (obj.is_table() && key.is_int()) [[likely]] {
        auto& t = *obj.as_table_unchecked();
        const std::uint32_t idx0 = static_cast<std::uint32_t>(key.as_int_unchecked()) - 1u;
        const std::uint32_t asz = t.array_part.len;
        if (t.fast_flags == 0u && !val.is_nil()) [[likely]] {
            if (idx0 == asz && asz < t.array_part.cap) [[likely]] {
                t.array_part.ptr[asz] = val;
                t.array_part.len = asz + 1u;
                LUA_NEXT();
            }
            if (idx0 < asz) [[likely]] {
                t.array_part.ptr[idx0] = val;
                LUA_NEXT();
            }
        } else if ((t.fast_flags & (LuaTable::kFlagMt | LuaTable::kFlagRo)) == 0u &&
                   idx0 < asz && !val.is_nil() && !t.array_part.ptr[idx0].is_nil()) {
            t.array_part.ptr[idx0] = val;
            LUA_NEXT();
        }
    }
    LUA_MUSTTAIL return op_SetTable_slow(ip, regs, consts, steps_rem, ins_raw, st);
}
static void LUA_PRESERVE_NONE op_SetField(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    lua_clear_owned(st, ins.c);
    LUA_MUSTTAIL return op_SetField_slow(ip, regs, consts, steps_rem, ins_raw, st);
}
static void LUA_PRESERVE_NONE op_SetList(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    st->owned_str_mask = 0;
    auto& t = *regs[ins.a].as_table_unchecked();
    const std::size_t count = (ins.b == kMulti)
        ? ((st->cf->open_top > st->cf->base + ins.a + 1) ? (st->cf->open_top - (st->cf->base + ins.a + 1)) : 0)
        : ins.b;
    std::int32_t idx = static_cast<std::int32_t>(ins.c);
    for (std::size_t i = 0; i < count; ++i) {
        t.rawset(LuaVal::from_int(idx++), regs[ins.a + 1 + i]);
    }
    st->sync_steps(steps_rem);
    st->lim->tick(count * 32);
    steps_rem = st->reload_steps();
    LUA_NEXT();
}
static void LUA_PRESERVE_NONE op_Add(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const LuaVal lb = regs[ins.b];
    const LuaVal rc = regs[ins.c];
    if (LuaVal::both_int(lb, rc)) [[likely]] {
        std::int32_t r;
        if (!__builtin_add_overflow(lb.as_int_unchecked(), rc.as_int_unchecked(), &r)) [[likely]] {
            regs[ins.a].set_int(r);
            LUA_NEXT();
        }
        regs[ins.a].set_num_fast(static_cast<double>(lb.as_int_unchecked()) + static_cast<double>(rc.as_int_unchecked()));
        LUA_NEXT();
    }
    if (lb.is_num() && rc.is_num()) [[likely]] {
        regs[ins.a].set_num(lb.as_num_unchecked() + rc.as_num_unchecked());
        LUA_NEXT();
    }
    LUA_MUSTTAIL return op_Arith_slow(ip, regs, consts, steps_rem, ins_raw, st);
}
static void LUA_PRESERVE_NONE op_Sub(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const LuaVal lb = regs[ins.b];
    const LuaVal rc = regs[ins.c];
    if (LuaVal::both_int(lb, rc)) [[likely]] {
        std::int32_t r;
        if (!__builtin_sub_overflow(lb.as_int_unchecked(), rc.as_int_unchecked(), &r)) [[likely]] {
            regs[ins.a].set_int(r);
            LUA_NEXT();
        }
        regs[ins.a].set_num_fast(static_cast<double>(lb.as_int_unchecked()) - static_cast<double>(rc.as_int_unchecked()));
        LUA_NEXT();
    }
    if (lb.is_num() && rc.is_num()) [[likely]] {
        regs[ins.a].set_num(lb.as_num_unchecked() - rc.as_num_unchecked());
        LUA_NEXT();
    }
    LUA_MUSTTAIL return op_Arith_slow(ip, regs, consts, steps_rem, ins_raw, st);
}
static void LUA_PRESERVE_NONE op_Mul(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const LuaVal lb = regs[ins.b];
    const LuaVal rc = regs[ins.c];
    if (LuaVal::both_int(lb, rc)) [[likely]] {
        std::int32_t r;
        if (!__builtin_mul_overflow(lb.as_int_unchecked(), rc.as_int_unchecked(), &r)) [[likely]] {
            regs[ins.a].set_int(r);
            LUA_NEXT();
        }
        regs[ins.a].set_num_fast(static_cast<double>(lb.as_int_unchecked()) * static_cast<double>(rc.as_int_unchecked()));
        LUA_NEXT();
    }
    if (lb.is_num() && rc.is_num()) [[likely]] {
        regs[ins.a].set_num(lb.as_num_unchecked() * rc.as_num_unchecked());
        LUA_NEXT();
    }
    LUA_MUSTTAIL return op_Arith_slow(ip, regs, consts, steps_rem, ins_raw, st);
}
static void LUA_PRESERVE_NONE op_Div(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const LuaVal lb = regs[ins.b];
    const LuaVal rc = regs[ins.c];
    if (lb.is_num() && rc.is_num()) [[likely]] {
        regs[ins.a].set_num(lb.as_num_unchecked() / rc.as_num_unchecked());
        LUA_NEXT();
    }
    LUA_MUSTTAIL return op_Arith_slow(ip, regs, consts, steps_rem, ins_raw, st);
}
static void LUA_PRESERVE_NONE op_IDiv(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const LuaVal lb = regs[ins.b];
    const LuaVal rc = regs[ins.c];
    if (lb.is_num() && rc.is_num()) [[likely]] {
        regs[ins.a].set_num(std::floor(lb.as_num_unchecked() / rc.as_num_unchecked()));
        LUA_NEXT();
    }
    LUA_MUSTTAIL return op_Arith_slow(ip, regs, consts, steps_rem, ins_raw, st);
}
static void LUA_PRESERVE_NONE op_Mod(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const LuaVal lb = regs[ins.b];
    const LuaVal rc = regs[ins.c];
    if (LuaVal::both_int(lb, rc)) [[likely]] {
        const std::int32_t li = lb.as_int_unchecked();
        const std::int32_t ri = rc.as_int_unchecked();
        if (li >= 0 && ri > 0) [[likely]] {
            regs[ins.a].set_int(li % ri);
            LUA_NEXT();
        }
    }
    LUA_MUSTTAIL return op_Arith_slow(ip, regs, consts, steps_rem, ins_raw, st);
}
static void LUA_PRESERVE_NONE op_Pow(LUA_DISPATCH_ARGS) {
    LUA_MUSTTAIL return op_Arith_slow(ip, regs, consts, steps_rem, ins_raw, st);
}
static void LUA_PRESERVE_NONE op_BitOp(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    try {
        if (ins.op == Op::BNot) {
            const auto vu = static_cast<std::uint64_t>(lua_to_i64_exact(regs[ins.b].as_num()));
            regs[ins.a].set_num(static_cast<double>(static_cast<std::int64_t>(~vu)));
        } else {
            const auto lu = static_cast<std::uint64_t>(lua_to_i64_exact(regs[ins.b].as_num()));
            const std::int64_t ri = lua_to_i64_exact(regs[ins.c].as_num());
            const auto ru = static_cast<std::uint64_t>(ri);
            std::uint64_t res = 0;
            switch (ins.op) {
                case Op::BAnd: res = lu & ru; break;
                case Op::BOr:  res = lu | ru; break;
                case Op::BXor: res = lu ^ ru; break;
                case Op::Shl:
                    if (ri >= 0) res = (ri >= 64) ? 0ULL : (lu << static_cast<unsigned>(ri));
                    else { const std::uint64_t sh = 0ULL - ru; res = (sh >= 64) ? 0ULL : (lu >> static_cast<unsigned>(sh)); }
                    break;
                case Op::Shr:
                    if (ri >= 0) res = (ri >= 64) ? 0ULL : (lu >> static_cast<unsigned>(ri));
                    else { const std::uint64_t sh = 0ULL - ru; res = (sh >= 64) ? 0ULL : (lu << static_cast<unsigned>(sh)); }
                    break;
                default: break;
            }
            regs[ins.a].set_num(static_cast<double>(static_cast<std::int64_t>(res)));
        }
    } catch (...) {
        st->sync_steps(steps_rem);
        throw;
    }
    LUA_NEXT();
}
static void LUA_PRESERVE_NONE op_Concat(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    if (regs[ins.b].is_str() && ins.a == ins.b && ins.a < 64 &&
        ((st->owned_str_mask >> ins.a) & 1ULL) != 0ULL) [[likely]] {
        auto* dst = const_cast<std::string*>(regs[ins.b].as_str_ptr_unchecked());
        const std::size_t before = dst->size();
        if (ins.c == ins.a) {
            dst->reserve(before * 2);
            dst->append(dst->data(), before);
        } else {
            lua_append_val(*dst, regs[ins.c]);
        }
        const std::size_t added = dst->size() - before;
        if (added > 0) {
            st->sync_steps(steps_rem);
            st->lim->tick(added);
            steps_rem = st->reload_steps();
        }
    } else {
        std::string s;
        lua_append_val(s, regs[ins.b]);
        lua_append_val(s, regs[ins.c]);
        st->sync_steps(steps_rem);
        st->lim->tick(s.size());
        steps_rem = st->reload_steps();
        regs[ins.a].set_str(st->arena->new_string(std::move(s)));
        lua_set_owned(st, ins.a);
    }
    LUA_NEXT();
}
static void LUA_PRESERVE_NONE op_AddK(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const LuaVal lb = regs[ins.b];
    const LuaVal kc = consts[ins.c];
    if (LuaVal::both_int(lb, kc)) [[likely]] {
        std::int32_t r;
        if (!__builtin_add_overflow(lb.as_int_unchecked(), kc.as_int_unchecked(), &r)) [[likely]] {
            regs[ins.a].set_int(r);
            LUA_NEXT();
        }
        regs[ins.a].set_num_fast(static_cast<double>(lb.as_int_unchecked()) + static_cast<double>(kc.as_int_unchecked()));
        LUA_NEXT();
    }
    if (lb.is_num()) [[likely]] {
        regs[ins.a].set_num(lb.as_num_unchecked() + kc.as_num_unchecked());
        LUA_NEXT();
    }
    LUA_MUSTTAIL return op_Arith_slow(ip, regs, consts, steps_rem, ins_raw, st);
}
static void LUA_PRESERVE_NONE op_SubK(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const LuaVal lb = regs[ins.b];
    const LuaVal kc = consts[ins.c];
    if (LuaVal::both_int(lb, kc)) [[likely]] {
        std::int32_t r;
        if (!__builtin_sub_overflow(lb.as_int_unchecked(), kc.as_int_unchecked(), &r)) [[likely]] {
            regs[ins.a].set_int(r);
            LUA_NEXT();
        }
        regs[ins.a].set_num_fast(static_cast<double>(lb.as_int_unchecked()) - static_cast<double>(kc.as_int_unchecked()));
        LUA_NEXT();
    }
    if (lb.is_num()) [[likely]] {
        regs[ins.a].set_num(lb.as_num_unchecked() - kc.as_num_unchecked());
        LUA_NEXT();
    }
    LUA_MUSTTAIL return op_Arith_slow(ip, regs, consts, steps_rem, ins_raw, st);
}
static void LUA_PRESERVE_NONE op_MulK(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const LuaVal lb = regs[ins.b];
    const LuaVal kc = consts[ins.c];
    if (LuaVal::both_int(lb, kc)) [[likely]] {
        std::int32_t r;
        if (!__builtin_mul_overflow(lb.as_int_unchecked(), kc.as_int_unchecked(), &r)) [[likely]] {
            regs[ins.a].set_int(r);
            LUA_NEXT();
        }
        regs[ins.a].set_num_fast(static_cast<double>(lb.as_int_unchecked()) * static_cast<double>(kc.as_int_unchecked()));
        LUA_NEXT();
    }
    if (lb.is_num()) [[likely]] {
        regs[ins.a].set_num(lb.as_num_unchecked() * kc.as_num_unchecked());
        LUA_NEXT();
    }
    LUA_MUSTTAIL return op_Arith_slow(ip, regs, consts, steps_rem, ins_raw, st);
}
static void LUA_PRESERVE_NONE op_ModK(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const LuaVal lb = regs[ins.b];
    const FastModK fm = st->fastmod[ins.c];
    if (lb.is_int() && fm.d != 0) [[likely]] {
        const std::int32_t li = lb.as_int_unchecked();
        if (li >= 0) [[likely]] {
            __extension__ using u128 = unsigned __int128;
            const std::uint64_t lowbits = fm.c * static_cast<std::uint64_t>(static_cast<std::uint32_t>(li));
            const auto rem = static_cast<std::int32_t>((static_cast<u128>(lowbits) * fm.d) >> 64);
            regs[ins.a].set_int(rem);
            LUA_NEXT();
        }
    }
    LUA_MUSTTAIL return op_Arith_slow(ip, regs, consts, steps_rem, ins_raw, st);
}
static void LUA_PRESERVE_NONE op_AddImm(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const LuaVal lb = regs[ins.b];
    const std::int32_t imm = static_cast<std::int16_t>(ins.c);
    if (lb.is_int()) [[likely]] {
        std::int32_t r;
        if (!__builtin_add_overflow(lb.as_int_unchecked(), imm, &r)) [[likely]] {
            regs[ins.a].set_int(r);
            LUA_NEXT();
        }
        regs[ins.a].set_num_fast(static_cast<double>(lb.as_int_unchecked()) + static_cast<double>(imm));
        LUA_NEXT();
    }
    if (lb.is_num()) [[likely]] {
        regs[ins.a].set_num(lb.as_num_unchecked() + static_cast<double>(imm));
        LUA_NEXT();
    }
    LUA_MUSTTAIL return op_Arith_slow(ip, regs, consts, steps_rem, ins_raw, st);
}
static void LUA_PRESERVE_NONE op_SubImm(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const LuaVal lb = regs[ins.b];
    const std::int32_t imm = static_cast<std::int16_t>(ins.c);
    if (lb.is_int()) [[likely]] {
        std::int32_t r;
        if (!__builtin_sub_overflow(lb.as_int_unchecked(), imm, &r)) [[likely]] {
            regs[ins.a].set_int(r);
            LUA_NEXT();
        }
        regs[ins.a].set_num_fast(static_cast<double>(lb.as_int_unchecked()) - static_cast<double>(imm));
        LUA_NEXT();
    }
    if (lb.is_num()) [[likely]] {
        regs[ins.a].set_num(lb.as_num_unchecked() - static_cast<double>(imm));
        LUA_NEXT();
    }
    LUA_MUSTTAIL return op_Arith_slow(ip, regs, consts, steps_rem, ins_raw, st);
}
static void LUA_PRESERVE_NONE op_MulImm(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const LuaVal lb = regs[ins.b];
    const std::int32_t imm = static_cast<std::int16_t>(ins.c);
    if (lb.is_int()) [[likely]] {
        std::int32_t r;
        if (!__builtin_mul_overflow(lb.as_int_unchecked(), imm, &r)) [[likely]] {
            regs[ins.a].set_int(r);
            LUA_NEXT();
        }
        regs[ins.a].set_num_fast(static_cast<double>(lb.as_int_unchecked()) * static_cast<double>(imm));
        LUA_NEXT();
    }
    if (lb.is_num()) [[likely]] {
        regs[ins.a].set_num(lb.as_num_unchecked() * static_cast<double>(imm));
        LUA_NEXT();
    }
    LUA_MUSTTAIL return op_Arith_slow(ip, regs, consts, steps_rem, ins_raw, st);
}
static void LUA_PRESERVE_NONE op_Not(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    regs[ins.a].set_bool(!regs[ins.b].truthy());
    LUA_NEXT();
}
static void LUA_PRESERVE_NONE op_Neg(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const LuaVal lb = regs[ins.b];
    if (lb.is_int()) [[likely]] {
        const std::int32_t iv = lb.as_int_unchecked();
        if (iv != 0 && iv != std::numeric_limits<std::int32_t>::min()) [[likely]] {
            regs[ins.a].set_int(-iv);
            LUA_NEXT();
        }
    }
    if (lb.is_num()) [[likely]] {
        regs[ins.a].set_num(-lb.as_num_unchecked());
        LUA_NEXT();
    }
    LUA_MUSTTAIL return op_Neg_slow(ip, regs, consts, steps_rem, ins_raw, st);
}
static void LUA_PRESERVE_NONE op_Len(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const LuaVal v = regs[ins.b];
    if (v.is_table()) [[likely]] {
        regs[ins.a].set_int(static_cast<std::int32_t>(v.as_table_unchecked()->array_len()));
        LUA_NEXT();
    }
    if (v.is_str()) {
        regs[ins.a].set_int(static_cast<std::int32_t>(v.as_str_unchecked().size()));
        LUA_NEXT();
    }
    LUA_MUSTTAIL return op_Len_slow(ip, regs, consts, steps_rem, ins_raw, st);
}
static void LUA_PRESERVE_NONE op_Eq(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const LuaVal lb = regs[ins.b];
    const LuaVal rc = regs[ins.c];
    if (LuaVal::both_int(lb, rc)) [[likely]] {
        regs[ins.a].set_bool(lb.raw_bits() == rc.raw_bits());
        LUA_NEXT();
    }
    LUA_MUSTTAIL return op_Eq_slow(ip, regs, consts, steps_rem, ins_raw, st);
}
static void LUA_PRESERVE_NONE op_Neq(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const LuaVal lb = regs[ins.b];
    const LuaVal rc = regs[ins.c];
    if (LuaVal::both_int(lb, rc)) [[likely]] {
        regs[ins.a].set_bool(lb.raw_bits() != rc.raw_bits());
        LUA_NEXT();
    }
    LUA_MUSTTAIL return op_Eq_slow(ip, regs, consts, steps_rem, ins_raw, st);
}
static void LUA_PRESERVE_NONE op_Lt(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const LuaVal lb = regs[ins.b];
    const LuaVal rc = regs[ins.c];
    if (LuaVal::both_int(lb, rc)) [[likely]] {
        regs[ins.a].set_bool(lb.as_int_unchecked() < rc.as_int_unchecked());
        LUA_NEXT();
    }
    if (lb.is_num() && rc.is_num()) [[likely]] {
        regs[ins.a].set_bool(lb.as_num_unchecked() < rc.as_num_unchecked());
        LUA_NEXT();
    }
    LUA_MUSTTAIL return op_Cmp_slow(ip, regs, consts, steps_rem, ins_raw, st);
}
static void LUA_PRESERVE_NONE op_Le(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const LuaVal lb = regs[ins.b];
    const LuaVal rc = regs[ins.c];
    if (LuaVal::both_int(lb, rc)) [[likely]] {
        regs[ins.a].set_bool(lb.as_int_unchecked() <= rc.as_int_unchecked());
        LUA_NEXT();
    }
    if (lb.is_num() && rc.is_num()) [[likely]] {
        regs[ins.a].set_bool(lb.as_num_unchecked() <= rc.as_num_unchecked());
        LUA_NEXT();
    }
    LUA_MUSTTAIL return op_Cmp_slow(ip, regs, consts, steps_rem, ins_raw, st);
}
static void LUA_PRESERVE_NONE op_Gt(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const LuaVal lb = regs[ins.b];
    const LuaVal rc = regs[ins.c];
    if (LuaVal::both_int(lb, rc)) [[likely]] {
        regs[ins.a].set_bool(lb.as_int_unchecked() > rc.as_int_unchecked());
        LUA_NEXT();
    }
    if (lb.is_num() && rc.is_num()) [[likely]] {
        regs[ins.a].set_bool(lb.as_num_unchecked() > rc.as_num_unchecked());
        LUA_NEXT();
    }
    LUA_MUSTTAIL return op_Cmp_slow(ip, regs, consts, steps_rem, ins_raw, st);
}
static void LUA_PRESERVE_NONE op_Ge(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const LuaVal lb = regs[ins.b];
    const LuaVal rc = regs[ins.c];
    if (LuaVal::both_int(lb, rc)) [[likely]] {
        regs[ins.a].set_bool(lb.as_int_unchecked() >= rc.as_int_unchecked());
        LUA_NEXT();
    }
    if (lb.is_num() && rc.is_num()) [[likely]] {
        regs[ins.a].set_bool(lb.as_num_unchecked() >= rc.as_num_unchecked());
        LUA_NEXT();
    }
    LUA_MUSTTAIL return op_Cmp_slow(ip, regs, consts, steps_rem, ins_raw, st);
}
static void LUA_PRESERVE_NONE op_EqK(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const LuaVal lb = regs[ins.b];
    const LuaVal kc = consts[ins.c];
    if (LuaVal::both_int(lb, kc)) [[likely]] {
        regs[ins.a].set_bool(lb.raw_bits() == kc.raw_bits());
        LUA_NEXT();
    }
    LUA_MUSTTAIL return op_Eq_slow(ip, regs, consts, steps_rem, ins_raw, st);
}
static void LUA_PRESERVE_NONE op_Jmp(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const std::int32_t off = ins.sbx();
    ip += off;
    if (off < 0) {
        steps_rem -= static_cast<std::ptrdiff_t>(-off);
        if (steps_rem <= 0) [[unlikely]] {
            LUA_MUSTTAIL return op_StepCheck_slow(ip, regs, consts, steps_rem, ins_raw, st);
        }
    }
    LUA_NEXT();
}
static void LUA_PRESERVE_NONE op_JmpFalse(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    if (!regs[ins.a].truthy()) {
        const std::int32_t off = ins.sbx();
        ip += off;
        if (off < 0) {
            steps_rem -= static_cast<std::ptrdiff_t>(-off);
            if (steps_rem <= 0) [[unlikely]] {
                LUA_MUSTTAIL return op_StepCheck_slow(ip, regs, consts, steps_rem, ins_raw, st);
            }
        }
    }
    LUA_NEXT();
}
static void LUA_PRESERVE_NONE op_JmpTrue(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    if (regs[ins.a].truthy()) {
        const std::int32_t off = ins.sbx();
        ip += off;
        if (off < 0) {
            steps_rem -= static_cast<std::ptrdiff_t>(-off);
            if (steps_rem <= 0) [[unlikely]] {
                LUA_MUSTTAIL return op_StepCheck_slow(ip, regs, consts, steps_rem, ins_raw, st);
            }
        }
    }
    LUA_NEXT();
}
static void LUA_PRESERVE_NONE op_ForPrep(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const LuaVal r0 = regs[ins.a];
    const LuaVal r1 = regs[ins.a + 1];
    const LuaVal r2 = regs[ins.a + 2];
    if (LuaVal::both_int(r0, r1) && r2.is_int()) [[likely]] {
        const std::int32_t ic = r0.as_int_unchecked();
        const std::int32_t is = r1.as_int_unchecked();
        const std::int32_t ist = r2.as_int_unchecked();
        if (ist == 0) [[unlikely]] {
            LUA_MUSTTAIL return op_ForPrep_slow(ip, regs, consts, steps_rem, ins_raw, st);
        }
        if ((ist > 0 && ic <= is) || (ist < 0 && ic >= is)) [[likely]] {
            if (ins.flags == 0) regs[ins.a + 3] = r0;
        } else {
            ip += ins.sbx();
        }
        LUA_NEXT();
    }
    LUA_MUSTTAIL return op_ForPrep_slow(ip, regs, consts, steps_rem, ins_raw, st);
}
static void LUA_PRESERVE_NONE op_ForLoop(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const LuaVal r0 = regs[ins.a];
    const LuaVal r1 = regs[ins.a + 1];
    const LuaVal r2 = regs[ins.a + 2];
    if (LuaVal::both_int(r0, r1) && r2.is_int()) [[likely]] {
        const std::int32_t cur = r0.as_int_unchecked();
        const std::int32_t stop = r1.as_int_unchecked();
        const std::int32_t step = r2.as_int_unchecked();
        std::int32_t next;
        if (!__builtin_add_overflow(cur, step, &next)) [[likely]] {
            const LuaVal nv = LuaVal::from_int(next);
            regs[ins.a] = nv;
            if ((step > 0) ? (next <= stop) : (next >= stop)) [[likely]] {
                regs[ins.a + 3] = nv;
                const std::int32_t off = ins.sbx();
                ip += off;
                steps_rem -= (static_cast<std::ptrdiff_t>(-off) + 1);
                if (steps_rem <= 0) [[unlikely]] {
                    LUA_MUSTTAIL return op_StepCheck_slow(ip, regs, consts, steps_rem, ins_raw, st);
                }
            }
            LUA_NEXT();
        }
    }
    LUA_MUSTTAIL return op_ForLoop_slow(ip, regs, consts, steps_rem, ins_raw, st);
}
static void LUA_PRESERVE_NONE op_ForLoop1(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const LuaVal r0 = regs[ins.a];
    const LuaVal r1 = regs[ins.a + 1];
    if (LuaVal::both_int(r0, r1)) [[likely]] {
        const std::int32_t cur = r0.as_int_unchecked();
        const std::int32_t stop = r1.as_int_unchecked();
        if (cur < stop) [[likely]] {
            const LuaVal nv = LuaVal::from_int(cur + 1);
            regs[ins.a] = nv;
            regs[ins.a + 3] = nv;
            const std::int32_t off = ins.sbx();
            ip += off;
            steps_rem -= (static_cast<std::ptrdiff_t>(-off) + 1);
            if (steps_rem <= 0) [[unlikely]] {
                LUA_MUSTTAIL return op_StepCheck_slow(ip, regs, consts, steps_rem, ins_raw, st);
            }
        }
        LUA_NEXT();
    }
    LUA_MUSTTAIL return op_ForLoop1_slow(ip, regs, consts, steps_rem, ins_raw, st);
}
static void LUA_PRESERVE_NONE op_ForLoop1Fast(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const LuaVal r0 = regs[ins.a];
    const LuaVal r1 = regs[ins.a + 1];
    if (LuaVal::both_int(r0, r1)) [[likely]] {
        const std::int32_t cur = r0.as_int_unchecked();
        const std::int32_t stop = r1.as_int_unchecked();
        if (cur < stop) [[likely]] {
            regs[ins.a].set_int(cur + 1);
            const std::int32_t off = ins.sbx();
            ip += off;
            steps_rem -= (static_cast<std::ptrdiff_t>(-off) + 1);
            if (steps_rem <= 0) [[unlikely]] {
                LUA_MUSTTAIL return op_StepCheck_slow(ip, regs, consts, steps_rem, ins_raw, st);
            }
        }
        LUA_NEXT();
    }
    LUA_MUSTTAIL return op_ForLoop1_slow(ip, regs, consts, steps_rem, ins_raw, st);
}
static void LUA_PRESERVE_NONE op_TForCall(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    st->owned_str_mask = 0;
    const LuaVal iter_v = regs[ins.a];
    if (iter_v.is_fn()) [[likely]] {
        const LuaFn* ifn = iter_v.as_fn_unchecked();
        if (ifn->native_kind == 1 && regs[ins.a + 1].is_table() && regs[ins.a + 2].is_num()) [[likely]] {
            const double next_i = regs[ins.a + 2].as_num_unchecked() + 1.0;
            const LuaTable* t = regs[ins.a + 1].as_table_unchecked();
            LuaVal v;
            if (next_i >= 1.0 && next_i <= static_cast<double>(t->array_part.size()) &&
                std::floor(next_i) == next_i) [[likely]] {
                v = t->array_part[static_cast<std::size_t>(next_i) - 1];
            } else {
                v = t->rawget(LuaVal{next_i});
            }
            if (v.is_nil()) {
                ip += ins.sbx();
            } else {
                const LuaVal kv = (next_i >= 1.0 && next_i <= 2147483647.0 && std::floor(next_i) == next_i)
                    ? LuaVal::from_int(static_cast<std::int32_t>(next_i))
                    : LuaVal{next_i};
                regs[ins.a + 2] = kv;
                if (ins.flags >= 1) regs[ins.a + 3] = kv;
                if (ins.flags >= 2) regs[ins.a + 4] = v;
                for (std::uint8_t vi = 2; vi < ins.flags; ++vi) regs[ins.a + 3 + vi].set_nil();
            }
            steps_rem -= 2;
            if (steps_rem <= 0) [[unlikely]] {
                LUA_MUSTTAIL return op_StepCheck_slow(ip, regs, consts, steps_rem, ins_raw, st);
            }
            LUA_NEXT();
        }
        if (ifn->native_kind == 2 && regs[ins.a + 1].is_table()) [[likely]] {
            const auto [k, v] = regs[ins.a + 1].as_table_unchecked()->next_pair(regs[ins.a + 2]);
            if (k.is_nil()) {
                ip += ins.sbx();
            } else {
                regs[ins.a + 2] = k;
                if (ins.flags >= 1) regs[ins.a + 3] = k;
                if (ins.flags >= 2) regs[ins.a + 4] = v;
                for (std::uint8_t vi = 2; vi < ins.flags; ++vi) regs[ins.a + 3 + vi].set_nil();
            }
            steps_rem -= 3;
            if (steps_rem <= 0) [[unlikely]] {
                LUA_MUSTTAIL return op_StepCheck_slow(ip, regs, consts, steps_rem, ins_raw, st);
            }
            LUA_NEXT();
        }
    }
    {
        st->cf->ret_ip = ip;
        st->sync_steps(steps_rem);
        std::array<LuaVal, 2> ia = {regs[ins.a + 1], regs[ins.a + 2]};
        auto res = invoke_lua(iter_v, ia, *st->lim, *st->globals);
        steps_rem = st->reload_steps();
        st->refresh_stack_ptrs();
        regs = st->cf->regs;
        if (res.empty() || res[0].is_nil()) {
            ip += ins.sbx();
        } else {
            regs[ins.a + 2] = res[0];
            for (std::uint8_t vi = 0; vi < ins.flags; ++vi) {
                regs[ins.a + 3 + vi] = (vi < res.size()) ? res[vi] : LuaVal{};
            }
        }
    }
    LUA_NEXT();
}
static void LUA_PRESERVE_NONE op_Closure(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const LuaProto* sub = st->pr->sub_protos[ins.b].get();
    LuaFn* fn = st->arena->new_fn(sub, nullptr);
    fn->fast_leaf_call1 = (sub->num_boxes == 0 && !sub->is_vararg && sub->num_params == 1) ? 1u : 0u;
    if (!sub->upval_descs.empty()) {
        fn->upvals.reserve(sub->upval_descs.size());
        for (const auto& ud : sub->upval_descs) {
            fn->upvals.push_back(ud.from_box ? st->cf->boxes[ud.idx] : st->cf->fn->upvals[ud.idx]);
        }
    }
    regs[ins.a].set_fn(fn);
    LUA_NEXT();
}
static void LUA_PRESERVE_NONE op_Vararg(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    st->owned_str_mask = 0;
    const std::size_t vn = st->cf->varargs.size();
    if (ins.b == kMulti) {
        st->ensure_stack(st->cf->base + ins.a + vn + 4);
        regs = st->cf->regs;
        for (std::size_t i = 0; i < vn; ++i) regs[ins.a + i] = st->cf->varargs[i];
        st->cf->open_top = st->cf->base + ins.a + vn;
    } else {
        for (std::uint16_t i = 0; i < ins.b; ++i) {
            regs[ins.a + i] = (i < vn) ? st->cf->varargs[i] : LuaVal{};
        }
    }
    LUA_NEXT();
}
static void LUA_PRESERVE_NONE op_MethodPrep(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    lua_clear_owned(st, ins.a);
    lua_clear_owned(st, static_cast<std::uint16_t>(ins.a + 1));
    lua_clear_owned(st, ins.b);
    const LuaVal recv = regs[ins.b];
    regs[ins.a + 1] = recv;
    if (recv.is_table()) [[likely]] {
        const auto& t = *recv.as_table_unchecked();
        if (!t.metatable) [[likely]] {
            regs[ins.a] = t.rawget_sv(st->pr->names[ins.c]);
            LUA_NEXT();
        }
    } else if (recv.is_str()) [[likely]] {
        const LuaVal slib = st->globals->get("string");
        if (slib.is_table() && !slib.as_table_unchecked()->metatable) [[likely]] {
            regs[ins.a] = slib.as_table_unchecked()->rawget_sv(st->pr->names[ins.c]);
            LUA_NEXT();
        }
    }
    st->cf->ret_ip = ip;
    st->sync_steps(steps_rem);
    const LuaVal val = table_get_sv(recv, st->pr->names[ins.c], *st->lim, *st->globals);
    steps_rem = st->reload_steps();
    st->refresh_stack_ptrs();
    regs = st->cf->regs;
    regs[ins.a] = val;
    LUA_NEXT();
}
static void LUA_PRESERVE_NONE op_Call(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const LuaVal callee = regs[ins.a];
    if (!callee.is_fn() || ins.b == kMulti) [[unlikely]] {
        LUA_MUSTTAIL return op_Call_slow(ip, regs, consts, steps_rem, ins_raw, st);
    }
    const LuaFn* fn = callee.as_fn_unchecked();
    VmFrame* cf = st->cf;
    VmFrame* nf = cf + 1;
    const LuaProto* cpr = fn->proto;
    if (fn->native || nf >= st->frames_limit || steps_rem <= 4 ||
        cpr->num_boxes != 0 || cpr->is_vararg || ins.b != cpr->num_params) [[unlikely]] {
        LUA_MUSTTAIL return op_Call_slow(ip, regs, consts, steps_rem, ins_raw, st);
    }
    LuaVal* new_regs = regs + ins.a + 1;
    LuaVal* need_hw = new_regs + cpr->max_regs + 4;
    if (need_hw > st->stack_end) [[unlikely]] {
        LUA_MUSTTAIL return op_Call_slow(ip, regs, consts, steps_rem, ins_raw, st);
    }
    if (st->owned_str_mask != 0ULL) [[unlikely]] {
        LUA_MUSTTAIL return op_Call_slow(ip, regs, consts, steps_rem, ins_raw, st);
    }
    steps_rem -= 4;
    cf->ret_ip = ip;
    cf->owned_str_mask = 0;
    if (nf > st->max_cf_used) st->max_cf_used = nf;
    if (need_hw > st->high_water_ptr) st->high_water_ptr = need_hw;
    const std::size_t new_base = cf->base + ins.a + 1;
    const LuaVal* cconsts = cpr->consts.data();
    nf->proto = cpr;
    nf->fn = fn;
    nf->regs = new_regs;
    nf->consts = cconsts;
    nf->base = new_base;
    nf->ret_slot = ins.a;
    nf->want_res = ins.c;
    nf->fast_ret1 = (ins.c == 1) ? 1u : 0u;
    nf->open_top = new_base;
    st->cf = nf;
    st->pr = cpr;
    st->fastmod = cpr->const_fastmod.data();
    ip = cpr->threaded.data();
    consts = cconsts;
    regs = new_regs;
    LUA_NEXT();
}
static void LUA_PRESERVE_NONE op_Call1(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const LuaVal callee = regs[ins.b];
    const LuaVal arg0 = regs[ins.c];
    if (!callee.is_fn() || st->owned_str_mask != 0ULL) [[unlikely]] {
        LUA_MUSTTAIL return op_Call1_slow(ip, regs, consts, steps_rem, ins_raw, st);
    }
    const LuaFn* fn = callee.as_fn_unchecked();
    VmFrame* cf = st->cf;
    VmFrame* nf = cf + 1;
    if (!fn->fast_leaf_call1 || nf >= st->frames_limit || steps_rem <= 4) [[unlikely]] {
        LUA_MUSTTAIL return op_Call1_slow(ip, regs, consts, steps_rem, ins_raw, st);
    }
    const LuaProto* cpr = fn->proto;
    LuaVal* new_regs = regs + st->pr->max_regs;
    LuaVal* need_hw = new_regs + cpr->max_regs + 4;
    if (need_hw > st->stack_end) [[unlikely]] {
        LUA_MUSTTAIL return op_Call1_slow(ip, regs, consts, steps_rem, ins_raw, st);
    }
    steps_rem -= 4;
    cf->ret_ip = ip;
    cf->owned_str_mask = 0;
    if (nf > st->max_cf_used) st->max_cf_used = nf;
    if (need_hw > st->high_water_ptr) st->high_water_ptr = need_hw;
    const std::size_t new_base = cf->base + st->pr->max_regs;
    const LuaVal* cconsts = cpr->consts.data();
    nf->proto = cpr;
    nf->fn = fn;
    nf->regs = new_regs;
    nf->consts = cconsts;
    nf->base = new_base;
    nf->ret_slot = ins.a;
    nf->want_res = 1;
    nf->fast_ret1 = 1;
    nf->open_top = new_base;
    new_regs[0] = arg0;
    st->cf = nf;
    st->pr = cpr;
    st->fastmod = cpr->const_fastmod.data();
    ip = cpr->threaded.data();
    consts = cconsts;
    regs = new_regs;
    LUA_NEXT();
}
static void LUA_PRESERVE_NONE op_JmpNeqK(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const LuaVal la = regs[ins.a];
    const LuaVal kb = consts[ins.b];
    if (LuaVal::both_int(la, kb)) [[likely]] {
        if (la.raw_bits() != kb.raw_bits()) ip += static_cast<std::int16_t>(ins.c);
        LUA_NEXT();
    }
    LUA_MUSTTAIL return op_JmpNeqK_slow(ip, regs, consts, steps_rem, ins_raw, st);
}
static void LUA_PRESERVE_NONE op_JmpNeqImm(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const LuaVal la = regs[ins.a];
    const std::int32_t imm = static_cast<std::int16_t>(ins.b);
    if (la.is_int()) [[likely]] {
        if (la.as_int_unchecked() != imm) ip += static_cast<std::int16_t>(ins.c);
        LUA_NEXT();
    }
    if (!lua_eq(la, LuaVal::from_int(imm))) ip += static_cast<std::int16_t>(ins.c);
    LUA_NEXT();
}
static void LUA_PRESERVE_NONE op_JmpEqImm(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const LuaVal la = regs[ins.a];
    const std::int32_t imm = static_cast<std::int16_t>(ins.b);
    if (la.is_int()) [[likely]] {
        if (la.as_int_unchecked() == imm) [[unlikely]] ip += static_cast<std::int16_t>(ins.c);
        LUA_NEXT();
    }
    if (lua_eq(la, LuaVal::from_int(imm))) ip += static_cast<std::int16_t>(ins.c);
    LUA_NEXT();
}
static void LUA_PRESERVE_NONE op_JmpModNeq0(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    const LuaVal la = regs[ins.a];
    const std::uint64_t fmc = st->fastmod[ins.b].c;
    const std::uint64_t u = la.raw_bits() - LuaVal::kTagInt;
    if (u < 0x80000000ULL && fmc != 0ULL) [[likely]] {
        if ((fmc * u) >= fmc) {
            ip += static_cast<std::int16_t>(ins.c);
        }
        LUA_NEXT();
    }
    LUA_MUSTTAIL return op_JmpModNeq0_slow(ip, regs, consts, steps_rem, ins_raw, st);
}
static void LUA_PRESERVE_NONE op_RetAddImm(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    VmFrame* cf = st->cf;
    const LuaVal la = regs[ins.a];
    if (cf->fast_ret1 && la.is_int()) [[likely]] {
        std::int32_t r;
        const std::int32_t imm = static_cast<std::int16_t>(ins.b);
        if (!__builtin_add_overflow(la.as_int_unchecked(), imm, &r)) [[likely]] {
            VmFrame* caller = cf - 1;
            LuaVal* cregs = caller->regs;
            const std::uint64_t cmask = caller->owned_str_mask;
            st->owned_str_mask = cmask;
            if (cmask != 0ULL) [[unlikely]] {
                if (cf->ret_slot < 64) st->owned_str_mask = cmask & ~(1ULL << cf->ret_slot);
            }
            cregs[cf->ret_slot].set_int(r);
            const LuaProto* caller_pr = caller->proto;
            st->cf = caller;
            st->pr = caller_pr;
            st->fastmod = caller_pr->const_fastmod.data();
            ip = caller->ret_ip;
            consts = caller->consts;
            regs = cregs;
            LUA_NEXT();
        }
    }
    LUA_MUSTTAIL return op_RetArithImm_slow(ip, regs, consts, steps_rem, ins_raw, st);
}
static void LUA_PRESERVE_NONE op_RetMulImm(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    VmFrame* cf = st->cf;
    const LuaVal la = regs[ins.a];
    if (cf->fast_ret1 && la.is_int()) [[likely]] {
        std::int32_t r;
        const std::int32_t imm = static_cast<std::int16_t>(ins.b);
        if (!__builtin_mul_overflow(la.as_int_unchecked(), imm, &r)) [[likely]] {
            VmFrame* caller = cf - 1;
            LuaVal* cregs = caller->regs;
            const std::uint64_t cmask = caller->owned_str_mask;
            st->owned_str_mask = cmask;
            if (cmask != 0ULL) [[unlikely]] {
                if (cf->ret_slot < 64) st->owned_str_mask = cmask & ~(1ULL << cf->ret_slot);
            }
            cregs[cf->ret_slot].set_int(r);
            const LuaProto* caller_pr = caller->proto;
            st->cf = caller;
            st->pr = caller_pr;
            st->fastmod = caller_pr->const_fastmod.data();
            ip = caller->ret_ip;
            consts = caller->consts;
            regs = cregs;
            LUA_NEXT();
        }
    }
    LUA_MUSTTAIL return op_RetArithImm_slow(ip, regs, consts, steps_rem, ins_raw, st);
}
static void LUA_PRESERVE_NONE op_Return(LUA_DISPATCH_ARGS) {
    const Instr ins = std::bit_cast<Instr>(ins_raw);
    VmFrame* cf = st->cf;
    if (cf->fast_ret1 == 0 || ins.b != 1) [[unlikely]] {
        LUA_MUSTTAIL return op_Return_slow(ip, regs, consts, steps_rem, ins_raw, st);
    }
    VmFrame* caller = cf - 1;
    LuaVal* cregs = caller->regs;
    const std::uint64_t cmask = caller->owned_str_mask;
    st->owned_str_mask = cmask;
    if (cmask != 0ULL) [[unlikely]] {
        if (cf->ret_slot < 64) st->owned_str_mask = cmask & ~(1ULL << cf->ret_slot);
    }
    cregs[cf->ret_slot] = regs[ins.a];
    const LuaProto* caller_pr = caller->proto;
    st->cf = caller;
    st->pr = caller_pr;
    st->fastmod = caller_pr->const_fastmod.data();
    ip = caller->ret_ip;
    consts = caller->consts;
    regs = cregs;
    LUA_NEXT();
}

const LuaOpHandler kLuaOpTable[static_cast<std::size_t>(Op::Return) + 1] = {
    &op_LoadNil, &op_LoadBool, &op_LoadK, &op_Move,
    &op_GetGlobal, &op_SetGlobal,
    &op_NewBox, &op_LoadBox, &op_StoreBox, &op_GetUpval, &op_SetUpval,
    &op_NewTable, &op_GetTable, &op_GetTableAdd, &op_GetField, &op_SetTable, &op_SetField, &op_SetList,
    &op_Add, &op_Sub, &op_Mul, &op_Div, &op_IDiv, &op_Mod, &op_Pow,
    &op_BitOp, &op_BitOp, &op_BitOp, &op_BitOp, &op_BitOp, &op_Concat,
    &op_AddK, &op_SubK, &op_MulK, &op_ModK,
    &op_AddImm, &op_SubImm, &op_MulImm,
    &op_Not, &op_Neg, &op_BitOp, &op_Len,
    &op_Eq, &op_Neq, &op_Lt, &op_Le, &op_Gt, &op_Ge, &op_EqK,
    &op_Jmp, &op_JmpFalse, &op_JmpTrue, &op_JmpFalse, &op_JmpTrue,
    &op_ForPrep, &op_ForLoop, &op_ForLoop1, &op_ForLoop1Fast, &op_TForCall,
    &op_Closure, &op_Vararg, &op_MethodPrep, &op_Call, &op_Call1,
    &op_JmpNeqK, &op_JmpNeqImm, &op_JmpEqImm, &op_JmpModNeq0, &op_RetAddImm, &op_RetMulImm, &op_Return,
};
static_assert(std::size(kLuaOpTable) == 71);

const LuaOpHandler* lua_op_table() noexcept {
    return kLuaOpTable;
}

#undef LUA_DISPATCH_ARGS
#undef LUA_NEXT
#undef LUA_MUSTTAIL

template <bool SingleResult>
std::conditional_t<SingleResult, LuaVal, std::vector<LuaVal>> vm_execute_impl(
    const LuaFn* entry_fn,
    std::span<const LuaVal> entry_args,
    LuaLimits& lim,
    LuaGlobals& globals,
    VmStackPool* pool_hint = nullptr) {
    VmStackPool& pool = pool_hint ? *pool_hint : tls_lua_runtime().pool;
    const std::size_t entry_base = pool.active_top;
    const std::size_t entry_fp = pool.active_fp;

    LuaVmState st{};
    st.pool = &pool;
    st.arena = &globals.arena;
    st.lim = &lim;
    st.globals = &globals;
    st.frames_base = pool.frames.data();
    st.entry_cf = st.frames_base + entry_fp;
    st.max_cf_used = st.entry_cf;
    st.stack_base = pool.stack.data();
    st.stack_end = st.stack_base + pool.stack.size();
    st.high_water_ptr = st.stack_base + entry_base;

    std::vector<LuaVal> multi_out;
    if constexpr (!SingleResult) st.ret_multi = &multi_out;

    struct StackGuard {
        VmStackPool& p;
        std::size_t prev_top;
        std::size_t prev_fp;
        LuaVmState& st_ref;
        std::size_t& depth;
        std::size_t start_depth;
        ~StackGuard() {
            const std::size_t limit = std::min(st_ref.high_water_count(), p.stack.size());
            if (limit > prev_top) {
                std::fill_n(p.stack.data() + prev_top, limit - prev_top, LuaVal{});
            }
            const std::size_t max_fp = static_cast<std::size_t>(st_ref.max_cf_used - st_ref.frames_base);
            for (std::size_t f = prev_fp; f <= max_fp && f < p.frames.size(); ++f) {
                if (!p.frames[f].boxes.empty()) p.frames[f].boxes.clear();
                if (!p.frames[f].varargs.empty()) p.frames[f].varargs.clear();
            }
            p.active_top = prev_top;
            p.active_fp = prev_fp;
            depth = start_depth;
        }
    } guard{pool, entry_base, entry_fp, st, lim.depth, lim.depth};

    if (++lim.depth > MaxLuaRecursionDepth || entry_fp >= pool.frames.size()) {
        throw LuaError("Lua recursion depth exceeded", true);
    }
    st.entry_depth = lim.depth;
    const std::size_t max_depth_steps = MaxLuaRecursionDepth - st.entry_depth;
    const std::size_t max_fp_allowed = std::min(pool.frames.size() - 1uz, entry_fp + max_depth_steps);
    st.frames_limit = st.frames_base + max_fp_allowed + 1uz;

    st.init_frame(entry_fp, entry_fn, entry_base, entry_args.size(), 0, kMulti, entry_args.data());
    st.cf = st.entry_cf;
    st.pr = st.cf->proto;
    st.fastmod = st.pr->const_fastmod.data();
    const std::ptrdiff_t steps_rem = st.reload_steps();
    const ThreadedInstr* ip = st.pr->threaded.data();
    const ThreadedInstr first = *ip;
    first.fn(ip + 1, st.cf->regs, st.cf->consts, steps_rem, first.raw, &st);

    if constexpr (SingleResult) {
        return st.ret_single;
    } else {
        return multi_out;
    }
}

std::vector<LuaVal> vm_execute(
    const LuaFn* entry_fn,
    std::span<const LuaVal> entry_args,
    LuaLimits& lim,
    LuaGlobals& globals) {
    return vm_execute_impl<false>(entry_fn, entry_args, lim, globals);
}

LuaVal vm_execute_one(
    const LuaFn* entry_fn,
    std::span<const LuaVal> entry_args,
    LuaLimits& lim,
    LuaGlobals& globals,
    VmStackPool* pool_hint = nullptr) {
    return vm_execute_impl<true>(entry_fn, entry_args, lim, globals, pool_hint);
}

LuaVal invoke_lua_one(const LuaVal& callee, std::span<const LuaVal> args, LuaLimits& lim, LuaGlobals& globals) {
    lim.tick();
    if (!callee.is_fn()) throw LuaError("Attempt to call non-function value");
    const LuaFn* fn = callee.as_fn_unchecked();
    if (fn->native) {
        if (++lim.depth > MaxLuaRecursionDepth) throw LuaError("Lua recursion depth exceeded", true);
        struct DepthGuard { std::size_t& d; ~DepthGuard() { --d; } } dg{lim.depth};
        NativeResultSink out;
        fn->native(lim, globals, args, out);
        return out.count == 0 ? LuaVal{} : out.data()[0];
    }
    return vm_execute_one(fn, args, lim, globals);
}

std::vector<LuaVal> invoke_lua(const LuaVal& callee, std::span<const LuaVal> args, LuaLimits& lim, LuaGlobals& globals) {
    lim.tick();
    if (!callee.is_fn()) throw LuaError("Attempt to call non-function value");
    const LuaFn* fn = callee.as_fn_unchecked();
    if (fn->native) {
        if (++lim.depth > MaxLuaRecursionDepth) throw LuaError("Lua recursion depth exceeded", true);
        struct DepthGuard { std::size_t& d; ~DepthGuard() { --d; } } dg{lim.depth};
        NativeResultSink out;
        fn->native(lim, globals, args, out);
        if (!out.overflow.empty()) return std::move(out.overflow);
        return std::vector<LuaVal>(out.inline_buf, out.inline_buf + out.count);
    }
    return vm_execute(fn, args, lim, globals);
}

// =============================================================================
// JSON <-> Lua Conversion & Immutable Shared Sandbox Stdlib Singleton
// =============================================================================
LuaVal json_to_lua(const json::Value& jv, LuaArena& arena) {
    if (jv.is_null()) return LuaVal{};
    if (jv.is_bool()) return LuaVal{jv.as_bool()};
    if (jv.is_number()) return LuaVal{jv.as_f64()};
    if (jv.is_string()) return LuaVal{arena.new_string(jv.as_str())};
    if (jv.is_array()) {
        LuaTable* t = arena.new_table(jv.as_array().size());
        std::int64_t idx = 1;
        for (const auto& el : jv.as_array()) t->rawset(LuaVal{static_cast<double>(idx++)}, json_to_lua(el, arena));
        return LuaVal{t};
    }
    LuaTable* t = arena.new_table();
    for (const auto& [k, v] : jv.as_object()) t->rawset_sv(k, json_to_lua(v, arena), arena);
    return LuaVal{t};
}

json::Value lua_to_json(const LuaVal& lv, int depth = 0) {
    if (depth > 16 || lv.is_nil()) return json::Value(nullptr);
    if (lv.is_bool()) return json::Value(lv.as_bool_unchecked());
    if (lv.is_num()) {
        double d = lv.as_num_unchecked();
        if (std::floor(d) == d && std::abs(d) < 1e15) return json::Value(static_cast<std::int64_t>(d));
        return json::Value(d);
    }
    if (lv.is_str()) return json::Value(lv.as_str_unchecked());
    if (lv.is_table()) {
        const LuaTable* t = lv.as_table_unchecked();
        std::int64_t alen = t->array_len();
        if (alen > 0 && static_cast<std::size_t>(alen) == t->total_size()) {
            json::Array arr;
            arr.reserve(static_cast<std::size_t>(alen));
            for (std::size_t i = 0; i < static_cast<std::size_t>(alen); ++i) {
                arr.push_back(lua_to_json(t->array_part[i], depth + 1));
            }
            return json::Value(std::move(arr));
        }
        json::Object obj;
        obj.reserve(t->total_size());
        for (std::size_t i = 0; i < t->array_part.size(); ++i) {
            if (!t->array_part[i].is_nil()) {
                obj.emplace_back(std::to_string(i + 1), lua_to_json(t->array_part[i], depth + 1));
            }
        }
        for (const auto& [k, v] : t->hash_entries) obj.emplace_back(k.to_str(), lua_to_json(v, depth + 1));
        return json::Value(std::move(obj));
    }
    return json::Value(nullptr);
}

LuaArena& stdlib_lua_arena() {
    static LuaArena arena;
    return arena;
}

LuaVal make_native(NativeFn f, LuaArena& arena) {
    return LuaVal{arena.new_fn(nullptr, f)};
}

const std::string kStrNil{"nil"};
const std::string kStrBoolean{"boolean"};
const std::string kStrNumber{"number"};
const std::string kStrString{"string"};
const std::string kStrTable{"table"};
const std::string kStrFunction{"function"};
const std::string kStrEmpty{};
const std::string kStrNullJson{"null"};
const std::string kStrMissingFn{"missing function"};

LuaTable build_sandbox_stdlib() {
    LuaArena& sa = stdlib_lua_arena();
    LuaTable g;

    g.rawset_sv("type", make_native([](LuaLimits&, LuaGlobals&, std::span<const LuaVal> a, NativeResultSink& out) {
        if (a.empty() || a[0].is_nil()) { out.set1(LuaVal{&kStrNil}); return; }
        if (a[0].is_bool()) { out.set1(LuaVal{&kStrBoolean}); return; }
        if (a[0].is_num()) { out.set1(LuaVal{&kStrNumber}); return; }
        if (a[0].is_str()) { out.set1(LuaVal{&kStrString}); return; }
        if (a[0].is_table()) { out.set1(LuaVal{&kStrTable}); return; }
        out.set1(LuaVal{&kStrFunction});
    }, sa), sa);
    g.rawset_sv("tostring", make_native([](LuaLimits&, LuaGlobals& gl, std::span<const LuaVal> a, NativeResultSink& out) {
        if (a.empty()) { out.set1(LuaVal{&kStrNil}); return; }
        if (a[0].is_str()) { out.set1(a[0]); return; }
        out.set1(LuaVal{gl.arena.new_string(a[0].to_str())});
    }, sa), sa);
    g.rawset_sv("tonumber", make_native([](LuaLimits&, LuaGlobals&, std::span<const LuaVal> a, NativeResultSink& out) {
        if (a.empty()) { out.set1(LuaVal{}); return; }
        if (auto n = a[0].try_as_num()) { out.set1(LuaVal{*n}); return; }
        out.set1(LuaVal{});
    }, sa), sa);
    g.rawset_sv("error", make_native([](LuaLimits&, LuaGlobals&, std::span<const LuaVal> a, NativeResultSink&) {
        throw LuaError(a.empty() ? "Lua error" : a[0].to_str());
    }, sa), sa);
    g.rawset_sv("assert", make_native([](LuaLimits&, LuaGlobals&, std::span<const LuaVal> a, NativeResultSink& out) {
        if (a.empty() || !a[0].truthy()) throw LuaError(a.size() >= 2 ? a[1].to_str() : "assertion failed!");
        for (const auto& v : a) out.push(v);
    }, sa), sa);
    g.rawset_sv("pcall", make_native([](LuaLimits& l, LuaGlobals& gl, std::span<const LuaVal> a, NativeResultSink& out) {
        if (a.empty()) { out.set2(LuaVal{false}, LuaVal{&kStrMissingFn}); return; }
        try {
            auto r = invoke_lua(a[0], a.subspan(1), l, gl);
            out.push(LuaVal{true});
            for (const auto& v : r) out.push(v);
        } catch (const LuaError& ex) {
            if (ex.uncatchable) throw;
            out.set2(LuaVal{false}, LuaVal{gl.arena.new_string(ex.what())});
        } catch (const std::exception& ex) {
            out.set2(LuaVal{false}, LuaVal{gl.arena.new_string(ex.what())});
        }
    }, sa), sa);
    g.rawset_sv("setmetatable", make_native([](LuaLimits&, LuaGlobals&, std::span<const LuaVal> a, NativeResultSink& out) {
        if (a.size() < 2 || !a[0].is_table()) throw LuaError("setmetatable expects table");
        auto& t = *a[0].as_table_unchecked();
        if (t.read_only) throw LuaError("Cannot modify read-only stdlib table");
        t.set_metatable(a[1].is_table() ? a[1].as_table_unchecked() : nullptr);
        out.set1(a[0]);
    }, sa), sa);
    g.rawset_sv("getmetatable", make_native([](LuaLimits&, LuaGlobals&, std::span<const LuaVal> a, NativeResultSink& out) {
        if (a.empty() || !a[0].is_table() || !a[0].as_table_unchecked()->metatable) { out.set1(LuaVal{}); return; }
        out.set1(LuaVal{a[0].as_table_unchecked()->metatable});
    }, sa), sa);
    g.rawset_sv("ipairs", make_native([](LuaLimits&, LuaGlobals&, std::span<const LuaVal> a, NativeResultSink& out) {
        static LuaFn kIpairsIterFn{nullptr, {}, [](LuaLimits&, LuaGlobals&, std::span<const LuaVal> ia, NativeResultSink& iout) {
            if (ia.size() < 2 || !ia[0].is_table()) { iout.set1(LuaVal{}); return; }
            double next_i = ia[1].as_num() + 1.0;
            LuaVal v = ia[0].as_table_unchecked()->rawget(LuaVal{next_i});
            if (v.is_nil()) { iout.set1(LuaVal{}); return; }
            iout.set2(LuaVal{next_i}, v);
        }, 1};
        out.set3(LuaVal{&kIpairsIterFn}, a.empty() ? LuaVal{} : a[0], LuaVal{0.0});
    }, sa), sa);
    g.rawset_sv("pairs", make_native([](LuaLimits&, LuaGlobals&, std::span<const LuaVal> a, NativeResultSink& out) {
        static LuaFn kPairsNextFn{nullptr, {}, [](LuaLimits&, LuaGlobals&, std::span<const LuaVal> ia, NativeResultSink& iout) {
            if (ia.empty() || !ia[0].is_table()) { iout.set1(LuaVal{}); return; }
            const auto& t = *ia[0].as_table_unchecked();
            LuaVal prev = (ia.size() >= 2) ? ia[1] : LuaVal{};
            auto [k, v] = t.next_pair(prev);
            if (k.is_nil()) { iout.set1(LuaVal{}); return; }
            iout.set2(k, v);
        }, 2};
        out.set3(LuaVal{&kPairsNextFn}, a.empty() ? LuaVal{} : a[0], LuaVal{});
    }, sa), sa);

    // string.* library
    LuaTable* str_lib = sa.new_table();
    str_lib->rawset_sv("len", make_native([](LuaLimits&, LuaGlobals&, std::span<const LuaVal> a, NativeResultSink& out) {
        if (a.empty()) { out.set1(LuaVal{0.0}); return; }
        if (a[0].is_str()) { out.set1(LuaVal{static_cast<double>(a[0].as_str_unchecked().size())}); return; }
        out.set1(LuaVal{static_cast<double>(a[0].to_str().size())});
    }, sa), sa);
    str_lib->rawset_sv("lower", make_native([](LuaLimits&, LuaGlobals& gl, std::span<const LuaVal> a, NativeResultSink& out) {
        std::string* dst = gl.arena.strings.alloc_raw();
        if (a.empty()) { dst->clear(); }
        else if (a[0].is_str()) { *dst = a[0].as_str_unchecked(); }
        else { *dst = a[0].to_str(); }
        ascii_lower_inplace(dst->data(), dst->size());
        out.set1(LuaVal{static_cast<const std::string*>(dst)});
    }, sa), sa);
    str_lib->rawset_sv("upper", make_native([](LuaLimits&, LuaGlobals& gl, std::span<const LuaVal> a, NativeResultSink& out) {
        std::string* dst = gl.arena.strings.alloc_raw();
        if (a.empty()) { dst->clear(); }
        else if (a[0].is_str()) { *dst = a[0].as_str_unchecked(); }
        else { *dst = a[0].to_str(); }
        ascii_upper_inplace(dst->data(), dst->size());
        out.set1(LuaVal{static_cast<const std::string*>(dst)});
    }, sa), sa);
    str_lib->rawset_sv("sub", make_native([](LuaLimits&, LuaGlobals& gl, std::span<const LuaVal> a, NativeResultSink& out) {
        if (a.size() < 2) { out.set1(LuaVal{&kStrEmpty}); return; }
        std::string tmp_s;
        std::string_view sv = a[0].is_str() ? std::string_view(a[0].as_str_unchecked())
                                            : std::string_view(tmp_s = a[0].to_str());
        const auto len = static_cast<std::int64_t>(sv.size());
        std::int64_t i = clamp_lua_str_index(a[1].as_num(), -(len + 1), len + 1);
        std::int64_t j = (a.size() >= 3 && !a[2].is_nil())
            ? clamp_lua_str_index(a[2].as_num(), -(len + 1), len)
            : len;
        if (i < 0) i = len + i + 1;
        if (j < 0) j = len + j + 1;
        i = std::max<std::int64_t>(1, i);
        j = std::min<std::int64_t>(len, j);
        if (i > j) { out.set1(LuaVal{&kStrEmpty}); return; }
        out.set1(LuaVal{gl.arena.new_string(sv.substr(static_cast<std::size_t>(i - 1), static_cast<std::size_t>(j - i + 1)))});
    }, sa), sa);
    str_lib->rawset_sv("find", make_native([](LuaLimits&, LuaGlobals&, std::span<const LuaVal> a, NativeResultSink& out) {
        if (a.size() < 2) { out.set1(LuaVal{}); return; }
        std::string tmp_s, tmp_p;
        std::string_view sv = a[0].is_str() ? std::string_view(a[0].as_str_unchecked())
                                            : std::string_view(tmp_s = a[0].to_str());
        std::string_view pat = a[1].is_str() ? std::string_view(a[1].as_str_unchecked())
                                             : std::string_view(tmp_p = a[1].to_str());
        const auto len = static_cast<std::int64_t>(sv.size());
        std::int64_t init_i = (a.size() >= 3 && !a[2].is_nil())
            ? clamp_lua_str_index(a[2].as_num(), -(len + 1), len + 1)
            : 1;
        if (init_i < 0) init_i = len + init_i + 1;
        const std::size_t init = static_cast<std::size_t>(std::max<std::int64_t>(1, init_i) - 1);
        if (init > sv.size()) { out.set1(LuaVal{}); return; }
        auto pos = sv.find(pat, init);
        if (pos == std::string_view::npos) { out.set1(LuaVal{}); return; }
        out.set2(LuaVal{static_cast<double>(pos + 1)}, LuaVal{static_cast<double>(pos + pat.size())});
    }, sa), sa);
    str_lib->rawset_sv("gsub", make_native([](LuaLimits& l, LuaGlobals& gl, std::span<const LuaVal> a, NativeResultSink& out) {
        if (a.size() < 3) { out.set2(a.empty() ? LuaVal{&kStrEmpty} : a[0], LuaVal{0.0}); return; }
        std::string tmp_s, tmp_f, tmp_t;
        std::string_view sv = a[0].is_str() ? std::string_view(a[0].as_str_unchecked()) : std::string_view(tmp_s = a[0].to_str());
        std::string_view from = a[1].is_str() ? std::string_view(a[1].as_str_unchecked()) : std::string_view(tmp_f = a[1].to_str());
        std::string_view to = a[2].is_str() ? std::string_view(a[2].as_str_unchecked()) : std::string_view(tmp_t = a[2].to_str());
        if (from.empty()) {
            out.set2(a[0].is_str() ? a[0] : LuaVal{gl.arena.new_string(sv)}, LuaVal{0.0});
            return;
        }
        std::string res; res.reserve(sv.size()); std::size_t pos = 0; int cnt = 0;
        while (true) {
            auto f = sv.find(from, pos);
            if (f == std::string_view::npos) { res.append(sv.data() + pos, sv.size() - pos); break; }
            res.append(sv.data() + pos, f - pos); res.append(to.data(), to.size());
            pos = f + from.size(); ++cnt; l.tick(to.size());
        }
        out.set2(LuaVal{gl.arena.new_string(std::move(res))}, LuaVal{static_cast<double>(cnt)});
    }, sa), sa);
    str_lib->set_read_only(true);
    g.rawset_sv("string", LuaVal{str_lib}, sa);

    // table.* library
    LuaTable* tbl_lib = sa.new_table();
    tbl_lib->rawset_sv("insert", make_native([](LuaLimits& l, LuaGlobals&, std::span<const LuaVal> a, NativeResultSink&) {
        if (a.size() < 2 || !a[0].is_table()) throw LuaError("table.insert expects table");
        auto& t = *a[0].as_table_unchecked();
        std::int64_t len = t.array_len();
        if (a.size() == 2) {
            t.rawset(LuaVal{static_cast<double>(len + 1)}, a[1]);
        } else {
            const std::int64_t pos = lua_to_i64_exact(a[1].as_num());
            if (pos < 1 || pos > len + 1) throw LuaError("position out of bounds");
            for (std::int64_t i = len; i >= pos; --i) {
                l.tick(1);
                t.rawset(LuaVal{static_cast<double>(i + 1)}, t.rawget(LuaVal{static_cast<double>(i)}));
            }
            t.rawset(LuaVal{static_cast<double>(pos)}, a[2]);
        }
    }, sa), sa);
    tbl_lib->rawset_sv("concat", make_native([](LuaLimits& l, LuaGlobals& gl, std::span<const LuaVal> a, NativeResultSink& out) {
        if (a.empty() || !a[0].is_table()) { out.set1(LuaVal{&kStrEmpty}); return; }
        const auto& t = *a[0].as_table_unchecked();
        std::string tmp_sep;
        std::string_view sep = (a.size() >= 2 && !a[1].is_nil())
            ? (a[1].is_str() ? std::string_view(a[1].as_str_unchecked()) : std::string_view(tmp_sep = a[1].to_str()))
            : std::string_view{};
        const std::int64_t len = t.array_len();
        if (len <= 0) { out.set1(LuaVal{&kStrEmpty}); return; }
        const std::size_t n = static_cast<std::size_t>(len);
        std::string* dst = gl.arena.strings.alloc_raw();
        dst->clear();
        if (n <= t.array_part.size()) [[likely]] {
            std::size_t total = (n - 1) * sep.size();
            bool all_str = true;
            for (std::size_t i = 0; i < n; ++i) {
                if (t.array_part[i].is_str()) total += t.array_part[i].as_str_unchecked().size();
                else { all_str = false; total += 16; }
            }
            dst->reserve(total);
            if (all_str) [[likely]] {
                for (std::size_t i = 0; i < n; ++i) {
                    if (i > 0 && !sep.empty()) dst->append(sep.data(), sep.size());
                    const auto& s = t.array_part[i].as_str_unchecked();
                    dst->append(s.data(), s.size());
                }
                l.tick(n * 8);
                out.set1(LuaVal{static_cast<const std::string*>(dst)});
                return;
            }
            for (std::size_t i = 0; i < n; ++i) {
                if (i > 0 && !sep.empty()) dst->append(sep.data(), sep.size());
                if (t.array_part[i].is_str()) {
                    const auto& s = t.array_part[i].as_str_unchecked();
                    dst->append(s.data(), s.size());
                } else {
                    dst->append(t.array_part[i].to_str());
                }
                l.tick(8);
            }
            out.set1(LuaVal{static_cast<const std::string*>(dst)});
            return;
        }
        for (std::int64_t i = 1; i <= len; ++i) {
            if (i > 1 && !sep.empty()) dst->append(sep.data(), sep.size());
            const LuaVal el = t.rawget(LuaVal{static_cast<double>(i)});
            if (el.is_str()) dst->append(el.as_str_unchecked());
            else dst->append(el.to_str());
            l.tick(8);
        }
        out.set1(LuaVal{static_cast<const std::string*>(dst)});
    }, sa), sa);
    tbl_lib->set_read_only(true);
    g.rawset_sv("table", LuaVal{tbl_lib}, sa);

    // math.* library (deterministic — no math.random!)
    LuaTable* math_lib = sa.new_table();
    math_lib->rawset_sv("floor", make_native([](LuaLimits&, LuaGlobals&, std::span<const LuaVal> a, NativeResultSink& out) {
        if (a.empty()) throw LuaError("Expected number");
        out.set1(LuaVal{std::floor(a[0].as_num())});
    }, sa), sa);
    math_lib->rawset_sv("ceil", make_native([](LuaLimits&, LuaGlobals&, std::span<const LuaVal> a, NativeResultSink& out) {
        if (a.empty()) throw LuaError("Expected number");
        out.set1(LuaVal{std::ceil(a[0].as_num())});
    }, sa), sa);
    math_lib->rawset_sv("abs", make_native([](LuaLimits&, LuaGlobals&, std::span<const LuaVal> a, NativeResultSink& out) {
        if (a.empty()) throw LuaError("Expected number");
        out.set1(LuaVal{std::abs(a[0].as_num())});
    }, sa), sa);
    math_lib->rawset_sv("sqrt", make_native([](LuaLimits&, LuaGlobals&, std::span<const LuaVal> a, NativeResultSink& out) {
        if (a.empty()) throw LuaError("Expected number");
        out.set1(LuaVal{std::sqrt(a[0].as_num())});
    }, sa), sa);
    math_lib->rawset_sv("min", make_native([](LuaLimits&, LuaGlobals&, std::span<const LuaVal> a, NativeResultSink& out) {
        if (a.empty()) throw LuaError("Expected number");
        double m = a[0].as_num(); for (std::size_t i = 1; i < a.size(); ++i) m = std::min(m, a[i].as_num());
        out.set1(LuaVal{m});
    }, sa), sa);
    math_lib->rawset_sv("max", make_native([](LuaLimits&, LuaGlobals&, std::span<const LuaVal> a, NativeResultSink& out) {
        if (a.empty()) throw LuaError("Expected number");
        double m = a[0].as_num(); for (std::size_t i = 1; i < a.size(); ++i) m = std::max(m, a[i].as_num());
        out.set1(LuaVal{m});
    }, sa), sa);
    math_lib->set_read_only(true);
    g.rawset_sv("math", LuaVal{math_lib}, sa);

    // json.* helper library
    LuaTable* json_lib = sa.new_table();
    json_lib->rawset_sv("encode", make_native([](LuaLimits&, LuaGlobals& gl, std::span<const LuaVal> a, NativeResultSink& out) {
        if (a.empty()) { out.set1(LuaVal{&kStrNullJson}); return; }
        out.set1(LuaVal{gl.arena.new_string(json::stringify(lua_to_json(a[0])))});
    }, sa), sa);
    json_lib->rawset_sv("decode", make_native([](LuaLimits&, LuaGlobals& gl, std::span<const LuaVal> a, NativeResultSink& out) {
        if (a.empty() || !a[0].is_str()) { out.set1(LuaVal{}); return; }
        auto p = json::parse(a[0].as_str_unchecked());
        out.set1(p ? json_to_lua(*p, gl.arena) : LuaVal{});
    }, sa), sa);
    json_lib->set_read_only(true);
    g.rawset_sv("json", LuaVal{json_lib}, sa);

    g.set_read_only(true);
    return g;
}

const LuaTable& sandbox_stdlib() {
    static const LuaTable tbl = build_sandbox_stdlib();
    return tbl;
}

} // namespace

std::span<const std::string_view> v1_plugin_hooks() noexcept { return kV1Hooks; }
std::span<const std::string_view> v1_plugin_capabilities() noexcept { return kV1Caps; }

bool is_valid_plugin_hook(std::string_view hook) noexcept {
    return std::find(kV1Hooks.begin(), kV1Hooks.end(), hook) != kV1Hooks.end();
}

bool is_valid_plugin_capability(std::string_view cap) noexcept {
    return std::find(kV1Caps.begin(), kV1Caps.end(), cap) != kV1Caps.end();
}

LuaHookResult eval_sandboxed_lua(std::string_view source, int timeout_ms) {
    LuaHookResult out{};
    if (source.empty() || source.size() > MaxLuaSourceBytes) {
        out.error = "Invalid Lua source length.";
        return out;
    }
    LuaLimits lim{};
    try {
        LuaArenaScope arena_scope;
        lim.deadline_ticks = deadline_ticks_from_ms(std::clamp(timeout_ms, 1, 2000));
        std::shared_ptr<const LuaProto> overflow_proto;
        const LuaProto* proto = arena_scope.rt.cache.get_or_compile_ptr(source, overflow_proto);

        LuaGlobals globals{nullptr, nullptr, {}, arena_scope.arena};
        LuaFn chunk_fn{proto, {}, nullptr};
        const LuaVal ret0 = vm_execute_one(&chunk_fn, {}, lim, globals, &arena_scope.rt.pool);
        out.ok = true;
        out.instructions_used = lim.steps;
        if (ret0.is_nil()) {
            out.result_json = "null";
        } else if (ret0.is_int()) {
            char buf[16];
            auto [p, ec] = std::to_chars(buf, buf + sizeof(buf), ret0.as_int_unchecked());
            (void)ec;
            out.result_json.assign(buf, static_cast<std::size_t>(p - buf));
        } else if (ret0.is_double()) {
            const double d = ret0.as_double_unchecked();
            if (std::floor(d) == d && std::abs(d) < 1e15) {
                char buf[32];
                auto [p, ec] = std::to_chars(buf, buf + sizeof(buf), static_cast<std::int64_t>(d));
                if (ec == std::errc{}) out.result_json.assign(buf, static_cast<std::size_t>(p - buf));
                else out.result_json = json::stringify(lua_to_json(ret0));
            } else {
                out.result_json = json::stringify(lua_to_json(ret0));
            }
        } else {
            out.result_json = json::stringify(lua_to_json(ret0));
        }
        return out;
    } catch (const std::exception& ex) {
        out.instructions_used = lim.steps;
        out.error = ex.what();
        return out;
    }
}

LuaHookResult run_lua_plugin_hook(const LuaHookRequest& req) {
    LuaHookResult out{};
    if (req.source.empty() || req.source.size() > MaxLuaSourceBytes || !is_valid_plugin_hook(req.hook_name)) {
        out.error = "Invalid Lua plugin source or hook name.";
        return out;
    }
    LuaLimits lim{};
    try {
        LuaArenaScope arena_scope;
        LuaArena& arena = arena_scope.arena;
        lim.deadline_ticks = deadline_ticks_from_ms(std::clamp(req.timeout_ms, 1, 1000));
        std::shared_ptr<const LuaProto> overflow_proto;
        const LuaProto* proto = arena_scope.rt.cache.get_or_compile_ptr(req.source, overflow_proto);

        LuaGlobals globals{nullptr, nullptr, {}, arena};

        // Expose ctx = { pluginId, hook, payload, config, capabilities }
        LuaTable* ctx = arena.new_table();
        ctx->rawset_sv("pluginId", LuaVal{&req.plugin_id}, arena);
        ctx->rawset_sv("hook", LuaVal{&req.hook_name}, arena);
        if (auto pdoc = json::parse(req.payload_json)) ctx->rawset_sv("payload", json_to_lua(*pdoc, arena), arena);
        else ctx->rawset_sv("payload", LuaVal{&req.payload_json}, arena);
        if (auto cdoc = json::parse(req.config_json)) ctx->rawset_sv("config", json_to_lua(*cdoc, arena), arena);
        LuaTable* cap_tbl = arena.new_table();
        for (const auto& c : req.capabilities) cap_tbl->rawset_sv(c, LuaVal{true}, arena);
        ctx->rawset_sv("capabilities", LuaVal{cap_tbl}, arena);
        globals.set("ctx", LuaVal{ctx});

        LuaFn chunk_fn{proto, {}, nullptr};
        const LuaVal ret0 = vm_execute_one(&chunk_fn, {}, lim, globals, &arena_scope.rt.pool);

        // If module returned a table with hooks[hook_name] or on_hook(ctx), invoke it
        LuaVal final_val;
        if (ret0.is_table()) {
            const auto& mod = *ret0.as_table_unchecked();
            LuaVal hfn;
            LuaVal htbl = mod.rawget_sv("hooks");
            if (htbl.is_table()) hfn = htbl.as_table_unchecked()->rawget_sv(req.hook_name);
            if (hfn.is_nil()) hfn = mod.rawget_sv("on_hook");
            if (hfn.is_fn()) {
                std::array<LuaVal, 1> args = {LuaVal{ctx}};
                final_val = invoke_lua_one(hfn, args, lim, globals);
            } else {
                final_val = ret0;
            }
        } else if (!ret0.is_nil()) {
            final_val = ret0;
        } else {
            LuaVal gfn = globals.get("on_hook");
            if (gfn.is_fn()) {
                std::array<LuaVal, 1> args = {LuaVal{ctx}};
                final_val = invoke_lua_one(gfn, args, lim, globals);
            }
        }

        out.ok = true;
        out.instructions_used = lim.steps;
        out.result_json = json::stringify(lua_to_json(final_val));
        return out;
    } catch (const std::exception& ex) {
        out.instructions_used = lim.steps;
        out.error = ex.what();
        return out;
    }
}

} // namespace fsus::lua
