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
};
struct LegacyComment {
    std::int64_t old_article_id = 0;
    std::string display_name;
    std::string body;
    bool approved = true;
};

struct LegacyDataset {
    std::vector<LegacyCategory> categories;
    std::vector<LegacyTag> tags;
    std::vector<LegacyArticle> articles;
    std::vector<LegacyComment> comments;
};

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

    [[nodiscard]] std::vector<std::uint8_t> assemble_payload(
        const std::uint8_t* cell_payload, std::size_t max_cell_avail, std::uint64_t total_len) const {
        const std::uint32_t U = usable_size_;
        const std::uint32_t X = U - 35;
        const std::uint32_t M = ((U - 12) * 32 / 255) - 23;
        std::uint32_t local_len = 0;
        if (total_len <= X) {
            local_len = static_cast<std::uint32_t>(total_len);
        } else {
            std::uint32_t K = M + static_cast<std::uint32_t>((total_len - M) % (U - 4));
            local_len = (K <= X) ? K : M;
        }
        if (local_len > max_cell_avail) return {};
        std::vector<std::uint8_t> buf;
        buf.reserve(static_cast<std::size_t>(std::min<std::uint64_t>(total_len, 16 * 1024 * 1024)));
        buf.insert(buf.end(), cell_payload, cell_payload + local_len);
        if (total_len > local_len && local_len + 4 <= max_cell_avail) {
            std::uint32_t ovf_page = be32(cell_payload + local_len);
            int hops = 0;
            while (ovf_page != 0 && buf.size() < total_len && ++hops < 4096) {
                const auto* op = page_ptr(ovf_page);
                if (!op) break;
                ovf_page = be32(op);
                std::size_t take = std::min<std::size_t>(U - 4, static_cast<std::size_t>(total_len) - buf.size());
                buf.insert(buf.end(), op + 4, op + 4 + take);
            }
        }
        return buf;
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
            for (std::uint16_t i = 0; i < cell_cnt; ++i) {
                std::uint16_t coff = be16(pg + ptr_array_off + i * 2);
                if (coff >= page_size_) continue;
                std::uint64_t pay_len = 0, rowid = 0;
                std::size_t n1 = read_varint(pg + coff, page_size_ - coff, pay_len);
                std::size_t n2 = read_varint(pg + coff + n1, page_size_ - coff - n1, rowid);
                if (n1 == 0 || n2 == 0) continue;
                std::size_t pstart = coff + n1 + n2;
                auto payload = assemble_payload(pg + pstart, page_size_ - pstart, pay_len);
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

[[nodiscard]] LegacyDataset read_legacy_sqlite(std::string_view path) {
    std::ifstream ifs(std::string(path), std::ios::binary);
    if (!ifs) throw std::runtime_error(std::format("Cannot open SQLite file: {}", path));
    std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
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
            for (const auto& [rid, vals] : reader.scan_table_btree(tm.root_page)) {
                LegacyArticle a;
                a.old_id = (i_id >= 0 && static_cast<std::size_t>(i_id) < vals.size() && vals[i_id].kind != SqliteVal::Kind::Null) ? vals[i_id].as_i64(rid) : rid;
                a.title = (i_title >= 0 && static_cast<std::size_t>(i_title) < vals.size()) ? vals[i_title].as_str() : "";
                a.body = (i_body >= 0 && static_cast<std::size_t>(i_body) < vals.size()) ? vals[i_body].as_str() : "";
                a.summary = (i_sum >= 0 && static_cast<std::size_t>(i_sum) < vals.size()) ? vals[i_sum].as_str() : "";
                a.old_category_id = (i_cat >= 0 && static_cast<std::size_t>(i_cat) < vals.size()) ? vals[i_cat].as_i64(0) : 0;
                a.published = (i_pub >= 0 && static_cast<std::size_t>(i_pub) < vals.size()) ? vals[i_pub].as_bool(true) : true;
                if (!a.title.empty()) ds.articles.push_back(std::move(a));
            }
        } else if (tlow == "comments" || tlow == "comment") {
            int i_aid = col_idx(tm, {"articleid", "article_id"});
            int i_name = col_idx(tm, {"authorname", "display_name", "author", "nickname"});
            int i_body = col_idx(tm, {"content", "body"});
            int i_app = col_idx(tm, {"isapproved", "approved", "status"});
            for (const auto& [rid, vals] : reader.scan_table_btree(tm.root_page)) {
                (void)rid;
                LegacyComment c;
                c.old_article_id = (i_aid >= 0 && static_cast<std::size_t>(i_aid) < vals.size()) ? vals[i_aid].as_i64(0) : 0;
                c.display_name = (i_name >= 0 && static_cast<std::size_t>(i_name) < vals.size()) ? vals[i_name].as_str() : "Reader";
                c.body = (i_body >= 0 && static_cast<std::size_t>(i_body) < vals.size()) ? vals[i_body].as_str() : "";
                c.approved = (i_app >= 0 && static_cast<std::size_t>(i_app) < vals.size()) ? vals[i_app].as_bool(true) : true;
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
    std::vector<std::uint8_t> read_packet() {
        std::array<std::uint8_t, 4> hdr{};
        sock_.read_exact(hdr);
        std::size_t len = hdr[0] | (static_cast<std::size_t>(hdr[1]) << 8) | (static_cast<std::size_t>(hdr[2]) << 16);
        std::vector<std::uint8_t> body(len);
        if (len > 0) sock_.read_exact(body);
        return body;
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
};

[[nodiscard]] LegacyDataset read_legacy_mysql(std::string_view url) {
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
    for (const auto& r : cli.query_text("SELECT Id, Title, Content, COALESCE(Summary, ''), COALESCE(CategoryId, 0) FROM Articles")) {
        if (r.size() >= 5) ds.articles.push_back({std::stoll(r[0]), r[1], r[2], r[3], std::stoll(r[4]), true});
    }
    for (const auto& r : cli.query_text("SELECT ArticleId, COALESCE(AuthorName, 'Reader'), Content FROM Comments")) {
        if (r.size() >= 3) ds.comments.push_back({std::stoll(r[0]), r[1], r[2], true});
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
        for (const auto& r : src.query("SELECT id, title, body, published_revision IS NOT NULL FROM public.article WHERE NOT deleted").rows) {
            ds.articles.push_back({r[0].as_i64(), r[1].as_str(), r[2].as_str(), "", 0, r[3].as_bool()});
        }
    } catch (...) {}
    return ds;
}

} // namespace

int cmd_migrate_legacy_ext(std::span<const std::string_view> rest) {
    if (rest.size() < 2) {
        throw std::runtime_error("Usage: fsusblog-cli migrate-legacy <sqlite|mysql|pg> <SOURCE> [--dry-run]");
    }
    std::string_view kind = rest[0];
    std::string_view source = rest[1];
    bool dry_run = false;
    for (std::size_t i = 2; i < rest.size(); ++i) {
        if (rest[i] == "--dry-run") dry_run = true;
    }

    LegacyDataset ds;
    if (kind == "sqlite") ds = read_legacy_sqlite(source);
    else if (kind == "mysql") ds = read_legacy_mysql(source);
    else if (kind == "pg") ds = read_legacy_pg(source);
    else throw std::runtime_error("Unsupported source kind; expected sqlite, mysql, or pg.");

    std::int64_t imp_cats = 0, imp_tags = 0, imp_arts = 0, imp_comms = 0;

    if (!dry_run) {
        auto db = connect_target_from_env();
        pg::PgTransaction tx(db);
        auto owner_c = db.scalar("SELECT id FROM public.admin_principal WHERE enabled ORDER BY generation_changed_at ASC LIMIT 1");
        if (!owner_c) {
            throw std::runtime_error("Target database has no enabled admin_principal. Run admin-identity bootstrap first.");
        }
        Uuid owner_id = owner_c->as_uuid();

        std::unordered_map<std::int64_t, std::int32_t> cat_map;
        for (const auto& c : ds.categories) {
            std::string nm = c.name.substr(0, 128);
            std::string desc = c.description.substr(0, 500);
            std::array<pg::PgParam, 2> p = {
                pg::PgParam::text(nm),
                desc.empty() ? pg::PgParam::null(pg::oid::Text) : pg::PgParam::text(desc),
            };
            auto nid = db.scalar(
                "INSERT INTO public.category (name, description) VALUES ($1, $2) "
                "ON CONFLICT (name) DO UPDATE SET name = EXCLUDED.name RETURNING id", p)->as_i32();
            cat_map[c.old_id] = nid;
            ++imp_cats;
        }
        for (const auto& t : ds.tags) {
            std::string nm = t.name.substr(0, 128);
            std::string desc = t.description.substr(0, 500);
            std::array<pg::PgParam, 2> p = {
                pg::PgParam::text(nm),
                desc.empty() ? pg::PgParam::null(pg::oid::Text) : pg::PgParam::text(desc),
            };
            auto nid = db.scalar(
                "INSERT INTO public.tag (name, description) VALUES ($1, $2) "
                "ON CONFLICT (name) DO UPDATE SET name = EXCLUDED.name RETURNING id", p)->as_i32();
            std::array<pg::PgParam, 2> up = {pg::PgParam::text(to_lower_ascii(nm)), pg::PgParam::i32(nid)};
            db.execute("INSERT INTO public.tag_url_name (name_key, tag_id) VALUES ($1, $2) ON CONFLICT DO NOTHING", up);
            ++imp_tags;
        }

        std::unordered_map<std::int64_t, std::int32_t> art_map;
        const std::int64_t now_ms = unix_ms_now();
        for (const auto& a : ds.articles) {
            std::string title = a.title.substr(0, 256);
            std::string body = a.body.empty() ? "\n" : a.body;
            std::string sum = a.summary.substr(0, 512);
            std::array<pg::PgParam, 5> ap = {
                pg::PgParam::uuid(owner_id), pg::PgParam::text(title), pg::PgParam::text(body),
                a.published ? pg::PgParam::i64(1) : pg::PgParam::null(pg::oid::Int8),
                pg::PgParam::i32(a.published ? 1 : 0),
            };
            auto aid = db.scalar(
                "INSERT INTO public.article (owner_id, revision, title, body, published_revision, publication_count, deleted) "
                "VALUES ($1, 1, $2, $3, $4, $5, false) RETURNING id", ap)->as_i32();
            std::array<pg::PgParam, 5> rp = {
                pg::PgParam::i32(aid), pg::PgParam::text(title), pg::PgParam::text(body),
                pg::PgParam::timestamptz_ms(now_ms),
                sum.empty() ? pg::PgParam::null(pg::oid::Text) : pg::PgParam::text(sum),
            };
            db.execute(
                "INSERT INTO public.article_revision (article_id, revision, title, body, happened_at, author_summary) "
                "VALUES ($1, 1, $2, $3, $4, $5)", rp);
            if (auto it = cat_map.find(a.old_category_id); it != cat_map.end()) {
                std::array<pg::PgParam, 2> cp = {pg::PgParam::i32(aid), pg::PgParam::i32(it->second)};
                db.execute("INSERT INTO public.article_revision_category (article_id, revision, category_id) VALUES ($1, 1, $2) ON CONFLICT DO NOTHING", cp);
            }
            if (a.published) {
                std::array<pg::PgParam, 2> pp = {pg::PgParam::i32(aid), pg::PgParam::timestamptz_ms(now_ms)};
                db.execute("INSERT INTO public.article_publication (article_id, revision, publication_no, published_at) VALUES ($1, 1, 1, $2)", pp);
                std::array<pg::PgParam, 1> wp = {pg::PgParam::i32(aid)};
                db.execute("INSERT INTO public.comment_public_write (article_id) VALUES ($1) ON CONFLICT DO NOTHING", wp);
            }
            art_map[a.old_id] = aid;
            ++imp_arts;
        }

        for (const auto& cm : ds.comments) {
            auto it = art_map.find(cm.old_article_id);
            if (it == art_map.end()) continue;
            std::string body = cm.body.substr(0, 12000);
            std::string dn = cm.display_name.empty() ? "LegacyReader" : cm.display_name.substr(0, 128);
            std::array<pg::PgParam, 5> cp = {
                pg::PgParam::i32(it->second),
                pg::PgParam::i16(cm.approved ? 1 : 0),
                pg::PgParam::text(body),
                pg::PgParam::text(dn),
                pg::PgParam::timestamptz_ms(now_ms),
            };
            db.execute(
                "INSERT INTO public.comment (article_id, id, parent_id, root_id, parent_depth, reply_to_id, depth, "
                "moderation_status, deleted, body, author_mode, display_name, display_language, created_at) "
                "SELECT $1, cid, NULL, cid, NULL, NULL, 0, $2, false, $3, 4, $4, 'zh-CN', $5 "
                "FROM (SELECT nextval(pg_get_serial_sequence('public.comment', 'id')) AS cid) s", cp);
            ++imp_comms;
        }
        tx.commit();
    }

    json::Object out;
    out.emplace_back("sourceKind", std::string(kind));
    out.emplace_back("dryRun", dry_run);
    out.emplace_back("discoveredCategories", static_cast<std::int64_t>(ds.categories.size()));
    out.emplace_back("discoveredTags", static_cast<std::int64_t>(ds.tags.size()));
    out.emplace_back("discoveredArticles", static_cast<std::int64_t>(ds.articles.size()));
    out.emplace_back("discoveredComments", static_cast<std::int64_t>(ds.comments.size()));
    out.emplace_back("importedCategories", imp_cats);
    out.emplace_back("importedTags", imp_tags);
    out.emplace_back("importedArticles", imp_arts);
    out.emplace_back("importedComments", imp_comms);
    std::cout << json::stringify(json::Value(std::move(out))) << "\n";
    return 0;
}

} // namespace fsus::cli
