export module fsus.quic.wire;

import std;
import fsus.types;

export namespace fsus::quic {

inline constexpr std::uint32_t QuicVersion1 = 0x00000001u;
inline constexpr std::size_t MaxConnectionIdLen = 20;
inline constexpr std::size_t ServerConnectionIdLen = 8;
inline constexpr std::uint64_t MaxVarInt = (1ULL << 62) - 1ULL;
inline constexpr std::size_t MinInitialDatagramBytes = 1200;
inline constexpr std::size_t DefaultMaxUdpPayload = 1232;
inline constexpr std::size_t LocalMaxUdpPayload = 8940;
inline constexpr std::size_t MaxUdpDatagramBytes = 8960;
inline constexpr std::size_t AeadTagSize = 16;

// RFC 9000 §20.1 Transport Error Codes
namespace transport_error {
inline constexpr std::uint64_t NoError                 = 0x00;
inline constexpr std::uint64_t InternalError           = 0x01;
inline constexpr std::uint64_t ConnectionRefused       = 0x02;
inline constexpr std::uint64_t FlowControlError        = 0x03;
inline constexpr std::uint64_t StreamLimitError        = 0x04;
inline constexpr std::uint64_t StreamStateError        = 0x05;
inline constexpr std::uint64_t FinalSizeError          = 0x06;
inline constexpr std::uint64_t FrameEncodingError      = 0x07;
inline constexpr std::uint64_t TransportParameterError = 0x08;
inline constexpr std::uint64_t ConnectionIdLimitError  = 0x09;
inline constexpr std::uint64_t ProtocolViolation       = 0x0A;
inline constexpr std::uint64_t InvalidToken            = 0x0B;
inline constexpr std::uint64_t ApplicationError        = 0x0C;
inline constexpr std::uint64_t CryptoBufferExceeded    = 0x0D;
inline constexpr std::uint64_t KeyUpdateError          = 0x0E;
inline constexpr std::uint64_t AeadLimitReached        = 0x0F;
inline constexpr std::uint64_t CryptoErrorBase         = 0x0100;
} // namespace transport_error

struct UninitTag {};

struct ConnectionId {
    std::array<std::uint8_t, MaxConnectionIdLen> bytes;
    std::uint8_t len;

    constexpr ConnectionId() noexcept : bytes{}, len(0) {}
    explicit ConnectionId(UninitTag) noexcept {}

    [[nodiscard]] static std::optional<ConnectionId> from_span(std::span<const std::uint8_t> s) noexcept {
        if (s.size() > MaxConnectionIdLen) return std::nullopt;
        ConnectionId out{};
        out.len = static_cast<std::uint8_t>(s.size());
        if (!s.empty()) std::memcpy(out.bytes.data(), s.data(), s.size());
        return out;
    }

    [[nodiscard]] std::span<const std::uint8_t> span() const noexcept { return {bytes.data(), len}; }
    [[nodiscard]] bool empty() const noexcept { return len == 0; }
    [[nodiscard]] bool operator==(const ConnectionId& o) const noexcept {
        if (len != o.len) return false;
        if (len == ServerConnectionIdLen)
            return std::memcmp(bytes.data(), o.bytes.data(), ServerConnectionIdLen) == 0;
        return len == 0 || std::memcmp(bytes.data(), o.bytes.data(), len) == 0;
    }
    [[nodiscard]] std::uint64_t hash64(std::uint64_t seed = 0) const noexcept {
        if (len == ServerConnectionIdLen) {
            // A fixed-size load and SplitMix64 finalizer for the hot path.
            static_assert(ServerConnectionIdLen == sizeof(std::uint64_t));
            std::uint64_t x;
            std::memcpy(&x, bytes.data(), sizeof(x));
            x = (x ^ seed) + 0x9E3779B97F4A7C15ULL;
            x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL;
            x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL;
            return x ^ (x >> 31);
        }
        std::uint64_t h = seed ^ 0x517CC1B727220A95ULL ^ (std::uint64_t{len} * 0x9E3779B97F4A7C15ULL);
        for (std::size_t i = 0; i < len; ++i) {
            h = (h ^ bytes[i]) * 0x9E3779B97F4A7C15ULL;
            h ^= h >> 29;
        }
        return h;
    }
};

struct ConnectionIdHash {
    std::uint64_t seed = 0;
    [[nodiscard]] std::size_t operator()(const ConnectionId& cid) const noexcept {
        return static_cast<std::size_t>(cid.hash64(seed));
    }
};

// RFC 9000 §16 Variable-Length Integer Codec
[[nodiscard]] constexpr std::size_t varint_encoded_len(std::uint64_t v) noexcept {
    if (v < (1ULL << 6)) return 1;
    if (v < (1ULL << 14)) return 2;
    if (v < (1ULL << 30)) return 4;
    if (v <= MaxVarInt) return 8;
    return 0;
}

[[nodiscard]] bool read_varint(std::span<const std::uint8_t> buf, std::size_t& pos, std::uint64_t& out) noexcept;
[[nodiscard]] std::size_t write_varint(std::uint8_t* dst, std::size_t cap, std::uint64_t v) noexcept;
void append_varint(std::vector<std::uint8_t>& out, std::uint64_t v);

// RFC 9000 Appendix A.2 / A.3 Packet Number Length & Reconstruction
[[nodiscard]] std::size_t packet_number_length(std::uint64_t full_pn, std::optional<std::uint64_t> largest_acked) noexcept;
[[nodiscard]] std::uint64_t decode_packet_number(std::uint64_t largest_pn, std::uint32_t truncated_pn, std::size_t pn_nbits) noexcept;

enum class PacketType : std::uint8_t {
    Initial = 0,
    ZeroRtt = 1,
    Handshake = 2,
    Retry = 3,
    OneRtt = 4,
    VersionNegotiation = 5,
};

struct ParsedPacketHeader {
    PacketType type;
    std::uint32_t version;
    ConnectionId dcid;
    ConnectionId scid;
    std::span<const std::uint8_t> token;
    std::size_t pn_offset;
    std::size_t payload_end; // Exact end offset of this packet inside the UDP datagram

    constexpr ParsedPacketHeader() noexcept
        : type(PacketType::OneRtt), version(0), dcid(), scid(), token{}, pn_offset(0), payload_end(0) {}
    explicit ParsedPacketHeader(UninitTag) noexcept : dcid(UninitTag{}), scid(UninitTag{}) {}
};

namespace detail {
[[nodiscard]] bool parse_long_header(std::span<const std::uint8_t> datagram, ParsedPacketHeader& out) noexcept;
}

// The UDP router knows the server CID length at compile time. Keep the
// short-header decoder shared with the connection and path validators.
[[nodiscard]] inline bool parse_packet_header(
    std::span<const std::uint8_t> datagram,
    std::size_t expected_short_dcid_len,
    ParsedPacketHeader& out) noexcept {
    if (datagram.empty()) return false;
    if ((datagram[0] & 0x80u) != 0) [[unlikely]] {
        out = {};
        return detail::parse_long_header(datagram, out);
    }
    if (!(datagram[0] & 0x40u) || expected_short_dcid_len > MaxConnectionIdLen ||
        1 + expected_short_dcid_len > datagram.size()) [[unlikely]] return false;
    out.type = PacketType::OneRtt;
    out.version = QuicVersion1;
    out.dcid.len = static_cast<std::uint8_t>(expected_short_dcid_len);
    if (expected_short_dcid_len == ServerConnectionIdLen)
        std::memcpy(out.dcid.bytes.data(), datagram.data() + 1, ServerConnectionIdLen);
    else if (expected_short_dcid_len)
        std::memcpy(out.dcid.bytes.data(), datagram.data() + 1, expected_short_dcid_len);
    out.pn_offset = 1 + expected_short_dcid_len;
    out.payload_end = datagram.size();
    return true;
}

// Writes unprotected Long Header (Initial / Handshake) with exact Length field (= pn_len + plaintext_len + 16).
// Returns total header length (pn_offset + pn_len), or 0 on overflow.
[[nodiscard]] std::size_t write_long_header(
    std::span<std::uint8_t> dst,
    PacketType type,
    const ConnectionId& dcid,
    const ConnectionId& scid,
    std::span<const std::uint8_t> token,
    std::uint64_t packet_number,
    std::size_t pn_len,
    std::size_t plaintext_len,
    std::size_t& out_pn_offset) noexcept;

// Writes unprotected 1-RTT Short Header. Returns total header length (pn_offset + pn_len), or 0 on overflow.
[[nodiscard]] std::size_t write_short_header(
    std::span<std::uint8_t> dst,
    const ConnectionId& dcid,
    bool key_phase,
    std::uint64_t packet_number,
    std::size_t pn_len,
    std::size_t& out_pn_offset) noexcept;

// Writes RFC 9000 §17.2.1 Version Negotiation packet advertising QuicVersion1.
[[nodiscard]] std::vector<std::uint8_t> encode_version_negotiation(
    const ConnectionId& client_scid,
    const ConnectionId& client_dcid);

// RFC 9000 §19 Frames
enum class FrameKind : std::uint8_t {
    Padding = 0,
    Ping,
    Ack,
    ResetStream,
    StopSending,
    Crypto,
    NewToken,
    Stream,
    MaxData,
    MaxStreamData,
    MaxStreamsBidi,
    MaxStreamsUni,
    DataBlocked,
    StreamDataBlocked,
    StreamsBlockedBidi,
    StreamsBlockedUni,
    NewConnectionId,
    RetireConnectionId,
    PathChallenge,
    PathResponse,
    ConnectionCloseTransport,
    ConnectionCloseApp,
    HandshakeDone,
};

struct AckRange {
    std::uint64_t smallest;
    std::uint64_t largest;
};

struct FrameFields {
    FrameKind kind;
    std::uint64_t stream_id;
    std::uint64_t offset;
    std::uint64_t value;       // max_data / max_streams / error_code / final_size / seq / ack_delay
    std::uint64_t value2;      // frame_type (close) / retire_prior_to / final_size (reset_stream)
    bool fin;
    bool has_ecn;
    std::span<const std::uint8_t> data; // CRYPTO / STREAM / NEW_TOKEN / reason phrase
    std::array<std::uint8_t, 8> path_data;
    std::array<std::uint8_t, 16> reset_token;
    ConnectionId new_cid;
    std::uint64_t largest_acked;
    std::uint64_t ack_delay;

    constexpr FrameFields() noexcept
        : kind(FrameKind::Padding), stream_id(0), offset(0), value(0), value2(0),
          fin(false), has_ecn(false), data{}, path_data{}, reset_token{},
          new_cid(), largest_acked(0), ack_delay(0) {}
    explicit FrameFields(UninitTag) noexcept : new_cid(UninitTag{}) {}
};

struct ParsedFrame : FrameFields {
    constexpr ParsedFrame() noexcept : FrameFields(), count_(0), ranges_{} {}
    // Fast uninitialized constructor for hot parse_frame() loops where every active
    // field of the parsed FrameKind is written before being inspected.
    explicit ParsedFrame(UninitTag) noexcept : FrameFields(UninitTag{}) {}

    [[nodiscard]] std::span<const AckRange> ack_ranges() const noexcept {
        return std::span(ranges_).first(count_);
    }

private:
    friend bool parse_frame(std::span<const std::uint8_t>, std::size_t&, ParsedFrame&) noexcept;
    // Only publish the initialized prefix, after the whole ACK (including
    // ECN counters) validates. Other frames never need to touch this array.
    std::size_t count_ = 0;
    std::array<AckRange, 32> ranges_;
};

[[nodiscard]] bool parse_frame(std::span<const std::uint8_t> payload, std::size_t& pos, ParsedFrame& out) noexcept;

// Direct-to-buffer zero-allocation frame encoders (return bytes written, or 0 if insufficient space)
[[nodiscard]] std::size_t write_ping_frame(std::span<std::uint8_t> dst) noexcept;
[[nodiscard]] std::size_t write_handshake_done_frame(std::span<std::uint8_t> dst) noexcept;
[[nodiscard]] std::size_t write_ack_frame(
    std::span<std::uint8_t> dst,
    std::span<const AckRange> ranges_desc, // Sorted descending by largest packet number
    std::uint64_t ack_delay_encoded) noexcept;
[[nodiscard]] std::size_t write_crypto_frame(
    std::span<std::uint8_t> dst,
    std::uint64_t offset,
    std::span<const std::uint8_t> data) noexcept;
[[nodiscard]] std::size_t write_stream_frame(
    std::span<std::uint8_t> dst,
    std::uint64_t stream_id,
    std::uint64_t offset,
    std::span<const std::uint8_t> data,
    bool fin,
    bool include_length = true) noexcept;
// Write only the STREAM frame header (without LEN bit) for scatter-gather tail encryption.
[[nodiscard]] std::size_t write_stream_frame_header(
    std::span<std::uint8_t> dst,
    std::uint64_t stream_id,
    std::uint64_t offset,
    bool fin) noexcept;
[[nodiscard]] std::size_t write_max_data_frame(std::span<std::uint8_t> dst, std::uint64_t max_data) noexcept;
[[nodiscard]] std::size_t write_max_stream_data_frame(std::span<std::uint8_t> dst, std::uint64_t stream_id, std::uint64_t max_data) noexcept;
[[nodiscard]] std::size_t write_max_streams_frame(std::span<std::uint8_t> dst, bool bidi, std::uint64_t max_streams) noexcept;
[[nodiscard]] std::size_t write_reset_stream_frame(std::span<std::uint8_t> dst, std::uint64_t stream_id, std::uint64_t app_error, std::uint64_t final_size) noexcept;
[[nodiscard]] std::size_t write_stop_sending_frame(std::span<std::uint8_t> dst, std::uint64_t stream_id, std::uint64_t app_error) noexcept;
[[nodiscard]] std::size_t write_path_challenge_frame(std::span<std::uint8_t> dst, std::span<const std::uint8_t, 8> data) noexcept;
[[nodiscard]] std::size_t write_path_response_frame(std::span<std::uint8_t> dst, std::span<const std::uint8_t, 8> data) noexcept;
[[nodiscard]] std::size_t write_connection_close_frame(
    std::span<std::uint8_t> dst,
    bool is_application,
    std::uint64_t error_code,
    std::uint64_t offending_frame_type,
    std::string_view reason) noexcept;
[[nodiscard]] std::size_t write_new_connection_id_frame(
    std::span<std::uint8_t> dst,
    std::uint64_t sequence_number,
    std::uint64_t retire_prior_to,
    const ConnectionId& cid,
    std::span<const std::uint8_t, 16> stateless_reset_token) noexcept;

// RFC 9000 §18.2 Transport Parameters
struct TransportParameters {
    std::optional<ConnectionId> original_destination_connection_id;
    std::uint64_t max_idle_timeout_ms = 30'000;
    std::optional<std::array<std::uint8_t, 16>> stateless_reset_token;
    std::uint64_t max_udp_payload_size = 65527;
    std::uint64_t initial_max_data = 1024 * 1024;
    std::uint64_t initial_max_stream_data_bidi_local = 256 * 1024;
    std::uint64_t initial_max_stream_data_bidi_remote = 256 * 1024;
    std::uint64_t initial_max_stream_data_uni = 256 * 1024;
    std::uint64_t initial_max_streams_bidi = 64;
    std::uint64_t initial_max_streams_uni = 16;
    std::uint64_t ack_delay_exponent = 3;
    std::uint64_t max_ack_delay_ms = 25;
    bool disable_active_migration = false;
    std::uint64_t active_connection_id_limit = 4;
    std::optional<ConnectionId> initial_source_connection_id;
    std::optional<ConnectionId> retry_source_connection_id;
};

[[nodiscard]] std::vector<std::uint8_t> encode_transport_parameters(const TransportParameters& tp);
[[nodiscard]] bool decode_transport_parameters(std::span<const std::uint8_t> raw, TransportParameters& out);

} // namespace fsus::quic
