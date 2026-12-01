import std;
import fsus.types;
import fsus.sys;
import fsus.crypto;
import fsus.aeds;
import fsus.pg;
import fsus.http;
import fsus.server.context;
import fsus.server.domains;

int main(int argc, char** argv) {
    using namespace fsus;

    try {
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
        std::size_t pool_size = 32;
        if (auto value = sys::getenv_opt("FSUSBLOG_DB_POOL_SIZE")) {
            auto [end, err] = std::from_chars(value->data(), value->data() + value->size(), pool_size);
            if (err != std::errc{} || end != value->data() + value->size() || pool_size == 0 || pool_size > 128) {
                throw std::runtime_error("FSUSBLOG_DB_POOL_SIZE must be an integer from 1 to 128.");
            }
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

        // Bind HMAC cursor key before initial snapshot build so pre-encoded Home10/20 & Archive10 cursors are signed
        publications.set_cursor_key(runtime.cursor_key);
        (void)publications.rebuild_from_db(pool, pg::DbClass::Background);

        http::Router router;
        server::map_public_and_media_endpoints(router, runtime);
        server::map_identity_authoring_community_admin_endpoints(router, runtime);

        router.set_fallback([](const http::Request& req) {
            if (req.path == "/api" || req.path.starts_with("/api/")) {
                return http::Response::aeds_error(404, "Unknown API route.", {}, req.trace_id);
            }
            return http::Response::text("Not found.", 404, "text/plain; charset=utf-8");
        });

        http::RequestPipelineConfig pipe_cfg;
        pipe_cfg.lease_is_current = [&lease]() { return lease.is_current(); };
        pipe_cfg.trust_loopback_proxy = caps.trust_loopback_proxy;
        pipe_cfg.public_media_enabled = !caps.public_media_root.empty();
        pipe_cfg.has_publication_proofs = caps.native_v2_signing_enabled;
        pipe_cfg.public_origin_scheme = caps.public_scheme;
        pipe_cfg.public_origin_authority = caps.public_authority;
        pipe_cfg.admin_origin_scheme = caps.admin_scheme;
        pipe_cfg.admin_origin_authority = caps.admin_authority;
        pipe_cfg.admin_enabled = caps.admin_enabled;
        pipe_cfg.web_dist_dir = caps.web_dist_dir;
        pipe_cfg.pre_route_shield = [](const http::Request& req) {
            return server::evaluate_v1_waf_shield(req);
        };
        if (caps.site_traffic_collect || caps.site_traffic) {
            struct RegionRule { IpCidrTable table; std::string code; };
            auto region_rules = std::make_shared<std::vector<RegionRule>>();
            if (!caps.traffic_regions_path.empty() && sys::stat_path(caps.traffic_regions_path).exists) {
                std::ifstream rf(caps.traffic_regions_path);
                std::unordered_map<std::string, std::vector<std::string>> by_code;
                std::string line;
                while (std::getline(rf, line)) {
                    if (line.empty() || line[0] == '#') continue;
                    auto comma = line.find(',');
                    if (comma == std::string::npos) continue;
                    std::string cidr = line.substr(0, comma);
                    std::string code = line.substr(comma + 1);
                    while (!code.empty() && (code.back() == '\r' || code.back() == ' ')) code.pop_back();
                    if (!cidr.empty() && !code.empty()) by_code[code].push_back(std::move(cidr));
                }
                for (const auto& [code, cidrs] : by_code) {
                    RegionRule rr;
                    rr.code = code;
                    for (const auto& c : cidrs) (void)rr.table.add_cidr_v4(c);
                    rr.table.finalize();
                    region_rules->push_back(std::move(rr));
                }
            }
            pipe_cfg.observe_traffic = [&runtime, region_rules](const http::Request& req, int status) {
                if (status == 200 && (req.method == http::Method::Get || req.method == http::Method::Head) && runtime.traffic_agg) {
                    const std::string_view p = req.path;
                    // Count public HTML document views only (V2 parity)
                    if (p.starts_with("/api/") || p.starts_with("/admin") || p.starts_with("/feed/") ||
                        p.starts_with("/public-media/") || p.starts_with("/health") || p.starts_with("/ready") ||
                        p == "/robots.txt" || p.starts_with("/sitemap") || p == "/manifest.webmanifest") {
                        return;
                    }
                    std::string region = "unknown";
                    if (auto ip4 = IpCidrTable::parse_ipv4(req.remote_ip)) {
                        for (const auto& rr : *region_rules) {
                            if (rr.table.contains_v4(*ip4)) {
                                region = rr.code;
                                break;
                            }
                        }
                    }
                    runtime.traffic_agg->record_hit(region);
                }
            };
        }

        bool enable_http2 = true;
        if (auto h2_env = sys::getenv_opt("FSUSBLOG_HTTP2"); h2_env && !h2_env->empty()) {
            if (*h2_env == "1" || *h2_env == "true" || *h2_env == "TRUE" || *h2_env == "yes") {
                enable_http2 = true;
            } else if (*h2_env == "0" || *h2_env == "false" || *h2_env == "FALSE" || *h2_env == "no") {
                enable_http2 = false;
            } else {
                throw std::runtime_error("Invalid boolean environment variable FSUSBLOG_HTTP2.");
            }
        }
        if (sys::getenv_opt("FSUSBLOG_H2_SHARED_LOOPBACK") == "1" && !enable_http2) {
            throw std::runtime_error("Conflicting HTTP/2 configuration: FSUSBLOG_H2_SHARED_LOOPBACK=1 requires FSUSBLOG_HTTP2=1.");
        }
        if (sys::getenv_opt("FSUSBLOG_H2_LOOPBACK_PORT")) {
            throw std::runtime_error("FSUSBLOG_H2_LOOPBACK_PORT is retired; HTTP/2 (h2c) is served natively on the main listener port.");
        }
        pipe_cfg.enable_http2 = enable_http2;

        server::BackgroundWorkers workers(runtime);
        workers.start();

        http::HttpServer http_server(router, std::move(pipe_cfg));
        http_server.bind_and_start(bind_host, bind_port, 0);

        auto snap = publications.current();
        std::cout << std::format(
            "[fsusblog-server] Listening on {}:{} (protocols={}, generation={}, articles={}, tables={})\n",
            bind_host,
            http_server.bound_port(),
            enable_http2 ? "http/1.1+ws+h2c" : "http/1.1+ws",
            snap ? snap->generation : 0,
            snap ? snap->articles.size() : 0,
            schema_report.table_count);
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
