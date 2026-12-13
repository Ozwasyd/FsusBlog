module fsus.cli;

import std;
import fsus.types;
import fsus.sys;
import fsus.crypto;
import fsus.json;
import fsus.pg;

namespace fsus::cli {

namespace {

[[nodiscard]] std::string to_lower_ascii(std::string_view s) {
    std::string out(s);
    for (char& c : out) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return out;
}

[[nodiscard]] pg::PgConnection connect_target_from_env() {
    auto db_env = sys::getenv_opt("FSUSBLOG_DB");
    if (!db_env || db_env->empty()) {
        throw std::runtime_error("Environment variable FSUSBLOG_DB is required.");
    }
    auto cfg = pg::PgConnectionConfig::parse(*db_env);
    cfg.application_name = "fsusblog-cli-migrate";
    return pg::PgConnection(cfg);
}

struct LegacyCategory { std::int64_t old_id = 0; std::string name; std::string description; };
struct LegacyTag { std::int64_t old_id = 0; std::string name; std::string description; };
struct LegacyArticle {
    std::int64_t old_id = 0;
    std::string title;
    std::string body;
    std::string summary;
    std::int64_t old_category_id = 0;
    bool published = true;
    std::optional<std::int64_t> created_at_ms;
    std::optional<std::int64_t> updated_at_ms;
    std::optional<std::int64_t> published_at_ms;
};
struct LegacyComment {
    std::int64_t old_article_id = 0;
    std::string display_name;
    std::string body;
    bool approved = true;
    std::optional<std::int64_t> created_at_ms;
};

struct LegacyDataset {
    std::vector<LegacyCategory> categories;
    std::vector<LegacyTag> tags;
    std::vector<LegacyArticle> articles;
    std::vector<LegacyComment> comments;
};

[[nodiscard]] std::int32_t parse_tz_offset_arg(std::string_view raw) {
    while (!raw.empty() && raw.front() == ' ') raw.remove_prefix(1);
    while (!raw.empty() && raw.back() == ' ') raw.remove_suffix(1);
    if (raw == "Z" || raw == "z" || raw == "UTC" || raw == "utc" || raw == "+00:00" || raw == "-00:00" || raw == "+0000" || raw == "0") {
        return 0;
    }
    if (raw.size() < 3 || (raw[0] != '+' && raw[0] != '-')) {
        throw std::runtime_error("Invalid --source-tz-offset; expected UTC, Z, or ±HH:MM (e.g. +08:00).");
    }
    const int sign = (raw[0] == '-') ? -1 : 1;
    std::string_view rest = raw.substr(1);
    int hh = -1, mm = 0;
    if (rest.size() == 2) {
        auto [p, ec] = std::from_chars(rest.data(), rest.data() + 2, hh);
        if (ec != std::errc{} || p != rest.data() + 2) hh = -1;
    } else if (rest.size() == 4) {
        auto [p1, ec1] = std::from_chars(rest.data(), rest.data() + 2, hh);
        auto [p2, ec2] = std::from_chars(rest.data() + 2, rest.data() + 4, mm);
        if (ec1 != std::errc{} || p1 != rest.data() + 2 || ec2 != std::errc{} || p2 != rest.data() + 4) hh = -1;
    } else if (rest.size() == 5 && rest[2] == ':') {
        auto [p1, ec1] = std::from_chars(rest.data(), rest.data() + 2, hh);
        auto [p2, ec2] = std::from_chars(rest.data() + 3, rest.data() + 5, mm);
        if (ec1 != std::errc{} || p1 != rest.data() + 2 || ec2 != std::errc{} || p2 != rest.data() + 5) hh = -1;
    }
    const std::int32_t total = sign * (hh * 3600 + mm * 60);
    if (hh < 0 || hh > 14 || mm < 0 || mm > 59 || std::abs(total) > 14 * 3600) {
        throw std::runtime_error("Invalid --source-tz-offset; offset must be within -14:00..+14:00.");
    }
    return total;
}

[[nodiscard]] std::optional<std::int64_t> parse_legacy_numeric_utc_ms(std::int64_t val) noexcept {
    constexpr std::int64_t kDotNetEpochTicks = 621'355'968'000'000'000LL;
    constexpr std::int64_t kDotNetMaxTicks = 3'155'378'975'999'999'999LL;
    constexpr std::int64_t kMaxCalendarUnixMs = 253'402'300'799'999LL;
    if (val >= kDotNetEpochTicks && val <= kDotNetMaxTicks) {
        return (val - kDotNetEpochTicks) / 10'000LL;
    }
    if (val >= 100'000'000'000LL && val <= kMaxCalendarUnixMs) {
        return val;
    }
    if (val >= 100'000'000LL && val < 100'000'000'000LL) {
        return val * 1000LL;
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<std::int64_t> parse_legacy_timestamp_utc_ms(
    std::string_view raw, std::int32_t default_tz_offset_sec) noexcept {
    while (!raw.empty() && (raw.front() == ' ' || raw.front() == '\t')) raw.remove_prefix(1);
    while (!raw.empty() && (raw.back() == ' ' || raw.back() == '\t' || raw.back() == '\r' || raw.back() == '\n')) raw.remove_suffix(1);
    if (raw.empty()) return std::nullopt;

    // Pure integer string: Unix seconds, Unix ms, or legacy .NET ticks
    {
        std::int64_t num = 0;
        auto [ptr, ec] = std::from_chars(raw.data(), raw.data() + raw.size(), num);
        if (ec == std::errc{} && ptr == raw.data() + raw.size()) {
            return parse_legacy_numeric_utc_ms(num);
        }
    }

    auto parse_u = [](std::string_view part) -> int {
        if (part.empty()) return -1;
        for (char c : part) if (c < '0' || c > '9') return -1;
        int v = 0;
        auto [p, ec] = std::from_chars(part.data(), part.data() + part.size(), v);
        return (ec == std::errc{} && p == part.data() + part.size()) ? v : -1;
    };

    if (raw.size() < 10 || raw[4] != '-' || raw[7] != '-') return std::nullopt;
    const int year = parse_u(raw.substr(0, 4));
    const int month = parse_u(raw.substr(5, 2));
    const int day = parse_u(raw.substr(8, 2));
    if (year < 1970 || year > 9999 || month < 1 || month > 12 || day < 1 || day > 31) return std::nullopt;
    const std::chrono::year_month_day ymd{
        std::chrono::year{year}, std::chrono::month{static_cast<unsigned>(month)}, std::chrono::day{static_cast<unsigned>(day)}};
    if (!ymd.ok()) return std::nullopt;

    int hour = 0, minute = 0, second = 0, millis = 0;
    std::int32_t tz_offset_sec = default_tz_offset_sec;

    if (raw.size() > 10) {
        if (raw[10] != 'T' && raw[10] != 't' && raw[10] != ' ') return std::nullopt;
        if (raw.size() < 16 || raw[13] != ':') return std::nullopt;
        hour = parse_u(raw.substr(11, 2));
        minute = parse_u(raw.substr(14, 2));
        std::size_t pos = 16;
        if (pos < raw.size() && raw[pos] == ':') {
            if (pos + 3 > raw.size()) return std::nullopt;
            second = parse_u(raw.substr(pos + 1, 2));
            pos += 3;
        }
        if (hour < 0 || hour > 23 || minute < 0 || minute > 59 || second < 0 || second > 59) return std::nullopt;

        if (pos < raw.size() && raw[pos] == '.') {
            ++pos;
            int digits = 0;
            int frac = 0;
            while (pos < raw.size() && raw[pos] >= '0' && raw[pos] <= '9') {
                if (digits < 3) {
                    frac = frac * 10 + (raw[pos] - '0');
                    ++digits;
                }
                ++pos;
            }
            if (digits == 0) return std::nullopt;
            while (digits < 3) { frac *= 10; ++digits; }
            millis = frac;
        }

        if (pos < raw.size()) {
            const char c = raw[pos];
            if (c == 'Z' || c == 'z') {
                tz_offset_sec = 0;
                ++pos;
            } else if (c == '+' || c == '-') {
                const int sign = (c == '-') ? -1 : 1;
                ++pos;
                if (pos + 2 > raw.size()) return std::nullopt;
                const int tz_h = parse_u(raw.substr(pos, 2));
                pos += 2;
                int tz_m = 0, tz_s = 0;
                if (pos < raw.size() && raw[pos] == ':') ++pos;
                if (pos + 2 <= raw.size() && raw[pos] >= '0' && raw[pos] <= '9') {
                    tz_m = parse_u(raw.substr(pos, 2));
                    pos += 2;
                }
                if (pos < raw.size() && raw[pos] == ':') ++pos;
                if (pos + 2 <= raw.size() && raw[pos] >= '0' && raw[pos] <= '9') {
                    tz_s = parse_u(raw.substr(pos, 2));
                    pos += 2;
                }
                if (tz_h < 0 || tz_h > 14 || tz_m < 0 || tz_m > 59 || tz_s < 0 || tz_s > 59) return std::nullopt;
                tz_offset_sec = sign * (tz_h * 3600 + tz_m * 60 + tz_s);
            } else {
                return std::nullopt;
            }
            if (pos != raw.size()) return std::nullopt;
        }
    }

    const auto days = std::chrono::sys_days{ymd}.time_since_epoch().count();
    const std::int64_t total_sec = static_cast<std::int64_t>(days) * 86400LL +
                                   hour * 3600LL + minute * 60LL + second - tz_offset_sec;
    return total_sec * 1000LL + millis;
}

// =============================================================================
// 1. Pure-Std SQLite3 Binary B-Tree File Reader (Zero libsqlite3!)
//    Implements SQLite File Format §1.3 (Header), §1.6 (B-Tree Pages 0x05/0x0D),
//    §2.1 (Record Format Serial Types & Varints), and overflow page chaining.
// =============================================================================
struct SqliteVal {
    enum class Kind : std::uint8_t { Null, Int, Real, Text, Blob };
    Kind kind = Kind::Null;
    std::int64_t i = 0;
    double d = 0.0;
    std::string s;

    [[nodiscard]] std::string as_str() const {
        if (kind == Kind::Text || kind == Kind::Blob) return s;
        if (kind == Kind::Int) return std::to_string(i);
        return "";
    }
    [[nodiscard]] std::int64_t as_i64(std::int64_t fb = 0) const {
        if (kind == Kind::Int) return i;
        if (kind == Kind::Text) {
            std::int64_t v = fb;
            std::from_chars(s.data(), s.data() + s.size(), v);
            return v;
        }
        return fb;
    }
    [[nodiscard]] bool as_bool(bool fb = false) const {
        if (kind == Kind::Int) return i != 0;
        if (kind == Kind::Text) return s == "1" || to_lower_ascii(s) == "true";
        return fb;
    }
};

class PureSqliteReader {
public:
    explicit PureSqliteReader(std::vector<std::uint8_t> file_bytes) : data_(std::move(file_bytes)) {
        if (data_.size() < 100 || std::memcmp(data_.data(), "SQLite format 3\0", 16) != 0) {
            throw std::runtime_error("Not a valid SQLite 3 database file.");
        }
        std::uint32_t raw_ps = (static_cast<std::uint32_t>(data_[16]) << 8) | data_[17];
        page_size_ = (raw_ps == 1) ? 65536u : raw_ps;
        if (page_size_ < 512 || (page_size_ & (page_size_ - 1)) != 0 || page_size_ > 65536) {
            throw std::runtime_error("Invalid SQLite page size.");
        }
        reserved_ = data_[20];
        usable_size_ = page_size_ - reserved_;
    }

    struct TableMeta {
        std::string name;
        std::uint32_t root_page = 0;
        std::vector<std::string> columns;
    };

    [[nodiscard]] std::vector<TableMeta> read_schema() const {
        std::vector<TableMeta> out;
        auto rows = scan_table_btree(1);
        for (const auto& [rowid, vals] : rows) {
            (void)rowid;
            if (vals.size() < 5) continue;
            if (to_lower_ascii(vals[0].as_str()) != "table") continue;
            TableMeta tm;
            tm.name = vals[1].as_str();
            tm.root_page = static_cast<std::uint32_t>(vals[3].as_i64(0));
            tm.columns = parse_create_table_columns(vals[4].as_str());
            if (tm.root_page > 0) out.push_back(std::move(tm));
        }
        return out;
    }

    [[nodiscard]] std::vector<std::pair<std::int64_t, std::vector<SqliteVal>>> scan_table_btree(std::uint32_t page_no) const {
        std::vector<std::pair<std::int64_t, std::vector<SqliteVal>>> out;
        scan_page(page_no, out, 0);
        return out;
    }

private:
    static std::uint16_t be16(const std::uint8_t* p) noexcept {
        return static_cast<std::uint16_t>((static_cast<std::uint16_t>(p[0]) << 8) | p[1]);
    }
    static std::uint32_t be32(const std::uint8_t* p) noexcept {
        return (static_cast<std::uint32_t>(p[0]) << 24) | (static_cast<std::uint32_t>(p[1]) << 16) |
               (static_cast<std::uint32_t>(p[2]) << 8) | p[3];
    }
    static std::size_t read_varint(const std::uint8_t* p, std::size_t avail, std::uint64_t& out) noexcept {
        out = 0;
        for (std::size_t i = 0; i < 9 && i < avail; ++i) {
            std::uint8_t b = p[i];
            if (i == 8) {
                out = (out << 8) | b;
                return 9;
            }
            out = (out << 7) | (b & 0x7Fu);
            if ((b & 0x80u) == 0) return i + 1;
        }
        return 0;
    }
    static std::int64_t read_signed_be(const std::uint8_t* p, std::size_t n) noexcept {
        std::uint64_t u = (p[0] & 0x80u) ? ~0ULL : 0ULL;
        for (std::size_t i = 0; i < n; ++i) u = (u << 8) | p[i];
        return static_cast<std::int64_t>(u);
    }

    [[nodiscard]] const std::uint8_t* page_ptr(std::uint32_t page_no) const {
        if (page_no == 0) return nullptr;
        std::size_t off = static_cast<std::size_t>(page_no - 1) * page_size_;
        if (off + page_size_ > data_.size()) return nullptr;
        return data_.data() + off;
    }

    // Zero-copy span view for non-overflow SQLite leaf cells (avoids heap vector alloc per row!).
    [[nodiscard]] std::span<const std::uint8_t> resolve_payload_span(
        const std::uint8_t* cell_payload,
        std::size_t max_cell_avail,
        std::uint64_t total_len,
        std::vector<std::uint8_t>& overflow_scratch) const {
        const std::uint32_t U = usable_size_;
        const std::uint32_t X = U - 35;
        if (total_len <= X) {
            if (total_len > max_cell_avail) return {};
            return {cell_payload, static_cast<std::size_t>(total_len)};
        }
        const std::uint32_t M = ((U - 12) * 32 / 255) - 23;
        std::uint32_t K = M + static_cast<std::uint32_t>((total_len - M) % (U - 4));
        std::uint32_t local_len = (K <= X) ? K : M;
        if (local_len > max_cell_avail) return {};
        overflow_scratch.clear();
        overflow_scratch.reserve(static_cast<std::size_t>(std::min<std::uint64_t>(total_len, 16 * 1024 * 1024)));
        overflow_scratch.insert(overflow_scratch.end(), cell_payload, cell_payload + local_len);
        if (total_len > local_len && local_len + 4 <= max_cell_avail) {
            std::uint32_t ovf_page = be32(cell_payload + local_len);
            int hops = 0;
            while (ovf_page != 0 && overflow_scratch.size() < total_len && ++hops < 4096) {
                const auto* op = page_ptr(ovf_page);
                if (!op) break;
                ovf_page = be32(op);
                std::size_t take = std::min<std::size_t>(U - 4, static_cast<std::size_t>(total_len) - overflow_scratch.size());
                overflow_scratch.insert(overflow_scratch.end(), op + 4, op + 4 + take);
            }
        }
        return overflow_scratch;
    }

    [[nodiscard]] static std::vector<SqliteVal> decode_record(std::span<const std::uint8_t> rec) {
        std::vector<SqliteVal> cols;
        if (rec.empty()) return cols;
        std::uint64_t hdr_len = 0;
        std::size_t pos = read_varint(rec.data(), rec.size(), hdr_len);
        if (pos == 0 || hdr_len > rec.size()) return cols;
        std::vector<std::uint64_t> stypes;
        while (pos < hdr_len) {
            std::uint64_t st = 0;
            std::size_t n = read_varint(rec.data() + pos, static_cast<std::size_t>(hdr_len) - pos, st);
            if (n == 0) break;
            stypes.push_back(st);
            pos += n;
        }
        std::size_t dpos = static_cast<std::size_t>(hdr_len);
        for (std::uint64_t st : stypes) {
            SqliteVal v;
            if (st == 0) { v.kind = SqliteVal::Kind::Null; }
            else if (st == 1 && dpos + 1 <= rec.size()) { v.kind = SqliteVal::Kind::Int; v.i = read_signed_be(rec.data() + dpos, 1); dpos += 1; }
            else if (st == 2 && dpos + 2 <= rec.size()) { v.kind = SqliteVal::Kind::Int; v.i = read_signed_be(rec.data() + dpos, 2); dpos += 2; }
            else if (st == 3 && dpos + 3 <= rec.size()) { v.kind = SqliteVal::Kind::Int; v.i = read_signed_be(rec.data() + dpos, 3); dpos += 3; }
            else if (st == 4 && dpos + 4 <= rec.size()) { v.kind = SqliteVal::Kind::Int; v.i = read_signed_be(rec.data() + dpos, 4); dpos += 4; }
            else if (st == 5 && dpos + 6 <= rec.size()) { v.kind = SqliteVal::Kind::Int; v.i = read_signed_be(rec.data() + dpos, 6); dpos += 6; }
            else if (st == 6 && dpos + 8 <= rec.size()) { v.kind = SqliteVal::Kind::Int; v.i = read_signed_be(rec.data() + dpos, 8); dpos += 8; }
            else if (st == 7 && dpos + 8 <= rec.size()) {
                v.kind = SqliteVal::Kind::Real;
                std::uint64_t bits = static_cast<std::uint64_t>(read_signed_be(rec.data() + dpos, 8));
                std::memcpy(&v.d, &bits, 8);
                dpos += 8;
            } else if (st == 8) { v.kind = SqliteVal::Kind::Int; v.i = 0; }
            else if (st == 9) { v.kind = SqliteVal::Kind::Int; v.i = 1; }
            else if (st >= 12) {
                std::size_t len = static_cast<std::size_t>((st - 12) / 2);
                if (dpos + len <= rec.size()) {
                    v.kind = ((st & 1u) == 0) ? SqliteVal::Kind::Blob : SqliteVal::Kind::Text;
                    v.s.assign(reinterpret_cast<const char*>(rec.data() + dpos), len);
                    dpos += len;
                }
            }
            cols.push_back(std::move(v));
        }
        return cols;
    }

    void scan_page(std::uint32_t page_no, std::vector<std::pair<std::int64_t, std::vector<SqliteVal>>>& out, int depth) const {
        if (depth > 32) return;
        const auto* pg = page_ptr(page_no);
        if (!pg) return;
        const std::size_t hdr_off = (page_no == 1) ? 100 : 0;
        const std::uint8_t ptype = pg[hdr_off];
        const std::uint16_t cell_cnt = be16(pg + hdr_off + 3);
        const std::size_t ptr_array_off = hdr_off + ((ptype == 0x05) ? 12 : 8);

        if (ptype == 0x05) { // Table B-Tree Interior Page
            for (std::uint16_t i = 0; i < cell_cnt; ++i) {
                std::uint16_t coff = be16(pg + ptr_array_off + i * 2);
                if (coff + 4 <= page_size_) {
                    std::uint32_t left_child = be32(pg + coff);
                    scan_page(left_child, out, depth + 1);
                }
            }
            std::uint32_t right_child = be32(pg + hdr_off + 8);
            scan_page(right_child, out, depth + 1);
        } else if (ptype == 0x0D) { // Table B-Tree Leaf Page
            std::vector<std::uint8_t> ovf_scratch;
            for (std::uint16_t i = 0; i < cell_cnt; ++i) {
                std::uint16_t coff = be16(pg + ptr_array_off + i * 2);
                if (coff >= page_size_) continue;
                std::uint64_t pay_len = 0, rowid = 0;
                std::size_t n1 = read_varint(pg + coff, page_size_ - coff, pay_len);
                std::size_t n2 = read_varint(pg + coff + n1, page_size_ - coff - n1, rowid);
                if (n1 == 0 || n2 == 0) continue;
                std::size_t pstart = coff + n1 + n2;
                auto payload = resolve_payload_span(pg + pstart, page_size_ - pstart, pay_len, ovf_scratch);
                out.emplace_back(static_cast<std::int64_t>(rowid), decode_record(payload));
            }
        }
    }

    [[nodiscard]] static std::vector<std::string> parse_create_table_columns(std::string_view sql) {
        std::vector<std::string> cols;
        auto lp = sql.find('(');
        auto rp = sql.rfind(')');
        if (lp == std::string_view::npos || rp == std::string_view::npos || rp <= lp) return cols;
        std::string_view inner = sql.substr(lp + 1, rp - lp - 1);
        int paren = 0;
        std::size_t start = 0;
        auto emit = [&](std::string_view seg) {
            while (!seg.empty() && (seg.front() == ' ' || seg.front() == '\t' || seg.front() == '\r' || seg.front() == '\n')) seg.remove_prefix(1);
            if (seg.empty()) return;
            std::string low = to_lower_ascii(seg);
            if (low.starts_with("primary ") || low.starts_with("foreign ") || low.starts_with("unique") ||
                low.starts_with("check") || low.starts_with("constraint ")) return;
            std::string col;
            if (seg[0] == '"' || seg[0] == '`' || seg[0] == '[') {
                char endc = (seg[0] == '[') ? ']' : seg[0];
                auto e = seg.find(endc, 1);
                if (e != std::string_view::npos) col = std::string(seg.substr(1, e - 1));
            } else {
                std::size_t i = 0;
                while (i < seg.size() && (std::isalnum(static_cast<unsigned char>(seg[i])) || seg[i] == '_')) ++i;
                col = std::string(seg.substr(0, i));
            }
            if (!col.empty()) cols.push_back(to_lower_ascii(col));
        };
        for (std::size_t i = 0; i < inner.size(); ++i) {
            if (inner[i] == '(') ++paren;
            else if (inner[i] == ')') --paren;
            else if (inner[i] == ',' && paren == 0) {
                emit(inner.substr(start, i - start));
                start = i + 1;
            }
        }
        emit(inner.substr(start));
        return cols;
    }

    std::vector<std::uint8_t> data_;
    std::uint32_t page_size_ = 4096;
    std::uint8_t reserved_ = 0;
    std::uint32_t usable_size_ = 4096;
};

[[nodiscard]] LegacyDataset read_legacy_sqlite(std::string_view path, std::int32_t default_tz_offset_sec) {
    std::ifstream ifs(std::string(path), std::ios::binary | std::ios::ate);
    if (!ifs) throw std::runtime_error(std::format("Cannot open SQLite file: {}", path));
    const std::streampos end_pos = ifs.tellg();
    std::vector<std::uint8_t> bytes;
    if (end_pos > 0) {
        bytes.resize(static_cast<std::size_t>(end_pos));
        ifs.seekg(0, std::ios::beg);
        if (!ifs.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()))) {
            throw std::runtime_error(std::format("Failed reading SQLite file: {}", path));
        }
    } else {
        ifs.seekg(0, std::ios::beg);
        std::array<char, 65536> chunk{};
        while (ifs) {
            ifs.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
            const std::streamsize got = ifs.gcount();
            if (got > 0) {
                bytes.insert(bytes.end(), reinterpret_cast<const std::uint8_t*>(chunk.data()),
                             reinterpret_cast<const std::uint8_t*>(chunk.data()) + got);
            }
        }
    }
    PureSqliteReader reader(std::move(bytes));
    auto tables = reader.read_schema();

    auto col_idx = [](const PureSqliteReader::TableMeta& tm, std::initializer_list<std::string_view> names) -> int {
        for (std::size_t i = 0; i < tm.columns.size(); ++i) {
            for (auto n : names) if (tm.columns[i] == n) return static_cast<int>(i);
        }
        return -1;
    };

    LegacyDataset ds;
    for (const auto& tm : tables) {
        std::string tlow = to_lower_ascii(tm.name);
        if (tlow == "categories" || tlow == "category") {
            int i_id = col_idx(tm, {"id", "categoryid"});
            int i_name = col_idx(tm, {"name", "title"});
            int i_desc = col_idx(tm, {"description"});
            for (const auto& [rid, vals] : reader.scan_table_btree(tm.root_page)) {
                LegacyCategory c;
                c.old_id = (i_id >= 0 && static_cast<std::size_t>(i_id) < vals.size() && vals[i_id].kind != SqliteVal::Kind::Null) ? vals[i_id].as_i64(rid) : rid;
                c.name = (i_name >= 0 && static_cast<std::size_t>(i_name) < vals.size()) ? vals[i_name].as_str() : "";
                c.description = (i_desc >= 0 && static_cast<std::size_t>(i_desc) < vals.size()) ? vals[i_desc].as_str() : "";
                if (!c.name.empty()) ds.categories.push_back(std::move(c));
            }
        } else if (tlow == "tags" || tlow == "tag") {
            int i_id = col_idx(tm, {"id", "tagid"});
            int i_name = col_idx(tm, {"name"});
            int i_desc = col_idx(tm, {"description"});
            for (const auto& [rid, vals] : reader.scan_table_btree(tm.root_page)) {
                LegacyTag t;
                t.old_id = (i_id >= 0 && static_cast<std::size_t>(i_id) < vals.size() && vals[i_id].kind != SqliteVal::Kind::Null) ? vals[i_id].as_i64(rid) : rid;
                t.name = (i_name >= 0 && static_cast<std::size_t>(i_name) < vals.size()) ? vals[i_name].as_str() : "";
                t.description = (i_desc >= 0 && static_cast<std::size_t>(i_desc) < vals.size()) ? vals[i_desc].as_str() : "";
                if (!t.name.empty()) ds.tags.push_back(std::move(t));
            }
        } else if (tlow == "articles" || tlow == "article") {
            int i_id = col_idx(tm, {"id", "articleid"});
            int i_title = col_idx(tm, {"title"});
            int i_body = col_idx(tm, {"content", "body", "markdown"});
            int i_sum = col_idx(tm, {"summary", "excerpt", "author_summary"});
            int i_cat = col_idx(tm, {"categoryid", "category_id"});
            int i_pub = col_idx(tm, {"ispublished", "published", "status"});
            int i_created = col_idx(tm, {"createdat", "created_at", "created_utc", "createdatutc"});
            int i_updated = col_idx(tm, {"updatedat", "updated_at", "modifiedat", "updated_utc", "updatedatutc"});
            int i_pub_at = col_idx(tm, {"publishedat", "published_at", "published_utc", "publishedatutc"});
            auto parse_sqlite_ts = [&](const std::vector<SqliteVal>& vals, int idx) -> std::optional<std::int64_t> {
                if (idx < 0 || static_cast<std::size_t>(idx) >= vals.size()) return std::nullopt;
                const auto& v = vals[static_cast<std::size_t>(idx)];
                if (v.kind == SqliteVal::Kind::Int) return parse_legacy_numeric_utc_ms(v.i);
                if (v.kind == SqliteVal::Kind::Text) return parse_legacy_timestamp_utc_ms(v.s, default_tz_offset_sec);
                return std::nullopt;
            };
            for (const auto& [rid, vals] : reader.scan_table_btree(tm.root_page)) {
                LegacyArticle a;
                a.old_id = (i_id >= 0 && static_cast<std::size_t>(i_id) < vals.size() && vals[i_id].kind != SqliteVal::Kind::Null) ? vals[i_id].as_i64(rid) : rid;
                a.title = (i_title >= 0 && static_cast<std::size_t>(i_title) < vals.size()) ? vals[i_title].as_str() : "";
                a.body = (i_body >= 0 && static_cast<std::size_t>(i_body) < vals.size()) ? vals[i_body].as_str() : "";
                a.summary = (i_sum >= 0 && static_cast<std::size_t>(i_sum) < vals.size()) ? vals[i_sum].as_str() : "";
                a.old_category_id = (i_cat >= 0 && static_cast<std::size_t>(i_cat) < vals.size()) ? vals[i_cat].as_i64(0) : 0;
                a.published = (i_pub >= 0 && static_cast<std::size_t>(i_pub) < vals.size()) ? vals[i_pub].as_bool(true) : true;
                a.created_at_ms = parse_sqlite_ts(vals, i_created);
                a.updated_at_ms = parse_sqlite_ts(vals, i_updated);
                a.published_at_ms = parse_sqlite_ts(vals, i_pub_at);
                if (!a.title.empty()) ds.articles.push_back(std::move(a));
            }
        } else if (tlow == "comments" || tlow == "comment") {
            int i_aid = col_idx(tm, {"articleid", "article_id"});
            int i_name = col_idx(tm, {"authorname", "display_name", "author", "nickname"});
            int i_body = col_idx(tm, {"content", "body"});
            int i_app = col_idx(tm, {"isapproved", "approved", "status"});
            int i_created = col_idx(tm, {"createdat", "created_at", "created_utc", "createdatutc"});
            for (const auto& [rid, vals] : reader.scan_table_btree(tm.root_page)) {
                (void)rid;
                LegacyComment c;
                c.old_article_id = (i_aid >= 0 && static_cast<std::size_t>(i_aid) < vals.size()) ? vals[i_aid].as_i64(0) : 0;
                c.display_name = (i_name >= 0 && static_cast<std::size_t>(i_name) < vals.size()) ? vals[i_name].as_str() : "Reader";
                c.body = (i_body >= 0 && static_cast<std::size_t>(i_body) < vals.size()) ? vals[i_body].as_str() : "";
                c.approved = (i_app >= 0 && static_cast<std::size_t>(i_app) < vals.size()) ? vals[i_app].as_bool(true) : true;
                if (i_created >= 0 && static_cast<std::size_t>(i_created) < vals.size()) {
                    const auto& v = vals[static_cast<std::size_t>(i_created)];
                    if (v.kind == SqliteVal::Kind::Int) c.created_at_ms = parse_legacy_numeric_utc_ms(v.i);
                    else if (v.kind == SqliteVal::Kind::Text) c.created_at_ms = parse_legacy_timestamp_utc_ms(v.s, default_tz_offset_sec);
                }
                if (c.old_article_id > 0 && !c.body.empty()) ds.comments.push_back(std::move(c));
            }
        }
    }
    return ds;
}

// =============================================================================
// 2. Pure-Std MySQL v10 Wire Protocol Client (Zero libmysqlclient!)
// =============================================================================
class PureMysqlClient {
public:
    PureMysqlClient(std::string_view host, std::uint16_t port, std::string_view user, std::string_view password, std::string_view database) {
        sock_ = sys::BlockingSocket::connect_tcp(host, port, 5000);
        sock_.set_timeout_ms(5000);
        auto hs = read_packet();
        if (hs.empty() || hs[0] != 10) throw std::runtime_error("Unsupported MySQL protocol version (expected v10).");
        std::size_t pos = 1;
        while (pos < hs.size() && hs[pos] != 0) ++pos; // server version
        pos += 5; // NUL + 4-byte conn id
        if (pos + 8 > hs.size()) throw std::runtime_error("Truncated MySQL handshake.");
        std::vector<std::uint8_t> scramble(hs.begin() + pos, hs.begin() + pos + 8);
        pos += 9; // 8-byte auth part1 + filler
        pos += 2; // cap_lo
        if (pos + 16 < hs.size()) {
            pos += 1 + 2 + 2 + 1 + 10; // charset, status, cap_hi, auth_len, reserved
            std::size_t part2 = std::min<std::size_t>(12, hs.size() - pos);
            scramble.insert(scramble.end(), hs.begin() + pos, hs.begin() + pos + part2);
        }

        // Compute mysql_native_password token: SHA1(pw) XOR SHA1(scramble || SHA1(SHA1(pw)))
        std::vector<std::uint8_t> auth_resp;
        if (!password.empty()) {
            auto s1 = crypto::sha1(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(password.data()), password.size()));
            auto s2 = crypto::sha1(s1);
            std::vector<std::uint8_t> cat(scramble);
            cat.insert(cat.end(), s2.begin(), s2.end());
            auto s3 = crypto::sha1(cat);
            auth_resp.resize(20);
            for (std::size_t i = 0; i < 20; ++i) auth_resp[i] = static_cast<std::uint8_t>(s1[i] ^ s3[i]);
        }

        std::vector<std::uint8_t> body;
        std::uint32_t caps = 0x00000200u | 0x00008000u | 0x00080000u | 0x00000008u; // PROTOCOL_41 | SECURE_CONN | PLUGIN_AUTH | CONNECT_WITH_DB
        for (int i = 0; i < 4; ++i) body.push_back(static_cast<std::uint8_t>((caps >> (8 * i)) & 0xFF));
        for (int i = 0; i < 4; ++i) body.push_back(static_cast<std::uint8_t>((0x01000000u >> (8 * i)) & 0xFF));
        body.push_back(45); // utf8mb4
        body.insert(body.end(), 23, 0);
        body.insert(body.end(), user.begin(), user.end()); body.push_back(0);
        body.push_back(static_cast<std::uint8_t>(auth_resp.size()));
        body.insert(body.end(), auth_resp.begin(), auth_resp.end());
        body.insert(body.end(), database.begin(), database.end()); body.push_back(0);
        static constexpr std::string_view kPlug = "mysql_native_password";
        body.insert(body.end(), kPlug.begin(), kPlug.end()); body.push_back(0);

        write_packet(body, 1);
        auto reply = read_packet();
        if (reply.empty() || reply[0] == 0xFF) {
            throw std::runtime_error("MySQL authentication failed.");
        }
    }

    [[nodiscard]] std::vector<std::vector<std::string>> query_text(std::string_view sql) {
        std::vector<std::uint8_t> req;
        req.push_back(0x03); // COM_QUERY
        req.insert(req.end(), sql.begin(), sql.end());
        write_packet(req, 0);
        auto first = read_packet();
        if (first.empty() || first[0] == 0xFF || first[0] == 0x00) return {};
        std::size_t col_cnt = first[0];
        for (std::size_t i = 0; i < col_cnt; ++i) (void)read_packet(); // column definitions
        (void)read_packet(); // EOF packet
        std::vector<std::vector<std::string>> rows;
        while (true) {
            auto p = read_packet();
            if (p.empty() || (p[0] == 0xFE && p.size() < 9)) break;
            if (p[0] == 0xFF) break;
            std::vector<std::string> row;
            std::size_t off = 0;
            for (std::size_t c = 0; c < col_cnt && off < p.size(); ++c) {
                if (p[off] == 0xFB) { row.emplace_back(); ++off; continue; }
                std::size_t len = 0;
                if (p[off] < 0xFB) { len = p[off++]; }
                else if (p[off] == 0xFC && off + 3 <= p.size()) { len = p[off + 1] | (static_cast<std::size_t>(p[off + 2]) << 8); off += 3; }
                else if (p[off] == 0xFD && off + 4 <= p.size()) { len = p[off + 1] | (static_cast<std::size_t>(p[off + 2]) << 8) | (static_cast<std::size_t>(p[off + 3]) << 16); off += 4; }
                else break;
                if (off + len > p.size()) break;
                row.emplace_back(reinterpret_cast<const char*>(p.data() + off), len);
                off += len;
            }
            rows.push_back(std::move(row));
        }
        return rows;
    }

private:
    void read_buffered(std::span<std::uint8_t> dst) {
        std::size_t out_off = 0;
        while (out_off < dst.size()) {
            const std::size_t avail = rx_tail_ - rx_head_;
            if (avail > 0) {
                const std::size_t take = std::min(avail, dst.size() - out_off);
                std::memcpy(dst.data() + out_off, rx_buf_.data() + rx_head_, take);
                rx_head_ += take;
                out_off += take;
                continue;
            }
            const std::size_t rem = dst.size() - out_off;
            if (rem >= rx_buf_.size()) {
                sock_.read_exact(dst.subspan(out_off));
                return;
            }
            rx_head_ = 0;
            rx_tail_ = sock_.read_some(rx_buf_);
            if (rx_tail_ == 0) {
                throw std::runtime_error("Unexpected EOF from MySQL server.");
            }
        }
    }
    std::span<const std::uint8_t> read_packet() {
        std::array<std::uint8_t, 4> hdr{};
        read_buffered(hdr);
        std::size_t len = hdr[0] | (static_cast<std::size_t>(hdr[1]) << 8) | (static_cast<std::size_t>(hdr[2]) << 16);
        pkt_buf_.resize(len);
        if (len > 0) read_buffered(pkt_buf_);
        return pkt_buf_;
    }
    void write_packet(std::span<const std::uint8_t> body, std::uint8_t seq) {
        std::array<std::uint8_t, 4> hdr = {
            static_cast<std::uint8_t>(body.size() & 0xFF),
            static_cast<std::uint8_t>((body.size() >> 8) & 0xFF),
            static_cast<std::uint8_t>((body.size() >> 16) & 0xFF),
            seq,
        };
        std::array<std::span<const std::uint8_t>, 2> vecs = {hdr, body};
        sock_.writev_all(vecs);
    }

    sys::BlockingSocket sock_;
    std::array<std::uint8_t, 65536> rx_buf_{};
    std::size_t rx_head_ = 0;
    std::size_t rx_tail_ = 0;
    std::vector<std::uint8_t> pkt_buf_;
};

[[nodiscard]] LegacyDataset read_legacy_mysql(std::string_view url, std::int32_t default_tz_offset_sec) {
    // Format: mysql://user:pass@host:port/database
    std::string_view rest = url;
    if (rest.starts_with("mysql://")) rest.remove_prefix(8);
    std::string user = "root", pass, host = "127.0.0.1", db;
    std::uint16_t port = 3306;
    if (auto at = rest.find('@'); at != std::string_view::npos) {
        auto up = rest.substr(0, at);
        rest = rest.substr(at + 1);
        if (auto c = up.find(':'); c != std::string_view::npos) { user = std::string(up.substr(0, c)); pass = std::string(up.substr(c + 1)); }
        else user = std::string(up);
    }
    if (auto sl = rest.find('/'); sl != std::string_view::npos) {
        db = std::string(rest.substr(sl + 1));
        rest = rest.substr(0, sl);
    }
    if (auto c = rest.rfind(':'); c != std::string_view::npos) {
        host = std::string(rest.substr(0, c));
        unsigned p = 3306;
        std::from_chars(rest.data() + c + 1, rest.data() + rest.size(), p);
        if (p > 0 && p <= 65535) port = static_cast<std::uint16_t>(p);
    } else if (!rest.empty()) {
        host = std::string(rest);
    }

    PureMysqlClient cli(host, port, user, pass, db);
    LegacyDataset ds;
    for (const auto& r : cli.query_text("SELECT Id, Name, COALESCE(Description, '') FROM Categories")) {
        if (r.size() >= 3) ds.categories.push_back({std::stoll(r[0]), r[1], r[2]});
    }
    for (const auto& r : cli.query_text("SELECT Id, Name, COALESCE(Description, '') FROM Tags")) {
        if (r.size() >= 3) ds.tags.push_back({std::stoll(r[0]), r[1], r[2]});
    }
    auto find_mysql_col = [&](std::string_view table, std::initializer_list<std::string_view> names) -> std::string {
        std::unordered_map<std::string, std::string> cols;
        try {
            for (const auto& r : cli.query_text(std::format("SHOW COLUMNS FROM {}", table))) {
                if (!r.empty() && !r[0].empty()) cols.emplace(to_lower_ascii(r[0]), r[0]);
            }
        } catch (...) {}
        for (auto n : names) {
            if (auto it = cols.find(std::string(n)); it != cols.end()) return it->second;
        }
        return {};
    };
    const std::string art_created = find_mysql_col("Articles", {"createdat", "created_at", "created_utc", "createdatutc"});
    const std::string art_updated = find_mysql_col("Articles", {"updatedat", "updated_at", "modifiedat", "updated_utc", "updatedatutc"});
    const std::string art_published = find_mysql_col("Articles", {"publishedat", "published_at", "published_utc", "publishedatutc"});
    const std::string art_sql = std::format(
        "SELECT Id, Title, Content, COALESCE(Summary, ''), COALESCE(CategoryId, 0), {}, {}, {} FROM Articles",
        art_created.empty() ? "''" : std::format("COALESCE(CAST(`{}` AS CHAR), '')", art_created),
        art_updated.empty() ? "''" : std::format("COALESCE(CAST(`{}` AS CHAR), '')", art_updated),
        art_published.empty() ? "''" : std::format("COALESCE(CAST(`{}` AS CHAR), '')", art_published));
    for (const auto& r : cli.query_text(art_sql)) {
        if (r.size() >= 8) {
            ds.articles.push_back(LegacyArticle{
                .old_id = std::stoll(r[0]),
                .title = r[1],
                .body = r[2],
                .summary = r[3],
                .old_category_id = std::stoll(r[4]),
                .published = true,
                .created_at_ms = parse_legacy_timestamp_utc_ms(r[5], default_tz_offset_sec),
                .updated_at_ms = parse_legacy_timestamp_utc_ms(r[6], default_tz_offset_sec),
                .published_at_ms = parse_legacy_timestamp_utc_ms(r[7], default_tz_offset_sec),
            });
        }
    }
    const std::string cmt_created = find_mysql_col("Comments", {"createdat", "created_at", "created_utc", "createdatutc"});
    const std::string cmt_sql = std::format(
        "SELECT ArticleId, COALESCE(AuthorName, 'Reader'), Content, {} FROM Comments",
        cmt_created.empty() ? "''" : std::format("COALESCE(CAST(`{}` AS CHAR), '')", cmt_created));
    for (const auto& r : cli.query_text(cmt_sql)) {
        if (r.size() >= 4) {
            ds.comments.push_back(LegacyComment{
                .old_article_id = std::stoll(r[0]),
                .display_name = r[1],
                .body = r[2],
                .approved = true,
                .created_at_ms = parse_legacy_timestamp_utc_ms(r[3], default_tz_offset_sec),
            });
        }
    }
    return ds;
}

[[nodiscard]] LegacyDataset read_legacy_pg(std::string_view conn_str) {
    auto cfg = pg::PgConnectionConfig::parse(conn_str);
    pg::PgConnection src(cfg);
    LegacyDataset ds;
    try {
        for (const auto& r : src.query("SELECT id, name, COALESCE(description, '') FROM public.category").rows) {
            ds.categories.push_back({r[0].as_i64(), r[1].as_str(), r[2].as_str()});
        }
    } catch (...) {}
    try {
        for (const auto& r : src.query("SELECT id, name, COALESCE(description, '') FROM public.tag").rows) {
            ds.tags.push_back({r[0].as_i64(), r[1].as_str(), r[2].as_str()});
        }
    } catch (...) {}
    try {
        for (const auto& r : src.query(
                 "SELECT a.id, a.title, a.body, a.published_revision IS NOT NULL, a.created_at, a.updated_at, ap.published_at "
                 "FROM public.article a "
                 "LEFT JOIN public.article_publication ap ON ap.article_id = a.id "
                 "WHERE NOT a.deleted").rows) {
            ds.articles.push_back(LegacyArticle{
                .old_id = r[0].as_i64(),
                .title = r[1].as_str(),
                .body = r[2].as_str(),
                .summary = "",
                .old_category_id = 0,
                .published = r[3].as_bool(),
                .created_at_ms = r[4].is_null ? std::nullopt : std::optional{r[4].as_unix_ms()},
                .updated_at_ms = r[5].is_null ? std::nullopt : std::optional{r[5].as_unix_ms()},
                .published_at_ms = r[6].is_null ? std::nullopt : std::optional{r[6].as_unix_ms()},
            });
        }
    } catch (...) {}
    return ds;
}

} // namespace

int cmd_migrate_legacy_ext(std::span<const std::string_view> rest) {
    if (rest.size() < 2) {
        throw std::runtime_error("Usage: fsusblog-cli migrate-legacy <sqlite|mysql|pg> <SOURCE> [--dry-run] [--source-tz-offset=±HH:MM]");
    }
    std::string_view kind = rest[0];
    std::string_view source = rest[1];
    bool dry_run = false;
    std::int32_t source_tz_offset_sec = 0;
    for (std::size_t i = 2; i < rest.size(); ++i) {
        if (rest[i] == "--dry-run") {
            dry_run = true;
        } else if (rest[i].starts_with("--source-tz-offset=")) {
            source_tz_offset_sec = parse_tz_offset_arg(rest[i].substr(19));
        } else if (rest[i] == "--source-tz-offset" && i + 1 < rest.size()) {
            source_tz_offset_sec = parse_tz_offset_arg(rest[++i]);
        } else {
            throw std::runtime_error(std::format("Unknown migrate-legacy option: {}", rest[i]));
        }
    }

    LegacyDataset ds;
    if (kind == "sqlite") ds = read_legacy_sqlite(source, source_tz_offset_sec);
    else if (kind == "mysql") ds = read_legacy_mysql(source, source_tz_offset_sec);
    else if (kind == "pg") ds = read_legacy_pg(source);
    else throw std::runtime_error("Unsupported source kind; expected sqlite, mysql, or pg.");

    std::int64_t imp_cats = 0, imp_tags = 0, imp_arts = 0, imp_comms = 0;

    if (!dry_run) {
        auto db = connect_target_from_env();
        pg::PgTransaction tx(db);
        auto owner_c = db.scalar("SELECT id FROM public.blog_user WHERE role = 'admin' AND enabled ORDER BY generation_changed_at ASC LIMIT 1");
        if (!owner_c) {
            throw std::runtime_error("Target database has no enabled administrator account. Run admin-identity bootstrap first.");
        }
        Uuid owner_id = owner_c->as_uuid();

        std::unordered_map<std::int64_t, std::int32_t> cat_map;
        cat_map.reserve(ds.categories.size() * 2 + 1);
        if (!ds.categories.empty()) {
            std::unordered_map<std::string, std::size_t> name_to_idx;
            name_to_idx.reserve(ds.categories.size() * 2 + 1);
            std::vector<std::string> names;
            std::vector<std::string> descs;
            std::vector<std::vector<std::int64_t>> old_ids;
            names.reserve(ds.categories.size());
            descs.reserve(ds.categories.size());
            old_ids.reserve(ds.categories.size());
            for (const auto& c : ds.categories) {
                std::string nm = c.name.substr(0, 128);
                std::string desc = c.description.substr(0, 500);
                auto [it, ins] = name_to_idx.emplace(nm, names.size());
                if (ins) {
                    names.push_back(std::move(nm));
                    descs.push_back(std::move(desc));
                    old_ids.push_back({c.old_id});
                } else {
                    old_ids[it->second].push_back(c.old_id);
                }
            }
            auto crows = db.query_args(
                "INSERT INTO public.category (name, description) "
                "SELECT u.n, NULLIF(u.d, '') FROM unnest($1::text[], $2::text[]) AS u(n, d) "
                "ON CONFLICT (name) DO UPDATE SET name = EXCLUDED.name RETURNING name, id",
                names, descs);
            for (const auto& r : crows.rows) {
                const std::string nm = r[0].as_str();
                const std::int32_t nid = r[1].as_i32();
                if (auto it = name_to_idx.find(nm); it != name_to_idx.end()) {
                    for (std::int64_t oid : old_ids[it->second]) cat_map[oid] = nid;
                }
            }
            imp_cats = static_cast<std::int64_t>(ds.categories.size());
        }

        if (!ds.tags.empty()) {
            std::unordered_map<std::string, std::size_t> name_to_idx;
            name_to_idx.reserve(ds.tags.size() * 2 + 1);
            std::vector<std::string> names;
            std::vector<std::string> descs;
            std::vector<std::string> keys;
            names.reserve(ds.tags.size());
            descs.reserve(ds.tags.size());
            keys.reserve(ds.tags.size());
            for (const auto& t : ds.tags) {
                std::string nm = t.name.substr(0, 128);
                std::string desc = t.description.substr(0, 500);
                auto [it, ins] = name_to_idx.emplace(nm, names.size());
                if (ins) {
                    keys.push_back(to_lower_ascii(nm));
                    names.push_back(std::move(nm));
                    descs.push_back(std::move(desc));
                }
            }
            db.execute_args(
                "WITH src AS ("
                "  SELECT u.n, u.d, u.k FROM unnest($1::text[], $2::text[], $3::text[]) AS u(n, d, k)"
                "), ins AS ("
                "  INSERT INTO public.tag (name, description) "
                "  SELECT n, NULLIF(d, '') FROM src "
                "  ON CONFLICT (name) DO UPDATE SET name = EXCLUDED.name RETURNING id, name"
                ") "
                "INSERT INTO public.tag_url_name (name_key, tag_id) "
                "SELECT s.k, ins.id FROM ins JOIN src s ON s.n = ins.name ON CONFLICT DO NOTHING",
                names, descs, keys);
            imp_tags = static_cast<std::int64_t>(ds.tags.size());
        }

        std::unordered_map<std::int64_t, std::int32_t> art_map;
        art_map.reserve(ds.articles.size() * 2 + 1);
        const std::int64_t now_ms = unix_ms_now();
        constexpr std::size_t kArtBatch = 512;
        for (std::size_t off = 0; off < ds.articles.size(); off += kArtBatch) {
            const std::size_t cnt = std::min(kArtBatch, ds.articles.size() - off);
            std::vector<std::int64_t> b_old_ids;
            std::vector<std::string> b_titles;
            std::vector<std::string> b_bodies;
            std::vector<std::string> b_sums;
            std::vector<std::int64_t> b_pub_revs;
            std::vector<std::int32_t> b_pub_cnts;
            b_old_ids.reserve(cnt);
            b_titles.reserve(cnt);
            b_bodies.reserve(cnt);
            b_sums.reserve(cnt);
            b_pub_revs.reserve(cnt);
            b_pub_cnts.reserve(cnt);
            std::vector<std::int32_t> b_cat_ids;
            std::vector<std::int64_t> b_created_ms;
            std::vector<std::int64_t> b_updated_ms;
            std::vector<std::int64_t> b_published_ms;
            b_cat_ids.reserve(cnt);
            b_created_ms.reserve(cnt);
            b_updated_ms.reserve(cnt);
            b_published_ms.reserve(cnt);
            for (std::size_t i = 0; i < cnt; ++i) {
                const auto& a = ds.articles[off + i];
                b_old_ids.push_back(a.old_id);
                b_titles.push_back(a.title.substr(0, 256));
                b_bodies.push_back(a.body.empty() ? "\n" : a.body);
                b_sums.push_back(a.summary.substr(0, 512));
                b_pub_revs.push_back(a.published ? 1 : 0);
                b_pub_cnts.push_back(a.published ? 1 : 0);
                auto cit = cat_map.find(a.old_category_id);
                b_cat_ids.push_back(cit != cat_map.end() ? cit->second : 0);
                const std::int64_t created_ms = a.created_at_ms.value_or(a.published_at_ms.value_or(now_ms));
                const std::int64_t updated_ms = a.updated_at_ms.value_or(a.published_at_ms.value_or(created_ms));
                const std::int64_t published_ms = a.published_at_ms.value_or(created_ms);
                b_created_ms.push_back(created_ms);
                b_updated_ms.push_back(updated_ms);
                b_published_ms.push_back(published_ms);
            }
            // Single 1-RTT multi-CTE batch inserts article + article_revision + category + publication + history + comment_public_write
            // using exact UTC timestamps (integer millisecond arithmetic relative to UTC epoch).
            auto arows = db.query_args(
                "WITH src AS ("
                "  SELECT nextval(pg_get_serial_sequence('public.article', 'id'))::int4 AS id,"
                "         u.ord, u.title, u.body, u.sum, u.pub_rev, u.pub_cnt, u.cat_id,"
                "         (TIMESTAMPTZ '1970-01-01 00:00:00+00' + (u.created_ms * INTERVAL '1 millisecond')) AS created_at,"
                "         (TIMESTAMPTZ '1970-01-01 00:00:00+00' + (u.updated_ms * INTERVAL '1 millisecond')) AS updated_at,"
                "         (TIMESTAMPTZ '1970-01-01 00:00:00+00' + (u.published_ms * INTERVAL '1 millisecond')) AS published_at "
                "  FROM unnest($2::text[], $3::text[], $4::text[], $5::int8[], $6::int4[], $7::int4[], $8::int8[], $9::int8[], $10::int8[]) "
                "       WITH ORDINALITY AS u(title, body, sum, pub_rev, pub_cnt, cat_id, created_ms, updated_ms, published_ms, ord)"
                "), ins_art AS ("
                "  INSERT INTO public.article (id, owner_id, revision, title, body, published_revision, publication_count, deleted, created_at, updated_at) "
                "  OVERRIDING SYSTEM VALUE "
                "  SELECT id, $1, 1, title, body, NULLIF(pub_rev, 0), pub_cnt, false, created_at, updated_at FROM src RETURNING id"
                "), ins_rev AS ("
                "  INSERT INTO public.article_revision (article_id, revision, title, body, happened_at, author_summary) "
                "  SELECT id, 1, title, body, updated_at, NULLIF(sum, '') FROM src"
                "), ins_cat AS ("
                "  INSERT INTO public.article_revision_category (article_id, revision, category_id) "
                "  SELECT id, 1, cat_id FROM src WHERE cat_id > 0 ON CONFLICT DO NOTHING"
                "), ins_pub AS ("
                "  INSERT INTO public.article_publication (article_id, revision, publication_no, published_at) "
                "  SELECT id, 1, 1, published_at FROM src WHERE pub_rev > 0 "
                "  RETURNING article_id, revision, publication_no, publication_id, published_at"
                "), ins_hist AS ("
                "  INSERT INTO public.article_publication_history "
                "    (article_id, event_no, revision, publication_no, publication_id, kind, reason, happened_at) "
                "  SELECT article_id, 1, revision, publication_no, publication_id, 'publish', 'legacy-migration', published_at "
                "  FROM ins_pub"
                "), ins_cpw AS ("
                "  INSERT INTO public.comment_public_write (article_id) "
                "  SELECT id FROM src WHERE pub_rev > 0 ON CONFLICT DO NOTHING"
                ") "
                "SELECT src.ord, src.id FROM src JOIN ins_art ON ins_art.id = src.id ORDER BY src.ord ASC",
                owner_id, b_titles, b_bodies, b_sums, b_pub_revs, b_pub_cnts, b_cat_ids, b_created_ms, b_updated_ms, b_published_ms);

            for (const auto& r : arows.rows) {
                const auto idx = static_cast<std::size_t>(r[0].as_i64() - 1);
                const std::int32_t aid = r[1].as_i32();
                if (idx < cnt) {
                    art_map[b_old_ids[idx]] = aid;
                }
            }
            imp_arts += static_cast<std::int64_t>(cnt);
        }

        constexpr std::size_t kCommentBatch = 2000;
        std::vector<std::int32_t> c_aids;
        std::vector<std::int32_t> c_mstats;
        std::vector<std::string> c_bodies;
        std::vector<std::string> c_dns;
        std::vector<std::int64_t> c_created_ms;
        c_aids.reserve(kCommentBatch);
        c_mstats.reserve(kCommentBatch);
        c_bodies.reserve(kCommentBatch);
        c_dns.reserve(kCommentBatch);
        c_created_ms.reserve(kCommentBatch);
        auto flush_comments = [&]() {
            if (c_aids.empty()) return;
            db.execute_args(
                "INSERT INTO public.comment (article_id, id, parent_id, root_id, parent_depth, reply_to_id, depth, "
                "moderation_status, deleted, body, author_mode, display_name, display_language, created_at) "
                "SELECT t.aid, t.cid, NULL, t.cid, NULL, NULL, 0, t.mstat, false, t.body, 4, t.dn, 'zh-CN', "
                "       (TIMESTAMPTZ '1970-01-01 00:00:00+00' + (t.created_ms * INTERVAL '1 millisecond')) "
                "FROM ("
                "  SELECT aid, nextval(pg_get_serial_sequence('public.comment', 'id')) AS cid, "
                "         mstat::smallint AS mstat, body, dn, created_ms "
                "  FROM unnest($1::int4[], $2::int4[], $3::text[], $4::text[], $5::int8[]) AS u(aid, mstat, body, dn, created_ms)"
                ") t",
                c_aids, c_mstats, c_bodies, c_dns, c_created_ms);
            imp_comms += static_cast<std::int64_t>(c_aids.size());
            c_aids.clear();
            c_mstats.clear();
            c_bodies.clear();
            c_dns.clear();
            c_created_ms.clear();
        };
        for (const auto& cm : ds.comments) {
            auto it = art_map.find(cm.old_article_id);
            if (it == art_map.end()) continue;
            c_aids.push_back(it->second);
            c_mstats.push_back(cm.approved ? 1 : 0);
            c_bodies.push_back(cm.body.substr(0, 12000));
            c_dns.push_back(cm.display_name.empty() ? "LegacyReader" : cm.display_name.substr(0, 128));
            c_created_ms.push_back(cm.created_at_ms.value_or(now_ms));
            if (c_aids.size() >= kCommentBatch) flush_comments();
        }
        flush_comments();
        tx.commit();
    }

    std::cout << json::stringify(json::obj(
        "sourceKind", std::string(kind),
        "dryRun", dry_run,
        "sourceTzOffsetSec", source_tz_offset_sec,
        "discoveredCategories", ds.categories.size(),
        "discoveredTags", ds.tags.size(),
        "discoveredArticles", ds.articles.size(),
        "discoveredComments", ds.comments.size(),
        "importedCategories", imp_cats,
        "importedTags", imp_tags,
        "importedArticles", imp_arts,
        "importedComments", imp_comms)) << "\n";
    return 0;
}

} // namespace fsus::cli
