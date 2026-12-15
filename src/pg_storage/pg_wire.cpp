module fsus.pg;

import std;
import fsus.types;
import fsus.sys;
import fsus.crypto;
import fsus.tls;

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

inline void append_u8(std::vector<std::uint8_t>& b, std::uint8_t v) { b.push_back(v); }
inline void append_i16_be(std::vector<std::uint8_t>& b, std::int16_t v) {
    const std::size_t off = b.size();
    b.resize(off + 2);
    write_i16_be(b.data() + off, v);
}
inline void append_i32_be(std::vector<std::uint8_t>& b, std::int32_t v) {
    const std::size_t off = b.size();
    b.resize(off + 4);
    write_i32_be(b.data() + off, v);
}
inline void append_cstr(std::vector<std::uint8_t>& b, std::string_view s) {
    const std::size_t off = b.size();
    b.resize(off + s.size() + 1);
    if (!s.empty()) std::memcpy(b.data() + off, s.data(), s.size());
    b[off + s.size()] = 0;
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
    // Formats: "2026-11-27", "2026-11-27 20:03:01.123456+00", "2026-11-27T20:03:01Z", "2026-11-27 12:03:01-08:00"
    while (!s.empty() && s.front() == ' ') s.remove_prefix(1);
    auto parse_int = [](std::string_view part) -> int {
        int v = 0;
        std::from_chars(part.data(), part.data() + part.size(), v);
        return v;
    };
    if (s.size() >= 10 && s[4] == '-' && s[7] == '-' && (s.size() == 10 || (s[10] == ' ' && s.size() < 19))) {
        const int year = parse_int(s.substr(0, 4));
        const unsigned month = static_cast<unsigned>(parse_int(s.substr(5, 2)));
        const unsigned day = static_cast<unsigned>(parse_int(s.substr(8, 2)));
        const std::chrono::year_month_day ymd{
            std::chrono::year{year}, std::chrono::month{month}, std::chrono::day{day}};
        if (!ymd.ok()) return 0;
        const std::chrono::sys_days sd{ymd};
        return std::chrono::duration_cast<std::chrono::milliseconds>(sd.time_since_epoch()).count();
    }
    if (s.size() < 19) return 0;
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

[[nodiscard]] PgSslMode parse_pg_ssl_mode(std::string_view raw) {
    std::string low = to_lower_ascii(trim_ascii(raw));
    if (low == "disable") return PgSslMode::Disable;
    if (low == "prefer" || low == "allow") return PgSslMode::Prefer;
    if (low == "require") return PgSslMode::Require;
    if (low == "verify-ca" || low == "verify_ca") return PgSslMode::VerifyCa;
    if (low == "verify-full" || low == "verify_full") return PgSslMode::VerifyFull;
    throw PgError(std::format("Unsupported PostgreSQL sslmode: {}", raw));
}

[[nodiscard]] bool parse_bool_env_or_param(std::string_view raw) noexcept {
    std::string low = to_lower_ascii(trim_ascii(raw));
    return low == "1" || low == "true" || low == "yes" || low == "on";
}

[[nodiscard]] std::vector<std::vector<std::uint8_t>> load_pg_trust_roots(const std::string& explicit_path) {
    struct CachedCaBundle {
        std::uint64_t size = 0;
        std::int64_t mtime_ms = 0;
        std::uint64_t inode = 0;
        std::vector<std::vector<std::uint8_t>> certs;
    };
    struct CaCache {
        std::shared_mutex mu;
        std::unordered_map<std::string, CachedCaBundle> by_path;
    };
    static CaCache ca_cache;

    auto try_file = [](const std::string& path) -> std::vector<std::vector<std::uint8_t>> {
        if (path.empty()) return {};
        const auto st = sys::stat_path(path);
        if (!st.exists || !st.is_regular || st.size == 0) return {};
        {
            std::shared_lock rlk(ca_cache.mu);
            if (auto it = ca_cache.by_path.find(path);
                it != ca_cache.by_path.end() &&
                it->second.size == st.size &&
                it->second.mtime_ms == st.mtime_unix_ms &&
                it->second.inode == st.inode) {
                return it->second.certs;
            }
        }
        std::ifstream ifs(path, std::ios::binary);
        if (!ifs) return {};
        std::string text((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        if (text.empty()) return {};
        auto certs = crypto::load_pem_certificates(text);
        if (!certs || certs->empty()) return {};
        {
            std::unique_lock wlk(ca_cache.mu);
            ca_cache.by_path[path] = CachedCaBundle{st.size, st.mtime_unix_ms, st.inode, *certs};
        }
        return std::move(*certs);
    };
    if (!explicit_path.empty()) {
        auto roots = try_file(explicit_path);
        if (roots.empty()) {
            throw PgError(std::format("Failed to load PostgreSQL sslrootcert PEM from '{}'.", explicit_path));
        }
        return roots;
    }
    static constexpr std::array<const char*, 5> kSystemCaBundles = {
        "/etc/ssl/cert.pem",
        "/etc/ssl/certs/ca-certificates.crt",
        "/etc/pki/tls/certs/ca-bundle.crt",
        "/etc/ssl/ca-bundle.pem",
        "/opt/homebrew/etc/openssl@3/cert.pem",
    };
    for (const char* p : kSystemCaBundles) {
        auto roots = try_file(p);
        if (!roots.empty()) return roots;
    }
    throw PgError("PostgreSQL TLS verification requires a CA trust bundle (set sslrootcert or PGSSLROOTCERT).");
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
                else if (k == "sslmode") { cfg.ssl_mode = parse_pg_ssl_mode(v); cfg.ssl_mode_explicit = true; }
                else if (k == "sslrootcert") cfg.ssl_root_cert = v;
                else if (k == "ssl_pq_only" || k == "sslpqonly") cfg.ssl_pq_only = parse_bool_env_or_param(v);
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
            else if (key == "sslmode" || key == "ssl mode") { cfg.ssl_mode = parse_pg_ssl_mode(val); cfg.ssl_mode_explicit = true; }
            else if (key == "sslrootcert" || key == "root certificate") cfg.ssl_root_cert = val;
            else if (key == "ssl_pq_only" || key == "sslpqonly") cfg.ssl_pq_only = parse_bool_env_or_param(val);
        }
    }

    if (!cfg.ssl_mode_explicit) {
        if (auto env_mode = sys::getenv_opt("FSUSBLOG_PG_SSLMODE"); env_mode && !env_mode->empty()) {
            cfg.ssl_mode = parse_pg_ssl_mode(*env_mode);
        } else if (auto env_mode2 = sys::getenv_opt("PGSSLMODE"); env_mode2 && !env_mode2->empty()) {
            cfg.ssl_mode = parse_pg_ssl_mode(*env_mode2);
        }
    }
    if (cfg.ssl_root_cert.empty()) {
        if (auto env_ca = sys::getenv_opt("FSUSBLOG_PG_SSLROOTCERT"); env_ca && !env_ca->empty()) {
            cfg.ssl_root_cert = *env_ca;
        } else if (auto env_ca2 = sys::getenv_opt("PGSSLROOTCERT"); env_ca2 && !env_ca2->empty()) {
            cfg.ssl_root_cert = *env_ca2;
        }
    }
    if (!cfg.ssl_pq_only) {
        if (auto env_pq = sys::getenv_opt("FSUSBLOG_PG_TLS_PQ_ONLY"); env_pq && !env_pq->empty()) {
            cfg.ssl_pq_only = parse_bool_env_or_param(*env_pq);
        } else if (auto env_pq2 = sys::getenv_opt("FSUSBLOG_TLS_PQ_ONLY"); env_pq2 && !env_pq2->empty()) {
            cfg.ssl_pq_only = parse_bool_env_or_param(*env_pq2);
        }
    }

    if (cfg.host.starts_with('/')) {
        cfg.unix_socket_dir = cfg.host;
    }
    return cfg;
}

namespace {

void assign_param_bytes(PgParam& p, const std::uint8_t* data, std::size_t len) {
    p.is_null = false;
    if (len <= PgParam::InlineCap) {
        p.use_heap = false;
        p.inline_len = static_cast<std::uint8_t>(len);
        if (len > 0) std::memcpy(p.inline_buf.data(), data, len);
    } else {
        p.use_heap = true;
        p.inline_len = 0;
        p.raw.assign(data, data + len);
    }
}

void write_pg_binary_empty_array(PgParam& p, std::uint32_t array_oid, std::uint32_t elem_oid) noexcept {
    p.type_oid = array_oid;
    p.is_null = false;
    p.is_binary = true;
    p.use_heap = false;
    p.inline_len = 12;
    write_i32_be(p.inline_buf.data() + 0, 0);        // ndim = 0
    write_i32_be(p.inline_buf.data() + 4, 0);        // has_null = 0
    write_u32_be(p.inline_buf.data() + 8, elem_oid); // element OID
}

[[nodiscard]] bool parse_binary_array_header(std::span<const std::uint8_t> b, std::size_t& out_count, std::size_t& out_off) noexcept {
    if (b.size() < 12) return false;
    std::int32_t ndim = read_i32_be(b.data() + 0);
    if (ndim < 0 || ndim > 6) return false;
    if (ndim == 0) {
        out_count = 0;
        out_off = 12;
        return true;
    }
    const std::size_t hdr_end = 12 + static_cast<std::size_t>(ndim) * 8;
    if (b.size() < hdr_end) return false;
    std::size_t total = 1;
    for (std::int32_t d = 0; d < ndim; ++d) {
        std::int32_t dim = read_i32_be(b.data() + 12 + static_cast<std::size_t>(d) * 8);
        if (dim < 0) return false;
        if (dim > 0 && total > (1ULL << 26) / static_cast<std::size_t>(dim)) return false;
        total *= static_cast<std::size_t>(dim);
    }
    out_count = total;
    out_off = hdr_end;
    return true;
}

[[nodiscard]] std::vector<std::uint8_t> decode_pg_bytea_text(std::string_view sv) {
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

} // namespace

PgParam PgParam::boolean(bool v) noexcept {
    PgParam p;
    p.type_oid = oid::Bool;
    p.is_null = false;
    p.is_binary = true;
    p.inline_len = 1;
    p.inline_buf[0] = static_cast<std::uint8_t>(v ? 1 : 0);
    return p;
}
PgParam PgParam::i16(std::int16_t v) noexcept {
    PgParam p;
    p.type_oid = oid::Int2;
    p.is_null = false;
    p.is_binary = true;
    p.inline_len = 2;
    write_i16_be(p.inline_buf.data(), v);
    return p;
}
PgParam PgParam::i32(std::int32_t v) noexcept {
    PgParam p;
    p.type_oid = oid::Int4;
    p.is_null = false;
    p.is_binary = true;
    p.inline_len = 4;
    write_i32_be(p.inline_buf.data(), v);
    return p;
}
PgParam PgParam::i64(std::int64_t v) noexcept {
    PgParam p;
    p.type_oid = oid::Int8;
    p.is_null = false;
    p.is_binary = true;
    p.inline_len = 8;
    write_i64_be(p.inline_buf.data(), v);
    return p;
}
PgParam PgParam::f64(double v) noexcept {
    PgParam p;
    p.type_oid = oid::Float8;
    p.is_null = false;
    p.is_binary = true;
    p.inline_len = 8;
    write_u64_be(p.inline_buf.data(), std::bit_cast<std::uint64_t>(v));
    return p;
}
PgParam PgParam::text(std::string_view s) {
    PgParam p;
    p.type_oid = oid::Text;
    p.is_binary = false;
    assign_param_bytes(p, reinterpret_cast<const std::uint8_t*>(s.data()), s.size());
    return p;
}
PgParam PgParam::jsonb(std::string_view json_str) {
    PgParam p;
    p.type_oid = oid::Jsonb;
    p.is_binary = false;
    assign_param_bytes(p, reinterpret_cast<const std::uint8_t*>(json_str.data()), json_str.size());
    return p;
}
PgParam PgParam::bytea(std::span<const std::uint8_t> b) {
    PgParam p;
    p.type_oid = oid::Bytea;
    p.is_binary = true;
    assign_param_bytes(p, b.data(), b.size());
    return p;
}
PgParam PgParam::uuid(const Uuid& u) noexcept {
    PgParam p;
    p.type_oid = oid::Uuid;
    p.is_null = false;
    p.is_binary = true;
    p.inline_len = 16;
    std::memcpy(p.inline_buf.data(), u.bytes.data(), 16);
    return p;
}
PgParam PgParam::timestamptz_ms(std::int64_t unix_ms) noexcept {
    PgParam p;
    p.type_oid = oid::Timestamptz;
    p.is_null = false;
    p.is_binary = true;
    p.inline_len = 8;
    std::int64_t pg_us = (unix_ms - kPgEpochUnixMs) * 1000LL;
    write_i64_be(p.inline_buf.data(), pg_us);
    return p;
}
namespace {

template <std::uint32_t ArrOid, std::uint32_t ElemOid, typename T, typename ElemSizeFn, typename WriteElemFn>
[[nodiscard]] PgParam encode_pg_binary_array(
    std::span<const T> vals,
    ElemSizeFn&& elem_size_fn,
    WriteElemFn&& write_elem_fn) {
    PgParam p;
    if (vals.empty()) {
        write_pg_binary_empty_array(p, ArrOid, ElemOid);
        return p;
    }
    p.type_oid = ArrOid;
    p.is_null = false;
    p.is_binary = true;
    std::size_t total = 20;
    for (const auto& v : vals) total += 4 + elem_size_fn(v);
    std::uint8_t* dst = nullptr;
    if (total <= PgParam::InlineCap) {
        p.use_heap = false;
        p.inline_len = static_cast<std::uint8_t>(total);
        dst = p.inline_buf.data();
    } else {
        p.use_heap = true;
        p.raw.resize(total);
        dst = p.raw.data();
    }
    write_i32_be(dst + 0, 1);
    write_i32_be(dst + 4, 0);
    write_u32_be(dst + 8, ElemOid);
    write_i32_be(dst + 12, static_cast<std::int32_t>(vals.size()));
    write_i32_be(dst + 16, 1);
    std::size_t off = 20;
    for (const auto& v : vals) {
        const std::size_t esz = elem_size_fn(v);
        write_i32_be(dst + off, static_cast<std::int32_t>(esz));
        off += 4;
        if (esz > 0) {
            write_elem_fn(dst + off, v);
            off += esz;
        }
    }
    return p;
}

struct CellRef {
    std::span<const std::uint8_t> bytes{};
    std::uint32_t type_oid = 0;
    bool is_null = true;
    bool is_binary = false;

    [[nodiscard]] std::string_view str_view() const noexcept {
        if (is_null || bytes.empty()) return {};
        return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
    }
    [[nodiscard]] bool as_bool(bool def = false) const noexcept {
        if (is_null || bytes.empty()) return def;
        if (is_binary) return bytes[0] != 0;
        char c = static_cast<char>(bytes[0]);
        return c == 't' || c == 'T' || c == '1' || c == 'y' || c == 'Y';
    }
    template <std::signed_integral T>
    [[nodiscard]] T as_signed(T def = 0) const noexcept {
        if (is_null || bytes.empty()) return def;
        if (is_binary) {
            if constexpr (sizeof(T) >= 8) {
                if (bytes.size() == 8) return static_cast<T>(read_i64_be(bytes.data()));
            }
            if constexpr (sizeof(T) >= 4) {
                if (bytes.size() == 4) return static_cast<T>(read_i32_be(bytes.data()));
            }
            if (bytes.size() == 2) return static_cast<T>(read_i16_be(bytes.data()));
        }
        auto sv = str_view();
        T v = def;
        std::from_chars(sv.data(), sv.data() + sv.size(), v);
        return v;
    }
    [[nodiscard]] double as_f64(double def = 0.0) const {
        if (is_null || bytes.empty()) return def;
        if (is_binary) {
            if (bytes.size() == 8) return std::bit_cast<double>(read_u64_be(bytes.data()));
            if (bytes.size() == 4) return static_cast<double>(std::bit_cast<float>(read_u32_be(bytes.data())));
        }
        std::string s(str_view());
        char* endp = nullptr;
        double v = std::strtod(s.c_str(), &endp);
        return (endp == s.c_str()) ? def : v;
    }
    [[nodiscard]] Uuid as_uuid() const noexcept {
        if (is_null) return Uuid{};
        if (is_binary && bytes.size() == 16) {
            Uuid u{};
            std::memcpy(u.bytes.data(), bytes.data(), 16);
            return u;
        }
        if (auto u = Uuid::parse(str_view())) return *u;
        return Uuid{};
    }
    [[nodiscard]] std::int64_t as_unix_ms() const {
        if (is_null || bytes.empty()) return 0;
        if (is_binary) {
            if (type_oid == oid::Date && bytes.size() == 4) {
                return kPgEpochUnixMs + static_cast<std::int64_t>(read_i32_be(bytes.data())) * 86'400'000LL;
            }
            if (bytes.size() == 8) {
                const std::int64_t pg_us = read_i64_be(bytes.data());
                const std::int64_t ms_delta = (pg_us >= 0 || (pg_us % 1000LL) == 0)
                    ? (pg_us / 1000LL)
                    : (pg_us / 1000LL - 1LL);
                return kPgEpochUnixMs + ms_delta;
            }
        }
        return parse_pg_timestamp_text_ms(str_view());
    }
    [[nodiscard]] std::vector<std::uint8_t> as_bytes() const {
        if (is_null) return {};
        if (is_binary) return {bytes.begin(), bytes.end()};
        return decode_pg_bytea_text(str_view());
    }
    template <std::signed_integral T>
    [[nodiscard]] std::vector<T> as_int_array() const {
        std::vector<T> out;
        if (is_null || bytes.empty()) return out;
        if (is_binary) {
            std::size_t count = 0, off = 0;
            if (!parse_binary_array_header(bytes, count, off)) return out;
            out.reserve(count);
            for (std::size_t i = 0; i < count && off + 4 <= bytes.size(); ++i) {
                std::int32_t elen = read_i32_be(bytes.data() + off);
                off += 4;
                if (elen < 0) continue;
                if (off + static_cast<std::size_t>(elen) > bytes.size()) break;
                if constexpr (sizeof(T) >= 8) {
                    if (elen == 8) out.push_back(static_cast<T>(read_i64_be(bytes.data() + off)));
                    else if (elen == 4) out.push_back(static_cast<T>(read_i32_be(bytes.data() + off)));
                } else {
                    if (elen == 4) out.push_back(static_cast<T>(read_i32_be(bytes.data() + off)));
                }
                off += static_cast<std::size_t>(elen);
            }
            return out;
        }
        for (const auto& el : parse_pg_text_array_elements(str_view())) {
            T v = 0;
            std::from_chars(el.data(), el.data() + el.size(), v);
            out.push_back(v);
        }
        return out;
    }
    [[nodiscard]] std::vector<std::string> as_text_array() const {
        if (is_null || bytes.empty()) return {};
        if (is_binary) {
            std::vector<std::string> out;
            std::size_t count = 0, off = 0;
            if (!parse_binary_array_header(bytes, count, off)) return out;
            out.reserve(count);
            for (std::size_t i = 0; i < count && off + 4 <= bytes.size(); ++i) {
                std::int32_t elen = read_i32_be(bytes.data() + off);
                off += 4;
                if (elen < 0) continue;
                if (off + static_cast<std::size_t>(elen) > bytes.size()) break;
                out.emplace_back(reinterpret_cast<const char*>(bytes.data() + off), static_cast<std::size_t>(elen));
                off += static_cast<std::size_t>(elen);
            }
            return out;
        }
        return parse_pg_text_array_elements(str_view());
    }
    [[nodiscard]] std::string as_str(bool format_arrays = true) const {
        if (is_null) return {};
        if (is_binary) {
            if (type_oid == oid::Bool && bytes.size() == 1) return bytes[0] ? "t" : "f";
            if (type_oid == oid::Int2 && bytes.size() == 2) return std::to_string(read_i16_be(bytes.data()));
            if (type_oid == oid::Int4 && bytes.size() == 4) return std::to_string(read_i32_be(bytes.data()));
            if (type_oid == oid::Int8 && bytes.size() == 8) return std::to_string(read_i64_be(bytes.data()));
            if (type_oid == oid::Oid && bytes.size() == 4) return std::to_string(read_u32_be(bytes.data()));
            if (type_oid == oid::Uuid && bytes.size() == 16) return as_uuid().to_string();
            if ((type_oid == oid::Timestamptz || type_oid == oid::Timestamp) && bytes.size() == 8) {
                return format_iso8601_utc(as_unix_ms());
            }
            if (type_oid == oid::Date && bytes.size() == 4) {
                // PG binary date = signed 32-bit days since 2000-01-01 (Unix epoch + 10957 days).
                const std::int64_t unix_days = 10957LL + static_cast<std::int64_t>(read_i32_be(bytes.data()));
                const std::chrono::year_month_day ymd{std::chrono::sys_days{std::chrono::days{unix_days}}};
                char buf[] = "0000-00-00";
                const auto y = static_cast<unsigned>(static_cast<int>(ymd.year()));
                const auto m = static_cast<unsigned>(ymd.month());
                const auto d = static_cast<unsigned>(ymd.day());
                buf[0] = static_cast<char>('0' + (y / 1000) % 10);
                buf[1] = static_cast<char>('0' + (y / 100) % 10);
                buf[2] = static_cast<char>('0' + (y / 10) % 10);
                buf[3] = static_cast<char>('0' + y % 10);
                buf[5] = static_cast<char>('0' + m / 10);
                buf[6] = static_cast<char>('0' + m % 10);
                buf[8] = static_cast<char>('0' + d / 10);
                buf[9] = static_cast<char>('0' + d % 10);
                return std::string(buf, 10);
            }
            if (type_oid == oid::Bytea) return "\\x" + to_lower_hex(bytes);
            if (format_arrays && type_oid == oid::TextArray) {
                const auto arr = as_text_array();
                std::string s = "{";
                for (std::size_t i = 0; i < arr.size(); ++i) {
                    if (i > 0) s.push_back(',');
                    s.push_back('"');
                    for (char c : arr[i]) {
                        if (c == '"' || c == '\\') s.push_back('\\');
                        s.push_back(c);
                    }
                    s.push_back('"');
                }
                s.push_back('}');
                return s;
            }
            if (format_arrays && type_oid == oid::UuidArray) {
                std::size_t count = 0, off = 0;
                std::string s = "{";
                if (parse_binary_array_header(bytes, count, off)) {
                    for (std::size_t i = 0; i < count && off + 4 <= bytes.size(); ++i) {
                        const std::int32_t elen = read_i32_be(bytes.data() + off);
                        off += 4;
                        if (elen < 0) continue;
                        if (off + static_cast<std::size_t>(elen) > bytes.size()) break;
                        if (i > 0) s.push_back(',');
                        if (elen == 16) {
                            Uuid u{};
                            std::memcpy(u.bytes.data(), bytes.data() + off, 16);
                            s += u.to_string();
                        }
                        off += static_cast<std::size_t>(elen);
                    }
                }
                s.push_back('}');
                return s;
            }
            if (format_arrays && (type_oid == oid::Int4Array || type_oid == oid::Int8Array)) {
                auto fmt_arr = [](const auto& arr) {
                    std::string s = "{";
                    for (std::size_t i = 0; i < arr.size(); ++i) {
                        if (i > 0) s.push_back(',');
                        s += std::to_string(arr[i]);
                    }
                    s.push_back('}');
                    return s;
                };
                return type_oid == oid::Int4Array ? fmt_arr(as_int_array<std::int32_t>()) : fmt_arr(as_int_array<std::int64_t>());
            }
        }
        return std::string(str_view());
    }
};

inline CellRef ref_of(const PgCell& c) noexcept { return {c.raw_span(), c.type_oid, c.is_null, c.is_binary}; }
inline CellRef ref_of(const PgRowView::CellSlice* cells, std::size_t count, std::size_t idx) noexcept {
    if (idx >= count || cells[idx].is_null) return {};
    return {{cells[idx].ptr, cells[idx].len}, cells[idx].type_oid, false, cells[idx].is_binary};
}

} // namespace

PgParam PgParam::i32_array(std::span<const std::int32_t> vals) {
    return encode_pg_binary_array<oid::Int4Array, oid::Int4>(
        vals, [](std::int32_t) { return 4uz; }, [](std::uint8_t* dst, std::int32_t v) { write_i32_be(dst, v); });
}
PgParam PgParam::i64_array(std::span<const std::int64_t> vals) {
    return encode_pg_binary_array<oid::Int8Array, oid::Int8>(
        vals, [](std::int64_t) { return 8uz; }, [](std::uint8_t* dst, std::int64_t v) { write_i64_be(dst, v); });
}
PgParam PgParam::text_array(std::span<const std::string> vals) {
    return encode_pg_binary_array<oid::TextArray, oid::Text>(
        vals, [](const std::string& s) { return s.size(); },
        [](std::uint8_t* dst, const std::string& s) { std::memcpy(dst, s.data(), s.size()); });
}
PgParam PgParam::date_array(std::span<const std::string> iso_dates) {
    std::string s = "{";
    for (std::size_t i = 0; i < iso_dates.size(); ++i) {
        if (i > 0) s.push_back(',');
        s += iso_dates[i];
    }
    s.push_back('}');
    PgParam p;
    p.type_oid = oid::DateArray;
    p.is_binary = false;
    assign_param_bytes(p, reinterpret_cast<const std::uint8_t*>(s.data()), s.size());
    return p;
}
PgParam PgParam::uuid_array(std::span<const Uuid> vals) {
    return encode_pg_binary_array<oid::UuidArray, oid::Uuid>(
        vals, [](const Uuid&) { return 16uz; },
        [](std::uint8_t* dst, const Uuid& u) { std::memcpy(dst, u.bytes.data(), 16); });
}

bool PgCell::as_bool(bool def) const { return ref_of(*this).as_bool(def); }
std::int16_t PgCell::as_i16(std::int16_t def) const { return ref_of(*this).as_signed<std::int16_t>(def); }
std::int32_t PgCell::as_i32(std::int32_t def) const { return ref_of(*this).as_signed<std::int32_t>(def); }
std::int64_t PgCell::as_i64(std::int64_t def) const { return ref_of(*this).as_signed<std::int64_t>(def); }
double PgCell::as_f64(double def) const { return ref_of(*this).as_f64(def); }
std::string PgCell::as_str() const { return ref_of(*this).as_str(true); }
std::string_view PgCell::as_str_view() const noexcept { return ref_of(*this).str_view(); }
std::vector<std::uint8_t> PgCell::as_bytes() const { return ref_of(*this).as_bytes(); }
Uuid PgCell::as_uuid() const { return ref_of(*this).as_uuid(); }
std::int64_t PgCell::as_unix_ms() const { return ref_of(*this).as_unix_ms(); }
std::vector<std::int32_t> PgCell::as_i32_array() const { return ref_of(*this).as_int_array<std::int32_t>(); }
std::vector<std::int64_t> PgCell::as_i64_array() const { return ref_of(*this).as_int_array<std::int64_t>(); }
std::vector<std::string> PgCell::as_text_array() const { return ref_of(*this).as_text_array(); }

// =============================================================================
// Zero-Copy PgRowView Decoders (pointing directly into 64 KiB socket RX buffer)
// =============================================================================
bool PgRowView::as_bool(std::size_t idx, bool def) const noexcept { return ref_of(cells_, count_, idx).as_bool(def); }
std::vector<std::int32_t> PgRowView::as_i32_array(std::size_t idx) const { return ref_of(cells_, count_, idx).as_int_array<std::int32_t>(); }
std::int16_t PgRowView::as_i16(std::size_t idx, std::int16_t def) const noexcept { return ref_of(cells_, count_, idx).as_signed<std::int16_t>(def); }
std::int32_t PgRowView::as_i32(std::size_t idx, std::int32_t def) const noexcept { return ref_of(cells_, count_, idx).as_signed<std::int32_t>(def); }
std::int64_t PgRowView::as_i64(std::size_t idx, std::int64_t def) const noexcept { return ref_of(cells_, count_, idx).as_signed<std::int64_t>(def); }
double PgRowView::as_f64(std::size_t idx, double def) const { return ref_of(cells_, count_, idx).as_f64(def); }
std::string_view PgRowView::as_str_view(std::size_t idx) const noexcept { return ref_of(cells_, count_, idx).str_view(); }
std::string PgRowView::as_str(std::size_t idx) const { return ref_of(cells_, count_, idx).as_str(false); }
std::span<const std::uint8_t> PgRowView::as_bytes_view(std::size_t idx) const noexcept { return ref_of(cells_, count_, idx).bytes; }
std::vector<std::uint8_t> PgRowView::as_bytes(std::size_t idx) const { return ref_of(cells_, count_, idx).as_bytes(); }
Uuid PgRowView::as_uuid(std::size_t idx) const noexcept { return ref_of(cells_, count_, idx).as_uuid(); }
std::int64_t PgRowView::as_unix_ms(std::size_t idx) const { return ref_of(cells_, count_, idx).as_unix_ms(); }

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
        case oid::Date:
        case oid::Timestamp:
        case oid::Timestamptz:
        case oid::Int4Array:
        case oid::Int8Array:
        case oid::TextArray:
        case oid::UuidArray:
            return true;
        default:
            return false;
    }
}

[[nodiscard]] inline std::uint64_t pg_wymix(std::uint64_t a, std::uint64_t b) noexcept {
    __uint128_t r = static_cast<__uint128_t>(a) * static_cast<__uint128_t>(b);
    return static_cast<std::uint64_t>(r) ^ static_cast<std::uint64_t>(r >> 64);
}

[[nodiscard]] inline std::uint64_t fast_hash_bytes(const void* data, std::size_t len, std::uint64_t seed = 0x2d358dccaa6c78a5ULL) noexcept {
    constexpr std::uint64_t kS0 = 0xa0761d6478bd642fULL;
    constexpr std::uint64_t kS1 = 0xe7037ed1a0b428dbULL;
    constexpr std::uint64_t kS2 = 0x8ebc6af09c88c6e3ULL;
    const auto* p = static_cast<const std::uint8_t*>(data);
    std::uint64_t h = seed ^ pg_wymix(len, kS0);
    std::size_t rem = len;
    while (rem >= 16) {
        std::uint64_t a = 0, b = 0;
        std::memcpy(&a, p, 8);
        std::memcpy(&b, p + 8, 8);
        h = pg_wymix(a ^ kS1, b ^ h);
        p += 16;
        rem -= 16;
    }
    if (rem >= 8) {
        std::uint64_t a = 0;
        std::memcpy(&a, p, 8);
        h = pg_wymix(a ^ kS2, h ^ rem);
        p += 8;
        rem -= 8;
    }
    if (rem > 0) {
        std::uint64_t tail = 0;
        std::memcpy(&tail, p, rem);
        h = pg_wymix(tail ^ kS1, h ^ (rem * kS0));
    }
    return pg_wymix(h, len ^ kS2);
}

inline void format_stmt_name(std::uint64_t seq, std::string& out) {
    char buf[24];
    buf[0] = 's';
    auto [p, ec] = std::to_chars(buf + 1, buf + sizeof(buf), seq);
    out.assign(buf, static_cast<std::size_t>(p - buf));
}

struct TransparentStrHash {
    using is_transparent = void;
    std::size_t operator()(std::string_view sv) const noexcept {
        return static_cast<std::size_t>(fast_hash_bytes(sv.data(), sv.size()));
    }
    std::size_t operator()(const std::string& s) const noexcept {
        return static_cast<std::size_t>(fast_hash_bytes(s.data(), s.size()));
    }
};

struct TransparentStrEq {
    using is_transparent = void;
    bool operator()(std::string_view a, std::string_view b) const noexcept { return a == b; }
};

} // namespace

bool wire_detail::MessageReader::take(MessageView& out) {
    if (needed_ == 0) [[likely]] {
        constexpr std::int32_t max_length = 256 * 1024 * 1024;
        if (end_ - begin_ < 5) [[unlikely]] return false;
        const auto type = static_cast<char>(buffer_[begin_]);
        const auto length = read_i32_be(buffer_.data() + begin_ + 1);
        if (length < 4 || length > max_length) [[unlikely]] {
            throw PgError("Invalid PostgreSQL wire message length.");
        }
        const auto size = static_cast<std::size_t>(length - 4);
        const auto body_start = begin_ + 5;
        const auto available = end_ - body_start;
        if (size <= available) [[likely]] {
            out = {type, std::span(buffer_).subspan(body_start, size)};
            begin_ = body_start + size;
            return true;
        }
        if (size > BufferCapacity) {
            if (size > overflow_capacity_ || !overflow_) {
                const auto capacity = std::min(static_cast<std::size_t>(max_length - 4),
                                               std::max(size, overflow_capacity_ * 2));
                // This frame overwrites every byte before take() can return it.
                overflow_ = std::make_unique_for_overwrite<std::uint8_t[]>(capacity);
                overflow_capacity_ = capacity;
            }
            overflow_filled_ = available;
            if (available != 0) {
                std::memcpy(overflow_.get(), buffer_.data() + body_start, available);
            }
            begin_ = end_ = 0;
        } else {
            begin_ = body_start;
        }
        pending_type_ = type;
        needed_ = size;
    }
    if (needed_ > BufferCapacity) {
        if (overflow_filled_ < needed_) return false;
        out = {pending_type_, {overflow_.get(), needed_}};
        overflow_filled_ = 0;
    } else {
        if (end_ - begin_ < needed_) return false;
        out = {pending_type_, std::span(buffer_).subspan(begin_, needed_)};
        begin_ += needed_;
    }
    needed_ = 0;
    return true;
}

std::span<std::uint8_t> wire_detail::MessageReader::writable() noexcept {
    if (needed_ > BufferCapacity) return {overflow_.get() + overflow_filled_, needed_ - overflow_filled_};
    if (begin_ == end_) {
        begin_ = end_ = 0;
    } else {
        const auto available = end_ - begin_;
        const std::size_t min_needed = (needed_ != 0 ? needed_ : 5);
        // Compact before short tail reads as well as when the remaining frame cannot fit at begin_.
        if (BufferCapacity - begin_ < min_needed ||
            (BufferCapacity - end_ < 8192 && available <= 8192)) {
            std::memmove(buffer_.data(), buffer_.data() + begin_, available);
            begin_ = 0;
            end_ = available;
        }
    }
    return std::span(buffer_).subspan(end_);
}

void wire_detail::MessageReader::commit(std::size_t bytes) {
    if (needed_ > BufferCapacity) {
        if (bytes > needed_ - overflow_filled_) throw PgError("PostgreSQL receive overflow.");
        overflow_filled_ += bytes;
    } else {
        if (bytes > BufferCapacity - end_) throw PgError("PostgreSQL receive overflow.");
        end_ += bytes;
    }
}

void wire_detail::MessageReader::reset() noexcept {
    begin_ = end_ = needed_ = overflow_filled_ = 0;
}

void wire_detail::MessageReader::shrink_idle_buffers() noexcept {
    if (!has_buffered() && overflow_capacity_ > 256 * 1024) {
        overflow_.reset();
        overflow_capacity_ = 0;
    }
}

struct PgConnection::Impl {
    static constexpr std::size_t kMaxPreparedCache = 2048;
    static constexpr std::size_t kL0PreparedSlots = 128; // power of 2 direct-mapped L0 prepared cache

    struct ColDesc {
        std::uint32_t type_oid = 0;
        bool is_binary = false;
        bool want_binary = false;
    };
    struct CachedStmt {
        std::string name;
        std::vector<ColDesc> cols;
        std::vector<ColDesc> all_binary_cols;
        std::vector<std::uint8_t> bind_result_fmt_suffix;
        bool cols_known = false;
    };
    struct L0PreparedSlot {
        const std::string* full_key = nullptr;
        CachedStmt* stmt = nullptr;
        std::uint32_t sql_len = 0;
        std::uint32_t param_count = 0;
    };
    struct PipePlan {
        std::string cache_key;
        std::string new_stmt_name;
        CachedStmt* cached = nullptr;
        const std::string* cached_key_ptr = nullptr;
        const char* l0_sql_ptr = nullptr;
        std::size_t l0_sql_len = 0;
        std::size_t l0_param_count = 0;
        bool need_parse = false;
        bool need_describe = false;
        bool need_update_cols = false;
        bool parse_ok = false;
        bool described_ok = false;
        std::vector<ColDesc> cols_owned;

        void reset() noexcept {
            if (!cache_key.empty()) cache_key.clear();
            if (!new_stmt_name.empty()) new_stmt_name.clear();
            cached = nullptr;
            cached_key_ptr = nullptr;
            l0_sql_ptr = nullptr;
            l0_sql_len = 0;
            l0_param_count = 0;
            need_parse = false;
            need_describe = false;
            need_update_cols = false;
            parse_ok = false;
            described_ok = false;
            if (!cols_owned.empty()) cols_owned.clear();
        }
    };
    using MsgView = wire_detail::MessageView;

    struct InFlightQuery {
        std::function<void(const PgRowView&)> on_row;
        std::chrono::steady_clock::time_point deadline;
        std::size_t written = 0;
        std::vector<ColDesc> columns;
        const std::vector<ColDesc>* cached_cols_ptr = nullptr;
        CachedStmt* cached_stmt = nullptr;
        const std::string* cached_key_ptr = nullptr;
        std::string cache_key;
        std::string new_stmt_name;
        const char* l0_sql_ptr = nullptr;
        std::size_t l0_sql_len = 0;
        std::size_t l0_param_count = 0;
        bool need_parse = false;
        bool need_update_cols = false;
        bool parse_succeeded = false;
        bool described_ok = false;
        std::optional<PgError> error;
        std::exception_ptr callback_error;

        void reset() noexcept {
            on_row = {};
            written = 0;
            columns.clear();
            cached_cols_ptr = nullptr;
            cached_stmt = nullptr;
            cached_key_ptr = nullptr;
            cache_key.clear();
            new_stmt_name.clear();
            l0_sql_ptr = nullptr;
            l0_sql_len = 0;
            l0_param_count = 0;
            need_parse = false;
            need_update_cols = false;
            parse_succeeded = false;
            described_ok = false;
            error.reset();
            callback_error = nullptr;
        }
    };
    InFlightQuery inflight_storage;
    bool inflight_active = false;
    bool advancing_query = false;

    PgConnectionConfig cfg;
    sys::BlockingSocket sock;
    std::unique_ptr<tls::Tls13TcpClient> tls_client;
    std::vector<std::uint8_t> tls_rx_raw;
    std::vector<std::uint8_t> tls_rx_plain;
    std::size_t tls_rx_off = 0;
    std::vector<std::uint8_t> tls_tx_cipher;
    std::size_t tls_tx_off = 0;
    std::vector<std::uint8_t> tls_ctrl_tx;
    bool tls_active = false;
    bool scram_channel_bound = false;
    std::int32_t backend_pid = 0;
    std::int32_t secret_key = 0;
    char tx_status = 'I';
    bool healthy = false;
    std::uint64_t next_stmt_seq = 0;
    std::uint64_t cache_hits = 0;
    std::uint64_t cache_misses = 0;

    std::array<L0PreparedSlot, kL0PreparedSlots> l0_prepared{};
    std::unordered_map<std::string, CachedStmt, TransparentStrHash, TransparentStrEq> prepared_cache;
    std::deque<std::string> prepared_order;
    std::vector<std::string> pending_closes;
    std::deque<PgNotification> pending_notifications;
    std::string reusable_pkt;
    std::string reusable_key_buf;
    std::vector<PipePlan> reusable_pipe_plans;

    wire_detail::MessageReader rx;

    void invalidate_l0_stmt(const CachedStmt* target) noexcept {
        if (!target) return;
        for (auto& slot : l0_prepared) {
            if (slot.stmt == target) {
                slot = {};
            }
        }
    }

    CachedStmt* lookup_prepared_l0(
        std::string_view sql,
        std::span<const PgParam> params,
        const std::string** out_full_key = nullptr) {
        // O(1) pointer+length L0 index skips hashing 300B+ SQL on every warm hit while still verifying exact bytes & OIDs!
        const std::size_t l0_idx =
            (((reinterpret_cast<std::uintptr_t>(sql.data()) * 0x9E3779B97F4A7C15ULL) >> 57) ^
             (sql.size() + (params.size() * 17u))) &
            (kL0PreparedSlots - 1);
        auto& slot = l0_prepared[l0_idx];
        if (slot.stmt != nullptr && slot.sql_len == sql.size() && slot.param_count == params.size()) [[likely]] {
            const auto* kdata = slot.full_key->data();
            if (sql.empty() || std::memcmp(kdata, sql.data(), sql.size()) == 0) [[likely]] {
                bool oids_match = true;
                if (!params.empty()) {
                    const auto* kp = reinterpret_cast<const std::uint8_t*>(kdata) + sql.size() + 1;
                    for (std::size_t i = 0; i < params.size(); ++i) {
                        if (read_u32_le(kp + i * 4) != params[i].type_oid) [[unlikely]] {
                            oids_match = false;
                            break;
                        }
                    }
                }
                if (oids_match) [[likely]] {
                    if (out_full_key) *out_full_key = slot.full_key;
                    return slot.stmt;
                }
            }
        }

        // L0 miss -> build canonical key and probe L1 prepared_cache
        std::string_view key_sv = fill_cache_key(sql, params);
        if (auto it = prepared_cache.find(key_sv); it != prepared_cache.end()) [[likely]] {
            slot.full_key = &it->first;
            slot.stmt = &it->second;
            slot.sql_len = static_cast<std::uint32_t>(sql.size());
            slot.param_count = static_cast<std::uint32_t>(params.size());
            if (out_full_key) *out_full_key = &it->first;
            return &it->second;
        }
        return nullptr;
    }

    static void build_result_fmt_suffix(CachedStmt& cs) {
        cs.bind_result_fmt_suffix.clear();
        if (cs.cols.empty()) {
            append_i16_be(cs.bind_result_fmt_suffix, 0);
            return;
        }
        bool all_binary = true;
        bool all_text = true;
        for (const auto& cd : cs.cols) {
            if (cd.want_binary) all_text = false;
            else all_binary = false;
        }
        if (all_text) {
            append_i16_be(cs.bind_result_fmt_suffix, 0);
        } else if (all_binary) {
            // Uniform single-code Bind result format (4 bytes instead of 2 + 2*N)
            cs.bind_result_fmt_suffix = {0, 1, 0, 1};
        } else {
            cs.bind_result_fmt_suffix.reserve(2 + cs.cols.size() * 2);
            append_i16_be(cs.bind_result_fmt_suffix, static_cast<std::int16_t>(cs.cols.size()));
            for (const auto& cd : cs.cols) {
                append_i16_be(cs.bind_result_fmt_suffix, cd.want_binary ? 1 : 0);
            }
        }
    }

    static void populate_cached_cols(CachedStmt& cs, std::vector<ColDesc>&& described_cols) {
        cs.all_binary_cols = described_cols;
        for (auto& c : cs.all_binary_cols) c.is_binary = true;
        cs.cols = std::move(described_cols);
        for (auto& c : cs.cols) c.is_binary = c.want_binary;
        build_result_fmt_suffix(cs);
        cs.cols_known = true;
    }

    void wire_write_all(std::span<const std::uint8_t> data) {
        if (!tls_active) {
            sock.write_all(data);
            return;
        }
        if (tls_tx_off < tls_tx_cipher.size()) {
            sock.write_all(std::span<const std::uint8_t>(tls_tx_cipher).subspan(tls_tx_off));
            tls_tx_cipher.clear();
            tls_tx_off = 0;
        }
        tls_client->encrypt_app_data(data, tls_tx_cipher);
        if (!tls_tx_cipher.empty()) {
            sock.write_all(tls_tx_cipher);
            tls_tx_cipher.clear();
            tls_tx_off = 0;
        }
    }

    void wire_writev_all(std::span<const std::span<const std::uint8_t>> vecs) {
        if (!tls_active) {
            sock.writev_all(vecs);
            return;
        }
        if (tls_tx_off < tls_tx_cipher.size()) {
            sock.write_all(std::span<const std::uint8_t>(tls_tx_cipher).subspan(tls_tx_off));
            tls_tx_cipher.clear();
            tls_tx_off = 0;
        }
        tls_client->encrypt_app_data_iov(vecs, tls_tx_cipher);
        if (!tls_tx_cipher.empty()) {
            sock.write_all(tls_tx_cipher);
            tls_tx_cipher.clear();
            tls_tx_off = 0;
        }
    }

    void write_simple_query(std::string_view sql) {
        reusable_pkt.clear();
        const std::size_t msg_len = 1 + 4 + sql.size() + 1;
        reusable_pkt.resize_and_overwrite(msg_len, [&](char* storage, std::size_t size) noexcept {
            storage[0] = 'Q';
            write_i32_be(reinterpret_cast<std::uint8_t*>(storage + 1), static_cast<std::int32_t>(msg_len - 1));
            if (!sql.empty()) std::memcpy(storage + 5, sql.data(), sql.size());
            storage[size - 1] = '\0';
            return size;
        });
        wire_write_all(as_bytes(reusable_pkt));
    }

    void append_pending_closes(std::string& pkt) {
        if (pending_closes.empty() || tx_status == 'E') return;
        for (const auto& name : pending_closes) {
            const std::size_t msg_len = 1 + 4 + 1 + name.size() + 1;
            const std::size_t off = pkt.size();
            pkt.resize_and_overwrite(off + msg_len, [&](char* storage, std::size_t size) noexcept {
                auto* w = reinterpret_cast<std::uint8_t*>(storage + off);
                *w++ = static_cast<std::uint8_t>('C');
                write_i32_be(w, static_cast<std::int32_t>(msg_len - 1)); w += 4;
                *w++ = static_cast<std::uint8_t>('S');
                if (!name.empty()) { std::memcpy(w, name.data(), name.size()); w += name.size(); }
                *w = 0;
                return size;
            });
        }
        pending_closes.clear();
    }

    void store_prepared_stmt(std::string key, CachedStmt&& cs,
                             const char* l0_sql_ptr = nullptr, std::size_t l0_sql_len = 0, std::size_t l0_params = 0) {
        auto update_l0 = [&](const std::string* full_key, CachedStmt* stmt_ptr) noexcept {
            if (l0_sql_ptr == nullptr) return;
            const std::size_t l0_idx =
                (((reinterpret_cast<std::uintptr_t>(l0_sql_ptr) * 0x9E3779B97F4A7C15ULL) >> 57) ^
                 (l0_sql_len + (l0_params * 17u))) &
                (kL0PreparedSlots - 1);
            l0_prepared[l0_idx] = L0PreparedSlot{
                full_key, stmt_ptr, static_cast<std::uint32_t>(l0_sql_len), static_cast<std::uint32_t>(l0_params)};
        };
        if (auto it = prepared_cache.find(key); it != prepared_cache.end()) {
            pending_closes.push_back(std::move(it->second.name));
            it->second = std::move(cs);
            update_l0(&it->first, &it->second);
            return;
        }
        while (prepared_cache.size() >= kMaxPreparedCache && !prepared_order.empty()) {
            std::string oldest = std::move(prepared_order.front());
            prepared_order.pop_front();
            if (auto it = prepared_cache.find(oldest); it != prepared_cache.end()) {
                invalidate_l0_stmt(&it->second);
                pending_closes.push_back(std::move(it->second.name));
                prepared_cache.erase(it);
                break;
            }
        }
        prepared_order.push_back(key);
        auto [it, _] = prepared_cache.emplace(std::move(key), std::move(cs));
        update_l0(&it->first, &it->second);
    }

    std::string_view fill_cache_key(std::string_view sql, std::span<const PgParam> params) {
        reusable_key_buf.clear();
        reusable_key_buf.reserve(sql.size() + 1 + params.size() * 4);
        reusable_key_buf.append(sql);
        reusable_key_buf.push_back('\0');
        for (const auto& p : params) {
            char oid_buf[4];
            write_u32_le(reinterpret_cast<std::uint8_t*>(oid_buf), p.type_oid);
            reusable_key_buf.append(oid_buf, 4);
        }
        return std::string_view(reusable_key_buf);
    }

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

    std::size_t read_wire_bytes(std::span<std::uint8_t> dest, std::span<const std::uint8_t>* pending) {
        if (!tls_active) {
            if (pending && !pending->empty()) return sock.read_with_pending_write(dest, *pending, cfg.command_timeout_ms);
            return sock.read_some(dest);
        }
        if (pending && !pending->empty()) {
            tls_client->encrypt_app_data(*pending, tls_tx_cipher);
            *pending = {};
        }
        if (tls_rx_off < tls_rx_plain.size()) {
            const std::size_t take = std::min(dest.size(), tls_rx_plain.size() - tls_rx_off);
            std::memcpy(dest.data(), tls_rx_plain.data() + tls_rx_off, take);
            tls_rx_off += take;
            if (tls_rx_off == tls_rx_plain.size()) {
                tls_rx_plain.clear();
                tls_rx_off = 0;
            }
            return take;
        }
        tls_rx_plain.clear();
        tls_rx_off = 0;
        if (tls_rx_raw.size() < 65536) tls_rx_raw.resize(65536);
        std::size_t direct_written = 0;
        while (direct_written == 0 && tls_rx_plain.empty()) {
            std::size_t n = 0;
            if (tls_tx_off < tls_tx_cipher.size()) {
                auto rem_tx = std::span<const std::uint8_t>(tls_tx_cipher).subspan(tls_tx_off);
                n = sock.read_with_pending_write(tls_rx_raw, rem_tx, cfg.command_timeout_ms);
                tls_tx_off = tls_tx_cipher.size() - rem_tx.size();
                if (tls_tx_off == tls_tx_cipher.size()) {
                    tls_tx_cipher.clear();
                    tls_tx_off = 0;
                }
            } else {
                n = sock.read_some(tls_rx_raw);
            }
            if (n == 0) return 0;
            tls_ctrl_tx.clear();
            if (!tls_client->feed_encrypted_into(
                    std::span<const std::uint8_t>(tls_rx_raw.data(), n),
                    dest.data(), direct_written, dest.size(), tls_rx_plain, tls_ctrl_tx)) {
                throw PgError(std::format("PostgreSQL TLS record error: {}", tls_client->error()));
            }
            if (!tls_ctrl_tx.empty()) {
                tls_tx_cipher.insert(tls_tx_cipher.end(), tls_ctrl_tx.begin(), tls_ctrl_tx.end());
            }
            if (tls_client->peer_closed()) {
                if (direct_written > 0 || !tls_rx_plain.empty()) break;
                return 0;
            }
        }
        if (direct_written > 0) [[likely]] {
            if (!tls_rx_plain.empty() && direct_written < dest.size()) {
                const std::size_t extra = std::min(dest.size() - direct_written, tls_rx_plain.size());
                std::memcpy(dest.data() + direct_written, tls_rx_plain.data(), extra);
                direct_written += extra;
                tls_rx_off = extra;
                if (tls_rx_off == tls_rx_plain.size()) {
                    tls_rx_plain.clear();
                    tls_rx_off = 0;
                }
            }
            return direct_written;
        }
        const std::size_t take = std::min(dest.size(), tls_rx_plain.size());
        std::memcpy(dest.data(), tls_rx_plain.data(), take);
        tls_rx_off = take;
        if (tls_rx_off == tls_rx_plain.size()) {
            tls_rx_plain.clear();
            tls_rx_off = 0;
        }
        return take;
    }

    [[nodiscard]] inline MsgView read_message_view(std::span<const std::uint8_t>* pending = nullptr) {
        MsgView message;
        if (rx.take(message)) [[likely]] return message;
        return read_message_view_slow(pending);
    }

    [[gnu::noinline]] MsgView read_message_view_slow(std::span<const std::uint8_t>* pending) {
        try {
            MsgView message;
            while (!rx.take(message)) {
                const auto size = read_wire_bytes(rx.writable(), pending);
                if (size == 0) throw PgError("PostgreSQL peer closed connection unexpectedly.");
                rx.commit(size);
            }
            return message;
        } catch (const PgError&) {
            healthy = false;
            throw;
        } catch (const std::exception& e) {
            healthy = false;
            throw PgError(std::format("PostgreSQL socket read failed: {}", e.what()));
        }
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

    void perform_scram_sha256(std::span<const std::uint8_t> sasl_mechs_body) {
        bool server_offers_plus = false;
        bool server_offers_plain = false;
        for (std::size_t off = 0; off < sasl_mechs_body.size();) {
            std::size_t nul = off;
            while (nul < sasl_mechs_body.size() && sasl_mechs_body[nul] != 0) ++nul;
            if (nul == off) break;
            std::string_view mech(reinterpret_cast<const char*>(sasl_mechs_body.data() + off), nul - off);
            if (mech == "SCRAM-SHA-256-PLUS") server_offers_plus = true;
            else if (mech == "SCRAM-SHA-256") server_offers_plain = true;
            off = (nul < sasl_mechs_body.size()) ? nul + 1 : sasl_mechs_body.size();
        }

        const bool use_plus = tls_active && tls_client && !tls_client->peer_leaf_cert_der().empty() && server_offers_plus;
        if (!use_plus && !server_offers_plain) {
            throw PgError("PostgreSQL server did not advertise SCRAM-SHA-256 or SCRAM-SHA-256-PLUS.");
        }

        std::string gs2_header = use_plus ? "p=tls-server-end-point,," : "n,,";
        std::string c_b64;
        if (use_plus) {
            auto cb_hash = tls::compute_tls_server_end_point_hash(tls_client->peer_leaf_cert_der());
            if (cb_hash.empty()) {
                throw PgError("Failed to compute RFC 5929 tls-server-end-point channel binding digest.");
            }
            std::vector<std::uint8_t> cb_input;
            cb_input.reserve(gs2_header.size() + cb_hash.size());
            cb_input.insert(cb_input.end(), gs2_header.begin(), gs2_header.end());
            cb_input.insert(cb_input.end(), cb_hash.begin(), cb_hash.end());
            c_b64 = base64_encode(cb_input);
        } else {
            c_b64 = "biws"; // base64("n,,")
        }

        std::array<std::uint8_t, 18> rnd{};
        sys::fill_entropy(rnd);
        std::string client_nonce = base64_encode(rnd);
        std::string client_first_bare = "n=,r=" + client_nonce;
        std::string client_first_full = gs2_header + client_first_bare;

        std::vector<std::uint8_t> out;
        {
            MsgBuilder mb('p', out);
            append_cstr(out, use_plus ? "SCRAM-SHA-256-PLUS" : "SCRAM-SHA-256");
            append_i32_be(out, static_cast<std::int32_t>(client_first_full.size()));
            out.insert(out.end(), client_first_full.begin(), client_first_full.end());
            mb.finish();
        }
        wire_write_all(out);

        auto cont = read_message_view();
        if (cont.type == 'E') throw decode_error_response(cont.body);
        if (cont.type != 'R' || cont.body.size() < 4 || read_i32_be(cont.body.data()) != 11) {
            throw PgError("Expected AuthenticationSASLContinue from PostgreSQL.");
        }
        std::string server_first_owned(reinterpret_cast<const char*>(cont.body.data() + 4), cont.body.size() - 4);
        std::string_view server_first(server_first_owned);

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

        std::string client_final_without_proof = "c=" + c_b64 + ",r=" + server_nonce;
        std::string auth_message = client_first_bare + "," + server_first_owned + "," + client_final_without_proof;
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
        wire_write_all(out);

        auto fin = read_message_view();
        if (fin.type == 'E') throw decode_error_response(fin.body);
        if (fin.type != 'R' || fin.body.size() < 4 || read_i32_be(fin.body.data()) != 12) {
            throw PgError("Expected AuthenticationSASLFinal from PostgreSQL.");
        }
        std::string_view server_final(reinterpret_cast<const char*>(fin.body.data() + 4), fin.body.size() - 4);
        std::string expected_v = "v=" + base64_encode(expected_server_sig);
        if (server_final != expected_v && !server_final.starts_with(expected_v + ",")) {
            throw PgError("SCRAM-SHA-256 server signature verification failed.");
        }
        scram_channel_bound = use_plus;
    }

    void perform_pg_tls_handshake() {
        // PostgreSQL v3 SSLRequest: length=8, code=80877103 (0x04D2162F)
        static constexpr std::array<std::uint8_t, 8> kSslRequest = {
            0x00, 0x00, 0x00, 0x08, 0x04, 0xD2, 0x16, 0x2F
        };
        sock.write_all(kSslRequest);

        std::uint8_t reply = 0;
        if (sock.read_some(std::span<std::uint8_t>(&reply, 1)) != 1) {
            throw PgError("PostgreSQL server closed connection in response to SSLRequest.");
        }
        if (reply == 'N') {
            if (cfg.ssl_mode == PgSslMode::Prefer) {
                tls_active = false;
                return;
            }
            throw PgError("PostgreSQL server rejected TLS (SSLRequest='N') while sslmode requires encryption.");
        }
        if (reply != 'S') {
            throw PgError(std::format("Unexpected PostgreSQL SSLRequest reply byte: 0x{:02x}", reply));
        }

        tls::TlsTcpClientConfig tcfg;
        tcfg.sni = cfg.host;
        tcfg.pq_only = cfg.ssl_pq_only;
        tcfg.verify_peer = (cfg.ssl_mode == PgSslMode::VerifyCa || cfg.ssl_mode == PgSslMode::VerifyFull);
        tcfg.verify_hostname = (cfg.ssl_mode == PgSslMode::VerifyFull);
        if (tcfg.verify_peer) {
            tcfg.trust_roots_der = load_pg_trust_roots(cfg.ssl_root_cert);
        }

        auto client = std::make_unique<tls::Tls13TcpClient>(std::move(tcfg));
        std::vector<std::uint8_t> tx_wire;
        client->start(tx_wire);
        sock.write_all(tx_wire);

        std::array<std::uint8_t, 16384> rx_buf{};
        while (!client->is_complete()) {
            const std::size_t n = sock.read_some(rx_buf);
            if (n == 0) {
                throw PgError("PostgreSQL peer closed connection during TLS 1.3 handshake.");
            }
            tx_wire.clear();
            if (!client->feed_encrypted(std::span<const std::uint8_t>(rx_buf.data(), n), tls_rx_plain, tx_wire)) {
                if (!tx_wire.empty()) {
                    try { sock.write_all(tx_wire); } catch (...) {}
                }
                throw PgError(std::format("PostgreSQL TLS 1.3 handshake failed: {}", client->error()));
            }
            if (!tx_wire.empty()) {
                sock.write_all(tx_wire);
            }
            if (client->peer_closed() && !client->is_complete()) {
                throw PgError("PostgreSQL peer sent TLS close_notify during handshake.");
            }
        }
        tls_client = std::move(client);
        tls_rx_raw.resize(65536);
        tls_rx_plain.reserve(16384);
        tls_tx_cipher.reserve(16384);
        tls_active = true;
    }

    void connect_and_handshake() {
        rx.reset();
        tls_client.reset();
        tls_rx_plain.clear();
        tls_rx_off = 0;
        tls_tx_cipher.clear();
        tls_tx_off = 0;
        tls_active = false;
        scram_channel_bound = false;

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

        // Enforce native PQ-TLS 1.3 on all non-UDS TCP connections unless explicitly disabled.
        if (cfg.unix_socket_dir.empty() && cfg.ssl_mode != PgSslMode::Disable) {
            perform_pg_tls_handshake();
        }

        // StartupMessage (protocol 3.0 = 196608) + zero-RTT vanilla PG 18 PGC_USERSET session tuning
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
            // Vanilla PostgreSQL 18 PGC_USERSET performance tuning (0 extra RTTs, full ACID durability preserved):
            // - jit=off eliminates 10-50ms LLVM JIT spikes on OLTP joins/aggregations
            // - random_page_cost=1.1 matches NVMe/shared_buffers, favoring Index-Only & Covering Scans
            // - work_mem=16MB eliminates disk temp spills on medium sorts & hash joins
            append_cstr(startup, "jit");
            append_cstr(startup, "off");
            append_cstr(startup, "random_page_cost");
            append_cstr(startup, "1.1");
            append_cstr(startup, "work_mem");
            append_cstr(startup, "16MB");
            if (!cfg.application_name.empty()) {
                append_cstr(startup, "application_name");
                append_cstr(startup, cfg.application_name);
            }
            append_u8(startup, 0);
            mb.finish();
        }
        wire_write_all(startup);

        while (true) {
            auto m = read_message_view();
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
                    std::vector<std::uint8_t> pw_msg;
                    MsgBuilder mb('p', pw_msg);
                    append_cstr(pw_msg, cfg.password);
                    mb.finish();
                    wire_write_all(pw_msg);
                } else if (auth_type == 5) {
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
                    wire_write_all(pw_msg);
                } else if (auth_type == 10) {
                    perform_scram_sha256(m.body.subspan(4));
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
        const std::uint8_t* const raw = body.data();
        const std::size_t bsz = body.size();
        std::size_t off = 2;
        for (std::int16_t i = 0; i < count && off < bsz; ++i) {
            const void* nul_ptr = std::memchr(raw + off, 0, bsz - off);
            if (!nul_ptr) break;
            off = static_cast<std::size_t>(static_cast<const std::uint8_t*>(nul_ptr) - raw) + 1;
            if (off + 18 > bsz) break;
            const std::uint32_t type_oid = read_u32_be(raw + off + 6);
            const std::int16_t fmt = read_i16_be(raw + off + 16);
            cols.push_back(ColDesc{
                .type_oid = type_oid,
                .is_binary = (fmt == 1),
                .want_binary = supports_binary_result_oid(type_oid),
            });
            off += 18;
        }
        return cols;
    }

    struct NoopRowFn {};

    template <typename RowFn>
    static void dispatch_data_row_view(
        std::span<const std::uint8_t> body,
        std::span<const ColDesc> cols,
        RowFn&& on_row) {
        if (body.size() < 2) [[unlikely]] return;
        const std::int16_t count = read_i16_be(body.data());
        if (count < 0) [[unlikely]] return;
        const std::size_t ncols = static_cast<std::size_t>(count);

        // Uninitialized stack buffer eliminates 768-byte default-init memset per DataRow!
        static_assert(std::is_trivially_copyable_v<PgRowView::CellSlice>);
        alignas(PgRowView::CellSlice) std::byte stack_raw[32 * sizeof(PgRowView::CellSlice)];
        std::vector<PgRowView::CellSlice> heap_cells;
        PgRowView::CellSlice* cells_ptr = reinterpret_cast<PgRowView::CellSlice*>(stack_raw);
        if (ncols > 32) [[unlikely]] {
            heap_cells.resize(ncols);
            cells_ptr = heap_cells.data();
        }

        const std::uint8_t* const raw = body.data();
        const std::size_t body_sz = body.size();
        const ColDesc* const col_ptr = cols.data();
        const std::size_t col_sz = cols.size();
        const bool cols_cover_all = (ncols <= col_sz);
        std::size_t off = 2;
        std::size_t filled = 0;
        if (cols_cover_all) [[likely]] {
            for (; filled < ncols && off + 4 <= body_sz; ++filled) {
                const std::int32_t len = read_i32_be(raw + off);
                off += 4;
                auto& cs = cells_ptr[filled];
                cs.type_oid = col_ptr[filled].type_oid;
                cs.is_binary = col_ptr[filled].is_binary;
                if (len < 0) {
                    cs.is_null = true;
                    cs.ptr = nullptr;
                    cs.len = 0;
                } else {
                    const auto ulen = static_cast<std::size_t>(len);
                    if (off + ulen > body_sz) [[unlikely]] throw PgError("Truncated PostgreSQL DataRow cell.");
                    cs.is_null = false;
                    cs.ptr = raw + off;
                    cs.len = ulen;
                    off += ulen;
                }
            }
        } else {
            for (; filled < ncols && off + 4 <= body_sz; ++filled) {
                const std::int32_t len = read_i32_be(raw + off);
                off += 4;
                auto& cs = cells_ptr[filled];
                if (filled < col_sz) {
                    cs.type_oid = col_ptr[filled].type_oid;
                    cs.is_binary = col_ptr[filled].is_binary;
                } else {
                    cs.type_oid = 0;
                    cs.is_binary = false;
                }
                if (len < 0) {
                    cs.is_null = true;
                    cs.ptr = nullptr;
                    cs.len = 0;
                } else {
                    const auto ulen = static_cast<std::size_t>(len);
                    if (off + ulen > body_sz) [[unlikely]] throw PgError("Truncated PostgreSQL DataRow cell.");
                    cs.is_null = false;
                    cs.ptr = raw + off;
                    cs.len = ulen;
                    off += ulen;
                }
            }
        }
        for (; filled < ncols; ++filled) {
            cells_ptr[filled] = PgRowView::CellSlice{};
        }
        on_row(PgRowView(cells_ptr, ncols));
    }

    static void append_parse_bind_desc_exec(
        std::string& pkt,
        std::string_view stmt_name,
        std::string_view sql,
        std::span<const PgParam> params,
        bool need_parse,
        bool need_describe,
        bool skip_describe,
        const CachedStmt* cached,
        bool append_sync = false) {
        // Compute exact combined byte size upfront and write via single raw pointer (zero repeated capacity branches!)
        const std::size_t parse_len = need_parse
            ? (1 + 4 + (stmt_name.size() + 1) + (sql.size() + 1) + 2 + params.size() * 4)
            : 0;
        std::size_t bind_body_len = 1 + (stmt_name.size() + 1) + 2 + params.size() * 2 + 2;
        for (const auto& p : params) {
            bind_body_len += 4;
            if (!p.is_null) bind_body_len += p.data_span().size();
        }
        const std::size_t fmt_suffix_len =
            (cached != nullptr && cached->cols_known) ? cached->bind_result_fmt_suffix.size()
                                                      : (skip_describe ? 2 : 4);
        bind_body_len += fmt_suffix_len;
        const std::size_t bind_len = 1 + 4 + bind_body_len;
        const std::size_t desc_len = need_describe ? (1 + 4 + 1 + 1) : 0;
        constexpr std::size_t exec_len = 1 + 4 + 1 + 4;
        const std::size_t sync_len = append_sync ? 5 : 0;

        const std::size_t base_off = pkt.size();
        pkt.resize_and_overwrite(base_off + parse_len + bind_len + desc_len + exec_len + sync_len,
                                 [&](char* storage, std::size_t) noexcept {
            auto* const start = reinterpret_cast<std::uint8_t*>(storage);
            auto* w = start + base_off;

            if (need_parse) [[unlikely]] {
                *w++ = static_cast<std::uint8_t>('P');
                write_i32_be(w, static_cast<std::int32_t>(parse_len - 1)); w += 4;
                if (!stmt_name.empty()) { std::memcpy(w, stmt_name.data(), stmt_name.size()); w += stmt_name.size(); }
                *w++ = 0;
                if (!sql.empty()) { std::memcpy(w, sql.data(), sql.size()); w += sql.size(); }
                *w++ = 0;
                write_i16_be(w, static_cast<std::int16_t>(params.size())); w += 2;
                for (const auto& p : params) { write_u32_be(w, p.type_oid); w += 4; }
            }

            // Bind ('B')
            *w++ = static_cast<std::uint8_t>('B');
            write_i32_be(w, static_cast<std::int32_t>(4 + bind_body_len)); w += 4;
            *w++ = 0; // unnamed portal
            if (!stmt_name.empty()) { std::memcpy(w, stmt_name.data(), stmt_name.size()); w += stmt_name.size(); }
            *w++ = 0;
            write_i16_be(w, static_cast<std::int16_t>(params.size())); w += 2;
            for (const auto& p : params) { write_i16_be(w, p.is_binary ? 1 : 0); w += 2; }
            write_i16_be(w, static_cast<std::int16_t>(params.size())); w += 2;
            for (const auto& p : params) {
                if (p.is_null) {
                    write_i32_be(w, -1); w += 4;
                } else {
                    auto sp = p.data_span();
                    write_i32_be(w, static_cast<std::int32_t>(sp.size())); w += 4;
                    if (!sp.empty()) { std::memcpy(w, sp.data(), sp.size()); w += sp.size(); }
                }
            }
            if (cached != nullptr && cached->cols_known) [[likely]] {
                std::memcpy(w, cached->bind_result_fmt_suffix.data(), cached->bind_result_fmt_suffix.size());
                w += cached->bind_result_fmt_suffix.size();
            } else if (skip_describe) {
                write_i16_be(w, 0); w += 2;
            } else {
                write_i16_be(w, 1); w += 2;
                write_i16_be(w, 0); w += 2;
            }

            if (need_describe) [[unlikely]] {
                *w++ = static_cast<std::uint8_t>('D');
                write_i32_be(w, 6); w += 4;
                *w++ = static_cast<std::uint8_t>('P');
                *w++ = 0;
            }

            // Execute ('E')
            *w++ = static_cast<std::uint8_t>('E');
            write_i32_be(w, 9); w += 4;
            *w++ = 0;
            write_i32_be(w, 0); w += 4;

            if (append_sync) {
                w[0] = static_cast<std::uint8_t>('S');
                w[1] = 0; w[2] = 0; w[3] = 0; w[4] = 4;
                w += sync_len;
            }
            return static_cast<std::size_t>(w - start);
        });
    }

    // Fast zero-alloc single-command Extended Query executor (inlines RowFn directly — zero std::function indirect calls!)
    template <typename RowFn>
    std::int64_t exec_single(
        std::string_view sql,
        std::span<const PgParam> params,
        bool skip_describe,
        RowFn&& on_row,
        std::string* out_command_tag = nullptr) {
        if (inflight_active) [[unlikely]] throw PgError("PostgreSQL connection has an active stepped query.");
        if (!sock.valid()) [[unlikely]] throw PgError("PostgreSQL connection is closed.");

        const std::string* cached_key_ptr = nullptr;
        CachedStmt* cached = lookup_prepared_l0(sql, params, &cached_key_ptr);
        std::string new_stmt_name;
        std::string_view stmt_name_sv;
        bool need_parse = true;
        bool need_describe = !skip_describe;
        bool need_update_cols = false;

        if (cached != nullptr) [[likely]] {
            stmt_name_sv = cached->name;
            need_parse = false;
            ++cache_hits;
            if (cached->cols_known) [[likely]] {
                need_describe = false;
            } else if (!skip_describe) {
                need_describe = true;
                need_update_cols = true;
            }
        } else {
            ++cache_misses;
            if (tx_status != 'E') {
                format_stmt_name(++next_stmt_seq, new_stmt_name);
                stmt_name_sv = new_stmt_name;
            }
        }

        reusable_pkt.clear();
        const std::size_t est_sz = (need_parse ? sql.size() : 0) + 128 + params.size() * 16;
        if (reusable_pkt.capacity() < est_sz) reusable_pkt.reserve(est_sz);
        append_pending_closes(reusable_pkt);
        append_parse_bind_desc_exec(reusable_pkt, stmt_name_sv, sql, params, need_parse, need_describe, skip_describe, cached, /*append_sync=*/true);
        wire_write_all(as_bytes(reusable_pkt));

        std::vector<ColDesc> cols_owned;
        std::span<const ColDesc> active_cols;
        if (cached != nullptr && cached->cols_known) [[likely]] {
            active_cols = cached->cols;
        }

        std::int64_t affected_rows = 0;
        std::optional<PgError> pending_err;
        std::exception_ptr callback_err;
        bool parse_succeeded = !need_parse;
        bool described_ok = false;

        bool callable = true;
        if constexpr (std::is_same_v<std::decay_t<RowFn>, std::function<void(const PgRowView&)>> ||
                      std::is_same_v<std::decay_t<RowFn>, PgRowCallbackRef>) {
            callable = static_cast<bool>(on_row);
        }
        bool in_callback = false;
        auto drain_messages = [&]() {
            while (true) {
                auto m = read_message_view();
                if (m.type == 'D') {
                    if constexpr (!std::is_same_v<std::decay_t<RowFn>, NoopRowFn>) {
                        if (callable && !callback_err) [[likely]] {
                            in_callback = true;
                            dispatch_data_row_view(m.body, active_cols, on_row);
                            in_callback = false;
                        }
                    }
                } else if (m.type == '2' || m.type == '3' || m.type == 'N' || m.type == 'S') {
                    continue;
                } else if (m.type == 'C') {
                    std::size_t nul = 0;
                    while (nul < m.body.size() && m.body[nul] != 0) ++nul;
                    std::string_view tag_sv(reinterpret_cast<const char*>(m.body.data()), nul);
                    affected_rows = parse_command_affected_rows(tag_sv);
                    if (out_command_tag) out_command_tag->assign(tag_sv);
                } else if (m.type == 'Z') {
                    if (!m.body.empty()) tx_status = static_cast<char>(m.body[0]);
                    return;
                } else if (m.type == '1') {
                    parse_succeeded = true;
                } else if (m.type == 'T') {
                    cols_owned = parse_row_description(m.body);
                    active_cols = cols_owned;
                    described_ok = true;
                } else if (m.type == 'n') {
                    cols_owned.clear();
                    active_cols = {};
                    described_ok = true;
                } else if (m.type == 'A') {
                    pending_notifications.push_back(parse_notification(m.body));
                } else if (m.type == 'E' && !pending_err) {
                    pending_err.emplace(decode_error_response(m.body));
                }
            }
        };

        if constexpr (std::is_same_v<std::decay_t<RowFn>, NoopRowFn>) {
            drain_messages();
        } else {
            try {
                drain_messages();
            } catch (...) {
                if (!in_callback) throw;
                in_callback = false;
                callback_err = std::current_exception();
                // Drain remaining messages until ReadyForQuery ('Z') so the connection remains synchronized.
                drain_messages();
            }
        }

        if (!pending_err) {
            if (need_parse && parse_succeeded && !new_stmt_name.empty()) {
                CachedStmt cs;
                cs.name = std::move(new_stmt_name);
                if (described_ok) {
                    populate_cached_cols(cs, std::move(cols_owned));
                }
                store_prepared_stmt(reusable_key_buf, std::move(cs), sql.data(), sql.size(), params.size());
            } else if (need_update_cols && described_ok && cached != nullptr) {
                populate_cached_cols(*cached, std::move(cols_owned));
            }
        } else {
            if (!need_parse && pending_err->sqlstate == "0A000" && cached_key_ptr != nullptr) {
                if (auto it = prepared_cache.find(*cached_key_ptr); it != prepared_cache.end()) {
                    invalidate_l0_stmt(&it->second);
                    pending_closes.push_back(std::move(it->second.name));
                    prepared_cache.erase(it);
                }
            }
            throw *pending_err;
        }
        if (callback_err) std::rethrow_exception(callback_err);
        return affected_rows;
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
    return impl_ && impl_->healthy && !impl_->inflight_active && impl_->sock.valid() && impl_->tx_status != 'E';
}
bool PgConnection::is_tls_active() const noexcept {
    return impl_ && impl_->tls_active && impl_->tls_client != nullptr;
}
bool PgConnection::tls_is_pq_kex() const noexcept {
    return impl_ && impl_->tls_active && impl_->tls_client && impl_->tls_client->is_pq_kex();
}
std::string_view PgConnection::tls_group_name() const noexcept {
    if (!impl_ || !impl_->tls_active || !impl_->tls_client) return "none";
    return tls::group_name(impl_->tls_client->negotiated_group());
}
bool PgConnection::used_scram_channel_binding() const noexcept {
    return impl_ && impl_->scram_channel_bound;
}
bool PgConnection::in_transaction() const noexcept {
    return impl_ && (impl_->tx_status == 'T' || impl_->tx_status == 'E');
}
std::uint64_t PgConnection::prepared_cache_hits() const noexcept { return impl_ ? impl_->cache_hits : 0; }
std::uint64_t PgConnection::prepared_cache_misses() const noexcept { return impl_ ? impl_->cache_misses : 0; }

void PgConnection::set_command_timeout_ms(int timeout_ms) {
    if (impl_ && impl_->sock.valid()) {
        impl_->cfg.command_timeout_ms = timeout_ms;
        impl_->sock.set_timeout_ms(timeout_ms);
    }
}

void PgConnection::shrink_idle_buffers() noexcept {
    if (!impl_ || impl_->inflight_active) return;
    impl_->rx.shrink_idle_buffers();
    if (impl_->reusable_pkt.capacity() > 256 * 1024) {
        std::string slim;
        slim.reserve(4096);
        impl_->reusable_pkt.swap(slim);
    }
    if (impl_->reusable_pipe_plans.capacity() > 64) {
        std::vector<Impl::PipePlan> slim;
        impl_->reusable_pipe_plans.swap(slim);
    }
}

void PgConnection::close() noexcept {
    if (!impl_ || !impl_->sock.valid()) return;
    if (impl_->healthy && !impl_->inflight_active) {
        try {
            static constexpr std::uint8_t kTerm[5] = {'X', 0, 0, 0, 4};
            impl_->wire_write_all(kTerm);
            if (impl_->tls_active && impl_->tls_client) {
                std::vector<std::uint8_t> cn;
                impl_->tls_client->append_close_notify(cn);
                if (!cn.empty()) impl_->sock.write_all(cn);
            }
        } catch (...) {}
    }
    impl_->healthy = false;
    impl_->tls_active = false;
    impl_->tls_client.reset();
    impl_->tls_rx_plain.clear();
    impl_->tls_rx_off = 0;
    impl_->tls_tx_cipher.clear();
    impl_->tls_tx_off = 0;
    impl_->rx.reset();
    impl_->sock.close();
    if (!impl_->advancing_query) {
        impl_->inflight_active = false;
        impl_->inflight_storage.reset();
    }
}

void PgConnection::execute_batch_sql(std::string_view multi_sql) {
    execute_simple_query(multi_sql, {});
}

void PgConnection::execute_simple_query(std::string_view sql, std::string_view expected_tag) {
    if (!impl_ || !impl_->sock.valid()) throw PgError("PostgreSQL connection is closed.");
    if (impl_->inflight_active) throw PgError("PostgreSQL connection has an active stepped query.");
    impl_->write_simple_query(sql);

    std::optional<PgError> pending_err;
    bool matched_tag = false;
    bool rolled_back = false;
    bool ready_idle = false;
    while (true) {
        auto m = impl_->read_message_view();
        if (m.type == 'A') {
            impl_->pending_notifications.push_back(Impl::parse_notification(m.body));
        } else if (m.type == 'E' && !pending_err) {
            pending_err.emplace(Impl::decode_error_response(m.body));
        } else if (m.type == 'Z') {
            if (!m.body.empty()) impl_->tx_status = static_cast<char>(m.body[0]);
            ready_idle = m.body.size() == 1 && impl_->tx_status == 'I';
            break;
        } else if (!expected_tag.empty() && m.type == 'C') {
            const auto tag = !m.body.empty() && m.body.back() == 0
                ? std::string_view(reinterpret_cast<const char*>(m.body.data()), m.body.size() - 1)
                : std::string_view{};
            matched_tag = tag == expected_tag;
            rolled_back = tag == "ROLLBACK";
        }
    }
    if (!expected_tag.empty() && !ready_idle) {
        impl_->healthy = false;
        throw PgError("PostgreSQL did not return to idle after COMMIT.");
    }
    if (pending_err) throw *pending_err;
    if (rolled_back) throw PgCommitRolledBackError();
    if (!expected_tag.empty() && !matched_tag) {
        throw PgError("PostgreSQL did not confirm COMMIT.");
    }
}

void PgConnection::start_query(std::string_view sql, std::span<const PgParam> params,
                               std::function<void(const PgRowView&)> on_row,
                               std::chrono::steady_clock::time_point deadline, bool binary_results) {
    if (!is_healthy() || in_transaction() || impl_->advancing_query) {
        throw PgError("Stepped query requires an idle PostgreSQL connection.");
    }
    auto& state = impl_->inflight_storage;
    state.reset();
    state.on_row = std::move(on_row);
    state.deadline = deadline;

    const std::string* cached_key_ptr = nullptr;
    Impl::CachedStmt* cached = impl_->lookup_prepared_l0(sql, params, &cached_key_ptr);
    std::string_view stmt_name_sv;
    bool need_parse = true;
    bool need_describe = true;

    if (cached != nullptr) [[likely]] {
        stmt_name_sv = cached->name;
        need_parse = false;
        ++impl_->cache_hits;
        if (cached->cols_known) [[likely]] {
            need_describe = false;
            state.cached_cols_ptr = binary_results ? &cached->all_binary_cols : &cached->cols;
        } else {
            state.need_update_cols = true;
        }
        state.cached_stmt = cached;
        state.cached_key_ptr = cached_key_ptr;
    } else {
        ++impl_->cache_misses;
        if (impl_->tx_status != 'E') {
            format_stmt_name(++impl_->next_stmt_seq, state.new_stmt_name);
            stmt_name_sv = state.new_stmt_name;
            state.cache_key.assign(impl_->reusable_key_buf);
            state.l0_sql_ptr = sql.data();
            state.l0_sql_len = sql.size();
            state.l0_param_count = params.size();
        }
    }
    state.need_parse = need_parse;
    state.parse_succeeded = !need_parse;

    auto& packet = impl_->reusable_pkt;
    packet.clear();
    const std::size_t est_sz = (need_parse ? sql.size() : 0) + 128 + params.size() * 16;
    if (packet.capacity() < est_sz) packet.reserve(est_sz);
    impl_->append_pending_closes(packet);
    static const Impl::CachedStmt binary_format = [] {
        Impl::CachedStmt format;
        format.cols_known = true;
        format.bind_result_fmt_suffix = {0, 1, 0, 1}; // One result format: binary for every column.
        return format;
    }();
    const Impl::CachedStmt* fmt_hint = binary_results ? &binary_format : cached;
    Impl::append_parse_bind_desc_exec(packet, stmt_name_sv, sql, params, need_parse, need_describe, false, fmt_hint, /*append_sync=*/true);
    // Immediate optimistic non-blocking flush puts query bytes (plaintext or TLS 1.3) on the wire
    // before waking the scheduler thread — cuts 1 full thread-wakeup round-trip on async PG queries!
    if (!packet.empty()) {
        if (!impl_->tls_active) {
            bool blocked = false;
            const auto sent = impl_->sock.try_write(as_bytes(packet), blocked);
            if (sent > 0) state.written = static_cast<std::size_t>(sent);
        } else if (impl_->tls_tx_off == impl_->tls_tx_cipher.size()) {
            impl_->tls_tx_cipher.clear();
            impl_->tls_tx_off = 0;
            const std::size_t take = std::min<std::size_t>(packet.size(), 64 * 1024);
            impl_->tls_client->encrypt_app_data(as_bytes(packet).first(take), impl_->tls_tx_cipher);
            state.written = take;
            bool blocked = false;
            const auto sent = impl_->sock.try_write(impl_->tls_tx_cipher, blocked);
            if (sent > 0) {
                impl_->tls_tx_off = static_cast<std::size_t>(sent);
                if (impl_->tls_tx_off == impl_->tls_tx_cipher.size()) {
                    impl_->tls_tx_cipher.clear();
                    impl_->tls_tx_off = 0;
                }
            }
        }
    }
    impl_->inflight_active = true;
}

int PgConnection::query_socket() const noexcept {
    return impl_ && impl_->inflight_active ? impl_->sock.native() : -1;
}

void PgConnection::cancel_query() noexcept {
    if (impl_ && impl_->inflight_active) close();
}

PgConnection::QueryStep PgConnection::advance_query_nothrow(std::exception_ptr& out_error) noexcept {
    out_error = nullptr;
    if (!impl_ || !impl_->inflight_active || impl_->advancing_query) {
        out_error = std::make_exception_ptr(PgError("No ready PostgreSQL stepped query to advance."));
        return QueryStep::Complete;
    }
    auto& conn = *impl_;
    auto& state = conn.inflight_storage;
    conn.advancing_query = true;
    struct ClearAdvance {
        bool& flag;
        ~ClearAdvance() { flag = false; }
    } clear{conn.advancing_query};

    auto fail = [&](std::string_view msg) noexcept -> QueryStep {
        close();
        conn.inflight_active = false;
        state.reset();
        out_error = std::make_exception_ptr(PgError(std::string(msg)));
        return QueryStep::Complete;
    };

    bool finished = false;
    constexpr std::size_t io_chunk = 64 * 1024;
    if (std::chrono::steady_clock::now() >= state.deadline) {
        return fail("PostgreSQL stepped query timed out.");
    }

    unsigned io_budget = 0;
    unsigned msg_budget = 0;
    while (io_budget < 32 && msg_budget < 256 && !finished) {
        bool in_callback = false;
        try {
            for (; io_budget < 32 && msg_budget < 256; ) {
                if ((msg_budget > 0 && (msg_budget & 31u) == 0) &&
                    std::chrono::steady_clock::now() >= state.deadline) {
                    return fail("PostgreSQL stepped query timed out.");
                }
                if (!conn.sock.valid()) return fail("PostgreSQL stepped query was cancelled.");
                Impl::MsgView msg;
                if (!conn.tls_active) {
                    if (state.written < conn.reusable_pkt.size()) {
                        ++io_budget;
                        const auto pending = as_bytes(conn.reusable_pkt).subspan(state.written);
                        bool blocked = false;
                        const auto sent = conn.sock.try_write(pending.first(std::min(pending.size(), io_chunk)), blocked);
                        if (sent <= 0 && !blocked) return fail("PostgreSQL stepped query write failed.");
                        if (sent > 0) state.written += static_cast<std::size_t>(sent);
                    }
                    if (!conn.rx.take(msg)) {
                        ++io_budget;
                        const auto room = conn.rx.writable();
                        bool blocked = false;
                        const auto n = conn.sock.try_read(room.first(std::min(room.size(), io_chunk)), blocked);
                        if (blocked) {
                            return state.written == conn.reusable_pkt.size() ? QueryStep::NeedRead : QueryStep::NeedReadWrite;
                        }
                        if (n <= 0) return fail("PostgreSQL stepped query read failed.");
                        conn.rx.commit(static_cast<std::size_t>(n));
                        continue;
                    }
                    ++msg_budget;
                } else {
                    if (state.written < conn.reusable_pkt.size() && conn.tls_tx_off == conn.tls_tx_cipher.size()) {
                        conn.tls_tx_cipher.clear();
                        conn.tls_tx_off = 0;
                        const auto pending = as_bytes(conn.reusable_pkt).subspan(state.written);
                        const std::size_t take = std::min<std::size_t>(pending.size(), io_chunk);
                        conn.tls_client->encrypt_app_data(pending.first(take), conn.tls_tx_cipher);
                        state.written += take;
                    }
                    if (conn.tls_tx_off < conn.tls_tx_cipher.size()) {
                        ++io_budget;
                        const auto rem = std::span<const std::uint8_t>(conn.tls_tx_cipher).subspan(conn.tls_tx_off);
                        bool blocked = false;
                        const auto sent = conn.sock.try_write(rem.first(std::min(rem.size(), io_chunk)), blocked);
                        if (sent <= 0 && !blocked) return fail("PostgreSQL TLS stepped query write failed.");
                        if (sent > 0) {
                            conn.tls_tx_off += static_cast<std::size_t>(sent);
                            if (conn.tls_tx_off == conn.tls_tx_cipher.size()) {
                                conn.tls_tx_cipher.clear();
                                conn.tls_tx_off = 0;
                            }
                        }
                    }
                    if (!conn.rx.take(msg)) {
                        if (conn.tls_rx_off < conn.tls_rx_plain.size()) {
                            const auto room = conn.rx.writable();
                            const std::size_t take = std::min(room.size(), conn.tls_rx_plain.size() - conn.tls_rx_off);
                            std::memcpy(room.data(), conn.tls_rx_plain.data() + conn.tls_rx_off, take);
                            conn.tls_rx_off += take;
                            if (conn.tls_rx_off == conn.tls_rx_plain.size()) {
                                conn.tls_rx_plain.clear();
                                conn.tls_rx_off = 0;
                            }
                            conn.rx.commit(take);
                            continue;
                        }
                        conn.tls_rx_plain.clear();
                        conn.tls_rx_off = 0;
                        ++io_budget;
                        if (conn.tls_rx_raw.size() < 65536) conn.tls_rx_raw.resize(65536);
                        bool blocked = false;
                        const auto n = conn.sock.try_read(conn.tls_rx_raw, blocked);
                        if (blocked) {
                            const bool tx_done = (state.written == conn.reusable_pkt.size() && conn.tls_tx_off == conn.tls_tx_cipher.size());
                            return tx_done ? QueryStep::NeedRead : QueryStep::NeedReadWrite;
                        }
                        if (n <= 0) return fail("PostgreSQL TLS stepped query read failed.");
                        conn.tls_ctrl_tx.clear();
                        const auto room = conn.rx.writable();
                        std::size_t direct_written = 0;
                        if (!conn.tls_client->feed_encrypted_into(
                                std::span<const std::uint8_t>(conn.tls_rx_raw.data(), static_cast<std::size_t>(n)),
                                room.data(), direct_written, room.size(),
                                conn.tls_rx_plain, conn.tls_ctrl_tx)) {
                            return fail("PostgreSQL TLS stepped query decryption failed.");
                        }
                        if (direct_written > 0) [[likely]] {
                            conn.rx.commit(direct_written);
                        }
                        if (!conn.tls_ctrl_tx.empty()) {
                            conn.tls_tx_cipher.insert(conn.tls_tx_cipher.end(), conn.tls_ctrl_tx.begin(), conn.tls_ctrl_tx.end());
                        }
                        if (conn.tls_client->peer_closed() && direct_written == 0 && conn.tls_rx_plain.empty()) {
                            return fail("PostgreSQL TLS peer closed connection during stepped query.");
                        }
                        continue;
                    }
                    ++msg_budget;
                }
                switch (msg.type) {
                    case 'D':
                        if (!state.error && state.on_row && !state.callback_error) [[likely]] {
                            const std::span<const Impl::ColDesc> cols = state.cached_cols_ptr
                                ? std::span<const Impl::ColDesc>(*state.cached_cols_ptr)
                                : std::span<const Impl::ColDesc>(state.columns);
                            in_callback = true;
                            Impl::dispatch_data_row_view(msg.body, cols, state.on_row);
                            in_callback = false;
                        }
                        break;
                    case '1':
                        state.parse_succeeded = true;
                        break;
                    case 'T':
                        state.columns = Impl::parse_row_description(msg.body);
                        state.cached_cols_ptr = nullptr;
                        state.described_ok = true;
                        break;
                    case 'n':
                        state.columns.clear();
                        state.cached_cols_ptr = nullptr;
                        state.described_ok = true;
                        break;
                    case 'A': conn.pending_notifications.push_back(Impl::parse_notification(msg.body)); break;
                    case 'E':
                        if (!state.error) state.error.emplace(Impl::decode_error_response(msg.body));
                        break;
                    case 'Z':
                        if (state.written != conn.reusable_pkt.size() || msg.body.size() != 1) {
                            return fail("Invalid ReadyForQuery in PostgreSQL stepped query.");
                        }
                        conn.tx_status = static_cast<char>(msg.body[0]);
                        finished = true;
                        break;
                    case 'G': case 'H': case 'W':
                        return fail("COPY requires its dedicated PostgreSQL protocol path.");
                    default: break;
                }
                if (finished) break;
            }
        } catch (...) {
            if (in_callback) {
                state.callback_error = std::current_exception();
                ++msg_budget;
                continue;
            }
            close();
            conn.inflight_active = false;
            state.reset();
            out_error = std::current_exception();
            return QueryStep::Complete;
        }
    }
    if (!finished) return QueryStep::Yield;

    try {
        if (!state.error) {
            if (state.need_parse && state.parse_succeeded && !state.new_stmt_name.empty() && !state.cache_key.empty()) {
                Impl::CachedStmt cs;
                cs.name = std::move(state.new_stmt_name);
                if (state.described_ok) {
                    Impl::populate_cached_cols(cs, std::move(state.columns));
                }
                conn.store_prepared_stmt(
                    std::move(state.cache_key), std::move(cs),
                    state.l0_sql_ptr, state.l0_sql_len, state.l0_param_count);
            } else if (state.need_update_cols && state.described_ok && state.cached_stmt != nullptr) {
                Impl::populate_cached_cols(*state.cached_stmt, std::move(state.columns));
            }
        } else if (!state.need_parse && state.error->sqlstate == "0A000" && state.cached_key_ptr != nullptr) {
            if (auto it = conn.prepared_cache.find(*state.cached_key_ptr); it != conn.prepared_cache.end()) {
                conn.invalidate_l0_stmt(&it->second);
                conn.pending_closes.push_back(std::move(it->second.name));
                conn.prepared_cache.erase(it);
            }
        }
    } catch (...) {
        // Cache update failure is non-fatal for an already-completed query
    }

    if (state.error) {
        out_error = std::make_exception_ptr(std::move(*state.error));
    } else if (state.callback_error) {
        out_error = std::move(state.callback_error);
    }
    conn.inflight_active = false;
    state.reset();
    return QueryStep::Complete;
}

PgConnection::QueryStep PgConnection::advance_query() {
    std::exception_ptr err;
    const auto step = advance_query_nothrow(err);
    if (err) std::rethrow_exception(err);
    return step;
}

PgResult PgConnection::query(std::string_view sql, std::span<const PgParam> params) {
    if (!impl_ || !impl_->sock.valid()) throw PgError("PostgreSQL connection is closed.");
    PgResult res;
    res.affected_rows = impl_->exec_single(
        sql,
        params,
        /*skip_describe=*/false,
        [&res](const PgRowView& rv) {
            PgRow row;
            const std::size_t n = rv.size();
            row.cells.resize(n);
            for (std::size_t i = 0; i < n; ++i) {
                auto& cell = row.cells[i];
                cell.type_oid = rv.type_oid(i);
                cell.is_binary = rv.is_binary(i);
                if (rv.is_null(i)) {
                    cell.is_null = true;
                } else {
                    auto sp = rv.raw_span(i);
                    cell.assign_bytes(sp.data(), sp.size());
                }
            }
            res.rows.push_back(std::move(row));
        },
        &res.command_tag);
    return res;
}

std::int64_t PgConnection::query_each(
    std::string_view sql,
    std::span<const PgParam> params,
    PgRowCallbackRef on_row) {
    if (!impl_ || !impl_->sock.valid()) throw PgError("PostgreSQL connection is closed.");
    return impl_->exec_single(sql, params, /*skip_describe=*/false, on_row);
}

std::vector<std::int64_t> PgConnection::execute_pipeline(std::span<const PgPipelineItem> items) {
    std::vector<std::int64_t> affected(items.size(), 0);
    if (!items.empty()) execute_pipeline_impl(items, affected.data(), /*append_commit=*/false);
    return affected;
}

void PgConnection::execute_pipeline_discard(std::span<const PgPipelineItem> items) {
    if (!items.empty()) execute_pipeline_impl(items, nullptr, /*append_commit=*/false);
}

void PgConnection::execute_pipeline_impl(std::span<const PgPipelineItem> items, std::int64_t* out_affected, bool append_commit) {
    if (!impl_ || !impl_->sock.valid()) throw PgError("PostgreSQL connection is closed.");
    if (impl_->inflight_active) throw PgError("PostgreSQL connection has an active stepped query.");
    const std::size_t n_items = items.size();
    const std::size_t n = n_items + (append_commit ? 1uz : 0uz);
    if (n == 0) return;

    auto& plans = impl_->reusable_pipe_plans;
    if (plans.size() < n) plans.resize(n);
    for (std::size_t i = 0; i < n; ++i) plans[i].reset();

    // Lazily populated ONLY when a pipeline item misses prepared_cache (zero heap allocs on warm pipelines!)
    std::vector<std::pair<std::string_view, std::size_t>> batch_new_stmts;

    auto& pkt = impl_->reusable_pkt;
    pkt.clear();
    if (pkt.capacity() < n * 128) pkt.reserve(n * 192);
    impl_->append_pending_closes(pkt);

    static constexpr std::string_view kCommitSql = "COMMIT";
    const char* prev_sql_ptr = nullptr;
    std::size_t prev_sql_len = 0;
    std::span<const PgParam> prev_params{};
    Impl::CachedStmt* prev_cached = nullptr;
    const std::string* prev_cached_key_ptr = nullptr;

    auto encode_one = [&](std::size_t i, std::string_view sql, std::span<const PgParam> params, bool skip_describe) {
        auto& pl = plans[i];
        const std::string* cached_key_ptr = nullptr;
        Impl::CachedStmt* cached = nullptr;
        // Intra-pipeline zero-memcmp reuse when adjacent items share the same live SQL literal & param OIDs
        if (prev_cached != nullptr && sql.data() == prev_sql_ptr && sql.size() == prev_sql_len &&
            params.size() == prev_params.size()) {
            bool same_oids = true;
            for (std::size_t k = 0; k < params.size(); ++k) {
                if (params[k].type_oid != prev_params[k].type_oid) { same_oids = false; break; }
            }
            if (same_oids) {
                cached = prev_cached;
                cached_key_ptr = prev_cached_key_ptr;
            }
        }
        if (cached == nullptr) {
            cached = impl_->lookup_prepared_l0(sql, params, &cached_key_ptr);
        }
        prev_sql_ptr = sql.data();
        prev_sql_len = sql.size();
        prev_params = params;
        prev_cached = cached;
        prev_cached_key_ptr = cached_key_ptr;
        std::string_view stmt_name_sv;

        if (cached != nullptr) [[likely]] {
            pl.cached = cached;
            pl.cached_key_ptr = cached_key_ptr;
            stmt_name_sv = pl.cached->name;
            pl.need_parse = false;
            ++impl_->cache_hits;
            if (pl.cached->cols_known) [[likely]] {
                pl.need_describe = false;
            } else if (!skip_describe) {
                pl.need_describe = true;
                pl.need_update_cols = true;
            }
        } else {
            std::string_view key_sv(impl_->reusable_key_buf);
            std::size_t dup_idx = n;
            for (const auto& [prev_key, prev_idx] : batch_new_stmts) {
                if (prev_key == key_sv) {
                    dup_idx = prev_idx;
                    break;
                }
            }
            if (dup_idx < n) {
                // Same uncached SQL already emitted Parse earlier in this exact pipeline batch -> reuse its name!
                stmt_name_sv = plans[dup_idx].new_stmt_name;
                pl.need_parse = false;
                pl.need_describe = !skip_describe;
                ++impl_->cache_hits;
            } else {
                ++impl_->cache_misses;
                pl.need_parse = true;
                pl.need_describe = !skip_describe;
                if (impl_->tx_status != 'E') {
                    pl.cache_key.assign(key_sv);
                    pl.l0_sql_ptr = sql.data();
                    pl.l0_sql_len = sql.size();
                    pl.l0_param_count = params.size();
                    format_stmt_name(++impl_->next_stmt_seq, pl.new_stmt_name);
                    stmt_name_sv = pl.new_stmt_name;
                    batch_new_stmts.emplace_back(std::string_view(pl.cache_key), i);
                }
            }
        }

        Impl::append_parse_bind_desc_exec(
            pkt, stmt_name_sv, sql, params,
            pl.need_parse, pl.need_describe, skip_describe, pl.cached,
            /*append_sync=*/(i + 1 == n));
    };

    for (std::size_t i = 0; i < n_items; ++i) {
        const auto& item = items[i];
        encode_one(i, item.sql, item.params, item.skip_describe);
    }
    if (append_commit) {
        encode_one(n_items, kCommitSql, {}, true);
    }

    // Keep the small one-shot path. A packet larger than this conservative
    // bound can fill the peer's socket while it is trying to send rows back.
    struct PipelineSync {
        Impl& connection;
        bool reached_ready = false;
        ~PipelineSync() {
            if (!reached_ready) {
                connection.healthy = false;
                connection.sock.close();
            }
        }
    } sync{*impl_};
    std::span<const std::uint8_t> pending;
    const auto packet = as_bytes(pkt);
    if (packet.size() > 16 * 1024) pending = packet;
    else impl_->wire_write_all(packet);

    std::size_t cur_idx = 0;
    std::size_t err_idx = n;
    std::optional<PgError> pending_err;
    std::exception_ptr callback_err;

    std::span<const Impl::ColDesc> cur_cols;
    auto refresh_cur_cols = [&](std::size_t idx) noexcept {
        if (idx < n_items) {
            const auto& pl = plans[idx];
            if (!pl.cols_owned.empty()) cur_cols = pl.cols_owned;
            else if (pl.cached != nullptr && pl.cached->cols_known) cur_cols = pl.cached->cols;
            else cur_cols = {};
        } else {
            cur_cols = {};
        }
    };
    refresh_cur_cols(0);

    bool in_callback = false;
    auto drain_pipeline = [&]() {
        while (true) {
            auto m = impl_->read_message_view(&pending);
            if (m.type == 'D') {
                if (!pending_err && cur_idx < n_items && items[cur_idx].on_row && !callback_err) [[likely]] {
                    in_callback = true;
                    Impl::dispatch_data_row_view(m.body, cur_cols, items[cur_idx].on_row);
                    in_callback = false;
                }
            } else if (m.type == 'C') {
                if (!pending_err && cur_idx < n) [[likely]] {
                    if (out_affected && cur_idx < n_items) {
                        std::size_t nul = 0;
                        while (nul < m.body.size() && m.body[nul] != 0) ++nul;
                        std::string_view tag_sv(reinterpret_cast<const char*>(m.body.data()), nul);
                        out_affected[cur_idx] = parse_command_affected_rows(tag_sv);
                    }
                    ++cur_idx;
                    refresh_cur_cols(cur_idx);
                }
            } else if (m.type == '2' || m.type == '3' || m.type == 'N' || m.type == 'S') {
                continue;
            } else if (m.type == 'Z') {
                if (!pending.empty()) throw PgError("PostgreSQL replied before pipeline Sync was sent.");
                sync.reached_ready = true;
                if (!m.body.empty()) impl_->tx_status = static_cast<char>(m.body[0]);
                return;
            } else if (m.type == 'A') {
                impl_->pending_notifications.push_back(Impl::parse_notification(m.body));
            } else if (m.type == 'E') {
                if (!pending_err) {
                    pending_err.emplace(Impl::decode_error_response(m.body));
                    err_idx = cur_idx;
                }
            } else if (pending_err || cur_idx >= n) {
                continue;
            } else if (m.type == '1') {
                plans[cur_idx].parse_ok = true;
            } else if (m.type == 'n') {
                plans[cur_idx].cols_owned.clear();
                plans[cur_idx].described_ok = true;
                cur_cols = {};
            } else if (m.type == 'T') {
                plans[cur_idx].cols_owned = Impl::parse_row_description(m.body);
                plans[cur_idx].described_ok = true;
                cur_cols = plans[cur_idx].cols_owned;
            } else if (m.type == 'I') {
                if (out_affected && cur_idx < n_items) out_affected[cur_idx] = 0;
                ++cur_idx;
                refresh_cur_cols(cur_idx);
            }
        }
    };

    try {
        drain_pipeline();
    } catch (...) {
        if (!in_callback) throw;
        in_callback = false;
        callback_err = std::current_exception();
        drain_pipeline();
    }

    if (!pending_err) {
        for (std::size_t i = 0; i < n; ++i) {
            auto& pl = plans[i];
            if (pl.need_parse && pl.parse_ok && !pl.new_stmt_name.empty() && !pl.cache_key.empty()) {
                Impl::CachedStmt cs;
                cs.name = std::move(pl.new_stmt_name);
                if (pl.described_ok) {
                    Impl::populate_cached_cols(cs, std::move(pl.cols_owned));
                }
                impl_->store_prepared_stmt(
                    std::move(pl.cache_key), std::move(cs),
                    pl.l0_sql_ptr, pl.l0_sql_len, pl.l0_param_count);
            } else if (pl.need_update_cols && pl.described_ok && pl.cached != nullptr) {
                Impl::populate_cached_cols(*pl.cached, std::move(pl.cols_owned));
            }
        }
    } else {
        if (err_idx < n && !plans[err_idx].need_parse && pending_err->sqlstate == "0A000") {
            const std::string* key_ptr = plans[err_idx].cached_key_ptr;
            std::string_view err_key;
            if (key_ptr) {
                err_key = std::string_view(*key_ptr);
            } else if (err_idx < n_items) {
                err_key = impl_->fill_cache_key(items[err_idx].sql, items[err_idx].params);
            } else {
                err_key = impl_->fill_cache_key(kCommitSql, {});
            }
            if (auto it = impl_->prepared_cache.find(err_key); it != impl_->prepared_cache.end()) {
                impl_->invalidate_l0_stmt(&it->second);
                impl_->pending_closes.push_back(std::move(it->second.name));
                impl_->prepared_cache.erase(it);
            }
        }
        throw *pending_err;
    }

    if (callback_err) std::rethrow_exception(callback_err);
}

std::int64_t PgConnection::execute(std::string_view sql, std::span<const PgParam> params) {
    if (!impl_ || !impl_->sock.valid()) throw PgError("PostgreSQL connection is closed.");
    return impl_->exec_single(sql, params, /*skip_describe=*/true, Impl::NoopRowFn{});
}

std::optional<PgCell> PgConnection::scalar(std::string_view sql, std::span<const PgParam> params) {
    if (!impl_ || !impl_->sock.valid()) throw PgError("PostgreSQL connection is closed.");
    std::optional<PgCell> out;
    (void)impl_->exec_single(sql, params, /*skip_describe=*/false, [&out](const PgRowView& rv) {
        if (out.has_value() || rv.size() == 0 || rv.is_null(0)) return;
        PgCell c;
        c.type_oid = rv.type_oid(0);
        c.is_binary = rv.is_binary(0);
        auto sp = rv.raw_span(0);
        c.assign_bytes(sp.data(), sp.size());
        out.emplace(std::move(c));
    });
    return out;
}

std::int64_t PgConnection::copy_in_binary(std::string_view copy_sql, std::span<const std::uint8_t> binary_stream) {
    if (!impl_ || !impl_->sock.valid()) throw PgError("PostgreSQL connection is closed.");
    if (impl_->inflight_active) throw PgError("PostgreSQL connection has an active stepped query.");
    impl_->write_simple_query(copy_sql);

    bool copy_in_ready = false;
    std::optional<PgError> pending_err;
    while (!copy_in_ready) {
        auto m = impl_->read_message_view();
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
        impl_->wire_writev_all(vecs);
        off += take;
    }
    static constexpr std::uint8_t kCopyDone[5] = {'c', 0, 0, 0, 4};
    impl_->wire_write_all(kCopyDone);

    std::int64_t affected = 0;
    while (true) {
        auto m = impl_->read_message_view();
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

std::int64_t PgConnection::copy_in_binary_stream(
    std::string_view copy_sql,
    const std::function<void(PgBinaryCopyStream&)>& producer) {
    if (!impl_ || !impl_->sock.valid()) throw PgError("PostgreSQL connection is closed.");
    if (impl_->inflight_active) throw PgError("PostgreSQL connection has an active stepped query.");
    impl_->write_simple_query(copy_sql);

    bool copy_in_ready = false;
    std::optional<PgError> pending_err;
    while (!copy_in_ready) {
        auto m = impl_->read_message_view();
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

    auto flush_cb = [](void* ctx, std::span<const std::uint8_t> chunk) {
        auto* imp = static_cast<Impl*>(ctx);
        constexpr std::size_t kChunk = 65536;
        std::size_t off = 0;
        while (off < chunk.size()) {
            const std::size_t take = std::min<std::size_t>(kChunk, chunk.size() - off);
            std::uint8_t hdr[5];
            hdr[0] = 'd';
            write_i32_be(hdr + 1, static_cast<std::int32_t>(4 + take));
            std::array<std::span<const std::uint8_t>, 2> vecs = {
                std::span<const std::uint8_t>(hdr, 5),
                chunk.subspan(off, take),
            };
            imp->wire_writev_all(vecs);
            off += take;
        }
    };

    try {
        PgBinaryCopyStream stream(impl_.get(), flush_cb);
        producer(stream);
        stream.finish();
    } catch (...) {
        // Send CopyFail ('f') so the PostgreSQL backend leaves CopyIn state cleanly.
        try {
            static constexpr std::uint8_t kCopyFail[] = {'f', 0, 0, 0, 12, 'a', 'b', 'o', 'r', 't', 'e', 'd', 0};
            impl_->wire_write_all(kCopyFail);
            while (true) {
                auto m = impl_->read_message_view();
                if (m.type == 'Z') {
                    if (!m.body.empty()) impl_->tx_status = static_cast<char>(m.body[0]);
                    break;
                }
            }
        } catch (...) {
            close();
        }
        throw;
    }

    static constexpr std::uint8_t kCopyDone[5] = {'c', 0, 0, 0, 4};
    impl_->wire_write_all(kCopyDone);

    std::int64_t affected = 0;
    while (true) {
        auto m = impl_->read_message_view();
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
    if (impl_->inflight_active) throw PgError("PostgreSQL connection has an active stepped query.");
    if (!impl_->pending_notifications.empty()) {
        auto n = std::move(impl_->pending_notifications.front());
        impl_->pending_notifications.pop_front();
        return n;
    }
    const bool has_buffered = impl_->rx.has_buffered() || (impl_->tls_rx_off < impl_->tls_rx_plain.size());
    if (!has_buffered && !impl_->sock.poll_readable(timeout_ms)) return std::nullopt;
    while (impl_->rx.has_buffered() || (impl_->tls_rx_off < impl_->tls_rx_plain.size()) || impl_->sock.poll_readable(0)) {
        auto m = impl_->read_message_view();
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
    std::string_view begin_sql;
    switch (level) {
        case IsolationLevel::ReadCommitted:
            begin_sql = read_only ? "BEGIN ISOLATION LEVEL READ COMMITTED READ ONLY" : "BEGIN ISOLATION LEVEL READ COMMITTED";
            break;
        case IsolationLevel::RepeatableRead:
            begin_sql = read_only ? "BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY" : "BEGIN ISOLATION LEVEL REPEATABLE READ";
            break;
        case IsolationLevel::Serializable:
            begin_sql = read_only ? "BEGIN ISOLATION LEVEL SERIALIZABLE READ ONLY" : "BEGIN ISOLATION LEVEL SERIALIZABLE";
            break;
    }
    conn_.execute_batch_sql(begin_sql);
}

PgTransaction::~PgTransaction() {
    if (active_) rollback();
}

void PgTransaction::commit() {
    if (!active_) return;
    active_ = false;
    conn_.execute_simple_query("COMMIT", "COMMIT");
}

bool PgTransaction::has_row_callbacks(std::span<const PgPipelineItem> items) noexcept {
    return std::ranges::any_of(items, [](const PgPipelineItem& item) { return bool(item.on_row); });
}

std::vector<std::int64_t> PgTransaction::commit_with_pipeline(std::span<const PgPipelineItem> items) {
    if (!active_) return {};
    if (has_row_callbacks(items)) {
        // PostgreSQL can execute a pipelined COMMIT before a client callback fails.
        auto affected = conn_.execute_pipeline(items);
        commit();
        return affected;
    }
    return commit_fused(items);
}

void PgTransaction::commit_with_pipeline_discard(std::span<const PgPipelineItem> items) {
    if (!active_) return;
    if (has_row_callbacks(items)) {
        conn_.execute_pipeline_discard(items);
        commit();
        return;
    }
    commit_fused_discard(items);
}

std::vector<std::int64_t> PgTransaction::commit_fused(std::span<const PgPipelineItem> items) {
    if (items.empty()) {
        commit();
        return {};
    }
    std::vector<std::int64_t> affected(items.size(), 0);
    conn_.execute_pipeline_impl(items, affected.data(), /*append_commit=*/true);
    // Only mark inactive after pipeline COMMIT succeeds so errors trigger RAII ROLLBACK!
    active_ = false;
    return affected;
}

void PgTransaction::commit_fused_discard(std::span<const PgPipelineItem> items) {
    if (items.empty()) {
        commit();
        return;
    }
    conn_.execute_pipeline_impl(items, nullptr, /*append_commit=*/true);
    active_ = false;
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
        const std::int64_t held_ns =
            (acquired_ns_ != 0) ? std::max<std::int64_t>(1, monotonic_ns() - acquired_ns_) : 0;
        pool_->release(std::move(conn_), cls_, held_ns);
    }
}

std::int64_t PgPool::sample_lease_start_ns(DbClass cls) const noexcept {
    const std::size_t ci = std::min<std::size_t>(static_cast<std::size_t>(cls), 3);
    thread_local std::uint32_t tls_sample_ctr = 0;
    if (!has_first_lease_sample_[ci].load(std::memory_order_relaxed) ||
        ((++tls_sample_ctr) & 15u) == 0u) [[unlikely]] {
        return monotonic_ns();
    }
    return 0;
}

void PgPool::AsyncCancelWaker::operator()() const noexcept {
    std::lock_guard lk(pool->mu_);
    pool->async_cv_.notify_one();
}

bool PgPool::try_reserve_class(std::size_t ci) noexcept {
    const std::size_t cap = class_caps_[ci];
    auto& active = class_active_[ci].value;
    std::size_t cur = active.load(std::memory_order_relaxed);
    while (cur < cap) {
        if (active.compare_exchange_weak(
                cur, cur + 1, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            return true;
        }
    }
    return false;
}

namespace {
thread_local std::uint32_t g_tls_pg_slot_hint = 0;
} // namespace

bool PgPool::has_fast_idle() const noexcept {
    return fast_idle_mask_.load(std::memory_order_seq_cst) != 0ULL;
}

std::unique_ptr<PgConnection> PgPool::try_pop_fast_idle() noexcept {
    // O(1) bitmask countr_zero with TLS affinity rotation eliminates 64-slot cacheline scans.
    std::uint64_t mask = fast_idle_mask_.load(std::memory_order_acquire);
    if (mask == 0ULL) return nullptr;
    const unsigned rot = static_cast<unsigned>(g_tls_pg_slot_hint & 63u);
    std::uint64_t rmask = std::rotr(mask, rot);
    while (rmask != 0ULL) {
        const unsigned bit = static_cast<unsigned>(std::countr_zero(rmask));
        rmask &= rmask - 1ULL;
        const std::size_t idx = (static_cast<std::size_t>(bit) + rot) & 63u;
        if (idx >= fast_cap_) continue;
        FastSlot& sl = fast_slots_[idx];
        if (sl.state.load(std::memory_order_relaxed) != kSlotIdle) continue;
        std::uint8_t exp = kSlotIdle;
        if (sl.state.compare_exchange_strong(exp, kSlotClaimed, std::memory_order_acquire, std::memory_order_relaxed)) {
            auto conn = std::move(sl.conn);
            // Clear bit WHILE holding kSlotClaimed so no ABA race with a subsequent pusher is possible!
            fast_idle_mask_.fetch_and(~(1ULL << idx), std::memory_order_release);
            sl.state.store(kSlotEmpty, std::memory_order_release);
            g_tls_pg_slot_hint = static_cast<std::uint32_t>(idx);
            return conn;
        }
    }
    return nullptr;
}

bool PgPool::try_push_fast_idle(std::unique_ptr<PgConnection>& conn) noexcept {
    const std::uint64_t valid_mask = (fast_cap_ >= 64) ? ~0ULL : ((1ULL << fast_cap_) - 1ULL);
    const std::uint64_t free_bits = (~fast_idle_mask_.load(std::memory_order_relaxed)) & valid_mask;
    if (free_bits == 0ULL) return false;
    const unsigned rot = static_cast<unsigned>(g_tls_pg_slot_hint & 63u);
    std::uint64_t rmask = std::rotr(free_bits, rot);
    while (rmask != 0ULL) {
        const unsigned bit = static_cast<unsigned>(std::countr_zero(rmask));
        rmask &= rmask - 1ULL;
        const std::size_t idx = (static_cast<std::size_t>(bit) + rot) & 63u;
        if (idx >= fast_cap_) continue;
        FastSlot& sl = fast_slots_[idx];
        if (sl.state.load(std::memory_order_relaxed) != kSlotEmpty) continue;
        std::uint8_t exp = kSlotEmpty;
        if (sl.state.compare_exchange_strong(exp, kSlotClaimed, std::memory_order_acquire, std::memory_order_relaxed)) {
            sl.conn = std::move(conn);
            // Set bit WHILE holding kSlotClaimed before exposing kSlotIdle (strict ABA-free ordering!).
            fast_idle_mask_.fetch_or(1ULL << idx, std::memory_order_release);
            sl.state.store(kSlotIdle, std::memory_order_seq_cst);
            g_tls_pg_slot_hint = static_cast<std::uint32_t>(idx);
            return true;
        }
    }
    return false;
}

PgPool::PgPool(PgConnectionConfig cfg, std::size_t max_connections)
    : cfg_(std::move(cfg)),
      max_size_(std::max<std::size_t>(1, max_connections)),
      fast_cap_(std::min<std::size_t>(max_size_, kFastSlotCap)) {
    class_caps_[static_cast<std::size_t>(DbClass::PublicRead)] = max_size_;
    class_caps_[static_cast<std::size_t>(DbClass::AuthSession)] = std::max<std::size_t>(1, (max_size_ * 3) / 4);
    class_caps_[static_cast<std::size_t>(DbClass::Mutation)] = std::max<std::size_t>(1, (max_size_ * 5) / 8);
    class_caps_[static_cast<std::size_t>(DbClass::Background)] = std::max<std::size_t>(1, max_size_ / 4);
}

PgPool::~PgPool() {
    {
        std::lock_guard lk(mu_);
        async_stopping_ = true;
    }
    async_cv_.notify_one();
    if (async_worker_.joinable()) async_worker_.join();
    spawn_cv_.notify_all();
    for (auto& w : spawn_workers_) {
        if (w.joinable()) w.join();
    }
    std::lock_guard lk(mu_);
    fast_idle_mask_.store(0ULL, std::memory_order_relaxed);
    for (std::size_t i = 0; i < fast_cap_; ++i) {
        fast_slots_[i].conn.reset();
        fast_slots_[i].state.store(kSlotEmpty, std::memory_order_relaxed);
    }
    idle_.clear();
}

void PgPool::prewarm(std::size_t count) {
    const std::size_t target = std::min(count, max_size_);
    std::size_t to_create = 0;
    {
        std::lock_guard lk(mu_);
        if (active_total_ >= target) return;
        to_create = target - active_total_;
        active_total_ += to_create;
    }
    std::vector<std::unique_ptr<PgConnection>> created;
    created.reserve(to_create);
    for (std::size_t i = 0; i < to_create; ++i) {
        try {
            created.push_back(std::make_unique<PgConnection>(cfg_));
        } catch (...) {
            break;
        }
    }
    const std::size_t failed = to_create - created.size();
    const bool any_created = !created.empty();
    std::vector<std::unique_ptr<PgConnection>> overflow;
    for (auto& c : created) {
        if (!try_push_fast_idle(c)) {
            overflow.push_back(std::move(c));
        }
    }
    {
        std::lock_guard lk(mu_);
        if (failed > 0 && active_total_ >= failed) active_total_ -= failed;
        for (auto& c : overflow) idle_.push_back(std::move(c));
        if (any_created) {
            for (std::size_t c = 0; c < 4; ++c) {
                if (class_sync_waiters_[c] > 0) class_cv_[c].notify_all();
            }
        }
        if (!async_queue_.empty() && any_created) async_cv_.notify_one();
    }
}

void PgPool::notify_sync_waiters_locked() noexcept {
    // Targeted per-DbClass priority wakeup: eliminates thundering-herd cv_.notify_all() under class saturation!
    for (std::size_t c = 0; c < 4; ++c) {
        if (class_sync_waiters_[c] > 0 &&
            class_active_[c].value.load(std::memory_order_relaxed) < class_caps_[c]) {
            class_cv_[c].notify_one();
            return;
        }
    }
}

PgPool::Lease PgPool::acquire(DbClass cls) {
    const auto default_timeout = std::chrono::milliseconds(
        std::max(cfg_.connect_timeout_ms + cfg_.command_timeout_ms, 30'000));
    return acquire(cls, default_timeout);
}

PgPool::Lease PgPool::acquire(DbClass cls, std::chrono::milliseconds timeout) {
    const std::size_t ci = std::min<std::size_t>(static_cast<std::size_t>(cls), 3);

    // Per-DbClass lock-free fast path: stays 100% mutex-free unless global capacity is contended
    // OR this specific class has queued waiters (bulkhead pressure in Background/Mutation never stalls PublicRead!).
    if (capacity_waiters_.load(std::memory_order_acquire) == 0 &&
        slot_waiters_[ci].value.load(std::memory_order_acquire) == 0 &&
        try_reserve_class(ci)) [[likely]] {
        if (auto fast_conn = try_pop_fast_idle()) [[likely]] {
            if (fast_conn->is_healthy()) [[likely]] {
                return Lease(*this, std::move(fast_conn), cls);
            }
            fast_conn.reset();
            {
                std::lock_guard lk(mu_);
                --active_total_;
                class_active_[ci].value.fetch_sub(1, std::memory_order_seq_cst);
                if (!async_queue_.empty()) async_cv_.notify_one();
                notify_sync_waiters_locked();
            }
        } else {
            class_active_[ci].value.fetch_sub(1, std::memory_order_seq_cst);
            if (total_waiters_.load(std::memory_order_seq_cst) > 0) [[unlikely]] {
                std::lock_guard lk(mu_);
                if (!async_queue_.empty()) async_cv_.notify_one();
                notify_sync_waiters_locked();
            }
        }
    }

    const auto deadline = (timeout.count() > 0)
        ? (std::chrono::steady_clock::now() + timeout)
        : std::chrono::steady_clock::time_point::max();
    std::vector<std::unique_ptr<PgConnection>> dead;
    std::unique_ptr<PgConnection> conn;
    {
        std::unique_lock lk(mu_);
        auto slot_available = [&] {
            return class_active_[ci].value.load(std::memory_order_seq_cst) < class_caps_[ci] &&
                   (has_fast_idle() || !idle_.empty() || active_total_ < max_size_);
        };
        auto pop_any_idle = [&]() -> std::unique_ptr<PgConnection> {
            if (auto c = try_pop_fast_idle()) return c;
            if (!idle_.empty()) {
                auto c = std::move(idle_.back());
                idle_.pop_back();
                return c;
            }
            return nullptr;
        };

        bool counted_wait = false;
        bool counted_cap_wait = false;
        std::int64_t queued_ns = 0;
        auto finish_wait_counters = [&]() noexcept {
            if (!counted_wait) return;
            slot_waiters_[ci].value.fetch_sub(1, std::memory_order_acq_rel);
            if (counted_cap_wait) capacity_waiters_.fetch_sub(1, std::memory_order_acq_rel);
            total_waiters_.fetch_sub(1, std::memory_order_seq_cst);
            --class_sync_waiters_[ci];
            counted_wait = false;
            counted_cap_wait = false;
        };
        for (;;) {
            if (!slot_available()) {
                if (!counted_wait) {
                    queued_ns = monotonic_ns();
                    ++class_sync_waiters_[ci];
                    // Only block other classes' lock-free fast path when blocked on global pool exhaustion,
                    // not when blocked solely on this class's own bulkhead cap.
                    if (class_active_[ci].value.load(std::memory_order_acquire) < class_caps_[ci]) {
                        capacity_waiters_.fetch_add(1, std::memory_order_acq_rel);
                        counted_cap_wait = true;
                    }
                    slot_waiters_[ci].value.fetch_add(1, std::memory_order_acq_rel);
                    total_waiters_.fetch_add(1, std::memory_order_seq_cst);
                    counted_wait = true;
                } else if (!counted_cap_wait && class_active_[ci].value.load(std::memory_order_acquire) < class_caps_[ci]) {
                    capacity_waiters_.fetch_add(1, std::memory_order_acq_rel);
                    counted_cap_wait = true;
                }
                bool ready = false;
                if (timeout.count() > 0) {
                    ready = class_cv_[ci].wait_until(lk, deadline, slot_available);
                } else {
                    class_cv_[ci].wait(lk, slot_available);
                    ready = true;
                }
                if (!ready) {
                    finish_wait_counters();
                    throw PgError("PostgreSQL connection pool acquire timed out.");
                }
            }

            if (!try_reserve_class(ci)) {
                continue;
            }

            while (auto c = pop_any_idle()) {
                if (c->is_healthy()) {
                    if (counted_wait) {
                        finish_wait_counters();
                        slot_wait_rings_[ci].record(monotonic_ns() - queued_ns);
                    }
                    conn = std::move(c);
                    lk.unlock();
                    dead.clear();
                    return Lease(*this, std::move(conn), cls);
                }
                --active_total_;
                dead.push_back(std::move(c));
            }

            if (active_total_ < max_size_) {
                ++active_total_;
                if (counted_wait) {
                    finish_wait_counters();
                    slot_wait_rings_[ci].record(monotonic_ns() - queued_ns);
                }
                break;
            }

            // A concurrent fast-path caller took (or is finishing publishing) the last idle slot; retry cleanly
            class_active_[ci].value.fetch_sub(1, std::memory_order_seq_cst);
            if (has_fast_idle()) std::this_thread::yield();
        }
    }
    dead.clear();

    try {
        auto fresh = std::make_unique<PgConnection>(cfg_);
        return Lease(*this, std::move(fresh), cls);
    } catch (...) {
        std::lock_guard lk(mu_);
        --active_total_;
        class_active_[ci].value.fetch_sub(1, std::memory_order_seq_cst);
        notify_sync_waiters_locked();
        if (!async_queue_.empty()) async_cv_.notify_one();
        throw;
    }
}

std::optional<PgPool::Lease> PgPool::try_acquire_available(DbClass cls) {
    const auto ci = std::min<std::size_t>(static_cast<std::size_t>(cls), 3);

    // Per-DbClass lock-free fast path when no global or same-class waiters exist and an idle slot is ready
    if (capacity_waiters_.load(std::memory_order_acquire) == 0 &&
        slot_waiters_[ci].value.load(std::memory_order_acquire) == 0 &&
        try_reserve_class(ci)) [[likely]] {
        if (auto fast_conn = try_pop_fast_idle()) [[likely]] {
            if (fast_conn->is_healthy()) [[likely]] {
                return std::optional<Lease>(std::in_place, *this, std::move(fast_conn), cls);
            }
            fast_conn.reset();
            {
                std::lock_guard lk(mu_);
                --active_total_;
                class_active_[ci].value.fetch_sub(1, std::memory_order_seq_cst);
                if (!async_queue_.empty()) async_cv_.notify_one();
                notify_sync_waiters_locked();
            }
        } else {
            class_active_[ci].value.fetch_sub(1, std::memory_order_seq_cst);
            if (total_waiters_.load(std::memory_order_seq_cst) > 0) [[unlikely]] {
                std::lock_guard lk(mu_);
                if (!async_queue_.empty()) async_cv_.notify_one();
                notify_sync_waiters_locked();
            }
        }
    }

    std::vector<std::unique_ptr<PgConnection>> dead;
    {
        std::unique_lock lk(mu_);
        if (class_active_[ci].value.load(std::memory_order_relaxed) >= class_caps_[ci]) return std::nullopt;
        // Leave an available idle connection to an already eligible waiter.
        const bool has_idle = has_fast_idle() || !idle_.empty();
        if (has_idle && std::ranges::any_of(async_queue_, [this](const auto& job) {
            const auto index = std::min<std::size_t>(static_cast<std::size_t>(job->cls), 3);
            return class_active_[index].value.load(std::memory_order_relaxed) < class_caps_[index];
        })) return std::nullopt;
        if (!try_reserve_class(ci)) return std::nullopt;

        auto pop_any_idle = [&]() -> std::unique_ptr<PgConnection> {
            if (auto c = try_pop_fast_idle()) return c;
            if (!idle_.empty()) {
                auto c = std::move(idle_.back());
                idle_.pop_back();
                return c;
            }
            return nullptr;
        };
        while (auto conn = pop_any_idle()) {
            if (conn->is_healthy()) {
                lk.unlock();
                dead.clear();
                return std::optional<Lease>(std::in_place, *this, std::move(conn), cls);
            }
            --active_total_;
            dead.push_back(std::move(conn));
        }
        if (active_total_ >= max_size_) {
            class_active_[ci].value.fetch_sub(1, std::memory_order_seq_cst);
            notify_sync_waiters_locked();
            if (!async_queue_.empty()) async_cv_.notify_one();
            return std::nullopt;
        }
        ++active_total_;
    }
    dead.clear();
    try {
        return std::optional<Lease>(std::in_place, *this, std::make_unique<PgConnection>(cfg_), cls);
    } catch (...) {
        std::lock_guard lk(mu_);
        --active_total_;
        class_active_[ci].value.fetch_sub(1, std::memory_order_seq_cst);
        notify_sync_waiters_locked();
        if (!async_queue_.empty()) async_cv_.notify_one();
        throw;
    }
}

bool PgPool::acquire_idle_async(DbClass cls, std::chrono::steady_clock::time_point deadline,
                               std::stop_token cancel, AsyncReply reply) {
    auto job = std::make_unique<AsyncWait>(cls, deadline, cancel, std::move(reply), monotonic_ns());
    // Register outside mu_: stop_callback may invoke synchronously.
    job->wake_on_cancel.emplace(cancel, AsyncCancelWaker{this});
    {
        std::lock_guard lk(mu_);
        if (async_stopping_ || async_queue_.size() >= AsyncWaitCap) return false;
        if (!async_worker_.joinable()) async_worker_ = std::jthread([this] { dispatch_async_waiters(); });
        const auto ci = std::min<std::size_t>(static_cast<std::size_t>(cls), 3);
        if (class_active_[ci].value.load(std::memory_order_acquire) < class_caps_[ci]) {
            job->counted_capacity = true;
            capacity_waiters_.fetch_add(1, std::memory_order_acq_rel);
        }
        slot_waiters_[ci].value.fetch_add(1, std::memory_order_acq_rel);
        total_waiters_.fetch_add(1, std::memory_order_seq_cst);
        async_queue_.push_back(std::move(job));
    }
    async_cv_.notify_one();
    return true;
}

void PgPool::run_async_spawner() {
    for (;;) {
        std::unique_ptr<AsyncWait> job;
        {
            std::unique_lock lk(mu_);
            spawn_cv_.wait(lk, [this]() { return !spawn_queue_.empty() || async_stopping_; });
            if (spawn_queue_.empty()) {
                if (async_stopping_) return;
                continue;
            }
            job = std::move(spawn_queue_.front());
            spawn_queue_.pop_front();
        }
        const auto spawn_ci = std::min<std::size_t>(static_cast<std::size_t>(job->cls), 3);
        std::optional<Lease> lease;
        AsyncStatus status = AsyncStatus::Cancelled;
        if (async_stopping_ || job->cancel.stop_requested()) {
            std::lock_guard lk(mu_);
            --active_total_;
            class_active_[spawn_ci].value.fetch_sub(1, std::memory_order_seq_cst);
            notify_sync_waiters_locked();
            if (!async_queue_.empty()) async_cv_.notify_one();
            status = AsyncStatus::Cancelled;
        } else {
            try {
                auto fresh = std::make_unique<PgConnection>(cfg_);
                slot_wait_rings_[spawn_ci].record(monotonic_ns() - job->queued_ns);
                lease.emplace(*this, std::move(fresh), job->cls);
                status = AsyncStatus::Granted;
            } catch (...) {
                std::lock_guard lk(mu_);
                --active_total_;
                class_active_[spawn_ci].value.fetch_sub(1, std::memory_order_seq_cst);
                notify_sync_waiters_locked();
                if (!async_queue_.empty()) async_cv_.notify_one();
                status = AsyncStatus::TimedOut;
            }
        }
        job->wake_on_cancel.reset();
        if (lease && job->cancel.stop_requested()) {
            lease.reset();
            status = AsyncStatus::Cancelled;
        }
        try { job->reply(status, std::move(lease)); } catch (...) {}
    }
}

void PgPool::dispatch_async_waiters() {
    using Clock = std::chrono::steady_clock;
    for (;;) {
        std::unique_ptr<AsyncWait> job;
        std::optional<Lease> lease;
        std::vector<std::unique_ptr<PgConnection>> dead;
        AsyncStatus status = AsyncStatus::Cancelled;
        bool need_spawn = false;
        {
            std::unique_lock lk(mu_);
            auto pop_any_idle = [&]() -> std::unique_ptr<PgConnection> {
                if (auto c = try_pop_fast_idle()) return c;
                if (!idle_.empty()) {
                    auto c = std::move(idle_.back());
                    idle_.pop_back();
                    return c;
                }
                return nullptr;
            };
            while (!job) {
                if (async_queue_.empty() && async_stopping_) return;
                bool spawned_any = false;
                auto next_deadline = Clock::time_point::max();
                const auto now = Clock::now();
                // FIFO across eligible classes. A class at its cap cannot
                // block another class from using an available connection.
                for (auto it = async_queue_.begin(); it != async_queue_.end(); ++it) {
                    auto& item = **it;
                    const auto ci = std::min<std::size_t>(static_cast<std::size_t>(item.cls), 3);
                    if (async_stopping_ || item.cancel.stop_requested()) {
                        status = AsyncStatus::Cancelled;
                    } else if (item.deadline <= now) {
                        status = AsyncStatus::TimedOut;
                    } else {
                        next_deadline = std::min(next_deadline, item.deadline);
                        if (class_active_[ci].value.load(std::memory_order_seq_cst) >= class_caps_[ci]) continue;
                        std::unique_ptr<PgConnection> healthy_conn;
                        while (auto c = pop_any_idle()) {
                            if (c->is_healthy()) {
                                healthy_conn = std::move(c);
                                break;
                            }
                            dead.push_back(std::move(c));
                            --active_total_;
                            notify_sync_waiters_locked();
                        }
                        if (healthy_conn) {
                            if (!try_reserve_class(ci)) {
                                if (!try_push_fast_idle(healthy_conn)) idle_.push_back(std::move(healthy_conn));
                                continue;
                            }
                            lease.emplace(*this, std::move(healthy_conn), item.cls);
                            status = AsyncStatus::Granted;
                        } else if (active_total_ < max_size_) {
                            if (!try_reserve_class(ci)) continue;
                            // Offload blocking TCP+TLS+SCRAM connection spawn to dedicated spawner workers
                            // so async_worker_ never stalls other waiters ready for idle connections!
                            ++active_total_;
                            need_spawn = true;
                            status = AsyncStatus::Granted;
                        } else {
                            continue;
                        }
                    }
                    job = std::move(*it);
                    async_queue_.erase(it);
                    if (job->counted_capacity) capacity_waiters_.fetch_sub(1, std::memory_order_acq_rel);
                    slot_waiters_[ci].value.fetch_sub(1, std::memory_order_acq_rel);
                    total_waiters_.fetch_sub(1, std::memory_order_seq_cst);
                    if (lease) slot_wait_rings_[ci].record(monotonic_ns() - job->queued_ns);
                    if (need_spawn) {
                        for (auto& w : spawn_workers_) {
                            if (!w.joinable()) {
                                w = std::jthread([this] { run_async_spawner(); });
                                break;
                            }
                        }
                        spawn_queue_.push_back(std::move(job));
                        spawn_cv_.notify_one();
                        need_spawn = false;
                        // Restart scan from begin() (job is now null, iterator invalidated by erase).
                        spawned_any = true;
                        break;
                    }
                    break;
                }
                if (!job) {
                    if (spawned_any) continue;
                    if (!dead.empty()) {
                        lk.unlock();
                        dead.clear();
                        lk.lock();
                        continue;
                    }
                    if (next_deadline == Clock::time_point::max()) async_cv_.wait(lk);
                    else async_cv_.wait_until(lk, next_deadline);
                }
            }
        }
        dead.clear();

        // Destroying a stop callback can wait for another thread. Never do
        // that under the pool lock, and never invoke a user callback there.
        job->wake_on_cancel.reset();
        if (lease && job->cancel.stop_requested()) {
            lease.reset();
            status = AsyncStatus::Cancelled;
        }
        try { job->reply(status, std::move(lease)); } catch (...) {}
    }
}

std::unique_ptr<PgConnection> PgPool::open_dedicated() const {
    return std::make_unique<PgConnection>(cfg_);
}

void PgPool::LatencyRing::record(std::int64_t elapsed_ns) noexcept {
    if (elapsed_ns <= 0) return;
    const auto us = static_cast<std::uint32_t>(std::clamp<std::int64_t>(elapsed_ns / 1000, 1, 0xFFFFFFFFLL));
    const auto slot = write_idx.fetch_add(1, std::memory_order_relaxed) & 63u;
    samples_us[slot].store(us, std::memory_order_relaxed);
}

std::uint64_t PgPool::LatencyRing::p99_us() const noexcept {
    std::array<std::uint32_t, 64> copy{};
    std::size_t cnt = 0;
    for (std::size_t i = 0; i < 64; ++i) {
        std::uint32_t v = samples_us[i].load(std::memory_order_relaxed);
        if (v > 0) copy[cnt++] = v;
    }
    if (cnt == 0) return 0;
    std::sort(copy.begin(), copy.begin() + static_cast<std::ptrdiff_t>(cnt));
    std::size_t idx = (cnt * 99) / 100;
    if (idx >= cnt) idx = cnt - 1;
    return copy[idx];
}

std::uint64_t PgPool::p99_lease_us(DbClass cls) const noexcept {
    return latency_rings_[std::min<std::size_t>(static_cast<std::size_t>(cls), 3)].p99_us();
}

std::uint64_t PgPool::p99_slot_wait_us(DbClass cls) const noexcept {
    return slot_wait_rings_[std::min<std::size_t>(static_cast<std::size_t>(cls), 3)].p99_us();
}

std::size_t PgPool::waiting_for_slot(DbClass cls) const noexcept {
    return slot_waiters_[std::min<std::size_t>(static_cast<std::size_t>(cls), 3)].value.load(std::memory_order_relaxed);
}

void PgPool::release(std::unique_ptr<PgConnection> conn, DbClass cls, std::int64_t held_ns) noexcept {
    const std::size_t ci = std::min<std::size_t>(static_cast<std::size_t>(cls), 3);
    if (held_ns > 0) [[unlikely]] {
        latency_rings_[ci].record(held_ns);
        if (!has_first_lease_sample_[ci].load(std::memory_order_relaxed)) {
            has_first_lease_sample_[ci].store(true, std::memory_order_relaxed);
        }
    }
    const bool healthy = conn && conn->is_healthy();
    if (healthy) {
        conn->shrink_idle_buffers();
        if (try_push_fast_idle(conn)) [[likely]] {
            class_active_[ci].value.fetch_sub(1, std::memory_order_seq_cst);
            if (total_waiters_.load(std::memory_order_seq_cst) == 0) [[likely]] {
                return;
            }
            std::lock_guard lk(mu_);
            if (!async_queue_.empty()) async_cv_.notify_one();
            notify_sync_waiters_locked();
            return;
        }
    }
    std::unique_ptr<PgConnection> to_destroy;
    {
        std::lock_guard lk(mu_);
        class_active_[ci].value.fetch_sub(1, std::memory_order_seq_cst);
        if (healthy) {
            idle_.push_back(std::move(conn));
        } else {
            --active_total_;
            to_destroy = std::move(conn);
        }
        if (!async_queue_.empty()) async_cv_.notify_one();
        notify_sync_waiters_locked();
    }
    to_destroy.reset();
}

} // namespace fsus::pg
