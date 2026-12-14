import std;
import fsus.types;
import fsus.sys;
import fsus.crypto;
import fsus.zip;
import fsus.markdown;
import fsus.aeds;
import fsus.contracts;
import fsus.pg;
import fsus.http;
import fsus.server.context;
import fsus.server.domains;
import fsus.test;
import fsus.test.http;

using namespace fsus;
using fsus::test::check;
using fsus::test::require;
using fsus::test::ascii_iequals;
using fsus::test::http_loopback_request;
using fsus::test::RawHttpResult;
using fsus::test::read_loopback_response;

namespace {

using ProbeTraceId = std::array<char, 32>;

struct ClientIoStamps {
    std::int64_t send_return_ns = 0;
    std::int64_t last_recv_return_ns = 0;
};

struct ClientStageSample {
    ProbeTraceId trace_id{};
    std::int64_t issued_ns = 0;
    std::int64_t completed_ns = 0;
    std::size_t generation = 0;
    ClientIoStamps io;
};

class KeepAliveBenchClient {
public:
    KeepAliveBenchClient(std::uint16_t port) : port_(port), sock_(sys::BlockingSocket::connect_tcp("127.0.0.1", port, 5000)) {
        sock_.set_timeout_ms(5000);
        rx_.reserve(32768);
    }

    struct RespInfo {
        int status = 0;
        std::size_t body_len = 0;
        bool gzip = false;
        double latency_us = 0.0;
        std::int64_t issued_ns = 0;
        std::int64_t completed_ns = 0;
        ProbeTraceId trace_id{};
        std::size_t generation = 0;
        ClientIoStamps io;
    };

    [[nodiscard]] static std::string format_get_request(
        std::uint16_t port, std::string_view path, bool accept_gzip) {
        return std::format(
            "GET {} HTTP/1.1\r\nHost: 127.0.0.1:{}\r\nConnection: keep-alive\r\n{}\r\n",
            path, port, accept_gzip ? "Accept-Encoding: gzip\r\n" : "");
    }

    RespInfo get(std::string_view path, bool accept_gzip = true, bool capture_stage = false,
                 std::span<const server::PrecompressedBlob> snapshot_bodies = {}) {
        return exchange(format_get_request(port_, path, accept_gzip), capture_stage, snapshot_bodies);
    }

    RespInfo exchange(std::string_view req, bool capture_stage,
                      std::span<const server::PrecompressedBlob> snapshot_bodies = {}) {
        const std::int64_t t0 = monotonic_ns();
        sock_.write_all(as_bytes(req));
        ClientIoStamps io;
        if (capture_stage) io.send_return_ns = monotonic_ns();

        std::size_t hdr_end = std::string::npos;
        while (true) {
            std::string_view cur(reinterpret_cast<const char*>(rx_.data() + rx_off_), rx_.size() - rx_off_);
            hdr_end = cur.find("\r\n\r\n");
            if (hdr_end != std::string_view::npos) break;
            io.last_recv_return_ns = refill(capture_stage);
        }

        std::string_view hdrs(reinterpret_cast<const char*>(rx_.data() + rx_off_), hdr_end);
        auto line_end = hdrs.find("\r\n");
        std::string_view sl = hdrs.substr(0, line_end);
        auto sp1 = sl.find(' ');
        auto sp2 = sl.find(' ', sp1 + 1);
        int status = 0;
        std::string_view code_sv = (sp2 == std::string_view::npos) ? sl.substr(sp1 + 1) : sl.substr(sp1 + 1, sp2 - sp1 - 1);
        (void)std::from_chars(code_sv.data(), code_sv.data() + code_sv.size(), status);

        std::size_t cl = 0;
        bool is_gz = false;
        ProbeTraceId trace_id{};
        const bool check_snapshot = !snapshot_bodies.empty() && status == 200;
        std::size_t generation = 0;
        std::size_t pos = line_end + 2;
        while (pos < hdrs.size()) {
            auto nl = hdrs.find("\r\n", pos);
            std::string_view line = (nl == std::string_view::npos) ? hdrs.substr(pos) : hdrs.substr(pos, nl - pos);
            if (auto col = line.find(':'); col != std::string_view::npos) {
                std::string_view k = line.substr(0, col);
                std::string_view v = line.substr(col + 1);
                while (!v.empty() && (v.front() == ' ' || v.front() == '\t')) v.remove_prefix(1);
                if (ascii_iequals(k, "Content-Length")) {
                    (void)std::from_chars(v.data(), v.data() + v.size(), cl);
                } else if (ascii_iequals(k, "Content-Encoding") && ascii_iequals(v, "gzip")) {
                    is_gz = true;
                } else if (capture_stage && v.size() == trace_id.size() && ascii_iequals(k, "X-Fsus-Trace-Id")) {
                    std::memcpy(trace_id.data(), v.data(), trace_id.size());
                } else if (check_snapshot && ascii_iequals(k, wire::headers::SearchIndexGeneration)) {
                    if (v.empty() || generation != 0) throw std::runtime_error("Invalid snapshot generation header");
                    auto [end, ec] = std::from_chars(v.data(), v.data() + v.size(), generation);
                    if (ec != std::errc{} || end != v.data() + v.size() || generation == 0 ||
                        generation > snapshot_bodies.size()) {
                        throw std::runtime_error("Invalid snapshot generation header");
                    }
                }
            }
            if (nl == std::string_view::npos) break;
            pos = nl + 2;
        }

        const std::size_t total_need = hdr_end + 4 + cl;
        while (rx_.size() - rx_off_ < total_need) {
            io.last_recv_return_ns = refill(capture_stage);
        }
        const auto body_received_ns = check_snapshot ? monotonic_ns() : 0;
        if (check_snapshot) {
            if (generation == 0) throw std::runtime_error("Missing snapshot generation header");
            const auto& expected = snapshot_bodies[generation - 1];
            const auto body = std::span(rx_).subspan(rx_off_ + hdr_end + 4, cl);
            if (!std::ranges::equal(body, is_gz ? expected.gzip : expected.raw)) {
                throw std::runtime_error("Snapshot response body does not match its generation");
            }
        }
        rx_off_ += total_need;
        if (rx_off_ == rx_.size()) {
            rx_.clear();
            rx_off_ = 0;
        }
        const std::int64_t t1 = check_snapshot ? body_received_ns : monotonic_ns();
        return RespInfo{status, cl, is_gz, static_cast<double>(t1 - t0) / 1000.0, t0, t1, trace_id, generation, io};
    }

private:
    std::int64_t refill(bool capture_stage) {
        if (rx_off_ > 0 && rx_off_ > rx_.size() / 2) {
            rx_.erase(rx_.begin(), rx_.begin() + static_cast<std::ptrdiff_t>(rx_off_));
            rx_off_ = 0;
        }
        // recv initializes the prefix copied into rx_ below.
        std::array<std::uint8_t, 16384> tmp;
        std::size_t n = sock_.read_some(tmp);
        const auto recv_return_ns = capture_stage ? monotonic_ns() : 0;
        if (n == 0) throw std::runtime_error("KeepAliveBenchClient EOF");
        rx_.insert(rx_.end(), tmp.data(), tmp.data() + n);
        return recv_return_ns;
    }

    std::uint16_t port_;
    sys::BlockingSocket sock_;
    std::vector<std::uint8_t> rx_;
    std::size_t rx_off_ = 0;
};

struct LatencySummary {
    std::size_t attempted = 0;
    std::size_t ok_200 = 0;
    std::size_t transient_503 = 0;
    std::size_t other_http_errors = 0;
    std::size_t timeouts = 0;
    std::size_t transport_errors = 0;
    double ok_rps = 0.0;
    // Percentiles computed EXCLUSIVELY over verified HTTP 200 OK responses (never mixed with 503/errors!)
    double ok_p50_us = 0.0;
    double ok_p95_us = 0.0;
    double ok_p99_us = 0.0;
    double ok_p999_us = 0.0;
    double ok_max_us = 0.0;
    std::vector<ClientStageSample> stage_samples;

    [[nodiscard]] std::size_t total_failures() const noexcept {
        return transient_503 + other_http_errors + timeouts + transport_errors;
    }
    [[nodiscard]] double error_rate_pct() const noexcept {
        return attempted == 0 ? 0.0 : (100.0 * static_cast<double>(total_failures()) / static_cast<double>(attempted));
    }
    [[nodiscard]] double timeout_rate_pct() const noexcept {
        return attempted == 0 ? 0.0 : (100.0 * static_cast<double>(timeouts) / static_cast<double>(attempted));
    }
};

// The fixture's existing WAF and traffic hooks stamp the real article route without
// changing the production reactor. D/C use one reactor; slots are only appended and
// remain allocated until that server stops, including after a failed/timeout probe.
struct StageTrace {
    struct Stamp {
        ProbeTraceId trace_id{};
        std::int64_t ns = 0;
    };
    static constexpr std::size_t capacity = 65'536;

    std::vector<Stamp> before{capacity}, ready{capacity};
    std::atomic<std::size_t> before_count{0}, ready_count{0};
    std::atomic<bool> active{false};

    void record(const http::Request& req, std::vector<Stamp>& stamps,
                std::atomic<std::size_t>& count) noexcept {
        if (!active.load(std::memory_order_relaxed) || !req.on_reactor_thread ||
            req.path != "/api/binary/article/1.aeds" || req.trace_id.size() != 32) return;
        const auto ns = monotonic_ns();
        const auto slot = count.load(std::memory_order_relaxed);
        if (slot < stamps.size()) {
            auto& stamp = stamps[slot];
            std::memcpy(stamp.trace_id.data(), req.trace_id.data(), stamp.trace_id.size());
            stamp.ns = ns;
        }
        // One reactor writes these slots; publishing afterward makes each stamp visible
        // to a report even when an earlier client timed out before its server callback.
        count.store(slot + 1, std::memory_order_release);
    }

    void record_before(const http::Request& req) noexcept { record(req, before, before_count); }
    void record_ready(const http::Request& req, int status) noexcept {
        if (status == 200) record(req, ready, ready_count);
    }

    void report(std::string_view label, const LatencySummary& summary) const {
        struct Pair { std::int64_t before_ns = 0, ready_ns = 0; };
        struct SlowSample {
            const ClientStageSample* client;
            const Pair* server;
        };
        std::unordered_map<std::string_view, Pair> by_trace;
        const auto published_before = before_count.load(std::memory_order_acquire);
        const auto published_ready = ready_count.load(std::memory_order_acquire);
        by_trace.reserve(std::min(published_before, before.size()));
        const auto add = [&](const std::vector<Stamp>& stamps, std::size_t count, bool is_ready) {
            for (std::size_t i = 0; i < std::min(count, stamps.size()); ++i) {
                const auto& stamp = stamps[i];
                auto& pair = by_trace[std::string_view(stamp.trace_id.data(), stamp.trace_id.size())];
                if (is_ready) pair.ready_ns = stamp.ns;
                else pair.before_ns = stamp.ns;
            }
        };
        add(before, published_before, false);
        add(ready, published_ready, true);

        std::array<std::vector<double>, 3> phase_us;
        for (auto& phase : phase_us) phase.reserve(summary.stage_samples.size());
        std::array<std::vector<double>, 4> io_us;
        for (auto& phase : io_us) phase.reserve(summary.stage_samples.size());
        std::size_t unmatched = 0, wall_over_gate = 0;
        std::array<std::size_t, 3> largest_over_gate{};
        // Stored after the probes stop. The output cap keeps failures legible.
        std::vector<SlowSample> slow;
        for (const auto& sample : summary.stage_samples) {
            const auto it = by_trace.find(std::string_view(sample.trace_id.data(), sample.trace_id.size()));
            if (it == by_trace.end() || sample.trace_id[0] == '\0' ||
                sample.issued_ns > it->second.before_ns ||
                it->second.before_ns > it->second.ready_ns ||
                it->second.ready_ns > sample.completed_ns) {
                ++unmatched;
                continue;
            }
            const std::array<double, 3> phases{
                static_cast<double>(it->second.before_ns - sample.issued_ns) / 1000.0,
                static_cast<double>(it->second.ready_ns - it->second.before_ns) / 1000.0,
                static_cast<double>(sample.completed_ns - it->second.ready_ns) / 1000.0,
            };
            for (std::size_t i = 0; i < phases.size(); ++i) phase_us[i].push_back(phases[i]);
            const auto& [send_return_ns, last_recv_return_ns] = sample.io;
            const bool has_io = send_return_ns != 0 && last_recv_return_ns != 0;
            if (has_io) {
                io_us[0].push_back(static_cast<double>(send_return_ns - sample.issued_ns) / 1000.0);
                io_us[1].push_back(static_cast<double>(it->second.before_ns - send_return_ns) / 1000.0);
                io_us[2].push_back(static_cast<double>(last_recv_return_ns - it->second.ready_ns) / 1000.0);
                io_us[3].push_back(static_cast<double>(sample.completed_ns - last_recv_return_ns) / 1000.0);
            }
            if (sample.completed_ns - sample.issued_ns >= 2'500'000) {
                ++wall_over_gate;
                const auto largest = static_cast<std::size_t>(std::ranges::max_element(phases) - phases.begin());
                ++largest_over_gate[largest];
                if (has_io) slow.push_back({&sample, &it->second});
            }
        }
        const auto p99 = [](std::vector<double>& values) {
            if (values.empty()) return 0.0;
            std::ranges::sort(values);
            return values[static_cast<std::size_t>(0.99 * static_cast<double>(values.size() - 1))];
        };
        std::cout << std::format(
            "  [stage] {}: matched={}/{} missing={} overflow={} | P99 issue-to-pre-route={:.1f}us "
            "pre-route-to-ready={:.1f}us ready-to-client={:.1f}us | wall>=2.5ms={} "
            "largest(issue/pre-route/client)={}/{}/{}\n",
            label, phase_us[0].size(), summary.stage_samples.size(), unmatched,
            published_before > before.size() || published_ready > ready.size(),
            p99(phase_us[0]), p99(phase_us[1]), p99(phase_us[2]), wall_over_gate,
            largest_over_gate[0], largest_over_gate[1], largest_over_gate[2]);
        std::cout << std::format(
            "  [stage-io] {}: matched_client_io={}/{} | P99 issue-to-send-return={:.1f}us "
            "send-return-to-pre-route={:.1f}us ready-to-last-recv-return={:.1f}us last-recv-return-to-complete={:.1f}us\n",
            label, io_us[0].size(), phase_us[0].size(), p99(io_us[0]), p99(io_us[1]), p99(io_us[2]), p99(io_us[3]));
        if (wall_over_gate == 0) return;

        constexpr std::size_t max_slow_rows = 32;
        const auto rows = std::min(max_slow_rows, slow.size());
        const auto rtt_ns = [](const SlowSample& row) { return row.client->completed_ns - row.client->issued_ns; };
        std::ranges::partial_sort(slow, slow.begin() + static_cast<std::ptrdiff_t>(rows), std::ranges::greater{}, rtt_ns);
        std::cout << std::format(
            "  [stage-io] {}: shown={} matched_client_io={}/{} slow replies\n",
            label, rows, slow.size(), wall_over_gate);
        for (const auto& row : std::span{slow}.first(rows)) {
            const auto& client = *row.client;
            const auto& server = *row.server;
            const auto& [send_return_ns, last_recv_return_ns] = client.io;
            std::cout << std::format(
                "  [stage-io] {}: trace={} rtt_ns={} issue_ns={} send_return_ns={} pre_route_ns={} ready_ns={} "
                "last_recv_return_ns={} complete_ns={} | issue_to_send_return_ns={} send_return_to_pre_route_ns={} "
                "pre_route_to_ready_ns={} ready_to_last_recv_return_ns={} last_recv_return_to_complete_ns={}\n",
                label, std::string_view(client.trace_id.data(), client.trace_id.size()), rtt_ns(row),
                client.issued_ns, send_return_ns, server.before_ns, server.ready_ns, last_recv_return_ns,
                client.completed_ns, send_return_ns - client.issued_ns, server.before_ns - send_return_ns,
                server.ready_ns - server.before_ns, last_recv_return_ns - server.ready_ns,
                client.completed_ns - last_recv_return_ns);
        }
    }
};

// A paced send callback releases all four hot clients after their first completed
// request. Waiting occurs between requests, never inside a measured RTT.
struct FirstPacedGate {
    std::counting_semaphore<4> permits{0};
    std::atomic<bool> released{false};
    std::atomic<bool> paced_started{false};

    void signal_paced() noexcept {
        paced_started.store(true, std::memory_order_release);
        cancel();
    }

    void cancel() noexcept {
        if (!released.exchange(true, std::memory_order_acq_rel)) permits.release(4);
    }

    [[nodiscard]] bool wait_for_pacing() noexcept {
        if (!permits.try_acquire_for(std::chrono::seconds(5))) {
            cancel();
            return false;
        }
        return paced_started.load(std::memory_order_acquire);
    }
};

struct WindowProbeReceipt {
    std::int64_t last_issued_ns = 0;

    constexpr void observe(std::int64_t issued_ns, std::int64_t completed_ns, std::int64_t deadline_ns) noexcept {
        if (completed_ns <= deadline_ns) last_issued_ns = issued_ns;
    }

    [[nodiscard]] constexpr bool follows(std::int64_t event_ns) const noexcept {
        return event_ns < last_issued_ns;
    }
};

static_assert([] {
    WindowProbeReceipt receipt;
    receipt.observe(10, 30, 50);
    if (receipt.follows(20)) return false;
    receipt.observe(40, 60, 50);
    if (receipt.follows(20)) return false;
    receipt.observe(40, 50, 50);
    return receipt.follows(20) && !receipt.follows(40);
}(), "Cover the final workload event with a new probe that completes within the window");

class ProbeWindow {
public:
    ProbeWindow(const http::HttpServer& server, int hot_clients, int drivers)
        : server_(server), driver_count_(drivers), connecting_(hot_clients + drivers), probing_(hot_clients), pending_drivers_(drivers),
          hot_receipts_(static_cast<std::size_t>(hot_clients)) {}

    void wait_for_start() noexcept {
        if (connecting_.fetch_sub(1, std::memory_order_acq_rel) == 1) open();
        start_.wait();
    }

    void note_success(const KeepAliveBenchClient::RespInfo& reply, WindowProbeReceipt& receipt) noexcept {
        if (receipt.last_issued_ns == 0 && reply.completed_ns <= deadline_ns_) note_first_reply(reply.completed_ns);
        receipt.observe(reply.issued_ns, reply.completed_ns, deadline_ns_);
    }

    [[nodiscard]] std::int64_t wait_for_first_reply() noexcept {
        if (stopped() || !first_reply_.try_acquire_until(time_point(deadline_ns_))) return 0;
        return first_reply_ns();
    }

    [[nodiscard]] std::int64_t first_reply_ns() const noexcept {
        return std::max<std::int64_t>(0, first_reply_ns_.load(std::memory_order_relaxed));
    }

    void hot_client_done(std::size_t client, WindowProbeReceipt receipt) noexcept {
        hot_receipts_[client] = receipt;
        if (probing_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            deferred_at_end_ = server_.stats().fast_path_deferred_total;
            stopped_.store(true, std::memory_order_release);
        }
    }

    void driver_covered(std::int64_t completed_ns) noexcept {
        auto latest = coverage_ns_.load(std::memory_order_relaxed);
        while (latest < completed_ns &&
               !coverage_ns_.compare_exchange_weak(latest, completed_ns, std::memory_order_relaxed)) {}
        pending_drivers_.fetch_sub(1, std::memory_order_acq_rel);
    }

    [[nodiscard]] bool needs_more_probes(WindowProbeReceipt receipt = {}) const noexcept {
        return !stopped() && (pending_drivers_.load(std::memory_order_acquire) != 0 ||
                !receipt.follows(coverage_ns_.load(std::memory_order_relaxed))) && monotonic_ns() < deadline_ns_;
    }

    [[nodiscard]] bool covered() const noexcept {
        if (pending_drivers_.load(std::memory_order_acquire) != 0) return false;
        const auto event_ns = coverage_ns_.load(std::memory_order_relaxed);
        return std::ranges::any_of(hot_receipts_, [event_ns](auto receipt) { return receipt.follows(event_ns); });
    }

    void cancel_start() noexcept {
        stopped_.store(true, std::memory_order_release);
        note_first_reply(-1);
        open();
    }

    [[nodiscard]] bool stopped() const noexcept { return stopped_.load(std::memory_order_acquire); }
    [[nodiscard]] std::int64_t start_ns() const noexcept { return start_ns_; }
    [[nodiscard]] std::int64_t deadline_ns() const noexcept { return deadline_ns_; }
    [[nodiscard]] std::uint64_t probe_window_deferrals() const noexcept { return deferred_at_end_ - deferred_at_start_; }
    static std::chrono::steady_clock::time_point time_point(std::int64_t ns) noexcept {
        return std::chrono::steady_clock::time_point{} + std::chrono::nanoseconds(ns);
    }

private:
    void note_first_reply(std::int64_t reply_ns) noexcept {
        std::int64_t expected = 0;
        if (first_reply_ns_.compare_exchange_strong(expected, reply_ns, std::memory_order_relaxed)) {
            first_reply_.release(driver_count_);
        }
    }

    void open() noexcept {
        if (!opened_.test_and_set(std::memory_order_acq_rel)) {
            deferred_at_start_ = server_.stats().fast_path_deferred_total;
            start_ns_ = monotonic_ns();
            deadline_ns_ = start_ns_ + std::chrono::nanoseconds(std::chrono::seconds(5)).count();
            start_.count_down();
        }
    }

    const http::HttpServer& server_;
    const int driver_count_;
    std::atomic<int> connecting_, probing_, pending_drivers_;
    std::latch start_{1};
    std::counting_semaphore<> first_reply_{0};
    std::atomic<std::int64_t> first_reply_ns_{0};
    std::atomic_flag opened_{};
    std::atomic<bool> stopped_{false};
    std::uint64_t deferred_at_start_ = 0, deferred_at_end_ = 0;
    std::int64_t start_ns_ = 0, deadline_ns_ = 0;
    std::atomic<std::int64_t> coverage_ns_{0};
    std::vector<WindowProbeReceipt> hot_receipts_;
};

class SnapshotSwapProbe {
public:
    static constexpr int clients = 4;
    static constexpr int store_count = 20;
    static constexpr int attempts_per_store = 25;
    static constexpr int attempts_per_client = store_count * attempts_per_store;
    using Bodies = std::array<server::PrecompressedBlob, store_count + 1>;

    SnapshotSwapProbe(ProbeWindow& window, const Bodies& bodies) : window_(window), bodies_(bodies) {}

    [[nodiscard]] bool preflight(KeepAliveBenchClient& client, std::string_view path) {
        const auto reply = client.get(path, true, false, bodies_);
        if (reply.status != 200 || reply.generation != 1 || reply.completed_ns > window_.deadline_ns()) {
            throw std::runtime_error("Snapshot probe preflight did not read generation 1 before the deadline");
        }
        {
            std::lock_guard lock(mu_);
            ++primed_;
        }
        changed_.notify_all();
        return wait_for([&] { return measurement_start_ns_ != 0; });
    }

    [[nodiscard]] bool before_store(std::size_t index, std::int64_t earliest_ns) {
        if (!wait_for([&] { return primed_ == clients && witnessed_ == index; })) return false;
        if (earliest_ns <= monotonic_ns()) return true;
        std::unique_lock lock(mu_);
        changed_.wait_until(lock, ProbeWindow::time_point(std::min(earliest_ns, window_.deadline_ns())),
                            [&] { return cancelled_; });
        return !cancelled_ && !window_.stopped() && monotonic_ns() < window_.deadline_ns();
    }

    void start_measurement() {
        {
            std::lock_guard lock(mu_);
            measurement_start_ns_ = monotonic_ns();
        }
        changed_.notify_all();
    }

    void store_returned() {
        {
            std::lock_guard lock(mu_);
            ++stored_;
        }
        changed_.notify_all();
    }

    [[nodiscard]] bool before_attempt(int client, int attempt) {
        if (monotonic_ns() >= window_.deadline_ns()) return false;
        // If the writer is preempted when the window opens, a peer contributes at most one early request.
        if (client != 0) return attempt != 1 || wait_for([&] { return stored_ != 0; });
        if (attempt >= attempts_per_client || attempt % attempts_per_store != 0) return true;
        return wait_for([&] { return stored_ > static_cast<std::size_t>(attempt / attempts_per_store); });
    }

    void observe(int client, int attempt, const KeepAliveBenchClient::RespInfo& reply) {
        if (reply.completed_ns > window_.deadline_ns()) throw std::runtime_error("Snapshot probe timed out");
        // Only this client waits between later generations.
        if (client != 0 || attempt >= attempts_per_client) return;
        const auto slot = static_cast<std::size_t>(attempt / attempts_per_store);
        if (reply.status == 200) {
            if (reply.generation != slot + 2) throw std::runtime_error("Snapshot witness read the wrong generation");
            ++replies_[slot];
        }
        if ((attempt + 1) % attempts_per_store != 0) return;
        if (replies_[slot] == 0) throw std::runtime_error("Snapshot witness did not read the installed generation");
        {
            std::lock_guard lock(mu_);
            ++witnessed_;
        }
        changed_.notify_all();
    }

    void cancel(std::exception_ptr error = {}) {
        {
            std::lock_guard lock(mu_);
            cancelled_ = true;
            if (!error_) error_ = std::move(error);
        }
        window_.cancel_start();
        changed_.notify_all();
    }

    [[nodiscard]] const Bodies& bodies() const noexcept { return bodies_; }

    // Read these after the swapper and probe clients have joined.
    [[nodiscard]] bool covered() const noexcept { return !cancelled_ && witnessed_ == store_count; }
    [[nodiscard]] const auto& replies() const noexcept { return replies_; }
    [[nodiscard]] const std::exception_ptr& error() const noexcept { return error_; }
    [[nodiscard]] std::int64_t measurement_start_ns() const noexcept { return measurement_start_ns_; }

private:
    template <typename Predicate>
    [[nodiscard]] bool wait_for(Predicate ready) {
        std::unique_lock lock(mu_);
        return changed_.wait_until(lock, ProbeWindow::time_point(window_.deadline_ns()),
                                   [&] { return cancelled_ || ready(); }) &&
            !cancelled_ && !window_.stopped() && monotonic_ns() < window_.deadline_ns();
    }

    ProbeWindow& window_;
    const Bodies& bodies_;
    std::mutex mu_;
    std::condition_variable changed_;
    int primed_ = 0;
    std::size_t stored_ = 0;
    std::size_t witnessed_ = 0;
    std::int64_t measurement_start_ns_ = 0;
    bool cancelled_ = false;
    std::array<std::size_t, store_count> replies_{};
    std::exception_ptr error_;
};

struct ProbeTiming {
    struct WaitSample {
        std::int64_t deadline_ns = 0;
        std::int64_t entered_ns = 0;
        std::int64_t returned_ns = 0;
    };

    std::chrono::nanoseconds span;
    std::int64_t origin_ns = 0;
    std::vector<std::int64_t> issued_ns;
    std::vector<std::int64_t> last_issued_ns;
    std::vector<unsigned> reanchors;
    std::vector<WaitSample> initial_waits;

    [[nodiscard]] std::int64_t offset_ns(std::size_t slot) const noexcept {
        return span.count() * static_cast<std::int64_t>(slot) / static_cast<std::int64_t>(issued_ns.size() - 1);
    }
};

LatencySummary run_keepalive_probes(std::uint16_t port, std::string_view path, int num_clients, int reqs_per_client,
                                    ProbeWindow* window = nullptr, ProbeTiming* timing = nullptr,
                                    LatencySummary* full_window_summary = nullptr, bool capture_stage = false,
                                    FirstPacedGate* first_paced_gate = nullptr, SnapshotSwapProbe* swap_probe = nullptr) {
    struct Measurements {
        explicit Measurements(int clients)
            : per_client_ok_lats(static_cast<std::size_t>(clients)),
              per_client_stages(static_cast<std::size_t>(clients)) {}
        std::vector<std::vector<double>> per_client_ok_lats;
        std::vector<std::vector<ClientStageSample>> per_client_stages;
        std::atomic<std::size_t> attempted{0}, t503{0}, other_http{0}, timeouts{0}, transport_err{0};
    };
    Measurements initial(num_clients), continued(window ? num_clients : 0);
    std::vector<std::int64_t> initial_finished(window ? static_cast<std::size_t>(num_clients) : 0);
    const std::size_t total_attempted = static_cast<std::size_t>(num_clients) * static_cast<std::size_t>(reqs_per_client);
    for (auto& latencies : initial.per_client_ok_lats) latencies.reserve(static_cast<std::size_t>(reqs_per_client));
    if (capture_stage) {
        for (auto& samples : initial.per_client_stages) samples.reserve(static_cast<std::size_t>(reqs_per_client));
    }
    const bool scheduled = timing && timing->span.count() > 0;
    const std::span<const server::PrecompressedBlob> snapshot_bodies = swap_probe
        ? std::span<const server::PrecompressedBlob>(swap_probe->bodies()) : std::span<const server::PrecompressedBlob>{};
    const std::string scheduled_request = scheduled
        ? KeepAliveBenchClient::format_get_request(port, path, true) : std::string{};
    if (timing) {
        require(total_attempted > 1, "Probe timing spans at least two request issues");
        timing->issued_ns.assign(total_attempted, 0);
        timing->last_issued_ns.assign(static_cast<std::size_t>(num_clients), 0);
        timing->reanchors.assign(static_cast<std::size_t>(num_clients), 0);
        if (scheduled) timing->initial_waits.resize(total_attempted);
    }
    const std::int64_t t0 = monotonic_ns();
    {
        std::vector<std::jthread> threads;
        threads.reserve(static_cast<std::size_t>(num_clients));
        for (int c = 0; c < num_clients; ++c) {
            auto probe = [&, c]() {
                const auto client = static_cast<std::size_t>(c);
                std::unique_ptr<KeepAliveBenchClient> cli;
                const auto record_exception = [](Measurements& measurements, std::string_view message) {
                    if (message.find("timed out") != std::string_view::npos) {
                        measurements.timeouts.fetch_add(1, std::memory_order_relaxed);
                    } else {
                        measurements.transport_err.fetch_add(1, std::memory_order_relaxed);
                    }
                };
                int first_request = 0;
                WindowProbeReceipt receipt;
                std::int64_t last_issued_ns = 0;
                std::size_t actual_initial_attempts = 0;
                if (window) {
                    try { cli = std::make_unique<KeepAliveBenchClient>(port); }
                    catch (const std::exception& e) { record_exception(initial, e.what()); first_request = 1; }
                    catch (...) { initial.transport_err.fetch_add(1, std::memory_order_relaxed); first_request = 1; }
                    window->wait_for_start();
                    if (window->stopped()) return;
                }
                if (swap_probe) {
                    try {
                        if (!cli || !swap_probe->preflight(*cli, path)) {
                            swap_probe->cancel();
                            return;
                        }
                    } catch (...) {
                        swap_probe->cancel(std::current_exception());
                        return;
                    }
                }
                auto issue_origin = window ? window->start_ns() : t0;
                constexpr std::int64_t tolerated_intervals = 3;
                const auto tolerated_lag_ns = scheduled ? tolerated_intervals *
                    timing->offset_ns(static_cast<std::size_t>(num_clients)) : 0;
                for (int i = first_request; !window || !window->stopped(); ++i) {
                    if (i >= reqs_per_client && (!window || !window->needs_more_probes(receipt))) break;
                    if (swap_probe && !swap_probe->before_attempt(c, i)) {
                        swap_probe->cancel();
                        break;
                    }
                    auto& measurements = i < reqs_per_client ? initial : continued;
                    if (i >= reqs_per_client) continued.attempted.fetch_add(1, std::memory_order_relaxed);
                    else if (swap_probe) ++actual_initial_attempts;
                    try {
                        if (!cli) cli = std::make_unique<KeepAliveBenchClient>(port);
                        const auto slot = static_cast<std::size_t>(i * num_clients + c);
                        const auto planned_issue_ns = scheduled ? issue_origin + timing->offset_ns(slot) : 0;
                        if (scheduled) {
                            // Each client writes a contiguous, private slice of the initial wait samples.
                            auto* wait = i < reqs_per_client
                                ? &timing->initial_waits[client * static_cast<std::size_t>(reqs_per_client) +
                                                         static_cast<std::size_t>(i)]
                                : nullptr;
                            const auto entered = wait ? monotonic_ns() : 0;
                            std::this_thread::sleep_until(ProbeWindow::time_point(planned_issue_ns));
                            if (wait) *wait = {planned_issue_ns, entered, monotonic_ns()};
                        }
                        auto r = scheduled ? cli->exchange(scheduled_request, capture_stage)
                                           : cli->get(path, true, capture_stage, snapshot_bodies);
                        if (scheduled && r.issued_ns - planned_issue_ns > tolerated_lag_ns) {
                            // Retain ordinary timer jitter while discarding backlog beyond three turns on this client.
                            issue_origin += r.issued_ns - planned_issue_ns - tolerated_lag_ns;
                            ++timing->reanchors[client];
                        }
                        if (swap_probe) swap_probe->observe(c, i, r);
                        if (r.status == 200) {
                            if (window) window->note_success(r, receipt);
                            if (timing) {
                                last_issued_ns = r.issued_ns;
                                if (i < reqs_per_client) timing->issued_ns[slot] = r.issued_ns;
                            }
                            measurements.per_client_ok_lats[client].push_back(r.latency_us);
                            if (capture_stage) {
                                measurements.per_client_stages[client].push_back(
                                    {r.trace_id, r.issued_ns, r.completed_ns, r.generation, r.io});
                            }
                        } else if (r.status == 503) {
                            // Never mix 503 fast-fails into 200 OK latency samples!
                            measurements.t503.fetch_add(1, std::memory_order_relaxed);
                            cli.reset();
                        } else {
                            measurements.other_http.fetch_add(1, std::memory_order_relaxed);
                            cli.reset();
                            if (swap_probe) swap_probe->cancel();
                        }
                    } catch (const std::exception& e) {
                        // Never silently swallow socket timeouts or connection errors!
                        record_exception(measurements, e.what());
                        cli.reset();
                        if (swap_probe) swap_probe->cancel(std::current_exception());
                    } catch (...) {
                        measurements.transport_err.fetch_add(1, std::memory_order_relaxed);
                        cli.reset();
                        if (swap_probe) swap_probe->cancel(std::current_exception());
                    }
                    if (i == first_request && first_paced_gate && !first_paced_gate->wait_for_pacing()) {
                        if (window) window->cancel_start();
                        break;
                    }
                    if (window && i + 1 == reqs_per_client) initial_finished[client] = monotonic_ns();
                }
                if (swap_probe) initial.attempted.fetch_add(actual_initial_attempts, std::memory_order_relaxed);
                if (timing) timing->last_issued_ns[client] = last_issued_ns;
                if (window) window->hot_client_done(client, receipt);
            };
            try {
                threads.emplace_back(probe);
            } catch (...) {
                if (swap_probe) swap_probe->cancel(std::current_exception());
                else if (window) window->cancel_start();
                if (first_paced_gate) first_paced_gate->cancel();
                throw;
            }
        }
    }
    const auto finished = monotonic_ns();
    if (timing) timing->origin_ns = window ? window->start_ns() : t0;
    auto summarize = [&](const Measurements* extra, std::int64_t finish) {
        const auto wall_s = std::max(1e-6, static_cast<double>(finish - t0) / 1e9);
        const auto count = [&](auto field) {
            return (initial.*field).load(std::memory_order_relaxed) +
                (extra ? (extra->*field).load(std::memory_order_relaxed) : 0);
        };
        const auto latency_count = [](const Measurements& measurements) {
            std::size_t size = 0;
            for (const auto& latencies : measurements.per_client_ok_lats) size += latencies.size();
            return size;
        };
        std::vector<double> ok_all;
        ok_all.reserve(latency_count(initial) + (extra ? latency_count(*extra) : 0));
        for (const auto& v : initial.per_client_ok_lats) ok_all.insert(ok_all.end(), v.begin(), v.end());
        if (extra) {
            for (const auto& v : extra->per_client_ok_lats) ok_all.insert(ok_all.end(), v.begin(), v.end());
        }
        std::sort(ok_all.begin(), ok_all.end());
        std::vector<ClientStageSample> stage_samples;
        if (capture_stage) {
            stage_samples.reserve(ok_all.size());
            for (const auto& v : initial.per_client_stages) stage_samples.insert(stage_samples.end(), v.begin(), v.end());
            if (extra) {
                for (const auto& v : extra->per_client_stages) stage_samples.insert(stage_samples.end(), v.begin(), v.end());
            }
        }
        const auto pct = [&](double p) {
            if (ok_all.empty()) return 0.0;
            const auto idx = static_cast<std::size_t>(p * static_cast<double>(ok_all.size() - 1));
            return ok_all[idx];
        };
        return LatencySummary{
            .attempted = (swap_probe ? 0 : total_attempted) + count(&Measurements::attempted),
            .ok_200 = ok_all.size(),
            .transient_503 = count(&Measurements::t503),
            .other_http_errors = count(&Measurements::other_http),
            .timeouts = count(&Measurements::timeouts),
            .transport_errors = count(&Measurements::transport_err),
            .ok_rps = static_cast<double>(ok_all.size()) / wall_s,
            .ok_p50_us = pct(0.50),
            .ok_p95_us = pct(0.95),
            .ok_p99_us = pct(0.99),
            .ok_p999_us = pct(0.999),
            .ok_max_us = ok_all.empty() ? 0.0 : ok_all.back(),
            .stage_samples = std::move(stage_samples),
        };
    };
    if (full_window_summary) *full_window_summary = summarize(&continued, finished);
    const auto initial_finish = window ? *std::ranges::max_element(initial_finished) : finished;
    return summarize(nullptr, initial_finish);
}

struct PacedFileTrace {
    std::atomic<unsigned> paced_attempts{0};
    std::atomic<std::int64_t> first_paced_attempt_ns{0};
    std::atomic<std::int64_t> last_paced_attempt_ns{0};
    std::atomic<std::int64_t> released_ns{0};

    [[nodiscard]] std::int64_t completion_after(std::int64_t window_start_ns) const noexcept {
        const auto released = released_ns.load(std::memory_order_acquire);
        const auto last_attempt = last_paced_attempt_ns.load(std::memory_order_relaxed);
        if (window_start_ns < last_attempt && last_attempt <= released &&
            paced_attempts.load(std::memory_order_relaxed) >= 2) {
            return released;
        }
        return 0;
    }
};

void probe_cold_flight_worker_contention() {
    using namespace std::chrono_literals;
    using Format = server::ArticleArtifactFormat;
    constexpr auto format = Format::Aeds;
    constexpr std::size_t workers = 2;
    for (const int scenario : {0, 1, 2}) {
        const bool use_deferred = scenario != 0;
        const bool fail_render = scenario == 2;
        server::ColdArticleCache cold;
        std::binary_semaphore leader_started(0), release_render(0), unrelated_seen(0);
        std::counting_semaphore<2> cold_dispatched(0);
        std::promise<void> unrelated_started;
        auto unrelated_start = unrelated_started.get_future();
        std::atomic<int> renders{0};

        http::Router router;
        const http::RouteMetadata inline_probe{http::RatePolicy::None, false, false, true};
        router.add(http::Method::Get, "/cold", [&](const http::Request& req) {
            if (req.on_reactor_thread) return http::Response::defer_to_work_pool();
            cold_dispatched.release();
            server::ColdArticleCache::WaitRegistration wait;
            auto artifact = cold.get_or_render(7, format, [&] {
                if (renders.fetch_add(1) == 0) leader_started.release();
                if (!release_render.try_acquire_for(4s)) throw std::runtime_error("fixture leader not released");
                if (fail_render) throw std::runtime_error("injected cold render failure");
                auto result = std::make_shared<server::PublishedArticleArtifact>();
                result->detail_aeds = {1, 2, 3};
                return result;
            }, use_deferred && req.allow_deferred_response ? &wait : nullptr);
            if (!wait) return http::Response::aeds_shared(artifact, artifact->detail_aeds);
            http::Response pending;
            pending.ensure_cold().deferred_registration = std::make_shared<http::Response::DeferredRegistration>(
                [wait = std::move(wait)](http::Response::DeferredReply reply) {
                    wait([reply = std::move(reply)](auto art, std::exception_ptr err) {
                        auto out = art ? http::Response::aeds_shared(art, art->detail_aeds) : http::Response{};
                        reply(std::move(out), err);
                    });
                });
            return pending;
        }, {http::RatePolicy::Query, false, false, true});
        router.add(http::Method::Get, "/admission", [](const http::Request&) {
            return http::Response::text("admitted", 200);
        }, {http::RatePolicy::Query, false, false, true});
        router.add(http::Method::Get, "/independent", [&](const http::Request& req) {
            if (req.on_reactor_thread) {
                unrelated_seen.release();
                return http::Response::defer_to_work_pool();
            }
            unrelated_started.set_value();
            return http::Response::text("independent", 200);
        }, inline_probe);
        router.add(http::Method::Get, "/inline", [](const http::Request&) {
            return http::Response::text("inline", 200);
        }, inline_probe);

        http::RequestPipelineConfig cfg;
        cfg.lease_is_current = [] { return true; };
        cfg.work_threads = workers;
        cfg.query_permits = 2;
        cfg.query_rate_per_sec = 1'000'000;
        http::HttpServer srv(router, cfg);
        srv.bind_and_start("127.0.0.1", 0, 1);
        const auto port = srv.bound_port();
        auto request = [port](std::string_view path) {
            return std::async(std::launch::async, [port, path] {
                return http_loopback_request(port, "GET", path);
            });
        };
        auto leader = request("/cold");
        check(leader_started.try_acquire_for(2s), "Cold fixture leader is running");
        auto follower = sys::BlockingSocket::connect_tcp("127.0.0.1", port, 5000);
        follower.write_all(as_bytes(std::format(
            "GET /cold HTTP/1.1\r\nHost: 127.0.0.1:{0}\r\n\r\n"
            "GET /inline HTTP/1.1\r\nHost: 127.0.0.1:{0}\r\nConnection: close\r\n\r\n",
            port)));
        check(cold_dispatched.try_acquire_for(2s) && cold_dispatched.try_acquire_for(2s),
              "Both requests for the same article have entered the worker pool");
        auto unrelated = request("/independent");
        check(unrelated_seen.try_acquire_for(2s), "Reactor saw independent request");
        // A reply from the same reactor puts us past the independent request's enqueue.
        const auto inline_response = http_loopback_request(port, "GET", "/inline");
        const bool started_before_release = unrelated_start.wait_for(use_deferred ? 2s : 150ms)
            == std::future_status::ready;
        const auto saturated = http_loopback_request(port, "GET", "/admission");
        release_render.release();
        const auto first = leader.get();
        const auto second = read_loopback_response(follower, "GET");
        const auto next = read_loopback_response(follower, "GET");
        check(first.status == (fail_render ? 500 : 200) && first.status == second.status && renders.load() == 1,
              "Cold flight rendered once and finalized for both clients including on error");
        check(fail_render || (first.body == std::vector<std::uint8_t>{1, 2, 3} && first.body == second.body),
              "Deferred request received identical response bytes");
        check(inline_response.status == 200 && unrelated.get().status == 200 &&
              next.status == 200 && next.body == std::vector<std::uint8_t>{'i', 'n', 'l', 'i', 'n', 'e'},
              "Inline request still responds and pipelined reply stays ordered after deferred reply");
        check(saturated.status == 503 && http_loopback_request(port, "GET", "/admission").status == 200,
              "Waiting followers count toward admission but the permit is released on completion");
        srv.stop();

        std::cout << std::format("  [cold-flight] workers={} followers={} render={}; independent started {} release\n",
                                 workers, use_deferred ? "deferred" : "blocking", fail_render ? "error" : "OK",
                                 started_before_release ? "before" : "after");
        check(started_before_release == use_deferred, "Deferred followers leave a thread for unrelated requests");
    }
}

// Pause four distinct renders and observe what happens to a fifth and to unrelated work.

void probe_distinct_cold_render_isolation() {
    using namespace std::chrono_literals;
    constexpr auto format = server::ArticleArtifactFormat::Aeds;
    for (const auto lane : {http::WorkerLane::General, http::WorkerLane::ColdArticle}) {
        const bool isolated = lane == http::WorkerLane::ColdArticle;
        server::ColdArticleCache cold;
        std::counting_semaphore<4> rendering(0), release_renders(0);
        std::binary_semaphore fifth_seen(0), fifth_on_worker(0);
        std::promise<void> independent_started;
        auto independent_start = independent_started.get_future();
        std::atomic<int> active{0}, peak{0};

        http::Router router;
        const http::RouteMetadata inline_probe{http::RatePolicy::None, false, false, true};
        router.add(http::Method::Get, "/cold/{id:int}", [&](const http::Request& req) {
            const auto id = req.route_i32("id").value();
            if (req.on_reactor_thread) {
                if (id == 5) fifth_seen.release();
                return http::Response::defer_to_work_pool(lane);
            }
            if (id == 5) fifth_on_worker.release();
            auto art = cold.get_or_render(id, format, [&] {
                const int n = active.fetch_add(1) + 1;
                int old = peak.load();
                while (old < n && !peak.compare_exchange_weak(old, n)) {}
                if (id <= 4) {
                    rendering.release();
                    if (!release_renders.try_acquire_for(5s)) throw std::runtime_error("fixture render not released");
                }
                auto out = std::make_shared<server::PublishedArticleArtifact>();
                out->detail_aeds = {static_cast<std::uint8_t>(id)};
                active.fetch_sub(1);
                return out;
            });
            return http::Response::aeds_shared(art, art->detail_aeds);
        }, inline_probe);
        router.add(http::Method::Get, "/independent", [&](const http::Request&) {
            independent_started.set_value();
            return http::Response::text("independent", 200);
        });
        router.add(http::Method::Get, "/inline", [](const http::Request&) {
            return http::Response::text("inline", 200);
        }, inline_probe);

        http::RequestPipelineConfig cfg;
        cfg.lease_is_current = [] { return true; };
        cfg.work_threads = 5;
        cfg.query_permits = 1; // Test one queued cold slot; fixture routes do not use query permits.
        http::HttpServer srv(router, cfg);
        srv.bind_and_start("127.0.0.1", 0, 1);
        const auto port = srv.bound_port();
        auto request = [port](std::string path) {
            return std::async(std::launch::async, [port, path = std::move(path)] {
                return http_loopback_request(port, "GET", path);
            });
        };

        std::vector<std::future<RawHttpResult>> first_four;
        for (int id = 1; id <= 4; ++id) {
            first_four.push_back(request(std::format("/cold/{}", id)));
            check(rendering.try_acquire_for(2s), "Cold lane starts each of the first four renders");
        }
        auto fifth = request("/cold/5");
        check(fifth_seen.try_acquire_for(2s), "Reactor sees fifth cold request");
        check(http_loopback_request(port, "GET", "/inline").status == 200, "Reactor advances past fifth enqueue");
        if (!isolated) check(fifth_on_worker.try_acquire_for(2s), "Control parks a general worker at the render cap");
        const int overflow = isolated ? http_loopback_request(port, "GET", "/cold/6").status : 0;
        auto independent = request("/independent");
        const bool ran_before_release = independent_start.wait_for(isolated ? 2s : 150ms) == std::future_status::ready;
        const bool fifth_was_queued = isolated && !fifth_on_worker.try_acquire();
        release_renders.release(4);

        for (std::size_t i = 0; i < first_four.size(); ++i) {
            const auto result = first_four[i].get();
            check(result.status == 200 && result.body == std::vector<std::uint8_t>{static_cast<std::uint8_t>(i + 1)},
                  "Each paused render returns the right article");
        }
        const auto next = fifth.get();
        check(next.status == 200 && next.body == std::vector<std::uint8_t>{5} && independent.get().status == 200,
              "Queued cold read and unrelated work both complete");
        check(ran_before_release == isolated && peak.load() == 4,
              "Dedicated lane leaves general workers available without increasing render concurrency");
        if (isolated) check(overflow == 503 && fifth_was_queued, "Dedicated lane bounds its queue and rejects overflow");
        srv.stop();
        std::cout << std::format("  [cold-lane] lane={} peak={} independent={} release; overflow={}\n",
                                 isolated ? "dedicated" : "general", peak.load(),
                                 ran_before_release ? "before" : "after", overflow);
    }
}

struct SnapshotDestructionTrace {
    std::atomic<std::int64_t> begin_ns{0};
    std::int64_t end_ns = 0;
    std::atomic<bool> done{false};
};

struct TracedSnapshot {
    explicit TracedSnapshot(SnapshotDestructionTrace& trace) : end{trace} {}

    ~TracedSnapshot() {
        end.trace.begin_ns.store(monotonic_ns(), std::memory_order_release);
    }

    struct End {
        SnapshotDestructionTrace& trace;

        ~End() {
            trace.end_ns = monotonic_ns();
            trace.done.store(true, std::memory_order_release);
        }
    };

    // Members are destroyed in reverse order. Record the end after the snapshot's payload is released.
    End end;
    server::PublicSnapshot snapshot;
};

std::shared_ptr<server::PublicSnapshot> build_cold_snapshot(
    std::int64_t gen, std::size_t prewarm_cnt, std::size_t total_cnt, SnapshotDestructionTrace* destruction = nullptr) {
    std::shared_ptr<server::PublicSnapshot> snap;
    if (destruction) {
        auto owner = std::make_shared<TracedSnapshot>(*destruction);
        auto* snapshot = &owner->snapshot;
        snap = std::shared_ptr<server::PublicSnapshot>(std::move(owner), snapshot);
    } else {
        snap = std::make_shared<server::PublicSnapshot>();
    }
    snap->generation = gen;
    snap->generation_header = std::to_string(gen);
    snap->seo.title = "FsusBlog V3 Limit Bench";
    snap->web_template_html = "<!DOCTYPE html><html lang=\"en\"><head><title>Fsu's Blog</title></head>"
                              "<body><!--fsus-public-content--></body></html>";
    snap->base_url = "http://127.0.0.1:5080";
    snap->cold_article_cache = std::make_unique<server::ColdArticleCache>(32 * 1024 * 1024);

    std::string cold_md = "## Cold Article Stress Benchmark\n\n";
    for (int p = 0; p < 48; ++p) {
        cold_md += std::format(
            "### Section {} — Reactor Isolation Proof\n"
            "Paragraph {} verifying `ColdArticleCache` SingleFlight, Markdown HTML sanitization, "
            "and level-1 DEFLATE compression execute strictly off the kqueue/epoll event thread.\n\n"
            "```cpp\nint worker_step_{}(int x) {{ return x * 31 + {}; }}\n```\n\n", p, p, p, p);
    }

    snap->articles.resize(total_cnt);
    for (std::size_t i = 0; i < total_cnt; ++i) {
        auto& a = snap->articles[i];
        a.id = static_cast<std::int32_t>(i + 1);
        a.revision = gen;
        a.revision_no = static_cast<std::int32_t>(gen);
        a.published_generation = gen * 10000 + a.id;
        a.publication_no = 1;
        a.views = static_cast<std::int32_t>(total_cnt - i);
        a.created_at_ms = 1730000000000LL - static_cast<std::int64_t>(i) * 1000LL;
        a.published_at_ms = a.created_at_ms;
        a.updated_at_ms = a.created_at_ms;
        a.category_id = 1;
        a.category_name = "Systems";
        const bool prewarm = i < prewarm_cnt;
        a.revision_text = std::make_shared<const contracts::PublishedRevisionText>(
            contracts::PublishedRevisionText{
                std::format("V3 Extreme Performance Article #{} (gen {})", a.id, gen),
                prewarm ? "## Hot Prewarmed\nFast inline zero-copy ARD5 frame with precompressed gzip.\n"
                          "FsusBlogV3 specialized pure-std C++23 named-module reactor benchmark payload.\n"
                        : cold_md,
                "Zero-wait reactor fast-path with cooperative WorkPool offload and off-reactor snapshot reaper."});
        if (prewarm) {
            a.body_html = markdown::render_safe_html(a.body_markdown());
            auto art = std::make_shared<server::PublishedArticleArtifact>();
            art->detail_aeds = contracts::encode_article_detail_frame(gen, a);
            art->detail_aeds_gzip = zip::gzip_compress(art->detail_aeds, 1);
            art->page_html = std::vector<std::uint8_t>(a.body_html.begin(), a.body_html.end());
            art->page_html_gzip = zip::gzip_compress(art->page_html, 1);
            snap->prewarmed_articles[a.id] = std::move(art);
        }
        snap->article_index_by_id[a.id] = i;
    }
    return snap;
}

struct SnapshotStoreSample {
    std::int64_t begin_ns = 0;
    std::int64_t end_ns = 0;
};

void report_snapshot_swap_timeline(std::int64_t origin_ns, std::int64_t measurement_start_ns,
                                   std::span<const SnapshotStoreSample> stores, std::span<const std::size_t> witness_replies,
                                   std::chrono::nanoseconds min_store_gap, const SnapshotDestructionTrace& destruction,
                                   const LatencySummary& initial, LatencySummary& full) {
    if (stores.empty()) return;

    const auto us = [](std::int64_t ns) { return static_cast<double>(ns) / 1000.0; };
    const auto offset = [&](std::int64_t ns) {
        return ns == 0 ? std::string("unobserved") : std::format("{:.1f}us", us(ns - origin_ns));
    };
    const bool destroyed = destruction.done.load(std::memory_order_acquire);
    const auto destroy_begin = destruction.begin_ns.load(std::memory_order_acquire);
    const auto destroy_end = destroyed ? destruction.end_ns : 0;
    auto min_gap = stores.size() > 1 ? stores[1].begin_ns - stores[0].end_ns : 0;
    auto max_gap = min_gap;
    std::string intervals;
    std::string overlaps;
    for (std::size_t i = 0; i < stores.size(); ++i) {
        if (i != 0) {
            const auto gap = stores[i].begin_ns - stores[i - 1].end_ns;
            min_gap = std::min(min_gap, gap);
            max_gap = std::max(max_gap, gap);
            intervals += ' ';
            overlaps += ' ';
        }
        std::format_to(std::back_inserter(intervals), "{}..{}", offset(stores[i].begin_ns), offset(stores[i].end_ns));
        const auto in_flight = [&](const ClientStageSample& sample) {
            return sample.issued_ns < stores[i].end_ns && sample.completed_ns > stores[i].begin_ns;
        };
        std::format_to(std::back_inserter(overlaps), "g{}={}/{}/{}", i + 2,
                       std::ranges::count_if(initial.stage_samples, in_flight),
                       std::ranges::count_if(full.stage_samples, in_flight), witness_replies[i]);
    }
    std::cout << std::format(
        "  [swap-timeline] [C] minimum wait={:.1f}us actual gaps min/max={:.1f}/{:.1f}us ({} gaps) "
        "| measurement start={} | store offsets from window start: {} | gen1 destruction: {}..{}\n",
        us(min_store_gap.count()), us(min_gap), us(max_gap), stores.size() - 1, offset(measurement_start_ns),
        intervals, offset(destroy_begin), offset(destroy_end));
    std::cout << std::format("  [swap-timeline] [C] per-store overlapping initial/full OK and witness replies: {}\n", overlaps);

    const auto report = [&](std::string_view label, std::span<const ClientStageSample> samples) {
        struct Counts {
            std::size_t slow = 0;
            std::size_t total = 0;
        };
        std::array<Counts, 3> by_issue{};
        Counts during_destruction;
        for (const auto& sample : samples) {
            const bool slow = sample.completed_ns - sample.issued_ns >= 2'500'000;
            const auto group = sample.issued_ns < stores.front().begin_ns ? 0u :
                (sample.issued_ns < stores.back().end_ns ? 1u : 2u);
            ++by_issue[group].total;
            by_issue[group].slow += slow;
            if (destroy_begin != 0 && sample.completed_ns > destroy_begin &&
                (destroy_end == 0 || sample.issued_ns < destroy_end)) {
                ++during_destruction.total;
                during_destruction.slow += slow;
            }
        }
        std::cout << std::format(
            "  [swap-timeline] [C] {} slow (RTT>=2.5ms)/OK | issue before first={}/{} in={}/{} after last={}/{} "
            "| gen1 destruction overlap={}/{}\n",
            label, by_issue[0].slow, by_issue[0].total, by_issue[1].slow, by_issue[1].total,
            by_issue[2].slow, by_issue[2].total, during_destruction.slow, during_destruction.total);
    };
    report("initial per-client quota (4 x 500 attempts)", initial.stage_samples);
    report("full window", full.stage_samples);
    std::ranges::sort(full.stage_samples, {}, &ClientStageSample::issued_ns);
    const auto first_successful = std::span{full.stage_samples}.first(std::min(initial.attempted, full.stage_samples.size()));
    report("earliest successful issues (up to 2,000)", first_successful);
}

bool responses_match_swap_timeline(std::int64_t measurement_start_ns, std::span<const SnapshotStoreSample> stores,
                                   std::span<const ClientStageSample> responses) {
    if (measurement_start_ns == 0 || stores.empty() || responses.empty()) return false;
    return std::ranges::all_of(responses, [&](const ClientStageSample& sample) {
        if (sample.issued_ns < measurement_start_ns) return false;
        // Equal clock readings can straddle a store boundary.
        const auto first_later_store = std::ranges::lower_bound(stores, sample.issued_ns, {}, &SnapshotStoreSample::end_ns);
        const auto first_unstarted_store = std::ranges::upper_bound(stores, sample.completed_ns, {}, &SnapshotStoreSample::begin_ns);
        const auto earliest = static_cast<std::size_t>(first_later_store - stores.begin()) + 1;
        const auto latest = static_cast<std::size_t>(first_unstarted_store - stores.begin()) + 1;
        return earliest <= sample.generation && sample.generation <= latest;
    });
}

void test_adversarial_tail_latency_and_reactor_isolation() {
    server::SiteCapabilities caps{};
    caps.public_origin = "http://127.0.0.1:5080";
    caps.public_scheme = "http";
    caps.public_authority = "127.0.0.1:5080";
    caps.public_hot_articles = true;
    pg::PgConnectionConfig dummy_pg;
    pg::InstanceLease lease(dummy_pg);
    pg::PgPool pool(dummy_pg, 2);
    SnapshotDestructionTrace original_snapshot_destruction;
    server::Publications pubs(caps, lease);
    SnapshotSwapProbe::Bodies snapshot_bodies;
    const auto record_snapshot_body = [&](const server::PublicSnapshot& snapshot) {
        const auto& article = *snapshot.prewarmed_articles.at(1);
        snapshot_bodies[static_cast<std::size_t>(snapshot.generation) - 1] = {article.detail_aeds, article.detail_aeds_gzip};
    };
    auto original = build_cold_snapshot(1, 100, 1300, &original_snapshot_destruction);
    record_snapshot_body(*original);
    pubs.store_snapshot(std::move(original));

    server::InboxStreamHub hub;
    server::ServerRuntimeContext rt{
        .capabilities = caps,
        .lease = lease,
        .pool = pool,
        .publications = pubs,
        .inbox_hub = hub,
    };
    crypto::fill_random(rt.cursor_key);
    crypto::fill_random(rt.pow_hmac_key);

    http::Router router;
    server::map_public_and_media_endpoints(router, rt);

    constexpr std::size_t paced_clients = 16, paced_bytes = 128 * 1024;
    namespace fs = std::filesystem;
    const auto paced_path = fs::canonical(fs::temp_directory_path()) /
                            std::format("fsus-paced-{}-{}", sys::current_pid(), monotonic_ns());
    require(fs::create_directory(paced_path), "Create an isolated paced-file fixture");
    struct RemovePacedFileDirectory {
        fs::path path;
        ~RemovePacedFileDirectory() {
            std::error_code ec;
            fs::remove_all(path, ec);
        }
    } remove_paced_dir{paced_path};
    const auto paced_dir = sys::DirFd::open_dir(paced_path.string());
    constexpr std::string_view paced_file_name = "body.bin";
    paced_dir.create_exclusive_0600(paced_file_name).write_all(as_bytes(std::string(paced_bytes, 'P')));
    std::array<PacedFileTrace, 2 * paced_clients> paced_traces{};
    FirstPacedGate closed_gate;
    router.add(http::Method::Get, "/paced-128k", [&](const http::Request& req) {
        const auto client = req.query_bounded("client", 2).value_or("");
        std::size_t index = 0;
        const auto [end, error] = std::from_chars(client.data(), client.data() + client.size(), index);
        require(error == std::errc{} && end == client.data() + client.size() && index < paced_traces.size(),
                "Paced file request selects a unique response trace");
        auto& trace = paced_traces[index];
        auto f = paced_dir.open_readonly_no_follow(paced_file_name);
        http::Response r;
        r.status = 200;
        r.set_content_type("application/octet-stream");
        auto& cold = r.ensure_cold();
        cold.sendfile_offset = 0;
        cold.sendfile_length = paced_bytes;
        cold.sendfile_burst_bytes = 16 * 1024;
        cold.sendfile_pace_bytes_per_sec = 512 * 1024;
        cold.sendfile_still_valid = [&trace, &closed_gate, index] {
            const auto now = monotonic_ns();
            if (trace.paced_attempts.fetch_add(1, std::memory_order_relaxed) == 0) {
                trace.first_paced_attempt_ns.store(now, std::memory_order_relaxed);
            }
            trace.last_paced_attempt_ns.store(now, std::memory_order_relaxed);
            if (index < paced_clients) closed_gate.signal_paced();
            return true;
        };
        r.lifetime_guard = std::shared_ptr<PacedFileTrace>(&trace, [](PacedFileTrace* done) noexcept {
            done->released_ns.store(monotonic_ns(), std::memory_order_release);
        });
        cold.sendfile_fd = std::move(f);
        return r;
    }, {http::RatePolicy::None, false, false, false});

    http::RequestPipelineConfig pcfg;
    StageTrace stage;
    pcfg.lease_is_current = []() { return true; };
    pcfg.query_rate_per_sec = 1'000'000;
    pcfg.query_permits = 512;
    pcfg.work_threads = 8;
    pcfg.header_read_timeout_ms = 250;
    pcfg.write_stall_timeout_ms = 500;
    pcfg.idle_keepalive_timeout_ms = 1500;
    pcfg.pre_route_shield = [&stage](const http::Request& req) {
        stage.record_before(req);
        return server::evaluate_v1_waf_shield(req);
    };
    pcfg.observe_traffic_ctx = &stage;
    pcfg.observe_traffic_fn = [](void* ctx, const http::Request& req, int status) noexcept {
        static_cast<StageTrace*>(ctx)->record_ready(req, status);
    };

    // Both shipped article routes must select the isolated lane on real cache misses.
    http::HttpServer srv(router, pcfg);
    for (const auto path : {"/api/binary/article/1300.aeds", "/article/1300"}) {
        http::Request req;
        req.path = path;
        req.peer_is_loopback = true;
        req.remote_ip = "127.0.0.1";
        req.host = "127.0.0.1:5080";
        req.on_reactor_thread = true;
        check(srv.dispatch_through_pipeline(req).worker_lane == http::WorkerLane::ColdArticle,
              "Public article cold route selects the dedicated render lane");
    }
    // Pin a single reactor to exercise isolation from the worker lanes.
    srv.bind_and_start("127.0.0.1", 0, 1);
    const std::uint16_t port = srv.bound_port();

    std::cout << "\n--- Adversarial Single-Reactor (io_threads=1) Tail-Latency Verification ---\n";
    auto print_summary = [](std::string_view label, const LatencySummary& s, std::string_view extra = {}) {
        std::cout << std::format(
            "  {:<40}: {:7.0f} ok/s | ok={}/{} 503={} err={} to={} (fail={:.2f}%) | ok-P50={:5.1f}us P95={:5.1f}us P99={:6.1f}us P99.9={:6.1f}us Max={:6.1f}us{}\n",
            label, s.ok_rps, s.ok_200, s.attempted, s.transient_503, s.other_http_errors + s.transport_errors,
            s.timeouts, s.error_rate_pct(), s.ok_p50_us, s.ok_p95_us, s.ok_p99_us, s.ok_p999_us, s.ok_max_us, extra);
    };

    // Scenario A: Pure Hot Fast-Path Baseline (4 clients x 1000 = 4000 keep-alive reqs)
    auto s_base = run_keepalive_probes(port, "/api/binary/article/1.aeds", 4, 1000);
    auto st_a = srv.stats();
    print_summary("[A] Hot Baseline (1 IO, 4K reqs)", s_base);
    check(s_base.ok_200 == 4000 && s_base.total_failures() == 0 &&
          st_a.fast_path_deferred_total == 0 && st_a.fast_path_inline_total >= 4000,
          "Scenario A: 100% 200 OK (0 errors, 0 timeouts, 0 WorkPool deferral)");

    // Scenario B: each cold driver runs a first pass and a repeat pass while hot probes are active.
    // Always score the original 2,000 probes separately so extra samples cannot dilute their tail.
    constexpr int cold_clients = 8, hot_clients = 4, keys_per_client = 75;
    ProbeWindow burst(srv, hot_clients, cold_clients);
    std::atomic<int> cold_ok{0}, cold_503{0}, cold_err{0}, cold_to{0};
    std::array<std::uint64_t, cold_clients> cold_repeats{};
    std::vector<std::jthread> cold_attackers;
    cold_attackers.reserve(cold_clients);
    for (int t = 0; t < cold_clients; ++t) {
        auto drive = [&, t]() {
            std::unique_ptr<KeepAliveBenchClient> cli;
            const auto record_exception = [&](std::string_view message) {
                if (message.find("timed out") != std::string_view::npos) {
                    cold_to.fetch_add(1, std::memory_order_relaxed);
                } else {
                    cold_err.fetch_add(1, std::memory_order_relaxed);
                }
            };
            try { cli = std::make_unique<KeepAliveBenchClient>(port); }
            catch (const std::exception& e) { record_exception(e.what()); }
            catch (...) { cold_err.fetch_add(1, std::memory_order_relaxed); }
            burst.wait_for_start();
            if (burst.wait_for_first_reply() == 0) return;
            int next = 0;
            std::bitset<keys_per_client> succeeded;
            std::uint64_t repeated = 0;
            bool covered = false;
            while (!burst.stopped()) {
                const auto slot = static_cast<std::size_t>(next);
                const int cold_id = 101 + t * keys_per_client + next;
                next = (next + 1) % keys_per_client;
                try {
                    if (!cli) cli = std::make_unique<KeepAliveBenchClient>(port);
                    // Keep #501 binary-only so the later HTML request tests an independent miss.
                    const auto path = cold_id % 2 == 0
                        ? std::format("/article/{}", cold_id)
                        : std::format("/api/binary/article/{}.aeds", cold_id);
                    auto res = cli->get(path, true);
                    if (res.status == 200) {
                        cold_ok.fetch_add(1, std::memory_order_relaxed);
                        if (succeeded.test(slot)) ++repeated;
                        succeeded.set(slot);
                        if (!covered && repeated >= keys_per_client && succeeded.all()) {
                            covered = true;
                            burst.driver_covered(res.completed_ns);
                        }
                    } else if (res.status == 503) { cold_503.fetch_add(1, std::memory_order_relaxed); cli.reset(); }
                    else { cold_err.fetch_add(1, std::memory_order_relaxed); cli.reset(); }
                } catch (const std::exception& e) {
                    record_exception(e.what());
                    cli.reset();
                } catch (...) {
                    cold_err.fetch_add(1, std::memory_order_relaxed);
                    cli.reset();
                }
            }
            cold_repeats[static_cast<std::size_t>(t)] = repeated;
        };
        try {
            cold_attackers.emplace_back(drive);
        } catch (...) {
            burst.cancel_start();
            throw;
        }
    }
    LatencySummary full_burst;
    const auto s_cold = [&] {
        try {
            return run_keepalive_probes(port, "/api/binary/article/1.aeds", hot_clients, 500, &burst, nullptr, &full_burst);
        } catch (...) {
            burst.cancel_start();
            throw;
        }
    }();
    cold_attackers.clear();
    auto st_b = srv.stats();
    const auto cold_successes = static_cast<std::uint64_t>(cold_ok.load());
    const auto repeat_successes = std::accumulate(cold_repeats.begin(), cold_repeats.end(), std::uint64_t{0});
    const auto deferrals = st_b.fast_path_deferred_total - st_a.fast_path_deferred_total;
    const auto first_successes = cold_successes - repeat_successes;
    // Each successful first key was offloaded. Offloaded repeats can still hit a warm entry.
    const auto repeat_deferrals = deferrals > first_successes ? deferrals - first_successes : 0;
    const auto inline_repeat_min = repeat_successes - std::min(repeat_successes, repeat_deferrals);
    const double inline_repeat_share_min = cold_successes
        ? 100.0 * static_cast<double>(inline_repeat_min) / static_cast<double>(cold_successes) : 0.0;
    print_summary("[B] 8T Cold-to-Warm Burst (1 IO, 2K)", s_cold,
                  std::format(" [cold_ok={}, first_ok={}, repeat_ok={}, repeat_inline_min={} ({:.1f}%), "
                              "cold_err={}, cold_to={}, deferred={}, probe_window_deferred={}, coverage={}]",
                              cold_successes, first_successes, repeat_successes, inline_repeat_min, inline_repeat_share_min,
                              cold_err.load() + cold_503.load(), cold_to.load(), deferrals, burst.probe_window_deferrals(), burst.covered()));
    if (full_burst.attempted > s_cold.attempted) print_summary("[B] Full Cold-to-Warm Window", full_burst);
    check(s_cold.ok_200 == 2000 && s_cold.total_failures() == 0,
          "Scenario B: 100% hot requests succeeded (0 503s, 0 errors, 0 timeouts) during the cold-to-warm burst");
    check(cold_err.load() == 0 && cold_to.load() == 0 && cold_503.load() == 0,
          "Scenario B: cold drivers reported zero HTTP, socket or timeout failures");
    check(burst.covered() && burst.probe_window_deferrals() >= cold_clients * keys_per_client,
          "Scenario B: the hot requests bracketed all 600 cold offloads and every driver's warm pass before the deadline");
    check(s_cold.ok_p99_us < 2500.0,
          "Scenario B: single-reactor 200-OK P99 remained <2.5ms during the eight-client cold-to-warm HTML/AEDS burst");

    check(full_burst.ok_200 == full_burst.attempted && full_burst.total_failures() == 0 && full_burst.ok_p99_us < 2500.0,
          "Scenario B: every probe succeeded and 200-OK P99 remained <2.5ms over the complete cold-to-warm window");

    // Verify a now-warmed cold article (501) hits ColdArticleCache::try_get_nonblocking INLINE on reactor!
    auto warm_chk_pre = http_loopback_request(port, "GET", "/api/binary/article/501.aeds", "Accept-Encoding: gzip\r\n");
    check(warm_chk_pre.status == 200, "Warm cold article 501 returns 200");
    auto st_before_warm = srv.stats();
    auto warm_chk = http_loopback_request(port, "GET", "/api/binary/article/501.aeds", "Accept-Encoding: gzip\r\n");
    auto st_after_warm = srv.stats();
    check(warm_chk.status == 200 &&
          st_after_warm.fast_path_inline_total > st_before_warm.fast_path_inline_total &&
          st_after_warm.fast_path_deferred_total == st_before_warm.fast_path_deferred_total,
          "Scenario B: warmed cold article 501 promoted to non-blocking inline reactor hit");

    {
        const auto snapshot = pubs.current();
        check(!snapshot->try_resolve_article_artifact_nonblocking(501, server::ArticleArtifactFormat::Html),
              "Cold binary HTTP requests did not build the HTML representation");
        const auto before_html = srv.stats();
        KeepAliveBenchClient html_client(port);
        const auto html = html_client.get("/article/501", true);
        const auto after_html = srv.stats();
        const auto cached_html = snapshot->try_resolve_article_artifact_nonblocking(501, server::ArticleArtifactFormat::Html);
        check(html.status == 200 && cached_html && !cached_html->page_html.empty() && cached_html->detail_aeds.empty() &&
              after_html.fast_path_deferred_total > before_html.fast_path_deferred_total,
              std::format("First cold HTML HTTP request caches only HTML: status={}, HTML bytes={}, AEDS bytes={}, deferrals delta={}",
                          html.status, cached_html ? cached_html->page_html.size() : 0,
                          cached_html ? cached_html->detail_aeds.size() : 0,
                          after_html.fast_path_deferred_total - before_html.fast_path_deferred_total));
    }

    // Run D before C so retired snapshot destruction cannot overlap the connection workload.
    auto run_connection_workload = [&](std::string_view label, std::size_t first_trace, std::chrono::milliseconds span) {
        const auto evicted_before = srv.stats().slow_clients_evicted_total;
        // The unscheduled hot clients can otherwise finish all 2,000 initial probes
        // while the driver waits for its first CPU slice after the first hot reply.
        auto* first_paced_gate = span.count() == 0 ? &closed_gate : nullptr;
        std::array<sys::BlockingSocket, paced_clients> file_clients;
        std::array<std::string, paced_clients> file_requests;
        for (std::size_t i = 0; i < file_clients.size(); ++i) {
            file_clients[i] = sys::BlockingSocket::connect_tcp("127.0.0.1", port, 2000);
            file_requests[i] = std::format(
                "GET /paced-128k?client={} HTTP/1.1\r\nHost: 127.0.0.1:{}\r\nConnection: close\r\n\r\n",
                first_trace + i, port);
        }
        std::array<sys::BlockingSocket, 32> partial_clients;
        constexpr std::string_view partial =
            "GET /api/binary/article/1.aeds HTTP/1.1\r\nHost: 127.0.0.1\r\nX-Slow: 1\r\n";
        for (auto& socket : partial_clients) {
            socket = sys::BlockingSocket::connect_tcp("127.0.0.1", port, 2000);
            socket.write_all(as_bytes(partial));
        }
        const auto traces = std::span(paced_traces).subspan(first_trace, paced_clients);
        ProbeTiming timing{.span = span, .issued_ns = {}, .last_issued_ns = {}, .reanchors = {}, .initial_waits = {}};
        LatencySummary full_window;
        std::int64_t paced_window_start = 0;
        bool paced_window_covered = false;
        stage.active.store(true, std::memory_order_release);
        const auto hot = [&] {
            ProbeWindow window(srv, 4, 1);
            std::exception_ptr driver_error;
            std::jthread driver([&] {
                window.wait_for_start();
                const auto first_reply = window.wait_for_first_reply();
                if (first_reply == 0) {
                    if (first_paced_gate) first_paced_gate->cancel();
                    return;
                }
                try {
                    for (std::size_t i = 0; i < file_clients.size() && !window.stopped(); ++i) {
                        file_clients[i].write_all(as_bytes(file_requests[i]));
                    }
                } catch (...) {
                    driver_error = std::current_exception();
                    window.cancel_start();
                    if (first_paced_gate) first_paced_gate->cancel();
                    return;
                }
                while (window.needs_more_probes()) {
                    std::int64_t last_completion = 0;
                    for (const auto& trace : traces) {
                        const auto completed = trace.completion_after(first_reply);
                        if (completed == 0) {
                            last_completion = 0;
                            break;
                        }
                        last_completion = std::max(last_completion, completed);
                    }
                    if (last_completion != 0) {
                        window.driver_covered(last_completion);
                        return;
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
                if (first_paced_gate) first_paced_gate->cancel();
            });
            try {
                const auto probes = run_keepalive_probes(port, "/api/binary/article/1.aeds", 4, 500,
                                                          &window, &timing, &full_window, true, first_paced_gate);
                driver.join();
                if (driver_error) std::rethrow_exception(driver_error);
                paced_window_start = window.first_reply_ns();
                paced_window_covered = window.covered();
                return probes;
            } catch (...) {
                window.cancel_start();
                if (first_paced_gate) first_paced_gate->cancel();
                throw;
            }
        }();
        stage.active.store(false, std::memory_order_release);

        // Unread file clients may be buffered by TCP. Drain only after the last hot sample.
        std::array<std::uint8_t, 1> trailing{};
        const auto content_length = std::to_string(paced_bytes);
        std::size_t exact_files = 0;
        for (auto& socket : file_clients) {
            const auto file = read_loopback_response(socket, "GET");
            if (file.status == 200 && file.header("Content-Length") == content_length && file.body.size() == paced_bytes &&
                std::ranges::all_of(file.body, [](std::uint8_t byte) { return byte == 'P'; }) &&
                socket.read_some(trailing) == 0) {
                ++exact_files;
            }
        }
        std::size_t partial_eofs = 0;
        for (auto& socket : partial_clients) {
            if (socket.read_some(trailing) == 0) ++partial_eofs;
        }
        const auto evicted = srv.stats().slow_clients_evicted_total - evicted_before;

        std::size_t completed_in_probe = 0;
        const auto last_issue = std::ranges::max(timing.last_issued_ns);
        auto first_attempt = last_issue;
        auto first_completion = last_issue;
        for (const auto& trace : traces) {
            if (const auto completed = trace.completion_after(paced_window_start); completed && completed < last_issue) {
                first_attempt = std::min(first_attempt, trace.first_paced_attempt_ns.load(std::memory_order_relaxed));
                first_completion = std::min(first_completion, completed);
                ++completed_in_probe;
            }
        }
        const auto initial_issues_during_pacing = std::ranges::count_if(timing.issued_ns, [&](auto issued) {
            return first_attempt < issued && issued < first_completion;
        });
        std::string timing_receipt;
        if (span.count() > 0) {
            std::vector<std::int64_t> actual;
            actual.reserve(timing.issued_ns.size());
            std::int64_t max_issue_lag = 0;
            for (std::size_t slot = 0; slot < timing.issued_ns.size(); ++slot) {
                const auto issue = timing.issued_ns[slot];
                if (issue == 0) continue;
                actual.push_back(issue);
                max_issue_lag = std::max(max_issue_lag, issue - timing.origin_ns - timing.offset_ns(slot));
            }
            std::ranges::sort(actual);
            if (!actual.empty()) {
                std::int64_t max_issue_gap = 0;
                for (std::size_t i = 1; i < actual.size(); ++i) {
                    max_issue_gap = std::max(max_issue_gap, actual[i] - actual[i - 1]);
                }
                const auto issued_in_nominal_span =
                    std::ranges::upper_bound(actual, timing.origin_ns + timing.span.count()) - actual.begin();
                const auto issues_before_completion = completed_in_probe > 0 ?
                    std::ranges::lower_bound(actual, first_completion) - actual.begin() : 0;
                timing_receipt = std::format(
                    ", planned_span={:.1f}ms, issue_span={:.1f}ms, last_full_window_issue_offset={:.1f}ms, "
                    "planned_gap={:.1f}us, initial_max_issue_gap={:.1f}us, initial_max_nominal_lag={:.1f}us, "
                    "schedule_reanchors={}, initial_issues_in_nominal_span={}, "
                    "initial_issues_before_first_paced_completion={}",
                    static_cast<double>(timing.span.count()) / 1e6,
                    static_cast<double>(actual.back() - actual.front()) / 1e6,
                    static_cast<double>(last_issue - timing.origin_ns) / 1e6,
                    static_cast<double>(timing.offset_ns(1)) / 1000.0,
                    static_cast<double>(max_issue_gap) / 1000.0, static_cast<double>(max_issue_lag) / 1000.0,
                    std::accumulate(timing.reanchors.begin(), timing.reanchors.end(), 0u),
                    issued_in_nominal_span, issues_before_completion);
            }

            std::vector<std::int64_t> late_entries;
            std::vector<std::int64_t> wake_overshoots;
            for (const auto& wait : timing.initial_waits) {
                if (wait.entered_ns == 0) continue;
                if (wait.entered_ns > wait.deadline_ns) {
                    late_entries.push_back(wait.entered_ns - wait.deadline_ns);
                } else {
                    wake_overshoots.push_back(std::max<std::int64_t>(0, wait.returned_ns - wait.deadline_ns));
                }
            }
            const auto p99_and_max_us = [](std::vector<std::int64_t>& samples) -> std::pair<double, double> {
                if (samples.empty()) return {0.0, 0.0};
                std::ranges::sort(samples);
                const auto rank = 99 * (samples.size() - 1) / 100;
                return {static_cast<double>(samples[rank]) / 1000.0, static_cast<double>(samples.back()) / 1000.0};
            };
            const auto [entry_p99, entry_max] = p99_and_max_us(late_entries);
            const auto [wake_p99, wake_max] = p99_and_max_us(wake_overshoots);
            timing_receipt += std::format(
                ", initial_wait_samples={}/{}, initial_wait_late_entries={}, entry_lateness_p99={:.1f}us "
                "entry_lateness_max={:.1f}us, initial_wait_on_time_entries={}, wake_overshoot_p99={:.1f}us "
                "wake_overshoot_max={:.1f}us",
                late_entries.size() + wake_overshoots.size(), timing.initial_waits.size(),
                late_entries.size(), entry_p99, entry_max, wake_overshoots.size(), wake_p99, wake_max);
        }
        print_summary(label, hot, std::format(" [evicted={}, partial_eofs={}, exact_files={}, "
                      "initial_issues_during_pacing={}, paced_completed_in_probe={}{}]",
                      evicted, partial_eofs, exact_files, initial_issues_during_pacing, completed_in_probe, timing_receipt));
        stage.report(label, hot);
        if (full_window.attempted > hot.attempted) print_summary("[D] Full Paced Completion Window", full_window);
        stage.report("[D] Full Paced Completion Window", full_window);
        check(hot.ok_200 == 2000 && hot.total_failures() == 0 && hot.ok_p99_us < 2500.0,
              "Scenario D: 100% 200 OK (0 failures) and ok-P99 <2.5ms under partial headers and unread paced files");
        check(evicted >= partial_clients.size() && partial_eofs == partial_clients.size(),
              "Scenario D: every partial-header connection reaches EOF without a response and is counted by the eviction sweep");
        check(exact_files == file_clients.size(), "Scenario D: every paced client receives the complete exact file and EOF");
        // Each response needs multiple paced steps after the burst. Exact bodies rule out an abort.
        check((!first_paced_gate || first_paced_gate->paced_started.load(std::memory_order_acquire)) &&
                  initial_issues_during_pacing > 0 && paced_window_covered && completed_in_probe == file_clients.size(),
              "Scenario D: initial hot probes overlapped file pacing and a successful probe followed all completions");
        check(full_window.ok_200 == full_window.attempted && full_window.total_failures() == 0 &&
              full_window.ok_p99_us < 2500.0,
              "Scenario D: every probe succeeded and 200-OK P99 remained <2.5ms through paced completion");
    };
    run_connection_workload("[D] Closed Loop, 32 Partial + 16 Paced", 0, std::chrono::milliseconds(0));
    run_connection_workload("[D] Scheduled, 32 Partial + 16 Paced", paced_clients, std::chrono::milliseconds(170));

    // Scenario C: Adversarial High-Frequency Live Snapshot Swaps (20 full swaps while probing 1 reactor!)
    constexpr auto snapshot_swaps = SnapshotSwapProbe::store_count;
    constexpr auto min_store_gap = std::chrono::nanoseconds(std::chrono::milliseconds(2));
    std::vector<std::shared_ptr<server::PublicSnapshot>> prebuilt_snaps;
    for (std::int64_t g = 2; g <= snapshot_swaps + 1; ++g) {
        prebuilt_snaps.push_back(build_cold_snapshot(g, 100, 1300));
        record_snapshot_body(*prebuilt_snaps.back());
    }
    stage.active.store(true, std::memory_order_release);
    ProbeWindow swaps(srv, SnapshotSwapProbe::clients, 1);
    SnapshotSwapProbe swap_probe(swaps, snapshot_bodies);
    std::array<SnapshotStoreSample, snapshot_swaps> store_samples{};
    std::size_t swap_count = 0;
    std::jthread swapper([&]() {
        try {
            swaps.wait_for_start();
            for (auto& ns : prebuilt_snaps) {
                const auto earliest_ns = swap_count == 0 ? 0 : store_samples[swap_count - 1].end_ns + min_store_gap.count();
                if (!swap_probe.before_store(swap_count, earliest_ns)) {
                    swap_probe.cancel();
                    return;
                }
                if (swap_count == 0) swap_probe.start_measurement();
                auto& store = store_samples[swap_count];
                store.begin_ns = monotonic_ns();
                pubs.store_snapshot(std::move(ns));
                store.end_ns = monotonic_ns();
                swap_probe.store_returned();
                if (++swap_count == prebuilt_snaps.size()) {
                    swaps.driver_covered(store.end_ns);
                }
            }
        } catch (...) {
            swap_probe.cancel(std::current_exception());
        }
    });
    LatencySummary full_swap;
    const auto s_swap = [&] {
        try {
            return run_keepalive_probes(port, "/api/binary/article/1.aeds", SnapshotSwapProbe::clients,
                                       SnapshotSwapProbe::attempts_per_client, &swaps, nullptr, &full_swap, true,
                                       nullptr, &swap_probe);
        } catch (...) {
            swap_probe.cancel();
            throw;
        }
    }();
    swapper.join();
    stage.active.store(false, std::memory_order_release);
    print_summary("[C] Under 20 Live Snapshot Swaps (1 IO)", s_swap, std::format(" [swaps={}]", swap_count));
    stage.report("[C] First 2,000 Snapshot Probes", s_swap);
    if (full_swap.attempted > s_swap.attempted) print_summary("[C] Full Snapshot Swap Window", full_swap);
    stage.report("[C] Full Snapshot Swap Window", full_swap);
    const auto stores = std::span{store_samples}.first(swap_count);
    const auto measurement_start_ns = swap_probe.measurement_start_ns();
    report_snapshot_swap_timeline(swaps.start_ns(), measurement_start_ns, stores, swap_probe.replies(), min_store_gap,
                                  original_snapshot_destruction, s_swap, full_swap);
    if (swap_probe.error()) std::rethrow_exception(swap_probe.error());
    check(swap_count == prebuilt_snaps.size() && swap_probe.covered() && swaps.covered(),
          "Scenario C: initial probes read all 20 installed generations and the full window covered the last swap");
    check(responses_match_swap_timeline(measurement_start_ns, stores, full_swap.stage_samples),
          "Scenario C: successful measured replies matched generations available during their requests");
    const auto swap_window_passes = [](const LatencySummary& summary) {
        return summary.total_failures() == summary.transient_503 &&
            summary.ok_200 + summary.transient_503 == summary.attempted &&
            summary.transient_503 * 100 <= summary.attempted && summary.ok_p99_us < 2500.0;
    };
    check(s_swap.attempted == 2000 && swap_window_passes(s_swap),
          "Scenario C: first 2,000 probes had no transport or timeout errors, at most 1% transient flip-503, and ok-P99 <2.5ms");
    check(swap_window_passes(full_swap),
          "Scenario C: the full swap window met the same error and 2.5ms latency limits");

    srv.stop();

    // Scenario E: Multi-Core Keep-Alive Peak Throughput (4 IO threads, 16 clients x 1000 = 16,000 reqs)
    http::HttpServer mc_srv(router, pcfg);
    mc_srv.bind_and_start("127.0.0.1", 0, 4);
    auto s_mc = run_keepalive_probes(mc_srv.bound_port(), "/api/binary/article/1.aeds", 16, 1000);
    print_summary("[E] Multi-Core Peak (4 IO, 16K reqs)", s_mc);
    check(s_mc.ok_200 == 16000 && s_mc.total_failures() == 0,
          "Scenario E: 16,000 multi-core keep-alive requests 100% 200 OK (0 errors, 0 timeouts)");
    mc_srv.stop();

    std::cout << "  [PASS] Adversarial Cold-Cache Burst, Live Snapshot Swaps, Partial Headers, Paced Files & Peak Throughput\n";
}

void probe_cold_first_hit_latency() {
    using Format = server::ArticleArtifactFormat;
    constexpr int sample_count = 48;
    using Samples = std::array<std::vector<double>, 2>;
    auto report = [](std::string_view label, Samples& samples) {
        for (std::size_t i = 0; i < samples.size(); ++i) {
            auto& span = samples[i];
            check(span.size() == sample_count, "All first-hit latency samples collected");
            std::sort(span.begin(), span.end());
            std::cout << std::format("  [first-hit] {} {} n={} P50={:.1f}us P95={:.1f}us\n",
                label, i == 0 ? "AEDS" : "HTML", span.size(), span[span.size() / 2],
                span[(span.size() - 1) * 95 / 100]);
        }
    };

    Samples direct;
    const auto isolated = build_cold_snapshot(1, 0, sample_count * 2);
    for (int j = 0; j < sample_count * 2; ++j) {
        const auto start = monotonic_ns();
        const auto out = isolated->resolve_article_artifact(j + 1, j % 2 ? Format::Html : Format::Aeds);
        direct[j % 2].push_back(static_cast<double>(monotonic_ns() - start) / 1000.0);
        check(out && (j % 2 ? !out->page_html.empty() : !out->detail_aeds.empty()),
              "Direct cold probe produced requested representation");
    }
    report("direct", direct);

    server::SiteCapabilities caps{};
    caps.public_origin = "http://127.0.0.1:5080";
    caps.public_scheme = "http";
    caps.public_authority = "127.0.0.1:5080";
    pg::PgConnectionConfig dummy_pg;
    pg::InstanceLease lease(dummy_pg);
    pg::PgPool pool(dummy_pg, 2);
    server::Publications pubs(caps, lease);
    pubs.store_snapshot(build_cold_snapshot(1, 0, sample_count * 4 + 16));
    server::InboxStreamHub hub;
    server::ServerRuntimeContext rt{
        .capabilities = caps, .lease = lease, .pool = pool, .publications = pubs, .inbox_hub = hub
    };
    http::Router router;
    server::map_public_and_media_endpoints(router, rt);
    http::RequestPipelineConfig pcfg;
    pcfg.lease_is_current = []() { return true; };
    pcfg.query_rate_per_sec = 1'000'000;
    pcfg.query_permits = 512;
    pcfg.work_threads = 8;
    http::HttpServer srv(router, pcfg);
    srv.bind_and_start("127.0.0.1", 0, 1);
    const auto port = srv.bound_port();

    auto http_first_hits = [&](int first_id, int client_count, std::string_view name) {
        std::vector<Samples> clients(static_cast<std::size_t>(client_count));
        std::vector<std::jthread> workers;
        std::atomic<int> next{0};
        std::atomic<int> errors{0};
        std::latch ready(client_count);
        std::latch start(1);
        for (int c = 0; c < client_count; ++c) {
            workers.emplace_back([&, c] {
                std::unique_ptr<KeepAliveBenchClient> conn;
                try { conn = std::make_unique<KeepAliveBenchClient>(port); }
                catch (...) { errors.fetch_add(1, std::memory_order_relaxed); }
                ready.count_down();
                start.wait();
                if (!conn) return;
                try {
                    for (;;) {
                        const int sample = next.fetch_add(1, std::memory_order_relaxed);
                        if (sample >= sample_count * 2) break;
                        const int id = first_id + sample;
                        const auto path = sample % 2 ? std::format("/article/{}", id)
                                                     : std::format("/api/binary/article/{}.aeds", id);
                        const auto reply = conn->get(path, true);
                        if (reply.status == 200 && reply.body_len != 0) {
                            clients[c][sample % 2].push_back(reply.latency_us);
                        } else {
                            errors.fetch_add(1, std::memory_order_relaxed);
                        }
                    }
                } catch (...) {
                    errors.fetch_add(1, std::memory_order_relaxed);
                }
            });
        }
        ready.wait();
        start.count_down();
        workers.clear();
        check(errors.load(std::memory_order_relaxed) == 0, "HTTP first-hit requests succeeded");
        Samples result;
        for (const auto& client : clients) {
            for (std::size_t i = 0; i < result.size(); ++i) {
                result[i].insert(result[i].end(), client[i].begin(), client[i].end());
            }
        }
        report(name, result);
    };
    http_first_hits(1, 1, "HTTP 1 client");
    http_first_hits(sample_count * 2 + 1, 8, "HTTP 8 clients");
    srv.stop();
}

const fsus::test::Registrar reg_cold_flight{"reactor", "cold_flight_contention", fsus::test::Tier::Full, probe_cold_flight_worker_contention};
const fsus::test::Registrar reg_cold_lane{"reactor", "cold_render_isolation", fsus::test::Tier::Full, probe_distinct_cold_render_isolation};
const fsus::test::Registrar reg_tail_lat{"reactor", "adversarial_tail_latency", fsus::test::Tier::Fast, test_adversarial_tail_latency_and_reactor_isolation};
const fsus::test::Registrar reg_cold_first_hit{"reactor", "cold_first_hit_probe", fsus::test::Tier::Soak, probe_cold_first_hit_latency};

} // namespace
