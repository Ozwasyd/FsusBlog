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
        pipe_cfg.lease_valid_until_ns = lease.valid_until_ns_ptr();
        pipe_cfg.trust_loopback_proxy = caps.trust_loopback_proxy;
        pipe_cfg.public_media_enabled = !caps.public_media_root.empty();
        pipe_cfg.has_publication_proofs = caps.native_v2_signing_enabled;
        pipe_cfg.public_origin_scheme = caps.public_scheme;
        pipe_cfg.public_origin_authority = caps.public_authority;
        pipe_cfg.admin_enabled = caps.admin_enabled;
        pipe_cfg.web_dist_dir = caps.web_dist_dir;
        pipe_cfg.pre_route_shield_into = &server::evaluate_v1_waf_shield_into;
        struct TrafficObserverState {
            struct Interval {
                std::uint32_t lo = 0;
                std::uint32_t hi = 0;
                std::uint32_t region_idx = 0;
            };
            struct BucketSlice {
                std::uint32_t begin = 0;
                std::uint32_t end = 0;
            };
            server::ServerRuntimeContext* runtime = nullptr;
            std::vector<Interval> intervals;
            // O(1) /16 L1 table: bit 31 clear => direct region_idx (0 = unknown);
            // bit 31 set => index into l1_slices for a small sub-slice binary search.
            std::vector<std::uint32_t> l1_direct;
            std::vector<BucketSlice> l1_slices;

            [[nodiscard]] std::size_t lookup_v4(std::uint32_t ip) const noexcept {
                if (l1_direct.empty()) return 0;
                const std::uint32_t entry = l1_direct[ip >> 16];
                if ((entry & 0x80000000u) == 0u) [[likely]] return entry;
                const auto slice = l1_slices[entry & 0x7FFFFFFFu];
                std::size_t lo = slice.begin;
                std::size_t hi = slice.end;
                while (lo < hi) {
                    const std::size_t mid = lo + ((hi - lo) >> 1);
                    if (intervals[mid].lo <= ip) lo = mid + 1;
                    else hi = mid;
                }
                if (lo == slice.begin) return 0;
                const auto& iv = intervals[lo - 1];
                return (ip <= iv.hi) ? iv.region_idx : 0;
            }
        };
        TrafficObserverState traffic_observer{&runtime, {}, {}, {}};
        if (caps.site_traffic_collect || caps.site_traffic) {
            if (!caps.traffic_regions_path.empty() && sys::stat_path(caps.traffic_regions_path).exists) {
                struct RawCidr {
                    std::uint32_t lo = 0;
                    std::uint32_t hi = 0;
                    std::uint32_t region_idx = 0;
                };
                std::ifstream rf(caps.traffic_regions_path);
                std::unordered_map<std::string, std::uint32_t> region_ids;
                std::vector<RawCidr> raw_cidrs;
                std::string line;
                while (std::getline(rf, line)) {
                    if (line.empty() || line[0] == '#') continue;
                    auto comma = line.find(',');
                    if (comma == std::string::npos) continue;
                    std::string_view cidr_sv(line.data(), comma);
                    std::string code = line.substr(comma + 1);
                    while (!code.empty() && (code.back() == '\r' || code.back() == ' ')) code.pop_back();
                    if (cidr_sv.empty() || code.empty()) continue;
                    auto slash = cidr_sv.find('/');
                    std::string_view ip_part = (slash == std::string_view::npos) ? cidr_sv : cidr_sv.substr(0, slash);
                    int prefix = 32;
                    if (slash != std::string_view::npos) {
                        auto psv = cidr_sv.substr(slash + 1);
                        auto [p, ec] = std::from_chars(psv.data(), psv.data() + psv.size(), prefix);
                        if (ec != std::errc{} || p != psv.data() + psv.size() || prefix < 0 || prefix > 32) continue;
                    }
                    auto ip = IpCidrTable::parse_ipv4(ip_part);
                    if (!ip) continue;
                    auto [it, inserted] = region_ids.emplace(code, 0u);
                    if (inserted) {
                        it->second = static_cast<std::uint32_t>(
                            runtime.traffic_agg ? runtime.traffic_agg->register_region(code) : 0u);
                    }
                    const std::uint32_t mask = (prefix == 0) ? 0u : (~0u << (32 - prefix));
                    const std::uint32_t lo = *ip & mask;
                    const std::uint32_t hi = lo | (~mask);
                    raw_cidrs.push_back(RawCidr{lo, hi, it->second});
                }
                if (!raw_cidrs.empty()) {
                    // Build disjoint longest-prefix-first interval table in O(N log N).
                    std::sort(raw_cidrs.begin(), raw_cidrs.end(), [](const RawCidr& a, const RawCidr& b) {
                        return a.lo < b.lo || (a.lo == b.lo && a.hi < b.hi);
                    });
                    std::vector<std::uint64_t> pts;
                    pts.reserve(raw_cidrs.size() * 2);
                    for (const auto& rc : raw_cidrs) {
                        pts.push_back(rc.lo);
                        pts.push_back(static_cast<std::uint64_t>(rc.hi) + 1ULL);
                    }
                    std::sort(pts.begin(), pts.end());
                    pts.erase(std::unique(pts.begin(), pts.end()), pts.end());

                    struct ActiveEntry {
                        std::uint32_t span = 0;
                        std::uint32_t hi = 0;
                        std::uint32_t region_idx = 0;
                        bool operator>(const ActiveEntry& o) const noexcept { return span > o.span; }
                    };
                    std::priority_queue<ActiveEntry, std::vector<ActiveEntry>, std::greater<ActiveEntry>> active;
                    std::size_t ri = 0;
                    for (std::size_t pi = 0; pi + 1 < pts.size(); ++pi) {
                        const std::uint64_t seg_lo = pts[pi];
                        const std::uint64_t seg_hi = pts[pi + 1] - 1ULL;
                        while (ri < raw_cidrs.size() && raw_cidrs[ri].lo == seg_lo) {
                            const auto& rc = raw_cidrs[ri++];
                            active.push(ActiveEntry{rc.hi - rc.lo, rc.hi, rc.region_idx});
                        }
                        while (!active.empty() && active.top().hi < seg_lo) active.pop();
                        if (active.empty()) continue;
                        const std::uint32_t reg = active.top().region_idx;
                        if (!traffic_observer.intervals.empty() &&
                            traffic_observer.intervals.back().region_idx == reg &&
                            static_cast<std::uint64_t>(traffic_observer.intervals.back().hi) + 1ULL == seg_lo) {
                            traffic_observer.intervals.back().hi = static_cast<std::uint32_t>(seg_hi);
                        } else {
                            traffic_observer.intervals.push_back(TrafficObserverState::Interval{
                                static_cast<std::uint32_t>(seg_lo), static_cast<std::uint32_t>(seg_hi), reg});
                        }
                    }

                    // Populate 65,536-entry /16 L1 lookup table in O(65536 + intervals).
                    constexpr std::uint32_t kEmptyBucket = 0xFFFFFFFFu;
                    std::vector<TrafficObserverState::BucketSlice> bucket_slices(
                        65536, TrafficObserverState::BucketSlice{kEmptyBucket, 0});
                    for (std::uint32_t idx = 0; idx < traffic_observer.intervals.size(); ++idx) {
                        const auto& iv = traffic_observer.intervals[idx];
                        const std::uint32_t b_lo = iv.lo >> 16;
                        const std::uint32_t b_hi = iv.hi >> 16;
                        for (std::uint32_t b = b_lo; b <= b_hi; ++b) {
                            if (bucket_slices[b].begin == kEmptyBucket) bucket_slices[b].begin = idx;
                            bucket_slices[b].end = idx + 1;
                        }
                    }
                    traffic_observer.l1_direct.assign(65536, 0u);
                    for (std::uint32_t b = 0; b < 65536; ++b) {
                        const auto sl = bucket_slices[b];
                        if (sl.begin == kEmptyBucket) continue;
                        if (sl.end - sl.begin == 1u) {
                            const auto& iv = traffic_observer.intervals[sl.begin];
                            const std::uint32_t b_lo = b << 16;
                            const std::uint32_t b_hi = b_lo | 0xFFFFu;
                            if (iv.lo <= b_lo && iv.hi >= b_hi && (iv.region_idx & 0x80000000u) == 0u) {
                                traffic_observer.l1_direct[b] = iv.region_idx;
                                continue;
                            }
                        }
                        const std::uint32_t slice_idx = static_cast<std::uint32_t>(traffic_observer.l1_slices.size());
                        traffic_observer.l1_slices.push_back(sl);
                        traffic_observer.l1_direct[b] = 0x80000000u | slice_idx;
                    }
                }
            }
            pipe_cfg.observe_traffic_ctx = &traffic_observer;
            pipe_cfg.observe_traffic_fn = [](void* ctx, const http::Request& req, int status) noexcept {
                const auto* st = static_cast<const TrafficObserverState*>(ctx);
                if (status != 200 || (req.method != http::Method::Get && req.method != http::Method::Head) ||
                    !st->runtime->traffic_agg) {
                    return;
                }
                const std::string_view p = req.path;
                // Count public HTML document views only (V2 parity)
                if (p.starts_with("/api/") || p.starts_with("/admin") || p.starts_with("/feed/") ||
                    p.starts_with("/public-media/") || p.starts_with("/assets/") || p.starts_with("/site-appearance/") ||
                    p.starts_with("/health") || p.starts_with("/ready") || p == "/favicon.ico" ||
                    p == "/robots.txt" || p.starts_with("/sitemap") || p == "/manifest.webmanifest") {
                    return;
                }
                std::size_t region_idx = 0; // Slot 0 = "unknown" (zero allocs, zero locks!)
                if (!st->l1_direct.empty()) {
                    if (auto ip4 = IpCidrTable::parse_ipv4(req.remote_ip)) {
                        region_idx = st->lookup_v4(*ip4);
                    }
                }
                st->runtime->traffic_agg->record_hit_indexed(region_idx);
            };
        }

        pipe_cfg.enable_http2 = enable_http2;
        pipe_cfg.enable_http3 = enable_http3;
        pipe_cfg.enable_tcp_tls = enable_tcp_tls;
        pipe_cfg.tls_pq_only = tls_pq_only;
        pipe_cfg.http3_port = http3_port;
        pipe_cfg.tls_identity = tls_identity;
        pipe_cfg.advertise_alt_svc = advertise_alt_svc;
        pipe_cfg.adaptive_transport = adaptive_transport;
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
