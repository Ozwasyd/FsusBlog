export module fsus.http2.connection;

import std;
import fsus.types;
import fsus.http.types;
import fsus.http2.frames;
import fsus.http2.hpack;
import fsus.http2.ingress;
import fsus.sys;

export namespace fsus::http2 {

struct ResponseMeta {
    std::string_view trace_id{};
    bool is_https = false;
    std::string_view alt_svc{};
};

struct ConnectionConfig {
    std::uint32_t max_concurrent_streams = 64;
    bool adaptive_bdp = true;
    http::ServerPressureLevel initial_pressure = http::ServerPressureLevel::Normal;
    std::string alt_svc_header;
    bool is_tls = false;
    bool inline_single_frame_data = false;
};

// Reactor-owned cleartext HTTP/2 (h2c) connection and stream state machine.
// Supports BDP receive-window auto-tuning, dynamic pressure-driven SETTINGS
// concurrency adjustments, and adaptive outbound DATA frame sizing.
class Connection {
public:
    using Owner = std::shared_ptr<const http::Response>;
    using Sink = std::function<bool(std::span<const std::uint8_t>, std::span<const std::uint8_t>, const Owner&)>;
    using SinkRef = FunctionRef<bool(std::span<const std::uint8_t>, std::span<const std::uint8_t>, const Owner&)>;
    // A null response transfers dispatch to an asynchronous owner. In that
    // case the caller may move request storage and later call complete(id).
    using Dispatch = std::function<std::optional<http::Response>(std::uint32_t, http::Request&)>;
    using DispatchRef = FunctionRef<std::optional<http::Response>(std::uint32_t, http::Request&)>;
    struct FileRead {
        std::stop_source cancel;
        std::unique_ptr<std::uint8_t[]> bytes;
        std::size_t length = 0;
        std::size_t received = 0;
    };
    // Admission may shorten a read window. An empty handle defers the read.
    using FileReader = std::function<std::shared_ptr<FileRead>(
        std::uint32_t, const std::shared_ptr<const sys::FileFd>&, std::uint64_t, std::size_t)>;
    using FileReaderRef = FunctionRef<std::shared_ptr<FileRead>(
        std::uint32_t, const std::shared_ptr<const sys::FileFd>&, std::uint64_t, std::size_t)>;
    using ResponseMeta = fsus::http2::ResponseMeta;
    using Config = ConnectionConfig;

    static constexpr std::size_t StreamCap = 64;
    static constexpr std::size_t BufferedBodyCap = 8 * 1024 * 1024;
    static constexpr std::size_t MaxRequestBodyCap = http::kMaxHttpBodyBytes;
    static constexpr std::uint32_t LocalStreamRecvWindow = 256 * 1024;
    static constexpr std::uint32_t MaxStreamRecvWindow = 4 * 1024 * 1024;
    static constexpr std::uint32_t LocalConnRecvWindow = 1024 * 1024;
    static constexpr std::uint32_t MaxConnRecvWindow = 8 * 1024 * 1024;
    static constexpr std::size_t MaxAdaptiveDataFrame = 64 * 1024;
    static constexpr std::size_t MaxBurstFileReadWindow = 256 * 1024;
    static constexpr std::size_t InlineCopyDataLimit = 16384;

    Connection() = default;
    explicit Connection(Config cfg) noexcept;
    ~Connection() = default;
    Connection(const Connection&) = delete;
    Connection& operator=(const Connection&) = delete;
    void reset_for_reuse(Config cfg) noexcept;

    [[nodiscard]] bool begin(SinkRef sink);
    // Initiate graceful shutdown (code == 0 -> NO_ERROR) or fatal GOAWAY.
    [[nodiscard]] bool goaway(SinkRef sink, std::uint32_t code = 0);
    // Dynamically adjust advertised MAX_CONCURRENT_STREAMS and receive-window target
    // according to live server pressure, with cooldown and SETTINGS-ACK fencing.
    // Returns true if connection remains usable; sets *emitted_settings when a SETTINGS frame was sent.
    [[nodiscard]] bool apply_pressure(http::ServerPressureLevel level, SinkRef sink,
                                      std::int64_t now_ns, bool* emitted_settings = nullptr);
    void reject_frame_size(SinkRef sink);
    [[nodiscard]] bool accept(const FrameView& frame, SinkRef sink, DispatchRef dispatch,
                              std::int64_t now_ns = 0);
    [[nodiscard]] bool complete(std::uint32_t id, http::Response response, SinkRef sink, ResponseMeta meta = {});
    // One fair sweep of up to max_frames DATA frames. Return nullopt on sink failure; zero means blocked/idle.
    [[nodiscard]] std::optional<std::size_t> pump(SinkRef sink, std::int64_t now_ns = 0,
                                                  std::size_t max_frames = StreamCap,
                                                  FileReaderRef read_file = {});
    [[nodiscard]] bool complete_file_read(std::uint32_t id, const std::shared_ptr<FileRead>& read) noexcept;

    [[nodiscard]] std::size_t recommended_data_frame_cap() const noexcept;
    [[nodiscard]] bool active() const noexcept { return active_streams_ != 0; }
    [[nodiscard]] std::size_t active_stream_count() const noexcept { return active_streams_; }
    [[nodiscard]] bool has_pending_headers() const noexcept { return ingress_.has_pending_headers(); }
    [[nodiscard]] bool has_receiving_stream() const noexcept;
    [[nodiscard]] bool has_stalled_response(std::int64_t now_ns) const noexcept;
    [[nodiscard]] bool has_ready_data_now(std::int64_t now_ns) const noexcept;
    [[nodiscard]] bool is_stopped() const noexcept { return stopped_; }
    [[nodiscard]] bool is_draining() const noexcept { return local_going_away_ || peer_going_away_; }
    [[nodiscard]] std::int64_t next_send_wake_ns(std::int64_t now_ns) const noexcept;

    // Live adaptive telemetry (for stats & tests)
    [[nodiscard]] std::int64_t srtt_ns() const noexcept { return srtt_ns_; }
    [[nodiscard]] std::uint32_t target_stream_recv_window() const noexcept { return target_stream_window_; }
    [[nodiscard]] std::uint32_t target_conn_recv_window() const noexcept { return target_conn_window_; }
    [[nodiscard]] std::uint32_t advertised_max_streams() const noexcept { return advertised_max_streams_; }
    [[nodiscard]] std::uint32_t effective_max_streams() const noexcept;
    [[nodiscard]] std::uint64_t take_bdp_window_grows() noexcept { return std::exchange(bdp_window_grows_, 0); }

private:
    struct FileStream {
        ~FileStream() {
            if (read) read->cancel.request_stop();
        }

        std::shared_ptr<const sys::FileFd> fd;
        std::uint64_t offset = 0;
        std::size_t length = 0;
        std::size_t burst_bytes = 0;
        std::size_t pace_bytes_per_sec = 0;
        std::int64_t next_pace_ns = 0;
        std::function<bool()> still_valid;
        std::shared_ptr<FileRead> read;
        Owner chunk_owner; // Zero-copy pin keeping FileRead::bytes alive in OutputQueue until writev finishes
        std::size_t read_sent = 0;
        bool read_ready = false;
    };

    struct Stream {
        Stream() = default;
        Stream(Stream&&) noexcept = default;
        Stream& operator=(Stream&&) noexcept = default;
        Stream(const Stream&) = delete;
        Stream& operator=(const Stream&) = delete;

        void reset_for_reuse() noexcept {
            request.reset_non_headers_for_reuse();
            if (request.headers.size() > 32) request.headers.resize(16);
            if (request.body.capacity() > 64 * 1024) std::vector<std::uint8_t>{}.swap(request.body);
            length.reset();
            response.reset();
            shared_body = {};
            if (inline_owned_body.capacity() > 8192) std::vector<std::uint8_t>{}.swap(inline_owned_body);
            else inline_owned_body.clear();
            owned_cost = 0;
            file.reset();
            send_credit = 65'535;
            recv_window = LocalStreamRecvWindow;
            recv_consumed = 0;
            sent = 0;
            received = 0;
            method = http::Method::Get;
            dispatched = false;
            replied = false;
        }

        [[nodiscard]] std::span<const std::uint8_t> response_payload() const noexcept {
            if (!shared_body.empty()) return shared_body;
            if (!inline_owned_body.empty()) return inline_owned_body;
            if (response) {
                return response->shared_body.empty()
                    ? std::span<const std::uint8_t>(response->owned_body)
                    : response->shared_body;
            }
            return {};
        }

        http::Request request;
        std::optional<std::size_t> length;
        Owner response;
        std::span<const std::uint8_t> shared_body{};
        std::vector<std::uint8_t> inline_owned_body;
        std::size_t owned_cost = 0;
        std::unique_ptr<FileStream> file;
        std::int64_t send_credit = 65'535;
        std::uint32_t recv_window = LocalStreamRecvWindow;
        std::uint32_t recv_consumed = 0;
        std::size_t sent = 0;
        std::size_t received = 0;
        http::Method method = http::Method::Get;
        bool dispatched = false;
        bool replied = false;
    };

    struct PendingLocalSettings {
        std::uint32_t max_streams = StreamCap;
        std::uint32_t initial_recv_window = LocalStreamRecvWindow;
    };

    // Keep IDs contiguous and separate from the larger, lazily grown Stream objects.
    std::array<std::uint32_t, StreamCap> stream_ids_{};
    std::vector<Stream> streams_;
    Ingress ingress_;
    hpack::Decoder decoder_;
    hpack::StaticCspSlot outbound_csp_;
    std::vector<hpack::Header> headers_;
    std::vector<std::uint8_t> encoded_;
    std::deque<PendingLocalSettings> pending_local_settings_;

    std::uint32_t max_streams_ceiling_ = static_cast<std::uint32_t>(StreamCap);
    std::uint32_t advertised_max_streams_ = static_cast<std::uint32_t>(StreamCap);
    std::uint32_t acked_max_streams_ = static_cast<std::uint32_t>(StreamCap);
    std::uint32_t local_initial_recv_window_ = LocalStreamRecvWindow;
    std::uint32_t target_stream_window_ = LocalStreamRecvWindow;
    std::uint32_t target_conn_window_ = LocalConnRecvWindow;
    http::ServerPressureLevel pressure_ = http::ServerPressureLevel::Normal;
    bool adaptive_bdp_ = true;
    bool is_tls_ = false;
    bool inline_single_frame_data_ = false;
    std::string alt_svc_header_;

    // Opportunistic PING-based BDP estimator state
    bool ping_probe_in_flight_ = false;
    std::array<std::uint8_t, 8> ping_probe_payload_{};
    std::uint32_t ping_probe_seq_ = 0;
    std::int64_t probe_sent_ns_ = 0;
    std::int64_t srtt_ns_ = 0;
    std::int64_t last_bdp_adjust_ns_ = 0;
    std::int64_t last_pressure_settings_ns_ = 0;
    std::uint64_t total_recv_data_bytes_ = 0;
    std::uint64_t probe_recv_bytes_start_ = 0;
    std::uint64_t bdp_window_grows_ = 0;

    std::uint32_t last_stream_ = 0;
    std::uint32_t goaway_last_stream_ = 0;
    std::uint32_t initial_credit_ = 65'535;
    std::int64_t send_credit_ = 65'535;
    std::uint32_t conn_recv_window_ = 65'535;
    std::uint32_t conn_recv_consumed_ = 0;
    std::size_t buffered_ = 0;
    std::size_t owned_response_bytes_ = 0;
    std::size_t active_streams_ = 0;
    using ReadyMask = std::uint64_t;
    static_assert(StreamCap == std::numeric_limits<ReadyMask>::digits);
    ReadyMask active_mask_ = 0;
    ReadyMask receiving_mask_ = 0;
    ReadyMask replied_mask_ = 0;
    ReadyMask send_ready_ = 0;
    std::int64_t file_retry_ns_ = 0;
    unsigned cursor_ = 0;
    std::uint32_t rapid_reset_score_ = 0;
    std::uint32_t control_flood_score_ = 0;
    bool begun_ = false;
    bool stopped_ = false;
    bool local_going_away_ = false;
    bool peer_going_away_ = false;

    [[nodiscard]] std::uint32_t target_streams_for(http::ServerPressureLevel level) const noexcept;
    [[nodiscard]] std::size_t find_slot(std::uint32_t id) const noexcept;
    void release(std::size_t slot) noexcept;
    void refresh_send_ready(std::size_t slot) noexcept;
    void note_stream_completed() noexcept;
    [[nodiscard]] bool charge_control_flood(SinkRef sink, std::uint32_t cost = 1);
    [[nodiscard]] bool maybe_launch_bdp_probe(SinkRef sink, std::int64_t now_ns);
    [[nodiscard]] bool handle_bdp_ping_ack(SinkRef sink, std::int64_t now_ns);
    [[nodiscard]] bool grow_recv_windows(std::uint32_t next_stream_win, SinkRef sink);
    [[nodiscard]] bool connection_error(SinkRef sink, std::uint32_t code);
    [[nodiscard]] bool stream_error(SinkRef sink, std::uint32_t id, std::uint32_t code);
    [[nodiscard]] bool finish(std::size_t slot, SinkRef sink, DispatchRef dispatch);
    [[nodiscard]] bool respond(std::size_t slot, http::Response&& response, SinkRef sink, ResponseMeta meta);
    [[nodiscard]] bool emit_header_block(std::uint32_t id, bool end_stream, SinkRef sink,
                                         const hpack::StaticCspSlot& proposed_csp);
    [[nodiscard]] bool emit_413_and_reject(std::uint32_t id, bool end_stream, SinkRef sink);
};

} // namespace fsus::http2
