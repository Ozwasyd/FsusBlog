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

[[nodiscard]] std::vector<std::uint8_t> str_vec(std::string_view sv) {
    return std::vector<std::uint8_t>(reinterpret_cast<const std::uint8_t*>(sv.data()),
                                     reinterpret_cast<const std::uint8_t*>(sv.data()) + sv.size());
}

[[nodiscard]] Uuid random_uuid_v4() {
    Uuid u{};
    crypto::fill_random(u.bytes);
    u.bytes[6] = static_cast<std::uint8_t>((u.bytes[6] & 0x0Fu) | 0x40u);
    u.bytes[8] = static_cast<std::uint8_t>((u.bytes[8] & 0x3Fu) | 0x80u);
    return u;
}

[[nodiscard]] std::optional<std::int64_t> parse_i64_strict(std::string_view sv) noexcept {
    if (sv.empty() || sv.size() > 19) return std::nullopt;
    std::int64_t val = 0;
    auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), val);
    if (ec != std::errc{} || ptr != sv.data() + sv.size()) return std::nullopt;
    if (std::to_string(val) != sv) return std::nullopt;
    return val;
}

[[nodiscard]] http::Response make_pow_challenge(
    ServerRuntimeContext& runtime,
    const http::Request& req,
    std::string_view scope_key,
    std::int32_t ttl_seconds = static_cast<std::int32_t>(wire::limits::PowChallengeSeconds)) {
    return runtime.issue_scoped_pow(req, scope_key, ttl_seconds);
}

void require_scoped_pow(
    ServerRuntimeContext& runtime,
    pg::PgConnection& db,
    const http::Request& req,
    std::string_view scope_key,
    std::int32_t ttl_seconds = static_cast<std::int32_t>(wire::limits::PowChallengeSeconds)) {
    runtime.verify_and_consume_scoped_pow(db, req, scope_key, ttl_seconds);
}

void copy_revision_metadata(pg::PgConnection& db, std::int32_t article_id, std::int64_t from_rev, std::int64_t to_rev) {
    std::array<pg::PgParam, 3> p = {
        pg::PgParam::i32(article_id),
        pg::PgParam::i64(from_rev),
        pg::PgParam::i64(to_rev),
    };
    // Execute all 6 revision-metadata copy statements in ONE PostgreSQL v3 Pipeline RTT (6 RTTs -> 1 RTT!)
    std::array<pg::PgPipelineItem, 6> pipe = {{
        {
            "UPDATE public.article_revision dst SET author_summary = src.author_summary "
            "FROM public.article_revision src "
            "WHERE src.article_id = $1 AND src.revision = $2 AND dst.article_id = $1 AND dst.revision = $3",
            p, {}, true,
        },
        {
            "INSERT INTO public.article_revision_category (article_id, revision, category_id) "
            "SELECT $1, $3, category_id FROM public.article_revision_category WHERE article_id = $1 AND revision = $2",
            p, {}, true,
        },
        {
            "INSERT INTO public.article_revision_tag (article_id, revision, tag_id) "
            "SELECT $1, $3, tag_id FROM public.article_revision_tag WHERE article_id = $1 AND revision = $2",
            p, {}, true,
        },
        {
            "INSERT INTO public.article_revision_rights "
            "(article_id, revision, enabled, license_type, copyright_holder, copyright_year, rights_statement, "
            " attribution_template, copy_policy, max_excerpt_chars, allow_code_copy, show_public_badge, proof_binding_enabled) "
            "SELECT $1, $3, enabled, license_type, copyright_holder, copyright_year, rights_statement, "
            "       attribution_template, copy_policy, max_excerpt_chars, allow_code_copy, show_public_badge, proof_binding_enabled "
            "FROM public.article_revision_rights WHERE article_id = $1 AND revision = $2",
            p, {}, true,
        },
        {
            "INSERT INTO public.article_revision_media (article_id, revision, asset_id) "
            "SELECT $1, $3, asset_id FROM public.article_revision_media WHERE article_id = $1 AND revision = $2",
            p, {}, true,
        },
        {
            "INSERT INTO public.article_revision_cover (article_id, revision, asset_id) "
            "SELECT $1, $3, asset_id FROM public.article_revision_cover WHERE article_id = $1 AND revision = $2",
            p, {}, true,
        },
    }};
    (void)db.execute_pipeline(pipe);
}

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
        {"[Content_Types].xml", str_vec(content_types), false},
        {"_rels/.rels", str_vec(rels), false},
        {"word/document.xml", str_vec(doc), false},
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
        {"mimetype", str_vec("application/epub+zip"), true},
        {"META-INF/container.xml", str_vec(container_xml), false},
        {"OEBPS/content.opf", str_vec(opf), false},
        {"OEBPS/article.xhtml", str_vec(xhtml), false},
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
    return str_vec(pdf);
}

[[nodiscard]] std::int64_t append_inbox_event(
    pg::PgConnection& db,
    Uuid account_id,
    std::int16_t kind,
    std::int64_t conv_id,
    std::int64_t msg_id) {
    std::array<pg::PgParam, 1> dp = {pg::PgParam::uuid(account_id)};
    auto seq_cell = db.scalar(
        "INSERT INTO public.inbox_delivery (account_id, last_sequence) VALUES ($1, 1) "
        "ON CONFLICT (account_id) DO UPDATE SET last_sequence = public.inbox_delivery.last_sequence + 1 "
        "RETURNING last_sequence",
        dp);
    std::int64_t seq = seq_cell ? seq_cell->as_i64(1) : 1;
    std::array<pg::PgParam, 5> ep = {
        pg::PgParam::uuid(account_id),
        pg::PgParam::i64(seq),
        pg::PgParam::i16(kind),
        pg::PgParam::i64(conv_id),
        pg::PgParam::i64(msg_id),
    };
    db.execute(
        "INSERT INTO public.inbox_event (account_id, sequence, kind, conversation_id, message_id, occurred_at) "
        "VALUES ($1, $2, $3, $4, $5, pg_catalog.clock_timestamp())",
        ep);
    return seq;
}

[[nodiscard]] contracts::InboxDetailWireItem load_inbox_detail(
    pg::PgConnection& db,
    std::int64_t conv_id,
    bool include_internal) {
    std::array<pg::PgParam, 1> p = {pg::PgParam::i64(conv_id)};
    auto crows = db.query(
        "SELECT c.id, c.subject, c.status, c.is_system, c.read_through, c.last_message_at, u.name "
        "FROM public.inbox_conversation c "
        "JOIN public.blog_user u ON u.id = c.account_id "
        "WHERE c.id = $1",
        p);
    if (crows.empty()) throw BusinessError(Rejection::NotFound, "Conversation not found.");
    const auto& cr = crows[0];
    contracts::InboxDetailWireItem detail;
    detail.id = cr[0].as_i64();
    detail.subject = cr[1].as_str();
    detail.status = cr[2].as_i32();
    detail.is_system = cr[3].as_bool();
    std::optional<std::int64_t> read_through;
    if (!cr[4].is_null) read_through = cr[4].as_i64();
    detail.previous_read = read_through;
    detail.last_message_at_ms = cr[5].as_unix_ms();
    detail.can_reply = (detail.status != 2);
    std::string reader_name = cr[6].as_str();

    std::string msql = include_internal
        ? "SELECT id, sender, body, sent_at FROM public.inbox_message WHERE conversation_id = $1 ORDER BY id ASC LIMIT 50"
        : "SELECT id, sender, body, sent_at FROM public.inbox_message WHERE conversation_id = $1 AND NOT is_internal ORDER BY id ASC LIMIT 50";
    auto mrows = db.query(msql, p);
    std::int32_t unread = 0;
    for (const auto& mr : mrows.rows) {
        contracts::InboxMessageWireItem m;
        m.id = mr[0].as_i64();
        m.conversation_id = detail.id;
        m.sender = mr[1].as_i32();
        m.body = mr[2].as_str();
        m.created_at_ms = mr[3].as_unix_ms();
        m.name = (m.sender == 0) ? reader_name : "FsusBlog";
        if (m.sender != 0 && (!read_through || m.id > *read_through)) ++unread;
        detail.read_snapshot = std::max(detail.read_snapshot, m.id);
        detail.messages.push_back(std::move(m));
    }
    detail.unread_count = unread;
    return detail;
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
        auto conn = runtime.pool.acquire();
        auto admin = runtime.require_admin(conn.get(), req, false);
        std::array<pg::PgParam, 2> p = {pg::PgParam::i32(id), pg::PgParam::uuid(admin.uuid)};
        auto rows = conn.get().query(
            "SELECT a.id, a.revision, a.title, a.body, a.published_revision IS NOT NULL, "
            "       arc.asset_id::text "
            "FROM public.article a "
            "LEFT JOIN public.article_revision_cover arc ON arc.article_id = a.id AND arc.revision = a.revision "
            "WHERE a.id = $1 AND a.owner_id = $2 AND NOT a.deleted",
            p);
        if (rows.empty()) throw BusinessError(Rejection::NotFound, "Draft not found.");
        wire::Draft d;
        d.id = rows[0][0].as_i32();
        d.revision = rows[0][1].as_i64();
        d.title = rows[0][2].as_str();
        d.body = rows[0][3].as_str();
        d.published = rows[0][4].as_bool();
        auto resp = http::Response::aeds_owned(wire::Aeds::encode_record(d));
        resp.set_no_store();
        resp.set_header(wire::headers::ArticlePublishImagesEnabled, "1");
        resp.set_header(wire::headers::ArticlePublishCoverEnabled, "1");
        resp.set_header(wire::headers::ArticleCover, rows[0][5].is_null ? "none" : rows[0][5].as_str());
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

        wire::ArticleCommand cmd{};
        struct BodyDeltaOp { std::int32_t offset = 0; std::int32_t length_or_removed = 0; std::string insert; };
        std::vector<BodyDeltaOp> body_ops;
        bool has_single_ins = false;
        bool has_multi_ins = false;
        bool has_edits = false;

        if (req_ft == wire::FrameType::ArticleCommand) {
            cmd = wire::Aeds::decode_record<wire::ArticleCommand>(raw_body, wire::limits::MaxCommandFrameBytes);
        } else if (req_ft == wire::FrameType::ArticleBodyInsertionCommand) {
            auto ins = wire::Aeds::decode_record<wire::ArticleBodyInsertionCommand>(
                raw_body, wire::limits::MaxArticleBodyInsertionCommandFrameBytes);
            cmd = wire::ArticleCommand{ins.id, ins.expected_revision, ins.idempotency_key, ins.title, ins.body};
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
        (void)markdown::analyze_markdown(cmd.body, true); // enforces AuthorHeadingBudgetError -> 422

        auto fp = crypto::Sha256::hash(std::format("save|{}|{}|{}|{}",
            cmd.id, cmd.expected_revision, cmd.title, cmd.body));

        auto conn = runtime.pool.acquire();
        auto admin = runtime.require_admin(conn.get(), req, false);
        wire::Draft result{};

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 2> cp = {pg::PgParam::uuid(admin.uuid), pg::PgParam::uuid(cmd.idempotency_key)};
            auto existing = db.query(
                "SELECT fingerprint, article_id, revision, title, body, published "
                "FROM public.article_command WHERE actor_id = $1 AND command_id = $2",
                cp);
            if (!existing.empty()) {
                if (!crypto::fixed_time_equals(existing[0][0].as_bytes(), fp)) {
                    throw BusinessError(Rejection::Conflict, "Idempotency key reused with different payload.");
                }
                result = wire::Draft{
                    existing[0][1].as_i32(),
                    existing[0][2].as_i64(),
                    existing[0][3].as_str(),
                    existing[0][4].as_str(),
                    existing[0][5].as_bool(),
                };
                return;
            }

            if (cmd.id == 0) {
                if (cmd.expected_revision != 0) {
                    throw BusinessError(Rejection::Invalid, "New article must specify expectedRevision = 0.");
                }
                std::array<pg::PgParam, 3> ip = {
                    pg::PgParam::uuid(admin.uuid),
                    pg::PgParam::text(cmd.title),
                    pg::PgParam::text(cmd.body),
                };
                // article_current_revision_fk is DEFERRABLE INITIALLY DEFERRED
                auto id_cell = db.scalar(
                    "INSERT INTO public.article (owner_id, revision, title, body, deleted) "
                    "VALUES ($1, 1, $2, $3, false) RETURNING id",
                    ip);
                result.id = id_cell ? id_cell->as_i32() : 1;
                result.revision = 1;
                result.title = cmd.title;
                result.body = cmd.body;
                result.published = false;

                std::array<pg::PgParam, 4> rp = {
                    pg::PgParam::i32(result.id),
                    pg::PgParam::i64(1),
                    pg::PgParam::text(cmd.title),
                    pg::PgParam::text(cmd.body),
                };
                db.execute(
                    "INSERT INTO public.article_revision (article_id, revision, title, body, happened_at) "
                    "VALUES ($1, $2, $3, $4, pg_catalog.clock_timestamp())",
                    rp);
            } else {
                std::array<pg::PgParam, 2> lp = {pg::PgParam::i32(cmd.id), pg::PgParam::uuid(admin.uuid)};
                auto arows = db.query(
                    "SELECT revision, published_revision, deleted, body FROM public.article "
                    "WHERE id = $1 AND owner_id = $2 FOR UPDATE",
                    lp);
                if (arows.empty() || arows[0][2].as_bool()) {
                    throw BusinessError(Rejection::NotFound, "Draft not found.");
                }
                std::int64_t cur_rev = arows[0][0].as_i64();
                if (cur_rev != cmd.expected_revision) {
                    throw BusinessError(Rejection::Conflict, "Draft revision changed concurrently.");
                }
                std::string prev_body = arows[0][3].as_str();
                std::int64_t next_rev = cur_rev + 1;
                std::array<pg::PgParam, 4> rp = {
                    pg::PgParam::i32(cmd.id),
                    pg::PgParam::i64(next_rev),
                    pg::PgParam::text(cmd.title),
                    pg::PgParam::text(cmd.body),
                };
                db.execute(
                    "INSERT INTO public.article_revision (article_id, revision, title, body, happened_at) "
                    "VALUES ($1, $2, $3, $4, pg_catalog.clock_timestamp())",
                    rp);
                copy_revision_metadata(db, cmd.id, cur_rev, next_rev);

                if (has_single_ins || has_multi_ins || has_edits) {
                    auto src_dig = crypto::Sha256::hash(prev_body);
                    auto dst_dig = crypto::Sha256::hash(cmd.body);
                    if (has_single_ins && body_ops.size() == 1) {
                        std::array<pg::PgParam, 7> bp = {
                            pg::PgParam::i32(cmd.id), pg::PgParam::i64(next_rev), pg::PgParam::i64(cur_rev),
                            pg::PgParam::i32(body_ops[0].offset), pg::PgParam::i32(body_ops[0].length_or_removed),
                            pg::PgParam::bytea(src_dig), pg::PgParam::bytea(dst_dig),
                        };
                        db.execute(
                            "INSERT INTO public.article_body_insertion "
                            "(article_id, revision, source_revision, offset_utf16, length_utf16, source_digest, body_digest) "
                            "VALUES ($1, $2, $3, $4, $5, $6, $7)", bp);
                    } else if (has_multi_ins && !body_ops.empty()) {
                        std::vector<std::int32_t> flat;
                        for (const auto& op : body_ops) { flat.push_back(op.offset); flat.push_back(op.length_or_removed); }
                        std::array<pg::PgParam, 6> bp = {
                            pg::PgParam::i32(cmd.id), pg::PgParam::i64(next_rev), pg::PgParam::i64(cur_rev),
                            pg::PgParam::bytea(src_dig), pg::PgParam::bytea(dst_dig), pg::PgParam::i32_array(flat),
                        };
                        db.execute(
                            "INSERT INTO public.article_body_insertion "
                            "(article_id, revision, source_revision, source_digest, body_digest, operations) "
                            "VALUES ($1, $2, $3, $4, $5, $6)", bp);
                    } else if (has_edits && !body_ops.empty()) {
                        std::vector<std::int32_t> flat;
                        std::vector<std::string> txts;
                        for (const auto& op : body_ops) {
                            flat.push_back(op.offset);
                            flat.push_back(op.length_or_removed);
                            txts.push_back(op.insert);
                        }
                        std::array<pg::PgParam, 7> bp = {
                            pg::PgParam::i32(cmd.id), pg::PgParam::i64(next_rev), pg::PgParam::i64(cur_rev),
                            pg::PgParam::bytea(src_dig), pg::PgParam::bytea(dst_dig),
                            pg::PgParam::i32_array(flat), pg::PgParam::text_array(txts),
                        };
                        db.execute(
                            "INSERT INTO public.article_body_insertion "
                            "(article_id, revision, source_revision, source_digest, body_digest, operations, edit_texts) "
                            "VALUES ($1, $2, $3, $4, $5, $6, $7)", bp);
                    }
                }

                std::array<pg::PgParam, 4> up = {
                    pg::PgParam::i64(next_rev),
                    pg::PgParam::text(cmd.title),
                    pg::PgParam::text(cmd.body),
                    pg::PgParam::i32(cmd.id),
                };
                db.execute(
                    "UPDATE public.article SET revision = $1, title = $2, body = $3, updated_at = pg_catalog.clock_timestamp() "
                    "WHERE id = $4",
                    up);

                result.id = cmd.id;
                result.revision = next_rev;
                result.title = cmd.title;
                result.body = cmd.body;
                result.published = !arows[0][1].is_null;
            }

            std::array<pg::PgParam, 8> cmd_p = {
                pg::PgParam::uuid(admin.uuid),
                pg::PgParam::uuid(cmd.idempotency_key),
                pg::PgParam::bytea(fp),
                pg::PgParam::i32(result.id),
                pg::PgParam::i64(result.revision),
                pg::PgParam::text(result.title),
                pg::PgParam::text(result.body),
                pg::PgParam::boolean(result.published),
            };
            db.execute(
                "INSERT INTO public.article_command "
                "(actor_id, command_id, fingerprint, article_id, revision, title, body, published) "
                "VALUES ($1, $2, $3, $4, $5, $6, $7, $8)",
                cmd_p);
        });

        auto resp = http::Response::aeds_owned(wire::Aeds::encode_record(result));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Command});

    router.add(Method::Post, wire::routes::Publish, [&runtime](const http::Request& req) {
        auto cmd = wire::Aeds::decode_record<wire::ArticleCommand>(
            req.require_aeds_body(wire::limits::MaxCommandFrameBytes),
            wire::limits::MaxCommandFrameBytes);
        if (cmd.id <= 0 || cmd.title.empty() || cmd.body.empty()) {
            throw BusinessError(Rejection::Invalid, "Published articles require non-empty title and body.");
        }
        (void)markdown::analyze_markdown(cmd.body, true);

        auto fp = crypto::Sha256::hash(std::format("publish|{}|{}|{}|{}",
            cmd.id, cmd.expected_revision, cmd.title, cmd.body));

        auto conn = runtime.pool.acquire();
        auto admin = runtime.require_admin(conn.get(), req, false);
        wire::Draft result{};
        bool mutated = false;

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 2> cp = {pg::PgParam::uuid(admin.uuid), pg::PgParam::uuid(cmd.idempotency_key)};
            auto existing = db.query(
                "SELECT fingerprint, article_id, revision, title, body, published "
                "FROM public.article_command WHERE actor_id = $1 AND command_id = $2",
                cp);
            if (!existing.empty()) {
                if (!crypto::fixed_time_equals(existing[0][0].as_bytes(), fp)) {
                    throw BusinessError(Rejection::Conflict, "Idempotency key reused with different payload.");
                }
                result = wire::Draft{
                    existing[0][1].as_i32(),
                    existing[0][2].as_i64(),
                    existing[0][3].as_str(),
                    existing[0][4].as_str(),
                    existing[0][5].as_bool(),
                };
                return;
            }

            std::array<pg::PgParam, 2> lp = {pg::PgParam::i32(cmd.id), pg::PgParam::uuid(admin.uuid)};
            auto arows = db.query(
                "SELECT revision, publication_count, deleted FROM public.article "
                "WHERE id = $1 AND owner_id = $2 FOR UPDATE",
                lp);
            if (arows.empty() || arows[0][2].as_bool()) {
                throw BusinessError(Rejection::NotFound, "Article not found.");
            }
            std::int64_t cur_rev = arows[0][0].as_i64();
            if (cur_rev != cmd.expected_revision) {
                throw BusinessError(Rejection::Conflict, "Article revision changed concurrently.");
            }
            std::int32_t next_pub_no = arows[0][1].as_i32() + 1;
            std::int64_t next_rev = cur_rev + 1;

            std::array<pg::PgParam, 4> rp = {
                pg::PgParam::i32(cmd.id),
                pg::PgParam::i64(next_rev),
                pg::PgParam::text(cmd.title),
                pg::PgParam::text(cmd.body),
            };
            db.execute(
                "INSERT INTO public.article_revision (article_id, revision, title, body, happened_at) "
                "VALUES ($1, $2, $3, $4, pg_catalog.clock_timestamp())",
                rp);
            copy_revision_metadata(db, cmd.id, cur_rev, next_rev);

            std::array<pg::PgParam, 5> up = {
                pg::PgParam::i64(next_rev),
                pg::PgParam::text(cmd.title),
                pg::PgParam::text(cmd.body),
                pg::PgParam::i32(next_pub_no),
                pg::PgParam::i32(cmd.id),
            };
            db.execute(
                "UPDATE public.article SET revision = $1, published_revision = $1, title = $2, body = $3, "
                "publication_count = $4, updated_at = pg_catalog.clock_timestamp() WHERE id = $5",
                up);

            std::array<pg::PgParam, 8> cmd_p = {
                pg::PgParam::uuid(admin.uuid),
                pg::PgParam::uuid(cmd.idempotency_key),
                pg::PgParam::bytea(fp),
                pg::PgParam::i32(cmd.id),
                pg::PgParam::i64(next_rev),
                pg::PgParam::text(cmd.title),
                pg::PgParam::text(cmd.body),
                pg::PgParam::boolean(true),
            };
            db.execute(
                "INSERT INTO public.article_command "
                "(actor_id, command_id, fingerprint, article_id, revision, title, body, published) "
                "VALUES ($1, $2, $3, $4, $5, $6, $7, $8)",
                cmd_p);

            std::array<pg::PgParam, 1> prev_p = {pg::PgParam::i32(cmd.id)};
            auto prev_pub = db.scalar("SELECT publication_id FROM public.article_publication WHERE article_id = $1", prev_p);
            const std::int64_t pub_ts_ms = unix_ms_now();

            std::array<pg::PgParam, 4> pub_p = {
                pg::PgParam::i32(cmd.id),
                pg::PgParam::i64(next_rev),
                pg::PgParam::i32(next_pub_no),
                pg::PgParam::timestamptz_ms(pub_ts_ms),
            };
            auto pub_id_cell = db.scalar(
                "INSERT INTO public.article_publication (article_id, revision, publication_no, published_at) "
                "VALUES ($1, $2, $3, $4) "
                "ON CONFLICT (article_id) DO UPDATE SET "
                "publication_id = nextval(pg_get_serial_sequence('public.article_publication', 'publication_id')), "
                "revision = EXCLUDED.revision, publication_no = EXCLUDED.publication_no, "
                "published_at = EXCLUDED.published_at "
                "RETURNING publication_id",
                pub_p);
            std::int64_t pub_id = pub_id_cell ? pub_id_cell->as_i64() : 1;

            auto ev_no_cell = db.scalar(
                "SELECT COALESCE(MAX(event_no), 0) + 1 FROM public.article_publication_history WHERE article_id = $1", prev_p);
            std::int32_t ev_no = ev_no_cell ? ev_no_cell->as_i32(1) : 1;
            std::string hist_kind = prev_pub ? "replace" : "publish";

            std::array<pg::PgParam, 10> hp_full = {
                pg::PgParam::i32(cmd.id),
                pg::PgParam::i32(ev_no),
                pg::PgParam::i64(next_rev),
                pg::PgParam::i32(next_pub_no),
                pg::PgParam::i64(pub_id),
                prev_pub ? pg::PgParam::i64(prev_pub->as_i64()) : pg::PgParam::null(pg::oid::Int8),
                pg::PgParam::text(hist_kind),
                pg::PgParam::timestamptz_ms(pub_ts_ms),
                pg::PgParam::uuid(admin.uuid),
                pg::PgParam::uuid(cmd.idempotency_key),
            };
            db.execute(
                "INSERT INTO public.article_publication_history "
                "(article_id, event_no, revision, publication_no, publication_id, supersedes_id, kind, reason, happened_at, actor_id, command_id) "
                "VALUES ($1, $2, $3, $4, $5, $6, $7, 'author-publish', $8, $9, $10)",
                hp_full);

            // Ensure rights snapshot exists when native v2 signing is enabled, then bind publication rights
            if (runtime.capabilities.native_v2_signing_enabled) {
                std::array<pg::PgParam, 2> def_rgt = {pg::PgParam::i32(cmd.id), pg::PgParam::i64(next_rev)};
                db.execute(
                    "INSERT INTO public.article_revision_rights "
                    "(article_id, revision, enabled, license_type, copyright_holder, copyright_year, rights_statement, "
                    " attribution_template, copy_policy, max_excerpt_chars, allow_code_copy, show_public_badge, proof_binding_enabled) "
                    "VALUES ($1, $2, true, 'AllRightsReserved', '', EXTRACT(YEAR FROM clock_timestamp())::int, '', '', 'excerpt', 300, true, true, true) "
                    "ON CONFLICT (article_id, revision) DO NOTHING", def_rgt);
            }
            std::array<pg::PgParam, 3> rgt_p = {
                pg::PgParam::i32(cmd.id),
                pg::PgParam::i64(pub_id),
                pg::PgParam::i64(next_rev),
            };
            auto rgt_id_c = db.scalar(
                "INSERT INTO public.article_publication_rights (article_id, publication_id, revision) "
                "SELECT $1, $2, $3 FROM public.article_revision_rights WHERE article_id = $1 AND revision = $3 "
                "RETURNING id",
                rgt_p);
            std::int64_t rights_snapshot_id = rgt_id_c ? rgt_id_c->as_i64() : 0;

            // Enable public comment writes for published article
            db.execute(
                "INSERT INTO public.comment_public_write (article_id) VALUES ($1) ON CONFLICT DO NOTHING",
                prev_p);

            // Materialize attached draft images & cover into content-addressed public media
            materialize_publication_media(runtime, db, cmd.id, pub_id, next_rev);

            // Record processed outbox entry
            std::array<pg::PgParam, 2> ob_p = {pg::PgParam::i32(cmd.id), pg::PgParam::i64(next_rev)};
            auto ob_id_c = db.scalar(
                "INSERT INTO public.blog_outbox (article_id, revision, kind, processed_at) "
                "VALUES ($1, $2, 'publish', pg_catalog.clock_timestamp()) RETURNING id",
                ob_p);
            std::int64_t outbox_id = ob_id_c ? ob_id_c->as_i64() : 0;

            // Emit Native Publication Proofs v2 (canonical hash + ECDSA P-256 signature + transparency log head)
            record_publication_proof_v2(
                runtime, db, cmd.id, pub_id, next_rev, next_pub_no, pub_ts_ms,
                hist_kind, rights_snapshot_id, outbox_id);

            result = wire::Draft{cmd.id, next_rev, cmd.title, cmd.body, true};
            mutated = true;
        });

        if (mutated) {
            {
                auto release_conn = std::move(conn);
            }
            (void)runtime.publications.refresh_coalesced(runtime.pool);
        }
        auto resp = http::Response::aeds_owned(wire::Aeds::encode_record(result));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Command});

    router.add(Method::Post, wire::routes::Retract, [&runtime](const http::Request& req) {
        auto cmd = wire::Aeds::decode_record<wire::ArticleCommand>(
            req.require_aeds_body(wire::limits::MaxCommandFrameBytes),
            wire::limits::MaxCommandFrameBytes);
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, false);
        wire::Draft result{};

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 2> lp = {pg::PgParam::i32(cmd.id), pg::PgParam::uuid(admin.uuid)};
            auto arows = db.query(
                "SELECT revision, title, body, publication_count, deleted FROM public.article "
                "WHERE id = $1 AND owner_id = $2 FOR UPDATE",
                lp);
            if (arows.empty() || arows[0][4].as_bool()) throw BusinessError(Rejection::NotFound, "Article not found.");
            std::int64_t cur_rev = arows[0][0].as_i64();
            if (cur_rev != cmd.expected_revision) throw BusinessError(Rejection::Conflict, "Article revision changed.");
            std::int64_t next_rev = cur_rev + 1;

            std::array<pg::PgParam, 4> rp = {
                pg::PgParam::i32(cmd.id),
                pg::PgParam::i64(next_rev),
                pg::PgParam::text(arows[0][1].as_str()),
                pg::PgParam::text(arows[0][2].as_str()),
            };
            db.execute(
                "INSERT INTO public.article_revision (article_id, revision, title, body, happened_at) "
                "VALUES ($1, $2, $3, $4, pg_catalog.clock_timestamp())",
                rp);
            copy_revision_metadata(db, cmd.id, cur_rev, next_rev);

            std::array<pg::PgParam, 2> up = {pg::PgParam::i64(next_rev), pg::PgParam::i32(cmd.id)};
            db.execute(
                "UPDATE public.article SET revision = $1, published_revision = NULL, updated_at = pg_catalog.clock_timestamp() "
                "WHERE id = $2",
                up);

            std::array<pg::PgParam, 1> dp = {pg::PgParam::i32(cmd.id)};
            db.execute("DELETE FROM public.article_publication WHERE article_id = $1", dp);

            auto fp = crypto::Sha256::hash(std::format("retract|{}|{}", cmd.id, cmd.expected_revision));
            std::array<pg::PgParam, 8> cp = {
                pg::PgParam::uuid(admin.uuid),
                pg::PgParam::uuid(cmd.idempotency_key),
                pg::PgParam::bytea(fp),
                pg::PgParam::i32(cmd.id),
                pg::PgParam::i64(next_rev),
                pg::PgParam::text(arows[0][1].as_str()),
                pg::PgParam::text(arows[0][2].as_str()),
                pg::PgParam::boolean(false),
            };
            db.execute(
                "INSERT INTO public.article_command "
                "(actor_id, command_id, fingerprint, article_id, revision, title, body, published) "
                "VALUES ($1, $2, $3, $4, $5, $6, $7, $8)",
                cp);

            result = wire::Draft{cmd.id, next_rev, arows[0][1].as_str(), arows[0][2].as_str(), false};
        });

        {
            auto release_conn = std::move(conn);
        }
        (void)runtime.publications.refresh_coalesced(runtime.pool);
        auto resp = http::Response::aeds_owned(wire::Aeds::encode_record(result));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Command});

    router.add(Method::Post, wire::routes::Delete, [&runtime](const http::Request& req) {
        auto cmd = wire::Aeds::decode_record<wire::ArticleCommand>(
            req.require_aeds_body(wire::limits::MaxCommandFrameBytes),
            wire::limits::MaxCommandFrameBytes);
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, false);

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 3> p = {
                pg::PgParam::i32(cmd.id),
                pg::PgParam::uuid(admin.uuid),
                pg::PgParam::i64(cmd.expected_revision),
            };
            auto rows = db.query(
                "SELECT title, body FROM public.article WHERE id = $1 AND owner_id = $2 AND revision = $3 FOR UPDATE", p);
            if (rows.empty()) throw BusinessError(Rejection::Conflict, "Article not found or revision changed.");
            std::int64_t next_rev = cmd.expected_revision + 1;

            std::array<pg::PgParam, 4> rp = {
                pg::PgParam::i32(cmd.id),
                pg::PgParam::i64(next_rev),
                pg::PgParam::text(rows[0][0].as_str()),
                pg::PgParam::text(rows[0][1].as_str()),
            };
            db.execute(
                "INSERT INTO public.article_revision (article_id, revision, title, body, happened_at) "
                "VALUES ($1, $2, $3, $4, pg_catalog.clock_timestamp())",
                rp);

            std::array<pg::PgParam, 2> up = {pg::PgParam::i64(next_rev), pg::PgParam::i32(cmd.id)};
            db.execute(
                "UPDATE public.article SET revision = $1, published_revision = NULL, deleted = true, "
                "updated_at = pg_catalog.clock_timestamp() WHERE id = $2",
                up);

            std::array<pg::PgParam, 1> dp = {pg::PgParam::i32(cmd.id)};
            db.execute("DELETE FROM public.article_publication WHERE article_id = $1", dp);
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
        auto conn = runtime.pool.acquire();
        auto admin = runtime.require_admin(conn.get(), req, false);
        wire::Draft result{};

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 3> p = {
                pg::PgParam::i32(cmd.id),
                pg::PgParam::uuid(admin.uuid),
                pg::PgParam::i64(cmd.expected_revision),
            };
            auto rows = db.query(
                "SELECT title, body FROM public.article WHERE id = $1 AND owner_id = $2 AND revision = $3 AND deleted FOR UPDATE",
                p);
            if (rows.empty()) throw BusinessError(Rejection::Conflict, "Deleted article not found or revision changed.");
            std::int64_t next_rev = cmd.expected_revision + 1;

            std::array<pg::PgParam, 4> rp = {
                pg::PgParam::i32(cmd.id),
                pg::PgParam::i64(next_rev),
                pg::PgParam::text(rows[0][0].as_str()),
                pg::PgParam::text(rows[0][1].as_str()),
            };
            db.execute(
                "INSERT INTO public.article_revision (article_id, revision, title, body, happened_at) "
                "VALUES ($1, $2, $3, $4, pg_catalog.clock_timestamp())",
                rp);

            std::array<pg::PgParam, 2> up = {pg::PgParam::i64(next_rev), pg::PgParam::i32(cmd.id)};
            db.execute(
                "UPDATE public.article SET revision = $1, deleted = false, updated_at = pg_catalog.clock_timestamp() WHERE id = $2",
                up);
            result = wire::Draft{cmd.id, next_rev, rows[0][0].as_str(), rows[0][1].as_str(), false};
        });

        auto resp = http::Response::aeds_owned(wire::Aeds::encode_record(result));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Command});

    // =========================================================================
    // B. AUTHORING: Taxonomy, Rights, Summary, Schedule, History, Workspace, Exports
    // =========================================================================
    router.add(Method::Get, wire::routes::DraftTaxonomy, [&runtime](const http::Request& req) {
        std::int32_t id = req.route_i32("id").value_or(0);
        auto conn = runtime.pool.acquire();
        auto admin = runtime.require_admin(conn.get(), req, false);
        std::array<pg::PgParam, 2> p = {pg::PgParam::i32(id), pg::PgParam::uuid(admin.uuid)};
        auto arows = conn.get().query("SELECT revision FROM public.article WHERE id = $1 AND owner_id = $2", p);
        if (arows.empty()) throw BusinessError(Rejection::NotFound, "Draft not found.");
        std::int64_t rev = arows[0][0].as_i64();

        std::array<pg::PgParam, 2> rp = {pg::PgParam::i32(id), pg::PgParam::i64(rev)};
        auto cat = conn.get().scalar(
            "SELECT category_id FROM public.article_revision_category WHERE article_id = $1 AND revision = $2", rp);
        auto tags = conn.get().query(
            "SELECT tag_id FROM public.article_revision_tag WHERE article_id = $1 AND revision = $2 ORDER BY tag_id ASC", rp);

        wire::DraftTaxonomy dt;
        dt.id = id;
        dt.revision = rev;
        dt.category_id = cat ? cat->as_i32() : 0;
        for (const auto& r : tags.rows) dt.tag_ids.push_back(r[0].as_i32());
        auto resp = http::Response::aeds_owned(wire::Aeds::encode_record(dt));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Query});

    router.add(Method::Post, wire::routes::TaxonomyAssignment, [&runtime](const http::Request& req) {
        auto cmd = wire::Aeds::decode_record<wire::TaxonomyAssignment>(
            req.require_aeds_body(wire::limits::TaxonomyAssignmentFrameBytes),
            wire::limits::TaxonomyAssignmentFrameBytes);
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, false);
        wire::DraftTaxonomy out{};

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 2> lp = {pg::PgParam::i32(cmd.id), pg::PgParam::uuid(admin.uuid)};
            auto arows = db.query(
                "SELECT revision, title, body FROM public.article WHERE id = $1 AND owner_id = $2 AND NOT deleted FOR UPDATE",
                lp);
            if (arows.empty()) throw BusinessError(Rejection::NotFound, "Draft not found.");
            std::int64_t cur_rev = arows[0][0].as_i64();
            if (cur_rev != cmd.expected_revision) throw BusinessError(Rejection::Conflict, "Draft revision changed.");
            std::int64_t next_rev = cur_rev + 1;

            std::array<pg::PgParam, 4> rp = {
                pg::PgParam::i32(cmd.id),
                pg::PgParam::i64(next_rev),
                pg::PgParam::text(arows[0][1].as_str()),
                pg::PgParam::text(arows[0][2].as_str()),
            };
            db.execute(
                "INSERT INTO public.article_revision (article_id, revision, title, body, happened_at) "
                "VALUES ($1, $2, $3, $4, pg_catalog.clock_timestamp())",
                rp);
            copy_revision_metadata(db, cmd.id, cur_rev, next_rev);

            std::array<pg::PgParam, 2> del_p = {pg::PgParam::i32(cmd.id), pg::PgParam::i64(next_rev)};
            db.execute("DELETE FROM public.article_revision_category WHERE article_id = $1 AND revision = $2", del_p);
            db.execute("DELETE FROM public.article_revision_tag WHERE article_id = $1 AND revision = $2", del_p);

            if (cmd.category_id > 0) {
                std::array<pg::PgParam, 3> cp = {
                    pg::PgParam::i32(cmd.id), pg::PgParam::i64(next_rev), pg::PgParam::i32(cmd.category_id),
                };
                db.execute(
                    "INSERT INTO public.article_revision_category (article_id, revision, category_id) VALUES ($1, $2, $3)", cp);
            }
            if (!cmd.tag_ids.empty()) {
                std::array<pg::PgParam, 3> tp = {
                    pg::PgParam::i32(cmd.id),
                    pg::PgParam::i64(next_rev),
                    pg::PgParam::i32_array(cmd.tag_ids),
                };
                db.execute(
                    "INSERT INTO public.article_revision_tag (article_id, revision, tag_id) "
                    "SELECT $1, $2, tid FROM unnest($3::int4[]) AS tid ON CONFLICT DO NOTHING",
                    tp);
            }
            db.execute(
                "UPDATE public.article SET revision = $2, updated_at = pg_catalog.clock_timestamp() WHERE id = $1", del_p);

            out = wire::DraftTaxonomy{cmd.id, next_rev, cmd.category_id, cmd.tag_ids};
        });

        auto resp = http::Response::aeds_owned(wire::Aeds::encode_record(out));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Command});

    router.add(Method::Get, wire::routes::DraftRights, [&runtime](const http::Request& req) {
        std::int32_t id = req.route_i32("id").value_or(0);
        auto conn = runtime.pool.acquire();
        auto admin = runtime.require_admin(conn.get(), req, false);
        std::array<pg::PgParam, 2> p = {pg::PgParam::i32(id), pg::PgParam::uuid(admin.uuid)};
        auto arows = conn.get().query("SELECT revision FROM public.article WHERE id = $1 AND owner_id = $2", p);
        if (arows.empty()) throw BusinessError(Rejection::NotFound, "Draft not found.");
        std::int64_t rev = arows[0][0].as_i64();

        wire::ArticleRightsPolicy pol{};
        pol.id = id;
        pol.revision = rev;
        std::array<pg::PgParam, 2> rp = {pg::PgParam::i32(id), pg::PgParam::i64(rev)};
        auto rrows = conn.get().query(
            "SELECT enabled, license_type, copyright_holder, copyright_year, rights_statement, "
            "attribution_template, copy_policy, max_excerpt_chars, allow_code_copy, show_public_badge, proof_binding_enabled "
            "FROM public.article_revision_rights WHERE article_id = $1 AND revision = $2",
            rp);
        if (!rrows.empty()) {
            const auto& r = rrows[0];
            pol.present = true;
            pol.enabled = r[0].as_bool();
            pol.license_type = r[1].as_str();
            pol.copyright_holder = r[2].as_str();
            pol.copyright_year = r[3].as_i32();
            pol.rights_statement = r[4].as_str();
            pol.attribution_template = r[5].as_str();
            pol.copy_policy = r[6].as_str();
            pol.max_excerpt_chars = r[7].as_i32();
            pol.allow_code_copy = r[8].as_bool();
            pol.show_public_badge = r[9].as_bool();
            pol.proof_binding_enabled = r[10].as_bool();
        }
        auto resp = http::Response::aeds_owned(wire::Aeds::encode_record(pol));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Query});

    router.add(Method::Post, wire::routes::DraftRightsCommand, [&runtime](const http::Request& req) {
        auto cmd = wire::Aeds::decode_record<wire::ArticleRightsCommand>(
            req.require_aeds_body(wire::limits::MaxArticleRightsFrameBytes),
            wire::limits::MaxArticleRightsFrameBytes);
        auto conn = runtime.pool.acquire();
        auto admin = runtime.require_admin(conn.get(), req, false);
        wire::ArticleRightsPolicy out{};

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 2> lp = {pg::PgParam::i32(cmd.id), pg::PgParam::uuid(admin.uuid)};
            auto arows = db.query(
                "SELECT revision, title, body FROM public.article WHERE id = $1 AND owner_id = $2 AND NOT deleted FOR UPDATE",
                lp);
            if (arows.empty()) throw BusinessError(Rejection::NotFound, "Draft not found.");
            std::int64_t cur_rev = arows[0][0].as_i64();
            if (cur_rev != cmd.expected_revision) throw BusinessError(Rejection::Conflict, "Draft revision changed.");
            std::int64_t next_rev = cur_rev + 1;

            std::array<pg::PgParam, 4> rp = {
                pg::PgParam::i32(cmd.id),
                pg::PgParam::i64(next_rev),
                pg::PgParam::text(arows[0][1].as_str()),
                pg::PgParam::text(arows[0][2].as_str()),
            };
            db.execute(
                "INSERT INTO public.article_revision (article_id, revision, title, body, happened_at) "
                "VALUES ($1, $2, $3, $4, pg_catalog.clock_timestamp())",
                rp);
            copy_revision_metadata(db, cmd.id, cur_rev, next_rev);

            std::array<pg::PgParam, 2> del_p = {pg::PgParam::i32(cmd.id), pg::PgParam::i64(next_rev)};
            db.execute("DELETE FROM public.article_revision_rights WHERE article_id = $1 AND revision = $2", del_p);

            std::array<pg::PgParam, 13> ip = {
                pg::PgParam::i32(cmd.id),
                pg::PgParam::i64(next_rev),
                pg::PgParam::boolean(cmd.enabled),
                pg::PgParam::text(cmd.license_type),
                pg::PgParam::text(cmd.copyright_holder),
                pg::PgParam::i32(cmd.copyright_year),
                pg::PgParam::text(cmd.rights_statement),
                pg::PgParam::text(cmd.attribution_template),
                pg::PgParam::text(cmd.copy_policy),
                pg::PgParam::i32(cmd.max_excerpt_chars),
                pg::PgParam::boolean(cmd.allow_code_copy),
                pg::PgParam::boolean(cmd.show_public_badge),
                pg::PgParam::boolean(cmd.proof_binding_enabled),
            };
            db.execute(
                "INSERT INTO public.article_revision_rights "
                "(article_id, revision, enabled, license_type, copyright_holder, copyright_year, rights_statement, "
                " attribution_template, copy_policy, max_excerpt_chars, allow_code_copy, show_public_badge, proof_binding_enabled) "
                "VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10, $11, $12, $13)",
                ip);
            db.execute(
                "UPDATE public.article SET revision = $2, updated_at = pg_catalog.clock_timestamp() WHERE id = $1", del_p);

            out = wire::ArticleRightsPolicy{
                cmd.id, next_rev, true, cmd.enabled, cmd.license_type, cmd.copyright_holder, cmd.copyright_year,
                cmd.rights_statement, cmd.attribution_template, cmd.copy_policy, cmd.max_excerpt_chars,
                cmd.allow_code_copy, cmd.show_public_badge, cmd.proof_binding_enabled
            };
        });

        auto resp = http::Response::aeds_owned(wire::Aeds::encode_record(out));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Command});

    router.add(Method::Get, wire::routes::ArticleSummary, [&runtime](const http::Request& req) {
        std::int32_t id = req.route_i32("id").value_or(0);
        if (id <= 0) throw BusinessError(Rejection::NotFound, "Article not found.");
        auto rev_q = req.query_bounded("revision", 19);
        auto src_q = req.query_bounded("sourceRevision", 19);
        std::optional<std::int64_t> req_rev = rev_q ? parse_i64_strict(*rev_q) : std::nullopt;
        std::optional<std::int64_t> src_rev = src_q ? parse_i64_strict(*src_q) : std::nullopt;
        if ((rev_q && (!req_rev || *req_rev <= 0)) || (src_q && (!src_rev || *src_rev <= 0))) {
            throw BusinessError(Rejection::Invalid, "Invalid article summary revision.");
        }

        auto conn = runtime.pool.acquire();
        auto admin = runtime.require_admin(conn.get(), req, false);
        std::array<pg::PgParam, 2> ap = {pg::PgParam::i32(id), pg::PgParam::uuid(admin.uuid)};
        auto arows = conn.get().query("SELECT revision FROM public.article WHERE id = $1 AND owner_id = $2", ap);
        if (arows.empty()) throw BusinessError(Rejection::NotFound, "Article not found.");
        std::int64_t cur_rev = arows[0][0].as_i64();
        if (req_rev && *req_rev != cur_rev) throw BusinessError(Rejection::Conflict, "Draft revision changed.");
        std::int64_t target_rev = src_rev.value_or(req_rev.value_or(cur_rev));
        if (src_rev && *src_rev >= req_rev.value_or(cur_rev)) {
            throw BusinessError(Rejection::Invalid, "Invalid source revision.");
        }
        std::array<pg::PgParam, 2> rp = {pg::PgParam::i32(id), pg::PgParam::i64(target_rev)};
        auto rows = conn.get().query(
            "SELECT COALESCE(author_summary, '') FROM public.article_revision WHERE article_id = $1 AND revision = $2", rp);
        if (rows.empty()) throw BusinessError(Rejection::NotFound, "Revision not found.");
        wire::Writer w;
        w.i32(id);
        w.i64(target_rev);
        w.text(rows[0][0].as_str(), wire::limits::ArticleSummaryReadBytes);
        auto resp = http::Response::aeds_owned(wire::Aeds::encode(wire::FrameType::ArticleSummary, w.written()));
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

        auto conn = runtime.pool.acquire();
        auto admin = runtime.require_admin(conn.get(), req, false);
        wire::Draft draft{};

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 2> lp = {pg::PgParam::i32(id), pg::PgParam::uuid(admin.uuid)};
            auto arows = db.query(
                "SELECT revision, title, body, (published_revision IS NOT NULL) FROM public.article "
                "WHERE id = $1 AND owner_id = $2 AND NOT deleted FOR UPDATE",
                lp);
            if (arows.empty()) throw BusinessError(Rejection::NotFound, "Draft not found.");
            std::int64_t cur_rev = arows[0][0].as_i64();
            if (cur_rev != expected_rev) throw BusinessError(Rejection::Conflict, "Draft revision changed.");
            std::int64_t next_rev = cur_rev + 1;

            std::array<pg::PgParam, 5> rp = {
                pg::PgParam::i32(id),
                pg::PgParam::i64(next_rev),
                pg::PgParam::text(arows[0][1].as_str()),
                pg::PgParam::text(arows[0][2].as_str()),
                summary.empty() ? pg::PgParam::null(pg::oid::Text) : pg::PgParam::text(summary),
            };
            db.execute(
                "INSERT INTO public.article_revision (article_id, revision, title, body, happened_at, author_summary) "
                "VALUES ($1, $2, $3, $4, pg_catalog.clock_timestamp(), $5)",
                rp);
            copy_revision_metadata(db, id, cur_rev, next_rev);
            std::array<pg::PgParam, 3> sp = {
                pg::PgParam::i32(id),
                pg::PgParam::i64(next_rev),
                summary.empty() ? pg::PgParam::null(pg::oid::Text) : pg::PgParam::text(summary),
            };
            db.execute("UPDATE public.article_revision SET author_summary = $3 WHERE article_id = $1 AND revision = $2", sp);

            std::array<pg::PgParam, 2> up = {pg::PgParam::i32(id), pg::PgParam::i64(next_rev)};
            db.execute("UPDATE public.article SET revision = $2, updated_at = pg_catalog.clock_timestamp() WHERE id = $1", up);
            draft = wire::Draft{id, next_rev, arows[0][1].as_str(), arows[0][2].as_str(), arows[0][3].as_bool()};
        });

        auto resp = http::Response::aeds_owned(wire::Aeds::encode_record(draft));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Command});

    router.add(Method::Get, wire::routes::DraftSchedule, [&runtime](const http::Request& req) {
        std::int32_t id = req.route_i32("id").value_or(0);
        auto conn = runtime.pool.acquire();
        auto admin = runtime.require_admin(conn.get(), req, false);
        std::array<pg::PgParam, 2> p = {pg::PgParam::i32(id), pg::PgParam::uuid(admin.uuid)};
        auto rows = conn.get().query(
            "SELECT a.revision, COALESCE(a.published_revision, 0), s.due_at "
            "FROM public.article a "
            "LEFT JOIN public.article_schedule s ON s.article_id = a.id "
            "WHERE a.id = $1 AND a.owner_id = $2",
            p);
        if (rows.empty()) throw BusinessError(Rejection::NotFound, "Draft not found.");
        wire::ArticleSchedule sch;
        sch.id = id;
        sch.revision = rows[0][0].as_i64();
        sch.published_revision = rows[0][1].as_i64();
        sch.due_unix_ms = rows[0][2].is_null ? 0 : rows[0][2].as_unix_ms();
        auto resp = http::Response::aeds_owned(wire::Aeds::encode_record(sch));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Query});

    router.add(Method::Get, wire::routes::AuthorArticles, [&runtime](const http::Request& req) {
        return handle_author_article_page_query(runtime, req, true);
    }, {RatePolicy::Query});

    router.add(Method::Get, wire::routes::DraftRevisionHistory, [&runtime](const http::Request& req) {
        std::int32_t id = req.route_i32("id").value_or(0);
        if (id <= 0) throw BusinessError(Rejection::NotFound, "Article not found.");
        auto rev_q = req.query_bounded("revision", 19);
        auto cur_q = req.query_bounded("cursor", 64);

        auto conn = runtime.pool.acquire();
        auto admin = runtime.require_admin(conn.get(), req, false);
        std::array<pg::PgParam, 2> p = {pg::PgParam::i32(id), pg::PgParam::uuid(admin.uuid)};
        auto arows = conn.get().query(
            "SELECT revision, COALESCE(published_revision, 0) FROM public.article WHERE id = $1 AND owner_id = $2", p);
        if (arows.empty()) throw BusinessError(Rejection::NotFound, "Article not found.");
        const std::int64_t cur_rev = arows[0][0].as_i64();
        const std::int64_t pub_rev = arows[0][1].as_i64();
        std::int64_t base_rev = cur_rev;
        if (rev_q && !rev_q->empty()) {
            auto parsed = parse_i64_strict(*rev_q);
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
                auto exp = crypto::hmac_sha256(runtime.cursor_key, mac_in);
                if (before_v <= 0 || !crypto::fixed_time_equals(std::span<const std::uint8_t>(raw->data() + 8, 32), exp)) {
                    throw BusinessError(Rejection::Invalid, "Invalid revision history cursor.");
                }
                upper_rev = before_v;
            } else {
                auto parsed = parse_i64_strict(*cur_q);
                if (!parsed || *parsed <= 0) throw BusinessError(Rejection::Invalid, "Invalid revision history cursor.");
                upper_rev = *parsed;
            }
        }
        std::array<pg::PgParam, 2> rp = {pg::PgParam::i32(id), pg::PgParam::i64(upper_rev)};
        auto rrows = conn.get().query(
            "SELECT r.revision, r.title, r.happened_at, COALESCE(rb.source_revision, 0), COALESCE(rb.reason, '') "
            "FROM public.article_revision r "
            "LEFT JOIN public.article_rollback rb ON rb.article_id = r.article_id AND rb.revision = r.revision "
            "WHERE r.article_id = $1 AND r.revision < $2 "
            "ORDER BY r.revision DESC LIMIT 21",
            rp);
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
            auto mac = crypto::hmac_sha256(runtime.cursor_key, mac_in);
            std::memcpy(raw.data() + 8, mac.data(), 32);
            next_cursor = base64url_encode(raw); // 40B -> exact 54 base64url chars
        }
        wire::Writer w;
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
        auto resp = http::Response::aeds_owned(wire::Aeds::encode(wire::FrameType::RevisionHistory, w.written()));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Query});

    router.add(Method::Get, wire::routes::DraftRevisionComparison, [&runtime](const http::Request& req) {
        std::int32_t id = req.route_i32("id").value_or(0);
        auto src_sv = req.route_param("sourceRevision");
        auto src_rev = src_sv ? parse_i64_strict(*src_sv) : std::nullopt;
        if (id <= 0 || !src_rev || *src_rev <= 0) throw BusinessError(Rejection::Invalid, "Invalid revision coordinate.");
        auto rev_q = req.query_bounded("revision", 19);
        auto map_q = req.query_bounded("map", 32).value_or("");

        auto conn = runtime.pool.acquire();
        auto admin = runtime.require_admin(conn.get(), req, false);
        std::array<pg::PgParam, 2> ap = {pg::PgParam::i32(id), pg::PgParam::uuid(admin.uuid)};
        auto arows = conn.get().query(
            "SELECT revision, title, body FROM public.article WHERE id = $1 AND owner_id = $2", ap);
        if (arows.empty()) throw BusinessError(Rejection::NotFound, "Article not found.");
        std::int64_t cur_rev = arows[0][0].as_i64();
        if (rev_q && !rev_q->empty()) {
            auto rv = parse_i64_strict(*rev_q);
            if (!rv || *rv != cur_rev) throw BusinessError(Rejection::Conflict, "Draft revision changed.");
        }
        if (*src_rev >= cur_rev) throw BusinessError(Rejection::Invalid, "Source revision must be older than current revision.");

        std::array<pg::PgParam, 2> sp = {pg::PgParam::i32(id), pg::PgParam::i64(*src_rev)};
        auto srows = conn.get().query(
            "SELECT title, body, COALESCE(author_summary, '') FROM public.article_revision WHERE article_id = $1 AND revision = $2", sp);
        if (srows.empty()) throw BusinessError(Rejection::NotFound, "Source revision not found.");

        if (map_q == "metadata") {
            auto write_rev_meta = [&](wire::Writer& w, std::int64_t rnum) -> std::string {
                std::array<pg::PgParam, 2> mp = {pg::PgParam::i32(id), pg::PgParam::i64(rnum)};
                auto sum_c = conn.get().scalar("SELECT COALESCE(author_summary, '') FROM public.article_revision WHERE article_id = $1 AND revision = $2", mp);
                w.text(sum_c ? sum_c->as_str() : "", wire::limits::ArticleSummaryReadBytes);
                auto crow = conn.get().query(
                    "SELECT c.id, c.name FROM public.article_revision_category arc "
                    "JOIN public.category c ON c.id = arc.category_id WHERE arc.article_id = $1 AND arc.revision = $2", mp);
                if (!crow.empty()) {
                    w.i32(crow[0][0].as_i32()).text(crow[0][1].as_str(), wire::limits::TaxonomyNameBytes);
                } else {
                    w.i32(0);
                }
                auto trows = conn.get().query(
                    "SELECT t.id, t.name FROM public.article_revision_tag art "
                    "JOIN public.tag t ON t.id = art.tag_id WHERE art.article_id = $1 AND art.revision = $2 ORDER BY t.id ASC LIMIT 32", mp);
                w.i32(static_cast<std::int32_t>(trows.row_count()));
                for (const auto& tr : trows.rows) {
                    w.i32(tr[0].as_i32()).text(tr[1].as_str(), wire::limits::TaxonomyNameBytes);
                }
                auto cov = conn.get().scalar("SELECT asset_id::text FROM public.article_revision_cover WHERE article_id = $1 AND revision = $2", mp);
                return (cov && !cov->is_null) ? cov->as_str() : "none";
            };
            wire::Writer w;
            w.i32(id).i64(cur_rev).i64(*src_rev);
            std::string cur_cov = write_rev_meta(w, cur_rev);
            std::string src_cov = write_rev_meta(w, *src_rev);
            auto resp = http::Response::aeds_owned(wire::Aeds::encode(wire::FrameType::RevisionMetadataComparison, w.written()));
            resp.set_no_store();
            resp.set_header(wire::headers::ArticleCover, cur_cov);
            resp.set_header(wire::headers::SourceArticleCover, src_cov);
            return resp;
        }
        if (map_q == "body-insertion") {
            wire::DraftRevisionBodyInsertion out{};
            out.id = id;
            out.revision = cur_rev;
            out.source_revision = *src_rev;
            if (cur_rev == *src_rev + 1) {
                std::array<pg::PgParam, 2> bp = {pg::PgParam::i32(id), pg::PgParam::i64(cur_rev)};
                auto brows = conn.get().query(
                    "SELECT offset_utf16, length_utf16, encode(source_digest, 'hex'), encode(body_digest, 'hex') "
                    "FROM public.article_body_insertion WHERE article_id = $1 AND revision = $2 "
                    "  AND offset_utf16 IS NOT NULL AND length_utf16 IS NOT NULL", bp);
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
            auto resp = http::Response::aeds_owned(wire::Aeds::encode_record(out));
            resp.set_no_store();
            return resp;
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
                std::array<pg::PgParam, 3> bp = {
                    pg::PgParam::i32(id), pg::PgParam::i64(*src_rev + 1), pg::PgParam::i64(cur_rev),
                };
                auto brows = conn.get().query(
                    "SELECT revision, offset_utf16, length_utf16, encode(source_digest, 'hex'), "
                    "       encode(body_digest, 'hex'), operations, edit_texts "
                    "FROM public.article_body_insertion "
                    "WHERE article_id = $1 AND revision BETWEEN $2 AND $3 "
                    "ORDER BY revision ASC", bp);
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
            wire::Writer w;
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
            auto resp = http::Response::aeds_owned(wire::Aeds::encode(
                is_edit_chain ? wire::FrameType::DraftRevisionBodyEditChain : wire::FrameType::DraftRevisionBodyInsertionChain,
                w.written()));
            resp.set_no_store();
            return resp;
        }
        if (map_q == "properties") {
            wire::Writer w;
            w.i32(id).i64(*src_rev).i64(0).i64(0).text("", wire::limits::PropertyKeyBytes).i32(0);
            auto resp = http::Response::aeds_owned(wire::Aeds::encode(wire::FrameType::PropertyEditor, w.written()));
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
        auto resp = http::Response::aeds_owned(wire::Aeds::encode_record(cmp));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Query});

    router.add(Method::Post, wire::routes::DraftRollback, [&runtime](const http::Request& req) {
        auto cmd = wire::Aeds::decode_record<wire::DraftRollback>(
            req.require_aeds_body(wire::limits::MaxDraftRollbackFrameBytes),
            wire::limits::MaxDraftRollbackFrameBytes);
        auto conn = runtime.pool.acquire();
        auto admin = runtime.require_admin(conn.get(), req, false);
        wire::Draft result{};

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 2> lp = {pg::PgParam::i32(cmd.id), pg::PgParam::uuid(admin.uuid)};
            auto arows = db.query(
                "SELECT revision, published_revision IS NOT NULL FROM public.article "
                "WHERE id = $1 AND owner_id = $2 AND NOT deleted FOR UPDATE",
                lp);
            if (arows.empty()) throw BusinessError(Rejection::NotFound, "Draft not found.");
            std::int64_t cur_rev = arows[0][0].as_i64();
            if (cur_rev != cmd.expected_revision) throw BusinessError(Rejection::Conflict, "Draft revision changed.");

            std::array<pg::PgParam, 2> sp = {pg::PgParam::i32(cmd.id), pg::PgParam::i64(cmd.source_revision)};
            auto srows = db.query(
                "SELECT title, body FROM public.article_revision WHERE article_id = $1 AND revision = $2", sp);
            if (srows.empty()) throw BusinessError(Rejection::NotFound, "Source revision not found.");

            std::int64_t next_rev = cur_rev + 1;
            std::string title = srows[0][0].as_str();
            std::string body = srows[0][1].as_str();

            std::array<pg::PgParam, 4> rp = {
                pg::PgParam::i32(cmd.id), pg::PgParam::i64(next_rev), pg::PgParam::text(title), pg::PgParam::text(body),
            };
            db.execute(
                "INSERT INTO public.article_revision (article_id, revision, title, body, happened_at) "
                "VALUES ($1, $2, $3, $4, pg_catalog.clock_timestamp())",
                rp);
            copy_revision_metadata(db, cmd.id, cmd.source_revision, next_rev);
            db.execute(
                "UPDATE public.article SET revision = $2, title = $3, body = $4, updated_at = pg_catalog.clock_timestamp() "
                "WHERE id = $1",
                rp);

            result = wire::Draft{cmd.id, next_rev, std::move(title), std::move(body), arows[0][1].as_bool()};
        });

        auto resp = http::Response::aeds_owned(wire::Aeds::encode_record(result));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Command});

    // Authoring Workspace & Recovery Scope
    router.add(Method::Get, wire::routes::DraftRecoveryScope, [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire();
        auto admin = runtime.require_admin(conn.get(), req, false);
        auto site_cell = conn.get().scalar("SELECT site_id FROM public.authoring_recovery_site WHERE singleton");
        wire::DraftRecoveryScope sc{site_cell ? site_cell->as_uuid() : random_uuid_v4(), admin.uuid};
        auto resp = http::Response::aeds_owned(wire::Aeds::encode_record(sc));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Query});

    router.add(Method::Get, wire::routes::AuthoringWorkspace, [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire();
        auto admin = runtime.require_admin(conn.get(), req, false);
        std::array<pg::PgParam, 1> p = {pg::PgParam::uuid(admin.uuid)};
        auto rows = conn.get().query(
            "SELECT schema_version, revision, updated_at, active_article_id, tabs "
            "FROM public.authoring_workspace WHERE user_id = $1",
            p);
        wire::AuthoringWorkspaceSnapshot snap{1, 0, 0, 0, {}, 0};
        if (!rows.empty()) {
            snap.schema_version = rows[0][0].as_i32(1);
            snap.revision = rows[0][1].as_i64();
            snap.updated_at_unix_ms = rows[0][2].as_unix_ms();
            snap.active_article_id = rows[0][3].as_i32();
            snap.tabs = rows[0][4].as_i32_array();
        }
        auto resp = http::Response::aeds_owned(wire::Aeds::encode_record(snap));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Query});

    router.add(Method::Post, wire::routes::AuthoringWorkspace, [&runtime](const http::Request& req) {
        auto cmd = wire::Aeds::decode_record<wire::AuthoringWorkspaceCommand>(
            req.require_aeds_body(wire::limits::MaxAuthoringWorkspaceFrameBytes),
            wire::limits::MaxAuthoringWorkspaceFrameBytes);
        auto conn = runtime.pool.acquire();
        auto admin = runtime.require_admin(conn.get(), req, false);
        wire::AuthoringWorkspaceSnapshot snap{1, 1, unix_ms_now(), cmd.active_article_id, cmd.tabs, 0};

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 1> p = {pg::PgParam::uuid(admin.uuid)};
            auto cur = db.scalar("SELECT revision FROM public.authoring_workspace WHERE user_id = $1 FOR UPDATE", p);
            std::int64_t cur_rev = cur ? cur->as_i64() : 0;
            if (cur_rev != cmd.expected_revision) {
                throw BusinessError(Rejection::Conflict, "Authoring workspace changed concurrently.");
            }
            snap.revision = cur_rev + 1;
            std::array<pg::PgParam, 4> up = {
                pg::PgParam::uuid(admin.uuid),
                pg::PgParam::i64(snap.revision),
                pg::PgParam::i32(cmd.active_article_id),
                pg::PgParam::i32_array(cmd.tabs),
            };
            db.execute(
                "INSERT INTO public.authoring_workspace (user_id, schema_version, revision, updated_at, active_article_id, tabs) "
                "VALUES ($1, 1, $2, pg_catalog.clock_timestamp(), $3, $4) "
                "ON CONFLICT (user_id) DO UPDATE SET revision = EXCLUDED.revision, "
                "updated_at = EXCLUDED.updated_at, active_article_id = EXCLUDED.active_article_id, tabs = EXCLUDED.tabs",
                up);
        });

        auto resp = http::Response::aeds_owned(wire::Aeds::encode_record(snap));
        resp.set_no_store();
        return resp;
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
            auto exp_rev = exp_q ? parse_i64_strict(*exp_q) : std::nullopt;
            auto src_rev = src_q ? parse_i64_strict(*src_q) : exp_rev;
            if (id <= 0) throw BusinessError(Rejection::Invalid, "Invalid article id.");

            auto conn = runtime.pool.acquire();
            auto admin = runtime.require_admin(conn.get(), req, false);
            std::array<pg::PgParam, 2> ap = {pg::PgParam::i32(id), pg::PgParam::uuid(admin.uuid)};
            auto arows = conn.get().query("SELECT revision FROM public.article WHERE id = $1 AND owner_id = $2", ap);
            if (arows.empty()) throw BusinessError(Rejection::NotFound, "Article not found.");
            std::int64_t cur_rev = arows[0][0].as_i64();
            if (exp_rev && *exp_rev != cur_rev) throw BusinessError(Rejection::Conflict, "Article revision changed.");
            std::int64_t target_rev = src_rev.value_or(cur_rev);
            if (target_rev <= 0 || target_rev > cur_rev) {
                throw BusinessError(Rejection::Invalid, "A valid source revision is required.");
            }

            std::array<pg::PgParam, 2> rp = {pg::PgParam::i32(id), pg::PgParam::i64(target_rev)};
            auto rrows = conn.get().query(
                "SELECT title, body FROM public.article_revision WHERE article_id = $1 AND revision = $2", rp);
            if (rrows.empty()) throw BusinessError(Rejection::NotFound, "Source revision not found.");

            auto bytes = render_fn(rrows[0][0].as_str(), rrows[0][1].as_str(), target_rev);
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
            return str_vec(full);
        });

    register_sync_export("html", "text/html; charset=utf-8", RatePolicy::Command,
        [](const std::string& title, const std::string& body, std::int64_t) {
            std::string full = std::format(
                "<!DOCTYPE html><html lang=\"zh-CN\"><head><meta charset=\"utf-8\"><title>{}</title></head>"
                "<body><article><h1>{}</h1>{}</article></body></html>",
                http::html_escape(title), http::html_escape(title), markdown::render_safe_html(body));
            return str_vec(full);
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
        std::optional<std::int64_t> cursor_id = cursor_q ? parse_i64_strict(*cursor_q) : std::nullopt;

        auto conn = runtime.pool.acquire(pg::DbClass::PublicRead);
        pg::PgTransaction tx(conn.get(), pg::IsolationLevel::RepeatableRead, true);
        conn.get().execute("SET LOCAL statement_timeout = '2s'");

        pg::PgResult root_rows;
        if (cursor_id) {
            std::array<pg::PgParam, 2> p = {pg::PgParam::i32(article_id), pg::PgParam::i64(*cursor_id)};
            root_rows = conn.get().query(
                "SELECT c.id, c.deleted, c.body, c.author_mode, c.display_name, c.display_language, COALESCE(c.scope_label, ''), "
                "c.created_at, c.edited_at IS NOT NULL "
                "FROM public.comment c WHERE c.article_id = $1 AND c.parent_id IS NULL AND c.moderation_status = 1 AND c.id < $2 "
                "  AND NOT EXISTS (SELECT 1 FROM public.comment_blocked_region br WHERE br.article_id = c.article_id AND br.comment_id = c.id) "
                "ORDER BY c.id DESC LIMIT 21",
                p);
        } else {
            std::array<pg::PgParam, 1> p = {pg::PgParam::i32(article_id)};
            root_rows = conn.get().query(
                "SELECT c.id, c.deleted, c.body, c.author_mode, c.display_name, c.display_language, COALESCE(c.scope_label, ''), "
                "c.created_at, c.edited_at IS NOT NULL "
                "FROM public.comment c WHERE c.article_id = $1 AND c.parent_id IS NULL AND c.moderation_status = 1 "
                "  AND NOT EXISTS (SELECT 1 FROM public.comment_blocked_region br WHERE br.article_id = c.article_id AND br.comment_id = c.id) "
                "ORDER BY c.id DESC LIMIT 21",
                p);
        }

        const bool has_more = root_rows.row_count() > 20;
        const std::size_t cnt = std::min<std::size_t>(20, root_rows.row_count());
        std::optional<std::int64_t> next_cursor;
        std::vector<contracts::CommentRootWireView> roots;
        roots.reserve(cnt);
        std::vector<std::int64_t> root_ids;
        root_ids.reserve(cnt);
        std::unordered_map<std::int64_t, std::size_t> root_pos;
        root_pos.reserve(cnt * 2 + 1);

        for (std::size_t i = 0; i < cnt; ++i) {
            const auto& r = root_rows[i];
            contracts::CommentRootWireView rv;
            rv.node.id = r[0].as_i64();
            rv.node.root_id = rv.node.id;
            rv.node.depth = 0;
            rv.node.is_deleted = r[1].as_bool();
            rv.node.content = rv.node.is_deleted ? "" : r[2].as_str();
            rv.node.author.mode = static_cast<std::uint8_t>(r[3].as_i16());
            rv.node.author.display_name = r[4].as_str();
            rv.node.author.display_language = r[5].as_str();
            rv.node.author.scope_label = r[6].as_str();
            rv.node.created_at_ms = r[7].as_unix_ms();
            rv.node.is_edited = r[8].as_bool();
            if (has_more && i + 1 == cnt) next_cursor = rv.node.id;
            root_pos.emplace(rv.node.id, i);
            root_ids.push_back(rv.node.id);
            roots.push_back(std::move(rv));
        }

        // Single batched window-function query for all up to 20 roots (eliminates N+1!)
        if (!root_ids.empty()) {
            std::array<pg::PgParam, 2> cp = {pg::PgParam::i32(article_id), pg::PgParam::i64_array(root_ids)};
            auto crows = conn.get().query(
                "SELECT parent_id, id, reply_to_id, depth, deleted, body, author_mode, display_name, "
                "display_language, COALESCE(scope_label, ''), created_at, edited_at IS NOT NULL "
                "FROM ("
                "  SELECT parent_id, id, reply_to_id, depth, deleted, body, author_mode, display_name, "
                "         display_language, scope_label, created_at, edited_at, "
                "         ROW_NUMBER() OVER (PARTITION BY parent_id ORDER BY id ASC) AS rn "
                "  FROM public.comment c "
                "  WHERE c.article_id = $1 AND c.parent_id = ANY($2::bigint[]) AND c.moderation_status = 1 "
                "    AND NOT EXISTS (SELECT 1 FROM public.comment_blocked_region br WHERE br.article_id = c.article_id AND br.comment_id = c.id)"
                ") sub "
                "WHERE rn <= 4 "
                "ORDER BY parent_id ASC, id ASC",
                cp);
            for (const auto& cr : crows.rows) {
                std::int64_t pid = cr[0].as_i64();
                auto pit = root_pos.find(pid);
                if (pit == root_pos.end()) continue;
                auto& rv = roots[pit->second];
                if (rv.children.size() >= 3) {
                    rv.node.has_more_children = true;
                    continue;
                }
                contracts::CommentNodeWireView cn;
                cn.id = cr[1].as_i64();
                cn.parent_id = pid;
                cn.root_id = pid;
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
                rv.children.push_back(std::move(cn));
                rv.node.child_count = static_cast<std::int32_t>(rv.children.size());
            }
        }
        tx.commit();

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
        auto parent_id = pid_sv ? parse_i64_strict(*pid_sv) : std::nullopt;
        if (article_id <= 0 || !parent_id || *parent_id <= 0) {
            throw BusinessError(Rejection::NotFound, "Parent comment not found.");
        }
        auto snap = runtime.publications.current();
        if (!snap || !snap->article_index_by_id.contains(article_id)) {
            throw BusinessError(Rejection::NotFound, "Article not found.");
        }
        auto conn = runtime.pool.acquire(pg::DbClass::PublicRead);
        std::array<pg::PgParam, 2> p = {pg::PgParam::i32(article_id), pg::PgParam::i64(*parent_id)};
        auto prows = conn.get().query("SELECT root_id FROM public.comment WHERE article_id = $1 AND id = $2", p);
        if (prows.empty()) throw BusinessError(Rejection::NotFound, "Parent comment not found.");
        std::int64_t root_id = prows[0][0].as_i64();

        auto crows = conn.get().query(
            "SELECT c.id, c.reply_to_id, c.depth, c.deleted, c.body, c.author_mode, c.display_name, "
            "c.display_language, COALESCE(c.scope_label, ''), c.created_at, c.edited_at IS NOT NULL "
            "FROM public.comment c WHERE c.article_id = $1 AND c.parent_id = $2 AND c.moderation_status = 1 "
            "  AND NOT EXISTS (SELECT 1 FROM public.comment_blocked_region br WHERE br.article_id = c.article_id AND br.comment_id = c.id) "
            "ORDER BY c.id ASC LIMIT 50",
            p);
        std::vector<contracts::CommentNodeWireView> children;
        for (const auto& cr : crows.rows) {
            contracts::CommentNodeWireView cn;
            cn.id = cr[0].as_i64();
            cn.parent_id = *parent_id;
            cn.root_id = root_id;
            if (!cr[1].is_null) cn.reply_to_id = cr[1].as_i64();
            cn.depth = cr[2].as_i32();
            cn.is_deleted = cr[3].as_bool();
            cn.content = cn.is_deleted ? "" : cr[4].as_str();
            cn.author.mode = static_cast<std::uint8_t>(cr[5].as_i16());
            cn.author.display_name = cr[6].as_str();
            cn.author.display_language = cr[7].as_str();
            cn.author.scope_label = cr[8].as_str();
            cn.created_at_ms = cr[9].as_unix_ms();
            cn.is_edited = cr[10].as_bool();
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

        auto conn = runtime.pool.acquire();
        auto actor = runtime.require_reader(conn.get(), req);
        std::array<pg::PgParam, 1> p = {pg::PgParam::uuid(actor.uuid)};
        auto hcell = conn.get().scalar("SELECT display_name FROM public.comment_public_handle WHERE user_id = $1", p);

        wire::PublicCommentEligibility elig{
            article_id, pub_id, hcell ? hcell->as_str() : actor.handle_or_name
        };
        auto resp = http::Response::aeds_owned(wire::Aeds::encode_record(elig));
        resp.set_no_store();
        if (runtime.capabilities.signed_in_comment_replies) {
            resp.set_header(wire::headers::CommentReplyEnabled, "1");
        }
        return resp;
    }, {RatePolicy::Query});

    router.add(Method::Post, wire::routes::PublicCommentPowChallenge, [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire();
        auto actor = runtime.require_reader(conn.get(), req);
        auto sec_cell = conn.get().scalar("SELECT proof_seconds FROM public.root_comment_pow_policy WHERE singleton");
        std::int32_t ttl = sec_cell ? sec_cell->as_i32(120) : 120;
        return make_pow_challenge(runtime, req, std::format("root-comment:{}", actor.uuid.to_string()), ttl);
    }, {RatePolicy::Command});

    router.add(Method::Post, wire::routes::PublicCommentReplyPow, [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire();
        auto actor = runtime.require_reader(conn.get(), req);
        return make_pow_challenge(runtime, req, std::format("reply-comment:{}", actor.uuid.to_string()));
    }, {RatePolicy::Command});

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

        auto fp = crypto::Sha256::hash(std::format("root-comment|{}|{}|{}|{}",
            sub.article_id, sub.publication, sub.display_name, sub.body));

        auto conn = runtime.pool.acquire();
        auto actor = runtime.require_reader(conn.get(), req);
        wire::PublicCommentSubmissionResult res{};

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 2> cp = {pg::PgParam::uuid(actor.uuid), pg::PgParam::uuid(sub.idempotency_key)};
            auto existing = db.query(
                "SELECT csc.fingerprint, csc.article_id, csc.comment_id, c.moderation_status "
                "FROM public.comment_submit_command csc "
                "JOIN public.comment c ON c.article_id = csc.article_id AND c.id = csc.comment_id "
                "WHERE csc.user_id = $1 AND csc.command_id = $2",
                cp);
            if (!existing.empty()) {
                if (!crypto::fixed_time_equals(existing[0][0].as_bytes(), fp)) {
                    throw BusinessError(Rejection::Conflict, "Idempotency key reused with different comment.");
                }
                res = wire::PublicCommentSubmissionResult{
                    existing[0][1].as_i32(), existing[0][2].as_i64(), existing[0][3].as_i32(), true
                };
                return;
            }

            auto sec_cell = db.scalar("SELECT proof_seconds FROM public.root_comment_pow_policy WHERE singleton");
            std::int32_t ttl = sec_cell ? sec_cell->as_i32(120) : 120;
            require_scoped_pow(runtime, db, req, std::format("root-comment:{}", actor.uuid.to_string()), ttl);

            std::array<pg::PgParam, 1> wp = {pg::PgParam::i32(sub.article_id)};
            auto open_w = db.scalar("SELECT 1 FROM public.comment_public_write WHERE article_id = $1", wp);
            if (!open_w) throw BusinessError(Rejection::Forbidden, "Comments are closed for this article.");

            auto screen = screen_comment_content(
                runtime, db, sub.article_id, req.header("X-Fsus-Region").value_or(""), sub.body, false);
            if (screen.blocked) throw BusinessError(Rejection::Forbidden, screen.reason);

            auto next_id_cell = db.scalar("SELECT nextval(pg_get_serial_sequence('public.comment', 'id'))");
            std::int64_t cid = next_id_cell ? next_id_cell->as_i64() : 1;

            std::array<pg::PgParam, 4> ip = {
                pg::PgParam::i32(sub.article_id),
                pg::PgParam::i64(cid),
                pg::PgParam::text(sub.body),
                pg::PgParam::text(sub.display_name),
            };
            db.execute(
                "INSERT INTO public.comment "
                "(article_id, id, parent_id, root_id, parent_depth, reply_to_id, depth, moderation_status, deleted, "
                " body, author_mode, display_name, display_language, created_at) "
                "VALUES ($1, $2, NULL, $2, NULL, NULL, 0, 0, false, $3, 3, $4, 'zh-CN', pg_catalog.clock_timestamp())",
                ip);

            std::array<pg::PgParam, 2> hp = {pg::PgParam::uuid(actor.uuid), pg::PgParam::text(sub.display_name)};
            db.execute(
                "INSERT INTO public.comment_public_handle (user_id, display_name) VALUES ($1, $2) "
                "ON CONFLICT (user_id) DO UPDATE SET display_name = EXCLUDED.display_name",
                hp);

            std::array<pg::PgParam, 3> op = {
                pg::PgParam::i32(sub.article_id), pg::PgParam::i64(cid), pg::PgParam::uuid(actor.uuid),
            };
            db.execute(
                "INSERT INTO public.comment_account_owner (article_id, comment_id, user_id) VALUES ($1, $2, $3)", op);

            std::array<pg::PgParam, 5> sp = {
                pg::PgParam::uuid(actor.uuid),
                pg::PgParam::uuid(sub.idempotency_key),
                pg::PgParam::bytea(fp),
                pg::PgParam::i32(sub.article_id),
                pg::PgParam::i64(cid),
            };
            db.execute(
                "INSERT INTO public.comment_submit_command (user_id, command_id, fingerprint, article_id, comment_id) "
                "VALUES ($1, $2, $3, $4, $5)",
                sp);

            res = wire::PublicCommentSubmissionResult{sub.article_id, cid, 0, false};
        });

        auto resp = http::Response::aeds_owned(wire::Aeds::encode_record(res));
        resp.set_no_store();
        return resp;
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

        auto fp = crypto::Sha256::hash(std::format("reply|{}|{}|{}|{}|{}",
            sub.article_id, sub.publication, sub.parent_id, sub.display_name, sub.body));

        auto conn = runtime.pool.acquire();
        auto actor = runtime.require_reader(conn.get(), req);
        wire::PublicCommentSubmissionResult res{};

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 2> cp = {pg::PgParam::uuid(actor.uuid), pg::PgParam::uuid(sub.idempotency_key)};
            auto existing = db.query(
                "SELECT csc.fingerprint, csc.article_id, csc.comment_id, c.moderation_status "
                "FROM public.comment_submit_command csc "
                "JOIN public.comment c ON c.article_id = csc.article_id AND c.id = csc.comment_id "
                "WHERE csc.user_id = $1 AND csc.command_id = $2",
                cp);
            if (!existing.empty()) {
                if (!crypto::fixed_time_equals(existing[0][0].as_bytes(), fp)) {
                    throw BusinessError(Rejection::Conflict, "Idempotency key reused with different reply.");
                }
                res = wire::PublicCommentSubmissionResult{
                    existing[0][1].as_i32(), existing[0][2].as_i64(), existing[0][3].as_i32(), true
                };
                return;
            }

            require_scoped_pow(runtime, db, req, std::format("reply-comment:{}", actor.uuid.to_string()));

            std::array<pg::PgParam, 1> wp = {pg::PgParam::i32(sub.article_id)};
            auto open_w = db.scalar("SELECT 1 FROM public.comment_public_write WHERE article_id = $1", wp);
            if (!open_w) throw BusinessError(Rejection::Forbidden, "Comments are closed for this article.");

            auto screen = screen_comment_content(
                runtime, db, sub.article_id, req.header("X-Fsus-Region").value_or(""), sub.body, false);
            if (screen.blocked) throw BusinessError(Rejection::Forbidden, screen.reason);

            std::array<pg::PgParam, 2> pp = {pg::PgParam::i32(sub.article_id), pg::PgParam::i64(sub.parent_id)};
            auto prows = db.query(
                "SELECT root_id, depth FROM public.comment "
                "WHERE article_id = $1 AND id = $2 AND moderation_status = 1 AND NOT deleted",
                pp);
            if (prows.empty()) throw BusinessError(Rejection::NotFound, "Parent comment is not available.");
            std::int64_t root_id = prows[0][0].as_i64();
            std::int32_t p_depth = prows[0][1].as_i32();
            if (p_depth >= 32) throw BusinessError(Rejection::Invalid, "Maximum reply depth (32) reached.");
            auto child_cnt = db.scalar("SELECT COUNT(*) FROM public.comment WHERE article_id = $1 AND parent_id = $2", pp);
            if (child_cnt && child_cnt->as_i64() >= 500) {
                throw BusinessError(Rejection::Conflict, "Maximum direct replies (500) reached for this comment.");
            }

            auto next_id_cell = db.scalar("SELECT nextval(pg_get_serial_sequence('public.comment', 'id'))");
            std::int64_t cid = next_id_cell ? next_id_cell->as_i64() : 1;

            std::array<pg::PgParam, 7> ip = {
                pg::PgParam::i32(sub.article_id),
                pg::PgParam::i64(cid),
                pg::PgParam::i64(sub.parent_id),
                pg::PgParam::i64(root_id),
                pg::PgParam::i32(p_depth),
                pg::PgParam::i32(p_depth + 1),
                pg::PgParam::text(sub.body),
            };
            std::array<pg::PgParam, 8> ip_full = {
                ip[0], ip[1], ip[2], ip[3], ip[4], ip[5], ip[6], pg::PgParam::text(sub.display_name),
            };
            db.execute(
                "INSERT INTO public.comment "
                "(article_id, id, parent_id, root_id, parent_depth, reply_to_id, depth, moderation_status, deleted, "
                " body, author_mode, display_name, display_language, created_at) "
                "VALUES ($1, $2, $3, $4, $5, $3, $6, 0, false, $7, 3, $8, 'zh-CN', pg_catalog.clock_timestamp())",
                ip_full);

            std::array<pg::PgParam, 3> op = {
                pg::PgParam::i32(sub.article_id), pg::PgParam::i64(cid), pg::PgParam::uuid(actor.uuid),
            };
            db.execute(
                "INSERT INTO public.comment_account_owner (article_id, comment_id, user_id) VALUES ($1, $2, $3)", op);

            std::array<pg::PgParam, 5> sp = {
                pg::PgParam::uuid(actor.uuid),
                pg::PgParam::uuid(sub.idempotency_key),
                pg::PgParam::bytea(fp),
                pg::PgParam::i32(sub.article_id),
                pg::PgParam::i64(cid),
            };
            db.execute(
                "INSERT INTO public.comment_submit_command (user_id, command_id, fingerprint, article_id, comment_id) "
                "VALUES ($1, $2, $3, $4, $5)",
                sp);

            res = wire::PublicCommentSubmissionResult{sub.article_id, cid, 0, false};
        });

        auto resp = http::Response::aeds_owned(wire::Aeds::encode_record(res));
        resp.set_no_store();
        return resp;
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

    router.add(Method::Post, wire::routes::InboxCreatePowChallenge, [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire();
        auto actor = runtime.require_reader(conn.get(), req);
        return make_pow_challenge(runtime, req, std::format("inbox-create:{}", actor.uuid.to_string()));
    }, {RatePolicy::Command});

    router.add(Method::Post, wire::routes::InboxReplyPowChallenge, [&runtime](const http::Request& req) {
        auto id_sv = req.route_param("id");
        auto conv_id = id_sv ? parse_i64_strict(*id_sv) : std::nullopt;
        if (!conv_id || *conv_id <= 0) throw BusinessError(Rejection::NotFound, "Conversation not found.");
        auto conn = runtime.pool.acquire();
        auto actor = runtime.require_reader(conn.get(), req);
        return make_pow_challenge(runtime, req, std::format("inbox-reply:{}:{}", actor.uuid.to_string(), *conv_id));
    }, {RatePolicy::Command});

    auto make_inbox_replay_cursor = [&runtime](const Uuid& account_id, std::int64_t seq) {
        std::array<std::uint8_t, 40> raw{};
        write_i64_le(raw.data(), seq);
        std::array<std::uint8_t, 24> mac_in{};
        std::memcpy(mac_in.data(), account_id.bytes.data(), 16);
        write_i64_le(mac_in.data() + 16, seq);
        auto mac = crypto::hmac_sha256(runtime.cursor_key, mac_in);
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
            auto expected = crypto::hmac_sha256(runtime.cursor_key, mac_in);
            if (!crypto::fixed_time_equals(std::span<const std::uint8_t>(raw->data() + 8, 32), expected)) {
                return std::nullopt;
            }
            return seq;
        }
        return parse_i64_strict(sv);
    };

    router.add(Method::Get, wire::routes::InboxList, [&runtime, make_inbox_replay_cursor](const http::Request& req) {
        auto conn = runtime.pool.acquire();
        auto actor = runtime.require_reader(conn.get(), req);
        std::array<pg::PgParam, 1> p = {pg::PgParam::uuid(actor.uuid)};
        auto rows = conn.get().query(
            "SELECT c.id, c.subject, c.status, c.is_system, c.read_through, c.last_message_at, "
            "       m.sender, m.body, m.sent_at "
            "FROM public.inbox_conversation c "
            "LEFT JOIN public.inbox_message m ON m.conversation_id = c.id AND m.id = c.last_message_id AND NOT m.is_internal "
            "WHERE c.account_id = $1 ORDER BY c.last_message_id DESC NULLS LAST, c.id DESC LIMIT 50",
            p);
        auto seq_cell = conn.get().scalar("SELECT last_sequence FROM public.inbox_delivery WHERE account_id = $1", p);
        std::int64_t latest_seq = seq_cell ? seq_cell->as_i64() : 0;
        std::vector<contracts::InboxListWireItem> items;
        for (const auto& r : rows.rows) {
            contracts::InboxListWireItem it;
            it.id = r[0].as_i64();
            it.subject = r[1].as_str();
            it.status = r[2].as_i32();
            it.is_system = r[3].as_bool();
            it.can_reply = (it.status != 2);
            it.last_message_at_ms = r[5].as_unix_ms();
            it.updated_at_ms = it.last_message_at_ms;
            if (!r[6].is_null) {
                contracts::InboxPreviewWireItem prev;
                prev.sender = r[6].as_i32();
                prev.body = r[7].as_str();
                prev.created_at_ms = r[8].as_unix_ms();
                prev.name = (prev.sender == 0) ? actor.handle_or_name : "FsusBlog";
                it.last_message = std::move(prev);
            }
            items.push_back(std::move(it));
        }
        auto resp = http::Response::aeds_owned(
            contracts::encode_inbox_list_frame(items, static_cast<std::int32_t>(items.size())));
        resp.set_no_store();
        resp.set_header(wire::headers::InboxReplayCursor, make_inbox_replay_cursor(actor.uuid, latest_seq));
        if (runtime.capabilities.private_inbox_writes) {
            resp.set_header(wire::headers::InboxWriteEnabled, "1");
        }
        return resp;
    }, {RatePolicy::Query});

    router.add(Method::Post, wire::routes::InboxList, [&runtime](const http::Request& req) {
        if (!runtime.capabilities.private_inbox_writes) {
            throw BusinessError(Rejection::Forbidden, "Inbox writes are disabled.");
        }
        auto [subject, body] = contracts::decode_inbox_create_frame(req.require_aeds_body(32768));
        auto mut_id = req.header(wire::headers::ClientMutationId).value_or("");
        if (mut_id.empty() || mut_id.size() > 64) {
            throw BusinessError(Rejection::Invalid, "Missing X-Fsus-Client-Mutation-Id header.");
        }
        auto fp = crypto::Sha256::hash(std::format("inbox-create|{}|{}", subject, body));

        auto conn = runtime.pool.acquire();
        auto actor = runtime.require_reader(conn.get(), req);
        contracts::InboxDetailWireItem detail{};
        bool created_new = false;

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 2> cp = {pg::PgParam::uuid(actor.uuid), pg::PgParam::text(mut_id)};
            auto existing = db.query(
                "SELECT fingerprint, conversation_id FROM public.inbox_command "
                "WHERE account_id = $1 AND NOT is_service AND command_id = $2",
                cp);
            if (!existing.empty()) {
                if (!crypto::fixed_time_equals(existing[0][0].as_bytes(), fp)) {
                    throw BusinessError(Rejection::Conflict, "Idempotency key reused with different message.");
                }
                detail = load_inbox_detail(db, existing[0][1].as_i64(), false);
                detail.replayed = true;
                return;
            }

            if (req.header(wire::headers::PowProof).has_value()) {
                require_scoped_pow(runtime, db, req, std::format("inbox-create:{}", actor.uuid.to_string()));
            }

            std::array<pg::PgParam, 2> ip = {pg::PgParam::uuid(actor.uuid), pg::PgParam::text(subject)};
            auto cid_cell = db.scalar(
                "INSERT INTO public.inbox_conversation (account_id, subject, status, is_system, last_message_at) "
                "VALUES ($1, $2, 0, false, pg_catalog.clock_timestamp()) RETURNING id",
                ip);
            std::int64_t conv_id = cid_cell ? cid_cell->as_i64() : 1;

            std::array<pg::PgParam, 2> mp = {pg::PgParam::i64(conv_id), pg::PgParam::text(body)};
            auto mid_cell = db.scalar(
                "INSERT INTO public.inbox_message (conversation_id, sender, is_internal, body, sent_at) "
                "VALUES ($1, 0, false, $2, pg_catalog.clock_timestamp()) RETURNING id",
                mp);
            std::int64_t msg_id = mid_cell ? mid_cell->as_i64() : 1;

            std::array<pg::PgParam, 2> up = {pg::PgParam::i64(msg_id), pg::PgParam::i64(conv_id)};
            db.execute(
                "UPDATE public.inbox_conversation SET last_message_id = $1, read_through = $1, "
                "last_message_at = pg_catalog.clock_timestamp() WHERE id = $2",
                up);

            std::array<pg::PgParam, 5> cmd_p = {
                pg::PgParam::uuid(actor.uuid),
                pg::PgParam::text(mut_id),
                pg::PgParam::bytea(fp),
                pg::PgParam::i64(conv_id),
                pg::PgParam::i64(msg_id),
            };
            db.execute(
                "INSERT INTO public.inbox_command (account_id, is_service, command_id, fingerprint, conversation_id, message_id) "
                "VALUES ($1, false, $2, $3, $4, $5)",
                cmd_p);

            (void)append_inbox_event(db, actor.uuid, 12, conv_id, msg_id);
            db.execute("SELECT pg_catalog.pg_notify('fsus_inbox_wake', 'admins')");
            detail = load_inbox_detail(db, conv_id, false);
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
        auto conv_id = id_sv ? parse_i64_strict(*id_sv) : std::nullopt;
        if (!conv_id || *conv_id <= 0) throw BusinessError(Rejection::NotFound, "Conversation not found.");
        auto conn = runtime.pool.acquire();
        auto actor = runtime.require_reader(conn.get(), req);
        std::array<pg::PgParam, 2> p = {pg::PgParam::i64(*conv_id), pg::PgParam::uuid(actor.uuid)};
        auto own = conn.get().scalar("SELECT EXISTS (SELECT 1 FROM public.inbox_conversation WHERE id = $1 AND account_id = $2)", p);
        if (!own || !own->as_bool()) throw BusinessError(Rejection::NotFound, "Conversation not found.");

        auto detail = load_inbox_detail(conn.get(), *conv_id, false);
        auto resp = http::Response::aeds_owned(contracts::encode_inbox_detail_frame(detail, false));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Query});

    router.add(Method::Post, wire::routes::InboxReply, [&runtime](const http::Request& req) {
        auto id_sv = req.route_param("id");
        auto conv_id = id_sv ? parse_i64_strict(*id_sv) : std::nullopt;
        if (!conv_id || *conv_id <= 0) throw BusinessError(Rejection::NotFound, "Conversation not found.");
        auto [body_conv_id, body] = contracts::decode_inbox_reply_frame(req.require_aeds_body(32768));
        if (body_conv_id != 0 && body_conv_id != *conv_id) {
            throw BusinessError(Rejection::Invalid, "Conversation id mismatch.");
        }
        auto mut_id = req.header(wire::headers::ClientMutationId).value_or("");
        if (mut_id.empty() || mut_id.size() > 64) {
            throw BusinessError(Rejection::Invalid, "Missing X-Fsus-Client-Mutation-Id header.");
        }
        auto fp = crypto::Sha256::hash(std::format("inbox-reply|{}|{}", *conv_id, body));

        auto conn = runtime.pool.acquire();
        auto actor = runtime.require_reader(conn.get(), req);
        contracts::InboxMessageWireItem out_msg{};

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 2> cp = {pg::PgParam::uuid(actor.uuid), pg::PgParam::text(mut_id)};
            auto existing = db.query(
                "SELECT ic.fingerprint, m.id, m.body, m.sent_at FROM public.inbox_command ic "
                "JOIN public.inbox_message m ON m.conversation_id = ic.conversation_id AND m.id = ic.message_id "
                "WHERE ic.account_id = $1 AND NOT ic.is_service AND ic.command_id = $2",
                cp);
            if (!existing.empty()) {
                if (!crypto::fixed_time_equals(existing[0][0].as_bytes(), fp)) {
                    throw BusinessError(Rejection::Conflict, "Idempotency key reused with different reply.");
                }
                out_msg = contracts::InboxMessageWireItem{
                    existing[0][1].as_i64(), *conv_id, 0, existing[0][3].as_unix_ms(),
                    existing[0][2].as_str(), actor.handle_or_name, true
                };
                return;
            }

            std::array<pg::PgParam, 2> lp = {pg::PgParam::i64(*conv_id), pg::PgParam::uuid(actor.uuid)};
            auto crows = db.query(
                "SELECT status, is_system FROM public.inbox_conversation WHERE id = $1 AND account_id = $2 FOR UPDATE", lp);
            if (crows.empty()) throw BusinessError(Rejection::NotFound, "Conversation not found.");
            if (crows[0][1].as_bool() || crows[0][0].as_i32() == 2) {
                throw BusinessError(Rejection::Forbidden, "Conversation is closed for replies.");
            }

            if (req.header(wire::headers::PowProof).has_value()) {
                require_scoped_pow(runtime, db, req, std::format("inbox-reply:{}:{}", actor.uuid.to_string(), *conv_id));
            }

            std::array<pg::PgParam, 2> mp = {pg::PgParam::i64(*conv_id), pg::PgParam::text(body)};
            auto mrows = db.query(
                "INSERT INTO public.inbox_message (conversation_id, sender, is_internal, body, sent_at) "
                "VALUES ($1, 0, false, $2, pg_catalog.clock_timestamp()) RETURNING id, sent_at",
                mp);
            std::int64_t msg_id = mrows[0][0].as_i64();

            std::array<pg::PgParam, 2> up = {pg::PgParam::i64(msg_id), pg::PgParam::i64(*conv_id)};
            db.execute(
                "UPDATE public.inbox_conversation SET last_message_id = $1, read_through = $1, "
                "last_message_at = pg_catalog.clock_timestamp() WHERE id = $2",
                up);

            std::array<pg::PgParam, 5> cmd_p = {
                pg::PgParam::uuid(actor.uuid),
                pg::PgParam::text(mut_id),
                pg::PgParam::bytea(fp),
                pg::PgParam::i64(*conv_id),
                pg::PgParam::i64(msg_id),
            };
            db.execute(
                "INSERT INTO public.inbox_command (account_id, is_service, command_id, fingerprint, conversation_id, message_id) "
                "VALUES ($1, false, $2, $3, $4, $5)",
                cmd_p);

            (void)append_inbox_event(db, actor.uuid, 13, *conv_id, msg_id);
            db.execute("SELECT pg_catalog.pg_notify('fsus_inbox_wake', 'admins')");
            out_msg = contracts::InboxMessageWireItem{
                msg_id, *conv_id, 0, mrows[0][1].as_unix_ms(), body, actor.handle_or_name, false
            };
        });

        runtime.inbox_hub.notify_admins(wire::Aeds::empty_success_frame_view());
        auto resp = http::Response::aeds_owned(contracts::encode_inbox_message_frame(out_msg));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Command});

    router.add(Method::Post, wire::routes::InboxRead, [&runtime](const http::Request& req) {
        auto id_sv = req.route_param("id");
        auto conv_id = id_sv ? parse_i64_strict(*id_sv) : std::nullopt;
        if (!conv_id || *conv_id <= 0) throw BusinessError(Rejection::NotFound, "Conversation not found.");
        std::int64_t read_to = contracts::decode_inbox_read_frame(req.require_aeds_body(128));

        auto conn = runtime.pool.acquire();
        auto actor = runtime.require_reader(conn.get(), req);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 3> p = {
                pg::PgParam::i64(read_to),
                pg::PgParam::i64(*conv_id),
                pg::PgParam::uuid(actor.uuid),
            };
            auto upd = db.execute(
                "UPDATE public.inbox_conversation SET read_through = GREATEST(COALESCE(read_through, 0), $1) "
                "WHERE id = $2 AND account_id = $3",
                p);
            if (upd == 0) throw BusinessError(Rejection::NotFound, "Conversation not found.");
            (void)append_inbox_event(db, actor.uuid, 14, *conv_id, read_to);
        });
        return http::Response::aeds_empty_success();
    }, {RatePolicy::Command});

    router.add(Method::Get, wire::routes::InboxReplay, [&runtime, make_inbox_replay_cursor, parse_inbox_replay_cursor](const http::Request& req) {
        auto after_q = req.query_bounded("after", 64);

        auto conn = runtime.pool.acquire();
        auto actor = runtime.require_reader(conn.get(), req);
        std::int64_t after_seq = 0;
        if (after_q && !after_q->empty()) {
            auto parsed = parse_inbox_replay_cursor(actor.uuid, *after_q);
            if (!parsed) throw BusinessError(Rejection::Invalid, "Invalid inbox replay cursor.");
            after_seq = *parsed;
        }
        std::array<pg::PgParam, 2> p = {pg::PgParam::uuid(actor.uuid), pg::PgParam::i64(after_seq)};
        auto rows = conn.get().query(
            "SELECT sequence, kind, conversation_id, message_id, occurred_at "
            "FROM public.inbox_event WHERE account_id = $1 AND sequence > $2 "
            "ORDER BY sequence ASC LIMIT 513",
            p);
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
                auto conn = runtime.pool.acquire();
                (void)runtime.require_reader(conn.get(), req);
                return true;
            } catch (...) {
                reject_resp = http::Response::aeds_error(401, "Authentication required.", {}, req.trace_id);
                return false;
            }
        },
        .on_open = [&runtime](std::shared_ptr<http::WebSocketConnection> ws, const http::Request& req) {
            try {
                auto conn = runtime.pool.acquire();
                if (auto reader = runtime.optional_reader(conn.get(), req)) {
                    runtime.inbox_hub.register_reader_socket(reader->uuid, std::move(ws));
                }
            } catch (...) {
                ws->close(1011, "unavailable");
            }
        },
        .on_message = [](std::shared_ptr<http::WebSocketConnection>, std::span<const std::uint8_t>, bool) {},
        .on_close = [&runtime](std::shared_ptr<http::WebSocketConnection> ws) {
            runtime.inbox_hub.unregister_admin_socket(ws);
        }
    }, false);

    router.add_websocket(wire::routes::AdminInboxQueueWake, http::WebSocketHandler{
        .authorize = [&runtime](const http::Request& req, http::Response& reject_resp) {
            try {
                auto conn = runtime.pool.acquire();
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

    // =========================================================================
    // E. ADMIN COMMENT MODERATION & ADMIN INBOX
    // =========================================================================
    router.add(Method::Get, wire::routes::AdminCommentQueue, [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire();
        auto admin = runtime.require_admin(conn.get(), req, false);
        auto ac_q = req.query_bounded("afterComment", 19);
        auto aa_q = req.query_bounded("afterArticle", 12);
        std::optional<std::int64_t> after_comment;
        std::optional<std::int32_t> after_article;
        if (ac_q.has_value() || aa_q.has_value()) {
            if (!ac_q || !aa_q) throw BusinessError(Rejection::Invalid, "Incomplete moderation queue cursor.");
            after_comment = parse_i64_strict(*ac_q);
            auto aa_v = parse_i64_strict(*aa_q);
            if (!after_comment || *after_comment <= 0 || !aa_v || *aa_v <= 0 || *aa_v > 0x7fffffff) {
                throw BusinessError(Rejection::Invalid, "Invalid moderation queue cursor.");
            }
            after_article = static_cast<std::int32_t>(*aa_v);
        }
        pg::PgResult rows;
        if (after_comment && after_article) {
            std::array<pg::PgParam, 2> p = {pg::PgParam::i64(*after_comment), pg::PgParam::i32(*after_article)};
            rows = conn.get().query(
                "SELECT c.article_id, c.id, c.created_at, c.display_name, c.body "
                "FROM public.comment c "
                "WHERE c.moderation_status = 0 AND NOT c.deleted AND (c.id, c.article_id) > ($1, $2) "
                "ORDER BY c.id ASC, c.article_id ASC LIMIT 25", p);
        } else {
            rows = conn.get().query(
                "SELECT c.article_id, c.id, c.created_at, c.display_name, c.body "
                "FROM public.comment c "
                "WHERE c.moderation_status = 0 AND NOT c.deleted "
                "ORDER BY c.id ASC, c.article_id ASC LIMIT 25");
        }
        const bool has_more = rows.row_count() > 24;
        const std::size_t cnt = std::min<std::size_t>(24, rows.row_count());
        wire::Writer w;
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
        auto resp = http::Response::aeds_owned(wire::Aeds::encode(wire::FrameType::AdminCommentQueue, w.written()));
        resp.set_no_store();
        resp.set_header(wire::headers::AdminPermissionSession, admin.permission_session);
        if (runtime.capabilities.admin_comment_batch) {
            resp.set_header(wire::headers::AdminModerationBatchEnabled, "1");
        }
        return resp;
    }, {RatePolicy::Query, true});

    router.add(Method::Post, wire::routes::AdminModerationClaim, [&runtime](const http::Request& req) {
        auto creq = wire::Aeds::decode_record<wire::AdminModerationClaimRequest>(
            req.require_aeds_body(wire::limits::AdminModerationClaimRequestFrameBytes),
            wire::limits::AdminModerationClaimRequestFrameBytes);
        auto conn = runtime.pool.acquire();
        auto admin = runtime.require_admin(conn.get(), req, false);

        auto raw_tok = crypto::random_bytes(32);
        std::string claim_tok = base64url_encode(raw_tok);
        auto claim_dig = crypto::Sha256::hash(raw_tok);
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

            std::array<pg::PgParam, 8> ip = {
                pg::PgParam::i32(creq.article_id),
                pg::PgParam::i64(creq.comment_id),
                pg::PgParam::uuid(admin.uuid),
                pg::PgParam::bytea(admin.token_sha256),
                pg::PgParam::i64(admin.generation),
                pg::PgParam::bytea(claim_dig),
                pg::PgParam::i64(cver),
                pg::PgParam::timestamptz_ms(exp_ms),
            };
            auto vrows = db.query(
                "INSERT INTO public.admin_comment_claim "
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
                ip);

            claim = wire::AdminModerationClaim{
                creq.article_id, creq.comment_id, cver, claim_tok,
                vrows[0][0].as_i64(), vrows[0][1].as_i64(), exp_ms
            };
        });

        auto resp = http::Response::aeds_owned(wire::Aeds::encode_record(claim));
        resp.set_no_store();
        return resp;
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
        auto claim_dig = crypto::Sha256::hash(*raw_claim);
        wire::AdminModerationIntent intent{
            dec.article_id, dec.comment_id, dec.expected_status, dec.decision, dec.reason
        };
        auto stepup_fp = crypto::Sha256::hash(wire::Aeds::encode_record(intent));

        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, true);
        bool need_proof = false;

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            if (!runtime.consume_admin_step_up_proof(db, admin, AdminStepUpAction::ModerateComment,
                                                     req.header(wire::headers::MfaProof), stepup_fp)) {
                need_proof = true;
                return;
            }

            std::array<pg::PgParam, 3> cp = {
                pg::PgParam::i32(dec.article_id),
                pg::PgParam::i64(dec.comment_id),
                pg::PgParam::uuid(admin.uuid),
            };
            auto clrows = db.query(
                "SELECT claim_digest, claim_generation, claim_version, claimed_comment_version "
                "FROM public.admin_comment_claim "
                "WHERE article_id = $1 AND comment_id = $2 AND principal_id = $3 "
                "  AND expires_at > pg_catalog.clock_timestamp() FOR UPDATE",
                cp);
            if (clrows.empty() || !crypto::fixed_time_equals(clrows[0][0].as_bytes(), claim_dig) ||
                clrows[0][1].as_i64() != dec.claim_generation || clrows[0][2].as_i64() != dec.claim_version) {
                throw BusinessError(Rejection::Conflict, "Moderation claim expired or superseded.");
            }

            std::array<pg::PgParam, 4> up = {
                pg::PgParam::i16(static_cast<std::int16_t>(dec.decision)),
                pg::PgParam::i32(dec.article_id),
                pg::PgParam::i64(dec.comment_id),
                pg::PgParam::i64(dec.comment_version),
            };
            auto updated = db.execute(
                "UPDATE public.comment SET moderation_status = $1, moderation_version = moderation_version + 1 "
                "WHERE article_id = $2 AND id = $3 AND moderation_status = 0 AND moderation_version = $4",
                up);
            if (updated == 0) {
                throw BusinessError(Rejection::Conflict, "Comment moderation state changed concurrently.");
            }

            std::array<pg::PgParam, 6> mp = {
                pg::PgParam::i32(dec.article_id),
                pg::PgParam::i64(dec.comment_id),
                pg::PgParam::uuid(admin.uuid),
                pg::PgParam::i16(static_cast<std::int16_t>(dec.decision)),
                pg::PgParam::text(dec.reason),
                pg::PgParam::i64(dec.comment_version + 1),
            };
            db.execute(
                "INSERT INTO public.admin_comment_moderation "
                "(article_id, comment_id, principal_id, previous_status, next_status, reason, happened_at, comment_version) "
                "VALUES ($1, $2, $3, 0, $4, $5, pg_catalog.clock_timestamp(), $6)",
                mp);

            std::array<pg::PgParam, 2> dp = {pg::PgParam::i32(dec.article_id), pg::PgParam::i64(dec.comment_id)};
            db.execute("DELETE FROM public.admin_comment_claim WHERE article_id = $1 AND comment_id = $2", dp);

            if (dec.decision == 1) {
                deliver_approved_reply_notice(runtime, db, dec.article_id, dec.comment_id, dec.comment_version + 1);
            }
        });

        if (need_proof) {
            return http::Response::aeds_error(428, "MFA_PROOF_REQUIRED", {}, req.trace_id);
        }
        auto resp = http::Response::aeds_empty_success();
        resp.set_no_store();
        resp.set_header(wire::headers::AdminPermissionSession, admin.permission_session);
        return resp;
    }, {RatePolicy::Command, true});

    // Admin Inbox Reply & Status
    router.add(Method::Post, wire::routes::AdminInboxReply, [&runtime](const http::Request& req) {
        auto id_sv = req.route_param("id");
        auto conv_id = id_sv ? parse_i64_strict(*id_sv) : std::nullopt;
        if (!conv_id || *conv_id <= 0) throw BusinessError(Rejection::NotFound, "Conversation not found.");
        std::string body = contracts::decode_admin_inbox_reply_frame(req.require_aeds_body(32768));
        auto mut_id = req.header(wire::headers::ClientMutationId).value_or("admin-reply");
        auto fp = crypto::Sha256::hash(std::format("admin-reply|{}|{}", *conv_id, body));

        auto conn = runtime.pool.acquire();
        auto admin = runtime.require_admin(conn.get(), req, false);
        contracts::InboxMessageWireItem out_msg{};
        Uuid reader_uuid{};

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            if (req.header(wire::headers::PowProof).has_value()) {
                require_scoped_pow(runtime, db, req, std::format("admin-inbox-reply:{}:{}", admin.uuid.to_string(), *conv_id));
            }
            std::array<pg::PgParam, 1> lp = {pg::PgParam::i64(*conv_id)};
            auto crows = db.query("SELECT account_id FROM public.inbox_conversation WHERE id = $1 FOR UPDATE", lp);
            if (crows.empty()) throw BusinessError(Rejection::NotFound, "Conversation not found.");
            reader_uuid = crows[0][0].as_uuid();

            std::array<pg::PgParam, 2> mp = {pg::PgParam::i64(*conv_id), pg::PgParam::text(body)};
            auto mrows = db.query(
                "INSERT INTO public.inbox_message (conversation_id, sender, is_internal, body, sent_at) "
                "VALUES ($1, 1, false, $2, pg_catalog.clock_timestamp()) RETURNING id, sent_at",
                mp);
            std::int64_t msg_id = mrows[0][0].as_i64();

            std::array<pg::PgParam, 2> up = {pg::PgParam::i64(msg_id), pg::PgParam::i64(*conv_id)};
            db.execute(
                "UPDATE public.inbox_conversation SET last_message_id = $1, status = 1, "
                "last_message_at = pg_catalog.clock_timestamp() WHERE id = $2",
                up);

            std::array<pg::PgParam, 6> rp = {
                pg::PgParam::uuid(admin.uuid),
                pg::PgParam::text(mut_id),
                pg::PgParam::bytea(fp),
                pg::PgParam::bytea(admin.token_sha256),
                pg::PgParam::i64(*conv_id),
                pg::PgParam::i64(msg_id),
            };
            db.execute(
                "INSERT INTO public.inbox_admin_reply "
                "(principal_id, command_id, fingerprint, session_reference, conversation_id, message_id) "
                "VALUES ($1, $2, $3, $4, $5, $6) ON CONFLICT DO NOTHING",
                rp);

            (void)append_inbox_event(db, reader_uuid, 13, *conv_id, msg_id);
            {
                std::array<pg::PgParam, 1> np = {pg::PgParam::text(reader_uuid.to_string())};
                db.execute("SELECT pg_catalog.pg_notify('fsus_inbox_wake', $1)", np);
            }
            out_msg = contracts::InboxMessageWireItem{
                msg_id, *conv_id, 1, mrows[0][1].as_unix_ms(), body, "FsusBlog", false
            };
        });

        runtime.inbox_hub.notify_reader(reader_uuid, wire::Aeds::empty_success_frame_view());
        auto resp = http::Response::aeds_owned(contracts::encode_inbox_message_frame(out_msg));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Command, true});

    router.add(Method::Post, wire::routes::AdminInboxStatus, [&runtime](const http::Request& req) {
        auto id_sv = req.route_param("id");
        auto conv_id = id_sv ? parse_i64_strict(*id_sv) : std::nullopt;
        if (!conv_id || *conv_id <= 0) throw BusinessError(Rejection::NotFound, "Conversation not found.");
        auto [next_status, reason] = contracts::decode_admin_inbox_status_frame(req.require_aeds_body(4096));

        auto conn = runtime.pool.acquire();
        auto admin = runtime.require_admin(conn.get(), req, false);
        std::int32_t prev_status = 0;

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            if (req.header(wire::headers::PowProof).has_value()) {
                require_scoped_pow(runtime, db, req, std::format("admin-inbox-status:{}:{}", admin.uuid.to_string(), *conv_id));
            }
            std::array<pg::PgParam, 1> lp = {pg::PgParam::i64(*conv_id)};
            auto crows = db.query("SELECT status, xmin::text FROM public.inbox_conversation WHERE id = $1 FOR UPDATE", lp);
            if (crows.empty()) throw BusinessError(Rejection::NotFound, "Conversation not found.");
            if (auto exp_ver = req.header(wire::headers::AdminInboxVersion); exp_ver && !exp_ver->empty() && crows[0][1].as_str() != *exp_ver) {
                throw BusinessError(Rejection::Conflict, "Conversation state changed concurrently.");
            }
            prev_status = crows[0][0].as_i32();
            if (prev_status == next_status) return;

            std::array<pg::PgParam, 2> up = {
                pg::PgParam::i16(static_cast<std::int16_t>(next_status)), pg::PgParam::i64(*conv_id),
            };
            db.execute("UPDATE public.inbox_conversation SET status = $1 WHERE id = $2", up);

            std::array<pg::PgParam, 6> sp = {
                pg::PgParam::i64(*conv_id),
                pg::PgParam::uuid(admin.uuid),
                pg::PgParam::bytea(admin.token_sha256),
                pg::PgParam::i16(static_cast<std::int16_t>(prev_status)),
                pg::PgParam::i16(static_cast<std::int16_t>(next_status)),
                pg::PgParam::text(reason),
            };
            db.execute(
                "INSERT INTO public.inbox_admin_status "
                "(conversation_id, principal_id, session_reference, previous_status, current_status, reason, happened_at) "
                "VALUES ($1, $2, $3, $4, $5, $6, pg_catalog.clock_timestamp())",
                sp);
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

            // 1. Every 2s: Scheduled publishing & stale PoW cleanup
            try {
                bool published_any = false;
                {
                    auto conn = runtime.pool.acquire(pg::DbClass::Background);
                    runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
                        auto due_rows = db.query(
                            "SELECT s.article_id, s.revision, s.actor_id, s.command_id, a.publication_count "
                            "FROM public.article_schedule s "
                            "JOIN public.article a ON a.id = s.article_id "
                            "WHERE s.due_at <= pg_catalog.clock_timestamp() AND NOT a.deleted AND a.revision = s.revision "
                            "FOR UPDATE SKIP LOCKED LIMIT 5");
                        for (const auto& r : due_rows.rows) {
                            std::int32_t aid = r[0].as_i32();
                            std::int64_t rev = r[1].as_i64();
                            Uuid actor_id = r[2].as_uuid();
                            Uuid cmd_id = r[3].as_uuid();
                            std::int32_t next_pub_no = r[4].as_i32() + 1;

                            std::array<pg::PgParam, 1> dp = {pg::PgParam::i32(aid)};
                            auto prev_pub = db.scalar("SELECT publication_id FROM public.article_publication WHERE article_id = $1", dp);
                            const std::int64_t pub_ts_ms = unix_ms_now();

                            std::array<pg::PgParam, 3> up = {
                                pg::PgParam::i64(rev), pg::PgParam::i32(next_pub_no), pg::PgParam::i32(aid),
                            };
                            db.execute(
                                "UPDATE public.article SET published_revision = $1, publication_count = $2, "
                                "updated_at = pg_catalog.clock_timestamp() WHERE id = $3",
                                up);
                            std::array<pg::PgParam, 4> pp4 = {
                                pg::PgParam::i64(rev), pg::PgParam::i32(next_pub_no), pg::PgParam::i32(aid),
                                pg::PgParam::timestamptz_ms(pub_ts_ms),
                            };
                            auto pub_id_c = db.scalar(
                                "INSERT INTO public.article_publication (article_id, revision, publication_no, published_at) "
                                "VALUES ($3, $1, $2, $4) "
                                "ON CONFLICT (article_id) DO UPDATE SET "
                                "publication_id = nextval(pg_get_serial_sequence('public.article_publication', 'publication_id')), "
                                "revision = EXCLUDED.revision, publication_no = EXCLUDED.publication_no, "
                                "published_at = EXCLUDED.published_at RETURNING publication_id",
                                pp4);
                            std::int64_t pub_id = pub_id_c ? pub_id_c->as_i64() : 1;

                            auto ev_no = db.scalar("SELECT COALESCE(MAX(event_no), 0) + 1 FROM public.article_publication_history WHERE article_id = $1", dp)->as_i32(1);
                            std::string hist_kind = prev_pub ? "replace" : "publish";
                            std::array<pg::PgParam, 10> hp = {
                                pg::PgParam::i32(aid), pg::PgParam::i32(ev_no), pg::PgParam::i64(rev),
                                pg::PgParam::i32(next_pub_no), pg::PgParam::i64(pub_id),
                                prev_pub ? pg::PgParam::i64(prev_pub->as_i64()) : pg::PgParam::null(pg::oid::Int8),
                                pg::PgParam::text(hist_kind), pg::PgParam::timestamptz_ms(pub_ts_ms),
                                pg::PgParam::uuid(actor_id), pg::PgParam::uuid(cmd_id),
                            };
                            db.execute(
                                "INSERT INTO public.article_publication_history "
                                "(article_id, event_no, revision, publication_no, publication_id, supersedes_id, kind, reason, happened_at, actor_id, command_id) "
                                "VALUES ($1, $2, $3, $4, $5, $6, $7, 'scheduled-publish', $8, $9, $10) ON CONFLICT DO NOTHING",
                                hp);
                            if (runtime.capabilities.native_v2_signing_enabled) {
                                std::array<pg::PgParam, 2> def_rgt = {pg::PgParam::i32(aid), pg::PgParam::i64(rev)};
                                db.execute(
                                    "INSERT INTO public.article_revision_rights "
                                    "(article_id, revision, enabled, license_type, copyright_holder, copyright_year, rights_statement, "
                                    " attribution_template, copy_policy, max_excerpt_chars, allow_code_copy, show_public_badge, proof_binding_enabled) "
                                    "VALUES ($1, $2, true, 'AllRightsReserved', '', EXTRACT(YEAR FROM clock_timestamp())::int, '', '', 'excerpt', 300, true, true, true) "
                                    "ON CONFLICT (article_id, revision) DO NOTHING", def_rgt);
                            }
                            std::array<pg::PgParam, 3> rgt_p = {pg::PgParam::i32(aid), pg::PgParam::i64(pub_id), pg::PgParam::i64(rev)};
                            auto rgt_id_c = db.scalar(
                                "INSERT INTO public.article_publication_rights (article_id, publication_id, revision) "
                                "SELECT $1, $2, $3 FROM public.article_revision_rights WHERE article_id = $1 AND revision = $3 "
                                "ON CONFLICT DO NOTHING RETURNING id",
                                rgt_p);
                            std::int64_t rights_snapshot_id = rgt_id_c ? rgt_id_c->as_i64() : 0;
                            db.execute("INSERT INTO public.comment_public_write (article_id) VALUES ($1) ON CONFLICT DO NOTHING", dp);
                            materialize_publication_media(runtime, db, aid, pub_id, rev);
                            std::array<pg::PgParam, 2> obp = {pg::PgParam::i32(aid), pg::PgParam::i64(rev)};
                            auto ob_id_c = db.scalar("INSERT INTO public.blog_outbox (article_id, revision, kind, processed_at) VALUES ($1, $2, 'publish', pg_catalog.clock_timestamp()) RETURNING id", obp);
                            std::int64_t outbox_id = ob_id_c ? ob_id_c->as_i64() : 0;
                            record_publication_proof_v2(
                                runtime, db, aid, pub_id, rev, next_pub_no, pub_ts_ms,
                                hist_kind, rights_snapshot_id, outbox_id);
                            db.execute("DELETE FROM public.article_schedule WHERE article_id = $1", dp);
                            published_any = true;
                        }
                        db.execute("DELETE FROM public.scoped_pow_consumed WHERE expires_at < pg_catalog.clock_timestamp()");
                    });
                }
                if (published_any) runtime.publications.request_background_refresh();
            } catch (...) {}

            // 1b. Every 4s (2 ticks): AuthorTextRebuildWorker (dirty drafts + property text jobs)
            if ((tick % 2) == 0) {
                run_author_text_rebuild_tick(runtime);
            }

            // 2. Every 10s (5 ticks): Batch-flush SiteTrafficAggregator, Cluster Heartbeat/Fence/OTLP & Vault Sync
            if ((tick % 5) == 0) {
                if (runtime.traffic_agg && (runtime.capabilities.site_traffic_collect || runtime.capabilities.site_traffic)) {
                    try {
                        auto conn = runtime.pool.acquire(pg::DbClass::Background);
                        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
                            (void)runtime.traffic_agg->flush_to_db(db);
                        });
                    } catch (...) {}
                }
                run_v1_cluster_and_telemetry_tick(runtime);
                run_v1_vault_sync_tick(runtime);
            }

            // 3. Every 30s (15 ticks): Refresh HotArticlesProjection, Media Orphan GC & 29-day Traffic Prune
            if ((tick % 15) == 0) {
                if (runtime.capabilities.public_hot_articles) {
                    try {
                        auto conn = runtime.pool.acquire(pg::DbClass::Background);
                        runtime.publications.refresh_hot_articles_from_db(conn.get());
                    } catch (...) {}
                }
                run_media_orphan_gc_tick(runtime);
                if (runtime.capabilities.site_traffic_collect || runtime.capabilities.site_traffic) {
                    try {
                        auto conn = runtime.pool.acquire(pg::DbClass::Background);
                        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
                            db.execute("DELETE FROM public.site_traffic_daily WHERE day < (CURRENT_DATE - INTERVAL '29 days')");
                        });
                    } catch (...) {}
                }
            }
        }
    }

    void export_loop(std::stop_token stop) {
        sys::set_thread_worker_priority();
        std::condition_variable_any wake;
        std::mutex wait_mu;
        while (!stop.stop_requested()) {
            {
                std::unique_lock lk(wait_mu);
                wake.wait_for(lk, stop, std::chrono::seconds(2), [] { return false; });
            }
            if (!stop.stop_requested() && runtime.lease.is_current()) {
                run_document_export_worker_tick(runtime, stop);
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
        impl_->export_worker = std::jthread([this](std::stop_token stop) { impl_->export_loop(stop); });
    }

}

void BackgroundWorkers::stop() noexcept {
    if (!impl_) return;
    impl_->stop_flag.store(true, std::memory_order_release);
    impl_->export_worker.request_stop();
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
    if (impl_->snapshot_worker.joinable()) {
        impl_->snapshot_worker.join();
    }
}

} // namespace fsus::server
