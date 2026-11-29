module;

#if defined(__x86_64__) || defined(_M_X64)
#include <emmintrin.h>
#endif

module fsus.http2.connection;

import std;
import fsus.http;
import fsus.http2.frames;
import fsus.http2.hpack;
import fsus.http2.ingress;
import fsus.sys;

namespace fsus::http2 {
namespace {
constexpr std::uint8_t Data = 0, Headers = 1, Reset = 3, Settings = 4, Push = 5;
constexpr std::uint8_t Ping = 6, Goaway = 7, Window = 8, Continuation = 9;
constexpr std::uint8_t End = 1, EndHeaders = 4, Padded = 8;
constexpr std::uint32_t Protocol = 1, Internal = 2, Flow = 3, Closed = 5;
constexpr std::uint32_t FrameSize = 6, Refused = 7, Compression = 9, Calm = 11;

std::array<std::uint8_t, 4> be32(std::uint32_t n) noexcept {
    return {static_cast<std::uint8_t>(n >> 24), static_cast<std::uint8_t>(n >> 16),
            static_cast<std::uint8_t>(n >> 8), static_cast<std::uint8_t>(n)};
}
std::uint32_t read32(std::span<const std::uint8_t> p) noexcept {
    return (std::uint32_t{p[0]} << 24) | (std::uint32_t{p[1]} << 16) |
           (std::uint32_t{p[2]} << 8) | p[3];
}
bool emit(const Connection::Sink& sink, std::uint8_t type, std::uint8_t flags, std::uint32_t stream,
          std::span<const std::uint8_t> payload = {}, const Connection::Owner& owner = {}) {
    std::array<std::uint8_t, FrameHeaderSize> header{};
    return payload.size() <= MaxFramePayload &&
           write_frame_header(header, static_cast<std::uint32_t>(payload.size()), type, flags, stream) &&
           sink(header, payload, owner);
}
std::span<const std::uint8_t> body(const http::Response& response) noexcept {
    return response.shared_body.empty() ? std::span<const std::uint8_t>(response.owned_body) : response.shared_body;
}
std::size_t response_cost(const http::Response& response) noexcept {
    return std::max(body(response).size(), response.owned_body.capacity());
}
bool equals_lower(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        auto c = a[i];
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        if (c != b[i]) return false;
    }
    return true;
}
} // namespace

bool Connection::begin(const Sink& sink) {
    if (begun_ || stopped_) return false;
    constexpr std::array<std::uint8_t, 6> entries{0,3,0,0,0,static_cast<std::uint8_t>(StreamCap)};
    begun_ = emit(sink, Settings, 0, 0, entries);
    stopped_ = !begun_;
    return begun_;
}

Connection::Stream* Connection::find(std::uint32_t id) noexcept {
    if (stream_ids_.front() == id) return streams_.data();
#if defined(__x86_64__) || defined(_M_X64)
    const auto target = _mm_set1_epi32(static_cast<int>(id));
    for (std::size_t i = 0; i < StreamCap; i += 4) {
        const auto ids = _mm_loadu_si128(reinterpret_cast<const __m128i*>(stream_ids_.data() + i));
        const auto matches = static_cast<unsigned>(_mm_movemask_epi8(_mm_cmpeq_epi32(ids, target)));
        if (matches != 0) return &streams_[i + static_cast<unsigned>(std::countr_zero(matches)) / 4];
    }
#elif defined(__aarch64__) && defined(__clang__)
    using Lanes = std::uint32_t __attribute__((ext_vector_type(4)));
    for (std::size_t i = 0; i < StreamCap; i += 4) {
        Lanes ids;
        std::memcpy(&ids, stream_ids_.data() + i, sizeof ids);
        // Descending ranks preserve first-match order when finding a free slot.
        const auto first = __builtin_reduce_max(std::bit_cast<Lanes>(ids == id) & Lanes{4, 3, 2, 1});
        if (first != 0) return &streams_[i + 4 - first];
    }
#else
    const auto it = std::find(stream_ids_.begin() + 1, stream_ids_.end(), id);
    if (it != stream_ids_.end()) return &streams_[static_cast<std::size_t>(it - stream_ids_.begin())];
#endif
    return nullptr;
}

std::uint32_t& Connection::stream_id(Stream& stream) noexcept {
    return stream_ids_[static_cast<std::size_t>(&stream - streams_.data())];
}

Connection::ReadyMask Connection::stream_bit(const Stream& stream) const noexcept {
    return static_cast<ReadyMask>(1u << (&stream - streams_.data()));
}

void Connection::refresh_send_ready(const Stream& stream) noexcept {
    const auto bit = stream_bit(stream);
    if (stream.replied && stream.send_credit > 0) send_ready_ |= bit;
    else send_ready_ &= static_cast<ReadyMask>(~bit);
}

void Connection::release(Stream& stream) noexcept {
    send_ready_ &= static_cast<ReadyMask>(~stream_bit(stream));
    buffered_ -= stream.received;
    if (stream.response) owned_response_bytes_ -= response_cost(*stream.response);
    // Release allocations rather than retaining up to a body cap per idle slot.
    stream_id(stream) = 0;
    stream = {};
}

bool Connection::connection_error(const Sink& sink, std::uint32_t code) {
    const auto last = be32(last_stream_);
    const auto reason = be32(code);
    std::array<std::uint8_t, 8> payload{};
    std::copy(last.begin(), last.end(), payload.begin());
    std::copy(reason.begin(), reason.end(), payload.begin() + 4);
    (void)emit(sink, Goaway, 0, 0, payload);
    stopped_ = true;
    return false;
}

void Connection::reject_frame_size(const Sink& sink) {
    (void)connection_error(sink, FrameSize);
}

bool Connection::stream_error(const Sink& sink, std::uint32_t id, std::uint32_t code) {
    if (auto* stream = find(id)) release(*stream);
    return emit(sink, Reset, 0, id, be32(code));
}

bool Connection::finish(Stream& stream, const Sink& sink, const Dispatch& dispatch) {
    if (stream.length && *stream.length != stream.request.body.size()) {
        return stream_error(sink, stream_id(stream), Protocol);
    }
    stream.method = stream.request.method;
    stream.dispatched = true;
    auto response = dispatch(stream_id(stream), stream.request);
    return !response || respond(stream, std::move(*response), sink);
}

bool Connection::complete(std::uint32_t id, http::Response response, const Sink& sink) {
    auto* stream = find(id);
    if (!stream || !stream->dispatched || stream->replied || stopped_) {
        if (response.sendfile_fd >= 0) sys::close_fd(response.sendfile_fd);
        // A late completion cannot reopen a cancelled stream.
        return true;
    }
    return respond(*stream, std::move(response), sink);
}

bool Connection::respond(Stream& stream, http::Response response, const Sink& sink) {
    const auto id = stream_id(stream);
    // This synchronous harness cannot own a paced descriptor or deferred work.
    if (response.sendfile_fd >= 0) {
        sys::close_fd(response.sendfile_fd);
        response.sendfile_fd = -1;
        return stream_error(sink, id, Internal);
    }
    if (response.worker_lane != http::WorkerLane::None || response.deferred_registration ||
        response.status < 200) return stream_error(sink, id, Internal);

    const auto size = body(response).size();
    const bool no_content = response.status == 204 || response.status == 304;
    const bool end = no_content || stream.method == http::Method::Head || size == 0;
    if (!end && response_cost(response) > BufferedBodyCap - owned_response_bytes_) return stream_error(sink, id, Calm);

    hpack::ResponseEncoder encoder(encoded_);
    if (!encoder.begin(response.status)) return stream_error(sink, id, Internal);
    if (!no_content) {
        if (!response.content_type.empty() && !encoder.append("content-type", response.content_type)) {
            return stream_error(sink, id, Internal);
        }
        char digits[32];
        const auto [last, ec] = std::to_chars(digits, digits + sizeof(digits), size);
        if (ec != std::errc{} || !encoder.append("content-length", std::string_view(digits, last))) {
            return stream_error(sink, id, Internal);
        }
    }
    for (const auto& h : response.headers) {
        if (equals_lower(h.name, "content-type") || equals_lower(h.name, "content-length") ||
            equals_lower(h.name, "connection")) continue;
        if (!encoder.append(h.name, h.value)) return stream_error(sink, id, Internal);
    }
    const auto cap = ingress_.peer_settings().max_frame_payload;
    std::size_t pos = 0;
    while (pos < encoded_.size()) {
        const auto length = std::min<std::size_t>(cap, encoded_.size() - pos);
        const bool last = pos + length == encoded_.size();
        const std::uint8_t flags = (last ? EndHeaders : 0) | (pos == 0 && end ? End : 0);
        if (!emit(sink, pos == 0 ? Headers : Continuation, flags, id,
                  std::span(encoded_).subspan(pos, length))) return false;
        pos += length;
    }
    if (end) {
        release(stream);
    } else {
        owned_response_bytes_ += response_cost(response);
        buffered_ -= stream.received;
        stream.received = 0;
        stream.request = {};
        stream.response = std::make_shared<http::Response>(std::move(response));
        stream.replied = true;
        refresh_send_ready(stream);
    }
    return true;
}

bool Connection::accept(const FrameView& frame, const Sink& sink, const Dispatch& dispatch) {
    if (!begun_ || stopped_) return false;
    HeaderBlockView header;
    const auto event = ingress_.accept(frame, header);
    switch (event) {
        case IngressEvent::ProtocolError: return connection_error(sink, Protocol);
        case IngressEvent::FrameSizeError: return connection_error(sink, FrameSize);
        case IngressEvent::FlowControlError: return connection_error(sink, Flow);
        case IngressEvent::LimitExceeded: return connection_error(sink, Calm);
        case IngressEvent::Unusable: return false;
        case IngressEvent::Pending:
        case IngressEvent::SettingsAck:
        case IngressEvent::PingAck: return true;
        case IngressEvent::Ping: return emit(sink, Ping, End, 0, frame.payload);
        case IngressEvent::PeerSettings: {
            const auto next = ingress_.peer_settings().initial_window_size;
            const auto change = static_cast<std::int64_t>(next) - initial_credit_;
            for (std::size_t i = 0; i < StreamCap; ++i) {
                if (stream_ids_[i] == 0) continue;
                auto& stream = streams_[i];
                if (stream.send_credit + change > MaxStreamId) return connection_error(sink, Flow);
                stream.send_credit += change;
                refresh_send_ready(stream);
            }
            initial_credit_ = next;
            return emit(sink, Settings, End, 0);
        }
        case IngressEvent::HeaderBlock: {
            if ((header.stream_id & 1u) == 0) return connection_error(sink, Protocol);
            if (decoder_.decode(header.compressed, headers_) != hpack::DecodeStatus::Ok) {
                return connection_error(sink, Compression);
            }
            if (header.stream_id <= last_stream_) return stream_error(sink, header.stream_id, Closed);
            last_stream_ = header.stream_id;
            auto* stream = find(0);
            if (!stream || peer_going_away_) return stream_error(sink, last_stream_, Refused);
            const auto status = http::prepare_h2c_request(headers_, header.end_stream, stream->request, stream->length);
            if (status != http::H2RequestStatus::Ok) return stream_error(sink, last_stream_, Protocol);
            stream_id(*stream) = last_stream_;
            stream->send_credit = initial_credit_;
            return !header.end_stream || finish(*stream, sink, dispatch);
        }
        case IngressEvent::Other: break;
    }

    const auto id = frame.stream_id;
    if (frame.type == Window) {
        if (frame.payload.size() != 4) return connection_error(sink, FrameSize);
        const auto increment = read32(frame.payload) & MaxStreamId;
        if (id == 0) {
            if (increment == 0) return connection_error(sink, Protocol);
            if (send_credit_ + increment > MaxStreamId) return connection_error(sink, Flow);
            send_credit_ += increment;
            return true;
        }
        if (id > last_stream_ || (id & 1u) == 0) return connection_error(sink, Protocol);
        if (increment == 0) return stream_error(sink, id, Protocol);
        if (auto* stream = find(id)) {
            if (stream->send_credit + increment > MaxStreamId) return stream_error(sink, id, Flow);
            stream->send_credit += increment;
            refresh_send_ready(*stream);
        }
        return true;
    }
    if (frame.type == Reset) {
        if (frame.payload.size() != 4) return connection_error(sink, FrameSize);
        if (id == 0 || id > last_stream_ || (id & 1u) == 0) return connection_error(sink, Protocol);
        if (auto* stream = find(id)) release(*stream);
        return true;
    }
    if (frame.type == Goaway) {
        if (id != 0) return connection_error(sink, Protocol);
        if (frame.payload.size() < 8) return connection_error(sink, FrameSize);
        peer_going_away_ = true;
        return true;
    }
    if (frame.type == Push) return connection_error(sink, Protocol);
    if (frame.type != Data) return true;
    if (id == 0 || id > last_stream_ || (id & 1u) == 0) return connection_error(sink, Protocol);

    auto payload = frame.payload;
    if (frame.flags & Padded) {
        if (payload.empty() || payload.front() >= payload.size()) return connection_error(sink, Protocol);
        const auto padding = payload.front();
        payload = payload.subspan(1, payload.size() - 1 - padding);
    }
    // At most one frame is consumed before returning this receive credit.
    const auto charge = static_cast<std::uint32_t>(frame.payload.size());
    if (charge > DefaultMaxFramePayload) return connection_error(sink, FrameSize);
    if (charge != 0 && !emit(sink, Window, 0, 0, be32(charge))) return false;
    auto* stream = find(id);
    if (!stream || stream->dispatched) return stream_error(sink, id, Closed);
    if (payload.size() > BufferedBodyCap - buffered_) return stream_error(sink, id, Calm);
    if (!payload.empty()) {
        stream->request.body.insert(stream->request.body.end(), payload.begin(), payload.end());
        buffered_ += payload.size();
        stream->received += payload.size();
    }
    if (stream->length && stream->request.body.size() > *stream->length) return stream_error(sink, id, Protocol);
    if (frame.flags & End) return finish(*stream, sink, dispatch);
    return charge == 0 || emit(sink, Window, 0, id, be32(charge));
}

std::optional<std::size_t> Connection::pump(const Sink& sink) {
    if (!begun_ || stopped_) return std::nullopt;
    // A sweep-local credit counter improves dense ARM64 runs. Keep the
    // existing accounting path on other targets.
#if defined(__aarch64__) || defined(_M_ARM64)
    constexpr bool local_credit = true;
#else
    constexpr bool local_credit = false;
#endif
    if constexpr (local_credit) {
        if (send_ready_ == 0 || send_credit_ <= 0) return 0;
    }
    auto remaining_credit = send_credit_;
    auto& credit = local_credit ? remaining_credit : send_credit_;
    const auto start = cursor_;
    // Snapshot the eligible slots in cyclic order. Each gets at most one
    // frame in this sweep; idle and flow-controlled slots are never touched.
    auto ready = std::rotr(send_ready_, static_cast<int>(start));
    std::size_t advanced = 0;
    while (ready != 0 && (local_credit || credit > 0)) {
        const auto slot = (start + static_cast<unsigned>(std::countr_zero(ready))) % StreamCap;
        ready &= static_cast<ReadyMask>(ready - 1u);
        auto& stream = streams_[slot];
        const auto remaining = body(*stream.response).subspan(stream.sent);
        constexpr auto cap = DefaultMaxFramePayload;
        const auto n = std::min({remaining.size(), static_cast<std::size_t>(cap),
                                 static_cast<std::size_t>(credit), static_cast<std::size_t>(stream.send_credit)});
        const bool last = n == remaining.size();
        if (!emit(sink, Data, last ? End : 0, stream_ids_[slot], remaining.first(n), stream.response)) {
            cursor_ = static_cast<unsigned>((slot + 1) % StreamCap);
            if constexpr (local_credit) send_credit_ = credit;
            return std::nullopt;
        }
        stream.sent += n;
        credit -= static_cast<std::int64_t>(n);
        stream.send_credit -= static_cast<std::int64_t>(n);
        advanced += n;
        if (last) release(stream);
        else if (stream.send_credit == 0) send_ready_ &= static_cast<ReadyMask>(~(1u << slot));
        if (credit == 0) {
            cursor_ = static_cast<unsigned>((slot + 1) % StreamCap);
            if constexpr (local_credit) break;
        }
    }
    if constexpr (local_credit) send_credit_ = credit;
    return advanced;
}

} // namespace fsus::http2
