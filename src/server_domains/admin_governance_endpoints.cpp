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

// Ensure rights + responsibility snapshots exist for admin rollback/archive/trash-publish audit constraints
[[nodiscard]] std::pair<std::int64_t, std::int64_t> ensure_rollback_snapshots(
    pg::PgConnection& db,
    std::int32_t article_id,
    std::int64_t next_rev,
    std::int64_t pub_id,
    std::string_view actor_handle) {
    const std::array<pg::PgParam, 2> p_rev = {pg::PgParam::i32(article_id), pg::PgParam::i64(next_rev)};
    const std::array<pg::PgParam, 3> p_pub = {pg::PgParam::i32(article_id), pg::PgParam::i64(pub_id), pg::PgParam::i64(next_rev)};
    const std::array<pg::PgParam, 3> p_resp = {pg::PgParam::i32(article_id), pg::PgParam::i64(next_rev), pg::PgParam::text_view(actor_handle)};
    std::int64_t rights_id = 0;
    std::int64_t resp_id = 0;
    const std::array<pg::PgPipelineItem, 3> pipe = {{
        {
            "INSERT INTO public.article_revision_rights "
            "(article_id, revision, enabled, license_type, copyright_holder, copyright_year, rights_statement, "
            " attribution_template, copy_policy, max_excerpt_chars, allow_code_copy, show_public_badge, proof_binding_enabled) "
            "VALUES ($1, $2, true, 'all-rights-reserved', 'Site Owner', 2026, '', '', 'allow', 0, true, false, false) "
            "ON CONFLICT (article_id, revision) DO NOTHING",
            p_rev, {}, true
        },
        {
            "INSERT INTO public.article_publication_rights (article_id, publication_id, revision) "
            "VALUES ($1, $2, $3) RETURNING id",
            p_pub, [&](const pg::PgRowView& r) { rights_id = r.as_i64(0); }
        },
        {
            "INSERT INTO public.article_revision_responsibility "
            "(article_id, revision, responsible_party, basis, reference, recorded_by) "
            "VALUES ($1, $2, $3, 'admin-governance', 'admin-rollback', $3) "
            "ON CONFLICT (article_id, revision) DO UPDATE SET recorded_by = EXCLUDED.recorded_by RETURNING id",
            p_resp, [&](const pg::PgRowView& r) { resp_id = r.as_i64(0); }
        },
    }};
    db.execute_pipeline_discard(pipe);
    return {rights_id, resp_id};
}

// A restored publication needs its history row before media binding or later replacement.
void append_admin_restored_publication_history(
    pg::PgConnection& db, const AuthenticatedActor& admin, std::int32_t article_id,
    std::int64_t publication_id, const Uuid& command_id, std::string_view reason) {
    const auto inserted = db.execute_args(
        "WITH prior AS (SELECT COALESCE(MAX(event_no), 0) + 1 AS next_event "
        "                 FROM public.article_publication_history WHERE article_id = $1), "
        "     predecessor AS (SELECT publication_id FROM public.article_publication_history "
        "                     WHERE article_id = $1 AND publication_id IS NOT NULL "
        "                     ORDER BY event_no DESC LIMIT 1) "
        "INSERT INTO public.article_publication_history "
        "(article_id, event_no, revision, publication_no, publication_id, supersedes_id, kind, "
        " reason, happened_at, admin_actor_id, admin_command_id) "
        "SELECT ap.article_id, prior.next_event, ap.revision, ap.publication_no, ap.publication_id, "
        "       predecessor.publication_id, CASE WHEN predecessor.publication_id IS NULL THEN 'publish' ELSE 'replace' END, "
        "       $5, ap.published_at, $3, $4 "
        "FROM public.article_publication ap CROSS JOIN prior LEFT JOIN predecessor ON true "
        "WHERE ap.article_id = $1 AND ap.publication_id = $2",
        article_id, publication_id, admin.uuid, command_id, reason);
    if (inserted != 1) throw std::logic_error("Restored publication history was not written.");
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
    if (shared) w.i32(unread_count);
}

using AdminInboxCursor64 = crypto::SignedCursor<32, std::int64_t, std::int64_t>;
using AdminInboxActivityCursor75 = crypto::SignedCursor<32, std::int64_t, std::int64_t, std::int64_t>;

[[nodiscard]] std::string encode_admin_inbox_cursor64(
    std::span<const std::uint8_t> key, std::int64_t primary_id, std::int64_t aux = 0) {
    return AdminInboxCursor64::encode(key, primary_id, aux);
}

[[nodiscard]] std::optional<std::pair<std::int64_t, std::int64_t>> decode_admin_inbox_cursor64(
    std::span<const std::uint8_t> key, std::string_view token) {
    if (token.size() == 64) {
        if (auto t = AdminInboxCursor64::decode(key, token)) return std::pair{std::get<0>(*t), std::get<1>(*t)};
        return std::nullopt;
    }
    if (auto num = parse_int<std::int64_t>(token); num && *num > 0) return std::pair{*num, std::int64_t{0}};
    return std::nullopt;
}

[[nodiscard]] std::string encode_admin_inbox_activity_cursor75(
    std::span<const std::uint8_t> key, std::int64_t updated_ms, std::int64_t conv_id) {
    return AdminInboxActivityCursor75::encode(key, updated_ms, conv_id, std::int64_t{1});
}

[[nodiscard]] std::optional<std::pair<std::int64_t, std::int64_t>> decode_admin_inbox_activity_cursor75(
    std::span<const std::uint8_t> key, std::string_view token) {
    if (token.size() != 75) return std::nullopt;
    if (auto t = AdminInboxActivityCursor75::decode(key, token)) return std::pair{std::get<0>(*t), std::get<1>(*t)};
    return std::nullopt;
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
        cat_id = parse_int<std::int32_t>(*cq);
        if (!cat_id || *cat_id <= 0) throw BusinessError(Rejection::Invalid, "Invalid category filter.");
    }
    std::optional<std::int32_t> tag_id;
    if (auto tq = req.query_bounded("tag", 12); tq && !tq->empty()) {
        tag_id = parse_int<std::int32_t>(*tq);
        if (!tag_id || *tag_id <= 0) throw BusinessError(Rejection::Invalid, "Invalid tag filter.");
    }
    std::optional<std::int32_t> before_id;
    if (auto bq = req.query_bounded("before", 12); bq && !bq->empty()) {
        before_id = parse_int<std::int32_t>(*bq);
        if (!before_id || *before_id <= 0) throw BusinessError(Rejection::Invalid, "Invalid before cursor.");
    } else if (auto aq = req.query_bounded("afterId", 12); aq && !aq->empty()) {
        before_id = parse_int<std::int32_t>(*aq);
    }
    std::optional<std::int32_t> article_id;
    if (auto iq = req.query_bounded("article", 12); iq && !iq->empty()) {
        article_id = parse_int<std::int32_t>(*iq);
        if (!article_id || *article_id <= 0) throw BusinessError(Rejection::Invalid, "Invalid article filter.");
    }

    std::string where = trash ? "WHERE a.deleted AND a.purged_at IS NULL" : "WHERE NOT a.deleted";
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
        params.push_back(pg::PgParam::text("%" + escape_sql_like(kw) + "%"));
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

    // Strip unused LEFT JOINs from COUNT(*) so unfiltered/common author inventory counts run via index-only scans!
    std::string count_from = "FROM public.article a ";
    if (!kw.empty() && match_summary) {
        count_from += "LEFT JOIN public.article_revision ar ON ar.article_id = a.id AND ar.revision = a.revision ";
    }
    if (!trash && (state_q == "scheduled" || state_q == "retracted" || state_q == "draft")) {
        count_from += "LEFT JOIN public.article_schedule s ON s.article_id = a.id AND s.revision = a.revision AND s.due_at IS NOT NULL ";
    }
    if (cat_id) {
        count_from += "LEFT JOIN public.article_revision_category arc ON arc.article_id = a.id AND arc.revision = a.revision ";
    }

    const std::string page_from =
        "FROM public.article a "
        "LEFT JOIN public.article_schedule s ON s.article_id = a.id AND s.revision = a.revision AND s.due_at IS NOT NULL "
        "LEFT JOIN public.article_revision_category arc ON arc.article_id = a.id AND arc.revision = a.revision "
        "LEFT JOIN public.category c ON c.id = arc.category_id " +
        std::string((!kw.empty() && match_summary)
            ? "LEFT JOIN public.article_revision ar ON ar.article_id = a.id AND ar.revision = a.revision "
            : "");

    std::string page_where = where;
    std::vector<pg::PgParam> page_params = params;
    if (before_id) {
        page_params.push_back(pg::PgParam::i32(*before_id));
        page_where += std::format(" AND a.id < ${}", page_params.size());
    }

    struct PageItem {
        std::int32_t aid = 0;
        std::int64_t rev = 0;
        std::string title;
        bool del = false;
        bool is_pub = false;
        std::int32_t pub_cnt = 0;
        std::int64_t mod_ms = 0;
        bool has_sched = false;
        std::int64_t sched_ms = 0;
        std::int32_t cid = 0;
        std::string cname;
    };
    std::int32_t total = 0;
    std::vector<PageItem> items;
    items.reserve(21);

    const std::string count_sql = "SELECT COUNT(*)::int " + count_from + where;
    const std::string page_sql =
        "SELECT a.id, a.revision, a.title, a.deleted, (a.published_revision IS NOT NULL) AS is_pub, "
        "       a.publication_count, a.updated_at, s.due_at, COALESCE(c.id, 0), COALESCE(c.name, '') " +
        page_from + page_where + " ORDER BY a.id DESC LIMIT 21";
    const std::array<pg::PgPipelineItem, 2> head_pipe = {{
        {
            count_sql,
            params,
            [&total](const pg::PgRowView& rv) { if (rv.size() > 0 && !rv.is_null(0)) total = rv.as_i32(0); },
            false,
        },
        {
            page_sql,
            page_params,
            [&items](const pg::PgRowView& rv) {
                if (rv.size() < 10) return;
                PageItem it;
                it.aid = rv.as_i32(0);
                it.rev = rv.as_i64(1);
                it.title = rv.as_str(2);
                it.del = rv.as_bool(3);
                it.is_pub = rv.as_bool(4);
                it.pub_cnt = rv.as_i32(5);
                it.mod_ms = rv.as_unix_ms(6);
                it.has_sched = !rv.is_null(7);
                it.sched_ms = it.has_sched ? std::max<std::int64_t>(1, rv.as_unix_ms(7)) : 0;
                it.cid = rv.as_i32(8);
                it.cname = rv.as_str(9);
                items.push_back(std::move(it));
            },
            false,
        },
    }};
    (void)conn.get().execute_pipeline(head_pipe);

    const bool has_more = items.size() > wire::limits::AuthorArticlePageSize;
    const std::size_t cnt = std::min<std::size_t>(wire::limits::AuthorArticlePageSize, items.size());
    const std::int32_t next_id = (has_more && cnt > 0) ? items[cnt - 1].aid : 0;

    // Eliminate up to 20 N+1 tag queries with ONE batched unnest($1::int4[], $2::int8[]) lookup! (22 RTTs -> 2 RTTs)
    std::unordered_map<std::int32_t, std::vector<std::pair<std::int32_t, std::string>>> tags_by_article;
    if (cnt > 0) {
        std::vector<std::int32_t> aids;
        std::vector<std::int64_t> revs;
        aids.reserve(cnt);
        revs.reserve(cnt);
        for (std::size_t i = 0; i < cnt; ++i) {
            aids.push_back(items[i].aid);
            revs.push_back(items[i].rev);
        }
        tags_by_article.reserve(cnt);
        const std::array<pg::PgParam, 2> tp = {pg::PgParam::i32_array(aids), pg::PgParam::i64_array(revs)};
        (void)conn.get().query_each(
            "SELECT pair.article_id, t.id, t.name "
            "FROM unnest($1::int4[], $2::int8[]) AS pair(article_id, revision) "
            "JOIN public.article_revision_tag rt ON rt.article_id = pair.article_id AND rt.revision = pair.revision "
            "JOIN public.tag t ON t.id = rt.tag_id "
            "ORDER BY pair.article_id ASC, t.id ASC",
            tp,
            [&tags_by_article](const pg::PgRowView& rv) {
                if (rv.size() < 3) return;
                auto& vec = tags_by_article[rv.as_i32(0)];
                if (vec.size() < 32) vec.emplace_back(rv.as_i32(1), rv.as_str(2));
            });
    }

    auto w = wire::Writer::for_aeds_frame();
    w.i32(std::max(total, static_cast<std::int32_t>(cnt)));
    w.i32(next_id);
    w.i32(static_cast<std::int32_t>(cnt));
    for (std::size_t i = 0; i < cnt; ++i) {
        const auto& r = items[i];
        std::int64_t sched_ms = r.sched_ms;
        std::int32_t state_code = 1; // 1=draft, 2=scheduled, 3=published, 4=retracted, 5=deleted
        if (r.del) { state_code = 5; sched_ms = 0; }
        else if (r.is_pub) { state_code = 3; sched_ms = 0; }
        else if (r.has_sched) { state_code = 2; }
        else if (r.pub_cnt > 0) { state_code = 4; sched_ms = 0; }
        else { state_code = 1; sched_ms = 0; }

        w.i32(r.aid).i64(r.rev).text(r.title.empty() ? "Untitled" : r.title, wire::limits::TitleBytes)
         .i32(state_code).i64(r.mod_ms).i64(sched_ms);
        if (r.cid > 0 && !r.cname.empty()) {
            w.i32(r.cid).text(r.cname, wire::limits::TaxonomyNameBytes);
        } else {
            w.i32(0);
        }
        if (auto it = tags_by_article.find(r.aid); it != tags_by_article.end()) {
            w.i32(static_cast<std::int32_t>(it->second.size()));
            for (const auto& [tid, tname] : it->second) {
                w.i32(tid).text(tname, wire::limits::TaxonomyNameBytes);
            }
        } else {
            w.i32(0);
        }
    }
    auto resp = http::Response::aeds_owned(wire::Aeds::seal_writer(std::move(w), wire::FrameType::AuthorArticlePage));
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
            db.execute_args("INSERT INTO public.article_revision (article_id, revision, title, body, happened_at) VALUES ($1, $2, $3, $4, pg_catalog.clock_timestamp())",
                art_id, next_rev, arows[0][1].as_str(), arows[0][2].as_str());
            copy_revision_metadata(db, art_id, cur_rev, next_rev);
            using P = pg::PgParam;
            const std::array<P, 2> upd_p = {P::i64(next_rev), P::i32(art_id)};
            const std::array<P, 2> ob_p = {P::i32(art_id), P::i64(next_rev)};
            const std::array<pg::PgPipelineItem, 3> pipe = {{
                {"UPDATE public.article SET revision = $1, published_revision = NULL, deleted = true, updated_at = pg_catalog.clock_timestamp() WHERE id = $2", upd_p, {}, true},
                {"DELETE FROM public.article_publication WHERE article_id = $1", lp, {}, true},
                {"INSERT INTO public.blog_outbox (article_id, revision, kind, processed_at) VALUES ($1, $2, 'delete', pg_catalog.clock_timestamp())", ob_p, {}, true},
            }};
            (void)db.execute_pipeline(pipe);
        });
        { auto rel = std::move(conn); }
        (void)runtime.publications.refresh_coalesced(runtime.pool);
        return aeds_empty_no_store(admin.permission_session);
    }, {RatePolicy::Command, true});

    // =========================================================================
    // 2. Admin Article Rollback (5 routes: Availability, Preview, StepUp Begin/Complete, Execute)
    // =========================================================================
    add_admin_step_up_ceremony<AdminStepUpAction::PublishArticleRollback, wire::AdminArticleRollbackIntent,
                               wire::limits::MaxAdminArticleRollbackFrameBytes>(
        router, runtime, wire::routes::AdminArticleRollbackStepUpBegin,
        wire::routes::AdminArticleRollbackStepUpComplete, wire::routes::AdminArticleRollbackAvailability);

    add_admin_route(router, runtime, Method::Get, wire::routes::AdminArticleRollbackPreview,
        [](pg::PgConnection& db, const AuthenticatedActor&, const http::Request& req) {
            std::int32_t art_id = parse_int<std::int32_t>(req.query_bounded("articleId", 10).value_or("")).value_or(0);
            std::int64_t src_rev = parse_int<std::int64_t>(req.query_bounded("sourceRevision", 19).value_or("")).value_or(0);
            if (art_id <= 0 || src_rev <= 0) throw BusinessError(Rejection::Invalid, "Invalid rollback preview coordinates.");
            auto arows = db.query_args(
                "SELECT a.revision, COALESCE(ap.publication_id, 0), sr.title, COALESCE(h.publication_id, 0) "
                "FROM public.article a "
                "LEFT JOIN public.article_publication ap ON ap.article_id = a.id "
                "JOIN public.article_revision sr ON sr.article_id = a.id AND sr.revision = $2 "
                "LEFT JOIN public.article_publication_history h ON h.article_id = a.id AND h.revision = $2 "
                "WHERE a.id = $1 AND NOT a.deleted", art_id, src_rev);
            if (arows.empty()) throw BusinessError(Rejection::NotFound, "Rollback target not found.");
            auto [cur_rev, cur_pub, title, src_pub] = arows[0].unpack<std::int64_t, std::int64_t, std::string, std::int64_t>();
            bool ready = (cur_pub > 0 && src_pub > 0 && src_rev < cur_rev);
            return wire::AdminArticleRollbackPreview{art_id, cur_rev, cur_pub, src_rev, src_pub, std::move(title), ready, ready ? 0 : 1};
        }, RatePolicy::Query, false, true);

    router.add(Method::Post, wire::routes::AdminArticleRollbackExecute, [&runtime](const http::Request& req) {
        auto cmd = wire::Aeds::decode_record<wire::AdminArticleRollbackIntent>(
            req.require_aeds_body(wire::limits::MaxAdminArticleRollbackFrameBytes),
            wire::limits::MaxAdminArticleRollbackFrameBytes);
        if (cmd.article_id <= 0 || cmd.source_revision <= 0 || cmd.reason.size() < 8) {
            throw BusinessError(Rejection::Invalid, "Invalid administrator article rollback intent.");
        }
        auto fp = crypto::Sha384::hash(wire::Aeds::encode_record(cmd));
        auto conn = std::optional{runtime.pool.acquire(pg::DbClass::Mutation)};
        auto admin = runtime.require_admin(conn->get(), req, true);
        auto staged = prepare_article_revision_media_outside_tx(
            runtime, conn, pg::DbClass::Mutation, cmd.article_id, cmd.source_revision, std::nullopt, true);
        wire::AdminArticleRollbackReceipt receipt{};
        bool need_proof = false;

        runtime.lease.run_protected_on(conn->get(), [&](pg::PgConnection& db) {
            auto ex = db.query_args("SELECT fingerprint, article_id, revision, source_revision, previous_publication_id, publication_id, "
                "       publication_no, published_at, rights_snapshot_id, responsibility_snapshot_id "
                "FROM public.admin_article_rollback WHERE principal_id = $1 AND command_id = $2",
                admin.uuid, cmd.idempotency_key);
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
            auto srows = db.query_args("SELECT r.title, r.body, COALESCE(h.publication_id, $2) FROM public.article_revision r "
                "LEFT JOIN public.article_publication_history h ON h.article_id = r.article_id AND h.revision = r.revision "
                "WHERE r.article_id = $1 AND r.revision = $2",
                cmd.article_id, cmd.source_revision);
            if (srows.empty()) throw BusinessError(Rejection::NotFound, "Source revision not found.");

            std::int64_t next_rev = cmd.expected_revision + 1;
            std::int32_t next_pub_no = arows[0][1].as_i32() + 1;
            std::int64_t src_pub_id = std::max<std::int64_t>(1, srows[0][2].as_i64());

            db.execute_args("INSERT INTO public.article_revision (article_id, revision, title, body, happened_at) VALUES ($1, $2, $3, $4, pg_catalog.clock_timestamp())",
                cmd.article_id, next_rev, srows[0][0].as_str(), srows[0][1].as_str());
            copy_revision_metadata(db, cmd.article_id, cmd.source_revision, next_rev);

            db.execute_args("UPDATE public.article SET revision = $1, published_revision = $1, title = $2, body = $3, "
                "publication_count = $4, updated_at = pg_catalog.clock_timestamp() WHERE id = $5",
                next_rev, srows[0][0].as_str(), srows[0][1].as_str(), next_pub_no, cmd.article_id);

            auto pub_row = db.query_args("UPDATE public.article_publication SET "
                "publication_id = nextval(pg_get_serial_sequence('public.article_publication', 'publication_id')), "
                "revision = $2, publication_no = $3, published_at = pg_catalog.clock_timestamp() "
                "WHERE article_id = $1 RETURNING publication_id, published_at",
                cmd.article_id, next_rev, next_pub_no);
            std::int64_t new_pub_id = pub_row[0][0].as_i64();
            std::int64_t pub_ms = pub_row[0][1].as_unix_ms();

            auto [rights_id, resp_id] = ensure_rollback_snapshots(db, cmd.article_id, next_rev, new_pub_id, admin.handle_or_name);
            const std::array<pg::PgParam, 15> p_rb = {
                pg::PgParam::uuid(admin.uuid),
                pg::PgParam::uuid(cmd.idempotency_key),
                pg::PgParam::bytea_view(fp),
                pg::PgParam::i32(cmd.article_id),
                pg::PgParam::i64(cmd.expected_revision),
                pg::PgParam::i64(cmd.source_revision),
                pg::PgParam::i64(next_rev),
                pg::PgParam::i64(src_pub_id),
                pg::PgParam::i64(cmd.expected_publication_id),
                pg::PgParam::i64(new_pub_id),
                pg::PgParam::i32(next_pub_no),
                pg::PgParam::timestamptz_ms(pub_ms),
                pg::PgParam::i64(rights_id),
                pg::PgParam::i64(resp_id),
                pg::PgParam::text_view(cmd.reason),
            };
            const std::array<pg::PgParam, 9> p_hist = {
                pg::PgParam::i32(cmd.article_id),
                pg::PgParam::i64(next_rev),
                pg::PgParam::i32(next_pub_no),
                pg::PgParam::i64(new_pub_id),
                pg::PgParam::i64(cmd.expected_publication_id),
                pg::PgParam::text_view(cmd.reason),
                pg::PgParam::timestamptz_ms(pub_ms),
                pg::PgParam::uuid(admin.uuid),
                pg::PgParam::uuid(cmd.idempotency_key),
            };
            const std::array<pg::PgParam, 3> p_bd = {
                pg::PgParam::i32(cmd.article_id),
                pg::PgParam::i64(new_pub_id),
                pg::PgParam::i64(next_rev),
            };
            const std::array<pg::PgParam, 2> p_ob = {
                pg::PgParam::i32(cmd.article_id),
                pg::PgParam::i64(next_rev),
            };
            const std::array<pg::PgPipelineItem, 4> fin_pipe = {{
                {
                    "INSERT INTO public.admin_article_rollback "
                    "(principal_id, command_id, fingerprint, article_id, previous_revision, source_revision, revision, "
                    " source_publication_id, previous_publication_id, publication_id, publication_no, published_at, "
                    " rights_snapshot_id, responsibility_snapshot_id, reason, destination) "
                    "VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10, $11, $12, $13, $14, $15, 2)",
                    p_rb, {}, true
                },
                {
                    "INSERT INTO public.article_publication_history "
                    "(article_id, event_no, revision, publication_no, publication_id, supersedes_id, kind, reason, happened_at, admin_actor_id, admin_command_id) "
                    "SELECT $1, COALESCE(MAX(event_no), 0) + 1, $2, $3, $4, $5, 'replace', $6, $7, $8, $9 "
                    "FROM public.article_publication_history WHERE article_id = $1",
                    p_hist, {}, true
                },
                {
                    "INSERT INTO public.article_publication_backdrop (article_id, publication_id, revision, baked_pack, baked_sha384) "
                    "SELECT $1, $2, $3, baked_pack, baked_sha384 FROM public.article_revision_backdrop "
                    "WHERE article_id = $1 AND revision = $3 ON CONFLICT (article_id, publication_id) DO NOTHING",
                    p_bd, {}, true
                },
                {
                    "INSERT INTO public.blog_outbox (article_id, revision, kind, processed_at) VALUES ($1, $2, 'publish', pg_catalog.clock_timestamp())",
                    p_ob, {}, true
                },
            }};
            db.execute_pipeline_discard(fin_pipe);
            materialize_publication_media(runtime, db, cmd.article_id, new_pub_id, next_rev, &staged);
            receipt = wire::AdminArticleRollbackReceipt{
                cmd.article_id, next_rev, cmd.source_revision, cmd.expected_publication_id,
                new_pub_id, next_pub_no, pub_ms, rights_id, resp_id
            };
        });
        if (need_proof) return http::Response::aeds_error(428, "MFA_PROOF_REQUIRED", {}, req.trace_id);
        conn.reset();
        (void)runtime.publications.refresh_coalesced(runtime.pool);
        return aeds_no_store(receipt, admin.permission_session);
    }, {RatePolicy::Command, true});

    // =========================================================================
    // 3. Admin Article Draft Rollback (4 routes: Availability, StepUp Begin/Complete, Execute)
    // =========================================================================
    add_admin_step_up_ceremony<AdminStepUpAction::DraftArticleRollback, wire::AdminArticleDraftRollbackIntent,
                               wire::limits::MaxAdminArticleDraftRollbackFrameBytes>(
        router, runtime, wire::routes::AdminArticleDraftRollbackStepUpBegin,
        wire::routes::AdminArticleDraftRollbackStepUpComplete, wire::routes::AdminArticleDraftRollbackAvailability);

    add_admin_step_up_execute<AdminStepUpAction::DraftArticleRollback, wire::AdminArticleDraftRollbackIntent,
                              wire::limits::MaxAdminArticleDraftRollbackFrameBytes, true>(
        router, runtime, wire::routes::AdminArticleDraftRollbackExecute,
        [](pg::PgConnection& db, const AuthenticatedActor& admin, const wire::AdminArticleDraftRollbackIntent& cmd, const std::array<std::uint8_t, 48>& fp) {
            auto arows = db.query_args("SELECT revision, publication_count FROM public.article WHERE id = $1 AND NOT deleted FOR UPDATE", cmd.article_id);
            if (arows.empty() || arows[0][0].as_i64() != cmd.expected_revision) throw BusinessError(Rejection::Conflict, "Article revision changed.");
            auto srows = db.query_args("SELECT title, body FROM public.article_revision WHERE article_id = $1 AND revision = $2", cmd.article_id, cmd.source_revision);
            if (srows.empty()) throw BusinessError(Rejection::NotFound, "Source revision not found.");

            std::int64_t next_rev = cmd.expected_revision + 1;
            std::int32_t next_pub_no = arows[0][1].as_i32() + 1;
            auto [src_title, src_body] = srows[0].unpack<std::string, std::string>();
            db.execute_args("INSERT INTO public.article_revision (article_id, revision, title, body, happened_at) VALUES ($1, $2, $3, $4, pg_catalog.clock_timestamp())",
                            cmd.article_id, next_rev, src_title, src_body);
            copy_revision_metadata(db, cmd.article_id, cmd.source_revision, next_rev);
            db.execute_args(
                "UPDATE public.article SET revision = $1, published_revision = NULL, title = $2, body = $3, "
                "publication_count = $4, updated_at = pg_catalog.clock_timestamp() WHERE id = $5",
                next_rev, src_title, src_body, next_pub_no, cmd.article_id);
            db.execute_args("DELETE FROM public.article_publication WHERE article_id = $1", cmd.article_id);

            auto rel_id = db.scalar("SELECT nextval(pg_get_serial_sequence('public.article_publication', 'publication_id'))")->as_i64();
            auto [rights_id, resp_id] = ensure_rollback_snapshots(db, cmd.article_id, next_rev, rel_id, admin.handle_or_name);
            const std::int64_t now_ms = unix_ms_now();
            const std::int64_t exp_pub = std::max<std::int64_t>(1, cmd.expected_publication_id);
            db.execute_args(
                "INSERT INTO public.admin_article_rollback "
                "(principal_id, command_id, fingerprint, article_id, previous_revision, source_revision, revision, "
                " source_publication_id, previous_publication_id, publication_id, publication_no, published_at, "
                " rights_snapshot_id, responsibility_snapshot_id, reason, destination) "
                "VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10, $11, $12, $13, $14, $15, $16)",
                admin.uuid, cmd.idempotency_key, fp, cmd.article_id, cmd.expected_revision, cmd.source_revision,
                next_rev, exp_pub, exp_pub, rel_id, next_pub_no, pg::PgTimestamptz{now_ms},
                rights_id, resp_id, cmd.reason, cmd.target_status);
            return wire::AdminArticleDraftRollbackReceipt{
                cmd.article_id, next_rev, cmd.source_revision, cmd.expected_publication_id,
                rel_id, next_pub_no, now_ms, rights_id, resp_id, cmd.target_status
            };
        });

    // =========================================================================
    // 4. Admin Article Trash Restore & Trash Publication (9 routes)
    // =========================================================================
    add_admin_step_up_ceremony<AdminStepUpAction::RestoreArticleTrash, wire::AdminArticleTrashRestoreIntent,
                               wire::limits::AdminArticleTrashRestoreIntentFrameBytes>(
        router, runtime, wire::routes::AdminArticleTrashRestoreBegin,
        wire::routes::AdminArticleTrashRestoreComplete, wire::routes::AdminArticleTrashRestoreAvailability);

    router.add(Method::Post, wire::routes::AdminArticleTrashRestoreExecute, [&runtime](const http::Request& req) {
        auto cmd = wire::Aeds::decode_record<wire::AdminArticleTrashRestoreIntent>(
            req.require_aeds_body(wire::limits::AdminArticleTrashRestoreIntentFrameBytes),
            wire::limits::AdminArticleTrashRestoreIntentFrameBytes);
        auto fp = crypto::Sha384::hash(wire::Aeds::encode_record(cmd));
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, true);
        wire::AdminArticleTrashRestoreReceipt receipt{};
        bool need_proof = false;

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            auto ex = db.query_args("SELECT fingerprint, article_id, revision FROM public.admin_article_trash_restore WHERE principal_id = $1 AND command_id = $2",
                admin.uuid, cmd.idempotency_key);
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
            auto arows = db.query_args("SELECT revision, title, body FROM public.article WHERE id = $1 AND deleted AND purged_at IS NULL FOR UPDATE",
                cmd.article_id);
            if (arows.empty() || arows[0][0].as_i64() != cmd.expected_revision) {
                throw BusinessError(Rejection::Conflict, "Deleted article not found or revision changed.");
            }
            std::int64_t next_rev = cmd.expected_revision + 1;
            db.execute_args("INSERT INTO public.article_revision (article_id, revision, title, body, happened_at) VALUES ($1, $2, $3, $4, pg_catalog.clock_timestamp())",
                cmd.article_id, next_rev, arows[0][1].as_str(), arows[0][2].as_str());
            copy_revision_metadata(db, cmd.article_id, cmd.expected_revision, next_rev);
            db.execute_args("UPDATE public.article SET revision = $1, deleted = false, updated_at = pg_catalog.clock_timestamp() WHERE id = $2",
                next_rev, cmd.article_id);
            db.execute_args("INSERT INTO public.admin_article_trash_restore (principal_id, command_id, fingerprint, article_id, previous_revision, revision) "
                "VALUES ($1, $2, $3, $4, $5, $6)",
                admin.uuid, cmd.idempotency_key, fp, cmd.article_id, cmd.expected_revision, next_rev);
            receipt = wire::AdminArticleTrashRestoreReceipt{cmd.article_id, next_rev};
        });
        if (need_proof) return http::Response::aeds_error(428, "MFA_PROOF_REQUIRED", {}, req.trace_id);
        return aeds_no_store(receipt, admin.permission_session);
    }, {RatePolicy::Command, true});

    add_admin_step_up_ceremony<AdminStepUpAction::RestoreDeletedPublication, wire::AdminArticleTrashPublicationIntent, 4096>(
        router, runtime, wire::routes::AdminArticleTrashPublicationBegin,
        wire::routes::AdminArticleTrashPublicationComplete, wire::routes::AdminArticleTrashPublicationAvailability);

    add_admin_route(router, runtime, Method::Get, wire::routes::AdminArticleTrashPublicationPreview,
        [](pg::PgConnection& db, const AuthenticatedActor&, const http::Request& req) {
            std::int32_t art_id = parse_int<std::int32_t>(req.query_bounded("articleId", 10).value_or("")).value_or(0);
            if (art_id <= 0) throw BusinessError(Rejection::Invalid, "Invalid article id.");
            auto rows = db.query_args(
                "SELECT a.revision, h.revision, h.publication_id, r.title "
                "FROM public.article a "
                "JOIN public.article_publication_history h ON h.article_id = a.id AND h.publication_id IS NOT NULL "
                "JOIN public.article_revision r ON r.article_id = a.id AND r.revision = h.revision "
                "WHERE a.id = $1 AND a.deleted AND a.purged_at IS NULL ORDER BY h.event_no DESC LIMIT 1", art_id);
            if (rows.empty()) throw BusinessError(Rejection::NotFound, "Trashed article publication not found.");
            auto [cur_rev, src_rev, src_pub, title] = rows[0].unpack<std::int64_t, std::int64_t, std::int64_t, std::string>();
            return wire::AdminArticleTrashPublicationPreview{art_id, cur_rev, src_rev, src_pub, std::move(title)};
        }, RatePolicy::Query, false, true);

    router.add(Method::Post, wire::routes::AdminArticleTrashPublicationExecute, [&runtime](const http::Request& req) -> http::Response {
        runtime.precheck_admin_request(req);
        auto cmd = wire::Aeds::decode_record<wire::AdminArticleTrashPublicationIntent>(req.require_aeds_body(4096), 4096);
        auto fp = crypto::Sha384::hash(wire::Aeds::encode_record(cmd));
        auto conn = std::optional{runtime.pool.acquire(pg::DbClass::Mutation)};
        auto admin = runtime.require_admin(conn->get(), req, true);
        std::string perm_copy = admin.permission_session;
        auto staged = prepare_article_revision_media_outside_tx(
            runtime, conn, pg::DbClass::Mutation, cmd.article_id, cmd.source_revision, std::nullopt, false);
        bool need_proof = false;
        std::optional<wire::AdminArticleTrashPublicationReceipt> out;
        runtime.lease.run_protected_on(conn->get(), [&](pg::PgConnection& db) {
            if (!runtime.consume_admin_step_up_proof(db, admin, AdminStepUpAction::RestoreDeletedPublication,
                                                     req.header(wire::headers::MfaProof), fp)) {
                need_proof = true;
                return;
            }
            auto arows = db.query_args("SELECT revision, publication_count FROM public.article WHERE id = $1 AND deleted AND purged_at IS NULL FOR UPDATE", cmd.article_id);
            if (arows.empty() || arows[0][0].as_i64() != cmd.expected_revision) throw BusinessError(Rejection::Conflict, "Article revision changed.");
            auto srows = db.query_args("SELECT title, body FROM public.article_revision WHERE article_id = $1 AND revision = $2", cmd.article_id, cmd.source_revision);
            if (srows.empty()) throw BusinessError(Rejection::NotFound, "Source revision not found.");

            std::int64_t next_rev = cmd.expected_revision + 1;
            std::int32_t next_pub_no = arows[0][1].as_i32() + 1;
            auto [src_title, src_body] = srows[0].unpack<std::string, std::string>();
            db.execute_args("INSERT INTO public.article_revision (article_id, revision, title, body, happened_at) VALUES ($1, $2, $3, $4, pg_catalog.clock_timestamp())",
                            cmd.article_id, next_rev, src_title, src_body);
            copy_revision_metadata(db, cmd.article_id, cmd.source_revision, next_rev);
            db.execute_args(
                "UPDATE public.article SET revision = $1, published_revision = $1, deleted = false, title = $2, body = $3, "
                "publication_count = $4, updated_at = pg_catalog.clock_timestamp() WHERE id = $5",
                next_rev, src_title, src_body, next_pub_no, cmd.article_id);
            auto new_pub_id = db.scalar_args(
                "INSERT INTO public.article_publication (article_id, revision, publication_no, published_at) "
                "VALUES ($1, $2, $3, pg_catalog.clock_timestamp()) "
                "ON CONFLICT (article_id) DO UPDATE SET publication_id = nextval(pg_get_serial_sequence('public.article_publication', 'publication_id')), "
                "revision = EXCLUDED.revision, publication_no = EXCLUDED.publication_no, published_at = EXCLUDED.published_at RETURNING publication_id",
                cmd.article_id, next_rev, next_pub_no)->as_i64();
            auto [rights_id, resp_id] = ensure_rollback_snapshots(db, cmd.article_id, next_rev, new_pub_id, admin.handle_or_name);
            db.execute_args(
                "INSERT INTO public.admin_article_rollback "
                "(principal_id, command_id, fingerprint, article_id, previous_revision, source_revision, revision, "
                " source_publication_id, previous_publication_id, publication_id, publication_no, published_at, "
                " rights_snapshot_id, responsibility_snapshot_id, reason, destination, from_trash) "
                "VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10, $11, $12, $13, $14, $15, 2, true)",
                admin.uuid, cmd.idempotency_key, fp, cmd.article_id, cmd.expected_revision, cmd.source_revision,
                next_rev, cmd.source_publication_id, cmd.source_publication_id, new_pub_id, next_pub_no,
                pg::PgTimestamptz{unix_ms_now()}, rights_id, resp_id, cmd.reason);
            append_admin_restored_publication_history(db, admin, cmd.article_id, new_pub_id, cmd.idempotency_key, cmd.reason);
            materialize_publication_media(runtime, db, cmd.article_id, new_pub_id, next_rev, &staged);
            db.execute_args(
                "INSERT INTO public.article_publication_backdrop (article_id, publication_id, revision, baked_pack, baked_sha384) "
                "SELECT $1, $2, $3, baked_pack, baked_sha384 FROM public.article_revision_backdrop "
                "WHERE article_id = $1 AND revision = $3 ON CONFLICT (article_id, publication_id) DO NOTHING",
                cmd.article_id, new_pub_id, next_rev);
            out.emplace(wire::AdminArticleTrashPublicationReceipt{
                cmd.article_id, next_rev, cmd.source_revision, cmd.source_publication_id, new_pub_id
            });
        });
        if (need_proof) return http::Response::aeds_error(428, "MFA_PROOF_REQUIRED", {}, req.trace_id);
        conn.reset();
        (void)runtime.publications.refresh_coalesced(runtime.pool);
        return aeds_no_store(*out, perm_copy);
    }, {RatePolicy::Command, true});

    // =========================================================================
    // 4b. Admin Article Trash Permanent Deletion (5 routes: Availability, Preview, Begin, Complete, Execute)
    // =========================================================================
    auto read_trash_purge_preview = [](pg::PgConnection& db, std::int32_t art_id, std::int64_t expected_rev, bool locking) -> wire::AdminArticleTrashPurgePreview {
        if (art_id <= 0 || expected_rev <= 0) {
            throw BusinessError(Rejection::Invalid, "Invalid article trash purge coordinates.");
        }
        if (locking) {
            if (!db.scalar_args("SELECT id FROM public.article WHERE id = $1 FOR UPDATE", art_id)) {
                throw BusinessError(Rejection::Conflict, "The deleted article changed before this action completed.");
            }
        }
        auto rows = db.query_args(
            "SELECT a.revision, a.title, ("
            "  a.publication_count > 0"
            "  OR EXISTS(SELECT 1 FROM public.article_publication p WHERE p.article_id = a.id)"
            "  OR EXISTS(SELECT 1 FROM public.article_publication_history h WHERE h.article_id = a.id"
            "      AND (h.publication_id IS NOT NULL OR h.publication_no > 0 OR h.kind <> 'delete' OR h.admin_actor_id IS NOT NULL))"
            "  OR EXISTS(SELECT 1 FROM public.article_publication_rights pr WHERE pr.article_id = a.id)"
            "  OR EXISTS(SELECT 1 FROM public.article_publication_responsibility ps WHERE ps.article_id = a.id)"
            "  OR EXISTS(SELECT 1 FROM public.article_publication_canonical pc WHERE pc.article_id = a.id)"
            "  OR EXISTS(SELECT 1 FROM public.article_publication_media pm WHERE pm.article_id = a.id)"
            "  OR EXISTS(SELECT 1 FROM public.admin_article_rollback rb WHERE rb.article_id = a.id)"
            "  OR EXISTS(SELECT 1 FROM public.comment c WHERE c.article_id = a.id)"
            "  OR EXISTS(SELECT 1 FROM public.comment_public_write cw WHERE cw.article_id = a.id)"
            "  OR EXISTS(SELECT 1 FROM public.article_read_hour rh WHERE rh.article_id = a.id)"
            "  OR EXISTS(SELECT 1 FROM public.article_read_dwell rd WHERE rd.article_id = a.id)"
            "  OR EXISTS(SELECT 1 FROM public.article_read_total rt WHERE rt.article_id = a.id)"
            "  OR EXISTS(SELECT 1 FROM public.v1_anon_nullifier vn WHERE vn.article_id = a.id)"
            ") "
            "FROM public.article a "
            "WHERE a.id = $1 AND a.deleted AND a.purged_at IS NULL AND a.published_revision IS NULL "
            "  AND NOT EXISTS(SELECT 1 FROM public.article_publication p WHERE p.article_id = a.id)",
            art_id);
        if (rows.empty() || rows[0][0].as_i64() != expected_rev) {
            throw BusinessError(Rejection::Conflict, "The deleted article changed before this action completed.");
        }
        auto blk_cell = db.scalar_args(
            "SELECT COUNT(DISTINCT canvas_id)::int FROM ("
            "  SELECT canvas_id FROM public.canvas_node WHERE article_id = $1 "
            "  UNION "
            "  SELECT canvas_id FROM public.canvas_link_plan WHERE applied_article_id = $1"
            ") refs",
            art_id);
        std::int32_t blocking_canvas = blk_cell ? blk_cell->as_i32() : 0;
        const bool retained = rows[0][2].as_bool();
        wire::AdminArticleTrashPurgePreview preview{};
        preview.article_id = art_id;
        preview.expected_revision = rows[0][0].as_i64();
        preview.disposition = retained
            ? wire::ArticleTrashPurgeDisposition::SealLedgerRetained
            : wire::ArticleTrashPurgeDisposition::HardDelete;
        preview.blocking_canvas_count = blocking_canvas;
        preview.title = rows[0][1].as_str();
        return preview;
    };

    auto require_actionable_purge = [](const wire::AdminArticleTrashPurgeIntent& intent,
                                       const wire::AdminArticleTrashPurgePreview& preview) {
        if (preview.disposition != intent.disposition) {
            throw BusinessError(Rejection::Conflict, "The article trash purge disposition changed. Reload the trash.");
        }
        if (preview.blocking_canvas_count > 0) {
            throw BusinessError(Rejection::Conflict,
                std::format("This article is still referenced by {} Canvas document(s). Remove those Canvas references before permanently deleting it.",
                    preview.blocking_canvas_count));
        }
    };

    add_admin_availability(router, runtime, wire::routes::AdminArticleTrashPurgeAvailability);

    add_admin_route(router, runtime, Method::Get, wire::routes::AdminArticleTrashPurgePreview,
        [read_trash_purge_preview](pg::PgConnection& db, const AuthenticatedActor&, const http::Request& req) {
            auto art_id = parse_int<std::int32_t>(req.query_bounded("articleId", 10).value_or("")).value_or(0);
            auto rev = parse_int<std::int64_t>(req.query_bounded("revision", 19).value_or("")).value_or(0);
            return read_trash_purge_preview(db, art_id, rev, false);
        }, RatePolicy::Query, false, true);

    router.add(Method::Post, wire::routes::AdminArticleTrashPurgeBegin,
        [&runtime, read_trash_purge_preview, require_actionable_purge](const http::Request& req) {
            auto cmd = wire::Aeds::decode_record<wire::AdminArticleTrashPurgeIntent>(
                req.require_aeds_body(wire::limits::AdminArticleTrashPurgeIntentFrameBytes),
                wire::limits::AdminArticleTrashPurgeIntentFrameBytes);
            auto fp = crypto::Sha384::hash(wire::Aeds::encode_record(cmd));
            auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
            auto admin = runtime.require_admin(conn.get(), req, false);
            std::vector<std::uint8_t> frame;
            runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
                auto preview = read_trash_purge_preview(db, cmd.article_id, cmd.expected_revision, false);
                require_actionable_purge(cmd, preview);
                frame = runtime.begin_admin_step_up(db, admin, AdminStepUpAction::PurgeArticleTrash, fp);
            });
            return aeds_no_store(std::move(frame));
        }, {RatePolicy::Command, true});

    add_admin_step_up_complete<AdminStepUpAction::PurgeArticleTrash>(router, runtime, wire::routes::AdminArticleTrashPurgeComplete);

    router.add(Method::Post, wire::routes::AdminArticleTrashPurgeExecute,
        [&runtime, read_trash_purge_preview, require_actionable_purge](const http::Request& req) {
            auto cmd = wire::Aeds::decode_record<wire::AdminArticleTrashPurgeIntent>(
                req.require_aeds_body(wire::limits::AdminArticleTrashPurgeIntentFrameBytes),
                wire::limits::AdminArticleTrashPurgeIntentFrameBytes);
            auto fp = crypto::Sha384::hash(wire::Aeds::encode_record(cmd));
            auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
            auto admin = runtime.require_admin(conn.get(), req, true);
            wire::AdminArticleTrashPurgeReceipt receipt{};
            bool need_proof = false;

            runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
                auto ex = db.query_args(
                    "SELECT fingerprint, article_id, expected_revision, disposition "
                    "FROM public.admin_article_trash_purge WHERE principal_id = $1 AND command_id = $2",
                    admin.uuid, cmd.idempotency_key);
                if (!ex.empty()) {
                    if (!crypto::fixed_time_equals(ex[0][0].as_bytes(), fp)) {
                        throw BusinessError(Rejection::Conflict, "This administrator command key is already in use.");
                    }
                    receipt = wire::AdminArticleTrashPurgeReceipt{
                        ex[0][1].as_i32(), ex[0][2].as_i64(),
                        static_cast<wire::ArticleTrashPurgeDisposition>(ex[0][3].as_i16())
                    };
                    return;
                }
                if (!runtime.consume_admin_step_up_proof(db, admin, AdminStepUpAction::PurgeArticleTrash,
                                                         req.header(wire::headers::MfaProof), fp)) {
                    need_proof = true;
                    return;
                }
                auto preview = read_trash_purge_preview(db, cmd.article_id, cmd.expected_revision, true);
                require_actionable_purge(cmd, preview);

                const std::array<pg::PgParam, 1> aid_p = {pg::PgParam::i32(cmd.article_id)};
                const std::array<pg::PgParam, 6> purge_rec_p = {
                    pg::PgParam::uuid(admin.uuid),
                    pg::PgParam::uuid(cmd.idempotency_key),
                    pg::PgParam::bytea(fp),
                    pg::PgParam::i32(cmd.article_id),
                    pg::PgParam::i64(cmd.expected_revision),
                    pg::PgParam::i16(static_cast<std::int16_t>(preview.disposition)),
                };
                constexpr std::string_view kInsertPurgeSql =
                    "INSERT INTO public.admin_article_trash_purge "
                    "(principal_id, command_id, fingerprint, article_id, expected_revision, disposition) "
                    "VALUES ($1, $2, $3, $4, $5, $6)";

                if (preview.disposition == wire::ArticleTrashPurgeDisposition::HardDelete) {
                    // Collapse 31 sequential DELETE/UPDATE/INSERT RTTs into ONE strict-FIFO PG v3 pipeline RTT!
                    const std::array<pg::PgPipelineItem, 31> pipe = {{
                        {"DELETE FROM public.article_revision_backdrop WHERE article_id = $1", aid_p, {}, true},
                        {"DELETE FROM public.article_revision_cover WHERE article_id = $1", aid_p, {}, true},
                        {"DELETE FROM public.article_revision_media WHERE article_id = $1", aid_p, {}, true},
                        {"DELETE FROM public.author_document_export WHERE article_id = $1", aid_p, {}, true},
                        {"DELETE FROM public.author_text_posting WHERE article_id = $1", aid_p, {}, true},
                        {"DELETE FROM public.author_text_document WHERE article_id = $1", aid_p, {}, true},
                        {"DELETE FROM public.author_text_property_posting WHERE article_id = $1", aid_p, {}, true},
                        {"DELETE FROM public.author_text_property_document WHERE article_id = $1", aid_p, {}, true},
                        {"DELETE FROM public.article_revision_property_snapshot WHERE article_id = $1", aid_p, {}, true},
                        {"DELETE FROM public.article_property_snapshot_field WHERE article_id = $1", aid_p, {}, true},
                        {"DELETE FROM public.article_property_snapshot WHERE article_id = $1", aid_p, {}, true},
                        {"DELETE FROM public.property_value_command WHERE article_id = $1", aid_p, {}, true},
                        {"DELETE FROM public.property_value WHERE article_id = $1", aid_p, {}, true},
                        {"DELETE FROM public.property_article WHERE article_id = $1", aid_p, {}, true},
                        {"DELETE FROM public.author_recent_open WHERE article_id = $1", aid_p, {}, true},
                        {"DELETE FROM public.article_schedule WHERE article_id = $1", aid_p, {}, true},
                        {"DELETE FROM public.article_schedule_receipt r USING public.article_command c WHERE r.actor_id = c.actor_id AND r.command_id = c.command_id AND c.article_id = $1", aid_p, {}, true},
                        {"DELETE FROM public.article_rollback WHERE article_id = $1", aid_p, {}, true},
                        {"DELETE FROM public.admin_article_trash_restore WHERE article_id = $1", aid_p, {}, true},
                        {"DELETE FROM public.article_body_insertion WHERE article_id = $1", aid_p, {}, true},
                        {"DELETE FROM public.article_revision_tag WHERE article_id = $1", aid_p, {}, true},
                        {"DELETE FROM public.article_revision_category WHERE article_id = $1", aid_p, {}, true},
                        {"UPDATE public.article_revision_responsibility SET source_snapshot_id = NULL WHERE article_id = $1 AND source_snapshot_id IS NOT NULL", aid_p, {}, true},
                        {"DELETE FROM public.article_revision_responsibility WHERE article_id = $1", aid_p, {}, true},
                        {"DELETE FROM public.article_revision_rights WHERE article_id = $1", aid_p, {}, true},
                        {"DELETE FROM public.article_publication_history WHERE article_id = $1", aid_p, {}, true},
                        {"DELETE FROM public.blog_outbox WHERE article_id = $1", aid_p, {}, true},
                        {"DELETE FROM public.article_command WHERE article_id = $1", aid_p, {}, true},
                        {"DELETE FROM public.article_revision WHERE article_id = $1", aid_p, {}, true},
                        {"DELETE FROM public.article WHERE id = $1", aid_p, {}, true},
                        {kInsertPurgeSql, purge_rec_p, {}, true},
                    }};
                    auto aff = db.execute_pipeline(pipe);
                    if (aff[29] != 1) {
                        throw BusinessError(Rejection::Conflict, "The deleted article changed before this action completed.");
                    }
                } else {
                    const std::array<pg::PgParam, 2> seal_p = {
                        pg::PgParam::i32(cmd.article_id),
                        pg::PgParam::i64(cmd.expected_revision),
                    };
                    // Collapse 8 sequential DELETE/UPDATE/INSERT RTTs into ONE strict-FIFO PG v3 pipeline RTT!
                    const std::array<pg::PgPipelineItem, 8> pipe = {{
                        {"DELETE FROM public.author_recent_open WHERE article_id = $1", aid_p, {}, true},
                        {"DELETE FROM public.author_text_posting WHERE article_id = $1", aid_p, {}, true},
                        {"DELETE FROM public.author_text_document WHERE article_id = $1", aid_p, {}, true},
                        {"DELETE FROM public.author_text_property_posting WHERE article_id = $1", aid_p, {}, true},
                        {"DELETE FROM public.author_text_property_document WHERE article_id = $1", aid_p, {}, true},
                        {"DELETE FROM public.article_schedule WHERE article_id = $1", aid_p, {}, true},
                        {
                            "UPDATE public.article SET purged_at = pg_catalog.clock_timestamp() "
                            "WHERE id = $1 AND deleted AND purged_at IS NULL AND published_revision IS NULL AND revision = $2",
                            seal_p, {}, true,
                        },
                        {kInsertPurgeSql, purge_rec_p, {}, true},
                    }};
                    auto aff = db.execute_pipeline(pipe);
                    if (aff[6] != 1) {
                        throw BusinessError(Rejection::Conflict, "The deleted article changed before this action completed.");
                    }
                }

                receipt = wire::AdminArticleTrashPurgeReceipt{
                    cmd.article_id, cmd.expected_revision, preview.disposition
                };
            });
            if (need_proof) return http::Response::aeds_error(428, "MFA_PROOF_REQUIRED", {}, req.trace_id);
            return aeds_no_store(receipt, admin.permission_session);
        }, {RatePolicy::Command, true});

    // =========================================================================
    // 5. Admin Article Archive (6 routes: Availability, Page, Preview, StepUp Begin/Complete, Execute)
    // =========================================================================
    add_admin_step_up_ceremony<AdminStepUpAction::ArticleArchive, wire::AdminArticleArchiveIntent,
                               wire::limits::MaxAdminArticleArchiveFrameBytes>(
        router, runtime, wire::routes::AdminArticleArchiveStepUpBegin,
        wire::routes::AdminArticleArchiveStepUpComplete, wire::routes::AdminArticleArchiveAvailability);

    add_admin_route(router, runtime, Method::Get, wire::routes::AdminArticleArchivePage,
        [](pg::PgConnection& db, const AuthenticatedActor&, const http::Request& req) {
            auto before_q = req.query_bounded("before", 10);
            if (!before_q) before_q = req.query_bounded("beforeId", 10);
            std::int32_t before_id = before_q ? parse_int<std::int32_t>(*before_q).value_or(0) : 0;
            auto rows = db.query_args(
                "SELECT r.article_id, r.revision, r.publication_id, r.publication_no, r.published_at, a.title "
                "FROM public.admin_article_rollback r "
                "JOIN public.article a ON a.id = r.article_id AND a.revision = r.revision "
                "WHERE r.destination = 3 AND NOT a.deleted AND a.purged_at IS NULL AND a.published_revision IS NULL "
                "  AND ($1 = 0 OR r.article_id < $1) "
                "ORDER BY r.article_id DESC LIMIT 21", before_id);
            bool has_more = rows.row_count() > wire::limits::AdminArticleArchivePageSize;
            std::size_t cnt = std::min<std::size_t>(wire::limits::AdminArticleArchivePageSize, rows.row_count());
            std::int32_t next_id = (has_more && cnt > 0) ? rows[cnt - 1][0].as_i32() : 0;
            auto w = wire::Writer::for_aeds_frame();
            w.i32(next_id).i32(static_cast<std::int32_t>(cnt));
            for (std::size_t i = 0; i < cnt; ++i) {
                w.i32(rows[i][0].as_i32()).i64(rows[i][1].as_i64()).i64(rows[i][2].as_i64())
                 .i32(rows[i][3].as_i32()).i64(rows[i][4].as_unix_ms()).text(rows[i][5].as_str(), wire::limits::TitleBytes);
            }
            return wire::Aeds::seal_writer(std::move(w), wire::FrameType::AdminArticleArchivePage);
        }, RatePolicy::Query, false, true);

    add_admin_route(router, runtime, Method::Get, wire::routes::AdminArticleArchivePreview,
        [](pg::PgConnection& db, const AuthenticatedActor&, const http::Request& req) {
            std::int32_t art_id = parse_int<std::int32_t>(req.query_bounded("articleId", 10).value_or("")).value_or(0);
            if (art_id <= 0) throw BusinessError(Rejection::Invalid, "Invalid article id.");
            auto rows = db.query_args(
                "SELECT r.revision, r.publication_id, a.title, a.body "
                "FROM public.admin_article_rollback r JOIN public.article a ON a.id = r.article_id AND a.revision = r.revision "
                "WHERE r.article_id = $1 AND r.destination = 3 AND NOT a.deleted AND a.purged_at IS NULL LIMIT 1", art_id);
            if (rows.empty()) throw BusinessError(Rejection::NotFound, "Archived article not found.");
            auto [rev, pub_id, title, body] = rows[0].unpack<std::int64_t, std::int64_t, std::string, std::string>();
            return wire::AdminArticleArchivePreview{art_id, rev, pub_id, std::move(title), std::move(body)};
        }, RatePolicy::Query, false, true);

    router.add(Method::Post, wire::routes::AdminArticleArchiveExecute, [&runtime](const http::Request& req) -> http::Response {
        runtime.precheck_admin_request(req);
        auto cmd = wire::Aeds::decode_record<wire::AdminArticleArchiveIntent>(
            req.require_aeds_body(wire::limits::MaxAdminArticleArchiveFrameBytes),
            wire::limits::MaxAdminArticleArchiveFrameBytes);
        if (cmd.target_status != 2 && cmd.target_status != 3) throw BusinessError(Rejection::Invalid, "Invalid archive destination.");
        auto fp = crypto::Sha384::hash(wire::Aeds::encode_record(cmd));
        auto conn = std::optional{runtime.pool.acquire(pg::DbClass::Mutation)};
        auto admin = runtime.require_admin(conn->get(), req, true);
        std::string perm_copy = admin.permission_session;
        StagedPublicationMedia staged;
        if (cmd.target_status == 2) {
            const std::int64_t media_src_rev = cmd.source_revision > 0 ? cmd.source_revision : cmd.expected_revision;
            staged = prepare_article_revision_media_outside_tx(
                runtime, conn, pg::DbClass::Mutation, cmd.article_id, media_src_rev, std::nullopt, true);
        }
        bool need_proof = false;
        std::optional<wire::AdminArticleArchiveReceipt> out;
        runtime.lease.run_protected_on(conn->get(), [&](pg::PgConnection& db) {
            if (!runtime.consume_admin_step_up_proof(db, admin, AdminStepUpAction::ArticleArchive,
                                                     req.header(wire::headers::MfaProof), fp)) {
                need_proof = true;
                return;
            }
            auto arows = db.query_args("SELECT revision, publication_count, title, body FROM public.article WHERE id = $1 AND NOT deleted FOR UPDATE", cmd.article_id);
            if (arows.empty() || arows[0][0].as_i64() != cmd.expected_revision) throw BusinessError(Rejection::Conflict, "Article revision changed.");
            auto [cur_rev, pub_cnt, title, body] = arows[0].unpack<std::int64_t, std::int32_t, std::string, std::string>();
            std::int64_t next_rev = cmd.expected_revision + 1;
            std::int32_t next_pub_no = pub_cnt + 1;

            db.execute_args("INSERT INTO public.article_revision (article_id, revision, title, body, happened_at) VALUES ($1, $2, $3, $4, pg_catalog.clock_timestamp())",
                            cmd.article_id, next_rev, title, body);
            copy_revision_metadata(db, cmd.article_id, cmd.source_revision > 0 ? cmd.source_revision : cmd.expected_revision, next_rev);

            std::int64_t new_rel_id = 0;
            const bool to_published = (cmd.target_status == 2);
            if (to_published) {
                db.execute_args("UPDATE public.article SET revision = $1, published_revision = $1, publication_count = $2, updated_at = pg_catalog.clock_timestamp() WHERE id = $3",
                                next_rev, next_pub_no, cmd.article_id);
                new_rel_id = db.scalar_args(
                    "INSERT INTO public.article_publication (article_id, revision, publication_no, published_at) "
                    "VALUES ($1, $2, $3, pg_catalog.clock_timestamp()) "
                    "ON CONFLICT (article_id) DO UPDATE SET publication_id = nextval(pg_get_serial_sequence('public.article_publication', 'publication_id')), "
                    "revision = EXCLUDED.revision, publication_no = EXCLUDED.publication_no, published_at = EXCLUDED.published_at RETURNING publication_id",
                    cmd.article_id, next_rev, next_pub_no)->as_i64();
            } else {
                db.execute_args("UPDATE public.article SET revision = $1, published_revision = NULL, publication_count = $2, updated_at = pg_catalog.clock_timestamp() WHERE id = $3",
                                next_rev, next_pub_no, cmd.article_id);
                db.execute_args("DELETE FROM public.article_publication WHERE article_id = $1", cmd.article_id);
                new_rel_id = db.scalar("SELECT nextval(pg_get_serial_sequence('public.article_publication', 'publication_id'))")->as_i64();
            }

            auto [rights_id, resp_id] = ensure_rollback_snapshots(db, cmd.article_id, next_rev, new_rel_id, admin.handle_or_name);
            const std::int64_t now_ms = unix_ms_now();
            const std::int64_t exp_rel = std::max<std::int64_t>(1, cmd.expected_release_id);
            const std::int64_t src_rev = cmd.source_revision > 0 ? cmd.source_revision : (cmd.expected_revision - 1);
            db.execute_args(
                "INSERT INTO public.admin_article_rollback "
                "(principal_id, command_id, fingerprint, article_id, previous_revision, source_revision, revision, "
                " source_publication_id, previous_publication_id, publication_id, publication_no, published_at, "
                " rights_snapshot_id, responsibility_snapshot_id, reason, destination, from_archive) "
                "VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10, $11, $12, $13, $14, $15, $16, $17)",
                admin.uuid, cmd.idempotency_key, fp, cmd.article_id, cmd.expected_revision, src_rev,
                next_rev, exp_rel, exp_rel, new_rel_id, next_pub_no, pg::PgTimestamptz{now_ms},
                rights_id, resp_id, cmd.reason, cmd.target_status, to_published);
            if (to_published) {
                append_admin_restored_publication_history(db, admin, cmd.article_id, new_rel_id, cmd.idempotency_key, cmd.reason);
                materialize_publication_media(runtime, db, cmd.article_id, new_rel_id, next_rev, &staged);
                db.execute_args(
                    "INSERT INTO public.article_publication_backdrop (article_id, publication_id, revision, baked_pack, baked_sha384) "
                    "SELECT $1, $2, $3, baked_pack, baked_sha384 FROM public.article_revision_backdrop "
                    "WHERE article_id = $1 AND revision = $3 ON CONFLICT (article_id, publication_id) DO NOTHING",
                    cmd.article_id, new_rel_id, next_rev);
            }
            out.emplace(wire::AdminArticleArchiveReceipt{
                cmd.article_id, next_rev, cmd.source_revision, cmd.expected_release_id, new_rel_id,
                next_pub_no, now_ms, rights_id, resp_id, cmd.target_status
            });
        });
        if (need_proof) return http::Response::aeds_error(428, "MFA_PROOF_REQUIRED", {}, req.trace_id);
        conn.reset();
        (void)runtime.publications.refresh_coalesced(runtime.pool);
        return aeds_no_store(*out, perm_copy);
    }, {RatePolicy::Command, true});

    // =========================================================================
    // 6. Admin Taxonomy CRUD (12 routes)
    // =========================================================================
    auto map_taxonomy_list = [&router, &runtime](std::string_view route, bool is_tag) {
        add_admin_route(router, runtime, Method::Get, route, [is_tag](pg::PgConnection& db, const AuthenticatedActor& admin, const http::Request& req) {
            // V2 ?dependency=<id> query returns AdminTaxonomyDependencies (33070)
            if (auto dep_q = req.query_bounded("dependency", 12); dep_q && !dep_q->empty()) {
                auto dep_id = parse_int<std::int32_t>(*dep_q);
                if (!dep_id || *dep_id <= 0) throw BusinessError(Rejection::Invalid, "Invalid taxonomy dependency ID.");
                std::array<pg::PgParam, 1> dp = {pg::PgParam::i32(*dep_id)};
                std::int32_t active_refs = 0, retained_only = 0, aliases = 0;
                if (is_tag) {
                    if (!db.scalar("SELECT 1 FROM public.tag WHERE id = $1", dp)) {
                        throw BusinessError(Rejection::NotFound, "Tag not found.");
                    }
                    active_refs = db.scalar(
                        "SELECT COUNT(DISTINCT a.id)::int FROM public.article_revision_tag art "
                        "JOIN public.article a ON a.id = art.article_id AND a.revision = art.revision WHERE art.tag_id = $1", dp)->as_i32(0);
                    std::int32_t total_refs = db.scalar(
                        "SELECT COUNT(DISTINCT article_id)::int FROM public.article_revision_tag WHERE tag_id = $1", dp)->as_i32(0);
                    retained_only = std::max(0, total_refs - active_refs);
                    aliases = db.scalar("SELECT COUNT(*)::int FROM public.tag_url_name WHERE tag_id = $1", dp)->as_i32(0);
                } else {
                    if (!db.scalar("SELECT 1 FROM public.category WHERE id = $1", dp)) {
                        throw BusinessError(Rejection::NotFound, "Category not found.");
                    }
                    active_refs = db.scalar(
                        "SELECT COUNT(DISTINCT a.id)::int FROM public.article_revision_category arc "
                        "JOIN public.article a ON a.id = arc.article_id AND a.revision = arc.revision WHERE arc.category_id = $1", dp)->as_i32(0);
                    std::int32_t total_refs = db.scalar(
                        "SELECT COUNT(DISTINCT article_id)::int FROM public.article_revision_category WHERE category_id = $1", dp)->as_i32(0);
                    retained_only = std::max(0, total_refs - active_refs);
                }
                auto dw = wire::Writer::for_aeds_frame();
                dw.i32(*dep_id).i32(active_refs).i32(retained_only).i32(aliases);
                auto resp = http::Response::aeds_owned(wire::Aeds::seal_writer(std::move(dw), wire::FrameType::AdminTaxonomyDependencies));
                resp.set_no_store();
                resp.set_header(wire::headers::AdminPermissionSession, admin.permission_session);
                return resp;
            }

            auto after_q = req.query_bounded("after", 10);
            if (!after_q) after_q = req.query_bounded("afterId", 10);
            std::int32_t after_id = after_q ? parse_int<std::int32_t>(*after_q).value_or(0) : 0;
            std::array<pg::PgParam, 1> p = {pg::PgParam::i32(after_id)};
            std::string sql = is_tag
                ? "WITH page AS ("
                  "  SELECT id, name FROM public.tag WHERE ($1 = 0 OR id > $1) ORDER BY id ASC LIMIT 25"
                  ") "
                  "SELECT t.id, t.name, "
                  "       COUNT(DISTINCT a.id) FILTER (WHERE a.published_revision IS NOT NULL AND NOT a.deleted)::int, "
                  "       COUNT(DISTINCT a.id) FILTER (WHERE a.published_revision IS NULL AND NOT a.deleted AND s.article_id IS NULL AND a.publication_count = 0)::int, "
                  "       COUNT(DISTINCT a.id) FILTER (WHERE a.published_revision IS NULL AND NOT a.deleted AND s.article_id IS NOT NULL)::int, "
                  "       COUNT(DISTINCT a.id) FILTER (WHERE a.published_revision IS NULL AND NOT a.deleted AND s.article_id IS NULL AND a.publication_count > 0)::int, "
                  "       COUNT(DISTINCT a.id) FILTER (WHERE a.deleted AND a.purged_at IS NULL)::int, "
                  "       COUNT(DISTINCT art.article_id)::int "
                  "FROM page t "
                  "LEFT JOIN public.article_revision_tag art ON art.tag_id = t.id "
                  "LEFT JOIN public.article a ON a.id = art.article_id AND a.revision = art.revision "
                  "LEFT JOIN public.article_schedule s ON s.article_id = a.id AND s.revision = a.revision AND s.due_at IS NOT NULL "
                  "GROUP BY t.id, t.name ORDER BY t.id ASC"
                : "WITH page AS ("
                  "  SELECT id, name FROM public.category WHERE ($1 = 0 OR id > $1) ORDER BY id ASC LIMIT 25"
                  ") "
                  "SELECT c.id, c.name, "
                  "       COUNT(DISTINCT a.id) FILTER (WHERE a.published_revision IS NOT NULL AND NOT a.deleted)::int, "
                  "       COUNT(DISTINCT a.id) FILTER (WHERE a.published_revision IS NULL AND NOT a.deleted AND s.article_id IS NULL AND a.publication_count = 0)::int, "
                  "       COUNT(DISTINCT a.id) FILTER (WHERE a.published_revision IS NULL AND NOT a.deleted AND s.article_id IS NOT NULL)::int, "
                  "       COUNT(DISTINCT a.id) FILTER (WHERE a.published_revision IS NULL AND NOT a.deleted AND s.article_id IS NULL AND a.publication_count > 0)::int, "
                  "       COUNT(DISTINCT a.id) FILTER (WHERE a.deleted AND a.purged_at IS NULL)::int, "
                  "       COUNT(DISTINCT arc.article_id)::int "
                  "FROM page c "
                  "LEFT JOIN public.article_revision_category arc ON arc.category_id = c.id "
                  "LEFT JOIN public.article a ON a.id = arc.article_id AND a.revision = arc.revision "
                  "LEFT JOIN public.article_schedule s ON s.article_id = a.id AND s.revision = a.revision AND s.due_at IS NOT NULL "
                  "GROUP BY c.id, c.name ORDER BY c.id ASC";
            auto rows = db.query(sql, p);
            bool has_more = rows.row_count() > wire::limits::AdminTaxonomyPageSize;
            std::size_t cnt = std::min<std::size_t>(wire::limits::AdminTaxonomyPageSize, rows.row_count());
            std::int32_t next_id = (has_more && cnt > 0) ? rows[cnt - 1][0].as_i32() : 0;
            auto w = wire::Writer::for_aeds_frame();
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
            auto resp = http::Response::aeds_owned(wire::Aeds::seal_writer(std::move(w), wire::FrameType::AdminTaxonomyPage));
            resp.set_no_store();
            resp.set_header(wire::headers::AdminPermissionSession, admin.permission_session);
            return resp;
        });
    };
    map_taxonomy_list(wire::routes::AdminCategories, false);
    map_taxonomy_list(wire::routes::AdminTags, true);

    add_admin_availability(router, runtime, wire::routes::AdminCategoryMetadataAvailability);

    add_admin_availability(router, runtime, wire::routes::AdminTagMetadataAvailability);

    add_admin_pow_route(router, runtime, wire::routes::AdminCategoryCreatePow, "admin-category-create");

    add_admin_pow_route(router, runtime, wire::routes::AdminTagCreatePow, "admin-tag-create");

    router.add(Method::Post, wire::routes::AdminCategoryMetadataPow, [&runtime](const http::Request& req) {
        std::int32_t id = req.route_i32("id").value_or(0);
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        return runtime.issue_scoped_pow( req, std::format("admin-category-meta:{}:{}", admin.uuid.to_string(), id));
    }, {RatePolicy::Command, true});

    router.add(Method::Post, wire::routes::AdminTagMetadataPow, [&runtime](const http::Request& req) {
        std::int32_t id = req.route_i32("id").value_or(0);
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        return runtime.issue_scoped_pow( req, std::format("admin-tag-meta:{}:{}", admin.uuid.to_string(), id));
    }, {RatePolicy::Command, true});

    auto map_taxonomy_meta_edit = [&router, &runtime](std::string_view route, bool is_tag) {
        router.add(Method::Get, route, [&runtime, is_tag](const http::Request& req) {
            std::int32_t id = req.route_i32("id").value_or(0);
            if (id <= 0) throw BusinessError(Rejection::NotFound, "Taxonomy entry not found.");
            auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
            auto admin = runtime.require_admin(conn.get(), req, false);
            std::string tbl = is_tag ? "public.tag" : "public.category";
            auto cur = conn.get().query_args("SELECT name, COALESCE(description, '') FROM " + tbl + " WHERE id = $1", id);
            if (cur.empty()) throw BusinessError(Rejection::NotFound, "Taxonomy entry not found.");
            std::int64_t rev = conn.get().scalar("SELECT revision FROM public.taxonomy_epoch WHERE singleton")->as_i64(0);
            auto w = wire::Writer::for_aeds_frame();
            w.i32(id).i64(rev).text(cur[0][0].as_str(), wire::limits::TaxonomyNameBytes)
             .text(cur[0][1].as_str(), wire::limits::TaxonomyDescriptionBytes).boolean(false);
            auto resp = http::Response::aeds_owned(wire::Aeds::seal_writer(
                std::move(w), is_tag ? wire::FrameType::AdminTagMetadata : wire::FrameType::AdminCategoryMetadata));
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

            auto fp = crypto::Sha384::hash(raw);
            auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
            auto admin = runtime.require_admin(conn.get(), req, true);
            std::int64_t new_rev = 0;
            bool changed = false;

            runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
                runtime.verify_and_consume_scoped_pow( db, req, std::format("{}:{}:{}", is_tag ? "admin-tag-meta" : "admin-category-meta", admin.uuid.to_string(), id));
                std::string tbl = is_tag ? "public.tag" : "public.category";
                std::string cmd_tbl = is_tag ? "public.admin_tag_metadata_command" : "public.admin_category_metadata_command";
                std::string id_col = is_tag ? "tag_id" : "category_id";

                auto cur = db.query_args("SELECT name, COALESCE(description, '') FROM " + tbl + " WHERE id = $1 FOR UPDATE", id);
                if (cur.empty()) throw BusinessError(Rejection::NotFound, "Taxonomy entry not found.");
                std::string old_name = cur[0][0].as_str();
                std::string old_desc = cur[0][1].as_str();
                changed = (old_name != name || old_desc != desc);

                if (changed) {
                    db.execute_args("UPDATE " + tbl + " SET name = $2, description = $3 WHERE id = $1",
                        id, name, desc.empty() ? pg::PgParam::null(pg::oid::Text) : pg::PgParam::text(desc));
                    new_rev = db.scalar("UPDATE public.taxonomy_epoch SET revision = revision + 1 WHERE singleton RETURNING revision")->as_i64();
                } else {
                    new_rev = db.scalar("SELECT revision FROM public.taxonomy_epoch WHERE singleton")->as_i64();
                }
                (void)expected_rev;
                db.execute_args("INSERT INTO " + cmd_tbl + " (principal_id, request_id, " + id_col +
                    ", revision, old_name, old_description, name, description, changed, fingerprint, session_reference, happened_at) "
                    "VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10, $11, pg_catalog.clock_timestamp()) ON CONFLICT DO NOTHING",
                    admin.uuid, req_id, id, new_rev, old_name, old_desc, name, desc, changed, fp, admin.token_digest);
            });

            if (changed) {
                { auto rel = std::move(conn); }
                (void)runtime.publications.refresh_coalesced(runtime.pool);
            }
            auto w = wire::Writer::for_aeds_frame();
            w.i32(id).i64(new_rev).text(name, wire::limits::TaxonomyNameBytes)
             .text(desc, wire::limits::TaxonomyDescriptionBytes).boolean(changed);
            auto resp = http::Response::aeds_owned(wire::Aeds::seal_writer(
                std::move(w), is_tag ? wire::FrameType::AdminTagMetadata : wire::FrameType::AdminCategoryMetadata));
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
            return aeds_empty_no_store(admin.permission_session);
        }, {RatePolicy::Command, true});
    };
    map_taxonomy_delete(wire::routes::AdminCategoryDelete, false);
    map_taxonomy_delete(wire::routes::AdminTagDelete, true);

    // =========================================================================
    // 7. Admin Site Pages Step-Up, PoW, Single & Legacy Update (5 routes)
    // =========================================================================
    add_admin_route(router, runtime, Method::Get, wire::routes::AdminSitePage,
        [](pg::PgConnection& db, const AuthenticatedActor&, const http::Request& req) {
            auto slug = req.route_param("slug").value_or("");
            auto rows = db.query_args("SELECT revision, COALESCE(markdown, '') FROM public.site_page_content WHERE slug = $1", slug);
            if (rows.empty()) throw BusinessError(Rejection::NotFound, "Unknown site page slug.");
            return contracts::encode_page_content_frame(slug, rows[0][0].as_i64(), unix_ms_now(), rows[0][1].as_str());
        }, RatePolicy::Query, false, true);

    add_admin_pow_route(router, runtime, wire::routes::AdminSitePagePow, "admin-site-page");
    add_admin_step_up_ceremony<AdminStepUpAction::PublishSitePage, wire::AdminSitePagePublish, wire::limits::AdminSitePagePublishFrameBytes>(
        router, runtime, wire::routes::AdminSitePageStepUpBegin, wire::routes::AdminSitePageStepUpComplete);

    add_admin_tx<true>(router, runtime, Method::Put, wire::routes::AdminLegacySitePageUpdate,
        [](pg::PgConnection& db, const AuthenticatedActor& admin, const http::Request& req) {
            auto [slug, md] = contracts::decode_page_content_update_frame(req.require_aeds_body(650000));
            const auto next_d = crypto::Sha384::hash(md);
            auto cur = db.query_args("SELECT revision, COALESCE(markdown, '') FROM public.site_page_content WHERE slug = $1 FOR UPDATE", slug);
            if (cur.empty()) throw BusinessError(Rejection::NotFound, "Unknown site page slug.");
            std::int64_t next_rev = cur[0][0].as_i64() + 1;
            const auto prev_d = crypto::Sha384::hash(cur[0][1].as_str());
            using P = pg::PgParam;
            const std::array<P, 3> upd_p = {P::i64(next_rev), P::text(md), P::text(slug)};
            const std::array<P, 5> aud_p = {P::text(slug), P::i64(next_rev), P::uuid(admin.uuid), P::bytea(prev_d), P::bytea(next_d)};
            const std::array<pg::PgPipelineItem, 2> pipe = {{
                {"UPDATE public.site_page_content SET revision = $1, markdown = $2 WHERE slug = $3", upd_p, {}, true},
                {"INSERT INTO public.site_page_publish_audit (slug, revision, principal_id, previous_digest, next_digest, happened_at) VALUES ($1, $2, $3, $4, $5, pg_catalog.clock_timestamp())", aud_p, {}, true},
            }};
            (void)db.execute_pipeline(pipe);
        }, true, false);

    // =========================================================================
    // 8. Admin Inbox Complete (8 routes: Queue, Thread, Wake WS, ReplyPow, StatusPow, SendNoticePow, SendNotice, Acknowledge)
    // =========================================================================
    add_admin_route(router, runtime, Method::Get, wire::routes::AdminInboxQueue, [&runtime](pg::PgConnection& db, const AuthenticatedActor& admin, const http::Request& req) {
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
                // Exact sargable equivalent of (FLOOR(EXTRACT(EPOCH FROM c.last_message_at)*1000)::bigint, c.id) < (ms, id),
                // enabling direct B-tree index scan on inbox_conversation_admin_activity(last_message_at DESC, id DESC)!
                params.push_back(pg::PgParam::timestamptz_ms(dec->first));
                params.push_back(pg::PgParam::timestamptz_ms(dec->first + 1));
                params.push_back(pg::PgParam::i64(dec->second));
                where += std::format(" AND c.last_message_at < ${} AND (c.last_message_at < ${} OR c.id < ${})",
                                     params.size() - 1, params.size() - 2, params.size());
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
        auto rows = db.query(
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

        auto w = wire::Writer::for_aeds_frame();
        w.text(next_cur, 100).i32(static_cast<std::int32_t>(cnt));
        for (std::size_t i = 0; i < cnt; ++i) {
            const auto& r = rows[i];
            write_admin_inbox_row(w, r[0].as_i64(), r[1].as_uuid(), r[2].as_str(), r[3].as_i16(),
                r[4].as_bool(), r[5].as_unix_ms(), r[6].as_i32(), shared);
        }
        auto resp = http::Response::aeds_owned(wire::Aeds::seal_writer(
            std::move(w), shared ? wire::FrameType::AdminInboxSharedPage : wire::FrameType::AdminInboxPage));
        resp.set_no_store();
        resp.set_header(wire::headers::AdminPermissionSession, admin.permission_session);
        resp.set_header(wire::headers::AdminInboxNoticeEnabled, "1");
        resp.set_header(wire::headers::AdminInboxSharedRead, "1");
        resp.set_header(wire::headers::AdminInboxActivityOrder, "1");
        if (filter_q != "unread" && !(filter_q == "system" && !shared) && !has_cursor && !activity_order) {
            resp.set_header(wire::headers::AdminInboxLive, "1");
        }
        return resp;
    });

    router.add(Method::Get, wire::routes::AdminInboxThread, [&runtime](const http::Request& req) {
        auto conv_id = parse_int<std::int64_t>(req.route_param("id").value_or(""));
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
            mrows = conn.get().query_args("SELECT id, sender, is_internal, sent_at, body FROM public.inbox_message "
                "WHERE conversation_id = $1 AND id < $2 ORDER BY id DESC LIMIT 25",
                *conv_id, *before_msg_id);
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
        auto w = wire::Writer::for_aeds_frame();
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
        auto resp = http::Response::aeds_owned(wire::Aeds::seal_writer(
            std::move(w), shared ? wire::FrameType::AdminInboxSharedThread : wire::FrameType::AdminInboxThread));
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
        auto cid = parse_int<std::int64_t>(req.route_param("id").value_or(""));
        if (!cid || *cid <= 0) throw BusinessError(Rejection::NotFound, "Conversation not found.");
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        return runtime.issue_scoped_pow( req, std::format("admin-inbox-reply:{}:{}", admin.uuid.to_string(), *cid));
    }, {RatePolicy::Command, true});

    router.add(Method::Post, wire::routes::AdminInboxStatusPow, [&runtime](const http::Request& req) {
        auto cid = parse_int<std::int64_t>(req.route_param("id").value_or(""));
        if (!cid || *cid <= 0) throw BusinessError(Rejection::NotFound, "Conversation not found.");
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        return runtime.issue_scoped_pow( req, std::format("admin-inbox-status:{}:{}", admin.uuid.to_string(), *cid));
    }, {RatePolicy::Command, true});

    add_admin_pow_route(router, runtime, wire::routes::AdminInboxSendNoticePow, "admin-inbox-notice");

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
        auto src_ev = parse_int<std::int64_t>(req.header(wire::headers::SourceEventId).value_or("")).value_or(unix_ms_now());
        if (src_ev <= 0) throw BusinessError(Rejection::Invalid, "Invalid X-Fsus-Source-Event-Id.");
        auto fp = crypto::Sha384::hash(raw);

        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, true);
        std::int64_t conv_id = 0, msg_id = 0;
        std::int64_t sent_ms = unix_ms_now();
        bool replayed = false;

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            auto ex = db.query_args("SELECT fingerprint, conversation_id, message_id, sent_at FROM public.inbox_admin_notice WHERE source_event_id = $1",
                src_ev);
            if (!ex.empty()) {
                if (!crypto::fixed_time_equals(ex[0][0].as_bytes(), fp)) throw BusinessError(Rejection::Conflict, "Source event id conflict.");
                conv_id = ex[0][1].as_i64();
                msg_id = ex[0][2].as_i64();
                sent_ms = ex[0][3].as_unix_ms();
                replayed = true;
                return;
            }
            runtime.verify_and_consume_scoped_pow( db, req, std::format("admin-inbox-notice:{}", admin.uuid.to_string()));
            conv_id = db.scalar_args("INSERT INTO public.inbox_conversation (account_id, subject, status, is_system, last_message_at) "
                "VALUES ($1, $2, 2, true, pg_catalog.clock_timestamp()) RETURNING id",
                target_acct, subject)->as_i64();
            auto mr = db.query_args("INSERT INTO public.inbox_message (conversation_id, sender, is_internal, body, sent_at) "
                "VALUES ($1, 2, false, $2, pg_catalog.clock_timestamp()) RETURNING id, sent_at",
                conv_id, body);
            msg_id = mr[0][0].as_i64();
            sent_ms = mr[0][1].as_unix_ms();
            db.execute_args("UPDATE public.inbox_conversation SET last_message_id = $1, last_message_at = pg_catalog.clock_timestamp() WHERE id = $2",
                msg_id, conv_id);
            db.execute_args("INSERT INTO public.inbox_admin_notice "
                "(source_event_id, account_id, conversation_id, message_id, principal_id, session_reference, fingerprint, sent_at) "
                "VALUES ($1, $2, $3, $4, $5, $6, $7, pg_catalog.clock_timestamp())",
                src_ev, target_acct, conv_id, msg_id, admin.uuid, admin.token_digest, fp);
            (void)append_inbox_event(db, target_acct, 12, conv_id, msg_id);
            db.execute_args("SELECT pg_catalog.pg_notify('fsus_v2_inbox', $1)", target_acct.to_string());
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
        auto conv_id = parse_int<std::int64_t>(req.route_param("id").value_or(""));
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
            db.execute_args("INSERT INTO public.inbox_admin_read (conversation_id, read_through, read_at, principal_id, session_reference) "
                "VALUES ($1, $2, pg_catalog.clock_timestamp(), $3, $4) "
                "ON CONFLICT (conversation_id) DO UPDATE SET "
                "read_through = GREATEST(public.inbox_admin_read.read_through, EXCLUDED.read_through), "
                "read_at = EXCLUDED.read_at, principal_id = EXCLUDED.principal_id, session_reference = EXCLUDED.session_reference",
                *conv_id, read_to, admin.uuid, admin.token_digest);
            remaining_unread = db.scalar_args("SELECT COUNT(*)::int FROM public.inbox_message m "
                "LEFT JOIN public.inbox_admin_read ar ON ar.conversation_id = m.conversation_id "
                "WHERE m.conversation_id = $1 AND m.sender = 0 AND NOT m.is_internal "
                "  AND m.id > COALESCE(ar.read_through, 0)",
                *conv_id)->as_i32(0);
        });
        auto resp = http::Response::aeds_empty_success();
        resp.set_no_store();
        resp.set_header(wire::headers::AdminPermissionSession, admin.permission_session);
        resp.set_header(wire::headers::AdminInboxUnread, std::to_string(remaining_unread));
        return resp;
    }, {RatePolicy::Command, true});

    // =========================================================================
    // 9. Admin Site Traffic & Analytics (GET /api/v2/admin/identity/site-traffic.aeds)
    // =========================================================================
    auto parse_traffic_window = [](const http::Request& req) -> std::pair<std::int32_t, std::int32_t> {
        // Returns {windowKind (0=24h,1=7d,2=30d,3=90d), spanDays (1/7/30/90)}
        auto w = req.query_bounded("window", 8).value_or("30d");
        if (w == "24h") return {0, 1};
        if (w == "7d") return {1, 7};
        if (w == "30d") return {2, 30};
        if (w == "90d") return {3, 90};
        throw BusinessError(Rejection::Invalid, "Invalid traffic window; expected 24h, 7d, 30d, or 90d.");
    };

    auto parse_article_id_from_path = [](std::string_view p) -> std::int32_t {
        if (!p.starts_with("/article/")) return 0;
        std::string_view seg = p.substr(9);
        if (seg.empty() || seg.size() > 10 || seg[0] == '0') return 0;
        std::int64_t val = 0;
        auto [ptr, ec] = std::from_chars(seg.data(), seg.data() + seg.size(), val);
        if (ec != std::errc{} || ptr != seg.data() + seg.size() || val <= 0 || val > 2'147'483'647LL) return 0;
        return static_cast<std::int32_t>(val);
    };

    add_admin_route(router, runtime, Method::Get, wire::routes::AdminSiteTraffic, [&runtime, parse_traffic_window, parse_article_id_from_path](pg::PgConnection& db, const AuthenticatedActor& admin, const http::Request& req) {
        const auto [window_kind, span_days] = parse_traffic_window(req);
        const auto bots_q = req.query_bounded("bots", 4).value_or("0");
        if (bots_q != "0" && bots_q != "1") {
            throw BusinessError(Rejection::Invalid, "Invalid bots flag; expected 0 or 1.");
        }
        const bool include_bots = (bots_q == "1");
        const bool enabled = runtime.capabilities.site_traffic || runtime.capabilities.site_traffic_collect;
        const bool regions_cfg = !runtime.capabilities.traffic_regions_path.empty();
        const std::int32_t retention_days = std::clamp(runtime.capabilities.site_traffic_retention_days, 30, 3650);
        const std::int32_t hourly_retention_days = std::clamp(runtime.capabilities.site_traffic_hourly_retention_days, 2, 90);

        auto w = wire::Writer::for_aeds_frame();
        w.boolean(enabled)
         .boolean(enabled && regions_cfg)
         .i32(window_kind)
         .boolean(include_bots)
         .i32(retention_days)
         .i32(hourly_retention_days);

        if (!enabled) {
            // 11 KPI i64s + 7 empty counts + 4 dwell i64s
            for (int i = 0; i < 11; ++i) w.i64(0);
            for (int i = 0; i < 7; ++i) w.i32(0);
            for (int i = 0; i < 4; ++i) w.i64(0);
        } else {
            const auto now_tp = std::chrono::system_clock::now();
            const std::int64_t today_epoch = std::chrono::floor<std::chrono::days>(now_tp).time_since_epoch().count();
            const std::int64_t cur_hour_epoch = std::chrono::floor<std::chrono::hours>(now_tp).time_since_epoch().count();

            auto fmt_day = [](std::int64_t d) {
                return std::format("{:%Y-%m-%d}", std::chrono::sys_days{std::chrono::days{d}});
            };
            auto fmt_hour = [](std::int64_t h) {
                return std::format("{:%Y-%m-%dT%H:00Z}", std::chrono::sys_time<std::chrono::hours>{std::chrono::hours{h}});
            };

            struct SeriesPoint {
                std::string label;
                std::int64_t views = 0;
                std::int64_t uv = 0;
                std::int64_t prev_views = 0;
                std::int64_t verified_reads = 0;
            };
            std::vector<SeriesPoint> series;
            std::int64_t total_views = 0, prev_total_views = 0;
            std::int64_t total_uv = 0, prev_uv = 0, avg_daily_uv = 0;
            std::int64_t verified_reads = 0, prev_verified_reads = 0;
            std::int64_t bot_views = 0, prev_bot_views = 0;
            std::int64_t feed_views = 0, prev_feed_views = 0;

            // Calendar day window for daily dimension tables (for 24h, include yesterday & today UTC)
            const std::int32_t dim_lookback_days = (window_kind == 0) ? 1 : (span_days - 1);
            const std::int32_t prev_dim_start_days = (window_kind == 0) ? 3 : (span_days * 2 - 1);
            const std::int32_t prev_dim_end_days = (window_kind == 0) ? 2 : span_days;

            // Collapse all 11-12 independent read-only analytics queries into 1 single PG 18 pipeline RTT.
            struct HourBucket {
                std::int64_t human_views = 0;
                std::int64_t bot_views = 0;
                HyperLogLog4096 human_hll{};
                HyperLogLog4096 bot_hll{};
                std::int64_t reads = 0;
            };
            struct DayBucket {
                std::int64_t human_views = 0;
                std::int64_t bot_views = 0;
                std::int64_t fallback_human_views = 0;
                std::int64_t fallback_bot_views = 0;
                HyperLogLog4096 human_hll{};
                HyperLogLog4096 bot_hll{};
                std::int64_t reads = 0;
            };
            struct PathEntry {
                std::string path;
                std::int32_t article_id = 0;
                std::string title;
                std::int64_t views = 0;
                std::int64_t reads = 0;
            };
            std::unordered_map<std::string, HourBucket> by_hour;
            std::unordered_map<std::string, DayBucket> by_day;
            std::vector<std::pair<std::string, std::int64_t>> reg_list;
            std::unordered_map<std::string, PathEntry> path_map;
            std::vector<std::pair<std::int32_t, std::int64_t>> ch_list;
            std::vector<std::tuple<std::int32_t, std::string, std::int64_t>> ref_list;
            std::vector<std::pair<std::int32_t, std::int64_t>> dev_list;
            std::vector<std::tuple<std::int32_t, bool, std::int64_t>> br_list;
            std::array<std::int64_t, 4> dwell{0, 0, 0, 0};

            const std::int32_t total_lookback = span_days * 2 - 1;
            const std::array<pg::PgParam, 1> p_total_lb = {pg::PgParam::i32(total_lookback)};
            const std::array<pg::PgParam, 1> p_dim_lb = {pg::PgParam::i32(dim_lookback_days)};
            const std::array<pg::PgParam, 2> p_prev_dim = {pg::PgParam::i32(prev_dim_start_days), pg::PgParam::i32(prev_dim_end_days)};
            const std::array<pg::PgParam, 2> p_dim_bots = {pg::PgParam::i32(dim_lookback_days), pg::PgParam::boolean(include_bots)};

            std::vector<pg::PgPipelineItem> pipe;
            pipe.reserve(13);

            if (window_kind == 0) {
                pipe.push_back({
                    "SELECT to_char(hour_utc AT TIME ZONE 'UTC', 'YYYY-MM-DD\"T\"HH24:00\"Z\"'), is_bot, views, uv_hll "
                    "FROM public.site_traffic_hourly "
                    "WHERE hour_utc >= date_trunc('hour', pg_catalog.clock_timestamp(), 'UTC') - INTERVAL '47 hours'",
                    {},
                    [&](const pg::PgRowView& r) {
                        auto& b = by_hour[r.as_str(0)];
                        if (r.as_bool(1)) {
                            b.bot_views += r.as_i64(2);
                            if (!r.is_null(3)) b.bot_hll.merge_bytes(r.as_bytes_view(3));
                        } else {
                            b.human_views += r.as_i64(2);
                            if (!r.is_null(3)) b.human_hll.merge_bytes(r.as_bytes_view(3));
                        }
                    }
                });
                pipe.push_back({
                    "SELECT to_char(hour_utc AT TIME ZONE 'UTC', 'YYYY-MM-DD\"T\"HH24:00\"Z\"'), SUM(count)::bigint "
                    "FROM public.article_read_hour "
                    "WHERE hour_utc >= date_trunc('hour', pg_catalog.clock_timestamp(), 'UTC') - INTERVAL '47 hours' "
                    "GROUP BY hour_utc",
                    {},
                    [&](const pg::PgRowView& r) { by_hour[r.as_str(0)].reads += r.as_i64(1); }
                });
            } else {
                pipe.push_back({
                    "SELECT to_char(day_utc, 'YYYY-MM-DD'), is_bot, views, uv_hll "
                    "FROM public.site_traffic_daily_summary "
                    "WHERE day_utc >= ((pg_catalog.clock_timestamp() AT TIME ZONE 'UTC')::date - $1::int)",
                    p_total_lb,
                    [&](const pg::PgRowView& r) {
                        auto& b = by_day[r.as_str(0)];
                        if (r.as_bool(1)) {
                            b.bot_views += r.as_i64(2);
                            if (!r.is_null(3)) b.bot_hll.merge_bytes(r.as_bytes_view(3));
                        } else {
                            b.human_views += r.as_i64(2);
                            if (!r.is_null(3)) b.human_hll.merge_bytes(r.as_bytes_view(3));
                        }
                    }
                });
                pipe.push_back({
                    "SELECT to_char(day_utc, 'YYYY-MM-DD'), is_bot, SUM(views)::bigint "
                    "FROM public.site_traffic_daily "
                    "WHERE day_utc >= ((pg_catalog.clock_timestamp() AT TIME ZONE 'UTC')::date - $1::int) "
                    "GROUP BY day_utc, is_bot",
                    p_total_lb,
                    [&](const pg::PgRowView& r) {
                        auto& b = by_day[r.as_str(0)];
                        if (r.as_bool(1)) b.fallback_bot_views += r.as_i64(2);
                        else b.fallback_human_views += r.as_i64(2);
                    }
                });
                pipe.push_back({
                    "SELECT to_char((hour_utc AT TIME ZONE 'UTC')::date, 'YYYY-MM-DD'), SUM(count)::bigint "
                    "FROM public.article_read_hour "
                    "WHERE hour_utc >= ((((pg_catalog.clock_timestamp() AT TIME ZONE 'UTC')::date - $1::int)::timestamp) AT TIME ZONE 'UTC') "
                    "GROUP BY 1",
                    p_total_lb,
                    [&](const pg::PgRowView& r) { by_day[r.as_str(0)].reads += r.as_i64(1); }
                });
            }

            // Feed views (current & previous)
            pipe.push_back({
                "SELECT COALESCE(SUM(views), 0)::bigint FROM public.site_traffic_referrer_daily "
                "WHERE channel = 3 AND day_utc >= ((pg_catalog.clock_timestamp() AT TIME ZONE 'UTC')::date - $1::int)",
                p_dim_lb,
                [&](const pg::PgRowView& r) { feed_views = r.as_i64(0); }
            });
            pipe.push_back({
                "SELECT COALESCE(SUM(views), 0)::bigint FROM public.site_traffic_referrer_daily "
                "WHERE channel = 3 AND day_utc >= ((pg_catalog.clock_timestamp() AT TIME ZONE 'UTC')::date - $1::int) "
                "  AND day_utc <= ((pg_catalog.clock_timestamp() AT TIME ZONE 'UTC')::date - $2::int)",
                p_prev_dim,
                [&](const pg::PgRowView& r) { prev_feed_views = r.as_i64(0); }
            });

            // Regions (Top 30)
            if (regions_cfg) {
                pipe.push_back({
                    "SELECT region, SUM(views)::bigint "
                    "FROM public.site_traffic_daily "
                    "WHERE day_utc >= ((pg_catalog.clock_timestamp() AT TIME ZONE 'UTC')::date - $1::int) "
                    "  AND ($2 OR NOT is_bot) "
                    "GROUP BY region HAVING SUM(views) > 0 "
                    "ORDER BY SUM(views) DESC, region ASC LIMIT 30",
                    p_dim_bots,
                    [&](const pg::PgRowView& r) { reg_list.emplace_back(r.as_str(0), r.as_i64(1)); }
                });
            }

            // Top Paths + Article Read Depth enrichment (Top 30)
            pipe.push_back({
                "SELECT path, SUM(views)::bigint "
                "FROM public.site_traffic_path_daily "
                "WHERE day_utc >= ((pg_catalog.clock_timestamp() AT TIME ZONE 'UTC')::date - $1::int) "
                "  AND ($2 OR NOT is_bot) "
                "GROUP BY path HAVING SUM(views) > 0 "
                "ORDER BY SUM(views) DESC, path ASC LIMIT 40",
                p_dim_bots,
                [&](const pg::PgRowView& r) {
                    std::string p = r.as_str(0);
                    PathEntry e;
                    e.path = p;
                    e.article_id = parse_article_id_from_path(p);
                    e.views = r.as_i64(1);
                    path_map.emplace(std::move(p), std::move(e));
                }
            });
            if (window_kind == 0) {
                pipe.push_back({
                    "SELECT article_id, SUM(count)::bigint FROM public.article_read_hour "
                    "WHERE hour_utc >= date_trunc('hour', pg_catalog.clock_timestamp(), 'UTC') - INTERVAL '23 hours' "
                    "GROUP BY article_id ORDER BY 2 DESC LIMIT 30",
                    {},
                    [&](const pg::PgRowView& r) {
                        const std::int32_t aid = r.as_i32(0);
                        const std::string apath = std::format("/article/{}", aid);
                        auto& entry = path_map[apath];
                        if (entry.path.empty()) {
                            entry.path = apath;
                            entry.article_id = aid;
                        }
                        entry.reads = r.as_i64(1);
                    }
                });
            } else {
                pipe.push_back({
                    "SELECT article_id, SUM(count)::bigint FROM public.article_read_hour "
                    "WHERE hour_utc >= ((((pg_catalog.clock_timestamp() AT TIME ZONE 'UTC')::date - $1::int)::timestamp) AT TIME ZONE 'UTC') "
                    "GROUP BY article_id ORDER BY 2 DESC LIMIT 30",
                    p_dim_lb,
                    [&](const pg::PgRowView& r) {
                        const std::int32_t aid = r.as_i32(0);
                        const std::string apath = std::format("/article/{}", aid);
                        auto& entry = path_map[apath];
                        if (entry.path.empty()) {
                            entry.path = apath;
                            entry.article_id = aid;
                        }
                        entry.reads = r.as_i64(1);
                    }
                });
            }

            // Acquisition Channels (0..3)
            pipe.push_back({
                "SELECT channel::int4, SUM(views)::bigint "
                "FROM public.site_traffic_referrer_daily "
                "WHERE day_utc >= ((pg_catalog.clock_timestamp() AT TIME ZONE 'UTC')::date - $1::int) "
                "GROUP BY channel HAVING SUM(views) > 0 ORDER BY SUM(views) DESC, channel ASC LIMIT 4",
                p_dim_lb,
                [&](const pg::PgRowView& r) { ch_list.emplace_back(r.as_i32(0), r.as_i64(1)); }
            });

            // Top Referrers (Top 30)
            pipe.push_back({
                "SELECT channel::int4, domain, SUM(views)::bigint "
                "FROM public.site_traffic_referrer_daily "
                "WHERE day_utc >= ((pg_catalog.clock_timestamp() AT TIME ZONE 'UTC')::date - $1::int) "
                "GROUP BY channel, domain HAVING SUM(views) > 0 "
                "ORDER BY SUM(views) DESC, domain ASC LIMIT 30",
                p_dim_lb,
                [&](const pg::PgRowView& r) { ref_list.emplace_back(r.as_i32(0), r.as_str(1), r.as_i64(2)); }
            });

            // Devices (0..3, honoring include_bots)
            pipe.push_back({
                "SELECT device::int4, SUM(views)::bigint "
                "FROM public.site_traffic_client_daily "
                "WHERE day_utc >= ((pg_catalog.clock_timestamp() AT TIME ZONE 'UTC')::date - $1::int) "
                "  AND ($2 OR NOT is_bot) "
                "GROUP BY device HAVING SUM(views) > 0 "
                "ORDER BY SUM(views) DESC, device ASC LIMIT 4",
                p_dim_bots,
                [&](const pg::PgRowView& r) { dev_list.emplace_back(r.as_i32(0), r.as_i64(1)); }
            });

            // Browsers & Bots
            pipe.push_back({
                "SELECT browser::int4, is_bot, SUM(views)::bigint "
                "FROM public.site_traffic_client_daily "
                "WHERE day_utc >= ((pg_catalog.clock_timestamp() AT TIME ZONE 'UTC')::date - $1::int) "
                "GROUP BY browser, is_bot HAVING SUM(views) > 0 "
                "ORDER BY SUM(views) DESC, browser ASC LIMIT 14",
                p_dim_lb,
                [&](const pg::PgRowView& r) { br_list.emplace_back(r.as_i32(0), r.as_bool(1), r.as_i64(2)); }
            });

            // Site-wide Reading Dwell Distribution (4 buckets)
            pipe.push_back({
                "SELECT bucket, SUM(count)::bigint FROM public.article_read_dwell "
                "WHERE day_utc >= ((pg_catalog.clock_timestamp() AT TIME ZONE 'UTC')::date - $1::int) "
                "GROUP BY bucket",
                p_dim_lb,
                [&](const pg::PgRowView& r) {
                    const std::int32_t bk = r.as_i32(0);
                    if (bk >= 0 && bk < 4) dwell[static_cast<std::size_t>(bk)] = r.as_i64(1);
                }
            });

            db.execute_pipeline_discard(pipe);

            if (window_kind == 0) {
                // Merge hourly HLLs within each UTC calendar day (consistent with daily-rotating salt)
                std::unordered_map<std::int64_t, HyperLogLog4096> cur_day_hlls;
                std::unordered_map<std::int64_t, HyperLogLog4096> prev_day_hlls;
                series.reserve(24);
                for (int i = 0; i < 24; ++i) {
                    const std::int64_t ch = cur_hour_epoch - (23 - i);
                    const std::int64_t ph = ch - 24;
                    const std::string clabel = fmt_hour(ch);
                    const std::string plabel = fmt_hour(ph);
                    const std::int64_t cday = (ch >= 0) ? (ch / 24) : ((ch - 23) / 24);
                    const std::int64_t pday = (ph >= 0) ? (ph / 24) : ((ph - 23) / 24);

                    SeriesPoint pt;
                    pt.label = clabel;
                    if (auto it = by_hour.find(clabel); it != by_hour.end()) {
                        const auto& hb = it->second;
                        pt.views = hb.human_views + (include_bots ? hb.bot_views : 0);
                        HyperLogLog4096 hll = hb.human_hll;
                        if (include_bots) hll.merge(hb.bot_hll);
                        pt.uv = hll.estimate();
                        cur_day_hlls[cday].merge(hll);
                        pt.verified_reads = hb.reads;
                        bot_views += hb.bot_views;
                        verified_reads += hb.reads;
                    }
                    if (auto it = by_hour.find(plabel); it != by_hour.end()) {
                        const auto& hb = it->second;
                        pt.prev_views = hb.human_views + (include_bots ? hb.bot_views : 0);
                        HyperLogLog4096 hll = hb.human_hll;
                        if (include_bots) hll.merge(hb.bot_hll);
                        prev_day_hlls[pday].merge(hll);
                        prev_bot_views += hb.bot_views;
                        prev_verified_reads += hb.reads;
                    }
                    total_views += pt.views;
                    prev_total_views += pt.prev_views;
                    series.push_back(std::move(pt));
                }
                for (const auto& [_, hll] : cur_day_hlls) total_uv += hll.estimate();
                for (const auto& [_, hll] : prev_day_hlls) prev_uv += hll.estimate();
                avg_daily_uv = total_uv;
            } else {
                series.reserve(static_cast<std::size_t>(span_days));
                for (int i = 0; i < span_days; ++i) {
                    const std::int64_t cd = today_epoch - (span_days - 1 - i);
                    const std::int64_t pd = cd - span_days;
                    const std::string clabel = fmt_day(cd);
                    const std::string plabel = fmt_day(pd);

                    SeriesPoint pt;
                    pt.label = clabel;
                    if (auto it = by_day.find(clabel); it != by_day.end()) {
                        const auto& dbk = it->second;
                        const std::int64_t hv = (dbk.human_views > 0) ? dbk.human_views : dbk.fallback_human_views;
                        const std::int64_t bv = (dbk.bot_views > 0) ? dbk.bot_views : dbk.fallback_bot_views;
                        pt.views = hv + (include_bots ? bv : 0);
                        HyperLogLog4096 hll = dbk.human_hll;
                        if (include_bots) hll.merge(dbk.bot_hll);
                        pt.uv = hll.estimate();
                        pt.verified_reads = dbk.reads;
                        bot_views += bv;
                        verified_reads += dbk.reads;
                    }
                    if (auto it = by_day.find(plabel); it != by_day.end()) {
                        const auto& dbk = it->second;
                        const std::int64_t hv = (dbk.human_views > 0) ? dbk.human_views : dbk.fallback_human_views;
                        const std::int64_t bv = (dbk.bot_views > 0) ? dbk.bot_views : dbk.fallback_bot_views;
                        pt.prev_views = hv + (include_bots ? bv : 0);
                        HyperLogLog4096 hll = dbk.human_hll;
                        if (include_bots) hll.merge(dbk.bot_hll);
                        prev_uv += hll.estimate();
                        prev_bot_views += bv;
                        prev_verified_reads += dbk.reads;
                    }
                    total_views += pt.views;
                    prev_total_views += pt.prev_views;
                    total_uv += pt.uv;
                    series.push_back(std::move(pt));
                }
                avg_daily_uv = static_cast<std::int64_t>(
                    std::llround(static_cast<double>(total_uv) / static_cast<double>(span_days)));
            }

            // Write 11 KPI i64s
            w.i64(total_views)
             .i64(prev_total_views)
             .i64(total_uv)
             .i64(prev_uv)
             .i64(avg_daily_uv)
             .i64(verified_reads)
             .i64(prev_verified_reads)
             .i64(bot_views)
             .i64(prev_bot_views)
             .i64(feed_views)
             .i64(prev_feed_views);

            // 1. Time Series
            w.i32(static_cast<std::int32_t>(series.size()));
            for (const auto& pt : series) {
                w.text(pt.label, 20)
                 .i64(pt.views)
                 .i64(pt.uv)
                 .i64(pt.prev_views)
                 .i64(pt.verified_reads);
            }

            // 2. Regions (Top 30)
            w.i32(static_cast<std::int32_t>(reg_list.size()));
            for (const auto& [reg, cnt] : reg_list) {
                w.text(reg, 7).i64(cnt);
            }

            // 3. Top Paths + Article Read Depth enrichment (Top 30)
            // Enrich article titles from lock-free PublicSnapshot first, falling back to public.article
            std::vector<std::int32_t> missing_title_ids;
            auto snap = runtime.publications.current();
            for (auto& [_, e] : path_map) {
                if (e.article_id <= 0) continue;
                if (snap) {
                    if (auto it = snap->article_index_by_id.find(e.article_id); it != snap->article_index_by_id.end()) {
                        e.title = std::string(snap->articles[it->second].title());
                        continue;
                    }
                }
                missing_title_ids.push_back(e.article_id);
            }
            if (!missing_title_ids.empty()) {
                auto trows = db.query_args(
                    "SELECT id, title FROM public.article WHERE id = ANY($1::int4[])",
                    missing_title_ids);
                for (const auto& r : trows.rows) {
                    const std::string apath = std::format("/article/{}", r[0].as_i32());
                    if (auto it = path_map.find(apath); it != path_map.end()) {
                        it->second.title = r[1].as_str();
                    }
                }
            }

            std::vector<PathEntry> top_paths;
            top_paths.reserve(path_map.size());
            for (auto& [_, e] : path_map) top_paths.push_back(std::move(e));
            std::sort(top_paths.begin(), top_paths.end(), [](const PathEntry& a, const PathEntry& b) {
                if (a.views != b.views) return a.views > b.views;
                if (a.reads != b.reads) return a.reads > b.reads;
                return a.path < b.path;
            });
            if (top_paths.size() > 30) top_paths.resize(30);
            w.i32(static_cast<std::int32_t>(top_paths.size()));
            for (const auto& e : top_paths) {
                std::string t_trimmed = e.title;
                if (t_trimmed.size() > 256) {
                    std::size_t n = 256;
                    while (n > 0 && (static_cast<unsigned char>(t_trimmed[n]) & 0xC0u) == 0x80u) --n;
                    t_trimmed.resize(n);
                }
                w.text(e.path, 128)
                 .i32(e.article_id)
                 .text(t_trimmed, 256)
                 .i64(e.views)
                 .i64(e.reads);
            }

            // 4. Acquisition Channels (0..3)
            w.i32(static_cast<std::int32_t>(ch_list.size()));
            for (const auto& [ch, cnt] : ch_list) {
                w.i32(ch).i64(cnt);
            }

            // 5. Top Referrers (Top 30)
            w.i32(static_cast<std::int32_t>(ref_list.size()));
            for (const auto& [ch, dom, cnt] : ref_list) {
                w.i32(ch).text(dom, 128).i64(cnt);
            }

            // 6. Devices (0..3)
            w.i32(static_cast<std::int32_t>(dev_list.size()));
            for (const auto& [dev, cnt] : dev_list) {
                w.i32(dev).i64(cnt);
            }

            // 7. Browsers & Bots
            w.i32(static_cast<std::int32_t>(br_list.size()));
            for (const auto& [br, is_bot, cnt] : br_list) {
                w.i32(br).boolean(is_bot).i64(cnt);
            }

            // 8. Site-wide Reading Dwell Distribution
            for (std::int64_t d : dwell) w.i64(d);
        }

        auto resp = http::Response::aeds_owned(wire::Aeds::seal_writer(std::move(w), wire::FrameType::AdminSiteTraffic));
        resp.set_no_store();
        resp.set_header(wire::headers::AdminPermissionSession, admin.permission_session);
        return resp;
    });

    // =========================================================================
    // 10. Admin Site Traffic Article Drill-Down (GET /api/v2/admin/identity/site-traffic/article/{id:int}.aeds)
    // =========================================================================
    add_admin_route(router, runtime, Method::Get, wire::routes::AdminSiteTrafficArticleDetail, [&runtime, parse_traffic_window](pg::PgConnection& db, const AuthenticatedActor& admin, const http::Request& req) {
        const auto art_id_opt = req.route_i32("id");
        if (!art_id_opt || *art_id_opt <= 0) {
            throw BusinessError(Rejection::Invalid, "Invalid article id.");
        }
        const std::int32_t art_id = *art_id_opt;
        const auto [window_kind, span_days] = parse_traffic_window(req);
        const std::string_view bots_q = req.query_bounded("bots", 8).value_or("0");
        if (bots_q != "0" && bots_q != "1") {
            throw BusinessError(Rejection::Invalid, "Invalid bots flag; expected 0 or 1.");
        }
        const bool include_bots = (bots_q == "1");
        const bool enabled = runtime.capabilities.site_traffic || runtime.capabilities.site_traffic_collect;
        const bool regions_cfg = enabled && !runtime.capabilities.traffic_regions_path.empty();
        const std::int32_t dim_lookback_days = (window_kind == 0) ? 1 : (span_days - 1);

        // Collapse all 5-6 independent read-only drill-down queries into 1 single PG 18 pipeline RTT.
        bool found_title = false;
        std::string title;
        std::int64_t all_time_reads = 0;
        std::int64_t window_views = 0;
        std::array<std::int64_t, 4> dwell{0, 0, 0, 0};
        std::unordered_map<std::string, std::int64_t> by_bucket;
        std::array<std::int64_t, 24> hour_of_day{};
        std::vector<std::pair<std::string, std::int64_t>> art_regions;

        const std::string apath = std::format("/article/{}", art_id);
        const std::array<pg::PgParam, 1> p_art = {pg::PgParam::i32(art_id)};
        const std::array<pg::PgParam, 2> p_path_lb = {pg::PgParam::text_view(apath), pg::PgParam::i32(dim_lookback_days)};
        const std::array<pg::PgParam, 2> p_art_lb = {pg::PgParam::i32(art_id), pg::PgParam::i32(dim_lookback_days)};

        std::vector<pg::PgPipelineItem> pipe;
        pipe.reserve(6);
        pipe.push_back({
            "SELECT title FROM public.article WHERE id = $1",
            p_art,
            [&](const pg::PgRowView& r) {
                if (!r.is_null(0)) {
                    found_title = true;
                    title = r.as_str(0);
                }
            }
        });
        pipe.push_back({
            "SELECT views::bigint FROM public.article_read_total WHERE article_id = $1",
            p_art,
            [&](const pg::PgRowView& r) { all_time_reads = r.as_i64(0); }
        });
        pipe.push_back({
            include_bots
                ? "SELECT COALESCE(SUM(views), 0)::bigint FROM public.site_traffic_path_daily "
                  "WHERE path = $1 AND day_utc >= ((pg_catalog.clock_timestamp() AT TIME ZONE 'UTC')::date - $2::int)"
                : "SELECT COALESCE(SUM(views), 0)::bigint FROM public.site_traffic_path_daily "
                  "WHERE path = $1 AND NOT is_bot AND day_utc >= ((pg_catalog.clock_timestamp() AT TIME ZONE 'UTC')::date - $2::int)",
            p_path_lb,
            [&](const pg::PgRowView& r) { window_views = r.as_i64(0); }
        });
        pipe.push_back({
            "SELECT bucket, SUM(count)::bigint FROM public.article_read_dwell "
            "WHERE article_id = $1 AND day_utc >= ((pg_catalog.clock_timestamp() AT TIME ZONE 'UTC')::date - $2::int) "
            "GROUP BY bucket",
            p_art_lb,
            [&](const pg::PgRowView& r) {
                const std::int32_t bk = r.as_i32(0);
                if (bk >= 0 && bk < 4) dwell[static_cast<std::size_t>(bk)] = r.as_i64(1);
            }
        });
        if (window_kind == 0) {
            pipe.push_back({
                "SELECT to_char(hour_utc AT TIME ZONE 'UTC', 'YYYY-MM-DD\"T\"HH24:00\"Z\"'), "
                "       EXTRACT(HOUR FROM (hour_utc AT TIME ZONE 'UTC'))::int4, count "
                "FROM public.article_read_hour "
                "WHERE article_id = $1 "
                "  AND hour_utc >= date_trunc('hour', pg_catalog.clock_timestamp(), 'UTC') - INTERVAL '23 hours'",
                p_art,
                [&](const pg::PgRowView& r) {
                    const std::int64_t cnt = r.as_i64(2);
                    by_bucket[r.as_str(0)] += cnt;
                    const std::int32_t hr = r.as_i32(1);
                    if (hr >= 0 && hr < 24) hour_of_day[static_cast<std::size_t>(hr)] += cnt;
                }
            });
        } else {
            pipe.push_back({
                "SELECT to_char((hour_utc AT TIME ZONE 'UTC')::date, 'YYYY-MM-DD'), "
                "       EXTRACT(HOUR FROM (hour_utc AT TIME ZONE 'UTC'))::int4, count "
                "FROM public.article_read_hour "
                "WHERE article_id = $1 "
                "  AND hour_utc >= ((((pg_catalog.clock_timestamp() AT TIME ZONE 'UTC')::date - $2::int)::timestamp) AT TIME ZONE 'UTC')",
                p_art_lb,
                [&](const pg::PgRowView& r) {
                    const std::int64_t cnt = r.as_i64(2);
                    by_bucket[r.as_str(0)] += cnt;
                    const std::int32_t hr = r.as_i32(1);
                    if (hr >= 0 && hr < 24) hour_of_day[static_cast<std::size_t>(hr)] += cnt;
                }
            });
        }
        if (regions_cfg) {
            pipe.push_back({
                include_bots
                    ? "SELECT region, SUM(views)::bigint "
                      "FROM public.site_traffic_article_region_daily "
                      "WHERE article_id = $1 AND day_utc >= ((pg_catalog.clock_timestamp() AT TIME ZONE 'UTC')::date - $2::int) "
                      "GROUP BY region HAVING SUM(views) > 0 "
                      "ORDER BY SUM(views) DESC, region ASC LIMIT 64"
                    : "SELECT region, SUM(views)::bigint "
                      "FROM public.site_traffic_article_region_daily "
                      "WHERE article_id = $1 AND NOT is_bot AND day_utc >= ((pg_catalog.clock_timestamp() AT TIME ZONE 'UTC')::date - $2::int) "
                      "GROUP BY region HAVING SUM(views) > 0 "
                      "ORDER BY SUM(views) DESC, region ASC LIMIT 64",
                p_art_lb,
                [&](const pg::PgRowView& r) { art_regions.emplace_back(r.as_str(0), r.as_i64(1)); }
            });
        }

        db.execute_pipeline_discard(pipe);
        if (!found_title) {
            throw BusinessError(Rejection::NotFound, "Article not found.");
        }
        if (title.size() > 256) {
            std::size_t n = 256;
            while (n > 0 && (static_cast<unsigned char>(title[n]) & 0xC0u) == 0x80u) --n;
            title.resize(n);
        }

        const auto now_tp = std::chrono::system_clock::now();
        const std::int64_t today_epoch = std::chrono::floor<std::chrono::days>(now_tp).time_since_epoch().count();
        const std::int64_t cur_hour_epoch = std::chrono::floor<std::chrono::hours>(now_tp).time_since_epoch().count();

        std::vector<std::pair<std::string, std::int64_t>> points;
        std::int64_t window_reads = 0;

        if (window_kind == 0) {
            points.reserve(24);
            for (int i = 0; i < 24; ++i) {
                const std::int64_t h = cur_hour_epoch - (23 - i);
                std::string lbl = std::format("{:%Y-%m-%dT%H:00Z}", std::chrono::sys_time<std::chrono::hours>{std::chrono::hours{h}});
                const auto it = by_bucket.find(lbl);
                const std::int64_t v = (it != by_bucket.end()) ? it->second : 0;
                window_reads += v;
                points.emplace_back(std::move(lbl), v);
            }
        } else {
            points.reserve(static_cast<std::size_t>(span_days));
            for (int i = 0; i < span_days; ++i) {
                const std::int64_t d = today_epoch - (span_days - 1 - i);
                std::string lbl = std::format("{:%Y-%m-%d}", std::chrono::sys_days{std::chrono::days{d}});
                const auto it = by_bucket.find(lbl);
                const std::int64_t v = (it != by_bucket.end()) ? it->second : 0;
                window_reads += v;
                points.emplace_back(std::move(lbl), v);
            }
        }

        auto w = wire::Writer::for_aeds_frame();
        w.i32(art_id)
         .text(title, 256)
         .i32(window_kind)
         .i64(all_time_reads)
         .i64(window_views)
         .i64(window_reads);
        for (std::int64_t d : dwell) w.i64(d);
        w.i32(static_cast<std::int32_t>(points.size()));
        for (const auto& [lbl, cnt] : points) {
            w.text(lbl, 20).i64(cnt);
        }
        for (std::int64_t hc : hour_of_day) w.i64(hc);
        w.boolean(regions_cfg);
        w.i32(static_cast<std::int32_t>(art_regions.size()));
        for (const auto& [reg, cnt] : art_regions) {
            w.text(reg, 7).i64(cnt);
        }

        auto resp = http::Response::aeds_owned(wire::Aeds::seal_writer(std::move(w), wire::FrameType::AdminSiteTrafficArticleDetail));
        resp.set_no_store();
        resp.set_header(wire::headers::AdminPermissionSession, admin.permission_session);
        return resp;
    });
}

} // namespace fsus::server
