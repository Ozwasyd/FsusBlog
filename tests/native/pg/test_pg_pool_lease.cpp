import std;
import fsus.types;
import fsus.sys;
import fsus.contracts;
import fsus.pg;
import fsus.http;
import fsus.server.context;
import fsus.test;
import fsus.test.http;
import fsus.test.pg;

using namespace fsus;
using fsus::test::require;

namespace {

void test_pg_pool_wait_worker_contention() {
    using namespace std::chrono_literals;
    using Class = pg::DbClass;
    const auto cfg = fsus::test::require_pg_config();

    for (const std::size_t workers : {2, 3}) {
        pg::PgPool pool(cfg, 1);
        pool.prewarm(1);
        std::optional<pg::PgPool::Lease> held(pool.acquire(Class::Background));
        http::Router router;
        std::promise<void> independent_started;
        auto independent = independent_started.get_future();
        std::binary_semaphore independent_seen(0);
        const http::RouteMetadata reactor_route{http::RatePolicy::None, false, false, true};
        auto query = [&](Class cls) {
            return [&, cls](const http::Request&) {
                auto conn = pool.acquire(cls);
                const auto one = conn->scalar("SELECT 1::int4");
                return http::Response::text("queried", one && one->as_i32() == 1 ? 200 : 500);
            };
        };
        router.add(http::Method::Get, "/read", query(Class::PublicRead));
        router.add(http::Method::Get, "/auth", query(Class::AuthSession));
        router.add(http::Method::Get, "/independent", [&](const http::Request& req) {
            if (req.on_reactor_thread) {
                independent_seen.release();
                return http::Response::defer_to_work_pool();
            }
            independent_started.set_value();
            return http::Response::text("worker", 200);
        }, reactor_route);
        router.add(http::Method::Get, "/inline", [](const http::Request&) {
            return http::Response::text("inline", 200);
        }, reactor_route);
        http::RequestPipelineConfig config;
        config.work_threads = workers;
        http::HttpServer srv(router, config);
        srv.bind_and_start("127.0.0.1", 0, 1);
        auto ok = [port = srv.bound_port()](std::string_view path) {
            auto client = sys::BlockingSocket::connect_tcp("127.0.0.1", port, 5000);
            const auto request = std::format("GET {} HTTP/1.1\r\nHost: localhost:{}\r\nConnection: close\r\n\r\n", path, port);
            client.write_all(as_bytes(request));
            std::array<std::uint8_t, 12> status{};
            client.read_exact(status);
            return std::string_view(reinterpret_cast<const char*>(status.data()), status.size()) == "HTTP/1.1 200";
        };
        auto read = std::async(std::launch::async, ok, "/read");
        auto auth = std::async(std::launch::async, ok, "/auth");
        const auto deadline = std::chrono::steady_clock::now() + 2s;
        while ((pool.waiting_for_slot(Class::PublicRead) != 1 || pool.waiting_for_slot(Class::AuthSession) != 1) &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(100us);
        }
        require(pool.waiting_for_slot(Class::PublicRead) == 1 && pool.waiting_for_slot(Class::AuthSession) == 1,
                "Two HTTP handlers are confirmed waiting in the one-slot PostgreSQL pool");
        require(pool.p99_lease_us(Class::PublicRead) == 0 && pool.p99_lease_us(Class::AuthSession) == 0,
                "Lease-hold samples cannot describe requests that have not acquired the connection");
        auto free_work = std::async(std::launch::async, ok, "/independent");
        require(independent_seen.try_acquire_for(2s) && ok("/inline"), "Reactor processes requests while PostgreSQL is pinned");
        const bool independent_before_release = independent.wait_for(workers == 2 ? 150ms : 2s) == std::future_status::ready;
        held.reset();
        require(read.get() && auth.get() && free_work.get(), "Both real DB queries and independent work return 200");
        const auto read_wait = pool.p99_slot_wait_us(Class::PublicRead);
        const auto auth_wait = pool.p99_slot_wait_us(Class::AuthSession);
        const auto read_lease = pool.p99_lease_us(Class::PublicRead);
        const auto auth_lease = pool.p99_lease_us(Class::AuthSession);
        require(read_wait > 0 && auth_wait > 0 && read_lease > 0 && auth_lease > 0 &&
                pool.p99_slot_wait_us(Class::Background) == 0 &&
                pool.waiting_for_slot(Class::PublicRead) == 0 && pool.waiting_for_slot(Class::AuthSession) == 0,
                "Wait and lease samples are independent and both waiter counts return to zero");
        require(independent_before_release == (workers == 3), "Independent worker route needs one unoccupied worker");
        srv.stop();
    }
}

void test_pg_pool_async_wait_and_cancel() {
    using namespace std::chrono_literals;
    using Pool = pg::PgPool;
    using Class = pg::DbClass;
    using Status = Pool::AsyncStatus;
    using Clock = std::chrono::steady_clock;

    const auto cfg = fsus::test::require_pg_config();
    Pool pool(cfg, 1);
    pool.prewarm(1);
    std::optional<Pool::Lease> held(pool.acquire(Class::Background));

    std::promise<Status> cancelled, expired;
    auto cancelled_future = cancelled.get_future();
    auto expired_future = expired.get_future();
    std::stop_source cancel_source;
    require(pool.acquire_idle_async(Class::AuthSession, Clock::now() + 2s, cancel_source.get_token(),
                [&](Status status, auto lease) {
                    require(!lease, "Cancelled async waiter has no lease");
                    cancelled.set_value(status);
                }) &&
            pool.acquire_idle_async(Class::PublicRead, Clock::now() + 30ms, {},
                [&](Status status, auto lease) {
                    require(!lease, "Expired async waiter has no lease");
                    expired.set_value(status);
                }), "Register cancellation and deadline probes");
    cancel_source.request_stop();
    require(cancelled_future.wait_for(1s) == std::future_status::ready &&
            cancelled_future.get() == Status::Cancelled &&
            expired_future.wait_for(1s) == std::future_status::ready &&
            expired_future.get() == Status::TimedOut &&
            pool.waiting_for_slot(Class::AuthSession) == 0 &&
            pool.waiting_for_slot(Class::PublicRead) == 0,
            "Cancellation and expiry complete while the database is still pinned");

    http::Router router;
    std::atomic<unsigned> sql_count{0};
    auto query = [&](Class cls) {
        return [&, cls](const http::Request&) {
            http::Response pending;
            pending.ensure_cold().deferred_work = std::make_shared<http::Response::DeferredWorkRegistration>(
                [&, cls](const http::Request&, std::stop_token stop, http::Response::DeferredResume resume, http::Response::DeferredPost) {
                    auto handler = [&, resume](Status status, std::optional<Pool::Lease> lease) {
                        if (status == Status::Cancelled) return;
                        if (!lease) { resume([] { return http::Response::text("No connection", 503); }); return; }
                        auto leased = std::make_shared<Pool::Lease>(std::move(*lease));
                        resume([&, leased] {
                            ++sql_count;
                            auto result = (*leased)->scalar("SELECT 1::int4");
                            return http::Response::text("queried", result && result->as_i32() == 1 ? 200 : 500);
                        });
                    };
                    if (!pool.acquire_idle_async(cls, Clock::now() + 3s, stop, std::move(handler))) {
                        resume([] { return http::Response::text("Admission queue full", 503); });
                    }
                });
            return pending;
        };
    };
    const http::RouteMetadata cancellable{http::RatePolicy::Command, false, false, false, true};
    router.add(http::Method::Get, "/async-read", query(Class::PublicRead), cancellable);
    router.add(http::Method::Get, "/async-auth", query(Class::AuthSession), cancellable);
    router.add(http::Method::Get, "/independent", [](const http::Request&) {
        return http::Response::text("worker", 200);
    });
    http::RequestPipelineConfig config;
    config.work_threads = 2;
    http::HttpServer srv(router, config);
    srv.bind_and_start("127.0.0.1", 0, 1);
    auto ok = [port = srv.bound_port()](std::string_view path) {
        auto client = sys::BlockingSocket::connect_tcp("127.0.0.1", port, 5000);
        const auto bytes = std::format("GET {} HTTP/1.1\r\nHost: localhost:{}\r\nConnection: close\r\n\r\n", path, port);
        client.write_all(as_bytes(bytes));
        std::array<std::uint8_t, 12> status{};
        client.read_exact(status);
        return std::string_view(reinterpret_cast<const char*>(status.data()), status.size()) == "HTTP/1.1 200";
    };
    auto read = std::async(std::launch::async, ok, "/async-read");
    auto auth = std::async(std::launch::async, ok, "/async-auth");
    const auto deadline = Clock::now() + 2s;
    while ((pool.waiting_for_slot(Class::PublicRead) != 1 || pool.waiting_for_slot(Class::AuthSession) != 1) &&
           Clock::now() < deadline) {
        std::this_thread::sleep_for(100us);
    }
    require(pool.waiting_for_slot(Class::PublicRead) == 1 && pool.waiting_for_slot(Class::AuthSession) == 1,
            "Both asynchronous HTTP queries park in the pool");
    auto independent = std::async(std::launch::async, ok, "/independent");
    require(independent.wait_for(1s) == std::future_status::ready && independent.get() &&
            read.wait_for(0ms) == std::future_status::timeout && auth.wait_for(0ms) == std::future_status::timeout,
            "Independent worker route completes before the held lease returns");
    held.reset();
    require(read.get() && auth.get(), "Both asynchronous routes subsequently execute real PostgreSQL queries");
    auto park = [&] {
        auto client = sys::BlockingSocket::connect_tcp("127.0.0.1", srv.bound_port(), 4000);
        client.write_all(as_bytes("GET /async-read HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"));
        const auto wait_until = Clock::now() + 1s;
        while (pool.waiting_for_slot(Class::PublicRead) != 1 && Clock::now() < wait_until) {
            std::this_thread::sleep_for(100us);
        }
        require(pool.waiting_for_slot(Class::PublicRead) == 1, "Read parked before cancellation");
        return client;
    };
    held.emplace(pool.acquire(Class::Background));
    auto disconnect = park();
    disconnect.close();
    const auto cancel_until = Clock::now() + 1s;
    while (pool.waiting_for_slot(Class::PublicRead) != 0 && Clock::now() < cancel_until) {
        std::this_thread::sleep_for(100us);
    }
    require(pool.waiting_for_slot(Class::PublicRead) == 0 && sql_count == 2,
            "Disconnect removes the waiter before SQL starts");
    auto shutdown = park();
    srv.stop();
    const auto shutdown_until = Clock::now() + 1s;
    while (pool.waiting_for_slot(Class::PublicRead) != 0 && Clock::now() < shutdown_until) {
        std::this_thread::sleep_for(100us);
    }
    require(pool.waiting_for_slot(Class::PublicRead) == 0 && sql_count == 2,
            "HTTP shutdown cancels pending admission without running SQL");
}

void test_pg_snapshot_lease_release() {
    const auto cfg = fsus::test::require_pg_config();
    pg::PgConnection db(cfg);
    fsus::test::SeedOptions opts{};
    opts.num_articles = 250;
    (void)fsus::test::seed_dataset(db, opts);

    pg::InstanceLease lease(cfg);
    require(lease.start().ok, "InstanceLease::start schema verification");
    auto caps = fsus::test::make_test_capabilities(fsus::test::pg_conn_string());

    pg::PgPool one_slot(cfg, 1);
    one_slot.prewarm(1);
    server::Publications concurrent_pubs(caps, lease);
    auto previous = std::make_shared<server::PublicSnapshot>();
    previous->generation = -1;
    concurrent_pubs.store_snapshot(previous);
    std::exception_ptr build_error;
    std::atomic<bool> finished{false};
    std::jthread builder([&] {
        try {
            (void)concurrent_pubs.refresh_coalesced(one_slot);
        } catch (...) {
            build_error = std::current_exception();
        }
        finished.store(true, std::memory_order_release);
    });

    while (!finished.load(std::memory_order_acquire) &&
           one_slot.p99_lease_us(pg::DbClass::PublicRead) == 0) {
        std::this_thread::sleep_for(std::chrono::microseconds(50));
    }
    {
        auto conn = one_slot.acquire(pg::DbClass::AuthSession);
        const auto one = conn->scalar("SELECT 1::int4");
        require(one && one->as_i32() == 1, "Independent query reuses the one-slot pool");
    }
    builder.join();
    if (build_error) std::rethrow_exception(build_error);
    const auto completed = concurrent_pubs.current();
    require(completed && completed.get() != previous.get() &&
            completed->articles.size() == static_cast<std::size_t>(opts.num_articles) &&
            completed->prewarmed_articles.size() == std::min<std::size_t>(opts.num_articles, server::PublicSnapshot::kArticlePrewarmLimit) &&
            completed->search_engine.build_stats().total_docs == static_cast<std::size_t>(opts.num_articles),
            "Publish one complete candidate while previous readers keep their snapshot");
    lease.stop();
}

void test_pg_background_refresh_coalesce() {
    const auto cfg = fsus::test::require_pg_config();
    pg::PgConnection db(cfg);
    fsus::test::SeedOptions opts{};
    opts.num_articles = 120;
    (void)fsus::test::seed_dataset(db, opts);

    pg::InstanceLease lease(cfg);
    require(lease.start().ok, "InstanceLease::start schema verification");
    auto caps = fsus::test::make_test_capabilities(fsus::test::pg_conn_string());

    pg::PgPool one_slot(cfg, 1);
    one_slot.prewarm(1);
    server::Publications queued(caps, lease);
    auto previous = std::make_shared<server::PublicSnapshot>();
    previous->generation = -1;
    queued.store_snapshot(previous);
    std::jthread worker([&](std::stop_token stop) { queued.run_background_refresh(one_slot, stop); });
    std::promise<void> submitted;
    auto submission = submitted.get_future();
    std::jthread requester;
    bool accepted_while_held = false;
    bool old_while_held = false;
    {
        auto held = one_slot.acquire(pg::DbClass::Mutation);
        requester = std::jthread([&] {
            try {
                for (int i = 0; i < 16; ++i) queued.request_background_refresh();
                submitted.set_value();
            } catch (...) {
                submitted.set_exception(std::current_exception());
            }
        });
        accepted_while_held = submission.wait_for(std::chrono::seconds(2)) == std::future_status::ready;
        old_while_held = queued.current().get() == previous.get();
    }
    requester.join();
    submission.get();
    require(accepted_while_held && old_while_held,
            "Background refresh requests return while sole connection is occupied");
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (queued.current().get() == previous.get() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    worker.request_stop();
    worker.join();
    const auto published = queued.current();
    require(published && published.get() != previous.get() &&
            published->articles.size() == static_cast<std::size_t>(opts.num_articles) &&
            published->search_engine.build_stats().total_docs == static_cast<std::size_t>(opts.num_articles),
            "Background worker alone must publish a complete snapshot");
    lease.stop();
}

void test_pg_phase13_lockfree_pool_l0_cache_and_pipeline_commit() {
    const auto cfg = fsus::test::require_pg_config();
    pg::PgPool pool(cfg, 8);
    pool.prewarm(4);

    // 1. Verify L0 direct-mapped prepared cache distinguishes distinct parameter OIDs on identical SQL
    {
        auto conn = pool.acquire(pg::DbClass::PublicRead);
        const std::uint64_t misses0 = conn->prepared_cache_misses();
        auto r_i32 = conn->scalar_args("SELECT $1::text", std::int32_t{42});
        auto r_i64 = conn->scalar_args("SELECT $1::text", std::int64_t{9'000'000'001LL});
        auto r_txt = conn->scalar_args("SELECT $1::text", std::string_view("phase13"));
        require(r_i32 && r_i32->as_str() == "42" &&
                r_i64 && r_i64->as_str() == "9000000001" &&
                r_txt && r_txt->as_str() == "phase13",
                "L0 prepared cache handles distinct param OIDs on identical SQL text");
        require(conn->prepared_cache_misses() == misses0 + 3, "Three distinct OID signatures miss once each");
        const std::uint64_t hits0 = conn->prepared_cache_hits();
        for (int i = 0; i < 16; ++i) {
            auto c1 = conn->scalar_args("SELECT $1::text", i);
            auto c2 = conn->scalar_args("SELECT $1::text", static_cast<std::int64_t>(i) + 100);
            require(c1 && c1->as_str() == std::to_string(i) &&
                    c2 && c2->as_str() == std::to_string(i + 100),
                    "Warm L0 prepared cache hits return exact values");
        }
        require(conn->prepared_cache_hits() == hits0 + 32, "Warm repeated calls register 100% prepared cache hits");

        // 2. Verify reusable execute_pipeline scratch + commit_with_pipeline (commit AND error rollback!)
        conn->execute_batch_sql("CREATE TEMP TABLE IF NOT EXISTS p13_pipe_t (id int PRIMARY KEY, v text)");
        conn->execute_batch_sql("TRUNCATE p13_pipe_t");
        {
            pg::PgTransaction tx(*conn);
            std::array<pg::PgParam, 2> p1 = {pg::PgParam::i32(1), pg::PgParam::text("a")};
            std::array<pg::PgParam, 2> p2 = {pg::PgParam::i32(2), pg::PgParam::text("b")};
            std::string readback;
            std::array<pg::PgPipelineItem, 3> items = {{
                {"INSERT INTO p13_pipe_t (id, v) VALUES ($1, $2)", p1, {}, true},
                {"INSERT INTO p13_pipe_t (id, v) VALUES ($1, $2)", p2, {}, true},
                {"SELECT count(*)::text FROM p13_pipe_t", {}, [&](const pg::PgRowView& rv) { readback = rv.as_str(0); }, false},
            }};
            auto aff = tx.commit_with_pipeline(items);
            require(aff.size() == 3 && aff[0] == 1 && aff[1] == 1 && readback == "2" && !conn->in_transaction(),
                    "PgTransaction::commit_with_pipeline commits after the row callback succeeds");
        }
        // Error inside commit_with_pipeline must leave connection healthy after RAII ROLLBACK
        bool caught_dup = false;
        try {
            pg::PgTransaction tx(*conn);
            std::array<pg::PgParam, 2> p3 = {pg::PgParam::i32(3), pg::PgParam::text("c")};
            std::array<pg::PgParam, 2> pdup = {pg::PgParam::i32(1), pg::PgParam::text("dup")};
            std::array<pg::PgPipelineItem, 2> items = {{
                {"INSERT INTO p13_pipe_t (id, v) VALUES ($1, $2)", p3, {}, true},
                {"INSERT INTO p13_pipe_t (id, v) VALUES ($1, $2)", pdup, {}, true},
            }};
            (void)tx.commit_with_pipeline(items);
        } catch (const pg::PgError& e) {
            caught_dup = e.is_unique_violation();
        }
        require(caught_dup && conn->is_healthy() && !conn->in_transaction(),
                "PgTransaction::commit_with_pipeline rolls back cleanly on duplicate-key error");
        struct RowRejected {};
        bool caught_rejection = false;
        try {
            pg::PgTransaction tx(*conn);
            const std::array items{pg::PgPipelineItem{
                "INSERT INTO p13_pipe_t (id, v) VALUES (3, 'rejected') RETURNING id", {},
                [](const pg::PgRowView&) { throw RowRejected{}; },
            }};
            (void)tx.commit_with_pipeline(items);
        } catch (const RowRejected&) {
            caught_rejection = true;
        }
        require(caught_rejection && conn->is_healthy() && !conn->in_transaction(),
                "A rejected row leaves a usable connection after rollback");
        auto cnt_after = conn->scalar("SELECT count(*)::int4 FROM p13_pipe_t");
        require(cnt_after && cnt_after->as_i32() == 2, "Neither failed pipeline insert persisted");

        pg::InstanceLease instance(cfg);
        require(instance.start().ok, "Acquire instance lease for scalar-returning pipeline");
        const auto inserted = instance.run_protected_returning_i64_on(*conn,
            "INSERT INTO p13_pipe_t (id, v) VALUES (4, 'accepted') RETURNING id::int8 + 9000000000", {});
        require(inserted == 9'000'000'004LL && !conn->in_transaction() &&
                    conn->scalar("SELECT id FROM p13_pipe_t WHERE id = 4").has_value(),
                "The protected scalar reader returns a 64-bit value and commits its write");
        const auto null_result = instance.run_protected_returning_i64_on(*conn, "SELECT NULL::int8", {});
        const auto no_result = instance.run_protected_returning_i64_on(*conn, "SELECT 0::int8 WHERE FALSE", {});
        require(null_result == 0 && no_result == 0, "Null and absent scalar rows keep the zero default");
        instance.stop();
    }

    // 3. 8-thread concurrent lock-free PgPool acquire/release + sampled LatencyRing stress
    std::atomic<int> err_count{0};
    {
        std::vector<std::jthread> threads;
        for (int t = 0; t < 8; ++t) {
            threads.emplace_back([&, t]() {
                const auto cls = (t % 2 == 0) ? pg::DbClass::PublicRead : pg::DbClass::AuthSession;
                for (int i = 0; i < 64; ++i) {
                    try {
                        auto lease = pool.acquire(cls);
                        auto val = lease->scalar_args("SELECT ($1::int4 + 7)", t * 100 + i);
                        if (!val || val->as_i32() != t * 100 + i + 7) {
                            err_count.fetch_add(1, std::memory_order_relaxed);
                        }
                    } catch (...) {
                        err_count.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            });
        }
    }
    require(err_count.load() == 0, "8-thread lock-free PgPool 512 queries zero errors");
    require(pool.p99_lease_us(pg::DbClass::PublicRead) > 0 &&
            pool.p99_lease_us(pg::DbClass::AuthSession) > 0,
            "Sampled LatencyRing populates p99_lease_us for active classes");
}

void test_pg_phase52_1rtt_protected_tx_and_hot_batch() {
    const auto cfg = fsus::test::require_pg_config();
    pg::PgPool pool(cfg, 4);
    pool.prewarm(2);

    // 1. Verify encode_article_hot_frames_range byte-for-byte parity vs standalone encoder across sizes 1..100
    {
        std::vector<contracts::PublishedArticleRecord> recs(100);
        std::vector<const contracts::PublishedArticleRecord*> ptrs(100);
        for (std::size_t i = 0; i < 100; ++i) {
            recs[i].id = static_cast<std::int32_t>(i + 1);
            recs[i].views = static_cast<std::int32_t>(1000 - i * 7);
            auto text = std::make_shared<contracts::PublishedRevisionText>();
            text->title = std::format("Hot Article #{} — Phase 52 前缀批量编码", i + 1);
            recs[i].revision_text = std::move(text);
            ptrs[i] = &recs[i];
        }
        std::vector<std::vector<std::uint8_t>> batch_frames(100);
        contracts::encode_article_hot_frames_range(42, ptrs, 1, 100, batch_frames);
        for (std::size_t sz = 1; sz <= 100; ++sz) {
            auto single = contracts::encode_article_hot_frame_ptrs(42, std::span(ptrs).first(sz));
            require(batch_frames[sz - 1] == single, "Hot prefix batch frame must match standalone encoder byte-for-byte");
        }
        // Duplicate ID must be rejected
        std::array<const contracts::PublishedArticleRecord*, 2> dup = {ptrs[0], ptrs[0]};
        bool rejected_dup = false;
        try { (void)contracts::encode_article_hot_frame_ptrs(42, dup); } catch (const ProtocolError&) { rejected_dup = true; }
        require(rejected_dup, "Hot encoder rejects duplicate article IDs via O(N) stack hash set");
    }

    // 2. Verify 1-RTT InstanceLease::run_protected_pipeline_on & run_protected_returning_i64_on
    //    (both normal commit AND fail-closed 22012 rollback when lease is stolen!)
    {
        auto conn = pool.acquire(pg::DbClass::Mutation);
        conn->execute_batch_sql("CREATE TEMP TABLE IF NOT EXISTS p52_1rtt_t (id int PRIMARY KEY, v text)");
        conn->execute_batch_sql("TRUNCATE p52_1rtt_t");

        pg::InstanceLease instance(cfg);
        require(instance.start().ok, "Acquire instance lease for Phase 52 1-RTT protected tx verification");

        // Normal 1-RTT multi-item protected pipeline with SBO row callback
        std::string observed_v;
        std::int64_t observed_cnt = 0;
        const std::array<pg::PgParam, 2> p1 = {pg::PgParam::i32(10), pg::PgParam::text("ok-10")};
        const std::array<pg::PgParam, 2> p2 = {pg::PgParam::i32(11), pg::PgParam::text("ok-11")};
        const std::array<pg::PgPipelineItem, 3> items = {{
            {"INSERT INTO p52_1rtt_t (id, v) VALUES ($1, $2)", p1, {}, true},
            {"INSERT INTO p52_1rtt_t (id, v) VALUES ($1, $2)", p2, {}, true},
            {"SELECT COUNT(*)::int8, MAX(v) FROM p52_1rtt_t", {},
             [&observed_cnt, &observed_v](const pg::PgRowView& rv) {
                 observed_cnt = rv.as_i64(0);
                 observed_v = rv.as_str(1);
             }, false},
        }};
        instance.run_protected_pipeline_on(*conn, items);
        require(observed_cnt == 2 && observed_v == "ok-11" && !conn->in_transaction() && conn->is_healthy(),
                "1-RTT run_protected_pipeline_on commits atomically and invokes SBO row callbacks");

        const auto ret_id = instance.run_protected_returning_i64_on(
            *conn, "INSERT INTO p52_1rtt_t (id, v) VALUES (12, 'ret-12') RETURNING id::int8", {});
        require(ret_id == 12 && !conn->in_transaction() && conn->is_healthy(),
                "1-RTT run_protected_returning_i64_on returns exact i64 and commits");

        // Steal the singleton lease row using a separate DB connection so this instance's epoch no longer owns it!
        {
            pg::PgConnection thief(cfg);
            thief.execute(
                "UPDATE public.instance_lease_state "
                "SET epoch = epoch + 1, owner_pid = pg_catalog.pg_backend_pid(), "
                "    updated_at = pg_catalog.clock_timestamp() "
                "WHERE singleton");
        }

        // 1-RTT run_protected_pipeline_on MUST abort on SQLSTATE 22012, roll back cleanly, persist 0 rows, and latch !is_current()!
        bool caught_pipe_unavail = false;
        try {
            const std::array<pg::PgParam, 2> p_bad = {pg::PgParam::i32(99), pg::PgParam::text("must-not-commit")};
            const std::array<pg::PgPipelineItem, 1> bad_pipe = {{
                {"INSERT INTO p52_1rtt_t (id, v) VALUES ($1, $2)", p_bad, {}, true},
            }};
            instance.run_protected_pipeline_on(*conn, bad_pipe);
        } catch (const PublicUnavailableError&) {
            caught_pipe_unavail = true;
        }
        require(caught_pipe_unavail && !instance.is_current() && !conn->in_transaction() && conn->is_healthy(),
                "1-RTT run_protected_pipeline_on fails closed on stolen lease with clean rollback");
        require(!conn->scalar("SELECT 1 FROM p52_1rtt_t WHERE id = 99").has_value(),
                "Stolen-lease 1-RTT pipeline must commit ZERO rows");
        instance.stop();

        // Verify a second stolen-lease instance fails closed on 1-RTT run_protected_returning_i64_on too!
        pg::InstanceLease instance2(cfg);
        require(instance2.start().ok, "Acquire second lease for returning_i64 revocation test");
        {
            pg::PgConnection thief2(cfg);
            thief2.execute(
                "UPDATE public.instance_lease_state "
                "SET epoch = epoch + 1, owner_pid = pg_catalog.pg_backend_pid(), "
                "    updated_at = pg_catalog.clock_timestamp() "
                "WHERE singleton");
        }
        bool caught_ret_unavail = false;
        try {
            (void)instance2.run_protected_returning_i64_on(
                *conn, "INSERT INTO p52_1rtt_t (id, v) VALUES (100, 'must-not-commit') RETURNING id::int8", {});
        } catch (const PublicUnavailableError&) {
            caught_ret_unavail = true;
        }
        require(caught_ret_unavail && !instance2.is_current() && !conn->in_transaction() && conn->is_healthy(),
                "1-RTT run_protected_returning_i64_on fails closed on stolen lease with clean rollback");
        require(!conn->scalar("SELECT 1 FROM p52_1rtt_t WHERE id = 100").has_value(),
                "Stolen-lease 1-RTT returning_i64 must commit ZERO rows");

        instance2.stop();
        {
            pg::PgConnection cleanup(cfg);
            cleanup.execute("DELETE FROM public.instance_lease_state");
        }
    }
}

void test_pg_commit_confirmation() {
    pg::PgConnection db{fsus::test::require_pg_config()};
    db.execute_batch_sql("CREATE TEMP TABLE commit_confirmation (value int CHECK (value > 0))");
    {
        pg::PgTransaction tx(db);
        db.execute("INSERT INTO commit_confirmation VALUES (1)");
        bool rejected = false;
        try {
            db.execute("INSERT INTO commit_confirmation VALUES (0)");
        } catch (const pg::PgError& error) {
            rejected = error.sqlstate == "23514";
        }
        require(rejected, "The test transaction reached the aborted state");
        bool rolled_back = false;
        try {
            tx.commit();
        } catch (const pg::PgCommitRolledBackError&) {
            rolled_back = true;
        }
        require(rolled_back && db.is_healthy() && !db.in_transaction(),
                "COMMIT reports the server's ROLLBACK tag and leaves an idle connection");
    }
    {
        pg::PgTransaction tx(db);
        db.execute("INSERT INTO commit_confirmation VALUES (2)");
        tx.commit();
    }
    const auto result = db.query("SELECT value FROM commit_confirmation ORDER BY value");
    require(result.rows.size() == 1 && result[0][0].as_i32() == 2, "Only the confirmed transaction persisted");
}

const fsus::test::Registrar reg_commit_confirmation{"pg", "commit_confirmation", fsus::test::Tier::Fast, test_pg_commit_confirmation};
const fsus::test::Registrar reg_pool_wait{"pg", "pool_wait_worker_contention", fsus::test::Tier::Full, test_pg_pool_wait_worker_contention};
const fsus::test::Registrar reg_pool_async{"pg", "pool_async_wait_and_cancel", fsus::test::Tier::Full, test_pg_pool_async_wait_and_cancel};
const fsus::test::Registrar reg_snap_lease{"pg", "snapshot_lease_release", fsus::test::Tier::Full, test_pg_snapshot_lease_release};
const fsus::test::Registrar reg_bg_refresh{"pg", "background_refresh_coalesce", fsus::test::Tier::Full, test_pg_background_refresh_coalesce};
const fsus::test::Registrar reg_p13_pool{"pg", "phase13_lockfree_pool_l0_cache_and_pipeline_commit", fsus::test::Tier::Full, test_pg_phase13_lockfree_pool_l0_cache_and_pipeline_commit};
const fsus::test::Registrar reg_p52_1rtt{"pg", "phase52_1rtt_protected_tx_and_hot_batch", fsus::test::Tier::Fast, test_pg_phase52_1rtt_protected_tx_and_hot_batch};

} // namespace
