export module fsus.http2.ingress;

import std;
import fsus.http2.frames;
import fsus.http2.hpack;

export namespace fsus::http2 {

inline constexpr std::size_t MaxHeaderFragments = 64;

enum class IngressEvent : std::uint8_t {
    Pending, HeaderBlock, PeerSettings, SettingsAck, Ping, PingAck, Other,
    ProtocolError, FrameSizeError, FlowControlError, LimitExceeded, Unusable
};

struct PeerSettings {
    std::uint32_t header_table_size = 4096;
    std::uint32_t initial_window_size = 65'535;
    std::uint32_t max_frame_payload = DefaultMaxFramePayload;
    std::uint32_t max_concurrent_streams = std::numeric_limits<std::uint32_t>::max();
    std::uint32_t max_header_list_size = std::numeric_limits<std::uint32_t>::max();
    bool enable_push = true;
};

struct HeaderBlockView {
    std::span<const std::uint8_t> compressed;
    std::uint32_t stream_id = 0;
    bool end_stream = false;
};

class Ingress {
public:
    // Call after consuming the client preface, in wire order. A HeaderBlock
    // borrows either the frame input or this object's fragment buffer; consume
    // it before mutating the receive buffer or calling accept again. The caller
    // owns stream/flow-control dispatch and processing of the Other frames.
    [[nodiscard]] IngressEvent accept(const FrameView& frame, HeaderBlockView& header);

    [[nodiscard]] const PeerSettings& peer_settings() const noexcept { return settings_; }
    [[nodiscard]] std::uint32_t minimum_header_table_size() const noexcept { return minimum_header_table_size_; }
    [[nodiscard]] bool has_pending_headers() const noexcept { return pending_id_ != 0; }
    [[nodiscard]] bool fast_data_ready() const noexcept {
        return !failed_ && !awaiting_settings_ && pending_id_ == 0;
    }

    void reset() noexcept {
        if (fragments_.capacity() > 64 * 1024) std::vector<std::uint8_t>{}.swap(fragments_);
        else fragments_.clear();
        settings_ = PeerSettings{};
        minimum_header_table_size_ = settings_.header_table_size;
        pending_id_ = 0;
        fragment_count_ = 0;
        pending_end_stream_ = false;
        awaiting_settings_ = true;
        failed_ = false;
    }

private:
    std::vector<std::uint8_t> fragments_;
    PeerSettings settings_;
    std::uint32_t minimum_header_table_size_ = settings_.header_table_size;
    std::uint32_t pending_id_ = 0;
    std::size_t fragment_count_ = 0;
    bool pending_end_stream_ = false;
    bool awaiting_settings_ = true;
    bool failed_ = false;

    [[nodiscard]] IngressEvent settings(const FrameView& frame) noexcept;
    [[nodiscard]] IngressEvent fail(IngressEvent why) noexcept;
};

} // namespace fsus::http2
