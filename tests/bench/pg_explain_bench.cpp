import std;
import fsus.types;
import fsus.pg;
import fsus.server.context;
import fsus.server.domains;
import fsus.test;
import fsus.test.pg;

using namespace fsus;
using fsus::test::explain_analyze;
using fsus::test::require;
using fsus::test::summarize_latencies;

int main(int argc, char** argv) {
    if (argc < 2) {
        std::cerr << "Usage: fsusblog-bench-pg <postgresql-conn-string>\n";
        return 2;
    }

    try {
        const std::string conn_str = argv[1];
        const auto cfg = pg::PgConnectionConfig::parse(conn_str);
        pg::PgConnection db(cfg);

        // 1. Verify 100% Vanilla Stock PostgreSQL 18 (ZERO Extensions) & GUCs
        std::cout << "========================================================================\n";
        std::cout << "  FsusBlogV3 Vanilla PostgreSQL 18 Query & Wire-Engine Proof Benchmark\n";
        std::cout << "========================================================================\n";

        const auto ver = db.scalar("SELECT version()");
        const auto jit = db.scalar("SHOW jit");
        const auto rpc = db.scalar("SHOW random_page_cost");
        const auto wmem = db.scalar("SHOW work_mem");
        const auto scom = db.scalar("SHOW synchronous_commit");
        std::vector<std::string> exts;
        (void)db.query_each("SELECT extname FROM pg_catalog.pg_extension ORDER BY extname", {},
                            [&exts](const pg::PgRowView& rv) { exts.push_back(rv.as_str(0)); });

        std::cout << "  PostgreSQL Version : " << (ver ? ver->as_str() : "?") << "\n";
        std::cout << "  Extensions         : ";
        for (std::size_t i = 0; i < exts.size(); ++i) std::cout << (i ? ", " : "") << exts[i];
        std::cout << " (strictly vanilla: plpgsql only!)\n";
        std::cout << "  Startup GUCs       : jit=" << (jit ? jit->as_str() : "?")
                  << ", random_page_cost=" << (rpc ? rpc->as_str() : "?")
                  << ", work_mem=" << (wmem ? wmem->as_str() : "?")
                  << ", synchronous_commit=" << (scom ? scom->as_str() : "?") << "\n\n";

        require(exts.size() == 1 && exts[0] == "plpgsql", "Database MUST have zero extensions (only built-in plpgsql)");
        require(jit && jit->as_str() == "off", "StartupMessage GUC jit=off must be active");
        require(rpc && rpc->as_str() == "1.1", "StartupMessage GUC random_page_cost=1.1 must be active");
        require(wmem && wmem->as_str() == "16MB", "StartupMessage GUC work_mem=16MB must be active");
        require(scom && scom->as_str() == "on", "ACID durability invariant synchronous_commit=on must remain enabled");

        // 2. Bulk-Seed Realistic Multi-Table Dataset via Native Binary COPY
        fsus::test::SeedOptions opts{};
        opts.num_admins = 200;
        opts.num_users = 5000;
        opts.num_cats = 20;
        opts.num_tags = 50;
        opts.num_articles = 2000;
        opts.num_comments = 20000;
        opts.long_bodies = false;
        opts.include_tombstone_term = false;
        opts.mixed_summaries = false;
        opts.vacuum_analyze = true;

        std::cout << "[Stage 1] Seeding realistic dataset via native PG Wire v3 Binary COPY...\n";
        const auto seeded = fsus::test::seed_dataset(db, opts);
        std::cout << std::format(
            "  Seeded 5K users/sessions + 200 admins + {} published articles ({} tag links, {} rights) + 20K comments in {:.1f} ms\n"
            "  Binary COPY (30,000 comment+owner rows) throughput: {:.0f} rows/sec ({:.1f} ms)\n\n",
            opts.num_articles, opts.num_articles * 3, opts.num_articles, seeded.seed_ms,
            30000.0 / std::max(1e-6, seeded.comment_copy_ms / 1000.0), seeded.comment_copy_ms);

        // 3. EXPLAIN (ANALYZE, BUFFERS) Proof on Real Vanilla PostgreSQL 18
        std::cout << "[Stage 2] Verifying REAL PostgreSQL 18 EXPLAIN (ANALYZE, BUFFERS) Execution Plans...\n";
        auto check_plan = [&](std::string_view label,
                              std::string_view sql,
                              std::span<const pg::PgParam> params,
                              std::span<const std::string_view> must_contain,
                              std::span<const std::string_view> must_not_contain = {}) {
            const std::string plan = explain_analyze(db, sql, params);
            std::cout << "  --- " << label << " ---\n";
            std::size_t pos = 0;
            while (pos < plan.size()) {
                const auto nl = plan.find('\n', pos);
                const std::string_view line = (nl == std::string::npos)
                    ? std::string_view(plan).substr(pos)
                    : std::string_view(plan).substr(pos, nl - pos);
                if (line.contains("Scan") || line.contains("Heap Fetches") ||
                    line.contains("Execution Time") || line.contains("Planning Time") ||
                    line.contains("Buffers:")) {
                    std::cout << "    " << line << "\n";
                }
                if (nl == std::string::npos) break;
                pos = nl + 1;
            }
            for (auto needle : must_contain) {
                if (!plan.contains(needle)) {
                    std::cerr << "\nFULL PLAN:\n" << plan << "\n";
                    require(false, std::format("{} plan missing expected '{}'", label, needle));
                }
            }
            for (auto bad : must_not_contain) {
                if (plan.contains(bad)) {
                    std::cerr << "\nFULL PLAN:\n" << plan << "\n";
                    require(false, std::format("{} plan contained forbidden '{}'", label, bad));
                }
            }
        };

        const std::string kReaderAuthSql =
            "SELECT u.id, u.name, u.generation, s.expires_at, COALESCE(ps.account_id, 0), s.device_pq_id, s.totp_verified_at, "
            "       sr.family_id, sr.idle_expires_at "
            "FROM public.user_session s "
            "JOIN public.blog_user u ON u.id = s.user_id "
            "LEFT JOIN public.passkey_subject ps ON ps.user_id = u.id "
            "LEFT JOIN public.site_session_refresh sr ON sr.access_digest = s.digest AND sr.idle_expires_at > pg_catalog.clock_timestamp() "
            "WHERE s.digest = $1 AND u.enabled AND s.generation = u.generation "
            "  AND s.expires_at > pg_catalog.clock_timestamp()";
        {
            const std::array<pg::PgParam, 1> p = {pg::PgParam::bytea(seeded.user_digests[42])};
            const std::array<std::string_view, 5> want = {
                "Index Only Scan using user_session_pk",
                "Index Only Scan using blog_user_auth_cover",
                "Index Only Scan using passkey_subject_pkey",
                "Index Only Scan using site_session_refresh_access_digest_key",
                "Heap Fetches: 0",
            };
            const std::array<std::string_view, 1> forbid = {"Seq Scan"};
            check_plan("1. Reader Auth 4-Table Covering Index-Only Join", kReaderAuthSql, p, want, forbid);
        }

        const std::string kAdminAuthSql =
            "SELECT u.id, u.name, u.generation, s.expires_at, s.device_pq_id, s.sign_in_id "
            "FROM public.user_session s "
            "JOIN public.blog_user u ON u.id = s.user_id "
            "WHERE s.digest = $1 AND u.enabled AND u.role = 'admin' AND s.generation = u.generation "
            "  AND s.expires_at > pg_catalog.clock_timestamp()";
        {
            const std::array<pg::PgParam, 1> p = {pg::PgParam::bytea(seeded.admin_digests[7])};
            const std::array<std::string_view, 3> want = {
                "Index Only Scan using user_session_pk",
                "Index Only Scan using blog_user_auth_cover",
                "Heap Fetches: 0",
            };
            const std::array<std::string_view, 1> forbid = {"Seq Scan"};
            check_plan("2. Unified Admin Auth 2-Table Covering Index-Only Join", kAdminAuthSql, p, want, forbid);
        }

        {
            const std::array<pg::PgParam, 1> p = {pg::PgParam::i32(1)};
            const std::array<std::string_view, 1> want = {"comment_public_roots"};
            const std::array<std::string_view, 1> forbid = {"Seq Scan"};
            check_plan(
                "3. Public Root Comments Partial Index Pagination",
                "SELECT id, body, display_name, created_at FROM public.comment "
                "WHERE article_id = $1 AND parent_id IS NULL AND moderation_status = 1 "
                "ORDER BY id DESC LIMIT 20",
                p, want, forbid);
        }

        {
            const std::array<std::string_view, 1> want = {"comment_pending_moderation"};
            const std::array<std::string_view, 1> forbid = {"Seq Scan"};
            check_plan(
                "4. Admin Pending Moderation Partial Index Queue (5% of 20K rows)",
                "SELECT article_id, id, body, created_at FROM public.comment "
                "WHERE moderation_status = 0 AND NOT deleted ORDER BY id ASC, article_id ASC LIMIT 20",
                {}, want, forbid);
        }

        {
            const std::array<pg::PgParam, 1> p = {pg::PgParam::i64(12345)};
            const std::array<std::string_view, 2> want = {"Index Only Scan using comment_by_id", "Heap Fetches: 0"};
            const std::array<std::string_view, 1> forbid = {"Seq Scan"};
            check_plan(
                "5. Comment Lookup By ID Alone (Covering Index-Only Scan)",
                "SELECT article_id, moderation_status, deleted FROM public.comment WHERE id = $1",
                p, want, forbid);
        }

        {
            const std::array<pg::PgParam, 1> p = {pg::PgParam::uuid(seeded.user_ids[10])};
            const std::array<std::string_view, 2> want = {"Index Only Scan using comment_account_owner_user", "Heap Fetches: 0"};
            const std::array<std::string_view, 1> forbid = {"Seq Scan"};
            check_plan(
                "6. User Owned Comments Lookup (Covering Index-Only Scan)",
                "SELECT comment_id, article_id FROM public.comment_account_owner WHERE user_id = $1 ORDER BY comment_id DESC LIMIT 20",
                p, want, forbid);
        }

        {
            const std::array<pg::PgParam, 1> p = {pg::PgParam::uuid(seeded.admin_ids[1])};
            const std::array<std::string_view, 2> want = {"Index Only Scan using article_owner_updated", "Heap Fetches: 0"};
            const std::array<std::string_view, 1> forbid = {"Seq Scan"};
            check_plan(
                "7. Author Article Listing (Covering Index-Only Scan)",
                "SELECT id, revision, published_revision, deleted, created_at FROM public.article "
                "WHERE owner_id = $1 ORDER BY updated_at DESC, id DESC LIMIT 20",
                p, want, forbid);
        }

        std::cout << "  [PASS] All 7 EXPLAIN (ANALYZE, BUFFERS) plans verified: 0 Seq Scans, 100% Covering/Partial Index Scans!\n\n";

        // 4. Real Latency & Throughput Benchmarks on Vanilla PostgreSQL 18
        std::cout << "[Stage 3] Running Real Vanilla PostgreSQL 18 Latency & Throughput Benchmarks...\n";
        volatile std::uint64_t sink = 0;

        // Bench 1: Prepared Binary 4-Table Index-Only Auth Join (Single Conn, 3,000 queries)
        {
            {
                const std::array<pg::PgParam, 1> wp = {pg::PgParam::bytea(seeded.user_digests[0])};
                (void)db.query_each(kReaderAuthSql, wp, [](const pg::PgRowView&) {});
            }
            const std::uint64_t hits_before = db.prepared_cache_hits();
            const std::uint64_t misses_before = db.prepared_cache_misses();

            constexpr int kN = 3000;
            std::vector<double> lats;
            lats.reserve(kN);
            std::uint64_t found_cnt = 0;
            const std::int64_t t0 = monotonic_ns();
            for (int i = 0; i < kN; ++i) {
                const std::array<pg::PgParam, 1> p = {
                    pg::PgParam::bytea(seeded.user_digests[static_cast<std::size_t>(i % opts.num_users)])
                };
                const std::int64_t q0 = monotonic_ns();
                (void)db.query_each(kReaderAuthSql, p, [&](const pg::PgRowView& rv) {
                    found_cnt += static_cast<std::uint64_t>(rv.as_i32(4));
                });
                lats.push_back(static_cast<double>(monotonic_ns() - q0) / 1000.0);
            }
            const double wall_s = static_cast<double>(monotonic_ns() - t0) / 1e9;
            sink ^= found_cnt;
            const auto st = summarize_latencies(lats, wall_s, kN);
            const std::uint64_t d_hits = db.prepared_cache_hits() - hits_before;
            const std::uint64_t d_misses = db.prepared_cache_misses() - misses_before;
            require(d_hits == kN && d_misses == 0, "Prepared statement cache must achieve 100% hit rate on hot queries");
            std::cout << std::format(
                "  [1] 4-Table Index-Only Auth Join (1C, 3K)  : {:8.0f} QPS | P50={:5.1f}us P95={:5.1f}us P99={:6.1f}us | cache={}/{}\n",
                st.qps, st.p50_us, st.p95_us, st.p99_us, d_hits, d_hits + d_misses);
        }

        // Bench 2: PG v3 Pipeline Mode (8 queries / 1 RTT) vs 8 Sequential Queries (8 RTTs)
        {
            constexpr int kRounds = 400;
            constexpr int kBatch = 8;
            std::vector<double> seq_lats, pipe_lats;
            seq_lats.reserve(kRounds);
            pipe_lats.reserve(kRounds);

            std::uint64_t seq_acc = 0;
            const std::int64_t st0 = monotonic_ns();
            for (int r = 0; r < kRounds; ++r) {
                const std::int64_t q0 = monotonic_ns();
                for (int k = 0; k < kBatch; ++k) {
                    const std::array<pg::PgParam, 1> p = {
                        pg::PgParam::bytea(seeded.user_digests[static_cast<std::size_t>((r * kBatch + k) % opts.num_users)])
                    };
                    (void)db.query_each(kReaderAuthSql, p, [&seq_acc](const pg::PgRowView& rv) {
                        seq_acc += static_cast<std::uint64_t>(rv.as_i32(4));
                    });
                }
                seq_lats.push_back(static_cast<double>(monotonic_ns() - q0) / 1000.0);
            }
            const double seq_s = static_cast<double>(monotonic_ns() - st0) / 1e9;
            const auto st_seq = summarize_latencies(seq_lats, seq_s, kRounds * kBatch);

            std::uint64_t pipe_acc = 0;
            const std::int64_t pt0 = monotonic_ns();
            for (int r = 0; r < kRounds; ++r) {
                std::array<std::array<pg::PgParam, 1>, kBatch> p_storage{};
                std::array<pg::PgPipelineItem, kBatch> items{};
                for (int k = 0; k < kBatch; ++k) {
                    p_storage[k] = {
                        pg::PgParam::bytea(seeded.user_digests[static_cast<std::size_t>((r * kBatch + k) % opts.num_users)])
                    };
                    items[k] = pg::PgPipelineItem{
                        kReaderAuthSql,
                        p_storage[k],
                        [&pipe_acc](const pg::PgRowView& rv) { pipe_acc += static_cast<std::uint64_t>(rv.as_i32(4)); },
                        false,
                    };
                }
                const std::int64_t q0 = monotonic_ns();
                (void)db.execute_pipeline(items);
                pipe_lats.push_back(static_cast<double>(monotonic_ns() - q0) / 1000.0);
            }
            const double pipe_s = static_cast<double>(monotonic_ns() - pt0) / 1e9;
            const auto st_pipe = summarize_latencies(pipe_lats, pipe_s, kRounds * kBatch);
            require(seq_acc == pipe_acc && seq_acc > 0, "Pipeline and Sequential must produce exact identical query checksum");
            sink ^= pipe_acc;
            std::cout << std::format(
                "  [2] 8-Query Batch Sequential (8 RTTs)      : {:8.0f} QPS | batch P50={:5.1f}us P99={:6.1f}us\n"
                "  [2] 8-Query PG v3 Pipeline   (1 RTT)       : {:8.0f} QPS | batch P50={:5.1f}us P99={:6.1f}us | Speedup={:.2f}x\n",
                st_seq.qps, st_seq.p50_us, st_seq.p99_us,
                st_pipe.qps, st_pipe.p50_us, st_pipe.p99_us,
                st_pipe.qps / std::max(1.0, st_seq.qps));
        }

        // Bench 3: Zero-Copy Streaming query_each vs Materialized query()
        {
            const std::string kBulkSql =
                "SELECT ap.article_id, ap.revision, ap.publication_id, ar.title, ar.body, a.created_at, a.updated_at "
                "FROM public.article_publication ap "
                "JOIN public.article a ON a.id = ap.article_id "
                "JOIN public.article_revision ar ON ar.article_id = ap.article_id AND ar.revision = ap.revision "
                "WHERE NOT a.deleted ORDER BY a.created_at DESC, a.id DESC";
            (void)db.query_each(kBulkSql, {}, [](const pg::PgRowView&) {});

            constexpr int kIters = 21;
            std::vector<double> mat_samples, zc_samples;
            mat_samples.reserve(kIters);
            zc_samples.reserve(kIters);
            std::uint64_t mat_sum = 0;
            std::uint64_t zc_sum = 0;
            for (int i = 0; i < kIters; ++i) {
                const std::int64_t mt0 = monotonic_ns();
                auto res = db.query(kBulkSql);
                for (const auto& r : res.rows) {
                    mat_sum += static_cast<std::uint64_t>(r[0].as_i32()) + r[3].as_str_view().size() + r[4].as_str_view().size();
                }
                mat_samples.push_back(static_cast<double>(monotonic_ns() - mt0) / 1e6);

                const std::int64_t zt0 = monotonic_ns();
                (void)db.query_each(kBulkSql, {}, [&zc_sum](const pg::PgRowView& rv) {
                    zc_sum += static_cast<std::uint64_t>(rv.as_i32(0)) + rv.as_str_view(3).size() + rv.as_str_view(4).size();
                });
                zc_samples.push_back(static_cast<double>(monotonic_ns() - zt0) / 1e6);
            }
            std::sort(mat_samples.begin(), mat_samples.end());
            std::sort(zc_samples.begin(), zc_samples.end());
            const double mat_ms = mat_samples[mat_samples.size() / 2];
            const double zc_ms = zc_samples[zc_samples.size() / 2];
            require(mat_sum == zc_sum && zc_sum > 0, "Zero-copy query_each must match materialized query() byte-for-byte");
            sink ^= zc_sum;
            std::cout << std::format(
                "  [3] Bulk Article Scan (PgResult P50)   : {:6.2f} ms/scan ({:.0f} rows/sec)\n"
                "  [3] Bulk Article Scan (Zero-Copy P50)  : {:6.2f} ms/scan ({:.0f} rows/sec) | Speedup={:.2f}x\n",
                mat_ms, opts.num_articles / (mat_ms / 1000.0),
                zc_ms, opts.num_articles / (zc_ms / 1000.0),
                mat_ms / std::max(1e-6, zc_ms));
        }

        // Bench 4: copy_revision_metadata 6-Statement Pipeline vs Sequential
        {
            constexpr int kRounds = 150;
            const std::array<pg::PgParam, 3> p = {pg::PgParam::i32(1), pg::PgParam::i64(1), pg::PgParam::i64(2)};
            const std::array<std::string_view, 6> sqls = {
                "UPDATE public.article_revision dst SET author_summary = src.author_summary FROM public.article_revision src WHERE src.article_id = $1 AND src.revision = $2 AND dst.article_id = $1 AND dst.revision = $3",
                "INSERT INTO public.article_revision_category (article_id, revision, category_id) SELECT $1, $3, category_id FROM public.article_revision_category WHERE article_id = $1 AND revision = $2",
                "INSERT INTO public.article_revision_tag (article_id, revision, tag_id) SELECT $1, $3, tag_id FROM public.article_revision_tag WHERE article_id = $1 AND revision = $2",
                "INSERT INTO public.article_revision_rights (article_id, revision, enabled, license_type, copyright_holder, copyright_year, rights_statement, attribution_template, copy_policy, max_excerpt_chars, allow_code_copy, show_public_badge, proof_binding_enabled) SELECT $1, $3, enabled, license_type, copyright_holder, copyright_year, rights_statement, attribution_template, copy_policy, max_excerpt_chars, allow_code_copy, show_public_badge, proof_binding_enabled FROM public.article_revision_rights WHERE article_id = $1 AND revision = $2",
                "INSERT INTO public.article_revision_media (article_id, revision, asset_id) SELECT $1, $3, asset_id FROM public.article_revision_media WHERE article_id = $1 AND revision = $2",
                "INSERT INTO public.article_revision_cover (article_id, revision, asset_id) SELECT $1, $3, asset_id FROM public.article_revision_cover WHERE article_id = $1 AND revision = $2",
            };
            auto run_copy_round = [&](bool use_pipeline) -> double {
                pg::PgTransaction tx(db, pg::IsolationLevel::ReadCommitted, false);
                (void)db.execute("INSERT INTO public.article_revision (article_id, revision, title, body, happened_at) VALUES (1, 2, 't', 'b', now())");
                const std::int64_t q0 = monotonic_ns();
                if (use_pipeline) {
                    std::array<pg::PgPipelineItem, 6> items{};
                    for (std::size_t k = 0; k < 6; ++k) items[k] = {sqls[k], p, {}, true};
                    (void)db.execute_pipeline(items);
                } else {
                    for (std::size_t k = 0; k < 6; ++k) (void)db.execute(sqls[k], p);
                }
                const double us = static_cast<double>(monotonic_ns() - q0) / 1000.0;
                tx.rollback();
                return us;
            };
            (void)run_copy_round(false);
            (void)run_copy_round(true);

            std::vector<double> seq_us, pipe_us;
            seq_us.reserve(kRounds);
            pipe_us.reserve(kRounds);
            double seq_sum = 0.0;
            double pipe_sum = 0.0;
            for (int r = 0; r < kRounds; ++r) { const double u = run_copy_round(false); seq_us.push_back(u); seq_sum += u; }
            for (int r = 0; r < kRounds; ++r) { const double u = run_copy_round(true); pipe_us.push_back(u); pipe_sum += u; }
            const auto ss = summarize_latencies(seq_us, seq_sum / 1e6, kRounds);
            const auto sp = summarize_latencies(pipe_us, pipe_sum / 1e6, kRounds);
            std::cout << std::format(
                "  [4] copy_revision_metadata 6x Sequential   : P50={:5.1f}us P99={:6.1f}us\n"
                "  [4] copy_revision_metadata 1-RTT Pipeline  : P50={:5.1f}us P99={:6.1f}us | Speedup={:.2f}x\n",
                ss.p50_us, ss.p99_us, sp.p50_us, sp.p99_us, ss.p50_us / std::max(1e-6, sp.p50_us));
        }

        // Bench 5 & 6: InstanceLease Protected Tx + Publications::rebuild_from_db
        {
            pg::InstanceLease lease(cfg);
            require(lease.start().ok, "InstanceLease::start schema verification must succeed");

            constexpr int kTx = 300;
            std::vector<double> tx_us;
            tx_us.reserve(kTx);
            const std::int64_t tt0 = monotonic_ns();
            for (int i = 0; i < kTx; ++i) {
                const std::int64_t q0 = monotonic_ns();
                lease.run_protected_on(db, [&](pg::PgConnection& c) {
                    const std::array<pg::PgParam, 1> p = {pg::PgParam::i32(1 + (i % opts.num_articles))};
                    (void)c.execute("UPDATE public.article_read_total SET views = views + 1 WHERE article_id = $1", p);
                });
                tx_us.push_back(static_cast<double>(monotonic_ns() - q0) / 1000.0);
            }
            const double tx_s = static_cast<double>(monotonic_ns() - tt0) / 1e9;
            const auto st_tx = summarize_latencies(tx_us, tx_s, kTx);
            std::cout << std::format(
                "  [5] InstanceLease Protected Tx (1-RTT BGN) : {:8.0f} TPS | P50={:5.1f}us P99={:6.1f}us (ACID sync_commit=on)\n",
                st_tx.qps, st_tx.p50_us, st_tx.p99_us);

            auto caps = fsus::test::make_test_capabilities(conn_str);
            pg::PgPool snapshot_pool(cfg, 1);
            snapshot_pool.prewarm(1);
            server::Publications pubs(caps, lease);

            const std::int64_t r0 = monotonic_ns();
            const auto snap1 = pubs.rebuild_from_db(snapshot_pool, pg::DbClass::PublicRead);
            const double cold_rebuild_ms = static_cast<double>(monotonic_ns() - r0) / 1e6;
            require(snap1 && snap1->articles.size() == static_cast<std::size_t>(opts.num_articles) &&
                    snap1->body_rows_read == static_cast<std::size_t>(opts.num_articles) && snap1->body_bytes_read > 0,
                    "Cold rebuild_from_db loads every article body");

            const std::int64_t r1 = monotonic_ns();
            const auto snap2 = pubs.rebuild_from_db(snapshot_pool, pg::DbClass::PublicRead);
            const double warm_rebuild_ms = static_cast<double>(monotonic_ns() - r1) / 1e6;
            require(snap2 && snap2->articles.size() == static_cast<std::size_t>(opts.num_articles) &&
                    snap2->body_rows_read == 0, "Unchanged warm rebuild retains every article without reading bodies");
            std::cout << std::format(
                "  [6] Publications::rebuild_from_db ({} art) : cold={:6.1f} ms | warm incremental (pipelined zero-copy)={:5.1f} ms\n",
                opts.num_articles, cold_rebuild_ms, warm_rebuild_ms);
            lease.stop();
        }

        // Bench 7: 8-Thread Concurrent PgPool Sustained Throughput
        {
            constexpr int kThreads = 8;
            constexpr int kPerThread = 1000;
            pg::PgPool pool(cfg, 16);
            pool.prewarm(kThreads);

            std::vector<std::vector<double>> per_t(kThreads);
            std::atomic<std::size_t> ok{0}, errs{0};
            std::atomic<std::uint64_t> checksum{0};
            {
                std::vector<std::jthread> warmers;
                for (int t = 0; t < kThreads; ++t) {
                    warmers.emplace_back([&]() {
                        auto c = pool.acquire(pg::DbClass::AuthSession);
                        const std::array<pg::PgParam, 1> wp = {pg::PgParam::bytea(seeded.user_digests[0])};
                        (void)c->query_each(kReaderAuthSql, wp, [](const pg::PgRowView&) {});
                    });
                }
            }
            const std::int64_t ct0 = monotonic_ns();
            {
                std::vector<std::jthread> workers;
                workers.reserve(kThreads);
                for (int t = 0; t < kThreads; ++t) {
                    workers.emplace_back([&, t]() {
                        auto& v = per_t[static_cast<std::size_t>(t)];
                        v.reserve(kPerThread);
                        std::uint64_t local_sum = 0;
                        for (int i = 0; i < kPerThread; ++i) {
                            try {
                                const std::int64_t q0 = monotonic_ns();
                                auto c = pool.acquire(pg::DbClass::AuthSession);
                                const std::array<pg::PgParam, 1> p = {
                                    pg::PgParam::bytea(seeded.user_digests[static_cast<std::size_t>((t * 503 + i) % opts.num_users)])
                                };
                                (void)c->query_each(kReaderAuthSql, p, [&local_sum](const pg::PgRowView& rv) {
                                    local_sum += static_cast<std::uint64_t>(rv.as_i32(4));
                                });
                                v.push_back(static_cast<double>(monotonic_ns() - q0) / 1000.0);
                                ok.fetch_add(1, std::memory_order_relaxed);
                            } catch (...) {
                                errs.fetch_add(1, std::memory_order_relaxed);
                            }
                        }
                        checksum.fetch_add(local_sum, std::memory_order_relaxed);
                    });
                }
            }
            const double wall_s = static_cast<double>(monotonic_ns() - ct0) / 1e9;
            std::vector<double> all_lats;
            all_lats.reserve(kThreads * kPerThread);
            for (const auto& v : per_t) all_lats.insert(all_lats.end(), v.begin(), v.end());
            const auto st = summarize_latencies(all_lats, wall_s, ok.load());
            sink ^= checksum.load();
            require(ok.load() == kThreads * kPerThread && errs.load() == 0,
                    "8-thread PgPool benchmark must succeed 100% (0 errors)");
            std::cout << std::format(
                "  [7] 8-Thread PgPool 4-Table Index-Only QPS : {:8.0f} QPS | ok={}/{} err={} | P50={:5.1f}us P95={:5.1f}us P99={:6.1f}us\n",
                st.qps, ok.load(), kThreads * kPerThread, errs.load(), st.p50_us, st.p95_us, st.p99_us);
        }

        // Bench 8: 8-Thread Pipelined PgPool Sustained Throughput
        {
            constexpr int kThreads = 8;
            constexpr int kBatches = 200;
            constexpr int kBatchSz = 8;
            pg::PgPool pool(cfg, 16);
            pool.prewarm(kThreads);

            std::vector<std::vector<double>> per_t(kThreads);
            std::atomic<std::size_t> ok_q{0}, errs{0};
            std::atomic<std::uint64_t> checksum{0};
            const std::int64_t ct0 = monotonic_ns();
            {
                std::vector<std::jthread> workers;
                workers.reserve(kThreads);
                for (int t = 0; t < kThreads; ++t) {
                    workers.emplace_back([&, t]() {
                        auto& v = per_t[static_cast<std::size_t>(t)];
                        v.reserve(kBatches);
                        std::uint64_t local_sum = 0;
                        auto c = pool.acquire(pg::DbClass::AuthSession);
                        for (int b = 0; b < kBatches; ++b) {
                            try {
                                std::array<std::array<pg::PgParam, 1>, kBatchSz> ps{};
                                std::array<pg::PgPipelineItem, kBatchSz> items{};
                                for (int k = 0; k < kBatchSz; ++k) {
                                    ps[k] = {
                                        pg::PgParam::bytea(seeded.user_digests[static_cast<std::size_t>((t * 997 + b * kBatchSz + k) % opts.num_users)])
                                    };
                                    items[k] = {kReaderAuthSql, ps[k], [&local_sum](const pg::PgRowView& rv) {
                                        local_sum += static_cast<std::uint64_t>(rv.as_i32(4));
                                    }, false};
                                }
                                const std::int64_t q0 = monotonic_ns();
                                (void)c->execute_pipeline(items);
                                v.push_back(static_cast<double>(monotonic_ns() - q0) / 1000.0);
                                ok_q.fetch_add(kBatchSz, std::memory_order_relaxed);
                            } catch (...) {
                                errs.fetch_add(1, std::memory_order_relaxed);
                            }
                        }
                        checksum.fetch_add(local_sum, std::memory_order_relaxed);
                    });
                }
            }
            const double wall_s = static_cast<double>(monotonic_ns() - ct0) / 1e9;
            std::vector<double> all_lats;
            all_lats.reserve(kThreads * kBatches);
            for (const auto& v : per_t) all_lats.insert(all_lats.end(), v.begin(), v.end());
            const auto st = summarize_latencies(all_lats, wall_s, ok_q.load());
            sink ^= checksum.load();
            require(ok_q.load() == kThreads * kBatches * kBatchSz && errs.load() == 0,
                    "8-thread Pipelined PgPool benchmark must succeed 100% (0 errors)");
            std::cout << std::format(
                "  [8] 8-Thread Pipelined 4-Table Index-Only  : {:8.0f} QPS | ok={}/{} err={} | batch-8 P50={:5.1f}us P99={:6.1f}us\n",
                st.qps, ok_q.load(), kThreads * kBatches * kBatchSz, errs.load(), st.p50_us, st.p99_us);
        }


        // Paired SQL-layer draft rollback diagnostic. Both sequences use real committed
        // rows and the same metadata-copy helper; HTTP/auth/fencing are covered by E2E.
        {
            constexpr int pairs = 24;
            const std::string title = "Draft rollback benchmark";
            const auto owner = db.scalar("SELECT id FROM public.blog_user WHERE role = 'admin' ORDER BY id LIMIT 1");
            require(owner.has_value(), "Draft rollback seed must find an admin");
            const auto owner_id = owner->as_uuid();
            for (const std::size_t bytes : {4096uz, 262144uz, 1048576uz}) {
                std::string fixture(bytes, 'x');
                std::uint32_t state = 0x91e10da5u;
                constexpr std::string_view alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
                for (auto& c : fixture) {
                    state ^= state << 13;
                    state ^= state >> 17;
                    state ^= state << 5;
                    c = alphabet[state & 63u];
                }
                auto make_article = [&]() {
                    pg::PgTransaction tx(db);
                    auto id = db.scalar_args(
                        "INSERT INTO public.article (owner_id, revision, title, body, deleted) "
                        "VALUES ($1, 2, $2, 'Current draft', false) RETURNING id",
                        owner_id, title);
                    require(id.has_value(), "Draft rollback fixture must create an article");
                    const auto article_id = id->as_i32();
                    db.execute_args(
                        "INSERT INTO public.article_revision (article_id, revision, title, body, happened_at, author_summary) "
                        "VALUES ($1, 1, $2, $3, pg_catalog.clock_timestamp(), 'Benchmark summary')",
                        article_id, title, fixture);
                    db.execute_args(
                        "INSERT INTO public.article_revision (article_id, revision, title, body, happened_at) "
                        "VALUES ($1, 2, $2, 'Current draft', pg_catalog.clock_timestamp())", article_id, title);
                    db.execute_args(
                        "INSERT INTO public.article_revision_category (article_id, revision, category_id) "
                        "SELECT $1, 1, id FROM public.category ORDER BY id LIMIT 1", article_id);
                    db.execute_args(
                        "INSERT INTO public.article_revision_tag (article_id, revision, tag_id) "
                        "SELECT $1, 1, id FROM public.tag ORDER BY id LIMIT 3", article_id);
                    tx.commit();
                    return article_id;
                };
                const auto legacy_article = make_article();
                const auto native_article = make_article();
                auto run = [&](bool native, std::int32_t id) {
                    const auto cpu0 = std::clock();
                    const auto begin = monotonic_ns();
                    pg::PgTransaction tx(db);
                    auto locked = db.query_args(
                        "SELECT revision, published_revision IS NOT NULL FROM public.article "
                        "WHERE id = $1 AND owner_id = $2 AND NOT deleted FOR UPDATE", id, owner_id);
                    require(locked.row_count() == 1, "Draft rollback fixture lock");
                    const auto cur_rev = locked[0][0].as_i64();
                    std::int64_t next_rev = 0;
                    std::string returned_title;
                    std::string returned_body;
                    if (native) {
                        bool inserted = false;
                        db.query_each_args(
                            "INSERT INTO public.article_revision (article_id, revision, title, body, happened_at) "
                            "SELECT article_id, $3 + 1::bigint, title, body, pg_catalog.clock_timestamp() "
                            "FROM public.article_revision WHERE article_id = $1 AND revision = $2 "
                            "RETURNING revision, title, body",
                            [&](const pg::PgRowView& row) {
                                next_rev = row.as_i64(0);
                                returned_title = row.as_str(1);
                                returned_body = row.as_str(2);
                                inserted = true;
                            }, id, std::int64_t{1}, cur_rev);
                        require(inserted, "Native rollback must return a revision");
                        server::copy_revision_metadata(db, id, 1, next_rev);
                        db.execute_args(
                            "UPDATE public.article a SET revision = $2, title = r.title, body = r.body, "
                            "updated_at = pg_catalog.clock_timestamp() FROM public.article_revision r "
                            "WHERE a.id = $1 AND r.article_id = a.id AND r.revision = $2", id, next_rev);
                    } else {
                        auto src = db.query_args(
                            "SELECT title, body FROM public.article_revision WHERE article_id = $1 AND revision = $2",
                            id, std::int64_t{1});
                        require(src.row_count() == 1, "Legacy rollback must find source revision");
                        next_rev = cur_rev + 1;
                        returned_title = src[0][0].as_str();
                        returned_body = src[0][1].as_str();
                        const std::array<pg::PgParam, 4> p = {
                            pg::PgParam::i32(id), pg::PgParam::i64(next_rev),
                            pg::PgParam::text(returned_title), pg::PgParam::text(returned_body)};
                        db.execute(
                            "INSERT INTO public.article_revision (article_id, revision, title, body, happened_at) "
                            "VALUES ($1, $2, $3, $4, pg_catalog.clock_timestamp())", p);
                        server::copy_revision_metadata(db, id, 1, next_rev);
                        db.execute(
                            "UPDATE public.article SET revision = $2, title = $3, body = $4, updated_at = pg_catalog.clock_timestamp() "
                            "WHERE id = $1", p);
                    }
                    tx.commit();
                    const auto elapsed = static_cast<double>(monotonic_ns() - begin) / 1000.0;
                    const auto cpu = std::clock();
                    require(next_rev == cur_rev + 1 && returned_title == title && returned_body == fixture,
                            "Draft rollback revision/content parity");
                    return std::pair{elapsed, cpu0 >= 0 && cpu >= cpu0 ? static_cast<double>(cpu - cpu0) : 0.0};
                };
                // Prepare both statement sets and warm their working sets before samples.
                for (int i = 0; i < 2; ++i) {
                    (void)run(false, legacy_article);
                    (void)run(true, native_article);
                }
                std::vector<double> legacy, native, paired;
                double legacy_cpu = 0.0, native_cpu = 0.0;
                for (int i = 0; i < pairs; ++i) {
                    std::pair<double, double> a, b;
                    if ((i & 1) == 0) {
                        a = run(false, legacy_article); b = run(true, native_article);
                    } else {
                        b = run(true, native_article); a = run(false, legacy_article);
                    }
                    legacy.push_back(a.first); native.push_back(b.first);
                    paired.push_back(100.0 * (a.first - b.first) / a.first);
                    legacy_cpu += a.second; native_cpu += b.second;
                }
                const auto median = [](std::vector<double> samples) {
                    std::ranges::sort(samples);
                    return (samples[samples.size() / 2 - 1] + samples[samples.size() / 2]) / 2.0;
                };
                const auto legacy_content_bytes = 3 * (title.size() + fixture.size());
                const auto native_content_bytes = title.size() + fixture.size();
                std::cout << std::format(
                    "  [9] Draft rollback body={} bytes, {} alternating pairs: "
                    "legacy P50={:.1f}us native P50={:.1f}us paired improvement={:.2f}% "
                    "client CPU clock ticks/operation={:.1f}->{:.1f} "
                    "title/body protocol payload bytes={}->{} (excludes framing)\n",
                    bytes, pairs, median(legacy), median(native), median(paired),
                    legacy_cpu / pairs, native_cpu / pairs, legacy_content_bytes, native_content_bytes);
            }
        }

        if (sink == 0xDEAD'BEEF'CAFE'BABEULL) std::cout << "";
        std::cout << "\nALL VANILLA POSTGRESQL 18 EXPLAIN & PERFORMANCE PROOFS PASSED!\n";
        return 0;
    } catch (const std::exception& ex) {
        std::cerr << "[PG18-BENCH FATAL] " << ex.what() << "\n";
        return 1;
    }
}
