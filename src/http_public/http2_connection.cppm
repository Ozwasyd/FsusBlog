export module fsus.http2.connection;

import std;
import fsus.http;
import fsus.http2.frames;
import fsus.http2.hpack;
import fsus.http2.ingress;

export namespace fsus::http2 {

// Experimental cleartext connection driver. No socket or worker policy is
// selected here. A sink must copy the header and any unowned payload before
// returning, or consume them synchronously. DATA may retain its response owner.
class Connection {
public:
    using Owner = std::shared_ptr<const http::Response>;
    using Sink = std::function<bool(std::span<const std::uint8_t>, std::span<const std::uint8_t>, const Owner&)>;
    // A null response transfers dispatch to an asynchronous owner. In that
    // case the caller may move request storage and later call complete(id).
    using Dispatch = std::function<std::optional<http::Response>(std::uint32_t, http::Request&)>;
    static constexpr std::size_t StreamCap = 16;
    static constexpr std::size_t BufferedBodyCap = 4 * 1024 * 1024;

    [[nodiscard]] bool begin(const Sink& sink);
    void reject_frame_size(const Sink& sink);
    [[nodiscard]] bool accept(const FrameView& frame, const Sink& sink, const Dispatch& dispatch);
    [[nodiscard]] bool complete(std::uint32_t id, http::Response response, const Sink& sink);
    // One fair sweep. Return nullopt on a sink failure; zero means blocked/idle.
    [[nodiscard]] std::optional<std::size_t> pump(const Sink& sink);

private:
    struct Stream {
        http::Request request;
        std::optional<std::size_t> length;
        Owner response;
        std::int64_t send_credit = 65'535;
        std::size_t sent = 0;
        std::size_t received = 0;
        http::Method method = http::Method::Get;
        bool dispatched = false;
        bool replied = false;
    };
    // Keep IDs contiguous and separate from the large, cold request state.
    std::array<std::uint32_t, StreamCap> stream_ids_{};
    std::array<Stream, StreamCap> streams_{};
    Ingress ingress_;
    hpack::Decoder decoder_;
    std::vector<hpack::Header> headers_;
    std::vector<std::uint8_t> encoded_;
    std::uint32_t last_stream_ = 0;
    std::uint32_t initial_credit_ = 65'535;
    std::int64_t send_credit_ = 65'535;
    std::size_t buffered_ = 0;
    std::size_t owned_response_bytes_ = 0;
    using ReadyMask = std::uint16_t;
    static_assert(StreamCap == std::numeric_limits<ReadyMask>::digits);
    ReadyMask send_ready_ = 0;
    unsigned cursor_ = 0;
    bool begun_ = false;
    bool stopped_ = false;
    bool peer_going_away_ = false;

    [[nodiscard]] Stream* find(std::uint32_t id) noexcept;
    [[nodiscard]] std::uint32_t& stream_id(Stream& stream) noexcept;
    void release(Stream& stream) noexcept;
    [[nodiscard]] ReadyMask stream_bit(const Stream& stream) const noexcept;
    void refresh_send_ready(const Stream& stream) noexcept;
    [[nodiscard]] bool connection_error(const Sink& sink, std::uint32_t code);
    [[nodiscard]] bool stream_error(const Sink& sink, std::uint32_t id, std::uint32_t code);
    [[nodiscard]] bool finish(Stream& stream, const Sink& sink, const Dispatch& dispatch);
    [[nodiscard]] bool respond(Stream& stream, http::Response response, const Sink& sink);
};

} // namespace fsus::http2
