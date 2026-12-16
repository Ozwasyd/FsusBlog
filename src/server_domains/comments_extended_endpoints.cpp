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

[[nodiscard]] std::optional<std::array<std::uint8_t, 48>> digest_tok43(std::string_view tok) {
    if (auto raw = base64url_decode(tok); raw && raw->size() == 32) return crypto::Sha384::hash(*raw);
    return std::nullopt;
}

[[nodiscard]] std::vector<std::uint8_t> encode_json_frame(wire::FrameType ft, const json::Value& v) {
    return wire::Aeds::encode(ft, as_bytes(json::stringify(v)));
}

[[nodiscard]] std::string compute_pow_policy_digest(std::int64_t gen, std::int32_t secs) {
    return to_lower_hex(crypto::Sha384::hash(std::format("root-comment-pow:v1:{}:{}", gen, secs)));
}

} // namespace

void deliver_approved_reply_notice(
    ServerRuntimeContext& runtime,
    pg::PgConnection& db,
    std::int32_t article_id,
    std::int64_t reply_id,
    std::int64_t moderation_version) {
    // Notify parent comment owner if this is a reply to another user's comment
    auto rows = db.query_args("SELECT p_own.user_id, c.display_name, LEFT(c.body, 300), a.title, c_own.user_id "
        "FROM public.comment c "
        "JOIN public.comment_account_owner c_own ON c_own.article_id = c.article_id AND c_own.comment_id = c.id "
        "JOIN public.comment_account_owner p_own ON p_own.article_id = c.article_id AND p_own.comment_id = c.parent_id "
        "JOIN public.article a ON a.id = c.article_id "
        "WHERE c.article_id = $1 AND c.id = $2 AND c.parent_id IS NOT NULL",
        article_id, reply_id);
    if (rows.empty()) return;
    Uuid recipient = rows[0][0].as_uuid();
    Uuid reply_author = rows[0][4].as_uuid();
    if (recipient == reply_author) return;

    std::string subj = std::format("New reply on: {}", rows[0][3].as_str().substr(0, 120));
    std::string body = std::format("{} replied to your comment:\n\n{}", rows[0][1].as_str(), rows[0][2].as_str());
    // Collapse 7 sequential inbox/notice/notify RTTs into 1 pipelined RTT (statement 2 updates last_message_id under a fresh CommandId).
    const std::string rec_str = recipient.to_string();
    const std::array<pg::PgParam, 7> p_ins = {
        pg::PgParam::uuid(recipient),
        pg::PgParam::text_view(subj),
        pg::PgParam::text_view(body),
        pg::PgParam::i32(article_id),
        pg::PgParam::i64(reply_id),
        pg::PgParam::i64(moderation_version),
        pg::PgParam::text_view(rec_str),
    };
    const std::array<pg::PgParam, 2> p_upd = {
        pg::PgParam::i32(article_id),
        pg::PgParam::i64(reply_id),
    };
    const std::array<pg::PgPipelineItem, 2> pipe = {{
        {
            "WITH conv AS ("
            "  INSERT INTO public.inbox_conversation (account_id, subject, status, is_system, last_message_at) "
            "  VALUES ($1, $2, 2, true, pg_catalog.clock_timestamp()) RETURNING id"
            "), msg AS ("
            "  INSERT INTO public.inbox_message (conversation_id, sender, is_internal, body, sent_at) "
            "  SELECT conv.id, 2, false, $3, pg_catalog.clock_timestamp() FROM conv RETURNING conversation_id, id"
            "), notice AS ("
            "  INSERT INTO public.comment_reply_notice "
            "    (article_id, reply_id, recipient_id, conversation_id, message_id, moderation_version, delivered_at) "
            "  SELECT $4, $5, $1, msg.conversation_id, msg.id, $6, pg_catalog.clock_timestamp() FROM msg "
            "  ON CONFLICT DO NOTHING"
            "), deliv AS ("
            "  INSERT INTO public.inbox_delivery (account_id, last_sequence) VALUES ($1, 1) "
            "  ON CONFLICT (account_id) DO UPDATE SET last_sequence = public.inbox_delivery.last_sequence + 1 "
            "  RETURNING last_sequence"
            "), ev AS ("
            "  INSERT INTO public.inbox_event (account_id, sequence, kind, conversation_id, message_id, occurred_at) "
            "  SELECT $1, deliv.last_sequence, 12::smallint, msg.conversation_id, msg.id, pg_catalog.clock_timestamp() "
            "  FROM msg CROSS JOIN deliv"
            ") SELECT pg_catalog.pg_notify('fsus_v2_inbox', $7)",
            p_ins, {}, true,
        },
        {
            "UPDATE public.inbox_conversation c SET last_message_id = n.message_id "
            "FROM public.comment_reply_notice n "
            "WHERE n.article_id = $1 AND n.reply_id = $2 AND c.id = n.conversation_id AND c.last_message_id IS NULL",
            p_upd, {}, true,
        },
    }};
    db.execute_pipeline_discard(pipe);
    runtime.inbox_hub.notify_reader(recipient, wire::Aeds::empty_success_frame_view());
}

struct ApprovedReplyItem {
    std::int32_t article_id = 0;
    std::int64_t reply_id = 0;
    std::int64_t moderation_version = 0;
};

// Batched reply-notice delivery for AdminModerationBatchDecision: 1 query to locate all parent recipients
// across the batch, returns recipient UUIDs to notify over WebSocket AFTER transaction commit!
[[nodiscard]] std::vector<Uuid> deliver_approved_reply_notices_batch(
    pg::PgConnection& db,
    std::span<const ApprovedReplyItem> items) {
    std::vector<Uuid> recipients_to_notify;
    if (items.empty()) return recipients_to_notify;
    std::vector<std::int32_t> aids;
    std::vector<std::int64_t> cids;
    std::vector<std::int64_t> mvers;
    aids.reserve(items.size());
    cids.reserve(items.size());
    mvers.reserve(items.size());
    for (const auto& it : items) {
        aids.push_back(it.article_id);
        cids.push_back(it.reply_id);
        mvers.push_back(it.moderation_version);
    }
    auto rows = db.query_args(
        "SELECT c.article_id, c.id, u.mver, p_own.user_id, c.display_name, LEFT(c.body, 300), a.title "
        "FROM unnest($1::int4[], $2::bigint[], $3::bigint[]) AS u(aid, cid, mver) "
        "JOIN public.comment c ON c.article_id = u.aid AND c.id = u.cid AND c.parent_id IS NOT NULL "
        "JOIN public.comment_account_owner c_own ON c_own.article_id = c.article_id AND c_own.comment_id = c.id "
        "JOIN public.comment_account_owner p_own ON p_own.article_id = c.article_id AND p_own.comment_id = c.parent_id "
        "JOIN public.article a ON a.id = c.article_id "
        "WHERE p_own.user_id <> c_own.user_id",
        aids, cids, mvers);
    if (rows.empty()) return recipients_to_notify;

    recipients_to_notify.reserve(rows.row_count());
    for (const auto& r : rows.rows) {
        const std::int32_t aid = r[0].as_i32();
        const std::int64_t rid = r[1].as_i64();
        const std::int64_t mver = r[2].as_i64();
        const Uuid recipient = r[3].as_uuid();
        std::string subj = std::format("New reply on: {}", r[6].as_str().substr(0, 120));
        std::string body = std::format("{} replied to your comment:\n\n{}", r[4].as_str(), r[5].as_str());

        // Collapse 7 per-reply statements into a single 1-RTT CTE per eligible reply!
        db.execute_args(
            "WITH ins_conv AS ("
            "  INSERT INTO public.inbox_conversation (account_id, subject, status, is_system, last_message_at) "
            "  VALUES ($1, $2, 2, true, pg_catalog.clock_timestamp()) RETURNING id"
            "), ins_msg AS ("
            "  INSERT INTO public.inbox_message (conversation_id, sender, is_internal, body, sent_at) "
            "  SELECT id, 2, false, $3, pg_catalog.clock_timestamp() FROM ins_conv RETURNING conversation_id, id"
            "), upd_conv AS ("
            "  UPDATE public.inbox_conversation c SET last_message_id = m.id FROM ins_msg m WHERE c.id = m.conversation_id"
            "), ins_not AS ("
            "  INSERT INTO public.comment_reply_notice "
            "  (article_id, reply_id, recipient_id, conversation_id, message_id, moderation_version, delivered_at) "
            "  SELECT $4, $5, $1, m.conversation_id, m.id, $6, pg_catalog.clock_timestamp() FROM ins_msg m ON CONFLICT DO NOTHING"
            "), upd_del AS ("
            "  INSERT INTO public.inbox_delivery (account_id, last_sequence) VALUES ($1, 1) "
            "  ON CONFLICT (account_id) DO UPDATE SET last_sequence = public.inbox_delivery.last_sequence + 1 RETURNING last_sequence"
            ") "
            "INSERT INTO public.inbox_event (account_id, sequence, kind, conversation_id, message_id, occurred_at) "
            "SELECT $1, d.last_sequence, 12::smallint, m.conversation_id, m.id, pg_catalog.clock_timestamp() "
            "FROM ins_msg m CROSS JOIN upd_del d",
            recipient, subj, body, aid, rid, mver);
        recipients_to_notify.push_back(recipient);
    }
    // Single coalesced pg_notify per distinct recipient in the batch
    std::vector<std::string> notif_ids;
    notif_ids.reserve(recipients_to_notify.size());
    for (const auto& rec : recipients_to_notify) {
        std::string s = rec.to_string();
        if (std::find(notif_ids.begin(), notif_ids.end(), s) == notif_ids.end()) notif_ids.push_back(std::move(s));
    }
    if (!notif_ids.empty()) {
        db.execute_args("SELECT pg_catalog.pg_notify('fsus_v2_inbox', u) FROM unnest($1::text[]) AS u", notif_ids);
    }
    return recipients_to_notify;
}

// Compile-time static SQL variants for CommentContext sibling window (stable pointer -> L0 prepared-cache hit!).
static constexpr std::string_view kCommentSiblingsSql[2] = {
    // [0] has_parent == false (root comments)
    R"SQL(
        WITH prev_side AS (
            SELECT c.id, c.parent_id, c.root_id, c.reply_to_id, c.depth, c.moderation_status, c.deleted,
                   c.body, c.author_mode, c.display_name, c.display_language, COALESCE(c.scope_label, ''),
                   c.created_at, c.edited_at IS NOT NULL, false,
                   (SELECT COUNT(*)::int FROM public.comment ch
                     WHERE ch.article_id = c.article_id AND ch.parent_id = c.id AND ch.moderation_status = 1 AND NOT ch.deleted),
                   COALESCE(c.author_badge, '')
            FROM public.comment c
            WHERE c.article_id = $1 AND c.parent_id IS NULL AND c.id < $2 AND c.moderation_status = 1 AND NOT c.deleted
              AND NOT EXISTS (SELECT 1 FROM public.comment_blocked_region br
                              WHERE br.article_id = c.article_id AND br.comment_id = c.id)
            ORDER BY c.id DESC LIMIT $3
        ),
             next_side AS (
            SELECT c.id, c.parent_id, c.root_id, c.reply_to_id, c.depth, c.moderation_status, c.deleted,
                   c.body, c.author_mode, c.display_name, c.display_language, COALESCE(c.scope_label, ''),
                   c.created_at, c.edited_at IS NOT NULL, false,
                   (SELECT COUNT(*)::int FROM public.comment ch
                     WHERE ch.article_id = c.article_id AND ch.parent_id = c.id AND ch.moderation_status = 1 AND NOT ch.deleted),
                   COALESCE(c.author_badge, '')
            FROM public.comment c
            WHERE c.article_id = $1 AND c.parent_id IS NULL AND c.id > $2 AND c.moderation_status = 1 AND NOT c.deleted
              AND NOT EXISTS (SELECT 1 FROM public.comment_blocked_region br
                              WHERE br.article_id = c.article_id AND br.comment_id = c.id)
            ORDER BY c.id ASC LIMIT $4
        )
        SELECT * FROM (
            SELECT nodes.*, true AS before_target FROM prev_side nodes
            UNION ALL
            SELECT nodes.*, false AS before_target FROM next_side nodes
        ) siblings
        ORDER BY before_target DESC,
                 CASE WHEN before_target THEN id END DESC,
                 CASE WHEN NOT before_target THEN id END ASC
    )SQL",
    // [1] has_parent == true (reply comments)
    R"SQL(
        WITH prev_side AS (
            SELECT c.id, c.parent_id, c.root_id, c.reply_to_id, c.depth, c.moderation_status, c.deleted,
                   c.body, c.author_mode, c.display_name, c.display_language, COALESCE(c.scope_label, ''),
                   c.created_at, c.edited_at IS NOT NULL, false,
                   (SELECT COUNT(*)::int FROM public.comment ch
                     WHERE ch.article_id = c.article_id AND ch.parent_id = c.id AND ch.moderation_status = 1 AND NOT ch.deleted),
                   COALESCE(c.author_badge, '')
            FROM public.comment c
            WHERE c.article_id = $1 AND c.parent_id = $5 AND c.id < $2 AND c.moderation_status = 1 AND NOT c.deleted
              AND NOT EXISTS (SELECT 1 FROM public.comment_blocked_region br
                              WHERE br.article_id = c.article_id AND br.comment_id = c.id)
            ORDER BY c.id DESC LIMIT $3
        ),
             next_side AS (
            SELECT c.id, c.parent_id, c.root_id, c.reply_to_id, c.depth, c.moderation_status, c.deleted,
                   c.body, c.author_mode, c.display_name, c.display_language, COALESCE(c.scope_label, ''),
                   c.created_at, c.edited_at IS NOT NULL, false,
                   (SELECT COUNT(*)::int FROM public.comment ch
                     WHERE ch.article_id = c.article_id AND ch.parent_id = c.id AND ch.moderation_status = 1 AND NOT ch.deleted),
                   COALESCE(c.author_badge, '')
            FROM public.comment c
            WHERE c.article_id = $1 AND c.parent_id = $5 AND c.id > $2 AND c.moderation_status = 1 AND NOT c.deleted
              AND NOT EXISTS (SELECT 1 FROM public.comment_blocked_region br
                              WHERE br.article_id = c.article_id AND br.comment_id = c.id)
            ORDER BY c.id ASC LIMIT $4
        )
        SELECT * FROM (
            SELECT nodes.*, true AS before_target FROM prev_side nodes
            UNION ALL
            SELECT nodes.*, false AS before_target FROM next_side nodes
        ) siblings
        ORDER BY before_target DESC,
                 CASE WHEN before_target THEN id END DESC,
                 CASE WHEN NOT before_target THEN id END ASC
    )SQL",
};

void map_comments_extended_endpoints(http::Router& router, ServerRuntimeContext& runtime) {
    using http::Method;
    using http::RatePolicy;

    // =========================================================================
    // 1. Public Read Extended: CommentContext, CommentThread, ReportAvailability, Report (4 routes)
    // =========================================================================
    router.add(Method::Get, wire::routes::CommentContext, [&runtime](const http::Request& req) {
        std::int32_t art_id = req.route_i32("articleId").value_or(0);
        auto cid = parse_int<std::int64_t>(req.route_param("commentId").value_or(""));
        if (art_id <= 0 || !cid || *cid <= 0) throw BusinessError(Rejection::NotFound, "Comment not found.");
        std::int32_t window = 6;
        if (auto wq = req.query_bounded("window", 8)) {
            if (auto wv = parse_int<std::int64_t>(*wq); wv && *wv >= 2 && *wv <= 20) window = static_cast<std::int32_t>(*wv);
        }
        auto make_ctx_resp = [&](std::vector<std::uint8_t> frame) {
            auto resp = http::Response::aeds_owned(std::move(frame));
            resp.set_no_store();
            if (runtime.capabilities.public_comment_submissions) {
                resp.set_header(wire::headers::PublicCommentWriteEnabled, "1");
            }
            return resp;
        };
        auto snap = runtime.publications.current();
        if (!snap || !snap->article_index_by_id.contains(art_id)) {
            return make_ctx_resp(contracts::encode_comment_context_frame(std::nullopt, {}, {}, false, false));
        }

        struct ContextRows { pg::PgResult chain, siblings; };
        const std::int32_t half = window / 2;
        auto rows = [&]() -> ContextRows {
            auto conn = runtime.pool.acquire(pg::DbClass::PublicRead);
            std::array<pg::PgParam, 2> p = {pg::PgParam::i32(art_id), pg::PgParam::i64(*cid)};
            auto chain = conn.get().query(
                "WITH RECURSIVE chain AS ("
                "  SELECT c.id, c.parent_id, c.root_id, c.reply_to_id, c.depth, c.moderation_status, c.deleted, "
                "         c.body, c.author_mode, c.display_name, c.display_language, COALESCE(c.scope_label, '') AS scope_label, "
                "         c.created_at, (c.edited_at IS NOT NULL) AS is_edited, "
                "         EXISTS(SELECT 1 FROM public.comment_blocked_region br WHERE br.article_id = c.article_id AND br.comment_id = c.id) AS blocked, "
                "         (SELECT COUNT(*)::int FROM public.comment ch WHERE ch.article_id = c.article_id AND ch.parent_id = c.id AND ch.moderation_status = 1 AND NOT ch.deleted) AS child_count, "
                "         COALESCE(c.author_badge, '') AS author_badge "
                "  FROM public.comment c WHERE c.article_id = $1 AND c.id = $2 "
                "  UNION ALL "
                "  SELECT p.id, p.parent_id, p.root_id, p.reply_to_id, p.depth, p.moderation_status, p.deleted, "
                "         p.body, p.author_mode, p.display_name, p.display_language, COALESCE(p.scope_label, ''), "
                "         p.created_at, (p.edited_at IS NOT NULL), "
                "         EXISTS(SELECT 1 FROM public.comment_blocked_region br WHERE br.article_id = p.article_id AND br.comment_id = p.id), "
                "         (SELECT COUNT(*)::int FROM public.comment ch WHERE ch.article_id = p.article_id AND ch.parent_id = p.id AND ch.moderation_status = 1 AND NOT ch.deleted), "
                "         COALESCE(p.author_badge, '') "
                "  FROM public.comment p JOIN chain ch ON p.article_id = $1 AND p.id = ch.parent_id"
                ") SELECT * FROM chain ORDER BY depth ASC", p);
            if (chain.empty()) return {};
            const auto& target = chain[chain.row_count() - 1];
            if (target[5].as_i16() != 1 || target[6].as_bool() || target[14].as_bool()) return {};

            // Fetch both sides in one static prepared statement (zero std::format + L0 prepared-cache hit!).
            const bool has_parent = !target[1].is_null;
            const std::array sp{
                pg::PgParam::i32(art_id), pg::PgParam::i64(*cid),
                pg::PgParam::i32(half + 1), pg::PgParam::i32(window - half + 1),
                has_parent ? pg::PgParam::i64(target[1].as_i64()) : pg::PgParam::null(pg::oid::Int8),
            };
            auto siblings = conn.get().query(kCommentSiblingsSql[has_parent ? 1u : 0u], std::span(sp).first(has_parent ? 5 : 4));
            return {std::move(chain), std::move(siblings)};
        }(); // Both results own their bytes; return the lease before decoding or encoding.
        if (rows.chain.empty()) {
            return make_ctx_resp(contracts::encode_comment_context_frame(std::nullopt, {}, {}, false, false));
        }

        auto make_node = [](const pg::PgRow& r) {
            contracts::CommentNodeWireView n;
            n.id = r[0].as_i64();
            if (!r[1].is_null) n.parent_id = r[1].as_i64();
            n.root_id = r[2].as_i64();
            if (!r[3].is_null) n.reply_to_id = r[3].as_i64();
            n.depth = r[4].as_i32();
            n.child_count = r[15].as_i32();
            n.has_more_children = n.child_count > 0;
            bool hidden = r[6].as_bool() || r[5].as_i16() != 1 || r[14].as_bool();
            n.is_deleted = hidden;
            n.content = hidden ? "" : r[7].as_str();
            std::uint8_t raw_mode = static_cast<std::uint8_t>(r[8].as_i16());
            n.author.mode = hidden ? 3 : raw_mode;
            n.author.display_name = hidden ? "已删除评论" : (r[9].as_str().empty() ? "Reader" : r[9].as_str());
            std::string lang = r[10].as_str();
            n.author.display_language = (lang == "en" || lang == "zh-CN") ? lang : "zh-CN";
            n.author.scope_label = (hidden || n.author.mode == 3) ? "" : r[11].as_str();
            n.author.author_badge = hidden ? "" : r[16].as_str();
            n.created_at_ms = r[12].as_unix_ms();
            n.is_edited = !hidden && r[13].as_bool();
            return n;
        };

        std::vector<contracts::CommentNodeWireView> ancestors;
        for (std::size_t i = 0; i + 1 < rows.chain.row_count(); ++i) ancestors.push_back(make_node(rows.chain[i]));
        auto target_node = make_node(rows.chain[rows.chain.row_count() - 1]);

        auto next = std::ranges::find_if(rows.siblings.rows, [](const auto& row) { return !row[17].as_bool(); });
        const auto prev_count = static_cast<std::size_t>(next - rows.siblings.rows.begin());
        const auto next_count = rows.siblings.row_count() - prev_count;
        const auto before_limit = static_cast<std::size_t>(half);
        const auto after_limit = static_cast<std::size_t>(window - half);
        const bool has_previous = prev_count > before_limit;
        const bool has_next = next_count > after_limit;
        std::vector<contracts::CommentNodeWireView> siblings;
        for (auto i = std::min(before_limit, prev_count); i > 0; --i) siblings.push_back(make_node(rows.siblings[i - 1]));
        for (std::size_t i = 0; i < std::min(after_limit, next_count); ++i) siblings.push_back(make_node(next[i]));

        return make_ctx_resp(contracts::encode_comment_context_frame(target_node, ancestors, siblings, has_previous, has_next));
    }, {RatePolicy::Query});

    router.add(Method::Get, wire::routes::CommentThread, [&runtime](const http::Request& req) {
        std::int32_t art_id = req.route_i32("articleId").value_or(0);
        auto root_id = parse_int<std::int64_t>(req.route_param("rootId").value_or(""));
        if (art_id <= 0 || !root_id || *root_id <= 0) throw BusinessError(Rejection::NotFound, "Comment thread not found.");
        auto snap = runtime.publications.current();
        if (!snap || !snap->article_index_by_id.contains(art_id)) throw BusinessError(Rejection::NotFound, "Article not found.");
        std::int64_t after_id = parse_int<std::int64_t>(req.query_bounded("cursor", 19).value_or("")).value_or(0);

        auto rows = [&] {
            auto conn = runtime.pool.acquire(pg::DbClass::PublicRead);
            return conn.get().query_args(
                "SELECT c.id, c.parent_id, c.reply_to_id, c.depth, c.deleted, c.body, c.author_mode, "
                "       c.display_name, c.display_language, COALESCE(c.scope_label, ''), c.created_at, (c.edited_at IS NOT NULL), "
                "       COALESCE(c.author_badge, '') "
                "FROM public.comment c "
                "WHERE c.article_id = $1 AND c.root_id = $2 AND c.id <> $2 AND c.moderation_status = 1 AND c.id > $3 "
                "  AND NOT EXISTS(SELECT 1 FROM public.comment_blocked_region br WHERE br.article_id = c.article_id AND br.comment_id = c.id) "
                "ORDER BY c.id ASC LIMIT 51",
                art_id, *root_id, after_id);
        }();
        bool has_more = rows.row_count() > 50;
        std::size_t cnt = std::min<std::size_t>(50, rows.row_count());
        std::vector<contracts::CommentNodeWireView> nodes;
        std::optional<std::int64_t> next_cur;
        for (std::size_t i = 0; i < cnt; ++i) {
            const auto& r = rows[i];
            contracts::CommentNodeWireView n;
            n.id = r[0].as_i64();
            if (!r[1].is_null) n.parent_id = r[1].as_i64();
            n.root_id = *root_id;
            if (!r[2].is_null) n.reply_to_id = r[2].as_i64();
            n.depth = r[3].as_i32();
            n.is_deleted = r[4].as_bool();
            n.content = n.is_deleted ? "" : r[5].as_str();
            n.author.mode = static_cast<std::uint8_t>(r[6].as_i16());
            n.author.display_name = r[7].as_str();
            n.author.display_language = r[8].as_str();
            n.author.scope_label = r[9].as_str();
            n.created_at_ms = r[10].as_unix_ms();
            n.is_edited = r[11].as_bool();
            if (!n.is_deleted) n.author.author_badge = r[12].as_str();
            if (has_more && i + 1 == cnt) next_cur = n.id;
            nodes.push_back(std::move(n));
        }
        auto resp = http::Response::aeds_owned(contracts::encode_comment_thread_frame(*root_id, nodes, next_cur));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Query});

    router.add(Method::Get, wire::routes::CommentReportAvailability, [](const http::Request&) {
        return aeds_empty_no_store();
    }, {RatePolicy::Query});

    router.add(Method::Post, wire::routes::CommentReport, [&runtime](const http::Request& req) {
        std::int32_t art_id = req.route_i32("articleId").value_or(0);
        auto cid = parse_int<std::int64_t>(req.route_param("id").value_or(""));
        if (art_id <= 0 || !cid || *cid <= 0) throw BusinessError(Rejection::NotFound, "Comment not found.");
        auto pay = wire::Aeds::decode(req.require_aeds_body(wire::limits::CommentReportFrameBytes), wire::FrameType::CommentReportRequest);
        auto doc = json::parse(pay);
        if (!doc || !doc->is_object()) throw BusinessError(Rejection::Invalid, "Invalid comment report payload.");
        std::string reason = doc->find("reasonCode") ? std::string(doc->find("reasonCode")->as_str()) : "";
        std::string detail = doc->find("detail") ? std::string(doc->find("detail")->as_str()) : "";
        static constexpr std::array<std::string_view, 7> kReasons = {
            "spam", "harassment", "hate", "privacy", "illegal", "misinformation", "other"
        };
        if (std::find(kReasons.begin(), kReasons.end(), reason) == kReasons.end() || detail.size() > 3000) {
            throw BusinessError(Rejection::Invalid, "Invalid comment report reason or detail.");
        }

        auto snap = runtime.publications.current();
        if (!snap || !snap->article_index_by_id.contains(art_id)) throw BusinessError(Rejection::NotFound, "Article not found.");
        std::int64_t pub_id = snap->articles[snap->article_index_by_id.at(art_id)].published_generation;

        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto actor = runtime.require_reader(conn.get(), req);
        std::int64_t rep_id = 0;
        bool dup = false;

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            auto ex = db.scalar_args("SELECT id FROM public.comment_report WHERE article_id = $1 AND comment_id = $2 AND reporter_id = $3",
                art_id, *cid, actor.uuid);
            if (ex) {
                rep_id = ex->as_i64();
                dup = true;
                return;
            }
            if (!db.scalar_args("SELECT 1 FROM public.comment WHERE article_id = $1 AND id = $2 AND moderation_status = 1 AND NOT deleted",
                art_id, *cid)) {
                throw BusinessError(Rejection::NotFound, "Comment not found.");
            }
            std::array<std::uint8_t, 8> rnd{};
            crypto::fill_random(rnd);
            rep_id = unix_ms_now() * 1000LL + static_cast<std::int64_t>(read_u64_le(rnd.data()) % 1000ULL);
            db.execute_args("INSERT INTO public.comment_report (id, article_id, comment_id, reporter_id, publication_id, reason_code, detail, created_at) "
                "VALUES ($1, $2, $3, $4, $5, $6, $7, pg_catalog.clock_timestamp())",
                rep_id,
                art_id,
                *cid,
                actor.uuid,
                pub_id,
                reason,
                detail.empty() ? pg::PgParam::null(pg::oid::Text) : pg::PgParam::text(detail));
        });

        json::Object out;
        out.emplace_back("success", true);
        out.emplace_back("code", dup ? "comment_report_duplicate" : "ok");
        out.emplace_back("reportId", rep_id);
        out.emplace_back("duplicate", dup);
        auto resp = http::Response::aeds_owned(encode_json_frame(wire::FrameType::CommentReportResult, json::Value(std::move(out))));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Command});

    // =========================================================================
    // 2. Author Comment Self-Management (7 routes)
    // =========================================================================
    router.add(Method::Post, wire::routes::CommentAuthorEligibility, [&runtime](const http::Request& req) {
        std::int32_t art_id = req.route_i32("articleId").value_or(0);
        if (art_id <= 0) throw BusinessError(Rejection::NotFound, "Article not found.");
        wire::Reader r(wire::Aeds::decode(req.require_aeds_body(1024), wire::FrameType::CommentAuthorEligibilityRequest));
        std::int32_t cnt = r.i32();
        if (cnt < 1 || cnt > static_cast<std::int32_t>(wire::limits::CommentAuthorBatchSize)) {
            throw ProtocolError("Invalid comment author eligibility batch size.");
        }
        std::vector<std::int64_t> ids;
        ids.reserve(static_cast<std::size_t>(cnt));
        std::unordered_set<std::int64_t> seen;
        for (std::int32_t i = 0; i < cnt; ++i) {
            std::int64_t v = r.i64();
            if (v <= 0 || !seen.insert(v).second) throw ProtocolError("Invalid or duplicate comment eligibility ID.");
            ids.push_back(v);
        }
        r.finish();

        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto actor = runtime.require_reader(conn.get(), req);
        auto w = wire::Writer::for_aeds_frame();
        auto rows = conn.get().query_args("SELECT c.id "
            "FROM public.comment c "
            "JOIN public.comment_account_owner o ON o.article_id = c.article_id AND o.comment_id = c.id "
            "WHERE c.article_id = $1 AND o.user_id = $2 AND NOT c.deleted AND c.id = ANY($3::bigint[])",
            art_id, actor.uuid, ids);
        w.i32(static_cast<std::int32_t>(rows.row_count()));
        for (const auto& row : rows.rows) {
            w.i64(row[0].as_i64());
        }
        auto resp = http::Response::aeds_owned(wire::Aeds::seal_writer(std::move(w), wire::FrameType::CommentAuthorEligibility));
        resp.set_no_store();
        resp.set_header(wire::headers::CommentAuthorEditEnabled, "1");
        return resp;
    }, {RatePolicy::Query});

    router.add(Method::Post, wire::routes::CommentAuthorChallenge, [&runtime](const http::Request& req) {
        auto cid = parse_int<std::int64_t>(req.route_param("id").value_or(""));
        if (!cid || *cid <= 0) throw BusinessError(Rejection::NotFound, "Comment not found.");
        auto pay = wire::Aeds::decode(req.require_aeds_body(wire::limits::CommentAuthorProofFrameBytes), wire::FrameType::CommentManagementChallengeRequest);
        auto doc = json::parse(pay);
        std::string purpose = (doc && doc->find("purpose")) ? std::string(doc->find("purpose")->as_str()) : "delete";

        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto actor = runtime.require_reader(conn.get(), req);
        auto [tok, dig] = crypto::generate_token_43_sha384();
        const std::int64_t exp_ms = unix_ms_now() + 5 * 60 * 1000LL;
        std::int64_t cur_ver = 1;

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            auto rows = db.query_args("SELECT c.article_id, c.moderation_version, c.moderation_status, c.deleted, "
                "       COALESCE(ap.publication_id, 1) "
                "FROM public.comment c "
                "JOIN public.comment_account_owner o ON o.article_id = c.article_id AND o.comment_id = c.id "
                "LEFT JOIN public.article_publication ap ON ap.article_id = c.article_id "
                "WHERE c.id = $1 AND o.user_id = $2",
                *cid, actor.uuid);
            if (rows.empty() || rows[0][3].as_bool()) throw BusinessError(Rejection::NotFound, "Owned comment not found.");
            std::int32_t art_id = rows[0][0].as_i32();
            cur_ver = rows[0][1].as_i64();
            std::int64_t pub_id = rows[0][4].as_i64();

            if (purpose == "edit") {
                db.execute_args("INSERT INTO public.comment_author_edit_challenge "
                    "(digest, article_id, comment_id, user_id, session_digest, generation, comment_version, publication_id, expires_at) "
                    "VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9) "
                    "ON CONFLICT (article_id, comment_id, session_digest) DO UPDATE SET "
                    "digest = EXCLUDED.digest, generation = EXCLUDED.generation, comment_version = EXCLUDED.comment_version, expires_at = EXCLUDED.expires_at",
                    dig, art_id, *cid, actor.uuid, actor.token_digest, actor.generation, cur_ver, pub_id, pg::PgTimestamptz{exp_ms});
            } else if (purpose == "appeal") {
                auto adv = db.scalar_args("SELECT id FROM public.admin_comment_moderation WHERE article_id = $1 AND comment_id = $2 AND next_status = 2 ORDER BY id DESC LIMIT 1",
                    art_id, *cid);
                if (!adv) throw BusinessError(Rejection::Conflict, "No adverse moderation record eligible for appeal.");
                db.execute_args("INSERT INTO public.comment_appeal_challenge "
                    "(digest, article_id, comment_id, user_id, session_digest, generation, adverse_id, comment_version, expires_at) "
                    "VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9) "
                    "ON CONFLICT (article_id, comment_id, session_digest) DO UPDATE SET "
                    "digest = EXCLUDED.digest, adverse_id = EXCLUDED.adverse_id, comment_version = EXCLUDED.comment_version, expires_at = EXCLUDED.expires_at",
                    dig,
                    art_id,
                    *cid,
                    actor.uuid,
                    actor.token_digest,
                    actor.generation,
                    adv->as_i64(),
                    cur_ver,
                    pg::PgTimestamptz{exp_ms});
            } else {
                db.execute_args("INSERT INTO public.comment_author_delete_challenge "
                    "(digest, article_id, comment_id, user_id, session_digest, generation, comment_version, expires_at) "
                    "VALUES ($1, $2, $3, $4, $5, $6, $7, $8) "
                    "ON CONFLICT (article_id, comment_id, session_digest) DO UPDATE SET "
                    "digest = EXCLUDED.digest, generation = EXCLUDED.generation, comment_version = EXCLUDED.comment_version, expires_at = EXCLUDED.expires_at",
                    dig, art_id, *cid, actor.uuid, actor.token_digest, actor.generation, cur_ver, pg::PgTimestamptz{exp_ms});
            }
        });

        json::Object out;
        out.emplace_back("issued", true);
        out.emplace_back("failureCode", json::Value(nullptr));
        out.emplace_back("challenge", tok);
        out.emplace_back("expiresAtUtc", format_iso8601_utc(exp_ms));
        out.emplace_back("currentVersion", cur_ver);
        auto resp = http::Response::aeds_owned(encode_json_frame(wire::FrameType::CommentManagementChallengeResponse, json::Value(std::move(out))));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Command});

    router.add(Method::Get, wire::routes::CommentAuthorEditDetail, [&runtime](const http::Request& req) {
        auto cid = parse_int<std::int64_t>(req.route_param("id").value_or(""));
        if (!cid || *cid <= 0) throw BusinessError(Rejection::NotFound, "Comment not found.");
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto actor = runtime.require_reader(conn.get(), req);
        auto rows = conn.get().query_args("SELECT c.article_id, COALESCE(ap.publication_id, 1), c.moderation_version, c.body "
            "FROM public.comment c "
            "JOIN public.comment_account_owner o ON o.article_id = c.article_id AND o.comment_id = c.id "
            "LEFT JOIN public.article_publication ap ON ap.article_id = c.article_id "
            "WHERE c.id = $1 AND o.user_id = $2 AND NOT c.deleted",
            *cid, actor.uuid);
        if (rows.empty()) throw BusinessError(Rejection::NotFound, "Comment not found.");
        wire::CommentAuthorEditDetail det{rows[0][0].as_i32(), rows[0][1].as_i64(), rows[0][2].as_i64(), rows[0][3].as_str()};
        return aeds_no_store(det);
    }, {RatePolicy::Query});

    router.add(Method::Post, wire::routes::CommentAuthorEdit, [&runtime](const http::Request& req) {
        auto cid = parse_int<std::int64_t>(req.route_param("id").value_or(""));
        if (!cid || *cid <= 0) throw BusinessError(Rejection::NotFound, "Comment not found.");
        auto pay = wire::Aeds::decode(req.require_aeds_body(wire::limits::CommentAuthorEditFrameBytes), wire::FrameType::CommentAuthorEditRequest);
        auto doc = json::parse(pay);
        if (!doc || !doc->find("content") || !doc->find("challenge")) throw BusinessError(Rejection::Invalid, "Invalid comment edit request.");
        std::int64_t expected_ver = doc->find("expectedVersion") ? doc->find("expectedVersion")->as_i64(0) : 0;
        std::string new_body = std::string(doc->find("content")->as_str());
        auto cdig = digest_tok43(doc->find("challenge")->as_str());
        if (!cdig || new_body.empty() || new_body.size() > wire::limits::PublicCommentBodyBytes) {
            throw BusinessError(Rejection::Invalid, "Invalid comment edit content or challenge.");
        }

        const auto next_d = crypto::Sha384::hash(new_body);
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto actor = runtime.require_reader(conn.get(), req);
        std::int64_t next_ver = 0;
        std::int16_t next_status = 0;
        std::int64_t edited_ms = unix_ms_now();

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            auto ch = db.query_args("DELETE FROM public.comment_author_edit_challenge "
                "WHERE digest = $1 AND comment_id = $2 AND user_id = $3 AND session_digest = $4 AND generation = $5 "
                "  AND expires_at > pg_catalog.clock_timestamp() RETURNING article_id, comment_version",
                *cdig, *cid, actor.uuid, actor.token_digest, actor.generation);
            if (ch.empty()) throw BusinessError(Rejection::Unauthorized, "Comment edit challenge expired or invalid.");
            std::int32_t art_id = ch[0][0].as_i32();

            auto cur = db.query_args("SELECT moderation_version, moderation_status, body, deleted, "
                "       (created_at >= pg_catalog.clock_timestamp() - interval '30 minutes') "
                "FROM public.comment WHERE article_id = $1 AND id = $2 FOR UPDATE",
                art_id, *cid);
            if (cur.empty() || cur[0][3].as_bool() || !cur[0][4].as_bool()) {
                throw BusinessError(Rejection::Conflict, "Comment edit window closed or comment unavailable.");
            }
            std::int64_t prev_ver = cur[0][0].as_i64();
            std::int16_t prev_st = cur[0][1].as_i16();
            if ((expected_ver > 0 && prev_ver != expected_ver) || (prev_st != 0 && prev_st != 1)) {
                throw BusinessError(Rejection::Conflict, "Comment version or status changed.");
            }
            std::string prev_body = cur[0][2].as_str();
            next_ver = prev_ver + 1;
            next_status = (actor.is_admin && runtime.capabilities.admin_enabled && prev_st == 1) ? 1 : 0;

            auto ts = db.scalar_args("UPDATE public.comment SET body = $3, moderation_status = $4, moderation_version = $5, edited_at = pg_catalog.clock_timestamp() "
                "WHERE article_id = $1 AND id = $2 RETURNING edited_at",
                art_id, *cid, new_body, next_status, next_ver);
            if (ts) edited_ms = ts->as_unix_ms();

            const auto prev_d = crypto::Sha384::hash(prev_body);
            using P = pg::PgParam;
            const std::array<P, 12> ed_p = {
                P::i32(art_id), P::i64(*cid), P::uuid(actor.uuid), P::i64(next_ver), P::i64(prev_ver),
                P::i16(static_cast<std::int16_t>(prev_st)), P::i16(next_status), P::text(prev_body), P::text(new_body),
                P::bytea(prev_d), P::bytea(next_d), P::timestamptz_ms(edited_ms),
            };
            const std::array<P, 3> ob_p = {P::i32(art_id), P::i64(*cid), P::i64(next_ver)};
            const std::array<pg::PgPipelineItem, 2> pipe = {{
                {"INSERT INTO public.comment_author_edited "
                 "(article_id, comment_id, user_id, comment_version, previous_version, previous_status, moderation_status, "
                 " previous_body, body, previous_body_digest, body_digest, happened_at) "
                 "VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10, $11, $12)", ed_p, {}, true},
                {"INSERT INTO public.comment_author_edit_outbox (article_id, comment_id, comment_version, event_type) VALUES ($1, $2, $3, 'CommentEdited')", ob_p, {}, true},
            }};
            (void)db.execute_pipeline(pipe);
        });

        json::Object out;
        out.emplace_back("success", true);
        out.emplace_back("code", "ok");
        out.emplace_back("currentVersion", next_ver);
        out.emplace_back("moderationStatus", static_cast<std::int64_t>(next_status));
        out.emplace_back("editedAtUtc", format_iso8601_utc(edited_ms));
        auto resp = http::Response::aeds_owned(encode_json_frame(wire::FrameType::CommentAuthorMutationResult, json::Value(std::move(out))));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Command});

    router.add(Method::Post, wire::routes::CommentAuthorDelete, [&runtime](const http::Request& req) {
        auto cid = parse_int<std::int64_t>(req.route_param("id").value_or(""));
        if (!cid || *cid <= 0) throw BusinessError(Rejection::NotFound, "Comment not found.");
        auto pay = wire::Aeds::decode(req.require_aeds_body(wire::limits::CommentAuthorProofFrameBytes), wire::FrameType::CommentAuthorStatusRequest);
        auto doc = json::parse(pay);
        auto cdig = (doc && doc->find("challenge")) ? digest_tok43(doc->find("challenge")->as_str()) : std::nullopt;
        if (!cdig) throw BusinessError(Rejection::Invalid, "Comment delete challenge is required.");

        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto actor = runtime.require_reader(conn.get(), req);
        std::int64_t next_ver = 0;

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            auto ch = db.query_args("DELETE FROM public.comment_author_delete_challenge "
                "WHERE digest = $1 AND comment_id = $2 AND user_id = $3 AND session_digest = $4 AND generation = $5 "
                "  AND expires_at > pg_catalog.clock_timestamp() RETURNING article_id",
                *cdig, *cid, actor.uuid, actor.token_digest, actor.generation);
            if (ch.empty()) throw BusinessError(Rejection::Unauthorized, "Comment delete challenge expired or invalid.");
            std::int32_t art_id = ch[0][0].as_i32();

            std::array<pg::PgParam, 2> qp = {pg::PgParam::i32(art_id), pg::PgParam::i64(*cid)};
            auto cur = db.query("SELECT moderation_version, moderation_status, body, deleted FROM public.comment WHERE article_id = $1 AND id = $2 FOR UPDATE", qp);
            if (cur.empty() || cur[0][3].as_bool()) throw BusinessError(Rejection::NotFound, "Comment not found.");
            next_ver = cur[0][0].as_i64() + 1;
            std::int16_t st = cur[0][1].as_i16();
            const auto bdig = crypto::Sha384::hash(cur[0][2].as_str());

            using P = pg::PgParam;
            const std::array<P, 3> upd_p = {P::i32(art_id), P::i64(*cid), P::i64(next_ver)};
            const std::array<P, 6> del_p = {
                P::i32(art_id), P::i64(*cid), P::uuid(actor.uuid), P::i64(next_ver),
                P::i16(static_cast<std::int16_t>(st)), P::bytea(bdig),
            };
            const std::array<pg::PgPipelineItem, 3> pipe = {{
                {"UPDATE public.comment SET deleted = true, body = '', moderation_version = $3 WHERE article_id = $1 AND id = $2", upd_p, {}, true},
                {"INSERT INTO public.comment_author_deleted (article_id, comment_id, user_id, comment_version, moderation_status, body_digest, happened_at) "
                 "VALUES ($1, $2, $3, $4, $5, $6, pg_catalog.clock_timestamp())", del_p, {}, true},
                {"INSERT INTO public.comment_author_delete_outbox (article_id, comment_id, event_type) VALUES ($1, $2, 'CommentDeleted')", qp, {}, true},
            }};
            (void)db.execute_pipeline(pipe);
        });

        json::Object out;
        out.emplace_back("success", true);
        out.emplace_back("code", "ok");
        out.emplace_back("currentVersion", next_ver);
        out.emplace_back("moderationStatus", std::int64_t{3});
        out.emplace_back("editedAtUtc", json::Value(nullptr));
        auto resp = http::Response::aeds_owned(encode_json_frame(wire::FrameType::CommentAuthorMutationResult, json::Value(std::move(out))));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Command});

    router.add(Method::Post, wire::routes::CommentAuthorAppeal, [&runtime](const http::Request& req) {
        auto cid = parse_int<std::int64_t>(req.route_param("id").value_or(""));
        if (!cid || *cid <= 0) throw BusinessError(Rejection::NotFound, "Comment not found.");
        auto pay = wire::Aeds::decode(req.require_aeds_body(8192), wire::FrameType::CommentAuthorAppealRequest);
        auto doc = json::parse(pay);
        if (!doc || !doc->find("reason") || !doc->find("challenge")) throw BusinessError(Rejection::Invalid, "Invalid appeal request.");
        std::string reason = std::string(doc->find("reason")->as_str());
        auto cdig = digest_tok43(doc->find("challenge")->as_str());
        if (!cdig || reason.size() < 10 || reason.size() > 4000) throw BusinessError(Rejection::Invalid, "Appeal reason must be 10..4000 bytes.");

        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto actor = runtime.require_reader(conn.get(), req);
        std::int64_t next_ver = 0;

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            auto ch = db.query_args("DELETE FROM public.comment_appeal_challenge "
                "WHERE digest = $1 AND comment_id = $2 AND user_id = $3 AND session_digest = $4 AND generation = $5 "
                "  AND expires_at > pg_catalog.clock_timestamp() RETURNING article_id, adverse_id, comment_version",
                *cdig, *cid, actor.uuid, actor.token_digest, actor.generation);
            if (ch.empty()) throw BusinessError(Rejection::Unauthorized, "Appeal challenge expired or invalid.");
            std::int32_t art_id = ch[0][0].as_i32();
            std::int64_t adv_id = ch[0][1].as_i64();
            next_ver = ch[0][2].as_i64() + 1;

            auto aid = db.scalar_args("INSERT INTO public.comment_appeal (article_id, comment_id, user_id, adverse_id, comment_version, reason, submitted_at) "
                "VALUES ($1, $2, $3, $4, $5, $6, pg_catalog.clock_timestamp()) RETURNING id",
                art_id, *cid, actor.uuid, adv_id, next_ver, reason)->as_i64();
            db.execute_args("INSERT INTO public.comment_appeal_event (appeal_id, kind, previous_status, next_status, occurred_at) VALUES ($1, 1, 2, 2, pg_catalog.clock_timestamp())",
                aid);
        });

        json::Object out;
        out.emplace_back("success", true);
        out.emplace_back("code", "ok");
        out.emplace_back("currentVersion", std::int64_t{0});
        out.emplace_back("moderationStatus", std::int64_t{0});
        out.emplace_back("editedAtUtc", json::Value(nullptr));
        auto resp = http::Response::aeds_owned(encode_json_frame(wire::FrameType::CommentAuthorMutationResult, json::Value(std::move(out))));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Command});

    add_reader_route(router, runtime, Method::Get, wire::routes::CommentAuthorAppeals, [](pg::PgConnection& db, const AuthenticatedActor& actor, const http::Request& req) {
        auto before_q = req.query_bounded("before", 19);
        std::optional<std::int64_t> before_id;
        if (before_q && !before_q->empty()) {
            before_id = parse_int<std::int64_t>(*before_q);
            if (!before_id || *before_id <= 0) throw BusinessError(Rejection::Invalid, "Invalid before cursor.");
        }
        auto q_str = req.query_bounded("q", 400).value_or("");
        auto status_q = req.query_bounded("status", 16).value_or("");
        std::optional<std::int16_t> status_filter;
        if (status_q == "pending") status_filter = 0;
        else if (status_q == "approved") status_filter = 1;
        else if (status_q == "rejected") status_filter = 2;
        else if (status_q == "hidden") status_filter = 3;
        else if (!status_q.empty() && status_q != "all") throw BusinessError(Rejection::Invalid, "Invalid status filter.");

        std::string sql =
            "SELECT c.article_id, c.id, c.body, c.moderation_status, c.deleted, "
            "       (a.id IS NOT NULL) AS has_appeal, "
            "       (d.appeal_id IS NOT NULL) AS has_decision, "
            "       COALESCE(d.granted, false) AS granted, "
            "       COALESCE(d.reason, '') AS decision_reason, "
            "       EXISTS(SELECT 1 FROM public.admin_comment_moderation m WHERE m.article_id = c.article_id AND m.comment_id = c.id AND m.next_status = 2) AS has_adverse, "
            "       (c.created_at >= pg_catalog.clock_timestamp() - interval '30 minutes') AS in_window "
            "FROM public.comment c "
            "JOIN public.comment_account_owner o ON o.article_id = c.article_id AND o.comment_id = c.id "
            "LEFT JOIN LATERAL (SELECT * FROM public.comment_appeal a0 WHERE a0.article_id = c.article_id AND a0.comment_id = c.id ORDER BY a0.id DESC LIMIT 1) a ON true "
            "LEFT JOIN public.comment_appeal_decision d ON d.appeal_id = a.id "
            "WHERE o.user_id = $1";
        std::vector<pg::PgParam> params;
        params.push_back(pg::PgParam::uuid(actor.uuid));
        if (before_id) {
            params.push_back(pg::PgParam::i64(*before_id));
            sql += std::format(" AND c.id < ${}", params.size());
        }
        if (status_filter) {
            params.push_back(pg::PgParam::i16(*status_filter));
            sql += std::format(" AND c.moderation_status = ${}", params.size());
        }
        if (!q_str.empty()) {
            params.push_back(pg::PgParam::text(std::format("%{}%", q_str)));
            sql += std::format(" AND c.body ILIKE ${}", params.size());
        }
        sql += " ORDER BY c.id DESC LIMIT 25";
        auto rows = db.query(sql, params);
        const bool more = rows.row_count() > 24;
        const std::size_t cnt = std::min<std::size_t>(24, rows.row_count());
        auto w = wire::Writer::for_aeds_frame();
        w.boolean(more).i32(static_cast<std::int32_t>(cnt));
        for (std::size_t i = 0; i < cnt; ++i) {
            const auto& r = rows[i];
            std::int32_t art = r[0].as_i32();
            std::int64_t cid = r[1].as_i64();
            std::string body = r[2].as_str();
            std::int32_t st = r[3].as_i16();
            bool del = r[4].as_bool();
            bool has_appeal = r[5].as_bool();
            bool has_dec = r[6].as_bool();
            bool granted = r[7].as_bool();
            std::string dec_reason = r[8].as_str();
            bool has_adverse = r[9].as_bool();
            bool in_window = r[10].as_bool();

            std::int32_t appeal_code = 0;
            if (has_appeal) {
                if (!has_dec) appeal_code = 2; // pending
                else appeal_code = granted ? 3 : 4; // granted : denied
            } else if (!del && st == 2 && has_adverse) {
                appeal_code = 1; // can_appeal
            }
            if (appeal_code == 3 || appeal_code == 4) {
                if (dec_reason.empty()) dec_reason = granted ? "Appeal granted." : "Appeal denied.";
            } else {
                dec_reason.clear();
            }
            bool editable = !del && !body.empty() && st == 0 && appeal_code == 0 && in_window;
            w.i32(art).i64(cid).text(body, 4096)
             .i32(st).i32(appeal_code).text(dec_reason, 4000).boolean(editable);
        }
        auto resp = http::Response::aeds_owned(wire::Aeds::seal_writer(std::move(w), wire::FrameType::CommentAuthorAppeals));
        resp.set_no_store();
        resp.set_header(wire::headers::CommentAuthorEditEnabled, "1");
        return resp;
    });

    // =========================================================================
    // 3. Admin Moderation Claim Renew/Release/StepUp & Batch Moderation (7 routes)
    // =========================================================================
    router.add(Method::Post, wire::routes::AdminModerationRenew, [&runtime](const http::Request& req) {
        auto claim = wire::Aeds::decode_record<wire::AdminModerationClaim>(
            req.require_aeds_body(wire::limits::AdminModerationClaimFrameBytes),
            wire::limits::AdminModerationClaimFrameBytes);
        auto cdig = digest_tok43(claim.claim_token);
        if (!cdig) throw BusinessError(Rejection::Invalid, "Invalid moderation claim token.");
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, false);
        const std::int64_t next_exp = unix_ms_now() + 2 * 60 * 1000LL;
        wire::AdminModerationClaim out = claim;

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            auto nv = db.scalar_args("UPDATE public.admin_comment_claim SET expires_at = $7, claim_version = claim_version + 1 "
                "WHERE article_id = $1 AND comment_id = $2 AND principal_id = $3 AND claim_digest = $4 "
                "  AND claim_generation = $5 AND claim_version = $6 AND expires_at > pg_catalog.clock_timestamp() "
                "RETURNING claim_version",
                claim.article_id,
                claim.comment_id,
                admin.uuid,
                *cdig,
                claim.claim_generation,
                claim.claim_version,
                pg::PgTimestamptz{next_exp});
            if (!nv) throw BusinessError(Rejection::Conflict, "Moderation claim expired or superseded.");
            out.claim_version = nv->as_i64();
            out.expires_at = next_exp;
        });
        return aeds_no_store(out);
    }, {RatePolicy::Command, true});

    router.add(Method::Post, wire::routes::AdminModerationRelease, [&runtime](const http::Request& req) {
        auto claim = wire::Aeds::decode_record<wire::AdminModerationClaim>(
            req.require_aeds_body(wire::limits::AdminModerationClaimFrameBytes),
            wire::limits::AdminModerationClaimFrameBytes);
        auto cdig = digest_tok43(claim.claim_token);
        if (!cdig) throw BusinessError(Rejection::Invalid, "Invalid moderation claim token.");
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, false);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            db.execute_args("DELETE FROM public.admin_comment_claim WHERE article_id = $1 AND comment_id = $2 AND principal_id = $3 AND claim_digest = $4",
                claim.article_id, claim.comment_id, admin.uuid, *cdig);
        });
        return aeds_empty_no_store();
    }, {RatePolicy::Command, true});

    router.add(Method::Post, wire::routes::AdminModerationStepUpBegin, [&runtime](const http::Request& req) {
        auto raw = req.require_aeds_body(std::max(wire::limits::AdminModerationFrameBytes, wire::limits::AdminModerationDecisionFrameBytes));
        wire::FrameType ft{};
        (void)wire::Aeds::decode_any(raw, ft);
        wire::AdminModerationIntent intent{};
        if (ft == wire::FrameType::AdminModerationDecision) {
            auto dec = wire::Aeds::decode_record<wire::AdminModerationDecision>(raw, wire::limits::AdminModerationDecisionFrameBytes);
            intent = wire::AdminModerationIntent{dec.article_id, dec.comment_id, dec.expected_status, dec.decision, dec.reason};
        } else {
            intent = wire::Aeds::decode_record<wire::AdminModerationIntent>(raw, wire::limits::AdminModerationFrameBytes);
        }
        auto fp = crypto::Sha384::hash(wire::Aeds::encode_record(intent));
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        std::vector<std::uint8_t> frame;
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            frame = runtime.begin_admin_step_up(db, admin, AdminStepUpAction::ModerateComment, fp);
        });
        return aeds_no_store(std::move(frame));
    }, {RatePolicy::Command, true});

    router.add(Method::Post, wire::routes::AdminModerationBatchClaim, [&runtime](const http::Request& req) {
        wire::Reader r(wire::Aeds::decode(
            req.require_aeds_body(wire::limits::AdminModerationBatchTargetsFrameBytes),
            wire::FrameType::AdminModerationBatchTargets));
        std::int32_t cnt = r.i32();
        if (cnt < static_cast<std::int32_t>(wire::limits::AdminModerationBatchMinimum) ||
            cnt > static_cast<std::int32_t>(wire::limits::AdminModerationBatchCount)) {
            throw ProtocolError("Invalid moderation batch size.");
        }
        std::vector<std::pair<std::int32_t, std::int64_t>> targets;
        for (std::int32_t i = 0; i < cnt; ++i) targets.emplace_back(r.i32(), r.i64());
        r.finish();

        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, false);
        const std::int64_t exp_ms = unix_ms_now() + 2 * 60 * 1000LL;
        auto w = wire::Writer::for_aeds_frame();
        w.i32(cnt);

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            const std::size_t n = targets.size();
            struct ProbeState {
                bool comment_found = false;
                std::int16_t mod_status = -1;
                std::int64_t mod_ver = 0;
                bool claimed_other = false;
            };
            std::vector<ProbeState> probes(n);
            std::vector<std::array<pg::PgParam, 2>> target_params;
            target_params.reserve(n);
            for (const auto& [aid, cid] : targets) {
                target_params.push_back({pg::PgParam::i32(aid), pg::PgParam::i64(cid)});
            }

            // Batch 1: lock all target comments + check existing claims in ONE PG v3 pipeline RTT (2*N RTTs -> 1 RTT!)
            std::vector<pg::PgPipelineItem> probe_pipe;
            probe_pipe.reserve(n * 2);
            constexpr std::string_view kLockCommentSql =
                "SELECT moderation_status, moderation_version FROM public.comment WHERE article_id = $1 AND id = $2 FOR UPDATE";
            constexpr std::string_view kCheckClaimSql =
                "SELECT principal_id FROM public.admin_comment_claim WHERE article_id = $1 AND comment_id = $2 AND expires_at > pg_catalog.clock_timestamp()";
            for (std::size_t i = 0; i < n; ++i) {
                probe_pipe.push_back({
                    kLockCommentSql,
                    target_params[i],
                    [&probes, i](const pg::PgRowView& rv) {
                        if (rv.size() >= 2) {
                            probes[i].comment_found = true;
                            probes[i].mod_status = rv.as_i16(0);
                            probes[i].mod_ver = rv.as_i64(1);
                        }
                    },
                    false,
                });
                probe_pipe.push_back({
                    kCheckClaimSql,
                    target_params[i],
                    [&probes, i, &admin](const pg::PgRowView& rv) {
                        if (rv.size() >= 1 && rv.as_uuid(0) != admin.uuid) {
                            probes[i].claimed_other = true;
                        }
                    },
                    false,
                });
            }
            (void)db.execute_pipeline(probe_pipe);

            for (std::size_t i = 0; i < n; ++i) {
                if (!probes[i].comment_found || probes[i].mod_status != 0) {
                    throw BusinessError(Rejection::Conflict, "Target comment not pending.");
                }
                if (probes[i].claimed_other) {
                    throw BusinessError(Rejection::Conflict, "Target comment is claimed by another moderator.");
                }
            }

            // Batch 2: upsert all N claims in ONE PG v3 pipeline RTT (N RTTs -> 1 RTT!)
            std::vector<std::string> tokens;
            tokens.reserve(n);
            std::vector<std::array<pg::PgParam, 8>> claim_params;
            claim_params.reserve(n);
            std::vector<std::pair<std::int64_t, std::int64_t>> returned_vers(n, {0, 0});
            std::vector<pg::PgPipelineItem> claim_pipe;
            claim_pipe.reserve(n);
            constexpr std::string_view kUpsertClaimSql =
                "INSERT INTO public.admin_comment_claim "
                "(article_id, comment_id, principal_id, session_digest, admin_generation, claim_digest, "
                " claim_generation, claim_version, claimed_comment_version, expires_at, state) "
                "VALUES ($1, $2, $3, $4, $5, $6, 1, 1, $7, $8, 1) "
                "ON CONFLICT (article_id, comment_id) DO UPDATE SET "
                "principal_id = EXCLUDED.principal_id, session_digest = EXCLUDED.session_digest, "
                "admin_generation = EXCLUDED.admin_generation, claim_digest = EXCLUDED.claim_digest, "
                "claim_generation = public.admin_comment_claim.claim_generation + 1, "
                "claim_version = public.admin_comment_claim.claim_version + 1, "
                "claimed_comment_version = EXCLUDED.claimed_comment_version, expires_at = EXCLUDED.expires_at, state = 1 "
                "RETURNING claim_generation, claim_version";
            for (std::size_t i = 0; i < n; ++i) {
                const auto [aid, cid] = targets[i];
                auto [tok, dig] = crypto::generate_token_43_sha384();
                tokens.push_back(std::move(tok));
                claim_params.push_back({
                    pg::PgParam::i32(aid),
                    pg::PgParam::i64(cid),
                    pg::PgParam::uuid(admin.uuid),
                    pg::PgParam::bytea(admin.token_digest),
                    pg::PgParam::i64(admin.generation),
                    pg::PgParam::bytea(dig),
                    pg::PgParam::i64(probes[i].mod_ver),
                    pg::PgParam::timestamptz_ms(exp_ms),
                });
            }
            for (std::size_t i = 0; i < n; ++i) {
                claim_pipe.push_back({
                    kUpsertClaimSql,
                    claim_params[i],
                    [&returned_vers, i](const pg::PgRowView& rv) {
                        if (rv.size() >= 2) returned_vers[i] = {rv.as_i64(0), rv.as_i64(1)};
                    },
                    false,
                });
            }
            (void)db.execute_pipeline(claim_pipe);

            for (std::size_t i = 0; i < n; ++i) {
                const auto [aid, cid] = targets[i];
                w.i32(aid).i64(cid).i64(probes[i].mod_ver).text(tokens[i], wire::limits::AdminModerationClaimTokenBytes)
                 .i64(returned_vers[i].first).i64(returned_vers[i].second).i64(exp_ms);
            }
        });
        auto resp = http::Response::aeds_owned(wire::Aeds::seal_writer(std::move(w), wire::FrameType::AdminModerationBatchClaims));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Command, true});

    add_admin_step_up_begin_frame<AdminStepUpAction::ModerateCommentBatch,
                                  wire::FrameType::AdminModerationBatchDecision,
                                  wire::limits::AdminModerationBatchDecisionFrameBytes>(
        router, runtime, wire::routes::AdminModerationBatchStepUpBegin);
    add_admin_step_up_complete<AdminStepUpAction::ModerateCommentBatch>(
        router, runtime, wire::routes::AdminModerationBatchStepUpComplete);

    router.add(Method::Post, wire::routes::AdminModerationBatchDecision, [&runtime](const http::Request& req) {
        auto raw = req.require_aeds_body(wire::limits::AdminModerationBatchDecisionFrameBytes);
        wire::Reader r(wire::Aeds::decode(raw, wire::FrameType::AdminModerationBatchDecision));
        std::int32_t decision = r.i32();
        std::string reason = r.text(wire::limits::AdminModerationReasonBytes);
        std::int32_t cnt = r.i32();
        if ((decision != 1 && decision != 2) || reason.empty() ||
            cnt < static_cast<std::int32_t>(wire::limits::AdminModerationBatchMinimum) ||
            cnt > static_cast<std::int32_t>(wire::limits::AdminModerationBatchCount)) {
            throw BusinessError(Rejection::Invalid, "Invalid moderation batch decision.");
        }
        struct Row { std::int32_t aid; std::int64_t cid; std::int64_t cver; std::string tok; std::int64_t cg; std::int64_t cv; std::int32_t exp_st; };
        std::vector<Row> items;
        for (std::int32_t i = 0; i < cnt; ++i) {
            items.push_back(Row{r.i32(), r.i64(), r.i64(), r.text(wire::limits::AdminModerationClaimTokenBytes), r.i64(), r.i64(), r.i32()});
        }
        r.finish();

        auto fp = crypto::Sha384::hash(raw);
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, true);
        std::int64_t batch_id = 0;
        bool need_proof = false;
        std::vector<Uuid> pending_ws_recipients;

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            if (!runtime.consume_admin_step_up_proof(db, admin, AdminStepUpAction::ModerateCommentBatch,
                                                     req.header(wire::headers::MfaProof), fp)) {
                need_proof = true;
                return;
            }
            batch_id = db.scalar_args("INSERT INTO public.admin_comment_batch (principal_id, session_reference, decision, item_count, decided_at) "
                "VALUES ($1, $2, $3, $4, pg_catalog.clock_timestamp()) RETURNING id",
                admin.uuid, admin.token_digest, static_cast<std::int16_t>(decision), cnt)->as_i64();

            const std::size_t n = items.size();
            std::vector<std::array<std::uint8_t, 48>> claim_digests;
            claim_digests.reserve(n);
            for (const auto& it : items) {
                auto cdig = digest_tok43(it.tok);
                if (!cdig) throw BusinessError(Rejection::Invalid, "Invalid batch claim token.");
                claim_digests.push_back(*cdig);
            }

            // Batch 1: verify claims FOR UPDATE + update comments + insert moderation rows + delete claims in ONE pipeline RTT (4*N RTTs -> 1 RTT!)
            std::deque<std::vector<pg::PgParam>> param_arena;
            std::vector<pg::PgPipelineItem> pipe;
            pipe.reserve(n * 4);
            std::vector<bool> claim_ok(n, false);
            std::vector<std::int64_t> mod_ids(n, 0);

            constexpr std::string_view kVerifyClaimSql =
                "SELECT 1 FROM public.admin_comment_claim WHERE article_id = $1 AND comment_id = $2 "
                "AND principal_id = $3 AND claim_digest = $4 AND claim_generation = $5 AND claim_version = $6 "
                "AND expires_at > pg_catalog.clock_timestamp() FOR UPDATE";
            constexpr std::string_view kUpdateCommentSql =
                "UPDATE public.comment SET moderation_status = $1, moderation_version = moderation_version + 1 "
                "WHERE article_id = $2 AND id = $3 AND moderation_status = 0 AND moderation_version = $4";
            constexpr std::string_view kInsertModSql =
                "INSERT INTO public.admin_comment_moderation "
                "(article_id, comment_id, principal_id, previous_status, next_status, reason, happened_at, comment_version) "
                "VALUES ($1, $2, $3, 0, $4, $5, pg_catalog.clock_timestamp(), $6) RETURNING id";
            constexpr std::string_view kDeleteClaimSql =
                "DELETE FROM public.admin_comment_claim WHERE article_id = $1 AND comment_id = $2";

            for (std::size_t i = 0; i < n; ++i) {
                const auto& it = items[i];
                auto& p1 = param_arena.emplace_back(std::vector<pg::PgParam>{
                    pg::PgParam::i32(it.aid), pg::PgParam::i64(it.cid), pg::PgParam::uuid(admin.uuid),
                    pg::PgParam::bytea(claim_digests[i]), pg::PgParam::i64(it.cg), pg::PgParam::i64(it.cv),
                });
                pipe.push_back({kVerifyClaimSql, p1, [&claim_ok, i](const pg::PgRowView&) { claim_ok[i] = true; }, false});

                auto& p2 = param_arena.emplace_back(std::vector<pg::PgParam>{
                    pg::PgParam::i16(static_cast<std::int16_t>(decision)),
                    pg::PgParam::i32(it.aid), pg::PgParam::i64(it.cid), pg::PgParam::i64(it.cver),
                });
                pipe.push_back({kUpdateCommentSql, p2, {}, true});

                auto& p3 = param_arena.emplace_back(std::vector<pg::PgParam>{
                    pg::PgParam::i32(it.aid), pg::PgParam::i64(it.cid), pg::PgParam::uuid(admin.uuid),
                    pg::PgParam::i16(static_cast<std::int16_t>(decision)), pg::PgParam::text(reason),
                    pg::PgParam::i64(it.cver + 1),
                });
                pipe.push_back({
                    kInsertModSql, p3,
                    [&mod_ids, i](const pg::PgRowView& rv) { if (rv.size() > 0 && !rv.is_null(0)) mod_ids[i] = rv.as_i64(0); },
                    false,
                });

                auto& p4 = param_arena.emplace_back(std::vector<pg::PgParam>{
                    pg::PgParam::i32(it.aid), pg::PgParam::i64(it.cid),
                });
                pipe.push_back({kDeleteClaimSql, p4, {}, true});
            }
            auto aff = db.execute_pipeline(pipe);

            // Fail-closed validation: any conflict aborts and rolls back the entire transaction!
            for (std::size_t i = 0; i < n; ++i) {
                if (!claim_ok[i]) throw BusinessError(Rejection::Conflict, "Batch claim expired or superseded.");
                if (aff[i * 4 + 1] == 0) throw BusinessError(Rejection::Conflict, "Comment moderation state changed concurrently.");
            }

            // Batch 2: link all N moderation_ids in ONE unnest($2::bigint[]) INSERT! (N RTTs -> 1 RTT)
            db.execute_args(
                "INSERT INTO public.admin_comment_batch_item (batch_id, moderation_id) "
                "SELECT $1, unnest($2::bigint[])",
                batch_id, mod_ids);

            std::vector<Uuid> notify_after_commit;
            if (decision == 1) {
                std::vector<ApprovedReplyItem> reply_items;
                reply_items.reserve(items.size());
                for (const auto& it : items) {
                    reply_items.push_back(ApprovedReplyItem{it.aid, it.cid, it.cver + 1});
                }
                notify_after_commit = deliver_approved_reply_notices_batch(db, reply_items);
            }
            // Note: WebSocket notifications fire post-commit below so rolled-back transactions never notify!
            pending_ws_recipients = std::move(notify_after_commit);
        });
        if (need_proof) return http::Response::aeds_error(428, "MFA_PROOF_REQUIRED", {}, req.trace_id);
        for (const auto& rec : pending_ws_recipients) {
            runtime.inbox_hub.notify_reader(rec, wire::Aeds::empty_success_frame_view());
        }
        auto w = wire::Writer::for_aeds_frame();
        w.i64(batch_id).i32(cnt);
        auto resp = http::Response::aeds_owned(wire::Aeds::seal_writer(std::move(w), wire::FrameType::AdminModerationBatchReceipt));
        resp.set_no_store();
        resp.set_header(wire::headers::AdminPermissionSession, admin.permission_session);
        return resp;
    }, {RatePolicy::Command, true});

    // =========================================================================
    // 4. Admin Appeals (Dual-Control Enforced!), Revisions & Timeline (6 routes)
    // =========================================================================
    add_admin_route(router, runtime, Method::Get, wire::routes::AdminCommentAppeals, [](pg::PgConnection& db, const AuthenticatedActor& admin, const http::Request& req) {
        auto before_q = req.query_bounded("before", 19);
        std::optional<std::int64_t> before_id;
        if (before_q && !before_q->empty()) {
            before_id = parse_int<std::int64_t>(*before_q);
            if (!before_id || *before_id <= 0) throw BusinessError(Rejection::Invalid, "Invalid before cursor.");
        }
        std::string sql =
            "SELECT a.id, a.article_id, a.comment_id, c.body, a.reason "
            "FROM public.comment_appeal a "
            "JOIN public.comment c ON c.article_id = a.article_id AND c.id = a.comment_id "
            "LEFT JOIN public.admin_comment_moderation m ON m.id = a.adverse_id "
            "LEFT JOIN public.comment_appeal_decision d ON d.appeal_id = a.id "
            "WHERE d.appeal_id IS NULL AND NOT c.deleted AND (m.principal_id IS NULL OR m.principal_id <> $1)";
        std::vector<pg::PgParam> params;
        params.push_back(pg::PgParam::uuid(admin.uuid));
        if (before_id) {
            params.push_back(pg::PgParam::i64(*before_id));
            sql += " AND a.id < $2";
        }
        sql += " ORDER BY a.id DESC LIMIT 25";
        auto rows = db.query(sql, params);
        const bool more = rows.row_count() > 24;
        const std::size_t cnt = std::min<std::size_t>(24, rows.row_count());
        auto w = wire::Writer::for_aeds_frame();
        w.boolean(more).i32(static_cast<std::int32_t>(cnt));
        for (std::size_t i = 0; i < cnt; ++i) {
            const auto& r = rows[i];
            w.i64(r[0].as_i64()).i32(r[1].as_i32()).i64(r[2].as_i64())
             .text(r[3].as_str(), 4096).text(r[4].as_str(), 4000);
        }
        auto resp = http::Response::aeds_owned(wire::Aeds::seal_writer(std::move(w), wire::FrameType::AdminCommentAppeals));
        resp.set_no_store();
        resp.set_header(wire::headers::AdminPermissionSession, admin.permission_session);
        return resp;
    });

    add_admin_step_up_begin_frame<AdminStepUpAction::ReviewCommentAppeal,
                                  wire::FrameType::CommentAppealDecisionRequest, 8192>(
        router, runtime, wire::routes::AdminAppealStepUpBegin);
    add_admin_step_up_complete<AdminStepUpAction::ReviewCommentAppeal>(
        router, runtime, wire::routes::AdminAppealStepUpComplete);

    router.add(Method::Post, wire::routes::AdminAppealDecision, [&runtime](const http::Request& req) {
        auto appeal_id = parse_int<std::int64_t>(req.route_param("id").value_or(""));
        if (!appeal_id || *appeal_id <= 0) throw BusinessError(Rejection::NotFound, "Appeal not found.");
        auto raw = req.require_aeds_body(8192);
        auto pay = wire::Aeds::decode(raw, wire::FrameType::CommentAppealDecisionRequest);
        auto doc = json::parse(pay);
        if (!doc || !doc->find("decision") || !doc->find("reason")) throw BusinessError(Rejection::Invalid, "Invalid appeal decision.");
        std::string dec_str = std::string(doc->find("decision")->as_str());
        std::string reason = std::string(doc->find("reason")->as_str());
        if ((dec_str != "grant" && dec_str != "deny" && dec_str != "granted" && dec_str != "denied") ||
            reason.size() < 10 || reason.size() > 4000) {
            throw BusinessError(Rejection::Invalid, "Invalid appeal decision or reason.");
        }
        const bool granted = (dec_str == "grant" || dec_str == "granted");
        auto fp = crypto::Sha384::hash(raw);

        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, true);
        bool need_proof = false;

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            if (!runtime.consume_admin_step_up_proof(db, admin, AdminStepUpAction::ReviewCommentAppeal,
                                                     req.header(wire::headers::MfaProof), fp)) {
                need_proof = true;
                return;
            }
            auto rows = db.query_args("SELECT a.article_id, a.comment_id, m.principal_id, (d.appeal_id IS NOT NULL) "
                "FROM public.comment_appeal a "
                "JOIN public.admin_comment_moderation m ON m.id = a.adverse_id "
                "LEFT JOIN public.comment_appeal_decision d ON d.appeal_id = a.id "
                "WHERE a.id = $1 FOR UPDATE OF a",
                *appeal_id);
            if (rows.empty()) throw BusinessError(Rejection::NotFound, "Appeal not found.");
            if (rows[0][3].as_bool()) throw BusinessError(Rejection::Conflict, "Appeal already decided.");
            // STRICT V2 DUAL-CONTROL INVARIANT: original moderator cannot adjudicate the appeal!
            if (rows[0][2].as_uuid() == admin.uuid) {
                throw BusinessError(Rejection::Forbidden, "Dual-control violation: reviewer must differ from adverse moderator.");
            }
            std::int32_t art_id = rows[0][0].as_i32();
            std::int64_t cid = rows[0][1].as_i64();

            db.execute_args("INSERT INTO public.comment_appeal_decision (appeal_id, principal_id, session_reference, granted, reason, decided_at) "
                "VALUES ($1, $2, $3, $4, $5, pg_catalog.clock_timestamp())",
                *appeal_id, admin.uuid, admin.token_digest, granted, reason);
            db.execute_args("INSERT INTO public.comment_appeal_event (appeal_id, kind, previous_status, next_status, occurred_at) VALUES ($1, 2, 2, $2, pg_catalog.clock_timestamp())",
                *appeal_id, static_cast<std::int16_t>(granted ? 1 : 2));
            if (granted) {
                auto ver_c = db.scalar_args("UPDATE public.comment SET moderation_status = 1, moderation_version = moderation_version + 1 WHERE article_id = $1 AND id = $2 RETURNING moderation_version",
                    art_id, cid);
                if (ver_c) deliver_approved_reply_notice(runtime, db, art_id, cid, ver_c->as_i64());
            }
        });
        if (need_proof) return http::Response::aeds_error(428, "MFA_PROOF_REQUIRED", {}, req.trace_id);

        json::Object out;
        out.emplace_back("success", true);
        out.emplace_back("code", "ok");
        out.emplace_back("appealId", *appeal_id);
        auto resp = http::Response::aeds_owned(encode_json_frame(wire::FrameType::CommentAppealDecisionResult, json::Value(std::move(out))));
        resp.set_no_store();
        resp.set_header(wire::headers::AdminPermissionSession, admin.permission_session);
        return resp;
    }, {RatePolicy::Command, true});

    router.add(Method::Get, wire::routes::AdminCommentRevisions, [&runtime](const http::Request& req) {
        auto cid = parse_int<std::int64_t>(req.route_param("id").value_or(""));
        if (!cid || *cid <= 0) throw BusinessError(Rejection::NotFound, "Comment not found.");
        std::optional<std::int32_t> art_filter;
        if (auto aq = req.query_bounded("articleId", 12); aq && !aq->empty()) {
            auto av = parse_int<std::int64_t>(*aq);
            if (!av || *av <= 0 || *av > 0x7fffffff) throw BusinessError(Rejection::Invalid, "Invalid articleId.");
            art_filter = static_cast<std::int32_t>(*av);
        }
        std::optional<std::int64_t> before_ver;
        if (auto bq = req.query_bounded("before", 19); bq && !bq->empty()) {
            before_ver = parse_int<std::int64_t>(*bq);
            if (!before_ver || *before_ver <= 1) throw BusinessError(Rejection::Invalid, "Invalid before version.");
        }

        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        pg::PgResult cbase;
        if (art_filter) {
            cbase = conn.get().query_args("SELECT article_id, body, created_at, deleted FROM public.comment WHERE id = $1 AND article_id = $2",
                *cid, *art_filter);
        } else {
            cbase = conn.get().query_args("SELECT article_id, body, created_at, deleted FROM public.comment WHERE id = $1", *cid);
        }
        if (cbase.empty()) throw BusinessError(Rejection::NotFound, "Comment not found.");
        const std::int32_t art_id = cbase[0][0].as_i32();

        std::array<pg::PgParam, 2> ep = {pg::PgParam::i32(art_id), pg::PgParam::i64(*cid)};
        auto erows = conn.get().query(
            "SELECT previous_body, body, encode(body_digest, 'hex'), happened_at "
            "FROM public.comment_author_edited WHERE article_id = $1 AND comment_id = $2 ORDER BY comment_version ASC", ep);
        auto drows = conn.get().query(
            "SELECT encode(body_digest, 'hex'), happened_at "
            "FROM public.comment_author_deleted WHERE article_id = $1 AND comment_id = $2 LIMIT 1", ep);

        struct RevItem { std::int64_t version; std::string content; std::string sha384; std::string op; std::int64_t ts_ms; };
        std::vector<RevItem> all;
        std::string initial_body = erows.empty() ? cbase[0][1].as_str() : erows[0][0].as_str();
        all.push_back(RevItem{
            1, initial_body, to_lower_hex(crypto::Sha384::hash(initial_body)), "created", cbase[0][2].as_unix_ms()
        });
        for (const auto& r : erows.rows) {
            all.push_back(RevItem{
                static_cast<std::int64_t>(all.size() + 1),
                r[1].as_str(),
                r[2].as_str(),
                "edited",
                r[3].as_unix_ms(),
            });
        }
        if (cbase[0][3].as_bool()) {
            std::string dsha = !drows.empty() ? drows[0][0].as_str() : to_lower_hex(crypto::Sha384::hash(std::string_view("")));
            std::int64_t dts = !drows.empty() ? drows[0][1].as_unix_ms() : cbase[0][2].as_unix_ms();
            all.push_back(RevItem{static_cast<std::int64_t>(all.size() + 1), "", dsha, "deleted", dts});
        }

        // Order descending by version, filtered by version < before_ver, max 64 rows
        std::vector<RevItem> page;
        for (auto it = all.rbegin(); it != all.rend(); ++it) {
            if (before_ver && it->version >= *before_ver) continue;
            page.push_back(*it);
            if (page.size() == 64) break;
        }
        if (page.empty()) throw BusinessError(Rejection::NotFound, "Comment revisions not found.");

        json::Array arr;
        for (const auto& it : page) {
            arr.emplace_back(json::obj(
                "version", it.version,
                "content", it.content,
                "contentSha384", it.sha384,
                "operation", it.op,
                "createdAtUtc", format_iso8601_utc(it.ts_ms),
                "actorMode", "public"));
        }
        auto resp = http::Response::aeds_owned(encode_json_frame(wire::FrameType::CommentRevisionList, json::Value(std::move(arr))));
        resp.set_no_store();
        resp.set_header(wire::headers::AdminPermissionSession, admin.permission_session);
        if (page.size() == 64 && page.back().version > 1) {
            resp.set_header("Link", std::format("<{}?before={}&articleId={}>; rel=\"next\"", req.path, page.back().version, art_id));
        }
        return resp;
    }, {RatePolicy::Query, true});

    router.add(Method::Get, wire::routes::AdminCommentTimeline, [&runtime](const http::Request& req) {
        auto cid = parse_int<std::int64_t>(req.route_param("id").value_or(""));
        if (!cid || *cid <= 0) throw BusinessError(Rejection::NotFound, "Comment not found.");
        std::optional<std::int32_t> art_filter;
        if (auto aq = req.query_bounded("articleId", 12); aq && !aq->empty()) {
            auto av = parse_int<std::int64_t>(*aq);
            if (!av || *av <= 0 || *av > 0x7fffffff) throw BusinessError(Rejection::Invalid, "Invalid articleId.");
            art_filter = static_cast<std::int32_t>(*av);
        }
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        pg::PgResult crow;
        if (art_filter) {
            crow = conn.get().query_args("SELECT article_id, moderation_status, deleted FROM public.comment WHERE id = $1 AND article_id = $2",
                *cid, *art_filter);
        } else {
            crow = conn.get().query_args("SELECT article_id, moderation_status, deleted FROM public.comment WHERE id = $1", *cid);
        }
        if (crow.empty()) throw BusinessError(Rejection::NotFound, "Comment not found.");
        auto mrows = conn.get().query_args("SELECT id, previous_status, next_status, principal_id, reason, happened_at, comment_version "
            "FROM public.admin_comment_moderation WHERE article_id = $1 AND comment_id = $2 ORDER BY id ASC LIMIT 128",
            crow[0][0].as_i32(), *cid);
        json::Array evs;
        for (const auto& r : mrows.rows) {
            evs.emplace_back(json::obj(
                "id", r[0].as_i64(),
                "commentId", *cid,
                "eventType", "admin_moderation",
                "previousStatus", static_cast<std::int64_t>(r[1].as_i16()),
                "nextStatus", static_cast<std::int64_t>(r[2].as_i16()),
                "actorType", "admin",
                "reasonCode", r[4].as_str(),
                "occurredAtUtc", format_iso8601_utc(r[5].as_unix_ms()),
                "transitionSource", "admin_comment_moderation",
                "commentVersion", r[6].as_i64(),
                "adminPrincipal", r[3].as_uuid().to_string()));
        }
        json::Object out;
        out.emplace_back("commentId", *cid);
        out.emplace_back("articleId", static_cast<std::int64_t>(crow[0][0].as_i32()));
        out.emplace_back("projectedStatus", static_cast<std::int64_t>(crow[0][1].as_i16()));
        out.emplace_back("currentStatus", static_cast<std::int64_t>(crow[0][1].as_i16()));
        out.emplace_back("consistent", true);
        out.emplace_back("deleted", crow[0][2].as_bool());
        out.emplace_back("events", std::move(evs));
        auto resp = http::Response::aeds_owned(encode_json_frame(wire::FrameType::CommentModerationTimeline, json::Value(std::move(out))));
        resp.set_no_store();
        resp.set_header(wire::headers::AdminPermissionSession, admin.permission_session);
        return resp;
    }, {RatePolicy::Query, true});

    // =========================================================================
    // 5. Admin Root Comment PoW Policy (4 routes: Get, StepUp Begin/Complete, Apply)
    // =========================================================================
    add_admin_route(router, runtime, Method::Get, wire::routes::AdminRootCommentPowPolicy,
        [](pg::PgConnection& db, const AuthenticatedActor&, const http::Request&) {
            auto row = db.query("SELECT generation, proof_seconds FROM public.root_comment_pow_policy WHERE singleton");
            std::int64_t gen = row.empty() ? 1 : row[0][0].as_i64();
            std::int32_t secs = row.empty() ? 120 : row[0][1].as_i32();
            auto prev_c = db.scalar("SELECT previous_seconds FROM public.root_comment_pow_policy_audit ORDER BY generation DESC LIMIT 1");
            return wire::AdminRootCommentPowPolicy{gen, compute_pow_policy_digest(gen, secs), secs, prev_c ? prev_c->as_i32() : 0};
        }, RatePolicy::Query, false, true);

    add_admin_step_up_ceremony<AdminStepUpAction::ActivateRootCommentPow, wire::AdminRootCommentPowCommand,
                               wire::limits::AdminRootCommentPowCommandFrameBytes>(
        router, runtime, wire::routes::AdminRootCommentPowBegin, wire::routes::AdminRootCommentPowComplete);

    add_admin_step_up_execute<AdminStepUpAction::ActivateRootCommentPow, wire::AdminRootCommentPowCommand,
                              wire::limits::AdminRootCommentPowCommandFrameBytes>(
        router, runtime, wire::routes::AdminRootCommentPowApply,
        [](pg::PgConnection& db, const AuthenticatedActor& admin, const wire::AdminRootCommentPowCommand& cmd, const std::array<std::uint8_t, 48>&) {
            if (cmd.proof_seconds < 60 || cmd.proof_seconds > 120) {
                throw BusinessError(Rejection::Invalid, "Root comment PoW window must be 60..120 seconds.");
            }
            auto cur = db.query("SELECT generation, proof_seconds FROM public.root_comment_pow_policy WHERE singleton FOR UPDATE");
            auto [cur_gen, prev_sec] = cur[0].unpack<std::int64_t, std::int32_t>();
            if (cur_gen != cmd.expected_generation || compute_pow_policy_digest(cur_gen, prev_sec) != cmd.expected_digest) {
                throw BusinessError(Rejection::Conflict, "Root comment PoW policy changed concurrently.");
            }
            if (prev_sec == cmd.proof_seconds) throw BusinessError(Rejection::Conflict, "No change in root comment PoW window.");
            std::int64_t next_gen = cur_gen + 1;
            db.execute_args("UPDATE public.root_comment_pow_policy SET generation = $1, proof_seconds = $2 WHERE singleton", next_gen, cmd.proof_seconds);
            db.execute_args(
                "INSERT INTO public.root_comment_pow_policy_audit (generation, principal_id, previous_seconds, proof_seconds, rollback, happened_at) "
                "VALUES ($1, $2, $3, $4, $5, pg_catalog.clock_timestamp())",
                next_gen, admin.uuid, prev_sec, cmd.proof_seconds, cmd.rollback);
            return wire::AdminRootCommentPowPolicy{next_gen, compute_pow_policy_digest(next_gen, cmd.proof_seconds), cmd.proof_seconds, prev_sec};
        });
}

} // namespace fsus::server
