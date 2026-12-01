export module fsus.http2.output;

import std;
import fsus.http.types;
import fsus.http2.connection;
import fsus.http2.frames;
import fsus.sys;

export namespace fsus::http2 {

enum class WriteResult { Empty, Progress, Blocked, Failed };

class OutputQueue {
public:
    using Write = std::function<std::ptrdiff_t(std::span<const sys::IoSpan>, bool&)>;
    static constexpr std::size_t FrameCap = 128;
    static constexpr std::size_t WireCap = 512 * 1024;
    static constexpr std::size_t OwnerCap = 2 * Connection::BufferedBodyCap;

    OutputQueue() = default;
    OutputQueue(const OutputQueue&) = delete;
    OutputQueue& operator=(const OutputQueue&) = delete;

    // A reactor checks these before accepting a complete input frame or
    // running a Connection::pump sweep. Pressure pauses production.
    [[nodiscard]] bool can_accept() const noexcept;
    [[nodiscard]] bool can_pump(std::size_t max_frame_payload = DefaultMaxFramePayload) const noexcept;
    [[nodiscard]] std::size_t pump_frame_budget(std::size_t max_frame_payload = DefaultMaxFramePayload) const noexcept;

    [[nodiscard]] bool push(std::span<const std::uint8_t> header,
                            std::span<const std::uint8_t> payload, const Connection::Owner& owner);
    [[nodiscard]] WriteResult flush(const Write& writer);
    [[nodiscard]] bool empty() const noexcept { return frames_.empty(); }

private:
    struct Charge {
        Connection::Owner owner;
        std::size_t frames = 0;
        std::size_t bytes = 0;
    };
    static constexpr std::size_t InlinePayload = 8;
    struct Frame {
        // Keep a small control payload adjacent to its header for writev.
        std::array<std::uint8_t, FrameHeaderSize + InlinePayload> prefix;
        std::uint8_t prefix_size = FrameHeaderSize;
        std::unique_ptr<std::uint8_t[]> copied;
        std::span<const std::uint8_t> data;
        Charge* charge = nullptr;
        std::size_t sent = 0;
    };
    // Map nodes keep stable addresses across rehash; a node stays live
    // until its last queued frame has been written.
    std::unordered_map<const http::Response*, Charge> owners_;
    std::deque<Frame> frames_;
    std::size_t wire_ = 0;
    std::size_t owned_ = 0;
};

} // namespace fsus::http2
