module fsus.pg;

import std;
import fsus.types;
import fsus.sys;
import fsus.crypto;

namespace fsus::pg {

namespace {

constexpr std::int64_t kPgEpochUnixMs = 946'684'800'000LL; // 2000-01-01T00:00:00Z

[[nodiscard]] std::string trim_ascii(std::string_view sv) {
    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r' || sv.front() == '\n')) sv.remove_prefix(1);
    while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r' || sv.back() == '\n')) sv.remove_suffix(1);
    return std::string(sv);
}

[[nodiscard]] std::string to_lower_ascii(std::string_view sv) {
    std::string out(sv);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

[[nodiscard]] std::string pct_decode(std::string_view s) {
    auto hex_nib = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    std::string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size()) {
            int hi = hex_nib(s[i + 1]);
            int lo = hex_nib(s[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        out.push_back(s[i]);
    }
    return out;
}

// Compact RFC 1321 MD5 solely for legacy PG auth_type==5 compatibility
[[nodiscard]] std::array<std::uint8_t, 16> md5_digest(std::span<const std::uint8_t> msg) noexcept {
    static constexpr std::array<std::uint32_t, 64> K = {
        0xd76aa478u,0xe8c7b756u,0x242070dbu,0xc1bdceeeu,0xf57c0fafu,0x4787c62au,0xa8304613u,0xfd469501u,
        0x698098d8u,0x8b44f7afu,0xffff5bb1u,0x895cd7beu,0x6b901122u,0xfd987193u,0xa679438eu,0x49b40821u,
        0xf61e2562u,0xc040b340u,0x265e5a51u,0xe9b6c7aau,0xd62f105du,0x02441453u,0xd8a1e681u,0xe7d3fbc8u,
        0x21e1cde6u,0xc33707d6u,0xf4d50d87u,0x455a14edu,0xa9e3e905u,0xfcefa3f8u,0x676f02d9u,0x8d2a4c8au,
        0xfffa3942u,0x8771f681u,0x6d9d6122u,0xfde5380cu,0xa4beea44u,0x4bdecfa9u,0xf6bb4b60u,0xbebfbc70u,
        0x289b7ec6u,0xeaa127fau,0xd4ef3085u,0x04881d05u,0xd9d4d039u,0xe6db99e5u,0x1fa27cf8u,0xc4ac5665u,
        0xf4292244u,0x432aff97u,0xab9423a7u,0xfc93a039u,0x655b59c3u,0x8f0ccc92u,0xffeff47du,0x85845dd1u,
        0x6fa87e4fu,0xfe2ce6e0u,0xa3014314u,0x4e0811a1u,0xf7537e82u,0xbd3af235u,0x2ad7d2bbu,0xeb86d391u
    };
    static constexpr std::array<int, 64> S = {
        7,12,17,22,7,12,17,22,7,12,17,22,7,12,17,22,
        5, 9,14,20,5, 9,14,20,5, 9,14,20,5, 9,14,20,
        4,11,16,23,4,11,16,23,4,11,16,23,4,11,16,23,
        6,10,15,21,6,10,15,21,6,10,15,21,6,10,15,21
    };
    std::vector<std::uint8_t> padded(msg.begin(), msg.end());
    padded.push_back(0x80);
    while ((padded.size() % 64) != 56) padded.push_back(0);
    std::uint8_t bit_len[8];
    write_u64_le(bit_len, static_cast<std::uint64_t>(msg.size()) * 8ULL);
    padded.insert(padded.end(), bit_len, bit_len + 8);

    std::uint32_t a0 = 0x67452301u, b0 = 0xefcdab89u, c0 = 0x98badcfeu, d0 = 0x10325476u;
    for (std::size_t off = 0; off < padded.size(); off += 64) {
        std::uint32_t M[16];
        for (int i = 0; i < 16; ++i) M[i] = read_u32_le(padded.data() + off + i * 4);
        std::uint32_t A = a0, B = b0, C = c0, D = d0;
        for (int i = 0; i < 64; ++i) {
            std::uint32_t F = 0;
            int g = 0;
            if (i < 16) { F = (B & C) | ((~B) & D); g = i; }
            else if (i < 32) { F = (D & B) | ((~D) & C); g = (5 * i + 1) % 16; }
            else if (i < 48) { F = B ^ C ^ D; g = (3 * i + 5) % 16; }
            else { F = C ^ (B | (~D)); g = (7 * i) % 16; }
            F = F + A + K[static_cast<std::size_t>(i)] + M[g];
            A = D;
            D = C;
            C = B;
            B = B + std::rotl(F, S[static_cast<std::size_t>(i)]);
        }
        a0 += A; b0 += B; c0 += C; d0 += D;
    }
    std::array<std::uint8_t, 16> out{};
    write_u32_le(out.data() + 0, a0);
    write_u32_le(out.data() + 4, b0);
    write_u32_le(out.data() + 8, c0);
    write_u32_le(out.data() + 12, d0);
    return out;
}

void append_u8(std::vector<std::uint8_t>& b, std::uint8_t v) { b.push_back(v); }
void append_i16_be(std::vector<std::uint8_t>& b, std::int16_t v) {
    std::uint8_t t[2]; write_i16_be(t, v); b.insert(b.end(), t, t + 2);
}
void append_i32_be(std::vector<std::uint8_t>& b, std::int32_t v) {
    std::uint8_t t[4]; write_i32_be(t, v); b.insert(b.end(), t, t + 4);
}
void append_u32_be(std::vector<std::uint8_t>& b, std::uint32_t v) {
    std::uint8_t t[4]; write_u32_be(t, v); b.insert(b.end(), t, t + 4);
}
void append_cstr(std::vector<std::uint8_t>& b, std::string_view s) {
    b.insert(b.end(), reinterpret_cast<const std::uint8_t*>(s.data()), reinterpret_cast<const std::uint8_t*>(s.data()) + s.size());
    b.push_back(0);
}

class MsgBuilder {
public:
    explicit MsgBuilder(char tag, std::vector<std::uint8_t>& target) : target_(target) {
        if (tag != '\0') target_.push_back(static_cast<std::uint8_t>(tag));
        len_pos_ = target_.size();
        append_i32_be(target_, 0);
    }
    void finish() {
        auto body_len = static_cast<std::int32_t>(target_.size() - len_pos_);
        write_i32_be(target_.data() + len_pos_, body_len);
    }
private:
    std::vector<std::uint8_t>& target_;
    std::size_t len_pos_ = 0;
};

[[nodiscard]] std::int64_t parse_command_affected_rows(std::string_view tag) noexcept {
    // e.g. "INSERT 0 5", "UPDATE 3", "DELETE 1", "SELECT 10", "MOVE 2", "COPY 4"
    auto sp = tag.rfind(' ');
    if (sp == std::string_view::npos || sp + 1 >= tag.size()) return 0;
    std::string_view tail = tag.substr(sp + 1);
    std::int64_t n = 0;
    auto [ptr, ec] = std::from_chars(tail.data(), tail.data() + tail.size(), n);
    if (ec == std::errc{} && ptr == tail.data() + tail.size()) return n;
    return 0;
}

[[nodiscard]] std::int64_t parse_pg_timestamp_text_ms(std::string_view s) {
    // Formats: "2026-11-27 20:03:01.123456+00", "2026-11-27T20:03:01Z", "2026-11-27 12:03:01-08:00"
    while (!s.empty() && s.front() == ' ') s.remove_prefix(1);
    if (s.size() < 19) return 0;
    auto parse_int = [](std::string_view part) -> int {
        int v = 0;
        std::from_chars(part.data(), part.data() + part.size(), v);
        return v;
    };
    int year = parse_int(s.substr(0, 4));
    unsigned month = static_cast<unsigned>(parse_int(s.substr(5, 2)));
    unsigned day = static_cast<unsigned>(parse_int(s.substr(8, 2)));
    int hour = parse_int(s.substr(11, 2));
    int minute = parse_int(s.substr(14, 2));
    int second = parse_int(s.substr(17, 2));

    std::size_t pos = 19;
    int millis = 0;
    if (pos < s.size() && s[pos] == '.') {
        ++pos;
        int digits = 0;
        int frac = 0;
        while (pos < s.size() && s[pos] >= '0' && s[pos] <= '9') {
            if (digits < 3) {
                frac = frac * 10 + (s[pos] - '0');
                ++digits;
            }
            ++pos;
        }
        while (digits < 3) { frac *= 10; ++digits; }
        millis = frac;
    }

    int tz_offset_sec = 0;
    if (pos < s.size()) {
        char sign_ch = s[pos];
        if (sign_ch == '+' || sign_ch == '-') {
            int sign = (sign_ch == '-') ? -1 : 1;
            ++pos;
            int tz_h = 0, tz_m = 0, tz_s = 0;
            if (pos + 2 <= s.size()) {
                tz_h = parse_int(s.substr(pos, 2));
                pos += 2;
            }
            if (pos < s.size() && s[pos] == ':') ++pos;
            if (pos + 2 <= s.size() && s[pos] >= '0' && s[pos] <= '9') {
                tz_m = parse_int(s.substr(pos, 2));
                pos += 2;
            }
            if (pos < s.size() && s[pos] == ':') ++pos;
            if (pos + 2 <= s.size() && s[pos] >= '0' && s[pos] <= '9') {
                tz_s = parse_int(s.substr(pos, 2));
            }
            tz_offset_sec = sign * (tz_h * 3600 + tz_m * 60 + tz_s);
        }
    }

    std::chrono::year_month_day ymd{std::chrono::year{year}, std::chrono::month{month}, std::chrono::day{day}};
    auto days = std::chrono::sys_days{ymd}.time_since_epoch().count();
    std::int64_t total_sec = static_cast<std::int64_t>(days) * 86400LL +
                             hour * 3600LL + minute * 60LL + second - tz_offset_sec;
    return total_sec * 1000LL + millis;
}

[[nodiscard]] std::vector<std::string> parse_pg_text_array_elements(std::string_view s) {
    std::vector<std::string> out;
    while (!s.empty() && s.front() == ' ') s.remove_prefix(1);
    while (!s.empty() && s.back() == ' ') s.remove_suffix(1);
    // Optional dimension prefix "[1:3]={...}"
    auto eq = s.find('=');
    if (!s.empty() && s.front() == '[' && eq != std::string_view::npos) {
        s.remove_prefix(eq + 1);
    }
    if (s.size() < 2 || s.front() != '{' || s.back() != '}') return out;
    s = s.substr(1, s.size() - 2);
    if (s.empty()) return out;

    std::size_t i = 0;
    while (i < s.size()) {
        if (s[i] == '"') {
            ++i;
            std::string elem;
            while (i < s.size()) {
                if (s[i] == '\\' && i + 1 < s.size()) {
                    elem.push_back(s[i + 1]);
                    i += 2;
                } else if (s[i] == '"') {
                    ++i;
                    break;
                } else {
                    elem.push_back(s[i++]);
                }
            }
            out.push_back(std::move(elem));
            while (i < s.size() && s[i] != ',') ++i;
            if (i < s.size() && s[i] == ',') ++i;
        } else {
            std::size_t comma = s.find(',', i);
            std::string_view raw = (comma == std::string_view::npos) ? s.substr(i) : s.substr(i, comma - i);
            if (raw != "NULL" && raw != "null") {
                out.emplace_back(raw);
            }
            if (comma == std::string_view::npos) break;
            i = comma + 1;
        }
    }
    return out;
}

} // namespace

PgConnectionConfig PgConnectionConfig::parse(std::string_view conn_str) {
    PgConnectionConfig cfg;
    if (auto u = sys::getenv_opt("USER")) cfg.username = *u;
    std::string trimmed = trim_ascii(conn_str);
    if (trimmed.empty()) throw PgError("Empty PostgreSQL connection string.");

    if (trimmed.starts_with("postgresql://") || trimmed.starts_with("postgres://")) {
        auto scheme_end = trimmed.find("://");
        std::string_view rest = std::string_view(trimmed).substr(scheme_end + 3);
        std::string_view query_sv;
        if (auto qpos = rest.find('?'); qpos != std::string_view::npos) {
            query_sv = rest.substr(qpos + 1);
            rest = rest.substr(0, qpos);
        }
        std::string_view authority = rest;
        if (auto slash = rest.find('/'); slash != std::string_view::npos) {
            cfg.database = pct_decode(rest.substr(slash + 1));
            authority = rest.substr(0, slash);
        }
        if (auto at = authority.rfind('@'); at != std::string_view::npos) {
            std::string_view userinfo = authority.substr(0, at);
            authority = authority.substr(at + 1);
            if (auto col = userinfo.find(':'); col != std::string_view::npos) {
                cfg.username = pct_decode(userinfo.substr(0, col));
                cfg.password = pct_decode(userinfo.substr(col + 1));
            } else {
                cfg.username = pct_decode(userinfo);
            }
        }
        if (!authority.empty()) {
            if (authority.front() == '[') {
                auto close_br = authority.find(']');
                if (close_br == std::string_view::npos) throw PgError("Malformed IPv6 host in PostgreSQL URI.");
                cfg.host = std::string(authority.substr(1, close_br - 1));
                if (close_br + 1 < authority.size() && authority[close_br + 1] == ':') {
                    int p = 5432;
                    std::from_chars(authority.data() + close_br + 2, authority.data() + authority.size(), p);
                    cfg.port = static_cast<std::uint16_t>(p);
                }
            } else if (auto col = authority.rfind(':'); col != std::string_view::npos) {
                std::string host_dec = pct_decode(authority.substr(0, col));
                if (!host_dec.empty()) cfg.host = std::move(host_dec);
                int p = 5432;
                std::from_chars(authority.data() + col + 1, authority.data() + authority.size(), p);
                cfg.port = static_cast<std::uint16_t>(p);
            } else {
                std::string host_dec = pct_decode(authority);
                if (!host_dec.empty()) cfg.host = std::move(host_dec);
            }
        }
        while (!query_sv.empty()) {
            auto amp = query_sv.find('&');
            std::string_view pair = (amp == std::string_view::npos) ? query_sv : query_sv.substr(0, amp);
            if (auto eq = pair.find('='); eq != std::string_view::npos) {
                std::string k = to_lower_ascii(pct_decode(pair.substr(0, eq)));
                std::string v = pct_decode(pair.substr(eq + 1));
                if (k == "host") cfg.host = v;
                else if (k == "port") cfg.port = static_cast<std::uint16_t>(std::stoi(v));
                else if (k == "user" || k == "username") cfg.username = v;
                else if (k == "password") cfg.password = v;
                else if (k == "dbname" || k == "database") cfg.database = v;
                else if (k == "application_name") cfg.application_name = v;
                else if (k == "connect_timeout") cfg.connect_timeout_ms = std::stoi(v) * 1000;
            }
            if (amp == std::string_view::npos) break;
            query_sv.remove_prefix(amp + 1);
        }
    } else {
        // Npgsql / libpq key=value pairs separated by ';'
        std::size_t i = 0;
        const std::size_t n = trimmed.size();
        while (i < n) {
            while (i < n && (trimmed[i] == ';' || trimmed[i] == ' ' || trimmed[i] == '\t')) ++i;
            if (i >= n) break;
            std::size_t eq = trimmed.find('=', i);
            if (eq == std::string::npos) break;
            std::string key = to_lower_ascii(trim_ascii(std::string_view(trimmed).substr(i, eq - i)));
            i = eq + 1;
            while (i < n && (trimmed[i] == ' ' || trimmed[i] == '\t')) ++i;
            std::string val;
            if (i < n && (trimmed[i] == '\'' || trimmed[i] == '"')) {
                char q = trimmed[i++];
                while (i < n) {
                    if (trimmed[i] == q) {
                        if (i + 1 < n && trimmed[i + 1] == q) {
                            val.push_back(q);
                            i += 2;
                        } else {
                            ++i;
                            break;
                        }
                    } else {
                        val.push_back(trimmed[i++]);
                    }
                }
                while (i < n && trimmed[i] != ';') ++i;
            } else {
                std::size_t semi = trimmed.find(';', i);
                if (semi == std::string::npos) {
                    val = trim_ascii(std::string_view(trimmed).substr(i));
                    i = n;
                } else {
                    val = trim_ascii(std::string_view(trimmed).substr(i, semi - i));
                    i = semi + 1;
                }
            }
            if (key == "host" || key == "server" || key == "data source") cfg.host = val;
            else if (key == "port") cfg.port = static_cast<std::uint16_t>(std::stoi(val));
            else if (key == "database" || key == "dbname") cfg.database = val;
            else if (key == "username" || key == "user id" || key == "userid" || key == "uid" || key == "user") cfg.username = val;
            else if (key == "password" || key == "pwd") cfg.password = val;
            else if (key == "application name" || key == "application_name") cfg.application_name = val;
            else if (key == "timeout" || key == "connect timeout") cfg.connect_timeout_ms = std::max(1, std::stoi(val)) * 1000;
            else if (key == "command timeout") cfg.command_timeout_ms = std::max(1, std::stoi(val)) * 1000;
        }
    }

    if (cfg.host.starts_with('/')) {
        cfg.unix_socket_dir = cfg.host;
    }
    return cfg;
}

PgParam PgParam::boolean(bool v) {
    return PgParam{oid::Bool, false, true, {static_cast<std::uint8_t>(v ? 1 : 0)}};
}
PgParam PgParam::i16(std::int16_t v) {
    std::vector<std::uint8_t> r(2);
    write_i16_be(r.data(), v);
    return PgParam{oid::Int2, false, true, std::move(r)};
}
PgParam PgParam::i32(std::int32_t v) {
    std::vector<std::uint8_t> r(4);
    write_i32_be(r.data(), v);
    return PgParam{oid::Int4, false, true, std::move(r)};
}
PgParam PgParam::i64(std::int64_t v) {
    std::vector<std::uint8_t> r(8);
    write_i64_be(r.data(), v);
    return PgParam{oid::Int8, false, true, std::move(r)};
}
PgParam PgParam::f64(double v) {
    std::uint64_t bits = std::bit_cast<std::uint64_t>(v);
    std::vector<std::uint8_t> r(8);
    write_u64_be(r.data(), bits);
    return PgParam{oid::Float8, false, true, std::move(r)};
}
PgParam PgParam::text(std::string_view s) {
    return PgParam{oid::Text, false, false,
                   std::vector<std::uint8_t>(reinterpret_cast<const std::uint8_t*>(s.data()),
                                             reinterpret_cast<const std::uint8_t*>(s.data()) + s.size())};
}
PgParam PgParam::jsonb(std::string_view json_str) {
    return PgParam{oid::Jsonb, false, false,
                   std::vector<std::uint8_t>(reinterpret_cast<const std::uint8_t*>(json_str.data()),
                                             reinterpret_cast<const std::uint8_t*>(json_str.data()) + json_str.size())};
}
PgParam PgParam::bytea(std::span<const std::uint8_t> b) {
    return PgParam{oid::Bytea, false, true, std::vector<std::uint8_t>(b.begin(), b.end())};
}
PgParam PgParam::uuid(const Uuid& u) {
    return PgParam{oid::Uuid, false, true, std::vector<std::uint8_t>(u.bytes.begin(), u.bytes.end())};
}
PgParam PgParam::timestamptz_ms(std::int64_t unix_ms) {
    std::int64_t pg_us = (unix_ms - kPgEpochUnixMs) * 1000LL;
    std::vector<std::uint8_t> r(8);
    write_i64_be(r.data(), pg_us);
    return PgParam{oid::Timestamptz, false, true, std::move(r)};
}
PgParam PgParam::i32_array(std::span<const std::int32_t> vals) {
    std::string s = "{";
    for (std::size_t i = 0; i < vals.size(); ++i) {
        if (i > 0) s.push_back(',');
        s += std::to_string(vals[i]);
    }
    s.push_back('}');
    return PgParam{oid::Int4Array, false, false,
                   std::vector<std::uint8_t>(reinterpret_cast<const std::uint8_t*>(s.data()),
                                             reinterpret_cast<const std::uint8_t*>(s.data()) + s.size())};
}
PgParam PgParam::i64_array(std::span<const std::int64_t> vals) {
    std::string s = "{";
    for (std::size_t i = 0; i < vals.size(); ++i) {
        if (i > 0) s.push_back(',');
        s += std::to_string(vals[i]);
    }
    s.push_back('}');
    return PgParam{oid::Int8Array, false, false,
                   std::vector<std::uint8_t>(reinterpret_cast<const std::uint8_t*>(s.data()),
                                             reinterpret_cast<const std::uint8_t*>(s.data()) + s.size())};
}
PgParam PgParam::text_array(std::span<const std::string> vals) {
    std::string s = "{";
    for (std::size_t i = 0; i < vals.size(); ++i) {
        if (i > 0) s.push_back(',');
        s.push_back('"');
        for (char c : vals[i]) {
            if (c == '"' || c == '\\') s.push_back('\\');
            s.push_back(c);
        }
        s.push_back('"');
    }
    s.push_back('}');
    return PgParam{oid::TextArray, false, false,
                   std::vector<std::uint8_t>(reinterpret_cast<const std::uint8_t*>(s.data()),
                                             reinterpret_cast<const std::uint8_t*>(s.data()) + s.size())};
}
PgParam PgParam::date_array(std::span<const std::string> iso_dates) {
    std::string s = "{";
    for (std::size_t i = 0; i < iso_dates.size(); ++i) {
        if (i > 0) s.push_back(',');
        s += iso_dates[i];
    }
    s.push_back('}');
    return PgParam{oid::DateArray, false, false,
                   std::vector<std::uint8_t>(reinterpret_cast<const std::uint8_t*>(s.data()),
                                             reinterpret_cast<const std::uint8_t*>(s.data()) + s.size())};
}
PgParam PgParam::uuid_array(std::span<const Uuid> vals) {
    std::string s = "{";
    for (std::size_t i = 0; i < vals.size(); ++i) {
        if (i > 0) s.push_back(',');
        s += vals[i].to_string();
    }
    s.push_back('}');
    return PgParam{oid::UuidArray, false, false,
                   std::vector<std::uint8_t>(reinterpret_cast<const std::uint8_t*>(s.data()),
                                             reinterpret_cast<const std::uint8_t*>(s.data()) + s.size())};
}

bool PgCell::as_bool(bool def) const {
    auto b = raw_span();
    if (is_null || b.empty()) return def;
    if (is_binary) return b[0] != 0;
    char c = static_cast<char>(b[0]);
    return c == 't' || c == 'T' || c == '1' || c == 'y' || c == 'Y';
}

std::int16_t PgCell::as_i16(std::int16_t def) const {
    auto b = raw_span();
    if (is_null || b.empty()) return def;
    if (is_binary && b.size() == 2) return read_i16_be(b.data());
    auto sv = as_str_view();
    std::int16_t v = def;
    std::from_chars(sv.data(), sv.data() + sv.size(), v);
    return v;
}

std::int32_t PgCell::as_i32(std::int32_t def) const {
    auto b = raw_span();
    if (is_null || b.empty()) return def;
    if (is_binary) {
        if (b.size() == 4) return read_i32_be(b.data());
        if (b.size() == 2) return read_i16_be(b.data());
    }
    auto sv = as_str_view();
    std::int32_t v = def;
    std::from_chars(sv.data(), sv.data() + sv.size(), v);
    return v;
}

std::int64_t PgCell::as_i64(std::int64_t def) const {
    auto b = raw_span();
    if (is_null || b.empty()) return def;
    if (is_binary) {
        if (b.size() == 8) return read_i64_be(b.data());
        if (b.size() == 4) return read_i32_be(b.data());
        if (b.size() == 2) return read_i16_be(b.data());
    }
    auto sv = as_str_view();
    std::int64_t v = def;
    std::from_chars(sv.data(), sv.data() + sv.size(), v);
    return v;
}

double PgCell::as_f64(double def) const {
    auto b = raw_span();
    if (is_null || b.empty()) return def;
    if (is_binary) {
        if (b.size() == 8) return std::bit_cast<double>(read_u64_be(b.data()));
        if (b.size() == 4) return static_cast<double>(std::bit_cast<float>(read_u32_be(b.data())));
    }
    std::string s = as_str();
    char* endp = nullptr;
    double v = std::strtod(s.c_str(), &endp);
    return (endp == s.c_str()) ? def : v;
}

std::string PgCell::as_str() const {
    if (is_null) return {};
    if (is_binary) {
        auto b = raw_span();
        if (type_oid == oid::Bool && b.size() == 1) return b[0] ? "t" : "f";
        if (type_oid == oid::Int2 && b.size() == 2) return std::to_string(read_i16_be(b.data()));
        if (type_oid == oid::Int4 && b.size() == 4) return std::to_string(read_i32_be(b.data()));
        if (type_oid == oid::Int8 && b.size() == 8) return std::to_string(read_i64_be(b.data()));
        if (type_oid == oid::Oid && b.size() == 4) return std::to_string(read_u32_be(b.data()));
        if (type_oid == oid::Uuid && b.size() == 16) return as_uuid().to_string();
        if ((type_oid == oid::Timestamptz || type_oid == oid::Timestamp) && b.size() == 8) {
            return format_iso8601_utc(as_unix_ms());
        }
        if (type_oid == oid::Bytea) return "\\x" + to_lower_hex(b);
    }
    return std::string(as_str_view());
}

std::string_view PgCell::as_str_view() const noexcept {
    auto b = raw_span();
    if (is_null || b.empty()) return {};
    return std::string_view(reinterpret_cast<const char*>(b.data()), b.size());
}

std::vector<std::uint8_t> PgCell::as_bytes() const {
    if (is_null) return {};
    auto b = raw_span();
    if (is_binary) return std::vector<std::uint8_t>(b.begin(), b.end());
    auto sv = as_str_view();
    if (sv.starts_with("\\x") || sv.starts_with("\\X")) {
        if (auto dec = from_hex(sv.substr(2), false)) return *dec;
        return {};
    }
    std::vector<std::uint8_t> out;
    out.reserve(sv.size());
    for (std::size_t i = 0; i < sv.size(); ++i) {
        if (sv[i] == '\\' && i + 1 < sv.size()) {
            if (sv[i + 1] == '\\') {
                out.push_back('\\');
                ++i;
            } else if (i + 3 < sv.size() && sv[i + 1] >= '0' && sv[i + 1] <= '3') {
                int oct = (sv[i + 1] - '0') * 64 + (sv[i + 2] - '0') * 8 + (sv[i + 3] - '0');
                out.push_back(static_cast<std::uint8_t>(oct));
                i += 3;
            } else {
                out.push_back(static_cast<std::uint8_t>(sv[i]));
            }
        } else {
            out.push_back(static_cast<std::uint8_t>(sv[i]));
        }
    }
    return out;
}

Uuid PgCell::as_uuid() const {
    if (is_null) return Uuid{};
    auto b = raw_span();
    if (is_binary && b.size() == 16) {
        Uuid u{};
        std::memcpy(u.bytes.data(), b.data(), 16);
        return u;
    }
    if (auto u = Uuid::parse(as_str_view())) return *u;
    return Uuid{};
}

std::int64_t PgCell::as_unix_ms() const {
    auto b = raw_span();
    if (is_null || b.empty()) return 0;
    if (is_binary && b.size() == 8) {
        std::int64_t pg_us = read_i64_be(b.data());
        return kPgEpochUnixMs + (pg_us / 1000LL);
    }
    return parse_pg_timestamp_text_ms(as_str_view());
}

std::vector<std::int32_t> PgCell::as_i32_array() const {
    std::vector<std::int32_t> out;
    if (is_null || raw_span().empty()) return out;
    for (const auto& el : parse_pg_text_array_elements(as_str_view())) {
        std::int32_t v = 0;
        std::from_chars(el.data(), el.data() + el.size(), v);
        out.push_back(v);
    }
    return out;
}

std::vector<std::int64_t> PgCell::as_i64_array() const {
    std::vector<std::int64_t> out;
    if (is_null || raw_span().empty()) return out;
    for (const auto& el : parse_pg_text_array_elements(as_str_view())) {
        std::int64_t v = 0;
        std::from_chars(el.data(), el.data() + el.size(), v);
        out.push_back(v);
    }
    return out;
}

std::vector<std::string> PgCell::as_text_array() const {
    if (is_null || raw_span().empty()) return {};
    return parse_pg_text_array_elements(as_str_view());
}

namespace {

[[nodiscard]] constexpr bool supports_binary_result_oid(std::uint32_t type_oid) noexcept {
    switch (type_oid) {
        case oid::Bool:
        case oid::Int2:
        case oid::Int4:
        case oid::Int8:
        case oid::Oid:
        case oid::Float4:
        case oid::Float8:
        case oid::Bytea:
        case oid::Uuid:
        case oid::Timestamp:
        case oid::Timestamptz:
            return true;
        default:
            return false;
    }
}

} // namespace

struct PgConnection::Impl {
    struct ColDesc {
        std::string name;
        std::uint32_t type_oid = 0;
        bool is_binary = false;
        bool want_binary = false;
    };
    struct CachedStmt {
        std::string name;
        std::vector<ColDesc> cols;
    };

    PgConnectionConfig cfg;
    sys::BlockingSocket sock;
    std::int32_t backend_pid = 0;
    std::int32_t secret_key = 0;
    char tx_status = 'I';
    bool healthy = false;
    std::uint64_t next_stmt_seq = 0;
    std::unordered_map<std::string, CachedStmt> prepared_cache;
    std::deque<PgNotification> pending_notifications;
    std::vector<std::uint8_t> reusable_pkt;

    static PgNotification parse_notification(std::span<const std::uint8_t> body) {
        PgNotification n;
        if (body.size() < 5) return n;
        n.backend_pid = read_i32_be(body.data());
        std::size_t off = 4;
        std::size_t nul1 = off;
        while (nul1 < body.size() && body[nul1] != 0) ++nul1;
        n.channel.assign(reinterpret_cast<const char*>(body.data() + off), nul1 - off);
        off = std::min(body.size(), nul1 + 1);
        std::size_t nul2 = off;
        while (nul2 < body.size() && body[nul2] != 0) ++nul2;
        n.payload.assign(reinterpret_cast<const char*>(body.data() + off), nul2 - off);
        return n;
    }

    struct RawMsg {
        char type = 0;
        std::vector<std::uint8_t> body;
    };

    RawMsg read_message() {
        std::uint8_t hdr[5];
        try {
            sock.read_exact(hdr);
        } catch (const std::exception& e) {
            healthy = false;
            throw PgError(std::format("PostgreSQL socket read failed: {}", e.what()));
        }
        char type = static_cast<char>(hdr[0]);
        std::int32_t len = read_i32_be(hdr + 1);
        if (len < 4 || len > 256 * 1024 * 1024) {
            healthy = false;
            throw PgError("Invalid PostgreSQL wire message length.");
        }
        RawMsg m;
        m.type = type;
        if (len > 4) {
            m.body.resize(static_cast<std::size_t>(len - 4));
            try {
                sock.read_exact(m.body);
            } catch (const std::exception& e) {
                healthy = false;
                throw PgError(std::format("PostgreSQL message body read failed: {}", e.what()));
            }
        }
        return m;
    }

    static PgError decode_error_response(std::span<const std::uint8_t> body) {
        std::string msg = "PostgreSQL error";
        std::string state;
        std::string detail;
        std::string cname;
        std::size_t i = 0;
        while (i < body.size() && body[i] != 0) {
            char code = static_cast<char>(body[i++]);
            std::size_t nul = i;
            while (nul < body.size() && body[nul] != 0) ++nul;
            std::string_view val(reinterpret_cast<const char*>(body.data() + i), nul - i);
            if (code == 'M') msg = std::string(val);
            else if (code == 'C') state = std::string(val);
            else if (code == 'D') detail = std::string(val);
            else if (code == 'n') cname = std::string(val);
            i = (nul < body.size()) ? nul + 1 : body.size();
        }
        return PgError(msg, state, detail, cname);
    }

    void perform_scram_sha256() {
        std::array<std::uint8_t, 18> rnd{};
        sys::fill_entropy(rnd);
        std::string client_nonce = base64_encode(rnd);
        std::string client_first_bare = "n=,r=" + client_nonce;
        std::string client_first_full = "n,," + client_first_bare;

        std::vector<std::uint8_t> out;
        {
            MsgBuilder mb('p', out);
            append_cstr(out, "SCRAM-SHA-256");
            append_i32_be(out, static_cast<std::int32_t>(client_first_full.size()));
            out.insert(out.end(), client_first_full.begin(), client_first_full.end());
            mb.finish();
        }
        sock.write_all(out);

        auto cont = read_message();
        if (cont.type == 'E') throw decode_error_response(cont.body);
        if (cont.type != 'R' || cont.body.size() < 4 || read_i32_be(cont.body.data()) != 11) {
            throw PgError("Expected AuthenticationSASLContinue from PostgreSQL.");
        }
        std::string_view server_first(reinterpret_cast<const char*>(cont.body.data() + 4), cont.body.size() - 4);

        std::string server_nonce;
        std::string salt_b64;
        std::uint32_t iterations = 0;
        std::size_t pos = 0;
        while (pos < server_first.size()) {
            auto comma = server_first.find(',', pos);
            std::string_view attr = (comma == std::string_view::npos) ? server_first.substr(pos) : server_first.substr(pos, comma - pos);
            if (attr.starts_with("r=")) server_nonce = std::string(attr.substr(2));
            else if (attr.starts_with("s=")) salt_b64 = std::string(attr.substr(2));
            else if (attr.starts_with("i=")) {
                auto iv = attr.substr(2);
                std::from_chars(iv.data(), iv.data() + iv.size(), iterations);
            }
            if (comma == std::string_view::npos) break;
            pos = comma + 1;
        }
        if (!server_nonce.starts_with(client_nonce) || salt_b64.empty() || iterations < 1) {
            throw PgError("Invalid SCRAM-SHA-256 server-first-message.");
        }
        auto salt_opt = base64_decode(salt_b64);
        if (!salt_opt) throw PgError("Invalid SCRAM-SHA-256 salt base64.");

        auto pw_bytes = std::span<const std::uint8_t>(
            reinterpret_cast<const std::uint8_t*>(cfg.password.data()), cfg.password.size());
        auto salted_pw_vec = crypto::pbkdf2_hmac_sha256(pw_bytes, *salt_opt, iterations);

        static constexpr std::string_view kClientKeyLabel = "Client Key";
        static constexpr std::string_view kServerKeyLabel = "Server Key";
        auto client_key = crypto::hmac_sha256(salted_pw_vec,
            std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(kClientKeyLabel.data()), kClientKeyLabel.size()));
        auto stored_key = crypto::Sha256::hash(client_key);

        std::string client_final_without_proof = "c=biws,r=" + server_nonce;
        std::string auth_message = client_first_bare + "," + std::string(server_first) + "," + client_final_without_proof;
        auto auth_bytes = std::span<const std::uint8_t>(
            reinterpret_cast<const std::uint8_t*>(auth_message.data()), auth_message.size());

        auto client_sig = crypto::hmac_sha256(stored_key, auth_bytes);
        std::array<std::uint8_t, 32> client_proof{};
        for (std::size_t i = 0; i < 32; ++i) client_proof[i] = client_key[i] ^ client_sig[i];

        auto server_key = crypto::hmac_sha256(salted_pw_vec,
            std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(kServerKeyLabel.data()), kServerKeyLabel.size()));
        auto expected_server_sig = crypto::hmac_sha256(server_key, auth_bytes);

        std::string client_final = client_final_without_proof + ",p=" + base64_encode(client_proof);
        out.clear();
        {
            MsgBuilder mb('p', out);
            out.insert(out.end(), client_final.begin(), client_final.end());
            mb.finish();
        }
        sock.write_all(out);

        auto fin = read_message();
        if (fin.type == 'E') throw decode_error_response(fin.body);
        if (fin.type != 'R' || fin.body.size() < 4 || read_i32_be(fin.body.data()) != 12) {
            throw PgError("Expected AuthenticationSASLFinal from PostgreSQL.");
        }
        std::string_view server_final(reinterpret_cast<const char*>(fin.body.data() + 4), fin.body.size() - 4);
        std::string expected_v = "v=" + base64_encode(expected_server_sig);
        if (server_final != expected_v && !server_final.starts_with(expected_v + ",")) {
            throw PgError("SCRAM-SHA-256 server signature verification failed.");
        }
    }

    void connect_and_handshake() {
        if (!cfg.unix_socket_dir.empty()) {
            std::string sock_path = cfg.unix_socket_dir;
            if (!sock_path.contains(".s.PGSQL.")) {
                if (sock_path.back() == '/') sock_path.pop_back();
                sock_path += std::format("/.s.PGSQL.{}", cfg.port);
            }
            sock = sys::BlockingSocket::connect_unix(sock_path, cfg.connect_timeout_ms);
        } else {
            sock = sys::BlockingSocket::connect_tcp(cfg.host, cfg.port, cfg.connect_timeout_ms);
        }
        sock.set_timeout_ms(cfg.command_timeout_ms);

        // StartupMessage (protocol 3.0 = 196608)
        std::vector<std::uint8_t> startup;
        {
            MsgBuilder mb('\0', startup);
            append_i32_be(startup, 196608);
            append_cstr(startup, "user");
            append_cstr(startup, cfg.username);
            if (!cfg.database.empty()) {
                append_cstr(startup, "database");
                append_cstr(startup, cfg.database);
            }
            append_cstr(startup, "client_encoding");
            append_cstr(startup, "UTF8");
            append_cstr(startup, "TimeZone");
            append_cstr(startup, "UTC");
            append_cstr(startup, "DateStyle");
            append_cstr(startup, "ISO, MDY");
            if (!cfg.application_name.empty()) {
                append_cstr(startup, "application_name");
                append_cstr(startup, cfg.application_name);
            }
            append_u8(startup, 0);
            mb.finish();
        }
        sock.write_all(startup);

        while (true) {
            auto m = read_message();
            if (m.type == 'E') {
                healthy = false;
                throw decode_error_response(m.body);
            }
            if (m.type == 'R') {
                if (m.body.size() < 4) throw PgError("Truncated Authentication message.");
                std::int32_t auth_type = read_i32_be(m.body.data());
                if (auth_type == 0) {
                    continue; // AuthenticationOk
                } else if (auth_type == 3) {
                    // CleartextPassword
                    std::vector<std::uint8_t> pw_msg;
                    MsgBuilder mb('p', pw_msg);
                    append_cstr(pw_msg, cfg.password);
                    mb.finish();
                    sock.write_all(pw_msg);
                } else if (auth_type == 5) {
                    // MD5Password
                    if (m.body.size() < 8) throw PgError("Truncated MD5 salt.");
                    std::string inner_in = cfg.password + cfg.username;
                    auto inner_md5 = md5_digest(std::span<const std::uint8_t>(
                        reinterpret_cast<const std::uint8_t*>(inner_in.data()), inner_in.size()));
                    std::string inner_hex = to_lower_hex(inner_md5);
                    std::vector<std::uint8_t> outer_in(inner_hex.begin(), inner_hex.end());
                    outer_in.insert(outer_in.end(), m.body.begin() + 4, m.body.begin() + 8);
                    auto outer_md5 = md5_digest(outer_in);
                    std::string resp_pw = "md5" + to_lower_hex(outer_md5);
                    std::vector<std::uint8_t> pw_msg;
                    MsgBuilder mb('p', pw_msg);
                    append_cstr(pw_msg, resp_pw);
                    mb.finish();
                    sock.write_all(pw_msg);
                } else if (auth_type == 10) {
                    perform_scram_sha256();
                } else {
                    throw PgError(std::format("Unsupported PostgreSQL authentication method: {}", auth_type));
                }
            } else if (m.type == 'K') {
                if (m.body.size() >= 8) {
                    backend_pid = read_i32_be(m.body.data());
                    secret_key = read_i32_be(m.body.data() + 4);
                }
            } else if (m.type == 'S' || m.type == 'N') {
                continue;
            } else if (m.type == 'Z') {
                if (!m.body.empty()) tx_status = static_cast<char>(m.body[0]);
                healthy = true;
                break;
            }
        }
    }

    static std::vector<ColDesc> parse_row_description(std::span<const std::uint8_t> body) {
        std::vector<ColDesc> cols;
        if (body.size() < 2) return cols;
        std::int16_t count = read_i16_be(body.data());
        if (count <= 0) return cols;
        cols.reserve(static_cast<std::size_t>(count));
        std::size_t off = 2;
        for (std::int16_t i = 0; i < count && off < body.size(); ++i) {
            std::size_t nul = off;
            while (nul < body.size() && body[nul] != 0) ++nul;
            ColDesc cd;
            cd.name.assign(reinterpret_cast<const char*>(body.data() + off), nul - off);
            off = nul + 1;
            if (off + 18 > body.size()) break;
            cd.type_oid = read_u32_be(body.data() + off + 6);
            std::int16_t fmt = read_i16_be(body.data() + off + 16);
            cd.is_binary = (fmt == 1);
            cd.want_binary = supports_binary_result_oid(cd.type_oid);
            off += 18;
            cols.push_back(std::move(cd));
        }
        return cols;
    }

    static PgRow parse_data_row(std::span<const std::uint8_t> body, std::span<const ColDesc> cols) {
        PgRow row;
        if (body.size() < 2) return row;
        std::int16_t count = read_i16_be(body.data());
        if (count <= 0) return row;
        row.cells.resize(static_cast<std::size_t>(count));
        std::size_t off = 2;
        for (std::int16_t i = 0; i < count && off + 4 <= body.size(); ++i) {
            std::int32_t len = read_i32_be(body.data() + off);
            off += 4;
            auto& cell = row.cells[static_cast<std::size_t>(i)];
            if (static_cast<std::size_t>(i) < cols.size()) {
                cell.type_oid = cols[static_cast<std::size_t>(i)].type_oid;
                cell.is_binary = cols[static_cast<std::size_t>(i)].is_binary;
            }
            if (len < 0) {
                cell.is_null = true;
            } else {
                auto ulen = static_cast<std::size_t>(len);
                if (off + ulen > body.size()) throw PgError("Truncated PostgreSQL DataRow cell.");
                cell.assign_bytes(body.data() + off, ulen);
                off += ulen;
            }
        }
        return row;
    }
};

PgConnection::PgConnection(const PgConnectionConfig& cfg) : impl_(std::make_unique<Impl>()) {
    impl_->cfg = cfg;
    impl_->connect_and_handshake();
}

PgConnection::~PgConnection() { close(); }
PgConnection::PgConnection(PgConnection&&) noexcept = default;
PgConnection& PgConnection::operator=(PgConnection&&) noexcept = default;

std::int32_t PgConnection::backend_pid() const noexcept { return impl_ ? impl_->backend_pid : 0; }
std::int32_t PgConnection::secret_key() const noexcept { return impl_ ? impl_->secret_key : 0; }
bool PgConnection::is_healthy() const noexcept {
    return impl_ && impl_->healthy && impl_->sock.valid() && impl_->tx_status != 'E';
}

void PgConnection::set_command_timeout_ms(int timeout_ms) {
    if (impl_ && impl_->sock.valid()) {
        impl_->cfg.command_timeout_ms = timeout_ms;
        impl_->sock.set_timeout_ms(timeout_ms);
    }
}

void PgConnection::close() noexcept {
    if (!impl_ || !impl_->sock.valid()) return;
    if (impl_->healthy) {
        try {
            static constexpr std::uint8_t kTerm[5] = {'X', 0, 0, 0, 4};
            impl_->sock.write_all(kTerm);
        } catch (...) {}
    }
    impl_->healthy = false;
    impl_->sock.close();
}

void PgConnection::execute_batch_sql(std::string_view multi_sql) {
    if (!impl_ || !impl_->sock.valid()) throw PgError("PostgreSQL connection is closed.");
    std::vector<std::uint8_t> pkt;
    pkt.reserve(multi_sql.size() + 8);
    {
        MsgBuilder mb('Q', pkt);
        append_cstr(pkt, multi_sql);
        mb.finish();
    }
    impl_->sock.write_all(pkt);

    std::optional<PgError> pending_err;
    while (true) {
        auto m = impl_->read_message();
        if (m.type == 'E' && !pending_err) {
            pending_err.emplace(Impl::decode_error_response(m.body));
        } else if (m.type == 'Z') {
            if (!m.body.empty()) impl_->tx_status = static_cast<char>(m.body[0]);
            break;
        }
    }
    if (pending_err) throw *pending_err;
}

PgResult PgConnection::query(std::string_view sql, std::span<const PgParam> params) {
    if (!impl_ || !impl_->sock.valid()) throw PgError("PostgreSQL connection is closed.");

    std::string cache_key;
    cache_key.reserve(sql.size() + 1 + params.size() * 4);
    cache_key.append(sql);
    cache_key.push_back('\0');
    for (const auto& p : params) {
        char oid_buf[4];
        write_u32_le(reinterpret_cast<std::uint8_t*>(oid_buf), p.type_oid);
        cache_key.append(oid_buf, 4);
    }

    bool can_cache = (impl_->prepared_cache.size() < 512 && impl_->tx_status != 'E');
    std::string stmt_name;
    bool need_parse = true;
    const Impl::CachedStmt* cached = nullptr;
    auto it = impl_->prepared_cache.find(cache_key);
    if (it != impl_->prepared_cache.end()) {
        cached = &it->second;
        stmt_name = cached->name;
        need_parse = false;
    } else if (can_cache) {
        stmt_name = std::format("s{}", ++impl_->next_stmt_seq);
    }

    auto& pkt = impl_->reusable_pkt;
    pkt.clear();
    pkt.reserve(sql.size() + 128 + params.size() * 16);

    if (need_parse) {
        MsgBuilder mb('P', pkt);
        append_cstr(pkt, stmt_name);
        append_cstr(pkt, sql);
        append_i16_be(pkt, static_cast<std::int16_t>(params.size()));
        for (const auto& p : params) append_u32_be(pkt, p.type_oid);
        mb.finish();
    }

    {
        MsgBuilder mb('B', pkt);
        append_cstr(pkt, ""); // unnamed portal
        append_cstr(pkt, stmt_name);
        append_i16_be(pkt, static_cast<std::int16_t>(params.size()));
        for (const auto& p : params) append_i16_be(pkt, p.is_binary ? 1 : 0);
        append_i16_be(pkt, static_cast<std::int16_t>(params.size()));
        for (const auto& p : params) {
            if (p.is_null) {
                append_i32_be(pkt, -1);
            } else {
                append_i32_be(pkt, static_cast<std::int32_t>(p.raw.size()));
                pkt.insert(pkt.end(), p.raw.begin(), p.raw.end());
            }
        }
        // Cached statements: request per-column binary format (1) for fixed/binary OIDs, skipping Describe Portal!
        if (cached != nullptr && !cached->cols.empty()) {
            append_i16_be(pkt, static_cast<std::int16_t>(cached->cols.size()));
            for (const auto& cd : cached->cols) {
                append_i16_be(pkt, cd.want_binary ? 1 : 0);
            }
        } else {
            append_i16_be(pkt, 1);
            append_i16_be(pkt, 0);
        }
        mb.finish();
    }

    // Only emit Describe Portal on cache miss (eliminates RowDescription roundtrip/parsing on every hot query!)
    if (need_parse || cached == nullptr) {
        MsgBuilder mb('D', pkt);
        append_u8(pkt, static_cast<std::uint8_t>('P'));
        append_cstr(pkt, "");
        mb.finish();
    }

    {
        MsgBuilder mb('E', pkt);
        append_cstr(pkt, "");
        append_i32_be(pkt, 0);
        mb.finish();
    }

    {
        MsgBuilder mb('S', pkt);
        mb.finish();
    }

    impl_->sock.write_all(pkt);

    PgResult res;
    std::vector<Impl::ColDesc> cols_owned;
    std::span<const Impl::ColDesc> active_cols;
    if (cached != nullptr && !cached->cols.empty()) {
        active_cols = cached->cols;
        res.column_names.reserve(cached->cols.size());
        for (const auto& c : cached->cols) res.column_names.push_back(c.name);
    }

    std::optional<PgError> pending_err;
    bool parse_succeeded = !need_parse;

    while (true) {
        auto m = impl_->read_message();
        if (m.type == '1') {
            parse_succeeded = true;
        } else if (m.type == '2' || m.type == 'n' || m.type == 'N' || m.type == 'S') {
            continue;
        } else if (m.type == 'A') {
            impl_->pending_notifications.push_back(Impl::parse_notification(m.body));
        } else if (m.type == 'T') {
            cols_owned = Impl::parse_row_description(m.body);
            active_cols = cols_owned;
            res.column_names.clear();
            res.column_names.reserve(cols_owned.size());
            for (const auto& c : cols_owned) res.column_names.push_back(c.name);
        } else if (m.type == 'D') {
            res.rows.push_back(Impl::parse_data_row(m.body, active_cols));
        } else if (m.type == 'C') {
            std::size_t nul = 0;
            while (nul < m.body.size() && m.body[nul] != 0) ++nul;
            res.command_tag.assign(reinterpret_cast<const char*>(m.body.data()), nul);
            res.affected_rows = parse_command_affected_rows(res.command_tag);
        } else if (m.type == 'E' && !pending_err) {
            pending_err.emplace(Impl::decode_error_response(m.body));
        } else if (m.type == 'Z') {
            if (!m.body.empty()) impl_->tx_status = static_cast<char>(m.body[0]);
            break;
        }
    }

    if (need_parse && parse_succeeded && !stmt_name.empty() && !pending_err) {
        for (auto& c : cols_owned) c.is_binary = c.want_binary;
        impl_->prepared_cache.emplace(std::move(cache_key), Impl::CachedStmt{std::move(stmt_name), std::move(cols_owned)});
    }
    if (pending_err) {
        if (!need_parse && pending_err->sqlstate == "0A000") {
            impl_->prepared_cache.erase(cache_key);
        }
        throw *pending_err;
    }
    return res;
}

std::int64_t PgConnection::execute(std::string_view sql, std::span<const PgParam> params) {
    return query(sql, params).affected_rows;
}

std::optional<PgCell> PgConnection::scalar(std::string_view sql, std::span<const PgParam> params) {
    auto r = query(sql, params);
    if (r.empty() || r[0].size() == 0 || r[0][0].is_null) return std::nullopt;
    return std::move(r.rows[0].cells[0]);
}

std::int64_t PgConnection::copy_in_binary(std::string_view copy_sql, std::span<const std::uint8_t> binary_stream) {
    if (!impl_ || !impl_->sock.valid()) throw PgError("PostgreSQL connection is closed.");
    auto& pkt = impl_->reusable_pkt;
    pkt.clear();
    {
        MsgBuilder mb('Q', pkt);
        append_cstr(pkt, copy_sql);
        mb.finish();
    }
    impl_->sock.write_all(pkt);

    bool copy_in_ready = false;
    std::optional<PgError> pending_err;
    while (!copy_in_ready) {
        auto m = impl_->read_message();
        if (m.type == 'G') {
            copy_in_ready = true;
        } else if (m.type == 'A') {
            impl_->pending_notifications.push_back(Impl::parse_notification(m.body));
        } else if (m.type == 'E' && !pending_err) {
            pending_err.emplace(Impl::decode_error_response(m.body));
        } else if (m.type == 'Z') {
            if (!m.body.empty()) impl_->tx_status = static_cast<char>(m.body[0]);
            break;
        }
    }
    if (pending_err) throw *pending_err;
    if (!copy_in_ready) throw PgError("PostgreSQL did not enter CopyIn state.");

    // Stream binary COPY chunks via scatter-gather writev_all (64 KiB frames)
    constexpr std::size_t kChunk = 65536;
    std::size_t off = 0;
    while (off < binary_stream.size()) {
        std::size_t take = std::min<std::size_t>(kChunk, binary_stream.size() - off);
        std::uint8_t hdr[5];
        hdr[0] = 'd';
        write_i32_be(hdr + 1, static_cast<std::int32_t>(4 + take));
        std::array<std::span<const std::uint8_t>, 2> vecs = {
            std::span<const std::uint8_t>(hdr, 5),
            binary_stream.subspan(off, take),
        };
        impl_->sock.writev_all(vecs);
        off += take;
    }
    static constexpr std::uint8_t kCopyDone[5] = {'c', 0, 0, 0, 4};
    impl_->sock.write_all(kCopyDone);

    std::int64_t affected = 0;
    while (true) {
        auto m = impl_->read_message();
        if (m.type == 'C') {
            std::size_t nul = 0;
            while (nul < m.body.size() && m.body[nul] != 0) ++nul;
            affected = parse_command_affected_rows(std::string_view(reinterpret_cast<const char*>(m.body.data()), nul));
        } else if (m.type == 'A') {
            impl_->pending_notifications.push_back(Impl::parse_notification(m.body));
        } else if (m.type == 'E' && !pending_err) {
            pending_err.emplace(Impl::decode_error_response(m.body));
        } else if (m.type == 'Z') {
            if (!m.body.empty()) impl_->tx_status = static_cast<char>(m.body[0]);
            break;
        }
    }
    if (pending_err) throw *pending_err;
    return affected;
}

void PgConnection::listen(std::string_view channel) {
    for (char c : channel) {
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_')) {
            throw PgError("Invalid PostgreSQL LISTEN channel identifier.");
        }
    }
    execute_batch_sql(std::format("LISTEN {}", channel));
}

std::optional<PgNotification> PgConnection::poll_notification(int timeout_ms) {
    if (!impl_ || !impl_->sock.valid()) return std::nullopt;
    if (!impl_->pending_notifications.empty()) {
        auto n = std::move(impl_->pending_notifications.front());
        impl_->pending_notifications.pop_front();
        return n;
    }
    if (!impl_->sock.poll_readable(timeout_ms)) return std::nullopt;
    while (impl_->sock.poll_readable(0)) {
        auto m = impl_->read_message();
        if (m.type == 'A') {
            impl_->pending_notifications.push_back(Impl::parse_notification(m.body));
            break;
        }
    }
    if (impl_->pending_notifications.empty()) return std::nullopt;
    auto n = std::move(impl_->pending_notifications.front());
    impl_->pending_notifications.pop_front();
    return n;
}

PgTransaction::PgTransaction(PgConnection& conn, IsolationLevel level, bool read_only) : conn_(conn) {
    std::string begin_sql = "BEGIN ISOLATION LEVEL ";
    switch (level) {
        case IsolationLevel::ReadCommitted: begin_sql += "READ COMMITTED"; break;
        case IsolationLevel::RepeatableRead: begin_sql += "REPEATABLE READ"; break;
        case IsolationLevel::Serializable: begin_sql += "SERIALIZABLE"; break;
    }
    if (read_only) begin_sql += " READ ONLY";
    conn_.execute_batch_sql(begin_sql);
}

PgTransaction::~PgTransaction() {
    if (active_) rollback();
}

void PgTransaction::commit() {
    if (!active_) return;
    active_ = false;
    conn_.execute_batch_sql("COMMIT");
}

void PgTransaction::rollback() noexcept {
    if (!active_) return;
    active_ = false;
    try {
        conn_.execute_batch_sql("ROLLBACK");
    } catch (...) {
        conn_.close();
    }
}

PgPool::Lease::~Lease() {
    if (pool_ && conn_) {
        std::int64_t held_ns = monotonic_ns() - acquired_ns_;
        pool_->release(std::move(conn_), cls_, held_ns);
    }
}

PgPool::PgPool(PgConnectionConfig cfg, std::size_t max_connections)
    : cfg_(std::move(cfg)), max_size_(std::max<std::size_t>(1, max_connections)) {
    // 4-Class workload bulkhead quotas (PublicRead gets full pool; Background capped to never starve reads!)
    class_caps_[static_cast<std::size_t>(DbClass::PublicRead)] = max_size_;
    class_caps_[static_cast<std::size_t>(DbClass::AuthSession)] = std::max<std::size_t>(1, (max_size_ * 3) / 4);
    class_caps_[static_cast<std::size_t>(DbClass::Mutation)] = std::max<std::size_t>(1, (max_size_ * 5) / 8);
    class_caps_[static_cast<std::size_t>(DbClass::Background)] = std::max<std::size_t>(1, max_size_ / 4);
}

PgPool::~PgPool() {
    std::lock_guard lk(mu_);
    idle_.clear();
}

PgPool::Lease PgPool::acquire(DbClass cls) {
    const std::size_t ci = std::min<std::size_t>(static_cast<std::size_t>(cls), 3);
    std::unique_ptr<PgConnection> conn;
    {
        std::unique_lock lk(mu_);
        while (class_active_[ci] >= class_caps_[ci] || (idle_.empty() && active_total_ >= max_size_)) {
            cv_.wait(lk);
        }
        while (!idle_.empty()) {
            conn = std::move(idle_.back());
            idle_.pop_back();
            if (conn && conn->is_healthy()) {
                ++class_active_[ci];
                return Lease(*this, std::move(conn), cls);
            }
            --active_total_;
            conn.reset();
        }
        ++active_total_;
        ++class_active_[ci];
    }

    try {
        auto fresh = std::make_unique<PgConnection>(cfg_);
        return Lease(*this, std::move(fresh), cls);
    } catch (...) {
        std::lock_guard lk(mu_);
        --active_total_;
        if (class_active_[ci] > 0) --class_active_[ci];
        cv_.notify_all();
        throw;
    }
}

std::unique_ptr<PgConnection> PgPool::open_dedicated() const {
    return std::make_unique<PgConnection>(cfg_);
}

std::uint64_t PgPool::p99_lease_us(DbClass cls) const noexcept {
    const std::size_t ci = std::min<std::size_t>(static_cast<std::size_t>(cls), 3);
    std::array<std::uint32_t, 64> copy{};
    std::size_t cnt = 0;
    for (std::size_t i = 0; i < 64; ++i) {
        std::uint32_t v = latency_rings_[ci].samples_us[i].load(std::memory_order_relaxed);
        if (v > 0) copy[cnt++] = v;
    }
    if (cnt == 0) return 0;
    std::sort(copy.begin(), copy.begin() + static_cast<std::ptrdiff_t>(cnt));
    std::size_t idx = (cnt * 99) / 100;
    if (idx >= cnt) idx = cnt - 1;
    return copy[idx];
}

void PgPool::release(std::unique_ptr<PgConnection> conn, DbClass cls, std::int64_t held_ns) noexcept {
    const std::size_t ci = std::min<std::size_t>(static_cast<std::size_t>(cls), 3);
    if (held_ns > 0) {
        auto us = static_cast<std::uint32_t>(std::min<std::int64_t>(held_ns / 1000LL, 0xFFFFFFFFLL));
        std::uint32_t slot = latency_rings_[ci].write_idx.fetch_add(1, std::memory_order_relaxed) & 63u;
        latency_rings_[ci].samples_us[slot].store(std::max<std::uint32_t>(1, us), std::memory_order_relaxed);
    }
    bool healthy = conn && conn->is_healthy();
    std::lock_guard lk(mu_);
    if (class_active_[ci] > 0) --class_active_[ci];
    if (healthy) {
        idle_.push_back(std::move(conn));
    } else {
        --active_total_;
    }
    cv_.notify_all();
}

} // namespace fsus::pg
