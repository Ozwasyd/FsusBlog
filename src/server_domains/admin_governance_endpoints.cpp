module fsus.server.domains;

import std;
import fsus.types;
import fsus.sys;
import fsus.crypto;
import fsus.json;
import fsus.aeds;
import fsus.contracts;
import fsus.pg;
import fsus.http;
import fsus.server.context;

namespace fsus::server {

namespace {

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

[[nodiscard]] http::Response issue_gov_pow(ServerRuntimeContext& runtime, const http::Request& req, std::string_view scope) {
    return runtime.issue_scoped_pow(req, scope);
}

void consume_gov_pow(ServerRuntimeContext& runtime, pg::PgConnection& db, const http::Request& req, std::string_view scope) {
    runtime.verify_and_consume_scoped_pow(db, req, scope);
}

void copy_rev_meta_gov(pg::PgConnection& db, std::int32_t article_id, std::int64_t from_rev, std::int64_t to_rev) {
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

// Ensure rights + responsibility snapshots exist for admin rollback/archive/trash-publish audit constraints
[[nodiscard]] std::pair<std::int64_t, std::int64_t> ensure_rollback_snapshots(
    pg::PgConnection& db,
    std::int32_t article_id,
    std::int64_t next_rev,
    std::int64_t pub_id,
    std::string_view actor_handle) {
    std::array<pg::PgParam, 2> rp = {pg::PgParam::i32(article_id), pg::PgParam::i64(next_rev)};
    if (!db.scalar("SELECT 1 FROM public.article_revision_rights WHERE article_id = $1 AND revision = $2", rp)) {
        db.execute(
            "INSERT INTO public.article_revision_rights "
            "(article_id, revision, enabled, license_type, copyright_holder, copyright_year, rights_statement, "
            " attribution_template, copy_policy, max_excerpt_chars, allow_code_copy, show_public_badge, proof_binding_enabled) "
            "VALUES ($1, $2, true, 'all-rights-reserved', 'Site Owner', 2026, '', '', 'allow', 0, true, false, false)", rp);
    }
    std::array<pg::PgParam, 3> prp = {pg::PgParam::i32(article_id), pg::PgParam::i64(pub_id), pg::PgParam::i64(next_rev)};
    auto rights_id = db.scalar(
        "INSERT INTO public.article_publication_rights (article_id, publication_id, revision) "
        "VALUES ($1, $2, $3) RETURNING id", prp)->as_i64();

    std::array<pg::PgParam, 3> resp_p = {
        pg::PgParam::i32(article_id), pg::PgParam::i64(next_rev), pg::PgParam::text(actor_handle)
    };
    auto resp_id = db.scalar(
        "INSERT INTO public.article_revision_responsibility "
        "(article_id, revision, responsible_party, basis, reference, recorded_by) "
        "VALUES ($1, $2, $3, 'admin-governance', 'admin-rollback', $3) "
        "ON CONFLICT (article_id, revision) DO UPDATE SET recorded_by = EXCLUDED.recorded_by RETURNING id",
        resp_p)->as_i64();
    return {rights_id, resp_id};
}

[[nodiscard]] std::int64_t append_gov_inbox_event(
    pg::PgConnection& db, Uuid account_id, std::int16_t kind, std::int64_t conv_id, std::int64_t msg_id) {
    std::array<pg::PgParam, 1> dp = {pg::PgParam::uuid(account_id)};
    auto seq = db.scalar(
        "INSERT INTO public.inbox_delivery (account_id, last_sequence) VALUES ($1, 1) "
        "ON CONFLICT (account_id) DO UPDATE SET last_sequence = public.inbox_delivery.last_sequence + 1 RETURNING last_sequence",
        dp)->as_i64();
    std::array<pg::PgParam, 5> ep = {
        pg::PgParam::uuid(account_id), pg::PgParam::i64(seq), pg::PgParam::i16(kind),
        pg::PgParam::i64(conv_id), pg::PgParam::i64(msg_id),
    };
    db.execute(
        "INSERT INTO public.inbox_event (account_id, sequence, kind, conversation_id, message_id, occurred_at) "
        "VALUES ($1, $2, $3, $4, $5, pg_catalog.clock_timestamp())", ep);
    return seq;
}

void write_admin_inbox_row(
    wire::Writer& w,
    std::int64_t id,
    Uuid account,
    std::string_view subject,
    std::int32_t status,
    bool is_system,
    std::int64_t updated_ms,
    std::int32_t unread_count,
    bool shared) {
    w.i64(id).uuid(account).text(subject, 640).i32(status).boolean(is_system).i64(updated_ms);
    if (shared) {
        w.i32(unread_count);
    }
}

[[nodiscard]] std::string encode_admin_inbox_cursor64(
    std::span<const std::uint8_t> key, std::int64_t primary_id, std::int64_t aux = 0) {
    std::array<std::uint8_t, 48> raw{};
    write_i64_le(raw.data() + 0, primary_id);
    write_i64_le(raw.data() + 8, aux);
    auto mac = crypto::hmac_sha256(key, std::span<const std::uint8_t>(raw.data(), 16));
    std::memcpy(raw.data() + 16, mac.data(), 32);
    return base64url_encode(raw); // 48B -> exact 64 base64url chars
}

[[nodiscard]] std::optional<std::pair<std::int64_t, std::int64_t>> decode_admin_inbox_cursor64(
    std::span<const std::uint8_t> key, std::string_view token) {
    if (token.size() == 64) {
        auto raw = base64url_decode(token);
        if (!raw || raw->size() != 48) return std::nullopt;
        auto mac = crypto::hmac_sha256(key, std::span<const std::uint8_t>(raw->data(), 16));
        if (!crypto::fixed_time_equals(std::span<const std::uint8_t>(raw->data() + 16, 32), mac)) return std::nullopt;
        return std::pair<std::int64_t, std::int64_t>{read_i64_le(raw->data()), read_i64_le(raw->data() + 8)};
    }
    if (auto num = parse_i64(token); num && *num > 0) return std::pair<std::int64_t, std::int64_t>{*num, 0};
    return std::nullopt;
}

[[nodiscard]] std::string encode_admin_inbox_activity_cursor75(
    std::span<const std::uint8_t> key, std::int64_t updated_ms, std::int64_t conv_id) {
    std::array<std::uint8_t, 56> raw{};
    write_i64_le(raw.data() + 0, updated_ms);
    write_i64_le(raw.data() + 8, conv_id);
    write_i64_le(raw.data() + 16, 1);
    auto mac = crypto::hmac_sha256(key, std::span<const std::uint8_t>(raw.data(), 24));
    std::memcpy(raw.data() + 24, mac.data(), 32);
    return base64url_encode(raw); // 56B -> exact 75 base64url chars
}

[[nodiscard]] std::optional<std::pair<std::int64_t, std::int64_t>> decode_admin_inbox_activity_cursor75(
    std::span<const std::uint8_t> key, std::string_view token) {
    if (token.size() != 75) return std::nullopt;
    auto raw = base64url_decode(token);
    if (!raw || raw->size() != 56) return std::nullopt;
    auto mac = crypto::hmac_sha256(key, std::span<const std::uint8_t>(raw->data(), 24));
    if (!crypto::fixed_time_equals(std::span<const std::uint8_t>(raw->data() + 24, 32), mac)) return std::nullopt;
    return std::pair<std::int64_t, std::int64_t>{read_i64_le(raw->data()), read_i64_le(raw->data() + 8)};
}

[[nodiscard]] http::Response make_admin_availability_204(const std::string& permission_session) {
    http::Response resp;
    resp.status = 204;
    resp.set_no_store();
    if (!permission_session.empty()) {
        resp.set_header(wire::headers::AdminPermissionSession, permission_session);
    }
    return resp;
}

} // namespace

http::Response handle_author_article_page_query(
    ServerRuntimeContext& runtime,
    const http::Request& req,
    bool owner_scoped) {
    auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
    auto admin = runtime.require_admin(conn.get(), req, false);

    auto scope_q = req.query_bounded("scope", 16).value_or("active");
    if (scope_q != "active" && scope_q != "trash") {
        throw BusinessError(Rejection::Invalid, "Invalid article scope.");
    }
    const bool trash = (scope_q == "trash");

    auto state_q = req.query_bounded("state", 16).value_or("");
    if (!state_q.empty() && state_q != "draft" && state_q != "scheduled" && state_q != "published" && state_q != "retracted") {
        throw BusinessError(Rejection::Invalid, "Invalid article state.");
    }
    auto kw = std::string(req.query_bounded("keyword", wire::limits::AuthorArticleKeywordChars).value_or(""));
    auto match_q = req.query_bounded("match", 32).value_or("title");
    const bool match_summary = (match_q == "title-summary");

    std::optional<std::int32_t> cat_id;
    if (auto cq = req.query_bounded("category", 12); cq && !cq->empty()) {
        cat_id = parse_i32(*cq);
        if (!cat_id || *cat_id <= 0) throw BusinessError(Rejection::Invalid, "Invalid category filter.");
    }
    std::optional<std::int32_t> tag_id;
    if (auto tq = req.query_bounded("tag", 12); tq && !tq->empty()) {
        tag_id = parse_i32(*tq);
        if (!tag_id || *tag_id <= 0) throw BusinessError(Rejection::Invalid, "Invalid tag filter.");
    }
    std::optional<std::int32_t> before_id;
    if (auto bq = req.query_bounded("before", 12); bq && !bq->empty()) {
        before_id = parse_i32(*bq);
        if (!before_id || *before_id <= 0) throw BusinessError(Rejection::Invalid, "Invalid before cursor.");
    } else if (auto aq = req.query_bounded("afterId", 12); aq && !aq->empty()) {
        before_id = parse_i32(*aq);
    }
    std::optional<std::int32_t> article_id;
    if (auto iq = req.query_bounded("article", 12); iq && !iq->empty()) {
        article_id = parse_i32(*iq);
        if (!article_id || *article_id <= 0) throw BusinessError(Rejection::Invalid, "Invalid article filter.");
    }

    std::string where = trash ? "WHERE a.deleted" : "WHERE NOT a.deleted";
    std::vector<pg::PgParam> params;
    if (owner_scoped) {
        params.push_back(pg::PgParam::uuid(admin.uuid));
        where += std::format(" AND a.owner_id = ${}", params.size());
    }
    if (!trash && !state_q.empty()) {
        if (state_q == "published") {
            where += " AND a.published_revision IS NOT NULL";
        } else if (state_q == "scheduled") {
            where += " AND a.published_revision IS NULL AND s.article_id IS NOT NULL";
        } else if (state_q == "retracted") {
            where += " AND a.published_revision IS NULL AND s.article_id IS NULL AND a.publication_count > 0";
        } else if (state_q == "draft") {
            where += " AND a.published_revision IS NULL AND s.article_id IS NULL AND a.publication_count = 0";
        }
    }
    if (!kw.empty()) {
        params.push_back(pg::PgParam::text("%" + escape_like(kw) + "%"));
        std::size_t idx = params.size();
        if (match_summary) {
            where += std::format(" AND (a.title ILIKE ${0} ESCAPE '\\' OR COALESCE(ar.author_summary, '') ILIKE ${0} ESCAPE '\\')", idx);
        } else {
            where += std::format(" AND a.title ILIKE ${} ESCAPE '\\'", idx);
        }
    }
    if (cat_id) {
        params.push_back(pg::PgParam::i32(*cat_id));
        where += std::format(" AND arc.category_id = ${}", params.size());
    }
    if (tag_id) {
        params.push_back(pg::PgParam::i32(*tag_id));
        where += std::format(" AND EXISTS (SELECT 1 FROM public.article_revision_tag rt WHERE rt.article_id = a.id AND rt.revision = a.revision AND rt.tag_id = ${})", params.size());
    }
    if (article_id) {
        params.push_back(pg::PgParam::i32(*article_id));
        where += std::format(" AND a.id = ${}", params.size());
    }

    const std::string from_clause =
        "FROM public.article a "
        "LEFT JOIN public.article_revision ar ON ar.article_id = a.id AND ar.revision = a.revision "
        "LEFT JOIN public.article_schedule s ON s.article_id = a.id AND s.revision = a.revision AND s.due_at IS NOT NULL "
        "LEFT JOIN public.article_revision_category arc ON arc.article_id = a.id AND arc.revision = a.revision "
        "LEFT JOIN public.category c ON c.id = arc.category_id ";

    std::int32_t total = conn.get().scalar("SELECT COUNT(*)::int " + from_clause + where, params)->as_i32(0);

    std::string page_where = where;
    std::vector<pg::PgParam> page_params = params;
    if (before_id) {
        page_params.push_back(pg::PgParam::i32(*before_id));
        page_where += std::format(" AND a.id < ${}", page_params.size());
    }
    auto rows = conn.get().query(
        "SELECT a.id, a.revision, a.title, a.deleted, (a.published_revision IS NOT NULL) AS is_pub, "
        "       a.publication_count, a.updated_at, s.due_at, COALESCE(c.id, 0), COALESCE(c.name, '') " +
        from_clause + page_where + " ORDER BY a.id DESC LIMIT 21",
        page_params);

    const bool has_more = rows.row_count() > wire::limits::AuthorArticlePageSize;
    const std::size_t cnt = std::min<std::size_t>(wire::limits::AuthorArticlePageSize, rows.row_count());
    const std::int32_t next_id = (has_more && cnt > 0) ? rows[cnt - 1][0].as_i32() : 0;

    wire::Writer w;
    w.i32(std::max(total, static_cast<std::int32_t>(cnt)));
    w.i32(next_id);
    w.i32(static_cast<std::int32_t>(cnt));
    for (std::size_t i = 0; i < cnt; ++i) {
        const auto& r = rows[i];
        std::int32_t aid = r[0].as_i32();
        std::int64_t rev = r[1].as_i64();
        std::string title = r[2].as_str();
        bool del = r[3].as_bool();
        bool is_pub = r[4].as_bool();
        std::int32_t pub_cnt = r[5].as_i32();
        std::int64_t mod_ms = r[6].as_unix_ms();
        bool has_sched = !r[7].is_null;
        std::int64_t sched_ms = has_sched ? std::max<std::int64_t>(1, r[7].as_unix_ms()) : 0;
        std::int32_t state_code = 1; // 1=draft, 2=scheduled, 3=published, 4=retracted, 5=deleted
        if (del) { state_code = 5; sched_ms = 0; }
        else if (is_pub) { state_code = 3; sched_ms = 0; }
        else if (has_sched) { state_code = 2; }
        else if (pub_cnt > 0) { state_code = 4; sched_ms = 0; }
        else { state_code = 1; sched_ms = 0; }

        w.i32(aid).i64(rev).text(title.empty() ? "Untitled" : title, wire::limits::TitleBytes)
         .i32(state_code).i64(mod_ms).i64(sched_ms);
        std::int32_t cid = r[8].as_i32();
        std::string cname = r[9].as_str();
        if (cid > 0 && !cname.empty()) {
            w.i32(cid).text(cname, wire::limits::TaxonomyNameBytes);
        } else {
            w.i32(0);
        }
        std::array<pg::PgParam, 2> tp = {pg::PgParam::i32(aid), pg::PgParam::i64(rev)};
        auto trows = conn.get().query(
            "SELECT t.id, t.name FROM public.article_revision_tag rt "
            "JOIN public.tag t ON t.id = rt.tag_id "
            "WHERE rt.article_id = $1 AND rt.revision = $2 ORDER BY t.id ASC LIMIT 32", tp);
        w.i32(static_cast<std::int32_t>(trows.row_count()));
        for (const auto& tr : trows.rows) {
            w.i32(tr[0].as_i32()).text(tr[1].as_str(), wire::limits::TaxonomyNameBytes);
        }
    }
    auto resp = http::Response::aeds_owned(wire::Aeds::encode(wire::FrameType::AuthorArticlePage, w.written()));
    resp.set_no_store();
    resp.set_header(wire::headers::AdminPermissionSession, admin.permission_session);
    return resp;
}

void map_admin_governance_endpoints(http::Router& router, ServerRuntimeContext& runtime) {
    using http::Method;
    using http::RatePolicy;

    // =========================================================================
    // 1. Admin Article Inventory & Delete (2 routes)
    // =========================================================================
    router.add(Method::Get, wire::routes::AdminArticleInventory, [&runtime](const http::Request& req) {
        return handle_author_article_page_query(runtime, req, false);
    }, {RatePolicy::Query, true});

    router.add(Method::Post, wire::routes::AdminArticleDelete, [&runtime](const http::Request& req) {
        std::int32_t art_id = req.route_i32("id").value_or(0);
        if (art_id <= 0) throw BusinessError(Rejection::NotFound, "Article not found.");
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, true);

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 1> lp = {pg::PgParam::i32(art_id)};
            auto arows = db.query("SELECT revision, title, body, deleted FROM public.article WHERE id = $1 FOR UPDATE", lp);
            if (arows.empty()) throw BusinessError(Rejection::NotFound, "Article not found.");
            if (arows[0][3].as_bool()) return;
            std::int64_t cur_rev = arows[0][0].as_i64();
            std::int64_t next_rev = cur_rev + 1;
            std::array<pg::PgParam, 4> rp = {
                pg::PgParam::i32(art_id), pg::PgParam::i64(next_rev),
                pg::PgParam::text(arows[0][1].as_str()), pg::PgParam::text(arows[0][2].as_str()),
            };
            db.execute("INSERT INTO public.article_revision (article_id, revision, title, body, happened_at) VALUES ($1, $2, $3, $4, pg_catalog.clock_timestamp())", rp);
            copy_rev_meta_gov(db, art_id, cur_rev, next_rev);
            std::array<pg::PgParam, 2> up = {pg::PgParam::i64(next_rev), pg::PgParam::i32(art_id)};
            db.execute("UPDATE public.article SET revision = $1, published_revision = NULL, deleted = true, updated_at = pg_catalog.clock_timestamp() WHERE id = $2", up);
            db.execute("DELETE FROM public.article_publication WHERE article_id = $1", lp);
            std::array<pg::PgParam, 2> obp = {pg::PgParam::i32(art_id), pg::PgParam::i64(next_rev)};
            db.execute("INSERT INTO public.blog_outbox (article_id, revision, kind, processed_at) VALUES ($1, $2, 'delete', pg_catalog.clock_timestamp())", obp);
        });
        { auto rel = std::move(conn); }
        (void)runtime.publications.refresh_coalesced(runtime.pool);
        auto resp = http::Response::aeds_empty_success();
        resp.set_no_store();
        resp.set_header(wire::headers::AdminPermissionSession, admin.permission_session);
        return resp;
    }, {RatePolicy::Command, true});

    // =========================================================================
    // 2. Admin Article Rollback (5 routes: Availability, Preview, StepUp Begin/Complete, Execute)
    // =========================================================================
    router.add(Method::Get, wire::routes::AdminArticleRollbackAvailability, [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        return make_admin_availability_204(admin.permission_session);
    }, {RatePolicy::Query, true});

    router.add(Method::Get, wire::routes::AdminArticleRollbackPreview, [&runtime](const http::Request& req) {
        std::int32_t art_id = parse_i32(req.query_bounded("articleId", 10).value_or("")).value_or(0);
        std::int64_t src_rev = parse_i64(req.query_bounded("sourceRevision", 19).value_or("")).value_or(0);
        if (art_id <= 0 || src_rev <= 0) throw BusinessError(Rejection::Invalid, "Invalid rollback preview coordinates.");
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        std::array<pg::PgParam, 2> p = {pg::PgParam::i32(art_id), pg::PgParam::i64(src_rev)};
        auto arows = conn.get().query(
            "SELECT a.revision, COALESCE(ap.publication_id, 0), sr.title, COALESCE(h.publication_id, 0) "
            "FROM public.article a "
            "LEFT JOIN public.article_publication ap ON ap.article_id = a.id "
            "JOIN public.article_revision sr ON sr.article_id = a.id AND sr.revision = $2 "
            "LEFT JOIN public.article_publication_history h ON h.article_id = a.id AND h.revision = $2 "
            "WHERE a.id = $1 AND NOT a.deleted", p);
        if (arows.empty()) throw BusinessError(Rejection::NotFound, "Rollback target not found.");
        std::int64_t cur_pub = arows[0][1].as_i64();
        std::int64_t src_pub = arows[0][3].as_i64();
        bool ready = (cur_pub > 0 && src_pub > 0 && src_rev < arows[0][0].as_i64());
        wire::AdminArticleRollbackPreview prev{
            art_id, arows[0][0].as_i64(), cur_pub, src_rev, src_pub, arows[0][2].as_str(), ready, ready ? 0 : 1
        };
        auto resp = http::Response::aeds_owned(wire::Aeds::encode_record(prev));
        resp.set_no_store();
        resp.set_header(wire::headers::AdminPermissionSession, admin.permission_session);
        return resp;
    }, {RatePolicy::Query, true});

    router.add(Method::Post, wire::routes::AdminArticleRollbackStepUpBegin, [&runtime](const http::Request& req) {
        auto cmd = wire::Aeds::decode_record<wire::AdminArticleRollbackIntent>(
            req.require_aeds_body(wire::limits::MaxAdminArticleRollbackFrameBytes),
            wire::limits::MaxAdminArticleRollbackFrameBytes);
        auto fp = crypto::Sha256::hash(wire::Aeds::encode_record(cmd));
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        std::vector<std::uint8_t> frame;
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            frame = runtime.begin_admin_step_up(db, admin, AdminStepUpAction::PublishArticleRollback, fp);
        });
        auto resp = http::Response::aeds_owned(std::move(frame));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Command, true});

    router.add(Method::Post, wire::routes::AdminArticleRollbackStepUpComplete, [&runtime](const http::Request& req) {
        auto assertion = contracts::decode_passkey_login_complete_frame(
            req.require_aeds_body(wire::limits::MaxPasskeyFrameBytes), false);
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        std::vector<std::uint8_t> frame;
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            frame = runtime.complete_admin_step_up(db, admin, AdminStepUpAction::PublishArticleRollback, assertion);
        });
        auto resp = http::Response::aeds_owned(std::move(frame));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Command, true});

    router.add(Method::Post, wire::routes::AdminArticleRollbackExecute, [&runtime](const http::Request& req) {
        auto cmd = wire::Aeds::decode_record<wire::AdminArticleRollbackIntent>(
            req.require_aeds_body(wire::limits::MaxAdminArticleRollbackFrameBytes),
            wire::limits::MaxAdminArticleRollbackFrameBytes);
        if (cmd.article_id <= 0 || cmd.source_revision <= 0 || cmd.reason.size() < 8) {
            throw BusinessError(Rejection::Invalid, "Invalid administrator article rollback intent.");
        }
        auto fp = crypto::Sha256::hash(wire::Aeds::encode_record(cmd));
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, true);
        wire::AdminArticleRollbackReceipt receipt{};
        bool need_proof = false;

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 2> ep = {pg::PgParam::uuid(admin.uuid), pg::PgParam::uuid(cmd.idempotency_key)};
            auto ex = db.query(
                "SELECT fingerprint, article_id, revision, source_revision, previous_publication_id, publication_id, "
                "       publication_no, published_at, rights_snapshot_id, responsibility_snapshot_id "
                "FROM public.admin_article_rollback WHERE principal_id = $1 AND command_id = $2", ep);
            if (!ex.empty()) {
                if (!crypto::fixed_time_equals(ex[0][0].as_bytes(), fp)) throw BusinessError(Rejection::Conflict, "Command key conflict.");
                receipt = wire::AdminArticleRollbackReceipt{
                    ex[0][1].as_i32(), ex[0][2].as_i64(), ex[0][3].as_i64(), ex[0][4].as_i64(),
                    ex[0][5].as_i64(), ex[0][6].as_i32(), ex[0][7].as_unix_ms(), ex[0][8].as_i64(), ex[0][9].as_i64()
                };
                return;
            }
            if (!runtime.consume_admin_step_up_proof(db, admin, AdminStepUpAction::PublishArticleRollback,
                                                     req.header(wire::headers::MfaProof), fp)) {
                need_proof = true;
                return;
            }
            std::array<pg::PgParam, 1> ap = {pg::PgParam::i32(cmd.article_id)};
            auto arows = db.query(
                "SELECT a.revision, a.publication_count, ap.publication_id "
                "FROM public.article a JOIN public.article_publication ap ON ap.article_id = a.id "
                "WHERE a.id = $1 AND NOT a.deleted FOR UPDATE OF a, ap", ap);
            if (arows.empty() || arows[0][0].as_i64() != cmd.expected_revision || arows[0][2].as_i64() != cmd.expected_publication_id) {
                throw BusinessError(Rejection::Conflict, "Article publication state changed.");
            }
            std::array<pg::PgParam, 2> sp = {pg::PgParam::i32(cmd.article_id), pg::PgParam::i64(cmd.source_revision)};
            auto srows = db.query(
                "SELECT r.title, r.body, COALESCE(h.publication_id, $2) FROM public.article_revision r "
                "LEFT JOIN public.article_publication_history h ON h.article_id = r.article_id AND h.revision = r.revision "
                "WHERE r.article_id = $1 AND r.revision = $2", sp);
            if (srows.empty()) throw BusinessError(Rejection::NotFound, "Source revision not found.");

            std::int64_t next_rev = cmd.expected_revision + 1;
            std::int32_t next_pub_no = arows[0][1].as_i32() + 1;
            std::int64_t src_pub_id = std::max<std::int64_t>(1, srows[0][2].as_i64());

            std::array<pg::PgParam, 4> rp = {
                pg::PgParam::i32(cmd.article_id), pg::PgParam::i64(next_rev),
                pg::PgParam::text(srows[0][0].as_str()), pg::PgParam::text(srows[0][1].as_str()),
            };
            db.execute("INSERT INTO public.article_revision (article_id, revision, title, body, happened_at) VALUES ($1, $2, $3, $4, pg_catalog.clock_timestamp())", rp);
            copy_rev_meta_gov(db, cmd.article_id, cmd.source_revision, next_rev);

            std::array<pg::PgParam, 5> up = {
                pg::PgParam::i64(next_rev), pg::PgParam::text(srows[0][0].as_str()),
                pg::PgParam::text(srows[0][1].as_str()), pg::PgParam::i32(next_pub_no), pg::PgParam::i32(cmd.article_id),
            };
            db.execute(
                "UPDATE public.article SET revision = $1, published_revision = $1, title = $2, body = $3, "
                "publication_count = $4, updated_at = pg_catalog.clock_timestamp() WHERE id = $5", up);

            std::array<pg::PgParam, 3> pp = {pg::PgParam::i32(cmd.article_id), pg::PgParam::i64(next_rev), pg::PgParam::i32(next_pub_no)};
            auto pub_row = db.query(
                "UPDATE public.article_publication SET "
                "publication_id = nextval(pg_get_serial_sequence('public.article_publication', 'publication_id')), "
                "revision = $2, publication_no = $3, published_at = pg_catalog.clock_timestamp() "
                "WHERE article_id = $1 RETURNING publication_id, published_at", pp);
            std::int64_t new_pub_id = pub_row[0][0].as_i64();
            std::int64_t pub_ms = pub_row[0][1].as_unix_ms();

            auto [rights_id, resp_id] = ensure_rollback_snapshots(db, cmd.article_id, next_rev, new_pub_id, admin.handle_or_name);
            std::array<pg::PgParam, 15> aar = {
                pg::PgParam::uuid(admin.uuid), pg::PgParam::uuid(cmd.idempotency_key), pg::PgParam::bytea(fp),
                pg::PgParam::i32(cmd.article_id), pg::PgParam::i64(cmd.expected_revision), pg::PgParam::i64(cmd.source_revision),
                pg::PgParam::i64(next_rev), pg::PgParam::i64(src_pub_id), pg::PgParam::i64(cmd.expected_publication_id),
                pg::PgParam::i64(new_pub_id), pg::PgParam::i32(next_pub_no), pg::PgParam::timestamptz_ms(pub_ms),
                pg::PgParam::i64(rights_id), pg::PgParam::i64(resp_id), pg::PgParam::text(cmd.reason),
            };
            db.execute(
                "INSERT INTO public.admin_article_rollback "
                "(principal_id, command_id, fingerprint, article_id, previous_revision, source_revision, revision, "
                " source_publication_id, previous_publication_id, publication_id, publication_no, published_at, "
                " rights_snapshot_id, responsibility_snapshot_id, reason, destination) "
                "VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10, $11, $12, $13, $14, $15, 2)", aar);

            auto ev_no = db.scalar("SELECT COALESCE(MAX(event_no), 0) + 1 FROM public.article_publication_history WHERE article_id = $1", ap)->as_i32(1);
            std::array<pg::PgParam, 10> hp = {
                pg::PgParam::i32(cmd.article_id), pg::PgParam::i32(ev_no), pg::PgParam::i64(next_rev),
                pg::PgParam::i32(next_pub_no), pg::PgParam::i64(new_pub_id), pg::PgParam::i64(cmd.expected_publication_id),
                pg::PgParam::text(cmd.reason), pg::PgParam::timestamptz_ms(pub_ms),
                pg::PgParam::uuid(admin.uuid), pg::PgParam::uuid(cmd.idempotency_key),
            };
            db.execute(
                "INSERT INTO public.article_publication_history "
                "(article_id, event_no, revision, publication_no, publication_id, supersedes_id, kind, reason, happened_at, admin_actor_id, admin_command_id) "
                "VALUES ($1, $2, $3, $4, $5, $6, 'replace', $7, $8, $9, $10)", hp);
            materialize_publication_media(runtime, db, cmd.article_id, new_pub_id, next_rev);

            std::array<pg::PgParam, 2> obp = {pg::PgParam::i32(cmd.article_id), pg::PgParam::i64(next_rev)};
            db.execute("INSERT INTO public.blog_outbox (article_id, revision, kind, processed_at) VALUES ($1, $2, 'publish', pg_catalog.clock_timestamp())", obp);
            receipt = wire::AdminArticleRollbackReceipt{
                cmd.article_id, next_rev, cmd.source_revision, cmd.expected_publication_id,
                new_pub_id, next_pub_no, pub_ms, rights_id, resp_id
            };
        });
        if (need_proof) return http::Response::aeds_error(428, "MFA_PROOF_REQUIRED", {}, req.trace_id);
        { auto rel = std::move(conn); }
        (void)runtime.publications.refresh_coalesced(runtime.pool);
        auto resp = http::Response::aeds_owned(wire::Aeds::encode_record(receipt));
        resp.set_no_store();
        resp.set_header(wire::headers::AdminPermissionSession, admin.permission_session);
        return resp;
    }, {RatePolicy::Command, true});

    // =========================================================================
    // 3. Admin Article Draft Rollback (4 routes: Availability, StepUp Begin/Complete, Execute)
    // =========================================================================
    router.add(Method::Get, wire::routes::AdminArticleDraftRollbackAvailability, [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        return make_admin_availability_204(admin.permission_session);
    }, {RatePolicy::Query, true});

    router.add(Method::Post, wire::routes::AdminArticleDraftRollbackStepUpBegin, [&runtime](const http::Request& req) {
        auto cmd = wire::Aeds::decode_record<wire::AdminArticleDraftRollbackIntent>(
            req.require_aeds_body(wire::limits::MaxAdminArticleDraftRollbackFrameBytes),
            wire::limits::MaxAdminArticleDraftRollbackFrameBytes);
        auto fp = crypto::Sha256::hash(wire::Aeds::encode_record(cmd));
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        std::vector<std::uint8_t> frame;
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            frame = runtime.begin_admin_step_up(db, admin, AdminStepUpAction::DraftArticleRollback, fp);
        });
        auto resp = http::Response::aeds_owned(std::move(frame));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Command, true});

    router.add(Method::Post, wire::routes::AdminArticleDraftRollbackStepUpComplete, [&runtime](const http::Request& req) {
        auto assertion = contracts::decode_passkey_login_complete_frame(
            req.require_aeds_body(wire::limits::MaxPasskeyFrameBytes), false);
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        std::vector<std::uint8_t> frame;
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            frame = runtime.complete_admin_step_up(db, admin, AdminStepUpAction::DraftArticleRollback, assertion);
        });
        auto resp = http::Response::aeds_owned(std::move(frame));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Command, true});

    router.add(Method::Post, wire::routes::AdminArticleDraftRollbackExecute, [&runtime](const http::Request& req) {
        auto cmd = wire::Aeds::decode_record<wire::AdminArticleDraftRollbackIntent>(
            req.require_aeds_body(wire::limits::MaxAdminArticleDraftRollbackFrameBytes),
            wire::limits::MaxAdminArticleDraftRollbackFrameBytes);
        auto fp = crypto::Sha256::hash(wire::Aeds::encode_record(cmd));
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, true);
        wire::AdminArticleDraftRollbackReceipt receipt{};
        bool need_proof = false;

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            if (!runtime.consume_admin_step_up_proof(db, admin, AdminStepUpAction::DraftArticleRollback,
                                                     req.header(wire::headers::MfaProof), fp)) {
                need_proof = true;
                return;
            }
            std::array<pg::PgParam, 1> ap = {pg::PgParam::i32(cmd.article_id)};
            auto arows = db.query("SELECT revision, publication_count FROM public.article WHERE id = $1 AND NOT deleted FOR UPDATE", ap);
            if (arows.empty() || arows[0][0].as_i64() != cmd.expected_revision) throw BusinessError(Rejection::Conflict, "Article revision changed.");
            std::array<pg::PgParam, 2> sp = {pg::PgParam::i32(cmd.article_id), pg::PgParam::i64(cmd.source_revision)};
            auto srows = db.query("SELECT title, body FROM public.article_revision WHERE article_id = $1 AND revision = $2", sp);
            if (srows.empty()) throw BusinessError(Rejection::NotFound, "Source revision not found.");

            std::int64_t next_rev = cmd.expected_revision + 1;
            std::int32_t next_pub_no = arows[0][1].as_i32() + 1;
            std::array<pg::PgParam, 4> rp = {
                pg::PgParam::i32(cmd.article_id), pg::PgParam::i64(next_rev),
                pg::PgParam::text(srows[0][0].as_str()), pg::PgParam::text(srows[0][1].as_str()),
            };
            db.execute("INSERT INTO public.article_revision (article_id, revision, title, body, happened_at) VALUES ($1, $2, $3, $4, pg_catalog.clock_timestamp())", rp);
            copy_rev_meta_gov(db, cmd.article_id, cmd.source_revision, next_rev);
            std::array<pg::PgParam, 5> up = {
                pg::PgParam::i64(next_rev), pg::PgParam::text(srows[0][0].as_str()),
                pg::PgParam::text(srows[0][1].as_str()), pg::PgParam::i32(next_pub_no), pg::PgParam::i32(cmd.article_id),
            };
            db.execute(
                "UPDATE public.article SET revision = $1, published_revision = NULL, title = $2, body = $3, "
                "publication_count = $4, updated_at = pg_catalog.clock_timestamp() WHERE id = $5", up);
            db.execute("DELETE FROM public.article_publication WHERE article_id = $1", ap);

            auto rel_id = db.scalar("SELECT nextval(pg_get_serial_sequence('public.article_publication', 'publication_id'))")->as_i64();
            auto [rights_id, resp_id] = ensure_rollback_snapshots(db, cmd.article_id, next_rev, rel_id, admin.handle_or_name);
            const std::int64_t now_ms = unix_ms_now();
            std::array<pg::PgParam, 16> aar = {
                pg::PgParam::uuid(admin.uuid), pg::PgParam::uuid(cmd.idempotency_key), pg::PgParam::bytea(fp),
                pg::PgParam::i32(cmd.article_id), pg::PgParam::i64(cmd.expected_revision), pg::PgParam::i64(cmd.source_revision),
                pg::PgParam::i64(next_rev), pg::PgParam::i64(std::max<std::int64_t>(1, cmd.expected_publication_id)),
                pg::PgParam::i64(std::max<std::int64_t>(1, cmd.expected_publication_id)),
                pg::PgParam::i64(rel_id), pg::PgParam::i32(next_pub_no), pg::PgParam::timestamptz_ms(now_ms),
                pg::PgParam::i64(rights_id), pg::PgParam::i64(resp_id), pg::PgParam::text(cmd.reason),
                pg::PgParam::i32(cmd.target_status),
            };
            db.execute(
                "INSERT INTO public.admin_article_rollback "
                "(principal_id, command_id, fingerprint, article_id, previous_revision, source_revision, revision, "
                " source_publication_id, previous_publication_id, publication_id, publication_no, published_at, "
                " rights_snapshot_id, responsibility_snapshot_id, reason, destination) "
                "VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10, $11, $12, $13, $14, $15, $16)", aar);
            receipt = wire::AdminArticleDraftRollbackReceipt{
                cmd.article_id, next_rev, cmd.source_revision, cmd.expected_publication_id,
                rel_id, next_pub_no, now_ms, rights_id, resp_id, cmd.target_status
            };
        });
        if (need_proof) return http::Response::aeds_error(428, "MFA_PROOF_REQUIRED", {}, req.trace_id);
        { auto rel = std::move(conn); }
        (void)runtime.publications.refresh_coalesced(runtime.pool);
        auto resp = http::Response::aeds_owned(wire::Aeds::encode_record(receipt));
        resp.set_no_store();
        resp.set_header(wire::headers::AdminPermissionSession, admin.permission_session);
        return resp;
    }, {RatePolicy::Command, true});

    // =========================================================================
    // 4. Admin Article Trash Restore & Trash Publication (9 routes)
    // =========================================================================
    router.add(Method::Get, wire::routes::AdminArticleTrashRestoreAvailability, [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        return make_admin_availability_204(admin.permission_session);
    }, {RatePolicy::Query, true});

    router.add(Method::Post, wire::routes::AdminArticleTrashRestoreBegin, [&runtime](const http::Request& req) {
        auto cmd = wire::Aeds::decode_record<wire::AdminArticleTrashRestoreIntent>(
            req.require_aeds_body(wire::limits::AdminArticleTrashRestoreIntentFrameBytes),
            wire::limits::AdminArticleTrashRestoreIntentFrameBytes);
        auto fp = crypto::Sha256::hash(wire::Aeds::encode_record(cmd));
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        std::vector<std::uint8_t> frame;
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            frame = runtime.begin_admin_step_up(db, admin, AdminStepUpAction::RestoreArticleTrash, fp);
        });
        auto resp = http::Response::aeds_owned(std::move(frame));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Command, true});

    router.add(Method::Post, wire::routes::AdminArticleTrashRestoreComplete, [&runtime](const http::Request& req) {
        auto assertion = contracts::decode_passkey_login_complete_frame(
            req.require_aeds_body(wire::limits::MaxPasskeyFrameBytes), false);
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        std::vector<std::uint8_t> frame;
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            frame = runtime.complete_admin_step_up(db, admin, AdminStepUpAction::RestoreArticleTrash, assertion);
        });
        auto resp = http::Response::aeds_owned(std::move(frame));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Command, true});

    router.add(Method::Post, wire::routes::AdminArticleTrashRestoreExecute, [&runtime](const http::Request& req) {
        auto cmd = wire::Aeds::decode_record<wire::AdminArticleTrashRestoreIntent>(
            req.require_aeds_body(wire::limits::AdminArticleTrashRestoreIntentFrameBytes),
            wire::limits::AdminArticleTrashRestoreIntentFrameBytes);
        auto fp = crypto::Sha256::hash(wire::Aeds::encode_record(cmd));
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, true);
        wire::AdminArticleTrashRestoreReceipt receipt{};
        bool need_proof = false;

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 2> ep = {pg::PgParam::uuid(admin.uuid), pg::PgParam::uuid(cmd.idempotency_key)};
            auto ex = db.query("SELECT fingerprint, article_id, revision FROM public.admin_article_trash_restore WHERE principal_id = $1 AND command_id = $2", ep);
            if (!ex.empty()) {
                if (!crypto::fixed_time_equals(ex[0][0].as_bytes(), fp)) throw BusinessError(Rejection::Conflict, "Command key conflict.");
                receipt = wire::AdminArticleTrashRestoreReceipt{ex[0][1].as_i32(), ex[0][2].as_i64()};
                return;
            }
            if (!runtime.consume_admin_step_up_proof(db, admin, AdminStepUpAction::RestoreArticleTrash,
                                                     req.header(wire::headers::MfaProof), fp)) {
                need_proof = true;
                return;
            }
            std::array<pg::PgParam, 1> ap = {pg::PgParam::i32(cmd.article_id)};
            auto arows = db.query("SELECT revision, title, body FROM public.article WHERE id = $1 AND deleted FOR UPDATE", ap);
            if (arows.empty() || arows[0][0].as_i64() != cmd.expected_revision) {
                throw BusinessError(Rejection::Conflict, "Deleted article not found or revision changed.");
            }
            std::int64_t next_rev = cmd.expected_revision + 1;
            std::array<pg::PgParam, 4> rp = {
                pg::PgParam::i32(cmd.article_id), pg::PgParam::i64(next_rev),
                pg::PgParam::text(arows[0][1].as_str()), pg::PgParam::text(arows[0][2].as_str()),
            };
            db.execute("INSERT INTO public.article_revision (article_id, revision, title, body, happened_at) VALUES ($1, $2, $3, $4, pg_catalog.clock_timestamp())", rp);
            copy_rev_meta_gov(db, cmd.article_id, cmd.expected_revision, next_rev);
            std::array<pg::PgParam, 2> up = {pg::PgParam::i64(next_rev), pg::PgParam::i32(cmd.article_id)};
            db.execute("UPDATE public.article SET revision = $1, deleted = false, updated_at = pg_catalog.clock_timestamp() WHERE id = $2", up);
            std::array<pg::PgParam, 6> trp = {
                pg::PgParam::uuid(admin.uuid), pg::PgParam::uuid(cmd.idempotency_key), pg::PgParam::bytea(fp),
                pg::PgParam::i32(cmd.article_id), pg::PgParam::i64(cmd.expected_revision), pg::PgParam::i64(next_rev),
            };
            db.execute(
                "INSERT INTO public.admin_article_trash_restore (principal_id, command_id, fingerprint, article_id, previous_revision, revision) "
                "VALUES ($1, $2, $3, $4, $5, $6)", trp);
            receipt = wire::AdminArticleTrashRestoreReceipt{cmd.article_id, next_rev};
        });
        if (need_proof) return http::Response::aeds_error(428, "MFA_PROOF_REQUIRED", {}, req.trace_id);
        auto resp = http::Response::aeds_owned(wire::Aeds::encode_record(receipt));
        resp.set_no_store();
        resp.set_header(wire::headers::AdminPermissionSession, admin.permission_session);
        return resp;
    }, {RatePolicy::Command, true});

    router.add(Method::Get, wire::routes::AdminArticleTrashPublicationAvailability, [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        return make_admin_availability_204(admin.permission_session);
    }, {RatePolicy::Query, true});

    router.add(Method::Get, wire::routes::AdminArticleTrashPublicationPreview, [&runtime](const http::Request& req) {
        std::int32_t art_id = parse_i32(req.query_bounded("articleId", 10).value_or("")).value_or(0);
        if (art_id <= 0) throw BusinessError(Rejection::Invalid, "Invalid article id.");
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        std::array<pg::PgParam, 1> p = {pg::PgParam::i32(art_id)};
        auto rows = conn.get().query(
            "SELECT a.revision, h.revision, h.publication_id, r.title "
            "FROM public.article a "
            "JOIN public.article_publication_history h ON h.article_id = a.id AND h.publication_id IS NOT NULL "
            "JOIN public.article_revision r ON r.article_id = a.id AND r.revision = h.revision "
            "WHERE a.id = $1 AND a.deleted ORDER BY h.event_no DESC LIMIT 1", p);
        if (rows.empty()) throw BusinessError(Rejection::NotFound, "Trashed article publication not found.");
        wire::AdminArticleTrashPublicationPreview prev{
            art_id, rows[0][0].as_i64(), rows[0][1].as_i64(), rows[0][2].as_i64(), rows[0][3].as_str()
        };
        auto resp = http::Response::aeds_owned(wire::Aeds::encode_record(prev));
        resp.set_no_store();
        resp.set_header(wire::headers::AdminPermissionSession, admin.permission_session);
        return resp;
    }, {RatePolicy::Query, true});

    router.add(Method::Post, wire::routes::AdminArticleTrashPublicationBegin, [&runtime](const http::Request& req) {
        auto cmd = wire::Aeds::decode_record<wire::AdminArticleTrashPublicationIntent>(req.require_aeds_body(4096), 4096);
        auto fp = crypto::Sha256::hash(wire::Aeds::encode_record(cmd));
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        std::vector<std::uint8_t> frame;
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            frame = runtime.begin_admin_step_up(db, admin, AdminStepUpAction::RestoreDeletedPublication, fp);
        });
        auto resp = http::Response::aeds_owned(std::move(frame));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Command, true});

    router.add(Method::Post, wire::routes::AdminArticleTrashPublicationComplete, [&runtime](const http::Request& req) {
        auto assertion = contracts::decode_passkey_login_complete_frame(
            req.require_aeds_body(wire::limits::MaxPasskeyFrameBytes), false);
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        std::vector<std::uint8_t> frame;
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            frame = runtime.complete_admin_step_up(db, admin, AdminStepUpAction::RestoreDeletedPublication, assertion);
        });
        auto resp = http::Response::aeds_owned(std::move(frame));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Command, true});

    router.add(Method::Post, wire::routes::AdminArticleTrashPublicationExecute, [&runtime](const http::Request& req) {
        auto cmd = wire::Aeds::decode_record<wire::AdminArticleTrashPublicationIntent>(req.require_aeds_body(4096), 4096);
        auto fp = crypto::Sha256::hash(wire::Aeds::encode_record(cmd));
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, true);
        wire::AdminArticleTrashPublicationReceipt receipt{};
        bool need_proof = false;

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            if (!runtime.consume_admin_step_up_proof(db, admin, AdminStepUpAction::RestoreDeletedPublication,
                                                     req.header(wire::headers::MfaProof), fp)) {
                need_proof = true;
                return;
            }
            std::array<pg::PgParam, 1> ap = {pg::PgParam::i32(cmd.article_id)};
            auto arows = db.query("SELECT revision, publication_count FROM public.article WHERE id = $1 AND deleted FOR UPDATE", ap);
            if (arows.empty() || arows[0][0].as_i64() != cmd.expected_revision) throw BusinessError(Rejection::Conflict, "Article revision changed.");
            std::array<pg::PgParam, 2> sp = {pg::PgParam::i32(cmd.article_id), pg::PgParam::i64(cmd.source_revision)};
            auto srows = db.query("SELECT title, body FROM public.article_revision WHERE article_id = $1 AND revision = $2", sp);
            if (srows.empty()) throw BusinessError(Rejection::NotFound, "Source revision not found.");

            std::int64_t next_rev = cmd.expected_revision + 1;
            std::int32_t next_pub_no = arows[0][1].as_i32() + 1;
            std::array<pg::PgParam, 4> rp = {
                pg::PgParam::i32(cmd.article_id), pg::PgParam::i64(next_rev),
                pg::PgParam::text(srows[0][0].as_str()), pg::PgParam::text(srows[0][1].as_str()),
            };
            db.execute("INSERT INTO public.article_revision (article_id, revision, title, body, happened_at) VALUES ($1, $2, $3, $4, pg_catalog.clock_timestamp())", rp);
            copy_rev_meta_gov(db, cmd.article_id, cmd.source_revision, next_rev);
            std::array<pg::PgParam, 5> up = {
                pg::PgParam::i64(next_rev), pg::PgParam::text(srows[0][0].as_str()),
                pg::PgParam::text(srows[0][1].as_str()), pg::PgParam::i32(next_pub_no), pg::PgParam::i32(cmd.article_id),
            };
            db.execute(
                "UPDATE public.article SET revision = $1, published_revision = $1, deleted = false, title = $2, body = $3, "
                "publication_count = $4, updated_at = pg_catalog.clock_timestamp() WHERE id = $5", up);
            std::array<pg::PgParam, 3> pp = {pg::PgParam::i32(cmd.article_id), pg::PgParam::i64(next_rev), pg::PgParam::i32(next_pub_no)};
            auto new_pub_id = db.scalar(
                "INSERT INTO public.article_publication (article_id, revision, publication_no, published_at) "
                "VALUES ($1, $2, $3, pg_catalog.clock_timestamp()) "
                "ON CONFLICT (article_id) DO UPDATE SET publication_id = nextval(pg_get_serial_sequence('public.article_publication', 'publication_id')), "
                "revision = EXCLUDED.revision, publication_no = EXCLUDED.publication_no, published_at = EXCLUDED.published_at RETURNING publication_id",
                pp)->as_i64();
            auto [rights_id, resp_id] = ensure_rollback_snapshots(db, cmd.article_id, next_rev, new_pub_id, admin.handle_or_name);
            std::array<pg::PgParam, 15> aar = {
                pg::PgParam::uuid(admin.uuid), pg::PgParam::uuid(cmd.idempotency_key), pg::PgParam::bytea(fp),
                pg::PgParam::i32(cmd.article_id), pg::PgParam::i64(cmd.expected_revision), pg::PgParam::i64(cmd.source_revision),
                pg::PgParam::i64(next_rev), pg::PgParam::i64(cmd.source_publication_id), pg::PgParam::i64(cmd.source_publication_id),
                pg::PgParam::i64(new_pub_id), pg::PgParam::i32(next_pub_no), pg::PgParam::timestamptz_ms(unix_ms_now()),
                pg::PgParam::i64(rights_id), pg::PgParam::i64(resp_id), pg::PgParam::text(cmd.reason),
            };
            db.execute(
                "INSERT INTO public.admin_article_rollback "
                "(principal_id, command_id, fingerprint, article_id, previous_revision, source_revision, revision, "
                " source_publication_id, previous_publication_id, publication_id, publication_no, published_at, "
                " rights_snapshot_id, responsibility_snapshot_id, reason, destination, from_trash) "
                "VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10, $11, $12, $13, $14, $15, 2, true)", aar);
            materialize_publication_media(runtime, db, cmd.article_id, new_pub_id, next_rev);
            receipt = wire::AdminArticleTrashPublicationReceipt{
                cmd.article_id, next_rev, cmd.source_revision, cmd.source_publication_id, new_pub_id
            };
        });
        if (need_proof) return http::Response::aeds_error(428, "MFA_PROOF_REQUIRED", {}, req.trace_id);
        { auto rel = std::move(conn); }
        (void)runtime.publications.refresh_coalesced(runtime.pool);
        auto resp = http::Response::aeds_owned(wire::Aeds::encode_record(receipt));
        resp.set_no_store();
        resp.set_header(wire::headers::AdminPermissionSession, admin.permission_session);
        return resp;
    }, {RatePolicy::Command, true});

    // =========================================================================
    // 5. Admin Article Archive (6 routes: Availability, Page, Preview, StepUp Begin/Complete, Execute)
    // =========================================================================
    router.add(Method::Get, wire::routes::AdminArticleArchiveAvailability, [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        return make_admin_availability_204(admin.permission_session);
    }, {RatePolicy::Query, true});

    router.add(Method::Get, wire::routes::AdminArticleArchivePage, [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        auto before_q = req.query_bounded("before", 10);
        if (!before_q) before_q = req.query_bounded("beforeId", 10);
        std::int32_t before_id = before_q ? parse_i32(*before_q).value_or(0) : 0;
        std::array<pg::PgParam, 1> p = {pg::PgParam::i32(before_id)};
        auto rows = conn.get().query(
            "SELECT r.article_id, r.revision, r.publication_id, r.publication_no, r.published_at, a.title "
            "FROM public.admin_article_rollback r "
            "JOIN public.article a ON a.id = r.article_id AND a.revision = r.revision "
            "WHERE r.destination = 3 AND NOT a.deleted AND a.published_revision IS NULL "
            "  AND ($1 = 0 OR r.article_id < $1) "
            "ORDER BY r.article_id DESC LIMIT 21", p);
        bool has_more = rows.row_count() > wire::limits::AdminArticleArchivePageSize;
        std::size_t cnt = std::min<std::size_t>(wire::limits::AdminArticleArchivePageSize, rows.row_count());
        std::int32_t next_id = (has_more && cnt > 0) ? rows[cnt - 1][0].as_i32() : 0;
        wire::Writer w;
        w.i32(next_id).i32(static_cast<std::int32_t>(cnt));
        for (std::size_t i = 0; i < cnt; ++i) {
            w.i32(rows[i][0].as_i32()).i64(rows[i][1].as_i64()).i64(rows[i][2].as_i64())
             .i32(rows[i][3].as_i32()).i64(rows[i][4].as_unix_ms()).text(rows[i][5].as_str(), wire::limits::TitleBytes);
        }
        auto resp = http::Response::aeds_owned(wire::Aeds::encode(wire::FrameType::AdminArticleArchivePage, w.written()));
        resp.set_no_store();
        resp.set_header(wire::headers::AdminPermissionSession, admin.permission_session);
        return resp;
    }, {RatePolicy::Query, true});

    router.add(Method::Get, wire::routes::AdminArticleArchivePreview, [&runtime](const http::Request& req) {
        std::int32_t art_id = parse_i32(req.query_bounded("articleId", 10).value_or("")).value_or(0);
        if (art_id <= 0) throw BusinessError(Rejection::Invalid, "Invalid article id.");
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        std::array<pg::PgParam, 1> p = {pg::PgParam::i32(art_id)};
        auto rows = conn.get().query(
            "SELECT r.revision, r.publication_id, a.title, a.body "
            "FROM public.admin_article_rollback r JOIN public.article a ON a.id = r.article_id AND a.revision = r.revision "
            "WHERE r.article_id = $1 AND r.destination = 3 AND NOT a.deleted LIMIT 1", p);
        if (rows.empty()) throw BusinessError(Rejection::NotFound, "Archived article not found.");
        wire::AdminArticleArchivePreview prev{art_id, rows[0][0].as_i64(), rows[0][1].as_i64(), rows[0][2].as_str(), rows[0][3].as_str()};
        auto resp = http::Response::aeds_owned(wire::Aeds::encode_record(prev));
        resp.set_no_store();
        resp.set_header(wire::headers::AdminPermissionSession, admin.permission_session);
        return resp;
    }, {RatePolicy::Query, true});

    router.add(Method::Post, wire::routes::AdminArticleArchiveStepUpBegin, [&runtime](const http::Request& req) {
        auto cmd = wire::Aeds::decode_record<wire::AdminArticleArchiveIntent>(
            req.require_aeds_body(wire::limits::MaxAdminArticleArchiveFrameBytes),
            wire::limits::MaxAdminArticleArchiveFrameBytes);
        auto fp = crypto::Sha256::hash(wire::Aeds::encode_record(cmd));
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        std::vector<std::uint8_t> frame;
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            frame = runtime.begin_admin_step_up(db, admin, AdminStepUpAction::ArticleArchive, fp);
        });
        auto resp = http::Response::aeds_owned(std::move(frame));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Command, true});

    router.add(Method::Post, wire::routes::AdminArticleArchiveStepUpComplete, [&runtime](const http::Request& req) {
        auto assertion = contracts::decode_passkey_login_complete_frame(
            req.require_aeds_body(wire::limits::MaxPasskeyFrameBytes), false);
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        std::vector<std::uint8_t> frame;
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            frame = runtime.complete_admin_step_up(db, admin, AdminStepUpAction::ArticleArchive, assertion);
        });
        auto resp = http::Response::aeds_owned(std::move(frame));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Command, true});

    router.add(Method::Post, wire::routes::AdminArticleArchiveExecute, [&runtime](const http::Request& req) {
        auto cmd = wire::Aeds::decode_record<wire::AdminArticleArchiveIntent>(
            req.require_aeds_body(wire::limits::MaxAdminArticleArchiveFrameBytes),
            wire::limits::MaxAdminArticleArchiveFrameBytes);
        if (cmd.target_status != 2 && cmd.target_status != 3) throw BusinessError(Rejection::Invalid, "Invalid archive destination.");
        auto fp = crypto::Sha256::hash(wire::Aeds::encode_record(cmd));
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, true);
        wire::AdminArticleArchiveReceipt receipt{};
        bool need_proof = false;

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            if (!runtime.consume_admin_step_up_proof(db, admin, AdminStepUpAction::ArticleArchive,
                                                     req.header(wire::headers::MfaProof), fp)) {
                need_proof = true;
                return;
            }
            std::array<pg::PgParam, 1> ap = {pg::PgParam::i32(cmd.article_id)};
            auto arows = db.query("SELECT revision, publication_count, title, body FROM public.article WHERE id = $1 AND NOT deleted FOR UPDATE", ap);
            if (arows.empty() || arows[0][0].as_i64() != cmd.expected_revision) throw BusinessError(Rejection::Conflict, "Article revision changed.");
            std::int64_t next_rev = cmd.expected_revision + 1;
            std::int32_t next_pub_no = arows[0][1].as_i32() + 1;

            std::array<pg::PgParam, 4> rp = {
                pg::PgParam::i32(cmd.article_id), pg::PgParam::i64(next_rev),
                pg::PgParam::text(arows[0][2].as_str()), pg::PgParam::text(arows[0][3].as_str()),
            };
            db.execute("INSERT INTO public.article_revision (article_id, revision, title, body, happened_at) VALUES ($1, $2, $3, $4, pg_catalog.clock_timestamp())", rp);
            copy_rev_meta_gov(db, cmd.article_id, cmd.source_revision > 0 ? cmd.source_revision : cmd.expected_revision, next_rev);

            std::int64_t new_rel_id = 0;
            const bool to_published = (cmd.target_status == 2);
            if (to_published) {
                std::array<pg::PgParam, 3> up = {pg::PgParam::i64(next_rev), pg::PgParam::i32(next_pub_no), pg::PgParam::i32(cmd.article_id)};
                db.execute("UPDATE public.article SET revision = $1, published_revision = $1, publication_count = $2, updated_at = pg_catalog.clock_timestamp() WHERE id = $3", up);
                std::array<pg::PgParam, 3> pp = {pg::PgParam::i32(cmd.article_id), pg::PgParam::i64(next_rev), pg::PgParam::i32(next_pub_no)};
                new_rel_id = db.scalar(
                    "INSERT INTO public.article_publication (article_id, revision, publication_no, published_at) "
                    "VALUES ($1, $2, $3, pg_catalog.clock_timestamp()) "
                    "ON CONFLICT (article_id) DO UPDATE SET publication_id = nextval(pg_get_serial_sequence('public.article_publication', 'publication_id')), "
                    "revision = EXCLUDED.revision, publication_no = EXCLUDED.publication_no, published_at = EXCLUDED.published_at RETURNING publication_id",
                    pp)->as_i64();
            } else {
                std::array<pg::PgParam, 3> up = {pg::PgParam::i64(next_rev), pg::PgParam::i32(next_pub_no), pg::PgParam::i32(cmd.article_id)};
                db.execute("UPDATE public.article SET revision = $1, published_revision = NULL, publication_count = $2, updated_at = pg_catalog.clock_timestamp() WHERE id = $3", up);
                db.execute("DELETE FROM public.article_publication WHERE article_id = $1", ap);
                new_rel_id = db.scalar("SELECT nextval(pg_get_serial_sequence('public.article_publication', 'publication_id'))")->as_i64();
            }

            auto [rights_id, resp_id] = ensure_rollback_snapshots(db, cmd.article_id, next_rev, new_rel_id, admin.handle_or_name);
            const std::int64_t now_ms = unix_ms_now();
            std::array<pg::PgParam, 17> aar = {
                pg::PgParam::uuid(admin.uuid), pg::PgParam::uuid(cmd.idempotency_key), pg::PgParam::bytea(fp),
                pg::PgParam::i32(cmd.article_id), pg::PgParam::i64(cmd.expected_revision),
                pg::PgParam::i64(cmd.source_revision > 0 ? cmd.source_revision : cmd.expected_revision - 1),
                pg::PgParam::i64(next_rev), pg::PgParam::i64(std::max<std::int64_t>(1, cmd.expected_release_id)),
                pg::PgParam::i64(std::max<std::int64_t>(1, cmd.expected_release_id)),
                pg::PgParam::i64(new_rel_id), pg::PgParam::i32(next_pub_no), pg::PgParam::timestamptz_ms(now_ms),
                pg::PgParam::i64(rights_id), pg::PgParam::i64(resp_id), pg::PgParam::text(cmd.reason),
                pg::PgParam::i32(cmd.target_status), pg::PgParam::boolean(to_published),
            };
            db.execute(
                "INSERT INTO public.admin_article_rollback "
                "(principal_id, command_id, fingerprint, article_id, previous_revision, source_revision, revision, "
                " source_publication_id, previous_publication_id, publication_id, publication_no, published_at, "
                " rights_snapshot_id, responsibility_snapshot_id, reason, destination, from_archive) "
                "VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10, $11, $12, $13, $14, $15, $16, $17)", aar);
            receipt = wire::AdminArticleArchiveReceipt{
                cmd.article_id, next_rev, cmd.source_revision, cmd.expected_release_id, new_rel_id,
                next_pub_no, now_ms, rights_id, resp_id, cmd.target_status
            };
        });
        if (need_proof) return http::Response::aeds_error(428, "MFA_PROOF_REQUIRED", {}, req.trace_id);
        { auto rel = std::move(conn); }
        (void)runtime.publications.refresh_coalesced(runtime.pool);
        auto resp = http::Response::aeds_owned(wire::Aeds::encode_record(receipt));
        resp.set_no_store();
        resp.set_header(wire::headers::AdminPermissionSession, admin.permission_session);
        return resp;
    }, {RatePolicy::Command, true});

    // =========================================================================
    // 6. Admin Taxonomy CRUD (12 routes)
    // =========================================================================
    auto map_taxonomy_list = [&router, &runtime](std::string_view route, bool is_tag) {
        router.add(Method::Get, route, [&runtime, is_tag](const http::Request& req) {
            auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
            auto admin = runtime.require_admin(conn.get(), req, false);

            // V2 ?dependency=<id> query returns AdminTaxonomyDependencies (33070)
            if (auto dep_q = req.query_bounded("dependency", 12); dep_q && !dep_q->empty()) {
                auto dep_id = parse_i32(*dep_q);
                if (!dep_id || *dep_id <= 0) throw BusinessError(Rejection::Invalid, "Invalid taxonomy dependency ID.");
                std::array<pg::PgParam, 1> dp = {pg::PgParam::i32(*dep_id)};
                std::int32_t active_refs = 0, retained_only = 0, aliases = 0;
                if (is_tag) {
                    if (!conn.get().scalar("SELECT 1 FROM public.tag WHERE id = $1", dp)) {
                        throw BusinessError(Rejection::NotFound, "Tag not found.");
                    }
                    active_refs = conn.get().scalar(
                        "SELECT COUNT(DISTINCT a.id)::int FROM public.article_revision_tag art "
                        "JOIN public.article a ON a.id = art.article_id AND a.revision = art.revision WHERE art.tag_id = $1", dp)->as_i32(0);
                    std::int32_t total_refs = conn.get().scalar(
                        "SELECT COUNT(DISTINCT article_id)::int FROM public.article_revision_tag WHERE tag_id = $1", dp)->as_i32(0);
                    retained_only = std::max(0, total_refs - active_refs);
                    aliases = conn.get().scalar("SELECT COUNT(*)::int FROM public.tag_url_name WHERE tag_id = $1", dp)->as_i32(0);
                } else {
                    if (!conn.get().scalar("SELECT 1 FROM public.category WHERE id = $1", dp)) {
                        throw BusinessError(Rejection::NotFound, "Category not found.");
                    }
                    active_refs = conn.get().scalar(
                        "SELECT COUNT(DISTINCT a.id)::int FROM public.article_revision_category arc "
                        "JOIN public.article a ON a.id = arc.article_id AND a.revision = arc.revision WHERE arc.category_id = $1", dp)->as_i32(0);
                    std::int32_t total_refs = conn.get().scalar(
                        "SELECT COUNT(DISTINCT article_id)::int FROM public.article_revision_category WHERE category_id = $1", dp)->as_i32(0);
                    retained_only = std::max(0, total_refs - active_refs);
                }
                wire::Writer dw;
                dw.i32(*dep_id).i32(active_refs).i32(retained_only).i32(aliases);
                auto resp = http::Response::aeds_owned(wire::Aeds::encode(wire::FrameType::AdminTaxonomyDependencies, dw.written()));
                resp.set_no_store();
                resp.set_header(wire::headers::AdminPermissionSession, admin.permission_session);
                return resp;
            }

            auto after_q = req.query_bounded("after", 10);
            if (!after_q) after_q = req.query_bounded("afterId", 10);
            std::int32_t after_id = after_q ? parse_i32(*after_q).value_or(0) : 0;
            std::array<pg::PgParam, 1> p = {pg::PgParam::i32(after_id)};
            std::string sql = is_tag
                ? "SELECT t.id, t.name, "
                  "       COUNT(DISTINCT a.id) FILTER (WHERE a.published_revision IS NOT NULL AND NOT a.deleted)::int, "
                  "       COUNT(DISTINCT a.id) FILTER (WHERE a.published_revision IS NULL AND NOT a.deleted AND s.article_id IS NULL AND a.publication_count = 0)::int, "
                  "       COUNT(DISTINCT a.id) FILTER (WHERE a.published_revision IS NULL AND NOT a.deleted AND s.article_id IS NOT NULL)::int, "
                  "       COUNT(DISTINCT a.id) FILTER (WHERE a.published_revision IS NULL AND NOT a.deleted AND s.article_id IS NULL AND a.publication_count > 0)::int, "
                  "       COUNT(DISTINCT a.id) FILTER (WHERE a.deleted)::int, "
                  "       COUNT(DISTINCT art.article_id)::int "
                  "FROM public.tag t "
                  "LEFT JOIN public.article_revision_tag art ON art.tag_id = t.id "
                  "LEFT JOIN public.article a ON a.id = art.article_id AND a.revision = art.revision "
                  "LEFT JOIN public.article_schedule s ON s.article_id = a.id AND s.revision = a.revision AND s.due_at IS NOT NULL "
                  "WHERE ($1 = 0 OR t.id > $1) GROUP BY t.id, t.name ORDER BY t.id ASC LIMIT 25"
                : "SELECT c.id, c.name, "
                  "       COUNT(DISTINCT a.id) FILTER (WHERE a.published_revision IS NOT NULL AND NOT a.deleted)::int, "
                  "       COUNT(DISTINCT a.id) FILTER (WHERE a.published_revision IS NULL AND NOT a.deleted AND s.article_id IS NULL AND a.publication_count = 0)::int, "
                  "       COUNT(DISTINCT a.id) FILTER (WHERE a.published_revision IS NULL AND NOT a.deleted AND s.article_id IS NOT NULL)::int, "
                  "       COUNT(DISTINCT a.id) FILTER (WHERE a.published_revision IS NULL AND NOT a.deleted AND s.article_id IS NULL AND a.publication_count > 0)::int, "
                  "       COUNT(DISTINCT a.id) FILTER (WHERE a.deleted)::int, "
                  "       COUNT(DISTINCT arc.article_id)::int "
                  "FROM public.category c "
                  "LEFT JOIN public.article_revision_category arc ON arc.category_id = c.id "
                  "LEFT JOIN public.article a ON a.id = arc.article_id AND a.revision = arc.revision "
                  "LEFT JOIN public.article_schedule s ON s.article_id = a.id AND s.revision = a.revision AND s.due_at IS NOT NULL "
                  "WHERE ($1 = 0 OR c.id > $1) GROUP BY c.id, c.name ORDER BY c.id ASC LIMIT 25";
            auto rows = conn.get().query(sql, p);
            bool has_more = rows.row_count() > wire::limits::AdminTaxonomyPageSize;
            std::size_t cnt = std::min<std::size_t>(wire::limits::AdminTaxonomyPageSize, rows.row_count());
            std::int32_t next_id = (has_more && cnt > 0) ? rows[cnt - 1][0].as_i32() : 0;
            wire::Writer w;
            w.i32(next_id).i32(static_cast<std::int32_t>(cnt));
            for (std::size_t i = 0; i < cnt; ++i) {
                std::int32_t pub = rows[i][2].as_i32();
                std::int32_t drf = rows[i][3].as_i32();
                std::int32_t sch = rows[i][4].as_i32();
                std::int32_t ret = rows[i][5].as_i32();
                std::int32_t del = rows[i][6].as_i32();
                std::int32_t retained = std::max(rows[i][7].as_i32(), std::max(pub, drf + sch + ret + del));
                w.i32(rows[i][0].as_i32())
                 .text(rows[i][1].as_str(), wire::limits::TaxonomyNameBytes)
                 .i32(pub).i32(drf).i32(sch).i32(ret).i32(del).i32(retained);
            }
            auto resp = http::Response::aeds_owned(wire::Aeds::encode(wire::FrameType::AdminTaxonomyPage, w.written()));
            resp.set_no_store();
            resp.set_header(wire::headers::AdminPermissionSession, admin.permission_session);
            return resp;
        }, {RatePolicy::Query, true});
    };
    map_taxonomy_list(wire::routes::AdminCategories, false);
    map_taxonomy_list(wire::routes::AdminTags, true);

    router.add(Method::Get, wire::routes::AdminCategoryMetadataAvailability, [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        return make_admin_availability_204(admin.permission_session);
    }, {RatePolicy::Query, true});

    router.add(Method::Get, wire::routes::AdminTagMetadataAvailability, [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        return make_admin_availability_204(admin.permission_session);
    }, {RatePolicy::Query, true});

    router.add(Method::Post, wire::routes::AdminCategoryCreatePow, [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        return issue_gov_pow(runtime, req, std::format("admin-category-create:{}", admin.uuid.to_string()));
    }, {RatePolicy::Command, true});

    router.add(Method::Post, wire::routes::AdminTagCreatePow, [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        return issue_gov_pow(runtime, req, std::format("admin-tag-create:{}", admin.uuid.to_string()));
    }, {RatePolicy::Command, true});

    router.add(Method::Post, wire::routes::AdminCategoryMetadataPow, [&runtime](const http::Request& req) {
        std::int32_t id = req.route_i32("id").value_or(0);
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        return issue_gov_pow(runtime, req, std::format("admin-category-meta:{}:{}", admin.uuid.to_string(), id));
    }, {RatePolicy::Command, true});

    router.add(Method::Post, wire::routes::AdminTagMetadataPow, [&runtime](const http::Request& req) {
        std::int32_t id = req.route_i32("id").value_or(0);
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        return issue_gov_pow(runtime, req, std::format("admin-tag-meta:{}:{}", admin.uuid.to_string(), id));
    }, {RatePolicy::Command, true});

    auto map_taxonomy_meta_edit = [&router, &runtime](std::string_view route, bool is_tag) {
        router.add(Method::Get, route, [&runtime, is_tag](const http::Request& req) {
            std::int32_t id = req.route_i32("id").value_or(0);
            if (id <= 0) throw BusinessError(Rejection::NotFound, "Taxonomy entry not found.");
            auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
            auto admin = runtime.require_admin(conn.get(), req, false);
            std::string tbl = is_tag ? "public.tag" : "public.category";
            std::array<pg::PgParam, 1> qp = {pg::PgParam::i32(id)};
            auto cur = conn.get().query("SELECT name, COALESCE(description, '') FROM " + tbl + " WHERE id = $1", qp);
            if (cur.empty()) throw BusinessError(Rejection::NotFound, "Taxonomy entry not found.");
            std::int64_t rev = conn.get().scalar("SELECT revision FROM public.taxonomy_epoch WHERE singleton")->as_i64(0);
            wire::Writer w;
            w.i32(id).i64(rev).text(cur[0][0].as_str(), wire::limits::TaxonomyNameBytes)
             .text(cur[0][1].as_str(), wire::limits::TaxonomyDescriptionBytes).boolean(false);
            auto resp = http::Response::aeds_owned(wire::Aeds::encode(
                is_tag ? wire::FrameType::AdminTagMetadata : wire::FrameType::AdminCategoryMetadata, w.written()));
            resp.set_no_store();
            resp.set_header(wire::headers::AdminPermissionSession, admin.permission_session);
            return resp;
        }, {RatePolicy::Query, true});

        static constexpr std::array<Method, 2> kMetaWriteMethods = {Method::Put, Method::Post};
        router.add_methods(kMetaWriteMethods, route, [&runtime, is_tag](const http::Request& req) {
            std::int32_t path_id = req.route_i32("id").value_or(0);
            auto raw = req.require_aeds_body(4096);
            auto pay = wire::Aeds::decode(raw, is_tag ? wire::FrameType::AdminTagMetadataCommand : wire::FrameType::AdminCategoryMetadataCommand);
            wire::Reader r(pay);
            std::int32_t id = r.i32();
            std::int64_t expected_rev = r.i64();
            Uuid req_id = r.uuid();
            std::string name = r.text(is_tag ? wire::limits::AdminTagNameBytes : wire::limits::AdminCategoryNameBytes);
            std::string desc = r.text(wire::limits::TaxonomyDescriptionBytes);
            r.finish();
            if (id != path_id || id <= 0 || name.empty()) throw BusinessError(Rejection::Invalid, "Invalid taxonomy metadata command.");

            auto fp = crypto::Sha256::hash(raw);
            auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
            auto admin = runtime.require_admin(conn.get(), req, true);
            std::int64_t new_rev = 0;
            bool changed = false;

            runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
                consume_gov_pow(runtime, db, req, std::format("{}:{}:{}", is_tag ? "admin-tag-meta" : "admin-category-meta", admin.uuid.to_string(), id));
                std::string tbl = is_tag ? "public.tag" : "public.category";
                std::string cmd_tbl = is_tag ? "public.admin_tag_metadata_command" : "public.admin_category_metadata_command";
                std::string id_col = is_tag ? "tag_id" : "category_id";

                std::array<pg::PgParam, 1> qp = {pg::PgParam::i32(id)};
                auto cur = db.query("SELECT name, COALESCE(description, '') FROM " + tbl + " WHERE id = $1 FOR UPDATE", qp);
                if (cur.empty()) throw BusinessError(Rejection::NotFound, "Taxonomy entry not found.");
                std::string old_name = cur[0][0].as_str();
                std::string old_desc = cur[0][1].as_str();
                changed = (old_name != name || old_desc != desc);

                if (changed) {
                    std::array<pg::PgParam, 3> up = {
                        pg::PgParam::i32(id), pg::PgParam::text(name),
                        desc.empty() ? pg::PgParam::null(pg::oid::Text) : pg::PgParam::text(desc),
                    };
                    db.execute("UPDATE " + tbl + " SET name = $2, description = $3 WHERE id = $1", up);
                    new_rev = db.scalar("UPDATE public.taxonomy_epoch SET revision = revision + 1 WHERE singleton RETURNING revision")->as_i64();
                } else {
                    new_rev = db.scalar("SELECT revision FROM public.taxonomy_epoch WHERE singleton")->as_i64();
                }
                (void)expected_rev;
                std::array<pg::PgParam, 11> cp = {
                    pg::PgParam::uuid(admin.uuid), pg::PgParam::uuid(req_id), pg::PgParam::i32(id),
                    pg::PgParam::i64(new_rev), pg::PgParam::text(old_name), pg::PgParam::text(old_desc),
                    pg::PgParam::text(name), pg::PgParam::text(desc), pg::PgParam::boolean(changed),
                    pg::PgParam::bytea(fp), pg::PgParam::bytea(admin.token_sha256),
                };
                db.execute(
                    "INSERT INTO " + cmd_tbl + " (principal_id, request_id, " + id_col +
                    ", revision, old_name, old_description, name, description, changed, fingerprint, session_reference, happened_at) "
                    "VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10, $11, pg_catalog.clock_timestamp()) ON CONFLICT DO NOTHING", cp);
            });

            if (changed) {
                { auto rel = std::move(conn); }
                (void)runtime.publications.refresh_coalesced(runtime.pool);
            }
            wire::Writer w;
            w.i32(id).i64(new_rev).text(name, wire::limits::TaxonomyNameBytes)
             .text(desc, wire::limits::TaxonomyDescriptionBytes).boolean(changed);
            auto resp = http::Response::aeds_owned(wire::Aeds::encode(
                is_tag ? wire::FrameType::AdminTagMetadata : wire::FrameType::AdminCategoryMetadata, w.written()));
            resp.set_no_store();
            resp.set_header(wire::headers::AdminPermissionSession, admin.permission_session);
            return resp;
        }, {RatePolicy::Command, true});
    };
    map_taxonomy_meta_edit(wire::routes::AdminCategoryMetadata, false);
    map_taxonomy_meta_edit(wire::routes::AdminTagMetadata, true);

    auto map_taxonomy_delete = [&router, &runtime](std::string_view route, bool is_tag) {
        router.add(Method::Post, route, [&runtime, is_tag](const http::Request& req) {
            std::int32_t id = req.route_i32("id").value_or(0);
            if (id <= 0) throw BusinessError(Rejection::NotFound, "Taxonomy entry not found.");
            auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
            auto admin = runtime.require_admin(conn.get(), req, true);
            std::int32_t active_refs = 0, retained_refs = 0, alias_refs = 0;

            runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
                std::array<pg::PgParam, 1> p = {pg::PgParam::i32(id)};
                if (is_tag) {
                    active_refs = db.scalar(
                        "SELECT COUNT(DISTINCT a.id)::int FROM public.article_revision_tag art "
                        "JOIN public.article a ON a.id = art.article_id AND a.revision = art.revision WHERE art.tag_id = $1", p)->as_i32();
                    retained_refs = db.scalar(
                        "SELECT COUNT(DISTINCT article_id)::int FROM public.article_revision_tag WHERE tag_id = $1", p)->as_i32() - active_refs;
                    alias_refs = db.scalar("SELECT COUNT(*)::int FROM public.tag_url_name WHERE tag_id = $1", p)->as_i32();
                } else {
                    active_refs = db.scalar(
                        "SELECT COUNT(DISTINCT a.id)::int FROM public.article_revision_category arc "
                        "JOIN public.article a ON a.id = arc.article_id AND a.revision = arc.revision WHERE arc.category_id = $1", p)->as_i32();
                    retained_refs = db.scalar(
                        "SELECT COUNT(DISTINCT article_id)::int FROM public.article_revision_category WHERE category_id = $1", p)->as_i32() - active_refs;
                }
                if (active_refs > 0 || retained_refs > 0) return;
                if (is_tag) {
                    db.execute("DELETE FROM public.tag_url_name WHERE tag_id = $1", p);
                }
                auto del = db.execute(is_tag ? "DELETE FROM public.tag WHERE id = $1" : "DELETE FROM public.category WHERE id = $1", p);
                if (del == 0) throw BusinessError(Rejection::NotFound, "Taxonomy entry not found.");
                db.execute("UPDATE public.taxonomy_epoch SET revision = revision + 1 WHERE singleton");
            });

            if (active_refs > 0 || retained_refs > 0) {
                auto resp = http::Response::aeds_error(
                    409,
                    is_tag ? "Tag is still referenced by articles." : "Category is still referenced by articles.",
                    std::format("active={},retained={}", active_refs, std::max(0, retained_refs)),
                    req.trace_id);
                resp.set_no_store();
                return resp;
            }
            { auto rel = std::move(conn); }
            (void)runtime.publications.refresh_coalesced(runtime.pool);
            auto resp = http::Response::aeds_empty_success();
            resp.set_no_store();
            resp.set_header(wire::headers::AdminPermissionSession, admin.permission_session);
            return resp;
        }, {RatePolicy::Command, true});
    };
    map_taxonomy_delete(wire::routes::AdminCategoryDelete, false);
    map_taxonomy_delete(wire::routes::AdminTagDelete, true);

    // =========================================================================
    // 7. Admin Site Pages Step-Up, PoW, Single & Legacy Update (5 routes)
    // =========================================================================
    router.add(Method::Get, wire::routes::AdminSitePage, [&runtime](const http::Request& req) {
        auto slug = req.route_param("slug").value_or("");
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        std::array<pg::PgParam, 1> p = {pg::PgParam::text(slug)};
        auto rows = conn.get().query("SELECT revision, COALESCE(markdown, '') FROM public.site_page_content WHERE slug = $1", p);
        if (rows.empty()) throw BusinessError(Rejection::NotFound, "Unknown site page slug.");
        auto resp = http::Response::aeds_owned(
            contracts::encode_page_content_frame(slug, rows[0][0].as_i64(), unix_ms_now(), rows[0][1].as_str()));
        resp.set_no_store();
        resp.set_header(wire::headers::AdminPermissionSession, admin.permission_session);
        return resp;
    }, {RatePolicy::Query, true});

    router.add(Method::Post, wire::routes::AdminSitePagePow, [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        return issue_gov_pow(runtime, req, std::format("admin-site-page:{}", admin.uuid.to_string()));
    }, {RatePolicy::Command, true});

    router.add(Method::Post, wire::routes::AdminSitePageStepUpBegin, [&runtime](const http::Request& req) {
        auto cmd = wire::Aeds::decode_record<wire::AdminSitePagePublish>(
            req.require_aeds_body(wire::limits::AdminSitePagePublishFrameBytes),
            wire::limits::AdminSitePagePublishFrameBytes);
        auto fp = crypto::Sha256::hash(wire::Aeds::encode_record(cmd));
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        std::vector<std::uint8_t> frame;
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            frame = runtime.begin_admin_step_up(db, admin, AdminStepUpAction::PublishSitePage, fp);
        });
        auto resp = http::Response::aeds_owned(std::move(frame));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Command, true});

    router.add(Method::Post, wire::routes::AdminSitePageStepUpComplete, [&runtime](const http::Request& req) {
        auto assertion = contracts::decode_passkey_login_complete_frame(
            req.require_aeds_body(wire::limits::MaxPasskeyFrameBytes), false);
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        std::vector<std::uint8_t> frame;
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            frame = runtime.complete_admin_step_up(db, admin, AdminStepUpAction::PublishSitePage, assertion);
        });
        auto resp = http::Response::aeds_owned(std::move(frame));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Command, true});

    router.add(Method::Put, wire::routes::AdminLegacySitePageUpdate, [&runtime](const http::Request& req) {
        auto [slug, md] = contracts::decode_page_content_update_frame(req.require_aeds_body(650000));
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, true);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 1> sp = {pg::PgParam::text(slug)};
            auto cur = db.query("SELECT revision, COALESCE(markdown, '') FROM public.site_page_content WHERE slug = $1 FOR UPDATE", sp);
            if (cur.empty()) throw BusinessError(Rejection::NotFound, "Unknown site page slug.");
            std::int64_t next_rev = cur[0][0].as_i64() + 1;
            auto prev_d = crypto::Sha256::hash(cur[0][1].as_str());
            auto next_d = crypto::Sha256::hash(md);
            std::array<pg::PgParam, 3> up = {pg::PgParam::i64(next_rev), pg::PgParam::text(md), pg::PgParam::text(slug)};
            db.execute("UPDATE public.site_page_content SET revision = $1, markdown = $2 WHERE slug = $3", up);
            std::array<pg::PgParam, 5> ap = {
                pg::PgParam::text(slug), pg::PgParam::i64(next_rev), pg::PgParam::uuid(admin.uuid),
                pg::PgParam::bytea(prev_d), pg::PgParam::bytea(next_d),
            };
            db.execute("INSERT INTO public.site_page_publish_audit (slug, revision, principal_id, previous_digest, next_digest, happened_at) VALUES ($1, $2, $3, $4, $5, pg_catalog.clock_timestamp())", ap);
        });
        { auto rel = std::move(conn); }
        (void)runtime.publications.refresh_coalesced(runtime.pool);
        auto resp = http::Response::aeds_empty_success();
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Command, true});

    // =========================================================================
    // 8. Admin Inbox Complete (8 routes: Queue, Thread, Wake WS, ReplyPow, StatusPow, SendNoticePow, SendNotice, Acknowledge)
    // =========================================================================
    router.add(Method::Get, wire::routes::AdminInboxQueue, [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        const bool shared = req.query_bounded("shared", 8).value_or("") == "1";
        auto filter_q = std::string(req.query_bounded("status", 16).value_or(""));
        auto order_q = std::string(req.query_bounded("order", 16).value_or("created"));
        const bool activity_order = (order_q == "activity");
        auto cur_q = req.query_bounded("cursor", 100);
        const bool has_cursor = cur_q.has_value() && !cur_q->empty();

        std::string where = "WHERE 1=1";
        std::vector<pg::PgParam> params;
        if (filter_q == "open") {
            where += " AND NOT c.is_system AND c.status = 0";
        } else if (filter_q == "pending") {
            where += " AND NOT c.is_system AND c.status = 1";
        } else if (filter_q == "closed") {
            where += " AND NOT c.is_system AND c.status = 2";
        } else if (filter_q == "system") {
            where += " AND c.is_system";
        } else if (filter_q == "unread") {
            where += " AND EXISTS (SELECT 1 FROM public.inbox_message um WHERE um.conversation_id = c.id AND um.sender = 0 AND NOT um.is_internal AND um.id > COALESCE(ar.read_through, 0))";
        } else if (!filter_q.empty()) {
            throw BusinessError(Rejection::Invalid, "Invalid admin inbox status filter.");
        }

        if (has_cursor) {
            if (activity_order) {
                auto dec = decode_admin_inbox_activity_cursor75(runtime.cursor_key, *cur_q);
                if (!dec) throw BusinessError(Rejection::Invalid, "Invalid admin inbox activity cursor.");
                params.push_back(pg::PgParam::i64(dec->first));
                params.push_back(pg::PgParam::i64(dec->second));
                where += std::format(" AND (FLOOR(EXTRACT(EPOCH FROM c.last_message_at) * 1000)::bigint, c.id) < (${}, ${})", params.size() - 1, params.size());
            } else {
                auto dec = decode_admin_inbox_cursor64(runtime.cursor_key, *cur_q);
                if (!dec) throw BusinessError(Rejection::Invalid, "Invalid admin inbox cursor.");
                params.push_back(pg::PgParam::i64(dec->first));
                where += std::format(" AND c.id < ${}", params.size());
            }
        }

        std::string order_sql = activity_order
            ? " ORDER BY c.last_message_at DESC, c.id DESC LIMIT 25"
            : " ORDER BY c.id DESC LIMIT 25";
        auto rows = conn.get().query(
            "SELECT c.id, c.account_id, c.subject, c.status, c.is_system, c.last_message_at, "
            "       (SELECT COUNT(*)::int FROM public.inbox_message um WHERE um.conversation_id = c.id AND um.sender = 0 AND NOT um.is_internal "
            "         AND um.id > COALESCE(ar.read_through, 0)) "
            "FROM public.inbox_conversation c "
            "LEFT JOIN public.inbox_admin_read ar ON ar.conversation_id = c.id " + where + order_sql,
            params);

        bool has_more = rows.row_count() > 24;
        std::size_t cnt = std::min<std::size_t>(24, rows.row_count());
        std::string next_cur;
        if (has_more && cnt > 0) {
            const auto& last = rows[cnt - 1];
            next_cur = activity_order
                ? encode_admin_inbox_activity_cursor75(runtime.cursor_key, last[5].as_unix_ms(), last[0].as_i64())
                : encode_admin_inbox_cursor64(runtime.cursor_key, last[0].as_i64());
        }

        wire::Writer w;
        w.text(next_cur, 100).i32(static_cast<std::int32_t>(cnt));
        for (std::size_t i = 0; i < cnt; ++i) {
            const auto& r = rows[i];
            write_admin_inbox_row(w, r[0].as_i64(), r[1].as_uuid(), r[2].as_str(), r[3].as_i16(),
                r[4].as_bool(), r[5].as_unix_ms(), r[6].as_i32(), shared);
        }
        auto resp = http::Response::aeds_owned(wire::Aeds::encode(
            shared ? wire::FrameType::AdminInboxSharedPage : wire::FrameType::AdminInboxPage, w.written()));
        resp.set_no_store();
        resp.set_header(wire::headers::AdminPermissionSession, admin.permission_session);
        resp.set_header(wire::headers::AdminInboxNoticeEnabled, "1");
        resp.set_header(wire::headers::AdminInboxSharedRead, "1");
        resp.set_header(wire::headers::AdminInboxActivityOrder, "1");
        if (filter_q != "unread" && !(filter_q == "system" && !shared) && !has_cursor && !activity_order) {
            resp.set_header(wire::headers::AdminInboxLive, "1");
        }
        return resp;
    }, {RatePolicy::Query, true});

    router.add(Method::Get, wire::routes::AdminInboxThread, [&runtime](const http::Request& req) {
        auto conv_id = parse_i64(req.route_param("id").value_or(""));
        if (!conv_id || *conv_id <= 0) throw BusinessError(Rejection::NotFound, "Conversation not found.");
        const bool shared = req.query_bounded("shared", 8).value_or("") == "1";
        auto before_q = req.query_bounded("before", 100);
        const bool has_before = before_q.has_value() && !before_q->empty();
        std::optional<std::int64_t> before_msg_id;
        if (has_before) {
            auto dec = decode_admin_inbox_cursor64(runtime.cursor_key, *before_q);
            if (!dec || dec->first <= 0) throw BusinessError(Rejection::Invalid, "Invalid admin inbox before cursor.");
            before_msg_id = dec->first;
        }

        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        std::array<pg::PgParam, 1> p = {pg::PgParam::i64(*conv_id)};
        auto crow = conn.get().query(
            "SELECT c.id, c.account_id, c.subject, c.status, c.is_system, c.last_message_at, "
            "       (SELECT COUNT(*)::int FROM public.inbox_message um WHERE um.conversation_id = c.id AND um.sender = 0 AND NOT um.is_internal "
            "         AND um.id > COALESCE(ar.read_through, 0)), "
            "       c.xmin::text "
            "FROM public.inbox_conversation c "
            "LEFT JOIN public.inbox_admin_read ar ON ar.conversation_id = c.id WHERE c.id = $1", p);
        if (crow.empty()) throw BusinessError(Rejection::NotFound, "Conversation not found.");
        const auto& r = crow[0];

        pg::PgResult mrows;
        if (before_msg_id) {
            std::array<pg::PgParam, 2> mp = {pg::PgParam::i64(*conv_id), pg::PgParam::i64(*before_msg_id)};
            mrows = conn.get().query(
                "SELECT id, sender, is_internal, sent_at, body FROM public.inbox_message "
                "WHERE conversation_id = $1 AND id < $2 ORDER BY id DESC LIMIT 25", mp);
        } else {
            mrows = conn.get().query(
                "SELECT id, sender, is_internal, sent_at, body FROM public.inbox_message "
                "WHERE conversation_id = $1 ORDER BY id DESC LIMIT 25", p);
        }
        const bool has_prev = mrows.row_count() > 24;
        const std::size_t mcnt = std::min<std::size_t>(24, mrows.row_count());
        // Reverse into ascending message id order
        std::vector<std::size_t> idxs;
        idxs.reserve(mcnt);
        for (std::size_t i = mcnt; i > 0; --i) idxs.push_back(i - 1);
        std::string prev_cur = (has_prev && !idxs.empty())
            ? encode_admin_inbox_cursor64(runtime.cursor_key, mrows[idxs.front()][0].as_i64(), *conv_id)
            : "";

        std::int64_t last_non_internal_id = 0;
        wire::Writer w;
        write_admin_inbox_row(w, r[0].as_i64(), r[1].as_uuid(), r[2].as_str(), r[3].as_i16(),
            r[4].as_bool(), r[5].as_unix_ms(), r[6].as_i32(), shared);
        w.text(prev_cur, 100).i32(static_cast<std::int32_t>(idxs.size()));
        for (std::size_t idx : idxs) {
            const auto& mr = mrows[idx];
            std::int64_t mid = mr[0].as_i64();
            bool is_int = mr[2].as_bool();
            if (!is_int) last_non_internal_id = mid;
            w.i64(mid).i32(mr[1].as_i16()).boolean(is_int)
             .i64(mr[3].as_unix_ms()).text(mr[4].as_str(), 16000);
        }
        auto resp = http::Response::aeds_owned(wire::Aeds::encode(
            shared ? wire::FrameType::AdminInboxSharedThread : wire::FrameType::AdminInboxThread, w.written()));
        resp.set_no_store();
        resp.set_header(wire::headers::AdminPermissionSession, admin.permission_session);
        resp.set_header(wire::headers::AdminInboxReplyEnabled, "1");
        if (!r[4].as_bool()) {
            resp.set_header(wire::headers::AdminInboxLive, "1");
        }
        resp.set_header(wire::headers::AdminInboxVersion, r[7].as_str());
        if (shared && !has_before && last_non_internal_id > 0) {
            resp.set_header(wire::headers::AdminInboxReadSnapshot,
                encode_admin_inbox_cursor64(runtime.cursor_key, *conv_id, last_non_internal_id));
        }
        return resp;
    }, {RatePolicy::Query, true});

    router.add_websocket(wire::routes::AdminInboxWake, http::WebSocketHandler{
        .authorize = [&runtime](const http::Request& req, http::Response& reject_resp) {
            try {
                auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
                (void)runtime.require_admin(conn.get(), req, false);
                return true;
            } catch (...) {
                reject_resp = http::Response::aeds_error(401, "Administrator authentication required.", {}, req.trace_id);
                return false;
            }
        },
        .on_open = [&runtime](std::shared_ptr<http::WebSocketConnection> ws, const http::Request&) {
            runtime.inbox_hub.register_admin_socket(std::move(ws));
        },
        .on_message = [](std::shared_ptr<http::WebSocketConnection>, std::span<const std::uint8_t>, bool) {},
        .on_close = [&runtime](std::shared_ptr<http::WebSocketConnection> ws) {
            runtime.inbox_hub.unregister_admin_socket(ws);
        }
    }, true);

    router.add(Method::Post, wire::routes::AdminInboxReplyPow, [&runtime](const http::Request& req) {
        auto cid = parse_i64(req.route_param("id").value_or(""));
        if (!cid || *cid <= 0) throw BusinessError(Rejection::NotFound, "Conversation not found.");
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        return issue_gov_pow(runtime, req, std::format("admin-inbox-reply:{}:{}", admin.uuid.to_string(), *cid));
    }, {RatePolicy::Command, true});

    router.add(Method::Post, wire::routes::AdminInboxStatusPow, [&runtime](const http::Request& req) {
        auto cid = parse_i64(req.route_param("id").value_or(""));
        if (!cid || *cid <= 0) throw BusinessError(Rejection::NotFound, "Conversation not found.");
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        return issue_gov_pow(runtime, req, std::format("admin-inbox-status:{}:{}", admin.uuid.to_string(), *cid));
    }, {RatePolicy::Command, true});

    router.add(Method::Post, wire::routes::AdminInboxSendNoticePow, [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        return issue_gov_pow(runtime, req, std::format("admin-inbox-notice:{}", admin.uuid.to_string()));
    }, {RatePolicy::Command, true});

    router.add(Method::Post, wire::routes::AdminInboxSendNotice, [&runtime](const http::Request& req) {
        auto raw = req.require_aeds_body(32768);
        wire::Reader r(wire::Aeds::decode(raw, wire::FrameType::AdminInboxNotice));
        Uuid target_acct = r.uuid();
        std::string subject = r.text(640);
        std::string body = r.text(16000);
        r.finish();
        if (target_acct.is_empty() || subject.empty() || body.empty()) {
            throw BusinessError(Rejection::Invalid, "Invalid administrator system notice.");
        }
        auto src_ev = parse_i64(req.header(wire::headers::SourceEventId).value_or("")).value_or(unix_ms_now());
        if (src_ev <= 0) throw BusinessError(Rejection::Invalid, "Invalid X-Fsus-Source-Event-Id.");
        auto fp = crypto::Sha256::hash(raw);

        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, true);
        std::int64_t conv_id = 0, msg_id = 0;
        std::int64_t sent_ms = unix_ms_now();
        bool replayed = false;

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 1> ep = {pg::PgParam::i64(src_ev)};
            auto ex = db.query("SELECT fingerprint, conversation_id, message_id, sent_at FROM public.inbox_admin_notice WHERE source_event_id = $1", ep);
            if (!ex.empty()) {
                if (!crypto::fixed_time_equals(ex[0][0].as_bytes(), fp)) throw BusinessError(Rejection::Conflict, "Source event id conflict.");
                conv_id = ex[0][1].as_i64();
                msg_id = ex[0][2].as_i64();
                sent_ms = ex[0][3].as_unix_ms();
                replayed = true;
                return;
            }
            consume_gov_pow(runtime, db, req, std::format("admin-inbox-notice:{}", admin.uuid.to_string()));
            std::array<pg::PgParam, 2> cp = {pg::PgParam::uuid(target_acct), pg::PgParam::text(subject)};
            conv_id = db.scalar(
                "INSERT INTO public.inbox_conversation (account_id, subject, status, is_system, last_message_at) "
                "VALUES ($1, $2, 2, true, pg_catalog.clock_timestamp()) RETURNING id", cp)->as_i64();
            std::array<pg::PgParam, 2> mp = {pg::PgParam::i64(conv_id), pg::PgParam::text(body)};
            auto mr = db.query(
                "INSERT INTO public.inbox_message (conversation_id, sender, is_internal, body, sent_at) "
                "VALUES ($1, 2, false, $2, pg_catalog.clock_timestamp()) RETURNING id, sent_at", mp);
            msg_id = mr[0][0].as_i64();
            sent_ms = mr[0][1].as_unix_ms();
            std::array<pg::PgParam, 2> up = {pg::PgParam::i64(msg_id), pg::PgParam::i64(conv_id)};
            db.execute("UPDATE public.inbox_conversation SET last_message_id = $1, last_message_at = pg_catalog.clock_timestamp() WHERE id = $2", up);
            std::array<pg::PgParam, 7> np = {
                pg::PgParam::i64(src_ev), pg::PgParam::uuid(target_acct), pg::PgParam::i64(conv_id), pg::PgParam::i64(msg_id),
                pg::PgParam::uuid(admin.uuid), pg::PgParam::bytea(admin.token_sha256), pg::PgParam::bytea(fp),
            };
            db.execute(
                "INSERT INTO public.inbox_admin_notice "
                "(source_event_id, account_id, conversation_id, message_id, principal_id, session_reference, fingerprint, sent_at) "
                "VALUES ($1, $2, $3, $4, $5, $6, $7, pg_catalog.clock_timestamp())", np);
            (void)append_gov_inbox_event(db, target_acct, 12, conv_id, msg_id);
            std::array<pg::PgParam, 1> wp = {pg::PgParam::text(target_acct.to_string())};
            db.execute("SELECT pg_catalog.pg_notify('fsus_v2_inbox', $1)", wp);
        });

        runtime.inbox_hub.notify_reader(target_acct, wire::Aeds::empty_success_frame_view());
        contracts::InboxDetailWireItem detail{};
        detail.id = conv_id;
        detail.status = 2;
        detail.unread_count = 1;
        detail.last_message_at_ms = sent_ms;
        detail.read_snapshot = msg_id;
        detail.is_system = true;
        detail.can_reply = false;
        detail.replayed = replayed;
        detail.subject = subject;
        detail.messages.push_back(contracts::InboxMessageWireItem{
            msg_id, conv_id, 2, sent_ms, body, "FsusBlog", replayed
        });
        auto resp = http::Response::aeds_owned(contracts::encode_inbox_detail_frame(detail, true));
        resp.set_no_store();
        resp.set_header(wire::headers::AdminPermissionSession, admin.permission_session);
        return resp;
    }, {RatePolicy::Command, true});

    router.add(Method::Post, wire::routes::AdminInboxAcknowledge, [&runtime](const http::Request& req) {
        auto conv_id = parse_i64(req.route_param("id").value_or(""));
        if (!conv_id || *conv_id <= 0) throw BusinessError(Rejection::NotFound, "Conversation not found.");
        std::int64_t read_to = contracts::decode_inbox_read_frame(req.require_aeds_body(128));
        if (auto snap_h = req.header(wire::headers::AdminInboxReadSnapshot)) {
            auto dec = decode_admin_inbox_cursor64(runtime.cursor_key, *snap_h);
            if (!dec || dec->first != *conv_id || dec->second < read_to) {
                throw BusinessError(Rejection::Conflict, "Stale or invalid admin inbox read snapshot.");
            }
        }
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, false);
        std::int32_t remaining_unread = 0;

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 4> p = {
                pg::PgParam::i64(*conv_id), pg::PgParam::i64(read_to),
                pg::PgParam::uuid(admin.uuid), pg::PgParam::bytea(admin.token_sha256),
            };
            db.execute(
                "INSERT INTO public.inbox_admin_read (conversation_id, read_through, read_at, principal_id, session_reference) "
                "VALUES ($1, $2, pg_catalog.clock_timestamp(), $3, $4) "
                "ON CONFLICT (conversation_id) DO UPDATE SET "
                "read_through = GREATEST(public.inbox_admin_read.read_through, EXCLUDED.read_through), "
                "read_at = EXCLUDED.read_at, principal_id = EXCLUDED.principal_id, session_reference = EXCLUDED.session_reference",
                p);
            std::array<pg::PgParam, 1> qp = {pg::PgParam::i64(*conv_id)};
            remaining_unread = db.scalar(
                "SELECT COUNT(*)::int FROM public.inbox_message m "
                "LEFT JOIN public.inbox_admin_read ar ON ar.conversation_id = m.conversation_id "
                "WHERE m.conversation_id = $1 AND m.sender = 0 AND NOT m.is_internal "
                "  AND m.id > COALESCE(ar.read_through, 0)", qp)->as_i32(0);
        });
        auto resp = http::Response::aeds_empty_success();
        resp.set_no_store();
        resp.set_header(wire::headers::AdminPermissionSession, admin.permission_session);
        resp.set_header(wire::headers::AdminInboxUnread, std::to_string(remaining_unread));
        return resp;
    }, {RatePolicy::Command, true});

    // =========================================================================
    // 9. Admin Site Traffic (GET /api/v2/admin/identity/site-traffic.aeds)
    // =========================================================================
    router.add(Method::Get, wire::routes::AdminSiteTraffic, [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        const bool enabled = runtime.capabilities.site_traffic || runtime.capabilities.site_traffic_collect;
        const bool regions_cfg = !runtime.capabilities.traffic_regions_path.empty();

        wire::Writer w;
        w.boolean(enabled).boolean(enabled && regions_cfg);
        if (!enabled) {
            w.i32(0).i32(0);
        } else {
            auto day_rows = conn.get().query(
                "SELECT to_char(day, 'YYYY-MM-DD'), SUM(views)::bigint "
                "FROM public.site_traffic_daily "
                "WHERE day >= (CURRENT_DATE - INTERVAL '29 days') "
                "GROUP BY day ORDER BY day ASC LIMIT 30");
            w.i32(static_cast<std::int32_t>(day_rows.row_count()));
            for (const auto& r : day_rows.rows) {
                w.text(r[0].as_str(), 10).i64(r[1].as_i64());
            }
            if (regions_cfg) {
                auto reg_rows = conn.get().query(
                    "SELECT region, SUM(views)::bigint "
                    "FROM public.site_traffic_daily "
                    "WHERE day >= (CURRENT_DATE - INTERVAL '29 days') "
                    "GROUP BY region HAVING SUM(views) > 0 ORDER BY SUM(views) DESC, region ASC LIMIT 30");
                w.i32(static_cast<std::int32_t>(reg_rows.row_count()));
                for (const auto& r : reg_rows.rows) {
                    w.text(r[0].as_str(), 7).i64(r[1].as_i64());
                }
            } else {
                w.i32(0);
            }
        }
        auto resp = http::Response::aeds_owned(wire::Aeds::encode(wire::FrameType::AdminSiteTraffic, w.written()));
        resp.set_no_store();
        resp.set_header(wire::headers::AdminPermissionSession, admin.permission_session);
        return resp;
    }, {RatePolicy::Query, true});
}

} // namespace fsus::server
