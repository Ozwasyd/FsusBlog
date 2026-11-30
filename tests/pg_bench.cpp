import std;
import fsus.types;
import fsus.sys;
import fsus.crypto;
import fsus.pg;
import fsus.http;
import fsus.aeds;
import fsus.contracts;
import fsus.server.context;
import fsus.server.domains;

using namespace fsus;

namespace {

void require(bool cond, std::string_view msg) {
    if (!cond) {
        std::cerr << "[PG18-BENCH FAIL] " << msg << "\n";
        std::exit(1);
    }
}

struct LatencyStats {
    double wall_ms = 0.0;
    double qps = 0.0;
    double p50_us = 0.0;
    double p95_us = 0.0;
    double p99_us = 0.0;
    double max_us = 0.0;
};

LatencyStats summarize(std::vector<double>& samples_us, double wall_s, std::size_t ops) {
    std::sort(samples_us.begin(), samples_us.end());
    auto pct = [&](double p) -> double {
        if (samples_us.empty()) return 0.0;
        std::size_t idx = std::min(samples_us.size() - 1,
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

std::string explain_analyze(pg::PgConnection& db, std::string_view sql, std::span<const pg::PgParam> params = {}) {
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

Uuid make_deterministic_uuid(std::uint64_t hi, std::uint64_t lo) noexcept {
    Uuid u{};
    write_u64_be(u.bytes.data(), hi);
    write_u64_be(u.bytes.data() + 8, lo);
    u.bytes[6] = static_cast<std::uint8_t>((u.bytes[6] & 0x0Fu) | 0x40u);
    u.bytes[8] = static_cast<std::uint8_t>((u.bytes[8] & 0x3Fu) | 0x80u);
    return u;
}

std::array<std::uint8_t, 32> make_digest(std::string_view tag, std::uint64_t idx) noexcept {
    std::string s = std::format("{}:{}", tag, idx);
    return crypto::Sha256::hash(s);
}

void write_pg_timestamptz_field(pg::PgBinaryCopyWriter& w, std::int64_t unix_ms) {
    constexpr std::int64_t kPgEpochUnixMs = 946'684'800'000LL;
    w.field_i64((unix_ms - kPgEpochUnixMs) * 1000LL);
}

void probe_stepped_query(const pg::PgConnectionConfig& cfg) {
    using Clock = std::chrono::steady_clock;
    using namespace std::chrono_literals;
    using Step = pg::PgConnection::QueryStep;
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
    std::cout << "  [stepped-query] locked SQL yielded, independent 150 KiB query finished, then first resumed;"
                 " callback recovery, deadline and cancel passed\n";
}

void probe_query_scheduler(const pg::PgConnectionConfig& cfg) {
    using namespace std::chrono_literals;
    using Class = pg::DbClass;
    using Clock = pg::PgQueryScheduler::Clock;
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
    std::cout << "  [query-scheduler] one reactor advanced locked and independent SQL; capacity, deadline, cancellation and shutdown passed\n";
}

void probe_pipeline_duplex(pg::PgConnectionConfig cfg) {
    cfg.command_timeout_ms = 4'000;
    pg::PgConnection db(cfg);
    constexpr std::size_t commands = 24;
    constexpr std::int32_t input_bytes = 48 * 1024, output_bytes = 96 * 1024;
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
    std::cout << std::format(
        "  [pipeline-duplex] {} commands, {} KiB bound input and {} KiB output, ordered rows and callback recovery\n",
        commands, commands * input_bytes / 1024, commands * output_bytes / 1024);
}

void probe_pool_wait_worker_contention(const pg::PgConnectionConfig& cfg) {
    using namespace std::chrono_literals;
    using Class = pg::DbClass;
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
            client.write_all(std::span(reinterpret_cast<const std::uint8_t*>(request.data()), request.size()));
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
        std::cout << std::format("  [pool-wait] workers={} independent={} release | read wait/hold={}/{}us | auth wait/hold={}/{}us\n",
                                workers, independent_before_release ? "before" : "after",
                                read_wait, read_lease, auth_wait, auth_lease);
        srv.stop();
    }
}

void probe_async_pool_wait(const pg::PgConnectionConfig& cfg) {
    using namespace std::chrono_literals;
    using Pool = pg::PgPool;
    using Class = pg::DbClass;
    using Status = Pool::AsyncStatus;
    using Clock = std::chrono::steady_clock;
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
            pending.deferred_work = std::make_shared<http::Response::DeferredWorkRegistration>(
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
        auto bytes = std::format("GET {} HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n", path);
        client.write_all(as_bytes(bytes));
        std::array<std::uint8_t, 12> status{};
        client.read_exact(status);
        return std::string_view(reinterpret_cast<const char*>(status.data()), status.size()) == "HTTP/1.1 200";
    };
    auto read = std::async(std::launch::async, ok, "/async-read");
    auto auth = std::async(std::launch::async, ok, "/async-auth");
    const auto deadline = Clock::now() + 2s;
    while ((pool.waiting_for_slot(Class::PublicRead) != 1 || pool.waiting_for_slot(Class::AuthSession) != 1) &&
           Clock::now() < deadline) std::this_thread::sleep_for(100us);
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
        while (pool.waiting_for_slot(Class::PublicRead) != 1 && Clock::now() < wait_until)
            std::this_thread::sleep_for(100us);
        require(pool.waiting_for_slot(Class::PublicRead) == 1, "Read parked before cancellation");
        return client;
    };
    held.emplace(pool.acquire(Class::Background));
    auto disconnect = park();
    disconnect.close();
    const auto cancel_until = Clock::now() + 1s;
    while (pool.waiting_for_slot(Class::PublicRead) != 0 && Clock::now() < cancel_until)
        std::this_thread::sleep_for(100us);
    require(pool.waiting_for_slot(Class::PublicRead) == 0 && sql_count == 2,
            "Disconnect removes the waiter before SQL starts");
    auto shutdown = park();
    srv.stop();
    const auto shutdown_until = Clock::now() + 1s;
    while (pool.waiting_for_slot(Class::PublicRead) != 0 && Clock::now() < shutdown_until)
        std::this_thread::sleep_for(100us);
    require(pool.waiting_for_slot(Class::PublicRead) == 0 && sql_count == 2,
            "HTTP shutdown cancels pending admission without running SQL");
    std::cout << "  [pool-async] two parked PostgreSQL requests, independent route completed before lease release;"
                 " deadline, disconnect and shutdown cancellation passed\n";
}

void probe_snapshot_read_baseline(pg::PgConnection& db, const pg::PgConnectionConfig& cfg,
                                  server::Publications& pubs, const server::SiteCapabilities& caps, pg::InstanceLease& lease,
                                  bool mixed_summaries) {
    using Class = pg::DbClass;
    const auto initial = pubs.current();
    require(initial && !initial->articles.empty(), "Snapshot read baseline needs seeded articles");
    const auto id = initial->articles.front().id;
    const std::array key{pg::PgParam::i32(id)};
    auto rebuild = [&](std::string_view label, bool changed) {
        const auto previous = pubs.current();
        // A new prewarmed pool makes the per-class lease sample exclusive
        // to this rebuild. No induced contention in this fixture.
        pg::PgPool pool(cfg, 1);
        pool.prewarm(1);
        const auto start = monotonic_ns();
        const auto next = pubs.rebuild_from_db(pool, Class::PublicRead);
        const auto total_us = (monotonic_ns() - start) / 1000;
        const auto lease_us = pool.p99_lease_us(Class::PublicRead);
        require(next && next->articles.size() == previous->articles.size() && lease_us > 0 &&
                pool.p99_slot_wait_us(Class::PublicRead) == 0, "Isolate one snapshot DB lease");
        std::size_t body_bytes = 0, changed_bytes = 0, changed_bodies = 0;
        for (const auto& article : next->articles) {
            body_bytes += article.body_markdown.size();
            const auto& old = previous->articles[previous->article_index_by_id.at(article.id)];
            if (article.body_markdown == old.body_markdown) {
                if (article.revision == old.revision && article.published_generation == old.published_generation &&
                    article.body_markdown.size() > 0) {
                    require(std::string_view(article.body_markdown).data() == std::string_view(old.body_markdown).data(),
                            "Unchanged revisions share their immutable body storage");
                }
                continue;
            }
            require(article.id == id && article.revision == old.revision + 1 &&
                    article.published_generation > old.published_generation,
                    "Only the fixture publication changes its body");
            const auto new_body = std::string_view(article.body_markdown);
            const auto old_body = std::string_view(old.body_markdown);
            constexpr std::string_view edit = "Baseline edit. ";
            require(new_body.starts_with(edit) && new_body.substr(edit.size()) == old_body,
                    "A retained snapshot still has the preceding revision's exact body");
            changed_bytes += article.body_markdown.size();
            ++changed_bodies;
        }
        require(changed_bodies == static_cast<std::size_t>(changed) &&
                next->body_rows_read == changed_bodies && next->body_bytes_read == changed_bytes,
                "Warm snapshot reads only the changed body from PostgreSQL");
        std::cout << std::format(
            "  [snapshot-read] case={} articles={} full_body_payload_bytes={} body_rows_read={} "
            "body_bytes_read={} total_us={} db_lease_us={} outside_lease_us={}\n",
            label, next->articles.size(), body_bytes, next->body_rows_read, next->body_bytes_read,
            total_us, lease_us, total_us - static_cast<std::int64_t>(lease_us));
    };

    for (int i = 0; i < 3; ++i) {
        rebuild("unchanged", false);
        {
            pg::PgTransaction tx(db);
            (void)db.execute(
                "INSERT INTO public.article_revision (article_id, revision, title, body, happened_at, author_summary) "
                "SELECT ar.article_id, ar.revision+1, ar.title, 'Baseline edit. ' || ar.body, now(), ar.author_summary "
                "FROM public.article_publication ap JOIN public.article_revision ar "
                "ON (ar.article_id, ar.revision) = (ap.article_id, ap.revision) WHERE ap.article_id=$1", key);
            (void)db.execute(
                "UPDATE public.article_publication SET revision=revision+1, publication_no=publication_no+1, "
                "publication_id=(SELECT MAX(publication_id)+1 FROM public.article_publication), published_at=now() "
                "WHERE article_id=$1", key);
            (void)db.execute(
                "UPDATE public.article a SET revision=ap.revision, published_revision=ap.revision, "
                "publication_count=ap.publication_no, body=ar.body, updated_at=now() "
                "FROM public.article_publication ap JOIN public.article_revision ar "
                "ON (ar.article_id, ar.revision) = (ap.article_id, ap.revision) WHERE a.id=ap.article_id AND a.id=$1", key);
            tx.commit();
        }
        rebuild("one-new-revision", true);
    }
    const auto previous = pubs.current();
    const auto& with_category = previous->articles[1];
    const auto& rights_only = previous->articles[2];
    const auto category_id = with_category.category_id;
    const auto rights_id = rights_only.id;
    require(rights_only.category_id != category_id, "Rights-only fixture is outside the renamed category");
    const auto keep_id = with_category.id;
    const auto& removed = previous->articles.back();
    const auto remove_id = removed.id;
    constexpr std::string_view deleted_term = "tombstonefixtureterm";
    require(!removed.tags.empty(), "Deleted fixture must have published tag edges");
    const auto deleted_tag = removed.tags.front().id;
    const auto finds_removed = [&](const auto& snap) {
        const auto hits = snap->search_engine.search(deleted_term, std::nullopt, deleted_tag);
        return std::ranges::any_of(hits, [&](const auto& hit) { return hit.article_id == remove_id; });
    };
    require(finds_removed(previous), "Deleted fixture is searchable through its tag before deletion");
    (void)db.execute_args("UPDATE public.category SET name='Snapshot baseline renamed category' WHERE id=$1", category_id);
    (void)db.execute_args("UPDATE public.article_revision_rights SET max_excerpt_chars=17, allow_code_copy=false "
                          "WHERE article_id=$1 AND revision=$2", rights_id, rights_only.revision);
    (void)db.execute_args("UPDATE public.article SET deleted=true WHERE id=$1", remove_id);
    pg::PgPool pool(cfg, 1);
    pool.prewarm(1);
    const auto changed_scope = pubs.rebuild_from_db(pool, Class::PublicRead);
    const auto& kept = changed_scope->articles[changed_scope->article_index_by_id.at(keep_id)];
    const auto& updated_rights = changed_scope->articles[changed_scope->article_index_by_id.at(rights_id)].rights;
    require(updated_rights && updated_rights->max_excerpt_chars == 17 && !updated_rights->allow_code_copy &&
            changed_scope->prewarmed_articles.at(rights_id)->detail_aeds !=
                previous->prewarmed_articles.at(rights_id)->detail_aeds,
            "A rights-only change invalidates the cached public AEDS bytes");
    require(changed_scope->body_rows_read == 0 && changed_scope->body_bytes_read == 0 &&
            changed_scope->articles.size() + 1 == previous->articles.size() &&
            !changed_scope->article_index_by_id.contains(remove_id) &&
            kept.category_name == "Snapshot baseline renamed category" &&
            kept.body_markdown == with_category.body_markdown,
            "A category rename and deletion are visible without refetching retained bodies");
    require(db.scalar("SELECT 1 FROM public.article_publication WHERE article_id=$1",
                      std::array{pg::PgParam::i32(remove_id)}).has_value() &&
            !finds_removed(changed_scope),
            "A retained publication row cannot make a deleted article searchable");
    for (const auto& tag : removed.tags) {
        const auto count = [&](const auto& snap) { return snap->tag_counts.at(snap->tag_index_by_id.at(tag.id)); };
        const auto no_deleted_posts = [&](const auto& indices) {
            const auto& slots = indices.at(tag.id);
            return std::ranges::none_of(slots, [&](const auto slot) {
                return changed_scope->articles.at(slot).id == remove_id;
            });
        };
        require(count(changed_scope) + 1 == count(previous) &&
                no_deleted_posts(changed_scope->articles_by_tag) &&
                no_deleted_posts(changed_scope->related_tag_window),
                "Retained tag edges do not leak into counts, lists or related candidates");
    }
    server::Publications full(caps, lease);
    const auto cold_start = monotonic_ns();
    const auto cold = full.rebuild_from_db(pool, Class::PublicRead);
    const auto cold_us = (monotonic_ns() - cold_start) / 1000;
    std::cout << std::format("  [snapshot-cold] total_us={} articles={}\n", cold_us, cold->articles.size());
    require(cold->body_rows_read == changed_scope->articles.size() && cold->generation == changed_scope->generation &&
            cold->preencoded_home_10.raw == changed_scope->preencoded_home_10.raw &&
            cold->preencoded_rss.raw == changed_scope->preencoded_rss.raw,
            "Warm and full reads produce the same home and RSS bytes");
    require(cold->preencoded_tags_aeds == changed_scope->preencoded_tags_aeds &&
            cold->articles_by_tag == changed_scope->articles_by_tag &&
            cold->related_tag_window == changed_scope->related_tag_window && !finds_removed(cold),
            "Cold and warm tag projections both exclude the deleted publication");
    for (const auto& article : cold->articles) {
        const auto& warm = changed_scope->articles[changed_scope->article_index_by_id.at(article.id)];
        require(warm.summary == article.summary, "Every generated and authored summary matches cold build");
    }
    for (const auto& [article, artifact] : cold->prewarmed_articles) {
        const auto& warm = changed_scope->prewarmed_articles.at(article);
        require(artifact->detail_aeds == warm->detail_aeds && artifact->page_html == warm->page_html,
                "Warm and full reads produce the same prewarmed AEDS and HTML bytes");
    }
    if (mixed_summaries) {
        constexpr int blank_id = 2;
        const auto& blank = cold->articles[cold->article_index_by_id.at(blank_id)];
        require(blank.summary.empty(), "An unclosed code fence contributes no fallback text");
        require(initial->articles.front().summary != previous->articles.front().summary &&
                previous->articles.front().summary.starts_with("Baseline edit"),
                "The changed publication generates a fresh fallback summary");
        (void)db.execute_args("UPDATE public.article_revision SET author_summary = 'Authored override' "
                              "WHERE article_id = $1 AND revision = $2", id, previous->articles.front().revision);
        const auto explicit_snapshot = pubs.rebuild_from_db(pool, Class::PublicRead);
        require(explicit_snapshot->body_rows_read == 0 && explicit_snapshot->articles.front().summary == "Authored override",
                "A fresh authored summary has priority without refreshing the immutable body");
        (void)db.execute_args("UPDATE public.article_revision SET author_summary = NULL "
                              "WHERE article_id = $1 AND revision = $2", id, explicit_snapshot->articles.front().revision);
        const auto cleared = pubs.rebuild_from_db(pool, Class::PublicRead);
        require(cleared->body_rows_read == 0 && cleared->articles.front().summary == previous->articles.front().summary,
                "Clearing an authored summary must not reuse the authored text");
        std::cout << "  [snapshot-read] 5000 initial NULL author summaries, 5000 authored; explicit/cleared/empty fallback checks passed\n";
    }
    // The taxonomy dictionary is refreshed independently of immutable
    // bodies. Resolve current descriptions and names even when no body changes.
    const auto before_tags = pubs.current();
    const auto link_it = std::ranges::find_if(before_tags->articles, [](const auto& a) {
        return a.tags.size() >= 2;
    });
    require(link_it != before_tags->articles.end(), "Tag fixture has at least two links");
    const auto& linked = *link_it;
    const auto renamed_id = linked.tags.front().id;
    const auto unlink_id = linked.tags.back().id;
    (void)db.execute_args("UPDATE public.tag SET description='Fixture tag description' WHERE id=$1", renamed_id);
    const auto description_only = pubs.rebuild_from_db(pool, Class::PublicRead);
    auto metadata_frame = [&](const auto& snap) {
        const auto pos = snap->tag_index_by_id.at(renamed_id);
        const auto& tag = snap->tags.at(pos);
        return contracts::encode_taxonomy_exact_metadata_frame(
            snap->generation, tag.id, true, tag.name, tag.description, snap->tag_counts.at(pos));
    };
    const auto& description_tags =
        description_only->articles.at(description_only->article_index_by_id.at(linked.id)).tags;
    require(description_only->body_rows_read == 0 && description_tags.front().description == "Fixture tag description" &&
            metadata_frame(description_only) != metadata_frame(before_tags) &&
            description_only->preencoded_tags_aeds == before_tags->preencoded_tags_aeds &&
            description_only->search_engine.build_stats().analyzed_docs == 0,
            "A tag description refresh changes exact metadata, not the tag list or analyzed documents");
    (void)db.execute_args("UPDATE public.tag SET name='Fixture renamed tag' WHERE id=$1", renamed_id);
    (void)db.execute_args("DELETE FROM public.article_revision_tag WHERE article_id=$1 AND revision=$2 AND tag_id=$3",
                          linked.id, linked.revision, unlink_id);
    const auto edited_tags = pubs.rebuild_from_db(pool, Class::PublicRead);
    const auto& kept_tags = edited_tags->articles.at(edited_tags->article_index_by_id.at(linked.id)).tags;
    require(edited_tags->body_rows_read == 0 && kept_tags.size() == linked.tags.size() - 1 &&
            kept_tags.front().name == "Fixture renamed tag" &&
            std::ranges::is_sorted(kept_tags, {}, &contracts::TagItem::id) &&
            std::ranges::none_of(kept_tags, [&](const auto& tag) { return tag.id == unlink_id; }),
            "Tag name, sorted order and unlink are reflected without rereading bodies");
    require(edited_tags->tag_counts.at(edited_tags->tag_index_by_id.at(unlink_id)) + 1 ==
            before_tags->tag_counts.at(before_tags->tag_index_by_id.at(unlink_id)),
            "Removing one link decreases its taxonomy article count");
    // Force an independent cold reference rather than relying on a previous snapshot.
    server::Publications tag_reference(caps, lease);
    const auto cold_tags = tag_reference.rebuild_from_db(pool, Class::PublicRead);
    require(edited_tags->preencoded_tags_aeds == cold_tags->preencoded_tags_aeds &&
            edited_tags->preencoded_home_10.raw == cold_tags->preencoded_home_10.raw &&
            edited_tags->search_engine.local_fspk_etag() == cold_tags->search_engine.local_fspk_etag(),
            "Warm and cold tag projection preserves taxonomy, home and local search bytes");
    require(with_category.category_id > 0 && rights_only.category_id > 0, "Fixture starts with two category links");
    {
        pg::PgTransaction tx(db);
        (void)db.execute_args("UPDATE public.article_revision_category SET category_id=$3 "
                              "WHERE article_id=$1 AND revision=$2", with_category.id, with_category.revision, rights_only.category_id);
        (void)db.execute_args("DELETE FROM public.article_revision_category "
                              "WHERE article_id=$1 AND revision=$2", rights_only.id, rights_only.revision);
        tx.commit();
    }
    const auto category_edges = pubs.rebuild_from_db(pool, Class::PublicRead);
    const auto& reassigned = category_edges->articles.at(category_edges->article_index_by_id.at(with_category.id));
    const auto& absent = category_edges->articles.at(category_edges->article_index_by_id.at(rights_only.id));
    require(category_edges->body_rows_read == 0 &&
            reassigned.category_id == rights_only.category_id && reassigned.category_name == rights_only.category_name &&
            absent.category_id == 0 && absent.category_name.empty(),
            "Category hydration distinguishes reassigned and missing links without rereading bodies");
    {
        pg::PgTransaction tx(db);
        (void)db.execute_args("UPDATE public.article_revision_category SET category_id=$3 "
                              "WHERE article_id=$1 AND revision=$2", with_category.id, with_category.revision, with_category.category_id);
        (void)db.execute_args("INSERT INTO public.article_revision_category (article_id, revision, category_id) VALUES ($1,$2,$3)",
                              rights_only.id, rights_only.revision, rights_only.category_id);
        tx.commit();
    }
    const auto before_seo_snapshot = pubs.rebuild_from_db(pool, Class::PublicRead);
    constexpr std::string_view seo_author = "Snapshot fixture author";
    (void)db.execute_args("UPDATE public.site_config_override SET revision=1, seo_json=$1, compliance_json='{}' "
                          "WHERE singleton AND revision=0", R"({"author":"Snapshot fixture author"})");
    const auto seo_warm = pubs.rebuild_from_db(pool, Class::PublicRead);
    const auto art_id = seo_warm->articles.front().id;
    const auto& before_seo = before_seo_snapshot->prewarmed_articles.at(art_id);
    const auto& after_seo = seo_warm->prewarmed_articles.at(art_id);
    const std::string rendered(after_seo->page_html.begin(), after_seo->page_html.end());
    require(seo_warm->seo.author == seo_author && seo_warm->body_rows_read == 0 &&
            before_seo->detail_aeds == after_seo->detail_aeds && before_seo->page_html != after_seo->page_html &&
            rendered.find("<meta name=\"author\" content=\"Snapshot fixture author\">") != std::string::npos,
            "Changing only SEO author refreshes prewarmed HTML but not article AEDS");
    server::Publications seo_reference(caps, lease);
    const auto seo_cold = seo_reference.rebuild_from_db(pool, Class::PublicRead);
    const auto& seo_cold_article = seo_cold->prewarmed_articles.at(art_id);
    require(seo_cold_article->page_html == after_seo->page_html &&
            seo_cold_article->page_html_gzip == after_seo->page_html_gzip,
            "SEO-only update matches independently prepared HTML and gzip bytes");
    (void)db.execute("UPDATE public.site_config_override SET revision=0, seo_json=NULL, compliance_json=NULL WHERE singleton");
    std::cout << std::format(
        "  [snapshot-read] category, rights and deletion visible; full-read parity for home, RSS and {} articles; "
        "full body bytes={}\n", cold->prewarmed_articles.size(), cold->body_bytes_read);
}

void seed_public_media_projection(pg::PgConnection& db) {
    db.execute("INSERT INTO public.article_publication_history "
               "(article_id, event_no, revision, publication_no, publication_id, kind, reason, happened_at) "
               "SELECT article_id, 1, revision, publication_no, publication_id, 'publish', 'local projection fixture', published_at "
               "FROM public.article_publication WHERE article_id=1 ON CONFLICT DO NOTHING");
    for (int ordinal : {2, 1}) {
        const auto asset = make_deterministic_uuid(0xFA11, static_cast<std::uint64_t>(ordinal));
        const auto digest = make_digest("projection", static_cast<std::uint64_t>(ordinal));
        const std::array p{pg::PgParam::uuid(asset), pg::PgParam::bytea(digest), pg::PgParam::i32(ordinal)};
        db.execute("INSERT INTO public.private_media "
                   "(id, owner_id, command_id, request_hash, content_hash, name, format, length, width, height, phase) "
                   "SELECT $1, owner_id, $1, $2, $2, 'fixture', 1, $3 + 16, $3 + 32, $3 + 64, 1 FROM public.article WHERE id=1", p);
        db.execute("INSERT INTO public.article_revision_media (article_id,revision,asset_id) "
                   "SELECT article_id, revision, $1 FROM public.article_publication WHERE article_id=1",
                   std::span(p).first(1));
        db.execute("INSERT INTO public.article_publication_media "
                   "(article_id,publication_id,revision,ordinal,asset_id,content_hash,format,length,width,height) "
                   "SELECT ap.article_id,ap.publication_id,ap.revision,$3,m.id,m.content_hash,m.format,m.length,m.width,m.height "
                   "FROM public.article_publication ap JOIN public.private_media m ON m.id=$1 "
                   "WHERE ap.article_id=1 AND m.content_hash=$2", p);
    }
}

void probe_public_media_projection(pg::PgConnection& db, pg::PgPool& pool, pg::InstanceLease& lease,
                                   server::SiteCapabilities& caps, server::Publications& pubs) {
    server::InboxStreamHub inbox;
    server::ServerRuntimeContext runtime{.capabilities = caps, .lease = lease, .pool = pool,
                                         .publications = pubs, .inbox_hub = inbox};
    http::Router router;
    server::map_media_and_export_endpoints(router, runtime);
    http::RequestPipelineConfig config;
    config.work_threads = 1;
    config.lease_is_current = [&] { return lease.is_current(); };
    http::HttpServer srv(router, config);
    srv.bind_and_start("127.0.0.1", 0, 1);
    auto read = [port = srv.bound_port()](std::string_view path) {
        auto client = sys::BlockingSocket::connect_tcp("127.0.0.1", port, 2000);
        const auto request = std::format("GET {} HTTP/1.1\r\nHost: localhost:{}\r\nConnection: close\r\n\r\n", path, port);
        client.write_all(std::span(reinterpret_cast<const std::uint8_t*>(request.data()), request.size()));
        std::string reply;
        std::array<std::uint8_t, 512> chunk{};
        while (const auto size = client.read_some(chunk)) reply.append(reinterpret_cast<const char*>(chunk.data()), size);
        return reply;
    };
    auto hold = pool.acquire(pg::DbClass::Background);
    for (const int art : {1, 2}) {
        const auto pub = pubs.current();
        const auto id = pub->articles.at(pub->article_index_by_id.at(art)).published_generation;
        const std::array p{pg::PgParam::i32(art), pg::PgParam::i64(id)};
        auto rows = db.query("SELECT content_hash, format, length, width, height FROM public.article_publication_media "
                             "WHERE article_id=$1 AND publication_id=$2 ORDER BY ordinal LIMIT 32", p);
        require(rows.row_count() == (art == 1 ? 2u : 0u), "Fixture has both populated and empty lists");
        wire::Writer w;
        w.i32(art).i64(id).i32(static_cast<std::int32_t>(rows.row_count()));
        for (const auto& r : rows.rows) {
            w.fixed_bytes(r[0].as_bytes()).i32(r[1].as_i16()).i32(r[2].as_i32()).i32(r[3].as_i32()).i32(r[4].as_i32());
        }
        const auto expected = wire::Aeds::encode(wire::FrameType::PublicArticleMedia, w.written());
        const auto reply = read(std::format("/api/v2/public/articles/{}/{}/media.aeds", art, id));
        const auto split = reply.find("\r\n\r\n");
        require(reply.starts_with("HTTP/1.1 200") && split != std::string::npos &&
                reply.substr(0, split).find("no-store") != std::string::npos &&
                std::string_view(reply).substr(split + 4) == std::string_view(reinterpret_cast<const char*>(expected.data()), expected.size()),
                "Live media projection returns former SQL bytes with no-store while its sole pooled connection is pinned");
        require(read(std::format("/api/v2/public/articles/{}/{}/media.aeds", art, id + 1)).starts_with("HTTP/1.1 404"),
                "Media projection still rejects publication mismatch");
    }
    const auto stats = srv.stats();
    require(stats.fast_path_inline_total == 4 && stats.worker_pool_total == 0,
            "All media projection requests completed on the reactor without occupying a worker");
    srv.stop();
    std::cout << "  [public-media] pinned PG slot: populated/empty SQL byte parity, stale 404, 0 worker handoffs\n";
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::cerr << "Usage: fsusblog-pgbench <postgresql-conn-string>\n";
        return 2;
    }

    try {
        const std::string conn_str = argv[1];
        auto cfg = pg::PgConnectionConfig::parse(conn_str);
        pg::PgConnection db(cfg);
        {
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
        if (sys::getenv_opt("FSUSBLOG_PGBENCH_PROBE_QUERY_SCHEDULER") == "1") probe_query_scheduler(cfg);
        if (sys::getenv_opt("FSUSBLOG_PGBENCH_PROBE_STEPPED_QUERY") == "1") probe_stepped_query(cfg);
        if (sys::getenv_opt("FSUSBLOG_PGBENCH_PROBE_PIPELINE_DUPLEX") == "1") probe_pipeline_duplex(cfg);
        if (sys::getenv_opt("FSUSBLOG_PGBENCH_PROBE_POOL_WAIT") == "1") {
            probe_pool_wait_worker_contention(cfg);
            probe_async_pool_wait(cfg);
        }

        // =====================================================================
        // 1. Verify 100% Vanilla Stock PostgreSQL 18 (ZERO Extensions) & GUCs
        // =====================================================================
        std::cout << "========================================================================\n";
        std::cout << "  FsusBlogV3 Vanilla PostgreSQL 18 Query & Wire-Engine Proof Benchmark\n";
        std::cout << "========================================================================\n";

        auto ver = db.scalar("SELECT version()");
        auto jit = db.scalar("SHOW jit");
        auto rpc = db.scalar("SHOW random_page_cost");
        auto wmem = db.scalar("SHOW work_mem");
        auto scom = db.scalar("SHOW synchronous_commit");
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

        // =====================================================================
        // 2. Bulk-Seed Realistic Multi-Table Dataset via Native Binary COPY
        // =====================================================================
        constexpr int kNumAdmins = 200;
        constexpr int kNumUsers = 5000;
        constexpr int kNumCats = 20;
        constexpr int kNumTags = 50;
        const bool snapshot_10k = sys::getenv_opt("FSUSBLOG_PGBENCH_SNAPSHOT_10K") == "1";
        const bool mixed_summaries = snapshot_10k && sys::getenv_opt("FSUSBLOG_PGBENCH_MIXED_SUMMARIES") == "1";
        const int kNumArticles = snapshot_10k ? 10'000 : 2'000;
        constexpr int kNumComments = 20000;
        const std::int64_t now_ms = unix_ms_now();
        const std::int64_t exp_ms = now_ms + 86'400'000LL;

        std::vector<Uuid> admin_ids(kNumAdmins);
        std::vector<std::array<std::uint8_t, 32>> admin_digests(kNumAdmins);
        std::vector<Uuid> user_ids(kNumUsers);
        std::vector<std::array<std::uint8_t, 32>> user_digests(kNumUsers);

        std::cout << "[Stage 1] Seeding realistic dataset via native PG Wire v3 Binary COPY...\n";
        const std::int64_t seed_t0 = monotonic_ns();
        {
            pg::PgTransaction tx(db, pg::IsolationLevel::ReadCommitted, false);

            // Admin principals + sessions (200 rows so PG 18 planner genuinely uses Index-Only Scans)
            {
                pg::PgBinaryCopyWriter w;
                for (int i = 0; i < kNumAdmins; ++i) {
                    admin_ids[i] = make_deterministic_uuid(0xAA01, static_cast<std::uint64_t>(i + 1));
                    auto uh = make_digest("admin_uh", static_cast<std::uint64_t>(i + 1));
                    w.begin_row(5);
                    w.field_uuid(admin_ids[i]);
                    w.field_text(std::format("admin_{:04d}", i));
                    w.field_bytes(uh);
                    w.field_bool(true);
                    w.field_i64(1);
                }
                auto n = db.copy_in_binary(
                    "COPY public.admin_principal (id, handle, user_handle, enabled, generation) FROM STDIN (FORMAT BINARY)",
                    w.finish());
                require(n == kNumAdmins, "admin_principal Binary COPY row count");
            }
            {
                pg::PgBinaryCopyWriter w;
                for (int i = 0; i < kNumAdmins; ++i) {
                    admin_digests[i] = make_digest("admin_sess", static_cast<std::uint64_t>(i + 1));
                    w.begin_row(4);
                    w.field_bytes(admin_digests[i]);
                    w.field_uuid(admin_ids[i]);
                    w.field_i64(1);
                    write_pg_timestamptz_field(w, exp_ms);
                }
                auto n = db.copy_in_binary(
                    "COPY public.admin_session (digest, principal_id, generation, expires_at) FROM STDIN (FORMAT BINARY)",
                    w.finish());
                require(n == kNumAdmins, "admin_session Binary COPY row count");
            }

            // 5,000 blog_user + passkey_subject + user_session + 2,500 site_session_refresh
            {
                pg::PgBinaryCopyWriter w;
                for (int i = 0; i < kNumUsers; ++i) {
                    user_ids[i] = make_deterministic_uuid(0xBB01, static_cast<std::uint64_t>(i + 1));
                    w.begin_row(4);
                    w.field_uuid(user_ids[i]);
                    w.field_text(std::format("reader_{:05d}", i));
                    w.field_bool(true);
                    w.field_i64(1);
                }
                auto n = db.copy_in_binary(
                    "COPY public.blog_user (id, name, enabled, generation) FROM STDIN (FORMAT BINARY)",
                    w.finish());
                require(n == kNumUsers, "blog_user Binary COPY row count");
            }
            {
                pg::PgBinaryCopyWriter w;
                for (int i = 0; i < kNumUsers; ++i) {
                    auto uh = make_digest("user_uh", static_cast<std::uint64_t>(i + 1));
                    w.begin_row(3);
                    w.field_uuid(user_ids[i]);
                    w.field_i32(i + 1);
                    w.field_bytes(uh);
                }
                auto n = db.copy_in_binary(
                    "COPY public.passkey_subject (user_id, account_id, user_handle) FROM STDIN (FORMAT BINARY)",
                    w.finish());
                require(n == kNumUsers, "passkey_subject Binary COPY row count");
            }
            {
                pg::PgBinaryCopyWriter w;
                for (int i = 0; i < kNumUsers; ++i) {
                    user_digests[i] = make_digest("user_sess", static_cast<std::uint64_t>(i + 1));
                    w.begin_row(4);
                    w.field_bytes(user_digests[i]);
                    w.field_uuid(user_ids[i]);
                    w.field_i64(1);
                    write_pg_timestamptz_field(w, exp_ms);
                }
                auto n = db.copy_in_binary(
                    "COPY public.user_session (digest, user_id, generation, expires_at) FROM STDIN (FORMAT BINARY)",
                    w.finish());
                require(n == kNumUsers, "user_session Binary COPY row count");
            }
            {
                pg::PgBinaryCopyWriter w;
                for (int i = 0; i < kNumUsers / 2; ++i) {
                    auto fam_id = make_deterministic_uuid(0xCC01, static_cast<std::uint64_t>(i + 1));
                    auto rdig = make_digest("refresh_tok", static_cast<std::uint64_t>(i + 1));
                    w.begin_row(7);
                    w.field_uuid(fam_id);
                    w.field_bytes(user_digests[i]);
                    w.field_bytes(rdig);
                    w.field_i64(1);
                    write_pg_timestamptz_field(w, exp_ms);
                    write_pg_timestamptz_field(w, exp_ms + 86'400'000LL);
                    write_pg_timestamptz_field(w, now_ms);
                }
                auto n = db.copy_in_binary(
                    "COPY public.site_session_refresh "
                    "(family_id, access_digest, refresh_digest, generation, idle_expires_at, absolute_expires_at, rotated_at) "
                    "FROM STDIN (FORMAT BINARY)",
                    w.finish());
                require(n == kNumUsers / 2, "site_session_refresh Binary COPY row count");
            }

            // Categories & tags
            {
                pg::PgBinaryCopyWriter w;
                for (int c = 1; c <= kNumCats; ++c) {
                    w.begin_row(3);
                    w.field_i32(c);
                    w.field_text(std::format("Category {:02d}", c));
                    w.field_text(std::format("Systems category #{}", c));
                }
                (void)db.copy_in_binary("COPY public.category (id, name, description) FROM STDIN (FORMAT BINARY)", w.finish());
            }
            {
                pg::PgBinaryCopyWriter w;
                for (int t = 1; t <= kNumTags; ++t) {
                    w.begin_row(3);
                    w.field_i32(t);
                    w.field_text(std::format("tag-{:02d}", t));
                    w.field_text(std::format("Topic tag #{}", t));
                }
                (void)db.copy_in_binary("COPY public.tag (id, name, description) FROM STDIN (FORMAT BINARY)", w.finish());
            }

            // Articles + revisions + publications + taxonomy + rights + views (FKs are DEFERRABLE INITIALLY DEFERRED!)
            {
                pg::PgBinaryCopyWriter wa, wr, wp, wc, wt, wv, wrr, wpr;
                for (int a = 1; a <= kNumArticles; ++a) {
                    const auto& owner = admin_ids[static_cast<std::size_t>(a % kNumAdmins)];
                    const std::int64_t ts = now_ms - static_cast<std::int64_t>(kNumArticles - a) * 60'000LL;
                    const std::string title = std::format("PostgreSQL 18 Internals Deep Dive #{}{}", a,
                        snapshot_10k && a == 1 ? " tombstonefixtureterm" : "");
                    std::string body = std::format(
                        "## Article #{}\n\nVanilla PostgreSQL 18 Index-Only Scans, Partial Indexes, HOT updates, and PG v3 Pipeline Mode.\n",
                        a);
                    if (snapshot_10k) {
                        for (int paragraph = 1; paragraph <= 20; ++paragraph) {
                            body += std::format(
                                "\nParagraph {} of article {}: indexing, snapshot isolation, and repeatable reads in PostgreSQL.\n",
                                paragraph, a);
                        }
                    }
                    if (mixed_summaries && a == 2) body = "~~~\nOnly an unterminated fenced block.";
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
                    if (mixed_summaries && a % 2 == 0) wr.field_null();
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
                    wc.field_i32(1 + (a % kNumCats));

                    for (int k = 0; k < 3; ++k) {
                        wt.begin_row(3);
                        wt.field_i32(a);
                        wt.field_i64(1);
                        wt.field_i32(1 + ((a + k * 7) % kNumTags));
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

            // 20,000 comments across 200 articles (100 comments/article: 60% approved roots, 35% approved replies, 5% pending moderation)
            const std::int64_t c_t0 = monotonic_ns();
            {
                pg::PgBinaryCopyWriter wcom, wown;
                for (int i = 1; i <= kNumComments; ++i) {
                    const int art_id = 1 + ((i - 1) % 200);
                    const int slot_in_art = (i - 1) / 200; // 0..99
                    const bool is_root = (slot_in_art < 60);
                    const std::int64_t cid = static_cast<std::int64_t>(i);
                    const std::int64_t parent_id = is_root ? 0 : static_cast<std::int64_t>((slot_in_art % 50) * 200 + art_id);
                    const std::int64_t root_id = is_root ? cid : parent_id;
                    const std::int16_t mod_status = (i % 20 == 0) ? 0 : 1; // 5% pending moderation, 95% approved
                    const std::int64_t ts = now_ms - static_cast<std::int64_t>(kNumComments - i) * 1000LL;

                    wcom.begin_row(14);
                    wcom.field_i32(art_id);
                    wcom.field_i64(cid);
                    if (is_root) wcom.field_null(); else wcom.field_i64(parent_id);
                    wcom.field_i64(root_id);
                    if (is_root) wcom.field_null(); else wcom.field_i32(0);
                    if (is_root) wcom.field_null(); else wcom.field_i64(parent_id);
                    wcom.field_i32(is_root ? 0 : 1);
                    // smallint is 2 bytes BE in PG binary COPY — write via raw helper? Wait: PgBinaryCopyWriter has field_i32/i64!
                    // Let's write 2-byte smallint via field_bytes!
                    std::uint8_t s2[2];
                    write_i16_be(s2, mod_status);
                    wcom.field_bytes(s2);
                    wcom.field_bool(false);
                    wcom.field_text(std::format("Benchmark comment #{} on article {}", i, art_id));
                    write_i16_be(s2, 1);
                    wcom.field_bytes(s2);
                    wcom.field_text(std::format("reader_{:05d}", i % kNumUsers));
                    wcom.field_text("zh-CN");
                    write_pg_timestamptz_field(wcom, ts);

                    if (i <= 10000) {
                        wown.begin_row(3);
                        wown.field_i32(art_id);
                        wown.field_i64(cid);
                        wown.field_uuid(user_ids[static_cast<std::size_t>(i % kNumUsers)]);
                    }
                }
                auto nc = db.copy_in_binary(
                    "COPY public.comment (article_id, id, parent_id, root_id, parent_depth, reply_to_id, depth, "
                    "moderation_status, deleted, body, author_mode, display_name, display_language, created_at) "
                    "FROM STDIN (FORMAT BINARY)", wcom.finish());
                require(nc == kNumComments, "comment Binary COPY row count");
                auto no = db.copy_in_binary(
                    "COPY public.comment_account_owner (article_id, comment_id, user_id) FROM STDIN (FORMAT BINARY)",
                    wown.finish());
                require(no == 10000, "comment_account_owner Binary COPY row count");
            }
            const double copy_ms = static_cast<double>(monotonic_ns() - c_t0) / 1e6;
            tx.commit();
            const double seed_ms = static_cast<double>(monotonic_ns() - seed_t0) / 1e6;
            std::cout << std::format(
                "  Seeded 5K users/sessions + 200 admins + {} published articles ({} tag links, {} rights) + 20K comments in {:.1f} ms\n"
                "  Binary COPY (30,000 comment+owner rows) throughput: {:.0f} rows/sec ({:.1f} ms)\n\n",
                kNumArticles, kNumArticles * 3, kNumArticles, seed_ms, 30000.0 / (copy_ms / 1000.0), copy_ms);
        }

        // Update visibility maps + planner statistics (essential for PG 18 Heap Fetches: 0 Index-Only Scans!)
        db.execute_batch_sql("VACUUM ANALYZE");

        // =====================================================================
        // 3. EXPLAIN (ANALYZE, BUFFERS) Proof on Real Vanilla PostgreSQL 18
        // =====================================================================
        std::cout << "[Stage 2] Verifying REAL PostgreSQL 18 EXPLAIN (ANALYZE, BUFFERS) Execution Plans...\n";

        auto check_plan = [&](std::string_view label,
                              std::string_view sql,
                              std::span<const pg::PgParam> params,
                              std::span<const std::string_view> must_contain,
                              std::span<const std::string_view> must_not_contain = {}) {
            std::string plan = explain_analyze(db, sql, params);
            // Print condensed key lines (Scan / Execution Time / Heap Fetches)
            std::cout << "  --- " << label << " ---\n";
            std::size_t pos = 0;
            while (pos < plan.size()) {
                auto nl = plan.find('\n', pos);
                std::string_view line = (nl == std::string::npos) ? std::string_view(plan).substr(pos)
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
            "SELECT u.id, u.name, u.generation, s.expires_at, COALESCE(ps.account_id, 0), s.totp_verified_at, "
            "       sr.family_id, sr.idle_expires_at "
            "FROM public.user_session s "
            "JOIN public.blog_user u ON u.id = s.user_id "
            "LEFT JOIN public.passkey_subject ps ON ps.user_id = u.id "
            "LEFT JOIN public.site_session_refresh sr ON sr.access_digest = s.digest AND sr.idle_expires_at > pg_catalog.clock_timestamp() "
            "WHERE s.digest = $1 AND u.enabled AND s.generation = u.generation "
            "  AND s.expires_at > pg_catalog.clock_timestamp()";
        {
            std::array<pg::PgParam, 1> p = {pg::PgParam::bytea(user_digests[42])};
            std::array<std::string_view, 5> want = {
                "Index Only Scan using user_session_auth_cover",
                "Index Only Scan using blog_user_auth_cover",
                "Index Only Scan using passkey_subject_account_cover",
                "Index Only Scan using site_session_refresh_access_cover",
                "Heap Fetches: 0",
            };
            std::array<std::string_view, 1> forbid = {"Seq Scan"};
            check_plan("1. Reader Auth 4-Table Covering Index-Only Join", kReaderAuthSql, p, want, forbid);
        }

        const std::string kAdminAuthSql =
            "SELECT ap.id, ap.handle, ap.generation, s.expires_at "
            "FROM public.admin_session s "
            "JOIN public.admin_principal ap ON ap.id = s.principal_id "
            "WHERE s.digest = $1 AND ap.enabled AND s.generation = ap.generation "
            "  AND s.expires_at > pg_catalog.clock_timestamp()";
        {
            std::array<pg::PgParam, 1> p = {pg::PgParam::bytea(admin_digests[7])};
            std::array<std::string_view, 3> want = {
                "Index Only Scan using admin_session_auth_cover",
                "Index Only Scan using admin_principal_auth_cover",
                "Heap Fetches: 0",
            };
            std::array<std::string_view, 1> forbid = {"Seq Scan"};
            check_plan("2. Admin Auth 2-Table Covering Index-Only Join", kAdminAuthSql, p, want, forbid);
        }

        {
            std::array<pg::PgParam, 1> p = {pg::PgParam::i32(1)};
            std::array<std::string_view, 1> want = {"comment_public_roots"};
            std::array<std::string_view, 1> forbid = {"Seq Scan"};
            check_plan(
                "3. Public Root Comments Partial Index Pagination",
                "SELECT id, body, display_name, created_at FROM public.comment "
                "WHERE article_id = $1 AND parent_id IS NULL AND moderation_status = 1 "
                "ORDER BY id DESC LIMIT 20",
                p, want, forbid);
        }

        {
            std::array<std::string_view, 1> want = {"comment_pending_moderation"};
            std::array<std::string_view, 1> forbid = {"Seq Scan"};
            check_plan(
                "4. Admin Pending Moderation Partial Index Queue (5% of 20K rows)",
                "SELECT article_id, id, body, created_at FROM public.comment "
                "WHERE moderation_status = 0 AND NOT deleted ORDER BY created_at DESC, id DESC LIMIT 20",
                {}, want, forbid);
        }

        {
            std::array<pg::PgParam, 1> p = {pg::PgParam::i64(12345)};
            std::array<std::string_view, 2> want = {"Index Only Scan using comment_by_id", "Heap Fetches: 0"};
            std::array<std::string_view, 1> forbid = {"Seq Scan"};
            check_plan(
                "5. Comment Lookup By ID Alone (Covering Index-Only Scan)",
                "SELECT article_id, moderation_status, deleted FROM public.comment WHERE id = $1",
                p, want, forbid);
        }

        {
            std::array<pg::PgParam, 1> p = {pg::PgParam::uuid(user_ids[10])};
            std::array<std::string_view, 2> want = {"Index Only Scan using comment_account_owner_user", "Heap Fetches: 0"};
            std::array<std::string_view, 1> forbid = {"Seq Scan"};
            check_plan(
                "6. User Owned Comments Lookup (Covering Index-Only Scan)",
                "SELECT comment_id, article_id FROM public.comment_account_owner WHERE user_id = $1 ORDER BY comment_id DESC LIMIT 20",
                p, want, forbid);
        }

        {
            std::array<pg::PgParam, 1> p = {pg::PgParam::uuid(admin_ids[1])};
            std::array<std::string_view, 2> want = {"Index Only Scan using article_owner_updated", "Heap Fetches: 0"};
            std::array<std::string_view, 1> forbid = {"Seq Scan"};
            check_plan(
                "7. Author Article Listing (Covering Index-Only Scan)",
                "SELECT id, revision, published_revision, deleted, created_at FROM public.article "
                "WHERE owner_id = $1 ORDER BY updated_at DESC, id DESC LIMIT 20",
                p, want, forbid);
        }

        std::cout << "  [PASS] All 7 EXPLAIN (ANALYZE, BUFFERS) plans verified: 0 Seq Scans, 100% Covering/Partial Index Scans!\n\n";

        // =====================================================================
        // 4. Real Latency & Throughput Benchmarks on Vanilla PostgreSQL 18
        // =====================================================================
        std::cout << "[Stage 3] Running Real Vanilla PostgreSQL 18 Latency & Throughput Benchmarks...\n";
        volatile std::uint64_t sink = 0;

        // Bench 1: Prepared Binary 4-Table Index-Only Auth Join (Single Conn, 3,000 queries)
        {
            // Warm prepared plan
            {
                std::array<pg::PgParam, 1> wp = {pg::PgParam::bytea(user_digests[0])};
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
                std::array<pg::PgParam, 1> p = {pg::PgParam::bytea(user_digests[static_cast<std::size_t>(i % kNumUsers)])};
                const std::int64_t q0 = monotonic_ns();
                (void)db.query_each(kReaderAuthSql, p, [&](const pg::PgRowView& rv) {
                    found_cnt += static_cast<std::uint64_t>(rv.as_i32(4));
                });
                lats.push_back(static_cast<double>(monotonic_ns() - q0) / 1000.0);
            }
            const double wall_s = static_cast<double>(monotonic_ns() - t0) / 1e9;
            sink ^= found_cnt;
            auto st = summarize(lats, wall_s, kN);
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
                    std::array<pg::PgParam, 1> p = {pg::PgParam::bytea(user_digests[static_cast<std::size_t>((r * kBatch + k) % kNumUsers)])};
                    (void)db.query_each(kReaderAuthSql, p, [&seq_acc](const pg::PgRowView& rv) {
                        seq_acc += static_cast<std::uint64_t>(rv.as_i32(4));
                    });
                }
                seq_lats.push_back(static_cast<double>(monotonic_ns() - q0) / 1000.0);
            }
            const double seq_s = static_cast<double>(monotonic_ns() - st0) / 1e9;
            auto st_seq = summarize(seq_lats, seq_s, kRounds * kBatch);

            std::uint64_t pipe_acc = 0;
            const std::int64_t pt0 = monotonic_ns();
            for (int r = 0; r < kRounds; ++r) {
                std::array<std::array<pg::PgParam, 1>, kBatch> p_storage{};
                std::array<pg::PgPipelineItem, kBatch> items{};
                for (int k = 0; k < kBatch; ++k) {
                    p_storage[k] = {pg::PgParam::bytea(user_digests[static_cast<std::size_t>((r * kBatch + k) % kNumUsers)])};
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
            auto st_pipe = summarize(pipe_lats, pipe_s, kRounds * kBatch);
            require(seq_acc == pipe_acc && seq_acc > 0, "Pipeline and Sequential must produce exact identical query checksum");
            sink ^= pipe_acc;
            std::cout << std::format(
                "  [2] 8-Query Batch Sequential (8 RTTs)      : {:8.0f} QPS | batch P50={:5.1f}us P99={:6.1f}us\n"
                "  [2] 8-Query PG v3 Pipeline   (1 RTT)       : {:8.0f} QPS | batch P50={:5.1f}us P99={:6.1f}us | Speedup={:.2f}x\n",
                st_seq.qps, st_seq.p50_us, st_seq.p99_us,
                st_pipe.qps, st_pipe.p50_us, st_pipe.p99_us,
                st_pipe.qps / std::max(1.0, st_seq.qps));
        }

        // Bench 3: Zero-Copy Streaming `query_each` (64K RX + PgRowView) vs Materialized `query()` (`PgResult`)
        {
            const std::string kBulkSql =
                "SELECT ap.article_id, ap.revision, ap.publication_id, ar.title, ar.body, a.created_at, a.updated_at "
                "FROM public.article_publication ap "
                "JOIN public.article a ON a.id = ap.article_id "
                "JOIN public.article_revision ar ON ar.article_id = ap.article_id AND ar.revision = ap.revision "
                "WHERE NOT a.deleted ORDER BY a.created_at DESC, a.id DESC";
            // Warm cache
            (void)db.query_each(kBulkSql, {}, [](const pg::PgRowView&) {});

            constexpr int kIters = 21;
            std::vector<double> mat_samples, zc_samples;
            mat_samples.reserve(kIters);
            zc_samples.reserve(kIters);
            std::uint64_t mat_sum = 0;
            std::uint64_t zc_sum = 0;
            // Interleave materialized PgResult and zero-copy PgRowView runs so OS/background jitter never biases either side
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
                mat_ms, kNumArticles / (mat_ms / 1000.0),
                zc_ms, kNumArticles / (zc_ms / 1000.0),
                mat_ms / std::max(1e-6, zc_ms));
        }

        // Bench 4: copy_revision_metadata 6-Statement Pipeline (1 RTT) vs 6 Sequential Executes (6 RTTs)
        {
            constexpr int kRounds = 150;
            std::array<pg::PgParam, 3> p = {pg::PgParam::i32(1), pg::PgParam::i64(1), pg::PgParam::i64(2)};
            std::array<std::string_view, 6> sqls = {
                "UPDATE public.article_revision dst SET author_summary = src.author_summary FROM public.article_revision src WHERE src.article_id = $1 AND src.revision = $2 AND dst.article_id = $1 AND dst.revision = $3",
                "INSERT INTO public.article_revision_category (article_id, revision, category_id) SELECT $1, $3, category_id FROM public.article_revision_category WHERE article_id = $1 AND revision = $2",
                "INSERT INTO public.article_revision_tag (article_id, revision, tag_id) SELECT $1, $3, tag_id FROM public.article_revision_tag WHERE article_id = $1 AND revision = $2",
                "INSERT INTO public.article_revision_rights (article_id, revision, enabled, license_type, copyright_holder, copyright_year, rights_statement, attribution_template, copy_policy, max_excerpt_chars, allow_code_copy, show_public_badge, proof_binding_enabled) SELECT $1, $3, enabled, license_type, copyright_holder, copyright_year, rights_statement, attribution_template, copy_policy, max_excerpt_chars, allow_code_copy, show_public_badge, proof_binding_enabled FROM public.article_revision_rights WHERE article_id = $1 AND revision = $2",
                "INSERT INTO public.article_revision_media (article_id, revision, asset_id) SELECT $1, $3, asset_id FROM public.article_revision_media WHERE article_id = $1 AND revision = $2",
                "INSERT INTO public.article_revision_cover (article_id, revision, asset_id) SELECT $1, $3, asset_id FROM public.article_revision_cover WHERE article_id = $1 AND revision = $2",
            };

            auto run_copy_round = [&](bool use_pipeline) -> double {
                pg::PgTransaction tx(db, pg::IsolationLevel::ReadCommitted, false);
                db.execute("INSERT INTO public.article_revision (article_id, revision, title, body, happened_at) VALUES (1, 2, 't', 'b', now())");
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
            // Warm
            (void)run_copy_round(false);
            (void)run_copy_round(true);

            std::vector<double> seq_us, pipe_us;
            seq_us.reserve(kRounds);
            pipe_us.reserve(kRounds);
            double seq_sum = 0.0, pipe_sum = 0.0;
            for (int r = 0; r < kRounds; ++r) { double u = run_copy_round(false); seq_us.push_back(u); seq_sum += u; }
            for (int r = 0; r < kRounds; ++r) { double u = run_copy_round(true); pipe_us.push_back(u); pipe_sum += u; }
            auto ss = summarize(seq_us, seq_sum / 1e6, kRounds);
            auto sp = summarize(pipe_us, pipe_sum / 1e6, kRounds);
            std::cout << std::format(
                "  [4] copy_revision_metadata 6x Sequential   : P50={:5.1f}us P99={:6.1f}us\n"
                "  [4] copy_revision_metadata 1-RTT Pipeline  : P50={:5.1f}us P99={:6.1f}us | Speedup={:.2f}x\n",
                ss.p50_us, ss.p99_us, sp.p50_us, sp.p99_us, ss.p50_us / std::max(1e-6, sp.p50_us));
        }

        // Bench 5: Real InstanceLease Protected Transaction + Publications::rebuild_from_db() over the seeded corpus
        {
            pg::InstanceLease lease(cfg);
            auto rep = lease.start();
            require(rep.ok, "InstanceLease::start schema verification must succeed");

            // Protected tx latency (300 txns with pipelined 1-RTT BEGIN+lock+ownership)
            constexpr int kTx = 300;
            std::vector<double> tx_us;
            tx_us.reserve(kTx);
            const std::int64_t tt0 = monotonic_ns();
            for (int i = 0; i < kTx; ++i) {
                const std::int64_t q0 = monotonic_ns();
                lease.run_protected_on(db, [&](pg::PgConnection& c) {
                    std::array<pg::PgParam, 1> p = {pg::PgParam::i32(1 + (i % kNumArticles))};
                    (void)c.execute("UPDATE public.article_read_total SET views = views + 1 WHERE article_id = $1", p);
                });
                tx_us.push_back(static_cast<double>(monotonic_ns() - q0) / 1000.0);
            }
            const double tx_s = static_cast<double>(monotonic_ns() - tt0) / 1e9;
            auto st_tx = summarize(tx_us, tx_s, kTx);
            std::cout << std::format(
                "  [5] InstanceLease Protected Tx (1-RTT BGN) : {:8.0f} TPS | P50={:5.1f}us P99={:6.1f}us (ACID sync_commit=on)\n",
                st_tx.qps, st_tx.p50_us, st_tx.p99_us);

            // Real Publications::rebuild_from_db over the seeded articles, tags, and rights
            server::SiteCapabilities caps{};
            caps.db_connection_string = conn_str;
            caps.public_origin = "http://127.0.0.1:5080";
            caps.public_scheme = "http";
            caps.public_authority = "127.0.0.1:5080";
            caps.local_search_corpus = true;
            caps.wide_search_corpus = false;

            pg::PgPool snapshot_pool(cfg, 1);
            snapshot_pool.prewarm(1);
            server::Publications pubs(caps, lease);
            const bool probe_media = sys::getenv_opt("FSUSBLOG_PGBENCH_PROBE_PUBLIC_MEDIA") == "1";
            if (probe_media) seed_public_media_projection(db);
            const std::int64_t r0 = monotonic_ns();
            auto snap1 = pubs.rebuild_from_db(snapshot_pool, pg::DbClass::PublicRead);
            const double cold_rebuild_ms = static_cast<double>(monotonic_ns() - r0) / 1e6;
            require(snap1 && snap1->articles.size() == static_cast<std::size_t>(kNumArticles) &&
                    snap1->body_rows_read == static_cast<std::size_t>(kNumArticles) && snap1->body_bytes_read > 0,
                    "Cold rebuild_from_db loads every article body");

            const std::int64_t r1 = monotonic_ns();
            auto snap2 = pubs.rebuild_from_db(snapshot_pool, pg::DbClass::PublicRead);
            const double warm_rebuild_ms = static_cast<double>(monotonic_ns() - r1) / 1e6;
            require(snap2 && snap2->articles.size() == static_cast<std::size_t>(kNumArticles) &&
                    snap2->body_rows_read == 0, "Unchanged warm rebuild retains every article without reading bodies");
            std::cout << std::format(
                "  [6] Publications::rebuild_from_db ({} art) : cold={:6.1f} ms | warm incremental (pipelined zero-copy)={:5.1f} ms\n",
                kNumArticles, cold_rebuild_ms, warm_rebuild_ms);
            if (probe_media) probe_public_media_projection(db, snapshot_pool, lease, caps, pubs);
            const auto snapshot_lease_us = snapshot_pool.p99_lease_us(pg::DbClass::PublicRead);
            require(snapshot_lease_us > 0, "Snapshot read lease must be returned");
            std::cout << std::format("  [6b] PG connection lease (two snapshot rebuilds, max)={:.2f} ms\n",
                                    static_cast<double>(snapshot_lease_us) / 1000.0);
            if (sys::getenv_opt("FSUSBLOG_PGBENCH_PROBE_SNAPSHOT_LEASE") == "1") {
                pg::PgPool one_slot(cfg, 1);
                one_slot.prewarm(1);
                server::Publications concurrent_pubs(caps, lease);
                auto previous = std::make_shared<server::PublicSnapshot>();
                previous->generation = -1; // Identifiable previous snapshot with no artifacts to reuse.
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

                // A lease latency sample appears when the sole connection is returned.
                while (!finished.load(std::memory_order_acquire) &&
                       one_slot.p99_lease_us(pg::DbClass::PublicRead) == 0) {
                    std::this_thread::sleep_for(std::chrono::microseconds(50));
                }
                const auto read_hold_us = one_slot.p99_lease_us(pg::DbClass::PublicRead);
                bool read_before_publication = false;
                {
                    auto conn = one_slot.acquire(pg::DbClass::AuthSession);
                    auto one = conn->scalar("SELECT 1::int4");
                    require(one && one->as_i32() == 1, "Independent query reuses the one-slot pool");
                    read_before_publication = concurrent_pubs.current().get() == previous.get();
                }
                builder.join();
                if (build_error) std::rethrow_exception(build_error);
                const auto completed = concurrent_pubs.current();
                require(completed && completed.get() != previous.get() && completed->articles.size() == static_cast<std::size_t>(kNumArticles) &&
                        completed->prewarmed_articles.size() == server::PublicSnapshot::kArticlePrewarmLimit &&
                        completed->search_engine.build_stats().total_docs == static_cast<std::size_t>(kNumArticles),
                        "Publish one complete candidate while previous readers keep their snapshot");
                std::cout << std::format(
                    "  [6c] One-slot probe: read lease={:.2f} ms | independent query before publication={}\n",
                    static_cast<double>(read_hold_us) / 1000.0, read_before_publication);
            }
            if (sys::getenv_opt("FSUSBLOG_PGBENCH_PROBE_BACKGROUND_REFRESH") == "1") {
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
                auto published = queued.current();
                require(published && published.get() != previous.get() &&
                        published->articles.size() == static_cast<std::size_t>(kNumArticles) &&
                        published->search_engine.build_stats().total_docs == static_cast<std::size_t>(kNumArticles),
                        "Background worker alone must publish a complete snapshot");
                std::cout << "  [6d] 16 background refresh requests returned while the sole DB slot was held; "
                             "worker published a complete snapshot after release.\n";
            }
            if (sys::getenv_opt("FSUSBLOG_PGBENCH_COMPARE_PREWARM") == "1") {
                std::array<std::vector<double>, 2> samples;
                // The reference belongs to pubs, which outlives all the short-lived candidates.
                const auto& reference = snap1;
                for (std::size_t round = 0; round < 3; ++round) {
                    for (std::size_t offset = 0; offset < 2; ++offset) {
                        const auto mode = (round + offset) % 2;
                        caps.snapshot_prewarm_workers = mode == 0 ? 1 : 4;
                        server::Publications candidate(caps, lease);
                        const auto start = monotonic_ns();
                        auto result = candidate.rebuild_from_db(snapshot_pool, pg::DbClass::PublicRead);
                        samples[mode].push_back(static_cast<double>(monotonic_ns() - start) / 1e6);
                        require(result && result->articles.size() == static_cast<std::size_t>(kNumArticles) &&
                            result->prewarmed_articles.size() == server::PublicSnapshot::kArticlePrewarmLimit,
                            "Both worker modes must build the full expected prewarm set");
                        require(reference->generation == result->generation, "Prewarm snapshot generation parity");
                        for (const auto& [id, expected] : reference->prewarmed_articles) {
                            const auto actual = result->prewarmed_articles.find(id);
                            require(actual != result->prewarmed_articles.end() && expected && actual->second &&
                                expected->has_cover == actual->second->has_cover &&
                                expected->fingerprint == actual->second->fingerprint &&
                                expected->detail_aeds == actual->second->detail_aeds &&
                                expected->detail_aeds_gzip == actual->second->detail_aeds_gzip &&
                                expected->page_html == actual->second->page_html &&
                                expected->page_html_gzip == actual->second->page_html_gzip,
                                "Serial and parallel prewarm artifacts must be byte-identical");
                        }
                    }
                }
                for (auto& timings : samples) std::sort(timings.begin(), timings.end());
                std::cout << std::format(
                    "  [6a] Cold snapshot prewarm (3 paired rebuilds, 1200 artifact sets byte-identical): "
                    "1 worker median={:.2f} ms | 4 workers median={:.2f} ms | speedup={:.2f}x\n",
                    samples[0][1], samples[1][1], samples[0][1] / samples[1][1]);
            }
            if (sys::getenv_opt("FSUSBLOG_PGBENCH_PROBE_AUDIT_ORDER") == "1") {
                pg::PgPool audit_pool(cfg, 2);
                audit_pool.prewarm(2);
                server::InboxStreamHub hub;
                server::ServerRuntimeContext runtime{
                    .capabilities = caps, .lease = lease, .pool = audit_pool, .publications = pubs, .inbox_hub = hub
                };
                std::latch first_written(1);
                std::binary_semaphore commit_first(0);
                std::exception_ptr first_error;
                std::jthread first([&] {
                    try {
                        auto conn = audit_pool.acquire(pg::DbClass::Mutation);
                        lease.run_protected_on(conn.get(), [&](pg::PgConnection& tx) {
                            server::record_v1_audit_event(runtime, &tx, "admin", "fixture", "admin", "fixture.audit", "test", "first", "ok");
                            first_written.count_down();
                            commit_first.acquire();
                        });
                    } catch (...) {
                        first_error = std::current_exception();
                        if (!first_written.try_wait()) first_written.count_down();
                    }
                });
                first_written.wait();
                std::jthread second([&] {
                    server::record_v1_audit_event(runtime, nullptr, "admin", "fixture", "admin", "fixture.audit", "test", "second", "ok");
                });
                bool saw_transaction_wait = false;
                const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
                try {
                    while (std::chrono::steady_clock::now() < deadline) {
                        auto wait = db.scalar(
                            "SELECT EXISTS (SELECT 1 FROM pg_catalog.pg_stat_activity WHERE wait_event = 'advisory' "
                            "AND query LIKE 'SELECT pg_catalog.pg_advisory_xact_lock(%')");
                        if (wait && wait->as_bool()) {
                            saw_transaction_wait = true;
                            break;
                        }
                        std::this_thread::sleep_for(std::chrono::milliseconds(5));
                    }
                } catch (...) {
                    commit_first.release();
                    throw;
                }
                commit_first.release();
                first.join();
                second.join();
                if (first_error) std::rethrow_exception(first_error);
                require(saw_transaction_wait, "Second audit append must wait for first transaction, not only for the helper call");

                struct SimulatedRollback {};
                try {
                    auto conn = audit_pool.acquire(pg::DbClass::Mutation);
                    lease.run_protected_on(conn.get(), [&](pg::PgConnection& tx) {
                        server::record_v1_audit_event(runtime, &tx, "admin", "fixture", "admin", "fixture.audit", "test", "rollback", "ok");
                        throw SimulatedRollback{};
                    });
                } catch (const SimulatedRollback&) {}
                server::record_v1_audit_event(runtime, nullptr, "admin", "fixture", "admin", "fixture.audit", "test", "last", "ok");
                const auto audit = db.query(
                    "SELECT target_id, prev_sha256, entry_sha256 FROM public.v1_audit_log WHERE action='fixture.audit' ORDER BY seq");
                require(audit.rows.size() == 3 && audit.rows[0][0].as_str() == "first" &&
                        audit.rows[1][0].as_str() == "second" && audit.rows[2][0].as_str() == "last" &&
                        audit.rows[1][1].as_bytes() == audit.rows[0][2].as_bytes() &&
                        audit.rows[2][1].as_bytes() == audit.rows[1][2].as_bytes(),
                        "Audit chain links commit order, skips rolled-back entry and accepts subsequent writes");
                std::cout << "  [6e] Audit transactions serialized through commit; rollback left the next hash link intact.\n";
            }
            if (sys::getenv_opt("FSUSBLOG_PGBENCH_PROBE_HOT_REFRESH") == "1") {
                constexpr std::int32_t first_id = 1;
                constexpr std::int32_t views = 9'000'000;
                {
                    const std::array p = {pg::PgParam::i32(first_id), pg::PgParam::i32(views)};
                    (void)db.execute("UPDATE public.article_read_total SET views=$2 WHERE article_id=$1", p);
                }
                const auto before = pubs.current();
                require(before && before->article_index_by_id.contains(first_id), "Known hot article exists in snapshot");
                auto expected = before->articles[before->article_index_by_id.at(first_id)];
                expected.views = views;
                const std::array<const contracts::PublishedArticleRecord*, 1> first_rank = {&expected};
                const auto frame = contracts::encode_article_hot_frame_ptrs(before->generation, first_rank);
                pubs.refresh_hot_articles_from_db(snapshot_pool, pg::DbClass::Background);
                const auto hot = pubs.current_hot();
                require(hot && hot->bound_snapshot.lock().get() == before.get() &&
                        hot->frames_by_size.size() > 1 && hot->frames_by_size[1].raw == frame &&
                        snapshot_pool.p99_lease_us(pg::DbClass::Background) > 0,
                        "Hot refresh on a one-slot pool returns its lease and preserves ranking and exact bytes");
                std::cout << "  [6f] Hot refresh returned the sole DB lease and encoded the updated top article byte-for-byte.\n";
            }
            if (sys::getenv_opt("FSUSBLOG_PGBENCH_PROBE_COLD_FORMAT") == "1") {
                const auto& src = snap1->articles.front();
                const auto warm = snap1->prewarmed_articles.at(src.id);
                server::PublicSnapshot cold;
                cold.generation = snap1->generation;
                cold.seo = snap1->seo;
                cold.base_url = snap1->base_url;
                cold.web_template_html = snap1->web_template_html;
                cold.appearance_active = snap1->appearance_active;
                cold.articles_with_published_media = snap1->articles_with_published_media;
                cold.articles.push_back(src);
                cold.articles.front().body_html.clear();
                cold.article_index_by_id.emplace(src.id, 0);
                cold.cold_article_cache = std::make_unique<server::ColdArticleCache>();
                using Format = server::ArticleArtifactFormat;
                const auto aeds = cold.resolve_article_artifact(src.id, Format::Aeds);
                require(aeds && aeds->detail_aeds == warm->detail_aeds && aeds->detail_aeds_gzip == warm->detail_aeds_gzip &&
                        aeds->page_html.empty() && aeds->page_html_gzip.empty() && aeds->has_cover == warm->has_cover &&
                        !cold.try_resolve_article_artifact_nonblocking(src.id, Format::Html),
                        "Cold AEDS matches prewarm bytes without doing HTML work");
                const auto html = cold.resolve_article_artifact(src.id, Format::Html);
                require(html && html->page_html == warm->page_html && html->page_html_gzip == warm->page_html_gzip &&
                        html->detail_aeds.empty() && html->detail_aeds_gzip.empty() &&
                        cold.try_resolve_article_artifact_nonblocking(src.id, Format::Aeds) == aeds,
                        "Cold HTML matches prewarm bytes without doing AEDS work or displacing the cached AEDS");
                std::cout << "  [6g] Format-specific cold HTML/AEDS matched prewarmed content and gzip byte-for-byte.\n";
            }
            if (snapshot_10k || sys::getenv_opt("FSUSBLOG_PGBENCH_PROBE_SNAPSHOT_READ") == "1") {
                probe_snapshot_read_baseline(db, cfg, pubs, caps, lease, mixed_summaries);
            }
            lease.stop();
        }

        // Bench 6: 8-Thread Concurrent PgPool Sustained Throughput (8 x 1,000 = 8,000 4-Table Index-Only Queries!)
        {
            constexpr int kThreads = 8;
            constexpr int kPerThread = 1000;
            pg::PgPool pool(cfg, 16);
            pool.prewarm(kThreads);

            std::vector<std::vector<double>> per_t(kThreads);
            std::atomic<std::size_t> ok{0}, errs{0};
            std::atomic<std::uint64_t> checksum{0};

            // Warm prepared statements on all 8 pooled connections
            {
                std::vector<std::jthread> warmers;
                for (int t = 0; t < kThreads; ++t) {
                    warmers.emplace_back([&]() {
                        auto c = pool.acquire(pg::DbClass::AuthSession);
                        std::array<pg::PgParam, 1> wp = {pg::PgParam::bytea(user_digests[0])};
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
                                std::array<pg::PgParam, 1> p = {
                                    pg::PgParam::bytea(user_digests[static_cast<std::size_t>((t * 503 + i) % kNumUsers)])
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
            auto st = summarize(all_lats, wall_s, ok.load());
            sink ^= checksum.load();
            require(ok.load() == kThreads * kPerThread && errs.load() == 0,
                    "8-thread PgPool benchmark must succeed 100% (0 errors)");
            std::cout << std::format(
                "  [7] 8-Thread PgPool 4-Table Index-Only QPS : {:8.0f} QPS | ok={}/{} err={} | P50={:5.1f}us P95={:5.1f}us P99={:6.1f}us\n",
                st.qps, ok.load(), kThreads * kPerThread, errs.load(), st.p50_us, st.p95_us, st.p99_us);
        }

        // Bench 7: 8-Thread Pipelined PgPool Sustained Throughput (8 threads x 200 batches x 8 queries = 12,800 real PG18 4-table queries!)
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
                                    ps[k] = {pg::PgParam::bytea(user_digests[static_cast<std::size_t>((t * 997 + b * kBatchSz + k) % kNumUsers)])};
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
            auto st = summarize(all_lats, wall_s, ok_q.load());
            sink ^= checksum.load();
            require(ok_q.load() == kThreads * kBatches * kBatchSz && errs.load() == 0,
                    "8-thread Pipelined PgPool benchmark must succeed 100% (0 errors)");
            std::cout << std::format(
                "  [8] 8-Thread Pipelined 4-Table Index-Only  : {:8.0f} QPS | ok={}/{} err={} | batch-8 P50={:5.1f}us P99={:6.1f}us\n",
                st.qps, ok_q.load(), kThreads * kBatches * kBatchSz, errs.load(), st.p50_us, st.p99_us);
        }

        if (sink == 0xDEAD'BEEF'CAFE'BABEULL) std::cout << "";
        std::cout << "\nALL VANILLA POSTGRESQL 18 EXPLAIN & PERFORMANCE PROOFS PASSED!\n";
        return 0;
    } catch (const std::exception& ex) {
        std::cerr << "[PG18-BENCH FATAL] " << ex.what() << "\n";
        return 1;
    }
}
