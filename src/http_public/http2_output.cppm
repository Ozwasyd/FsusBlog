export module fsus.http2.output;

import std;
import fsus.types;
import fsus.http.types;
import fsus.http2.connection;
import fsus.http2.frames;
import fsus.sys;

export namespace fsus::http2 {

enum class WriteResult { Empty, Progress, Blocked, Failed };

class OutputQueue {
public:
    using Write = std::function<std::ptrdiff_t(std::span<const sys::IoSpan>, bool&)>;
    using WriteRef = FunctionRef<std::ptrdiff_t(std::span<const sys::IoSpan>, bool&)>;
    using Plaintext = std::span<const std::uint8_t>;
    using SealRef = FunctionRef<bool(std::span<const Plaintext>)>;
    static constexpr std::size_t TlsSpanCap = 64;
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
    [[nodiscard]] WriteResult flush(WriteRef writer);
    // The sealer either accepts the entire offered prefix (including any buffered
    // ciphertext) or fails. No plaintext can be retried with the same record keys.
    [[nodiscard]] WriteResult flush_tls(std::size_t byte_cap, SealRef seal);
    [[nodiscard]] WriteResult flush_fd(int fd) noexcept;
    [[nodiscard]] bool empty() const noexcept { return count_ == 0; }
    void reset_for_reuse() noexcept;

private:
    struct Charge {
        Connection::Owner owner;
        std::size_t frames = 0;
        std::size_t bytes = 0;
    };
    static constexpr std::size_t InlinePayload = 8;
    static constexpr std::size_t InlineRingCap = 32;
    static constexpr std::size_t CopySlabCap = 131072; // Power-of-two circular byte slab for contiguous HEADERS+DATA coalescing
    static constexpr std::size_t CopySlabMaxEntry = 16384;
    // Wrapping a slab entry wastes fewer than one entry's worth of tail bytes.
    static_assert(2 * (CopySlabMaxEntry + FrameHeaderSize) <= std::numeric_limits<std::uint16_t>::max());
    static_assert(WireCap <= std::numeric_limits<std::uint32_t>::max());
    struct alignas(64) Frame {
        Plaintext data;
        std::shared_ptr<const void> pin; // Uncharged response or overflow copy
        Charge* charge = nullptr;
        std::uint32_t sent = 0;
        std::uint16_t slab_consume = 0;
        std::uint8_t prefix_size = FrameHeaderSize;
        std::array<std::uint8_t, FrameHeaderSize + InlinePayload> prefix;

        void release() noexcept {
            data = {};
            pin.reset();
            charge = nullptr;
            sent = 0;
            slab_consume = 0;
            prefix_size = FrameHeaderSize;
        }
    };
    static_assert(sizeof(Frame) == 64);
    template <std::size_t MaxSpans, typename Part, typename Writer>
    [[nodiscard]] WriteResult flush_impl(std::size_t byte_cap, Writer&& writer);
    void grow_ring();
    [[nodiscard]] Frame* ring_data() noexcept { return heap_ring_ ? heap_ring_.get() : inline_ring_.data(); }
    [[nodiscard]] const Frame* ring_data() const noexcept { return heap_ring_ ? heap_ring_.get() : inline_ring_.data(); }

    // Map nodes keep stable addresses across rehash; a node stays live
    // until its last queued frame has been written.
    std::unordered_map<const http::Response*, Charge> owners_;
    std::array<Frame, InlineRingCap> inline_ring_{};
    std::unique_ptr<Frame[]> heap_ring_;
    std::unique_ptr<std::uint8_t[]> copy_slab_;
    std::size_t slab_head_ = 0;
    std::size_t slab_tail_ = 0;
    std::size_t slab_used_ = 0;
    std::size_t cap_ = InlineRingCap;
    std::size_t head_ = 0;
    std::size_t count_ = 0;
    std::size_t wire_ = 0;
    std::size_t owned_ = 0;
};

} // namespace fsus::http2
