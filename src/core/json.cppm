export module fsus.json;

import std;
import fsus.types;

export namespace fsus::json {

struct Value;
using Array = std::vector<Value>;
using Object = std::vector<std::pair<std::string, Value>>;

struct Value {
    using Storage = std::variant<std::nullptr_t, bool, std::int64_t, double, std::string, Array, Object>;
    Storage data{nullptr};

    Value() = default;
    Value(std::nullptr_t) : data(nullptr) {}
    Value(bool b) : data(b) {}
    Value(int v) : data(static_cast<std::int64_t>(v)) {}
    Value(std::int64_t v) : data(v) {}
    Value(double d) : data(d) {}
    Value(std::string s) : data(std::move(s)) {}
    Value(std::string_view sv) : data(std::string(sv)) {}
    Value(const char* s) : data(std::string(s)) {}
    Value(Array a) : data(std::move(a)) {}
    Value(Object o) : data(std::move(o)) {}

    [[nodiscard]] bool is_null() const noexcept { return std::holds_alternative<std::nullptr_t>(data); }
    [[nodiscard]] bool is_bool() const noexcept { return std::holds_alternative<bool>(data); }
    [[nodiscard]] bool is_int() const noexcept { return std::holds_alternative<std::int64_t>(data); }
    [[nodiscard]] bool is_number() const noexcept { return is_int() || std::holds_alternative<double>(data); }
    [[nodiscard]] bool is_string() const noexcept { return std::holds_alternative<std::string>(data); }
    [[nodiscard]] bool is_array() const noexcept { return std::holds_alternative<Array>(data); }
    [[nodiscard]] bool is_object() const noexcept { return std::holds_alternative<Object>(data); }

    [[nodiscard]] bool as_bool(bool fallback = false) const noexcept {
        if (const auto* p = std::get_if<bool>(&data)) return *p;
        return fallback;
    }
    [[nodiscard]] std::int64_t as_i64(std::int64_t fallback = 0) const noexcept {
        if (const auto* p = std::get_if<std::int64_t>(&data)) return *p;
        if (const auto* d = std::get_if<double>(&data)) {
            const double v = *d;
            if (!std::isfinite(v) || v < -9223372036854775808.0 || v >= 9223372036854775808.0) return fallback;
            return static_cast<std::int64_t>(v);
        }
        return fallback;
    }
    [[nodiscard]] double as_f64(double fallback = 0.0) const noexcept {
        if (const auto* d = std::get_if<double>(&data)) return *d;
        if (const auto* i = std::get_if<std::int64_t>(&data)) return static_cast<double>(*i);
        return fallback;
    }
    [[nodiscard]] std::string_view as_str(std::string_view fallback = {}) const noexcept {
        if (const auto* p = std::get_if<std::string>(&data)) return *p;
        return fallback;
    }
    [[nodiscard]] const Array& as_array() const;
    [[nodiscard]] const Object& as_object() const;

    [[nodiscard]] const Value* find(std::string_view key) const noexcept {
        const auto* obj = std::get_if<Object>(&data);
        if (!obj) return nullptr;
        for (const auto& [k, v] : *obj) {
            if (k == key) return &v;
        }
        return nullptr;
    }

    [[nodiscard]] std::string_view str_or(std::string_view key, std::string_view def = {}) const noexcept {
        if (const auto* v = find(key); v && v->is_string()) return v->as_str();
        return def;
    }
    [[nodiscard]] bool bool_or(std::string_view key, bool def = false) const noexcept {
        if (const auto* v = find(key); v && v->is_bool()) return v->as_bool();
        return def;
    }
    [[nodiscard]] std::int64_t i64_or(std::string_view key, std::int64_t def = 0) const noexcept {
        if (const auto* v = find(key); v && v->is_number()) return v->as_i64(def);
        return def;
    }
    [[nodiscard]] std::int32_t i32_or(std::string_view key, std::int32_t def = 0) const noexcept {
        return static_cast<std::int32_t>(i64_or(key, def));
    }
    [[nodiscard]] double f64_or(std::string_view key, double def = 0.0) const noexcept {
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
};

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
