export module fsus.test.pg;

import std;
import fsus.types;
import fsus.crypto;
import fsus.pg;
import fsus.server.context;
import fsus.test;

export namespace fsus::test {

struct LatencyStats {
    double wall_ms = 0.0;
    double qps = 0.0;
    double p50_us = 0.0;
    double p95_us = 0.0;
    double p99_us = 0.0;
    double max_us = 0.0;
};

[[nodiscard]] inline LatencyStats summarize_latencies(
    std::vector<double>& samples_us,
    double wall_s,
    std::size_t ops) {
    std::sort(samples_us.begin(), samples_us.end());
    auto pct = [&](double p) -> double {
        if (samples_us.empty()) return 0.0;
        const std::size_t idx = std::min(
            samples_us.size() - 1,
            static_cast<std::size_t>(p * static_cast<double>(samples_us.size() - 1)));
        return samples_us[idx];
    };
    return LatencyStats{
        .wall_ms = wall_s * 1000.0,
        .qps = static_cast<double>(ops) / std::max(1e-9, wall_s),
        .p50_us = pct(0.50),
        .p95_us = pct(0.95),
        .p99_us = pct(0.99),
        .max_us = samples_us.empty() ? 0.0 : samples_us.back(),
    };
}

[[nodiscard]] inline std::string explain_analyze(
    pg::PgConnection& db,
    std::string_view sql,
    std::span<const pg::PgParam> params = {}) {
    std::string ex_sql = "EXPLAIN (ANALYZE, BUFFERS, FORMAT TEXT) ";
    ex_sql += sql;
    std::string out;
    (void)db.query_each(ex_sql, params, [&out](const pg::PgRowView& rv) {
        if (rv.size() > 0) {
            out += rv.as_str_view(0);
            out.push_back('\n');
        }
    });
    return out;
}

[[nodiscard]] inline Uuid make_deterministic_uuid(std::uint64_t hi, std::uint64_t lo) noexcept {
    Uuid u{};
    write_u64_be(u.bytes.data(), hi);
    write_u64_be(u.bytes.data() + 8, lo);
    u.bytes[6] = static_cast<std::uint8_t>((u.bytes[6] & 0x0Fu) | 0x40u);
    u.bytes[8] = static_cast<std::uint8_t>((u.bytes[8] & 0x3Fu) | 0x80u);
    return u;
}

[[nodiscard]] inline std::array<std::uint8_t, 48> make_digest(std::string_view tag, std::uint64_t idx) noexcept {
    const std::string s = std::format("{}:{}", tag, idx);
    return crypto::Sha384::hash(s);
}

[[nodiscard]] inline std::array<std::uint8_t, 32> make_user_handle_32(std::string_view tag, std::uint64_t idx) noexcept {
    const std::string s = std::format("{}:{}", tag, idx);
    return crypto::Sha256::hash(s);
}

inline void write_pg_timestamptz_field(pg::PgBinaryCopyWriter& w, std::int64_t unix_ms) {
    constexpr std::int64_t kPgEpochUnixMs = 946'684'800'000LL;
    w.field_i64((unix_ms - kPgEpochUnixMs) * 1000LL);
}

[[nodiscard]] inline pg::PgConnectionConfig require_pg_config() {
    const auto dsn = pg_conn_string();
    require(!dsn.empty(), "PG integration test requires --pg-conn <dsn>");
    return pg::PgConnectionConfig::parse(dsn);
}

[[nodiscard]] inline server::SiteCapabilities make_test_capabilities(std::string_view conn_str) {
    server::SiteCapabilities caps{};
    caps.db_connection_string = std::string(conn_str);
    caps.public_origin = "http://127.0.0.1:5080";
    caps.public_scheme = "http";
    caps.public_authority = "127.0.0.1:5080";
    caps.local_search_corpus = true;
    caps.wide_search_corpus = false;
    return caps;
}

struct SeedOptions {
    int num_admins = 10;
    int num_users = 50;
    int num_cats = 10;
    int num_tags = 20;
    int num_articles = 120;
    int num_comments = 0;
    bool long_bodies = false;
    bool include_tombstone_term = true;
    bool mixed_summaries = false;
    bool vacuum_analyze = false;
};

struct SeedResult {
    std::vector<Uuid> admin_ids;
    std::vector<std::array<std::uint8_t, 48>> admin_digests;
    std::vector<Uuid> user_ids;
    std::vector<std::array<std::uint8_t, 48>> user_digests;
    double seed_ms = 0.0;
    double comment_copy_ms = 0.0;
};

inline void reset_dataset_tables(pg::PgConnection& db) {
    db.execute_batch_sql(
        "TRUNCATE TABLE "
        "public.v1_audit_log, "
        "public.article_publication_media, "
        "public.article_revision_media, "
        "public.article_publication_history, "
        "public.private_media, "
        "public.comment_account_owner, "
        "public.comment, "
        "public.article_publication_rights, "
        "public.article_revision_rights, "
        "public.article_read_total, "
        "public.article_revision_tag, "
        "public.article_revision_category, "
        "public.article_publication, "
        "public.article_revision, "
        "public.article, "
        "public.tag, "
        "public.category, "
        "public.site_session_refresh, "
        "public.user_session, "
        "public.passkey_subject, "
        "public.blog_user "
        "RESTART IDENTITY CASCADE;"
        "UPDATE public.site_config_override SET revision=0, seo_json=NULL, compliance_json=NULL WHERE singleton;");
}

[[nodiscard]] inline SeedResult seed_dataset(pg::PgConnection& db, const SeedOptions& opts) {
    reset_dataset_tables(db);

    SeedResult res;
    res.admin_ids.resize(static_cast<std::size_t>(opts.num_admins));
    res.admin_digests.resize(static_cast<std::size_t>(opts.num_admins));
    res.user_ids.resize(static_cast<std::size_t>(opts.num_users));
    res.user_digests.resize(static_cast<std::size_t>(opts.num_users));

    const std::int64_t now_ms = unix_ms_now();
    const std::int64_t exp_ms = now_ms + 86'400'000LL;
    const std::int64_t seed_t0 = monotonic_ns();

    {
        pg::PgTransaction tx(db, pg::IsolationLevel::ReadCommitted, false);

        {
            pg::PgBinaryCopyWriter w;
            for (int i = 0; i < opts.num_admins; ++i) {
                res.admin_ids[static_cast<std::size_t>(i)] =
                    make_deterministic_uuid(0xAA01, static_cast<std::uint64_t>(i + 1));
                w.begin_row(5);
                w.field_uuid(res.admin_ids[static_cast<std::size_t>(i)]);
                w.field_text(std::format("admin_{:04d}", i));
                w.field_text("admin");
                w.field_bool(true);
                w.field_i64(1);
            }
            const auto n = db.copy_in_binary(
                "COPY public.blog_user (id, name, role, enabled, generation) FROM STDIN (FORMAT BINARY)",
                w.finish());
            require(n == static_cast<std::int64_t>(opts.num_admins), "admin blog_user Binary COPY row count");
        }
        {
            pg::PgBinaryCopyWriter w;
            for (int i = 0; i < opts.num_admins; ++i) {
                res.admin_digests[static_cast<std::size_t>(i)] =
                    make_digest("admin_sess", static_cast<std::uint64_t>(i + 1));
                w.begin_row(4);
                w.field_bytes(res.admin_digests[static_cast<std::size_t>(i)]);
                w.field_uuid(res.admin_ids[static_cast<std::size_t>(i)]);
                w.field_i64(1);
                write_pg_timestamptz_field(w, exp_ms);
            }
            const auto n = db.copy_in_binary(
                "COPY public.user_session (digest, user_id, generation, expires_at) FROM STDIN (FORMAT BINARY)",
                w.finish());
            require(n == static_cast<std::int64_t>(opts.num_admins), "admin user_session Binary COPY row count");
        }

        if (opts.num_users > 0) {
            {
                pg::PgBinaryCopyWriter w;
                for (int i = 0; i < opts.num_users; ++i) {
                    res.user_ids[static_cast<std::size_t>(i)] =
                        make_deterministic_uuid(0xBB01, static_cast<std::uint64_t>(i + 1));
                    w.begin_row(4);
                    w.field_uuid(res.user_ids[static_cast<std::size_t>(i)]);
                    w.field_text(std::format("reader_{:05d}", i));
                    w.field_bool(true);
                    w.field_i64(1);
                }
                const auto n = db.copy_in_binary(
                    "COPY public.blog_user (id, name, enabled, generation) FROM STDIN (FORMAT BINARY)",
                    w.finish());
                require(n == static_cast<std::int64_t>(opts.num_users), "blog_user Binary COPY row count");
            }
            {
                pg::PgBinaryCopyWriter w;
                for (int i = 0; i < opts.num_users; ++i) {
                    const auto uh = make_user_handle_32("user_uh", static_cast<std::uint64_t>(i + 1));
                    w.begin_row(3);
                    w.field_uuid(res.user_ids[static_cast<std::size_t>(i)]);
                    w.field_i32(i + 1);
                    w.field_bytes(uh);
                }
                const auto n = db.copy_in_binary(
                    "COPY public.passkey_subject (user_id, account_id, user_handle) FROM STDIN (FORMAT BINARY)",
                    w.finish());
                require(n == static_cast<std::int64_t>(opts.num_users), "passkey_subject Binary COPY row count");
            }
            {
                pg::PgBinaryCopyWriter w;
                for (int i = 0; i < opts.num_users; ++i) {
                    res.user_digests[static_cast<std::size_t>(i)] =
                        make_digest("user_sess", static_cast<std::uint64_t>(i + 1));
                    w.begin_row(4);
                    w.field_bytes(res.user_digests[static_cast<std::size_t>(i)]);
                    w.field_uuid(res.user_ids[static_cast<std::size_t>(i)]);
                    w.field_i64(1);
                    write_pg_timestamptz_field(w, exp_ms);
                }
                const auto n = db.copy_in_binary(
                    "COPY public.user_session (digest, user_id, generation, expires_at) FROM STDIN (FORMAT BINARY)",
                    w.finish());
                require(n == static_cast<std::int64_t>(opts.num_users), "user_session Binary COPY row count");
            }
            const int refresh_count = opts.num_users / 2;
            if (refresh_count > 0) {
                pg::PgBinaryCopyWriter w;
                for (int i = 0; i < refresh_count; ++i) {
                    const auto fam_id = make_deterministic_uuid(0xCC01, static_cast<std::uint64_t>(i + 1));
                    const auto rdig = make_digest("refresh_tok", static_cast<std::uint64_t>(i + 1));
                    w.begin_row(7);
                    w.field_uuid(fam_id);
                    w.field_bytes(res.user_digests[static_cast<std::size_t>(i)]);
                    w.field_bytes(rdig);
                    w.field_i64(1);
                    write_pg_timestamptz_field(w, exp_ms);
                    write_pg_timestamptz_field(w, exp_ms + 86'400'000LL);
                    write_pg_timestamptz_field(w, now_ms);
                }
                const auto n = db.copy_in_binary(
                    "COPY public.site_session_refresh "
                    "(family_id, access_digest, refresh_digest, generation, idle_expires_at, absolute_expires_at, rotated_at) "
                    "FROM STDIN (FORMAT BINARY)",
                    w.finish());
                require(n == static_cast<std::int64_t>(refresh_count), "site_session_refresh Binary COPY row count");
            }
        }

        {
            pg::PgBinaryCopyWriter w;
            for (int c = 1; c <= opts.num_cats; ++c) {
                w.begin_row(3);
                w.field_i32(c);
                w.field_text(std::format("Category {:02d}", c));
                w.field_text(std::format("Systems category #{}", c));
            }
            (void)db.copy_in_binary("COPY public.category (id, name, description) FROM STDIN (FORMAT BINARY)", w.finish());
        }
        {
            pg::PgBinaryCopyWriter w;
            for (int t = 1; t <= opts.num_tags; ++t) {
                w.begin_row(3);
                w.field_i32(t);
                w.field_text(std::format("tag-{:02d}", t));
                w.field_text(std::format("Topic tag #{}", t));
            }
            (void)db.copy_in_binary("COPY public.tag (id, name, description) FROM STDIN (FORMAT BINARY)", w.finish());
        }

        if (opts.num_articles > 0) {
            pg::PgBinaryCopyWriter wa, wr, wp, wc, wt, wv, wrr, wpr;
            for (int a = 1; a <= opts.num_articles; ++a) {
                const auto& owner = res.admin_ids[static_cast<std::size_t>(a % opts.num_admins)];
                const std::int64_t ts = now_ms - static_cast<std::int64_t>(opts.num_articles - a) * 60'000LL;
                const std::string title = std::format(
                    "PostgreSQL 18 Internals Deep Dive #{}{}",
                    a,
                    (opts.include_tombstone_term && a == 1) ? " tombstonefixtureterm" : "");
                std::string body = std::format(
                    "## Article #{}\n\nVanilla PostgreSQL 18 Index-Only Scans, Partial Indexes, HOT updates, and PG v3 Pipeline Mode.\n",
                    a);
                if (opts.long_bodies) {
                    for (int paragraph = 1; paragraph <= 20; ++paragraph) {
                        body += std::format(
                            "\nParagraph {} of article {}: indexing, snapshot isolation, and repeatable reads in PostgreSQL.\n",
                            paragraph, a);
                    }
                }
                if (opts.mixed_summaries && a == 2) {
                    body = "~~~\nOnly an unterminated fenced block.";
                }
                const std::string summary = std::format("Deep engineering benchmark article #{} covering vanilla PG18 performance.", a);

                wa.begin_row(9);
                wa.field_uuid(owner);
                wa.field_i64(1);
                wa.field_text(title);
                wa.field_text(body);
                wa.field_i64(1);
                wa.field_i32(1);
                wa.field_bool(false);
                write_pg_timestamptz_field(wa, ts);
                write_pg_timestamptz_field(wa, ts);

                wr.begin_row(6);
                wr.field_i32(a);
                wr.field_i64(1);
                wr.field_text(title);
                wr.field_text(body);
                write_pg_timestamptz_field(wr, ts);
                if (opts.mixed_summaries && a % 2 == 0) wr.field_null();
                else wr.field_text(summary);

                wp.begin_row(5);
                wp.field_i32(a);
                wp.field_i64(a);
                wp.field_i64(1);
                wp.field_i32(1);
                write_pg_timestamptz_field(wp, ts);

                wc.begin_row(3);
                wc.field_i32(a);
                wc.field_i64(1);
                wc.field_i32(1 + (a % opts.num_cats));

                for (int k = 0; k < 3; ++k) {
                    wt.begin_row(3);
                    wt.field_i32(a);
                    wt.field_i64(1);
                    wt.field_i32(1 + ((a + k * 7) % opts.num_tags));
                }

                wv.begin_row(2);
                wv.field_i32(a);
                wv.field_i32(100 + ((a * 37) % 5000));

                wrr.begin_row(13);
                wrr.field_i32(a);
                wrr.field_i64(1);
                wrr.field_bool(true);
                wrr.field_text("CC-BY-4.0");
                wrr.field_text("FsusBlog");
                wrr.field_i32(2026);
                wrr.field_text("All rights reserved under CC-BY-4.0.");
                wrr.field_text("By FsusBlog");
                wrr.field_text("allow");
                wrr.field_i32(500);
                wrr.field_bool(true);
                wrr.field_bool(true);
                wrr.field_bool(false);

                wpr.begin_row(3);
                wpr.field_i32(a);
                wpr.field_i64(a);
                wpr.field_i64(1);
            }
            (void)db.copy_in_binary(
                "COPY public.article (owner_id, revision, title, body, published_revision, publication_count, deleted, created_at, updated_at) "
                "FROM STDIN (FORMAT BINARY)", wa.finish());
            (void)db.copy_in_binary(
                "COPY public.article_revision (article_id, revision, title, body, happened_at, author_summary) "
                "FROM STDIN (FORMAT BINARY)", wr.finish());
            (void)db.copy_in_binary(
                "COPY public.article_publication (article_id, publication_id, revision, publication_no, published_at) "
                "FROM STDIN (FORMAT BINARY)", wp.finish());
            (void)db.copy_in_binary(
                "COPY public.article_revision_category (article_id, revision, category_id) FROM STDIN (FORMAT BINARY)", wc.finish());
            (void)db.copy_in_binary(
                "COPY public.article_revision_tag (article_id, revision, tag_id) FROM STDIN (FORMAT BINARY)", wt.finish());
            (void)db.copy_in_binary(
                "COPY public.article_read_total (article_id, views) FROM STDIN (FORMAT BINARY)", wv.finish());
            (void)db.copy_in_binary(
                "COPY public.article_revision_rights "
                "(article_id, revision, enabled, license_type, copyright_holder, copyright_year, rights_statement, "
                " attribution_template, copy_policy, max_excerpt_chars, allow_code_copy, show_public_badge, proof_binding_enabled) "
                "FROM STDIN (FORMAT BINARY)", wrr.finish());
            (void)db.copy_in_binary(
                "COPY public.article_publication_rights (article_id, publication_id, revision) FROM STDIN (FORMAT BINARY)", wpr.finish());
        }

        if (opts.num_comments > 0) {
            const std::int64_t c_t0 = monotonic_ns();
            const int art_span = std::min(200, std::max(1, opts.num_articles));
            const int owner_limit = opts.num_comments / 2;
            pg::PgBinaryCopyWriter wcom, wown;
            for (int i = 1; i <= opts.num_comments; ++i) {
                const int art_id = 1 + ((i - 1) % art_span);
                const int slot_in_art = (i - 1) / art_span;
                const bool is_root = (slot_in_art < 60);
                const std::int64_t cid = static_cast<std::int64_t>(i);
                const std::int64_t parent_id = is_root ? 0 : static_cast<std::int64_t>((slot_in_art % 50) * art_span + art_id);
                const std::int64_t root_id = is_root ? cid : parent_id;
                const std::int16_t mod_status = (i % 20 == 0) ? 0 : 1;
                const std::int64_t ts = now_ms - static_cast<std::int64_t>(opts.num_comments - i) * 1000LL;

                wcom.begin_row(14);
                wcom.field_i32(art_id);
                wcom.field_i64(cid);
                if (is_root) wcom.field_null(); else wcom.field_i64(parent_id);
                wcom.field_i64(root_id);
                if (is_root) wcom.field_null(); else wcom.field_i32(0);
                if (is_root) wcom.field_null(); else wcom.field_i64(parent_id);
                wcom.field_i32(is_root ? 0 : 1);
                std::uint8_t s2[2];
                write_i16_be(s2, mod_status);
                wcom.field_bytes(s2);
                wcom.field_bool(false);
                wcom.field_text(std::format("Benchmark comment #{} on article {}", i, art_id));
                write_i16_be(s2, 1);
                wcom.field_bytes(s2);
                wcom.field_text(std::format("reader_{:05d}", i % opts.num_users));
                wcom.field_text("zh-CN");
                write_pg_timestamptz_field(wcom, ts);

                if (i <= owner_limit) {
                    wown.begin_row(3);
                    wown.field_i32(art_id);
                    wown.field_i64(cid);
                    wown.field_uuid(res.user_ids[static_cast<std::size_t>(i % opts.num_users)]);
                }
            }
            const auto nc = db.copy_in_binary(
                "COPY public.comment (article_id, id, parent_id, root_id, parent_depth, reply_to_id, depth, "
                "moderation_status, deleted, body, author_mode, display_name, display_language, created_at) "
                "FROM STDIN (FORMAT BINARY)", wcom.finish());
            require(nc == static_cast<std::int64_t>(opts.num_comments), "comment Binary COPY row count");
            if (owner_limit > 0) {
                const auto no = db.copy_in_binary(
                    "COPY public.comment_account_owner (article_id, comment_id, user_id) FROM STDIN (FORMAT BINARY)",
                    wown.finish());
                require(no == static_cast<std::int64_t>(owner_limit), "comment_account_owner Binary COPY row count");
            }
            res.comment_copy_ms = static_cast<double>(monotonic_ns() - c_t0) / 1e6;
        }

        tx.commit();
    }

    res.seed_ms = static_cast<double>(monotonic_ns() - seed_t0) / 1e6;
    if (opts.vacuum_analyze) {
        db.execute_batch_sql("VACUUM ANALYZE");
    }
    return res;
}

inline void seed_public_media_projection(pg::PgConnection& db) {
    (void)db.execute(
        "INSERT INTO public.article_publication_history "
        "(article_id, event_no, revision, publication_no, publication_id, kind, reason, happened_at) "
        "SELECT article_id, 1, revision, publication_no, publication_id, 'publish', 'local projection fixture', published_at "
        "FROM public.article_publication WHERE article_id=1 ON CONFLICT DO NOTHING");
    for (int ordinal : {2, 1}) {
        const auto asset = make_deterministic_uuid(0xFA11, static_cast<std::uint64_t>(ordinal));
        const auto digest = make_digest("projection", static_cast<std::uint64_t>(ordinal));
        const std::array p{pg::PgParam::uuid(asset), pg::PgParam::bytea(digest), pg::PgParam::i32(ordinal)};
        (void)db.execute(
            "INSERT INTO public.private_media "
            "(id, owner_id, command_id, request_hash, content_hash, name, format, length, width, height, phase) "
            "SELECT $1, owner_id, $1, $2, $2, 'fixture', 1, $3 + 16, $3 + 32, $3 + 64, 1 FROM public.article WHERE id=1", p);
        (void)db.execute(
            "INSERT INTO public.article_revision_media (article_id,revision,asset_id) "
            "SELECT article_id, revision, $1 FROM public.article_publication WHERE article_id=1",
            std::span(p).first(1));
        (void)db.execute(
            "INSERT INTO public.article_publication_media "
            "(article_id,publication_id,revision,ordinal,asset_id,content_hash,format,length,width,height) "
            "SELECT ap.article_id,ap.publication_id,ap.revision,$3,m.id,m.content_hash,m.format,m.length,m.width,m.height "
            "FROM public.article_publication ap JOIN public.private_media m ON m.id=$1 "
            "WHERE ap.article_id=1 AND m.content_hash=$2", p);
    }
}

} // namespace fsus::test
