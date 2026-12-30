import std;
import fsus.types;
import fsus.sys;
import fsus.secure_mem;
import fsus.crypto;
import fsus.pqc;
import fsus.keystore;
import fsus.tls;
import fsus.aeds;
import fsus.pg;
import fsus.http;
import fsus.server.context;
import fsus.server.domains;

int main(int argc, char** argv) {
    using namespace fsus;

    try {
        sec::harden_process_memory();
        (void)pqc::run_power_on_self_tests(false);
        std::string bind_host = sys::getenv_opt("FSUSBLOG_BIND_HOST").value_or("127.0.0.1");
        std::uint16_t bind_port = 5080;
        if (auto p_env = sys::getenv_opt("FSUSBLOG_PORT")) {
            int pv = std::stoi(*p_env);
            if (pv < 0 || pv > 65535) throw std::runtime_error("Invalid FSUSBLOG_PORT.");
            bind_port = static_cast<std::uint16_t>(pv);
        } else if (auto p2_env = sys::getenv_opt("PORT")) {
            int pv = std::stoi(*p2_env);
            if (pv < 0 || pv > 65535) throw std::runtime_error("Invalid PORT.");
            bind_port = static_cast<std::uint16_t>(pv);
        }

        for (int i = 1; i < argc; ++i) {
            std::string_view arg(argv[i]);
            if (arg == "--host" && i + 1 < argc) {
                bind_host = argv[++i];
            } else if (arg == "--port" && i + 1 < argc) {
                int pv = std::stoi(argv[++i]);
                if (pv < 0 || pv > 65535) throw std::runtime_error("Invalid --port value.");
                bind_port = static_cast<std::uint16_t>(pv);
            }
        }

        auto caps = server::SiteCapabilities::from_environment();
        auto pg_cfg = pg::PgConnectionConfig::parse(caps.db_connection_string);
        auto parse_bool_env = [](const char* name, bool default_val) -> bool {
            if (auto env = sys::getenv_opt(name); env && !env->empty()) {
                if (*env == "1" || *env == "true" || *env == "TRUE" || *env == "yes") return true;
                if (*env == "0" || *env == "false" || *env == "FALSE" || *env == "no") return false;
                throw std::runtime_error(std::format("Invalid boolean environment variable {}.", name));
            }
            return default_val;
        };
        auto parse_size_env = [](const char* name, std::size_t default_val, std::size_t min_v, std::size_t max_v) -> std::size_t {
            if (auto env = sys::getenv_opt(name); env && !env->empty()) {
                std::size_t parsed = 0;
                auto [end, err] = std::from_chars(env->data(), env->data() + env->size(), parsed);
                if (err != std::errc{} || end != env->data() + env->size() || parsed < min_v || parsed > max_v) {
                    throw std::runtime_error(std::format("{} must be an integer from {} to {}.", name, min_v, max_v));
                }
                return parsed;
            }
            return default_val;
        };

        const std::size_t pool_size = parse_size_env("FSUSBLOG_DB_POOL_SIZE", 32, 1, 128);
        const bool enable_http2 = parse_bool_env("FSUSBLOG_HTTP2", true);
        if (sys::getenv_opt("FSUSBLOG_H2_SHARED_LOOPBACK") == "1" && !enable_http2) {
            throw std::runtime_error("Conflicting HTTP/2 configuration: FSUSBLOG_H2_SHARED_LOOPBACK=1 requires FSUSBLOG_HTTP2=1.");
        }
        if (sys::getenv_opt("FSUSBLOG_H2_LOOPBACK_PORT")) {
            throw std::runtime_error("FSUSBLOG_H2_LOOPBACK_PORT is retired; HTTP/2 (h2c) is served natively on the main listener port.");
        }
        const bool adaptive_transport = parse_bool_env("FSUSBLOG_ADAPTIVE_TRANSPORT", true);
        const std::size_t h2_max_streams = parse_size_env("FSUSBLOG_H2_MAX_STREAMS", 64, 4, 64);
        const std::size_t io_threads = parse_size_env("FSUSBLOG_IO_THREADS", 0, 0, 32);
        const std::size_t work_threads = parse_size_env("FSUSBLOG_WORK_THREADS", 0, 0, 128);

        // Native Full-Chain PQ-TLS 1.3 (TCP HTTPS/h2 + UDP QUIC/HTTP3) — validated fail-closed before DB connect
        const auto tls_cert_path = sys::getenv_opt("FSUSBLOG_TLS_CERT_PATH");
        const auto tls_key_path = sys::getenv_opt("FSUSBLOG_TLS_KEY_PATH");
        const bool has_cert = tls_cert_path && !tls_cert_path->empty();
        const bool has_key = tls_key_path && !tls_key_path->empty();
        if (has_cert != has_key) {
            throw std::runtime_error("FSUSBLOG_TLS_CERT_PATH and FSUSBLOG_TLS_KEY_PATH must both be set.");
        }
        const bool enable_tcp_tls = has_cert && has_key;
        const bool enable_http3 = parse_bool_env("FSUSBLOG_HTTP3", enable_tcp_tls);
        const bool tls_pq_only = parse_bool_env("FSUSBLOG_TLS_PQ_ONLY", false);
        const bool advertise_alt_svc = parse_bool_env("FSUSBLOG_ALT_SVC", true);
        const std::uint16_t http3_port = static_cast<std::uint16_t>(parse_size_env("FSUSBLOG_HTTP3_PORT", 0, 0, 65535));
        const std::size_t http3_reactors = parse_size_env("FSUSBLOG_HTTP3_REACTORS", 1, 1, 4);
        std::shared_ptr<const crypto::TlsIdentity> tls_identity;
        if (enable_http3 && (!has_cert || !has_key)) {
            throw std::runtime_error(
                "FSUSBLOG_HTTP3=1 requires both FSUSBLOG_TLS_CERT_PATH and FSUSBLOG_TLS_KEY_PATH (ML-DSA-65, P-256, or Ed25519).");
        }
        if (enable_tcp_tls) {
            auto read_pem_file = [](const std::string& p, std::size_t cap) -> std::vector<std::uint8_t> {
                std::ifstream ifs(p, std::ios::binary);
                if (!ifs) throw std::runtime_error(std::format("Cannot open TLS file: {}", p));
                std::vector<std::uint8_t> data((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
                if (data.empty() || data.size() > cap) {
                    throw std::runtime_error(std::format("Invalid TLS file size: {}", p));
                }
                return data;
            };
            const auto cert_raw = read_pem_file(*tls_cert_path, 512 * 1024);
            const auto key_raw = read_pem_file(*tls_key_path, 128 * 1024);
            const std::string_view cert_pem(reinterpret_cast<const char*>(cert_raw.data()), cert_raw.size());
            keystore::MasterKeyring env_keyring;
            env_keyring.load_from_environment();
            auto loaded = tls::load_tls_identity_any(
                cert_pem, key_raw, env_keyring.has_primary_kek() ? &env_keyring : nullptr);
            if (!loaded) {
                throw std::runtime_error(
                    "Failed to parse TLS certificate/key (supported private keys: ML-DSA-65, ECDSA P-256, Ed25519 PEM/DER, or EnvelopeV3).");
            }
            tls_identity = std::make_shared<crypto::TlsIdentity>(std::move(*loaded));
        }


        pg::InstanceLease lease(pg_cfg);
        pg::SchemaAdmission admission{
            .article_summary = true,
            .document_exports = caps.document_export_tasks,
            .admin_identity = caps.admin_enabled,
        };
        auto schema_report = lease.start(admission);
        if (!schema_report.ok) {
            for (const auto& err : schema_report.errors) {
                std::cerr << "[fsusblog-server] Schema admission rejected: " << err << "\n";
            }
            return 1;
        }

        pg::PgPool pool(pg_cfg, pool_size);
        pool.prewarm(4);
        pg::PgQueryScheduler query_scheduler(pool_size);
        server::Publications publications(caps, lease);
        server::InboxStreamHub inbox_hub;
        Uuid inst_id{};
        crypto::fill_random(inst_id.bytes);
        inst_id.bytes[6] = static_cast<std::uint8_t>((inst_id.bytes[6] & 0x0Fu) | 0x40u);
        inst_id.bytes[8] = static_cast<std::uint8_t>((inst_id.bytes[8] & 0x3Fu) | 0x80u);

        server::ServerRuntimeContext runtime{
            .capabilities = caps,
            .lease = lease,
            .pool = pool,
            .publications = publications,
            .inbox_hub = inbox_hub,
            .instance_id = inst_id,
            .started_at_ms = unix_ms_now(),
            .query_scheduler = &query_scheduler,
        };
        crypto::fill_random(runtime.cursor_key);
        crypto::fill_random(runtime.pow_hmac_key);
        crypto::fill_random(runtime.passkey_state_key);
        crypto::fill_random(runtime.read_ticket_key);
        runtime.init_security_providers();

        // Bind HMAC cursor key before initial snapshot build so pre-encoded Home10/20 & Archive10 cursors are signed
        publications.set_cursor_key(runtime.cursor_key);
        (void)server::recover_abandoned_publication_media_staging(runtime, true);
        (void)publications.rebuild_from_db(pool, pg::DbClass::Background);

        // Compile persisted moderation rules before accepting comment or admin requests.
        // Startup fails closed if PostgreSQL cannot supply the active policy.
        {
            auto conn = pool.acquire(pg::DbClass::Background);
            server::prewarm_moderation_filter(conn.get());
        }

        http::Router router;
        server::map_public_and_media_endpoints(router, runtime);
        server::map_identity_authoring_community_admin_endpoints(router, runtime);

        router.set_fallback([](const http::Request& req) {
            if (req.path == "/api" || req.path.starts_with("/api/")) {
                return http::Response::aeds_error(404, "Unknown API route.", {}, req.trace_id);
            }
            return http::Response::text("Not found.", 404, "text/plain; charset=utf-8");
        }, http::RouteMetadata{http::RatePolicy::None, false, false, true, false, true});

        http::RequestPipelineConfig pipe_cfg;
        pipe_cfg.lease_is_current = [&lease]() { return lease.is_current(); };
        pipe_cfg.lease_valid_until_ns = lease.valid_until_ns_ptr();
        pipe_cfg.trust_loopback_proxy = caps.trust_loopback_proxy;
        pipe_cfg.public_media_enabled = !caps.public_media_root.empty();
        pipe_cfg.has_publication_proofs = caps.native_v2_signing_enabled;
        pipe_cfg.public_origin_scheme = caps.public_scheme;
        pipe_cfg.public_origin_authority = caps.public_authority;
        pipe_cfg.admin_enabled = caps.admin_enabled;
        pipe_cfg.web_dist_dir = caps.web_dist_dir;
        pipe_cfg.pre_route_shield_into = &server::evaluate_v1_waf_shield_into;
        if (caps.admin_enabled) {
            try {
                auto conn = pool.acquire(pg::DbClass::AuthSession);
                runtime.refresh_active_admin_sessions(conn.get());
            } catch (...) {}
        }
        std::string normalized_public_host = caps.public_authority
            ? server::normalize_traffic_host(*caps.public_authority)
            : std::string{};
        struct TrafficObserveCtx {
            const server::ServerRuntimeContext* rt = nullptr;
            const std::string* normalized_public_host = nullptr;
        };
        TrafficObserveCtx traffic_observe_ctx{&runtime, &normalized_public_host};
        if (caps.site_traffic_collect || caps.site_traffic) {
            if (!caps.traffic_regions_path.empty() && runtime.traffic_regions && runtime.traffic_agg) {
                (void)runtime.traffic_regions->load_from_file(caps.traffic_regions_path, *runtime.traffic_agg);
            }
            pipe_cfg.observe_traffic_ctx = &traffic_observe_ctx;
            pipe_cfg.observe_traffic_fn = [](void* ctx, const http::Request& req, int status) noexcept {
                const auto* tctx = static_cast<const TrafficObserveCtx*>(ctx);
                const auto* rt = tctx->rt;
                if (status != 200 || (req.method != http::Method::Get && req.method != http::Method::Head) ||
                    !rt->traffic_agg) {
                    return;
                }
                // Filter path eligibility FIRST (O(1) zero-alloc) before running SHA-384 admin cookie check
                // or GeoIP lookup so /api/* and /assets/* traffic pays ~3 ns instead of full SHA-384 + GeoIP.
                const auto feed_kind = server::classify_feed_path(req.path);
                char norm_path_buf[64];
                std::optional<std::string_view> norm_path;
                if (!feed_kind) {
                    norm_path = server::normalize_public_traffic_path_into(req.path, norm_path_buf);
                    if (!norm_path) return;
                }
                if (rt->is_active_admin_request(req)) {
                    return;
                }
                const std::string_view ua = req.header("User-Agent").value_or("");
                const std::size_t region_idx = rt->traffic_regions
                    ? (req.has_remote_ipv4 ? rt->traffic_regions->lookup_v4(req.remote_ipv4)
                                           : rt->traffic_regions->lookup(req.remote_ip))
                    : 0u;

                // 1. Feed subscriptions (/feed/rss.xml, /feed/atom.xml, /feed/feed.json, and aliases)
                if (feed_kind) {
                    const auto client = server::classify_user_agent(ua);
                    const std::string_view feed_path = (*feed_kind == "rss")
                        ? std::string_view("/feed/rss.xml")
                        : ((*feed_kind == "atom") ? std::string_view("/feed/atom.xml") : std::string_view("/feed/feed.json"));
                    server::TrafficObservation obs{};
                    obs.region_idx = region_idx;
                    obs.path = feed_path;
                    obs.domain = *feed_kind;
                    obs.remote_ip = req.remote_ip;
                    obs.channel = server::TrafficChannel::Feed;
                    obs.device = server::TrafficDevice::Other;
                    obs.browser = (client.browser == server::TrafficBrowser::Bot)
                        ? server::TrafficBrowser::Bot
                        : server::TrafficBrowser::FeedReader;
                    obs.is_bot = true;
                    obs.record_referrer = true;
                    rt->traffic_agg->record_observation(obs);
                    return;
                }

                // 2. Canonical public HTML document views (zero heap allocation on hot path)
                const auto client = server::classify_user_agent(ua);
                char own_host_buf[128];
                std::string_view own_host = *tctx->normalized_public_host;
                if (own_host.empty() && !req.host.empty()) {
                    std::string_view raw = req.host;
                    while (!raw.empty() && (raw.front() == ' ' || raw.front() == '\t')) raw.remove_prefix(1);
                    while (!raw.empty() && (raw.back() == ' ' || raw.back() == '\t')) raw.remove_suffix(1);
                    if (const auto colon = raw.find(':'); colon != std::string_view::npos) raw = raw.substr(0, colon);
                    if (raw.size() <= sizeof(own_host_buf)) {
                        std::size_t olen = 0;
                        for (char c : raw) own_host_buf[olen++] = (c >= 'A' && c <= 'Z') ? static_cast<char>(c + ('a' - 'A')) : c;
                        while (olen > 0 && own_host_buf[olen - 1] == '.') --olen;
                        own_host = std::string_view(own_host_buf, olen);
                        if (own_host.starts_with("www.") && own_host.size() > 4) own_host.remove_prefix(4);
                    }
                }
                char ref_buf[128];
                server::TrafficChannel ref_channel = server::TrafficChannel::Direct;
                const std::string_view ref_domain = server::classify_referrer_into(
                    req.header("Referer").value_or(""), own_host, ref_buf, ref_channel);

                server::TrafficObservation obs{};
                obs.region_idx = region_idx;
                obs.path = *norm_path;
                obs.domain = ref_domain;
                obs.remote_ip = req.remote_ip;
                obs.channel = ref_channel;
                obs.device = client.device;
                obs.browser = client.browser;
                obs.is_bot = client.is_bot;
                obs.record_referrer = !client.is_bot;
                rt->traffic_agg->record_observation(obs);
            };
        }

        pipe_cfg.enable_http2 = enable_http2;
        pipe_cfg.enable_http3 = enable_http3;
        pipe_cfg.enable_tcp_tls = enable_tcp_tls;
        pipe_cfg.tls_pq_only = tls_pq_only;
        pipe_cfg.http3_port = http3_port;
        pipe_cfg.http3_reactors = http3_reactors;
        pipe_cfg.tls_identity = tls_identity;
        pipe_cfg.advertise_alt_svc = advertise_alt_svc;
        pipe_cfg.adaptive_transport = adaptive_transport;
        pipe_cfg.reactor_affinity = caps.reactor_affinity;
        pipe_cfg.busy_poll_us = caps.busy_poll_us;
        pipe_cfg.ktls_tx = caps.ktls_tx;
        pipe_cfg.msg_zerocopy = caps.msg_zerocopy;
        pipe_cfg.h2_max_concurrent_streams = static_cast<std::uint32_t>(h2_max_streams);
        pipe_cfg.work_threads = work_threads;

        server::BackgroundWorkers workers(runtime);
        workers.start();

        http::HttpServer http_server(router, std::move(pipe_cfg));
        http_server.bind_and_start(bind_host, bind_port, io_threads);

        auto snap = publications.current();
        std::string protos = enable_http2 ? "http/1.1+ws+h2c" : "http/1.1+ws";
        if (http_server.bound_http3_port() != 0) protos += "+h3";
        std::cout << std::format(
            "[fsusblog-server] Listening on {}:{} (protocols={}, h3={}, adaptive={}, h2_max_streams={}, generation={}, articles={}, tables={})\n",
            bind_host,
            http_server.bound_port(),
            protos,
            http_server.bound_http3_port() != 0 ? std::format("udp:{}", http_server.bound_http3_port()) : std::string("off"),
            adaptive_transport ? "on" : "off",
            h2_max_streams,
            snap ? snap->generation : 0,
            snap ? snap->articles.size() : 0,
            schema_report.table_count);
        if (enable_http3 && http3_reactors > 1) {
            std::cout << std::format("[fsusblog-server] HTTP/3 UDP reactors: requested={}, active={}.\n",
                                     http3_reactors, http_server.stats().h3_udp_shards);
        }
        std::cout.flush();

        std::atomic<bool> stop_flag{false};
        sys::install_termination_handlers(&stop_flag);
        http_server.run_until_stopped(stop_flag);

        workers.stop();
        http_server.stop();
        query_scheduler.stop();
        lease.stop();
        return 0;
    } catch (const std::exception& ex) {
        std::cerr << "[fsusblog-server] Fatal: " << ex.what() << "\n";
        return 1;
    }
}
