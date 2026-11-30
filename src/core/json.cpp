module fsus.json;

import std;
import fsus.types;

namespace fsus::json {

const Array& Value::as_array() const {
    static const Array kEmpty{};
    if (const auto* p = std::get_if<Array>(&data)) return *p;
    return kEmpty;
}

const Object& Value::as_object() const {
    static const Object kEmpty{};
    if (const auto* p = std::get_if<Object>(&data)) return *p;
    return kEmpty;
}

namespace {

void append_utf8_codepoint(std::string& out, std::uint32_t cp) {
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

class Parser {
public:
    Parser(std::string_view src, ParseOptions opts) : src_(src), opts_(opts) {}

    std::optional<Value> parse_root() {
        if (!is_valid_utf8(src_)) return std::nullopt;
        skip_ws();
        auto val = parse_value(1);
        if (!val) return std::nullopt;
        skip_ws();
        if (pos_ != src_.size()) return std::nullopt;
        return val;
    }

private:
    std::string_view src_;
    ParseOptions opts_;
    std::size_t pos_ = 0;

    void skip_ws() noexcept {
        while (pos_ < src_.size()) {
            char c = src_[pos_];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') ++pos_;
            else break;
        }
    }

    bool consume(std::string_view lit) noexcept {
        if (src_.substr(pos_).starts_with(lit)) {
            pos_ += lit.size();
            return true;
        }
        return false;
    }

    std::optional<std::uint16_t> parse_hex4() noexcept {
        if (pos_ + 4 > src_.size()) return std::nullopt;
        std::uint16_t v = 0;
        for (int i = 0; i < 4; ++i) {
            char c = src_[pos_++];
            int d = -1;
            if (c >= '0' && c <= '9') d = c - '0';
            else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
            if (d < 0) return std::nullopt;
            v = static_cast<std::uint16_t>((v << 4) | d);
        }
        return v;
    }

    std::optional<std::string> parse_string() {
        if (pos_ >= src_.size() || src_[pos_] != '"') return std::nullopt;
        ++pos_;
        std::string out;
        while (pos_ < src_.size()) {
            char c = src_[pos_++];
            if (c == '"') return out;
            if (static_cast<unsigned char>(c) < 0x20u) return std::nullopt;
            if (c != '\\') {
                out.push_back(c);
                continue;
            }
            if (pos_ >= src_.size()) return std::nullopt;
            char esc = src_[pos_++];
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
                    if (!u1) return std::nullopt;
                    if (*u1 >= 0xD800u && *u1 <= 0xDBFFu) {
                        if (!consume("\\u")) return std::nullopt;
                        auto u2 = parse_hex4();
                        if (!u2 || *u2 < 0xDC00u || *u2 > 0xDFFFu) return std::nullopt;
                        std::uint32_t cp = 0x10000u + (((*u1 - 0xD800u) << 10) | (*u2 - 0xDC00u));
                        append_utf8_codepoint(out, cp);
                    } else if (*u1 >= 0xDC00u && *u1 <= 0xDFFFu) {
                        return std::nullopt;
                    } else {
                        append_utf8_codepoint(out, *u1);
                    }
                    break;
                }
                default:
                    return std::nullopt;
            }
        }
        return std::nullopt;
    }

    std::optional<Value> parse_number() {
        const std::size_t start = pos_;
        if (pos_ < src_.size() && src_[pos_] == '-') ++pos_;
        if (pos_ >= src_.size()) return std::nullopt;
        if (src_[pos_] == '0') {
            ++pos_;
        } else if (src_[pos_] >= '1' && src_[pos_] <= '9') {
            while (pos_ < src_.size() && src_[pos_] >= '0' && src_[pos_] <= '9') ++pos_;
        } else {
            return std::nullopt;
        }
        bool is_float = false;
        if (pos_ < src_.size() && src_[pos_] == '.') {
            is_float = true;
            ++pos_;
            if (pos_ >= src_.size() || src_[pos_] < '0' || src_[pos_] > '9') return std::nullopt;
            while (pos_ < src_.size() && src_[pos_] >= '0' && src_[pos_] <= '9') ++pos_;
        }
        if (pos_ < src_.size() && (src_[pos_] == 'e' || src_[pos_] == 'E')) {
            is_float = true;
            ++pos_;
            if (pos_ < src_.size() && (src_[pos_] == '+' || src_[pos_] == '-')) ++pos_;
            if (pos_ >= src_.size() || src_[pos_] < '0' || src_[pos_] > '9') return std::nullopt;
            while (pos_ < src_.size() && src_[pos_] >= '0' && src_[pos_] <= '9') ++pos_;
        }
        std::string_view token = src_.substr(start, pos_ - start);
        if (!is_float) {
            std::int64_t iv = 0;
            auto [ptr, ec] = std::from_chars(token.data(), token.data() + token.size(), iv);
            if (ec == std::errc{} && ptr == token.data() + token.size()) {
                return Value(iv);
            }
        }
        std::string tmp(token);
        char* endp = nullptr;
        double dv = std::strtod(tmp.c_str(), &endp);
        if (!endp || *endp != '\0' || !std::isfinite(dv)) return std::nullopt;
        return Value(dv);
    }

    std::optional<Value> parse_value(std::size_t depth) {
        if (depth > opts_.max_depth) return std::nullopt;
        skip_ws();
        if (pos_ >= src_.size()) return std::nullopt;
        char c = src_[pos_];
        if (c == 'n') {
            if (consume("null")) return Value(nullptr);
            return std::nullopt;
        }
        if (c == 't') {
            if (consume("true")) return Value(true);
            return std::nullopt;
        }
        if (c == 'f') {
            if (consume("false")) return Value(false);
            return std::nullopt;
        }
        if (c == '"') {
            auto s = parse_string();
            if (!s) return std::nullopt;
            return Value(std::move(*s));
        }
        if (c == '[') {
            ++pos_;
            skip_ws();
            Array arr;
            if (pos_ < src_.size() && src_[pos_] == ']') {
                ++pos_;
                return Value(std::move(arr));
            }
            while (true) {
                auto elem = parse_value(depth + 1);
                if (!elem) return std::nullopt;
                arr.push_back(std::move(*elem));
                skip_ws();
                if (pos_ >= src_.size()) return std::nullopt;
                if (src_[pos_] == ']') {
                    ++pos_;
                    return Value(std::move(arr));
                }
                if (src_[pos_] != ',') return std::nullopt;
                ++pos_;
            }
        }
        if (c == '{') {
            ++pos_;
            skip_ws();
            Object obj;
            if (pos_ < src_.size() && src_[pos_] == '}') {
                ++pos_;
                return Value(std::move(obj));
            }
            while (true) {
                skip_ws();
                auto key = parse_string();
                if (!key) return std::nullopt;
                if (opts_.reject_duplicate_keys) {
                    for (const auto& [existing, _] : obj) {
                        if (existing == *key) return std::nullopt;
                    }
                }
                skip_ws();
                if (pos_ >= src_.size() || src_[pos_] != ':') return std::nullopt;
                ++pos_;
                auto val = parse_value(depth + 1);
                if (!val) return std::nullopt;
                obj.emplace_back(std::move(*key), std::move(*val));
                skip_ws();
                if (pos_ >= src_.size()) return std::nullopt;
                if (src_[pos_] == '}') {
                    ++pos_;
                    return Value(std::move(obj));
                }
                if (src_[pos_] != ',') return std::nullopt;
                ++pos_;
            }
        }
        return parse_number();
    }
};

void write_quoted_into(std::string& out, std::string_view raw) {
    static constexpr char hex[] = "0123456789abcdef";
    out.push_back('"');
    for (unsigned char ch : raw) {
        switch (ch) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (ch < 0x20u) {
                    out += "\\u00";
                    out.push_back(hex[ch >> 4]);
                    out.push_back(hex[ch & 0x0f]);
                } else {
                    out.push_back(static_cast<char>(ch));
                }
                break;
        }
    }
    out.push_back('"');
}

void stringify_into(std::string& out, const Value& val) {
    std::visit(
        [&](const auto& v) {
            using T = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<T, std::nullptr_t>) {
                out += "null";
            } else if constexpr (std::is_same_v<T, bool>) {
                out += (v ? "true" : "false");
            } else if constexpr (std::is_same_v<T, std::int64_t>) {
                out += std::to_string(v);
            } else if constexpr (std::is_same_v<T, double>) {
                if (!std::isfinite(v)) out += "null";
                else out += std::format("{}", v);
            } else if constexpr (std::is_same_v<T, std::string>) {
                write_quoted_into(out, v);
            } else if constexpr (std::is_same_v<T, Array>) {
                out.push_back('[');
                for (std::size_t i = 0; i < v.size(); ++i) {
                    if (i > 0) out.push_back(',');
                    stringify_into(out, v[i]);
                }
                out.push_back(']');
            } else if constexpr (std::is_same_v<T, Object>) {
                out.push_back('{');
                for (std::size_t i = 0; i < v.size(); ++i) {
                    if (i > 0) out.push_back(',');
                    write_quoted_into(out, v[i].first);
                    out.push_back(':');
                    stringify_into(out, v[i].second);
                }
                out.push_back('}');
            }
        },
        val.data);
}

} // namespace

std::optional<Value> parse(std::string_view json_text, ParseOptions opts) {
    return Parser(json_text, opts).parse_root();
}

std::optional<Value> parse(std::span<const std::uint8_t> utf8_bytes, ParseOptions opts) {
    return parse(std::string_view(reinterpret_cast<const char*>(utf8_bytes.data()), utf8_bytes.size()), opts);
}

std::string stringify(const Value& val) {
    std::string out;
    out.reserve(128);
    stringify_into(out, val);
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
