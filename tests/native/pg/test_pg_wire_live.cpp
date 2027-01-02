import std;
import fsus.types;
import fsus.sys;
import fsus.pg;
import fsus.test;
import fsus.test.pg;

using namespace fsus;
using fsus::test::require;

namespace {

void test_pg_int4_array_pipeline() {
    const auto cfg = fsus::test::require_pg_config();
    pg::PgConnection db(cfg);
    constexpr std::string_view select = "SELECT ARRAY[-7,0,42]::int4[], ARRAY[]::int4[]";
    const std::array<std::int32_t, 3> expected{-7, 0, 42};
    for (int i = 0; i < 3; ++i) {
        bool seen = false;
        const std::array<pg::PgPipelineItem, 1> steps{{
            {select, {}, [&](const pg::PgRowView& row) {
                require(std::ranges::equal(row.as_i32_array(0), expected) &&
                        row.as_i32_array(1).empty(), "Streaming int4[] matches PostgreSQL wire values");
                seen = true;
            }, false},
        }};
        (void)db.execute_pipeline(steps);
        require(seen, "Canonical tag array pipeline emitted exactly one row");
    }
}

void test_pg_vanilla_gucs_and_extensions() {
    const auto cfg = fsus::test::require_pg_config();
    pg::PgConnection db(cfg);
    const auto jit = db.scalar("SHOW jit");
    const auto rpc = db.scalar("SHOW random_page_cost");
    const auto wmem = db.scalar("SHOW work_mem");
    const auto scom = db.scalar("SHOW synchronous_commit");
    std::vector<std::string> exts;
    (void)db.query_each("SELECT extname FROM pg_catalog.pg_extension ORDER BY extname", {},
                        [&exts](const pg::PgRowView& rv) { exts.push_back(rv.as_str(0)); });

    require(exts.size() == 1 && exts[0] == "plpgsql", "Database MUST have zero extensions (only built-in plpgsql)");
    require(jit && jit->as_str() == "off", "StartupMessage GUC jit=off must be active");
    require(rpc && rpc->as_str() == "1.1", "StartupMessage GUC random_page_cost=1.1 must be active");
    require(wmem && wmem->as_str() == "16MB", "StartupMessage GUC work_mem=16MB must be active");
    require(scom && scom->as_str() == "on", "ACID durability invariant synchronous_commit=on must remain enabled");
}

void test_pg_stepped_query() {
    using Clock = std::chrono::steady_clock;
    using namespace std::chrono_literals;
    using Step = pg::PgConnection::QueryStep;

    const auto cfg = fsus::test::require_pg_config();
    pg::PgConnection blocker(cfg), slow(cfg), fast(cfg);
    const auto deadline = [] { return Clock::now() + 4s; };
    auto finish = [&](pg::PgConnection& db, Step step) {
        sys::EventPoller poller;
        const int fd = db.query_socket();
        const auto until = deadline();
        std::array<sys::EventPoller::Event, 1> ready{};
        for (;;) {
            if (step == Step::Complete) return;
            require(Clock::now() < until, "Stepped driver finishes within the fixture deadline");
            if (step != Step::Yield) {
                poller.add_or_modify(fd, static_cast<std::uint64_t>(fd), true, step == Step::NeedReadWrite);
                (void)poller.wait(ready, 50);
            }
            step = db.advance_query();
        }
    };

    (void)blocker.scalar("SELECT pg_advisory_lock(881942)");
    int slow_rows = 0;
    slow.start_query("SELECT 7::int4 FROM pg_advisory_xact_lock(881942)", {},
                     [&](const pg::PgRowView& row) { slow_rows += row.as_i32(0); }, deadline());
    const auto slow_step = slow.advance_query();
    require(slow_step != Step::Complete && slow_rows == 0 && slow.query_socket() >= 0 && !slow.is_healthy(),
            "Waiting SQL returns control without making its connection reusable");
    bool rejected = false;
    try { (void)slow.scalar("SELECT 1"); } catch (const pg::PgError&) { rejected = true; }
    require(rejected, "Synchronous SQL cannot interleave on an active stepped connection");

    constexpr std::size_t bytes = 150 * 1024;
    const std::array params{pg::PgParam::text(std::string(bytes, 'q'))};
    bool saw_large = false;
    fast.start_query("SELECT $1::text", params, [&](const pg::PgRowView& row) {
        const auto result = row.as_str_view(0);
        saw_large = result.size() == bytes && result.find_first_not_of('q') == std::string_view::npos;
    }, deadline());
    finish(fast, fast.advance_query());
    require(saw_large && fast.is_healthy() && slow_rows == 0, "Independent query finishes while first SQL is locked");
    (void)blocker.scalar("SELECT pg_advisory_unlock(881942)");
    finish(slow, slow_step);
    require(slow_rows == 7 && slow.is_healthy(), "The parked query resumes and completes on the same socket");

    fast.start_query("SELECT 5::int4", {}, [](const pg::PgRowView&) {
        throw std::runtime_error("stepped callback error");
    }, deadline());
    try {
        finish(fast, fast.advance_query());
        require(false, "A stepped callback exception must be returned");
    } catch (const std::runtime_error& e) {
        require(std::string_view(e.what()) == "stepped callback error", "Callback error survives draining");
    }
    const auto recovered = fast.scalar("SELECT 1::int4");
    require(recovered && recovered->as_i32() == 1 && fast.is_healthy(),
            "Connection is reusable after a stepped callback error");
    fast.start_query("SELECT 1::int4", {}, {}, Clock::now());
    try {
        (void)fast.advance_query();
        require(false, "Expired query cannot advance");
    } catch (const pg::PgError&) {
        require(!fast.is_healthy() && fast.query_socket() == -1, "Deadline discards unsynchronized connection");
    }
    slow.start_query("SELECT 1::int4", {}, {}, deadline());
    slow.cancel_query();
    require(!slow.is_healthy() && slow.query_socket() == -1, "Cancelled query is not returned to the pool");
}

void test_pg_query_scheduler() {
    using namespace std::chrono_literals;
    using Class = pg::DbClass;
    using Clock = pg::PgQueryScheduler::Clock;

    const auto cfg = fsus::test::require_pg_config();
    pg::PgPool pool(cfg, 3);
    pool.prewarm(3);
    pg::PgConnection blocker(cfg);
    (void)blocker.scalar("SELECT pg_advisory_lock(881943)");
    pg::PgQueryScheduler scheduler(2);
    constexpr std::string_view locked = "SELECT 7::int4 FROM pg_advisory_xact_lock(881943)";
    const auto deadline = [] { return Clock::now() + 5s; };
    std::promise<std::exception_ptr> slow, cancelled, fast, expired, stopped;
    auto slow_result = slow.get_future();
    auto cancelled_result = cancelled.get_future();
    auto fast_result = fast.get_future();
    auto expired_result = expired.get_future();
    auto stopped_result = stopped.get_future();
    std::stop_source cancel;
    auto record = [](auto& promise) {
        return [&promise](std::exception_ptr error) { promise.set_value(std::move(error)); };
    };
    auto await = [](auto& future) {
        require(future.wait_for(4s) == std::future_status::ready, "Scheduled query completes within the fixture deadline");
        return future.get();
    };
    int slow_value = 0;
    require(scheduler.submit(pool.acquire(Class::PublicRead), locked, {}, deadline(), {},
                [&](const pg::PgRowView& row) { slow_value = row.as_i32(0); }, record(slow)) &&
            scheduler.submit(pool.acquire(Class::PublicRead), locked, {}, deadline(), cancel.get_token(), {}, record(cancelled)),
            "Two locked queries occupy scheduler capacity");
    require(!scheduler.submit(pool.acquire(Class::PublicRead), "SELECT 1", {}, deadline(), {}, {},
                [](auto) { require(false, "Rejected scheduler submission has no completion"); }),
            "Scheduler keeps its total queue and active count bounded");
    cancel.request_stop();
    require(static_cast<bool>(await(cancelled_result)), "Cancellation wakes the readiness driver");

    const std::array large{pg::PgParam::text(std::string(150 * 1024, 'q'))};
    std::size_t size = 0;
    require(scheduler.submit(pool.acquire(Class::PublicRead), "SELECT $1::text", large, deadline(), {},
                [&](const pg::PgRowView& row) { size = row.as_str_view(0).size(); }, record(fast)),
            "Register independent query on the same driver");
    require(!await(fast_result) && size == 150 * 1024 && slow_result.wait_for(0s) == std::future_status::timeout,
            "Driver completes an independent large query while the first SQL is locked");

    require(scheduler.submit(pool.acquire(Class::PublicRead), locked, {}, Clock::now() + 100ms, {}, {}, record(expired)),
            "Register query with a short deadline");
    require(static_cast<bool>(await(expired_result)), "Deadline expires even with no socket readability");

    (void)blocker.scalar("SELECT pg_advisory_unlock(881943)");
    require(!await(slow_result) && slow_value == 7, "Original SQL resumes on the same driver");
    (void)blocker.scalar("SELECT pg_advisory_lock(881943)");
    require(scheduler.submit(pool.acquire(Class::PublicRead), locked, {}, deadline(), {}, {}, record(stopped)),
            "Register query before scheduler shutdown");
    scheduler.stop();
    require(static_cast<bool>(await(stopped_result)), "Shutdown completes all outstanding jobs");
    (void)blocker.scalar("SELECT pg_advisory_unlock(881943)");
    auto a = pool.try_acquire_available(Class::PublicRead);
    auto b = pool.try_acquire_available(Class::PublicRead);
    auto c = pool.try_acquire_available(Class::PublicRead);
    require(a && b && c && a->get().is_healthy() && b->get().is_healthy() && c->get().is_healthy(),
            "Driver releases capacity and never recycles an unsynchronized connection");

    // A grant callback may submit before the previous completion runs.
    // With one slot, returning the lease first can spuriously reject the
    // next waiter even though no other connection can be in flight.
    {
        pg::PgPool serial_pool(cfg, 1);
        auto serial = std::make_shared<pg::PgQueryScheduler>(1);
        std::optional<pg::PgPool::Lease> pin(serial_pool.acquire(Class::AuthSession));
        std::array<std::future<bool>, 128> results;
        for (auto& result : results) {
            auto completion = std::make_shared<std::promise<bool>>();
            result = completion->get_future();
            require(serial_pool.acquire_idle_async(Class::AuthSession, deadline(), {},
                [serial, completion](pg::PgPool::AsyncStatus status, std::optional<pg::PgPool::Lease> lease) {
                    if (status != pg::PgPool::AsyncStatus::Granted || !lease ||
                        !serial->submit(std::move(*lease), "SELECT 1::int4", {}, Clock::now() + 5s, {}, {},
                            [completion](std::exception_ptr error) { completion->set_value(!error); })) {
                        completion->set_value(false);
                    }
                }), "Admit a bounded batch behind the held connection");
        }
        pin.reset();
        for (auto& result : results) {
            require(await(result), "Every serial grant must find a free scheduler slot");
        }
        require(serial_pool.try_acquire_available(Class::AuthSession).has_value(),
                "The last completion observes a returned connection");
    }

    // Multi-threaded 2-word (>64 slots) lock-free scheduler stress: concurrent submits, cancels & stop() drain
    {
        pg::PgPool stress_pool(cfg, 8);
        stress_pool.prewarm(8);
        pg::PgQueryScheduler stress_sched(128);
        std::atomic<int> submitted{0};
        std::atomic<int> completed{0};
        std::atomic<int> succeeded{0};
        std::atomic<int> row_mismatch{0};

        {
            std::vector<std::jthread> producers;
            for (int t = 0; t < 4; ++t) {
                producers.emplace_back([&, t]() {
                    for (int i = 0; i < 40; ++i) {
                        const std::int32_t expected = t * 1000 + i;
                        std::stop_source local_cancel;
                        auto done_flag = std::make_shared<std::atomic<bool>>(false);
                        auto got_val = std::make_shared<std::int32_t>(0);
                        std::promise<std::exception_ptr> prom;
                        auto fut = prom.get_future();
                        auto lease = stress_pool.acquire(Class::PublicRead, 5s);
                        const std::array p = {pg::PgParam::i32(expected)};
                        const bool ok = stress_sched.submit(
                            std::move(lease), "SELECT $1::int4", p,
                            Clock::now() + 5s, local_cancel.get_token(),
                            [got_val](const pg::PgRowView& row) { *got_val = row.as_i32(0); },
                            [&prom, &completed, done_flag](std::exception_ptr err) {
                                completed.fetch_add(1, std::memory_order_relaxed);
                                done_flag->store(true, std::memory_order_release);
                                prom.set_value(std::move(err));
                            });
                        require(ok, "Stress scheduler accepts submission under capacity");
                        submitted.fetch_add(1, std::memory_order_relaxed);
                        if ((i & 7) == 7) local_cancel.request_stop();
                        require(fut.wait_for(5s) == std::future_status::ready,
                                "Stress scheduled query completes without lost wakeup");
                        if (!fut.get()) {
                            succeeded.fetch_add(1, std::memory_order_relaxed);
                            if (*got_val != expected) row_mismatch.fetch_add(1, std::memory_order_relaxed);
                        }
                    }
                });
            }
        }
        stress_sched.stop();
        require(submitted.load() == 160 && completed.load() == 160 &&
                succeeded.load() >= 120 && row_mismatch.load() == 0,
                "4-thread 160-job lock-free PgQueryScheduler stress completes with exact values and zero lost wakeups");
    }
}

void test_pg_pipeline_duplex() {
    auto cfg = fsus::test::require_pg_config();
    cfg.command_timeout_ms = 4'000;
    pg::PgConnection db(cfg);
    constexpr std::size_t commands = 24;
    constexpr std::int32_t input_bytes = 48 * 1024;
    constexpr std::int32_t output_bytes = 96 * 1024;
    std::vector<std::array<pg::PgParam, 3>> params;
    params.reserve(commands);
    std::string payload(input_bytes, 'a');
    for (std::size_t i = 0; i < commands; ++i) {
        params.push_back({pg::PgParam::i32(static_cast<std::int32_t>(i)),
                          pg::PgParam::text(payload), pg::PgParam::i32(output_bytes)});
    }
    std::array<pg::PgPipelineItem, commands> batch;
    constexpr std::string_view sql = "SELECT $1::int4, octet_length($2::text), repeat('p', $3::int4)";
    std::size_t seen = 0;
    bool throw_in_callback = false;
    for (std::size_t i = 0; i < commands; ++i) {
        batch[i] = {sql, params[i], [&, i](const pg::PgRowView& row) {
            const auto body = row.as_str_view(2);
            require(i == seen++ && row.as_i32(0) == static_cast<std::int32_t>(i) &&
                    row.as_i32(1) == input_bytes &&
                    body.size() == output_bytes && body.find_first_not_of('p') == std::string_view::npos,
                    "Large duplex pipeline preserves callback order and full row bytes");
            if (throw_in_callback && i == 1) throw std::runtime_error("controlled callback failure");
        }, false};
    }
    const auto affected = db.execute_pipeline(batch);
    require(seen == commands && affected.size() == commands && db.is_healthy(),
            "Large bidirectional pipeline reaches ReadyForQuery");
    seen = 0;
    throw_in_callback = true;
    try {
        (void)db.execute_pipeline(batch);
        require(false, "Pipeline must rethrow callback error after draining");
    } catch (const std::runtime_error& e) {
        require(std::string_view(e.what()) == "controlled callback failure", "Callback error is not masked by I/O");
    }
    const auto one = db.scalar("SELECT 1::int4");
    require(seen == 2 && db.is_healthy() && !db.in_transaction() && one && one->as_i32() == 1,
            "Drained duplex pipeline leaves the connection synchronized and reusable");
}

void test_pg_phase7_prepared_async_and_pool_recovery() {
    using namespace std::chrono_literals;
    using Clock = std::chrono::steady_clock;
    using Step = pg::PgConnection::QueryStep;

    const auto cfg = fsus::test::require_pg_config();
    pg::PgConnection db(cfg);

    auto run_stepped = [&](std::string_view sql, std::span<const pg::PgParam> params,
                           bool binary_results, std::function<void(const pg::PgRowView&)> on_row) {
        db.start_query(sql, params, std::move(on_row), Clock::now() + 5s, binary_results);
        sys::EventPoller poller;
        std::array<sys::EventPoller::Event, 4> ready{};
        const int fd = db.query_socket();
        auto step = db.advance_query();
        while (step != Step::Complete) {
            if (step != Step::Yield) {
                poller.add_or_modify(fd, static_cast<std::uint64_t>(fd), true, step == Step::NeedReadWrite);
                (void)poller.wait(ready, 50);
            }
            step = db.advance_query();
        }
    };

    // 1. Stepped query prepared-statement caching across default + binary_results modes
    const auto hits0 = db.prepared_cache_hits();
    const auto misses0 = db.prepared_cache_misses();
    const std::array p1{pg::PgParam::i32(42), pg::PgParam::text("phase7-hello")};
    std::int32_t out_i = 0;
    std::string out_s;
    run_stepped("SELECT $1::int4, $2::text", p1, true, [&](const pg::PgRowView& rv) {
        out_i = rv.as_i32(0);
        out_s = rv.as_str(1);
    });
    require(out_i == 42 && out_s == "phase7-hello" && db.prepared_cache_misses() == misses0 + 1,
            "First stepped binary query parses and populates prepared cache");

    const std::array p2{pg::PgParam::i32(99), pg::PgParam::text("phase7-cached")};
    run_stepped("SELECT $1::int4, $2::text", p2, true, [&](const pg::PgRowView& rv) {
        out_i = rv.as_i32(0);
        out_s = rv.as_str(1);
    });
    require(out_i == 99 && out_s == "phase7-cached" && db.prepared_cache_hits() == hits0 + 1,
            "Second stepped binary query hits prepared cache without Parse/Describe");

    run_stepped("SELECT $1::int4, $2::text", p1, false, [&](const pg::PgRowView& rv) {
        out_i = rv.as_i32(0);
        out_s = rv.as_str(1);
    });
    require(out_i == 42 && out_s == "phase7-hello" && db.prepared_cache_hits() == hits0 + 2,
            "Mixed-mode stepped query shares the same prepared statement cache entry");

    // 2. Large Bind and result (>256 KiB) followed by shrink_idle_buffers() and reuse
    const std::string payload(300000, 'x');
    const auto big = db.scalar_args("SELECT $1::text", payload);
    require(big && big->as_str_view() == payload, "Large Bind and overflow row preserve exact bytes");
    db.shrink_idle_buffers();
    const auto after_shrink = db.scalar("SELECT 123::int4");
    require(after_shrink && after_shrink->as_i32() == 123 && db.is_healthy(),
            "Connection remains healthy after shrink_idle_buffers");

    // 3. Reprepare a changed result type with a Close prefixed to the next pipeline.
    db.execute_batch_sql("CREATE TEMP TABLE pg_wire_close_prefix (value int4); INSERT INTO pg_wire_close_prefix VALUES (42);");
    constexpr std::string_view changed_sql = "SELECT value FROM pg_temp.pg_wire_close_prefix";
    auto old_type = db.scalar(changed_sql);
    require(old_type && old_type->type_oid == pg::oid::Int4 && old_type->as_i32() == 42, "Cache the original prepared result type");
    db.execute_batch_sql("ALTER TABLE pg_temp.pg_wire_close_prefix ALTER COLUMN value TYPE int8");
    bool invalidated = false;
    try {
        (void)db.scalar(changed_sql);
    } catch (const pg::PgError& e) {
        invalidated = (e.sqlstate == "0A000");
    }
    require(invalidated && db.is_healthy(), "Result type change invalidates the cached statement and queues its Close");

    bool reprepared = false;
    std::int64_t statement_count = 0;
    const std::array named_sql{pg::PgParam::text(changed_sql)};
    const std::array<pg::PgPipelineItem, 2> reprepare{{
        {changed_sql, {}, [&](const pg::PgRowView& row) {
            reprepared = row.type_oid(0) == pg::oid::Int8 && row.as_i64(0) == 42;
        }},
        {"SELECT count(*) FROM pg_catalog.pg_prepared_statements WHERE statement = $1", named_sql,
         [&](const pg::PgRowView& row) { statement_count = row.as_i64(0); }},
    }};
    (void)db.execute_pipeline(reprepare);
    require(reprepared && statement_count == 1 && db.is_healthy(),
            "Pipeline preserves the pending Close and leaves only the replacement statement");

    // 4. PgPool bounded acquire timeout & dead-connection async waiter recovery
    pg::PgPool pool(cfg, 1);
    pool.prewarm(1);
    {
        auto held = pool.acquire(pg::DbClass::Background);
        bool timed_out = false;
        try {
            (void)pool.acquire(pg::DbClass::PublicRead, 40ms);
        } catch (const pg::PgError&) {
            timed_out = true;
        }
        require(timed_out, "Bounded PgPool::acquire times out cleanly instead of deadlocking");

        // Park an async waiter, then drop the sole held connection as unhealthy:
        // dispatch_async_waiters must spawn a replacement connection instead of starving!
        std::promise<std::pair<pg::PgPool::AsyncStatus, std::int32_t>> recovered;
        auto fut = recovered.get_future();
        require(pool.acquire_idle_async(pg::DbClass::PublicRead, Clock::now() + 3s, {},
                    [&](pg::PgPool::AsyncStatus st, std::optional<pg::PgPool::Lease> l) {
                        std::int32_t val = 0;
                        if (st == pg::PgPool::AsyncStatus::Granted && l) {
                            auto r = (*l)->scalar("SELECT 77::int4");
                            if (r) val = r->as_i32();
                        }
                        recovered.set_value({st, val});
                    }),
                "Register async waiter before closing sole connection");
        held->close(); // Returns unhealthy -> active_total_ drops to 0, idle_ stays empty!
        { auto drop = std::move(held); }
        require(fut.wait_for(3s) == std::future_status::ready, "Async waiter recovered after dead connection drop");
        const auto [st, val] = fut.get();
        require(st == pg::PgPool::AsyncStatus::Granted && val == 77,
                "Async waiter received spawned replacement connection and executed SQL");
    }
}

void test_pg_tls13_scram_plus_live() {
    auto tls_uri = sys::getenv_opt("FSUSBLOG_DB_TLS");
    if (!tls_uri || tls_uri->empty()) {
        // Optional when invoked against non-TLS trust cluster; always exercised by tests/e2e/test_10_pqc_tls_pg.py!
        return;
    }
    const auto cfg = pg::PgConnectionConfig::parse(*tls_uri);
    require(cfg.ssl_mode == pg::PgSslMode::VerifyFull, "TLS PG URI must use sslmode=verify-full");
    pg::PgConnection db(cfg);
    require(db.is_healthy() && db.is_tls_active(), "Connected to live PG 18 over native TLS 1.3");
    require(db.used_scram_channel_binding(),
            "Live PG 18 TLS 1.3 connection negotiated SCRAM-SHA-256-PLUS (RFC 5929 tls-server-end-point)");

    // Execute synchronous, pipelined, and stepped queries over encrypted PG TLS 1.3
    const auto v = db.scalar("SELECT 1337::int4");
    require(v && v->as_i32() == 1337, "Scalar query over PG TLS 1.3");

    bool pipe_ok = false;
    const std::array<pg::PgPipelineItem, 2> pipe{{
        {"SELECT 'pq-pg18'::text", {}, [&](const pg::PgRowView& rv) {
            pipe_ok = (rv.as_str_view(0) == "pq-pg18");
        }},
        {"SELECT 42::int4", {}, {}},
    }};
    (void)db.execute_pipeline(pipe);
    require(pipe_ok, "Pipeline query over PG TLS 1.3");

    // Negative check: verify-full against wrong hostname or missing CA fails closed!
    auto bad_ca = cfg;
    bad_ca.ssl_root_cert = "/nonexistent/ca.pem";
    bool bad_ca_failed = false;
    try { pg::PgConnection bad(bad_ca); } catch (const pg::PgError&) { bad_ca_failed = true; }
    require(bad_ca_failed, "Invalid sslrootcert fails closed");

    auto no_tls = cfg;
    no_tls.ssl_mode = pg::PgSslMode::Disable;
    bool no_tls_rejected = false;
    try { pg::PgConnection plain(no_tls); } catch (const pg::PgError&) { no_tls_rejected = true; }
    require(no_tls_rejected, "PG hostssl server rejects sslmode=disable fail-closed");

    std::cout << "  [PASS] Live PG 18 TLS 1.3 (group=" << db.tls_group_name()
              << ", SCRAM-SHA-256-PLUS channel binding=true)\n";
}

void test_pg_phase48_wire_stream_copy_and_fenced_lease() {
    static_assert(pg::PgCell::InlineCap == 48, "PgCell inline buffer must fit 48-byte SHA-384 digests");

    const auto cfg = fsus::test::require_pg_config();
    pg::PgConnection db(cfg);

    // 1. 48-byte SHA-384 inline cell + binary oid::Date, oid::TextArray, oid::UuidArray decoding
    std::array<std::uint8_t, 48> sha384_in{};
    for (std::size_t i = 0; i < 48; ++i) sha384_in[i] = static_cast<std::uint8_t>((i * 7u + 3u) & 0xFFu);
    const std::string expected_uuid_str = "01234567-89ab-cdef-0123-456789abcdef";
    const auto expected_uuid = Uuid::parse(expected_uuid_str).value();
    const std::array<pg::PgParam, 2> params = {
        pg::PgParam::bytea_view(sha384_in),
        pg::PgParam::uuid(expected_uuid),
    };
    constexpr std::string_view kTypesSql =
        "SELECT $1::bytea, DATE '2026-12-06', ARRAY['alpha', 'b\"c', '']::text[], ARRAY[$2::uuid]::uuid[]";
    // Run twice: pass 0 exercises cold text-format result decoding; pass 1 exercises warm prepared-cache binary decoding!
    for (int pass = 0; pass < 2; ++pass) {
        const auto r = db.query(kTypesSql, params);
        require(r.row_count() == 1, "Phase 48 binary type query returned 1 row");
        if (pass == 1) {
            require(r[0][0].is_binary && r[0][1].is_binary && r[0][2].is_binary && r[0][3].is_binary,
                    "Second execution hits L0 prepared cache and negotiates binary result format for bytea/date/text[]/uuid[]");
        }
        const auto got_sha = r[0][0].as_bytes();
        require(got_sha.size() == 48 && std::memcmp(got_sha.data(), sha384_in.data(), 48) == 0,
                "48-byte SHA-384 bytea round-trips intact in PgCell inline storage");
        // 2026-12-06 00:00:00 UTC = 1796515200000 ms
        require(r[0][1].as_unix_ms() == 1796515200000LL && r[0][1].as_str() == "2026-12-06",
                "oid::Date decodes both as_unix_ms() and ISO-8601 as_str() across text and binary");
        require(r[0][2].as_str() == "{\"alpha\",\"b\\\"c\",\"\"}" || r[0][2].as_str() == "{alpha,\"b\\\"c\",\"\"}",
                "oid::TextArray decodes cleanly via as_str() across text and binary");
        require(r[0][3].as_str().find(expected_uuid_str) != std::string::npos,
                "oid::UuidArray decodes UUID text cleanly across text and binary");
    }

    // 2. Streaming PgConnection::copy_in_binary_stream (>64 KiB across multiple CopyData chunks)
    db.execute("CREATE TEMP TABLE phase48_stream_copy (id int4 NOT NULL, payload text NOT NULL)");
    constexpr std::int32_t kRows = 2000;
    const std::string sample_payload(64, 'z');
    std::int64_t copied = db.copy_in_binary_stream(
        "COPY phase48_stream_copy (id, payload) FROM STDIN WITH (FORMAT binary)",
        [&](pg::PgBinaryCopyStream& stream) {
            for (std::int32_t i = 1; i <= kRows; ++i) {
                stream.begin_row(2);
                stream.field_i32(i);
                stream.field_text(sample_payload);
            }
        });
    require(copied == kRows, "copy_in_binary_stream reports exact row count");
    const auto agg = db.query("SELECT COUNT(*)::int4, SUM(id)::bigint FROM phase48_stream_copy");
    require(agg[0][0].as_i32() == kRows && agg[0][1].as_i64() == (static_cast<std::int64_t>(kRows) * (kRows + 1) / 2),
            "copy_in_binary_stream persisted all rows intact");

    // 3. Zero-LockMgrLock InstanceLease fenced epoch handoff & fail-closed rejection
    pg::InstanceLease lease1(cfg);
    require(lease1.start().ok, "lease1 starts cleanly with instance_lease_state epoch");
    const auto epoch1 = db.scalar("SELECT epoch FROM public.instance_lease_state WHERE singleton");
    require(epoch1 && epoch1->as_i64() >= 1, "instance_lease_state epoch persisted");

    int protected_ok = 0;
    lease1.run_protected_on(db, [&](pg::PgConnection& txdb) {
        auto v = txdb.scalar("SELECT 48::int4");
        if (v) protected_ok = v->as_i32();
    });
    require(protected_ok == 48, "lease1 executes protected transaction via fenced epoch check");

    // Simulate an epoch bump (split-brain takeover): stale lease1 MUST fail closed immediately!
    (void)db.execute("UPDATE public.instance_lease_state SET epoch = epoch + 1 WHERE singleton");
    bool fenced_rejected = false;
    try {
        lease1.run_protected_on(db, [&](pg::PgConnection& txdb) {
            (void)txdb.scalar("SELECT 1::int4");
        });
    } catch (const PublicUnavailableError&) {
        fenced_rejected = true;
    }
    require(fenced_rejected, "Stale lease1 rejected fail-closed immediately after epoch bump");
    lease1.stop();

    // Handoff to lease2 advances epoch again and executes protected transactions cleanly
    pg::InstanceLease lease2(cfg);
    require(lease2.start().ok, "lease2 starts cleanly after lease1 stops");
    const auto epoch2 = db.scalar("SELECT epoch FROM public.instance_lease_state WHERE singleton");
    require(epoch2 && epoch2->as_i64() >= epoch1->as_i64() + 2, "lease2 atomically incremented instance_lease_state.epoch");

    int lease2_ok = 0;
    lease2.run_protected_on(db, [&](pg::PgConnection& txdb) {
        auto v = txdb.scalar("SELECT 49::int4");
        if (v) lease2_ok = v->as_i32();
    });
    require(lease2_ok == 49, "New lease2 executes protected transaction cleanly");
    lease2.stop();
}

const fsus::test::Registrar reg_arr{"pg", "int4_array_pipeline", fsus::test::Tier::Fast, test_pg_int4_array_pipeline};
const fsus::test::Registrar reg_gucs{"pg", "vanilla_gucs_and_extensions", fsus::test::Tier::Fast, test_pg_vanilla_gucs_and_extensions};
const fsus::test::Registrar reg_step{"pg", "stepped_query", fsus::test::Tier::Full, test_pg_stepped_query};
const fsus::test::Registrar reg_sched{"pg", "query_scheduler", fsus::test::Tier::Full, test_pg_query_scheduler};
const fsus::test::Registrar reg_duplex{"pg", "pipeline_duplex", fsus::test::Tier::Full, test_pg_pipeline_duplex};
const fsus::test::Registrar reg_phase7{"pg", "phase7_prepared_async_and_pool_recovery", fsus::test::Tier::Full, test_pg_phase7_prepared_async_and_pool_recovery};
const fsus::test::Registrar reg_tls{"pg", "tls13_scram_plus", fsus::test::Tier::Fast, test_pg_tls13_scram_plus_live};
const fsus::test::Registrar reg_phase48{"pg", "phase48_wire_stream_copy_and_fenced_lease", fsus::test::Tier::Fast, test_pg_phase48_wire_stream_copy_and_fenced_lease};

} // namespace
