module;

#if defined(__aarch64__) || defined(__ARM_NEON)
#include <arm_neon.h>
#elif defined(__x86_64__) || defined(_M_X64)
#include <emmintrin.h>
#endif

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

// Find first JSON-special byte (< 0x20, '"', or '\\') using 16-byte SIMD scan.
[[nodiscard]] inline std::size_t find_json_special(const char* data, std::size_t pos, std::size_t n) noexcept {
#if defined(__aarch64__) || defined(__ARM_NEON)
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
#elif (defined(__x86_64__) || defined(_M_X64)) && defined(__SSE2__)
    const __m128i v_quot = _mm_set1_epi8('"');
    const __m128i v_bsl  = _mm_set1_epi8('\\');
    const __m128i v_ctrl = _mm_set1_epi8(0x1F);
    const __m128i zero = _mm_setzero_si128();
    while (pos + 16 <= n) {
        const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(data + pos));
        // Unsigned byte < 0x20 iff subs_epu8(0x1F, v) > 0? Wait: v <= 0x1F iff subs_epu8(v, 0x1F) == 0!
        const __m128i is_ctrl = _mm_cmpeq_epi8(_mm_subs_epu8(v, v_ctrl), zero);
        const __m128i hit = _mm_or_si128(_mm_or_si128(is_ctrl, _mm_cmpeq_epi8(v, v_quot)), _mm_cmpeq_epi8(v, v_bsl));
        const unsigned mask = static_cast<unsigned>(_mm_movemask_epi8(hit));
        if (mask != 0) return pos + static_cast<std::size_t>(std::countr_zero(mask));
        pos += 16;
    }
#endif
    while (pos < n) {
        const auto c = static_cast<unsigned char>(data[pos]);
        if (c < 0x20u || c == '"' || c == '\\') return pos;
        ++pos;
    }
    return n;
}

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
        const std::size_t start = pos_;
        const std::size_t n = src_.size();
        const char* data = src_.data();

        // Fast zero-escape path (99% of JSON strings): single SIMD scan + single allocation!
        const std::size_t first_special = find_json_special(data, pos_, n);
        if (first_special < n && data[first_special] == '"') {
            pos_ = first_special + 1;
            return std::string(data + start, first_special - start);
        }

        std::string out;
        if (first_special > start) out.append(data + start, first_special - start);
        pos_ = first_special;
        while (pos_ < n) {
            const std::size_t next_sp = find_json_special(data, pos_, n);
            if (next_sp > pos_) {
                out.append(data + pos_, next_sp - pos_);
                pos_ = next_sp;
                if (pos_ >= n) return std::nullopt;
            }
            const char c = data[pos_++];
            if (c == '"') return out;
            if (static_cast<unsigned char>(c) < 0x20u) return std::nullopt;
            if (pos_ >= n) return std::nullopt;
            const char esc = data[pos_++];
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
        // Fast-path exact IEEE-754 double parse (Clinger's theorem: <=15 sig digits & 10^0..10^22 are exact -> single correctly-rounded div)
        // Falls back to stack-buffered std::strtod (portable across libc++ 19 and macOS 15 where std::from_chars(double) is absent).
        auto parse_double_fast = [](std::string_view tok) noexcept -> std::optional<double> {
            static constexpr double kPow10[23] = {
                1e0,  1e1,  1e2,  1e3,  1e4,  1e5,  1e6,  1e7,
                1e8,  1e9,  1e10, 1e11, 1e12, 1e13, 1e14, 1e15,
                1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22
            };
            std::size_t i = 0;
            const std::size_t n = tok.size();
            const bool neg = (i < n && tok[i] == '-');
            if (neg) ++i;
            std::uint64_t mant = 0;
            int sig_digits = 0;
            int frac_digits = 0;
            bool in_frac = false;
            bool fast_ok = true;
            for (; i < n; ++i) {
                char c = tok[i];
                if (c >= '0' && c <= '9') {
                    if (mant != 0 || c != '0') {
                        if (++sig_digits > 15) { fast_ok = false; break; }
                    }
                    mant = mant * 10ULL + static_cast<std::uint64_t>(c - '0');
                    if (in_frac) {
                        if (++frac_digits > 22) { fast_ok = false; break; }
                    }
                } else if (c == '.' && !in_frac) {
                    in_frac = true;
                } else {
                    fast_ok = false;
                    break;
                }
            }
            if (fast_ok) {
                double dv = (frac_digits == 0) ? static_cast<double>(mant)
                                               : (static_cast<double>(mant) / kPow10[frac_digits]);
                return neg ? -dv : dv;
            }
            char stack_buf[64];
            std::string heap_buf;
            const char* cstr = nullptr;
            if (n < sizeof(stack_buf)) {
                std::memcpy(stack_buf, tok.data(), n);
                stack_buf[n] = '\0';
                cstr = stack_buf;
            } else {
                heap_buf.assign(tok);
                cstr = heap_buf.c_str();
            }
            char* endp = nullptr;
            double dv = std::strtod(cstr, &endp);
            if (!endp || static_cast<std::size_t>(endp - cstr) != n || !std::isfinite(dv)) return std::nullopt;
            return dv;
        };
        auto dv = parse_double_fast(token);
        if (!dv) return std::nullopt;
        return Value(*dv);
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
            std::unordered_set<std::string> large_seen;
            while (true) {
                skip_ws();
                auto key = parse_string();
                if (!key) return std::nullopt;
                if (opts_.reject_duplicate_keys) {
                    if (obj.size() < 16) {
                        for (const auto& [existing, _] : obj) {
                            if (existing == *key) return std::nullopt;
                        }
                    } else {
                        if (large_seen.empty()) {
                            large_seen.reserve(obj.size() * 2);
                            for (const auto& [existing, _] : obj) large_seen.insert(existing);
                        }
                        if (!large_seen.insert(*key).second) return std::nullopt;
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
    const char* data = raw.data();
    const std::size_t n = raw.size();
    std::size_t pos = 0;
    while (pos < n) {
        const std::size_t next_sp = find_json_special(data, pos, n);
        if (next_sp > pos) {
            out.append(data + pos, next_sp - pos);
            pos = next_sp;
            if (pos >= n) break;
        }
        const auto ch = static_cast<unsigned char>(data[pos++]);
        switch (ch) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                out += "\\u00";
                out.push_back(hex[ch >> 4]);
                out.push_back(hex[ch & 0x0f]);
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
                char buf[32];
                auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), v);
                if (ec == std::errc{}) out.append(buf, static_cast<std::size_t>(ptr - buf));
            } else if constexpr (std::is_same_v<T, double>) {
                if (!std::isfinite(v)) {
                    out += "null";
                } else {
                    char buf[32];
                    auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), v);
                    if (ec == std::errc{}) out.append(buf, static_cast<std::size_t>(ptr - buf));
                    else out += std::format("{}", v);
                }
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
