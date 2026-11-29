export module fsus.http2.frames;

import std;

export namespace fsus::http2 {

inline constexpr std::string_view ClientPreface = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
inline constexpr std::size_t FrameHeaderSize = 9;
inline constexpr std::uint32_t DefaultMaxFramePayload = 16'384;
inline constexpr std::uint32_t MaxFramePayload = 0xff'ffff;
inline constexpr std::uint32_t MaxStreamId = 0x7fff'ffff;

enum class PrefaceState : std::uint8_t { Incomplete, Match, NotHttp2 };
enum class FrameState : std::uint8_t { Incomplete, Ready, TooLarge };

struct FrameView {
    std::span<const std::uint8_t> payload;
    std::uint32_t stream_id = 0;
    std::uint8_t type = 0;
    std::uint8_t flags = 0;

    [[nodiscard]] std::size_t wire_size() const noexcept { return FrameHeaderSize + payload.size(); }
};

[[nodiscard]] inline PrefaceState probe_preface(std::span<const std::uint8_t> bytes) noexcept {
    if (bytes.empty()) return PrefaceState::Incomplete;
    const auto n = std::min(bytes.size(), ClientPreface.size());
    if (std::memcmp(bytes.data(), ClientPreface.data(), n) != 0) return PrefaceState::NotHttp2;
    return n == ClientPreface.size() ? PrefaceState::Match : PrefaceState::Incomplete;
}

// Decode without copying the payload. The view remains valid only while the
// caller keeps its receive buffer stable. Unknown types and flags are left to
// the connection layer; max_payload is the local receive limit, not the peer's.
[[nodiscard]] inline FrameState read_frame(
    std::span<const std::uint8_t> bytes, std::uint32_t max_payload, FrameView& out) noexcept {
    if (bytes.size() < FrameHeaderSize) return FrameState::Incomplete;
    const auto* p = bytes.data();
    auto load_be32 = [](const std::uint8_t* src) noexcept {
        std::uint32_t word;
        std::memcpy(&word, src, sizeof(word));
        if constexpr (std::endian::native == std::endian::little) return std::byteswap(word);
        else if constexpr (std::endian::native == std::endian::big) return word;
        else return (std::uint32_t{src[0]} << 24) | (std::uint32_t{src[1]} << 16) |
                    (std::uint32_t{src[2]} << 8) | std::uint32_t{src[3]};
    };
    const auto length_and_type = load_be32(p);
    const auto length = length_and_type >> 8;
    if (length > max_payload) return FrameState::TooLarge;
    if (bytes.size() - FrameHeaderSize < length) return FrameState::Incomplete;
    // RFC 9113 §4.1 requires readers to ignore the reserved stream-ID bit.
    out = FrameView{bytes.subspan(FrameHeaderSize, length),
                    load_be32(p + 5) & MaxStreamId,
                    static_cast<std::uint8_t>(length_and_type), p[4]};
    return FrameState::Ready;
}

[[nodiscard]] inline bool write_frame_header(
    std::span<std::uint8_t, FrameHeaderSize> out, std::uint32_t length, std::uint8_t type,
    std::uint8_t flags, std::uint32_t stream_id) noexcept {
    if (length > MaxFramePayload || stream_id > MaxStreamId) return false;
    auto store_be32 = [](std::uint8_t* dst, std::uint32_t value) noexcept {
        if constexpr (std::endian::native == std::endian::little) {
            value = std::byteswap(value);
            std::memcpy(dst, &value, sizeof(value));
        } else if constexpr (std::endian::native == std::endian::big) {
            std::memcpy(dst, &value, sizeof(value));
        } else {
            dst[0] = static_cast<std::uint8_t>(value >> 24);
            dst[1] = static_cast<std::uint8_t>(value >> 16);
            dst[2] = static_cast<std::uint8_t>(value >> 8);
            dst[3] = static_cast<std::uint8_t>(value);
        }
    };
    store_be32(out.data(), (length << 8) | type);
    out[4] = flags;
    store_be32(out.data() + 5, stream_id);
    return true;
}

} // namespace fsus::http2
