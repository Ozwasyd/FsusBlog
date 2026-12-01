module;

#if defined(__x86_64__) || defined(_M_X64)
#include <emmintrin.h>
#endif

module fsus.http2.connection;

import std;
import fsus.aeds;
import fsus.http.types;
import fsus.http2.frames;
import fsus.http2.hpack;
import fsus.http2.ingress;
import fsus.sys;

namespace fsus::http2 {
namespace {

constexpr std::uint8_t Data = 0, Headers = 1, Priority = 2, Reset = 3, Settings = 4, Push = 5;
constexpr std::uint8_t Ping = 6, Goaway = 7, Window = 8, Continuation = 9;
constexpr std::uint8_t End = 1, EndHeaders = 4, Padded = 8;
constexpr std::uint32_t NoError = 0, Protocol = 1, Internal = 2, Flow = 3, Closed = 5;
constexpr std::uint32_t FrameSize = 6, Refused = 7, Cancel = 8, Compression = 9, Calm = 11;

constexpr std::uint32_t MaxRapidResetScore = 128;
constexpr std::uint32_t MaxControlFloodScore = 256;

std::array<std::uint8_t, 4> be32(std::uint32_t n) noexcept {
    return {static_cast<std::uint8_t>(n >> 24), static_cast<std::uint8_t>(n >> 16),
            static_cast<std::uint8_t>(n >> 8), static_cast<std::uint8_t>(n)};
}

std::uint32_t read32(std::span<const std::uint8_t> p) noexcept {
    return (std::uint32_t{p[0]} << 24) | (std::uint32_t{p[1]} << 16) |
           (std::uint32_t{p[2]} << 8) | p[3];
}

void put_setting(std::uint8_t* dst, std::uint16_t id, std::uint32_t val) noexcept {
    dst[0] = static_cast<std::uint8_t>(id >> 8);
    dst[1] = static_cast<std::uint8_t>(id);
    dst[2] = static_cast<std::uint8_t>(val >> 24);
    dst[3] = static_cast<std::uint8_t>(val >> 16);
    dst[4] = static_cast<std::uint8_t>(val >> 8);
    dst[5] = static_cast<std::uint8_t>(val);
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

std::size_t owned_response_cost(const http::Response& response) noexcept {
    // Shared immutable snapshot buffers do not allocate per-connection heap memory.
    return response.shared_body.empty() ? response.owned_body.capacity() : 0;
}

bool is_valid_trailer_block(std::span<const hpack::Header> fields) noexcept {
    for (const auto& f : fields) {
        const std::string_view name = f.name;
        const std::string_view value = f.value;
        if (name.empty() || name.front() == ':') return false;
        for (unsigned char c : name) {
            if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) continue;
            if (std::string_view("!#$%&'*+-.^`_|~").find(static_cast<char>(c)) == std::string_view::npos) return false;
        }
        if (name == "connection" || name == "proxy-connection" || name == "keep-alive" ||
            name == "transfer-encoding" || name == "upgrade" || name == "te") {
            return false;
        }
        if (http::trim_ows(value) != value) return false;
        for (unsigned char c : value) {
            if ((c < 0x20u && c != '\t') || c == 0x7fu) return false;
        }
    }
    return true;
}

bool is_hop_by_hop_or_managed_response_header(std::string_view name) noexcept {
    switch (name.size()) {
        case 2: return http::ascii_iequals(name, "te");
        case 7: return http::ascii_iequals(name, "upgrade");
        case 10: return http::ascii_iequals(name, "connection") || http::ascii_iequals(name, "keep-alive");
        case 12: return http::ascii_iequals(name, "content-type");
        case 14: return http::ascii_iequals(name, "content-length");
        case 16: return http::ascii_iequals(name, "proxy-connection");
        case 17: return http::ascii_iequals(name, "transfer-encoding");
        default: return false;
    }
}

} // namespace

bool Connection::begin(const Sink& sink) {
    if (begun_ || stopped_) return false;
    std::array<std::uint8_t, 24> entries{};
    put_setting(entries.data() + 0, 3, static_cast<std::uint32_t>(StreamCap));
    put_setting(entries.data() + 6, 4, LocalStreamRecvWindow);
    put_setting(entries.data() + 12, 5, DefaultMaxFramePayload);
    put_setting(entries.data() + 18, 6, static_cast<std::uint32_t>(hpack::MaxHeaderListBytes));
    if (!emit(sink, Settings, 0, 0, entries)) {
        stopped_ = true;
        return false;
    }
    constexpr std::uint32_t initial_conn_bump = LocalConnRecvWindow - 65'535;
    if constexpr (initial_conn_bump > 0) {
        if (!emit(sink, Window, 0, 0, be32(initial_conn_bump))) {
            stopped_ = true;
            return false;
        }
    }
    conn_recv_window_ = LocalConnRecvWindow;
    conn_recv_consumed_ = 0;
    begun_ = true;
    return true;
}

bool Connection::goaway(const Sink& sink, std::uint32_t code) {
    if (!begun_ || stopped_) return false;
    if (code != NoError) return connection_error(sink, code);
    if (local_going_away_) return true;
    local_going_away_ = true;
    goaway_last_stream_ = last_stream_;
    const auto last = be32(goaway_last_stream_);
    const auto reason = be32(NoError);
    std::array<std::uint8_t, 8> payload{};
    std::copy(last.begin(), last.end(), payload.begin());
    std::copy(reason.begin(), reason.end(), payload.begin() + 4);
    if (!emit(sink, Goaway, 0, 0, payload)) {
        stopped_ = true;
        return false;
    }
    return true;
}

std::size_t Connection::find_slot(std::uint32_t id) const noexcept {
    if (id != 0 && active_streams_ == 0) return StreamCap;
    if (id == 0 && active_streams_ >= StreamCap) return StreamCap;
    if (stream_ids_.front() == id) return 0;
#if defined(__x86_64__) || defined(_M_X64)
    const auto target = _mm_set1_epi32(static_cast<int>(id));
    for (std::size_t i = 0; i < StreamCap; i += 4) {
        const auto ids = _mm_loadu_si128(reinterpret_cast<const __m128i*>(stream_ids_.data() + i));
        const auto matches = static_cast<unsigned>(_mm_movemask_epi8(_mm_cmpeq_epi32(ids, target)));
        if (matches != 0) return i + static_cast<unsigned>(std::countr_zero(matches)) / 4;
    }
#elif defined(__aarch64__) && defined(__clang__)
    using Lanes = std::uint32_t __attribute__((ext_vector_type(4)));
    for (std::size_t i = 0; i < StreamCap; i += 4) {
        Lanes ids;
        std::memcpy(&ids, stream_ids_.data() + i, sizeof ids);
        // Descending ranks preserve first-match order when finding a free slot.
        const auto first = __builtin_reduce_max(std::bit_cast<Lanes>(ids == id) & Lanes{4, 3, 2, 1});
        if (first != 0) return i + 4 - first;
    }
#else
    const auto it = std::find(stream_ids_.begin() + 1, stream_ids_.end(), id);
    if (it != stream_ids_.end()) return static_cast<std::size_t>(it - stream_ids_.begin());
#endif
    return StreamCap;
}

void Connection::refresh_send_ready(std::size_t slot) noexcept {
    const auto bit = ReadyMask{1} << slot;
    const auto& stream = streams_[slot];
    if (stream.replied && stream.send_credit > 0) send_ready_ |= bit;
    else send_ready_ &= ~bit;
}

void Connection::release(std::size_t slot) noexcept {
    if (slot >= StreamCap || stream_ids_[slot] == 0) return;
    send_ready_ &= ~(ReadyMask{1} << slot);
    auto& stream = streams_[slot];
    buffered_ -= stream.received;
    if (stream.response) owned_response_bytes_ -= owned_response_cost(*stream.response);
    stream_ids_[slot] = 0;
    --active_streams_;
    // Release buffers and RAII-close any sendfile descriptor immediately.
    stream = Stream{};
}

void Connection::note_stream_completed() noexcept {
    if (rapid_reset_score_ > 0) --rapid_reset_score_;
    if (control_flood_score_ > 0) control_flood_score_ -= std::min<std::uint32_t>(control_flood_score_, 4);
}

bool Connection::charge_control_flood(const Sink& sink, std::uint32_t cost) {
    control_flood_score_ += cost;
    if (control_flood_score_ > MaxControlFloodScore) {
        return connection_error(sink, Calm);
    }
    return true;
}

bool Connection::has_receiving_stream() const noexcept {
    if (active_streams_ == 0) return false;
    for (std::size_t i = 0; i < streams_.size(); ++i) {
        if (stream_ids_[i] != 0 && !streams_[i].dispatched) return true;
    }
    return false;
}

bool Connection::has_stalled_response() const noexcept {
    if (active_streams_ == 0) return false;
    for (std::size_t i = 0; i < streams_.size(); ++i) {
        if (stream_ids_[i] != 0 && streams_[i].replied && streams_[i].next_pace_ns == 0) return true;
    }
    return false;
}

bool Connection::has_ready_data_now(std::int64_t now_ns) const noexcept {
    if (stopped_ || send_ready_ == 0 || send_credit_ <= 0) return false;
    ReadyMask ready = send_ready_;
    while (ready != 0) {
        const auto slot = static_cast<std::size_t>(std::countr_zero(ready));
        ready &= ready - ReadyMask{1};
        const auto& stream = streams_[slot];
        if (!stream.file.valid()) return true;
        const bool paced = (stream.file_burst_bytes > 0 && stream.file_pace_bytes_per_sec > 0 &&
                            stream.sent >= stream.file_burst_bytes);
        if (!paced || now_ns <= 0 || stream.next_pace_ns <= now_ns) return true;
    }
    return false;
}

std::int64_t Connection::earliest_pace_ns() const noexcept {
    if (active_streams_ == 0) return 0;
    std::int64_t earliest = 0;
    for (std::size_t i = 0; i < streams_.size(); ++i) {
        if (stream_ids_[i] == 0) continue;
        const auto due = streams_[i].next_pace_ns;
        if (due > 0 && (earliest == 0 || due < earliest)) earliest = due;
    }
    return earliest;
}

bool Connection::connection_error(const Sink& sink, std::uint32_t code) {
    const auto last = be32(local_going_away_ ? goaway_last_stream_ : last_stream_);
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
    if (const auto slot = find_slot(id); slot < StreamCap) release(slot);
    return emit(sink, Reset, 0, id, be32(code));
}

bool Connection::emit_header_block(std::uint32_t id, bool end_stream, const Sink& sink) {
    const auto cap = ingress_.peer_settings().max_frame_payload;
    std::size_t pos = 0;
    while (pos < encoded_.size()) {
        const auto length = std::min<std::size_t>(cap, encoded_.size() - pos);
        const bool last = pos + length == encoded_.size();
        const std::uint8_t flags = (last ? EndHeaders : 0) | (pos == 0 && end_stream ? End : 0);
        if (!emit(sink, pos == 0 ? Headers : Continuation, flags, id,
                  std::span(encoded_).subspan(pos, length))) {
            return false;
        }
        pos += length;
    }
    return true;
}

bool Connection::emit_413_and_reject(std::uint32_t id, bool end_stream, const Sink& sink) {
    hpack::ResponseEncoder encoder(encoded_);
    if (!encoder.begin(413) ||
        !encoder.append("content-length", "0") ||
        !encoder.append("cache-control", "no-store") ||
        !encoder.append_static_security_headers() ||
        encoder.header_list_bytes() > ingress_.peer_settings().max_header_list_size) {
        return stream_error(sink, id, Calm);
    }
    if (!emit_header_block(id, true, sink)) return false;
    if (!end_stream && !emit(sink, Reset, 0, id, be32(NoError))) return false;
    return true;
}

bool Connection::finish(std::size_t slot, const Sink& sink, const Dispatch& dispatch) {
    auto& stream = streams_[slot];
    const auto id = stream_ids_[slot];
    if (stream.length && *stream.length != stream.request.body.size()) {
        return stream_error(sink, id, Protocol);
    }
    stream.method = stream.request.method;
    stream.dispatched = true;
    auto response = dispatch(id, stream.request);
    if (!response) return true;
    // Inline dispatch kept stream.request intact, including trace_id and is_https.
    const ResponseMeta meta{stream.request.trace_id, stream.request.is_https};
    return respond(slot, std::move(*response), sink, meta);
}

bool Connection::complete(std::uint32_t id, http::Response response, const Sink& sink, ResponseMeta meta) {
    const auto slot = find_slot(id);
    if (slot >= StreamCap || !streams_[slot].dispatched || streams_[slot].replied || stopped_) {
        if (response.sendfile_fd >= 0) sys::close_fd(response.sendfile_fd);
        // A late completion cannot reopen a cancelled stream.
        return true;
    }
    return respond(slot, std::move(response), sink, meta);
}

bool Connection::respond(std::size_t slot, http::Response response, const Sink& sink, ResponseMeta meta) {
    auto close_resp_fd = [&response]() noexcept {
        if (response.sendfile_fd >= 0) {
            sys::close_fd(response.sendfile_fd);
            response.sendfile_fd = -1;
        }
    };
    const auto id = stream_ids_[slot];
    if (response.worker_lane != http::WorkerLane::None || response.is_deferred() || response.status < 200) {
        close_resp_fd();
        return stream_error(sink, id, Internal);
    }

    auto& stream = streams_[slot];
    const bool is_file = response.sendfile_fd >= 0;
    const std::size_t size = is_file ? response.sendfile_length : body(response).size();
    const bool no_content = response.status == 204 || response.status == 304;
    const bool end = no_content || stream.method == http::Method::Head || size == 0;
    const std::size_t owned_cost = (end || is_file) ? 0 : owned_response_cost(response);

    if (owned_cost > 0) {
        // Allow a single large owned response (e.g. bulk export ZIP up to BulkExportSendBudgetBytes)
        // when no other owned responses are buffered; cap concurrent owned buffering at BufferedBodyCap.
        const bool exceeds_single = owned_cost > http::BulkExportSendBudgetBytes;
        const bool exceeds_multi = owned_response_bytes_ != 0 &&
            (owned_response_bytes_ >= BufferedBodyCap || owned_cost > BufferedBodyCap - owned_response_bytes_);
        if (exceeds_single || exceeds_multi) {
            close_resp_fd();
            return stream_error(sink, id, Calm);
        }
    }

    hpack::ResponseEncoder encoder(encoded_);
    if (!encoder.begin(response.status)) {
        close_resp_fd();
        return stream_error(sink, id, Internal);
    }
    if (!no_content) {
        if (!response.content_type.empty() && !encoder.append("content-type", response.content_type)) {
            close_resp_fd();
            return stream_error(sink, id, Internal);
        }
        char digits[32];
        const auto [last, ec] = std::to_chars(digits, digits + sizeof(digits), size);
        if (ec != std::errc{} || !encoder.append("content-length", std::string_view(digits, last))) {
            close_resp_fd();
            return stream_error(sink, id, Internal);
        }
    }

    bool has_trace = false;
    bool ov_nosniff = false, ov_xfo = false, ov_ref = false, ov_perm = false, ov_csp = false, ov_hsts = false;
    for (const auto& h : response.headers) {
        if (is_hop_by_hop_or_managed_response_header(h.name)) continue;
        if (response.use_static_security_headers) {
            const std::size_t hlen = h.name.size();
            switch (hlen) {
                case 15:
                    if (http::ascii_iequals(h.name, "X-Frame-Options")) ov_xfo = true;
                    else if (http::ascii_iequals(h.name, "Referrer-Policy")) ov_ref = true;
                    else if (http::ascii_iequals(h.name, wire::headers::TraceId)) has_trace = true;
                    break;
                case 18:
                    if (http::ascii_iequals(h.name, "Permissions-Policy")) ov_perm = true;
                    break;
                case 22:
                    if (http::ascii_iequals(h.name, "X-Content-Type-Options")) ov_nosniff = true;
                    break;
                case 23:
                    if (http::ascii_iequals(h.name, "Content-Security-Policy")) ov_csp = true;
                    break;
                case 25:
                    if (http::ascii_iequals(h.name, "Strict-Transport-Security")) ov_hsts = true;
                    break;
                default:
                    if (hlen == wire::headers::TraceId.size() && http::ascii_iequals(h.name, wire::headers::TraceId)) {
                        has_trace = true;
                    }
                    break;
            }
        }
        if (!encoder.append(h.name, h.value)) {
            close_resp_fd();
            return stream_error(sink, id, Internal);
        }
    }

    if (response.use_static_security_headers) {
        if (!has_trace && !meta.trace_id.empty() && !encoder.append(wire::headers::TraceId, meta.trace_id)) {
            close_resp_fd();
            return stream_error(sink, id, Internal);
        }
        if (!ov_nosniff && !ov_xfo && !ov_ref && !ov_perm && !ov_csp) {
            if (!encoder.append_static_security_headers()) {
                close_resp_fd();
                return stream_error(sink, id, Internal);
            }
        } else {
            if ((!ov_nosniff && !encoder.append("x-content-type-options", "nosniff")) ||
                (!ov_xfo && !encoder.append("x-frame-options", "DENY")) ||
                (!ov_ref && !encoder.append("referrer-policy", "same-origin")) ||
                (!ov_perm && !encoder.append("permissions-policy", "camera=(), microphone=(), geolocation=()")) ||
                (!ov_csp && !encoder.append("content-security-policy", http::kStaticCspHeader))) {
                close_resp_fd();
                return stream_error(sink, id, Internal);
            }
        }
        if (meta.is_https && !ov_hsts &&
            !encoder.append("strict-transport-security", http::kStaticHstsHeader)) {
            close_resp_fd();
            return stream_error(sink, id, Internal);
        }
    }

    if (encoder.header_list_bytes() > ingress_.peer_settings().max_header_list_size) {
        close_resp_fd();
        return stream_error(sink, id, Internal);
    }

    if (!emit_header_block(id, end, sink)) {
        close_resp_fd();
        return false;
    }

    if (end) {
        close_resp_fd();
        note_stream_completed();
        release(slot);
    } else if (is_file) {
        buffered_ -= stream.received;
        stream.received = 0;
        stream.request = {};
        stream.file = sys::FileFd(std::exchange(response.sendfile_fd, -1));
        stream.file_offset = response.sendfile_offset;
        stream.file_length = response.sendfile_length;
        stream.file_burst_bytes = response.sendfile_burst_bytes;
        stream.file_pace_bytes_per_sec = response.sendfile_pace_bytes_per_sec;
        stream.file_still_valid = std::move(response.sendfile_still_valid);
        stream.next_pace_ns = 0;
        stream.replied = true;
        refresh_send_ready(slot);
    } else {
        owned_response_bytes_ += owned_cost;
        buffered_ -= stream.received;
        stream.received = 0;
        stream.request = {};
        stream.response = std::make_shared<http::Response>(std::move(response));
        stream.replied = true;
        refresh_send_ready(slot);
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
        case IngressEvent::Pending: return true;
        case IngressEvent::SettingsAck:
        case IngressEvent::PingAck: return charge_control_flood(sink, 1);
        case IngressEvent::Ping:
            if (!charge_control_flood(sink, 2)) return false;
            return emit(sink, Ping, End, 0, frame.payload);
        case IngressEvent::PeerSettings: {
            if (!charge_control_flood(sink, 1)) return false;
            const auto next = ingress_.peer_settings().initial_window_size;
            const auto change = static_cast<std::int64_t>(next) - initial_credit_;
            for (std::size_t i = 0; i < streams_.size(); ++i) {
                if (stream_ids_[i] == 0) continue;
                auto& stream = streams_[i];
                if (stream.send_credit + change > MaxStreamId) return connection_error(sink, Flow);
                stream.send_credit += change;
                refresh_send_ready(i);
            }
            initial_credit_ = next;
            return emit(sink, Settings, End, 0);
        }
        case IngressEvent::HeaderBlock: {
            if ((header.stream_id & 1u) == 0) return connection_error(sink, Protocol);
            if (decoder_.decode(header.compressed, headers_) != hpack::DecodeStatus::Ok) {
                return connection_error(sink, Compression);
            }
            if (header.stream_id <= last_stream_) {
                const auto existing = find_slot(header.stream_id);
                if (existing < StreamCap) {
                    if (streams_[existing].dispatched) {
                        // RFC 9113 §5.1: HEADERS on half-closed (remote) stream.
                        return stream_error(sink, header.stream_id, Closed);
                    }
                    // RFC 9113 §8.1: Trailing HEADERS on an open stream MUST end the stream
                    // and MUST NOT contain pseudo-headers or connection-specific fields.
                    if (!header.end_stream || !is_valid_trailer_block(headers_)) {
                        return stream_error(sink, header.stream_id, Protocol);
                    }
                    return finish(existing, sink, dispatch);
                }
                // RFC 9113 §5.1.1: HEADERS on a closed or skipped lower stream ID.
                return connection_error(sink, Protocol);
            }
            if (local_going_away_ || peer_going_away_) {
                return stream_error(sink, header.stream_id, Refused);
            }
            last_stream_ = header.stream_id;
            const auto slot = find_slot(0);
            if (slot >= StreamCap) return stream_error(sink, last_stream_, Refused);
            if (slot >= streams_.size()) streams_.resize(slot + 1);
            auto& stream = streams_[slot];
            stream = Stream{};
            const auto status = http::prepare_h2c_request(headers_, header.end_stream, stream.request, stream.length);
            if (status == http::H2RequestStatus::BodyTooLarge) {
                stream = Stream{};
                return emit_413_and_reject(last_stream_, header.end_stream, sink);
            }
            if (status != http::H2RequestStatus::Ok) {
                stream = Stream{};
                return stream_error(sink, last_stream_, Protocol);
            }
            stream_ids_[slot] = last_stream_;
            ++active_streams_;
            stream.send_credit = initial_credit_;
            stream.recv_window = LocalStreamRecvWindow;
            stream.recv_consumed = 0;
            return !header.end_stream || finish(slot, sink, dispatch);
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
            if (increment < 1024 && !charge_control_flood(sink, 1)) return false;
            send_credit_ += increment;
            return true;
        }
        if (id > last_stream_ || (id & 1u) == 0) return connection_error(sink, Protocol);
        if (increment == 0) return stream_error(sink, id, Protocol);
        if (increment < 1024 && !charge_control_flood(sink, 1)) return false;
        if (const auto slot = find_slot(id); slot < StreamCap) {
            auto& stream = streams_[slot];
            if (stream.send_credit + increment > MaxStreamId) return stream_error(sink, id, Flow);
            stream.send_credit += increment;
            refresh_send_ready(slot);
        }
        return true;
    }
    if (frame.type == Reset) {
        if (frame.payload.size() != 4) return connection_error(sink, FrameSize);
        if (id == 0 || id > last_stream_ || (id & 1u) == 0) return connection_error(sink, Protocol);
        std::uint32_t reset_cost = 1;
        if (const auto slot = find_slot(id); slot < StreamCap) {
            reset_cost = streams_[slot].replied ? 1u : 2u;
            release(slot);
        }
        rapid_reset_score_ += reset_cost;
        if (rapid_reset_score_ > MaxRapidResetScore) {
            return connection_error(sink, Calm);
        }
        return true;
    }
    if (frame.type == Goaway) {
        if (id != 0) return connection_error(sink, Protocol);
        if (frame.payload.size() < 8) return connection_error(sink, FrameSize);
        peer_going_away_ = true;
        return true;
    }
    if (frame.type == Priority) {
        // RFC 9113 §6.3: PRIORITY is deprecated but malformed frames remain protocol errors.
        if (id == 0) return connection_error(sink, Protocol);
        if (frame.payload.size() != 5) return connection_error(sink, FrameSize);
        return charge_control_flood(sink, 1);
    }
    if (frame.type == Push) return connection_error(sink, Protocol);
    if (frame.type != Data) return charge_control_flood(sink, 1);
    if (id == 0 || id > last_stream_ || (id & 1u) == 0) return connection_error(sink, Protocol);

    auto payload = frame.payload;
    if (frame.flags & Padded) {
        if (payload.empty() || payload.front() >= payload.size()) return connection_error(sink, Protocol);
        const auto padding = payload.front();
        payload = payload.subspan(1, payload.size() - 1 - padding);
    }

    // RFC 9113 §6.9.1: Entire DATA frame payload (including padding) consumes flow-control window.
    const auto charge = static_cast<std::uint32_t>(frame.payload.size());
    if (charge > DefaultMaxFramePayload) return connection_error(sink, FrameSize);
    if (charge > conn_recv_window_) return connection_error(sink, Flow);
    conn_recv_window_ -= charge;
    conn_recv_consumed_ += charge;
    if (conn_recv_consumed_ >= LocalConnRecvWindow / 2) {
        const auto credit = conn_recv_consumed_;
        conn_recv_consumed_ = 0;
        conn_recv_window_ += credit;
        if (!emit(sink, Window, 0, 0, be32(credit))) return false;
    }

    const auto slot = find_slot(id);
    if (slot >= StreamCap || streams_[slot].dispatched) return stream_error(sink, id, Closed);
    auto& stream = streams_[slot];
    if (charge > stream.recv_window) return stream_error(sink, id, Flow);
    stream.recv_window -= charge;
    stream.recv_consumed += charge;

    if (payload.empty() && (frame.flags & End) == 0) {
        if (!charge_control_flood(sink, 2)) return false;
    }
    if (payload.size() > MaxRequestBodyCap - buffered_) return stream_error(sink, id, Calm);
    if (!payload.empty()) {
        stream.request.body.insert(stream.request.body.end(), payload.begin(), payload.end());
        buffered_ += payload.size();
        stream.received += payload.size();
    }
    if (stream.length && stream.request.body.size() > *stream.length) return stream_error(sink, id, Protocol);
    if (frame.flags & End) return finish(slot, sink, dispatch);
    if (stream.recv_consumed >= LocalStreamRecvWindow / 2) {
        const auto credit = stream.recv_consumed;
        stream.recv_consumed = 0;
        stream.recv_window += credit;
        if (!emit(sink, Window, 0, id, be32(credit))) return false;
    }
    return true;
}

std::optional<std::size_t> Connection::pump(const Sink& sink, std::int64_t now_ns, std::size_t max_frames) {
    if (!begun_ || stopped_) return std::nullopt;
    if (max_frames == 0 || send_ready_ == 0 || send_credit_ <= 0) return 0;
    // A sweep-local credit counter improves dense ARM64 runs. Keep the
    // existing accounting path on other targets.
#if defined(__aarch64__) || defined(_M_ARM64)
    constexpr bool local_credit = true;
#else
    constexpr bool local_credit = false;
#endif
    auto remaining_credit = send_credit_;
    auto& credit = local_credit ? remaining_credit : send_credit_;
    const auto start = cursor_;
    // Snapshot the eligible slots in cyclic order. Each gets at most one
    // frame in this sweep; idle and flow-controlled slots are never touched.
    auto ready = std::rotr(send_ready_, static_cast<int>(start));
    std::size_t advanced = 0;
    std::size_t emitted_frames = 0;
    std::array<std::uint8_t, DefaultMaxFramePayload> file_chunk;

    while (ready != 0 && emitted_frames < max_frames && (local_credit || credit > 0)) {
        const auto slot = (start + static_cast<unsigned>(std::countr_zero(ready))) % StreamCap;
        ready &= ready - ReadyMask{1};
        auto& stream = streams_[slot];
        constexpr std::size_t cap = DefaultMaxFramePayload;

        if (stream.file.valid()) {
            const bool paced = (stream.file_burst_bytes > 0 && stream.file_pace_bytes_per_sec > 0 &&
                                stream.sent >= stream.file_burst_bytes);
            if (paced && now_ns > 0 && stream.next_pace_ns > now_ns) {
                continue;
            }
            if (stream.file_still_valid && !stream.file_still_valid()) {
                // Media publication or lease revoked mid-stream -> cancel this stream cleanly.
                if (!stream_error(sink, stream_ids_[slot], Cancel)) {
                    cursor_ = static_cast<unsigned>((slot + 1) % StreamCap);
                    if constexpr (local_credit) send_credit_ = credit;
                    return std::nullopt;
                }
                ++emitted_frames;
                continue;
            }
            const std::size_t remaining = stream.file_length - stream.sent;
            std::size_t limit = std::min({remaining, cap,
                                          static_cast<std::size_t>(credit),
                                          static_cast<std::size_t>(stream.send_credit)});
            if (stream.file_burst_bytes > 0 && stream.sent < stream.file_burst_bytes) {
                limit = std::min(limit, stream.file_burst_bytes - stream.sent);
            }
            std::size_t got = 0;
            try {
                got = stream.file.pread_exact(std::span(file_chunk).first(limit), stream.file_offset + stream.sent);
            } catch (...) {
                got = 0;
            }
            if (got != limit) {
                if (!stream_error(sink, stream_ids_[slot], Internal)) {
                    cursor_ = static_cast<unsigned>((slot + 1) % StreamCap);
                    if constexpr (local_credit) send_credit_ = credit;
                    return std::nullopt;
                }
                ++emitted_frames;
                continue;
            }
            const bool last = (limit == remaining);
            if (!emit(sink, Data, last ? End : 0, stream_ids_[slot],
                      std::span(file_chunk).first(limit))) {
                cursor_ = static_cast<unsigned>((slot + 1) % StreamCap);
                if constexpr (local_credit) send_credit_ = credit;
                return std::nullopt;
            }
            stream.sent += limit;
            credit -= static_cast<std::int64_t>(limit);
            stream.send_credit -= static_cast<std::int64_t>(limit);
            advanced += limit;
            ++emitted_frames;
            if (last) {
                note_stream_completed();
                release(slot);
            } else {
                if (stream.send_credit == 0) send_ready_ &= ~(ReadyMask{1} << slot);
                if (paced && now_ns > 0) {
                    const std::int64_t delay_ns =
                        (static_cast<std::int64_t>(limit) * 1'000'000'000LL) /
                        static_cast<std::int64_t>(stream.file_pace_bytes_per_sec);
                    stream.next_pace_ns = now_ns + std::max<std::int64_t>(delay_ns, 1'000'000LL);
                } else {
                    stream.next_pace_ns = 0;
                }
            }
        } else {
            const auto remaining = body(*stream.response).subspan(stream.sent);
            const auto n = std::min({remaining.size(), cap,
                                     static_cast<std::size_t>(credit),
                                     static_cast<std::size_t>(stream.send_credit)});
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
            ++emitted_frames;
            if (last) {
                note_stream_completed();
                release(slot);
            } else if (stream.send_credit == 0) {
                send_ready_ &= ~(ReadyMask{1} << slot);
            }
        }

        if (credit == 0 || emitted_frames == max_frames) {
            cursor_ = static_cast<unsigned>((slot + 1) % StreamCap);
            if constexpr (local_credit) break;
        }
    }
    if constexpr (local_credit) send_credit_ = credit;
    return advanced;
}

} // namespace fsus::http2
