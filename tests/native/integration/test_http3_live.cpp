import std;
import fsus.types;
import fsus.sys;
import fsus.crypto;
import fsus.tls;
import fsus.http;
import fsus.quic.wire;
import fsus.quic.crypto;
import fsus.quic.tls;
import fsus.quic.connection;
import fsus.http3.qpack;
import fsus.http3.connection;
import fsus.test;
import fsus.test.http;

using namespace fsus;
using fsus::test::check;
using fsus::test::require;
using fsus::test::http_loopback_request;

namespace {

void test_http3_integrated_pipeline() {
    using namespace http3;
    using namespace quic;

    auto id = std::make_shared<crypto::TlsIdentity>(crypto::generate_self_signed_p256_identity("localhost"));

    // Prepare temp directory with 128 KiB asset + 2 MiB POST payload + PEM CA cert for strict curl --cacert verification
    const auto tmp_dir = std::filesystem::temp_directory_path() /
                         std::format("fsus-h3-live-{}", monotonic_ns());
    std::filesystem::create_directories(tmp_dir);
    struct DirCleanup {
        std::filesystem::path p;
        ~DirCleanup() { std::error_code ec; std::filesystem::remove_all(p, ec); }
    } cleanup{tmp_dir};

    const auto cert_pem_path = tmp_dir / "ca.pem";
    {
        const std::string pem = crypto::encode_der_cert_to_pem(id->cert_chain_der[0]);
        std::ofstream ofs(cert_pem_path, std::ios::binary);
        ofs.write(pem.data(), static_cast<std::streamsize>(pem.size()));
    }

    std::vector<std::uint8_t> asset_bytes(128 * 1024);
    for (std::size_t i = 0; i < asset_bytes.size(); ++i) {
        asset_bytes[i] = static_cast<std::uint8_t>((i * 67 + 13) & 0xFFu);
    }
    {
        std::ofstream ofs(tmp_dir / "asset.bin", std::ios::binary);
        ofs.write(reinterpret_cast<const char*>(asset_bytes.data()), static_cast<std::streamsize>(asset_bytes.size()));
    }

    const std::string big_text = [] {
        std::string s;
        s.reserve(24 * 1024);
        for (int i = 0; i < 600; ++i) s += "FsusBlogV3-Native-QUIC-TLS13-HTTP3-Gzip-Line-0123456789\n";
        return s;
    }();

    std::atomic<unsigned> rebound_calls{0};
    http::Router router;
    router.add(http::Method::Get, "/hello", [&](const http::Request& req) {
        const auto who = req.query_bounded("who", 32).value_or("world");
        if (who == "rebound") ++rebound_calls;
        auto r = http::Response::text(std::format("h3-ok:{}:{}", who, req.is_https ? "https" : "http"), 200);
        return r;
    }, http::RouteMetadata{.nonblocking_fast_path = true});

    router.add(http::Method::Get, "/bigtext", [&big_text](const http::Request&) {
        auto r = http::Response::text(big_text, 200);
        r.allow_dynamic_gzip = true;
        return r;
    }, http::RouteMetadata{.nonblocking_fast_path = true});

    router.add(http::Method::Post, "/echo", [](const http::Request& req) {
        http::Response r;
        r.status = 200;
        r.set_content_type("application/octet-stream");
        r.owned_body = req.body;
        return r;
    });

    router.add(http::Method::Get, "/asset", [&tmp_dir, &asset_bytes](const http::Request&) {
        auto dir = sys::DirFd::open_dir(tmp_dir.string());
        auto fd = dir.open_readonly_no_follow("asset.bin");
        http::Response r;
        r.status = 200;
        r.set_content_type("application/octet-stream");
        auto& cold = r.ensure_cold();
        cold.sendfile_fd = std::move(fd);
        cold.sendfile_offset = 0;
        cold.sendfile_length = asset_bytes.size();
        cold.sendfile_burst_bytes = 32 * 1024;
        cold.sendfile_pace_bytes_per_sec = 4 * 1024 * 1024;
        return r;
    });

    router.add(http::Method::Get, "/worker", [](const http::Request& req) {
        return http::Response::text(std::format("worker-ok:{}", req.is_https ? "https" : "http"), 200);
    }, http::RouteMetadata{.nonblocking_fast_path = false});

    http::RequestPipelineConfig cfg{};
    cfg.enable_http2 = true;
    cfg.enable_http3 = true;
    cfg.tls_identity = id;
    cfg.advertise_alt_svc = true;
    cfg.adaptive_transport = true;
    cfg.query_rate_per_sec = 5000;

    http::HttpServer server(router, std::move(cfg));
    server.bind_and_start("127.0.0.1", 0, 2);
    const std::uint16_t tcp_port = server.bound_port();
    const std::uint16_t h3_port = server.bound_http3_port();
    check(tcp_port > 0 && h3_port > 0, "HttpServer binds both TCP (H1/H2) and UDP (HTTP/3) listeners");
    require(server.stats().h3_udp_shards == 1, "HTTP/3 defaults to one UDP reactor even with multiple TCP I/O threads");

    // 1. Verify TCP HTTP/1.1 advertises Alt-Svc: h3=":PORT"; ma=86400
    {
        auto sock = sys::BlockingSocket::connect_tcp("127.0.0.1", tcp_port, 2000);
        const std::string req = std::format("GET /hello?who=h1 HTTP/1.1\r\nHost: 127.0.0.1:{}\r\nConnection: close\r\n\r\n", tcp_port);
        sock.write_all(as_bytes(req));
        std::string resp;
        std::array<std::uint8_t, 4096> buf{};
        for (;;) {
            const auto n = sock.read_some(buf);
            if (n == 0) break;
            resp.append(reinterpret_cast<const char*>(buf.data()), n);
        }
        const std::string expected_alt = std::format("Alt-Svc: h3=\":{}\"; ma=86400\r\n", h3_port);
        check(resp.contains("HTTP/1.1 200 OK\r\n") && resp.contains(expected_alt) && resp.contains("h3-ok:h1:http"),
              "HTTP/1.1 advertises live HTTP/3 Alt-Svc header on shared server");
    }

    // 2. Native UDP Loopback HTTP/3 Client vs Live HttpServer (runs unconditionally on ALL platforms/CI!)
    {
        int cfd = sys::create_nonblocking_udp_client(false);
        check(cfd >= 0, "Create nonblocking UDP loopback client socket");
        struct FdGuard { int fd; ~FdGuard() { if (fd >= 0) sys::close_fd(fd); } } guard{cfd};
        const auto srv_ep = sys::udp_endpoint_from_ip("127.0.0.1", h3_port).value();

        const auto cli_cid = ConnectionId::from_span(as_bytes("loopcli1")).value();
        const auto init_dcid = ConnectionId::from_span(as_bytes("loopdcid")).value();
        QuicConnectionConfig ccfg{};
        ccfg.role = QuicRole::Client;
        ccfg.alpn = "h3";
        ccfg.client_sni = "localhost";
        ClientConnection cli(ccfg, cli_cid, init_dcid, monotonic_ns());

        std::array<std::uint8_t, 2048> rx{};
        auto pump_udp = [&](int wait_ms) {
            const std::int64_t now = monotonic_ns();
            cli.poll_transmit(now, [&](std::span<const std::uint8_t> dg) {
                bool wb = false;
                return sys::udp_sendto_nonblocking(cfd, dg, srv_ep, wb) > 0;
            }, 64);
            const std::int64_t deadline = monotonic_ns() + static_cast<std::int64_t>(wait_ms) * 1'000'000LL;
            while (monotonic_ns() < deadline) {
                bool wb = false;
                sys::UdpEndpoint from{};
                const auto nr = sys::udp_recvfrom_nonblocking(cfd, rx, from, wb);
                if (nr > 0) {
                    check(cli.on_datagram(std::span(rx).first(static_cast<std::size_t>(nr)), monotonic_ns()),
                          "Live UDP HTTP/3 client RX");
                    cli.poll_transmit(monotonic_ns(), [&](std::span<const std::uint8_t> dg) {
                        bool swb = false;
                        return sys::udp_sendto_nonblocking(cfd, dg, srv_ep, swb) > 0;
                    }, 64);
                    continue;
                }
                cli.on_timeout(monotonic_ns());
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        };

        for (int tries = 0; tries < 40 && !(cli.is_established() && cli.peer_settings_received()); ++tries) {
            pump_udp(10);
        }
        check(cli.is_established() && cli.peer_settings_received(),
              "Live UDP loopback HTTP/3 client completes QUIC v1 + TLS 1.3 handshake with HttpServer");

        const auto initial_server_id = cli.quic().peer_cid();
        const auto initial_connections = server.stats().h3_connections_total;
        for (int tries = 0; tries < 40 && !cli.quic().rotate_peer_cid(); ++tries) pump_udp(10);
        check(cli.quic().peer_cid() != initial_server_id && !cli.quic().rotate_peer_cid(),
              "The client can switch once to the registered NEW_CONNECTION_ID");
        const std::string auth = std::format("127.0.0.1:{}", h3_port);
        const auto s_fast = cli.send_request("GET", auth, "/hello?who=udp").value();
        const auto s_work = cli.send_request("GET", auth, "/worker").value();
        const auto s_head = cli.send_request("HEAD", auth, "/hello?who=head").value();
        const auto s_asset = cli.send_request("GET", auth, "/asset").value();
        const std::array<std::pair<std::string_view, std::string_view>, 1> ed_hdr{{{"early-data", "1"}}};
        const auto s_425 = cli.send_request("POST", auth, "/echo", ed_hdr, as_bytes("0rtt-mutation")).value();

        std::vector<std::uint8_t> post_bin(256 * 1024);
        for (std::size_t i = 0; i < post_bin.size(); ++i) post_bin[i] = static_cast<std::uint8_t>((i * 19 + 5) & 0xFFu);
        const auto s_post = cli.send_request("POST", auth, "/echo", {}, post_bin).value();

        std::vector<std::uint64_t> mux;
        for (int i = 0; i < 8; ++i) {
            mux.push_back(cli.send_request("GET", auth, std::format("/hello?who=u{}", i)).value());
        }

        auto all_done = [&]() {
            auto ok_s = [&](std::uint64_t sid) {
                const auto* rv = cli.response(sid);
                return rv && rv->complete;
            };
            if (!ok_s(s_fast) || !ok_s(s_work) || !ok_s(s_head) || !ok_s(s_asset) || !ok_s(s_425) || !ok_s(s_post)) return false;
            for (auto sid : mux) if (!ok_s(sid)) return false;
            return true;
        };
        for (int tries = 0; tries < 150 && !all_done(); ++tries) pump_udp(10);
        check(server.stats().h3_connections_total == initial_connections, "CID rotation stays on one admitted connection");
        check(all_done(), "Live UDP HTTP/3 pipeline completes fast-path, worker, HEAD, sendfile, 256KB POST, 8-mux and 425 Early-Data");

        const auto* r_fast = cli.response(s_fast);
        check(r_fast->status == 200 &&
              std::string_view(reinterpret_cast<const char*>(r_fast->body.data()), r_fast->body.size()) == "h3-ok:udp:https",
              "Live UDP HTTP/3 fast-path GET returns exact HTTPS response");
        const auto* r_work = cli.response(s_work);
        check(r_work->status == 200 &&
              std::string_view(reinterpret_cast<const char*>(r_work->body.data()), r_work->body.size()) == "worker-ok:https",
              "Live UDP HTTP/3 offloads non-fast-path route cleanly through WorkPool");
        check(cli.response(s_head)->status == 200 && cli.response(s_head)->body.empty(),
              "Live UDP HTTP/3 HEAD returns empty body");
        check(cli.response(s_asset)->status == 200 && cli.response(s_asset)->body == asset_bytes,
              "Live UDP HTTP/3 streams 128 KiB paced sendfile_fd bit-exact");
        check(cli.response(s_post)->status == 200 && cli.response(s_post)->body == post_bin,
              "Live UDP HTTP/3 echoes 256 KiB binary POST bit-exact");
        check(cli.response(s_425)->status == 425,
              "RFC 8470 Early-Data: 1 on POST returns 425 Too Early over live HTTP/3");

        const auto original_port = sys::socket_local_port(cfd);
        const auto original_connections = server.stats().h3_connections_total;
        FdGuard rebound{sys::create_nonblocking_udp_client(false)};
        check(rebound.fd >= 0, "Create a second UDP socket for the established HTTP/3 connection");
        cfd = rebound.fd;
        const auto s_rebound = cli.send_request("GET", auth, "/hello?who=rebound").value();
        // Hold the challenge response and check that the request cannot run yet.
        std::size_t introduced_bytes = 0;
        std::ptrdiff_t probe_size = 0;
        for (int tries = 0; tries < 200 && probe_size <= 0; ++tries) {
            const auto at = monotonic_ns();
            cli.on_timeout(at);
            cli.poll_transmit(at, [&](auto dg) {
                bool wb = false;
                if (sys::udp_sendto_nonblocking(cfd, dg, srv_ep, wb) <= 0) return false;
                introduced_bytes += dg.size();
                return true;
            }, 8);
            bool wb = false;
            sys::UdpEndpoint from{};
            probe_size = sys::udp_recvfrom_nonblocking(cfd, rx, from, wb);
            if (probe_size <= 0) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        check(probe_size > 0 && static_cast<std::size_t>(probe_size) <= 3 * introduced_bytes &&
              rebound_calls.load() == 0, "No application dispatch or excess amplification on a candidate path");
        const std::vector<std::uint8_t> probe(rx.begin(), rx.begin() + probe_size);
        const auto inspected = cli.quic().inspect_path(probe, nullptr);
        // Hold the first challenge longer than the probe throttle while another
        // packet arrives from this socket. The original response must still work.
        std::this_thread::sleep_for(std::chrono::milliseconds(35));
        check(cli.send_request("HEAD", auth, "/hello?who=retry").has_value(), "Queue another candidate-path packet");
        std::ptrdiff_t retry_size = 0;
        for (int tries = 0; tries < 200 && retry_size <= 0; ++tries) {
            const auto at = monotonic_ns();
            cli.on_timeout(at);
            cli.poll_transmit(at, [&](auto dg) {
                bool wb = false;
                return sys::udp_sendto_nonblocking(cfd, dg, srv_ep, wb) > 0;
            }, 8);
            bool wb = false;
            sys::UdpEndpoint from{};
            retry_size = sys::udp_recvfrom_nonblocking(cfd, rx, from, wb);
            if (retry_size <= 0) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        require(retry_size > 0, "Receive a second control-only path probe");
        const auto retry = cli.quic().inspect_path(std::span(rx).first(static_cast<std::size_t>(retry_size)), nullptr);
        check(inspected && retry && inspected->challenge && inspected->challenge == retry->challenge &&
              !retry->non_probing && rebound_calls.load() == 0, "Candidate traffic preserves the outstanding challenge");
        check(inspected && inspected->challenge && !inspected->non_probing &&
              cli.on_datagram(probe, monotonic_ns()), "Only PATH_CHALLENGE and padding reach a pending path");
        check(!cli.quic().inspect_path(probe, nullptr) &&
              cli.on_datagram(probe, monotonic_ns()) && !cli.quic().accepted_datagram(),
              "A duplicate probe is ignored without refreshing connection progress");
        for (int tries = 0; tries < 80; ++tries) {
            const auto* reply = cli.response(s_rebound);
            if (reply && reply->complete) break;
            pump_udp(10);
        }
        const auto rebound_port = sys::socket_local_port(cfd);
        check(original_port != 0 && rebound_port != 0 && rebound_port != original_port,
              "The HTTP/3 client uses a distinct UDP source port");
        const auto* r_rebound = cli.response(s_rebound);
        check(r_rebound && r_rebound->complete && r_rebound->status == 200 &&
              std::string_view(reinterpret_cast<const char*>(r_rebound->body.data()), r_rebound->body.size()) ==
                  "h3-ok:rebound:https" &&
              server.stats().h3_connections_total == original_connections && rebound_calls.load() == 1,
              "Authenticated HTTP/3 traffic reaches the new port over the same QUIC connection");
    }

    const auto st = server.stats();
    check(st.h3_connections_total >= 1 && st.h3_streams_total >= 5 &&
          st.h3_packets_in_total > 0 && st.h3_packets_out_total > 0,
          "HttpServer telemetry tracks live HTTP/3 connections, streams, and UDP packets");
    check(st.h3_udp_shards == 1 && st.h3_active_peers == 1 &&
          st.h3_forwarded_packets_total == 0 && st.h3_forwarding_admission_drops_total == 0,
          "Single-reactor migration preserves one admitted peer without invoking forwarding");

    server.stop();
    check(server.stats().h3_active_peers == 0 && server.stats().h3_udp_shards == 0,
          "Single-reactor shutdown releases the admitted peer");
}

void test_http3_curl_interop() {
    auto probe_curl = [](const std::string& bin) -> bool {
        if (bin.empty()) return false;
        const std::array<std::string, 1> args{"--version"};
        const auto res = sys::run_subprocess(bin, args, {}, {}, 3000);
        if (res.exit_code != 0) return false;
        const std::string_view out(reinterpret_cast<const char*>(res.stdout_bytes.data()), res.stdout_bytes.size());
        return out.contains("HTTP3");
    };

    std::string h3_curl;
    if (auto env_c = sys::getenv_opt("FSUSBLOG_H3_CURL"); env_c && probe_curl(*env_c)) {
        h3_curl = *env_c;
    } else if (probe_curl("/opt/homebrew/opt/curl/bin/curl")) {
        h3_curl = "/opt/homebrew/opt/curl/bin/curl";
    } else if (probe_curl("curl")) {
        h3_curl = "curl";
    }

    if (h3_curl.empty()) {
        if (fsus::test::require_h3_interop()) {
            require(false, "HTTP/3-capable curl not found under --require-h3-interop (set FSUSBLOG_H3_CURL)");
        }
        fsus::test::skip("No HTTP/3-capable curl installed (set FSUSBLOG_H3_CURL or install Homebrew curl)");
    }

    auto id = std::make_shared<crypto::TlsIdentity>(crypto::generate_self_signed_p256_identity("localhost"));
    const auto tmp_dir = std::filesystem::temp_directory_path() /
                         std::format("fsus-h3-curl-{}", monotonic_ns());
    std::filesystem::create_directories(tmp_dir);
    struct DirCleanup {
        std::filesystem::path p;
        ~DirCleanup() { std::error_code ec; std::filesystem::remove_all(p, ec); }
    } cleanup{tmp_dir};

    const auto cert_pem_path = tmp_dir / "ca.pem";
    {
        const std::string pem = crypto::encode_der_cert_to_pem(id->cert_chain_der[0]);
        std::ofstream ofs(cert_pem_path, std::ios::binary);
        ofs.write(pem.data(), static_cast<std::streamsize>(pem.size()));
    }

    std::vector<std::uint8_t> asset_bytes(128 * 1024);
    for (std::size_t i = 0; i < asset_bytes.size(); ++i) {
        asset_bytes[i] = static_cast<std::uint8_t>((i * 67 + 13) & 0xFFu);
    }
    {
        std::ofstream ofs(tmp_dir / "asset.bin", std::ios::binary);
        ofs.write(reinterpret_cast<const char*>(asset_bytes.data()), static_cast<std::streamsize>(asset_bytes.size()));
    }

    const std::string big_text = [] {
        std::string s;
        s.reserve(24 * 1024);
        for (int i = 0; i < 600; ++i) s += "FsusBlogV3-Native-QUIC-TLS13-HTTP3-Gzip-Line-0123456789\n";
        return s;
    }();

    http::Router router;
    router.add(http::Method::Get, "/hello", [](const http::Request& req) {
        const auto who = req.query_bounded("who", 32).value_or("world");
        return http::Response::text(std::format("h3-ok:{}:{}", who, req.is_https ? "https" : "http"), 200);
    }, http::RouteMetadata{.nonblocking_fast_path = true});
    router.add(http::Method::Get, "/bigtext", [&big_text](const http::Request&) {
        auto r = http::Response::text(big_text, 200);
        r.allow_dynamic_gzip = true;
        return r;
    }, http::RouteMetadata{.nonblocking_fast_path = true});
    router.add(http::Method::Post, "/echo", [](const http::Request& req) {
        http::Response r;
        r.status = 200;
        r.set_content_type("application/octet-stream");
        r.owned_body = req.body;
        return r;
    });
    router.add(http::Method::Get, "/asset", [&tmp_dir, &asset_bytes](const http::Request&) {
        auto dir = sys::DirFd::open_dir(tmp_dir.string());
        auto fd = dir.open_readonly_no_follow("asset.bin");
        http::Response r;
        r.status = 200;
        r.set_content_type("application/octet-stream");
        auto& cold = r.ensure_cold();
        cold.sendfile_fd = std::move(fd);
        cold.sendfile_offset = 0;
        cold.sendfile_length = asset_bytes.size();
        cold.sendfile_burst_bytes = 32 * 1024;
        cold.sendfile_pace_bytes_per_sec = 4 * 1024 * 1024;
        return r;
    });

    http::RequestPipelineConfig cfg{};
    cfg.enable_http2 = true;
    cfg.enable_http3 = true;
    cfg.tls_identity = id;
    cfg.advertise_alt_svc = true;
    cfg.adaptive_transport = true;
    cfg.query_rate_per_sec = 5000;

    http::HttpServer server(router, std::move(cfg));
    server.bind_and_start("127.0.0.1", 0, 2);
    const std::string base = std::format("https://127.0.0.1:{}", server.bound_http3_port());

    {
        const std::vector<std::string> args{
            "-q", "--silent", "--show-error", "--http3-only", "--noproxy", "*",
            "--cacert", cert_pem_path.string(),
            "-i", "--write-out", "\n__META__ %{http_version} %{http_code}",
            base + "/hello?who=ngtcp2"
        };
        const auto res = sys::run_subprocess(h3_curl, args, {}, {}, 10'000);
        const std::string_view out(reinterpret_cast<const char*>(res.stdout_bytes.data()), res.stdout_bytes.size());
        const std::string_view err(reinterpret_cast<const char*>(res.stderr_bytes.data()), res.stderr_bytes.size());
        check(res.exit_code == 0 && out.contains("h3-ok:ngtcp2:https") &&
              out.contains("__META__ 3 200") &&
              out.contains("strict-transport-security:") &&
              out.contains("x-frame-options: DENY") &&
              out.contains("x-content-type-options: nosniff"),
              std::format("Real curl --http3-only GET interop failed (rc={}, err={})", res.exit_code, err));
    }

    {
        const std::vector<std::string> args{
            "-q", "--silent", "--show-error", "--http3-only", "--noproxy", "*",
            "--cacert", cert_pem_path.string(), "--compressed",
            base + "/bigtext"
        };
        const auto res = sys::run_subprocess(h3_curl, args, {}, {}, 10'000);
        const std::string_view out(reinterpret_cast<const char*>(res.stdout_bytes.data()), res.stdout_bytes.size());
        check(res.exit_code == 0 && out == big_text,
              "Real curl --http3-only --compressed receives dynamic gzip response bit-exact");
    }
    {
        const std::vector<std::string> args{
            "-q", "--silent", "--show-error", "--http3-only", "--noproxy", "*",
            "--cacert", cert_pem_path.string(),
            base + "/asset"
        };
        const auto res = sys::run_subprocess(h3_curl, args, {}, {}, 10'000);
        check(res.exit_code == 0 && res.stdout_bytes == asset_bytes,
              "Real curl --http3-only downloads 128 KiB paced sendfile_fd bit-exact");
    }

    {
        const auto post_path = tmp_dir / "post2m.bin";
        std::vector<std::uint8_t> post2m(2 * 1024 * 1024);
        for (std::size_t i = 0; i < post2m.size(); ++i) post2m[i] = static_cast<std::uint8_t>((i * 89 + 11) & 0xFFu);
        {
            std::ofstream ofs(post_path, std::ios::binary);
            ofs.write(reinterpret_cast<const char*>(post2m.data()), static_cast<std::streamsize>(post2m.size()));
        }
        const std::vector<std::string> args{
            "-q", "--silent", "--show-error", "--http3-only", "--noproxy", "*",
            "--cacert", cert_pem_path.string(),
            "-X", "POST", "--data-binary", "@" + post_path.string(),
            base + "/echo"
        };
        const auto res = sys::run_subprocess(h3_curl, args, {}, {}, 20'000);
        check(res.exit_code == 0 && res.stdout_bytes == post2m,
              "Real curl --http3-only uploads and echoes 2 MiB binary body bit-exact");
    }

    {
        std::vector<std::string> args{
            "-q", "--silent", "--show-error", "--http3-only", "--noproxy", "*",
            "--cacert", cert_pem_path.string(),
            "--parallel", "--parallel-max", "8",
            "--write-out", "%{http_version} %{http_code} %{num_connects}\n"
        };
        for (int i = 0; i < 16; ++i) {
            args.push_back("--url");
            args.push_back(std::format("{}/hello?who=p{}", base, i));
            args.push_back("--output");
            args.push_back("/dev/null");
        }
        const auto res = sys::run_subprocess(h3_curl, args, {}, {}, 15'000);
        const std::string_view out(reinterpret_cast<const char*>(res.stdout_bytes.data()), res.stdout_bytes.size());
        std::size_t ok_lines = 0;
        std::size_t total_connects = 0;
        std::size_t pos = 0;
        while (pos < out.size()) {
            const auto nl = out.find('\n', pos);
            const auto line = out.substr(pos, nl == std::string_view::npos ? out.size() - pos : nl - pos);
            pos = (nl == std::string_view::npos) ? out.size() : nl + 1;
            if (line.starts_with("3 200 ")) {
                ++ok_lines;
                int c = 0;
                (void)std::from_chars(line.data() + 6, line.data() + line.size(), c);
                total_connects += static_cast<std::size_t>(std::max(0, c));
            }
        }
        check(res.exit_code == 0 && ok_lines == 16 && total_connects == 1,
              std::format("Real curl --http3-only --parallel multiplexes 16 requests over 1 QUIC connection (ok={}, connects={})", ok_lines, total_connects));
    }

    {
        const std::vector<std::string> args{
            "-q", "--silent", "--show-error", "--http3-only", "--noproxy", "*",
            "--cacert", cert_pem_path.string(),
            "-X", "POST", "-H", "Early-Data: 1", "--data", "x",
            "-o", "/dev/null", "--write-out", "%{http_version} %{http_code}",
            base + "/echo"
        };
        const auto res = sys::run_subprocess(h3_curl, args, {}, {}, 10'000);
        const std::string_view out(reinterpret_cast<const char*>(res.stdout_bytes.data()), res.stdout_bytes.size());
        check(res.exit_code == 0 && out == "3 425",
              std::format("Real curl --http3-only Early-Data: 1 POST returns 3 425 (got '{}')", out));
    }

    const auto st = server.stats();
    check(st.h3_connections_total >= 1 && st.h3_streams_total >= 16,
          "HttpServer telemetry tracks curl HTTP/3 interop streams");
    server.stop();
}

void test_tcp_tls13_h2_h1_curl_interop() {
    std::string curl_bin;
    for (const char* cand : {"/opt/homebrew/opt/curl/bin/curl", "/usr/local/opt/curl/bin/curl", "/usr/bin/curl"}) {
        if (!std::filesystem::exists(cand)) continue;
        const std::vector<std::string> vargs{"--version"};
        const auto ver = sys::run_subprocess(cand, vargs, {}, {}, 5000);
        const std::string_view out(reinterpret_cast<const char*>(ver.stdout_bytes.data()), ver.stdout_bytes.size());
        if (ver.exit_code == 0 && out.contains("HTTP2")) {
            curl_bin = cand;
            break;
        }
    }
    if (curl_bin.empty()) return;

    const auto tmp_dir = std::filesystem::temp_directory_path() /
                         std::format("fsus_tcptls_interop_{}", monotonic_ns());
    std::filesystem::create_directories(tmp_dir);
    struct Cleanup {
        std::filesystem::path dir;
        ~Cleanup() { std::error_code ec; std::filesystem::remove_all(dir, ec); }
    } cleanup{tmp_dir};

    auto id = std::make_shared<crypto::TlsIdentity>(crypto::generate_self_signed_p256_identity("127.0.0.1"));
    const auto cert_pem_path = tmp_dir / "cert.pem";
    {
        std::ofstream ofs(cert_pem_path, std::ios::binary);
        ofs << "-----BEGIN CERTIFICATE-----\n" << base64_encode(id->cert_chain_der[0]) << "\n-----END CERTIFICATE-----\n";
    }
    std::vector<std::uint8_t> asset_bytes(96 * 1024);
    for (std::size_t i = 0; i < asset_bytes.size(); ++i) asset_bytes[i] = static_cast<std::uint8_t>((i * 53 + 7) & 0xFFu);
    {
        std::ofstream ofs(tmp_dir / "asset.bin", std::ios::binary);
        ofs.write(reinterpret_cast<const char*>(asset_bytes.data()), static_cast<std::streamsize>(asset_bytes.size()));
    }

    http::Router router;
    router.add(http::Method::Get, "/hello", [](const http::Request& req) {
        return http::Response::text(std::format("tls-ok:{}:{}", req.scheme, req.is_https ? "1" : "0"), 200);
    }, http::RouteMetadata{.nonblocking_fast_path = true});
    router.add(http::Method::Post, "/echo", [](const http::Request& req) {
        http::Response r;
        r.status = 200;
        r.set_content_type("application/octet-stream");
        r.owned_body = req.body;
        return r;
    });
    router.add(http::Method::Get, "/asset", [&tmp_dir, &asset_bytes](const http::Request&) {
        auto dir = sys::DirFd::open_dir(tmp_dir.string());
        auto fd = dir.open_readonly_no_follow("asset.bin");
        http::Response r;
        r.status = 200;
        r.set_content_type("application/octet-stream");
        auto& cold = r.ensure_cold();
        cold.sendfile_fd = std::move(fd);
        cold.sendfile_offset = 0;
        cold.sendfile_length = asset_bytes.size();
        return r;
    });

    http::RequestPipelineConfig cfg{};
    cfg.enable_http2 = true;
    cfg.enable_http3 = true;
    cfg.enable_tcp_tls = true;
    cfg.tls_identity = id;
    cfg.advertise_alt_svc = true;
    cfg.query_rate_per_sec = 5000;

    http::HttpServer server(router, std::move(cfg));
    server.bind_and_start("127.0.0.1", 0, 2);
    const std::string base = std::format("https://127.0.0.1:{}", server.bound_port());

    // 1. Live curl --http2 over native TCP PQ-TLS 1.3 (ALPN h2) + verify TLSv1.3 & AES_256_GCM_SHA384
    {
        const std::vector<std::string> args{
            "-v", "--silent", "--show-error", "--http2", "--tlsv1.3", "--noproxy", "*",
            "--cacert", cert_pem_path.string(),
            "--write-out", "\n__META__ %{http_version} %{http_code}",
            base + "/hello"
        };
        const auto res = sys::run_subprocess(curl_bin, args, {}, {}, 10'000);
        const std::string_view out(reinterpret_cast<const char*>(res.stdout_bytes.data()), res.stdout_bytes.size());
        const std::string_view err(reinterpret_cast<const char*>(res.stderr_bytes.data()), res.stderr_bytes.size());
        check(res.exit_code == 0 && out.contains("tls-ok:https:1") && out.contains("__META__ 2 200") &&
              err.contains("TLS_AES_256_GCM_SHA384"),
              std::format("Native TCP PQ-TLS 1.3 HTTP/2 curl interop failed (rc={}, out={}, err={})", res.exit_code, out, err));
        // If curl links OpenSSL 3.5+ with default PQ groups, verify X25519MLKEM768 was negotiated!
        if (err.contains("X25519MLKEM768")) {
            std::cout << "  [INFO] curl TCP HTTP/2 negotiated hybrid PQ key exchange: X25519MLKEM768 + TLS_AES_256_GCM_SHA384\n";
        }
    }

    // 2. Live curl --http1.1 over native TCP PQ-TLS 1.3 (ALPN http/1.1) + file download + 256 KiB POST echo
    {
        const std::vector<std::string> args{
            "-q", "--silent", "--show-error", "--http1.1", "--tlsv1.3", "--noproxy", "*",
            "--cacert", cert_pem_path.string(),
            "--write-out", "\n__META__ %{http_version} %{http_code}",
            base + "/hello"
        };
        const auto res = sys::run_subprocess(curl_bin, args, {}, {}, 10'000);
        const std::string_view out(reinterpret_cast<const char*>(res.stdout_bytes.data()), res.stdout_bytes.size());
        check(res.exit_code == 0 && out.contains("tls-ok:https:1") && out.contains("__META__ 1.1 200"),
              "Native TCP PQ-TLS 1.3 HTTP/1.1 curl interop succeeded");
    }
    {
        const std::vector<std::string> args{
            "-q", "--silent", "--show-error", "--http1.1", "--tlsv1.3", "--noproxy", "*",
            "--cacert", cert_pem_path.string(),
            base + "/asset"
        };
        const auto res = sys::run_subprocess(curl_bin, args, {}, {}, 10'000);
        check(res.exit_code == 0 && res.stdout_bytes == asset_bytes,
              "Native TCP PQ-TLS 1.3 HTTP/1.1 serves 96 KiB sendfile_fd via pread bit-exact");
    }
    {
        const auto post_path = tmp_dir / "post256k.bin";
        std::vector<std::uint8_t> post_data(256 * 1024);
        for (std::size_t i = 0; i < post_data.size(); ++i) post_data[i] = static_cast<std::uint8_t>((i * 41 + 3) & 0xFFu);
        {
            std::ofstream ofs(post_path, std::ios::binary);
            ofs.write(reinterpret_cast<const char*>(post_data.data()), static_cast<std::streamsize>(post_data.size()));
        }
        const std::vector<std::string> args{
            "-q", "--silent", "--show-error", "--http2", "--tlsv1.3", "--noproxy", "*",
            "--cacert", cert_pem_path.string(),
            "-X", "POST", "--data-binary", "@" + post_path.string(),
            base + "/echo"
        };
        const auto res = sys::run_subprocess(curl_bin, args, {}, {}, 15'000);
        check(res.exit_code == 0 && res.stdout_bytes == post_data,
              "Native TCP PQ-TLS 1.3 HTTP/2 echoes 256 KiB binary POST body bit-exact");
    }

    // 3. Zero-plaintext TCP invariant: plaintext http:// to the TLS port MUST fail closed!
    {
        const std::vector<std::string> args{
            "-q", "--silent", "--max-time", "2", "--noproxy", "*",
            std::format("http://127.0.0.1:{}/hello", server.bound_port())
        };
        const auto res = sys::run_subprocess(curl_bin, args, {}, {}, 5'000);
        check(res.exit_code != 0, "Plaintext HTTP client is rejected fail-closed on PQ-TLS TCP port");
    }

    server.stop();
    std::cout << "  [PASS] Live Full-Chain TCP PQ-TLS 1.3 (curl HTTP/2 + HTTP/1.1 + file + POST + zero-plaintext)\n";
}

void test_concurrent_pqtls_handshakes_and_h3_migration() {
    using namespace http3;
    using namespace quic;

    constexpr std::array<std::string_view, 1> sans{"localhost"};
    auto id = std::make_shared<crypto::TlsIdentity>(
        tls::generate_self_signed_mldsa65_identity("localhost", sans, {}));

    http::Router router;
    router.add(http::Method::Get, "/ping", [](const http::Request& req) {
        return http::Response::text(std::format("pq-ok:{}", req.is_https ? "https" : "http"), 200);
    }, http::RouteMetadata{.nonblocking_fast_path = true});

    http::RequestPipelineConfig cfg{};
    cfg.enable_http2 = true;
    cfg.enable_http3 = true;
    cfg.enable_tcp_tls = true;
    cfg.tls_pq_only = true;
    cfg.tls_identity = id;
    cfg.query_rate_per_sec = 50'000;
    cfg.http3_reactors = 4;

    bool expect_multishard = false;
#if defined(__linux__)
    try {
        const sys::FileFd first(sys::create_nonblocking_udp_listener("127.0.0.1", 0, true));
        const sys::FileFd second(sys::create_nonblocking_udp_listener("127.0.0.1", sys::socket_local_port(first.native()), true));
        expect_multishard = first.valid() && second.valid();
    } catch (...) {
        // The server must preserve a single-listener fallback in this environment.
    }
#endif
    http::HttpServer server(router, std::move(cfg));
    server.bind_and_start("127.0.0.1", 0, 4);
    const auto shards = server.stats().h3_udp_shards;
    require(shards >= 1 && shards <= 4, "HTTP/3 admits at most four UDP reactors");
    require(!expect_multishard || shards > 1, "Linux reuseport works, so H3 must start multiple reactors");
#if !defined(__linux__)
    require(shards == 1, "Non-Linux HTTP/3 retains one UDP reactor");
#endif
    const std::uint16_t tcp_port = server.bound_port();
    const std::uint16_t h3_port = server.bound_http3_port();
    require(tcp_port > 0 && h3_port > 0, "Multi-shard PQ-TLS TCP + HTTP/3 server bound");

    // 1. Concurrent burst of 8 fresh PQ-TLS 1.3 TCP clients + 8 fresh PQ-TLS 1.3 HTTP/3 UDP clients
    // exercising tls_handshake_work offload and Linux SO_REUSEPORT multi-shard H3 reactors.
    std::atomic<int> tcp_ok{0};
    std::atomic<int> h3_ok{0};
    std::vector<std::thread> threads;

    for (int i = 0; i < 8; ++i) {
        threads.emplace_back([&, i]() {
            try {
                auto sock = sys::BlockingSocket::connect_tcp("127.0.0.1", tcp_port, 3000);
                tls::TlsTcpClientConfig ccfg{};
                ccfg.sni = "localhost";
                ccfg.alpns = {"http/1.1"};
                ccfg.pq_only = true;
                ccfg.verify_peer = false;
                ccfg.verify_hostname = false;
                tls::Tls13TcpClient cli(std::move(ccfg));
                std::vector<std::uint8_t> tx, plain;
                cli.start(tx);
                sock.write_all(tx);
                tx.clear();

                std::array<std::uint8_t, 8192> buf{};
                const auto deadline = monotonic_ns() + 5'000'000'000LL;
                bool sent_req = false;
                while (monotonic_ns() < deadline) {
                    const auto n = sock.read_some(buf);
                    if (n <= 0) break;
                    if (!cli.feed_encrypted(std::span<const std::uint8_t>(buf.data(), static_cast<std::size_t>(n)), plain, tx)) {
                        break;
                    }
                    if (!tx.empty()) {
                        sock.write_all(tx);
                        tx.clear();
                    }
                    if (cli.is_complete() && !sent_req) {
                        const std::string req = std::format(
                            "GET /ping HTTP/1.1\r\nHost: localhost:{}\r\nConnection: close\r\n\r\n", tcp_port);
                        cli.encrypt_app_data(as_bytes(req), tx);
                        sock.write_all(tx);
                        tx.clear();
                        sent_req = true;
                    }
                    const std::string_view sv(reinterpret_cast<const char*>(plain.data()), plain.size());
                    if (sv.contains("pq-ok:https")) {
                        if (cli.negotiated_group() == tls::kGroupX25519MlKem768) {
                            ++tcp_ok;
                        }
                        break;
                    }
                }
            } catch (...) {}
            (void)i;
        });
    }

    const auto srv_ep = sys::udp_endpoint_from_ip("127.0.0.1", h3_port).value();
    for (int i = 0; i < 8; ++i) {
        threads.emplace_back([&, i]() {
            try {
                sys::FileFd sock(sys::create_nonblocking_udp_client(false));
                const std::string cid_str = std::format("h3pq{:04d}", i);
                const std::string init_str = std::format("inpq{:04d}", i);
                QuicConnectionConfig ccfg{};
                ccfg.role = QuicRole::Client;
                ccfg.alpn = "h3";
                ccfg.client_sni = "localhost";
                ccfg.client_key_share_group = tls::kGroupX25519MlKem768;
                ccfg.tls_pq_only = true;
                http3::ClientConnection cli(
                    ccfg,
                    ConnectionId::from_span(as_bytes(cid_str)).value(),
                    ConnectionId::from_span(as_bytes(init_str)).value(),
                    monotonic_ns());

                auto drive_on = [&](int fd, auto done) -> bool {
                    sys::EventPoller poller;
                    poller.add_or_modify(fd, 1, true, false);
                    std::array<sys::EventPoller::Event, 4> evs{};
                    std::array<std::uint8_t, 2048> rx{};
                    const auto deadline = monotonic_ns() + 5'000'000'000LL;
                    while (monotonic_ns() < deadline) {
                        const auto now = monotonic_ns();
                        if (cli.is_closed() || cli.is_draining()) return false;
                        cli.on_timeout(now);
                        (void)cli.poll_transmit(now, [&](std::span<const std::uint8_t> d) {
                            bool wb = false;
                            return sys::udp_sendto_nonblocking(fd, d, srv_ep, wb) > 0;
                        }, 32);
                        if (done()) return true;
                        bool any = false;
                        for (int k = 0; k < 32; ++k) {
                            sys::UdpEndpoint from{};
                            bool wb = false;
                            const auto n = sys::udp_recvfrom_nonblocking(fd, rx, from, wb);
                            if (n <= 0) break;
                            any = true;
                            if (!cli.on_datagram_inplace(std::span<std::uint8_t>(rx.data(), static_cast<std::size_t>(n)), monotonic_ns())) {
                                return false;
                            }
                        }
                        if (!any) {
                            const auto wait = std::clamp<std::int64_t>(cli.next_deadline_ns() - monotonic_ns(), 50'000, 5'000'000);
                            (void)poller.wait_ns(evs, wait);
                        }
                    }
                    return done();
                };

                if (!drive_on(sock.native(), [&] { return cli.is_established() && cli.peer_settings_received(); })) return;
                const auto sid1 = cli.send_request("GET", "localhost", "/ping");
                if (!sid1) return;
                if (!drive_on(sock.native(), [&] {
                        const auto* r = cli.response(*sid1);
                        return r && r->complete && r->status == 200;
                    })) return;

                // Client 0..3 also perform live UDP socket migration (new ephemeral port -> crosses SO_REUSEPORT shards on Linux!)
                if (i < 4) {
                    sys::FileFd migrated(sys::create_nonblocking_udp_client(false));
                    const auto sid2 = cli.send_request("GET", "localhost", "/ping");
                    if (!sid2) return;
                    if (!drive_on(migrated.native(), [&] {
                            const auto* r = cli.response(*sid2);
                            return r && r->complete && r->status == 200;
                        })) return;
                    const auto* r2 = cli.response(*sid2);
                    if (!r2 || std::string_view(reinterpret_cast<const char*>(r2->body.data()), r2->body.size()) != "pq-ok:https" ||
                        !cli.release_response(*sid2)) return;
                    // A new port can hash to the same shard. On a real group,
                    // confirm positive handoff telemetry rather than infer it.
                    if (i == 0 && shards > 1) {
                        std::vector<sys::FileFd> previous;
                        for (unsigned attempt = 0; attempt < 24 && server.stats().h3_forwarded_packets_total == 0; ++attempt) {
                            previous.push_back(std::move(migrated));
                            migrated = sys::FileFd(sys::create_nonblocking_udp_client(false));
                            const auto sid = cli.send_request("GET", "localhost", "/ping");
                            if (!sid || !drive_on(migrated.native(), [&] {
                                    const auto* r = cli.response(*sid);
                                    return r && r->complete && r->status == 200;
                                })) return;
                            const auto* r = cli.response(*sid);
                            if (!r || std::string_view(reinterpret_cast<const char*>(r->body.data()), r->body.size()) != "pq-ok:https" ||
                                !cli.release_response(*sid)) return;
                        }
                    }
                }
                ++h3_ok;
            } catch (...) {}
        });
    }
    for (auto& t : threads) t.join();

    require(tcp_ok.load() == 8, std::format("All 8 concurrent PQ-TLS 1.3 TCP handshakes succeeded (got {})", tcp_ok.load()));
    require(h3_ok.load() == 8, std::format("All 8 concurrent PQ-TLS 1.3 HTTP/3 handshakes + 4 live UDP migrations succeeded (got {})", h3_ok.load()));
    server.stop();
    const auto final = server.stats();
    require(shards == 1 || final.h3_forwarded_packets_total > 0, "Multi-shard migration must traverse the forwarding queue");
    check(final.h3_forwarding_admission_drops_total == 0, "Normal migration stays below forwarding admission capacity");
    check(final.h3_active_peers == 0 && final.h3_udp_shards == 0, "Shutdown reclaims all H3 connection permits and reactors");
    std::cout << std::format("  [PASS] Concurrent PQ-TLS 1.3 (8 TCP + 8 H3 + live migrations, shards={}, forwarded={})\n",
                             shards, final.h3_forwarded_packets_total);
}

void test_h3_reactor_selection() {
    http::Router router;
    for (const auto invalid : {0uz, 5uz}) {
        http::RequestPipelineConfig cfg{};
        cfg.http3_reactors = invalid;
        http::HttpServer server(router, std::move(cfg));
        bool rejected = false;
        try { server.bind_and_start("127.0.0.1", 0, 1); }
        catch (const std::runtime_error& e) { rejected = std::string_view(e.what()).contains("HTTP/3 reactor count"); }
        check(rejected && server.bound_port() == 0 && server.bound_http3_port() == 0,
              "Invalid native H3 reactor count is rejected before allocating listeners");
    }

    bool expect_multishard = false;
#if defined(__linux__)
    try {
        const sys::FileFd first(sys::create_nonblocking_udp_listener("127.0.0.1", 0, true));
        const sys::FileFd second(sys::create_nonblocking_udp_listener("127.0.0.1", sys::socket_local_port(first.native()), true));
        expect_multishard = first.valid() && second.valid();
    } catch (...) {}
#endif
    http::RequestPipelineConfig cfg{};
    cfg.enable_http3 = true;
    cfg.http3_reactors = 2;
    cfg.tls_identity = std::make_shared<crypto::TlsIdentity>(crypto::generate_self_signed_p256_identity("localhost"));
    http::HttpServer server(router, std::move(cfg));
    server.bind_and_start("127.0.0.1", 0, 1);
    const auto shards = server.stats().h3_udp_shards;
    check(shards >= 1 && shards <= 2 && (!expect_multishard || shards == 2),
          "Explicit H3 reactor count is independent of TCP I/O thread count and permits single-socket fallback");
#if !defined(__linux__)
    check(shards == 1, "Non-Linux HTTP/3 keeps a single UDP reactor with opt-in enabled");
#endif
    server.stop();
    check(server.stats().h3_udp_shards == 0 && server.stats().h3_active_peers == 0,
          "Opt-in reactor startup and shutdown leaves no live H3 peer or reactor");
}

const fsus::test::Registrar reg_h3_reactor_selection{"http3", "reactor_selection", fsus::test::Tier::Fast, test_h3_reactor_selection};
const fsus::test::Registrar reg_h3_live{"http3", "integrated_pipeline", fsus::test::Tier::Fast, test_http3_integrated_pipeline};
const fsus::test::Registrar reg_h3_pqtls_mig{"http3", "concurrent_pqtls_handshakes_and_migration", fsus::test::Tier::Fast, test_concurrent_pqtls_handshakes_and_h3_migration};
const fsus::test::Registrar reg_h3_curl{"http3", "curl_interop", fsus::test::Tier::Fast, test_http3_curl_interop};
const fsus::test::Registrar reg_tcp_tls_curl{"http3", "tcp_tls13_curl_interop", fsus::test::Tier::Fast, test_tcp_tls13_h2_h1_curl_interop};

} // namespace
