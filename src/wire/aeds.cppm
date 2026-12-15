export module fsus.aeds;

import std;
import fsus.types;
export import fsus.wire.generated;

export namespace fsus::wire {

namespace detail {

consteval std::array<std::uint16_t, 8 * 256> build_crc16_slice8_table() noexcept {
    std::array<std::uint16_t, 8 * 256> tbl{};
    for (std::uint32_t i = 0; i < 256; ++i) {
        std::uint32_t v = i;
        for (int b = 0; b < 8; ++b) {
            v = (v >> 1) ^ ((v & 1u) == 0 ? 0u : header::CrcPolynomial);
        }
        tbl[i] = static_cast<std::uint16_t>(v);
    }
    for (std::size_t idx = 256; idx < tbl.size(); ++idx) {
        std::uint32_t prev = tbl[idx - 256];
        tbl[idx] = static_cast<std::uint16_t>((prev >> 8) ^ tbl[prev & 0xFFu]);
    }
    return tbl;
}

alignas(64) inline constexpr std::array<std::uint16_t, 8 * 256> Crc16Table = build_crc16_slice8_table();

[[nodiscard]] inline std::uint16_t crc16_scalar(std::span<const std::uint8_t> payload, std::uint32_t crc) noexcept {
    const std::uint8_t* ptr = payload.data();
    std::size_t len = payload.size();
    const auto& tbl = Crc16Table;

    while (len >= 8) {
        std::uint64_t block = read_u64_le(ptr) ^ static_cast<std::uint64_t>(crc);
        crc = std::uint32_t{tbl[7 * 256 + (block & 0xFFu)]}
            ^ std::uint32_t{tbl[6 * 256 + ((block >> 8) & 0xFFu)]}
            ^ std::uint32_t{tbl[5 * 256 + ((block >> 16) & 0xFFu)]}
            ^ std::uint32_t{tbl[4 * 256 + ((block >> 24) & 0xFFu)]}
            ^ std::uint32_t{tbl[3 * 256 + ((block >> 32) & 0xFFu)]}
            ^ std::uint32_t{tbl[2 * 256 + ((block >> 40) & 0xFFu)]}
            ^ std::uint32_t{tbl[1 * 256 + ((block >> 48) & 0xFFu)]}
            ^ std::uint32_t{tbl[0 * 256 + ((block >> 56) & 0xFFu)]};
        ptr += 8;
        len -= 8;
    }
    while (len >= 4) {
        std::uint32_t block = read_u32_le(ptr) ^ crc;
        crc = std::uint32_t{tbl[3 * 256 + (block & 0xFFu)]}
            ^ std::uint32_t{tbl[2 * 256 + ((block >> 8) & 0xFFu)]}
            ^ std::uint32_t{tbl[1 * 256 + ((block >> 16) & 0xFFu)]}
            ^ std::uint32_t{tbl[0 * 256 + ((block >> 24) & 0xFFu)]};
        ptr += 4;
        len -= 4;
    }
    for (std::size_t i = 0; i < len; ++i) {
        crc = (crc >> 8) ^ tbl[(crc ^ ptr[i]) & 0xFFu];
    }
    return static_cast<std::uint16_t>(crc);
}

#if defined(__aarch64__) && defined(__ARM_FEATURE_CRYPTO) && defined(__AARCH64EL__) && defined(__clang__)
// The caller guarantees at least one 16-byte vector.
[[nodiscard]] std::uint16_t crc16_fold_arm64(std::span<const std::uint8_t> payload) noexcept;
#elif defined(__x86_64__) && defined(__PCLMUL__) && defined(__clang__)
// The caller guarantees at least one 16-byte vector.
[[nodiscard]] std::uint16_t crc16_fold_x86_64(std::span<const std::uint8_t> payload) noexcept;
#endif

} // namespace detail

class Aeds {
public:
    static constexpr std::string_view ContentType = "application/octet-stream";
    static constexpr std::size_t HeaderSize = header::HeaderSize;

    [[nodiscard]] static std::uint16_t crc16(std::span<const std::uint8_t> payload) noexcept {
#if defined(__aarch64__) && defined(__ARM_FEATURE_CRYPTO) && defined(__AARCH64EL__) && defined(__clang__)
        if (payload.size() >= 16) return detail::crc16_fold_arm64(payload);
#elif defined(__x86_64__) && defined(__PCLMUL__) && defined(__clang__)
        if (payload.size() >= 16) return detail::crc16_fold_x86_64(payload);
#endif
        return detail::crc16_scalar(payload, header::CrcInitial);
    }

    // Packed constant prefix [Magic(4B) | Version(1B) | HeaderSize(1B) | Flags=0(2B)] for 1-instruction write & verify
    static constexpr std::uint64_t FixedHeaderPrefixLe =
        static_cast<std::uint64_t>(header::Magic) |
        (static_cast<std::uint64_t>(header::Version) << (header::VersionOffset * 8)) |
        (static_cast<std::uint64_t>(HeaderSize) << (header::LengthOffset * 8));

    static void write_header(std::uint8_t* dst, FrameType type, std::span<const std::uint8_t> payload) noexcept {
        write_u64_le(dst, FixedHeaderPrefixLe);
        const std::uint64_t suffix =
            static_cast<std::uint64_t>(static_cast<std::uint16_t>(type)) |
            (static_cast<std::uint64_t>(static_cast<std::uint32_t>(payload.size())) << 16) |
            (static_cast<std::uint64_t>(crc16(payload)) << 48);
        write_u64_le(dst + 8, suffix);
    }

    // Zero-copy in-place sealing on a buffer whose first 16 bytes were pre-reserved for the AEDS header.
    static void seal_in_place(std::vector<std::uint8_t>& frame, FrameType type) {
        if (frame.size() < HeaderSize) [[unlikely]] {
            throw ProtocolError("Buffer too small for in-place AEDS seal");
        }
        const std::size_t payload_len = frame.size() - HeaderSize;
        if (!known(type) || payload_len > limits::MaxPayloadBytes) [[unlikely]] {
            throw ProtocolError("Unsupported AEDS type or payload size");
        }
        write_header(frame.data(), type, std::span<const std::uint8_t>(frame.data() + HeaderSize, payload_len));
    }

    [[nodiscard]] static std::vector<std::uint8_t> seal_writer(Writer&& w, FrameType type) {
        if (w.reserved_header() == HeaderSize) [[likely]] {
            auto span = w.full_frame_span();
            const std::size_t payload_len = span.size() - HeaderSize;
            if (!known(type) || payload_len > limits::MaxPayloadBytes) [[unlikely]] {
                throw ProtocolError("Unsupported AEDS type or payload size");
            }
            write_header(span.data(), type, std::span<const std::uint8_t>(span.data() + HeaderSize, payload_len));
            if (w.using_heap()) return w.take_buffer();
            std::vector<std::uint8_t> frame(span.data(), span.data() + span.size());
            w.reset();
            return frame;
        }
        auto frame = encode(type, w.written());
        w.reset();
        return frame;
    }

    [[nodiscard]] static std::vector<std::uint8_t> encode(FrameType type, std::span<const std::uint8_t> payload) {
        if (!known(type) || payload.size() > limits::MaxPayloadBytes) [[unlikely]] {
            throw ProtocolError("Unsupported AEDS type or payload size");
        }
        if (payload.size() > Writer::InlineCap) return encode_large(type, payload, {});
        std::vector<std::uint8_t> frame(HeaderSize + payload.size());
        write_header(frame.data(), type, payload);
        if (!payload.empty()) std::memcpy(frame.data() + HeaderSize, payload.data(), payload.size());
        return frame;
    }

    [[nodiscard]] static std::vector<std::uint8_t> encode(FrameType type, std::span<const std::uint8_t> prefix, std::span<const std::uint8_t> tail) {
        if (!known(type) || prefix.size() > limits::MaxPayloadBytes || tail.size() > limits::MaxPayloadBytes - prefix.size()) [[unlikely]] {
            throw ProtocolError("Unsupported AEDS type or payload size");
        }
        const auto size = prefix.size() + tail.size();
        if (size > Writer::InlineCap) return encode_large(type, prefix, tail);
        std::vector<std::uint8_t> frame(HeaderSize + size);
        if (!prefix.empty()) std::memcpy(frame.data() + HeaderSize, prefix.data(), prefix.size());
        if (!tail.empty()) std::memcpy(frame.data() + HeaderSize + prefix.size(), tail.data(), tail.size());
        write_header(frame.data(), type, std::span<const std::uint8_t>(frame.data() + HeaderSize, size));
        return frame;
    }

    [[nodiscard]] static std::span<const std::uint8_t> decode_any(std::span<const std::uint8_t> frame, FrameType& out_type) {
        if (frame.size() < HeaderSize ||
            frame.size() - HeaderSize > limits::MaxPayloadBytes ||
            read_u64_le(frame.data()) != FixedHeaderPrefixLe) [[unlikely]] {
            throw ProtocolError("Invalid AEDS header");
        }
        const std::uint64_t suffix = read_u64_le(frame.data() + 8);
        out_type = static_cast<FrameType>(static_cast<std::uint16_t>(suffix & 0xFFFFu));
        const std::uint32_t plen = static_cast<std::uint32_t>((suffix >> 16) & 0xFFFFFFFFu);
        const std::uint16_t expected_crc = static_cast<std::uint16_t>(suffix >> 48);
        const auto payload = frame.subspan(HeaderSize);
        if (!known(out_type) || plen != payload.size() || expected_crc != crc16(payload)) [[unlikely]] {
            throw ProtocolError("Invalid AEDS type, length, or checksum");
        }
        return payload;
    }

    [[nodiscard]] static std::span<const std::uint8_t> decode(std::span<const std::uint8_t> frame, FrameType expected) {
        FrameType actual{};
        auto payload = decode_any(frame, actual);
        if (actual != expected) {
            throw ProtocolError("Unexpected AEDS frame type");
        }
        return payload;
    }

    [[nodiscard]] static std::span<const std::uint8_t> empty_success_frame_view() noexcept {
        static const std::array<std::uint8_t, HeaderSize + 4> kPrebaked = []() {
            std::array<std::uint8_t, HeaderSize + 4> f{};
            f[HeaderSize + 0] = 1;
            write_header(f.data(), FrameType::EmptySuccess, std::span<const std::uint8_t>(f.data() + HeaderSize, 4));
            return f;
        }();
        return kPrebaked;
    }

    [[nodiscard]] static std::vector<std::uint8_t> encode_empty_success() {
        auto v = empty_success_frame_view();
        return std::vector<std::uint8_t>(v.begin(), v.end());
    }

    [[nodiscard]] static std::vector<std::uint8_t> encode_error(
        int status,
        std::string_view message,
        std::string_view details = {},
        std::string_view trace_id = {}) {
        if (status < 400 || status > 599) {
            throw std::out_of_range("HTTP error status must be in 400..599");
        }
        std::vector<std::uint8_t> frame(HeaderSize + layouts::ErrorBytes, 0);
        std::uint8_t* payload = frame.data() + HeaderSize;
        if (status == 400 || status == 422) {
            payload[0] = 1; payload[1] = 1;
        } else if (status == 401) {
            payload[0] = 4; payload[1] = 2;
        } else if (status == 403 || status == 423 || status == 428) {
            payload[0] = 5; payload[1] = 3;
        } else if (status == 404) {
            payload[0] = 2; payload[1] = 4;
        } else if (status == 409) {
            payload[0] = 3; payload[1] = 5;
        } else {
            payload[0] = 6; payload[1] = 13;
        }
        write_i32_le(payload + layouts::ErrorStatusOffset, status);
        write_fixed_utf8(message, std::span<std::uint8_t>(payload + layouts::ErrorMessageOffset,
                                                          layouts::ErrorDetailsOffset - layouts::ErrorMessageOffset));
        write_fixed_utf8(details, std::span<std::uint8_t>(payload + layouts::ErrorDetailsOffset,
                                                          layouts::ErrorTraceIdOffset - layouts::ErrorDetailsOffset));
        write_fixed_utf8(trace_id, std::span<std::uint8_t>(payload + layouts::ErrorTraceIdOffset,
                                                           layouts::ErrorBytes - layouts::ErrorTraceIdOffset));
        seal_in_place(frame, FrameType::ApiError);
        return frame;
    }

    template <typename Record>
    [[nodiscard]] static std::vector<std::uint8_t> encode_record(const Record& value) {
        validate_record(value);
        auto w = Writer::for_aeds_frame(256);
        write_fields(w, value);
        return seal_writer(std::move(w), Record::Frame);
    }

    template <typename Record>
    static void encode_record_into(std::vector<std::uint8_t>& out, const Record& value) {
        validate_record(value);
        auto w = Writer::for_aeds_frame(256);
        write_fields(w, value);
        auto span = w.full_frame_span();
        const std::size_t payload_len = span.size() - HeaderSize;
        if (!known(Record::Frame) || payload_len > limits::MaxPayloadBytes) [[unlikely]] {
            throw ProtocolError("Unsupported AEDS type or payload size");
        }
        write_header(span.data(), Record::Frame, std::span<const std::uint8_t>(span.data() + HeaderSize, payload_len));
        w.copy_to(out);
    }

    template <typename Record>
    [[nodiscard]] static Record decode_record(std::span<const std::uint8_t> frame, std::uint32_t max_frame_bytes = 0) {
        if (max_frame_bytes != 0 && frame.size() > max_frame_bytes) {
            throw ProtocolError("AEDS frame exceeds maximum byte budget");
        }
        Reader r(decode(frame, Record::Frame));
        Record val = Record::read_fields(r);
        r.finish();
        validate_record(val);
        return val;
    }

private:
    // The caller has checked the type and combined size. Reserve once and
    // append without zeroing the entire payload before overwriting it.
    [[gnu::noinline]] static std::vector<std::uint8_t> encode_large(
        FrameType type, std::span<const std::uint8_t> prefix, std::span<const std::uint8_t> tail) {
        std::vector<std::uint8_t> frame;
        frame.reserve(HeaderSize + prefix.size() + tail.size());
        frame.resize(HeaderSize);
        if (!prefix.empty()) frame.append_range(prefix);
        if (!tail.empty()) frame.append_range(tail);
        write_header(frame.data(), type, std::span(frame).subspan(HeaderSize));
        return frame;
    }

    static void write_fixed_utf8(std::string_view src, std::span<std::uint8_t> dst) noexcept {
        if (src.empty() || dst.empty()) return;
        const std::size_t nul = src.find('\0');
        if (nul != std::string_view::npos) src = src.substr(0, nul);
        std::size_t cap = std::min(src.size(), dst.size());
        while (cap > 0 && cap < src.size() && (static_cast<std::uint8_t>(src[cap]) & 0xC0u) == 0x80u) {
            --cap;
        }
        if (cap > 0) {
            std::memcpy(dst.data(), src.data(), cap);
        }
    }
};

} // namespace fsus::wire
