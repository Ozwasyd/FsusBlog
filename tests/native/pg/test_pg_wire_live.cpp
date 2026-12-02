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

const fsus::test::Registrar reg_arr{"pg", "int4_array_pipeline", fsus::test::Tier::Fast, test_pg_int4_array_pipeline};
const fsus::test::Registrar reg_gucs{"pg", "vanilla_gucs_and_extensions", fsus::test::Tier::Fast, test_pg_vanilla_gucs_and_extensions};
const fsus::test::Registrar reg_step{"pg", "stepped_query", fsus::test::Tier::Full, test_pg_stepped_query};
const fsus::test::Registrar reg_sched{"pg", "query_scheduler", fsus::test::Tier::Full, test_pg_query_scheduler};
const fsus::test::Registrar reg_duplex{"pg", "pipeline_duplex", fsus::test::Tier::Full, test_pg_pipeline_duplex};

} // namespace
