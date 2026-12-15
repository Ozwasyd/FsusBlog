export module fsus.json;

import std;
import fsus.types;

export namespace fsus::json {

namespace detail {
[[nodiscard]] void* slab_alloc(std::size_t bytes);
void slab_free(void* p, std::size_t bytes) noexcept;
} // namespace detail

template <typename T>
struct SlabAlloc {
    using value_type = T;
    using is_always_equal = std::true_type;

    constexpr SlabAlloc() noexcept = default;
    template <typename U>
    constexpr SlabAlloc(const SlabAlloc<U>&) noexcept {}

    [[nodiscard]] T* allocate(std::size_t n) {
        if (n > std::numeric_limits<std::size_t>::max() / sizeof(T)) {
            throw std::bad_array_new_length();
        }
        return static_cast<T*>(detail::slab_alloc(n * sizeof(T)));
    }

    void deallocate(T* p, std::size_t n) noexcept {
        if (p) detail::slab_free(p, n * sizeof(T));
    }

    template <typename U>
    friend constexpr bool operator==(const SlabAlloc&, const SlabAlloc<U>&) noexcept {
        return true;
    }
};

struct Value;
using SlabString = std::basic_string<char, std::char_traits<char>, SlabAlloc<char>>;
using Array = std::vector<Value, SlabAlloc<Value>>;
using Object = std::vector<std::pair<std::string, Value>, SlabAlloc<std::pair<std::string, Value>>>;

struct Value {
    enum class Kind : std::uint8_t {
        Null = 0,
        Bool = 1,
        Int = 2,
        Double = 3,
        String = 4,
        Array = 5,
        Object = 6,
    };

    union Storage {
        std::nullptr_t nul;
        bool b;
        std::int64_t i;
        double d;
        SlabString s;
        Array a;
        Object o;

        [[gnu::always_inline]] inline Storage() noexcept : nul(nullptr) {}
        [[gnu::always_inline]] inline ~Storage() noexcept {}
    };

    Storage storage_{};
    Kind kind_ = Kind::Null;

    inline Value() noexcept = default;
    inline Value(std::nullptr_t) noexcept : kind_(Kind::Null) {}
    inline Value(bool b) noexcept : kind_(Kind::Bool) { storage_.b = b; }
    inline Value(int v) noexcept : kind_(Kind::Int) { storage_.i = static_cast<std::int64_t>(v); }
    inline Value(std::int64_t v) noexcept : kind_(Kind::Int) { storage_.i = v; }
    inline Value(double d) noexcept : kind_(Kind::Double) { storage_.d = d; }
    inline Value(const std::string& s) : kind_(Kind::String) { std::construct_at(&storage_.s, s.data(), s.size()); }
    inline Value(SlabString s) noexcept : kind_(Kind::String) { std::construct_at(&storage_.s, std::move(s)); }
    inline Value(std::string_view sv) : kind_(Kind::String) { std::construct_at(&storage_.s, sv.data(), sv.size()); }
    inline Value(const char* s) : kind_(Kind::String) { std::construct_at(&storage_.s, s); }
    inline Value(Array a) noexcept : kind_(Kind::Array) { std::construct_at(&storage_.a, std::move(a)); }
    inline Value(Object o) noexcept : kind_(Kind::Object) { std::construct_at(&storage_.o, std::move(o)); }

    inline Value(const Value& o) {
        if (o.kind_ < Kind::String) [[likely]] {
            copy_scalar_from(o);
        } else {
            copy_complex_from(o);
        }
    }

    [[gnu::always_inline]] inline Value(Value&& o) noexcept {
        if (o.kind_ < Kind::String) [[likely]] {
            copy_scalar_from(o);
            o.kind_ = Kind::Null;
        } else {
            move_complex_from(std::move(o));
        }
    }

    inline Value& operator=(const Value& o) {
        if (this != &o) {
            reset_to_null();
            if (o.kind_ < Kind::String) [[likely]] {
                copy_scalar_from(o);
            } else {
                copy_complex_from(o);
            }
        }
        return *this;
    }

    inline Value& operator=(Value&& o) noexcept {
        if (this != &o) {
            reset_to_null();
            if (o.kind_ < Kind::String) [[likely]] {
                copy_scalar_from(o);
                o.kind_ = Kind::Null;
            } else {
                move_complex_from(std::move(o));
            }
        }
        return *this;
    }

    [[gnu::always_inline]] inline ~Value() noexcept {
        if (kind_ < Kind::String) [[likely]] return;
        if (kind_ == Kind::String) {
            std::destroy_at(&storage_.s);
            return;
        }
        destroy_container();
    }

    [[nodiscard]] [[gnu::always_inline]] inline Kind kind() const noexcept { return kind_; }
    [[nodiscard]] inline bool is_null() const noexcept { return kind_ == Kind::Null; }
    [[nodiscard]] inline bool is_bool() const noexcept { return kind_ == Kind::Bool; }
    [[nodiscard]] inline bool is_int() const noexcept { return kind_ == Kind::Int; }
    [[nodiscard]] inline bool is_number() const noexcept { return kind_ == Kind::Int || kind_ == Kind::Double; }
    [[nodiscard]] inline bool is_string() const noexcept { return kind_ == Kind::String; }
    [[nodiscard]] inline bool is_array() const noexcept { return kind_ == Kind::Array; }
    [[nodiscard]] inline bool is_object() const noexcept { return kind_ == Kind::Object; }

    [[nodiscard]] inline bool as_bool(bool fallback = false) const noexcept {
        return (kind_ == Kind::Bool) ? storage_.b : fallback;
    }
    [[nodiscard]] inline std::int64_t as_i64(std::int64_t fallback = 0) const noexcept {
        if (kind_ == Kind::Int) return storage_.i;
        if (kind_ == Kind::Double) {
            const double v = storage_.d;
            if (!std::isfinite(v) || v < -9223372036854775808.0 || v >= 9223372036854775808.0) return fallback;
            return static_cast<std::int64_t>(v);
        }
        return fallback;
    }
    [[nodiscard]] inline double as_f64(double fallback = 0.0) const noexcept {
        if (kind_ == Kind::Double) return storage_.d;
        if (kind_ == Kind::Int) return static_cast<double>(storage_.i);
        return fallback;
    }
    [[nodiscard]] inline std::string_view as_str(std::string_view fallback = {}) const noexcept {
        return (kind_ == Kind::String) ? std::string_view(storage_.s) : fallback;
    }
    [[nodiscard]] const Array& as_array() const;
    [[nodiscard]] const Object& as_object() const;

    [[nodiscard]] inline Array* if_array() noexcept { return (kind_ == Kind::Array) ? &storage_.a : nullptr; }
    [[nodiscard]] inline const Array* if_array() const noexcept { return (kind_ == Kind::Array) ? &storage_.a : nullptr; }
    [[nodiscard]] inline Object* if_object() noexcept { return (kind_ == Kind::Object) ? &storage_.o : nullptr; }
    [[nodiscard]] inline const Object* if_object() const noexcept { return (kind_ == Kind::Object) ? &storage_.o : nullptr; }

    // Fast in-place mutators for parser construction (caller guarantees or resets prior value).
    [[gnu::always_inline]] inline void set_null() noexcept { reset_to_null(); }
    [[gnu::always_inline]] inline void set_bool(bool b) noexcept { reset_to_null(); storage_.b = b; kind_ = Kind::Bool; }
    [[gnu::always_inline]] inline void set_i64(std::int64_t v) noexcept { reset_to_null(); storage_.i = v; kind_ = Kind::Int; }
    [[gnu::always_inline]] inline void set_f64(double d) noexcept { reset_to_null(); storage_.d = d; kind_ = Kind::Double; }
    // Fresh-slot constructors for newly default-constructed Value (kind_ == Null): zero reset check!
    [[gnu::always_inline]] inline void init_bool(bool b) noexcept { storage_.b = b; kind_ = Kind::Bool; }
    [[gnu::always_inline]] inline void init_i64(std::int64_t v) noexcept { storage_.i = v; kind_ = Kind::Int; }
    [[gnu::always_inline]] inline void init_f64(double d) noexcept { storage_.d = d; kind_ = Kind::Double; }
    [[gnu::always_inline]] inline SlabString& init_string_empty() noexcept {
        std::construct_at(&storage_.s);
        kind_ = Kind::String;
        return storage_.s;
    }
    [[gnu::always_inline]] inline SlabString& init_string(const char* p, std::size_t n) {
        std::construct_at(&storage_.s, p, n);
        kind_ = Kind::String;
        return storage_.s;
    }
    [[gnu::always_inline]] inline Array& init_array() noexcept {
        std::construct_at(&storage_.a);
        kind_ = Kind::Array;
        return storage_.a;
    }
    [[gnu::always_inline]] inline Object& init_object() noexcept {
        std::construct_at(&storage_.o);
        kind_ = Kind::Object;
        return storage_.o;
    }
    [[gnu::always_inline]] inline SlabString& emplace_string() noexcept {
        reset_to_null();
        return init_string_empty();
    }
    [[gnu::always_inline]] inline Array& emplace_array() noexcept {
        reset_to_null();
        return init_array();
    }
    [[gnu::always_inline]] inline Object& emplace_object() noexcept {
        reset_to_null();
        return init_object();
    }

    [[nodiscard]] inline const Value* find(std::string_view key) const noexcept {
        if (kind_ != Kind::Object) return nullptr;
        for (const auto& [k, v] : storage_.o) {
            if (k == key) return &v;
        }
        return nullptr;
    }

    [[nodiscard]] inline std::string_view str_or(std::string_view key, std::string_view def = {}) const noexcept {
        if (const auto* v = find(key); v && v->is_string()) return v->as_str();
        return def;
    }
    [[nodiscard]] inline bool bool_or(std::string_view key, bool def = false) const noexcept {
        if (const auto* v = find(key); v && v->is_bool()) return v->as_bool();
        return def;
    }
    [[nodiscard]] inline std::int64_t i64_or(std::string_view key, std::int64_t def = 0) const noexcept {
        if (const auto* v = find(key); v && v->is_number()) return v->as_i64(def);
        return def;
    }
    [[nodiscard]] inline std::int32_t i32_or(std::string_view key, std::int32_t def = 0) const noexcept {
        return static_cast<std::int32_t>(i64_or(key, def));
    }
    [[nodiscard]] inline double f64_or(std::string_view key, double def = 0.0) const noexcept {
        if (const auto* v = find(key); v && v->is_number()) return v->as_f64(def);
        return def;
    }

    template <typename T>
    void assign_if(std::string_view key, T& dst, bool non_empty_only = false) const {
        const auto* v = find(key);
        if (!v) return;
        if constexpr (std::same_as<T, std::string>) {
            if (v->is_string() && (!non_empty_only || !v->as_str().empty())) dst = std::string(v->as_str());
        } else if constexpr (std::same_as<T, std::optional<std::string>>) {
            if (v->is_string() && (!non_empty_only || !v->as_str().empty())) dst = std::string(v->as_str());
        } else if constexpr (std::same_as<T, bool>) {
            if (v->is_bool()) dst = v->as_bool();
        } else if constexpr (std::integral<T>) {
            if (v->is_number()) dst = static_cast<T>(v->as_i64(static_cast<std::int64_t>(dst)));
        } else if constexpr (std::floating_point<T>) {
            if (v->is_number()) dst = static_cast<T>(v->as_f64(static_cast<double>(dst)));
        }
    }

private:
    inline void copy_scalar_from(const Value& o) noexcept {
        kind_ = o.kind_;
        switch (o.kind_) {
            case Kind::Bool: storage_.b = o.storage_.b; break;
            case Kind::Int: storage_.i = o.storage_.i; break;
            case Kind::Double: storage_.d = o.storage_.d; break;
            default: storage_.nul = nullptr; break;
        }
    }

    inline void move_complex_from(Value&& o) noexcept {
        kind_ = o.kind_;
        switch (o.kind_) {
            case Kind::String:
                std::construct_at(&storage_.s, std::move(o.storage_.s));
                std::destroy_at(&o.storage_.s);
                break;
            case Kind::Array:
                std::construct_at(&storage_.a, std::move(o.storage_.a));
                std::destroy_at(&o.storage_.a);
                break;
            case Kind::Object:
                std::construct_at(&storage_.o, std::move(o.storage_.o));
                std::destroy_at(&o.storage_.o);
                break;
            default:
                break;
        }
        o.kind_ = Kind::Null;
    }

    inline void reset_to_null() noexcept {
        if (kind_ < Kind::String) [[likely]] {
            kind_ = Kind::Null;
            return;
        }
        if (kind_ == Kind::String) {
            std::destroy_at(&storage_.s);
            kind_ = Kind::Null;
            return;
        }
        destroy_container();
        kind_ = Kind::Null;
    }

    [[gnu::noinline]] void destroy_container() noexcept;
    [[gnu::noinline]] void copy_complex_from(const Value& o);
};
static_assert(sizeof(Value) == 32);

namespace detail {
template <typename V>
[[nodiscard]] inline Value to_value(V&& v) {
    using D = std::remove_cvref_t<V>;
    if constexpr (std::same_as<D, Value>) {
        return std::forward<V>(v);
    } else if constexpr (std::integral<D> && !std::same_as<D, bool>) {
        return Value(static_cast<std::int64_t>(v));
    } else {
        return Value(std::forward<V>(v));
    }
}

inline void append_kv(Object&) noexcept {}

template <typename V, typename... Rest>
inline void append_kv(Object& o, std::string_view key, V&& val, Rest&&... rest) {
    o.emplace_back(std::string(key), to_value(std::forward<V>(val)));
    append_kv(o, std::forward<Rest>(rest)...);
}
} // namespace detail

template <typename... Args>
    requires (sizeof...(Args) % 2 == 0)
[[nodiscard]] inline Value obj(Args&&... args) {
    Object o;
    o.reserve(sizeof...(Args) / 2);
    detail::append_kv(o, std::forward<Args>(args)...);
    return Value(std::move(o));
}

template <typename... Args>
[[nodiscard]] inline Value arr(Args&&... args) {
    Array a;
    a.reserve(sizeof...(Args));
    (a.emplace_back(detail::to_value(std::forward<Args>(args))), ...);
    return Value(std::move(a));
}

struct ParseOptions {
    std::size_t max_depth = 32;
    bool reject_duplicate_keys = true;
};

[[nodiscard]] std::optional<Value> parse(std::string_view json_text, ParseOptions opts = {});
[[nodiscard]] std::optional<Value> parse(std::span<const std::uint8_t> utf8_bytes, ParseOptions opts = {});
[[nodiscard]] std::string stringify(const Value& val);
void append_quoted_string(std::string& out, std::string_view raw);
[[nodiscard]] std::string quote_string(std::string_view raw);

} // namespace fsus::json
