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

[[nodiscard]] std::span<const std::uint8_t> as_bytes(std::string_view s) noexcept {
    return std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(s.data()), s.size());
}

[[nodiscard]] http::Response aeds_json_resp(const json::Value& v, wire::FrameType ft = wire::FrameType::EmptySuccess) {
    std::string s = json::stringify(v);
    auto resp = http::Response::aeds_owned(wire::Aeds::encode(ft, as_bytes(s)));
    resp.set_no_store();
    return resp;
}

[[nodiscard]] json::Value decode_json_or_aeds_body(const http::Request& req, std::size_t max_bytes = 65536) {
    if (req.body.empty()) return json::Value(json::Object{});
    if (req.body.size() > max_bytes) throw BusinessError(413, "Request payload exceeds limit.");
    // Accept raw JSON (e.g., navigator.sendBeacon RUM) OR AEDS v2 framed JSON
    if (req.body[0] == '{') {
        std::string_view sv(reinterpret_cast<const char*>(req.body.data()), req.body.size());
        auto parsed = json::parse(sv);
        if (!parsed || !parsed->is_object()) throw BusinessError(Rejection::Invalid, "Invalid JSON object.");
        return std::move(*parsed);
    }
    auto raw = req.require_aeds_body(max_bytes);
    wire::FrameType ft{};
    auto payload = wire::Aeds::decode_any(raw, ft);
    if (payload.empty()) return json::Value(json::Object{});
    auto parsed = json::parse(payload);
    if (!parsed || !parsed->is_object()) throw BusinessError(Rejection::Invalid, "Expected JSON object inside AEDS frame.");
    return std::move(*parsed);
}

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
    std::string active_node_id;
    std::string active_release = "v3-main";
    std::atomic<bool> draining{false};

    void ensure_init(ServerRuntimeContext& runtime) {
        std::call_once(init_once, [&]() {
            active_node_id = runtime.capabilities.node_id.empty()
                ? runtime.instance_id.to_string()
                : runtime.capabilities.node_id;
            if (auto rel = sys::getenv_opt("FSUSBLOG_RELEASE_ID"); rel && !rel->empty()) {
                active_release = *rel;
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
        });
    }

    void flush_otlp_metrics(const ServerRuntimeContext& runtime) {
        if (!otlp.enabled) return;
        try {
            auto snap = runtime.publications.current();
            auto cstats = l2_cache ? l2_cache->stats() : redis::TieredL2Cache::Stats{};
            const std::uint64_t now_ns = static_cast<std::uint64_t>(unix_ms_now()) * 1'000'000ULL;
            std::string body = std::format(
                "{{\"resourceMetrics\":[{{\"resource\":{{\"attributes\":[{{\"key\":\"service.name\",\"value\":{{\"stringValue\":\"fsusblog-v3\"}}}},"
                "{{\"key\":\"service.instance.id\",\"value\":{{\"stringValue\":\"{}\"}}}}]}},"
                "\"scopeMetrics\":[{{\"scope\":{{\"name\":\"fsus.v3.runtime\"}},\"metrics\":["
                "{{\"name\":\"fsus.articles.published\",\"gauge\":{{\"dataPoints\":[{{\"timeUnixNano\":\"{}\",\"asInt\":\"{}\"}}]}}}},"
                "{{\"name\":\"fsus.cache.l1_hits\",\"sum\":{{\"isMonotonic\":true,\"aggregationTemporality\":2,\"dataPoints\":[{{\"timeUnixNano\":\"{}\",\"asInt\":\"{}\"}}]}}}},"
                "{{\"name\":\"fsus.rum.beacons\",\"sum\":{{\"isMonotonic\":true,\"aggregationTemporality\":2,\"dataPoints\":[{{\"timeUnixNano\":\"{}\",\"asInt\":\"{}\"}}]}}}}"
                "]}}]}}]}}",
                active_node_id, now_ns, snap ? snap->articles.size() : 0,
                now_ns, cstats.l1_hits, now_ns, rum_ingested.load(std::memory_order_relaxed));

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
    std::array<pg::PgParam, 4> p = {
        pg::PgParam::text(st.active_node_id),
        pg::PgParam::text("primary"),
        pg::PgParam::text(status),
        pg::PgParam::text(st.active_release),
    };
    db.execute(
        "INSERT INTO public.v1_cluster_node (node_id, role, hostname, status, active_release, load_score, last_heartbeat_at) "
        "VALUES ($1, $2, $1, $3, $4, 0.1, pg_catalog.clock_timestamp()) "
        "ON CONFLICT (node_id) DO UPDATE SET status = EXCLUDED.status, active_release = EXCLUDED.active_release, "
        "last_heartbeat_at = pg_catalog.clock_timestamp()", p);
}

} // namespace

void run_v1_cluster_and_telemetry_tick(ServerRuntimeContext& runtime) {
    auto& st = ct_state();
    st.ensure_init(runtime);
    try {
        auto conn = runtime.pool.acquire(pg::DbClass::Background);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            upsert_current_cluster_node(db, st);
            auto fence = db.query("SELECT read_only_mode, active_release_id FROM public.v1_deployment_fence WHERE singleton");
            if (!fence.empty()) {
                set_v1_read_only_circuit_breaker(fence[0][0].as_bool());
            }
        });
    } catch (...) {}
    st.flush_otlp_metrics(runtime);
}

void map_v1_cluster_ops_telemetry_endpoints(http::Router& router, ServerRuntimeContext& runtime) {
    using http::Method;
    using http::RatePolicy;

    ct_state().ensure_init(runtime);

    // =========================================================================
    // A. Cluster Membership & Zero-Downtime Deployment Fence
    // =========================================================================
    router.add(Method::Get, "/api/binary/author/ops/cluster/nodes", [&runtime](const http::Request& req) {
        auto& st = ct_state();
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        (void)runtime.require_admin(conn.get(), req, false);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            upsert_current_cluster_node(db, st);
        });
        auto rows = conn.get().query(
            "SELECT node_id, role, hostname, status, active_release, load_score, last_heartbeat_at "
            "FROM public.v1_cluster_node ORDER BY last_heartbeat_at DESC");
        json::Array arr;
        for (const auto& r : rows.rows) {
            json::Object o;
            o.emplace_back("nodeId", r[0].as_str());
            o.emplace_back("role", r[1].as_str());
            o.emplace_back("hostname", r[2].as_str());
            o.emplace_back("status", r[3].as_str());
            o.emplace_back("activeRelease", r[4].as_str());
            o.emplace_back("loadScore", r[5].as_f64(0.0));
            o.emplace_back("lastHeartbeatUtc", format_iso8601_utc(r[6].as_unix_ms()));
            arr.emplace_back(std::move(o));
        }
        json::Object out;
        out.emplace_back("selfNodeId", st.active_node_id);
        out.emplace_back("nodes", std::move(arr));
        return aeds_json_resp(json::Value(std::move(out)));
    }, {RatePolicy::Query, true});

    router.add(Method::Get, "/api/binary/author/ops/cluster/status", [&runtime](const http::Request& req) {
        auto& st = ct_state();
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        auto fence = conn.get().query("SELECT active_release_id, fence_epoch, read_only_mode FROM public.v1_deployment_fence WHERE singleton");
        auto ncnt = conn.get().scalar("SELECT COUNT(*) FROM public.v1_cluster_node")->as_i64(0);
        json::Object o;
        o.emplace_back("nodeId", st.active_node_id);
        o.emplace_back("draining", st.draining.load(std::memory_order_acquire));
        o.emplace_back("leaseCurrent", runtime.lease.is_current());
        o.emplace_back("redisEnabled", st.redis_client && st.redis_client->enabled());
        o.emplace_back("nodeCount", ncnt);
        o.emplace_back("activeReleaseId", fence.empty() ? st.active_release : fence[0][0].as_str());
        o.emplace_back("fenceEpoch", fence.empty() ? std::int64_t{1} : fence[0][1].as_i64());
        o.emplace_back("readOnlyMode", fence.empty() ? false : fence[0][2].as_bool());
        return aeds_json_resp(json::Value(std::move(o)));
    }, {RatePolicy::Query, true});

    router.add(Method::Post, "/api/binary/author/ops/cluster/drain", [&runtime](const http::Request& req) {
        auto& st = ct_state();
        auto doc = decode_json_or_aeds_body(req);
        std::string target = doc.find("nodeId") ? std::string(doc.find("nodeId")->as_str()) : st.active_node_id;
        bool drain = doc.find("drain") ? doc.find("drain")->as_bool(true) : true;
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, false);
        if (target == st.active_node_id) st.draining.store(drain, std::memory_order_release);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            upsert_current_cluster_node(db, st);
            std::array<pg::PgParam, 2> p = {pg::PgParam::text(drain ? "draining" : "healthy"), pg::PgParam::text(target)};
            db.execute("UPDATE public.v1_cluster_node SET status = $1, last_heartbeat_at = pg_catalog.clock_timestamp() WHERE node_id = $2", p);
            record_v1_audit_event(runtime, &db, "admin", admin.handle_or_name, "admin", "cluster.drain", "cluster_node", target, "ok");
        });
        json::Object o;
        o.emplace_back("nodeId", target);
        o.emplace_back("status", drain ? "draining" : "healthy");
        return aeds_json_resp(json::Value(std::move(o)));
    }, {RatePolicy::Command, true});

    auto deployment_status_handler = [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        auto fence = conn.get().query("SELECT active_release_id, fence_epoch, read_only_mode, updated_at FROM public.v1_deployment_fence WHERE singleton");
        auto rels = conn.get().query("SELECT release_id, version, git_sha, status, created_at FROM public.v1_deployment_release ORDER BY created_at DESC LIMIT 20");
        json::Array rarr;
        for (const auto& r : rels.rows) {
            json::Object ro;
            ro.emplace_back("releaseId", r[0].as_str());
            ro.emplace_back("version", r[1].as_str());
            ro.emplace_back("gitSha", r[2].as_str());
            ro.emplace_back("status", r[3].as_str());
            ro.emplace_back("createdAtUtc", format_iso8601_utc(r[4].as_unix_ms()));
            rarr.emplace_back(std::move(ro));
        }
        json::Object o;
        o.emplace_back("activeReleaseId", fence.empty() ? "v3-initial" : fence[0][0].as_str());
        o.emplace_back("fenceEpoch", fence.empty() ? std::int64_t{1} : fence[0][1].as_i64());
        o.emplace_back("readOnlyMode", fence.empty() ? false : fence[0][2].as_bool());
        o.emplace_back("circuitBreakerActive", is_v1_read_only_circuit_breaker());
        o.emplace_back("releases", std::move(rarr));
        return aeds_json_resp(json::Value(std::move(o)));
    };
    router.add(Method::Get, "/api/ops/deployment/status", deployment_status_handler, {RatePolicy::Query, true});
    router.add(Method::Get, "/api/ops/deployment/fence/status", deployment_status_handler, {RatePolicy::Query, true});

    router.add(Method::Post, "/api/ops/deployment/activate", [&runtime](const http::Request& req) {
        auto doc = decode_json_or_aeds_body(req);
        std::string rel_id = doc.find("releaseId") ? std::string(doc.find("releaseId")->as_str()) : "";
        std::string ver = doc.find("version") ? std::string(doc.find("version")->as_str()) : rel_id;
        std::string sha = doc.find("gitSha") ? std::string(doc.find("gitSha")->as_str()) : "";
        if (rel_id.empty()) throw BusinessError(Rejection::Invalid, "Missing releaseId.");
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, false);
        std::int64_t next_epoch = 1;
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            db.execute("UPDATE public.v1_deployment_release SET status = 'retired' WHERE status = 'active'");
            std::array<pg::PgParam, 3> rp = {pg::PgParam::text(rel_id), pg::PgParam::text(ver), pg::PgParam::text(sha)};
            db.execute(
                "INSERT INTO public.v1_deployment_release (release_id, version, git_sha, status, activated_at) "
                "VALUES ($1, $2, $3, 'active', pg_catalog.clock_timestamp()) "
                "ON CONFLICT (release_id) DO UPDATE SET version = EXCLUDED.version, git_sha = EXCLUDED.git_sha, "
                "status = 'active', activated_at = pg_catalog.clock_timestamp()", rp);
            std::array<pg::PgParam, 1> fp = {pg::PgParam::text(rel_id)};
            next_epoch = db.scalar(
                "UPDATE public.v1_deployment_fence SET active_release_id = $1, fence_epoch = fence_epoch + 1, "
                "updated_at = pg_catalog.clock_timestamp() WHERE singleton RETURNING fence_epoch", fp)->as_i64(1);
            record_v1_audit_event(runtime, &db, "admin", admin.handle_or_name, "admin", "deployment.activate", "release", rel_id, "ok");
        });
        ct_state().active_release = rel_id;
        json::Object o;
        o.emplace_back("activated", true);
        o.emplace_back("releaseId", rel_id);
        o.emplace_back("fenceEpoch", next_epoch);
        return aeds_json_resp(json::Value(std::move(o)));
    }, {RatePolicy::Command, true});

    router.add(Method::Post, "/api/ops/deployment/drain", [&runtime](const http::Request& req) {
        auto doc = decode_json_or_aeds_body(req);
        std::string rel_id = doc.find("releaseId") ? std::string(doc.find("releaseId")->as_str()) : ct_state().active_release;
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, false);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 1> p = {pg::PgParam::text(rel_id)};
            db.execute("UPDATE public.v1_deployment_release SET status = 'draining', drained_at = pg_catalog.clock_timestamp() WHERE release_id = $1", p);
            record_v1_audit_event(runtime, &db, "admin", admin.handle_or_name, "admin", "deployment.drain", "release", rel_id, "ok");
        });
        json::Object o;
        o.emplace_back("draining", true);
        o.emplace_back("releaseId", rel_id);
        return aeds_json_resp(json::Value(std::move(o)));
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
            std::array<pg::PgParam, 1> p = {pg::PgParam::boolean(next_ro)};
            next_epoch = db.scalar(
                "UPDATE public.v1_deployment_fence SET read_only_mode = $1, fence_epoch = fence_epoch + 1, "
                "updated_at = pg_catalog.clock_timestamp() WHERE singleton RETURNING fence_epoch", p)->as_i64(1);
            record_v1_audit_event(runtime, &db, "security", admin.handle_or_name, "admin",
                "deployment.fence.readonly", "fence", next_ro ? "enabled" : "disabled", "ok");
        });
        set_v1_read_only_circuit_breaker(next_ro);
        json::Object o;
        o.emplace_back("readOnlyMode", next_ro);
        o.emplace_back("circuitBreakerActive", is_v1_read_only_circuit_breaker());
        o.emplace_back("fenceEpoch", next_epoch);
        return aeds_json_resp(json::Value(std::move(o)));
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
        json::Object o;
        o.emplace_back("snapshotGeneration", snap ? snap->generation : std::int64_t{0});
        o.emplace_back("publishedArticles", static_cast<std::int64_t>(snap ? snap->articles.size() : 0));
        o.emplace_back("prewarmedArticles", static_cast<std::int64_t>(snap ? snap->prewarmed_articles.size() : 0));
        o.emplace_back("l1Entries", static_cast<std::int64_t>(cs.l1_entries));
        o.emplace_back("l1Hits", static_cast<std::int64_t>(cs.l1_hits));
        o.emplace_back("l2Hits", static_cast<std::int64_t>(cs.l2_hits));
        o.emplace_back("misses", static_cast<std::int64_t>(cs.misses));
        o.emplace_back("invalidations", static_cast<std::int64_t>(cs.invalidations));
        o.emplace_back("redisEnabled", st.redis_client && st.redis_client->enabled());
        o.emplace_back("availableMemoryBytes", static_cast<std::int64_t>(sys::available_memory_bytes()));
        return aeds_json_resp(json::Value(std::move(o)));
    }, {RatePolicy::Query, true});

    router.add(Method::Post, "/api/binary/author/cache/actions", [&runtime](const http::Request& req) {
        auto& st = ct_state();
        auto doc = decode_json_or_aeds_body(req);
        std::string action = doc.find("action") ? std::string(doc.find("action")->as_str()) : "warm";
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
        json::Object o;
        o.emplace_back("ok", true);
        o.emplace_back("action", action);
        o.emplace_back("snapshotGeneration", snap ? snap->generation : std::int64_t{0});
        return aeds_json_resp(json::Value(std::move(o)));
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
        json::Object o;
        o.emplace_back("ok", one.has_value() && runtime.lease.is_current());
        o.emplace_back("nodeId", st.active_node_id);
        o.emplace_back("leaseCurrent", runtime.lease.is_current());
        o.emplace_back("dbLatencyMs", db_ms);
        o.emplace_back("redisEnabled", st.redis_client && st.redis_client->enabled());
        o.emplace_back("redisHealthy", redis_ok);
        o.emplace_back("otlpEnabled", st.otlp.enabled);
        o.emplace_back("otlpExportsOk", static_cast<std::int64_t>(st.otlp_exports_ok.load(std::memory_order_relaxed)));
        o.emplace_back("readOnlyCircuitBreaker", is_v1_read_only_circuit_breaker());
        o.emplace_back("uptimeMs", unix_ms_now() - runtime.started_at_ms);
        o.emplace_back("snapshotGeneration", snap ? snap->generation : std::int64_t{0});
        o.emplace_back("availableMemoryBytes", static_cast<std::int64_t>(sys::available_memory_bytes()));
        return aeds_json_resp(json::Value(std::move(o)));
    };
    router.add(Method::Get, "/api/ops/health/ready-detail", health_detail_handler, {RatePolicy::Query, true});
    router.add(Method::Get, "/api/binary/author/ops/health", health_detail_handler, {RatePolicy::Query, true});

    router.add(Method::Get, "/api/binary/author/ops/backup", [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        auto tcnt = conn.get().scalar("SELECT COUNT(*) FROM pg_catalog.pg_class c JOIN pg_catalog.pg_namespace n ON n.oid=c.relnamespace WHERE n.nspname='public' AND c.relkind='r'")->as_i64(0);
        auto dbsz = conn.get().scalar("SELECT pg_database_size(current_database())")->as_i64(0);
        auto cp = conn.get().query("SELECT id, seq_to, encode(tip_sha256, 'hex') FROM public.v1_audit_checkpoint ORDER BY id DESC LIMIT 1");
        json::Object o;
        o.emplace_back("tableCount", tcnt);
        o.emplace_back("databaseSizeBytes", dbsz);
        o.emplace_back("cliBackupCommand", "fsusblog-cli backup measure");
        o.emplace_back("latestAuditCheckpointId", cp.empty() ? std::int64_t{0} : cp[0][0].as_i64());
        o.emplace_back("latestAuditTipSha256", cp.empty() ? "" : cp[0][2].as_str());
        return aeds_json_resp(json::Value(std::move(o)));
    }, {RatePolicy::Query, true});

    router.add(Method::Get, "/api/binary/author/ops/dangerous-operations/policy", [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        json::Object o;
        o.emplace_back("requirePasskeyStepUp", true);
        o.emplace_back("requireDualControlModeration", true);
        o.emplace_back("offlineBreakGlassCliOnly", true);
        o.emplace_back("readOnlyCircuitBreaker", is_v1_read_only_circuit_breaker());
        return aeds_json_resp(json::Value(std::move(o)));
    }, {RatePolicy::Query, true});

    auto build_integrity_report = [](pg::PgConnection& db) {
        auto exp_chal = db.scalar("SELECT COUNT(*) FROM public.v1_security_challenge WHERE expires_at < pg_catalog.clock_timestamp()")->as_i64(0);
        auto exp_pow = db.scalar("SELECT COUNT(*) FROM public.scoped_pow_consumed WHERE expires_at < pg_catalog.clock_timestamp()")->as_i64(0);
        auto exp_sess = db.scalar("SELECT COUNT(*) FROM public.user_session WHERE expires_at < pg_catalog.clock_timestamp()")->as_i64(0);
        auto stale_nodes = db.scalar("SELECT COUNT(*) FROM public.v1_cluster_node WHERE last_heartbeat_at < pg_catalog.clock_timestamp() - INTERVAL '10 minutes'")->as_i64(0);
        json::Object o;
        o.emplace_back("healthy", true);
        o.emplace_back("expiredSecurityChallenges", exp_chal);
        o.emplace_back("expiredScopedPow", exp_pow);
        o.emplace_back("expiredReaderSessions", exp_sess);
        o.emplace_back("staleClusterNodes", stale_nodes);
        return json::Value(std::move(o));
    };
    router.add(Method::Get, "/api/binary/author/integrity", [&runtime, build_integrity_report](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        return aeds_json_resp(build_integrity_report(conn.get()));
    }, {RatePolicy::Query, true});
    router.add(Method::Get, "/api/binary/author/integrity/fix-preview", [&runtime, build_integrity_report](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        return aeds_json_resp(build_integrity_report(conn.get()));
    }, {RatePolicy::Query, true});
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
    // C. Public RUM Telemetry, Stats, Regions, Recent Comments & Author Analytics
    // =========================================================================
    router.add(Method::Post, "/api/binary/telemetry/rum", [&runtime](const http::Request& req) {
        auto doc = decode_json_or_aeds_body(req, 16384);
        std::string route = doc.find("route") ? std::string(doc.find("route")->as_str()) : "/";
        if (route.size() > 256) route.resize(256);
        double lcp = doc.find("lcpMs") ? doc.find("lcpMs")->as_f64(-1.0) : -1.0;
        double inp = doc.find("inpMs") ? doc.find("inpMs")->as_f64(-1.0) : -1.0;
        double cls = doc.find("cls") ? doc.find("cls")->as_f64(-1.0) : -1.0;
        double ttfb = doc.find("ttfbMs") ? doc.find("ttfbMs")->as_f64(-1.0) : -1.0;
        std::string ua = doc.find("uaFamily") ? std::string(doc.find("uaFamily")->as_str()) : "browser";
        std::string region = doc.find("region") ? std::string(doc.find("region")->as_str()) : "unknown";
        if (ua.size() > 64) ua.resize(64);
        if (region.size() > 16) region.resize(16);

        auto conn = runtime.pool.acquire(pg::DbClass::Background);
        std::int64_t bid = 0;
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 7> p = {
                pg::PgParam::text(route),
                (lcp >= 0.0) ? pg::PgParam::f64(lcp) : pg::PgParam::null(pg::oid::Float8),
                (inp >= 0.0) ? pg::PgParam::f64(inp) : pg::PgParam::null(pg::oid::Float8),
                (cls >= 0.0) ? pg::PgParam::i32(static_cast<std::int32_t>(std::lround(cls * 1000.0))) : pg::PgParam::null(pg::oid::Int4),
                (ttfb >= 0.0) ? pg::PgParam::f64(ttfb) : pg::PgParam::null(pg::oid::Float8),
                pg::PgParam::text(ua),
                pg::PgParam::text(region),
            };
            bid = db.scalar(
                "INSERT INTO public.v1_rum_beacon (route, lcp_ms, inp_ms, cls_x1000, ttfb_ms, ua_family, region) "
                "VALUES ($1, $2, $3, $4, $5, $6, $7) RETURNING id", p)->as_i64(0);
        });
        ct_state().rum_ingested.fetch_add(1, std::memory_order_relaxed);
        json::Object o;
        o.emplace_back("accepted", true);
        o.emplace_back("beaconId", bid);
        return aeds_json_resp(json::Value(std::move(o)));
    }, {RatePolicy::Command});

    router.add(Method::Get, "/api/binary/stats", [&runtime](const http::Request& /*req*/) {
        auto snap = runtime.publications.current();
        const auto [total_reads, total_comments] = [&] {
            auto conn = runtime.pool.acquire(pg::DbClass::PublicRead);
            const auto totals = conn->query(
                "SELECT (SELECT COALESCE(SUM(views), 0)::bigint FROM public.article_read_total), "
                "       (SELECT COUNT(*) FROM public.comment WHERE moderation_status = 1 AND NOT deleted)");
            return std::pair{totals[0][0].as_i64(), totals[0][1].as_i64()};
        }();
        json::Object o;
        o.emplace_back("publishedArticles", static_cast<std::int64_t>(snap ? snap->articles.size() : 0));
        o.emplace_back("categories", static_cast<std::int64_t>(snap ? snap->categories.size() : 0));
        o.emplace_back("tags", static_cast<std::int64_t>(snap ? snap->tags.size() : 0));
        o.emplace_back("totalReads", total_reads);
        o.emplace_back("approvedComments", total_comments);
        o.emplace_back("snapshotGeneration", snap ? snap->generation : std::int64_t{0});
        return aeds_json_resp(json::Value(std::move(o)));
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
            json::Object o;
            o.emplace_back("articleId", static_cast<std::int64_t>(r[0].as_i32()));
            o.emplace_back("commentId", r[1].as_i64());
            o.emplace_back("displayName", r[2].as_str());
            o.emplace_back("excerpt", r[3].as_str());
            o.emplace_back("createdAtUtc", format_iso8601_utc(r[4].as_unix_ms()));
            o.emplace_back("articleTitle", r[5].as_str());
            arr.emplace_back(std::move(o));
        }
        json::Object out; out.emplace_back("comments", std::move(arr));
        return aeds_json_resp(json::Value(std::move(out)));
    }, {RatePolicy::Query});

    router.add(Method::Get, "/api/binary/stats/regions", [&runtime](const http::Request& /*req*/) {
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
            json::Object o;
            o.emplace_back("region", r[0].as_str());
            o.emplace_back("hits", r[1].as_i64());
            arr.emplace_back(std::move(o));
        }
        json::Object out; out.emplace_back("regions", std::move(arr));
        return aeds_json_resp(json::Value(std::move(out)));
    }, {RatePolicy::Query});

    router.add(Method::Get, "/api/binary/author/analytics", [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        auto total_reads = conn.get().scalar("SELECT COALESCE(SUM(views), 0)::bigint FROM public.article_read_total")->as_i64(0);
        auto total_views = conn.get().scalar("SELECT COALESCE(SUM(views), 0)::bigint FROM public.site_traffic_daily")->as_i64(0);
        auto rum = conn.get().query(
            "SELECT COUNT(*)::bigint, COALESCE(AVG(lcp_ms), 0.0), COALESCE(AVG(inp_ms), 0.0), "
            "       COALESCE(AVG(cls_x1000), 0.0), COALESCE(AVG(ttfb_ms), 0.0) FROM public.v1_rum_beacon");
        auto top = conn.get().query(
            "SELECT a.id, a.title, COALESCE(rt.views, 0)::bigint "
            "FROM public.article a LEFT JOIN public.article_read_total rt ON rt.article_id = a.id "
            "WHERE NOT a.deleted AND a.published_revision IS NOT NULL ORDER BY 3 DESC, a.id DESC LIMIT 10");
        json::Array top_arr;
        for (const auto& r : top.rows) {
            json::Object t;
            t.emplace_back("articleId", static_cast<std::int64_t>(r[0].as_i32()));
            t.emplace_back("title", r[1].as_str());
            t.emplace_back("reads", r[2].as_i64());
            top_arr.emplace_back(std::move(t));
        }
        json::Object rum_obj;
        rum_obj.emplace_back("beacons", rum.empty() ? std::int64_t{0} : rum[0][0].as_i64());
        rum_obj.emplace_back("avgLcpMs", rum.empty() ? 0.0 : rum[0][1].as_f64(0.0));
        rum_obj.emplace_back("avgInpMs", rum.empty() ? 0.0 : rum[0][2].as_f64(0.0));
        rum_obj.emplace_back("avgCls", rum.empty() ? 0.0 : (rum[0][3].as_f64(0.0) / 1000.0));
        rum_obj.emplace_back("avgTtfbMs", rum.empty() ? 0.0 : rum[0][4].as_f64(0.0));

        json::Object o;
        o.emplace_back("totalReads", total_reads);
        o.emplace_back("siteTrafficViews", total_views);
        o.emplace_back("rum", std::move(rum_obj));
        o.emplace_back("topArticles", std::move(top_arr));
        return aeds_json_resp(json::Value(std::move(o)));
    }, {RatePolicy::Query, true});
}

} // namespace fsus::server
