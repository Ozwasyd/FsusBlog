export module fsus.http2.connection;

import std;
import fsus.http.types;
import fsus.http2.frames;
import fsus.http2.hpack;
import fsus.http2.ingress;
import fsus.sys;

export namespace fsus::http2 {

struct ResponseMeta {
    std::string_view trace_id{};
    bool is_https = false;
};

// Reactor-owned cleartext HTTP/2 (h2c) connection and stream state machine.
// A sink must copy the header and any unowned payload before returning, or
// consume them synchronously. In-memory DATA frames retain their response owner.
class Connection {
public:
    using Owner = std::shared_ptr<const http::Response>;
    using Sink = std::function<bool(std::span<const std::uint8_t>, std::span<const std::uint8_t>, const Owner&)>;
    // A null response transfers dispatch to an asynchronous owner. In that
    // case the caller may move request storage and later call complete(id).
    using Dispatch = std::function<std::optional<http::Response>(std::uint32_t, http::Request&)>;
    using ResponseMeta = fsus::http2::ResponseMeta;

    static constexpr std::size_t StreamCap = 64;
    static constexpr std::size_t BufferedBodyCap = 8 * 1024 * 1024;
    static constexpr std::size_t MaxRequestBodyCap = http::kMaxHttpBodyBytes;
    static constexpr std::uint32_t LocalStreamRecvWindow = 256 * 1024;
    static constexpr std::uint32_t LocalConnRecvWindow = 1024 * 1024;

    Connection() = default;
    ~Connection() = default;
    Connection(const Connection&) = delete;
    Connection& operator=(const Connection&) = delete;

    [[nodiscard]] bool begin(const Sink& sink);
    // Initiate graceful shutdown (code == 0 -> NO_ERROR) or fatal GOAWAY.
    [[nodiscard]] bool goaway(const Sink& sink, std::uint32_t code = 0);
    void reject_frame_size(const Sink& sink);
    [[nodiscard]] bool accept(const FrameView& frame, const Sink& sink, const Dispatch& dispatch);
    [[nodiscard]] bool complete(std::uint32_t id, http::Response response, const Sink& sink, ResponseMeta meta = {});
    // One fair sweep of up to max_frames DATA frames. Return nullopt on sink failure; zero means blocked/idle.
    [[nodiscard]] std::optional<std::size_t> pump(const Sink& sink, std::int64_t now_ns = 0, std::size_t max_frames = StreamCap);

    [[nodiscard]] bool active() const noexcept { return active_streams_ != 0; }
    [[nodiscard]] std::size_t active_stream_count() const noexcept { return active_streams_; }
    [[nodiscard]] bool has_pending_headers() const noexcept { return ingress_.has_pending_headers(); }
    [[nodiscard]] bool has_receiving_stream() const noexcept;
    [[nodiscard]] bool has_stalled_response() const noexcept;
    [[nodiscard]] bool has_ready_data_now(std::int64_t now_ns) const noexcept;
    [[nodiscard]] bool is_stopped() const noexcept { return stopped_; }
    [[nodiscard]] bool is_draining() const noexcept { return local_going_away_ || peer_going_away_; }
    [[nodiscard]] std::int64_t earliest_pace_ns() const noexcept;

private:
    struct Stream {
        Stream() = default;
        Stream(Stream&&) noexcept = default;
        Stream& operator=(Stream&&) noexcept = default;
        Stream(const Stream&) = delete;
        Stream& operator=(const Stream&) = delete;

        http::Request request;
        std::optional<std::size_t> length;
        Owner response;
        sys::FileFd file;
        std::uint64_t file_offset = 0;
        std::size_t file_length = 0;
        std::size_t file_burst_bytes = 0;
        std::size_t file_pace_bytes_per_sec = 0;
        std::int64_t next_pace_ns = 0;
        std::function<bool()> file_still_valid;
        std::int64_t send_credit = 65'535;
        std::uint32_t recv_window = LocalStreamRecvWindow;
        std::uint32_t recv_consumed = 0;
        std::size_t sent = 0;
        std::size_t received = 0;
        http::Method method = http::Method::Get;
        bool dispatched = false;
        bool replied = false;
    };

    // Keep IDs contiguous and separate from the larger, lazily grown Stream objects.
    std::array<std::uint32_t, StreamCap> stream_ids_{};
    std::vector<Stream> streams_;
    Ingress ingress_;
    hpack::Decoder decoder_;
    std::vector<hpack::Header> headers_;
    std::vector<std::uint8_t> encoded_;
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
    ReadyMask send_ready_ = 0;
    unsigned cursor_ = 0;
    std::uint32_t rapid_reset_score_ = 0;
    std::uint32_t control_flood_score_ = 0;
    bool begun_ = false;
    bool stopped_ = false;
    bool local_going_away_ = false;
    bool peer_going_away_ = false;

    [[nodiscard]] std::size_t find_slot(std::uint32_t id) const noexcept;
    void release(std::size_t slot) noexcept;
    void refresh_send_ready(std::size_t slot) noexcept;
    void note_stream_completed() noexcept;
    [[nodiscard]] bool charge_control_flood(const Sink& sink, std::uint32_t cost = 1);
    [[nodiscard]] bool connection_error(const Sink& sink, std::uint32_t code);
    [[nodiscard]] bool stream_error(const Sink& sink, std::uint32_t id, std::uint32_t code);
    [[nodiscard]] bool finish(std::size_t slot, const Sink& sink, const Dispatch& dispatch);
    [[nodiscard]] bool respond(std::size_t slot, http::Response response, const Sink& sink, ResponseMeta meta);
    [[nodiscard]] bool emit_header_block(std::uint32_t id, bool end_stream, const Sink& sink);
    [[nodiscard]] bool emit_413_and_reject(std::uint32_t id, bool end_stream, const Sink& sink);
};

} // namespace fsus::http2
