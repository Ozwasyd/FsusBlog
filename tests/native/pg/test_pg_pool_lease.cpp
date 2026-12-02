import std;
import fsus.types;
import fsus.sys;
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

const fsus::test::Registrar reg_pool_wait{"pg", "pool_wait_worker_contention", fsus::test::Tier::Full, test_pg_pool_wait_worker_contention};
const fsus::test::Registrar reg_pool_async{"pg", "pool_async_wait_and_cancel", fsus::test::Tier::Full, test_pg_pool_async_wait_and_cancel};
const fsus::test::Registrar reg_snap_lease{"pg", "snapshot_lease_release", fsus::test::Tier::Full, test_pg_snapshot_lease_release};
const fsus::test::Registrar reg_bg_refresh{"pg", "background_refresh_coalesce", fsus::test::Tier::Full, test_pg_background_refresh_coalesce};

} // namespace
