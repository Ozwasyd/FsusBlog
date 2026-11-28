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
        if (const auto* d = std::get_if<double>(&data)) return static_cast<std::int64_t>(*d);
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
};

struct ParseOptions {
    std::size_t max_depth = 32;
    bool reject_duplicate_keys = true;
};

[[nodiscard]] std::optional<Value> parse(std::string_view json_text, ParseOptions opts = {});
[[nodiscard]] std::optional<Value> parse(std::span<const std::uint8_t> utf8_bytes, ParseOptions opts = {});
[[nodiscard]] std::string stringify(const Value& val);
[[nodiscard]] std::string quote_string(std::string_view raw);

} // namespace fsus::json
