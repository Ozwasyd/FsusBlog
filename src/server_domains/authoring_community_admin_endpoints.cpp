module fsus.server.domains;

import std;
import fsus.types;
import fsus.sys;
import fsus.secure_mem;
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

static constexpr std::string_view CopyRevisionWithSummarySql =
    "INSERT INTO public.article_revision (article_id, revision, title, body, happened_at, author_summary) "
    "SELECT a.id, $3, a.title, a.body, pg_catalog.clock_timestamp(), r.author_summary "
    "FROM public.article a LEFT JOIN public.article_revision r ON r.article_id = a.id AND r.revision = $2 "
    "WHERE a.id = $1 AND a.revision = $2";
static constexpr std::string_view CopyRevisionCategorySql =
    "INSERT INTO public.article_revision_category (article_id, revision, category_id) "
    "SELECT $1, $3, category_id FROM public.article_revision_category WHERE article_id = $1 AND revision = $2";
static constexpr std::string_view CopyRevisionTagsSql =
    "INSERT INTO public.article_revision_tag (article_id, revision, tag_id) "
    "SELECT $1, $3, tag_id FROM public.article_revision_tag WHERE article_id = $1 AND revision = $2";
static constexpr std::string_view CopyRevisionRightsSql =
    "INSERT INTO public.article_revision_rights "
    "(article_id, revision, enabled, license_type, copyright_holder, copyright_year, rights_statement, "
    " attribution_template, copy_policy, max_excerpt_chars, allow_code_copy, show_public_badge, proof_binding_enabled) "
    "SELECT $1, $3, enabled, license_type, copyright_holder, copyright_year, rights_statement, "
    "       attribution_template, copy_policy, max_excerpt_chars, allow_code_copy, show_public_badge, proof_binding_enabled "
    "FROM public.article_revision_rights WHERE article_id = $1 AND revision = $2";
static constexpr std::string_view CopyRevisionMediaSql =
    "INSERT INTO public.article_revision_media (article_id, revision, asset_id) "
    "SELECT $1, $3, asset_id FROM public.article_revision_media WHERE article_id = $1 AND revision = $2";
static constexpr std::string_view CopyRevisionCoverSql =
    "INSERT INTO public.article_revision_cover (article_id, revision, asset_id) "
    "SELECT $1, $3, asset_id FROM public.article_revision_cover WHERE article_id = $1 AND revision = $2";
static constexpr std::string_view CopyRevisionBackdropSql =
    "INSERT INTO public.article_revision_backdrop "
    "(article_id, revision, schema_version, source_json, baked_pack, baked_sha384) "
    "SELECT $1, $3, schema_version, source_json, baked_pack, baked_sha384 "
    "FROM public.article_revision_backdrop WHERE article_id = $1 AND revision = $2";

static constexpr std::array<std::string_view, 7> CopyRevisionMetadataSql = {
    "UPDATE public.article_revision dst SET author_summary = src.author_summary "
    "FROM public.article_revision src "
    "WHERE src.article_id = $1 AND src.revision = $2 AND dst.article_id = $1 AND dst.revision = $3",
    CopyRevisionCategorySql,
    CopyRevisionTagsSql,
    CopyRevisionRightsSql,
    CopyRevisionMediaSql,
    CopyRevisionCoverSql,
    CopyRevisionBackdropSql,
};

// Canonical shared domain helpers declared in domains.cppm
void copy_revision_metadata(pg::PgConnection& db, std::int32_t article_id, std::int64_t from_rev, std::int64_t to_rev) {
    const std::array<pg::PgParam, 3> p = {
        pg::PgParam::i32(article_id),
        pg::PgParam::i64(from_rev),
        pg::PgParam::i64(to_rev),
    };
    std::array<pg::PgPipelineItem, CopyRevisionMetadataSql.size()> pipe;
    for (std::size_t i = 0; i < pipe.size(); ++i) {
        pipe[i] = {CopyRevisionMetadataSql[i], p, {}, true};
    }
    (void)db.execute_pipeline(pipe);
}

std::int64_t append_inbox_event(
    pg::PgConnection& db, Uuid account_id, std::int16_t kind, std::int64_t conv_id, std::int64_t msg_id) {
    // 1-RTT atomic CTE fuses inbox_delivery upsert + inbox_event insert (saves 1 full PG RTT per inbox event!).
    auto seq_cell = db.scalar_args(
        "WITH d AS ("
        "  INSERT INTO public.inbox_delivery (account_id, last_sequence) VALUES ($1, 1) "
        "  ON CONFLICT (account_id) DO UPDATE SET last_sequence = public.inbox_delivery.last_sequence + 1 "
        "  RETURNING last_sequence"
        "), ev AS ("
        "  INSERT INTO public.inbox_event (account_id, sequence, kind, conversation_id, message_id, occurred_at) "
        "  SELECT $1, d.last_sequence, $2, $3, $4, pg_catalog.clock_timestamp() FROM d"
        ") SELECT last_sequence FROM d",
        account_id, kind, conv_id, msg_id);
    return seq_cell ? seq_cell->as_i64(1) : 1;
}

http::Response aeds_json_resp(const json::Value& v, wire::FrameType ft) {
    std::string s = json::stringify(v);
    auto resp = http::Response::aeds_owned(wire::Aeds::encode(ft, as_bytes(s)));
    resp.set_no_store();
    return resp;
}

json::Value decode_aeds_json_body(const http::Request& req, std::size_t max_bytes) {
    if (req.body.empty()) return json::Value(json::Object{});
    auto raw = req.require_aeds_body(max_bytes);
    wire::FrameType ft{};
    auto payload = wire::Aeds::decode_any(raw, ft);
    if (payload.empty()) return json::Value(json::Object{});
    auto parsed = json::parse(payload);
    if (!parsed || !parsed->is_object()) throw BusinessError(Rejection::Invalid, "Expected JSON object inside AEDS frame.");
    return std::move(*parsed);
}

json::Value decode_json_or_aeds_body(const http::Request& req, std::size_t max_bytes) {
    if (req.body.empty()) return json::Value(json::Object{});
    if (req.body.size() > max_bytes) throw BusinessError(413, "Request payload exceeds limit.");
    if (req.body[0] == '{') {
        std::string_view sv(reinterpret_cast<const char*>(req.body.data()), req.body.size());
        auto parsed = json::parse(sv);
        if (!parsed || !parsed->is_object()) throw BusinessError(Rejection::Invalid, "Invalid JSON object.");
        return std::move(*parsed);
    }
    return decode_aeds_json_body(req, max_bytes);
}

http::Response make_admin_availability_204(std::string_view permission_session) {
    http::Response resp;
    resp.status = 204;
    resp.set_no_store();
    if (!permission_session.empty()) {
        resp.set_header(wire::headers::AdminPermissionSession, permission_session);
    }
    return resp;
}

std::string to_ascii_lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return out;
}

void attach_session_cookie(
    const SiteCapabilities& caps, const http::Request& req, http::Response& resp, std::string_view token, std::int64_t expires_ms) {
    http::CookieOptions opts;
    opts.http_only = true;
    opts.secure = caps.session_cookie_secure(req.is_https);
    opts.same_site = "Strict";
    opts.path = "/";
    opts.expires_unix_ms = expires_ms;
    resp.add_set_cookie(caps.session_cookie_name(), token, opts);
    resp.set_header(wire::headers::AccessExpiresAtUtc, format_iso8601_utc(expires_ms));
}

void clear_session_cookie(const SiteCapabilities& caps, const http::Request& req, http::Response& resp) {
    resp.clear_cookie(caps.session_cookie_name(), caps.session_cookie_secure(req.is_https));
}

void clear_admin_step_up_for_session(pg::PgConnection& db, std::span<const std::uint8_t> session_digest) {
    const std::array<pg::PgParam, 1> p = {pg::PgParam::bytea(session_digest)};
    // Collapse 11 sequential DELETE RTTs + 11 std::format allocs into 1 static PG v3 pipeline RTT!
    const std::array<pg::PgPipelineItem, 11> pipe = {{
        {"DELETE FROM public.admin_step_up WHERE session_digest = $1", p, {}, true},
        {"DELETE FROM public.admin_site_page_step_up WHERE session_digest = $1", p, {}, true},
        {"DELETE FROM public.admin_article_rollback_step_up WHERE session_digest = $1", p, {}, true},
        {"DELETE FROM public.admin_appearance_step_up WHERE session_digest = $1", p, {}, true},
        {"DELETE FROM public.comment_appeal_admin_step_up WHERE session_digest = $1", p, {}, true},
        {"DELETE FROM public.admin_comment_batch_step_up WHERE session_digest = $1", p, {}, true},
        {"DELETE FROM public.admin_root_comment_pow_step_up WHERE session_digest = $1", p, {}, true},
        {"DELETE FROM public.admin_article_trash_step_up WHERE session_digest = $1", p, {}, true},
        {"DELETE FROM public.admin_reader_governance_step_up WHERE session_digest = $1", p, {}, true},
        {"DELETE FROM public.admin_site_config_step_up WHERE session_digest = $1", p, {}, true},
        {"DELETE FROM public.admin_handle_step_up WHERE session_digest = $1", p, {}, true},
    }};
    (void)db.execute_pipeline(pipe);
}

namespace {

[[nodiscard]] std::vector<std::uint8_t> build_docx_export(std::string_view title, std::string_view body_md) {
    const std::string ns_pkg = std::format("{}://{}", "http", "schemas.openxmlformats.org/package/2006/content-types");
    const std::string ns_rel = std::format("{}://{}", "http", "schemas.openxmlformats.org/package/2006/relationships");
    const std::string ns_doc = std::format("{}://{}", "http", "schemas.openxmlformats.org/officeDocument/2006/relationships/officeDocument");
    const std::string ns_w = std::format("{}://{}", "http", "schemas.openxmlformats.org/wordprocessingml/2006/main");

    std::string content_types = std::format(
        "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>"
        "<Types xmlns=\"{}\">"
        "<Default Extension=\"rels\" ContentType=\"application/vnd.openxmlformats-package.relationships+xml\"/>"
        "<Default Extension=\"xml\" ContentType=\"application/xml\"/>"
        "<Override PartName=\"/word/document.xml\" ContentType=\"application/vnd.openxmlformats-officedocument.wordprocessingml.document.main+xml\"/>"
        "</Types>",
        ns_pkg);

    std::string rels = std::format(
        "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>"
        "<Relationships xmlns=\"{}\">"
        "<Relationship Id=\"rId1\" Type=\"{}\" Target=\"word/document.xml\"/>"
        "</Relationships>",
        ns_rel, ns_doc);

    std::string doc = std::format(
        "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>"
        "<w:document xmlns:w=\"{}\"><w:body>"
        "<w:p><w:r><w:rPr><w:b/></w:rPr><w:t>{}</w:t></w:r></w:p>",
        ns_w, http::html_escape(title));

    std::size_t pos = 0;
    while (pos <= body_md.size()) {
        auto nl = body_md.find('\n', pos);
        std::string_view line = (nl == std::string_view::npos) ? body_md.substr(pos) : body_md.substr(pos, nl - pos);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        doc += std::format("<w:p><w:r><w:t xml:space=\"preserve\">{}</w:t></w:r></w:p>", http::html_escape(line));
        if (nl == std::string_view::npos) break;
        pos = nl + 1;
    }
    doc += "</w:body></w:document>";

    std::array<zip::ZipEntry, 3> entries = {{
        {"[Content_Types].xml", to_bytes(content_types), false},
        {"_rels/.rels", to_bytes(rels), false},
        {"word/document.xml", to_bytes(doc), false},
    }};
    return zip::build_zip_archive(entries);
}

[[nodiscard]] std::vector<std::uint8_t> build_epub_export(std::string_view title, std::string_view body_md) {
    const std::string ns_cnt = std::format("urn:oasis:names:tc:opendocument:xmlns:container");
    const std::string ns_opf = std::format("{}://{}", "http", "www.idpf.org/2007/opf");
    const std::string ns_dc = std::format("{}://{}", "http", "purl.org/dc/elements/1.1/");
    const std::string ns_xh = std::format("{}://{}", "http", "www.w3.org/1999/xhtml");

    std::string container_xml = std::format(
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
        "<container version=\"1.0\" xmlns=\"{}\">"
        "<rootfiles><rootfile full-path=\"OEBPS/content.opf\" media-type=\"application/oebps-package+xml\"/></rootfiles>"
        "</container>",
        ns_cnt);

    std::string opf = std::format(
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
        "<package xmlns=\"{}\" unique-identifier=\"bookid\" version=\"3.0\">"
        "<metadata xmlns:dc=\"{}\"><dc:identifier id=\"bookid\">urn:fsusblog:article</dc:identifier>"
        "<dc:title>{}</dc:title><dc:language>zh-CN</dc:language></metadata>"
        "<manifest><item id=\"chap1\" href=\"article.xhtml\" media-type=\"application/xhtml+xml\"/></manifest>"
        "<spine><itemref idref=\"chap1\"/></spine></package>",
        ns_opf, ns_dc, http::html_escape(title));

    std::string xhtml = std::format(
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
        "<!DOCTYPE html><html xmlns=\"{}\" lang=\"zh-CN\"><head><meta charset=\"utf-8\"/><title>{}</title></head>"
        "<body><h1>{}</h1>{}</body></html>",
        ns_xh, http::html_escape(title), http::html_escape(title), markdown::render_safe_html(body_md));

    std::array<zip::ZipEntry, 4> entries = {{
        {"mimetype", to_bytes("application/epub+zip"), true},
        {"META-INF/container.xml", to_bytes(container_xml), false},
        {"OEBPS/content.opf", to_bytes(opf), false},
        {"OEBPS/article.xhtml", to_bytes(xhtml), false},
    }};
    return zip::build_zip_archive(entries);
}

[[nodiscard]] std::vector<std::uint8_t> build_minimal_pdf_export(std::string_view title, std::string_view body_md) {
    auto escape_pdf = [](std::string_view s) {
        std::string out;
        for (unsigned char c : s) {
            if (c < 0x20 || c > 0x7E) { out.push_back('?'); continue; }
            if (c == '(' || c == ')' || c == '\\') out.push_back('\\');
            out.push_back(static_cast<char>(c));
        }
        return out;
    };
    std::string stream = std::format("BT /F1 14 Tf 50 760 Td ({}) Tj 0 -24 Td /F1 10 Tf ({}) Tj ET\n",
                                     escape_pdf(title), escape_pdf(body_md.substr(0, std::min<std::size_t>(200, body_md.size()))));
    std::string o1 = "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n";
    std::string o2 = "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n";
    std::string o3 = "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 595 842] /Contents 4 0 R /Resources << /Font << /F1 5 0 R >> >> >>\nendobj\n";
    std::string o4 = std::format("4 0 obj\n<< /Length {} >>\nstream\n{}endstream\nendobj\n", stream.size(), stream);
    std::string o5 = "5 0 obj\n<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>\nendobj\n";

    std::string pdf = "%PDF-1.4\n";
    std::array<std::size_t, 5> offs{};
    offs[0] = pdf.size(); pdf += o1;
    offs[1] = pdf.size(); pdf += o2;
    offs[2] = pdf.size(); pdf += o3;
    offs[3] = pdf.size(); pdf += o4;
    offs[4] = pdf.size(); pdf += o5;
    std::size_t xref_off = pdf.size();
    pdf += "xref\n0 6\n0000000000 65535 f \n";
    for (std::size_t off : offs) pdf += std::format("{:010} 00000 n \n", off);
    pdf += std::format("trailer\n<< /Size 6 /Root 1 0 R >>\nstartxref\n{}\n%%EOF\n", xref_off);
    return to_bytes(pdf);
}

[[nodiscard]] contracts::InboxDetailWireItem load_inbox_detail(
    pg::PgConnection& db,
    std::int64_t conv_id,
    bool include_internal) {
    std::array<pg::PgParam, 1> p = {pg::PgParam::i64(conv_id)};
    contracts::InboxDetailWireItem detail;
    std::optional<std::int64_t> read_through;
    std::string reader_name;
    bool found = false;
    (void)db.query_each(
        "SELECT c.id, c.subject, c.status, c.is_system, c.read_through, c.last_message_at, u.name "
        "FROM public.inbox_conversation c "
        "JOIN public.blog_user u ON u.id = c.account_id "
        "WHERE c.id = $1",
        p,
        [&](const pg::PgRowView& cr) {
            if (found) return;
            detail.id = cr.as_i64(0);
            detail.subject = cr.as_str(1);
            detail.status = cr.as_i32(2);
            detail.is_system = cr.as_bool(3);
            if (!cr.is_null(4)) read_through = cr.as_i64(4);
            detail.previous_read = read_through;
            detail.last_message_at_ms = cr.as_unix_ms(5);
            detail.can_reply = (detail.status != 2);
            reader_name = cr.as_str(6);
            found = true;
        });
    if (!found) throw BusinessError(Rejection::NotFound, "Conversation not found.");

    std::string_view msql = include_internal
        ? "SELECT id, sender, body, sent_at FROM public.inbox_message WHERE conversation_id = $1 ORDER BY id ASC LIMIT 50"
        : "SELECT id, sender, body, sent_at FROM public.inbox_message WHERE conversation_id = $1 AND NOT is_internal ORDER BY id ASC LIMIT 50";
    std::int32_t unread = 0;
    (void)db.query_each(msql, p, [&](const pg::PgRowView& mr) {
        contracts::InboxMessageWireItem m;
        m.id = mr.as_i64(0);
        m.conversation_id = detail.id;
        m.sender = mr.as_i32(1);
        m.body = mr.as_str(2);
        m.created_at_ms = mr.as_unix_ms(3);
        m.name = (m.sender == 0) ? reader_name : "FsusBlog";
        if (m.sender != 0 && (!read_through || m.id > *read_through)) ++unread;
        detail.read_snapshot = std::max(detail.read_snapshot, m.id);
        detail.messages.push_back(std::move(m));
    });
    detail.unread_count = unread;
    return detail;
}

// Owner-scoped metadata reads return at most one row. Keep all framing and
// exceptions on a worker, after the slot has returned to the pool.
template<class Params, class Read, class Finish>
http::Response draft_metadata(ServerRuntimeContext& runtime, const http::Request& req,
                              std::string_view sql, Params params, Read read, Finish finish) {
    using Record = std::invoke_result_t<Read, const pg::PgRowView&>;
    using Pool = pg::PgPool;
    using Clock = std::chrono::steady_clock;
    constexpr auto cls = pg::DbClass::AuthSession;
    const auto pre = runtime.precheck_admin_request(req);
    auto respond = [finish](std::optional<Record>& result) {
        if (!result) throw BusinessError(Rejection::NotFound, "Draft not found.");
        return finish(*result);
    };
    auto sync = [&runtime, pre, sql, params, read, respond] {
        std::optional<Record> result;
        {
            auto conn = runtime.pool.acquire(cls);
            const auto actor = runtime.require_admin_with_digest(conn.get(), pre.digest, pre.expected_perm, false, true);
            (void)conn->query_each(sql, params(actor.uuid), [&](const pg::PgRowView& row) { result.emplace(read(row)); });
        }
        return respond(result);
    };
    if (!req.allow_deferred_response || !runtime.query_scheduler) return sync();

    http::Response pending;
    auto& cold = pending.ensure_cold();
    // Never hold a granted slot in the general queue: other workers may
    // already be blocked acquiring the same pool's last connection.
    cold.deferred_post_inline = true;
    cold.deferred_work = std::make_shared<http::Response::DeferredWorkRegistration>(
        [&runtime, digest = pre.digest, sql, params, read, respond, sync](
            const http::Request&, std::stop_token cancel, http::Response::DeferredResume resume,
            http::Response::DeferredPost post) {
            auto unavailable = []() -> http::Response { throw PublicUnavailableError(); };
            auto grant = [=, &runtime](Pool::AsyncStatus status, std::optional<Pool::Lease> lease) {
                if (cancel.stop_requested() || status == Pool::AsyncStatus::Cancelled) return;
                if (!lease) { resume(unavailable); return; }
                try {
                    // Inline post protects runtime access against shutdown. Recheck
                    // the session after waiting, never on the readiness thread.
                    if (post([&] {
                        runtime.lease.require_current();
                        const auto cached = runtime.session_cache
                            ? runtime.session_cache->try_lookup(digest) : SessionProjection::LookupResult{};
                        if (!cached.hit || !cached.actor || !cached.actor->is_admin) {
                            // Authentication on cache miss may run SQL. Return the
                            // slot first and let the normal worker path validate it.
                            lease.reset();
                            resume(sync);
                            return;
                        }
                        const auto deadline = Clock::now() +
                            std::chrono::milliseconds(std::max(1, runtime.pool.config().command_timeout_ms));
                        auto result = std::make_shared<std::optional<Record>>();
                        if (!runtime.query_scheduler->submit(std::move(*lease), sql, params(cached.actor->uuid),
                                deadline, cancel, [read, result](const pg::PgRowView& row) { result->emplace(read(row)); },
                                [result, respond, resume](std::exception_ptr error) {
                                    resume([result, respond, error] {
                                        if (error) std::rethrow_exception(error);
                                        return respond(*result);
                                    });
                                }, true)) throw PublicUnavailableError();
                    })) return;
                } catch (...) {
                    lease.reset();
                    resume([error = std::current_exception()]() -> http::Response { std::rethrow_exception(error); });
                    return;
                }
                lease.reset();
                resume(unavailable);
            };
            if (!runtime.pool.acquire_idle_async(cls, Clock::now() + std::chrono::seconds(2), cancel, std::move(grant))) {
                resume(unavailable);
            }
        });
    return pending;
}

template <std::size_t PrefixSize>
[[nodiscard]] std::array<std::uint8_t, 48> article_command_fingerprint(
    const char (&action_prefix)[PrefixSize], const wire::ArticleCommand& cmd) noexcept {
    // Each coordinate needs room for an extra digit, a sign and its trailing separator.
    constexpr auto coordinate_bytes = std::numeric_limits<std::int32_t>::digits10
        + std::numeric_limits<std::int64_t>::digits10 + 6;
    std::array<char, PrefixSize - 1 + coordinate_bytes> prefix;
    auto* cursor = std::copy_n(action_prefix, PrefixSize - 1, prefix.data());
    auto* const end = prefix.data() + prefix.size();
    cursor = std::to_chars(cursor, end, cmd.id).ptr;
    *cursor++ = '|';
    cursor = std::to_chars(cursor, end, cmd.expected_revision).ptr;
    *cursor++ = '|';

    crypto::Sha384 hash;
    hash.update(std::string_view(prefix.data(), cursor));
    hash.update(cmd.title);
    hash.update("|");
    hash.update(cmd.body);
    return hash.finalize();
}

} // namespace

void map_identity_authoring_community_admin_endpoints(http::Router& router, ServerRuntimeContext& runtime) {
    using http::Method;
    using http::RatePolicy;

    map_identity_endpoints(router, runtime);

    // =========================================================================
    // A. AUTHORING: Draft Read, Save, Publish, Retract, Delete, Restore
    // =========================================================================
    router.add(Method::Get, wire::routes::Draft, [&runtime](const http::Request& req) {
        std::int32_t id = req.route_i32("id").value_or(0);
        if (id <= 0) throw BusinessError(Rejection::NotFound, "Draft not found.");
        runtime.precheck_admin_request(req);
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        wire::Draft d;
        std::string cover = "none";
        bool found = false;
        (void)conn.get().query_each_args("SELECT a.id, a.revision, a.title, a.body, a.published_revision IS NOT NULL, "
            "       arc.asset_id::text "
            "FROM public.article a "
            "LEFT JOIN public.article_revision_cover arc ON arc.article_id = a.id AND arc.revision = a.revision "
            "WHERE a.id = $1 AND a.owner_id = $2 AND NOT a.deleted",
            [&](const pg::PgRowView& rv) {
                if (found) return;
                d.id = rv.as_i32(0);
                d.revision = rv.as_i64(1);
                d.title = rv.as_str(2);
                d.body = rv.as_str(3);
                d.published = rv.as_bool(4);
                if (!rv.is_null(5)) cover = rv.as_str(5);
                found = true;
            },
            id, admin.uuid);
        if (!found) throw BusinessError(Rejection::NotFound, "Draft not found.");
        auto resp = http::Response::aeds_owned(wire::Aeds::encode_record(d));
        resp.set_no_store();
        resp.set_header(wire::headers::ArticlePublishImagesEnabled, "1");
        resp.set_header(wire::headers::ArticlePublishCoverEnabled, "1");
        resp.set_header(wire::headers::ArticleCover, cover);
        return resp;
    }, {RatePolicy::Query});

    router.add(Method::Post, wire::routes::Save, [&runtime](const http::Request& req) {
        const std::size_t max_save_bytes = std::max<std::size_t>({
            wire::limits::MaxCommandFrameBytes,
            wire::limits::MaxArticleBodyInsertionCommandFrameBytes,
            wire::limits::MaxArticleBodyInsertionsCommandFrameBytes,
            wire::limits::MaxArticleBodyEditsCommandFrameBytes,
        });
        auto raw_body = req.require_aeds_body(max_save_bytes);
        wire::FrameType req_ft{};
        auto payload = wire::Aeds::decode_any(raw_body, req_ft);
        const auto read_record = [&]<typename Record>(std::size_t max_frame_bytes) {
            if (raw_body.size() > max_frame_bytes) {
                throw ProtocolError("AEDS frame exceeds maximum byte budget");
            }
            wire::Reader r(payload);
            auto record = Record::read_fields(r);
            r.finish();
            wire::validate_record(record);
            return record;
        };

        wire::ArticleCommand cmd{};
        struct BodyDeltaOp { std::int32_t offset = 0; std::int32_t length_or_removed = 0; std::string insert; };
        std::vector<BodyDeltaOp> body_ops;
        bool has_single_ins = false;
        bool has_multi_ins = false;
        bool has_edits = false;

        if (req_ft == wire::ArticleCommand::Frame) {
            cmd = read_record.operator()<wire::ArticleCommand>(wire::limits::MaxCommandFrameBytes);
        } else if (req_ft == wire::ArticleBodyInsertionCommand::Frame) {
            auto ins = read_record.operator()<wire::ArticleBodyInsertionCommand>(
                wire::limits::MaxArticleBodyInsertionCommandFrameBytes);
            cmd = wire::ArticleCommand{ins.id, ins.expected_revision, ins.idempotency_key,
                std::move(ins.title), std::move(ins.body)};
            body_ops.push_back(BodyDeltaOp{ins.offset, ins.length, {}});
            has_single_ins = true;
        } else if (req_ft == wire::FrameType::ArticleBodyInsertionsCommand) {
            wire::Reader r(payload);
            cmd.id = r.i32();
            cmd.expected_revision = r.i64();
            cmd.idempotency_key = r.uuid();
            cmd.title = r.text(wire::limits::TitleBytes);
            cmd.body = r.text(wire::limits::BodyBytes);
            std::int32_t cnt = r.i32();
            if (cnt < 1 || cnt > static_cast<std::int32_t>(wire::limits::ArticleBodyInsertionOperations)) {
                throw ProtocolError("Invalid body insertions count.");
            }
            for (std::int32_t i = 0; i < cnt; ++i) {
                std::int32_t off = r.i32();
                std::int32_t len = r.i32();
                if (off < 0 || len <= 0) throw ProtocolError("Invalid body insertion operation.");
                body_ops.push_back(BodyDeltaOp{off, len, {}});
            }
            r.finish();
            has_multi_ins = true;
        } else if (req_ft == wire::FrameType::ArticleBodyEditsCommand) {
            wire::Reader r(payload);
            cmd.id = r.i32();
            cmd.expected_revision = r.i64();
            cmd.idempotency_key = r.uuid();
            cmd.title = r.text(wire::limits::TitleBytes);
            cmd.body = r.text(wire::limits::BodyBytes);
            std::int32_t cnt = r.i32();
            if (cnt < 1 || cnt > static_cast<std::int32_t>(wire::limits::ArticleBodyInsertionOperations)) {
                throw ProtocolError("Invalid body edits count.");
            }
            for (std::int32_t i = 0; i < cnt; ++i) {
                std::int32_t off = r.i32();
                std::int32_t rem = r.i32();
                std::string ins = r.text(wire::limits::BodyBytes);
                if (off < 0 || rem < 0 || (rem == 0 && ins.empty())) throw ProtocolError("Invalid body edit operation.");
                body_ops.push_back(BodyDeltaOp{off, rem, std::move(ins)});
            }
            r.finish();
            has_edits = true;
        } else {
            throw ProtocolError("Unexpected AEDS frame type on Save.");
        }
        markdown::validate_author_markdown_budget(cmd.body);

        auto fp = article_command_fingerprint("save|", cmd);

        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, false);
        wire::Draft result{};

        const bool has_journal = has_single_ins || has_multi_ins || has_edits;
        bool found_existing = false;
        std::vector<std::uint8_t> existing_fp;
        wire::Draft existing_draft{};
        bool found_article = false;
        std::int64_t cur_rev = 0;
        bool art_published = false;
        bool art_deleted = false;
        std::string prev_body;

        const std::array<pg::PgParam, 2> idemp_p = {
            pg::PgParam::uuid(admin.uuid), pg::PgParam::uuid(cmd.idempotency_key),
        };
        const std::array<pg::PgParam, 3> art_p = {
            pg::PgParam::i32(cmd.id), pg::PgParam::uuid(admin.uuid), pg::PgParam::boolean(has_journal),
        };
        std::array<pg::PgPipelineItem, 2> prelude{};
        std::size_t prelude_n = 0;
        prelude[prelude_n++] = {
            "SELECT fingerprint, article_id, revision, title, body, published "
            "FROM public.article_command WHERE actor_id = $1 AND command_id = $2",
            idemp_p,
            [&](const pg::PgRowView& rv) {
                if (rv.size() >= 6) {
                    found_existing = true;
                    existing_fp = rv.as_bytes(0);
                    existing_draft = wire::Draft{
                        rv.as_i32(1), rv.as_i64(2), rv.as_str(3), rv.as_str(4), rv.as_bool(5),
                    };
                }
            },
            false,
        };
        if (cmd.id != 0) {
            prelude[prelude_n++] = {
                "SELECT revision, published_revision, deleted, CASE WHEN $3 THEN body END "
                "FROM public.article WHERE id = $1 AND owner_id = $2 FOR UPDATE",
                art_p,
                [&](const pg::PgRowView& rv) {
                    if (rv.size() >= 4) {
                        found_article = true;
                        cur_rev = rv.as_i64(0);
                        art_published = !rv.is_null(1);
                        art_deleted = rv.as_bool(2);
                        if (!rv.is_null(3)) prev_body = rv.as_str(3);
                    }
                },
                false,
            };
        }

        runtime.lease.run_protected_tx_with_prelude_on(conn.get(), std::span{prelude}.first(prelude_n),
            [&](pg::PgConnection&, pg::PgTransaction& tx) {
            if (found_existing) {
                if (!crypto::fixed_time_equals(existing_fp, fp)) {
                    throw BusinessError(Rejection::Conflict, "Idempotency key reused with different payload.");
                }
                result = std::move(existing_draft);
                return;
            }

            if (cmd.id == 0) {
                if (cmd.expected_revision != 0) {
                    throw BusinessError(Rejection::Invalid, "New article must specify expectedRevision = 0.");
                }
                // RETURNING passes the generated coordinates forward. The current revision FK is checked at commit.
                std::optional<std::int32_t> created_id;
                const std::array<pg::PgParam, 5> create_p = {
                    pg::PgParam::uuid(admin.uuid), pg::PgParam::text_view(cmd.title), pg::PgParam::text_view(cmd.body),
                    pg::PgParam::uuid(cmd.idempotency_key), pg::PgParam::bytea_view(fp),
                };
                const std::array<pg::PgPipelineItem, 1> create_pipe = {{
                    {
                        "WITH created AS ("
                        "  INSERT INTO public.article (owner_id, revision, title, body, deleted) "
                        "  VALUES ($1, 1, $2, $3, false) RETURNING id, revision"
                        "), revision_created AS ("
                        "  INSERT INTO public.article_revision (article_id, revision, title, body, happened_at) "
                        "  SELECT id, revision, $2, $3, pg_catalog.clock_timestamp() FROM created "
                        "  RETURNING article_id, revision"
                        ") INSERT INTO public.article_command "
                        "(actor_id, command_id, fingerprint, article_id, revision, title, body, published) "
                        "SELECT $1, $4, $5, article_id, revision, $2, $3, false FROM revision_created RETURNING article_id",
                        create_p,
                        [&created_id](const pg::PgRowView& rv) {
                            if (rv.size() > 0 && !rv.is_null(0)) created_id = rv.as_i32(0);
                        },
                        false,
                    },
                }};
                runtime.lease.require_current();
                tx.commit_fused_discard(create_pipe);
                if (!created_id) throw std::logic_error("Draft creation did not return an article ID.");
                result = wire::Draft{*created_id, 1, std::move(cmd.title), std::move(cmd.body), false};
            } else {
                if (!found_article || art_deleted) {
                    throw BusinessError(Rejection::NotFound, "Draft not found.");
                }
                if (cur_rev != cmd.expected_revision) {
                    throw BusinessError(Rejection::Conflict, "Draft revision changed concurrently.");
                }
                const std::int64_t next_rev = cur_rev + 1;
                const auto dst_dig = has_journal
                    ? crypto::Sha384::hash(cmd.body) : std::array<std::uint8_t, 48>{};
                const auto src_dig = has_journal
                    ? crypto::Sha384::hash(std::string_view{prev_body}) : std::array<std::uint8_t, 48>{};

                using P = pg::PgParam;
                const std::array<P, 4> ins_rev_p = {
                    P::i32(cmd.id), P::i64(next_rev), P::text(cmd.title), P::text(cmd.body),
                };
                const std::array<P, 3> copy_meta_p = {
                    P::i32(cmd.id), P::i64(cur_rev), P::i64(next_rev),
                };
                // Revision, metadata, optional journal, then the projection, command receipt, and fused COMMIT (2 RTTs total!).
                std::array<pg::PgPipelineItem, CopyRevisionMetadataSql.size() + 3> save_pipe;
                std::size_t pipe_size = 0;
                save_pipe[pipe_size++] = {
                    "INSERT INTO public.article_revision (article_id, revision, title, body, happened_at) "
                    "VALUES ($1, $2, $3, $4, pg_catalog.clock_timestamp())",
                    ins_rev_p, {}, true,
                };
                for (const auto sql : CopyRevisionMetadataSql) {
                    save_pipe[pipe_size++] = {sql, copy_meta_p, {}, true};
                }

                std::array<P, 7> ins_single_p{};
                std::array<P, 6> ins_multi_p{};
                std::array<P, 7> ins_edits_p{};
                std::vector<std::int32_t> flat;
                std::vector<std::string> txts;
                if (has_single_ins && body_ops.size() == 1) {
                    ins_single_p = {
                        P::i32(cmd.id), P::i64(next_rev), P::i64(cur_rev),
                        P::i32(body_ops[0].offset), P::i32(body_ops[0].length_or_removed),
                        P::bytea(src_dig), P::bytea(dst_dig),
                    };
                    save_pipe[pipe_size++] = {
                        "INSERT INTO public.article_body_insertion "
                        "(article_id, revision, source_revision, offset_utf16, length_utf16, source_digest, body_digest) "
                        "VALUES ($1, $2, $3, $4, $5, $6, $7)",
                        ins_single_p, {}, true,
                    };
                } else if (has_multi_ins && !body_ops.empty()) {
                    flat.reserve(body_ops.size() * 2);
                    for (const auto& op : body_ops) { flat.push_back(op.offset); flat.push_back(op.length_or_removed); }
                    ins_multi_p = {
                        P::i32(cmd.id), P::i64(next_rev), P::i64(cur_rev),
                        P::bytea(src_dig), P::bytea(dst_dig), P::i32_array(flat),
                    };
                    save_pipe[pipe_size++] = {
                        "INSERT INTO public.article_body_insertion "
                        "(article_id, revision, source_revision, source_digest, body_digest, operations) "
                        "VALUES ($1, $2, $3, $4, $5, $6)",
                        ins_multi_p, {}, true,
                    };
                } else if (has_edits && !body_ops.empty()) {
                    flat.reserve(body_ops.size() * 2);
                    txts.reserve(body_ops.size());
                    for (const auto& op : body_ops) {
                        flat.push_back(op.offset);
                        flat.push_back(op.length_or_removed);
                        txts.push_back(op.insert);
                    }
                    ins_edits_p = {
                        P::i32(cmd.id), P::i64(next_rev), P::i64(cur_rev),
                        P::bytea(src_dig), P::bytea(dst_dig), P::i32_array(flat), P::text_array(txts),
                    };
                    save_pipe[pipe_size++] = {
                        "INSERT INTO public.article_body_insertion "
                        "(article_id, revision, source_revision, source_digest, body_digest, operations, edit_texts) "
                        "VALUES ($1, $2, $3, $4, $5, $6, $7)",
                        ins_edits_p, {}, true,
                    };
                }

                const std::array<P, 6> projection_p = {
                    P::i32(cmd.id), P::i64(next_rev), P::uuid(admin.uuid),
                    P::uuid(cmd.idempotency_key), P::bytea(fp), P::boolean(art_published),
                };
                save_pipe[pipe_size++] = {
                    "WITH projected AS ("
                    "  UPDATE public.article a "
                    "  SET revision = $2, title = r.title, body = r.body, updated_at = pg_catalog.clock_timestamp() "
                    "  FROM public.article_revision r "
                    "  WHERE a.id = $1 AND r.article_id = a.id AND r.revision = $2 "
                    "  RETURNING r.article_id, r.revision, r.title, r.body"
                    ") INSERT INTO public.article_command "
                    "(actor_id, command_id, fingerprint, article_id, revision, title, body, published) "
                    "SELECT $3, $4, $5, article_id, revision, title, body, $6 FROM projected",
                    projection_p, {}, true,
                };
                runtime.lease.require_current();
                if (tx.commit_with_pipeline(std::span{save_pipe}.first(pipe_size)).back() != 1) {
                    throw std::logic_error("Draft projection and command were not written.");
                }
                result = wire::Draft{cmd.id, next_rev, std::move(cmd.title), std::move(cmd.body), art_published};
            }
        });

        return aeds_no_store(result);
    }, {RatePolicy::Command});

    router.add(Method::Post, wire::routes::Publish, [&runtime](const http::Request& req) {
        auto cmd = wire::Aeds::decode_record<wire::ArticleCommand>(
            req.require_aeds_body(wire::limits::MaxCommandFrameBytes),
            wire::limits::MaxCommandFrameBytes);
        const bool publish_saved = cmd.title.empty() && cmd.body.empty();
        if (cmd.id <= 0 || (cmd.title.empty() != cmd.body.empty())) {
            throw BusinessError(Rejection::Invalid, "Published articles require non-empty title and body.");
        }
        if (publish_saved && cmd.expected_revision <= 0) {
            throw BusinessError(Rejection::Invalid, "Invalid saved article revision.");
        }
        if (!publish_saved) markdown::validate_author_markdown_budget(cmd.body);

        const auto fp = publish_saved
            ? crypto::Sha384::hash(std::format("publish-saved|{}|{}", cmd.id, cmd.expected_revision))
            : article_command_fingerprint("publish|", cmd);

        auto conn = std::optional{runtime.pool.acquire(pg::DbClass::Mutation)};
        auto admin = runtime.require_admin(conn->get(), req, false);
        StagedPublicationMedia staged{};
        bool media_prepared = false;
        wire::Draft result{};
        bool mutated = false;

        for (int attempt = 0; attempt < 2; ++attempt) {
            using P = pg::PgParam;
            constexpr std::string_view cmd_sql =
                "SELECT fingerprint, article_id, revision, title, body, published "
                "FROM public.article_command WHERE actor_id = $1 AND command_id = $2";
            constexpr std::string_view lock_sql =
                "SELECT revision, publication_count, deleted FROM public.article "
                "WHERE id = $1 AND owner_id = $2 FOR UPDATE";
            constexpr std::string_view media_probe_sql =
                "SELECT EXISTS (SELECT 1 FROM public.article_revision_media WHERE article_id = $1 AND revision = $2)";
            const std::array cmd_p = {P::uuid(admin.uuid), P::uuid(cmd.idempotency_key)};
            const std::array lock_p = {P::i32(cmd.id), P::uuid(admin.uuid)};
            const std::array media_probe_p = {P::i32(cmd.id), P::i64(cmd.expected_revision)};

            bool found_existing = false;
            bool existing_fp_match = false;
            std::int64_t cur_rev = 0;
            std::int32_t publication_count = 0;
            bool deleted = false;
            bool has_attached_media = false;
            bool need_stage_media = false;
            if (publish_saved && attempt > 0) {
                cmd.title.clear();
                cmd.body.clear();
            }

            auto on_cmd_row = [&](const pg::PgRowView& row) {
                if (found_existing) return;
                found_existing = true;
                if (row.is_binary(0)) {
                    existing_fp_match = crypto::fixed_time_equals(row.as_bytes_view(0), fp);
                } else {
                    const auto existing_fp = row.as_bytes(0);
                    existing_fp_match = crypto::fixed_time_equals(existing_fp, fp);
                }
                if (existing_fp_match) {
                    result = wire::Draft{
                        row.as_i32(1),
                        row.as_i64(2),
                        row.as_str(3),
                        row.as_str(4),
                        row.as_bool(5),
                    };
                }
            };
            auto on_lock_row = [&](const pg::PgRowView& row) {
                cur_rev = row.as_i64(0);
                publication_count = row.as_i32(1);
                deleted = row.as_bool(2);
            };
            auto on_media_probe = [&](const pg::PgRowView& row) {
                if (row.size() > 0 && !row.is_null(0)) has_attached_media = row.as_bool(0);
            };

            // RTT 1: Fuse BEGIN + advisory xact lock + SQL lease guard + idempotency + row lock + media probe (+ saved read)!
            const std::array saved_p = {
                P::i32(cmd.id), P::uuid(admin.uuid), P::i64(cmd.expected_revision),
                P::i32(static_cast<std::int32_t>(wire::limits::TitleBytes)),
                P::i32(static_cast<std::int32_t>(wire::limits::BodyBytes)),
            };
            std::array<pg::PgPipelineItem, 4> prelude_buf{};
            std::size_t prelude_n = 0;
            prelude_buf[prelude_n++] = {cmd_sql, cmd_p, on_cmd_row, false};
            prelude_buf[prelude_n++] = {lock_sql, lock_p, on_lock_row, false};
            if (!media_prepared) {
                prelude_buf[prelude_n++] = {media_probe_sql, media_probe_p, on_media_probe, false};
            }
            if (publish_saved) {
                prelude_buf[prelude_n++] = {
                    "SELECT CASE WHEN octet_length(r.title) <= $4 THEN r.title END, "
                    "       CASE WHEN octet_length(r.body) <= $5 THEN r.body END "
                    "FROM public.article a JOIN public.article_revision r "
                    "ON r.article_id = a.id AND r.revision = a.revision "
                    "WHERE a.id = $1 AND a.owner_id = $2 AND a.revision = $3 AND NOT a.deleted "
                    "FOR SHARE OF r",
                    saved_p, [&](const pg::PgRowView& row) {
                        if (!found_existing && !row.is_null(0) && !row.is_null(1)) {
                            cmd.title = row.as_str(0);
                            cmd.body = row.as_str(1);
                        }
                    }, false,
                };
            }

            runtime.lease.run_protected_tx_with_prelude_on(
                conn->get(),
                std::span<const pg::PgPipelineItem>(prelude_buf.data(), prelude_n),
                [&](pg::PgConnection& db, pg::PgTransaction& tx) {
                    if (found_existing) {
                        if (!existing_fp_match) {
                            throw BusinessError(Rejection::Conflict, "Idempotency key reused with different payload.");
                        }
                        return;
                    }
                    if (cur_rev == 0 || deleted) throw BusinessError(Rejection::NotFound, "Article not found.");
                    if (cur_rev != cmd.expected_revision) {
                        throw BusinessError(Rejection::Conflict, "Article revision changed concurrently.");
                    }
                    if (has_attached_media && !media_prepared) {
                        // Stage draft images completely outside any DB transaction (never hold locks across disk I/O).
                        tx.rollback();
                        need_stage_media = true;
                        return;
                    }
                    if (publish_saved) {
                        if (cmd.title.empty() || cmd.body.empty()) {
                            throw BusinessError(Rejection::Invalid,
                                "The saved article must have a title and body within the publish limits.");
                        }
                        if (!is_valid_utf8_no_nul(cmd.title) || !is_valid_utf8_no_nul(cmd.body)) {
                            throw BusinessError(Rejection::Invalid, "The saved article text is invalid UTF-8.");
                        }
                        markdown::validate_author_markdown_budget(cmd.body);
                    }
                    const std::int32_t next_pub_no = publication_count + 1;
                    const std::int64_t next_rev = cur_rev + 1;

                    // RTT 2: Fuse revision insert, metadata copy, projection/command, article_publication + history CTE,
                    // backdrop, publication_rights, outbox, and proof_v2 key/metadata prefetch into ONE PG v3 pipeline!
                    const std::int64_t pub_ts_ms = unix_ms_now();
                    const std::array<P, 3> copy_meta_p = {
                        P::i32(cmd.id), P::i64(cur_rev), P::i64(next_rev),
                    };
                    const std::array<P, 6> projection_p = {
                        P::i32(cmd.id), P::i64(next_rev), P::i32(next_pub_no),
                        P::uuid(admin.uuid), P::uuid(cmd.idempotency_key), P::bytea_view(fp),
                    };
                    const std::array<P, 1> prev_p = {P::i32(cmd.id)};
                    const std::array<P, 2> rev_rights_p = {P::i32(cmd.id), P::i64(next_rev)};
                    const std::array<P, 6> pub_hist_p = {
                        P::i32(cmd.id), P::i64(next_rev), P::i32(next_pub_no),
                        P::timestamptz_ms(pub_ts_ms), P::uuid(admin.uuid), P::uuid(cmd.idempotency_key),
                    };

                    std::int64_t pub_id = 1;
                    std::string hist_kind = "publish";
                    std::int64_t rights_snapshot_id = 0;
                    std::int64_t outbox_id = 0;

                    auto signer = runtime.capabilities.native_v2_signing_enabled ? runtime.get_pq_signer() : nullptr;
                    const bool prefetch_proof = signer && signer->ready();
                    std::array<std::uint8_t, 48> spki_sha{};
                    std::string key_id;
                    std::array<P, 3> proof_key_p{};
                    std::array<P, 3> proof_rev_p{};
                    std::array<std::uint8_t, 48> prefetched_content_sha{};
                    std::optional<std::array<std::uint8_t, 48>> prefetched_backdrop_sha;
                    bool prefetched_proof_found = false;
                    const bool prefetch_head = prefetch_proof && !media_prepared;
                    std::int64_t prefetched_next_seq = 1;
                    std::array<std::uint8_t, 48> prefetched_prev_sha{};

                    std::vector<pg::PgPipelineItem> batch;
                    batch.reserve(17);
                    std::array<P, 4> ins_rev_p;
                    if (publish_saved) {
                        batch.push_back({
                            "INSERT INTO public.article_revision (article_id, revision, title, body, happened_at) "
                            "SELECT article_id, $3, title, body, pg_catalog.clock_timestamp() "
                            "FROM public.article_revision WHERE article_id = $1 AND revision = $2",
                            copy_meta_p, {}, true,
                        });
                    } else {
                        ins_rev_p = {P::i32(cmd.id), P::i64(next_rev), P::text_view(cmd.title), P::text_view(cmd.body)};
                        batch.push_back({
                            "INSERT INTO public.article_revision (article_id, revision, title, body, happened_at) "
                            "VALUES ($1, $2, $3, $4, pg_catalog.clock_timestamp())",
                            ins_rev_p, {}, true,
                        });
                    }
                    for (const auto sql : CopyRevisionMetadataSql) {
                        batch.push_back({sql, copy_meta_p, {}, true});
                    }
                    const std::size_t command_index = batch.size();
                    batch.push_back({
                        "WITH projected AS ("
                        "  UPDATE public.article a "
                        "  SET revision = $2, published_revision = $2, title = r.title, body = r.body, "
                        "      publication_count = $3, updated_at = pg_catalog.clock_timestamp() "
                        "  FROM public.article_revision r "
                        "  WHERE a.id = $1 AND r.article_id = a.id AND r.revision = $2 "
                        "  RETURNING r.article_id, r.revision, r.title, r.body"
                        ") INSERT INTO public.article_command "
                        "(actor_id, command_id, fingerprint, article_id, revision, title, body, published) "
                        "SELECT $4, $5, $6, article_id, revision, title, body, true FROM projected",
                        projection_p, {}, true,
                    });
                    batch.push_back({
                        "INSERT INTO public.comment_public_write (article_id) VALUES ($1) ON CONFLICT DO NOTHING",
                        prev_p, {}, true,
                    });
                    if (runtime.capabilities.native_v2_signing_enabled) {
                        batch.push_back({
                            "INSERT INTO public.article_revision_rights "
                            "(article_id, revision, enabled, license_type, copyright_holder, copyright_year, rights_statement, "
                            " attribution_template, copy_policy, max_excerpt_chars, allow_code_copy, show_public_badge, proof_binding_enabled) "
                            "VALUES ($1, $2, true, 'AllRightsReserved', '', EXTRACT(YEAR FROM (pg_catalog.clock_timestamp() AT TIME ZONE 'UTC'))::int, '', '', 'excerpt', 300, true, true, true) "
                            "ON CONFLICT (article_id, revision) DO NOTHING",
                            rev_rights_p, {}, true,
                        });
                    }
                    batch.push_back({
                        "WITH prev_pub AS ("
                        "  SELECT publication_id FROM public.article_publication WHERE article_id = $1"
                        "), upserted AS ("
                        "  INSERT INTO public.article_publication (article_id, revision, publication_no, published_at) "
                        "  VALUES ($1, $2, $3, $4) "
                        "  ON CONFLICT (article_id) DO UPDATE SET "
                        "  publication_id = nextval(pg_get_serial_sequence('public.article_publication', 'publication_id')), "
                        "  revision = EXCLUDED.revision, publication_no = EXCLUDED.publication_no, "
                        "  published_at = EXCLUDED.published_at "
                        "  RETURNING publication_id"
                        "), next_ev AS ("
                        "  SELECT COALESCE(MAX(event_no), 0) + 1 AS ev_no FROM public.article_publication_history WHERE article_id = $1"
                        ") INSERT INTO public.article_publication_history "
                        "(article_id, event_no, revision, publication_no, publication_id, supersedes_id, kind, reason, happened_at, actor_id, command_id) "
                        "SELECT $1, ne.ev_no, $2, $3, u.publication_id, pp.publication_id, "
                        "       CASE WHEN pp.publication_id IS NOT NULL THEN 'replace' ELSE 'publish' END, "
                        "       'author-publish', $4, $5, $6 "
                        "FROM upserted u CROSS JOIN next_ev ne LEFT JOIN prev_pub pp ON true "
                        "RETURNING publication_id, kind",
                        pub_hist_p,
                        [&pub_id, &hist_kind](const pg::PgRowView& rv) {
                            if (rv.size() >= 2 && !rv.is_null(0)) {
                                pub_id = rv.as_i64(0);
                                hist_kind = rv.as_str(1);
                            }
                        },
                        false,
                    });
                    batch.push_back({
                        "INSERT INTO public.article_publication_backdrop (article_id, publication_id, revision, baked_pack, baked_sha384) "
                        "SELECT ap.article_id, ap.publication_id, $2, b.baked_pack, b.baked_sha384 "
                        "FROM public.article_publication ap "
                        "JOIN public.article_revision_backdrop b ON b.article_id = ap.article_id AND b.revision = $2 "
                        "WHERE ap.article_id = $1 ON CONFLICT (article_id, publication_id) DO NOTHING",
                        rev_rights_p, {}, true,
                    });
                    batch.push_back({
                        "INSERT INTO public.article_publication_rights (article_id, publication_id, revision) "
                        "SELECT ap.article_id, ap.publication_id, $2 "
                        "FROM public.article_publication ap "
                        "JOIN public.article_revision_rights rr ON rr.article_id = ap.article_id AND rr.revision = $2 "
                        "WHERE ap.article_id = $1 RETURNING id",
                        rev_rights_p,
                        [&rights_snapshot_id](const pg::PgRowView& rv) {
                            if (rv.size() > 0 && !rv.is_null(0)) rights_snapshot_id = rv.as_i64(0);
                        },
                        false,
                    });
                    batch.push_back({
                        "INSERT INTO public.blog_outbox (article_id, revision, kind, processed_at) "
                        "VALUES ($1, $2, 'publish', pg_catalog.clock_timestamp()) RETURNING id",
                        rev_rights_p,
                        [&outbox_id](const pg::PgRowView& rv) {
                            if (rv.size() > 0 && !rv.is_null(0)) outbox_id = rv.as_i64(0);
                        },
                        false,
                    });
                    if (prefetch_proof) {
                        spki_sha = signer->spki_sha384();
                        key_id.assign(signer->key_id());
                        proof_key_p = {P::text_view(key_id), P::bytea_view(spki_sha), P::bytea_view(signer->spki_der())};
                        proof_rev_p = {P::i32(cmd.id), P::i64(next_rev), P::i64(cur_rev)};
                        batch.push_back({
                            "INSERT INTO public.publication_proof_key (key_id, version, algorithm, spki_sha384, public_key, not_before, not_after) "
                            "VALUES ($1, 1, 'ML_DSA_65', $2, $3, pg_catalog.clock_timestamp() - interval '1 day', pg_catalog.clock_timestamp() + interval '10 years') "
                            "ON CONFLICT (key_id) DO NOTHING",
                            proof_key_p, {}, true,
                        });
                        constexpr std::string_view kSavedProofSql =
                            "SELECT COALESCE(r.author_summary, ''), COALESCE(c.category_id, 0), "
                            "       ARRAY(SELECT t.tag_id FROM public.article_revision_tag t "
                            "       WHERE t.article_id = r.article_id AND t.revision = r.revision ORDER BY t.tag_id), "
                            "       b.baked_sha384 "
                            "FROM public.article_revision r "
                            "JOIN public.article_revision src ON src.article_id = r.article_id AND src.revision = $3 "
                            "LEFT JOIN public.article_revision_category c ON c.article_id = r.article_id AND c.revision = r.revision "
                            "LEFT JOIN public.article_revision_backdrop b ON b.article_id = r.article_id AND b.revision = r.revision "
                            "WHERE r.article_id = $1 AND r.revision = $2 "
                            "AND r.title COLLATE pg_catalog.\"C\" = src.title AND r.body COLLATE pg_catalog.\"C\" = src.body";
                        constexpr std::string_view kDirectProofSql =
                            "SELECT COALESCE(r.author_summary, ''), COALESCE(c.category_id, 0), "
                            "       ARRAY(SELECT t.tag_id FROM public.article_revision_tag t "
                            "       WHERE t.article_id = r.article_id AND t.revision = r.revision ORDER BY t.tag_id), "
                            "       b.baked_sha384 "
                            "FROM public.article_revision r "
                            "LEFT JOIN public.article_revision_category c ON c.article_id = r.article_id AND c.revision = r.revision "
                            "LEFT JOIN public.article_revision_backdrop b ON b.article_id = r.article_id AND b.revision = r.revision "
                            "WHERE r.article_id = $1 AND r.revision = $2";
                        batch.push_back({
                            publish_saved ? kSavedProofSql : kDirectProofSql,
                            std::span<const P>(proof_rev_p).first(publish_saved ? 3uz : 2uz),
                            [&](const pg::PgRowView& row) {
                                std::span<const std::uint8_t> bd_span{};
                                if (row.size() > 3 && !row.is_null(3)) {
                                    std::array<std::uint8_t, 48> bd{};
                                    if (row.is_binary(3)) {
                                        auto bv = row.as_bytes_view(3);
                                        if (bv.size() == 48) {
                                            std::memcpy(bd.data(), bv.data(), 48);
                                            prefetched_backdrop_sha = bd;
                                            bd_span = *prefetched_backdrop_sha;
                                        }
                                    } else {
                                        auto bv = row.as_bytes(3);
                                        if (bv.size() == 48) {
                                            std::memcpy(bd.data(), bv.data(), 48);
                                            prefetched_backdrop_sha = bd;
                                            bd_span = *prefetched_backdrop_sha;
                                        }
                                    }
                                }
                                prefetched_content_sha = contracts::compute_article_canonical_sha384_v4(
                                    cmd.id, next_rev, pub_ts_ms, cmd.title, cmd.body,
                                    row.as_str_view(0), row.as_i32(1), row.as_i32_array(2), bd_span);
                                prefetched_proof_found = true;
                            },
                            false,
                        });
                        if (prefetch_head) {
                            batch.push_back({
                                "SELECT seq, entry_sha384 FROM public.publication_transparency_head WHERE singleton FOR UPDATE",
                                {},
                                [&](const pg::PgRowView& rv) {
                                    if (rv.size() < 2) return;
                                    prefetched_next_seq = rv.as_i64(0) + 1;
                                    if (rv.is_binary(1)) {
                                        auto pb = rv.as_bytes_view(1);
                                        if (pb.size() == 48) std::memcpy(prefetched_prev_sha.data(), pb.data(), 48);
                                    } else {
                                        auto pb = rv.as_bytes(1);
                                        if (pb.size() == 48) std::memcpy(prefetched_prev_sha.data(), pb.data(), 48);
                                    }
                                },
                                false,
                            });
                        }
                    }
                    const auto affected = db.execute_pipeline(batch);
                    if (affected[command_index] != 1) throw std::logic_error("Publication projection and command were not written.");

                    // Materialize attached draft images & cover from pre-staged files (0 extra RTTs for text-only posts!)
                    if (media_prepared) {
                        materialize_publication_media(runtime, db, cmd.id, pub_id, next_rev, &staged);
                    }

                    // RTT 3 (proof/head + fused COMMIT with parallel 2x ML-DSA-65): total 3 PG RTTs end-to-end!
                    LockedPublicationSource locked_source{
                        cur_rev, cmd.title, cmd.body, publish_saved,
                        prefetch_proof, prefetched_proof_found,
                        prefetched_content_sha, prefetched_backdrop_sha, std::move(signer),
                        prefetch_head, prefetched_next_seq, prefetched_prev_sha,
                    };
                    record_publication_proof_v2(
                        runtime, db, cmd.id, pub_id, next_rev, next_pub_no, pub_ts_ms,
                        hist_kind, rights_snapshot_id, outbox_id, nullptr, &locked_source, &tx);

                    result = wire::Draft{cmd.id, next_rev, std::move(cmd.title), std::move(cmd.body), true};
                    mutated = true;
                });

            if (need_stage_media) {
                staged = prepare_article_revision_media_outside_tx(
                    runtime, conn, pg::DbClass::Mutation, cmd.id, cmd.expected_revision, admin.uuid, true);
                media_prepared = true;
                continue;
            }
            break;
        }

        if (mutated) {
            conn.reset();
            (void)runtime.publications.refresh_coalesced(
                runtime.pool, Publications::RefreshHint::MonotonicPublish);
        }
        return aeds_no_store(result);
    }, {RatePolicy::Command});

    router.add(Method::Post, wire::routes::Retract, [&runtime](const http::Request& req) {
        auto cmd = wire::Aeds::decode_record<wire::ArticleCommand>(
            req.require_aeds_body(wire::limits::MaxCommandFrameBytes),
            wire::limits::MaxCommandFrameBytes);
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, false);
        wire::Draft result{};

        bool found = false;
        std::int64_t cur_rev = 0;
        bool deleted = false;
        const std::array<pg::PgParam, 2> lock_p = {pg::PgParam::i32(cmd.id), pg::PgParam::uuid(admin.uuid)};
        const std::array<pg::PgPipelineItem, 1> pre = {{
            {
                "SELECT revision, deleted FROM public.article WHERE id = $1 AND owner_id = $2 FOR UPDATE",
                lock_p,
                [&](const pg::PgRowView& rv) {
                    if (rv.size() >= 2) {
                        found = true;
                        cur_rev = rv.as_i64(0);
                        deleted = rv.as_bool(1);
                    }
                },
                false,
            },
        }};
        runtime.lease.run_protected_tx_with_prelude_on(conn.get(), pre, [&](pg::PgConnection&, pg::PgTransaction& tx) {
            if (!found || deleted) throw BusinessError(Rejection::NotFound, "Article not found.");
            if (cur_rev != cmd.expected_revision) throw BusinessError(Rejection::Conflict, "Article revision changed.");
            const auto next_rev = cur_rev + 1;

            using P = pg::PgParam;
            const auto fp = crypto::Sha384::hash(std::format("retract|{}|{}", cmd.id, cmd.expected_revision));
            const std::array copy_p = {P::i32(cmd.id), P::i64(cur_rev), P::i64(next_rev)};
            const std::array projection_p = {P::i32(cmd.id), P::i64(next_rev)};
            const std::array remove_p = {P::i32(cmd.id)};
            const std::array command_p = {
                P::i32(cmd.id), P::i64(next_rev), P::uuid(admin.uuid), P::uuid(cmd.idempotency_key), P::bytea(fp),
            };
            result.id = cmd.id;
            result.revision = next_rev;
            bool wrote_cmd = false;
            const std::array<pg::PgPipelineItem, 10> pipe = {{
                {CopyRevisionWithSummarySql, copy_p, {}, true},
                {CopyRevisionCategorySql, copy_p, {}, true},
                {CopyRevisionTagsSql, copy_p, {}, true},
                {CopyRevisionRightsSql, copy_p, {}, true},
                {CopyRevisionMediaSql, copy_p, {}, true},
                {CopyRevisionCoverSql, copy_p, {}, true},
                {CopyRevisionBackdropSql, copy_p, {}, true},
                {
                    "UPDATE public.article SET revision = $2, published_revision = NULL, "
                    "updated_at = pg_catalog.clock_timestamp() WHERE id = $1",
                    projection_p, {}, true,
                },
                {"DELETE FROM public.article_publication WHERE article_id = $1", remove_p, {}, true},
                {
                    "INSERT INTO public.article_command "
                    "(actor_id, command_id, fingerprint, article_id, revision, title, body, published) "
                    "SELECT $3, $4, $5, article_id, revision, title, body, false "
                    "FROM public.article_revision WHERE article_id = $1 AND revision = $2 "
                    "RETURNING title, body",
                    command_p,
                    [&result, &wrote_cmd](const pg::PgRowView& row) {
                        wrote_cmd = true;
                        result.title = row.as_str(0);
                        result.body = row.as_str(1);
                    },
                    false,
                },
            }};
            runtime.lease.require_current();
            tx.commit_fused_discard(pipe);
            if (!wrote_cmd) {
                throw std::logic_error("Article retraction revision, projection, and command were not written.");
            }
        });

        {
            auto release_conn = std::move(conn);
        }
        (void)runtime.publications.refresh_coalesced(runtime.pool);
        return aeds_no_store(result);
    }, {RatePolicy::Command});

    router.add(Method::Post, wire::routes::Delete, [&runtime](const http::Request& req) {
        auto cmd = wire::Aeds::decode_record<wire::ArticleCommand>(
            req.require_aeds_body(wire::limits::MaxCommandFrameBytes),
            wire::limits::MaxCommandFrameBytes);
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, false);

        bool found = false;
        std::string cur_title;
        std::string cur_body;
        const std::array<pg::PgParam, 3> lock_p = {
            pg::PgParam::i32(cmd.id), pg::PgParam::uuid(admin.uuid), pg::PgParam::i64(cmd.expected_revision),
        };
        const std::array<pg::PgPipelineItem, 1> pre = {{
            {
                "SELECT title, body FROM public.article WHERE id = $1 AND owner_id = $2 AND revision = $3 FOR UPDATE",
                lock_p,
                [&](const pg::PgRowView& rv) {
                    if (rv.size() >= 2) {
                        found = true;
                        cur_title = rv.as_str(0);
                        cur_body = rv.as_str(1);
                    }
                },
                false,
            },
        }};
        runtime.lease.run_protected_tx_with_prelude_on(conn.get(), pre, [&](pg::PgConnection&, pg::PgTransaction& tx) {
            if (!found) throw BusinessError(Rejection::Conflict, "Article not found or revision changed.");
            const std::int64_t next_rev = cmd.expected_revision + 1;
            const std::array<pg::PgParam, 4> ins_p = {
                pg::PgParam::i32(cmd.id), pg::PgParam::i64(next_rev),
                pg::PgParam::text_view(cur_title), pg::PgParam::text_view(cur_body),
            };
            const std::array<pg::PgParam, 2> upd_p = {pg::PgParam::i64(next_rev), pg::PgParam::i32(cmd.id)};
            const std::array<pg::PgParam, 1> del_p = {pg::PgParam::i32(cmd.id)};
            const std::array<pg::PgPipelineItem, 3> pipe = {{
                {"INSERT INTO public.article_revision (article_id, revision, title, body, happened_at) "
                 "VALUES ($1, $2, $3, $4, pg_catalog.clock_timestamp())",
                 ins_p, {}, true},
                {"UPDATE public.article SET revision = $1, published_revision = NULL, deleted = true, "
                 "updated_at = pg_catalog.clock_timestamp() WHERE id = $2",
                 upd_p, {}, true},
                {"DELETE FROM public.article_publication WHERE article_id = $1",
                 del_p, {}, true},
            }};
            runtime.lease.require_current();
            tx.commit_fused_discard(pipe);
        });

        {
            auto release_conn = std::move(conn);
        }
        (void)runtime.publications.refresh_coalesced(runtime.pool);
        return http::Response::aeds_empty_success();
    }, {RatePolicy::Command});

    router.add(Method::Post, wire::routes::Restore, [&runtime](const http::Request& req) {
        auto cmd = wire::Aeds::decode_record<wire::ArticleCommand>(
            req.require_aeds_body(wire::limits::MaxCommandFrameBytes),
            wire::limits::MaxCommandFrameBytes);
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, false);
        wire::Draft result{};

        bool found = false;
        std::string cur_title;
        std::string cur_body;
        const std::array<pg::PgParam, 3> lock_p = {
            pg::PgParam::i32(cmd.id), pg::PgParam::uuid(admin.uuid), pg::PgParam::i64(cmd.expected_revision),
        };
        const std::array<pg::PgPipelineItem, 1> pre = {{
            {
                "SELECT title, body FROM public.article WHERE id = $1 AND owner_id = $2 AND revision = $3 AND deleted FOR UPDATE",
                lock_p,
                [&](const pg::PgRowView& rv) {
                    if (rv.size() >= 2) {
                        found = true;
                        cur_title = rv.as_str(0);
                        cur_body = rv.as_str(1);
                    }
                },
                false,
            },
        }};
        runtime.lease.run_protected_tx_with_prelude_on(conn.get(), pre, [&](pg::PgConnection&, pg::PgTransaction& tx) {
            if (!found) throw BusinessError(Rejection::Conflict, "Deleted article not found or revision changed.");
            const std::int64_t next_rev = cmd.expected_revision + 1;
            const std::array<pg::PgParam, 4> ins_p = {
                pg::PgParam::i32(cmd.id), pg::PgParam::i64(next_rev),
                pg::PgParam::text_view(cur_title), pg::PgParam::text_view(cur_body),
            };
            const std::array<pg::PgParam, 2> upd_p = {pg::PgParam::i64(next_rev), pg::PgParam::i32(cmd.id)};
            const std::array<pg::PgPipelineItem, 2> pipe = {{
                {"INSERT INTO public.article_revision (article_id, revision, title, body, happened_at) "
                 "VALUES ($1, $2, $3, $4, pg_catalog.clock_timestamp())",
                 ins_p, {}, true},
                {"UPDATE public.article SET revision = $1, deleted = false, updated_at = pg_catalog.clock_timestamp() WHERE id = $2",
                 upd_p, {}, true},
            }};
            runtime.lease.require_current();
            tx.commit_fused_discard(pipe);
            result = wire::Draft{cmd.id, next_rev, std::move(cur_title), std::move(cur_body), false};
        });

        return aeds_no_store(result);
    }, {RatePolicy::Command});

    // =========================================================================
    // B. AUTHORING: Taxonomy, Rights, Summary, Schedule, History, Workspace, Exports
    // =========================================================================
    router.add(Method::Get, wire::routes::DraftTaxonomy, [&runtime](const http::Request& req) {
        std::int32_t id = req.route_i32("id").value_or(0);
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        wire::DraftTaxonomy dt;
        dt.id = id;
        const auto row_count = conn.get().query_each_args(R"SQL(
            SELECT a.revision, c.category_id,
                   ARRAY(SELECT t.tag_id
                         FROM public.article_revision_tag t
                         WHERE t.article_id = a.id AND t.revision = a.revision
                         ORDER BY t.tag_id)
            FROM public.article a
            LEFT JOIN public.article_revision_category c
              ON c.article_id = a.id AND c.revision = a.revision
            WHERE a.id = $1 AND a.owner_id = $2
        )SQL", [&](const pg::PgRowView& row) {
            dt.revision = row.as_i64(0);
            dt.category_id = row.as_i32(1);
            dt.tag_ids = row.as_i32_array(2);
        }, id, admin.uuid);
        if (row_count == 0) throw BusinessError(Rejection::NotFound, "Draft not found.");
        return aeds_no_store(dt);
    }, {RatePolicy::Query});

    router.add(Method::Post, wire::routes::TaxonomyAssignment, [&runtime](const http::Request& req) {
        auto cmd = wire::Aeds::decode_record<wire::TaxonomyAssignment>(
            req.require_aeds_body(wire::limits::TaxonomyAssignmentFrameBytes),
            wire::limits::TaxonomyAssignmentFrameBytes);
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, false);
        wire::DraftTaxonomy out{};

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            // Start the copy statement's snapshot after acquiring the article lock.
            auto revision = db.scalar_args(
                "SELECT revision FROM public.article WHERE id = $1 AND owner_id = $2 AND NOT deleted FOR UPDATE",
                cmd.id, admin.uuid);
            if (!revision) throw BusinessError(Rejection::NotFound, "Draft not found.");
            const std::int64_t cur_rev = revision->as_i64();
            if (cur_rev != cmd.expected_revision) throw BusinessError(Rejection::Conflict, "Draft revision changed.");
            const std::int64_t next_rev = cur_rev + 1;

            using P = pg::PgParam;
            const std::array copy_p = {P::i32(cmd.id), P::i64(cur_rev), P::i64(next_rev)};
            const std::array projection_p = {P::i32(cmd.id), P::i64(next_rev)};
            std::array<pg::PgPipelineItem, 8> pipe;
            std::size_t pipe_size = 0;
            pipe[pipe_size++] = {CopyRevisionWithSummarySql, copy_p, {}, true};
            for (const auto sql : {CopyRevisionRightsSql, CopyRevisionMediaSql, CopyRevisionCoverSql, CopyRevisionBackdropSql}) {
                pipe[pipe_size++] = {sql, copy_p, {}, true};
            }

            std::array<P, 3> category_p{};
            if (cmd.category_id > 0) {
                category_p = {P::i32(cmd.id), P::i64(next_rev), P::i32(cmd.category_id)};
                pipe[pipe_size++] = {
                    "INSERT INTO public.article_revision_category (article_id, revision, category_id) VALUES ($1, $2, $3)",
                    category_p, {}, true,
                };
            }
            std::array<P, 3> tags_p{};
            if (!cmd.tag_ids.empty()) {
                tags_p = {P::i32(cmd.id), P::i64(next_rev), P::i32_array(cmd.tag_ids)};
                pipe[pipe_size++] = {
                    "INSERT INTO public.article_revision_tag (article_id, revision, tag_id) "
                    "SELECT $1, $2, tid FROM unnest($3::int4[]) AS tid ON CONFLICT DO NOTHING",
                    tags_p, {}, true,
                };
            }
            pipe[pipe_size++] = {
                "UPDATE public.article SET revision = $2, updated_at = pg_catalog.clock_timestamp() WHERE id = $1",
                projection_p, {}, true,
            };
            const auto affected = db.execute_pipeline(std::span{pipe}.first(pipe_size));
            if (affected.front() != 1 || affected.back() != 1) {
                throw std::logic_error("Draft taxonomy revision and projection were not written.");
            }
            out = wire::DraftTaxonomy{cmd.id, next_rev, cmd.category_id, std::move(cmd.tag_ids)};
        });

        return aeds_no_store(out);
    }, {RatePolicy::Command});

    router.add(Method::Get, wire::routes::DraftRights, [&runtime](const http::Request& req) {
        std::int32_t id = req.route_i32("id").value_or(0);
        return draft_metadata(runtime, req,
            "SELECT a.revision, r.enabled, r.license_type, r.copyright_holder, r.copyright_year, "
            "r.rights_statement, r.attribution_template, r.copy_policy, r.max_excerpt_chars, "
            "r.allow_code_copy, r.show_public_badge, r.proof_binding_enabled "
            "FROM public.article a LEFT JOIN public.article_revision_rights r "
            "ON r.article_id = a.id AND r.revision = a.revision WHERE a.id = $1 AND a.owner_id = $2",
            [id](const Uuid& owner) { return std::array{pg::PgParam::i32(id), pg::PgParam::uuid(owner)}; },
            [id](const pg::PgRowView& row) {
                wire::ArticleRightsPolicy pol{};
                pol.id = id;
                pol.revision = row.as_i64(0);
                if (row.is_null(1)) return pol;
                pol.present = true;
                pol.enabled = row.as_bool(1);
                pol.license_type = row.as_str(2);
                pol.copyright_holder = row.as_str(3);
                pol.copyright_year = row.as_i32(4);
                pol.rights_statement = row.as_str(5);
                pol.attribution_template = row.as_str(6);
                pol.copy_policy = row.as_str(7);
                pol.max_excerpt_chars = row.as_i32(8);
                pol.allow_code_copy = row.as_bool(9);
                pol.show_public_badge = row.as_bool(10);
                pol.proof_binding_enabled = row.as_bool(11);
                return pol;
            },
            [](const wire::ArticleRightsPolicy& policy) { return aeds_no_store(policy); });
    }, {.rate_policy = RatePolicy::Query, .cancellable_deferred = true});

    router.add(Method::Post, wire::routes::DraftRightsCommand, [&runtime](const http::Request& req) {
        auto cmd = wire::Aeds::decode_record<wire::ArticleRightsCommand>(
            req.require_aeds_body(wire::limits::MaxArticleRightsFrameBytes),
            wire::limits::MaxArticleRightsFrameBytes);
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, false);
        wire::ArticleRightsPolicy out{};

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            auto revision = db.scalar_args(
                "SELECT revision FROM public.article WHERE id = $1 AND owner_id = $2 AND NOT deleted FOR UPDATE",
                cmd.id, admin.uuid);
            if (!revision) throw BusinessError(Rejection::NotFound, "Draft not found.");
            const auto cur_rev = revision->as_i64();
            if (cur_rev != cmd.expected_revision) throw BusinessError(Rejection::Conflict, "Draft revision changed.");
            const auto next_rev = cur_rev + 1;

            using P = pg::PgParam;
            const std::array copy_p = {P::i32(cmd.id), P::i64(cur_rev), P::i64(next_rev)};
            const std::array projection_p = {P::i32(cmd.id), P::i64(next_rev)};
            const std::array rights_p = {
                P::i32(cmd.id), P::i64(next_rev), P::boolean(cmd.enabled), P::text(cmd.license_type),
                P::text(cmd.copyright_holder), P::i32(cmd.copyright_year), P::text(cmd.rights_statement),
                P::text(cmd.attribution_template), P::text(cmd.copy_policy), P::i32(cmd.max_excerpt_chars),
                P::boolean(cmd.allow_code_copy), P::boolean(cmd.show_public_badge), P::boolean(cmd.proof_binding_enabled),
            };
            const std::array<pg::PgPipelineItem, 8> pipe = {{
                {CopyRevisionWithSummarySql, copy_p, {}, true},
                {CopyRevisionCategorySql, copy_p, {}, true},
                {CopyRevisionTagsSql, copy_p, {}, true},
                {CopyRevisionMediaSql, copy_p, {}, true},
                {CopyRevisionCoverSql, copy_p, {}, true},
                {CopyRevisionBackdropSql, copy_p, {}, true},
                {
                    "INSERT INTO public.article_revision_rights "
                    "(article_id, revision, enabled, license_type, copyright_holder, copyright_year, rights_statement, "
                    " attribution_template, copy_policy, max_excerpt_chars, allow_code_copy, show_public_badge, proof_binding_enabled) "
                    "VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10, $11, $12, $13)",
                    rights_p, {}, true,
                },
                {
                    "UPDATE public.article SET revision = $2, updated_at = pg_catalog.clock_timestamp() WHERE id = $1",
                    projection_p, {}, true,
                },
            }};
            const auto affected = db.execute_pipeline(pipe);
            if (affected.front() != 1 || affected.back() != 1) {
                throw std::logic_error("Draft rights revision and projection were not written.");
            }

            out = wire::ArticleRightsPolicy{
                cmd.id, next_rev, true, cmd.enabled, std::move(cmd.license_type), std::move(cmd.copyright_holder), cmd.copyright_year,
                std::move(cmd.rights_statement), std::move(cmd.attribution_template), std::move(cmd.copy_policy), cmd.max_excerpt_chars,
                cmd.allow_code_copy, cmd.show_public_badge, cmd.proof_binding_enabled,
            };
        });

        return aeds_no_store(out);
    }, {RatePolicy::Command});

    router.add(Method::Get, wire::routes::ArticleSummary, [&runtime](const http::Request& req) {
        std::int32_t id = req.route_i32("id").value_or(0);
        if (id <= 0) throw BusinessError(Rejection::NotFound, "Article not found.");
        auto rev_q = req.query_bounded("revision", 19);
        auto src_q = req.query_bounded("sourceRevision", 19);
        std::optional<std::int64_t> req_rev = rev_q ? parse_int<std::int64_t>(*rev_q, true) : std::nullopt;
        std::optional<std::int64_t> src_rev = src_q ? parse_int<std::int64_t>(*src_q, true) : std::nullopt;
        if ((rev_q && (!req_rev || *req_rev <= 0)) || (src_q && (!src_rev || *src_rev <= 0))) {
            throw BusinessError(Rejection::Invalid, "Invalid article summary revision.");
        }

        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        auto arows = conn.get().query_args("SELECT revision FROM public.article WHERE id = $1 AND owner_id = $2", id, admin.uuid);
        if (arows.empty()) throw BusinessError(Rejection::NotFound, "Article not found.");
        std::int64_t cur_rev = arows[0][0].as_i64();
        if (req_rev && *req_rev != cur_rev) throw BusinessError(Rejection::Conflict, "Draft revision changed.");
        std::int64_t target_rev = src_rev.value_or(req_rev.value_or(cur_rev));
        if (src_rev && *src_rev >= req_rev.value_or(cur_rev)) {
            throw BusinessError(Rejection::Invalid, "Invalid source revision.");
        }
        auto rows = conn.get().query_args("SELECT COALESCE(author_summary, '') FROM public.article_revision WHERE article_id = $1 AND revision = $2",
            id, target_rev);
        if (rows.empty()) throw BusinessError(Rejection::NotFound, "Revision not found.");
        auto w = wire::Writer::for_aeds_frame();
        w.i32(id);
        w.i64(target_rev);
        w.text(rows[0][0].as_str(), wire::limits::ArticleSummaryReadBytes);
        auto resp = http::Response::aeds_owned(wire::Aeds::seal_writer(std::move(w), wire::FrameType::ArticleSummary));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Query});

    router.add(Method::Post, wire::routes::ArticleSummarySave, [&runtime](const http::Request& req) {
        wire::Reader r(wire::Aeds::decode(
            req.require_aeds_body(wire::limits::MaxArticleSummaryCommandFrameBytes),
            wire::FrameType::ArticleSummaryCommand));
        std::int32_t id = r.i32();
        std::int64_t expected_rev = r.i64();
        Uuid req_id = r.uuid();
        std::string summary = r.text(wire::limits::ArticleSummaryEditBytes);
        r.finish();
        (void)req_id;

        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, false);
        wire::Draft draft{};

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            auto revision = db.scalar_args(
                "SELECT revision FROM public.article WHERE id = $1 AND owner_id = $2 AND NOT deleted FOR UPDATE",
                id, admin.uuid);
            if (!revision) throw BusinessError(Rejection::NotFound, "Draft not found.");
            const auto cur_rev = revision->as_i64();
            if (cur_rev != expected_rev) throw BusinessError(Rejection::Conflict, "Draft revision changed.");
            const auto next_rev = cur_rev + 1;

            using P = pg::PgParam;
            const std::array copy_p = {P::i32(id), P::i64(cur_rev), P::i64(next_rev)};
            const std::array summary_p = {
                P::i32(id), P::i64(cur_rev), P::i64(next_rev),
                summary.empty() ? P::null(pg::oid::Text) : P::text(summary),
            };
            const std::array projection_p = {P::i32(id), P::i64(next_rev)};
            draft.id = id;
            draft.revision = next_rev;
            const std::array<pg::PgPipelineItem, 8> pipe = {{
                {
                    "INSERT INTO public.article_revision (article_id, revision, title, body, happened_at, author_summary) "
                    "SELECT id, $3, title, body, pg_catalog.clock_timestamp(), $4 "
                    "FROM public.article WHERE id = $1 AND revision = $2",
                    summary_p, {}, true,
                },
                {CopyRevisionCategorySql, copy_p, {}, true},
                {CopyRevisionTagsSql, copy_p, {}, true},
                {CopyRevisionRightsSql, copy_p, {}, true},
                {CopyRevisionMediaSql, copy_p, {}, true},
                {CopyRevisionCoverSql, copy_p, {}, true},
                {CopyRevisionBackdropSql, copy_p, {}, true},
                {
                    "UPDATE public.article SET revision = $2, updated_at = pg_catalog.clock_timestamp() WHERE id = $1 "
                    "RETURNING title, body, (published_revision IS NOT NULL)",
                    projection_p,
                    [&draft](const pg::PgRowView& row) {
                        draft.title = row.as_str(0);
                        draft.body = row.as_str(1);
                        draft.published = row.as_bool(2);
                    },
                    false,
                },
            }};
            const auto affected = db.execute_pipeline(pipe);
            if (affected.front() != 1 || affected.back() != 1) {
                throw std::logic_error("Draft summary revision and projection were not written.");
            }
        });

        return aeds_no_store(draft);
    }, {RatePolicy::Command});

    router.add(Method::Get, wire::routes::DraftBackdrop, [&runtime](const http::Request& req) {
        std::int32_t id = req.route_i32("id").value_or(0);
        if (id <= 0) throw BusinessError(Rejection::NotFound, "Draft not found.");
        auto rev_q = req.query_bounded("revision", 19);
        std::optional<std::int64_t> req_rev = rev_q ? parse_int<std::int64_t>(*rev_q, true) : std::nullopt;
        if (rev_q && (!req_rev || *req_rev <= 0)) {
            throw BusinessError(Rejection::Invalid, "Invalid backdrop revision.");
        }
        return draft_metadata(runtime, req,
            "SELECT a.revision, b.schema_version, b.source_json::text, b.baked_pack "
            "FROM public.article a LEFT JOIN public.article_revision_backdrop b "
            "ON b.article_id = a.id AND b.revision = COALESCE(NULLIF($3, 0), a.revision) "
            "AND b.revision <= a.revision WHERE a.id = $1 AND a.owner_id = $2",
            [id, req_rev](const Uuid& owner) {
                return std::array{pg::PgParam::i32(id), pg::PgParam::uuid(owner), pg::PgParam::i64(req_rev.value_or(0))};
            },
            [id](const pg::PgRowView& row) {
                contracts::ArticleBackdropRecord rec{};
                rec.article_id = id;
                rec.revision = row.as_i64(0);
                if (!row.is_null(1)) {
                    rec.enabled = true;
                    rec.schema_version = row.as_i32(1);
                    rec.source_json = row.as_str(2);
                    rec.baked_pack = row.as_bytes(3);
                }
                return rec;
            },
            [req_rev](contracts::ArticleBackdropRecord& rec) {
                if (req_rev && *req_rev > rec.revision) throw BusinessError(Rejection::NotFound, "Revision not found.");
                if (req_rev) rec.revision = *req_rev;
                auto resp = http::Response::aeds_owned(contracts::encode_article_backdrop_frame(rec));
                resp.set_no_store();
                return resp;
            });
    }, {.rate_policy = RatePolicy::Query, .cancellable_deferred = true});

    router.add(Method::Post, wire::routes::ArticleBackdropSave, [&runtime](const http::Request& req) {
        auto raw = req.require_aeds_body(wire::limits::MaxArticleBackdropCommandFrameBytes);
        auto cmd = contracts::decode_article_backdrop_command_frame(raw);
        if (cmd.enabled) {
            auto parsed = json::parse(cmd.source_json);
            if (!parsed || !parsed->is_object()) {
                throw BusinessError(Rejection::Invalid, "Article backdrop source must be a JSON object.");
            }
        }
        const auto fp = crypto::Sha384::hash(raw);
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, false);
        wire::Draft draft{};

        bool found_existing = false;
        std::vector<std::uint8_t> existing_fp;
        wire::Draft existing_draft{};
        bool found_article = false;
        std::int64_t cur_rev = 0;
        std::string art_title;
        std::string art_body;
        bool art_published = false;

        const std::array<pg::PgParam, 2> idemp_p = {
            pg::PgParam::uuid(admin.uuid), pg::PgParam::uuid(cmd.command_id),
        };
        const std::array<pg::PgParam, 2> art_p = {
            pg::PgParam::i32(cmd.article_id), pg::PgParam::uuid(admin.uuid),
        };
        const std::array<pg::PgPipelineItem, 2> prelude = {{
            {
                "SELECT fingerprint, article_id, revision, title, body, published "
                "FROM public.article_command WHERE actor_id = $1 AND command_id = $2",
                idemp_p,
                [&](const pg::PgRowView& rv) {
                    if (rv.size() >= 6) {
                        found_existing = true;
                        existing_fp = rv.as_bytes(0);
                        existing_draft = wire::Draft{
                            rv.as_i32(1), rv.as_i64(2), rv.as_str(3), rv.as_str(4), rv.as_bool(5),
                        };
                    }
                },
                false,
            },
            {
                "SELECT revision, title, body, (published_revision IS NOT NULL) FROM public.article "
                "WHERE id = $1 AND owner_id = $2 AND NOT deleted FOR UPDATE",
                art_p,
                [&](const pg::PgRowView& rv) {
                    if (rv.size() >= 4) {
                        found_article = true;
                        cur_rev = rv.as_i64(0);
                        art_title = rv.as_str(1);
                        art_body = rv.as_str(2);
                        art_published = rv.as_bool(3);
                    }
                },
                false,
            },
        }};

        // Collapse 10 sequential PG RTTs into 2 RTTs and skip redundant copy+delete of article_revision_backdrop.
        runtime.lease.run_protected_tx_with_prelude_on(conn.get(), prelude, [&](pg::PgConnection&, pg::PgTransaction& tx) {
            if (found_existing) {
                if (!crypto::fixed_time_equals(existing_fp, fp)) {
                    throw BusinessError(Rejection::Conflict, "Command ID reused with different backdrop payload.");
                }
                draft = std::move(existing_draft);
                return;
            }
            if (!found_article) throw BusinessError(Rejection::NotFound, "Draft not found.");
            if (cur_rev != cmd.expected_revision) throw BusinessError(Rejection::Conflict, "Draft revision changed.");
            const std::int64_t next_rev = cur_rev + 1;

            using P = pg::PgParam;
            const std::array<P, 3> copy_p = {
                P::i32(cmd.article_id), P::i64(cur_rev), P::i64(next_rev),
            };
            std::array<std::uint8_t, 48> pack_sha{};
            std::array<P, 6> bd_p{};
            const std::array<P, 8> fin_p = {
                P::i32(cmd.article_id), P::i64(next_rev), P::uuid(admin.uuid), P::uuid(cmd.command_id),
                P::bytea_view(fp), P::text_view(art_title), P::text_view(art_body), P::boolean(art_published),
            };
            std::array<pg::PgPipelineItem, 8> save_pipe{};
            std::size_t nsave = 0;
            save_pipe[nsave++] = {CopyRevisionWithSummarySql, copy_p, {}, true};
            save_pipe[nsave++] = {CopyRevisionCategorySql, copy_p, {}, true};
            save_pipe[nsave++] = {CopyRevisionTagsSql, copy_p, {}, true};
            save_pipe[nsave++] = {CopyRevisionRightsSql, copy_p, {}, true};
            save_pipe[nsave++] = {CopyRevisionMediaSql, copy_p, {}, true};
            save_pipe[nsave++] = {CopyRevisionCoverSql, copy_p, {}, true};
            if (cmd.enabled) {
                pack_sha = crypto::Sha384::hash(cmd.baked_pack);
                bd_p = {
                    P::i32(cmd.article_id), P::i64(next_rev), P::i32(cmd.schema_version),
                    P::text_view(cmd.source_json), P::bytea_view(cmd.baked_pack), P::bytea_view(pack_sha),
                };
                save_pipe[nsave++] = {
                    "INSERT INTO public.article_revision_backdrop "
                    "(article_id, revision, schema_version, source_json, baked_pack, baked_sha384) "
                    "VALUES ($1, $2, $3, $4::jsonb, $5, $6)",
                    bd_p, {}, true,
                };
            }
            save_pipe[nsave++] = {
                "WITH upd AS ("
                "  UPDATE public.article SET revision = $2, updated_at = pg_catalog.clock_timestamp() WHERE id = $1"
                ") INSERT INTO public.article_command "
                "(actor_id, command_id, fingerprint, article_id, revision, title, body, published) "
                "VALUES ($3, $4, $5, $1, $2, $6, $7, $8)",
                fin_p, {}, true,
            };
            runtime.lease.require_current();
            tx.commit_fused_discard(std::span<const pg::PgPipelineItem>(save_pipe.data(), nsave));
            draft = wire::Draft{cmd.article_id, next_rev, std::move(art_title), std::move(art_body), art_published};
        });
        return aeds_no_store(draft);
    }, {RatePolicy::Command});

    router.add(Method::Get, wire::routes::DraftSchedule, [&runtime](const http::Request& req) {
        std::int32_t id = req.route_i32("id").value_or(0);
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        auto rows = conn.get().query_args("SELECT a.revision, COALESCE(a.published_revision, 0), s.due_at "
            "FROM public.article a "
            "LEFT JOIN public.article_schedule s ON s.article_id = a.id "
            "WHERE a.id = $1 AND a.owner_id = $2",
            id, admin.uuid);
        if (rows.empty()) throw BusinessError(Rejection::NotFound, "Draft not found.");
        wire::ArticleSchedule sch;
        sch.id = id;
        sch.revision = rows[0][0].as_i64();
        sch.published_revision = rows[0][1].as_i64();
        sch.due_unix_ms = rows[0][2].is_null ? 0 : rows[0][2].as_unix_ms();
        return aeds_no_store(sch);
    }, {RatePolicy::Query});

    router.add(Method::Get, wire::routes::AuthorArticles, [&runtime](const http::Request& req) {
        return handle_author_article_page_query(runtime, req, true);
    }, {RatePolicy::Query});

    router.add(Method::Get, wire::routes::DraftRevisionHistory, [&runtime](const http::Request& req) {
        std::int32_t id = req.route_i32("id").value_or(0);
        if (id <= 0) throw BusinessError(Rejection::NotFound, "Article not found.");
        auto rev_q = req.query_bounded("revision", 19);
        auto cur_q = req.query_bounded("cursor", 64);

        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        auto arows = conn.get().query_args("SELECT revision, COALESCE(published_revision, 0) FROM public.article WHERE id = $1 AND owner_id = $2",
            id, admin.uuid);
        if (arows.empty()) throw BusinessError(Rejection::NotFound, "Article not found.");
        const std::int64_t cur_rev = arows[0][0].as_i64();
        const std::int64_t pub_rev = arows[0][1].as_i64();
        std::int64_t base_rev = cur_rev;
        if (rev_q && !rev_q->empty()) {
            auto parsed = parse_int<std::int64_t>(*rev_q, true);
            if (!parsed || *parsed <= 0 || *parsed > cur_rev) throw BusinessError(Rejection::Conflict, "Draft revision mismatch.");
            base_rev = *parsed;
        }
        std::int64_t upper_rev = base_rev + 1;
        if (cur_q && !cur_q->empty()) {
            if (cur_q->size() == wire::limits::RevisionHistoryCursorChars) {
                auto raw = base64url_decode(*cur_q);
                if (!raw || raw->size() != 40) throw BusinessError(Rejection::Invalid, "Invalid revision history cursor.");
                std::int64_t before_v = read_i64_le(raw->data());
                std::array<std::uint8_t, 20> mac_in{};
                write_i32_le(mac_in.data(), id);
                write_i64_le(mac_in.data() + 4, base_rev);
                write_i64_le(mac_in.data() + 12, before_v);
                auto exp = crypto::hmac_sha384(runtime.cursor_key, mac_in);
                if (before_v <= 0 || !crypto::fixed_time_equals(std::span<const std::uint8_t>(raw->data() + 8, 32), std::span<const std::uint8_t>(exp.data(), 32))) {
                    throw BusinessError(Rejection::Invalid, "Invalid revision history cursor.");
                }
                upper_rev = before_v;
            } else {
                auto parsed = parse_int<std::int64_t>(*cur_q, true);
                if (!parsed || *parsed <= 0) throw BusinessError(Rejection::Invalid, "Invalid revision history cursor.");
                upper_rev = *parsed;
            }
        }
        auto rrows = conn.get().query_args("SELECT r.revision, r.title, r.happened_at, COALESCE(rb.source_revision, 0), COALESCE(rb.reason, '') "
            "FROM public.article_revision r "
            "LEFT JOIN public.article_rollback rb ON rb.article_id = r.article_id AND rb.revision = r.revision "
            "WHERE r.article_id = $1 AND r.revision < $2 "
            "ORDER BY r.revision DESC LIMIT 21",
            id, upper_rev);
        const bool has_more = rrows.row_count() > wire::limits::RevisionHistoryPageSize;
        const std::size_t cnt = std::min<std::size_t>(wire::limits::RevisionHistoryPageSize, rrows.row_count());
        std::string next_cursor;
        if (has_more && cnt > 0) {
            std::int64_t last_rev = rrows[cnt - 1][0].as_i64();
            std::array<std::uint8_t, 40> raw{};
            write_i64_le(raw.data(), last_rev);
            std::array<std::uint8_t, 20> mac_in{};
            write_i32_le(mac_in.data(), id);
            write_i64_le(mac_in.data() + 4, base_rev);
            write_i64_le(mac_in.data() + 12, last_rev);
            auto mac = crypto::hmac_sha384(runtime.cursor_key, mac_in);
            std::memcpy(raw.data() + 8, mac.data(), 32);
            next_cursor = base64url_encode(raw); // 40B -> exact 54 base64url chars
        }
        auto w = wire::Writer::for_aeds_frame();
        w.i32(id);
        w.i64(base_rev);
        w.i64(std::min(pub_rev, base_rev));
        w.text(next_cursor, wire::limits::RevisionHistoryCursorChars);
        w.i32(static_cast<std::int32_t>(cnt));
        for (std::size_t i = 0; i < cnt; ++i) {
            const auto& r = rrows[i];
            std::int64_t rnum = r[0].as_i64();
            std::int64_t srev = r[3].as_i64();
            std::string reason = r[4].as_str();
            if (srev > 0 && (srev >= rnum - 1 || reason.size() < 8)) {
                srev = 0;
                reason.clear();
            }
            w.i64(rnum);
            w.text(r[1].as_str(), wire::limits::TitleBytes);
            w.i64(r[2].as_unix_ms());
            w.i64(srev);
            w.text(reason, wire::limits::RollbackReasonBytes);
        }
        auto resp = http::Response::aeds_owned(wire::Aeds::seal_writer(std::move(w), wire::FrameType::RevisionHistory));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Query});

    router.add(Method::Get, wire::routes::DraftRevisionComparison, [&runtime](const http::Request& req) {
        std::int32_t id = req.route_i32("id").value_or(0);
        auto src_sv = req.route_param("sourceRevision");
        auto src_rev = src_sv ? parse_int<std::int64_t>(*src_sv, true) : std::nullopt;
        if (id <= 0 || !src_rev || *src_rev <= 0) throw BusinessError(Rejection::Invalid, "Invalid revision coordinate.");
        auto rev_q = req.query_bounded("revision", 19);
        auto map_q = req.query_bounded("map", 32).value_or("");

        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        if (map_q == "metadata") {
            const std::optional<std::int64_t> expected_revision = (rev_q && !rev_q->empty())
                ? std::optional{parse_int<std::int64_t>(*rev_q, true).value_or(0)}
                : std::nullopt;
            auto rows = conn.get().query_args(R"SQL(
                SELECT a.revision, src.revision IS NOT NULL,
                       COALESCE(ar.author_summary, ''), c.id, c.name, cov.asset_id::text,
                       tags.ids, tags.names
                FROM public.article a
                LEFT JOIN public.article_revision src
                  ON src.article_id = a.id AND src.revision = $3 AND src.revision < a.revision
                LEFT JOIN LATERAL (VALUES (0, a.revision), (1, src.revision)) AS side(ordinal, revision)
                  ON src.revision IS NOT NULL AND ($4 IS NULL OR a.revision = $4)
                LEFT JOIN public.article_revision ar ON ar.article_id = a.id AND ar.revision = side.revision
                LEFT JOIN public.article_revision_category arc ON arc.article_id = a.id AND arc.revision = side.revision
                LEFT JOIN public.category c ON c.id = arc.category_id
                LEFT JOIN public.article_revision_cover cov ON cov.article_id = a.id AND cov.revision = side.revision
                LEFT JOIN LATERAL (
                    SELECT array_agg(id ORDER BY id) AS ids, array_agg(name ORDER BY id) AS names
                    FROM (
                        SELECT t.id, t.name
                        FROM public.article_revision_tag rt
                        JOIN public.tag t ON t.id = rt.tag_id
                        WHERE rt.article_id = a.id AND rt.revision = side.revision
                        ORDER BY t.id ASC LIMIT 32
                    ) selected_tags
                ) tags ON side.revision IS NOT NULL
                WHERE a.id = $1 AND a.owner_id = $2
                ORDER BY side.ordinal
            )SQL", id, admin.uuid, *src_rev,
                expected_revision ? pg::PgParam::i64(*expected_revision) : pg::PgParam::null(pg::oid::Int8));
            { auto rel = std::move(conn); }
            if (rows.empty()) throw BusinessError(Rejection::NotFound, "Article not found.");
            const std::int64_t cur_rev = rows[0][0].as_i64();
            if (expected_revision && cur_rev != *expected_revision) {
                throw BusinessError(Rejection::Conflict, "Draft revision changed.");
            }
            if (*src_rev >= cur_rev) throw BusinessError(Rejection::Invalid, "Source revision must be older than current revision.");
            if (!rows[0][1].as_bool()) throw BusinessError(Rejection::NotFound, "Source revision not found.");
            if (rows.row_count() != 2) throw std::logic_error("Invalid revision metadata comparison rows.");

            auto w = wire::Writer::for_aeds_frame();
            w.i32(id).i64(cur_rev).i64(*src_rev);
            for (const auto& row : rows.rows) {
                w.text(row[2].as_str_view(), wire::limits::ArticleSummaryReadBytes);
                if (row[3].is_null) {
                    w.i32(0);
                } else {
                    w.i32(row[3].as_i32()).text(row[4].as_str_view(), wire::limits::TaxonomyNameBytes);
                }
                const auto tag_ids = row[6].as_i32_array();
                const auto tag_names = row[7].as_text_array();
                if (tag_ids.size() != tag_names.size()) throw std::logic_error("Invalid revision metadata comparison tags.");
                w.i32(static_cast<std::int32_t>(tag_ids.size()));
                for (std::size_t i = 0; i < tag_ids.size(); ++i) {
                    w.i32(tag_ids[i]).text(tag_names[i], wire::limits::TaxonomyNameBytes);
                }
            }

            auto resp = http::Response::aeds_owned(wire::Aeds::seal_writer(std::move(w), wire::FrameType::RevisionMetadataComparison));
            resp.set_no_store();
            resp.set_header(wire::headers::ArticleCover, rows[0][5].is_null ? "none" : rows[0][5].as_str_view());
            resp.set_header(wire::headers::SourceArticleCover, rows[1][5].is_null ? "none" : rows[1][5].as_str_view());
            return resp;
        }
        auto arows = conn.get().query_args("SELECT revision, title, body FROM public.article WHERE id = $1 AND owner_id = $2",
            id, admin.uuid);
        if (arows.empty()) throw BusinessError(Rejection::NotFound, "Article not found.");
        std::int64_t cur_rev = arows[0][0].as_i64();
        if (rev_q && !rev_q->empty()) {
            auto rv = parse_int<std::int64_t>(*rev_q, true);
            if (!rv || *rv != cur_rev) throw BusinessError(Rejection::Conflict, "Draft revision changed.");
        }
        if (*src_rev >= cur_rev) throw BusinessError(Rejection::Invalid, "Source revision must be older than current revision.");

        auto srows = conn.get().query_args("SELECT title, body, COALESCE(author_summary, '') FROM public.article_revision WHERE article_id = $1 AND revision = $2",
            id, *src_rev);
        if (srows.empty()) throw BusinessError(Rejection::NotFound, "Source revision not found.");

        if (map_q == "body-insertion") {
            wire::DraftRevisionBodyInsertion out{};
            out.id = id;
            out.revision = cur_rev;
            out.source_revision = *src_rev;
            if (cur_rev == *src_rev + 1) {
                auto brows = conn.get().query_args("SELECT offset_utf16, length_utf16, encode(source_digest, 'hex'), encode(body_digest, 'hex') "
                    "FROM public.article_body_insertion WHERE article_id = $1 AND revision = $2 "
                    "  AND offset_utf16 IS NOT NULL AND length_utf16 IS NOT NULL",
                    id, cur_rev);
                if (!brows.empty()) {
                    out.available = true;
                    out.offset = brows[0][0].as_i32();
                    out.length = brows[0][1].as_i32();
                    out.source_digest = brows[0][2].as_str();
                    out.digest = brows[0][3].as_str();
                    out.source_body = srows[0][1].as_str();
                    out.body = arows[0][2].as_str();
                }
            }
            return aeds_no_store(out);
        }
        if (map_q == "body-chain" || map_q == "body-edit") {
            const bool is_edit_chain = (map_q == "body-edit");
            const std::int64_t expected_edges = cur_rev - *src_rev;
            bool ok_chain = expected_edges >= 1 &&
                            expected_edges <= static_cast<std::int64_t>(wire::limits::ArticleBodyInsertionChainEdges);
            struct ChainEdge {
                std::string src_dig;
                std::string dst_dig;
                std::vector<std::int32_t> ops;
                std::vector<std::string> texts;
            };
            std::vector<ChainEdge> edges;
            if (ok_chain) {
                auto brows = conn.get().query_args("SELECT revision, offset_utf16, length_utf16, encode(source_digest, 'hex'), "
                    "       encode(body_digest, 'hex'), operations, edit_texts "
                    "FROM public.article_body_insertion "
                    "WHERE article_id = $1 AND revision BETWEEN $2 AND $3 "
                    "ORDER BY revision ASC",
                    id, *src_rev + 1, cur_rev);
                if (static_cast<std::int64_t>(brows.row_count()) != expected_edges) {
                    ok_chain = false;
                } else {
                    std::int64_t want_rev = *src_rev + 1;
                    std::string prev_dig;
                    for (const auto& br : brows.rows) {
                        if (br[0].as_i64() != want_rev++) { ok_chain = false; break; }
                        ChainEdge e;
                        e.src_dig = br[3].as_str();
                        e.dst_dig = br[4].as_str();
                        if (!prev_dig.empty() && e.src_dig != prev_dig) { ok_chain = false; break; }
                        prev_dig = e.dst_dig;
                        if (is_edit_chain) {
                            if (br[5].is_null || br[6].is_null) { ok_chain = false; break; }
                            e.ops = br[5].as_i32_array();
                            e.texts = br[6].as_text_array();
                            if (e.ops.size() != e.texts.size() * 2) { ok_chain = false; break; }
                        } else {
                            if (!br[6].is_null) { ok_chain = false; break; }
                            if (!br[1].is_null && !br[2].is_null) {
                                e.ops = {br[1].as_i32(), br[2].as_i32()};
                            } else if (!br[5].is_null) {
                                e.ops = br[5].as_i32_array();
                                if (e.ops.size() % 2 != 0) { ok_chain = false; break; }
                            } else {
                                ok_chain = false; break;
                            }
                        }
                        edges.push_back(std::move(e));
                    }
                }
            }
            auto w = wire::Writer::for_aeds_frame();
            w.i32(id).i64(cur_rev).i64(*src_rev).boolean(ok_chain);
            if (!ok_chain) {
                w.text("", wire::limits::BodyBytes).text("", wire::limits::BodyBytes).i32(0);
            } else {
                w.text(srows[0][1].as_str(), wire::limits::BodyBytes)
                 .text(arows[0][2].as_str(), wire::limits::BodyBytes)
                 .i32(static_cast<std::int32_t>(edges.size()));
                for (const auto& e : edges) {
                    w.text(e.src_dig, wire::limits::ArticleBodyInsertionDigestBytes)
                     .text(e.dst_dig, wire::limits::ArticleBodyInsertionDigestBytes);
                    const std::size_t nops = e.ops.size() / 2;
                    w.i32(static_cast<std::int32_t>(nops));
                    for (std::size_t k = 0; k < nops; ++k) {
                        w.i32(e.ops[k * 2]).i32(e.ops[k * 2 + 1]);
                        if (is_edit_chain) w.text(e.texts[k], wire::limits::BodyBytes);
                    }
                }
            }
            auto resp = http::Response::aeds_owned(wire::Aeds::seal_writer(
                std::move(w), is_edit_chain ? wire::FrameType::DraftRevisionBodyEditChain : wire::FrameType::DraftRevisionBodyInsertionChain));
            resp.set_no_store();
            return resp;
        }
        if (map_q == "properties") {
            auto w = wire::Writer::for_aeds_frame();
            w.i32(id).i64(*src_rev).i64(0).i64(0).text("", wire::limits::PropertyKeyBytes).i32(0);
            auto resp = http::Response::aeds_owned(wire::Aeds::seal_writer(std::move(w), wire::FrameType::PropertyEditor));
            resp.set_no_store();
            return resp;
        }

        wire::RevisionComparison cmp{
            id,
            cur_rev,
            *src_rev,
            arows[0][1].as_str(),
            arows[0][2].as_str(),
            srows[0][0].as_str(),
            srows[0][1].as_str(),
        };
        return aeds_no_store(cmp);
    }, {RatePolicy::Query});

    router.add(Method::Post, wire::routes::DraftRollback, [&runtime](const http::Request& req) {
        auto cmd = wire::Aeds::decode_record<wire::DraftRollback>(
            req.require_aeds_body(wire::limits::MaxDraftRollbackFrameBytes),
            wire::limits::MaxDraftRollbackFrameBytes);
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, false);
        wire::Draft result{};

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            auto arows = db.query_args("SELECT revision, published_revision IS NOT NULL FROM public.article "
                "WHERE id = $1 AND owner_id = $2 AND NOT deleted FOR UPDATE",
                cmd.id, admin.uuid);
            if (arows.empty()) throw BusinessError(Rejection::NotFound, "Draft not found.");
            std::int64_t cur_rev = arows[0][0].as_i64();
            if (cur_rev != cmd.expected_revision) throw BusinessError(Rejection::Conflict, "Draft revision changed.");

            // Copy the stored content inside PostgreSQL. Only the new revision's response
            // crosses the wire; neither write needs another copy of the title/body.
            bool inserted = false;
            std::int64_t next_rev = 0;
            std::string title;
            std::string body;
            db.query_each_args(
                "INSERT INTO public.article_revision (article_id, revision, title, body, happened_at) "
                "SELECT article_id, $3 + 1::bigint, title, body, pg_catalog.clock_timestamp() "
                "FROM public.article_revision WHERE article_id = $1 AND revision = $2 "
                "RETURNING revision, title, body",
                [&](const pg::PgRowView& row) {
                    next_rev = row.as_i64(0);
                    title = row.as_str(1);
                    body = row.as_str(2);
                    inserted = true;
                }, cmd.id, cmd.source_revision, cur_rev);
            if (!inserted) throw BusinessError(Rejection::NotFound, "Source revision not found.");

            copy_revision_metadata(db, cmd.id, cmd.source_revision, next_rev);
            db.execute_args(
                "UPDATE public.article a SET revision = $2, title = r.title, body = r.body, "
                "updated_at = pg_catalog.clock_timestamp() FROM public.article_revision r "
                "WHERE a.id = $1 AND r.article_id = a.id AND r.revision = $2",
                cmd.id, next_rev);

            result = wire::Draft{cmd.id, next_rev, std::move(title), std::move(body), arows[0][1].as_bool()};
        });

        return aeds_no_store(result);
    }, {RatePolicy::Command});

    // Authoring Workspace & Recovery Scope
    router.add(Method::Get, wire::routes::DraftRecoveryScope, [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        auto site_cell = conn.get().scalar("SELECT site_id FROM public.authoring_recovery_site WHERE singleton");
        wire::DraftRecoveryScope sc{site_cell ? site_cell->as_uuid() : crypto::make_uuid_v4(), admin.uuid};
        return aeds_no_store(sc);
    }, {RatePolicy::Query});

    router.add(Method::Get, wire::routes::AuthoringWorkspace, [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        auto rows = conn.get().query_args("SELECT schema_version, revision, updated_at, active_article_id, tabs "
            "FROM public.authoring_workspace WHERE user_id = $1",
            admin.uuid);
        wire::AuthoringWorkspaceSnapshot snap{1, 0, 0, 0, {}, 0};
        if (!rows.empty()) {
            snap.schema_version = rows[0][0].as_i32(1);
            snap.revision = rows[0][1].as_i64();
            snap.updated_at_unix_ms = rows[0][2].as_unix_ms();
            snap.active_article_id = rows[0][3].as_i32();
            snap.tabs = rows[0][4].as_i32_array();
        }
        return aeds_no_store(snap);
    }, {RatePolicy::Query});

    router.add(Method::Post, wire::routes::AuthoringWorkspace, [&runtime](const http::Request& req) {
        auto cmd = wire::Aeds::decode_record<wire::AuthoringWorkspaceCommand>(
            req.require_aeds_body(wire::limits::MaxAuthoringWorkspaceFrameBytes),
            wire::limits::MaxAuthoringWorkspaceFrameBytes);
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, false);
        wire::AuthoringWorkspaceSnapshot snap{1, 1, unix_ms_now(), cmd.active_article_id, cmd.tabs, 0};

        if (cmd.expected_revision < 0) {
            throw BusinessError(Rejection::Conflict, "Authoring workspace changed concurrently.");
        }
        snap.revision = cmd.expected_revision + 1;
        // Single-RTT fused BEGIN + handoff_lock + lease_guard + optimistic CAS + COMMIT (3 RTTs -> 1 RTT!)
        bool got_ts = false;
        if (cmd.expected_revision == 0) {
            const std::array<pg::PgParam, 3> params = {
                pg::PgParam::uuid(admin.uuid), pg::PgParam::i32(cmd.active_article_id), pg::PgParam::i32_array(cmd.tabs),
            };
            const std::array<pg::PgPipelineItem, 1> pipe = {{
                {
                    "INSERT INTO public.authoring_workspace (user_id, schema_version, revision, updated_at, active_article_id, tabs) "
                    "VALUES ($1, 1, 1, pg_catalog.clock_timestamp(), $2, $3) "
                    "ON CONFLICT (user_id) DO NOTHING RETURNING updated_at",
                    params,
                    [&](const pg::PgRowView& rv) {
                        if (rv.size() > 0 && !rv.is_null(0)) {
                            got_ts = true;
                            snap.updated_at_unix_ms = rv.as_unix_ms(0);
                        }
                    },
                    false,
                },
            }};
            runtime.lease.run_protected_pipeline_discard_on(conn.get(), pipe);
        } else {
            const std::array<pg::PgParam, 5> params = {
                pg::PgParam::uuid(admin.uuid), pg::PgParam::i64(snap.revision),
                pg::PgParam::i32(cmd.active_article_id), pg::PgParam::i32_array(cmd.tabs),
                pg::PgParam::i64(cmd.expected_revision),
            };
            const std::array<pg::PgPipelineItem, 1> pipe = {{
                {
                    "UPDATE public.authoring_workspace "
                    "SET revision = $2, updated_at = pg_catalog.clock_timestamp(), active_article_id = $3, tabs = $4 "
                    "WHERE user_id = $1 AND revision = $5 RETURNING updated_at",
                    params,
                    [&](const pg::PgRowView& rv) {
                        if (rv.size() > 0 && !rv.is_null(0)) {
                            got_ts = true;
                            snap.updated_at_unix_ms = rv.as_unix_ms(0);
                        }
                    },
                    false,
                },
            }};
            runtime.lease.run_protected_pipeline_discard_on(conn.get(), pipe);
        }
        if (!got_ts) {
            throw BusinessError(Rejection::Conflict, "Authoring workspace changed concurrently.");
        }

        return aeds_no_store(snap);
    }, {RatePolicy::Command});

    // Synchronous Markdown / HTML / DOCX / EPUB / PDF Exports
    auto register_sync_export = [&router, &runtime](
        std::string_view ext,
        std::string_view media_type,
        RatePolicy policy,
        auto render_fn) {
        std::string route = std::format("/api/v2/authoring/draft/{{id:int}}/export.{}", ext);
        std::string fname = std::format("article.{}", ext);
        router.add(Method::Get, route, [&runtime, media_type = std::string(media_type), fname, render_fn](const http::Request& req) {
            std::int32_t id = req.route_i32("id").value_or(0);
            auto exp_q = req.query_bounded("revision", 19);
            auto src_q = req.query_bounded("sourceRevision", 19);
            auto exp_rev = exp_q ? parse_int<std::int64_t>(*exp_q, true) : std::nullopt;
            auto src_rev = src_q ? parse_int<std::int64_t>(*src_q, true) : exp_rev;
            if (id <= 0) throw BusinessError(Rejection::Invalid, "Invalid article id.");

            auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
            auto admin = runtime.require_admin(conn.get(), req, false);
            auto arows = conn.get().query_args("SELECT revision FROM public.article WHERE id = $1 AND owner_id = $2",
                id, admin.uuid);
            if (arows.empty()) throw BusinessError(Rejection::NotFound, "Article not found.");
            std::int64_t cur_rev = arows[0][0].as_i64();
            if (exp_rev && *exp_rev != cur_rev) throw BusinessError(Rejection::Conflict, "Article revision changed.");
            std::int64_t target_rev = src_rev.value_or(cur_rev);
            if (target_rev <= 0 || target_rev > cur_rev) {
                throw BusinessError(Rejection::Invalid, "A valid source revision is required.");
            }

            auto rrows = conn.get().query_args("SELECT title, body FROM public.article_revision WHERE article_id = $1 AND revision = $2",
                id, target_rev);
            if (rrows.empty()) throw BusinessError(Rejection::NotFound, "Source revision not found.");
            std::string r_title = rrows[0][0].as_str();
            std::string r_body = rrows[0][1].as_str();
            // Return DB connection BEFORE CPU-heavy Markdown->HTML export rendering!
            { auto release_conn = std::move(conn); }

            auto bytes = render_fn(r_title, r_body, target_rev);
            auto resp = http::Response::bytes_owned(std::move(bytes), media_type, 200);
            resp.set_header("Cache-Control", "private, no-store");
            resp.set_header("Content-Disposition", std::format("attachment; filename=\"{}\"", fname));
            return resp;
        }, {policy});
    };

    register_sync_export("md", "text/markdown; charset=utf-8", RatePolicy::Command,
        [](const std::string& title, const std::string& body, std::int64_t rev) {
            std::string quoted_title = json::stringify(json::Value(title));
            std::string full = std::format(
                "---\nfsusFormat: fsusblog-markdown-v2\ntitle: {}\nrevision: {}\n---\n{}",
                quoted_title, rev, body);
            return to_bytes(full);
        });

    register_sync_export("html", "text/html; charset=utf-8", RatePolicy::Command,
        [](const std::string& title, const std::string& body, std::int64_t) {
            std::string full = std::format(
                "<!DOCTYPE html><html lang=\"zh-CN\"><head><meta charset=\"utf-8\"><title>{}</title></head>"
                "<body><article><h1>{}</h1>{}</article></body></html>",
                http::html_escape(title), http::html_escape(title), markdown::render_safe_html(body));
            return to_bytes(full);
        });

    register_sync_export("docx", "application/vnd.openxmlformats-officedocument.wordprocessingml.document", RatePolicy::Command,
        [](const std::string& title, const std::string& body, std::int64_t) {
            return build_docx_export(title, body);
        });

    register_sync_export("epub", "application/epub+zip", RatePolicy::Command,
        [](const std::string& title, const std::string& body, std::int64_t) {
            return build_epub_export(title, body);
        });

    register_sync_export("pdf", "application/pdf", RatePolicy::PdfExport,
        [](const std::string& title, const std::string& body, std::int64_t) {
            return build_minimal_pdf_export(title, body);
        });

    // =========================================================================
    // C. COMMENTS & SCOPED POW
    // =========================================================================
    router.add(Method::Get, wire::routes::CommentRoots, [&runtime](const http::Request& req) {
        std::int32_t article_id = req.route_i32("articleId").value_or(0);
        if (article_id <= 0) throw BusinessError(Rejection::NotFound, "Article not found.");
        auto snap = runtime.publications.current();
        if (!snap || !snap->article_index_by_id.contains(article_id)) {
            throw BusinessError(Rejection::NotFound, "Article not found.");
        }
        auto cursor_q = req.query_bounded("cursor", 19);
        std::optional<std::int64_t> cursor_id = cursor_q ? parse_int<std::int64_t>(*cursor_q, true) : std::nullopt;

        // Positive IDs let both cursor paths use the same indexed inclusive upper bound.
        const auto upper_id = cursor_id ? std::max<std::int64_t>(*cursor_id, 1) - 1
                                        : std::numeric_limits<std::int64_t>::max();
        std::optional<std::int64_t> next_cursor;
        std::vector<contracts::CommentRootWireView> roots;
        roots.reserve(20);
        const auto append_root_row = [&](const pg::PgRowView& row) {
            if (next_cursor) return;
            if (row.size() != 14) throw ProtocolError("Invalid comment roots query row.");
            const bool root = row.is_null(2);
            if (root && roots.size() == 20) {
                next_cursor = roots.back().node.id;
                return;
            }
            if (!root && roots.back().children.size() == 3) {
                roots.back().node.has_more_children = true;
                return;
            }

            contracts::CommentNodeWireView node;
            node.root_id = row.as_i64(0);
            node.id = row.as_i64(1);
            if (!root) node.parent_id = row.as_i64(2);
            if (!row.is_null(3)) node.reply_to_id = row.as_i64(3);
            node.depth = row.as_i32(4);
            node.is_deleted = row.as_bool(5);
            if (!node.is_deleted) node.content = row.as_str(6);
            node.author.mode = static_cast<std::uint8_t>(row.as_i16(7));
            node.author.display_name = row.as_str(8);
            node.author.display_language = row.as_str(9);
            node.author.scope_label = row.as_str(10);
            node.created_at_ms = row.as_unix_ms(11);
            node.is_edited = row.as_bool(12);
            if (!node.is_deleted) node.author.author_badge = row.as_str(13);
            if (root) {
                roots.push_back({std::move(node), {}});
            } else {
                auto& group = roots.back();
                group.children.push_back(std::move(node));
                group.node.child_count = static_cast<std::int32_t>(group.children.size());
            }
        };

        {
            auto conn = runtime.pool.acquire(pg::DbClass::PublicRead);
            auto& db = conn.get();
            const std::array p{pg::PgParam::i32(article_id), pg::PgParam::i64(upper_id)};
            const std::array pipeline{
                pg::PgPipelineItem{"BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY", {}, {}, true},
                pg::PgPipelineItem{"SET LOCAL statement_timeout = '2s'", {}, {}, true},
                pg::PgPipelineItem{R"SQL(
                WITH root_page AS MATERIALIZED (
                    SELECT c.id, c.parent_id, c.reply_to_id, c.depth, c.deleted, c.body, c.author_mode,
                           c.display_name, c.display_language, c.scope_label, c.created_at, c.edited_at, c.author_badge
                    FROM public.comment c
                    WHERE c.article_id = $1 AND c.parent_id IS NULL AND c.moderation_status = 1 AND c.id <= $2
                      AND NOT EXISTS (SELECT 1 FROM public.comment_blocked_region br
                                      WHERE br.article_id = c.article_id AND br.comment_id = c.id)
                    ORDER BY c.id DESC LIMIT 21
                )
                SELECT root_id, id, parent_id, reply_to_id, depth, deleted,
                       CASE WHEN deleted THEN ''::text ELSE body END, author_mode,
                       display_name, display_language, COALESCE(scope_label, ''), created_at, edited_at IS NOT NULL,
                       COALESCE(author_badge, '')
                FROM (
                    SELECT r.id AS root_id, r.* FROM root_page r
                    UNION ALL
                    SELECT r.id, c.*
                    FROM (SELECT id FROM root_page ORDER BY id DESC LIMIT 20) r
                    CROSS JOIN LATERAL (
                        SELECT child.id, child.parent_id, child.reply_to_id, child.depth, child.deleted,
                               CASE WHEN row_number() OVER (ORDER BY child.id ASC) > 3
                                    THEN ''::text ELSE child.body END AS body,
                               child.author_mode, child.display_name, child.display_language, child.scope_label,
                               child.created_at, child.edited_at, child.author_badge
                        FROM (
                            SELECT c.id, c.parent_id, c.reply_to_id, c.depth, c.deleted, c.body, c.author_mode,
                                   c.display_name, c.display_language, c.scope_label, c.created_at, c.edited_at, c.author_badge
                            FROM public.comment c
                            WHERE c.article_id = $1 AND c.parent_id = r.id AND c.moderation_status = 1
                              AND NOT EXISTS (SELECT 1 FROM public.comment_blocked_region br
                                              WHERE br.article_id = c.article_id AND br.comment_id = c.id)
                            ORDER BY c.id ASC LIMIT 4
                        ) child
                    ) c
                ) nodes
                ORDER BY root_id DESC, parent_id NULLS FIRST, id ASC
            )SQL", p, append_root_row},
                pg::PgPipelineItem{"COMMIT", {}, {}, true},
            };
            // The callback only builds an owned response. COMMIT is safe even if that callback throws.
            try {
                (void)db.execute_pipeline(pipeline);
            } catch (...) {
                if (db.in_transaction()) {
                    pg::PgTransaction cleanup(db, pg::PgTransaction::AlreadyBegun{});
                }
                throw;
            }
        } // Release the connection before encoding the response.

        auto resp = http::Response::aeds_owned(contracts::encode_comment_roots_frame(roots, next_cursor));
        resp.set_no_store();
        if (runtime.capabilities.public_comment_submissions) {
            resp.set_header(wire::headers::PublicCommentWriteEnabled, "1");
        }
        if (runtime.capabilities.signed_in_comment_replies) {
            resp.set_header(wire::headers::CommentReplyEnabled, "1");
        }
        return resp;
    }, {RatePolicy::Query});

    router.add(Method::Get, wire::routes::CommentChildren, [&runtime](const http::Request& req) {
        std::int32_t article_id = req.route_i32("articleId").value_or(0);
        auto pid_sv = req.route_param("parentId");
        auto parent_id = pid_sv ? parse_int<std::int64_t>(*pid_sv, true) : std::nullopt;
        if (article_id <= 0 || !parent_id || *parent_id <= 0) {
            throw BusinessError(Rejection::NotFound, "Parent comment not found.");
        }
        auto snap = runtime.publications.current();
        if (!snap || !snap->article_index_by_id.contains(article_id)) {
            throw BusinessError(Rejection::NotFound, "Article not found.");
        }
        auto crows = [&] {
            auto conn = runtime.pool.acquire(pg::DbClass::PublicRead);
            const std::array p{pg::PgParam::i32(article_id), pg::PgParam::i64(*parent_id)};
            return conn->query(R"SQL(
                SELECT p.root_id, c.id, c.reply_to_id, c.depth, c.deleted, c.body, c.author_mode, c.display_name,
                       c.display_language, COALESCE(c.scope_label, ''), c.created_at, c.edited_at IS NOT NULL,
                       COALESCE(c.author_badge, '')
                FROM public.comment p
                LEFT JOIN LATERAL (
                    SELECT c.* FROM public.comment c
                    WHERE c.article_id = $1 AND c.parent_id = $2 AND c.moderation_status = 1
                      AND NOT EXISTS (SELECT 1 FROM public.comment_blocked_region br
                                      WHERE br.article_id = c.article_id AND br.comment_id = c.id)
                    ORDER BY c.id ASC LIMIT 50
                ) c ON true
                WHERE p.article_id = $1 AND p.id = $2
                ORDER BY c.id ASC
            )SQL", p);
        }();
        if (crows.empty()) throw BusinessError(Rejection::NotFound, "Parent comment not found.");
        const auto root_id = crows[0][0].as_i64();
        std::vector<contracts::CommentNodeWireView> children;
        for (const auto& cr : crows.rows) {
            if (cr[1].is_null) continue; // Existing parent without replies.
            contracts::CommentNodeWireView cn;
            cn.id = cr[1].as_i64();
            cn.parent_id = *parent_id;
            cn.root_id = root_id;
            if (!cr[2].is_null) cn.reply_to_id = cr[2].as_i64();
            cn.depth = cr[3].as_i32();
            cn.is_deleted = cr[4].as_bool();
            cn.content = cn.is_deleted ? "" : cr[5].as_str();
            cn.author.mode = static_cast<std::uint8_t>(cr[6].as_i16());
            cn.author.display_name = cr[7].as_str();
            cn.author.display_language = cr[8].as_str();
            cn.author.scope_label = cr[9].as_str();
            cn.created_at_ms = cr[10].as_unix_ms();
            cn.is_edited = cr[11].as_bool();
            if (!cn.is_deleted) cn.author.author_badge = cr[12].as_str();
            children.push_back(std::move(cn));
        }
        auto resp = http::Response::aeds_owned(
            contracts::encode_comment_children_frame(*parent_id, root_id, children, std::nullopt));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Query});

    router.add(Method::Get, wire::routes::PublicCommentEligibility, [&runtime](const http::Request& req) {
        std::int32_t article_id = req.route_i32("articleId").value_or(0);
        auto snap = runtime.publications.current();
        if (!snap) throw PublicUnavailableError();
        auto idx_it = snap->article_index_by_id.find(article_id);
        if (idx_it == snap->article_index_by_id.end()) {
            throw BusinessError(Rejection::NotFound, "Article not found.");
        }
        const std::int64_t pub_id = snap->articles[idx_it->second].published_generation;

        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto actor = runtime.require_reader(conn.get(), req);
        auto hcell = conn.get().scalar_args("SELECT display_name FROM public.comment_public_handle WHERE user_id = $1", actor.uuid);

        wire::PublicCommentEligibility elig{
            article_id, pub_id, hcell ? hcell->as_str() : actor.handle_or_name
        };
        auto resp = http::Response::aeds_owned(wire::Aeds::encode_record(elig));
        resp.set_no_store();
        if (runtime.capabilities.signed_in_comment_replies) {
            resp.set_header(wire::headers::CommentReplyEnabled, "1");
        }
        if (actor.is_admin && runtime.capabilities.admin_enabled) {
            resp.set_header(wire::headers::PublicCommentPowExempt, "1");
        }
        return resp;
    }, {RatePolicy::Query});

    add_reader_route(router, runtime, Method::Post, wire::routes::PublicCommentPowChallenge, [&runtime](pg::PgConnection& db, const AuthenticatedActor& actor, const http::Request& req) {
        auto sec_cell = db.scalar("SELECT proof_seconds FROM public.root_comment_pow_policy WHERE singleton");
        std::int32_t ttl = sec_cell ? sec_cell->as_i32(120) : 120;
        return runtime.issue_scoped_pow( req, std::format("root-comment:{}", actor.uuid.to_string()), ttl);
    }, RatePolicy::Command);

    add_reader_route(router, runtime, Method::Post, wire::routes::PublicCommentReplyPow, [&runtime](pg::PgConnection&, const AuthenticatedActor& actor, const http::Request& req) {
        return runtime.issue_scoped_pow( req, std::format("reply-comment:{}", actor.uuid.to_string()));
    }, RatePolicy::Command);

    router.add(Method::Post, wire::routes::SubmitPublicComment, [&runtime](const http::Request& req) {
        if (!runtime.capabilities.public_comment_submissions) {
            throw BusinessError(Rejection::Forbidden, "Public comments are currently disabled.");
        }
        auto sub = wire::Aeds::decode_record<wire::PublicCommentSubmission>(
            req.require_aeds_body(wire::limits::PublicCommentFrameBytes),
            wire::limits::PublicCommentFrameBytes);
        if (!sub.explicit_public) {
            throw BusinessError(Rejection::Invalid, "Explicit public acknowledgment is required.");
        }

        auto snap = runtime.publications.current();
        if (!snap) throw PublicUnavailableError();
        auto idx_it = snap->article_index_by_id.find(sub.article_id);
        if (idx_it == snap->article_index_by_id.end() ||
            snap->articles[idx_it->second].published_generation != sub.publication) {
            throw BusinessError(Rejection::Conflict, "Article publication changed.");
        }

        auto fp = crypto::Sha384::hash(std::format("root-comment|{}|{}|{}|{}",
            sub.article_id, sub.publication, sub.display_name, sub.body));

        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto actor = runtime.require_reader(conn.get(), req);
        wire::PublicCommentSubmissionResult res{};

        const bool is_admin_direct = actor.is_admin && runtime.capabilities.admin_enabled;
        const std::string_view region_sv = req.header("X-Fsus-Region").value_or("");
        bool found_existing = false;
        std::vector<std::uint8_t> existing_fp;
        std::int32_t existing_aid = 0;
        std::int64_t existing_cid = 0;
        std::int32_t existing_status = 0;
        std::int32_t pow_ttl = 120;
        std::optional<Uuid> art_owner;
        CommentScreeningPolicy screen_pol{};

        const std::array<pg::PgParam, 2> idemp_p = {
            pg::PgParam::uuid(actor.uuid), pg::PgParam::uuid(sub.idempotency_key)
        };
        const std::array<pg::PgParam, 1> aid_p = {pg::PgParam::i32(sub.article_id)};
        const std::array<pg::PgParam, 1> reg_p = {pg::PgParam::text_view(region_sv)};
        std::array<pg::PgPipelineItem, 5> pre_pipe{};
        std::size_t pre_n = 0;
        pre_pipe[pre_n++] = {
            "SELECT csc.fingerprint, csc.article_id, csc.comment_id, c.moderation_status "
            "FROM public.comment_submit_command csc "
            "JOIN public.comment c ON c.article_id = csc.article_id AND c.id = csc.comment_id "
            "WHERE csc.user_id = $1 AND csc.command_id = $2",
            idemp_p,
            [&](const pg::PgRowView& rv) {
                if (rv.size() >= 4) {
                    found_existing = true;
                    existing_fp = rv.as_bytes(0);
                    existing_aid = rv.as_i32(1);
                    existing_cid = rv.as_i64(2);
                    existing_status = rv.as_i32(3);
                }
            },
            false,
        };
        pre_pipe[pre_n++] = {
            "SELECT a.owner_id FROM public.article a "
            "JOIN public.comment_public_write w ON w.article_id = a.id "
            "WHERE a.id = $1 AND NOT a.deleted",
            aid_p,
            [&](const pg::PgRowView& rv) {
                if (rv.size() > 0 && !rv.is_null(0)) art_owner = rv.as_uuid(0);
            },
            false,
        };
        if (!is_admin_direct) {
            pre_pipe[pre_n++] = {
                "SELECT proof_seconds FROM public.root_comment_pow_policy WHERE singleton",
                {},
                [&](const pg::PgRowView& rv) {
                    if (rv.size() > 0 && !rv.is_null(0)) pow_ttl = rv.as_i32(0);
                },
                false,
            };
            if (sub.article_id > 0) {
                pre_pipe[pre_n++] = {
                    "SELECT comment_mode, allow_anonymous, require_pre_moderation FROM public.v1_article_comment_policy WHERE article_id = $1",
                    aid_p,
                    [&](const pg::PgRowView& rv) {
                        if (rv.size() >= 3) {
                            screen_pol.has_art_pol = true;
                            screen_pol.art_mode = rv.as_str(0);
                            screen_pol.art_allow_anon = rv.as_bool(1);
                            screen_pol.art_pre_mod = rv.as_bool(2);
                        }
                    },
                    false,
                };
            }
            if (!region_sv.empty()) {
                pre_pipe[pre_n++] = {
                    "SELECT comment_mode, require_pre_moderation, allow_anonymous, auto_block_keywords FROM public.v1_region_legal_policy WHERE region_code = $1",
                    reg_p,
                    [&](const pg::PgRowView& rv) {
                        if (rv.size() >= 4) {
                            screen_pol.has_reg_pol = true;
                            screen_pol.reg_mode = rv.as_str(0);
                            screen_pol.reg_pre_mod = rv.as_bool(1);
                            screen_pol.reg_allow_anon = rv.as_bool(2);
                            screen_pol.auto_block_kw = rv.as_bool(3);
                        }
                    },
                    false,
                };
            }
        }

        // Collapse 7 PG RTTs (non-admin) / 5 RTTs (admin) into 2 PG RTTs:
        // RTT 1: BEGIN + handoff_lock + lease_guard + idempotency + owner + PoW TTL + screening policies
        // RTT 2: atomic CTE (PoW consume + nextval + 4 inserts) + fused COMMIT!
        runtime.lease.run_protected_tx_with_prelude_on(conn.get(), std::span{pre_pipe}.first(pre_n),
            [&](pg::PgConnection&, pg::PgTransaction& tx) {
            if (found_existing) {
                if (!crypto::fixed_time_equals(existing_fp, fp)) {
                    throw BusinessError(Rejection::Conflict, "Idempotency key reused with different comment.");
                }
                res = wire::PublicCommentSubmissionResult{existing_aid, existing_cid, existing_status, true};
                return;
            }

            std::array<std::uint8_t, 48> pow_digest{};
            if (!is_admin_direct) {
                pow_digest = runtime.verify_scoped_pow_digest(req, std::format("root-comment:{}", actor.uuid.to_string()), pow_ttl);
            }
            if (!art_owner) throw BusinessError(Rejection::Forbidden, "Comments are closed for this article.");

            if (!is_admin_direct) {
                auto screen = screen_comment_content_with_policy(screen_pol, sub.body, false);
                if (screen.blocked) throw BusinessError(Rejection::Forbidden, screen.reason);
            }

            const std::int16_t mod_status = is_admin_direct ? 1 : 0;
            const pg::PgParam badge_param = is_admin_direct
                ? pg::PgParam::text(*art_owner == actor.uuid ? "author" : "admin")
                : pg::PgParam::null(pg::oid::Text);

            std::int64_t cid = 0;
            if (!is_admin_direct) {
                const std::array<pg::PgParam, 9> p_all = {
                    pg::PgParam::bytea_view(pow_digest),
                    pg::PgParam::i32(sub.article_id),
                    pg::PgParam::i16(mod_status),
                    pg::PgParam::text_view(sub.body),
                    pg::PgParam::text_view(sub.display_name),
                    badge_param,
                    pg::PgParam::uuid(actor.uuid),
                    pg::PgParam::uuid(sub.idempotency_key),
                    pg::PgParam::bytea_view(fp),
                };
                const std::array<pg::PgPipelineItem, 1> ins_pipe = {{
                    {
                        "WITH pow_ok AS ("
                        "  INSERT INTO public.scoped_pow_consumed (digest, expires_at) "
                        "  VALUES ($1, pg_catalog.clock_timestamp() + interval '10 minutes') "
                        "  ON CONFLICT DO NOTHING RETURNING 1 AS ok"
                        "), cid AS ("
                        "  SELECT nextval(pg_get_serial_sequence('public.comment', 'id')) AS id FROM pow_ok"
                        "), c AS ("
                        "  INSERT INTO public.comment "
                        "  (article_id, id, parent_id, root_id, parent_depth, reply_to_id, depth, moderation_status, deleted, "
                        "   body, author_mode, display_name, display_language, author_badge, created_at) "
                        "  SELECT $2, cid.id, NULL, cid.id, NULL, NULL, 0, $3, false, $4, 3, $5, 'zh-CN', $6, pg_catalog.clock_timestamp() "
                        "  FROM cid RETURNING id"
                        "), h AS ("
                        "  INSERT INTO public.comment_public_handle (user_id, display_name) "
                        "  SELECT $7, $5 FROM c "
                        "  ON CONFLICT (user_id) DO UPDATE SET display_name = EXCLUDED.display_name"
                        "), o AS ("
                        "  INSERT INTO public.comment_account_owner (article_id, comment_id, user_id) "
                        "  SELECT $2, c.id, $7 FROM c"
                        "), cmd AS ("
                        "  INSERT INTO public.comment_submit_command (user_id, command_id, fingerprint, article_id, comment_id) "
                        "  SELECT $7, $8, $9, $2, c.id FROM c"
                        ") SELECT id FROM c",
                        p_all,
                        [&cid](const pg::PgRowView& rv) { if (rv.size() > 0 && !rv.is_null(0)) cid = rv.as_i64(0); },
                        false,
                    },
                }};
                runtime.lease.require_current();
                tx.commit_fused_discard(ins_pipe);
                if (cid == 0) {
                    throw BusinessError(Rejection::Conflict, "Proof-of-work challenge was already consumed.");
                }
            } else {
                const std::array<pg::PgParam, 8> p_all = {
                    pg::PgParam::i32(sub.article_id),
                    pg::PgParam::i16(mod_status),
                    pg::PgParam::text_view(sub.body),
                    pg::PgParam::text_view(sub.display_name),
                    badge_param,
                    pg::PgParam::uuid(actor.uuid),
                    pg::PgParam::uuid(sub.idempotency_key),
                    pg::PgParam::bytea_view(fp),
                };
                const std::array<pg::PgPipelineItem, 1> ins_pipe = {{
                    {
                        "WITH cid AS ("
                        "  SELECT nextval(pg_get_serial_sequence('public.comment', 'id')) AS id"
                        "), c AS ("
                        "  INSERT INTO public.comment "
                        "  (article_id, id, parent_id, root_id, parent_depth, reply_to_id, depth, moderation_status, deleted, "
                        "   body, author_mode, display_name, display_language, author_badge, created_at) "
                        "  SELECT $1, cid.id, NULL, cid.id, NULL, NULL, 0, $2, false, $3, 3, $4, 'zh-CN', $5, pg_catalog.clock_timestamp() "
                        "  FROM cid RETURNING id"
                        "), h AS ("
                        "  INSERT INTO public.comment_public_handle (user_id, display_name) "
                        "  SELECT $6, $4 FROM c "
                        "  ON CONFLICT (user_id) DO UPDATE SET display_name = EXCLUDED.display_name"
                        "), o AS ("
                        "  INSERT INTO public.comment_account_owner (article_id, comment_id, user_id) "
                        "  SELECT $1, c.id, $6 FROM c"
                        "), cmd AS ("
                        "  INSERT INTO public.comment_submit_command (user_id, command_id, fingerprint, article_id, comment_id) "
                        "  SELECT $6, $7, $8, $1, c.id FROM c"
                        ") SELECT id FROM c",
                        p_all,
                        [&cid](const pg::PgRowView& rv) { if (rv.size() > 0 && !rv.is_null(0)) cid = rv.as_i64(0); },
                        false,
                    },
                }};
                runtime.lease.require_current();
                tx.commit_fused_discard(ins_pipe);
            }

            res = wire::PublicCommentSubmissionResult{sub.article_id, cid, static_cast<std::int32_t>(mod_status), false};
        });

        return aeds_no_store(res);
    }, {RatePolicy::Command});

    router.add(Method::Post, wire::routes::SubmitPublicCommentReply, [&runtime](const http::Request& req) {
        if (!runtime.capabilities.signed_in_comment_replies) {
            throw BusinessError(Rejection::Forbidden, "Comment replies are currently disabled.");
        }
        auto sub = wire::Aeds::decode_record<wire::PublicCommentReply>(
            req.require_aeds_body(wire::limits::PublicCommentReplyFrameBytes),
            wire::limits::PublicCommentReplyFrameBytes);
        if (!sub.explicit_public) {
            throw BusinessError(Rejection::Invalid, "Explicit public acknowledgment is required.");
        }

        auto fp = crypto::Sha384::hash(std::format("reply|{}|{}|{}|{}|{}",
            sub.article_id, sub.publication, sub.parent_id, sub.display_name, sub.body));

        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto actor = runtime.require_reader(conn.get(), req);
        wire::PublicCommentSubmissionResult res{};

        const bool is_admin_direct = actor.is_admin && runtime.capabilities.admin_enabled;
        const std::string_view region_sv = req.header("X-Fsus-Region").value_or("");
        bool found_existing = false;
        std::vector<std::uint8_t> existing_fp;
        std::int32_t existing_aid = 0;
        std::int64_t existing_cid = 0;
        std::int32_t existing_status = 0;
        std::optional<Uuid> art_owner;
        bool parent_found = false;
        std::int64_t root_id = 0;
        std::int32_t p_depth = 0;
        std::int64_t child_cnt = 0;
        CommentScreeningPolicy screen_pol{};

        const std::array<pg::PgParam, 2> idemp_p = {
            pg::PgParam::uuid(actor.uuid), pg::PgParam::uuid(sub.idempotency_key)
        };
        const std::array<pg::PgParam, 1> aid_p = {pg::PgParam::i32(sub.article_id)};
        const std::array<pg::PgParam, 2> pp = {pg::PgParam::i32(sub.article_id), pg::PgParam::i64(sub.parent_id)};
        const std::array<pg::PgParam, 1> reg_p = {pg::PgParam::text_view(region_sv)};
        std::array<pg::PgPipelineItem, 6> pre_pipe{};
        std::size_t pre_n = 0;
        pre_pipe[pre_n++] = {
            "SELECT csc.fingerprint, csc.article_id, csc.comment_id, c.moderation_status "
            "FROM public.comment_submit_command csc "
            "JOIN public.comment c ON c.article_id = csc.article_id AND c.id = csc.comment_id "
            "WHERE csc.user_id = $1 AND csc.command_id = $2",
            idemp_p,
            [&](const pg::PgRowView& rv) {
                if (rv.size() >= 4) {
                    found_existing = true;
                    existing_fp = rv.as_bytes(0);
                    existing_aid = rv.as_i32(1);
                    existing_cid = rv.as_i64(2);
                    existing_status = rv.as_i32(3);
                }
            },
            false,
        };
        pre_pipe[pre_n++] = {
            "SELECT a.owner_id FROM public.article a "
            "JOIN public.comment_public_write w ON w.article_id = a.id "
            "WHERE a.id = $1 AND NOT a.deleted",
            aid_p,
            [&](const pg::PgRowView& rv) {
                if (rv.size() > 0 && !rv.is_null(0)) art_owner = rv.as_uuid(0);
            },
            false,
        };
        pre_pipe[pre_n++] = {
            "SELECT root_id, depth FROM public.comment "
            "WHERE article_id = $1 AND id = $2 AND moderation_status = 1 AND NOT deleted",
            pp,
            [&](const pg::PgRowView& rv) {
                if (rv.size() >= 2) {
                    parent_found = true;
                    root_id = rv.as_i64(0);
                    p_depth = rv.as_i32(1);
                }
            },
            false,
        };
        pre_pipe[pre_n++] = {
            "SELECT COUNT(*) FROM public.comment WHERE article_id = $1 AND parent_id = $2",
            pp,
            [&](const pg::PgRowView& rv) {
                if (rv.size() > 0 && !rv.is_null(0)) child_cnt = rv.as_i64(0);
            },
            false,
        };
        if (!is_admin_direct) {
            if (sub.article_id > 0) {
                pre_pipe[pre_n++] = {
                    "SELECT comment_mode, allow_anonymous, require_pre_moderation FROM public.v1_article_comment_policy WHERE article_id = $1",
                    aid_p,
                    [&](const pg::PgRowView& rv) {
                        if (rv.size() >= 3) {
                            screen_pol.has_art_pol = true;
                            screen_pol.art_mode = rv.as_str(0);
                            screen_pol.art_allow_anon = rv.as_bool(1);
                            screen_pol.art_pre_mod = rv.as_bool(2);
                        }
                    },
                    false,
                };
            }
            if (!region_sv.empty()) {
                pre_pipe[pre_n++] = {
                    "SELECT comment_mode, require_pre_moderation, allow_anonymous, auto_block_keywords FROM public.v1_region_legal_policy WHERE region_code = $1",
                    reg_p,
                    [&](const pg::PgRowView& rv) {
                        if (rv.size() >= 4) {
                            screen_pol.has_reg_pol = true;
                            screen_pol.reg_mode = rv.as_str(0);
                            screen_pol.reg_pre_mod = rv.as_bool(1);
                            screen_pol.reg_allow_anon = rv.as_bool(2);
                            screen_pol.auto_block_kw = rv.as_bool(3);
                        }
                    },
                    false,
                };
            }
        }

        runtime.lease.run_protected_tx_with_prelude_on(conn.get(), std::span{pre_pipe}.first(pre_n),
            [&](pg::PgConnection& db, pg::PgTransaction& tx) {
            if (found_existing) {
                if (!crypto::fixed_time_equals(existing_fp, fp)) {
                    throw BusinessError(Rejection::Conflict, "Idempotency key reused with different reply.");
                }
                res = wire::PublicCommentSubmissionResult{existing_aid, existing_cid, existing_status, true};
                return;
            }

            std::array<std::uint8_t, 48> pow_digest{};
            if (!is_admin_direct) {
                pow_digest = runtime.verify_scoped_pow_digest(req, std::format("reply-comment:{}", actor.uuid.to_string()));
            }
            if (!art_owner) throw BusinessError(Rejection::Forbidden, "Comments are closed for this article.");

            if (!is_admin_direct) {
                auto screen = screen_comment_content_with_policy(screen_pol, sub.body, false);
                if (screen.blocked) throw BusinessError(Rejection::Forbidden, screen.reason);
            }

            const std::int16_t mod_status = is_admin_direct ? 1 : 0;
            const pg::PgParam badge_param = is_admin_direct
                ? pg::PgParam::text(*art_owner == actor.uuid ? "author" : "admin")
                : pg::PgParam::null(pg::oid::Text);

            if (!parent_found) throw BusinessError(Rejection::NotFound, "Parent comment is not available.");
            if (p_depth >= 32) throw BusinessError(Rejection::Invalid, "Maximum reply depth (32) reached.");
            if (child_cnt >= 500) {
                throw BusinessError(Rejection::Conflict, "Maximum direct replies (500) reached for this comment.");
            }

            std::int64_t cid = 0;
            if (!is_admin_direct) {
                const std::array<pg::PgParam, 13> p_all = {
                    pg::PgParam::bytea_view(pow_digest),
                    pg::PgParam::i32(sub.article_id),
                    pg::PgParam::i64(sub.parent_id),
                    pg::PgParam::i64(root_id),
                    pg::PgParam::i32(p_depth),
                    pg::PgParam::i32(p_depth + 1),
                    pg::PgParam::i16(mod_status),
                    pg::PgParam::text_view(sub.body),
                    pg::PgParam::text_view(sub.display_name),
                    badge_param,
                    pg::PgParam::uuid(actor.uuid),
                    pg::PgParam::uuid(sub.idempotency_key),
                    pg::PgParam::bytea_view(fp),
                };
                const std::array<pg::PgPipelineItem, 1> ins_pipe = {{
                    {
                        "WITH pow_ok AS ("
                        "  INSERT INTO public.scoped_pow_consumed (digest, expires_at) "
                        "  VALUES ($1, pg_catalog.clock_timestamp() + interval '10 minutes') "
                        "  ON CONFLICT DO NOTHING RETURNING 1 AS ok"
                        "), cid AS ("
                        "  SELECT nextval(pg_get_serial_sequence('public.comment', 'id')) AS id FROM pow_ok"
                        "), c AS ("
                        "  INSERT INTO public.comment "
                        "  (article_id, id, parent_id, root_id, parent_depth, reply_to_id, depth, moderation_status, deleted, "
                        "   body, author_mode, display_name, display_language, author_badge, created_at) "
                        "  SELECT $2, cid.id, $3, $4, $5, $3, $6, $7, false, $8, 3, $9, 'zh-CN', $10, pg_catalog.clock_timestamp() "
                        "  FROM cid RETURNING id"
                        "), o AS ("
                        "  INSERT INTO public.comment_account_owner (article_id, comment_id, user_id) "
                        "  SELECT $2, c.id, $11 FROM c"
                        "), cmd AS ("
                        "  INSERT INTO public.comment_submit_command (user_id, command_id, fingerprint, article_id, comment_id) "
                        "  SELECT $11, $12, $13, $2, c.id FROM c"
                        ") SELECT id FROM c",
                        p_all,
                        [&cid](const pg::PgRowView& rv) { if (rv.size() > 0 && !rv.is_null(0)) cid = rv.as_i64(0); },
                        false,
                    },
                }};
                runtime.lease.require_current();
                tx.commit_fused_discard(ins_pipe);
                if (cid == 0) {
                    throw BusinessError(Rejection::Conflict, "Proof-of-work challenge was already consumed.");
                }
            } else {
                const std::array<pg::PgParam, 12> p_all = {
                    pg::PgParam::i32(sub.article_id),
                    pg::PgParam::i64(sub.parent_id),
                    pg::PgParam::i64(root_id),
                    pg::PgParam::i32(p_depth),
                    pg::PgParam::i32(p_depth + 1),
                    pg::PgParam::i16(mod_status),
                    pg::PgParam::text_view(sub.body),
                    pg::PgParam::text_view(sub.display_name),
                    badge_param,
                    pg::PgParam::uuid(actor.uuid),
                    pg::PgParam::uuid(sub.idempotency_key),
                    pg::PgParam::bytea_view(fp),
                };
                const std::array<pg::PgPipelineItem, 1> ins_pipe = {{
                    {
                        "WITH cid AS ("
                        "  SELECT nextval(pg_get_serial_sequence('public.comment', 'id')) AS id"
                        "), c AS ("
                        "  INSERT INTO public.comment "
                        "  (article_id, id, parent_id, root_id, parent_depth, reply_to_id, depth, moderation_status, deleted, "
                        "   body, author_mode, display_name, display_language, author_badge, created_at) "
                        "  SELECT $1, cid.id, $2, $3, $4, $2, $5, $6, false, $7, 3, $8, 'zh-CN', $9, pg_catalog.clock_timestamp() "
                        "  FROM cid RETURNING id"
                        "), o AS ("
                        "  INSERT INTO public.comment_account_owner (article_id, comment_id, user_id) "
                        "  SELECT $1, c.id, $10 FROM c"
                        "), cmd AS ("
                        "  INSERT INTO public.comment_submit_command (user_id, command_id, fingerprint, article_id, comment_id) "
                        "  SELECT $10, $11, $12, $1, c.id FROM c"
                        ") SELECT id FROM c",
                        p_all,
                        [&cid](const pg::PgRowView& rv) { if (rv.size() > 0 && !rv.is_null(0)) cid = rv.as_i64(0); },
                        false,
                    },
                }};
                db.execute_pipeline_discard(ins_pipe);
                deliver_approved_reply_notice(runtime, db, sub.article_id, cid, 1);
            }

            res = wire::PublicCommentSubmissionResult{sub.article_id, cid, static_cast<std::int32_t>(mod_status), false};
        });

        return aeds_no_store(res);
    }, {RatePolicy::Command});

    // =========================================================================
    // D. READER INBOX, REPLAY & WEBSOCKET WAKE STREAM
    // =========================================================================
    router.add(Method::Get, wire::routes::InboxWriteAvailability, [&runtime](const http::Request&) {
        auto resp = runtime.capabilities.private_inbox_writes
            ? http::Response::aeds_empty_success()
            : http::Response::aeds_error(404, "Inbox writes are disabled.", {}, {});
        resp.set_no_store();
        if (runtime.capabilities.private_inbox_writes) {
            resp.set_header(wire::headers::InboxWriteEnabled, "1");
        }
        return resp;
    });

    add_reader_route(router, runtime, Method::Post, wire::routes::InboxCreatePowChallenge, [&runtime](pg::PgConnection&, const AuthenticatedActor& actor, const http::Request& req) {
        return runtime.issue_scoped_pow( req, std::format("inbox-create:{}", actor.uuid.to_string()));
    }, RatePolicy::Command);

    router.add(Method::Post, wire::routes::InboxReplyPowChallenge, [&runtime](const http::Request& req) {
        auto id_sv = req.route_param("id");
        auto conv_id = id_sv ? parse_int<std::int64_t>(*id_sv, true) : std::nullopt;
        if (!conv_id || *conv_id <= 0) throw BusinessError(Rejection::NotFound, "Conversation not found.");
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto actor = runtime.require_reader(conn.get(), req);
        return runtime.issue_scoped_pow( req, std::format("inbox-reply:{}:{}", actor.uuid.to_string(), *conv_id));
    }, {RatePolicy::Command});

    auto make_inbox_replay_cursor = [&runtime](const Uuid& account_id, std::int64_t seq) {
        std::array<std::uint8_t, 40> raw{};
        write_i64_le(raw.data(), seq);
        std::array<std::uint8_t, 24> mac_in{};
        std::memcpy(mac_in.data(), account_id.bytes.data(), 16);
        write_i64_le(mac_in.data() + 16, seq);
        auto mac = crypto::hmac_sha384(runtime.cursor_key, mac_in);
        std::memcpy(raw.data() + 8, mac.data(), 32);
        return base64url_encode(raw);
    };

    auto parse_inbox_replay_cursor = [&runtime](const Uuid& account_id, std::string_view sv) -> std::optional<std::int64_t> {
        if (sv.size() == wire::limits::InboxReplayCursorChars) {
            auto raw = base64url_decode(sv);
            if (!raw || raw->size() != 40) return std::nullopt;
            std::int64_t seq = read_i64_le(raw->data());
            if (seq < 0) return std::nullopt;
            std::array<std::uint8_t, 24> mac_in{};
            std::memcpy(mac_in.data(), account_id.bytes.data(), 16);
            write_i64_le(mac_in.data() + 16, seq);
            auto expected = crypto::hmac_sha384(runtime.cursor_key, mac_in);
            if (!crypto::fixed_time_equals(std::span<const std::uint8_t>(raw->data() + 8, 32), std::span<const std::uint8_t>(expected.data(), 32))) {
                return std::nullopt;
            }
            return seq;
        }
        return parse_int<std::int64_t>(sv, true);
    };

    add_reader_route(router, runtime, Method::Get, wire::routes::InboxList, [&runtime, make_inbox_replay_cursor](pg::PgConnection& db, const AuthenticatedActor& actor, const http::Request&) {
        std::array<pg::PgParam, 1> p = {pg::PgParam::uuid(actor.uuid)};
        std::vector<contracts::InboxListWireItem> items;
        std::int64_t latest_seq = 0;
        std::array<pg::PgPipelineItem, 2> pipe = {{
            {
                "SELECT c.id, c.subject, c.status, c.is_system, c.read_through, c.last_message_at, "
                "       m.sender, m.body, m.sent_at "
                "FROM public.inbox_conversation c "
                "LEFT JOIN public.inbox_message m ON m.conversation_id = c.id AND m.id = c.last_message_id AND NOT m.is_internal "
                "WHERE c.account_id = $1 ORDER BY c.last_message_id DESC NULLS LAST, c.id DESC LIMIT 50",
                p,
                [&](const pg::PgRowView& rv) {
                    contracts::InboxListWireItem it;
                    it.id = rv.as_i64(0);
                    it.subject = rv.as_str(1);
                    it.status = rv.as_i32(2);
                    it.is_system = rv.as_bool(3);
                    it.can_reply = (it.status != 2);
                    it.last_message_at_ms = rv.as_unix_ms(5);
                    it.updated_at_ms = it.last_message_at_ms;
                    if (!rv.is_null(6)) {
                        contracts::InboxPreviewWireItem prev;
                        prev.sender = rv.as_i32(6);
                        prev.body = rv.as_str(7);
                        prev.created_at_ms = rv.as_unix_ms(8);
                        prev.name = (prev.sender == 0) ? actor.handle_or_name : "FsusBlog";
                        it.last_message = std::move(prev);
                    }
                    items.push_back(std::move(it));
                },
                true,
            },
            {
                "SELECT last_sequence FROM public.inbox_delivery WHERE account_id = $1",
                p,
                [&](const pg::PgRowView& rv) {
                    if (!rv.is_null(0)) latest_seq = rv.as_i64(0);
                },
                true,
            },
        }};
        db.execute_pipeline_discard(pipe);
        auto resp = http::Response::aeds_owned(
            contracts::encode_inbox_list_frame(items, static_cast<std::int32_t>(items.size())));
        resp.set_no_store();
        resp.set_header(wire::headers::InboxReplayCursor, make_inbox_replay_cursor(actor.uuid, latest_seq));
        if (runtime.capabilities.private_inbox_writes) {
            resp.set_header(wire::headers::InboxWriteEnabled, "1");
        }
        return resp;
    });

    router.add(Method::Post, wire::routes::InboxList, [&runtime](const http::Request& req) {
        if (!runtime.capabilities.private_inbox_writes) {
            throw BusinessError(Rejection::Forbidden, "Inbox writes are disabled.");
        }
        auto [subject, body] = contracts::decode_inbox_create_frame(req.require_aeds_body(32768));
        auto mut_id = req.header(wire::headers::ClientMutationId).value_or("");
        if (mut_id.empty() || mut_id.size() > 64) {
            throw BusinessError(Rejection::Invalid, "Missing X-Fsus-Client-Mutation-Id header.");
        }
        auto fp = crypto::Sha384::hash(std::format("inbox-create|{}|{}", subject, body));

        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto actor = runtime.require_reader(conn.get(), req);
        contracts::InboxDetailWireItem detail{};
        bool created_new = false;

        bool found_existing = false;
        std::vector<std::uint8_t> existing_fp;
        std::int64_t existing_conv_id = 0;
        const std::array<pg::PgParam, 2> idemp_p = {
            pg::PgParam::uuid(actor.uuid), pg::PgParam::text_view(mut_id),
        };
        const std::array<pg::PgPipelineItem, 1> pre_pipe = {{
            {
                "SELECT fingerprint, conversation_id FROM public.inbox_command "
                "WHERE account_id = $1 AND NOT is_service AND command_id = $2",
                idemp_p,
                [&](const pg::PgRowView& rv) {
                    if (rv.size() >= 2) {
                        found_existing = true;
                        existing_fp = rv.as_bytes(0);
                        existing_conv_id = rv.as_i64(1);
                    }
                },
                false,
            },
        }};

        // Collapse 9-10 sequential PG RTTs into 2 RTTs (prelude idempotency check -> fused CTE insert + conversation update + COMMIT).
        runtime.lease.run_protected_tx_with_prelude_on(conn.get(), pre_pipe, [&](pg::PgConnection& db, pg::PgTransaction& tx) {
            if (found_existing) {
                if (!crypto::fixed_time_equals(existing_fp, fp)) {
                    throw BusinessError(Rejection::Conflict, "Idempotency key reused with different message.");
                }
                detail = load_inbox_detail(db, existing_conv_id, false);
                detail.replayed = true;
                return;
            }

            const bool has_pow = req.header(wire::headers::PowProof).has_value();
            std::array<std::uint8_t, 48> pow_dig{};
            if (has_pow) {
                pow_dig = runtime.verify_scoped_pow_digest(req, std::format("inbox-create:{}", actor.uuid.to_string()));
            }

            std::int64_t conv_id = 0;
            std::int64_t msg_id = 0;
            std::int64_t sent_ms = 0;
            auto on_created = [&](const pg::PgRowView& rv) {
                if (rv.size() >= 3) {
                    conv_id = rv.as_i64(0);
                    msg_id = rv.as_i64(1);
                    sent_ms = rv.as_unix_ms(2);
                }
            };
            static constexpr std::string_view kUpdateConvSql =
                "UPDATE public.inbox_conversation c "
                "SET last_message_id = ic.message_id, read_through = ic.message_id, last_message_at = m.sent_at "
                "FROM public.inbox_command ic "
                "JOIN public.inbox_message m ON m.conversation_id = ic.conversation_id AND m.id = ic.message_id "
                "WHERE ic.account_id = $1 AND NOT ic.is_service AND ic.command_id = $2 AND c.id = ic.conversation_id";

            if (has_pow) {
                const std::array<pg::PgParam, 6> ins_p = {
                    pg::PgParam::bytea_view(pow_dig),
                    pg::PgParam::uuid(actor.uuid),
                    pg::PgParam::text_view(subject),
                    pg::PgParam::text_view(body),
                    pg::PgParam::text_view(mut_id),
                    pg::PgParam::bytea_view(fp),
                };
                const std::array<pg::PgPipelineItem, 2> fin_pipe = {{
                    {
                        "WITH pow_ok AS ("
                        "  INSERT INTO public.scoped_pow_consumed (digest, expires_at) "
                        "  VALUES ($1, pg_catalog.clock_timestamp() + interval '10 minutes') "
                        "  ON CONFLICT DO NOTHING RETURNING 1 AS ok"
                        "), conv AS ("
                        "  INSERT INTO public.inbox_conversation (account_id, subject, status, is_system, last_message_at) "
                        "  SELECT $2, $3, 0, false, pg_catalog.clock_timestamp() FROM pow_ok RETURNING id"
                        "), msg AS ("
                        "  INSERT INTO public.inbox_message (conversation_id, sender, is_internal, body, sent_at) "
                        "  SELECT conv.id, 0, false, $4, pg_catalog.clock_timestamp() FROM conv RETURNING conversation_id, id, sent_at"
                        "), cmd AS ("
                        "  INSERT INTO public.inbox_command (account_id, is_service, command_id, fingerprint, conversation_id, message_id) "
                        "  SELECT $2, false, $5, $6, msg.conversation_id, msg.id FROM msg"
                        "), deliv AS ("
                        "  INSERT INTO public.inbox_delivery (account_id, last_sequence) "
                        "  SELECT $2, 1 FROM msg "
                        "  ON CONFLICT (account_id) DO UPDATE SET last_sequence = public.inbox_delivery.last_sequence + 1 "
                        "  RETURNING last_sequence"
                        "), ev AS ("
                        "  INSERT INTO public.inbox_event (account_id, sequence, kind, conversation_id, message_id, occurred_at) "
                        "  SELECT $2, deliv.last_sequence, 12::smallint, msg.conversation_id, msg.id, msg.sent_at FROM msg CROSS JOIN deliv"
                        "), wake AS ("
                        "  SELECT pg_catalog.pg_notify('fsus_inbox_wake', 'admins') FROM msg"
                        ") SELECT msg.conversation_id, msg.id, msg.sent_at FROM msg",
                        ins_p, on_created, false,
                    },
                    {kUpdateConvSql, idemp_p, {}, true},
                }};
                runtime.lease.require_current();
                tx.commit_fused_discard(fin_pipe);
                if (conv_id == 0) {
                    throw BusinessError(Rejection::Conflict, "Proof-of-work challenge was already consumed.");
                }
            } else {
                const std::array<pg::PgParam, 5> ins_p = {
                    pg::PgParam::uuid(actor.uuid),
                    pg::PgParam::text_view(subject),
                    pg::PgParam::text_view(body),
                    pg::PgParam::text_view(mut_id),
                    pg::PgParam::bytea_view(fp),
                };
                const std::array<pg::PgPipelineItem, 2> fin_pipe = {{
                    {
                        "WITH conv AS ("
                        "  INSERT INTO public.inbox_conversation (account_id, subject, status, is_system, last_message_at) "
                        "  VALUES ($1, $2, 0, false, pg_catalog.clock_timestamp()) RETURNING id"
                        "), msg AS ("
                        "  INSERT INTO public.inbox_message (conversation_id, sender, is_internal, body, sent_at) "
                        "  SELECT conv.id, 0, false, $3, pg_catalog.clock_timestamp() FROM conv RETURNING conversation_id, id, sent_at"
                        "), cmd AS ("
                        "  INSERT INTO public.inbox_command (account_id, is_service, command_id, fingerprint, conversation_id, message_id) "
                        "  SELECT $1, false, $4, $5, msg.conversation_id, msg.id FROM msg"
                        "), deliv AS ("
                        "  INSERT INTO public.inbox_delivery (account_id, last_sequence) VALUES ($1, 1) "
                        "  ON CONFLICT (account_id) DO UPDATE SET last_sequence = public.inbox_delivery.last_sequence + 1 "
                        "  RETURNING last_sequence"
                        "), ev AS ("
                        "  INSERT INTO public.inbox_event (account_id, sequence, kind, conversation_id, message_id, occurred_at) "
                        "  SELECT $1, deliv.last_sequence, 12::smallint, msg.conversation_id, msg.id, msg.sent_at FROM msg CROSS JOIN deliv"
                        "), wake AS ("
                        "  SELECT pg_catalog.pg_notify('fsus_inbox_wake', 'admins') FROM msg"
                        ") SELECT msg.conversation_id, msg.id, msg.sent_at FROM msg",
                        ins_p, on_created, false,
                    },
                    {kUpdateConvSql, idemp_p, {}, true},
                }};
                runtime.lease.require_current();
                tx.commit_fused_discard(fin_pipe);
            }

            detail.id = conv_id;
            detail.subject = subject;
            detail.status = 0;
            detail.is_system = false;
            detail.previous_read = msg_id;
            detail.read_snapshot = msg_id;
            detail.last_message_at_ms = sent_ms;
            detail.can_reply = true;
            detail.unread_count = 0;
            detail.messages.push_back(contracts::InboxMessageWireItem{
                msg_id, conv_id, 0, sent_ms, body, actor.handle_or_name, false,
            });
            created_new = true;
        });

        if (created_new) {
            runtime.inbox_hub.notify_admins(wire::Aeds::empty_success_frame_view());
        }
        auto resp = http::Response::aeds_owned(contracts::encode_inbox_detail_frame(detail, true));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Command});

    router.add(Method::Get, wire::routes::InboxDetail, [&runtime](const http::Request& req) {
        auto id_sv = req.route_param("id");
        auto conv_id = id_sv ? parse_int<std::int64_t>(*id_sv, true) : std::nullopt;
        if (!conv_id || *conv_id <= 0) throw BusinessError(Rejection::NotFound, "Conversation not found.");
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto actor = runtime.require_reader(conn.get(), req);
        auto own = conn.get().scalar_args("SELECT EXISTS (SELECT 1 FROM public.inbox_conversation WHERE id = $1 AND account_id = $2)",
            *conv_id, actor.uuid);
        if (!own || !own->as_bool()) throw BusinessError(Rejection::NotFound, "Conversation not found.");

        auto detail = load_inbox_detail(conn.get(), *conv_id, false);
        auto resp = http::Response::aeds_owned(contracts::encode_inbox_detail_frame(detail, false));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Query});

    router.add(Method::Post, wire::routes::InboxReply, [&runtime](const http::Request& req) {
        auto id_sv = req.route_param("id");
        auto conv_id = id_sv ? parse_int<std::int64_t>(*id_sv, true) : std::nullopt;
        if (!conv_id || *conv_id <= 0) throw BusinessError(Rejection::NotFound, "Conversation not found.");
        auto [body_conv_id, body] = contracts::decode_inbox_reply_frame(req.require_aeds_body(32768));
        if (body_conv_id != 0 && body_conv_id != *conv_id) {
            throw BusinessError(Rejection::Invalid, "Conversation id mismatch.");
        }
        auto mut_id = req.header(wire::headers::ClientMutationId).value_or("");
        if (mut_id.empty() || mut_id.size() > 64) {
            throw BusinessError(Rejection::Invalid, "Missing X-Fsus-Client-Mutation-Id header.");
        }
        auto fp = crypto::Sha384::hash(std::format("inbox-reply|{}|{}", *conv_id, body));

        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto actor = runtime.require_reader(conn.get(), req);
        contracts::InboxMessageWireItem out_msg{};

        bool found_existing = false;
        std::vector<std::uint8_t> existing_fp;
        std::int64_t existing_msg_id = 0;
        std::string existing_body;
        std::int64_t existing_sent_ms = 0;
        bool conv_found = false;
        std::int32_t conv_status = 0;
        bool conv_is_system = false;

        const std::array<pg::PgParam, 2> idemp_p = {
            pg::PgParam::uuid(actor.uuid), pg::PgParam::text_view(mut_id),
        };
        const std::array<pg::PgParam, 2> conv_p = {
            pg::PgParam::i64(*conv_id), pg::PgParam::uuid(actor.uuid),
        };
        const std::array<pg::PgPipelineItem, 2> pre_pipe = {{
            {
                "SELECT ic.fingerprint, m.id, m.body, m.sent_at FROM public.inbox_command ic "
                "JOIN public.inbox_message m ON m.conversation_id = ic.conversation_id AND m.id = ic.message_id "
                "WHERE ic.account_id = $1 AND NOT ic.is_service AND ic.command_id = $2",
                idemp_p,
                [&](const pg::PgRowView& rv) {
                    if (rv.size() >= 4) {
                        found_existing = true;
                        existing_fp = rv.as_bytes(0);
                        existing_msg_id = rv.as_i64(1);
                        existing_body = rv.as_str(2);
                        existing_sent_ms = rv.as_unix_ms(3);
                    }
                },
                false,
            },
            {
                "SELECT status, is_system FROM public.inbox_conversation WHERE id = $1 AND account_id = $2 FOR UPDATE",
                conv_p,
                [&](const pg::PgRowView& rv) {
                    if (rv.size() >= 2) {
                        conv_found = true;
                        conv_status = rv.as_i32(0);
                        conv_is_system = rv.as_bool(1);
                    }
                },
                false,
            },
        }};

        // Collapse 9 sequential PG RTTs into 2 RTTs (prelude idempotency+lock -> fused reply CTE + COMMIT).
        runtime.lease.run_protected_tx_with_prelude_on(conn.get(), pre_pipe, [&](pg::PgConnection&, pg::PgTransaction& tx) {
            if (found_existing) {
                if (!crypto::fixed_time_equals(existing_fp, fp)) {
                    throw BusinessError(Rejection::Conflict, "Idempotency key reused with different reply.");
                }
                out_msg = contracts::InboxMessageWireItem{
                    existing_msg_id, *conv_id, 0, existing_sent_ms,
                    std::move(existing_body), actor.handle_or_name, true
                };
                return;
            }
            if (!conv_found) throw BusinessError(Rejection::NotFound, "Conversation not found.");
            if (conv_is_system || conv_status == 2) {
                throw BusinessError(Rejection::Forbidden, "Conversation is closed for replies.");
            }

            const bool has_pow = req.header(wire::headers::PowProof).has_value();
            std::array<std::uint8_t, 48> pow_dig{};
            if (has_pow) {
                pow_dig = runtime.verify_scoped_pow_digest(req, std::format("inbox-reply:{}:{}", actor.uuid.to_string(), *conv_id));
            }

            std::int64_t msg_id = 0;
            std::int64_t sent_ms = 0;
            auto on_msg = [&](const pg::PgRowView& rv) {
                if (rv.size() >= 2) {
                    msg_id = rv.as_i64(0);
                    sent_ms = rv.as_unix_ms(1);
                }
            };
            static constexpr std::string_view kUpdateReplyConvSql =
                "UPDATE public.inbox_conversation c "
                "SET last_message_id = ic.message_id, read_through = ic.message_id, last_message_at = m.sent_at "
                "FROM public.inbox_command ic "
                "JOIN public.inbox_message m ON m.conversation_id = ic.conversation_id AND m.id = ic.message_id "
                "WHERE ic.account_id = $1 AND NOT ic.is_service AND ic.command_id = $2 AND c.id = ic.conversation_id";

            if (has_pow) {
                const std::array<pg::PgParam, 6> p_rep = {
                    pg::PgParam::bytea_view(pow_dig),
                    pg::PgParam::i64(*conv_id),
                    pg::PgParam::text_view(body),
                    pg::PgParam::uuid(actor.uuid),
                    pg::PgParam::text_view(mut_id),
                    pg::PgParam::bytea_view(fp),
                };
                const std::array<pg::PgPipelineItem, 2> fin_pipe = {{
                    {
                        "WITH pow_ok AS ("
                        "  INSERT INTO public.scoped_pow_consumed (digest, expires_at) "
                        "  VALUES ($1, pg_catalog.clock_timestamp() + interval '10 minutes') "
                        "  ON CONFLICT DO NOTHING RETURNING 1 AS ok"
                        "), msg AS ("
                        "  INSERT INTO public.inbox_message (conversation_id, sender, is_internal, body, sent_at) "
                        "  SELECT $2, 0, false, $3, pg_catalog.clock_timestamp() FROM pow_ok RETURNING id, sent_at"
                        "), cmd AS ("
                        "  INSERT INTO public.inbox_command (account_id, is_service, command_id, fingerprint, conversation_id, message_id) "
                        "  SELECT $4, false, $5, $6, $2, msg.id FROM msg"
                        "), deliv AS ("
                        "  INSERT INTO public.inbox_delivery (account_id, last_sequence) "
                        "  SELECT $4, 1 FROM msg "
                        "  ON CONFLICT (account_id) DO UPDATE SET last_sequence = public.inbox_delivery.last_sequence + 1 "
                        "  RETURNING last_sequence"
                        "), ev AS ("
                        "  INSERT INTO public.inbox_event (account_id, sequence, kind, conversation_id, message_id, occurred_at) "
                        "  SELECT $4, deliv.last_sequence, 13::smallint, $2, msg.id, msg.sent_at FROM msg CROSS JOIN deliv"
                        "), wake AS ("
                        "  SELECT pg_catalog.pg_notify('fsus_inbox_wake', 'admins') FROM msg"
                        ") SELECT msg.id, msg.sent_at FROM msg",
                        p_rep, on_msg, false,
                    },
                    {kUpdateReplyConvSql, idemp_p, {}, true},
                }};
                runtime.lease.require_current();
                tx.commit_fused_discard(fin_pipe);
                if (msg_id == 0) {
                    throw BusinessError(Rejection::Conflict, "Proof-of-work challenge was already consumed.");
                }
            } else {
                const std::array<pg::PgParam, 5> p_rep = {
                    pg::PgParam::i64(*conv_id),
                    pg::PgParam::text_view(body),
                    pg::PgParam::uuid(actor.uuid),
                    pg::PgParam::text_view(mut_id),
                    pg::PgParam::bytea_view(fp),
                };
                const std::array<pg::PgPipelineItem, 2> fin_pipe = {{
                    {
                        "WITH msg AS ("
                        "  INSERT INTO public.inbox_message (conversation_id, sender, is_internal, body, sent_at) "
                        "  VALUES ($1, 0, false, $2, pg_catalog.clock_timestamp()) RETURNING id, sent_at"
                        "), cmd AS ("
                        "  INSERT INTO public.inbox_command (account_id, is_service, command_id, fingerprint, conversation_id, message_id) "
                        "  SELECT $3, false, $4, $5, $1, msg.id FROM msg"
                        "), deliv AS ("
                        "  INSERT INTO public.inbox_delivery (account_id, last_sequence) VALUES ($3, 1) "
                        "  ON CONFLICT (account_id) DO UPDATE SET last_sequence = public.inbox_delivery.last_sequence + 1 "
                        "  RETURNING last_sequence"
                        "), ev AS ("
                        "  INSERT INTO public.inbox_event (account_id, sequence, kind, conversation_id, message_id, occurred_at) "
                        "  SELECT $3, deliv.last_sequence, 13::smallint, $1, msg.id, msg.sent_at FROM msg CROSS JOIN deliv"
                        "), wake AS ("
                        "  SELECT pg_catalog.pg_notify('fsus_inbox_wake', 'admins') FROM msg"
                        ") SELECT msg.id, msg.sent_at FROM msg",
                        p_rep, on_msg, false,
                    },
                    {kUpdateReplyConvSql, idemp_p, {}, true},
                }};
                runtime.lease.require_current();
                tx.commit_fused_discard(fin_pipe);
            }

            out_msg = contracts::InboxMessageWireItem{
                msg_id, *conv_id, 0, sent_ms, body, actor.handle_or_name, false
            };
        });

        runtime.inbox_hub.notify_admins(wire::Aeds::empty_success_frame_view());
        auto resp = http::Response::aeds_owned(contracts::encode_inbox_message_frame(out_msg));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Command});

    router.add(Method::Post, wire::routes::InboxRead, [&runtime](const http::Request& req) {
        auto id_sv = req.route_param("id");
        auto conv_id = id_sv ? parse_int<std::int64_t>(*id_sv, true) : std::nullopt;
        if (!conv_id || *conv_id <= 0) throw BusinessError(Rejection::NotFound, "Conversation not found.");
        std::int64_t read_to = contracts::decode_inbox_read_frame(req.require_aeds_body(128));

        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto actor = runtime.require_reader(conn.get(), req);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            auto upd = db.execute_args("UPDATE public.inbox_conversation SET read_through = GREATEST(COALESCE(read_through, 0), $1) "
                "WHERE id = $2 AND account_id = $3",
                read_to, *conv_id, actor.uuid);
            if (upd == 0) throw BusinessError(Rejection::NotFound, "Conversation not found.");
            (void)append_inbox_event(db, actor.uuid, 14, *conv_id, read_to);
        });
        return http::Response::aeds_empty_success();
    }, {RatePolicy::Command});

    router.add(Method::Get, wire::routes::InboxReplay, [&runtime, make_inbox_replay_cursor, parse_inbox_replay_cursor](const http::Request& req) {
        auto after_q = req.query_bounded("after", 64);

        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto actor = runtime.require_reader(conn.get(), req);
        std::int64_t after_seq = 0;
        if (after_q && !after_q->empty()) {
            auto parsed = parse_inbox_replay_cursor(actor.uuid, *after_q);
            if (!parsed) throw BusinessError(Rejection::Invalid, "Invalid inbox replay cursor.");
            after_seq = *parsed;
        }
        auto rows = conn.get().query_args("SELECT sequence, kind, conversation_id, message_id, occurred_at "
            "FROM public.inbox_event WHERE account_id = $1 AND sequence > $2 "
            "ORDER BY sequence ASC LIMIT 513",
            actor.uuid, after_seq);
        const bool has_more = rows.row_count() > 512;
        const std::size_t cnt = std::min<std::size_t>(512, rows.row_count());
        std::vector<contracts::InboxReplayWireEvent> events;
        std::int64_t next_seq = after_seq;
        for (std::size_t i = 0; i < cnt; ++i) {
            const auto& r = rows[i];
            std::int64_t s = r[0].as_i64();
            next_seq = s;
            events.push_back(contracts::InboxReplayWireEvent{
                s, r[1].as_i32(), r[2].as_i64(), r[3].as_i64(), r[4].as_unix_ms()
            });
        }
        auto resp = http::Response::aeds_owned(
            contracts::encode_inbox_replay_frame(next_seq, has_more, false, events));
        resp.set_no_store();
        resp.set_header(wire::headers::InboxReplayCursor, make_inbox_replay_cursor(actor.uuid, next_seq));
        return resp;
    }, {RatePolicy::Query});

    // Reader & Admin WebSocket Wake Streams
    router.add_websocket(wire::routes::InboxStream, http::WebSocketHandler{
        .authorize = [&runtime](const http::Request& req, http::Response& reject_resp) {
            try {
                if (runtime.optional_reader_pooled(req, pg::DbClass::AuthSession).has_value()) {
                    return true;
                }
            } catch (...) {}
            reject_resp = http::Response::aeds_error(401, "Authentication required.", {}, req.trace_id);
            return false;
        },
        .on_open = [&runtime](std::shared_ptr<http::WebSocketConnection> ws, const http::Request& req) {
            try {
                if (auto reader = runtime.optional_reader_pooled(req, pg::DbClass::AuthSession)) {
                    runtime.inbox_hub.register_reader_socket(reader->uuid, std::move(ws));
                }
            } catch (...) {
                ws->close(1011, "unavailable");
            }
        },
        .on_message = [](std::shared_ptr<http::WebSocketConnection>, std::span<const std::uint8_t>, bool) {},
        .on_close = [&runtime](std::shared_ptr<http::WebSocketConnection> ws) {
            runtime.inbox_hub.unregister_reader_socket(ws);
        }
    }, false);

    router.add_websocket(wire::routes::AdminInboxQueueWake, http::WebSocketHandler{
        .authorize = [&runtime](const http::Request& req, http::Response& reject_resp) {
            try {
                (void)runtime.require_admin_pooled(req, false, pg::DbClass::AuthSession);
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

    // =========================================================================
    // E. ADMIN COMMENT MODERATION & ADMIN INBOX
    // =========================================================================
    add_admin_route(router, runtime, Method::Get, wire::routes::AdminCommentQueue, [&runtime](pg::PgConnection& db, const AuthenticatedActor& admin, const http::Request& req) {
        auto ac_q = req.query_bounded("afterComment", 19);
        auto aa_q = req.query_bounded("afterArticle", 12);
        std::optional<std::int64_t> after_comment;
        std::optional<std::int32_t> after_article;
        if (ac_q.has_value() || aa_q.has_value()) {
            if (!ac_q || !aa_q) throw BusinessError(Rejection::Invalid, "Incomplete moderation queue cursor.");
            after_comment = parse_int<std::int64_t>(*ac_q, true);
            auto aa_v = parse_int<std::int64_t>(*aa_q, true);
            if (!after_comment || *after_comment <= 0 || !aa_v || *aa_v <= 0 || *aa_v > 0x7fffffff) {
                throw BusinessError(Rejection::Invalid, "Invalid moderation queue cursor.");
            }
            after_article = static_cast<std::int32_t>(*aa_v);
        }
        pg::PgResult rows;
        if (after_comment && after_article) {
            rows = db.query_args("SELECT c.article_id, c.id, c.created_at, c.display_name, c.body "
                "FROM public.comment c "
                "WHERE c.moderation_status = 0 AND NOT c.deleted AND (c.id, c.article_id) > ($1, $2) "
                "ORDER BY c.id ASC, c.article_id ASC LIMIT 25",
                *after_comment, *after_article);
        } else {
            rows = db.query(
                "SELECT c.article_id, c.id, c.created_at, c.display_name, c.body "
                "FROM public.comment c "
                "WHERE c.moderation_status = 0 AND NOT c.deleted "
                "ORDER BY c.id ASC, c.article_id ASC LIMIT 25");
        }
        const bool has_more = rows.row_count() > 24;
        const std::size_t cnt = std::min<std::size_t>(24, rows.row_count());
        auto w = wire::Writer::for_aeds_frame();
        w.boolean(has_more);
        w.i32(static_cast<std::int32_t>(cnt));
        for (std::size_t i = 0; i < cnt; ++i) {
            const auto& r = rows[i];
            w.i32(r[0].as_i32());
            w.i64(r[1].as_i64());
            w.i64(r[2].as_unix_ms());
            w.text(r[3].as_str(), wire::limits::PublicCommentHandleBytes);
            w.text(r[4].as_str(), wire::limits::AdminCommentQueueBodyBytes);
        }
        auto resp = http::Response::aeds_owned(wire::Aeds::seal_writer(std::move(w), wire::FrameType::AdminCommentQueue));
        resp.set_no_store();
        resp.set_header(wire::headers::AdminPermissionSession, admin.permission_session);
        if (runtime.capabilities.admin_comment_batch) {
            resp.set_header(wire::headers::AdminModerationBatchEnabled, "1");
        }
        return resp;
    });

    router.add(Method::Post, wire::routes::AdminModerationClaim, [&runtime](const http::Request& req) {
        auto creq = wire::Aeds::decode_record<wire::AdminModerationClaimRequest>(
            req.require_aeds_body(wire::limits::AdminModerationClaimRequestFrameBytes),
            wire::limits::AdminModerationClaimRequestFrameBytes);
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, false);

        auto raw_tok = crypto::random_bytes(32);
        std::string claim_tok = base64url_encode(raw_tok);
        auto claim_dig = crypto::Sha384::hash(raw_tok);
        const std::int64_t exp_ms = unix_ms_now() + 2 * 60 * 1000LL;
        wire::AdminModerationClaim claim{};

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 2> cp = {pg::PgParam::i32(creq.article_id), pg::PgParam::i64(creq.comment_id)};
            auto crows = db.query(
                "SELECT moderation_status, moderation_version FROM public.comment "
                "WHERE article_id = $1 AND id = $2 FOR UPDATE",
                cp);
            if (crows.empty()) throw BusinessError(Rejection::NotFound, "Comment not found.");
            if (crows[0][0].as_i32() != 0) throw BusinessError(Rejection::Conflict, "Comment already moderated.");
            std::int64_t cver = crows[0][1].as_i64();

            // V2 non-overwriting 2-minute claim lock: reject if actively held by another moderator
            auto existing_claim = db.query(
                "SELECT principal_id FROM public.admin_comment_claim "
                "WHERE article_id = $1 AND comment_id = $2 AND expires_at > pg_catalog.clock_timestamp() FOR UPDATE", cp);
            if (!existing_claim.empty() && existing_claim[0][0].as_uuid() != admin.uuid) {
                throw BusinessError(Rejection::Conflict, "Comment is currently claimed by another moderator.");
            }

            auto vrows = db.query_args("INSERT INTO public.admin_comment_claim "
                "(article_id, comment_id, principal_id, session_digest, admin_generation, claim_digest, "
                " claim_generation, claim_version, claimed_comment_version, expires_at, state) "
                "VALUES ($1, $2, $3, $4, $5, $6, 1, 1, $7, $8, 1) "
                "ON CONFLICT (article_id, comment_id) DO UPDATE SET "
                "principal_id = EXCLUDED.principal_id, session_digest = EXCLUDED.session_digest, "
                "admin_generation = EXCLUDED.admin_generation, claim_digest = EXCLUDED.claim_digest, "
                "claim_generation = public.admin_comment_claim.claim_generation + 1, "
                "claim_version = public.admin_comment_claim.claim_version + 1, "
                "claimed_comment_version = EXCLUDED.claimed_comment_version, "
                "expires_at = EXCLUDED.expires_at, state = 1 "
                "RETURNING claim_generation, claim_version",
                creq.article_id,
                creq.comment_id,
                admin.uuid,
                admin.token_digest,
                admin.generation,
                claim_dig,
                cver,
                pg::PgTimestamptz{exp_ms});

            claim = wire::AdminModerationClaim{
                creq.article_id, creq.comment_id, cver, claim_tok,
                vrows[0][0].as_i64(), vrows[0][1].as_i64(), exp_ms
            };
        });

        return aeds_no_store(claim);
    }, {RatePolicy::Command, true});

    router.add(Method::Post, wire::routes::AdminModerationDecision, [&runtime](const http::Request& req) {
        auto dec = wire::Aeds::decode_record<wire::AdminModerationDecision>(
            req.require_aeds_body(wire::limits::AdminModerationDecisionFrameBytes),
            wire::limits::AdminModerationDecisionFrameBytes);
        if (dec.expected_status != 0 || (dec.decision != 1 && dec.decision != 2) || dec.reason.empty()) {
            throw BusinessError(Rejection::Invalid, "Invalid moderation decision parameters.");
        }
        auto raw_claim = base64url_decode(dec.claim_token);
        if (!raw_claim || raw_claim->size() != 32) {
            throw BusinessError(Rejection::Invalid, "Invalid moderation claim token.");
        }
        auto claim_dig = crypto::Sha384::hash(*raw_claim);
        wire::AdminModerationIntent intent{
            dec.article_id, dec.comment_id, dec.expected_status, dec.decision, dec.reason
        };
        auto stepup_fp = crypto::Sha384::hash(wire::Aeds::encode_record(intent));

        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, true);
        auto proof_hdr = req.header(wire::headers::MfaProof);
        auto proof_raw = (proof_hdr && !proof_hdr->empty()) ? base64url_decode(*proof_hdr) : std::nullopt;
        if (!proof_raw || proof_raw->size() != 32) {
            return http::Response::aeds_error(428, "MFA_PROOF_REQUIRED", {}, req.trace_id);
        }
        const auto proof_dig = crypto::Sha384::hash(*proof_raw);
        sec::secure_zero(*proof_raw);

        bool need_proof = false;
        bool proof_consumed = false;
        bool claim_found = false;
        std::vector<std::uint8_t> stored_claim_dig;
        std::int64_t stored_claim_gen = 0;
        std::int64_t stored_claim_ver = 0;
        bool comment_found = false;
        std::int32_t comment_status = -1;
        std::int64_t comment_ver = 0;
        std::optional<Uuid> reply_notice_recipient;
        std::string reply_notice_subj;
        std::string reply_notice_body;

        const std::array<pg::PgParam, 6> p_proof = {
            pg::PgParam::bytea_view(proof_dig),
            pg::PgParam::uuid(admin.uuid),
            pg::PgParam::bytea_view(admin.token_digest),
            pg::PgParam::i64(admin.generation),
            pg::PgParam::i32(static_cast<std::int32_t>(AdminStepUpAction::ModerateComment)),
            pg::PgParam::bytea_view(stepup_fp),
        };
        const std::array<pg::PgParam, 3> p_claim = {
            pg::PgParam::i32(dec.article_id), pg::PgParam::i64(dec.comment_id), pg::PgParam::uuid(admin.uuid),
        };
        const std::array<pg::PgParam, 2> p_cmt = {
            pg::PgParam::i32(dec.article_id), pg::PgParam::i64(dec.comment_id),
        };
        std::array<pg::PgPipelineItem, 4> pre_pipe{};
        std::size_t npre = 0;
        pre_pipe[npre++] = {
            "DELETE FROM public.admin_step_up WHERE digest = $1 AND principal_id = $2 AND session_digest = $3 "
            "AND generation = $4 AND kind = 2 AND action = $5 AND body_digest = $6 "
            "AND expires_at > pg_catalog.clock_timestamp() RETURNING 1",
            p_proof,
            [&](const pg::PgRowView&) { proof_consumed = true; },
            false,
        };
        pre_pipe[npre++] = {
            "SELECT claim_digest, claim_generation, claim_version "
            "FROM public.admin_comment_claim "
            "WHERE article_id = $1 AND comment_id = $2 AND principal_id = $3 "
            "  AND expires_at > pg_catalog.clock_timestamp() FOR UPDATE",
            p_claim,
            [&](const pg::PgRowView& rv) {
                if (rv.size() >= 3) {
                    claim_found = true;
                    stored_claim_dig = rv.as_bytes(0);
                    stored_claim_gen = rv.as_i64(1);
                    stored_claim_ver = rv.as_i64(2);
                }
            },
            false,
        };
        pre_pipe[npre++] = {
            "SELECT moderation_status, moderation_version FROM public.comment "
            "WHERE article_id = $1 AND id = $2 FOR UPDATE",
            p_cmt,
            [&](const pg::PgRowView& rv) {
                if (rv.size() >= 2) {
                    comment_found = true;
                    comment_status = rv.as_i32(0);
                    comment_ver = rv.as_i64(1);
                }
            },
            false,
        };
        if (dec.decision == 1) {
            pre_pipe[npre++] = {
                "SELECT p_own.user_id, c.display_name, LEFT(c.body, 300), a.title, c_own.user_id "
                "FROM public.comment c "
                "JOIN public.comment_account_owner c_own ON c_own.article_id = c.article_id AND c_own.comment_id = c.id "
                "JOIN public.comment_account_owner p_own ON p_own.article_id = c.article_id AND p_own.comment_id = c.parent_id "
                "JOIN public.article a ON a.id = c.article_id "
                "WHERE c.article_id = $1 AND c.id = $2 AND c.parent_id IS NOT NULL",
                p_cmt,
                [&](const pg::PgRowView& rv) {
                    if (rv.size() >= 5 && !reply_notice_recipient.has_value()) {
                        const Uuid rec = rv.as_uuid(0);
                        const Uuid auth = rv.as_uuid(4);
                        if (rec != auth) {
                            reply_notice_recipient = rec;
                            reply_notice_subj = std::format("New reply on: {}", rv.as_str(3).substr(0, 120));
                            reply_notice_body = std::format("{} replied to your comment:\n\n{}", rv.as_str(1), rv.as_str(2));
                        }
                    }
                },
                false,
            };
        }

        // Collapse 7-10 sequential PG RTTs into 2 RTTs (prelude proof+claim+comment+notice lookup -> fused write+notice+COMMIT).
        runtime.lease.run_protected_tx_with_prelude_on(
            conn.get(), std::span<const pg::PgPipelineItem>(pre_pipe.data(), npre),
            [&](pg::PgConnection&, pg::PgTransaction& tx) {
            if (!proof_consumed) {
                need_proof = true;
                return;
            }
            if (!claim_found || !crypto::fixed_time_equals(stored_claim_dig, claim_dig) ||
                stored_claim_gen != dec.claim_generation || stored_claim_ver != dec.claim_version) {
                throw BusinessError(Rejection::Conflict, "Moderation claim expired or superseded.");
            }
            if (!comment_found || comment_status != 0 || comment_ver != dec.comment_version) {
                throw BusinessError(Rejection::Conflict, "Comment moderation state changed concurrently.");
            }

            const std::int64_t next_ver = dec.comment_version + 1;
            const std::array<pg::PgParam, 4> p_upd = {
                pg::PgParam::i16(static_cast<std::int16_t>(dec.decision)),
                pg::PgParam::i32(dec.article_id),
                pg::PgParam::i64(dec.comment_id),
                pg::PgParam::i64(dec.comment_version),
            };
            const std::array<pg::PgParam, 6> p_mod = {
                pg::PgParam::i32(dec.article_id),
                pg::PgParam::i64(dec.comment_id),
                pg::PgParam::uuid(admin.uuid),
                pg::PgParam::i16(static_cast<std::int16_t>(dec.decision)),
                pg::PgParam::text_view(dec.reason),
                pg::PgParam::i64(next_ver),
            };
            std::string rec_str;
            std::array<pg::PgParam, 7> p_notice{};
            std::array<pg::PgPipelineItem, 5> fin_pipe{};
            std::size_t nfin = 0;
            fin_pipe[nfin++] = {
                "UPDATE public.comment SET moderation_status = $1, moderation_version = moderation_version + 1 "
                "WHERE article_id = $2 AND id = $3 AND moderation_status = 0 AND moderation_version = $4",
                p_upd, {}, true,
            };
            fin_pipe[nfin++] = {
                "INSERT INTO public.admin_comment_moderation "
                "(article_id, comment_id, principal_id, previous_status, next_status, reason, happened_at, comment_version) "
                "VALUES ($1, $2, $3, 0, $4, $5, pg_catalog.clock_timestamp(), $6)",
                p_mod, {}, true,
            };
            fin_pipe[nfin++] = {
                "DELETE FROM public.admin_comment_claim WHERE article_id = $1 AND comment_id = $2",
                p_cmt, {}, true,
            };
            if (reply_notice_recipient.has_value()) {
                rec_str = reply_notice_recipient->to_string();
                p_notice = {
                    pg::PgParam::uuid(*reply_notice_recipient),
                    pg::PgParam::text_view(reply_notice_subj),
                    pg::PgParam::text_view(reply_notice_body),
                    pg::PgParam::i32(dec.article_id),
                    pg::PgParam::i64(dec.comment_id),
                    pg::PgParam::i64(next_ver),
                    pg::PgParam::text_view(rec_str),
                };
                fin_pipe[nfin++] = {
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
                    p_notice, {}, true,
                };
                fin_pipe[nfin++] = {
                    "UPDATE public.inbox_conversation c SET last_message_id = n.message_id "
                    "FROM public.comment_reply_notice n "
                    "WHERE n.article_id = $1 AND n.reply_id = $2 AND c.id = n.conversation_id AND c.last_message_id IS NULL",
                    p_cmt, {}, true,
                };
            }
            runtime.lease.require_current();
            tx.commit_fused_discard(std::span<const pg::PgPipelineItem>(fin_pipe.data(), nfin));
        });

        if (need_proof) {
            return http::Response::aeds_error(428, "MFA_PROOF_REQUIRED", {}, req.trace_id);
        }
        if (reply_notice_recipient.has_value()) {
            runtime.inbox_hub.notify_reader(*reply_notice_recipient, wire::Aeds::empty_success_frame_view());
        }
        return aeds_empty_no_store(admin.permission_session);
    }, {RatePolicy::Command, true});

    // Admin Inbox Reply & Status
    router.add(Method::Post, wire::routes::AdminInboxReply, [&runtime](const http::Request& req) {
        auto id_sv = req.route_param("id");
        auto conv_id = id_sv ? parse_int<std::int64_t>(*id_sv, true) : std::nullopt;
        if (!conv_id || *conv_id <= 0) throw BusinessError(Rejection::NotFound, "Conversation not found.");
        std::string body = contracts::decode_admin_inbox_reply_frame(req.require_aeds_body(32768));
        auto mut_id = req.header(wire::headers::ClientMutationId).value_or("admin-reply");
        auto fp = crypto::Sha384::hash(std::format("admin-reply|{}|{}", *conv_id, body));

        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, false);
        contracts::InboxMessageWireItem out_msg{};
        Uuid reader_uuid{};

        const bool has_pow = req.header(wire::headers::PowProof).has_value();
        std::array<std::uint8_t, 48> pow_dig{};
        if (has_pow) {
            pow_dig = runtime.verify_scoped_pow_digest(req, std::format("admin-inbox-reply:{}:{}", admin.uuid.to_string(), *conv_id));
        }

        bool conv_found = false;
        const std::array<pg::PgParam, 1> p_conv = {pg::PgParam::i64(*conv_id)};
        const std::array<pg::PgPipelineItem, 1> pre_pipe = {{
            {
                "SELECT account_id FROM public.inbox_conversation WHERE id = $1 FOR UPDATE",
                p_conv,
                [&](const pg::PgRowView& rv) {
                    if (rv.size() >= 1) {
                        conv_found = true;
                        reader_uuid = rv.as_uuid(0);
                    }
                },
                false,
            },
        }};

        // Collapse 8 sequential PG RTTs into 2 RTTs (prelude conversation lock -> fused admin reply CTE + COMMIT).
        runtime.lease.run_protected_tx_with_prelude_on(conn.get(), pre_pipe, [&](pg::PgConnection&, pg::PgTransaction& tx) {
            if (!conv_found) throw BusinessError(Rejection::NotFound, "Conversation not found.");
            const std::string reader_str = reader_uuid.to_string();
            std::int64_t msg_id = 0;
            std::int64_t sent_ms = 0;
            auto on_msg = [&](const pg::PgRowView& rv) {
                if (rv.size() >= 2) {
                    msg_id = rv.as_i64(0);
                    sent_ms = rv.as_unix_ms(1);
                }
            };
            static constexpr std::string_view kUpdConvSql =
                "UPDATE public.inbox_conversation c "
                "SET last_message_id = m.id, status = 1, last_message_at = m.sent_at "
                "FROM (SELECT id, sent_at FROM public.inbox_message WHERE conversation_id = $1 AND sender = 1 ORDER BY id DESC LIMIT 1) m "
                "WHERE c.id = $1 AND m.id > COALESCE(c.last_message_id, 0)";

            if (has_pow) {
                const std::array<pg::PgParam, 9> p_rep = {
                    pg::PgParam::bytea_view(pow_dig),
                    pg::PgParam::i64(*conv_id),
                    pg::PgParam::text_view(body),
                    pg::PgParam::uuid(admin.uuid),
                    pg::PgParam::text_view(mut_id),
                    pg::PgParam::bytea_view(fp),
                    pg::PgParam::bytea_view(admin.token_digest),
                    pg::PgParam::uuid(reader_uuid),
                    pg::PgParam::text_view(reader_str),
                };
                const std::array<pg::PgPipelineItem, 2> fin_pipe = {{
                    {
                        "WITH pow_ok AS ("
                        "  INSERT INTO public.scoped_pow_consumed (digest, expires_at) "
                        "  VALUES ($1, pg_catalog.clock_timestamp() + interval '10 minutes') "
                        "  ON CONFLICT DO NOTHING RETURNING 1 AS ok"
                        "), msg AS ("
                        "  INSERT INTO public.inbox_message (conversation_id, sender, is_internal, body, sent_at) "
                        "  SELECT $2, 1, false, $3, pg_catalog.clock_timestamp() FROM pow_ok RETURNING id, sent_at"
                        "), adm AS ("
                        "  INSERT INTO public.inbox_admin_reply "
                        "    (principal_id, command_id, fingerprint, session_reference, conversation_id, message_id) "
                        "  SELECT $4, $5, $6, $7, $2, msg.id FROM msg ON CONFLICT DO NOTHING"
                        "), deliv AS ("
                        "  INSERT INTO public.inbox_delivery (account_id, last_sequence) "
                        "  SELECT $8, 1 FROM msg "
                        "  ON CONFLICT (account_id) DO UPDATE SET last_sequence = public.inbox_delivery.last_sequence + 1 "
                        "  RETURNING last_sequence"
                        "), ev AS ("
                        "  INSERT INTO public.inbox_event (account_id, sequence, kind, conversation_id, message_id, occurred_at) "
                        "  SELECT $8, deliv.last_sequence, 13::smallint, $2, msg.id, msg.sent_at FROM msg CROSS JOIN deliv"
                        "), wake AS ("
                        "  SELECT pg_catalog.pg_notify('fsus_inbox_wake', $9) FROM msg"
                        ") SELECT msg.id, msg.sent_at FROM msg",
                        p_rep, on_msg, false,
                    },
                    {kUpdConvSql, p_conv, {}, true},
                }};
                runtime.lease.require_current();
                tx.commit_fused_discard(fin_pipe);
                if (msg_id == 0) {
                    throw BusinessError(Rejection::Conflict, "Proof-of-work challenge was already consumed.");
                }
            } else {
                const std::array<pg::PgParam, 8> p_rep = {
                    pg::PgParam::i64(*conv_id),
                    pg::PgParam::text_view(body),
                    pg::PgParam::uuid(admin.uuid),
                    pg::PgParam::text_view(mut_id),
                    pg::PgParam::bytea_view(fp),
                    pg::PgParam::bytea_view(admin.token_digest),
                    pg::PgParam::uuid(reader_uuid),
                    pg::PgParam::text_view(reader_str),
                };
                const std::array<pg::PgPipelineItem, 2> fin_pipe = {{
                    {
                        "WITH msg AS ("
                        "  INSERT INTO public.inbox_message (conversation_id, sender, is_internal, body, sent_at) "
                        "  VALUES ($1, 1, false, $2, pg_catalog.clock_timestamp()) RETURNING id, sent_at"
                        "), adm AS ("
                        "  INSERT INTO public.inbox_admin_reply "
                        "    (principal_id, command_id, fingerprint, session_reference, conversation_id, message_id) "
                        "  SELECT $3, $4, $5, $6, $1, msg.id FROM msg ON CONFLICT DO NOTHING"
                        "), deliv AS ("
                        "  INSERT INTO public.inbox_delivery (account_id, last_sequence) VALUES ($7, 1) "
                        "  ON CONFLICT (account_id) DO UPDATE SET last_sequence = public.inbox_delivery.last_sequence + 1 "
                        "  RETURNING last_sequence"
                        "), ev AS ("
                        "  INSERT INTO public.inbox_event (account_id, sequence, kind, conversation_id, message_id, occurred_at) "
                        "  SELECT $7, deliv.last_sequence, 13::smallint, $1, msg.id, msg.sent_at FROM msg CROSS JOIN deliv"
                        "), wake AS ("
                        "  SELECT pg_catalog.pg_notify('fsus_inbox_wake', $8) FROM msg"
                        ") SELECT msg.id, msg.sent_at FROM msg",
                        p_rep, on_msg, false,
                    },
                    {kUpdConvSql, p_conv, {}, true},
                }};
                runtime.lease.require_current();
                tx.commit_fused_discard(fin_pipe);
            }
            out_msg = contracts::InboxMessageWireItem{
                msg_id, *conv_id, 1, sent_ms, body, "FsusBlog", false
            };
        });

        runtime.inbox_hub.notify_reader(reader_uuid, wire::Aeds::empty_success_frame_view());
        auto resp = http::Response::aeds_owned(contracts::encode_inbox_message_frame(out_msg));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Command, true});

    router.add(Method::Post, wire::routes::AdminInboxStatus, [&runtime](const http::Request& req) {
        auto id_sv = req.route_param("id");
        auto conv_id = id_sv ? parse_int<std::int64_t>(*id_sv, true) : std::nullopt;
        if (!conv_id || *conv_id <= 0) throw BusinessError(Rejection::NotFound, "Conversation not found.");
        auto [next_status, reason] = contracts::decode_admin_inbox_status_frame(req.require_aeds_body(4096));

        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, false);
        std::int32_t prev_status = 0;

        const bool has_pow = req.header(wire::headers::PowProof).has_value();
        std::array<std::uint8_t, 48> pow_dig{};
        if (has_pow) {
            pow_dig = runtime.verify_scoped_pow_digest(req, std::format("admin-inbox-status:{}:{}", admin.uuid.to_string(), *conv_id));
        }

        bool pow_consumed = !has_pow;
        bool conv_found = false;
        std::string conv_xmin;
        const std::array<pg::PgParam, 1> p_pow = {pg::PgParam::bytea_view(pow_dig)};
        const std::array<pg::PgParam, 1> p_conv = {pg::PgParam::i64(*conv_id)};
        std::array<pg::PgPipelineItem, 2> pre_pipe{};
        std::size_t npre = 0;
        if (has_pow) {
            pre_pipe[npre++] = {
                "INSERT INTO public.scoped_pow_consumed (digest, expires_at) "
                "VALUES ($1, pg_catalog.clock_timestamp() + interval '10 minutes') ON CONFLICT DO NOTHING RETURNING 1",
                p_pow,
                [&](const pg::PgRowView&) { pow_consumed = true; },
                false,
            };
        }
        pre_pipe[npre++] = {
            "SELECT status, xmin::text FROM public.inbox_conversation WHERE id = $1 FOR UPDATE",
            p_conv,
            [&](const pg::PgRowView& rv) {
                if (rv.size() >= 2) {
                    conv_found = true;
                    prev_status = rv.as_i32(0);
                    conv_xmin = rv.as_str(1);
                }
            },
            false,
        };

        // Collapse 5-6 sequential PG RTTs into 2 RTTs (prelude PoW+lock -> fused status update + audit + COMMIT).
        runtime.lease.run_protected_tx_with_prelude_on(
            conn.get(), std::span<const pg::PgPipelineItem>(pre_pipe.data(), npre),
            [&](pg::PgConnection&, pg::PgTransaction& tx) {
            if (!pow_consumed) {
                throw BusinessError(Rejection::Conflict, "Proof-of-work challenge was already consumed.");
            }
            if (!conv_found) throw BusinessError(Rejection::NotFound, "Conversation not found.");
            if (auto exp_ver = req.header(wire::headers::AdminInboxVersion); exp_ver && !exp_ver->empty() && conv_xmin != *exp_ver) {
                throw BusinessError(Rejection::Conflict, "Conversation state changed concurrently.");
            }
            if (prev_status == next_status) return;

            const std::array<pg::PgParam, 2> p_upd = {
                pg::PgParam::i16(static_cast<std::int16_t>(next_status)), pg::PgParam::i64(*conv_id),
            };
            const std::array<pg::PgParam, 6> p_aud = {
                pg::PgParam::i64(*conv_id),
                pg::PgParam::uuid(admin.uuid),
                pg::PgParam::bytea_view(admin.token_digest),
                pg::PgParam::i16(static_cast<std::int16_t>(prev_status)),
                pg::PgParam::i16(static_cast<std::int16_t>(next_status)),
                pg::PgParam::text_view(reason),
            };
            const std::array<pg::PgPipelineItem, 2> fin_pipe = {{
                {"UPDATE public.inbox_conversation SET status = $1 WHERE id = $2", p_upd, {}, true},
                {
                    "INSERT INTO public.inbox_admin_status "
                    "(conversation_id, principal_id, session_reference, previous_status, current_status, reason, happened_at) "
                    "VALUES ($1, $2, $3, $4, $5, $6, pg_catalog.clock_timestamp())",
                    p_aud, {}, true,
                },
            }};
            runtime.lease.require_current();
            tx.commit_fused_discard(fin_pipe);
        });

        auto resp = http::Response::aeds_owned(
            contracts::encode_admin_inbox_status_result_frame(prev_status, next_status));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Command, true});

    map_authoring_extended_endpoints(router, runtime);
    map_media_and_export_endpoints(router, runtime);
    map_admin_governance_endpoints(router, runtime);
    map_comments_extended_endpoints(router, runtime);
    map_proofs_appearance_plugin_endpoints(router, runtime);
    map_v1_moderation_filter_endpoints(router, runtime);
    map_v1_zk_comments_endpoints(router, runtime);
    map_v1_waf_challenge_audit_endpoints(router, runtime);
    map_v1_cluster_ops_telemetry_endpoints(router, runtime);
    map_v1_plugins_themes_vault_ssr_endpoints(router, runtime);
}

// =============================================================================
// Scheduled Publishing Tick (Stage Missing Media Outside Protected Transaction)
// =============================================================================
void run_scheduled_publish_tick(ServerRuntimeContext& runtime) {
    if (!runtime.lease.is_current()) return;
    bool published_any = false;
    {
        auto conn = std::optional{runtime.pool.acquire(pg::DbClass::Background)};
        auto has_work = conn->get().scalar(
            "SELECT EXISTS (SELECT 1 FROM public.article_schedule WHERE due_at <= pg_catalog.clock_timestamp()) "
            "    OR EXISTS (SELECT 1 FROM public.scoped_pow_consumed WHERE expires_at < pg_catalog.clock_timestamp())");
        if (has_work && has_work->as_bool()) {
            StagedPublicationMedia staged;
            {
                std::vector<PublicationMediaManifestEntry> sched_manifest;
                auto mrows = conn->get().query(
                    "WITH due AS ("
                    "  SELECT s.article_id, s.revision "
                    "  FROM public.article_schedule s "
                    "  JOIN public.article a ON a.id = s.article_id "
                    "  WHERE s.due_at <= pg_catalog.clock_timestamp() AND NOT a.deleted AND a.revision = s.revision "
                    "  ORDER BY s.due_at ASC, s.article_id ASC LIMIT 5"
                    ") "
                    "SELECT m.id, m.content_hash, m.length "
                    "FROM due d "
                    "JOIN public.article_revision_media arm ON arm.article_id = d.article_id AND arm.revision = d.revision "
                    "JOIN public.private_media m ON m.id = arm.asset_id "
                    "WHERE m.phase = 1 "
                    "ORDER BY d.article_id ASC, arm.asset_id ASC LIMIT 160");
                sched_manifest.reserve(mrows.rows.size());
                for (const auto& r : mrows.rows) {
                    auto h = r[1].as_bytes();
                    if (h.size() != 48) continue;
                    PublicationMediaManifestEntry e{};
                    e.asset_id = r[0].as_uuid();
                    std::memcpy(e.content_hash.data(), h.data(), 48);
                    e.expected_length = r[2].as_i32();
                    sched_manifest.push_back(e);
                }
                const auto missing = find_missing_publication_media(runtime, sched_manifest);
                if (!missing.empty()) {
                    // Release pooled connection before bulk staging copy so unrelated DB work progresses.
                    conn.reset();
                    staged = stage_publication_media_files(runtime, missing);
                    if (runtime.test_media_after_stage_before_commit_hook) {
                        runtime.test_media_after_stage_before_commit_hook(0, 0);
                    }
                    if (!runtime.lease.is_current()) return;
                    conn.emplace(runtime.pool.acquire(pg::DbClass::Background));
                }
            }

            runtime.lease.run_protected_on(conn->get(), [&](pg::PgConnection& db) {
                auto due_rows = db.query(
                    "SELECT s.article_id, s.revision, s.actor_id, s.command_id, a.publication_count "
                    "FROM public.article_schedule s "
                    "JOIN public.article a ON a.id = s.article_id "
                    "WHERE s.due_at <= pg_catalog.clock_timestamp() AND NOT a.deleted AND a.revision = s.revision "
                    "ORDER BY s.due_at ASC, s.article_id ASC "
                    "FOR UPDATE SKIP LOCKED LIMIT 5");
                ScheduledTransparencyHead scheduled_head;
                bool defer_proofs = false;
                if (due_rows.rows.size() > 1 && runtime.capabilities.native_v2_signing_enabled) {
                    const auto exists = db.scalar("SELECT EXISTS (SELECT 1 FROM public.publication_transparency_head WHERE singleton)");
                    defer_proofs = exists && exists->as_bool();
                }
                for (const auto& r : due_rows.rows) {
                    std::int32_t aid = r[0].as_i32();
                    std::int64_t rev = r[1].as_i64();
                    Uuid actor_id = r[2].as_uuid();
                    Uuid cmd_id = r[3].as_uuid();
                    std::int32_t next_pub_no = r[4].as_i32() + 1;

                    // Defer any newly-due article whose missing blobs were not yet staged so bulk copies never enter the tx.
                    if (!all_publication_media_ready_or_staged(runtime, db, aid, rev, &staged)) {
                        continue;
                    }

                    std::array<pg::PgParam, 1> dp = {pg::PgParam::i32(aid)};
                    auto prev_pub = db.scalar("SELECT publication_id FROM public.article_publication WHERE article_id = $1", dp);
                    const std::int64_t pub_ts_ms = unix_ms_now();

                    db.execute_args("UPDATE public.article SET published_revision = $1, publication_count = $2, "
                        "updated_at = pg_catalog.clock_timestamp() WHERE id = $3",
                        rev, next_pub_no, aid);
                    auto pub_id_c = db.scalar_args("INSERT INTO public.article_publication (article_id, revision, publication_no, published_at) "
                        "VALUES ($3, $1, $2, $4) "
                        "ON CONFLICT (article_id) DO UPDATE SET "
                        "publication_id = nextval(pg_get_serial_sequence('public.article_publication', 'publication_id')), "
                        "revision = EXCLUDED.revision, publication_no = EXCLUDED.publication_no, "
                        "published_at = EXCLUDED.published_at RETURNING publication_id",
                        rev, next_pub_no, aid, pg::PgTimestamptz{pub_ts_ms});
                    std::int64_t pub_id = pub_id_c ? pub_id_c->as_i64() : 1;

                    auto ev_no = db.scalar("SELECT COALESCE(MAX(event_no), 0) + 1 FROM public.article_publication_history WHERE article_id = $1", dp)->as_i32(1);
                    std::string hist_kind = prev_pub ? "replace" : "publish";
                    db.execute_args("INSERT INTO public.article_publication_history "
                        "(article_id, event_no, revision, publication_no, publication_id, supersedes_id, kind, reason, happened_at, actor_id, command_id) "
                        "VALUES ($1, $2, $3, $4, $5, $6, $7, 'scheduled-publish', $8, $9, $10) ON CONFLICT DO NOTHING",
                        aid,
                        ev_no,
                        rev,
                        next_pub_no,
                        pub_id,
                        prev_pub ? pg::PgParam::i64(prev_pub->as_i64()) : pg::PgParam::null(pg::oid::Int8),
                        hist_kind,
                        pg::PgTimestamptz{pub_ts_ms},
                        actor_id,
                        cmd_id);
                    if (runtime.capabilities.native_v2_signing_enabled) {
                        db.execute_args("INSERT INTO public.article_revision_rights "
                            "(article_id, revision, enabled, license_type, copyright_holder, copyright_year, rights_statement, "
                            " attribution_template, copy_policy, max_excerpt_chars, allow_code_copy, show_public_badge, proof_binding_enabled) "
                            "VALUES ($1, $2, true, 'AllRightsReserved', '', EXTRACT(YEAR FROM (pg_catalog.clock_timestamp() AT TIME ZONE 'UTC'))::int, '', '', 'excerpt', 300, true, true, true) "
                            "ON CONFLICT (article_id, revision) DO NOTHING",
                            aid, rev);
                    }
                    auto rgt_id_c = db.scalar_args("INSERT INTO public.article_publication_rights (article_id, publication_id, revision) "
                        "SELECT $1, $2, $3 FROM public.article_revision_rights WHERE article_id = $1 AND revision = $3 "
                        "ON CONFLICT DO NOTHING RETURNING id",
                        aid, pub_id, rev);
                    db.execute_args(
                        "INSERT INTO public.article_publication_backdrop (article_id, publication_id, revision, baked_pack, baked_sha384) "
                        "SELECT $1, $2, $3, baked_pack, baked_sha384 FROM public.article_revision_backdrop "
                        "WHERE article_id = $1 AND revision = $3 ON CONFLICT (article_id, publication_id) DO NOTHING",
                        aid, pub_id, rev);
                    std::int64_t rights_snapshot_id = rgt_id_c ? rgt_id_c->as_i64() : 0;
                    db.execute("INSERT INTO public.comment_public_write (article_id) VALUES ($1) ON CONFLICT DO NOTHING", dp);
                    materialize_publication_media(runtime, db, aid, pub_id, rev, &staged);
                    auto ob_id_c = db.scalar_args("INSERT INTO public.blog_outbox (article_id, revision, kind, processed_at) VALUES ($1, $2, 'publish', pg_catalog.clock_timestamp()) RETURNING id",
                        aid, rev);
                    std::int64_t outbox_id = ob_id_c ? ob_id_c->as_i64() : 0;
                    record_publication_proof_v2(
                        runtime, db, aid, pub_id, rev, next_pub_no, pub_ts_ms,
                        hist_kind, rights_snapshot_id, outbox_id,
                        defer_proofs ? &scheduled_head : nullptr);
                    db.execute("DELETE FROM public.article_schedule WHERE article_id = $1", dp);
                    published_any = true;
                }
                scheduled_head.finish(db);
                db.execute("DELETE FROM public.scoped_pow_consumed WHERE expires_at < pg_catalog.clock_timestamp()");
            });
        }
    }
    if (published_any) runtime.publications.request_background_refresh();
}

// =============================================================================
// BackgroundWorkers: Scheduled Publishing, Async Document Exports, Author Text
// Rebuild, Media Orphan GC, 10s SiteTraffic Flush, 30s HotArticles Refresh,
// 29-day Traffic Prune & Dedicated PG LISTEN fsus_v2_inbox Dispatcher
// =============================================================================
struct BackgroundWorkers::Impl {
    ServerRuntimeContext& runtime;
    std::atomic<bool> stop_flag{false};
    std::jthread worker;
    std::jthread listen_worker;
    std::jthread export_worker;
    std::jthread vault_worker;
    std::jthread snapshot_worker;

    explicit Impl(ServerRuntimeContext& rt) : runtime(rt) {}

    void loop() {
        std::uint64_t tick = 0;
        while (!stop_flag.load(std::memory_order_acquire)) {
            for (int i = 0; i < 20 && !stop_flag.load(std::memory_order_relaxed); ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            if (stop_flag.load(std::memory_order_acquire)) break;
            if (!runtime.lease.is_current()) continue;
            ++tick;

            // 1. Every 2s: Scheduled publishing & stale PoW cleanup (skip protected write tx on idle ticks!)
            try {
                run_scheduled_publish_tick(runtime);
            } catch (...) {}

            // 1b. Every 4s (2 ticks): AuthorTextRebuildWorker (dirty drafts + property text jobs)
            if ((tick % 2) == 0) {
                run_author_text_rebuild_tick(runtime);
            }

            // 2. Every 10s (5 ticks): Batch-flush SiteTrafficAggregator, refresh active admin self-exclusion cache, and Cluster Heartbeat/Fence/OTLP
            if ((tick % 5) == 0) {
                if (runtime.capabilities.admin_enabled && runtime.admin_session_digests) {
                    try {
                        auto conn = runtime.pool.acquire(pg::DbClass::Background);
                        runtime.refresh_active_admin_sessions(conn.get());
                    } catch (...) {}
                }
                if (runtime.traffic_agg && (runtime.capabilities.site_traffic_collect || runtime.capabilities.site_traffic)) {
                    try {
                        DrainedTrafficBatch batch;
                        if (runtime.traffic_agg->drain_all_pending(batch)) {
                            auto conn = runtime.pool.acquire(pg::DbClass::Background);
                            runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
                                SiteTrafficAggregator::flush_drained_batch_to_db(db, batch);
                            });
                        }
                    } catch (...) {}
                }
                run_v1_cluster_and_telemetry_tick(runtime);
            } else if (runtime.traffic_agg && (runtime.capabilities.site_traffic_collect || runtime.capabilities.site_traffic)) {
                // Keep lock-free reactor traffic rings drained off-reactor every 2s tick.
                runtime.traffic_agg->drain_rings_to_banks();
            }

            // 3. Every 30s (15 ticks): Refresh HotArticlesProjection, Media Orphan GC, Configurable Traffic & 30-day RUM Prune
            if ((tick % 15) == 0) {
                if (runtime.capabilities.public_hot_articles) {
                    runtime.publications.refresh_hot_articles_from_db(runtime.pool, pg::DbClass::Background);
                }
                run_media_orphan_gc_tick(runtime);
                try {
                    const bool prune_traffic = runtime.capabilities.site_traffic_collect || runtime.capabilities.site_traffic;
                    const std::int32_t daily_keep = std::clamp(runtime.capabilities.site_traffic_retention_days, 30, 3650);
                    const std::int32_t hourly_keep = std::clamp(runtime.capabilities.site_traffic_hourly_retention_days, 2, 90);
                    auto conn = runtime.pool.acquire(pg::DbClass::Background);
                    auto need_prune = prune_traffic
                        ? conn.get().scalar_args(
                            "SELECT EXISTS (SELECT 1 FROM public.site_traffic_daily WHERE day_utc < ((pg_catalog.clock_timestamp() AT TIME ZONE 'UTC')::date - $1::int)) "
                            "    OR EXISTS (SELECT 1 FROM public.site_traffic_daily_summary WHERE day_utc < ((pg_catalog.clock_timestamp() AT TIME ZONE 'UTC')::date - $1::int)) "
                            "    OR EXISTS (SELECT 1 FROM public.site_traffic_path_daily WHERE day_utc < ((pg_catalog.clock_timestamp() AT TIME ZONE 'UTC')::date - $1::int)) "
                            "    OR EXISTS (SELECT 1 FROM public.site_traffic_referrer_daily WHERE day_utc < ((pg_catalog.clock_timestamp() AT TIME ZONE 'UTC')::date - $1::int)) "
                            "    OR EXISTS (SELECT 1 FROM public.site_traffic_client_daily WHERE day_utc < ((pg_catalog.clock_timestamp() AT TIME ZONE 'UTC')::date - $1::int)) "
                            "    OR EXISTS (SELECT 1 FROM public.site_traffic_article_region_daily WHERE day_utc < ((pg_catalog.clock_timestamp() AT TIME ZONE 'UTC')::date - $1::int)) "
                            "    OR EXISTS (SELECT 1 FROM public.site_traffic_hourly WHERE hour_utc < (pg_catalog.clock_timestamp() - make_interval(days => $2))) "
                            "    OR EXISTS (SELECT 1 FROM public.v1_rum_beacon WHERE recorded_at < (pg_catalog.clock_timestamp() - INTERVAL '30 days'))",
                            daily_keep, hourly_keep)
                        : conn.get().scalar(
                            "SELECT EXISTS (SELECT 1 FROM public.v1_rum_beacon WHERE recorded_at < (pg_catalog.clock_timestamp() - INTERVAL '30 days'))");
                    if (need_prune && need_prune->as_bool()) {
                        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
                            if (prune_traffic) {
                                db.execute_args("DELETE FROM public.site_traffic_daily WHERE day_utc < ((pg_catalog.clock_timestamp() AT TIME ZONE 'UTC')::date - $1::int)", daily_keep);
                                db.execute_args("DELETE FROM public.site_traffic_daily_summary WHERE day_utc < ((pg_catalog.clock_timestamp() AT TIME ZONE 'UTC')::date - $1::int)", daily_keep);
                                db.execute_args("DELETE FROM public.site_traffic_path_daily WHERE day_utc < ((pg_catalog.clock_timestamp() AT TIME ZONE 'UTC')::date - $1::int)", daily_keep);
                                db.execute_args("DELETE FROM public.site_traffic_referrer_daily WHERE day_utc < ((pg_catalog.clock_timestamp() AT TIME ZONE 'UTC')::date - $1::int)", daily_keep);
                                db.execute_args("DELETE FROM public.site_traffic_client_daily WHERE day_utc < ((pg_catalog.clock_timestamp() AT TIME ZONE 'UTC')::date - $1::int)", daily_keep);
                                db.execute_args("DELETE FROM public.site_traffic_article_region_daily WHERE day_utc < ((pg_catalog.clock_timestamp() AT TIME ZONE 'UTC')::date - $1::int)", daily_keep);
                                db.execute_args("DELETE FROM public.site_traffic_hourly WHERE hour_utc < (pg_catalog.clock_timestamp() - make_interval(days => $1))", hourly_keep);
                            }
                            db.execute("DELETE FROM public.v1_rum_beacon WHERE recorded_at < (pg_catalog.clock_timestamp() - INTERVAL '30 days')");
                        });
                    }
                } catch (...) {}
            }
        }
    }

    template<class Task>
    void periodic_loop(std::stop_token stop, std::chrono::seconds interval, Task task) {
        sys::set_thread_worker_priority();
        std::condition_variable_any wake;
        std::mutex wait_mu;
        while (!stop.stop_requested()) {
            {
                std::unique_lock lk(wait_mu);
                wake.wait_for(lk, stop, interval, [] { return false; });
            }
            if (!stop.stop_requested() && runtime.lease.is_current()) {
                task();
            }
        }
    }

    void listen_loop() {
        while (!stop_flag.load(std::memory_order_acquire)) {
            try {
                auto conn = runtime.pool.open_dedicated();
                conn->listen("fsus_v2_inbox");
                conn->listen("fsus_inbox_wake");
                while (!stop_flag.load(std::memory_order_acquire) && conn->is_healthy()) {
                    auto notif = conn->poll_notification(500);
                    if (!notif) continue;
                    if (notif->payload == "admins") {
                        runtime.inbox_hub.notify_admins(wire::Aeds::empty_success_frame_view());
                    } else if (auto u = Uuid::parse(notif->payload); u && !u->is_empty()) {
                        runtime.inbox_hub.notify_reader(*u, wire::Aeds::empty_success_frame_view());
                    }
                }
            } catch (...) {
                for (int i = 0; i < 20 && !stop_flag.load(std::memory_order_relaxed); ++i) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
                }
            }
        }
    }
};

BackgroundWorkers::BackgroundWorkers(ServerRuntimeContext& runtime)
    : impl_(std::make_unique<Impl>(runtime)) {}

BackgroundWorkers::~BackgroundWorkers() {
    stop();
}

void BackgroundWorkers::start() {
    impl_->stop_flag.store(false, std::memory_order_release);
    impl_->worker = std::jthread([this]() { impl_->loop(); });
    impl_->listen_worker = std::jthread([this]() { impl_->listen_loop(); });
    impl_->snapshot_worker = std::jthread([this](std::stop_token stop) {
        auto& rt = impl_->runtime;
        rt.publications.run_background_refresh(rt.pool, stop);
    });
    if (impl_->runtime.capabilities.document_export_tasks) {
        impl_->export_worker = std::jthread([this](std::stop_token stop) {
            impl_->periodic_loop(stop, std::chrono::seconds(2), [&] {
                run_document_export_worker_tick(impl_->runtime, stop);
            });
        });
    }
    if (auto dir = sys::getenv_opt("FSUSBLOG_VAULT_DIR"); dir && !dir->empty()) {
        impl_->vault_worker = std::jthread([this](std::stop_token stop) {
            impl_->periodic_loop(stop, std::chrono::seconds(10), [&] {
                run_v1_vault_sync_tick(impl_->runtime);
            });
        });
    }
}

void BackgroundWorkers::stop() noexcept {
    if (!impl_) return;
    impl_->stop_flag.store(true, std::memory_order_release);
    impl_->export_worker.request_stop();
    impl_->vault_worker.request_stop();
    impl_->snapshot_worker.request_stop();
    if (impl_->worker.joinable()) {
        impl_->worker.join();
    }
    if (impl_->listen_worker.joinable()) {
        impl_->listen_worker.join();
    }
    if (impl_->export_worker.joinable()) {
        impl_->export_worker.join();
    }
    if (impl_->vault_worker.joinable()) {
        impl_->vault_worker.join();
    }
    if (impl_->snapshot_worker.joinable()) {
        impl_->snapshot_worker.join();
    }
}

} // namespace fsus::server
