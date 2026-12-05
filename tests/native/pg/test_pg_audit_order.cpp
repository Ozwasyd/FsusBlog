import std;
import fsus.types;
import fsus.pg;
import fsus.server.context;
import fsus.server.domains;
import fsus.test;
import fsus.test.pg;

using namespace fsus;
using fsus::test::require;

namespace {

void test_pg_audit_log_advisory_order_and_rollback() {
    const auto cfg = fsus::test::require_pg_config();
    pg::PgConnection db(cfg);
    fsus::test::reset_dataset_tables(db);

    pg::InstanceLease lease(cfg);
    require(lease.start().ok, "InstanceLease::start schema verification");
    auto caps = fsus::test::make_test_capabilities(fsus::test::pg_conn_string());
    pg::PgPool audit_pool(cfg, 2);
    audit_pool.prewarm(2);
    server::Publications pubs(caps, lease);
    server::InboxStreamHub hub;
    server::ServerRuntimeContext runtime{
        .capabilities = caps,
        .lease = lease,
        .pool = audit_pool,
        .publications = pubs,
        .inbox_hub = hub,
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
        "SELECT target_id, prev_sha384, entry_sha384 FROM public.v1_audit_log WHERE action='fixture.audit' ORDER BY seq");
    require(audit.rows.size() == 3 && audit.rows[0][0].as_str() == "first" &&
            audit.rows[1][0].as_str() == "second" && audit.rows[2][0].as_str() == "last" &&
            audit.rows[1][1].as_bytes() == audit.rows[0][2].as_bytes() &&
            audit.rows[2][1].as_bytes() == audit.rows[1][2].as_bytes(),
            "Audit chain links commit order, skips rolled-back entry and accepts subsequent writes");
    lease.stop();
}

const fsus::test::Registrar reg_audit{"pg", "audit_log_advisory_order_and_rollback", fsus::test::Tier::Fast, test_pg_audit_log_advisory_order_and_rollback};

} // namespace
