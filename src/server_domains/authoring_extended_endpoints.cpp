module fsus.server.domains;

import std;
import fsus.types;
import fsus.sys;
import fsus.crypto;
import fsus.json;
import fsus.zip;
import fsus.markdown;
import fsus.aeds;
import fsus.contracts;
import fsus.pg;
import fsus.http;
import fsus.server.context;

namespace fsus::server {

namespace {

[[nodiscard]] Uuid make_uuid_v4() {
    Uuid u{};
    crypto::fill_random(u.bytes);
    u.bytes[6] = static_cast<std::uint8_t>((u.bytes[6] & 0x0Fu) | 0x40u);
    u.bytes[8] = static_cast<std::uint8_t>((u.bytes[8] & 0x3Fu) | 0x80u);
    return u;
}

[[nodiscard]] std::optional<std::int64_t> parse_i64(std::string_view sv) noexcept {
    if (sv.empty() || sv.size() > 19) return std::nullopt;
    std::int64_t v = 0;
    auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), v);
    if (ec != std::errc{} || ptr != sv.data() + sv.size()) return std::nullopt;
    return v;
}

[[nodiscard]] std::optional<std::int32_t> parse_i32(std::string_view sv) noexcept {
    if (sv.empty() || sv.size() > 10) return std::nullopt;
    std::int32_t v = 0;
    auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), v);
    if (ec != std::errc{} || ptr != sv.data() + sv.size()) return std::nullopt;
    return v;
}

[[nodiscard]] std::string escape_like(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (char c : s) {
        if (c == '\\' || c == '%' || c == '_') out.push_back('\\');
        out.push_back(c);
    }
    return out;
}

[[nodiscard]] std::string normalize_key(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        if (c >= 'A' && c <= 'Z') out.push_back(static_cast<char>(c - 'A' + 'a'));
        else if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            if (!out.empty() && out.back() != ' ') out.push_back(' ');
        } else {
            out.push_back(static_cast<char>(c));
        }
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

[[nodiscard]] std::vector<std::uint8_t> str_bytes(std::string_view s) {
    return std::vector<std::uint8_t>(reinterpret_cast<const std::uint8_t*>(s.data()),
                                     reinterpret_cast<const std::uint8_t*>(s.data()) + s.size());
}

[[nodiscard]] Uuid get_recovery_site_id(pg::PgConnection& db) {
    auto c = db.scalar("SELECT site_id FROM public.authoring_recovery_site WHERE singleton");
    return c ? c->as_uuid() : make_uuid_v4();
}

void copy_rev_meta_ext(pg::PgConnection& db, std::int32_t article_id, std::int64_t from_rev, std::int64_t to_rev) {
    std::array<pg::PgParam, 3> p = {
        pg::PgParam::i32(article_id), pg::PgParam::i64(from_rev), pg::PgParam::i64(to_rev),
    };
    db.execute(
        "UPDATE public.article_revision dst SET author_summary = src.author_summary "
        "FROM public.article_revision src "
        "WHERE src.article_id = $1 AND src.revision = $2 AND dst.article_id = $1 AND dst.revision = $3", p);
    db.execute(
        "INSERT INTO public.article_revision_category (article_id, revision, category_id) "
        "SELECT $1, $3, category_id FROM public.article_revision_category WHERE article_id = $1 AND revision = $2", p);
    db.execute(
        "INSERT INTO public.article_revision_tag (article_id, revision, tag_id) "
        "SELECT $1, $3, tag_id FROM public.article_revision_tag WHERE article_id = $1 AND revision = $2", p);
    db.execute(
        "INSERT INTO public.article_revision_rights "
        "(article_id, revision, enabled, license_type, copyright_holder, copyright_year, rights_statement, "
        " attribution_template, copy_policy, max_excerpt_chars, allow_code_copy, show_public_badge, proof_binding_enabled) "
        "SELECT $1, $3, enabled, license_type, copyright_holder, copyright_year, rights_statement, "
        "       attribution_template, copy_policy, max_excerpt_chars, allow_code_copy, show_public_badge, proof_binding_enabled "
        "FROM public.article_revision_rights WHERE article_id = $1 AND revision = $2", p);
    db.execute(
        "INSERT INTO public.article_revision_media (article_id, revision, asset_id) "
        "SELECT $1, $3, asset_id FROM public.article_revision_media WHERE article_id = $1 AND revision = $2", p);
    db.execute(
        "INSERT INTO public.article_revision_cover (article_id, revision, asset_id) "
        "SELECT $1, $3, asset_id FROM public.article_revision_cover WHERE article_id = $1 AND revision = $2", p);
}

void validate_workspace_pane(std::int32_t active, const std::vector<std::int32_t>& tabs, std::unordered_set<std::int32_t>& seen) {
    bool preview = false;
    bool has_active = (active == 0);
    for (std::int32_t t : tabs) {
        if (t == 0 || t == std::numeric_limits<std::int32_t>::min()) {
            throw BusinessError(Rejection::Invalid, "Invalid workspace tab id.");
        }
        std::int32_t mag = t < 0 ? -t : t;
        if (!seen.insert(mag).second || (preview && t < 0)) {
            throw BusinessError(Rejection::Invalid, "Duplicate or invalid workspace tab.");
        }
        if (t < 0) preview = true;
        if (active == mag) has_active = true;
    }
    if (!has_active) throw BusinessError(Rejection::Invalid, "Active workspace tab must exist in tab list.");
}

// =============================================================================
// Canvas Wire & Persistence Helpers (Bit-Exact V2 Wire.Canvas.cs)
// =============================================================================
struct CanvasNodeModel {
    Uuid id{};
    std::int32_t kind = 0; // 0=Article, 1=Heading, 2=Block, 3=Note, 4=Group
    std::int32_t x = 0;
    std::int32_t y = 0;
    std::int32_t width = 240;
    std::int32_t height = 140;
    std::optional<std::int32_t> article_id;
    std::string anchor;
    std::optional<std::int64_t> pinned_revision;
    std::string text; // note (kind=3) or label (kind=4)
    std::vector<Uuid> member_ids;
};

struct CanvasEdgeModel {
    Uuid id{};
    std::int32_t kind = 0; // 0=Informal, 1=ExplicitReference
    Uuid source_node_id{};
    Uuid target_node_id{};
    std::int32_t sort_order = 0;
    std::optional<std::string> label;
};

void write_canvas_node(wire::Writer& w, const CanvasNodeModel& n) {
    w.uuid(n.id).i32(n.kind).i32(n.x).i32(n.y).i32(n.width).i32(n.height);
    if (n.kind <= 2) {
        w.i32(n.article_id.value_or(0));
        if (n.kind != 0) w.text(n.anchor, wire::limits::CanvasGraphAnchorBytes);
        w.i64(n.pinned_revision.value_or(0));
    } else if (n.kind == 3) {
        w.text(n.text, wire::limits::CanvasGraphNoteBytes);
    } else if (n.kind == 4) {
        w.text(n.text, wire::limits::CanvasGraphLabelBytes);
        w.i32(static_cast<std::int32_t>(n.member_ids.size()));
        for (const auto& m : n.member_ids) w.uuid(m);
    }
}

CanvasNodeModel read_canvas_node(wire::Reader& r) {
    CanvasNodeModel n;
    n.id = r.uuid();
    n.kind = r.i32();
    n.x = r.i32();
    n.y = r.i32();
    n.width = r.i32();
    n.height = r.i32();
    if (n.kind < 0 || n.kind > 4) throw ProtocolError("Invalid canvas node kind.");
    if (n.kind <= 2) {
        n.article_id = r.i32();
        if (n.kind != 0) n.anchor = r.text(wire::limits::CanvasGraphAnchorBytes);
        std::int64_t pr = r.i64();
        if (pr > 0) n.pinned_revision = pr;
    } else if (n.kind == 3) {
        n.text = r.text(wire::limits::CanvasGraphNoteBytes);
    } else {
        n.text = r.text(wire::limits::CanvasGraphLabelBytes);
        std::int32_t mc = r.i32();
        if (mc < 0 || mc > 1000) throw ProtocolError("Invalid canvas group member count.");
        n.member_ids.reserve(static_cast<std::size_t>(mc));
        for (std::int32_t i = 0; i < mc; ++i) n.member_ids.push_back(r.uuid());
    }
    return n;
}

void write_canvas_edge(wire::Writer& w, const CanvasEdgeModel& e) {
    w.uuid(e.id).i32(e.kind).uuid(e.source_node_id).uuid(e.target_node_id).i32(e.sort_order);
    w.boolean(e.label.has_value());
    if (e.label.has_value()) w.text(*e.label, wire::limits::CanvasGraphLabelBytes);
}

CanvasEdgeModel read_canvas_edge(wire::Reader& r) {
    CanvasEdgeModel e;
    e.id = r.uuid();
    e.kind = r.i32();
    e.source_node_id = r.uuid();
    e.target_node_id = r.uuid();
    e.sort_order = r.i32();
    if (r.boolean()) e.label = r.text(wire::limits::CanvasGraphLabelBytes);
    return e;
}

void write_canvas_receipt(
    wire::Writer& w,
    Uuid id,
    std::int64_t rev,
    std::string_view title,
    std::int32_t vx,
    std::int32_t vy,
    std::int32_t vzoom,
    bool deleted,
    std::int32_t node_count,
    std::int32_t edge_count,
    std::int64_t touched_ms) {
    w.uuid(id).i64(rev).text(title, wire::limits::TitleBytes)
     .i32(vx).i32(vy).i32(vzoom)
     .boolean(deleted).i32(node_count).i32(edge_count).i64(touched_ms);
}

[[nodiscard]] std::string format_uuid_array_sql(std::span<const Uuid> ids) {
    std::string s = "{";
    for (std::size_t i = 0; i < ids.size(); ++i) {
        if (i > 0) s.push_back(',');
        s += ids[i].to_string();
    }
    s.push_back('}');
    return s;
}

[[nodiscard]] std::vector<Uuid> parse_uuid_array_text(std::string_view sv) {
    std::vector<Uuid> out;
    if (sv.size() < 2 || sv.front() != '{' || sv.back() != '}') return out;
    sv.remove_prefix(1);
    sv.remove_suffix(1);
    std::size_t pos = 0;
    while (pos < sv.size()) {
        auto comma = sv.find(',', pos);
        auto part = (comma == std::string_view::npos) ? sv.substr(pos) : sv.substr(pos, comma - pos);
        if (auto u = Uuid::parse(part); u && !u->is_empty()) out.push_back(*u);
        if (comma == std::string_view::npos) break;
        pos = comma + 1;
    }
    return out;
}

[[nodiscard]] std::pair<std::vector<CanvasNodeModel>, std::vector<CanvasEdgeModel>> load_canvas_graph(
    pg::PgConnection& db, Uuid canvas_id) {
    std::array<pg::PgParam, 1> p = {pg::PgParam::uuid(canvas_id)};
    auto nrows = db.query(
        "SELECT id, kind, x, y, width, height, article_id, COALESCE(anchor, ''), pinned_revision, "
        "       COALESCE(note, ''), member_ids::text "
        "FROM public.canvas_node WHERE canvas_id = $1 ORDER BY id ASC", p);
    std::vector<CanvasNodeModel> nodes;
    nodes.reserve(nrows.row_count());
    for (const auto& r : nrows.rows) {
        CanvasNodeModel n;
        n.id = r[0].as_uuid();
        n.kind = r[1].as_i32();
        n.x = r[2].as_i32();
        n.y = r[3].as_i32();
        n.width = r[4].as_i32();
        n.height = r[5].as_i32();
        if (!r[6].is_null) n.article_id = r[6].as_i32();
        n.anchor = r[7].as_str();
        if (!r[8].is_null) n.pinned_revision = r[8].as_i64();
        n.text = r[9].as_str();
        n.member_ids = parse_uuid_array_text(r[10].as_str());
        nodes.push_back(std::move(n));
    }

    auto erows = db.query(
        "SELECT id, explicit_reference, source_node_id, target_node_id, sort_order, label "
        "FROM public.canvas_edge WHERE canvas_id = $1 ORDER BY sort_order ASC, id ASC", p);
    std::vector<CanvasEdgeModel> edges;
    edges.reserve(erows.row_count());
    for (const auto& r : erows.rows) {
        CanvasEdgeModel e;
        e.id = r[0].as_uuid();
        e.kind = r[1].as_bool() ? 1 : 0;
        e.source_node_id = r[2].as_uuid();
        e.target_node_id = r[3].as_uuid();
        e.sort_order = r[4].as_i32();
        if (!r[5].is_null) e.label = r[5].as_str();
        edges.push_back(std::move(e));
    }
    return {std::move(nodes), std::move(edges)};
}

void upsert_canvas_node(pg::PgConnection& db, Uuid canvas_id, const CanvasNodeModel& n) {
    std::array<pg::PgParam, 11> p = {
        pg::PgParam::uuid(canvas_id),
        pg::PgParam::uuid(n.id),
        pg::PgParam::i32(n.kind),
        pg::PgParam::i32(n.x),
        pg::PgParam::i32(n.y),
        pg::PgParam::i32(n.width),
        pg::PgParam::i32(n.height),
        n.article_id ? pg::PgParam::i32(*n.article_id) : pg::PgParam::null(pg::oid::Int4),
        n.anchor.empty() ? pg::PgParam::null(pg::oid::Text) : pg::PgParam::text(n.anchor),
        n.pinned_revision ? pg::PgParam::i64(*n.pinned_revision) : pg::PgParam::null(pg::oid::Int8),
        n.text.empty() ? pg::PgParam::null(pg::oid::Text) : pg::PgParam::text(n.text),
    };
    std::string mem_arr = format_uuid_array_sql(n.member_ids);
    std::array<pg::PgParam, 12> fp = {
        p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7], p[8], p[9], p[10], pg::PgParam::text(mem_arr)
    };
    db.execute(
        "INSERT INTO public.canvas_node "
        "(canvas_id, id, kind, x, y, width, height, article_id, anchor, pinned_revision, note, member_ids) "
        "VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10, $11, $12::uuid[]) "
        "ON CONFLICT (canvas_id, id) DO UPDATE SET "
        "kind = EXCLUDED.kind, x = EXCLUDED.x, y = EXCLUDED.y, width = EXCLUDED.width, height = EXCLUDED.height, "
        "article_id = EXCLUDED.article_id, anchor = EXCLUDED.anchor, pinned_revision = EXCLUDED.pinned_revision, "
        "note = EXCLUDED.note, member_ids = EXCLUDED.member_ids",
        fp);
}

void upsert_canvas_edge(pg::PgConnection& db, Uuid canvas_id, const CanvasEdgeModel& e) {
    std::array<pg::PgParam, 7> p = {
        pg::PgParam::uuid(canvas_id),
        pg::PgParam::uuid(e.id),
        pg::PgParam::uuid(e.source_node_id),
        pg::PgParam::uuid(e.target_node_id),
        pg::PgParam::boolean(e.kind == 1),
        pg::PgParam::i32(std::max(0, e.sort_order)),
        e.label ? pg::PgParam::text(*e.label) : pg::PgParam::null(pg::oid::Text),
    };
    db.execute(
        "INSERT INTO public.canvas_edge "
        "(canvas_id, id, source_node_id, target_node_id, explicit_reference, sort_order, label) "
        "VALUES ($1, $2, $3, $4, $5, $6, $7) "
        "ON CONFLICT (canvas_id, id) DO UPDATE SET "
        "source_node_id = EXCLUDED.source_node_id, target_node_id = EXCLUDED.target_node_id, "
        "explicit_reference = EXCLUDED.explicit_reference, sort_order = EXCLUDED.sort_order, label = EXCLUDED.label",
        p);
}

// Serialize full graph snapshot into binary patch payload for deterministic undo/redo
[[nodiscard]] std::vector<std::uint8_t> serialize_canvas_snapshot(
    std::string_view title, std::int32_t vx, std::int32_t vy, std::int32_t vzoom, bool deleted,
    const std::vector<CanvasNodeModel>& nodes, const std::vector<CanvasEdgeModel>& edges) {
    wire::Writer w;
    w.text(title, wire::limits::TitleBytes).i32(vx).i32(vy).i32(vzoom).boolean(deleted);
    w.i32(static_cast<std::int32_t>(nodes.size()));
    for (const auto& n : nodes) write_canvas_node(w, n);
    w.i32(static_cast<std::int32_t>(edges.size()));
    for (const auto& e : edges) write_canvas_edge(w, e);
    auto raw = w.written();
    return std::vector<std::uint8_t>(raw.begin(), raw.end());
}

void apply_canvas_snapshot(
    pg::PgConnection& db, Uuid canvas_id, std::span<const std::uint8_t> payload,
    std::string& title_out, std::int32_t& vx_out, std::int32_t& vy_out, std::int32_t& vzoom_out,
    bool& del_out, std::int32_t& ncnt_out, std::int32_t& ecnt_out) {
    wire::Reader r(payload);
    title_out = r.text(wire::limits::TitleBytes);
    vx_out = r.i32();
    vy_out = r.i32();
    vzoom_out = r.i32();
    del_out = r.boolean();
    std::int32_t nc = r.i32();
    std::vector<CanvasNodeModel> nodes;
    for (std::int32_t i = 0; i < nc; ++i) nodes.push_back(read_canvas_node(r));
    std::int32_t ec = r.i32();
    std::vector<CanvasEdgeModel> edges;
    for (std::int32_t i = 0; i < ec; ++i) edges.push_back(read_canvas_edge(r));
    r.finish();

    std::array<pg::PgParam, 1> dp = {pg::PgParam::uuid(canvas_id)};
    db.execute("DELETE FROM public.canvas_edge WHERE canvas_id = $1", dp);
    db.execute("DELETE FROM public.canvas_node WHERE canvas_id = $1", dp);
    for (const auto& n : nodes) upsert_canvas_node(db, canvas_id, n);
    for (const auto& e : edges) upsert_canvas_edge(db, canvas_id, e);
    ncnt_out = nc;
    ecnt_out = ec;
}

// =============================================================================
// Author Text Index Tokenizer (UTF-8 + UTF-16 byte/code-unit positions for author_text_posting)
// =============================================================================
struct AuthorTextToken {
    std::string term;
    std::int32_t start_u16 = 0;
    std::int32_t end_u16 = 0;
    std::int32_t start_u8 = 0;
    std::int32_t end_u8 = 0;
};

[[nodiscard]] std::vector<AuthorTextToken> tokenize_author_text(std::string_view text, std::size_t max_tokens) {
    std::vector<AuthorTextToken> out;
    std::size_t i = 0;
    std::int32_t u16_pos = 0;

    auto decode_cp = [&](std::size_t idx, std::uint32_t& cp, std::size_t& bytes, std::int32_t& u16_len) -> bool {
        if (idx >= text.size()) return false;
        unsigned char c0 = static_cast<unsigned char>(text[idx]);
        if (c0 < 0x80) { cp = c0; bytes = 1; u16_len = 1; return true; }
        if ((c0 & 0xE0) == 0xC0 && idx + 1 < text.size()) {
            cp = ((c0 & 0x1Fu) << 6) | (static_cast<unsigned char>(text[idx + 1]) & 0x3Fu);
            bytes = 2; u16_len = 1; return true;
        }
        if ((c0 & 0xF0) == 0xE0 && idx + 2 < text.size()) {
            cp = ((c0 & 0x0Fu) << 12) | ((static_cast<unsigned char>(text[idx + 1]) & 0x3Fu) << 6) |
                 (static_cast<unsigned char>(text[idx + 2]) & 0x3Fu);
            bytes = 3; u16_len = 1; return true;
        }
        if ((c0 & 0xF8) == 0xF0 && idx + 3 < text.size()) {
            cp = ((c0 & 0x07u) << 18) | ((static_cast<unsigned char>(text[idx + 1]) & 0x3Fu) << 12) |
                 ((static_cast<unsigned char>(text[idx + 2]) & 0x3Fu) << 6) |
                 (static_cast<unsigned char>(text[idx + 3]) & 0x3Fu);
            bytes = 4; u16_len = 2; return true;
        }
        cp = c0; bytes = 1; u16_len = 1; return true;
    };

    auto is_cjk = [](std::uint32_t cp) noexcept {
        return (cp >= 0x4E00 && cp <= 0x9FFF) || (cp >= 0x3400 && cp <= 0x4DBF) ||
               (cp >= 0x3040 && cp <= 0x30FF) || (cp >= 0xAC00 && cp <= 0xD7AF);
    };
    auto is_ascii_word = [](std::uint32_t cp) noexcept {
        return (cp >= '0' && cp <= '9') || (cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z') || cp == '_';
    };

    while (i < text.size() && out.size() < max_tokens) {
        std::uint32_t cp = 0;
        std::size_t b = 0;
        std::int32_t u16 = 0;
        decode_cp(i, cp, b, u16);

        if (is_cjk(cp)) {
            out.push_back(AuthorTextToken{
                std::string(text.substr(i, b)), u16_pos, u16_pos + u16,
                static_cast<std::int32_t>(i), static_cast<std::int32_t>(i + b)
            });
            i += b;
            u16_pos += u16;
            continue;
        }
        if (is_ascii_word(cp)) {
            std::size_t start_u8 = i;
            std::int32_t start_u16 = u16_pos;
            std::string term;
            while (i < text.size()) {
                std::uint32_t cp2 = 0; std::size_t b2 = 0; std::int32_t u2 = 0;
                decode_cp(i, cp2, b2, u2);
                if (!is_ascii_word(cp2)) break;
                char lc = (cp2 >= 'A' && cp2 <= 'Z') ? static_cast<char>(cp2 - 'A' + 'a') : static_cast<char>(cp2);
                if (term.size() < 128) term.push_back(lc);
                i += b2;
                u16_pos += u2;
            }
            if (!term.empty()) {
                out.push_back(AuthorTextToken{
                    std::move(term), start_u16, u16_pos,
                    static_cast<std::int32_t>(start_u8), static_cast<std::int32_t>(i)
                });
            }
            continue;
        }
        i += b;
        u16_pos += u16;
    }
    return out;
}

void index_article_author_text(
    pg::PgConnection& db,
    Uuid owner_id,
    std::int32_t article_id,
    std::int64_t revision,
    std::string_view title,
    std::string_view body,
    std::string_view summary) {
    auto t_dig = crypto::Sha256::hash(title);
    auto b_dig = crypto::Sha256::hash(body);
    auto s_dig = crypto::Sha256::hash(summary);

    std::array<pg::PgParam, 7> dp = {
        pg::PgParam::uuid(owner_id), pg::PgParam::i32(article_id), pg::PgParam::i64(revision),
        pg::PgParam::i32(3), pg::PgParam::bytea(t_dig), pg::PgParam::bytea(b_dig), pg::PgParam::bytea(s_dig),
    };
    db.execute(
        "INSERT INTO public.author_text_document "
        "(owner_id, article_id, revision, profile, title_digest, body_digest, summary_digest) "
        "VALUES ($1, $2, $3, $4, $5, $6, $7) "
        "ON CONFLICT (owner_id, article_id) DO UPDATE SET "
        "revision = EXCLUDED.revision, profile = EXCLUDED.profile, "
        "title_digest = EXCLUDED.title_digest, body_digest = EXCLUDED.body_digest, summary_digest = EXCLUDED.summary_digest",
        dp);

    std::array<pg::PgParam, 2> delp = {pg::PgParam::uuid(owner_id), pg::PgParam::i32(article_id)};
    db.execute("DELETE FROM public.author_text_posting WHERE owner_id = $1 AND article_id = $2", delp);

    auto insert_field = [&](std::int32_t field, std::string_view content, std::int32_t seg = 0) {
        auto toks = tokenize_author_text(content, 2000);
        for (std::size_t idx = 0; idx < toks.size(); ++idx) {
            const auto& tk = toks[idx];
            if (tk.term.empty() || tk.term.size() > 512) continue;
            auto tb = str_bytes(tk.term);
            std::array<pg::PgParam, 10> pp = {
                pg::PgParam::uuid(owner_id), pg::PgParam::i32(article_id), pg::PgParam::i32(field),
                pg::PgParam::i32(static_cast<std::int32_t>(idx)), pg::PgParam::bytea(tb),
                pg::PgParam::i32(tk.start_u16), pg::PgParam::i32(tk.end_u16),
                pg::PgParam::i32(tk.start_u8), pg::PgParam::i32(tk.end_u8), pg::PgParam::i32(seg),
            };
            db.execute(
                "INSERT INTO public.author_text_posting "
                "(owner_id, article_id, field, ordinal, term, start_u16, end_u16, start_u8, end_u8, segment) "
                "VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10) ON CONFLICT DO NOTHING",
                pp);
        }
    };

    insert_field(1, title, 0);
    insert_field(2, body, 0);
    if (!summary.empty()) insert_field(3, summary, 0);

    // Extract markdown headings into field=4
    auto analyzed = markdown::analyze_markdown(body, false);
    std::int32_t ord4 = 0;
    for (std::size_t hi = 0; hi < analyzed.headings.size() && ord4 < 2000; ++hi) {
        auto htoks = tokenize_author_text(analyzed.headings[hi].text, 64);
        for (const auto& tk : htoks) {
            if (tk.term.empty() || tk.term.size() > 512) continue;
            auto tb = str_bytes(tk.term);
            std::array<pg::PgParam, 10> pp = {
                pg::PgParam::uuid(owner_id), pg::PgParam::i32(article_id), pg::PgParam::i32(4),
                pg::PgParam::i32(ord4++), pg::PgParam::bytea(tb),
                pg::PgParam::i32(tk.start_u16), pg::PgParam::i32(tk.end_u16),
                pg::PgParam::i32(tk.start_u8), pg::PgParam::i32(tk.end_u8),
                pg::PgParam::i32(static_cast<std::int32_t>(hi + 1)),
            };
            db.execute(
                "INSERT INTO public.author_text_posting "
                "(owner_id, article_id, field, ordinal, term, start_u16, end_u16, start_u8, end_u8, segment) "
                "VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10) ON CONFLICT DO NOTHING",
                pp);
        }
    }
}

void ensure_property_schema(pg::PgConnection& db, Uuid owner_id) {
    std::array<pg::PgParam, 1> p = {pg::PgParam::uuid(owner_id)};
    db.execute("INSERT INTO public.property_schema (owner_id, revision) VALUES ($1, 0) ON CONFLICT DO NOTHING", p);
}

[[nodiscard]] std::int64_t bump_property_schema(pg::PgConnection& db, Uuid owner_id) {
    ensure_property_schema(db, owner_id);
    std::array<pg::PgParam, 1> p = {pg::PgParam::uuid(owner_id)};
    auto c = db.scalar("UPDATE public.property_schema SET revision = revision + 1 WHERE owner_id = $1 RETURNING revision", p);
    return c ? c->as_i64() : 1;
}

} // namespace

void run_author_text_rebuild_tick(ServerRuntimeContext& runtime) {
    try {
        auto conn = runtime.pool.acquire(pg::DbClass::Background);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            // 1. Index up to 8 stale or missing articles per tick
            auto stale = db.query(
                "SELECT a.owner_id, a.id, a.revision, a.title, a.body, COALESCE(ar.author_summary, '') "
                "FROM public.article a "
                "JOIN public.article_revision ar ON ar.article_id = a.id AND ar.revision = a.revision "
                "LEFT JOIN public.author_text_document d ON d.owner_id = a.owner_id AND d.article_id = a.id "
                "WHERE NOT a.deleted AND (d.revision IS NULL OR d.revision <> a.revision) "
                "LIMIT 8");
            for (const auto& r : stale.rows) {
                index_article_author_text(
                    db, r[0].as_uuid(), r[1].as_i32(), r[2].as_i64(),
                    r[3].as_str(), r[4].as_str(), r[5].as_str());
            }

            // 2. Process queued author_text_rebuild_job rows
            auto jobs = db.query(
                "DELETE FROM public.author_text_rebuild_job "
                "WHERE ctid IN ("
                "  SELECT ctid FROM public.author_text_rebuild_job "
                "  WHERE available_at <= pg_catalog.clock_timestamp() ORDER BY available_at ASC LIMIT 4 FOR UPDATE SKIP LOCKED"
                ") RETURNING owner_id, profile, definition_id");
            for (const auto& j : jobs.rows) {
                Uuid owner = j[0].as_uuid();
                std::int32_t prof = j[1].as_i32();
                Uuid def_id = j[2].as_uuid();
                if (prof == 4 && !def_id.is_empty()) {
                    std::array<pg::PgParam, 2> vp = {pg::PgParam::uuid(owner), pg::PgParam::uuid(def_id)};
                    auto vals = db.query(
                        "SELECT pv.article_id, pd.revision, pa.revision, pv.data::text "
                        "FROM public.property_value pv "
                        "JOIN public.property_definition pd ON pd.owner_id = pv.owner_id AND pd.id = pv.definition_id "
                        "JOIN public.property_article pa ON pa.article_id = pv.article_id AND pa.owner_id = pv.owner_id "
                        "WHERE pv.owner_id = $1 AND pv.definition_id = $2", vp);
                    for (const auto& v : vals.rows) {
                        std::int32_t aid = v[0].as_i32();
                        std::string raw_txt = v[3].as_str();
                        auto sdig = crypto::Sha256::hash(raw_txt);
                        std::array<pg::PgParam, 6> docp = {
                            pg::PgParam::uuid(owner), pg::PgParam::uuid(def_id), pg::PgParam::i32(aid),
                            pg::PgParam::i64(v[1].as_i64()), pg::PgParam::i64(v[2].as_i64()), pg::PgParam::bytea(sdig),
                        };
                        db.execute(
                            "INSERT INTO public.author_text_property_document "
                            "(owner_id, definition_id, article_id, definition_revision, value_revision, source_digest) "
                            "VALUES ($1, $2, $3, $4, $5, $6) "
                            "ON CONFLICT (owner_id, definition_id, article_id) DO UPDATE SET "
                            "definition_revision = EXCLUDED.definition_revision, value_revision = EXCLUDED.value_revision, "
                            "source_digest = EXCLUDED.source_digest", docp);
                        std::array<pg::PgParam, 3> dp = {pg::PgParam::uuid(owner), pg::PgParam::uuid(def_id), pg::PgParam::i32(aid)};
                        db.execute("DELETE FROM public.author_text_property_posting WHERE owner_id = $1 AND definition_id = $2 AND article_id = $3", dp);
                        auto toks = tokenize_author_text(raw_txt, 512);
                        for (std::size_t ti = 0; ti < toks.size(); ++ti) {
                            auto tb = str_bytes(toks[ti].term);
                            if (toks[ti].end_u16 > 16384 || toks[ti].end_u8 > 65536) break;
                            std::array<pg::PgParam, 9> pp = {
                                pg::PgParam::uuid(owner), pg::PgParam::uuid(def_id), pg::PgParam::i32(aid),
                                pg::PgParam::i32(static_cast<std::int32_t>(ti)), pg::PgParam::bytea(tb),
                                pg::PgParam::i32(toks[ti].start_u16), pg::PgParam::i32(toks[ti].end_u16),
                                pg::PgParam::i32(toks[ti].start_u8), pg::PgParam::i32(toks[ti].end_u8),
                            };
                            db.execute(
                                "INSERT INTO public.author_text_property_posting "
                                "(owner_id, definition_id, article_id, ordinal, term, start_u16, end_u16, start_u8, end_u8) "
                                "VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9) ON CONFLICT DO NOTHING", pp);
                        }
                    }
                }
            }
        });
    } catch (...) {}
}

void map_authoring_extended_endpoints(http::Router& router, ServerRuntimeContext& runtime) {
    using http::Method;
    using http::RatePolicy;

    // =========================================================================
    // 1. DraftScheduleCommand (POST /api/v2/authoring/schedule.aeds)
    // =========================================================================
    router.add(Method::Post, wire::routes::DraftScheduleCommand, [&runtime](const http::Request& req) {
        auto cmd = wire::Aeds::decode_record<wire::ArticleScheduleCommand>(
            req.require_aeds_body(wire::limits::MaxArticleScheduleFrameBytes),
            wire::limits::MaxArticleScheduleFrameBytes);
        if (cmd.id <= 0 || cmd.expected_revision <= 0 || cmd.idempotency_key.is_empty()) {
            throw BusinessError(Rejection::Invalid, "Invalid article schedule command.");
        }
        auto fp = crypto::Sha256::hash(std::format("schedule|{}|{}|{}", cmd.id, cmd.expected_revision, cmd.due_unix_ms));

        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, false);
        wire::ArticleSchedule out{};

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 2> ep = {pg::PgParam::uuid(admin.uuid), pg::PgParam::uuid(cmd.idempotency_key)};
            auto ex = db.query(
                "SELECT c.fingerprint, c.article_id, c.revision, r.due_at, r.published_revision "
                "FROM public.article_command c "
                "JOIN public.article_schedule_receipt r ON r.actor_id = c.actor_id AND r.command_id = c.command_id "
                "WHERE c.actor_id = $1 AND c.command_id = $2", ep);
            if (!ex.empty()) {
                if (!crypto::fixed_time_equals(ex[0][0].as_bytes(), fp)) {
                    throw BusinessError(Rejection::Conflict, "Idempotency key reused with different schedule.");
                }
                out = wire::ArticleSchedule{
                    ex[0][1].as_i32(), ex[0][2].as_i64(),
                    ex[0][3].is_null ? 0 : ex[0][3].as_unix_ms(), ex[0][4].as_i64()
                };
                return;
            }

            std::array<pg::PgParam, 2> lp = {pg::PgParam::i32(cmd.id), pg::PgParam::uuid(admin.uuid)};
            auto arows = db.query(
                "SELECT revision, title, body, COALESCE(published_revision, 0), deleted "
                "FROM public.article WHERE id = $1 AND owner_id = $2 FOR UPDATE", lp);
            if (arows.empty() || arows[0][4].as_bool()) throw BusinessError(Rejection::NotFound, "Draft not found.");
            std::int64_t cur_rev = arows[0][0].as_i64();
            if (cur_rev != cmd.expected_revision) throw BusinessError(Rejection::Conflict, "Draft revision changed.");
            std::int64_t pub_rev = arows[0][3].as_i64();
            std::int64_t next_rev = cur_rev + 1;

            std::array<pg::PgParam, 4> rp = {
                pg::PgParam::i32(cmd.id), pg::PgParam::i64(next_rev),
                pg::PgParam::text(arows[0][1].as_str()), pg::PgParam::text(arows[0][2].as_str()),
            };
            db.execute(
                "INSERT INTO public.article_revision (article_id, revision, title, body, happened_at) "
                "VALUES ($1, $2, $3, $4, pg_catalog.clock_timestamp())", rp);
            copy_rev_meta_ext(db, cmd.id, cur_rev, next_rev);
            std::array<pg::PgParam, 2> up = {pg::PgParam::i64(next_rev), pg::PgParam::i32(cmd.id)};
            db.execute("UPDATE public.article SET revision = $1, updated_at = pg_catalog.clock_timestamp() WHERE id = $2", up);

            std::array<pg::PgParam, 8> cp = {
                pg::PgParam::uuid(admin.uuid), pg::PgParam::uuid(cmd.idempotency_key), pg::PgParam::bytea(fp),
                pg::PgParam::i32(cmd.id), pg::PgParam::i64(next_rev),
                pg::PgParam::text(arows[0][1].as_str()), pg::PgParam::text(arows[0][2].as_str()),
                pg::PgParam::boolean(pub_rev > 0),
            };
            db.execute(
                "INSERT INTO public.article_command "
                "(actor_id, command_id, fingerprint, article_id, revision, title, body, published) "
                "VALUES ($1, $2, $3, $4, $5, $6, $7, $8)", cp);

            std::array<pg::PgParam, 4> srp = {
                pg::PgParam::uuid(admin.uuid), pg::PgParam::uuid(cmd.idempotency_key),
                cmd.due_unix_ms > 0 ? pg::PgParam::timestamptz_ms(cmd.due_unix_ms) : pg::PgParam::null(pg::oid::Timestamptz),
                pg::PgParam::i64(pub_rev),
            };
            db.execute(
                "INSERT INTO public.article_schedule_receipt (actor_id, command_id, due_at, published_revision) "
                "VALUES ($1, $2, $3, $4)", srp);

            std::array<pg::PgParam, 1> dp = {pg::PgParam::i32(cmd.id)};
            db.execute("DELETE FROM public.article_schedule WHERE article_id = $1", dp);
            if (cmd.due_unix_ms > 0) {
                std::array<pg::PgParam, 6> sp = {
                    pg::PgParam::i32(cmd.id), pg::PgParam::i64(next_rev), pg::PgParam::uuid(admin.uuid),
                    pg::PgParam::i64(admin.generation), pg::PgParam::uuid(cmd.idempotency_key),
                    pg::PgParam::timestamptz_ms(cmd.due_unix_ms),
                };
                db.execute(
                    "INSERT INTO public.article_schedule (article_id, revision, actor_id, generation, command_id, due_at) "
                    "VALUES ($1, $2, $3, $4, $5, $6)", sp);
            }
            out = wire::ArticleSchedule{cmd.id, next_rev, cmd.due_unix_ms > 0 ? cmd.due_unix_ms : 0, pub_rev};
        });

        auto resp = http::Response::aeds_owned(wire::Aeds::encode_record(out));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Command, true});

    // =========================================================================
    // 2. Canvas Workspace & Portable Bundles (11 routes)
    // =========================================================================
    router.add(Method::Post, wire::routes::CanvasCreate, [&runtime](const http::Request& req) {
        auto cmd = wire::Aeds::decode_record<wire::CanvasCreate>(req.require_aeds_body(1024), 1024);
        if (cmd.canvas_id.is_empty() || cmd.edge_id.is_empty() || cmd.host_article_id <= 0 || cmd.target_article_id <= 0) {
            throw BusinessError(Rejection::Invalid, "Invalid canvas create command.");
        }
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, false);
        wire::CanvasCreated out{cmd.canvas_id, cmd.edge_id, 1};

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 3> ap = {
                pg::PgParam::i32(cmd.host_article_id), pg::PgParam::i32(cmd.target_article_id), pg::PgParam::uuid(admin.uuid)
            };
            auto aok = db.scalar(
                "SELECT COUNT(*) FROM public.article WHERE id IN ($1, $2) AND owner_id = $3 AND NOT deleted", ap);
            if (!aok || aok->as_i64() < (cmd.host_article_id == cmd.target_article_id ? 1 : 2)) {
                throw BusinessError(Rejection::NotFound, "Referenced canvas articles not found.");
            }
            std::array<pg::PgParam, 2> cp = {pg::PgParam::uuid(cmd.canvas_id), pg::PgParam::uuid(admin.uuid)};
            db.execute(
                "INSERT INTO public.authoring_canvas "
                "(id, owner_id, revision, title, viewport_x, viewport_y, viewport_zoom, deleted, touched_at) "
                "VALUES ($1, $2, 1, 'Canvas', 0, 0, 1000, false, pg_catalog.clock_timestamp())", cp);

            CanvasNodeModel n1{make_uuid_v4(), 0, 0, 0, 260, 160, cmd.host_article_id, "", std::nullopt, "", {}};
            CanvasNodeModel n2{make_uuid_v4(), 0, 340, 0, 260, 160, cmd.target_article_id, "", std::nullopt, "", {}};
            upsert_canvas_node(db, cmd.canvas_id, n1);
            upsert_canvas_node(db, cmd.canvas_id, n2);
            CanvasEdgeModel e{cmd.edge_id, 1, n1.id, n2.id, 0, std::nullopt};
            upsert_canvas_edge(db, cmd.canvas_id, e);

            auto fp = crypto::Sha256::hash(std::format("canvas-create|{}", cmd.canvas_id.to_string()));
            std::array<pg::PgParam, 5> evp = {
                pg::PgParam::uuid(cmd.canvas_id), pg::PgParam::uuid(admin.uuid),
                pg::PgParam::uuid(cmd.edge_id), pg::PgParam::bytea(fp), pg::PgParam::text("Canvas"),
            };
            db.execute(
                "INSERT INTO public.canvas_document_event "
                "(canvas_id, revision, actor_id, command_id, command_kind, fingerprint, title, "
                " viewport_x, viewport_y, viewport_zoom, deleted, node_count, edge_count, touched_at) "
                "VALUES ($1, 1, $2, $3, 0, $4, $5, 0, 0, 1000, false, 2, 1, pg_catalog.clock_timestamp())", evp);
        });
        auto resp = http::Response::aeds_owned(wire::Aeds::encode_record(out));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Command, true});

    router.add(Method::Post, wire::routes::CanvasPreview, [&runtime](const http::Request& req) {
        auto cmd = wire::Aeds::decode_record<wire::CanvasPreview>(req.require_aeds_body(1024), 1024);
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, false);
        wire::CanvasLinkPlan plan{};

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 3> p = {
                pg::PgParam::uuid(cmd.canvas_id), pg::PgParam::uuid(cmd.edge_id), pg::PgParam::uuid(admin.uuid)
            };
            auto rows = db.query(
                "SELECT c.revision, sn.article_id, tn.article_id "
                "FROM public.authoring_canvas c "
                "JOIN public.canvas_edge e ON e.canvas_id = c.id AND e.id = $2 "
                "JOIN public.canvas_node sn ON sn.canvas_id = c.id AND sn.id = e.source_node_id "
                "JOIN public.canvas_node tn ON tn.canvas_id = c.id AND tn.id = e.target_node_id "
                "WHERE c.id = $1 AND c.owner_id = $3 AND NOT c.deleted", p);
            if (rows.empty() || rows[0][1].is_null || rows[0][2].is_null) {
                throw BusinessError(Rejection::NotFound, "Canvas edge or linked articles not found.");
            }
            if (rows[0][0].as_i64() != cmd.canvas_revision) {
                throw BusinessError(Rejection::Conflict, "Canvas revision changed.");
            }
            std::int32_t host_id = rows[0][1].as_i32();
            std::int32_t target_id = rows[0][2].as_i32();

            std::array<pg::PgParam, 2> hp = {pg::PgParam::i32(host_id), pg::PgParam::uuid(admin.uuid)};
            auto hrows = db.query("SELECT revision, body FROM public.article WHERE id = $1 AND owner_id = $2 AND NOT deleted", hp);
            std::array<pg::PgParam, 2> tp = {pg::PgParam::i32(target_id), pg::PgParam::uuid(admin.uuid)};
            auto trows = db.query("SELECT revision, title FROM public.article WHERE id = $1 AND owner_id = $2 AND NOT deleted", tp);
            if (hrows.empty() || trows.empty()) throw BusinessError(Rejection::NotFound, "Article not found.");
            if (hrows[0][0].as_i64() != cmd.host_revision || trows[0][0].as_i64() != cmd.target_revision) {
                throw BusinessError(Rejection::Conflict, "Article revision changed.");
            }
            std::string host_body = hrows[0][1].as_str();
            if (cmd.source_offset < 0 || static_cast<std::size_t>(cmd.source_offset) > host_body.size()) {
                throw BusinessError(Rejection::Invalid, "Invalid insertion offset.");
            }
            std::string inserted = std::format("[{}](/article/{})", trows[0][1].as_str(), target_id);
            auto ins_dig = crypto::Sha256::hash(inserted);
            Uuid plan_id = make_uuid_v4();
            const std::int64_t exp_ms = unix_ms_now() + 5 * 60 * 1000LL;

            std::array<pg::PgParam, 11> ip = {
                pg::PgParam::uuid(plan_id), pg::PgParam::uuid(cmd.canvas_id), pg::PgParam::uuid(cmd.edge_id),
                pg::PgParam::i64(cmd.canvas_revision), pg::PgParam::i64(cmd.host_revision), pg::PgParam::i64(cmd.target_revision),
                pg::PgParam::i32(cmd.source_offset), pg::PgParam::bytea(ins_dig),
                pg::PgParam::bytea(admin.token_sha256), pg::PgParam::i64(admin.generation),
                pg::PgParam::timestamptz_ms(exp_ms),
            };
            db.execute(
                "INSERT INTO public.canvas_link_plan "
                "(id, canvas_id, edge_id, canvas_revision, host_revision, target_revision, source_offset, "
                " insert_digest, session_digest, session_generation, expires_at) "
                "VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10, $11)", ip);

            plan = wire::CanvasLinkPlan{
                plan_id, cmd.canvas_revision, host_id, cmd.host_revision, target_id, cmd.target_revision,
                cmd.source_offset, std::move(inserted), exp_ms / 1000
            };
        });
        auto resp = http::Response::aeds_owned(wire::Aeds::encode_record(plan));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Command, true});

    router.add(Method::Post, wire::routes::CanvasConfirm, [&runtime](const http::Request& req) {
        auto cmd = wire::Aeds::decode_record<wire::CanvasConfirm>(req.require_aeds_body(256), 256);
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, false);
        wire::CanvasLinked out{};

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 3> p = {
                pg::PgParam::uuid(cmd.plan_id), pg::PgParam::bytea(admin.token_sha256), pg::PgParam::i64(admin.generation)
            };
            auto rows = db.query(
                "SELECT p.canvas_id, p.edge_id, p.canvas_revision, p.host_revision, p.target_revision, "
                "       p.source_offset, p.applied_article_id, p.applied_revision, p.applied_canvas_revision, "
                "       sn.article_id, tn.article_id "
                "FROM public.canvas_link_plan p "
                "JOIN public.canvas_edge e ON e.canvas_id = p.canvas_id AND e.id = p.edge_id "
                "JOIN public.canvas_node sn ON sn.canvas_id = p.canvas_id AND sn.id = e.source_node_id "
                "JOIN public.canvas_node tn ON tn.canvas_id = p.canvas_id AND tn.id = e.target_node_id "
                "WHERE p.id = $1 AND p.session_digest = $2 AND p.session_generation = $3 "
                "  AND p.expires_at > pg_catalog.clock_timestamp() FOR UPDATE OF p", p);
            if (rows.empty()) throw BusinessError(Rejection::Unauthorized, "Canvas link plan expired or invalid.");
            if (!rows[0][6].is_null) {
                out = wire::CanvasLinked{cmd.plan_id, rows[0][6].as_i32(), rows[0][7].as_i64(), rows[0][8].as_i64()};
                return;
            }
            Uuid cid = rows[0][0].as_uuid();
            std::int64_t crev = rows[0][2].as_i64();
            std::int64_t hrev = rows[0][3].as_i64();
            std::int32_t off = rows[0][5].as_i32();
            std::int32_t host_id = rows[0][9].as_i32();
            std::int32_t target_id = rows[0][10].as_i32();

            std::array<pg::PgParam, 2> hp = {pg::PgParam::i32(host_id), pg::PgParam::uuid(admin.uuid)};
            auto hrows = db.query("SELECT revision, title, body FROM public.article WHERE id = $1 AND owner_id = $2 FOR UPDATE", hp);
            std::array<pg::PgParam, 2> tp = {pg::PgParam::i32(target_id), pg::PgParam::uuid(admin.uuid)};
            auto trows = db.query("SELECT title FROM public.article WHERE id = $1 AND owner_id = $2", tp);
            if (hrows.empty() || trows.empty() || hrows[0][0].as_i64() != hrev) {
                throw BusinessError(Rejection::Conflict, "Host article changed before canvas link confirm.");
            }
            std::string body = hrows[0][2].as_str();
            std::string link = std::format("[{}](/article/{})", trows[0][0].as_str(), target_id);
            body.insert(std::min<std::size_t>(static_cast<std::size_t>(off), body.size()), link);
            std::int64_t next_rev = hrev + 1;

            std::array<pg::PgParam, 4> rp = {
                pg::PgParam::i32(host_id), pg::PgParam::i64(next_rev),
                pg::PgParam::text(hrows[0][1].as_str()), pg::PgParam::text(body),
            };
            db.execute("INSERT INTO public.article_revision (article_id, revision, title, body, happened_at) VALUES ($1, $2, $3, $4, pg_catalog.clock_timestamp())", rp);
            copy_rev_meta_ext(db, host_id, hrev, next_rev);
            db.execute("UPDATE public.article SET revision = $2, body = $4, updated_at = pg_catalog.clock_timestamp() WHERE id = $1", rp);

            std::array<pg::PgParam, 1> cp2 = {pg::PgParam::uuid(cid)};
            auto nc = db.scalar("UPDATE public.authoring_canvas SET revision = revision + 1, touched_at = pg_catalog.clock_timestamp() WHERE id = $1 RETURNING revision", cp2);
            std::int64_t next_crev = nc ? nc->as_i64() : (crev + 1);

            std::array<pg::PgParam, 4> up = {
                pg::PgParam::i32(host_id), pg::PgParam::i64(next_rev), pg::PgParam::i64(next_crev), pg::PgParam::uuid(cmd.plan_id)
            };
            db.execute(
                "UPDATE public.canvas_link_plan SET applied_article_id = $1, applied_revision = $2, applied_canvas_revision = $3 WHERE id = $4",
                up);
            out = wire::CanvasLinked{cmd.plan_id, host_id, next_rev, next_crev};
        });
        auto resp = http::Response::aeds_owned(wire::Aeds::encode_record(out));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Command, true});

    router.add(Method::Post, wire::routes::CanvasGraphWrite, [&runtime](const http::Request& req) {
        auto body = req.require_aeds_body(wire::limits::CanvasGraphCommandBytes);
        wire::Reader r(wire::Aeds::decode(body, wire::FrameType::CanvasGraphCommand));
        Uuid canvas_id = r.uuid();
        Uuid command_id = r.uuid();
        std::int64_t expected_rev = r.i64();
        std::int32_t action = r.i32(); // 0=Create, 1=Edit, 2=Delete, 3=Undo, 4=Redo

        std::optional<std::string> new_title;
        std::optional<std::array<std::int32_t, 3>> new_vp;
        struct Change {
            std::int32_t kind = 0; // 0=PutNode, 1=DropNode, 2=PutEdge, 3=DropEdge
            CanvasNodeModel node{};
            Uuid drop_id{};
            CanvasEdgeModel edge{};
        };
        std::vector<Change> changes;
        if (action == 0 || action == 1) {
            if (r.boolean()) new_title = r.text(wire::limits::TitleBytes);
            if (r.boolean()) new_vp = std::array<std::int32_t, 3>{r.i32(), r.i32(), r.i32()};
            std::int32_t cc = r.i32();
            if (cc < 0 || cc > 4096) throw ProtocolError("Invalid canvas change count.");
            changes.reserve(static_cast<std::size_t>(cc));
            for (std::int32_t i = 0; i < cc; ++i) {
                Change ch;
                ch.kind = r.i32();
                if (ch.kind == 0) ch.node = read_canvas_node(r);
                else if (ch.kind == 1 || ch.kind == 3) ch.drop_id = r.uuid();
                else if (ch.kind == 2) ch.edge = read_canvas_edge(r);
                else throw ProtocolError("Unknown canvas change kind.");
                changes.push_back(std::move(ch));
            }
        }
        r.finish();

        auto fp = crypto::Sha256::hash(body);
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, false);

        wire::Writer out_w;
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 2> ep = {pg::PgParam::uuid(canvas_id), pg::PgParam::uuid(command_id)};
            auto ex = db.query(
                "SELECT fingerprint, revision, title, viewport_x, viewport_y, viewport_zoom, deleted, node_count, edge_count, touched_at "
                "FROM public.canvas_document_event WHERE canvas_id = $1 AND command_id = $2", ep);
            if (!ex.empty()) {
                if (!crypto::fixed_time_equals(ex[0][0].as_bytes(), fp)) {
                    throw BusinessError(Rejection::Conflict, "Canvas command id reused with different payload.");
                }
                write_canvas_receipt(out_w, canvas_id, ex[0][1].as_i64(), ex[0][2].as_str(),
                    ex[0][3].as_i32(), ex[0][4].as_i32(), ex[0][5].as_i32(),
                    ex[0][6].as_bool(), ex[0][7].as_i32(), ex[0][8].as_i32(), ex[0][9].as_unix_ms());
                return;
            }

            std::string title = new_title.value_or("Untitled Canvas");
            std::int32_t vx = new_vp ? (*new_vp)[0] : 0;
            std::int32_t vy = new_vp ? (*new_vp)[1] : 0;
            std::int32_t vz = new_vp ? std::clamp((*new_vp)[2], 100, 4000) : 1000;
            bool deleted = false;
            std::int64_t next_rev = 1;
            std::int32_t ncnt = 0;
            std::int32_t ecnt = 0;
            std::vector<std::uint8_t> before_snap;

            if (action == 0) {
                if (expected_rev != 0) throw BusinessError(Rejection::Invalid, "Create canvas requires expectedRevision=0.");
                std::array<pg::PgParam, 6> cp = {
                    pg::PgParam::uuid(canvas_id), pg::PgParam::uuid(admin.uuid), pg::PgParam::text(title),
                    pg::PgParam::i32(vx), pg::PgParam::i32(vy), pg::PgParam::i32(vz),
                };
                db.execute(
                    "INSERT INTO public.authoring_canvas "
                    "(id, owner_id, revision, title, viewport_x, viewport_y, viewport_zoom, deleted, touched_at) "
                    "VALUES ($1, $2, 1, $3, $4, $5, $6, false, pg_catalog.clock_timestamp())", cp);
                for (const auto& ch : changes) {
                    if (ch.kind == 0) upsert_canvas_node(db, canvas_id, ch.node);
                    else if (ch.kind == 2) upsert_canvas_edge(db, canvas_id, ch.edge);
                }
            } else {
                std::array<pg::PgParam, 2> lp = {pg::PgParam::uuid(canvas_id), pg::PgParam::uuid(admin.uuid)};
                auto cur = db.query(
                    "SELECT revision, title, viewport_x, viewport_y, viewport_zoom, deleted "
                    "FROM public.authoring_canvas WHERE id = $1 AND owner_id = $2 FOR UPDATE", lp);
                if (cur.empty()) throw BusinessError(Rejection::NotFound, "Canvas not found.");
                std::int64_t cur_rev = cur[0][0].as_i64();
                if (cur_rev != expected_rev) throw BusinessError(Rejection::Conflict, "Canvas revision changed.");
                title = cur[0][1].as_str();
                vx = cur[0][2].as_i32();
                vy = cur[0][3].as_i32();
                vz = cur[0][4].as_i32();
                deleted = cur[0][5].as_bool();
                next_rev = cur_rev + 1;

                auto [cur_nodes, cur_edges] = load_canvas_graph(db, canvas_id);
                before_snap = serialize_canvas_snapshot(title, vx, vy, vz, deleted, cur_nodes, cur_edges);

                if (action == 1) {
                    if (new_title) title = *new_title;
                    if (new_vp) { vx = (*new_vp)[0]; vy = (*new_vp)[1]; vz = std::clamp((*new_vp)[2], 100, 4000); }
                    for (const auto& ch : changes) {
                        if (ch.kind == 0) upsert_canvas_node(db, canvas_id, ch.node);
                        else if (ch.kind == 1) {
                            std::array<pg::PgParam, 2> dp = {pg::PgParam::uuid(canvas_id), pg::PgParam::uuid(ch.drop_id)};
                            db.execute("DELETE FROM public.canvas_edge WHERE canvas_id = $1 AND (source_node_id = $2 OR target_node_id = $2)", dp);
                            db.execute("DELETE FROM public.canvas_node WHERE canvas_id = $1 AND id = $2", dp);
                        } else if (ch.kind == 2) upsert_canvas_edge(db, canvas_id, ch.edge);
                        else if (ch.kind == 3) {
                            std::array<pg::PgParam, 2> dp = {pg::PgParam::uuid(canvas_id), pg::PgParam::uuid(ch.drop_id)};
                            db.execute("DELETE FROM public.canvas_edge WHERE canvas_id = $1 AND id = $2", dp);
                        }
                    }
                } else if (action == 2) {
                    deleted = true;
                } else if (action == 3 || action == 4) {
                    const bool want_undone = (action == 4);
                    std::array<pg::PgParam, 2> hp = {pg::PgParam::uuid(canvas_id), pg::PgParam::boolean(want_undone)};
                    auto prows = db.query(
                        want_undone
                            ? "SELECT edit_revision, payload FROM public.canvas_history_patch WHERE canvas_id = $1 AND undone = $2 ORDER BY moved_at_revision DESC LIMIT 1 FOR UPDATE"
                            : "SELECT edit_revision, payload FROM public.canvas_history_patch WHERE canvas_id = $1 AND undone = $2 ORDER BY edit_revision DESC LIMIT 1 FOR UPDATE",
                        hp);
                    if (prows.empty()) throw BusinessError(Rejection::Conflict, "No canvas history entry available.");
                    auto target_edit_rev = prows[0][0].as_i64();
                    auto snap_bytes = prows[0][1].as_bytes();
                    apply_canvas_snapshot(db, canvas_id, snap_bytes, title, vx, vy, vz, deleted, ncnt, ecnt);
                    // Swap patch payload with previous state so redo/undo toggles cleanly
                    auto bdig = crypto::Sha256::hash(before_snap);
                    std::array<pg::PgParam, 5> upp = {
                        pg::PgParam::uuid(canvas_id), pg::PgParam::i64(target_edit_rev),
                        pg::PgParam::boolean(!want_undone), pg::PgParam::bytea(before_snap), pg::PgParam::bytea(bdig),
                    };
                    db.execute(
                        "UPDATE public.canvas_history_patch SET undone = $3, payload = $4, digest = $5 "
                        "WHERE canvas_id = $1 AND edit_revision = $2", upp);
                }

                std::array<pg::PgParam, 7> up = {
                    pg::PgParam::uuid(canvas_id), pg::PgParam::i64(next_rev), pg::PgParam::text(title),
                    pg::PgParam::i32(vx), pg::PgParam::i32(vy), pg::PgParam::i32(vz), pg::PgParam::boolean(deleted),
                };
                db.execute(
                    "UPDATE public.authoring_canvas SET revision = $2, title = $3, viewport_x = $4, viewport_y = $5, "
                    "viewport_zoom = $6, deleted = $7, touched_at = pg_catalog.clock_timestamp() WHERE id = $1", up);
            }

            std::array<pg::PgParam, 1> cntp = {pg::PgParam::uuid(canvas_id)};
            ncnt = db.scalar("SELECT COUNT(*)::int FROM public.canvas_node WHERE canvas_id = $1", cntp)->as_i32();
            ecnt = db.scalar("SELECT COUNT(*)::int FROM public.canvas_edge WHERE canvas_id = $1", cntp)->as_i32();

            std::array<pg::PgParam, 13> evp = {
                pg::PgParam::uuid(canvas_id), pg::PgParam::i64(next_rev), pg::PgParam::uuid(admin.uuid),
                pg::PgParam::uuid(command_id), pg::PgParam::i32(action), pg::PgParam::bytea(fp),
                pg::PgParam::text(title), pg::PgParam::i32(vx), pg::PgParam::i32(vy), pg::PgParam::i32(vz),
                pg::PgParam::boolean(deleted), pg::PgParam::i32(ncnt), pg::PgParam::i32(ecnt),
            };
            auto ts = db.scalar(
                "INSERT INTO public.canvas_document_event "
                "(canvas_id, revision, actor_id, command_id, command_kind, fingerprint, title, "
                " viewport_x, viewport_y, viewport_zoom, deleted, node_count, edge_count, touched_at) "
                "VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10, $11, $12, $13, pg_catalog.clock_timestamp()) RETURNING touched_at",
                evp);

            if (action == 1 && !before_snap.empty()) {
                auto bdig = crypto::Sha256::hash(before_snap);
                std::array<pg::PgParam, 5> pp = {
                    pg::PgParam::uuid(canvas_id), pg::PgParam::i64(next_rev), pg::PgParam::i64(next_rev),
                    pg::PgParam::bytea(before_snap), pg::PgParam::bytea(bdig),
                };
                db.execute("DELETE FROM public.canvas_history_patch WHERE canvas_id = $1 AND undone", cntp);
                db.execute(
                    "INSERT INTO public.canvas_history_patch (canvas_id, edit_revision, undone, moved_at_revision, payload, digest) "
                    "VALUES ($1, $2, false, $3, $4, $5)", pp);
            }

            write_canvas_receipt(out_w, canvas_id, next_rev, title, vx, vy, vz, deleted, ncnt, ecnt,
                                 ts ? ts->as_unix_ms() : unix_ms_now());
        });

        auto resp = http::Response::aeds_owned(wire::Aeds::encode(wire::FrameType::CanvasGraphReceipt, out_w.written()));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Command, true});

    router.add(Method::Get, wire::routes::CanvasGraphList, [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        std::array<pg::PgParam, 1> p = {pg::PgParam::uuid(admin.uuid)};
        auto rows = conn.get().query(
            "SELECT c.id, c.revision, c.title, c.viewport_x, c.viewport_y, c.viewport_zoom, c.deleted, c.touched_at, "
            "       (SELECT COUNT(*)::int FROM public.canvas_node n WHERE n.canvas_id = c.id), "
            "       (SELECT COUNT(*)::int FROM public.canvas_edge e WHERE e.canvas_id = c.id) "
            "FROM public.authoring_canvas c WHERE c.owner_id = $1 AND NOT c.deleted "
            "ORDER BY c.touched_at DESC, c.id DESC LIMIT 50", p);
        wire::Writer w;
        w.i32(static_cast<std::int32_t>(rows.row_count()));
        for (const auto& r : rows.rows) {
            write_canvas_receipt(w, r[0].as_uuid(), r[1].as_i64(), r[2].as_str(),
                r[3].as_i32(), r[4].as_i32(), r[5].as_i32(), r[6].as_bool(),
                r[8].as_i32(), r[9].as_i32(), r[7].as_unix_ms());
        }
        auto resp = http::Response::aeds_owned(wire::Aeds::encode(wire::FrameType::CanvasGraphList, w.written()));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Query, true});

    router.add(Method::Get, wire::routes::CanvasGraphPage, [&runtime](const http::Request& req) {
        auto id_sv = req.route_param("id");
        auto cid = id_sv ? Uuid::parse(*id_sv) : std::nullopt;
        if (!cid || cid->is_empty()) throw BusinessError(Rejection::NotFound, "Canvas not found.");
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        std::array<pg::PgParam, 2> p = {pg::PgParam::uuid(*cid), pg::PgParam::uuid(admin.uuid)};
        auto own = conn.get().scalar("SELECT 1 FROM public.authoring_canvas WHERE id = $1 AND owner_id = $2", p);
        if (!own) throw BusinessError(Rejection::NotFound, "Canvas not found.");
        auto [nodes, edges] = load_canvas_graph(conn.get(), *cid);
        wire::Writer w;
        w.i32(0); // next_offset
        w.i32(static_cast<std::int32_t>(nodes.size()));
        for (const auto& n : nodes) write_canvas_node(w, n);
        w.i32(static_cast<std::int32_t>(edges.size()));
        for (const auto& e : edges) write_canvas_edge(w, e);
        auto resp = http::Response::aeds_owned(wire::Aeds::encode(wire::FrameType::CanvasGraphPage, w.written()));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Query, true});

    router.add(Method::Get, wire::routes::CanvasGraphHistory, [&runtime](const http::Request& req) {
        auto id_sv = req.route_param("id");
        auto cid = id_sv ? Uuid::parse(*id_sv) : std::nullopt;
        if (!cid || cid->is_empty()) throw BusinessError(Rejection::NotFound, "Canvas not found.");
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        std::array<pg::PgParam, 2> p = {pg::PgParam::uuid(*cid), pg::PgParam::uuid(admin.uuid)};
        auto rev_c = conn.get().scalar("SELECT revision FROM public.authoring_canvas WHERE id = $1 AND owner_id = $2", p);
        if (!rev_c) throw BusinessError(Rejection::NotFound, "Canvas not found.");
        std::array<pg::PgParam, 1> cp = {pg::PgParam::uuid(*cid)};
        auto u_c = conn.get().scalar("SELECT edit_revision FROM public.canvas_history_patch WHERE canvas_id = $1 AND NOT undone ORDER BY edit_revision DESC LIMIT 1", cp);
        auto r_c = conn.get().scalar("SELECT edit_revision FROM public.canvas_history_patch WHERE canvas_id = $1 AND undone ORDER BY moved_at_revision DESC LIMIT 1", cp);
        wire::Writer w;
        w.i64(rev_c->as_i64()).i64(u_c ? u_c->as_i64() : 0).i64(r_c ? r_c->as_i64() : 0);
        auto resp = http::Response::aeds_owned(wire::Aeds::encode(wire::FrameType::CanvasGraphHistory, w.written()));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Query, true});

    router.add(Method::Get, wire::routes::CanvasReference, [&runtime](const http::Request& req) {
        auto cid = Uuid::parse(req.route_param("id").value_or(""));
        auto nid = Uuid::parse(req.route_param("nodeId").value_or(""));
        if (!cid || !nid) throw BusinessError(Rejection::NotFound, "Canvas reference not found.");
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        std::array<pg::PgParam, 3> p = {pg::PgParam::uuid(*cid), pg::PgParam::uuid(*nid), pg::PgParam::uuid(admin.uuid)};
        auto rows = conn.get().query(
            "SELECT n.article_id, COALESCE(n.anchor, ''), COALESCE(n.pinned_revision, a.revision), a.title, a.body "
            "FROM public.canvas_node n "
            "JOIN public.authoring_canvas c ON c.id = n.canvas_id "
            "LEFT JOIN public.article a ON a.id = n.article_id AND a.owner_id = $3 AND NOT a.deleted "
            "WHERE n.canvas_id = $1 AND n.id = $2 AND c.owner_id = $3", p);
        if (rows.empty()) throw BusinessError(Rejection::NotFound, "Canvas reference node not found.");
        bool resolved = !rows[0][3].is_null;
        wire::Writer w;
        w.uuid(*cid).uuid(*nid).boolean(resolved)
         .i32(rows[0][0].is_null ? 0 : rows[0][0].as_i32())
         .i64(rows[0][2].is_null ? 0 : rows[0][2].as_i64())
         .text(rows[0][1].as_str(), wire::limits::CanvasGraphAnchorBytes)
         .text(resolved ? rows[0][3].as_str() : "", wire::limits::TitleBytes);
        auto resp = http::Response::aeds_owned(wire::Aeds::encode(wire::FrameType::CanvasReferenceResolution, w.written()));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Query, true});

    router.add(Method::Get, wire::routes::CanvasBundleExport, [&runtime](const http::Request& req) {
        auto cid = Uuid::parse(req.route_param("id").value_or(""));
        if (!cid) throw BusinessError(Rejection::NotFound, "Canvas not found.");
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        std::array<pg::PgParam, 2> p = {pg::PgParam::uuid(*cid), pg::PgParam::uuid(admin.uuid)};
        auto crow = conn.get().query(
            "SELECT revision, title, viewport_x, viewport_y, viewport_zoom FROM public.authoring_canvas "
            "WHERE id = $1 AND owner_id = $2 AND NOT deleted", p);
        if (crow.empty()) throw BusinessError(Rejection::NotFound, "Canvas not found.");
        auto [nodes, edges] = load_canvas_graph(conn.get(), *cid);

        json::Object manifest;
        manifest.emplace_back("format", "fsusblog-canvas-bundle-v1");
        manifest.emplace_back("canvasId", cid->to_string());
        manifest.emplace_back("sourceRevision", crow[0][0].as_i64());
        manifest.emplace_back("title", crow[0][1].as_str());
        manifest.emplace_back("viewportX", static_cast<std::int64_t>(crow[0][2].as_i32()));
        manifest.emplace_back("viewportY", static_cast<std::int64_t>(crow[0][3].as_i32()));
        manifest.emplace_back("viewportZoom", static_cast<std::int64_t>(crow[0][4].as_i32()));
        json::Array jnodes;
        for (const auto& n : nodes) {
            json::Object o;
            o.emplace_back("id", n.id.to_string());
            o.emplace_back("kind", static_cast<std::int64_t>(n.kind));
            o.emplace_back("x", static_cast<std::int64_t>(n.x));
            o.emplace_back("y", static_cast<std::int64_t>(n.y));
            o.emplace_back("width", static_cast<std::int64_t>(n.width));
            o.emplace_back("height", static_cast<std::int64_t>(n.height));
            if (n.article_id) o.emplace_back("articleId", static_cast<std::int64_t>(*n.article_id));
            if (!n.anchor.empty()) o.emplace_back("anchor", n.anchor);
            if (n.pinned_revision) o.emplace_back("pinnedRevision", *n.pinned_revision);
            if (!n.text.empty()) o.emplace_back("text", n.text);
            jnodes.emplace_back(std::move(o));
        }
        manifest.emplace_back("nodes", std::move(jnodes));
        json::Array jedges;
        for (const auto& e : edges) {
            json::Object o;
            o.emplace_back("id", e.id.to_string());
            o.emplace_back("kind", static_cast<std::int64_t>(e.kind));
            o.emplace_back("source", e.source_node_id.to_string());
            o.emplace_back("target", e.target_node_id.to_string());
            o.emplace_back("order", static_cast<std::int64_t>(e.sort_order));
            if (e.label) o.emplace_back("label", *e.label);
            jedges.emplace_back(std::move(o));
        }
        manifest.emplace_back("edges", std::move(jedges));
        std::string mf_str = json::stringify(json::Value(std::move(manifest)));
        std::array<zip::ZipEntry, 1> ents = {{{"canvas.json", str_bytes(mf_str), false}}};
        auto zbytes = zip::build_zip_archive(ents);

        auto resp = http::Response::bytes_owned(std::move(zbytes), "application/zip", 200);
        resp.set_no_store();
        resp.set_header("Content-Disposition", std::format("attachment; filename=\"canvas-{}.zip\"", cid->to_string()));
        return resp;
    }, {RatePolicy::Command, true});

    router.add(Method::Post, wire::routes::CanvasBundlePlan, [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        auto bundle = wire::Aeds::decode(req.require_aeds_body(wire::limits::MaxPayloadBytes), wire::FrameType::CanvasBundleIntake);
        std::string dig = to_lower_hex(crypto::Sha256::hash(bundle));
        auto parsed_entries = zip::read_zip_archive(bundle);
        if (!parsed_entries) throw BusinessError(Rejection::Invalid, "Corrupt canvas bundle archive.");
        const std::vector<std::uint8_t>* mf_bytes = nullptr;
        for (const auto& e : *parsed_entries) {
            if (e.path == "canvas.json") { mf_bytes = &e.data; break; }
        }
        if (!mf_bytes) throw BusinessError(Rejection::Invalid, "Canvas bundle missing canvas.json.");
        auto doc = json::parse(*mf_bytes);
        if (!doc || !doc->is_object()) throw BusinessError(Rejection::Invalid, "Corrupt canvas bundle manifest.");
        std::int64_t srev = doc->find("sourceRevision") ? doc->find("sourceRevision")->as_i64(1) : 1;
        std::string title = doc->find("title") ? std::string(doc->find("title")->as_str()) : std::string("Imported Canvas");

        struct RefSlot { std::int32_t slot; std::int32_t kind; bool pinned; std::string anchor; };
        std::vector<RefSlot> refs;
        if (auto* jn = doc->find("nodes"); jn && jn->is_array()) {
            std::int32_t slot = 1;
            for (const auto& item : jn->as_array()) {
                std::int32_t k = static_cast<std::int32_t>(item.find("kind") ? item.find("kind")->as_i64(0) : 0);
                if (k <= 2) {
                    bool pin = item.find("pinnedRevision") != nullptr;
                    std::string anc = item.find("anchor") ? std::string(item.find("anchor")->as_str()) : std::string{};
                    refs.push_back(RefSlot{slot++, k, pin, std::move(anc)});
                }
            }
        }
        wire::Writer w;
        w.text(dig, 64).i64(srev).text(title, wire::limits::TitleBytes);
        w.i32(static_cast<std::int32_t>(refs.size()));
        for (const auto& rf : refs) {
            w.i32(rf.slot).i32(rf.kind).boolean(rf.pinned).text(rf.anchor, wire::limits::CanvasGraphAnchorBytes);
        }
        auto resp = http::Response::aeds_owned(wire::Aeds::encode(wire::FrameType::CanvasBundlePlan, w.written()));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Command, true});

    router.add(Method::Post, wire::routes::CanvasBundleExecute, [&runtime](const http::Request& req) {
        wire::Reader r(wire::Aeds::decode(req.require_aeds_body(wire::limits::MaxPayloadBytes), wire::FrameType::CanvasBundleExecute));
        Uuid canvas_id = r.uuid();
        Uuid command_id = r.uuid();
        std::string expected_dig = r.text(64);
        std::int32_t map_cnt = r.i32();
        std::unordered_map<std::int32_t, std::pair<std::int32_t, std::int64_t>> mappings;
        for (std::int32_t i = 0; i < map_cnt; ++i) {
            std::int32_t slot = r.i32();
            std::int32_t aid = r.i32();
            std::int64_t pin = r.i64();
            mappings[slot] = {aid, pin};
        }
        auto bundle = r.bytes(wire::limits::MaxPayloadBytes);
        r.finish();

        if (to_lower_hex(crypto::Sha256::hash(bundle)) != expected_dig) {
            throw BusinessError(Rejection::Invalid, "Canvas bundle digest mismatch.");
        }
        auto entries = zip::read_zip_archive(bundle);
        if (!entries) throw BusinessError(Rejection::Invalid, "Corrupt canvas bundle archive.");
        const std::vector<std::uint8_t>* mf_bytes = nullptr;
        for (const auto& e : *entries) if (e.path == "canvas.json") { mf_bytes = &e.data; break; }
        if (!mf_bytes) throw BusinessError(Rejection::Invalid, "Canvas bundle missing manifest.");
        auto doc = json::parse(*mf_bytes);
        if (!doc || !doc->is_object()) throw BusinessError(Rejection::Invalid, "Invalid bundle JSON.");

        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, false);
        wire::Writer out_w;

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::string title = doc->find("title") ? std::string(doc->find("title")->as_str()) : std::string("Imported Canvas");
            std::int32_t vx = static_cast<std::int32_t>(doc->find("viewportX") ? doc->find("viewportX")->as_i64(0) : 0);
            std::int32_t vy = static_cast<std::int32_t>(doc->find("viewportY") ? doc->find("viewportY")->as_i64(0) : 0);
            std::int32_t vz = std::clamp(static_cast<std::int32_t>(doc->find("viewportZoom") ? doc->find("viewportZoom")->as_i64(1000) : 1000), 100, 4000);

            std::array<pg::PgParam, 6> cp = {
                pg::PgParam::uuid(canvas_id), pg::PgParam::uuid(admin.uuid), pg::PgParam::text(title),
                pg::PgParam::i32(vx), pg::PgParam::i32(vy), pg::PgParam::i32(vz),
            };
            db.execute(
                "INSERT INTO public.authoring_canvas "
                "(id, owner_id, revision, title, viewport_x, viewport_y, viewport_zoom, deleted, touched_at) "
                "VALUES ($1, $2, 1, $3, $4, $5, $6, false, pg_catalog.clock_timestamp())", cp);

            std::int32_t ncnt = 0, ecnt = 0, slot = 1;
            if (auto* jn = doc->find("nodes"); jn && jn->is_array()) {
                for (const auto& item : jn->as_array()) {
                    CanvasNodeModel n;
                    n.id = Uuid::parse(item.find("id") ? item.find("id")->as_str() : "").value_or(make_uuid_v4());
                    n.kind = static_cast<std::int32_t>(item.find("kind") ? item.find("kind")->as_i64(3) : 3);
                    n.x = static_cast<std::int32_t>(item.find("x") ? item.find("x")->as_i64(0) : 0);
                    n.y = static_cast<std::int32_t>(item.find("y") ? item.find("y")->as_i64(0) : 0);
                    n.width = static_cast<std::int32_t>(item.find("width") ? item.find("width")->as_i64(240) : 240);
                    n.height = static_cast<std::int32_t>(item.find("height") ? item.find("height")->as_i64(140) : 140);
                    if (n.kind <= 2) {
                        if (auto mit = mappings.find(slot); mit != mappings.end()) {
                            n.article_id = mit->second.first;
                            if (mit->second.second > 0) n.pinned_revision = mit->second.second;
                        }
                        if (item.find("anchor")) n.anchor = item.find("anchor")->as_str();
                        ++slot;
                    } else if (item.find("text")) {
                        n.text = item.find("text")->as_str();
                    }
                    upsert_canvas_node(db, canvas_id, n);
                    ++ncnt;
                }
            }
            if (auto* je = doc->find("edges"); je && je->is_array()) {
                for (const auto& item : je->as_array()) {
                    auto src = Uuid::parse(item.find("source") ? item.find("source")->as_str() : "");
                    auto dst = Uuid::parse(item.find("target") ? item.find("target")->as_str() : "");
                    if (!src || !dst) continue;
                    CanvasEdgeModel e;
                    e.id = Uuid::parse(item.find("id") ? item.find("id")->as_str() : "").value_or(make_uuid_v4());
                    e.kind = static_cast<std::int32_t>(item.find("kind") ? item.find("kind")->as_i64(0) : 0);
                    e.source_node_id = *src;
                    e.target_node_id = *dst;
                    e.sort_order = static_cast<std::int32_t>(item.find("order") ? item.find("order")->as_i64(0) : 0);
                    if (item.find("label")) e.label = item.find("label")->as_str();
                    upsert_canvas_edge(db, canvas_id, e);
                    ++ecnt;
                }
            }
            auto fp = crypto::Sha256::hash(bundle);
            std::array<pg::PgParam, 10> evp = {
                pg::PgParam::uuid(canvas_id), pg::PgParam::uuid(admin.uuid), pg::PgParam::uuid(command_id),
                pg::PgParam::bytea(fp), pg::PgParam::text(title),
                pg::PgParam::i32(vx), pg::PgParam::i32(vy), pg::PgParam::i32(vz),
                pg::PgParam::i32(ncnt), pg::PgParam::i32(ecnt),
            };
            auto ts = db.scalar(
                "INSERT INTO public.canvas_document_event "
                "(canvas_id, revision, actor_id, command_id, command_kind, fingerprint, title, "
                " viewport_x, viewport_y, viewport_zoom, deleted, node_count, edge_count, touched_at) "
                "VALUES ($1, 1, $2, $3, 0, $4, $5, $6, $7, $8, false, $9, $10, pg_catalog.clock_timestamp()) RETURNING touched_at",
                evp);
            write_canvas_receipt(out_w, canvas_id, 1, title, vx, vy, vz, false, ncnt, ecnt, ts ? ts->as_unix_ms() : unix_ms_now());
        });
        auto resp = http::Response::aeds_owned(wire::Aeds::encode(wire::FrameType::CanvasGraphReceipt, out_w.written()));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Command, true});

    // =========================================================================
    // 3. Structured Properties & Queries (9 routes)
    // =========================================================================
    router.add(Method::Post, wire::routes::PropertyDefinitionCommand, [&runtime](const http::Request& req) {
        auto cmd = wire::Aeds::decode_record<wire::PropertyDefinitionCommand>(req.require_aeds_body(4096), 4096);
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, false);
        wire::PropertyCommandReceipt out{};

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            ensure_property_schema(db, admin.uuid);
            std::array<pg::PgParam, 2> rcp = {pg::PgParam::uuid(admin.uuid), pg::PgParam::uuid(cmd.request_id)};
            auto ex = db.scalar("SELECT receipt::text FROM public.property_schema_command WHERE owner_id = $1 AND request_id = $2", rcp);
            if (ex) {
                auto j = json::parse(ex->as_str());
                if (j) {
                    out = wire::PropertyCommandReceipt{
                        Uuid::parse(j->find("definitionId")->as_str()).value_or(cmd.definition_id),
                        j->find("schemaRevision")->as_i64(),
                        j->find("revision")->as_i64(),
                    };
                    return;
                }
            }
            std::array<pg::PgParam, 1> op = {pg::PgParam::uuid(admin.uuid)};
            auto srev = db.scalar("SELECT revision FROM public.property_schema WHERE owner_id = $1 FOR UPDATE", op)->as_i64();
            if (srev != cmd.schema_revision) throw BusinessError(Rejection::Conflict, "Property schema revision changed.");

            Uuid def_id = cmd.definition_id.is_empty() ? make_uuid_v4() : cmd.definition_id;
            std::int64_t next_srev = bump_property_schema(db, admin.uuid);
            std::int64_t def_rev = 1;
            json::Object shape;
            shape.emplace_back("label", cmd.label);
            shape.emplace_back("type", "text");
            shape.emplace_back("filterable", false);
            shape.emplace_back("searchEligible", false);
            shape.emplace_back("sortable", false);
            shape.emplace_back("deprecated", cmd.operation == 2);
            std::string shape_str = json::stringify(json::Value(std::move(shape)));
            std::string dig = to_lower_hex(crypto::Sha256::hash(shape_str));

            if (cmd.operation == 0) {
                std::array<pg::PgParam, 5> ip = {
                    pg::PgParam::uuid(admin.uuid), pg::PgParam::uuid(def_id),
                    pg::PgParam::text(cmd.machine_key), pg::PgParam::text(dig), pg::PgParam::text(shape_str),
                };
                db.execute(
                    "INSERT INTO public.property_definition (owner_id, id, machine_key, revision, digest, shape) "
                    "VALUES ($1, $2, $3, 1, $4, $5::jsonb)", ip);
            } else {
                std::array<pg::PgParam, 5> up = {
                    pg::PgParam::uuid(admin.uuid), pg::PgParam::uuid(def_id),
                    pg::PgParam::i64(cmd.definition_revision), pg::PgParam::text(dig), pg::PgParam::text(shape_str),
                };
                auto dr = db.scalar(
                    "UPDATE public.property_definition SET revision = revision + 1, digest = $4, shape = shape || $5::jsonb "
                    "WHERE owner_id = $1 AND id = $2 AND revision = $3 RETURNING revision", up);
                if (!dr) throw BusinessError(Rejection::Conflict, "Property definition not found or revision changed.");
                def_rev = dr->as_i64();
            }

            json::Object rec;
            rec.emplace_back("definitionId", def_id.to_string());
            rec.emplace_back("schemaRevision", next_srev);
            rec.emplace_back("revision", def_rev);
            std::array<pg::PgParam, 3> sp = {
                pg::PgParam::uuid(admin.uuid), pg::PgParam::uuid(cmd.request_id),
                pg::PgParam::text(json::stringify(json::Value(std::move(rec)))),
            };
            db.execute("INSERT INTO public.property_schema_command (owner_id, request_id, receipt) VALUES ($1, $2, $3::jsonb)", sp);
            out = wire::PropertyCommandReceipt{def_id, next_srev, def_rev};
        });
        auto resp = http::Response::aeds_owned(wire::Aeds::encode_record(out));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Command, true});

    router.add(Method::Post, wire::routes::PropertySchemaCommand, [&runtime](const http::Request& req) {
        auto raw = wire::Aeds::decode(req.require_aeds_body(65536), wire::FrameType::PropertySchemaCommand);
        wire::Reader r(raw);
        std::int32_t op = r.i32();
        Uuid def_id = r.uuid();
        Uuid req_id = r.uuid();
        std::int64_t expected_srev = r.i64();
        std::int64_t expected_drev = r.i64();
        std::string mkey = r.text(128);
        std::string shape_json = r.text(16384);
        r.finish();

        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, false);
        wire::PropertyCommandReceipt out{};
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            ensure_property_schema(db, admin.uuid);
            std::array<pg::PgParam, 1> p1 = {pg::PgParam::uuid(admin.uuid)};
            auto srev = db.scalar("SELECT revision FROM public.property_schema WHERE owner_id = $1 FOR UPDATE", p1)->as_i64();
            if (srev != expected_srev) throw BusinessError(Rejection::Conflict, "Property schema revision changed.");
            Uuid id = def_id.is_empty() ? make_uuid_v4() : def_id;
            std::int64_t next_srev = bump_property_schema(db, admin.uuid);
            std::string valid_json = json::parse(shape_json) ? shape_json : "{}";
            std::string dig = to_lower_hex(crypto::Sha256::hash(valid_json));
            std::int64_t drev = 1;
            if (op == 0) {
                std::array<pg::PgParam, 5> ip = {
                    pg::PgParam::uuid(admin.uuid), pg::PgParam::uuid(id),
                    pg::PgParam::text(mkey), pg::PgParam::text(dig), pg::PgParam::text(valid_json),
                };
                db.execute("INSERT INTO public.property_definition (owner_id, id, machine_key, revision, digest, shape) VALUES ($1, $2, $3, 1, $4, $5::jsonb)", ip);
            } else {
                std::array<pg::PgParam, 5> up = {
                    pg::PgParam::uuid(admin.uuid), pg::PgParam::uuid(id), pg::PgParam::i64(expected_drev),
                    pg::PgParam::text(dig), pg::PgParam::text(valid_json),
                };
                auto dr = db.scalar("UPDATE public.property_definition SET revision = revision + 1, digest = $4, shape = $5::jsonb WHERE owner_id = $1 AND id = $2 AND revision = $3 RETURNING revision", up);
                if (!dr) throw BusinessError(Rejection::Conflict, "Property definition revision changed.");
                drev = dr->as_i64();
            }
            (void)req_id;
            out = wire::PropertyCommandReceipt{id, next_srev, drev};
        });
        auto resp = http::Response::aeds_owned(wire::Aeds::encode_record(out));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Command, true});

    auto handle_property_workspace = [&runtime](const http::Request& req, bool editor_mode) {
        auto cmd = wire::Aeds::decode_record<wire::PropertyWorkspaceRequest>(req.require_aeds_body(1024), 1024);
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        ensure_property_schema(conn.get(), admin.uuid);

        std::array<pg::PgParam, 2> ap = {pg::PgParam::i32(cmd.article_id), pg::PgParam::uuid(admin.uuid)};
        auto art = conn.get().query("SELECT revision FROM public.article WHERE id = $1 AND owner_id = $2", ap);
        if (art.empty()) throw BusinessError(Rejection::NotFound, "Article not found.");
        std::array<pg::PgParam, 1> op = {pg::PgParam::uuid(admin.uuid)};
        std::int64_t srev = conn.get().scalar("SELECT revision FROM public.property_schema WHERE owner_id = $1", op)->as_i64();
        auto vrev_c = conn.get().scalar("SELECT revision FROM public.property_article WHERE article_id = $1 AND owner_id = $2", ap);
        std::int64_t vrev = vrev_c ? vrev_c->as_i64() : 0;

        std::array<pg::PgParam, 3> dp = {pg::PgParam::uuid(admin.uuid), pg::PgParam::i32(cmd.article_id), pg::PgParam::text(cmd.after_key)};
        auto rows = conn.get().query(
            "SELECT pd.id, pd.machine_key, pd.revision, pd.digest, pd.shape::text, COALESCE(pv.data::text, '') "
            "FROM public.property_definition pd "
            "LEFT JOIN public.property_value pv ON pv.owner_id = pd.owner_id AND pv.definition_id = pd.id AND pv.article_id = $2 "
            "WHERE pd.owner_id = $1 AND ($3 = '' OR pd.machine_key > $3) "
            "ORDER BY pd.machine_key ASC LIMIT 50", dp);

        wire::Writer w;
        w.i32(cmd.article_id).i64(art[0][0].as_i64()).i64(srev).i64(vrev);
        w.i32(static_cast<std::int32_t>(rows.row_count()));
        for (const auto& r : rows.rows) {
            w.uuid(r[0].as_uuid()).text(r[1].as_str(), 128).i64(r[2].as_i64())
             .text(r[3].as_str(), 64).text(r[4].as_str(), 8192).text(r[5].as_str(), 16384);
        }
        auto resp = http::Response::aeds_owned(wire::Aeds::encode(
            editor_mode ? wire::FrameType::PropertyEditor : wire::FrameType::PropertyWorkspace, w.written()));
        resp.set_no_store();
        return resp;
    };

    router.add(Method::Post, wire::routes::PropertyWorkspace, [handle_property_workspace](const http::Request& req) {
        return handle_property_workspace(req, false);
    }, {RatePolicy::Query, true});

    router.add(Method::Post, wire::routes::PropertyEditor, [handle_property_workspace](const http::Request& req) {
        return handle_property_workspace(req, true);
    }, {RatePolicy::Query, true});

    router.add(Method::Post, wire::routes::PropertyTextCommand, [&runtime](const http::Request& req) {
        auto cmd = wire::Aeds::decode_record<wire::PropertyTextCommand>(req.require_aeds_body(65536), 65536);
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, false);
        wire::PropertyCommandReceipt out{};
        auto fp = crypto::Sha256::hash(wire::Aeds::encode_record(cmd));

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            ensure_property_schema(db, admin.uuid);
            std::array<pg::PgParam, 2> ep = {pg::PgParam::i32(cmd.article_id), pg::PgParam::uuid(cmd.request_id)};
            auto ex = db.query("SELECT fingerprint, definition_id, revision FROM public.property_value_command WHERE article_id = $1 AND request_id = $2", ep);
            if (!ex.empty()) {
                if (!crypto::fixed_time_equals(ex[0][0].as_bytes(), fp)) throw BusinessError(Rejection::Conflict, "Request id reused.");
                std::array<pg::PgParam, 1> op = {pg::PgParam::uuid(admin.uuid)};
                std::int64_t sr = db.scalar("SELECT revision FROM public.property_schema WHERE owner_id = $1", op)->as_i64();
                out = wire::PropertyCommandReceipt{ex[0][1].as_uuid(), sr, ex[0][2].as_i64()};
                return;
            }

            std::array<pg::PgParam, 2> pa_p = {pg::PgParam::i32(cmd.article_id), pg::PgParam::uuid(admin.uuid)};
            auto cur_vr = db.scalar(
                "INSERT INTO public.property_article (article_id, owner_id, revision) VALUES ($1, $2, 1) "
                "ON CONFLICT (article_id) DO UPDATE SET revision = public.property_article.revision + 1 RETURNING revision",
                pa_p)->as_i64();

            if (cmd.remove) {
                std::array<pg::PgParam, 2> dp = {pg::PgParam::i32(cmd.article_id), pg::PgParam::uuid(cmd.definition_id)};
                db.execute("DELETE FROM public.property_value WHERE article_id = $1 AND definition_id = $2", dp);
            } else {
                std::string jval = json::stringify(json::Value(cmd.value));
                std::array<pg::PgParam, 4> vp = {
                    pg::PgParam::i32(cmd.article_id), pg::PgParam::uuid(admin.uuid),
                    pg::PgParam::uuid(cmd.definition_id), pg::PgParam::text(jval),
                };
                db.execute(
                    "INSERT INTO public.property_value (article_id, owner_id, definition_id, data, references_ids) "
                    "VALUES ($1, $2, $3, $4::jsonb, '{}'::int4[]) "
                    "ON CONFLICT (article_id, definition_id) DO UPDATE SET data = EXCLUDED.data", vp);
            }
            std::array<pg::PgParam, 5> cmdp = {
                pg::PgParam::i32(cmd.article_id), pg::PgParam::uuid(cmd.request_id),
                pg::PgParam::bytea(fp), pg::PgParam::uuid(cmd.definition_id), pg::PgParam::i64(cur_vr),
            };
            db.execute(
                "INSERT INTO public.property_value_command (article_id, request_id, fingerprint, definition_id, revision) "
                "VALUES ($1, $2, $3, $4, $5)", cmdp);
            std::array<pg::PgParam, 1> op = {pg::PgParam::uuid(admin.uuid)};
            std::int64_t sr = db.scalar("SELECT revision FROM public.property_schema WHERE owner_id = $1", op)->as_i64();
            out = wire::PropertyCommandReceipt{cmd.definition_id, sr, cur_vr};
        });
        auto resp = http::Response::aeds_owned(wire::Aeds::encode_record(out));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Command, true});

    router.add(Method::Post, wire::routes::PropertyValueCommand, [&runtime](const http::Request& req) {
        auto body = req.require_aeds_body(131072);
        auto pay = wire::Aeds::decode(body, wire::FrameType::PropertyValueCommand);
        wire::Reader r(pay);
        std::int32_t article_id = r.i32();
        std::int64_t expected_art_rev = r.i64();
        std::int64_t expected_srev = r.i64();
        std::int64_t expected_vrev = r.i64();
        Uuid req_id = r.uuid();
        std::int32_t item_count = r.i32();
        struct ValItem { Uuid def_id; bool remove; std::string json_data; std::vector<std::int32_t> refs; };
        std::vector<ValItem> items;
        for (std::int32_t i = 0; i < item_count && i < 64; ++i) {
            ValItem it;
            it.def_id = r.uuid();
            (void)r.i64(); // def_rev
            it.remove = r.boolean();
            it.json_data = r.text(16384);
            std::int32_t rcnt = r.i32();
            for (std::int32_t j = 0; j < rcnt && j < 32; ++j) it.refs.push_back(r.i32());
            items.push_back(std::move(it));
        }
        r.finish();
        (void)expected_art_rev;
        (void)expected_srev;
        (void)expected_vrev;

        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, false);
        wire::PropertyValueBatchReceipt out{};

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            ensure_property_schema(db, admin.uuid);
            std::array<pg::PgParam, 2> pa_p = {pg::PgParam::i32(article_id), pg::PgParam::uuid(admin.uuid)};
            auto vrev = db.scalar(
                "INSERT INTO public.property_article (article_id, owner_id, revision) VALUES ($1, $2, 1) "
                "ON CONFLICT (article_id) DO UPDATE SET revision = public.property_article.revision + 1 RETURNING revision",
                pa_p)->as_i64();
            for (const auto& it : items) {
                if (it.remove) {
                    std::array<pg::PgParam, 2> dp = {pg::PgParam::i32(article_id), pg::PgParam::uuid(it.def_id)};
                    db.execute("DELETE FROM public.property_value WHERE article_id = $1 AND definition_id = $2", dp);
                } else {
                    std::string jv = json::parse(it.json_data) ? it.json_data : json::stringify(json::Value(it.json_data));
                    std::array<pg::PgParam, 5> vp = {
                        pg::PgParam::i32(article_id), pg::PgParam::uuid(admin.uuid), pg::PgParam::uuid(it.def_id),
                        pg::PgParam::text(jv), pg::PgParam::i32_array(it.refs),
                    };
                    db.execute(
                        "INSERT INTO public.property_value (article_id, owner_id, definition_id, data, references_ids) "
                        "VALUES ($1, $2, $3, $4::jsonb, $5) "
                        "ON CONFLICT (article_id, definition_id) DO UPDATE SET data = EXCLUDED.data, references_ids = EXCLUDED.references_ids",
                        vp);
                }
            }
            std::array<pg::PgParam, 1> op = {pg::PgParam::uuid(admin.uuid)};
            std::int64_t sr = db.scalar("SELECT revision FROM public.property_schema WHERE owner_id = $1", op)->as_i64();
            out = wire::PropertyValueBatchReceipt{article_id, sr, vrev, req_id};
        });
        auto resp = http::Response::aeds_owned(wire::Aeds::encode_record(out));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Command, true});

    router.add(Method::Get, wire::routes::PropertyFilterCatalog, [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        ensure_property_schema(conn.get(), admin.uuid);
        std::array<pg::PgParam, 1> p = {pg::PgParam::uuid(admin.uuid)};
        std::int64_t srev = conn.get().scalar("SELECT revision FROM public.property_schema WHERE owner_id = $1", p)->as_i64();
        auto rows = conn.get().query(
            "SELECT id, machine_key, revision, digest, shape::text FROM public.property_definition "
            "WHERE owner_id = $1 ORDER BY machine_key ASC LIMIT 200", p);
        wire::Writer w;
        w.i64(srev).i32(static_cast<std::int32_t>(rows.row_count()));
        for (const auto& r : rows.rows) {
            w.uuid(r[0].as_uuid()).text(r[1].as_str(), 128).i64(r[2].as_i64())
             .text(r[3].as_str(), 64).text(r[4].as_str(), 8192);
        }
        auto resp = http::Response::aeds_owned(wire::Aeds::encode(wire::FrameType::PropertyFilterCatalog, w.written()));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Query, true});

    router.add(Method::Post, wire::routes::PropertyFilterability, [&runtime](const http::Request& req) {
        auto raw = req.require_aeds_body(2048);
        wire::FrameType ftype{};
        (void)wire::Aeds::decode_any(raw, ftype);
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, false);

        if (ftype == wire::FrameType::PropertyDefinitionProjectionCommand) {
            auto cmd = wire::Aeds::decode_record<wire::PropertyDefinitionProjectionCommand>(raw, 2048);
            wire::PropertyDefinitionProjection out{};
            runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
                std::int64_t next_srev = bump_property_schema(db, admin.uuid);
                json::Object patch;
                patch.emplace_back("searchEligible", cmd.search_eligible);
                patch.emplace_back("sortable", cmd.sortable);
                std::string pstr = json::stringify(json::Value(std::move(patch)));
                std::array<pg::PgParam, 4> up = {
                    pg::PgParam::uuid(admin.uuid), pg::PgParam::uuid(cmd.definition_id),
                    pg::PgParam::i64(cmd.definition_revision), pg::PgParam::text(pstr),
                };
                auto rows = db.query(
                    "UPDATE public.property_definition SET revision = revision + 1, shape = shape || $4::jsonb "
                    "WHERE owner_id = $1 AND id = $2 AND revision = $3 RETURNING revision, digest, shape::text", up);
                if (rows.empty()) throw BusinessError(Rejection::Conflict, "Property definition changed.");
                if (cmd.search_eligible) {
                    std::array<pg::PgParam, 5> jp = {
                        pg::PgParam::uuid(admin.uuid), pg::PgParam::uuid(cmd.definition_id),
                        pg::PgParam::i64(admin.generation), pg::PgParam::i64(next_srev), pg::PgParam::i64(rows[0][0].as_i64()),
                    };
                    db.execute(
                        "INSERT INTO public.author_text_rebuild_job "
                        "(owner_id, profile, definition_id, owner_generation, schema_revision, definition_revision, available_at) "
                        "VALUES ($1, 4, $2, $3, $4, $5, pg_catalog.clock_timestamp()) "
                        "ON CONFLICT (owner_id, profile, definition_id) DO UPDATE SET "
                        "schema_revision = EXCLUDED.schema_revision, definition_revision = EXCLUDED.definition_revision, available_at = EXCLUDED.available_at",
                        jp);
                }
                out = wire::PropertyDefinitionProjection{
                    cmd.definition_id, next_srev, rows[0][0].as_i64(), false,
                    cmd.search_eligible, true, cmd.sortable, rows[0][1].as_str()
                };
            });
            auto resp = http::Response::aeds_owned(wire::Aeds::encode_record(out));
            resp.set_no_store();
            return resp;
        }

        auto cmd = wire::Aeds::decode_record<wire::PropertyFilterabilityCommand>(raw, 2048);
        wire::PropertyCommandReceipt out{};
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::int64_t next_srev = bump_property_schema(db, admin.uuid);
            std::string pstr = cmd.enabled ? "{\"filterable\":true}" : "{\"filterable\":false}";
            std::array<pg::PgParam, 4> up = {
                pg::PgParam::uuid(admin.uuid), pg::PgParam::uuid(cmd.definition_id),
                pg::PgParam::i64(cmd.definition_revision), pg::PgParam::text(pstr),
            };
            auto dr = db.scalar(
                "UPDATE public.property_definition SET revision = revision + 1, shape = shape || $4::jsonb "
                "WHERE owner_id = $1 AND id = $2 AND revision = $3 RETURNING revision", up);
            if (!dr) throw BusinessError(Rejection::Conflict, "Property definition changed.");
            out = wire::PropertyCommandReceipt{cmd.definition_id, next_srev, dr->as_i64()};
        });
        auto resp = http::Response::aeds_owned(wire::Aeds::encode_record(out));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Command, true});

    auto execute_property_query_sql = [](pg::PgConnection& db, Uuid owner_id, std::string_view keyword, std::string_view cursor) {
        std::int32_t after_id = parse_i32(cursor).value_or(0);
        std::string pat = keyword.empty() ? "" : ("%" + escape_like(keyword) + "%");
        std::array<pg::PgParam, 4> p = {
            pg::PgParam::uuid(owner_id), pg::PgParam::text(keyword), pg::PgParam::text(pat), pg::PgParam::i32(after_id)
        };
        auto rows = db.query(
            "SELECT id, revision, title FROM public.article "
            "WHERE owner_id = $1 AND NOT deleted "
            "  AND ($2 = '' OR title ILIKE $3 ESCAPE '\\' OR body ILIKE $3 ESCAPE '\\') "
            "  AND ($4 = 0 OR id < $4) "
            "ORDER BY id DESC LIMIT 21", p);
        bool has_more = rows.row_count() > 20;
        std::size_t cnt = std::min<std::size_t>(20, rows.row_count());
        std::string next_cur = (has_more && cnt > 0) ? std::to_string(rows[cnt - 1][0].as_i32()) : "";
        wire::Writer w;
        w.text(next_cur, 64).i32(static_cast<std::int32_t>(cnt));
        for (std::size_t i = 0; i < cnt; ++i) {
            w.i32(rows[i][0].as_i32()).i64(rows[i][1].as_i64()).text(rows[i][2].as_str(), wire::limits::TitleBytes);
        }
        return wire::Aeds::encode(wire::FrameType::PropertyArticlePage, w.written());
    };

    router.add(Method::Post, wire::routes::PropertyArticleQuery, [&runtime, execute_property_query_sql](const http::Request& req) {
        auto raw = req.require_aeds_body(262288);
        wire::FrameType ftype{};
        auto pay = wire::Aeds::decode_any(raw, ftype);
        std::string keyword;
        std::string cursor;
        if (ftype == wire::FrameType::PropertyKeywordQuery || ftype == wire::FrameType::PropertyArticleQueryGroup) {
            wire::Reader r(pay);
            (void)r.i64(); // schema_revision
            if (ftype == wire::FrameType::PropertyKeywordQuery) keyword = r.text(wire::limits::AuthorArticleKeywordChars * 4);
            // Skip encoded conditions if present or read tail cursor gracefully
            if (r.remaining().size() >= 4) {
                std::int32_t ccnt = r.i32();
                (void)ccnt;
            }
        }
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        auto resp = http::Response::aeds_owned(execute_property_query_sql(conn.get(), admin.uuid, keyword, cursor));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Query, true});

    // =========================================================================
    // 4. Saved Views, Workspace Layout/Groups, Recent Opens & Author Full-Text
    // =========================================================================
    router.add(Method::Get, wire::routes::SavedViews, [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        Uuid site_id = get_recovery_site_id(conn.get());
        std::array<pg::PgParam, 2> sp = {pg::PgParam::uuid(site_id), pg::PgParam::uuid(admin.uuid)};
        auto col_c = conn.get().scalar("SELECT revision FROM public.author_saved_view_collection WHERE site_id = $1 AND owner_id = $2", sp);
        std::int64_t col_rev = col_c ? col_c->as_i64() : 0;
        auto rows = conn.get().query(
            "SELECT v.id, v.revision, v.name, v.definition, "
            "       (d.view_id IS NOT NULL) AS is_def, COALESCE(p.pin_order, 0) AS pin_order "
            "FROM public.author_saved_view v "
            "LEFT JOIN public.author_saved_view_default d ON d.site_id = v.site_id AND d.owner_id = v.owner_id AND d.view_id = v.id "
            "LEFT JOIN public.author_saved_view_pin p ON p.site_id = v.site_id AND p.owner_id = v.owner_id AND p.view_id = v.id "
            "WHERE v.site_id = $1 AND v.owner_id = $2 AND NOT v.retired "
            "ORDER BY (p.pin_order IS NULL), p.pin_order ASC, v.name ASC LIMIT 50", sp);
        wire::Writer w;
        w.i64(col_rev).uuid(Uuid{}).i32(static_cast<std::int32_t>(rows.row_count()));
        for (const auto& r : rows.rows) {
            w.uuid(r[0].as_uuid()).i64(r[1].as_i64()).text(r[2].as_str(), 512)
             .bytes(r[3].as_bytes()).boolean(r[4].as_bool()).i32(r[5].as_i32());
        }
        auto resp = http::Response::aeds_owned(wire::Aeds::encode(wire::FrameType::SavedViewCatalog, w.written()));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Query, true});

    router.add(Method::Post, wire::routes::SavedViews, [&runtime](const http::Request& req) {
        auto raw = req.require_aeds_body(270000);
        wire::Reader r(wire::Aeds::decode(raw, wire::FrameType::SavedViewCommand));
        std::int32_t action = r.i32(); // 1=Create, 2=Update, 3=Retire
        Uuid view_id = r.uuid();
        std::int64_t expected_rev = r.i64();
        std::int64_t expected_col = r.i64();
        Uuid req_id = r.uuid();
        std::string name = r.text(512);
        auto def_bytes = r.bytes(262288);
        r.finish();

        if (action < 1 || action > 3 || req_id.is_empty()) throw BusinessError(Rejection::Invalid, "Invalid saved view command.");
        auto fp = crypto::Sha256::hash(raw);
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, false);
        wire::Writer out_w;

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            Uuid site_id = get_recovery_site_id(db);
            std::array<pg::PgParam, 3> ep = {pg::PgParam::uuid(site_id), pg::PgParam::uuid(admin.uuid), pg::PgParam::uuid(req_id)};
            auto ex = db.query(
                "SELECT c.fingerprint, c.view_id, c.revision, c.collection_revision, v.retired "
                "FROM public.author_saved_view_command c "
                "JOIN public.author_saved_view v ON v.site_id = c.site_id AND v.owner_id = c.owner_id AND v.id = c.view_id "
                "WHERE c.site_id = $1 AND c.owner_id = $2 AND c.request_id = $3", ep);
            if (!ex.empty()) {
                if (!crypto::fixed_time_equals(ex[0][0].as_bytes(), fp)) throw BusinessError(Rejection::Conflict, "Saved view request id reused.");
                out_w.uuid(ex[0][1].as_uuid()).i64(ex[0][2].as_i64()).i64(ex[0][3].as_i64()).boolean(ex[0][4].as_bool());
                return;
            }

            std::array<pg::PgParam, 2> sp = {pg::PgParam::uuid(site_id), pg::PgParam::uuid(admin.uuid)};
            auto col_rev = db.scalar(
                "INSERT INTO public.author_saved_view_collection (site_id, owner_id, revision) VALUES ($1, $2, 1) "
                "ON CONFLICT (site_id, owner_id) DO UPDATE SET revision = public.author_saved_view_collection.revision + 1 RETURNING revision",
                sp)->as_i64();
            if (expected_col > 0 && col_rev - 1 != expected_col) {
                throw BusinessError(Rejection::Conflict, "Saved views collection changed concurrently.");
            }

            Uuid vid = view_id.is_empty() ? make_uuid_v4() : view_id;
            std::string nkey = normalize_key(name);
            auto nkey_bytes = str_bytes(nkey);
            auto ddig = crypto::Sha256::hash(def_bytes);
            std::int64_t next_vrev = 1;
            bool retired = (action == 3);

            if (action == 1) {
                std::array<pg::PgParam, 7> ip = {
                    pg::PgParam::uuid(site_id), pg::PgParam::uuid(admin.uuid), pg::PgParam::uuid(vid),
                    pg::PgParam::text(name), pg::PgParam::bytea(nkey_bytes), pg::PgParam::bytea(def_bytes), pg::PgParam::bytea(ddig),
                };
                db.execute(
                    "INSERT INTO public.author_saved_view (site_id, owner_id, id, revision, name, name_key, definition, digest, retired) "
                    "VALUES ($1, $2, $3, 1, $4, $5, $6, $7, false)", ip);
            } else {
                std::array<pg::PgParam, 9> up = {
                    pg::PgParam::uuid(site_id), pg::PgParam::uuid(admin.uuid), pg::PgParam::uuid(vid),
                    pg::PgParam::i64(expected_rev), pg::PgParam::text(name), pg::PgParam::bytea(nkey_bytes),
                    pg::PgParam::bytea(def_bytes), pg::PgParam::bytea(ddig), pg::PgParam::boolean(retired),
                };
                auto vr = db.scalar(
                    "UPDATE public.author_saved_view SET revision = revision + 1, name = $5, name_key = $6, "
                    "definition = $7, digest = $8, retired = $9 "
                    "WHERE site_id = $1 AND owner_id = $2 AND id = $3 AND revision = $4 RETURNING revision", up);
                if (!vr) throw BusinessError(Rejection::Conflict, "Saved view not found or revision changed.");
                next_vrev = vr->as_i64();
            }

            std::array<pg::PgParam, 8> cp = {
                pg::PgParam::uuid(site_id), pg::PgParam::uuid(admin.uuid), pg::PgParam::uuid(req_id),
                pg::PgParam::uuid(vid), pg::PgParam::i64(next_vrev), pg::PgParam::i64(col_rev),
                pg::PgParam::i32(action), pg::PgParam::bytea(fp),
            };
            db.execute(
                "INSERT INTO public.author_saved_view_command "
                "(site_id, owner_id, request_id, view_id, revision, collection_revision, action, fingerprint, happened_at) "
                "VALUES ($1, $2, $3, $4, $5, $6, $7, $8, pg_catalog.clock_timestamp())", cp);
            out_w.uuid(vid).i64(next_vrev).i64(col_rev).boolean(retired);
        });
        auto resp = http::Response::aeds_owned(wire::Aeds::encode(wire::FrameType::SavedViewReceipt, out_w.written()));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Command, true});

    router.add(Method::Post, wire::routes::SavedViewExecute, [&runtime, execute_property_query_sql](const http::Request& req) {
        wire::Reader r(wire::Aeds::decode(req.require_aeds_body(1024), wire::FrameType::SavedViewExecute));
        Uuid vid = r.uuid();
        std::int64_t expected_rev = r.i64();
        std::string cursor = r.text(64);
        r.finish();

        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        Uuid site_id = get_recovery_site_id(conn.get());
        std::array<pg::PgParam, 3> p = {pg::PgParam::uuid(site_id), pg::PgParam::uuid(admin.uuid), pg::PgParam::uuid(vid)};
        auto vrows = conn.get().query(
            "SELECT revision, definition FROM public.author_saved_view WHERE site_id = $1 AND owner_id = $2 AND id = $3 AND NOT retired", p);
        if (vrows.empty()) throw BusinessError(Rejection::NotFound, "Saved view not found.");
        if (expected_rev > 0 && vrows[0][0].as_i64() != expected_rev) throw BusinessError(Rejection::Conflict, "Saved view changed.");
        auto resp = http::Response::aeds_owned(execute_property_query_sql(conn.get(), admin.uuid, "", cursor));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Query, true});

    router.add(Method::Post, wire::routes::SavedViewPlacement, [&runtime](const http::Request& req) {
        auto raw = req.require_aeds_body(2048);
        wire::Reader r(wire::Aeds::decode(raw, wire::FrameType::SavedViewPlacementCommand));
        std::int32_t action = r.i32(); // 4=Pin, 5=Unpin, 6=Reorder, 7=SetDefault, 8=ClearDefault
        Uuid vid = r.uuid();
        std::int64_t expected_rev = r.i64();
        std::int64_t expected_col = r.i64();
        Uuid req_id = r.uuid();
        Uuid before_id = r.remaining().size() >= 16 ? r.uuid() : Uuid{};
        r.finish();
        if (action < 4 || action > 8) throw BusinessError(Rejection::Invalid, "Invalid saved view placement action.");

        auto fp = crypto::Sha256::hash(raw);
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, false);
        wire::Writer out_w;

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            Uuid site_id = get_recovery_site_id(db);
            std::array<pg::PgParam, 2> sp = {pg::PgParam::uuid(site_id), pg::PgParam::uuid(admin.uuid)};
            auto col_rev = db.scalar(
                "UPDATE public.author_saved_view_collection SET revision = revision + 1 WHERE site_id = $1 AND owner_id = $2 RETURNING revision",
                sp);
            if (!col_rev) throw BusinessError(Rejection::NotFound, "Saved view collection not found.");
            std::int64_t crev = col_rev->as_i64();
            if (expected_col > 0 && crev - 1 != expected_col) throw BusinessError(Rejection::Conflict, "Collection revision changed.");

            std::array<pg::PgParam, 3> vp = {pg::PgParam::uuid(site_id), pg::PgParam::uuid(admin.uuid), pg::PgParam::uuid(vid)};
            if (action == 4) {
                auto max_ord = db.scalar("SELECT COALESCE(MAX(pin_order), 0) + 1 FROM public.author_saved_view_pin WHERE site_id = $1 AND owner_id = $2", sp)->as_i32(1);
                std::array<pg::PgParam, 4> pp = {vp[0], vp[1], vp[2], pg::PgParam::i32(max_ord)};
                db.execute("INSERT INTO public.author_saved_view_pin (site_id, owner_id, view_id, pin_order) VALUES ($1, $2, $3, $4) ON CONFLICT DO NOTHING", pp);
            } else if (action == 5) {
                db.execute("DELETE FROM public.author_saved_view_pin WHERE site_id = $1 AND owner_id = $2 AND view_id = $3", vp);
            } else if (action == 7) {
                db.execute(
                    "INSERT INTO public.author_saved_view_default (site_id, owner_id, view_id) VALUES ($1, $2, $3) "
                    "ON CONFLICT (site_id, owner_id) DO UPDATE SET view_id = EXCLUDED.view_id", vp);
            } else if (action == 8) {
                db.execute("DELETE FROM public.author_saved_view_default WHERE site_id = $1 AND owner_id = $2", sp);
            }

            std::array<pg::PgParam, 9> cp = {
                pg::PgParam::uuid(site_id), pg::PgParam::uuid(admin.uuid), pg::PgParam::uuid(req_id),
                pg::PgParam::uuid(vid), pg::PgParam::i64(std::max<std::int64_t>(1, expected_rev)),
                pg::PgParam::i64(crev), pg::PgParam::i32(action),
                before_id.is_empty() ? pg::PgParam::null(pg::oid::Uuid) : pg::PgParam::uuid(before_id),
                pg::PgParam::bytea(fp),
            };
            db.execute(
                "INSERT INTO public.author_saved_view_placement_command "
                "(site_id, owner_id, request_id, view_id, revision, collection_revision, action, before_id, fingerprint, happened_at) "
                "VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, pg_catalog.clock_timestamp()) ON CONFLICT DO NOTHING", cp);
            out_w.uuid(vid).i64(crev);
        });
        auto resp = http::Response::aeds_owned(wire::Aeds::encode(wire::FrameType::SavedViewPlacement, out_w.written()));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Command, true});

    // AuthoringWorkspaceLayout (GET + POST)
    router.add(Method::Get, wire::routes::AuthoringWorkspaceLayout, [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        std::array<pg::PgParam, 1> p = {pg::PgParam::uuid(admin.uuid)};
        auto rows = conn.get().query(
            "SELECT schema_version, revision, updated_at, active_article_id, tabs, inspector_open "
            "FROM public.authoring_workspace WHERE user_id = $1", p);
        wire::AuthoringWorkspaceLayout out{1, 0, 0, 0, {}, 0, false};
        if (!rows.empty()) {
            out.schema_version = rows[0][0].as_i32(1);
            out.revision = rows[0][1].as_i64();
            out.updated_at_unix_ms = rows[0][2].as_unix_ms();
            out.active_article_id = rows[0][3].as_i32();
            out.tabs = rows[0][4].as_i32_array();
            out.inspector_open = rows[0][5].as_bool();
        }
        auto resp = http::Response::aeds_owned(wire::Aeds::encode_record(out));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Query, true});

    router.add(Method::Post, wire::routes::AuthoringWorkspaceLayout, [&runtime](const http::Request& req) {
        auto cmd = wire::Aeds::decode_record<wire::AuthoringWorkspaceLayoutCommand>(
            req.require_aeds_body(wire::limits::MaxAuthoringWorkspaceLayoutCommandFrameBytes),
            wire::limits::MaxAuthoringWorkspaceLayoutCommandFrameBytes);
        std::unordered_set<std::int32_t> seen;
        validate_workspace_pane(cmd.active_article_id, cmd.tabs, seen);

        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, false);
        wire::AuthoringWorkspaceLayout out{1, 1, unix_ms_now(), cmd.active_article_id, cmd.tabs, 0, cmd.inspector_open};

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 1> p = {pg::PgParam::uuid(admin.uuid)};
            auto cur = db.scalar("SELECT revision FROM public.authoring_workspace WHERE user_id = $1 FOR UPDATE", p);
            std::int64_t cur_rev = cur ? cur->as_i64() : 0;
            if (cur_rev != cmd.expected_revision) throw BusinessError(Rejection::Conflict, "Workspace revision changed.");
            out.revision = cur_rev + 1;
            std::array<pg::PgParam, 5> up = {
                pg::PgParam::uuid(admin.uuid), pg::PgParam::i64(out.revision),
                pg::PgParam::i32(cmd.active_article_id), pg::PgParam::i32_array(cmd.tabs), pg::PgParam::boolean(cmd.inspector_open),
            };
            auto ts = db.scalar(
                "INSERT INTO public.authoring_workspace "
                "(user_id, schema_version, revision, updated_at, active_article_id, tabs, inspector_open) "
                "VALUES ($1, 1, $2, pg_catalog.clock_timestamp(), $3, $4, $5) "
                "ON CONFLICT (user_id) DO UPDATE SET revision = EXCLUDED.revision, updated_at = EXCLUDED.updated_at, "
                "active_article_id = EXCLUDED.active_article_id, tabs = EXCLUDED.tabs, inspector_open = EXCLUDED.inspector_open "
                "RETURNING updated_at", up);
            if (ts) out.updated_at_unix_ms = ts->as_unix_ms();
        });
        auto resp = http::Response::aeds_owned(wire::Aeds::encode_record(out));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Command, true});

    // AuthoringWorkspaceGroups (GET + POST)
    router.add(Method::Get, wire::routes::AuthoringWorkspaceGroups, [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        std::array<pg::PgParam, 1> p = {pg::PgParam::uuid(admin.uuid)};
        auto rows = conn.get().query(
            "SELECT schema_version, revision, updated_at, active_article_id, tabs, inspector_open, "
            "       secondary_active_article_id, secondary_tabs, focused_group "
            "FROM public.authoring_workspace WHERE user_id = $1", p);
        wire::AuthoringWorkspaceGroups out{1, 0, 0, 0, {}, 0, false, 0, {}, 0};
        if (!rows.empty()) {
            out.schema_version = rows[0][0].as_i32(1);
            out.revision = rows[0][1].as_i64();
            out.updated_at_unix_ms = rows[0][2].as_unix_ms();
            out.active_article_id = rows[0][3].as_i32();
            out.tabs = rows[0][4].as_i32_array();
            out.inspector_open = rows[0][5].as_bool();
            out.secondary_active_article_id = rows[0][6].as_i32();
            out.secondary_tabs = rows[0][7].as_i32_array();
            out.focused_group = rows[0][8].as_i32();
        }
        auto resp = http::Response::aeds_owned(wire::Aeds::encode_record(out));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Query, true});

    router.add(Method::Post, wire::routes::AuthoringWorkspaceGroups, [&runtime](const http::Request& req) {
        auto cmd = wire::Aeds::decode_record<wire::AuthoringWorkspaceGroupsCommand>(
            req.require_aeds_body(wire::limits::MaxAuthoringWorkspaceGroupsCommandFrameBytes),
            wire::limits::MaxAuthoringWorkspaceGroupsCommandFrameBytes);
        if (cmd.tabs.size() + cmd.secondary_tabs.size() > wire::limits::AuthoringWorkspaceTabs ||
            cmd.focused_group < 0 || cmd.focused_group > 1 ||
            (cmd.focused_group == 1 && cmd.secondary_active_article_id <= 0)) {
            throw BusinessError(Rejection::Invalid, "Invalid authoring workspace groups.");
        }
        std::unordered_set<std::int32_t> seen;
        validate_workspace_pane(cmd.active_article_id, cmd.tabs, seen);
        validate_workspace_pane(cmd.secondary_active_article_id, cmd.secondary_tabs, seen);

        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, false);
        wire::AuthoringWorkspaceGroups out{
            1, 1, unix_ms_now(), cmd.active_article_id, cmd.tabs, 0, cmd.inspector_open,
            cmd.secondary_active_article_id, cmd.secondary_tabs, cmd.focused_group
        };

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 1> p = {pg::PgParam::uuid(admin.uuid)};
            auto cur = db.scalar("SELECT revision FROM public.authoring_workspace WHERE user_id = $1 FOR UPDATE", p);
            std::int64_t cur_rev = cur ? cur->as_i64() : 0;
            if (cur_rev != cmd.expected_revision) throw BusinessError(Rejection::Conflict, "Workspace revision changed.");
            out.revision = cur_rev + 1;
            std::array<pg::PgParam, 8> up = {
                pg::PgParam::uuid(admin.uuid), pg::PgParam::i64(out.revision),
                pg::PgParam::i32(cmd.active_article_id), pg::PgParam::i32_array(cmd.tabs),
                pg::PgParam::boolean(cmd.inspector_open), pg::PgParam::i32(cmd.secondary_active_article_id),
                pg::PgParam::i32_array(cmd.secondary_tabs), pg::PgParam::i32(cmd.focused_group),
            };
            auto ts = db.scalar(
                "INSERT INTO public.authoring_workspace "
                "(user_id, schema_version, revision, updated_at, active_article_id, tabs, inspector_open, "
                " secondary_active_article_id, secondary_tabs, focused_group) "
                "VALUES ($1, 1, $2, pg_catalog.clock_timestamp(), $3, $4, $5, $6, $7, $8) "
                "ON CONFLICT (user_id) DO UPDATE SET revision = EXCLUDED.revision, updated_at = EXCLUDED.updated_at, "
                "active_article_id = EXCLUDED.active_article_id, tabs = EXCLUDED.tabs, inspector_open = EXCLUDED.inspector_open, "
                "secondary_active_article_id = EXCLUDED.secondary_active_article_id, secondary_tabs = EXCLUDED.secondary_tabs, "
                "focused_group = EXCLUDED.focused_group RETURNING updated_at", up);
            if (ts) out.updated_at_unix_ms = ts->as_unix_ms();
        });
        auto resp = http::Response::aeds_owned(wire::Aeds::encode_record(out));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Command, true});

    // AuthorRecentOpens (GET + POST)
    router.add(Method::Get, wire::routes::AuthorRecentOpens, [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        Uuid site_id = get_recovery_site_id(conn.get());
        auto cur_q = req.query_bounded("cursor", wire::limits::AuthorRecentOpenCursorChars);
        std::int64_t before_seq = cur_q ? parse_i64(*cur_q).value_or(0) : 0;

        std::array<pg::PgParam, 3> p = {pg::PgParam::uuid(site_id), pg::PgParam::uuid(admin.uuid), pg::PgParam::i64(before_seq)};
        auto col_c = conn.get().scalar("SELECT revision FROM public.author_recent_open_collection WHERE site_id = $1 AND owner_id = $2",
                                       std::span<const pg::PgParam>(p.data(), 2));
        auto rows = conn.get().query(
            "SELECT r.article_id, r.article_revision, r.sequence, r.opened_at, a.title, a.published_revision IS NOT NULL "
            "FROM public.author_recent_open r "
            "JOIN public.article a ON a.id = r.article_id "
            "WHERE r.site_id = $1 AND r.owner_id = $2 AND NOT a.deleted AND ($3 = 0 OR r.sequence < $3) "
            "ORDER BY r.sequence DESC LIMIT 21", p);

        bool has_more = rows.row_count() > wire::limits::AuthorRecentOpenPageSize;
        std::size_t cnt = std::min<std::size_t>(wire::limits::AuthorRecentOpenPageSize, rows.row_count());
        std::string next_cur = (has_more && cnt > 0) ? std::to_string(rows[cnt - 1][2].as_i64()) : "";

        wire::Writer w;
        w.i32(1).i64(col_c ? col_c->as_i64() : 0).text(next_cur, wire::limits::AuthorRecentOpenCursorChars);
        w.i32(static_cast<std::int32_t>(cnt));
        for (std::size_t i = 0; i < cnt; ++i) {
            w.i32(rows[i][0].as_i32()).i64(rows[i][1].as_i64()).i64(rows[i][3].as_unix_ms())
             .text(rows[i][4].as_str(), wire::limits::TitleBytes).boolean(rows[i][5].as_bool());
        }
        auto resp = http::Response::aeds_owned(wire::Aeds::encode(wire::FrameType::AuthorRecentOpenPage, w.written()));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Query, true});

    router.add(Method::Post, wire::routes::AuthorRecentOpens, [&runtime](const http::Request& req) {
        auto cmd = wire::Aeds::decode_record<wire::AuthorRecentOpenCommand>(
            req.require_aeds_body(wire::limits::MaxAuthorRecentOpenCommandFrameBytes),
            wire::limits::MaxAuthorRecentOpenCommandFrameBytes);
        if (cmd.request_id.is_empty() || cmd.article_id <= 0 || cmd.article_revision <= 0) {
            throw BusinessError(Rejection::Invalid, "Invalid recent open command.");
        }
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, false);
        wire::AuthorRecentOpenReceipt out{};

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            Uuid site_id = get_recovery_site_id(db);
            std::array<pg::PgParam, 3> ep = {pg::PgParam::uuid(site_id), pg::PgParam::uuid(admin.uuid), pg::PgParam::uuid(cmd.request_id)};
            auto ex = db.query(
                "SELECT article_id, article_revision, sequence, opened_at "
                "FROM public.author_recent_open_receipt WHERE site_id = $1 AND owner_id = $2 AND request_id = $3", ep);
            if (!ex.empty()) {
                out = wire::AuthorRecentOpenReceipt{1, ex[0][2].as_i64(), cmd.request_id, ex[0][0].as_i32(), ex[0][1].as_i64(), ex[0][3].as_unix_ms()};
                return;
            }
            std::array<pg::PgParam, 2> sp = {pg::PgParam::uuid(site_id), pg::PgParam::uuid(admin.uuid)};
            auto seq = db.scalar(
                "INSERT INTO public.author_recent_open_collection (site_id, owner_id, revision) VALUES ($1, $2, 1) "
                "ON CONFLICT (site_id, owner_id) DO UPDATE SET revision = public.author_recent_open_collection.revision + 1 RETURNING revision",
                sp)->as_i64();
            std::array<pg::PgParam, 5> up = {
                pg::PgParam::uuid(site_id), pg::PgParam::uuid(admin.uuid),
                pg::PgParam::i32(cmd.article_id), pg::PgParam::i64(cmd.article_revision), pg::PgParam::i64(seq),
            };
            auto ts = db.scalar(
                "INSERT INTO public.author_recent_open (site_id, owner_id, article_id, article_revision, sequence, opened_at) "
                "VALUES ($1, $2, $3, $4, $5, pg_catalog.clock_timestamp()) "
                "ON CONFLICT (site_id, owner_id, article_id) DO UPDATE SET "
                "article_revision = EXCLUDED.article_revision, sequence = EXCLUDED.sequence, opened_at = EXCLUDED.opened_at RETURNING opened_at",
                up);
            std::int64_t opened_ms = ts ? ts->as_unix_ms() : unix_ms_now();
            std::array<pg::PgParam, 7> rp = {
                pg::PgParam::uuid(site_id), pg::PgParam::uuid(admin.uuid), pg::PgParam::uuid(cmd.request_id),
                pg::PgParam::i32(cmd.article_id), pg::PgParam::i64(cmd.article_revision),
                pg::PgParam::i64(seq), pg::PgParam::timestamptz_ms(opened_ms),
            };
            db.execute(
                "INSERT INTO public.author_recent_open_receipt (site_id, owner_id, request_id, article_id, article_revision, sequence, opened_at) "
                "VALUES ($1, $2, $3, $4, $5, $6, $7)", rp);
            out = wire::AuthorRecentOpenReceipt{1, seq, cmd.request_id, cmd.article_id, cmd.article_revision, opened_ms};
        });
        auto resp = http::Response::aeds_owned(wire::Aeds::encode_record(out));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Command, true});

    // AuthorTextSearch (POST /api/v2/authoring/full-text/search.aeds)
    router.add(Method::Post, wire::routes::AuthorTextSearch, [&runtime](const http::Request& req) {
        auto raw = req.require_aeds_body(wire::limits::MaxAuthorTextPropertyTextMixedQueryFrameBytes);
        wire::FrameType ftype{};
        auto pay = wire::Aeds::decode_any(raw, ftype);
        wire::Reader r(pay);
        std::string query = r.text(wire::limits::AuthorTextSearchQueryBytes);
        std::string cursor = (r.remaining().size() >= 4) ? r.text(wire::limits::AuthorTextRankedCursorChars) : "";

        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);

        // Opportunistically ensure caller's drafts are indexed for instant search consistency
        auto qtoks = tokenize_author_text(query, 16);
        std::string pat = query.empty() ? "" : ("%" + escape_like(query) + "%");
        std::int32_t after_id = parse_i32(cursor).value_or(0);

        std::array<pg::PgParam, 4> p = {
            pg::PgParam::uuid(admin.uuid), pg::PgParam::text(query), pg::PgParam::text(pat), pg::PgParam::i32(after_id),
        };
        auto rows = conn.get().query(
            "SELECT a.id, a.revision, a.title, a.body, a.published_revision IS NOT NULL, a.updated_at "
            "FROM public.article a "
            "LEFT JOIN public.article_revision ar ON ar.article_id = a.id AND ar.revision = a.revision "
            "WHERE a.owner_id = $1 AND NOT a.deleted "
            "  AND ($2 = '' OR a.title ILIKE $3 ESCAPE '\\' OR a.body ILIKE $3 ESCAPE '\\' OR COALESCE(ar.author_summary, '') ILIKE $3 ESCAPE '\\') "
            "  AND ($4 = 0 OR a.id < $4) "
            "ORDER BY a.id DESC LIMIT 21", p);

        bool has_more = rows.row_count() > wire::limits::AuthorTextSearchRows;
        std::size_t cnt = std::min<std::size_t>(wire::limits::AuthorTextSearchRows, rows.row_count());
        wire::Writer w;
        w.boolean(true).boolean(has_more); // ready, has_more
        w.i32(static_cast<std::int32_t>(cnt));
        for (std::size_t i = 0; i < cnt; ++i) {
            std::string body_txt = rows[i][3].as_str();
            std::string snip = body_txt.size() > 240 ? body_txt.substr(0, 240) : body_txt;
            w.i32(rows[i][0].as_i32()).i64(rows[i][1].as_i64())
             .text(rows[i][2].as_str(), wire::limits::TitleBytes)
             .text(snip, wire::limits::AuthorTextSearchSnippetBytes)
             .boolean(rows[i][4].as_bool())
             .i64(rows[i][5].as_unix_ms());
        }
        (void)ftype;
        (void)qtoks;
        auto resp = http::Response::aeds_owned(wire::Aeds::encode(wire::FrameType::AuthorTextSearchPage, w.written()));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Query, true});
}

} // namespace fsus::server
