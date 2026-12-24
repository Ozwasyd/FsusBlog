module fsus.server.domains;

import std;
import fsus.types;
import fsus.sys;
import fsus.crypto;
import fsus.json;
import fsus.aeds;
import fsus.pg;
import fsus.http;
import fsus.redis;
import fsus.server.context;

namespace fsus::server {

namespace {

// =============================================================================
// 1. Process-wide Redis L2 + TieredL2Cache + OTLP/HTTP JSON Exporter Singleton
// =============================================================================
struct OtlpEndpoint {
    bool enabled = false;
    std::string host;
    std::uint16_t port = 4318;
    std::string path = "/v1/metrics";
};

[[nodiscard]] OtlpEndpoint parse_otlp_url(std::string_view url) {
    OtlpEndpoint ep;
    if (url.empty()) return ep;
    std::string_view rest = url;
    if (rest.starts_with("http://")) rest.remove_prefix(7);
    else if (rest.starts_with("https://")) return ep; // pure-std plain HTTP collector (sidecar/loopback)
    auto slash = rest.find('/');
    std::string_view hp = (slash == std::string_view::npos) ? rest : rest.substr(0, slash);
    ep.path = (slash == std::string_view::npos) ? "/v1/metrics" : std::string(rest.substr(slash));
    auto colon = hp.rfind(':');
    if (colon != std::string_view::npos) {
        ep.host = std::string(hp.substr(0, colon));
        unsigned p = 4318;
        std::from_chars(hp.data() + colon + 1, hp.data() + hp.size(), p);
        if (p > 0 && p <= 65535) ep.port = static_cast<std::uint16_t>(p);
    } else {
        ep.host = std::string(hp);
    }
    ep.enabled = !ep.host.empty();
    return ep;
}

struct ClusterTelemetryState {
    std::once_flag init_once;
    std::shared_ptr<redis::RedisClient> redis_client;
    std::unique_ptr<redis::TieredL2Cache> l2_cache;
    OtlpEndpoint otlp;
    std::atomic<std::uint64_t> otlp_exports_ok{0};
    std::atomic<std::uint64_t> otlp_exports_err{0};
    std::atomic<std::uint64_t> rum_ingested{0};
    // Short-TTL Wait-Free RCU caches for aggregate stats & regions (immediately invalidated on RUM commit!)
    std::atomic<std::uint64_t> stats_epoch{1};
    struct CachedStatsFrame {
        std::int64_t checked_ns = 0;
        std::int64_t snap_gen = -1;
        std::uint64_t epoch = 0;
        std::shared_ptr<const std::vector<std::uint8_t>> frame;
    };
    WaitFreeStripedRcu<CachedStatsFrame, 16, 8> public_stats_rcu;
    WaitFreeStripedRcu<CachedStatsFrame, 16, 8> regions_stats_rcu;
    std::mutex stats_writer_mu;
    std::string active_node_id;
    mutable std::mutex release_mu;
    std::string active_release = "v3-main";
    std::atomic<bool> draining{false};

    // Dedicated async OTLP push worker (never stalls BackgroundWorkers::loop on 800ms network timeouts)
    struct OtlpSnapshot {
        std::size_t articles_published = 0;
        std::uint64_t cache_l1_hits = 0;
        std::uint64_t rum_beacons = 0;
    };
    std::mutex otlp_mu;
    std::condition_variable otlp_cv;
    std::optional<OtlpSnapshot> otlp_pending;
    bool otlp_stopping = false;
    std::jthread otlp_worker;

    ~ClusterTelemetryState() {
        {
            std::lock_guard lk(otlp_mu);
            otlp_stopping = true;
        }
        otlp_cv.notify_one();
        if (otlp_worker.joinable()) otlp_worker.join();
    }

    [[nodiscard]] std::string get_active_release() const {
        std::lock_guard lk(release_mu);
        return active_release;
    }

    void set_active_release(std::string rel) {
        std::lock_guard lk(release_mu);
        active_release = std::move(rel);
    }

    void ensure_init(ServerRuntimeContext& runtime) {
        std::call_once(init_once, [&]() {
            active_node_id = runtime.capabilities.node_id.empty()
                ? runtime.instance_id.to_string()
                : runtime.capabilities.node_id;
            if (auto rel = sys::getenv_opt("FSUSBLOG_RELEASE_ID"); rel && !rel->empty()) {
                set_active_release(*rel);
            }
            if (auto rurl = sys::getenv_opt("FSUSBLOG_REDIS_URL"); rurl && !rurl->empty()) {
                auto cfg = redis::RedisConfig::parse(*rurl);
                if (cfg.enabled) {
                    redis_client = std::make_shared<redis::RedisClient>(std::move(cfg));
                }
            }
            l2_cache = std::make_unique<redis::TieredL2Cache>(4096, redis_client, "fsus:v3:");
            if (redis_client && redis_client->enabled()) {
                redis_client->start_subscriber(
                    {"fsus:v3:invalidate"},
                    [this](std::string_view /*ch*/, std::string_view payload) {
                        if (payload == "*") {
                            l2_cache->clear_local();
                        } else if (!payload.empty()) {
                            l2_cache->invalidate_local_only(payload);
                        }
                    });
            }
            if (auto ourl = sys::getenv_opt("FSUSBLOG_OTLP_ENDPOINT"); ourl && !ourl->empty()) {
                otlp = parse_otlp_url(*ourl);
            }
            if (otlp.enabled) {
                otlp_worker = std::jthread([this] { run_otlp_worker(); });
            }
        });
    }

    void schedule_otlp_flush(const ServerRuntimeContext& runtime) {
        if (!otlp.enabled) return;
        auto snap = runtime.publications.current();
        auto cstats = l2_cache ? l2_cache->stats() : redis::TieredL2Cache::Stats{};
        OtlpSnapshot payload{
            snap ? snap->articles.size() : 0,
            cstats.l1_hits,
            rum_ingested.load(std::memory_order_relaxed),
        };
        {
            std::lock_guard lk(otlp_mu);
            if (otlp_stopping) return;
            otlp_pending = payload;
        }
        otlp_cv.notify_one();
    }

    void run_otlp_worker() {
        for (;;) {
            OtlpSnapshot payload{};
            {
                std::unique_lock lk(otlp_mu);
                otlp_cv.wait(lk, [this] { return otlp_stopping || otlp_pending.has_value(); });
                if (otlp_stopping) return;
                payload = *otlp_pending;
                otlp_pending.reset();
            }
            push_otlp_metrics(payload);
        }
    }

    void push_otlp_metrics(const OtlpSnapshot& payload) {
        try {
            const std::uint64_t now_ns = static_cast<std::uint64_t>(unix_ms_now()) * 1'000'000ULL;
            std::string body = std::format(
                "{{\"resourceMetrics\":[{{\"resource\":{{\"attributes\":[{{\"key\":\"service.name\",\"value\":{{\"stringValue\":\"fsusblog-v3\"}}}},"
                "{{\"key\":\"service.instance.id\",\"value\":{{\"stringValue\":\"{}\"}}}}]}},"
                "\"scopeMetrics\":[{{\"scope\":{{\"name\":\"fsus.v3.runtime\"}},\"metrics\":["
                "{{\"name\":\"fsus.articles.published\",\"gauge\":{{\"dataPoints\":[{{\"timeUnixNano\":\"{}\",\"asInt\":\"{}\"}}]}}}},"
                "{{\"name\":\"fsus.cache.l1_hits\",\"sum\":{{\"isMonotonic\":true,\"aggregationTemporality\":2,\"dataPoints\":[{{\"timeUnixNano\":\"{}\",\"asInt\":\"{}\"}}]}}}},"
                "{{\"name\":\"fsus.rum.beacons\",\"sum\":{{\"isMonotonic\":true,\"aggregationTemporality\":2,\"dataPoints\":[{{\"timeUnixNano\":\"{}\",\"asInt\":\"{}\"}}]}}}}"
                "]}}]}}]}}",
                active_node_id, now_ns, payload.articles_published,
                now_ns, payload.cache_l1_hits, now_ns, payload.rum_beacons);

            auto sock = sys::BlockingSocket::connect_tcp(otlp.host, otlp.port, 500);
            sock.set_timeout_ms(500);
            std::string req = std::format(
                "POST {} HTTP/1.1\r\nHost: {}:{}\r\nContent-Type: application/json\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{}",
                otlp.path, otlp.host, otlp.port, body.size(), body);
            sock.write_all(as_bytes(req));
            std::array<std::uint8_t, 64> rx{};
            if (sock.poll_readable(300)) {
                (void)rx;
            }
            otlp_exports_ok.fetch_add(1, std::memory_order_relaxed);
        } catch (...) {
            otlp_exports_err.fetch_add(1, std::memory_order_relaxed);
        }
    }
};

ClusterTelemetryState& ct_state() {
    static ClusterTelemetryState s;
    return s;
}

void upsert_current_cluster_node(pg::PgConnection& db, ClusterTelemetryState& st) {
    std::string status = st.draining.load(std::memory_order_acquire) ? "draining" : "healthy";
    std::string rel = st.get_active_release();
    db.execute_args("INSERT INTO public.v1_cluster_node (node_id, role, hostname, status, active_release, load_score, last_heartbeat_at) "
        "VALUES ($1, $2, $1, $3, $4, 0.1, pg_catalog.clock_timestamp()) "
        "ON CONFLICT (node_id) DO UPDATE SET status = EXCLUDED.status, active_release = EXCLUDED.active_release, "
        "last_heartbeat_at = pg_catalog.clock_timestamp()",
        st.active_node_id, "primary", status, rel);
}

} // namespace

void run_v1_cluster_and_telemetry_tick(ServerRuntimeContext& runtime) {
    auto& st = ct_state();
    st.ensure_init(runtime);
    try {
        auto conn = runtime.pool.acquire(pg::DbClass::Background);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            upsert_current_cluster_node(db, st);
            (void)db.query_each(
                "SELECT read_only_mode FROM public.v1_deployment_fence WHERE singleton",
                {},
                [](const pg::PgRowView& rv) {
                    set_v1_read_only_circuit_breaker(rv.as_bool(0));
                });
        });
    } catch (...) {}
    st.schedule_otlp_flush(runtime);
}

void map_v1_cluster_ops_telemetry_endpoints(http::Router& router, ServerRuntimeContext& runtime) {
    using http::Method;
    using http::RatePolicy;

    ct_state().ensure_init(runtime);

    // =========================================================================
    // A. Cluster Membership & Zero-Downtime Deployment Fence
    // =========================================================================
    router.add(Method::Get, "/api/binary/author/ops/cluster/nodes", [&runtime](const http::Request& req) {
        runtime.precheck_admin_request(req);
        auto& st = ct_state();
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        (void)runtime.require_admin(conn.get(), req, false);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            upsert_current_cluster_node(db, st);
        });
        json::Array arr;
        (void)conn.get().query_each(
            "SELECT node_id, role, hostname, status, active_release, load_score, last_heartbeat_at "
            "FROM public.v1_cluster_node ORDER BY last_heartbeat_at DESC",
            {},
            [&](const pg::PgRowView& r) {
                arr.emplace_back(json::obj(
                    "nodeId", r.as_str(0),
                    "role", r.as_str(1),
                    "hostname", r.as_str(2),
                    "status", r.as_str(3),
                    "activeRelease", r.as_str(4),
                    "loadScore", r.as_f64(5, 0.0),
                    "lastHeartbeatUtc", format_iso8601_utc(r.as_unix_ms(6))));
            });
        return aeds_json_resp(json::obj("selfNodeId", st.active_node_id, "nodes", std::move(arr)));
    }, {RatePolicy::Query, true});

    router.add(Method::Get, "/api/binary/author/ops/cluster/status", [&runtime](const http::Request& req) {
        runtime.precheck_admin_request(req);
        auto& st = ct_state();
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        std::string active_rel = st.get_active_release();
        std::int64_t fence_epoch = 1;
        bool read_only = false;
        (void)conn.get().query_each(
            "SELECT active_release_id, fence_epoch, read_only_mode FROM public.v1_deployment_fence WHERE singleton",
            {},
            [&](const pg::PgRowView& rv) {
                active_rel = rv.as_str(0);
                fence_epoch = rv.as_i64(1);
                read_only = rv.as_bool(2);
            });
        auto ncnt = conn.get().scalar("SELECT COUNT(*) FROM public.v1_cluster_node")->as_i64(0);
        return aeds_json_resp(json::obj(
            "nodeId", st.active_node_id,
            "draining", st.draining.load(std::memory_order_acquire),
            "leaseCurrent", runtime.lease.is_current(),
            "redisEnabled", st.redis_client && st.redis_client->enabled(),
            "nodeCount", ncnt,
            "activeReleaseId", active_rel,
            "fenceEpoch", fence_epoch,
            "readOnlyMode", read_only));
    }, {RatePolicy::Query, true});

    router.add(Method::Post, "/api/binary/author/ops/cluster/drain", [&runtime](const http::Request& req) {
        runtime.precheck_admin_request(req);
        auto& st = ct_state();
        auto doc = decode_json_or_aeds_body(req);
        std::string target = std::string(doc.str_or("nodeId", st.active_node_id));
        bool drain = doc.bool_or("drain", true);
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, false);
        if (target == st.active_node_id) st.draining.store(drain, std::memory_order_release);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            upsert_current_cluster_node(db, st);
            db.execute_args("UPDATE public.v1_cluster_node SET status = $1, last_heartbeat_at = pg_catalog.clock_timestamp() WHERE node_id = $2",
                drain ? "draining" : "healthy", target);
            record_v1_audit_event(runtime, &db, "admin", admin.handle_or_name, "admin", "cluster.drain", "cluster_node", target, "ok");
        });
        return aeds_json_resp(json::obj("nodeId", target, "status", drain ? "draining" : "healthy"));
    }, {RatePolicy::Command, true});

    auto deployment_status_handler = [&runtime](const http::Request& req) {
        runtime.precheck_admin_request(req);
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        std::string active_rel = "v3-initial";
        std::int64_t fence_epoch = 1;
        bool read_only = false;
        (void)conn.get().query_each(
            "SELECT active_release_id, fence_epoch, read_only_mode FROM public.v1_deployment_fence WHERE singleton",
            {},
            [&](const pg::PgRowView& rv) {
                active_rel = rv.as_str(0);
                fence_epoch = rv.as_i64(1);
                read_only = rv.as_bool(2);
            });
        json::Array rarr;
        (void)conn.get().query_each(
            "SELECT release_id, version, git_sha, status, created_at FROM public.v1_deployment_release ORDER BY created_at DESC LIMIT 20",
            {},
            [&](const pg::PgRowView& r) {
                rarr.emplace_back(json::obj(
                    "releaseId", r.as_str(0),
                    "version", r.as_str(1),
                    "gitSha", r.as_str(2),
                    "status", r.as_str(3),
                    "createdAtUtc", format_iso8601_utc(r.as_unix_ms(4))));
            });
        return aeds_json_resp(json::obj(
            "activeReleaseId", active_rel,
            "fenceEpoch", fence_epoch,
            "readOnlyMode", read_only,
            "circuitBreakerActive", is_v1_read_only_circuit_breaker(),
            "releases", std::move(rarr)));
    };
    router.add(Method::Get, "/api/ops/deployment/status", deployment_status_handler, {RatePolicy::Query, true});
    router.add(Method::Get, "/api/ops/deployment/fence/status", deployment_status_handler, {RatePolicy::Query, true});

    router.add(Method::Post, "/api/ops/deployment/activate", [&runtime](const http::Request& req) {
        runtime.precheck_admin_request(req);
        auto doc = decode_json_or_aeds_body(req);
        std::string rel_id = std::string(doc.str_or("releaseId"));
        std::string ver = std::string(doc.str_or("version", rel_id));
        std::string sha = std::string(doc.str_or("gitSha"));
        if (rel_id.empty()) throw BusinessError(Rejection::Invalid, "Missing releaseId.");
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, false);
        std::int64_t next_epoch = 1;
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            db.execute("UPDATE public.v1_deployment_release SET status = 'retired' WHERE status = 'active'");
            db.execute_args("INSERT INTO public.v1_deployment_release (release_id, version, git_sha, status, activated_at) "
                "VALUES ($1, $2, $3, 'active', pg_catalog.clock_timestamp()) "
                "ON CONFLICT (release_id) DO UPDATE SET version = EXCLUDED.version, git_sha = EXCLUDED.git_sha, "
                "status = 'active', activated_at = pg_catalog.clock_timestamp()",
                rel_id, ver, sha);
            next_epoch = db.scalar_args("UPDATE public.v1_deployment_fence SET active_release_id = $1, fence_epoch = fence_epoch + 1, "
                "updated_at = pg_catalog.clock_timestamp() WHERE singleton RETURNING fence_epoch",
                rel_id)->as_i64(1);
            record_v1_audit_event(runtime, &db, "admin", admin.handle_or_name, "admin", "deployment.activate", "release", rel_id, "ok");
        });
        ct_state().set_active_release(rel_id);
        return aeds_json_resp(json::obj("activated", true, "releaseId", rel_id, "fenceEpoch", next_epoch));
    }, {RatePolicy::Command, true});

    router.add(Method::Post, "/api/ops/deployment/drain", [&runtime](const http::Request& req) {
        runtime.precheck_admin_request(req);
        auto doc = decode_json_or_aeds_body(req);
        std::string rel_id = doc.find("releaseId") ? std::string(doc.find("releaseId")->as_str()) : ct_state().get_active_release();
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, false);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            db.execute_args("UPDATE public.v1_deployment_release SET status = 'draining', drained_at = pg_catalog.clock_timestamp() WHERE release_id = $1",
                rel_id);
            record_v1_audit_event(runtime, &db, "admin", admin.handle_or_name, "admin", "deployment.drain", "release", rel_id, "ok");
        });
        return aeds_json_resp(json::obj("draining", true, "releaseId", rel_id));
    }, {RatePolicy::Command, true});

    router.add(Method::Post, "/api/ops/deployment/fence/toggle-readonly", [&runtime](const http::Request& req) {
        auto doc = decode_json_or_aeds_body(req);
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, false);
        bool next_ro = false;
        std::int64_t next_epoch = 1;
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            if (auto* v = doc.find("readOnly")) {
                next_ro = v->as_bool(false);
            } else {
                auto cur = db.scalar("SELECT read_only_mode FROM public.v1_deployment_fence WHERE singleton");
                next_ro = !(cur && cur->as_bool());
            }
            next_epoch = db.scalar_args("UPDATE public.v1_deployment_fence SET read_only_mode = $1, fence_epoch = fence_epoch + 1, "
                "updated_at = pg_catalog.clock_timestamp() WHERE singleton RETURNING fence_epoch",
                next_ro)->as_i64(1);
            record_v1_audit_event(runtime, &db, "security", admin.handle_or_name, "admin",
                "deployment.fence.readonly", "fence", next_ro ? "enabled" : "disabled", "ok");
        });
        set_v1_read_only_circuit_breaker(next_ro);
        return aeds_json_resp(json::obj(
            "readOnlyMode", next_ro,
            "circuitBreakerActive", is_v1_read_only_circuit_breaker(),
            "fenceEpoch", next_epoch));
    }, {RatePolicy::Command, true});

    // =========================================================================
    // B. Cache Diagnostics, Health, Ops Backup, Dangerous Ops & Integrity
    // =========================================================================
    router.add(Method::Get, "/api/binary/author/cache/diagnostics", [&runtime](const http::Request& req) {
        auto& st = ct_state();
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        auto snap = runtime.publications.current();
        auto cs = st.l2_cache ? st.l2_cache->stats() : redis::TieredL2Cache::Stats{};
        return aeds_json_resp(json::obj(
            "snapshotGeneration", snap ? snap->generation : std::int64_t{0},
            "publishedArticles", static_cast<std::int64_t>(snap ? snap->articles.size() : 0),
            "prewarmedArticles", static_cast<std::int64_t>(snap ? snap->prewarmed_articles.size() : 0),
            "l1Entries", static_cast<std::int64_t>(cs.l1_entries),
            "l1Hits", static_cast<std::int64_t>(cs.l1_hits),
            "l2Hits", static_cast<std::int64_t>(cs.l2_hits),
            "misses", static_cast<std::int64_t>(cs.misses),
            "invalidations", static_cast<std::int64_t>(cs.invalidations),
            "redisEnabled", st.redis_client && st.redis_client->enabled(),
            "availableMemoryBytes", static_cast<std::int64_t>(sys::available_memory_bytes())));
    }, {RatePolicy::Query, true});

    router.add(Method::Post, "/api/binary/author/cache/actions", [&runtime](const http::Request& req) {
        auto& st = ct_state();
        auto doc = decode_json_or_aeds_body(req);
        std::string action = std::string(doc.str_or("action", "warm"));
        const auto admin = [&] {
            auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
            return runtime.require_admin(conn.get(), req, false);
        }();
        const bool refresh = action == "warm" || action == "refresh";
        if (action == "clear" || action == "invalidate-all") {
            if (st.l2_cache) st.l2_cache->clear_local();
            if (st.redis_client && st.redis_client->enabled()) {
                (void)st.redis_client->publish("fsus:v3:invalidate", "*");
            }
        } else if (action == "evict") {
            if (auto* k = doc.find("key"); k && st.l2_cache) {
                st.l2_cache->invalidate(k->as_str(), true);
            }
        } else if (refresh) {
            (void)runtime.publications.refresh_coalesced(runtime.pool);
        } else {
            throw BusinessError(Rejection::Invalid, "Unknown cache action.");
        }
        if (refresh) runtime.publications.refresh_hot_articles_from_db(runtime.pool, pg::DbClass::Mutation);
        {
            auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
            record_v1_audit_event(runtime, &conn.get(), "admin", admin.handle_or_name, "admin", "cache.action", "cache", action, "ok");
        }
        auto snap = runtime.publications.current();
        return aeds_json_resp(json::obj(
            "ok", true,
            "action", action,
            "snapshotGeneration", snap ? snap->generation : std::int64_t{0}));
    }, {RatePolicy::Command, true});

    auto health_detail_handler = [&runtime](const http::Request& req) {
        auto& st = ct_state();
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        const std::int64_t t0 = monotonic_ns();
        auto one = conn.get().scalar("SELECT 1");
        const double db_ms = static_cast<double>(monotonic_ns() - t0) / 1e6;
        auto snap = runtime.publications.current();
        bool redis_ok = (st.redis_client && st.redis_client->enabled()) ? st.redis_client->ping() : false;
        return aeds_json_resp(json::obj(
            "ok", one.has_value() && runtime.lease.is_current(),
            "nodeId", st.active_node_id,
            "leaseCurrent", runtime.lease.is_current(),
            "dbLatencyMs", db_ms,
            "redisEnabled", st.redis_client && st.redis_client->enabled(),
            "redisHealthy", redis_ok,
            "otlpEnabled", st.otlp.enabled,
            "otlpExportsOk", static_cast<std::int64_t>(st.otlp_exports_ok.load(std::memory_order_relaxed)),
            "readOnlyCircuitBreaker", is_v1_read_only_circuit_breaker(),
            "uptimeMs", unix_ms_now() - runtime.started_at_ms,
            "snapshotGeneration", snap ? snap->generation : std::int64_t{0},
            "availableMemoryBytes", static_cast<std::int64_t>(sys::available_memory_bytes())));
    };
    router.add(Method::Get, "/api/ops/health/ready-detail", health_detail_handler, {RatePolicy::Query, true});
    router.add(Method::Get, "/api/binary/author/ops/health", health_detail_handler, {RatePolicy::Query, true});

    add_admin_route(router, runtime, Method::Get, "/api/binary/author/ops/backup", [](pg::PgConnection& db, const AuthenticatedActor&, const http::Request&) {
        auto tcnt = db.scalar("SELECT COUNT(*) FROM pg_catalog.pg_class c JOIN pg_catalog.pg_namespace n ON n.oid=c.relnamespace WHERE n.nspname='public' AND c.relkind='r'")->as_i64(0);
        auto dbsz = db.scalar("SELECT pg_database_size(current_database())")->as_i64(0);
        auto cp = db.query("SELECT id, seq_to, encode(tip_sha384, 'hex') FROM public.v1_audit_checkpoint ORDER BY id DESC LIMIT 1");
        return json::obj(
            "tableCount", tcnt,
            "databaseSizeBytes", dbsz,
            "cliBackupCommand", "fsusblog-cli backup measure",
            "latestAuditCheckpointId", cp.empty() ? std::int64_t{0} : cp[0][0].as_i64(),
            "latestAuditTipSha384", cp.empty() ? "" : cp[0][2].as_str());
    });

    add_admin_cached_route(router, runtime, Method::Get, "/api/binary/author/ops/dangerous-operations/policy", [](const AuthenticatedActor&, const http::Request&) {
        return json::obj(
            "requirePasskeyStepUp", true,
            "requireDualControlModeration", true,
            "offlineBreakGlassCliOnly", true,
            "readOnlyCircuitBreaker", is_v1_read_only_circuit_breaker());
    });

    auto build_integrity_report = [](pg::PgConnection& db) {
        auto exp_chal = db.scalar("SELECT COUNT(*) FROM public.v1_security_challenge WHERE expires_at < pg_catalog.clock_timestamp()")->as_i64(0);
        auto exp_pow = db.scalar("SELECT COUNT(*) FROM public.scoped_pow_consumed WHERE expires_at < pg_catalog.clock_timestamp()")->as_i64(0);
        auto exp_sess = db.scalar("SELECT COUNT(*) FROM public.user_session WHERE expires_at < pg_catalog.clock_timestamp()")->as_i64(0);
        auto stale_nodes = db.scalar("SELECT COUNT(*) FROM public.v1_cluster_node WHERE last_heartbeat_at < pg_catalog.clock_timestamp() - INTERVAL '10 minutes'")->as_i64(0);
        return json::obj(
            "healthy", true,
            "expiredSecurityChallenges", exp_chal,
            "expiredScopedPow", exp_pow,
            "expiredReaderSessions", exp_sess,
            "staleClusterNodes", stale_nodes);
    };
    add_admin_route(router, runtime, Method::Get, "/api/binary/author/integrity", [build_integrity_report](pg::PgConnection& db, const AuthenticatedActor&, const http::Request&) {
        return build_integrity_report(db);
    });
    add_admin_route(router, runtime, Method::Get, "/api/binary/author/integrity/fix-preview", [build_integrity_report](pg::PgConnection& db, const AuthenticatedActor&, const http::Request&) {
        return build_integrity_report(db);
    });
    router.add(Method::Post, "/api/binary/author/integrity/fix", [&runtime, build_integrity_report](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, false);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            db.execute("DELETE FROM public.v1_security_challenge WHERE expires_at < pg_catalog.clock_timestamp()");
            db.execute("DELETE FROM public.scoped_pow_consumed WHERE expires_at < pg_catalog.clock_timestamp()");
            db.execute("DELETE FROM public.user_session WHERE expires_at < pg_catalog.clock_timestamp()");
            db.execute("UPDATE public.v1_cluster_node SET status = 'offline' WHERE last_heartbeat_at < pg_catalog.clock_timestamp() - INTERVAL '10 minutes'");
            record_v1_audit_event(runtime, &db, "admin", admin.handle_or_name, "admin", "integrity.fix", "system", "all", "ok");
        });
        { auto release_conn = std::move(conn); }
        (void)runtime.publications.refresh_coalesced(runtime.pool);
        auto report_conn = runtime.pool.acquire(pg::DbClass::Mutation);
        return aeds_json_resp(build_integrity_report(report_conn.get()));
    }, {RatePolicy::Command, true});

    // =========================================================================
    // C. Public RUM Telemetry (Synchronous Group-Commit), Stats, Regions, Recent Comments & Author Analytics
    // =========================================================================
    struct RumPending {
        std::string route;
        std::optional<double> lcp;
        std::optional<double> inp;
        std::optional<std::int32_t> cls;
        std::optional<double> ttfb;
        std::string ua;
        std::string region;
        std::int64_t beacon_id = 0;
        std::exception_ptr error;
        bool done = false;
    };
    struct RumGroupCommitter {
        std::mutex mu;
        std::condition_variable cv;
        std::vector<RumPending*> queue;
        bool flushing = false;

        std::int64_t submit(ServerRuntimeContext& runtime, RumPending item) {
            std::unique_lock lk(mu);
            queue.push_back(&item);
            if (flushing) {
                cv.wait(lk, [&] { return item.done || !flushing; });
                if (item.done) {
                    if (item.error) std::rethrow_exception(item.error);
                    return item.beacon_id;
                }
            }
            // Leader election: drain up to 256 waiting RUM beacons and commit in ONE unnest RETURNING id RTT!
            flushing = true;
            std::vector<RumPending*> batch;
            const std::size_t take = std::min<std::size_t>(queue.size(), 256u);
            batch.assign(queue.begin(), queue.begin() + static_cast<std::ptrdiff_t>(take));
            queue.erase(queue.begin(), queue.begin() + static_cast<std::ptrdiff_t>(take));
            lk.unlock();

            std::exception_ptr batch_err;
            std::vector<std::int64_t> ids;
            try {
                auto conn = runtime.pool.acquire(pg::DbClass::Background);
                if (batch.size() == 1) {
                    // Single-item zero-array fast path (zero added wait, native binary OIDs!)
                    const auto* b = batch[0];
                    const std::array<pg::PgParam, 7> rum_p = {
                        pg::PgParam::text_view(b->route),
                        b->lcp ? pg::PgParam::f64(*b->lcp) : pg::PgParam::null(pg::oid::Float8),
                        b->inp ? pg::PgParam::f64(*b->inp) : pg::PgParam::null(pg::oid::Float8),
                        b->cls ? pg::PgParam::i32(*b->cls) : pg::PgParam::null(pg::oid::Int4),
                        b->ttfb ? pg::PgParam::f64(*b->ttfb) : pg::PgParam::null(pg::oid::Float8),
                        pg::PgParam::text_view(b->ua),
                        pg::PgParam::text_view(b->region),
                    };
                    ids.push_back(runtime.lease.run_protected_returning_i64_on(conn.get(),
                        "INSERT INTO public.v1_rum_beacon (route, lcp_ms, inp_ms, cls_x1000, ttfb_ms, ua_family, region) "
                        "VALUES ($1, $2, $3, $4, $5, $6, $7) RETURNING id",
                        rum_p));
                } else {
                    std::vector<std::string> routes, lcps, inps, clss, ttfbs, uas, regions;
                    routes.reserve(batch.size()); lcps.reserve(batch.size()); inps.reserve(batch.size());
                    clss.reserve(batch.size()); ttfbs.reserve(batch.size()); uas.reserve(batch.size()); regions.reserve(batch.size());
                    for (const auto* b : batch) {
                        routes.push_back(b->route);
                        lcps.push_back(b->lcp ? std::format("{}", *b->lcp) : std::string{});
                        inps.push_back(b->inp ? std::format("{}", *b->inp) : std::string{});
                        clss.push_back(b->cls ? std::to_string(*b->cls) : std::string{});
                        ttfbs.push_back(b->ttfb ? std::format("{}", *b->ttfb) : std::string{});
                        uas.push_back(b->ua);
                        regions.push_back(b->region);
                    }
                    // 1-RTT fused protected pipeline (BEGIN + lock + lease guard + unnest INSERT RETURNING id + COMMIT)!
                    ids.reserve(batch.size());
                    const std::array<pg::PgParam, 7> batch_p = {
                        pg::PgParam::text_array(routes),
                        pg::PgParam::text_array(lcps),
                        pg::PgParam::text_array(inps),
                        pg::PgParam::text_array(clss),
                        pg::PgParam::text_array(ttfbs),
                        pg::PgParam::text_array(uas),
                        pg::PgParam::text_array(regions),
                    };
                    const std::array<pg::PgPipelineItem, 1> pipe = {{
                        {"INSERT INTO public.v1_rum_beacon (route, lcp_ms, inp_ms, cls_x1000, ttfb_ms, ua_family, region) "
                         "SELECT route, NULLIF(lcp, '')::double precision, NULLIF(inp, '')::double precision, "
                         "       NULLIF(cls, '')::integer, NULLIF(ttfb, '')::double precision, ua, reg "
                         "FROM unnest($1::text[], $2::text[], $3::text[], $4::text[], $5::text[], $6::text[], $7::text[]) "
                         "     WITH ORDINALITY AS u(route, lcp, inp, cls, ttfb, ua, reg, ord) "
                         "ORDER BY ord RETURNING id",
                         batch_p,
                         [&ids](const pg::PgRowView& rv) {
                             if (rv.size() > 0 && !rv.is_null(0)) ids.push_back(rv.as_i64(0));
                         },
                         false},
                    }};
                    runtime.lease.run_protected_pipeline_on(conn.get(), pipe);
                }
            } catch (...) {
                batch_err = std::current_exception();
            }

            lk.lock();
            for (std::size_t i = 0; i < batch.size(); ++i) {
                batch[i]->error = batch_err;
                batch[i]->beacon_id = (!batch_err && i < ids.size()) ? ids[i] : 0;
                batch[i]->done = true;
            }
            flushing = false;
            lk.unlock();
            cv.notify_all();

            if (item.error) std::rethrow_exception(item.error);
            return item.beacon_id;
        }
    };
    auto rum_committer = std::make_shared<RumGroupCommitter>();

    router.add(Method::Post, "/api/binary/telemetry/rum", [&runtime, rum_committer](const http::Request& req) {
        auto doc = decode_json_or_aeds_body(req, 16384);
        RumPending pending{};
        pending.route = std::string(doc.str_or("route", "/"));
        if (pending.route.size() > 256) pending.route.resize(256);
        const double lcp = doc.f64_or("lcpMs", -1.0);
        const double inp = doc.f64_or("inpMs", -1.0);
        const double cls = doc.f64_or("cls", -1.0);
        const double ttfb = doc.f64_or("ttfbMs", -1.0);
        pending.ua = std::string(doc.str_or("uaFamily", "browser"));
        pending.region = std::string(doc.str_or("region", "unknown"));
        if (pending.ua.size() > 64) pending.ua.resize(64);
        if (pending.region.size() > 16) pending.region.resize(16);

        const auto finite_nonneg = [](double v) noexcept { return std::isfinite(v) && v >= 0.0; };
        if (finite_nonneg(lcp)) pending.lcp = lcp;
        if (finite_nonneg(inp)) pending.inp = inp;
        if (finite_nonneg(cls)) {
            const double scaled = std::clamp(cls * 1000.0, 0.0, 2147483647.0);
            pending.cls = static_cast<std::int32_t>(std::llround(scaled));
        }
        if (finite_nonneg(ttfb)) pending.ttfb = ttfb;

        const std::int64_t bid = rum_committer->submit(runtime, std::move(pending));
        ct_state().rum_ingested.fetch_add(1, std::memory_order_relaxed);
        ct_state().stats_epoch.fetch_add(1, std::memory_order_release);
        return aeds_json_resp(json::obj("accepted", true, "beaconId", bid));
    }, {RatePolicy::Command});

    router.add(Method::Get, "/api/binary/stats", [&runtime](const http::Request& /*req*/) {
        std::int64_t sgen = 0;
        std::int64_t published_articles = 0;
        std::int64_t categories = 0;
        std::int64_t tags = 0;
        auto& st = ct_state();
        const std::int64_t now_ns = monotonic_ns();
        const std::uint64_t cur_ep = st.stats_epoch.load(std::memory_order_acquire);
        constexpr std::int64_t kStatsTtlNs = 1'000'000'000LL; // 1s short-TTL RCU cache
        {
            auto snap_guard = runtime.publications.current_guard();
            const PublicSnapshot* snap = snap_guard.get();
            sgen = snap ? snap->generation : std::int64_t{0};
            published_articles = static_cast<std::int64_t>(snap ? snap->articles.size() : 0);
            categories = static_cast<std::int64_t>(snap ? snap->categories.size() : 0);
            tags = static_cast<std::int64_t>(snap ? snap->tags.size() : 0);
            if (auto g = st.public_stats_rcu.read_guard(); g && g.get()->frame &&
                g.get()->snap_gen == sgen && g.get()->epoch == cur_ep && (now_ns - g.get()->checked_ns) < kStatsTtlNs) {
                const auto& frame = *g.get()->frame;
                auto r = http::Response::aeds_shared_pinned(g.detach_pin(), frame);
                r.set_no_store();
                return r;
            }
        }
        const auto [total_reads, total_comments] = [&] {
            auto conn = runtime.pool.acquire(pg::DbClass::PublicRead);
            const auto totals = conn->query(
                "SELECT (SELECT COALESCE(SUM(views), 0)::bigint FROM public.article_read_total), "
                "       (SELECT COUNT(*) FROM public.comment WHERE moderation_status = 1 AND NOT deleted)");
            return std::pair{totals[0][0].as_i64(), totals[0][1].as_i64()};
        }();
        std::string payload = json::stringify(json::obj(
            "publishedArticles", published_articles,
            "categories", categories,
            "tags", tags,
            "totalReads", total_reads,
            "approvedComments", total_comments,
            "snapshotGeneration", sgen));
        auto encoded = std::make_shared<std::vector<std::uint8_t>>(
            wire::Aeds::encode(wire::FrameType::EmptySuccess, as_bytes(payload)));
        {
            std::lock_guard lk(st.stats_writer_mu);
            if (st.stats_epoch.load(std::memory_order_acquire) == cur_ep) {
                st.public_stats_rcu.store(std::make_shared<ClusterTelemetryState::CachedStatsFrame>(
                    ClusterTelemetryState::CachedStatsFrame{now_ns, sgen, cur_ep, encoded}));
            }
        }
        auto r = http::Response::aeds_shared(encoded, *encoded);
        r.set_no_store();
        return r;
    }, {RatePolicy::Query});

    router.add(Method::Get, "/api/binary/stats/recent-comments", [&runtime](const http::Request& /*req*/) {
        auto rows = [&] {
            auto conn = runtime.pool.acquire(pg::DbClass::PublicRead);
            return conn->query(
                "SELECT c.article_id, c.id, c.display_name, LEFT(c.body, 200), c.created_at, a.title "
                "FROM public.comment c "
                "JOIN public.article a ON a.id = c.article_id "
                "WHERE c.moderation_status = 1 AND NOT c.deleted AND NOT a.deleted AND a.published_revision IS NOT NULL "
                "  AND NOT EXISTS (SELECT 1 FROM public.comment_blocked_region br "
                "                  WHERE br.article_id = c.article_id AND br.comment_id = c.id) "
                "ORDER BY c.created_at DESC, c.id DESC LIMIT 20");
        }();
        json::Array arr;
        for (const auto& r : rows.rows) {
            arr.emplace_back(json::obj(
                "articleId", static_cast<std::int64_t>(r[0].as_i32()),
                "commentId", r[1].as_i64(),
                "displayName", r[2].as_str(),
                "excerpt", r[3].as_str(),
                "createdAtUtc", format_iso8601_utc(r[4].as_unix_ms()),
                "articleTitle", r[5].as_str()));
        }
        return aeds_json_resp(json::obj("comments", std::move(arr)));
    }, {RatePolicy::Query});

    router.add(Method::Get, "/api/binary/stats/regions", [&runtime](const http::Request& /*req*/) {
        auto& st = ct_state();
        const std::int64_t now_ns = monotonic_ns();
        const std::uint64_t cur_ep = st.stats_epoch.load(std::memory_order_acquire);
        constexpr std::int64_t kRegionsTtlNs = 2'000'000'000LL; // 2s short-TTL RCU cache (busted immediately on RUM commit!)
        if (auto g = st.regions_stats_rcu.read_guard(); g && g.get()->frame &&
            g.get()->epoch == cur_ep && (now_ns - g.get()->checked_ns) < kRegionsTtlNs) {
            const auto& frame = *g.get()->frame;
            auto r = http::Response::aeds_shared_pinned(g.detach_pin(), frame);
            r.set_no_store();
            return r;
        }
        auto rows = [&] {
            auto conn = runtime.pool.acquire(pg::DbClass::PublicRead);
            return conn->query(
                "SELECT region, SUM(hits)::bigint FROM ("
                "  SELECT region, views::bigint AS hits FROM public.site_traffic_daily "
                "  UNION ALL "
                "  SELECT region, COUNT(*)::bigint AS hits FROM public.v1_rum_beacon GROUP BY region"
                ") t GROUP BY region ORDER BY 2 DESC LIMIT 50");
        }();
        json::Array arr;
        for (const auto& r : rows.rows) {
            arr.emplace_back(json::obj("region", r[0].as_str(), "hits", r[1].as_i64()));
        }
        std::string payload = json::stringify(json::obj("regions", std::move(arr)));
        auto encoded = std::make_shared<std::vector<std::uint8_t>>(
            wire::Aeds::encode(wire::FrameType::EmptySuccess, as_bytes(payload)));
        {
            std::lock_guard lk(st.stats_writer_mu);
            if (st.stats_epoch.load(std::memory_order_acquire) == cur_ep) {
                st.regions_stats_rcu.store(std::make_shared<ClusterTelemetryState::CachedStatsFrame>(
                    ClusterTelemetryState::CachedStatsFrame{now_ns, 0, cur_ep, encoded}));
            }
        }
        auto r = http::Response::aeds_shared(encoded, *encoded);
        r.set_no_store();
        return r;
    }, {RatePolicy::Query});

    add_admin_route(router, runtime, Method::Get, "/api/binary/author/analytics", [&runtime](pg::PgConnection& db, const AuthenticatedActor&, const http::Request&) {
        std::int64_t total_reads = 0, total_views = 0, rum_beacons = 0;
        double avg_lcp = 0.0, avg_inp = 0.0, avg_cls = 0.0, avg_ttfb = 0.0;
        json::Array top_arr;
        // Pipeline aggregate analytics queries in ONE network RTT; top-10 articles are served directly from the RCU PublicSnapshot!
        const std::array<pg::PgPipelineItem, 2> pipe = {{
            {"SELECT (SELECT COALESCE(SUM(views), 0)::bigint FROM public.article_read_total), "
             "       (SELECT COALESCE(SUM(views), 0)::bigint FROM public.site_traffic_daily)",
             {},
             [&](const pg::PgRowView& rv) {
                 total_reads = rv.as_i64(0);
                 total_views = rv.as_i64(1);
             },
             false},
            {"SELECT COUNT(*)::bigint, COALESCE(AVG(lcp_ms), 0.0), COALESCE(AVG(inp_ms), 0.0), "
             "       COALESCE(AVG(cls_x1000), 0.0), COALESCE(AVG(ttfb_ms), 0.0) FROM public.v1_rum_beacon",
             {},
             [&](const pg::PgRowView& rv) {
                 rum_beacons = rv.as_i64(0);
                 avg_lcp = rv.as_f64(1);
                 avg_inp = rv.as_f64(2);
                 avg_cls = rv.as_f64(3) / 1000.0;
                 avg_ttfb = rv.as_f64(4);
             },
             false},
        }};
        (void)db.execute_pipeline(pipe);

        if (auto snap = runtime.publications.current(); snap && !snap->popular_article_order.empty()) {
            const std::size_t n = std::min<std::size_t>(10, snap->popular_article_order.size());
            top_arr.reserve(n);
            for (std::size_t i = 0; i < n; ++i) {
                const auto& art = snap->articles[snap->popular_article_order[i]];
                top_arr.emplace_back(json::obj(
                    "articleId", static_cast<std::int64_t>(art.id),
                    "title", std::string(art.title()),
                    "reads", static_cast<std::int64_t>(art.views)));
            }
        }

        json::Object rum_obj;
        rum_obj.emplace_back("beacons", rum_beacons);
        rum_obj.emplace_back("avgLcpMs", avg_lcp);
        rum_obj.emplace_back("avgInpMs", avg_inp);
        rum_obj.emplace_back("avgCls", avg_cls);
        rum_obj.emplace_back("avgTtfbMs", avg_ttfb);

        return json::obj(
            "totalReads", total_reads,
            "siteTrafficViews", total_views,
            "rum", std::move(rum_obj),
            "topArticles", std::move(top_arr));
    });
}

} // namespace fsus::server
