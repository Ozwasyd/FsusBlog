module fsus.http2.ingress;

import std;
import fsus.http2.frames;
import fsus.http2.hpack;

namespace fsus::http2 {
namespace {

constexpr std::uint8_t HeadersType = 0x1;
constexpr std::uint8_t SettingsType = 0x4;
constexpr std::uint8_t PingType = 0x6;
constexpr std::uint8_t ContinuationType = 0x9;

constexpr std::uint8_t EndStream = 0x1;
constexpr std::uint8_t Ack = 0x1;
constexpr std::uint8_t EndHeaders = 0x4;
constexpr std::uint8_t Padded = 0x8;
constexpr std::uint8_t LegacyPriority = 0x20;

std::uint32_t settings_value(const std::uint8_t* p) noexcept {
    return (std::uint32_t{p[0]} << 24) | (std::uint32_t{p[1]} << 16) |
           (std::uint32_t{p[2]} << 8) | p[3];
}

} // namespace

IngressEvent Ingress::fail(IngressEvent why) noexcept {
    failed_ = true;
    return why;
}

IngressEvent Ingress::settings(const FrameView& frame) noexcept {
    if (frame.stream_id != 0) return fail(IngressEvent::ProtocolError);
    if (frame.flags & Ack) {
        return frame.payload.empty() ? IngressEvent::SettingsAck : fail(IngressEvent::FrameSizeError);
    }
    if (frame.payload.size() % 6 != 0) return fail(IngressEvent::FrameSizeError);
    auto candidate = settings_;
    auto minimum_header_table_size = std::numeric_limits<std::uint32_t>::max();
    for (std::size_t offset = 0; offset < frame.payload.size(); offset += 6) {
        const auto* p = frame.payload.data() + offset;
        const auto id = (static_cast<unsigned>(p[0]) << 8) | p[1];
        const auto value = settings_value(p + 2);
        switch (id) {
            case 1:
                minimum_header_table_size = std::min(minimum_header_table_size, value);
                candidate.header_table_size = value;
                break;
            case 2:
                if (value > 1) return fail(IngressEvent::ProtocolError);
                candidate.enable_push = value != 0;
                break;
            case 3: candidate.max_concurrent_streams = value; break;
            case 4:
                if (value > MaxStreamId) return fail(IngressEvent::FlowControlError);
                candidate.initial_window_size = value;
                break;
            case 5:
                if (value < DefaultMaxFramePayload || value > MaxFramePayload) {
                    return fail(IngressEvent::ProtocolError);
                }
                candidate.max_frame_payload = value;
                break;
            case 6: candidate.max_header_list_size = value; break;
            default: break;
        }
    }
    settings_ = candidate;
    minimum_header_table_size_ = std::min(minimum_header_table_size, candidate.header_table_size);
    return IngressEvent::PeerSettings;
}

IngressEvent Ingress::accept(const FrameView& frame, HeaderBlockView& header) {
    header = {};
    if (failed_) return IngressEvent::Unusable;
    if (awaiting_settings_) {
        if (frame.type != SettingsType || (frame.flags & Ack)) return fail(IngressEvent::ProtocolError);
        awaiting_settings_ = false;
        return settings(frame);
    }

    if (pending_id_ != 0) {
        if (frame.type != ContinuationType || frame.stream_id != pending_id_) {
            return fail(IngressEvent::ProtocolError);
        }
        if (fragment_count_ >= MaxHeaderFragments || frame.payload.size() > hpack::MaxBlockBytes - fragments_.size()) {
            return fail(IngressEvent::LimitExceeded);
        }
        ++fragment_count_;
        if (!frame.payload.empty()) {
            fragments_.insert(fragments_.end(), frame.payload.begin(), frame.payload.end());
        }
        if ((frame.flags & EndHeaders) == 0) return IngressEvent::Pending;
        header = {fragments_, pending_id_, pending_end_stream_};
        pending_id_ = 0;
        return IngressEvent::HeaderBlock;
    }

    if (frame.type == SettingsType) return settings(frame);
    if (frame.type == PingType) {
        if (frame.stream_id != 0) return fail(IngressEvent::ProtocolError);
        if (frame.payload.size() != 8) return fail(IngressEvent::FrameSizeError);
        return frame.flags & Ack ? IngressEvent::PingAck : IngressEvent::Ping;
    }
    if (frame.type == ContinuationType) return fail(IngressEvent::ProtocolError);
    if (frame.type != HeadersType) return IngressEvent::Other;
    if (frame.stream_id == 0) return fail(IngressEvent::ProtocolError);

    auto fragment = frame.payload;
    std::size_t padding = 0;
    if (frame.flags & Padded) {
        if (fragment.empty()) return fail(IngressEvent::FrameSizeError);
        padding = fragment.front();
        fragment = fragment.subspan(1);
    }
    if (frame.flags & LegacyPriority) {
        if (fragment.size() < 5) return fail(IngressEvent::FrameSizeError);
        // Deprecated priority metadata is ignored, not passed into HPACK.
        fragment = fragment.subspan(5);
    }
    if (padding > fragment.size()) return fail(IngressEvent::ProtocolError);
    fragment = fragment.first(fragment.size() - padding);
    if (fragment.size() > hpack::MaxBlockBytes) return fail(IngressEvent::LimitExceeded);

    if (frame.flags & EndHeaders) {
        header = {fragment, frame.stream_id, (frame.flags & EndStream) != 0};
        return IngressEvent::HeaderBlock;
    }
    fragments_.clear();
    if (fragments_.capacity() < hpack::MaxBlockBytes) fragments_.reserve(hpack::MaxBlockBytes);
    if (!fragment.empty()) fragments_.insert(fragments_.end(), fragment.begin(), fragment.end());
    pending_id_ = frame.stream_id;
    fragment_count_ = 1;
    pending_end_stream_ = (frame.flags & EndStream) != 0;
    return IngressEvent::Pending;
}

} // namespace fsus::http2
