module;

#if defined(__x86_64__) || defined(_M_X64)
#include <emmintrin.h>
#endif

module fsus.http2.connection;

import std;
import fsus.types;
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
constexpr std::int64_t PressureSettingsCooldownNs = 2'000'000'000LL; // 2s hysteresis cooldown
constexpr std::int64_t FileReadRetryNs = 5'000'000LL;
constexpr std::int64_t BdpProbeMinIntervalNs = 100'000'000LL;        // >= 100ms between probes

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

bool emit(Connection::SinkRef sink, std::uint8_t type, std::uint8_t flags, std::uint32_t stream,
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

// Static sentinel Response whose shared_body is non-empty so OutputQueue::push
// treats aliased lifetime_guard pins as charge==0 (zero owners_ hash-map ops, zero heap alloc!).
const http::Response& shared_pin_sentinel() noexcept {
    static constexpr std::uint8_t kSentinelByte = 0;
    static const http::Response kSentinel = [] {
        http::Response r;
        r.shared_body = std::span<const std::uint8_t>(&kSentinelByte, 1);
        return r;
    }();
    return kSentinel;
}

[[nodiscard]] Connection::Owner make_zero_alloc_pin(std::shared_ptr<const void> guard) noexcept {
    return Connection::Owner(std::move(guard), &shared_pin_sentinel());
}

[[nodiscard]] std::uint8_t hpack_static_idx_for_fast_header(http::Response::FastHeaderId id) noexcept {
    using Id = http::Response::FastHeaderId;
    switch (id) {
        case Id::CacheControl: return 24;
        case Id::ContentEncoding: return 26;
        case Id::ContentLanguage: return 27;
        case Id::ETag: return 34;
        case Id::Location: return 46;
        case Id::RetryAfter: return 53;
        case Id::Vary: return 59;
        default: return 0;
    }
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

Connection::Connection(Config cfg) noexcept
    : max_streams_ceiling_(std::clamp<std::uint32_t>(cfg.max_concurrent_streams, 4, static_cast<std::uint32_t>(StreamCap))),
      advertised_max_streams_(max_streams_ceiling_),
      acked_max_streams_(max_streams_ceiling_),
      pressure_(cfg.initial_pressure),
      adaptive_bdp_(cfg.adaptive_bdp),
      is_tls_(cfg.is_tls),
      inline_single_frame_data_(cfg.inline_single_frame_data),
      alt_svc_header_(std::move(cfg.alt_svc_header)) {
    advertised_max_streams_ = target_streams_for(pressure_);
    acked_max_streams_ = advertised_max_streams_;
    if (!alt_svc_header_.empty()) {
        try { alt_svc_wire_ = hpack::ResponseEncoder::preencode_known_lower("alt-svc", alt_svc_header_); } catch (...) {}
    }
}

void Connection::reset_for_reuse(Config cfg) noexcept {
    stream_ids_.fill(0);
    for (auto& st : streams_) {
        st.reset_for_reuse();
        st.request.headers.clear();
    }
    ingress_.reset();
    decoder_.reset();
    outbound_csp_ = {};
    headers_.clear();
    if (encoded_.capacity() > 64 * 1024) std::vector<std::uint8_t>{}.swap(encoded_);
    else encoded_.clear();
    pending_local_settings_.clear();

    max_streams_ceiling_ = std::clamp<std::uint32_t>(cfg.max_concurrent_streams, 4, static_cast<std::uint32_t>(StreamCap));
    pressure_ = cfg.initial_pressure;
    advertised_max_streams_ = target_streams_for(pressure_);
    acked_max_streams_ = advertised_max_streams_;
    local_initial_recv_window_ = LocalStreamRecvWindow;
    target_stream_window_ = LocalStreamRecvWindow;
    target_conn_window_ = LocalConnRecvWindow;
    adaptive_bdp_ = cfg.adaptive_bdp;
    is_tls_ = cfg.is_tls;
    inline_single_frame_data_ = cfg.inline_single_frame_data;
    if (alt_svc_header_ != cfg.alt_svc_header) {
        alt_svc_header_ = std::move(cfg.alt_svc_header);
        alt_svc_wire_ = {};
        if (!alt_svc_header_.empty()) {
            try { alt_svc_wire_ = hpack::ResponseEncoder::preencode_known_lower("alt-svc", alt_svc_header_); } catch (...) {}
        }
    }

    ping_probe_in_flight_ = false;
    ping_probe_payload_.fill(0);
    ping_probe_seq_ = 0;
    probe_sent_ns_ = 0;
    srtt_ns_ = 0;
    last_bdp_adjust_ns_ = 0;
    last_pressure_settings_ns_ = 0;
    total_recv_data_bytes_ = 0;
    probe_recv_bytes_start_ = 0;
    bdp_window_grows_ = 0;

    last_stream_ = 0;
    goaway_last_stream_ = 0;
    initial_credit_ = 65'535;
    send_credit_ = 65'535;
    conn_recv_window_ = 65'535;
    conn_recv_consumed_ = 0;
    buffered_ = 0;
    owned_response_bytes_ = 0;
    active_streams_ = 0;
    active_mask_ = 0;
    receiving_mask_ = 0;
    replied_mask_ = 0;
    send_ready_ = 0;
    file_retry_ns_ = 0;
    cursor_ = 0;
    rapid_reset_score_ = 0;
    control_flood_score_ = 0;
    begun_ = false;
    stopped_ = false;
    local_going_away_ = false;
    peer_going_away_ = false;
}

std::uint32_t Connection::target_streams_for(http::ServerPressureLevel level) const noexcept {
    switch (level) {
        case http::ServerPressureLevel::Normal: return max_streams_ceiling_;
        case http::ServerPressureLevel::Elevated: return std::max<std::uint32_t>(4, max_streams_ceiling_ / 2);
        case http::ServerPressureLevel::High: return std::max<std::uint32_t>(4, max_streams_ceiling_ / 4);
    }
    return max_streams_ceiling_;
}

std::uint32_t Connection::effective_max_streams() const noexcept {
    std::uint32_t limit = std::max(advertised_max_streams_, acked_max_streams_);
    for (const auto& pending : pending_local_settings_) {
        limit = std::max(limit, pending.max_streams);
    }
    return std::min<std::uint32_t>(limit, static_cast<std::uint32_t>(StreamCap));
}

bool Connection::begin(SinkRef sink) {
    if (begun_ || stopped_) return false;
    advertised_max_streams_ = target_streams_for(pressure_);
    acked_max_streams_ = advertised_max_streams_;
    local_initial_recv_window_ = LocalStreamRecvWindow;
    target_stream_window_ = LocalStreamRecvWindow;
    target_conn_window_ = LocalConnRecvWindow;

    std::array<std::uint8_t, 24> entries{};
    put_setting(entries.data() + 0, 3, advertised_max_streams_);
    put_setting(entries.data() + 6, 4, local_initial_recv_window_);
    put_setting(entries.data() + 12, 5, DefaultMaxFramePayload);
    put_setting(entries.data() + 18, 6, static_cast<std::uint32_t>(hpack::MaxHeaderListBytes));
    if (!emit(sink, Settings, 0, 0, entries)) {
        stopped_ = true;
        return false;
    }
    pending_local_settings_.push_back(PendingLocalSettings{advertised_max_streams_, local_initial_recv_window_});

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

bool Connection::apply_pressure(http::ServerPressureLevel level, SinkRef sink,
                                std::int64_t now_ns, bool* emitted_settings) {
    if (emitted_settings) *emitted_settings = false;
    if (!begun_ || stopped_ || local_going_away_) return !stopped_;

    const auto prev_pressure = pressure_;
    pressure_ = level;

    const std::uint32_t desired_streams = target_streams_for(level);
    const bool tightening = desired_streams < advertised_max_streams_;
    const bool shrink_window = (level == http::ServerPressureLevel::High && target_stream_window_ > LocalStreamRecvWindow);

    if (desired_streams == advertised_max_streams_ && !shrink_window) return true;
    // Allow immediate tightening when entering Elevated/High pressure; rate-limit recovery/chatter.
    if (!tightening && !shrink_window && now_ns > 0 && last_pressure_settings_ns_ > 0 &&
        (now_ns - last_pressure_settings_ns_) < PressureSettingsCooldownNs) {
        pressure_ = prev_pressure;
        return true;
    }
    if (pending_local_settings_.size() >= 8) return true;

    std::array<std::uint8_t, 12> entries{};
    std::size_t len = 0;
    if (desired_streams != advertised_max_streams_) {
        put_setting(entries.data() + len, 3, desired_streams);
        len += 6;
    }
    std::uint32_t next_win = local_initial_recv_window_;
    if (shrink_window) {
        target_stream_window_ = LocalStreamRecvWindow;
        target_conn_window_ = LocalConnRecvWindow;
        next_win = LocalStreamRecvWindow;
        if (next_win != local_initial_recv_window_) {
            put_setting(entries.data() + len, 4, next_win);
            len += 6;
        }
    }
    if (len == 0) return true;

    if (!emit(sink, Settings, 0, 0, std::span(entries).first(len))) {
        stopped_ = true;
        return false;
    }
    advertised_max_streams_ = desired_streams;
    local_initial_recv_window_ = next_win;
    pending_local_settings_.push_back(PendingLocalSettings{advertised_max_streams_, local_initial_recv_window_});
    if (now_ns > 0) last_pressure_settings_ns_ = now_ns;
    if (emitted_settings) *emitted_settings = true;
    return true;
}

bool Connection::goaway(SinkRef sink, std::uint32_t code) {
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
    if (id == 0) {
        const ReadyMask free_bits = ~active_mask_;
        return free_bits == 0 ? StreamCap : static_cast<std::size_t>(std::countr_zero(free_bits));
    }
    if (active_streams_ == 0) return StreamCap;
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
    const auto mask = ~(ReadyMask{1} << slot);
    active_mask_ &= mask;
    receiving_mask_ &= mask;
    replied_mask_ &= mask;
    send_ready_ &= mask;
    auto& stream = streams_[slot];
    buffered_ -= stream.received;
    owned_response_bytes_ -= stream.owned_cost;
    stream_ids_[slot] = 0;
    --active_streams_;
    stream.reset_for_reuse();
}

void Connection::note_stream_completed() noexcept {
    if (rapid_reset_score_ > 0) --rapid_reset_score_;
    if (control_flood_score_ > 0) control_flood_score_ -= std::min<std::uint32_t>(control_flood_score_, 4);
}

bool Connection::charge_control_flood(SinkRef sink, std::uint32_t cost) {
    control_flood_score_ += cost;
    if (control_flood_score_ > MaxControlFloodScore) {
        return connection_error(sink, Calm);
    }
    return true;
}

bool Connection::maybe_launch_bdp_probe(SinkRef sink, std::int64_t now_ns) {
    if (!adaptive_bdp_ || now_ns <= 0 || ping_probe_in_flight_ || local_going_away_ || stopped_ ||
        pressure_ != http::ServerPressureLevel::Normal ||
        target_stream_window_ >= MaxStreamRecvWindow ||
        buffered_ > MaxRequestBodyCap / 2) {
        return true;
    }
    const std::int64_t cooldown = std::max<std::int64_t>(BdpProbeMinIntervalNs, srtt_ns_ * 2);
    if (last_bdp_adjust_ns_ > 0 && (now_ns - last_bdp_adjust_ns_) < cooldown) return true;

    const std::uint32_t seq = ++ping_probe_seq_;
    // Tag probe payload with "FSUS" + monotonic big-endian sequence so it never collides with peer PINGs.
    ping_probe_payload_ = {
        'F', 'S', 'U', 'S',
        static_cast<std::uint8_t>(seq >> 24),
        static_cast<std::uint8_t>(seq >> 16),
        static_cast<std::uint8_t>(seq >> 8),
        static_cast<std::uint8_t>(seq),
    };
    if (!emit(sink, Ping, 0, 0, ping_probe_payload_)) return false;
    ping_probe_in_flight_ = true;
    probe_sent_ns_ = now_ns;
    probe_recv_bytes_start_ = total_recv_data_bytes_;
    return true;
}

bool Connection::grow_recv_windows(std::uint32_t next_stream_win, SinkRef sink) {
    next_stream_win = std::clamp(next_stream_win, LocalStreamRecvWindow, MaxStreamRecvWindow);
    if (next_stream_win <= target_stream_window_) return true;
    if (pending_local_settings_.size() >= 8) return true;

    const std::uint32_t stream_delta = next_stream_win - target_stream_window_;
    const std::uint32_t next_conn_win = std::clamp(
        std::max<std::uint32_t>(next_stream_win * 2u, LocalConnRecvWindow),
        LocalConnRecvWindow, MaxConnRecvWindow);
    const std::uint32_t conn_delta = next_conn_win > target_conn_window_ ? (next_conn_win - target_conn_window_) : 0;
    if (conn_delta > 0 && conn_recv_window_ > MaxStreamId - conn_delta) return true;

    // RFC 9113 §6.9.2: Increasing SETTINGS_INITIAL_WINDOW_SIZE grants +stream_delta
    // to all currently open streams and sets the new baseline for future streams.
    std::array<std::uint8_t, 6> entry{};
    put_setting(entry.data(), 4, next_stream_win);
    if (!emit(sink, Settings, 0, 0, entry)) return false;

    if (conn_delta > 0) {
        if (!emit(sink, Window, 0, 0, be32(conn_delta))) return false;
        conn_recv_window_ += conn_delta;
    }

    for (ReadyMask rm = receiving_mask_; rm != 0; rm &= rm - ReadyMask{1}) {
        const auto i = static_cast<std::size_t>(std::countr_zero(rm));
        const std::uint32_t room = MaxStreamId - streams_[i].recv_window;
        streams_[i].recv_window += std::min(stream_delta, room);
    }
    target_stream_window_ = next_stream_win;
    target_conn_window_ = next_conn_win;
    local_initial_recv_window_ = next_stream_win;
    pending_local_settings_.push_back(PendingLocalSettings{advertised_max_streams_, local_initial_recv_window_});
    ++bdp_window_grows_;
    return true;
}

bool Connection::handle_bdp_ping_ack(SinkRef sink, std::int64_t now_ns) {
    ping_probe_in_flight_ = false;
    if (!adaptive_bdp_ || now_ns <= probe_sent_ns_) return true;
    const std::int64_t rtt = std::clamp<std::int64_t>(now_ns - probe_sent_ns_, 100'000LL, 5'000'000'000LL);
    srtt_ns_ = (srtt_ns_ == 0) ? rtt : ((srtt_ns_ * 7 + rtt) / 8);
    last_bdp_adjust_ns_ = now_ns;

    if (pressure_ != http::ServerPressureLevel::Normal || buffered_ > MaxRequestBodyCap / 2) return true;
    const std::uint64_t bytes_in_rtt = total_recv_data_bytes_ - probe_recv_bytes_start_;
    // Grow window only when inbound transfer actively utilized >= half of the current stream window in 1 RTT.
    if (bytes_in_rtt < target_stream_window_ / 2) return true;

    const std::uint64_t target_bdp = std::min<std::uint64_t>(bytes_in_rtt * 2, MaxStreamRecvWindow);
    const std::uint32_t capped_step = std::min<std::uint32_t>(
        target_stream_window_ * 2u,
        static_cast<std::uint32_t>(std::max<std::uint64_t>(target_bdp, target_stream_window_)));
    // Round up to a clean 64 KiB boundary, capped at MaxStreamRecvWindow (4 MiB).
    constexpr std::uint32_t gran = 64 * 1024;
    const std::uint32_t aligned = std::min<std::uint32_t>(
        MaxStreamRecvWindow, ((capped_step + gran - 1) / gran) * gran);
    if (aligned > target_stream_window_) {
        return grow_recv_windows(aligned, sink);
    }
    return true;
}

std::size_t Connection::recommended_data_frame_cap() const noexcept {
    const std::size_t peer_max = ingress_.peer_settings().max_frame_payload;
    const int ready_count = std::popcount(send_ready_);
    if (ready_count <= 1) {
        // Single active stream: coalesce up to 64 KiB if the peer advertised larger frames.
        return std::min<std::size_t>(peer_max, MaxAdaptiveDataFrame);
    }
    if (ready_count >= 24) {
        return std::min<std::size_t>(peer_max, 4096);
    }
    if (ready_count >= 9) {
        return std::min<std::size_t>(peer_max, 8192);
    }
    return std::min<std::size_t>(peer_max, DefaultMaxFramePayload);
}

bool Connection::has_receiving_stream() const noexcept {
    return receiving_mask_ != 0;
}

bool Connection::has_stalled_response(std::int64_t now_ns) const noexcept {
    for (ReadyMask rm = replied_mask_; rm != 0; rm &= rm - ReadyMask{1}) {
        const auto i = static_cast<std::size_t>(std::countr_zero(rm));
        const auto& stream = streams_[i];
        if (!stream.file || stream.file->next_pace_ns <= now_ns) return true;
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
        if (!stream.file) return true;
        const auto& file = *stream.file;
        if ((!file.read && file_retry_ns_ <= now_ns) ||
            (file.read_ready && file.next_pace_ns <= now_ns)) return true;
    }
    return false;
}

std::int64_t Connection::next_send_wake_ns(std::int64_t now_ns) const noexcept {
    if (send_credit_ <= 0) return 0;
    std::int64_t earliest = 0;
    ReadyMask ready = send_ready_;
    while (ready != 0) {
        const auto slot = static_cast<std::size_t>(std::countr_zero(ready));
        ready &= ready - ReadyMask{1};
        const auto& file = streams_[slot].file;
        if (!file || (file->read && !file->read_ready)) continue;
        const auto due = file->read ? file->next_pace_ns : file_retry_ns_;
        if (due > now_ns && (earliest == 0 || due < earliest)) earliest = due;
    }
    return earliest;
}

bool Connection::connection_error(SinkRef sink, std::uint32_t code) {
    const auto last = be32(local_going_away_ ? goaway_last_stream_ : last_stream_);
    const auto reason = be32(code);
    std::array<std::uint8_t, 8> payload{};
    std::copy(last.begin(), last.end(), payload.begin());
    std::copy(reason.begin(), reason.end(), payload.begin() + 4);
    (void)emit(sink, Goaway, 0, 0, payload);
    stopped_ = true;
    return false;
}

void Connection::reject_frame_size(SinkRef sink) {
    (void)connection_error(sink, FrameSize);
}

bool Connection::stream_error(SinkRef sink, std::uint32_t id, std::uint32_t code) {
    if (const auto slot = find_slot(id); slot < StreamCap) release(slot);
    return emit(sink, Reset, 0, id, be32(code));
}

bool Connection::emit_header_block(std::uint32_t id, bool end_stream, SinkRef sink,
                                   const hpack::StaticCspSlot& proposed_csp) {
    const auto cap = ingress_.peer_settings().max_frame_payload;
    std::size_t pos = 0;
    while (pos < encoded_.size()) {
        const auto length = std::min<std::size_t>(cap, encoded_.size() - pos);
        const bool last = pos + length == encoded_.size();
        const std::uint8_t flags = (last ? EndHeaders : 0) | (pos == 0 && end_stream ? End : 0);
        if (!emit(sink, pos == 0 ? Headers : Continuation, flags, id,
                  std::span(encoded_).subspan(pos, length))) {
            // A partially queued header block cannot be followed by new frames.
            stopped_ = true;
            return false;
        }
        pos += length;
    }
    outbound_csp_ = proposed_csp;
    return true;
}

bool Connection::emit_413_and_reject(std::uint32_t id, bool end_stream, SinkRef sink) {
    auto proposed_csp = outbound_csp_;
    hpack::ResponseEncoder encoder(encoded_, &proposed_csp);
    if (!encoder.begin(413) ||
        !encoder.append("content-length", "0") ||
        !encoder.append("cache-control", "no-store") ||
        !encoder.append_static_security_headers(false) ||
        encoder.header_list_bytes() > ingress_.peer_settings().max_header_list_size) {
        return stream_error(sink, id, Calm);
    }
    if (!emit_header_block(id, true, sink, proposed_csp)) return false;
    if (!end_stream && !emit(sink, Reset, 0, id, be32(NoError))) return false;
    return true;
}

bool Connection::finish(std::size_t slot, SinkRef sink, DispatchRef dispatch) {
    auto& stream = streams_[slot];
    const auto id = stream_ids_[slot];
    if (stream.length && *stream.length != stream.request.body.size()) {
        return stream_error(sink, id, Protocol);
    }
    stream.method = stream.request.method;
    stream.dispatched = true;
    receiving_mask_ &= ~(ReadyMask{1} << slot);
    auto response = dispatch(id, stream.request);
    if (!response) return true;
    const ResponseMeta meta{stream.request.trace_id, stream.request.is_https};
    return respond(slot, std::move(*response), sink, meta);
}

bool Connection::complete(std::uint32_t id, http::Response response, SinkRef sink, ResponseMeta meta) {
    const auto slot = find_slot(id);
    if (slot >= StreamCap || !streams_[slot].dispatched || streams_[slot].replied || stopped_) {
        return true;
    }
    return respond(slot, std::move(response), sink, meta);
}

bool Connection::respond(std::size_t slot, http::Response&& response, SinkRef sink, ResponseMeta meta) {
    const auto id = stream_ids_[slot];
    if (response.worker_lane != http::WorkerLane::None || response.is_deferred() || response.status < 200) {
        return stream_error(sink, id, Internal);
    }

    auto& stream = streams_[slot];
    const bool is_file = response.has_sendfile();
    const std::size_t size = is_file ? response.sendfile_length() : body(response).size();
    const bool no_content = response.status == 204 || response.status == 304;
    const bool end = no_content || stream.method == http::Method::Head || size == 0;
    const std::size_t owned_cost = (end || is_file) ? 0 : owned_response_cost(response);

    if (owned_cost > 0) {
        const bool exceeds_single = owned_cost > http::BulkExportSendBudgetBytes;
        const bool exceeds_multi = owned_response_bytes_ != 0 &&
            (owned_response_bytes_ >= BufferedBodyCap || owned_cost > BufferedBodyCap - owned_response_bytes_);
        if (exceeds_single || exceeds_multi) {
            return stream_error(sink, id, Calm);
        }
    }

    auto proposed_csp = outbound_csp_;
    hpack::ResponseEncoder encoder(encoded_, &proposed_csp);
    if (!encoder.begin(response.status)) {
        return stream_error(sink, id, Internal);
    }
    if (!no_content) {
        const auto ct_kind = response.content_type_kind();
        if (ct_kind != http::Response::ContentTypeKind::Custom) [[likely]] {
            if (!encoder.append_content_type_known(ct_kind)) {
                return stream_error(sink, id, Internal);
            }
        } else if (const auto type = response.content_type(); !type.empty() && !encoder.append_content_type(type)) {
            return stream_error(sink, id, Internal);
        }
        if (!encoder.append_content_length(size)) {
            return stream_error(sink, id, Internal);
        }
    }

    // Emit inline zero-alloc fast headers first (guaranteed non-hop-by-hop, non-security, pre-lowercased).
    for (const auto& fh : response.fast_headers()) {
        const auto static_idx = hpack_static_idx_for_fast_header(fh.id);
        bool ok;
        if (static_idx != 0) {
            ok = encoder.append_static_name(static_idx, fh.value());
        } else if (fh.id == http::Response::FastHeaderId::SearchIndexGeneration) {
            ok = encoder.append_search_index_generation(fh.value());
        } else if (fh.id == http::Response::FastHeaderId::PublicArticleMediaPresent) {
            ok = encoder.append_public_article_media(fh.value());
        } else {
            ok = encoder.append_known_lower(http::Response::fast_header_lower_name(fh.id), fh.value());
        }
        if (!ok) {
            return stream_error(sink, id, Internal);
        }
    }
    if (const auto etag = response.fast_etag(); !etag.empty()) {
        if (!encoder.append_static_name(34, etag)) {
            return stream_error(sink, id, Internal);
        }
    }
    if (const auto digest = response.fast_digest(); !digest.empty()) {
        if (!encoder.append_known_lower(http::Response::fast_header_lower_name(response.fast_digest_id()), digest)) {
            return stream_error(sink, id, Internal);
        }
    }

    bool has_trace = false, has_alt_svc = false;
    bool ov_nosniff = false, ov_xfo = false;
    bool ov_ref = response.has_fast_header(http::Response::FastHeaderId::ReferrerPolicy);
    bool ov_perm = false, ov_csp = false, ov_hsts = false;
    if (!response.headers.empty()) {
        for (const auto& h : response.headers) {
            if (is_hop_by_hop_or_managed_response_header(h.name)) continue;
            if (h.name.size() == 7 && http::ascii_iequals(h.name, "alt-svc")) has_alt_svc = true;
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
                return stream_error(sink, id, Internal);
            }
        }
    }

    if (!has_alt_svc) {
        if (!meta.alt_svc.empty()) {
            if (!encoder.append_known_lower("alt-svc", meta.alt_svc)) {
                return stream_error(sink, id, Internal);
            }
        } else if (!alt_svc_wire_.wire.empty()) {
            if (!encoder.append_preencoded(alt_svc_wire_.wire, alt_svc_wire_.list_bytes)) {
                return stream_error(sink, id, Internal);
            }
        } else if (!alt_svc_header_.empty()) {
            if (!encoder.append_known_lower("alt-svc", alt_svc_header_)) {
                return stream_error(sink, id, Internal);
            }
        }
    }

    if (response.use_static_security_headers) {
        if (!has_trace && !meta.trace_id.empty() && !encoder.append_trace_id(meta.trace_id)) {
            return stream_error(sink, id, Internal);
        }
        if (!ov_nosniff && !ov_xfo && !ov_ref && !ov_perm && !ov_csp) [[likely]] {
            const bool sec_ok = (meta.is_https && !ov_hsts)
                ? encoder.append_static_security_headers_with_hsts()
                : encoder.append_static_security_headers();
            if (!sec_ok) {
                return stream_error(sink, id, Internal);
            }
        } else {
            if ((!ov_nosniff && !encoder.append_known_lower("x-content-type-options", "nosniff")) ||
                (!ov_xfo && !encoder.append_known_lower("x-frame-options", "DENY")) ||
                (!ov_ref && !encoder.append_known_lower("referrer-policy", "same-origin")) ||
                (!ov_perm && !encoder.append_known_lower("permissions-policy", "camera=(), microphone=(), geolocation=()")) ||
                (!ov_csp && !encoder.append_known_lower("content-security-policy", http::kStaticCspHeader))) {
                return stream_error(sink, id, Internal);
            }
            if (meta.is_https && !ov_hsts && !encoder.append_static_hsts()) {
                return stream_error(sink, id, Internal);
            }
        }
    }

    if (encoder.header_list_bytes() > ingress_.peer_settings().max_header_list_size) {
        return stream_error(sink, id, Internal);
    }

    if (!emit_header_block(id, end, sink, proposed_csp)) {
        return false;
    }

    if (end) {
        note_stream_completed();
        release(slot);
    } else if (is_file) {
        buffered_ -= stream.received;
        stream.received = 0;
        stream.request.reset_framed_parse_for_reuse(true);
        auto* cold = response.cold();
        stream.file = std::make_unique<FileStream>();
        stream.file->fd = std::make_shared<sys::FileFd>(std::move(cold->sendfile_fd));
        stream.file->offset = cold->sendfile_offset;
        stream.file->length = cold->sendfile_length;
        stream.file->burst_bytes = cold->sendfile_burst_bytes;
        stream.file->pace_bytes_per_sec = cold->sendfile_pace_bytes_per_sec;
        stream.file->still_valid = std::move(cold->sendfile_still_valid);
        stream.replied = true;
        replied_mask_ |= (ReadyMask{1} << slot);
        refresh_send_ready(slot);
    } else {
        // Shortest-path inline single-frame DATA+END_STREAM emission (when configured and no prior streams are queued):
        // - For <=8 KiB responses, copies header+body contiguously into OutputQueue::copy_slab_ with empty Owner{}
        //   so Response::rcu_pin stays stack-borrowed (0 shared_ptr refcount atomics, 0 pump() pass, 1 coalesced IoSpan!).
        // - For >8 KiB single-frame responses, emits DATA inline with promoted pin (0 pump() round-trip).
        // - On any sink backpressure, cleanly falls back to queued pump() without dropping data or tearing down the conn.
        if (inline_single_frame_data_ && send_ready_ == 0 && send_credit_ > 0 && stream.send_credit > 0) [[likely]] {
            const std::size_t cap = recommended_data_frame_cap();
            if (size <= cap &&
                size <= static_cast<std::size_t>(send_credit_) &&
                size <= static_cast<std::size_t>(stream.send_credit)) [[likely]] {
                if (size <= InlineCopyDataLimit) [[likely]] {
                    if (emit(sink, Data, End, id, body(response))) [[likely]] {
                        send_credit_ -= static_cast<std::int64_t>(size);
                        note_stream_completed();
                        release(slot);
                        return true;
                    }
                } else {
                    response.materialize_lifetime_guard();
                    Owner pin;
                    std::span<const std::uint8_t> pinned_payload;
                    const bool is_shared = !response.shared_body.empty();
                    if (is_shared) {
                        pinned_payload = response.shared_body;
                        pin = make_zero_alloc_pin(std::move(response.lifetime_guard));
                    } else {
                        pin = std::make_shared<http::Response>(std::move(response));
                        pinned_payload = pin->owned_body;
                    }
                    if (emit(sink, Data, End, id, pinned_payload, pin)) [[likely]] {
                        send_credit_ -= static_cast<std::int64_t>(size);
                        note_stream_completed();
                        release(slot);
                        return true;
                    }
                    owned_response_bytes_ += owned_cost;
                    stream.owned_cost = owned_cost;
                    buffered_ -= stream.received;
                    stream.received = 0;
                    stream.request.reset_framed_parse_for_reuse(true);
                    if (is_shared) stream.shared_body = pinned_payload;
                    stream.response = std::move(pin);
                    stream.replied = true;
                    replied_mask_ |= (ReadyMask{1} << slot);
                    refresh_send_ready(slot);
                    return true;
                }
            }
        }
        owned_response_bytes_ += owned_cost;
        stream.owned_cost = owned_cost;
        buffered_ -= stream.received;
        stream.received = 0;
        stream.request.reset_framed_parse_for_reuse(true);
        if (!response.shared_body.empty()) {
            // Promote any borrowed RcuBorrowPin before detaching into async H2 send queues!
            response.materialize_lifetime_guard();
            // Zero-alloc aliased pin: keeps snapshot/cache lifetime_guard alive with 0 make_shared<Response>!
            stream.shared_body = response.shared_body;
            stream.response = make_zero_alloc_pin(std::move(response.lifetime_guard));
        } else if (response.owned_body.size() <= InlineCopyDataLimit) {
            // Small owned body: move storage onto Stream and let OutputQueue::copy_slab_ copy on emit (0 make_shared<Response>, 0 owners_ map!).
            stream.inline_owned_body = std::move(response.owned_body);
        } else {
            response.materialize_lifetime_guard();
            stream.response = std::make_shared<http::Response>(std::move(response));
        }
        stream.replied = true;
        replied_mask_ |= (ReadyMask{1} << slot);
        refresh_send_ready(slot);
    }
    return true;
}

bool Connection::accept(const FrameView& frame, SinkRef sink, DispatchRef dispatch, std::int64_t now_ns) {
    if (!begun_ || stopped_) return false;
    const auto id = frame.stream_id;
    // Hot path: DATA frames on an active connection bypass cross-module ingress_.accept()
    // and all 6 cold control-frame checks when no header CONTINUATION block is in progress.
    if (frame.type != Data || !ingress_.fast_data_ready()) [[unlikely]] {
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
                if (!pending_local_settings_.empty()) {
                    const auto acked = pending_local_settings_.front();
                    pending_local_settings_.pop_front();
                    acked_max_streams_ = acked.max_streams;
                    return true;
                }
                return charge_control_flood(sink, 2);
            case IngressEvent::PingAck:
                if (ping_probe_in_flight_ && frame.payload.size() == 8 &&
                    std::memcmp(frame.payload.data(), ping_probe_payload_.data(), 8) == 0) {
                    return handle_bdp_ping_ack(sink, now_ns);
                }
                return charge_control_flood(sink, 2);
            case IngressEvent::Ping:
                if (!charge_control_flood(sink, 2)) return false;
                return emit(sink, Ping, End, 0, frame.payload);
            case IngressEvent::PeerSettings: {
                if (!charge_control_flood(sink, 1)) return false;
                const auto next = ingress_.peer_settings().initial_window_size;
                const auto change = static_cast<std::int64_t>(next) - initial_credit_;
                for (ReadyMask am = active_mask_; am != 0; am &= am - ReadyMask{1}) {
                    const auto i = static_cast<std::size_t>(std::countr_zero(am));
                    auto& stream = streams_[i];
                    if (stream.send_credit + change > MaxStreamId) return connection_error(sink, Flow);
                    stream.send_credit += change;
                    refresh_send_ready(i);
                }
                initial_credit_ = next;
                if (!emit(sink, Settings, End, 0)) {
                    stopped_ = true;
                    return false;
                }
                outbound_csp_.note_peer_table_size(ingress_.minimum_header_table_size(),
                                                   ingress_.peer_settings().header_table_size);
                return true;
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
                            return stream_error(sink, header.stream_id, Closed);
                        }
                        if (!header.end_stream || !is_valid_trailer_block(headers_)) {
                            return stream_error(sink, header.stream_id, Protocol);
                        }
                        return finish(existing, sink, dispatch);
                    }
                    return connection_error(sink, Protocol);
                }
                if (local_going_away_ || peer_going_away_) {
                    return stream_error(sink, header.stream_id, Refused);
                }
                last_stream_ = header.stream_id;
                if (active_streams_ >= effective_max_streams()) {
                    return stream_error(sink, last_stream_, Refused);
                }
                const auto slot = find_slot(0);
                if (slot >= StreamCap) return stream_error(sink, last_stream_, Refused);
                if (slot >= streams_.size()) streams_.resize(slot + 1);
                auto& stream = streams_[slot];
                // Slot was freshly default-constructed or already reset in release()/error paths.
                const auto status = is_tls_
                    ? http::prepare_h3_request(headers_, header.end_stream, stream.request, stream.length)
                    : http::prepare_h2c_request(headers_, header.end_stream, stream.request, stream.length);
                if (status == http::H2RequestStatus::BodyTooLarge) {
                    stream.reset_for_reuse();
                    return emit_413_and_reject(last_stream_, header.end_stream, sink);
                }
                if (status != http::H2RequestStatus::Ok) {
                    stream.reset_for_reuse();
                    return stream_error(sink, last_stream_, Protocol);
                }
                stream_ids_[slot] = last_stream_;
                active_mask_ |= (ReadyMask{1} << slot);
                receiving_mask_ |= (ReadyMask{1} << slot);
                ++active_streams_;
                stream.send_credit = initial_credit_;
                // Grant at least the highest pending/current local initial receive window to prevent
                // false FLOW_CONTROL_ERROR during SETTINGS-ACK transitions.
                std::uint32_t open_win = local_initial_recv_window_;
                for (const auto& p : pending_local_settings_) open_win = std::max(open_win, p.initial_recv_window);
                stream.recv_window = open_win;
                stream.recv_consumed = 0;
                return !header.end_stream || finish(slot, sink, dispatch);
            }
            case IngressEvent::Other: break;
        }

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
            if (id == 0) return connection_error(sink, Protocol);
            if (frame.payload.size() != 5) return connection_error(sink, FrameSize);
            return charge_control_flood(sink, 1);
        }
        if (frame.type == Push) return connection_error(sink, Protocol);
        if (frame.type != Data) return charge_control_flood(sink, 1);
    }
    if (id == 0 || id > last_stream_ || (id & 1u) == 0) return connection_error(sink, Protocol);

    auto payload = frame.payload;
    if (frame.flags & Padded) {
        if (payload.empty() || payload.front() >= payload.size()) return connection_error(sink, Protocol);
        const auto padding = payload.front();
        payload = payload.subspan(1, payload.size() - 1 - padding);
    }

    const auto charge = static_cast<std::uint32_t>(frame.payload.size());
    if (charge > DefaultMaxFramePayload) return connection_error(sink, FrameSize);
    if (charge > conn_recv_window_) return connection_error(sink, Flow);
    conn_recv_window_ -= charge;
    conn_recv_consumed_ += charge;
    total_recv_data_bytes_ += charge;

    // Refill connection receive window once remaining drops below half the active target.
    if (conn_recv_window_ <= target_conn_window_ / 2 && conn_recv_consumed_ > 0) {
        const std::uint32_t desired_add = target_conn_window_ > conn_recv_window_
            ? std::min(conn_recv_consumed_, target_conn_window_ - conn_recv_window_) : 0;
        if (desired_add > 0) {
            conn_recv_consumed_ -= desired_add;
            conn_recv_window_ += desired_add;
            if (!emit(sink, Window, 0, 0, be32(desired_add))) return false;
        }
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
        const std::size_t after = stream.received + payload.size();
        if (stream.length && after > *stream.length) return stream_error(sink, id, Protocol);
        const auto headroom = stream.received + (MaxRequestBodyCap - buffered_);
        if (stream.length && after >= 256 * 1024 && *stream.length <= headroom &&
            stream.request.body.capacity() < *stream.length) [[unlikely]] {
            (void)stream.request.body.try_adopt_spare_upload(*stream.length, payload.size());
        }
        stream.request.body.append_data(payload, std::min(headroom, stream.length.value_or(MaxRequestBodyCap)));
        buffered_ += payload.size();
        stream.received += payload.size();
    }
    if (frame.flags & End) return finish(slot, sink, dispatch);

    if (stream.recv_window <= target_stream_window_ / 2 && stream.recv_consumed > 0) {
        const std::uint32_t desired_add = target_stream_window_ > stream.recv_window
            ? std::min(stream.recv_consumed, target_stream_window_ - stream.recv_window) : 0;
        if (desired_add > 0) {
            stream.recv_consumed -= desired_add;
            stream.recv_window += desired_add;
            if (!emit(sink, Window, 0, id, be32(desired_add))) return false;
            // Opportunistically measure RTT + BDP during sustained uploads.
            if (!maybe_launch_bdp_probe(sink, now_ns)) return false;
        }
    }
    return true;
}

bool Connection::complete_file_read(std::uint32_t id, const std::shared_ptr<FileRead>& read) noexcept {
    const auto slot = find_slot(id);
    if (slot >= StreamCap) return false;
    auto& file = streams_[slot].file;
    if (!file || file->read != read) return false;
    file->read_ready = true;
    return true;
}

std::optional<std::size_t> Connection::pump(SinkRef sink, std::int64_t now_ns, std::size_t max_frames,
                                            FileReaderRef read_file) {
    if (!begun_ || stopped_) return std::nullopt;
    if (max_frames == 0 || send_ready_ == 0 || send_credit_ <= 0) return 0;
// The reactor owns the connection for this complete sweep. Retain the
    // established ARM64 local-credit path on x86 as well.
    constexpr bool local_credit = true;
    auto remaining_credit = send_credit_;
    auto& credit = local_credit ? remaining_credit : send_credit_;
    const auto start = cursor_;
    const std::size_t cap = recommended_data_frame_cap();
    auto ready = std::rotr(send_ready_, static_cast<int>(start));
    std::size_t advanced = 0;
    std::size_t emitted_frames = 0;

    while (ready != 0 && emitted_frames < max_frames && (local_credit || credit > 0)) {
        const auto slot = (start + static_cast<unsigned>(std::countr_zero(ready))) % StreamCap;
        ready &= ready - ReadyMask{1};
        auto& stream = streams_[slot];

        if (stream.file) {
            auto& file = *stream.file;
            if (file.read ? (!file.read_ready || file.next_pace_ns > now_ns) : file_retry_ns_ > now_ns) continue;
            if (file.still_valid && !file.still_valid()) {
                if (!stream_error(sink, stream_ids_[slot], Cancel)) {
                    cursor_ = static_cast<unsigned>((slot + 1) % StreamCap);
                    if constexpr (local_credit) send_credit_ = credit;
                    return std::nullopt;
                }
                ++emitted_frames;
                continue;
            }
            const std::size_t remaining = file.length - stream.sent;
            auto available = std::min({remaining, static_cast<std::size_t>(credit),
                                       static_cast<std::size_t>(stream.send_credit)});
            const bool in_burst = file.burst_bytes > stream.sent;
            if (in_burst) available = std::min(available, file.burst_bytes - stream.sent);

            if (!file.read && read_file) {
                // Start the next read during the pace interval when current flow credit permits it.
                const auto read_cap = in_burst && stream.sent > 0 ? MaxBurstFileReadWindow : MaxAdaptiveDataFrame;
                file.read = read_file(stream_ids_[slot], file.fd, file.offset + stream.sent,
                                      std::min(available, read_cap));
                if (!file.read) file_retry_ns_ = now_ns + FileReadRetryNs;
                continue;
            }
            const auto limit = file.read ? std::min({available, cap, file.read->length - file.read_sent}) : 0;
            if (limit == 0 || file.read->received != file.read->length) {
                if (!stream_error(sink, stream_ids_[slot], Internal)) {
                    cursor_ = static_cast<unsigned>((slot + 1) % StreamCap);
                    if constexpr (local_credit) send_credit_ = credit;
                    return std::nullopt;
                }
                ++emitted_frames;
                continue;
            }
            const bool last = (limit == remaining);
            if (!file.chunk_owner) {
                file.chunk_owner = make_zero_alloc_pin(file.read);
            }
            if (!emit(sink, Data, last ? End : 0, stream_ids_[slot],
                      std::span(file.read->bytes.get() + file.read_sent, limit), file.chunk_owner)) {
                cursor_ = static_cast<unsigned>((slot + 1) % StreamCap);
                if constexpr (local_credit) send_credit_ = credit;
                return std::nullopt;
            }
            const bool paced = file.burst_bytes > 0 && file.pace_bytes_per_sec > 0 && stream.sent >= file.burst_bytes;
            stream.sent += limit;
            credit -= static_cast<std::int64_t>(limit);
            stream.send_credit -= static_cast<std::int64_t>(limit);
            advanced += limit;
            ++emitted_frames;
            if (last) {
                note_stream_completed();
                release(slot);
            } else {
                file.read_sent += limit;
                if (file.read_sent == file.read->length) {
                    file.read.reset();
                    file.chunk_owner.reset();
                    file.read_sent = 0;
                    file.read_ready = false;
                }
                if (stream.send_credit == 0) send_ready_ &= ~(ReadyMask{1} << slot);
                if (paced && now_ns > 0) {
                    const std::int64_t delay_ns =
                        (static_cast<std::int64_t>(limit) * 1'000'000'000LL) /
                        static_cast<std::int64_t>(file.pace_bytes_per_sec);
                    file.next_pace_ns = now_ns + std::max<std::int64_t>(delay_ns, 1'000'000LL);
                } else {
                    file.next_pace_ns = 0;
                }
            }
        } else {
            const auto remaining = stream.response_payload().subspan(stream.sent);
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
