module fsus.http3.connection;

import std;
import fsus.types;
import fsus.aeds;
import fsus.http.types;
import fsus.http3.qpack;
import fsus.quic.wire;
import fsus.quic.connection;
import fsus.sys;

namespace fsus::http3 {
namespace {

constexpr std::size_t MaxControlFrameBytes = 16 * 1024;
constexpr std::size_t MaxRequestHeaderBlockBytes = qpack::MaxBlockBytes;

bool is_reserved_h2_frame(std::uint64_t type) noexcept {
    return type == 0x02 || type == 0x06 || type == 0x08 || type == 0x09;
}

bool is_reserved_h2_setting(std::uint64_t id) noexcept {
    return id == 0x02 || id == 0x03 || id == 0x04 || id == 0x05;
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

bool is_valid_trailer_block(std::span<const qpack::Header> fields) noexcept {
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

void append_varint(std::vector<std::uint8_t>& dst, std::uint64_t val) {
    quic::append_varint(dst, val);
}

std::size_t decode_varint(std::span<const std::uint8_t> buf, std::uint64_t& out) noexcept {
    std::size_t pos = 0;
    return quic::read_varint(buf, pos, out) ? pos : 0;
}

void append_h3_frame_header(std::vector<std::uint8_t>& dst, std::uint64_t type, std::uint64_t len) {
    append_varint(dst, type);
    append_varint(dst, len);
}

std::vector<std::uint8_t> build_settings_stream_bytes(std::uint64_t max_field_section_size) {
    std::vector<std::uint8_t> payload;
    payload.reserve(24);
    // SETTINGS_QPACK_MAX_TABLE_CAPACITY = 0 (zero cross-stream HOL blocking)
    append_varint(payload, setting_id::QpackMaxTableCapacity);
    append_varint(payload, 0);
    // SETTINGS_MAX_FIELD_SECTION_SIZE
    append_varint(payload, setting_id::MaxFieldSectionSize);
    append_varint(payload, max_field_section_size);
    // SETTINGS_QPACK_BLOCKED_STREAMS = 0
    append_varint(payload, setting_id::QpackBlockedStreams);
    append_varint(payload, 0);

    std::vector<std::uint8_t> out;
    out.reserve(4 + payload.size());
    append_varint(out, uni_stream_type::Control);
    append_h3_frame_header(out, frame_type::Settings, payload.size());
    out.insert(out.end(), payload.begin(), payload.end());
    return out;
}

void compact_rx_buf(std::vector<std::uint8_t>& buf, std::size_t& off) noexcept {
    if (off == 0) return;
    if (off >= buf.size()) {
        buf.clear();
        off = 0;
    } else if (off >= 4096) {
        buf.erase(buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(off));
        off = 0;
    }
}

std::span<const std::uint8_t> response_mem_body(const http::Response& response) noexcept {
    return response.shared_body.empty() ? std::span<const std::uint8_t>(response.owned_body) : response.shared_body;
}

std::size_t owned_response_cost(const http::Response& response) noexcept {
    return response.shared_body.empty() ? response.owned_body.capacity() : 0;
}

void reserve_progressive_body(std::vector<std::uint8_t>& body, std::optional<std::size_t> declared, std::size_t needed) {
    if (needed <= body.capacity()) return;
    std::size_t target = needed;
    if (declared && *declared >= needed && *declared <= http::kMaxHttpBodyBytes) {
        target = std::min<std::size_t>(*declared, std::max<std::size_t>(needed, 256 * 1024));
        if (needed > 256 * 1024) target = *declared;
    } else {
        std::size_t grown = std::max<std::size_t>(body.capacity() * 2, 16 * 1024);
        target = std::min<std::size_t>(http::kMaxHttpBodyBytes, std::max(needed, grown));
    }
    body.reserve(target);
}

} // namespace

// =============================================================================
// ServerConnection
// =============================================================================

ServerConnection::ServerConnection(const quic::QuicConnectionConfig& cfg,
                                   quic::ConnectionId local_scid,
                                   quic::ConnectionId original_dcid,
                                   quic::ConnectionId peer_scid,
                                   std::int64_t now_ns)
    : quic_(cfg, local_scid, original_dcid, peer_scid, now_ns) {}

ServerConnection::~ServerConnection() {
    for (std::size_t i = 0; i < req_slot_ids_.size(); ++i) {
        if (req_slot_ids_[i] == kEmptyReqSlot) continue;
        auto& st = req_slots_[i];
        if (st.response.sendfile_fd >= 0) {
            sys::close_fd(st.response.sendfile_fd);
            st.response.sendfile_fd = -1;
        }
    }
}

std::size_t ServerConnection::find_req_slot(std::uint64_t sid) const noexcept {
    if (!req_slot_map_.empty()) {
        auto it = req_slot_map_.find(sid);
        return (it != req_slot_map_.end()) ? it->second : kNoReqSlot;
    }
    const std::size_t n = req_slot_ids_.size();
    const std::uint64_t* ids = req_slot_ids_.data();
    for (std::size_t i = 0; i < n; ++i) {
        if (ids[i] == sid) return i;
    }
    return kNoReqSlot;
}

ServerConnection::RequestStream& ServerConnection::open_req_slot(std::uint64_t sid) {
    std::size_t idx = 0;
    if (!free_req_slots_.empty()) {
        idx = free_req_slots_.back();
        free_req_slots_.pop_back();
    } else {
        idx = req_slots_.size();
        req_slots_.emplace_back();
        req_slot_ids_.push_back(kEmptyReqSlot);
    }
    req_slot_ids_[idx] = sid;
    if (!req_slot_map_.empty()) {
        req_slot_map_.emplace(sid, idx);
    } else if (req_slot_ids_.size() > 16) {
        req_slot_map_.reserve(req_slot_ids_.size() * 2);
        for (std::size_t i = 0; i < req_slot_ids_.size(); ++i) {
            if (req_slot_ids_[i] != kEmptyReqSlot) req_slot_map_.emplace(req_slot_ids_[i], i);
        }
    }
    ++active_req_streams_;
    auto& st = req_slots_[idx];
    st.id = sid;
    st.slot_idx = idx;
    return st;
}

void ServerConnection::ensure_local_uni_streams() {
    if (local_uni_opened_ || !quic_.is_established() || quic_.is_draining() || quic_.is_closed()) return;
    local_uni_opened_ = true;

    if (auto ctrl = quic_.open_local_uni_stream()) {
        local_control_id_ = *ctrl;
        const auto bytes = build_settings_stream_bytes(qpack::MaxHeaderListBytes);
        (void)quic_.write_stream(*ctrl, bytes, false);
    }
    if (auto enc = quic_.open_local_uni_stream()) {
        local_qpack_enc_id_ = *enc;
        const std::array<std::uint8_t, 1> hdr{static_cast<std::uint8_t>(uni_stream_type::QpackEncoder)};
        (void)quic_.write_stream(*enc, hdr, false);
    }
    if (auto dec = quic_.open_local_uni_stream()) {
        local_qpack_dec_id_ = *dec;
        const std::array<std::uint8_t, 1> hdr{static_cast<std::uint8_t>(uni_stream_type::QpackDecoder)};
        (void)quic_.write_stream(*dec, hdr, false);
    }
}

void ServerConnection::close_h3_error(std::uint64_t error_code, std::string_view reason) {
    quic_.close(true, error_code, reason);
}

void ServerConnection::goaway() {
    if (local_goaway_sent_ || quic_.is_closed()) return;
    ensure_local_uni_streams();
    local_goaway_sent_ = true;
    local_goaway_limit_ = any_bidi_accepted_ ? (highest_accepted_bidi_id_ + 4) : 0;
    if (local_control_id_) {
        std::vector<std::uint8_t> payload;
        append_varint(payload, local_goaway_limit_);
        std::vector<std::uint8_t> frame;
        append_h3_frame_header(frame, frame_type::Goaway, payload.size());
        frame.insert(frame.end(), payload.begin(), payload.end());
        (void)quic_.write_stream(*local_control_id_, frame, false);
    }
}

bool ServerConnection::process_control_stream(UniStreamState& us, bool fin) {
    while (us.rx_off < us.rx_buf.size()) {
        if (us.frame_phase == FramePhase::Header) {
            const auto rem = std::span(us.rx_buf).subspan(us.rx_off);
            std::uint64_t ftype = 0, flen = 0;
            const std::size_t n1 = decode_varint(rem, ftype);
            if (n1 == 0) break;
            const std::size_t n2 = decode_varint(rem.subspan(n1), flen);
            if (n2 == 0) break;
            us.rx_off += n1 + n2;
            us.frame_type = ftype;
            us.frame_remaining = flen;

            if (is_reserved_h2_frame(ftype) || ftype == frame_type::Data ||
                ftype == frame_type::Headers || ftype == frame_type::PushPromise) {
                close_h3_error(h3_error::FrameUnexpected, "forbidden frame on control stream");
                return false;
            }
            if (!us.settings_received && ftype != frame_type::Settings) {
                close_h3_error(h3_error::MissingSettings, "first control frame must be SETTINGS");
                return false;
            }
            if (us.settings_received && ftype == frame_type::Settings) {
                close_h3_error(h3_error::FrameUnexpected, "duplicate SETTINGS");
                return false;
            }
            if (ftype == frame_type::Settings || ftype == frame_type::Goaway ||
                ftype == frame_type::CancelPush || ftype == frame_type::MaxPushId) {
                if (flen > MaxControlFrameBytes) {
                    close_h3_error(h3_error::ExcessiveLoad, "control frame too large");
                    return false;
                }
                us.frame_phase = FramePhase::Payload;
            } else {
                // Unknown / GREASE frame type on Control stream: skip payload incrementally (RFC 9114 §9)
                us.frame_phase = FramePhase::SkipUnknown;
            }
        }

        if (us.frame_phase == FramePhase::SkipUnknown) {
            const std::size_t avail = us.rx_buf.size() - us.rx_off;
            const auto take = static_cast<std::size_t>(std::min<std::uint64_t>(avail, us.frame_remaining));
            us.rx_off += take;
            us.frame_remaining -= take;
            if (us.frame_remaining == 0) {
                us.frame_phase = FramePhase::Header;
            }
            continue;
        }

        // FramePhase::Payload
        if (us.rx_buf.size() - us.rx_off < us.frame_remaining) break;
        const auto payload = std::span(us.rx_buf).subspan(us.rx_off, static_cast<std::size_t>(us.frame_remaining));
        us.rx_off += static_cast<std::size_t>(us.frame_remaining);
        us.frame_remaining = 0;
        us.frame_phase = FramePhase::Header;

        if (us.frame_type == frame_type::Settings) {
            us.settings_received = true;
            std::size_t pos = 0;
            std::vector<std::uint64_t> seen_ids;
            while (pos < payload.size()) {
                std::uint64_t id = 0, val = 0;
                const std::size_t n1 = decode_varint(payload.subspan(pos), id);
                if (n1 == 0) {
                    close_h3_error(h3_error::FrameError, "truncated SETTINGS id");
                    return false;
                }
                pos += n1;
                const std::size_t n2 = decode_varint(payload.subspan(pos), val);
                if (n2 == 0) {
                    close_h3_error(h3_error::FrameError, "truncated SETTINGS value");
                    return false;
                }
                pos += n2;
                if (is_reserved_h2_setting(id)) {
                    close_h3_error(h3_error::SettingsError, "reserved H2 setting ID in H3");
                    return false;
                }
                if (std::find(seen_ids.begin(), seen_ids.end(), id) != seen_ids.end()) {
                    close_h3_error(h3_error::SettingsError, "duplicate SETTINGS identifier");
                    return false;
                }
                seen_ids.push_back(id);
                if (id == setting_id::MaxFieldSectionSize) {
                    peer_max_field_section_size_ = val;
                }
            }
        } else if (us.frame_type == frame_type::Goaway) {
            std::uint64_t gid = 0;
            const std::size_t n = decode_varint(payload, gid);
            if (n == 0 || n != payload.size()) {
                close_h3_error(h3_error::FrameError, "invalid GOAWAY payload");
                return false;
            }
            if (peer_goaway_id_ && gid > *peer_goaway_id_) {
                close_h3_error(h3_error::IdError, "increasing GOAWAY ID");
                return false;
            }
            peer_goaway_id_ = gid;
        } else if (us.frame_type == frame_type::CancelPush || us.frame_type == frame_type::MaxPushId) {
            std::uint64_t pid = 0;
            const std::size_t n = decode_varint(payload, pid);
            if (n == 0 || n != payload.size()) {
                close_h3_error(h3_error::FrameError, "invalid push control payload");
                return false;
            }
        }
    }
    compact_rx_buf(us.rx_buf, us.rx_off);
    if (fin) {
        close_h3_error(h3_error::ClosedCriticalStream, "peer closed control stream");
        return false;
    }
    return true;
}

bool ServerConnection::process_qpack_encoder_stream(UniStreamState& us) {
    // Dynamic table capacity is 0: accept Set Dynamic Table Capacity(0) (`0x20`), reject non-zero capacity or inserts.
    while (us.rx_off < us.rx_buf.size()) {
        const std::uint8_t first = us.rx_buf[us.rx_off];
        if ((first & 0xE0u) == 0x20u) {
            // Set Dynamic Table Capacity: 001 | Capacity(5+)
            std::uint32_t cap = first & 0x1Fu;
            std::size_t pos = us.rx_off + 1;
            if (cap == 0x1Fu) {
                bool done = false;
                for (unsigned shift = 0; shift <= 28 && pos < us.rx_buf.size(); shift += 7) {
                    const std::uint8_t b = us.rx_buf[pos++];
                    cap += static_cast<std::uint32_t>(b & 0x7Fu) << shift;
                    if ((b & 0x80u) == 0) { done = true; break; }
                }
                if (!done) break;
            }
            us.rx_off = pos;
            if (cap != 0) {
                close_h3_error(h3_error::QpackEncoderStreamError, "dynamic table capacity > 0");
                return false;
            }
        } else {
            close_h3_error(h3_error::QpackEncoderStreamError, "unexpected QPACK encoder instruction with cap 0");
            return false;
        }
    }
    compact_rx_buf(us.rx_buf, us.rx_off);
    return true;
}

bool ServerConnection::process_peer_uni_stream(std::uint64_t sid, bool fin, bool reset) {
    auto& us = peer_uni_streams_[sid];
    bool stream_fin = fin;
    (void)quic_.read_stream(sid, us.rx_buf, 65536, stream_fin);

    if (reset) {
        if (us.kind == PeerUniKind::Control || us.kind == PeerUniKind::QpackEncoder || us.kind == PeerUniKind::QpackDecoder) {
            close_h3_error(h3_error::ClosedCriticalStream, "peer reset critical uni stream");
            return false;
        }
        peer_uni_streams_.erase(sid);
        return true;
    }

    if (us.kind == PeerUniKind::Unknown) {
        if (us.rx_off < us.rx_buf.size()) {
            std::uint64_t stype = 0;
            const std::size_t n = decode_varint(std::span(us.rx_buf).subspan(us.rx_off), stype);
            if (n == 0) {
                if (stream_fin) {
                    peer_uni_streams_.erase(sid);
                }
                return true;
            }
            us.rx_off += n;
            if (stype == uni_stream_type::Control) {
                if (peer_control_seen_) {
                    close_h3_error(h3_error::StreamCreationError, "duplicate control stream");
                    return false;
                }
                peer_control_seen_ = true;
                us.kind = PeerUniKind::Control;
            } else if (stype == uni_stream_type::Push) {
                close_h3_error(h3_error::StreamCreationError, "client cannot open push stream");
                return false;
            } else if (stype == uni_stream_type::QpackEncoder) {
                if (peer_qpack_enc_seen_) {
                    close_h3_error(h3_error::StreamCreationError, "duplicate QPACK encoder stream");
                    return false;
                }
                peer_qpack_enc_seen_ = true;
                us.kind = PeerUniKind::QpackEncoder;
            } else if (stype == uni_stream_type::QpackDecoder) {
                if (peer_qpack_dec_seen_) {
                    close_h3_error(h3_error::StreamCreationError, "duplicate QPACK decoder stream");
                    return false;
                }
                peer_qpack_dec_seen_ = true;
                us.kind = PeerUniKind::QpackDecoder;
            } else {
                // Unknown / GREASE uni stream (RFC 9114 §6.2): ignore and abort reading cleanly!
                us.kind = PeerUniKind::Ignored;
                us.rx_buf.clear();
                us.rx_off = 0;
                quic_.stop_sending(sid, h3_error::NoError);
                return true;
            }
        } else {
            if (stream_fin) peer_uni_streams_.erase(sid);
            return true;
        }
    }

    switch (us.kind) {
        case PeerUniKind::Control:
            return process_control_stream(us, stream_fin);
        case PeerUniKind::QpackEncoder:
            if (!process_qpack_encoder_stream(us)) return false;
            if (stream_fin) {
                close_h3_error(h3_error::ClosedCriticalStream, "peer closed QPACK encoder stream");
                return false;
            }
            return true;
        case PeerUniKind::QpackDecoder:
            us.rx_buf.clear();
            us.rx_off = 0;
            if (stream_fin) {
                close_h3_error(h3_error::ClosedCriticalStream, "peer closed QPACK decoder stream");
                return false;
            }
            return true;
        case PeerUniKind::Ignored:
            us.rx_buf.clear();
            us.rx_off = 0;
            if (stream_fin) peer_uni_streams_.erase(sid);
            return true;
        case PeerUniKind::Unknown:
            return true;
    }
    return true;
}

void ServerConnection::release_request_stream(std::uint64_t sid) {
    const std::size_t idx = find_req_slot(sid);
    if (idx == kNoReqSlot) return;
    auto& st = req_slots_[idx];
    if (st.owned_cost > 0) {
        owned_response_bytes_ = (owned_response_bytes_ > st.owned_cost)
            ? (owned_response_bytes_ - st.owned_cost) : 0;
    }
    if (st.response.sendfile_fd >= 0) {
        sys::close_fd(st.response.sendfile_fd);
        st.response.sendfile_fd = -1;
    }
    if (st.counted_paced_file && paced_file_streams_ > 0) {
        --paced_file_streams_;
    }
    const std::size_t rr_pos = st.respond_rr_pos;
    if (rr_pos < respond_rr_order_.size()) {
        const std::size_t last_slot = respond_rr_order_.back();
        respond_rr_order_[rr_pos] = last_slot;
        respond_rr_order_.pop_back();
        if (last_slot != idx) req_slots_[last_slot].respond_rr_pos = rr_pos;
        if (!respond_rr_order_.empty()) respond_rr_cursor_ %= respond_rr_order_.size();
        else respond_rr_cursor_ = 0;
    }
    st.reset_for_reuse();
    req_slot_ids_[idx] = kEmptyReqSlot;
    if (!req_slot_map_.empty()) req_slot_map_.erase(sid);
    --active_req_streams_;
    free_req_slots_.push_back(idx);
}

bool ServerConnection::emit_413_and_reject(std::uint64_t sid, bool rx_fin) {
    qpack::ResponseEncoder enc(encoded_headers_);
    if (!enc.begin(413) ||
        !enc.append_content_length(0) ||
        !enc.append_known_lower("cache-control", "no-store") ||
        !enc.append_static_security_headers_with_hsts() ||
        enc.header_list_bytes() > peer_max_field_section_size_) {
        quic_.reset_stream(sid, h3_error::ExcessiveLoad);
        if (!rx_fin) quic_.stop_sending(sid, h3_error::NoError);
        release_request_stream(sid);
        return true;
    }
    std::array<std::uint8_t, 16> fh_buf;
    const std::size_t tlen = quic::write_varint(fh_buf.data(), fh_buf.size(), frame_type::Headers);
    const std::size_t llen = quic::write_varint(fh_buf.data() + tlen, fh_buf.size() - tlen, encoded_headers_.size());
    (void)quic_.write_stream_pair(
        sid, std::span<const std::uint8_t>(fh_buf.data(), tlen + llen), encoded_headers_, true);
    if (!rx_fin) quic_.stop_sending(sid, h3_error::NoError);
    ++streams_completed_delta_;
    release_request_stream(sid);
    return true;
}

bool ServerConnection::respond_on_stream(RequestStream& st, http::Response response, ResponseMeta meta) {
    auto close_resp_fd = [&response]() noexcept {
        if (response.sendfile_fd >= 0) {
            sys::close_fd(response.sendfile_fd);
            response.sendfile_fd = -1;
        }
    };
    const std::uint64_t sid = st.id;
    if (response.worker_lane != http::WorkerLane::None || response.is_deferred() || response.status < 200) {
        close_resp_fd();
        quic_.reset_stream(sid, h3_error::InternalError);
        release_request_stream(sid);
        return true;
    }

    const bool is_file = response.sendfile_fd >= 0;
    const std::size_t size = is_file ? response.sendfile_length : response_mem_body(response).size();
    const bool no_content = response.status == 204 || response.status == 304;
    const bool end_with_headers = no_content || st.method == http::Method::Head || size == 0;
    const std::size_t owned_cost = (end_with_headers || is_file) ? 0 : owned_response_cost(response);

    if (owned_cost > 0) {
        const bool exceeds_single = owned_cost > http::BulkExportSendBudgetBytes;
        const bool exceeds_multi = owned_response_bytes_ != 0 &&
            (owned_response_bytes_ >= MaxBufferedResponseBytes ||
             owned_cost > MaxBufferedResponseBytes - owned_response_bytes_);
        if (exceeds_single || exceeds_multi) {
            close_resp_fd();
            quic_.reset_stream(sid, h3_error::ExcessiveLoad);
            release_request_stream(sid);
            return true;
        }
    }

    qpack::ResponseEncoder enc(encoded_headers_);
    if (!enc.begin(response.status)) {
        close_resp_fd();
        quic_.reset_stream(sid, h3_error::InternalError);
        release_request_stream(sid);
        return true;
    }
    if (!no_content) {
        if (const auto type = response.content_type(); !type.empty() && !enc.append_content_type(type)) {
            close_resp_fd();
            quic_.reset_stream(sid, h3_error::InternalError);
            release_request_stream(sid);
            return true;
        }
        if (!enc.append_content_length(size)) {
            close_resp_fd();
            quic_.reset_stream(sid, h3_error::InternalError);
            release_request_stream(sid);
            return true;
        }
    }

    // Emit zero-alloc inline fast headers first (direct QPACK static table index lookup; skips name scan).
    auto qpack_static_idx_for_fast_header = [](http::Response::FastHeaderId id) noexcept -> int {
        switch (id) {
            case http::Response::FastHeaderId::CacheControl: return 36;
            case http::Response::FastHeaderId::ContentEncoding: return 43;
            case http::Response::FastHeaderId::Vary: return 59;
            case http::Response::FastHeaderId::ETag: return 7;
            default: return -1;
        }
    };
    for (const auto& fh : response.fast_headers()) {
        if (!enc.append_fast_header(qpack_static_idx_for_fast_header(fh.id),
                                    http::Response::fast_header_lower_name(fh.id), fh.value())) {
            close_resp_fd();
            quic_.reset_stream(sid, h3_error::InternalError);
            release_request_stream(sid);
            return true;
        }
    }
    if (const auto etag = response.fast_etag(); !etag.empty()) {
        if (!enc.append_fast_header(7, "etag", etag)) {
            close_resp_fd();
            quic_.reset_stream(sid, h3_error::InternalError);
            release_request_stream(sid);
            return true;
        }
    }

    bool has_trace = false, has_alt_svc = false;
    bool ov_nosniff = false, ov_xfo = false, ov_ref = false, ov_perm = false, ov_csp = false, ov_hsts = false;
    if (!response.headers.empty()) {
        for (const auto& h : response.headers) {
            if (is_hop_by_hop_or_managed_response_header(h.name)) continue;
            const std::size_t hlen = h.name.size();
            if (hlen == 7 && http::ascii_iequals(h.name, "alt-svc")) has_alt_svc = true;
            if (response.use_static_security_headers) {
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
            if (!enc.append(h.name, h.value)) {
                close_resp_fd();
                quic_.reset_stream(sid, h3_error::InternalError);
                release_request_stream(sid);
                return true;
            }
        }
    }

    const std::string_view eff_alt_svc = !meta.alt_svc.empty() ? meta.alt_svc : std::string_view(alt_svc_header_);
    if (!has_alt_svc && !eff_alt_svc.empty()) {
        if (!enc.append_known_lower("alt-svc", eff_alt_svc)) {
            close_resp_fd();
            quic_.reset_stream(sid, h3_error::InternalError);
            release_request_stream(sid);
            return true;
        }
    }

    if (response.use_static_security_headers) {
        if (!has_trace && !meta.trace_id.empty() && !enc.append_known_lower("x-fsus-trace-id", meta.trace_id)) {
            close_resp_fd();
            quic_.reset_stream(sid, h3_error::InternalError);
            release_request_stream(sid);
            return true;
        }
        if (!ov_nosniff && !ov_xfo && !ov_ref && !ov_perm && !ov_csp && !ov_hsts) [[likely]] {
            if (!enc.append_static_security_headers_with_hsts()) {
                close_resp_fd();
                quic_.reset_stream(sid, h3_error::InternalError);
                release_request_stream(sid);
                return true;
            }
        } else {
            if (!ov_nosniff && !ov_xfo && !ov_ref && !ov_perm && !ov_csp) {
                if (!enc.append_static_security_headers()) {
                    close_resp_fd();
                    quic_.reset_stream(sid, h3_error::InternalError);
                    release_request_stream(sid);
                    return true;
                }
            } else {
                if ((!ov_nosniff && !enc.append_known_lower("x-content-type-options", "nosniff")) ||
                    (!ov_xfo && !enc.append_known_lower("x-frame-options", "DENY")) ||
                    (!ov_ref && !enc.append_known_lower("referrer-policy", "same-origin")) ||
                    (!ov_perm && !enc.append_known_lower("permissions-policy", "camera=(), microphone=(), geolocation=()")) ||
                    (!ov_csp && !enc.append_known_lower("content-security-policy", http::kStaticCspHeader))) {
                    close_resp_fd();
                    quic_.reset_stream(sid, h3_error::InternalError);
                    release_request_stream(sid);
                    return true;
                }
            }
            if (!ov_hsts && !enc.append_known_lower("strict-transport-security", http::kStaticHstsHeader)) {
                close_resp_fd();
                quic_.reset_stream(sid, h3_error::InternalError);
                release_request_stream(sid);
                return true;
            }
        }
    }

    if (enc.header_list_bytes() > peer_max_field_section_size_) {
        close_resp_fd();
        quic_.reset_stream(sid, h3_error::InternalError);
        release_request_stream(sid);
        return true;
    }

    std::array<std::uint8_t, 16> fh_buf;
    const std::size_t tlen = quic::write_varint(fh_buf.data(), fh_buf.size(), frame_type::Headers);
    const std::size_t llen = quic::write_varint(fh_buf.data() + tlen, fh_buf.size() - tlen, encoded_headers_.size());

    // Fused single-lookup HEADERS (+ immediate DATA+FIN for in-memory responses fitting the QUIC send window):
    // replaces 4 find_stream() lookups with 1 and skips moving Response onto RequestStream!
    std::array<std::uint8_t, 16> dfh_buf;
    std::span<const std::uint8_t> data_prefix{};
    std::span<const std::uint8_t> data_body{};
    if (!end_with_headers && !is_file) {
        const auto mem = response_mem_body(response);
        if (mem.size() <= OutboundDataFrameChunk) [[likely]] {
            const std::size_t dtlen = quic::write_varint(dfh_buf.data(), dfh_buf.size(), frame_type::Data);
            const std::size_t dllen = quic::write_varint(dfh_buf.data() + dtlen, dfh_buf.size() - dtlen, mem.size());
            data_prefix = std::span<const std::uint8_t>(dfh_buf.data(), dtlen + dllen);
            data_body = mem;
        }
    }
    const auto wr = quic_.write_h3_response_inline(
        sid,
        std::span<const std::uint8_t>(fh_buf.data(), tlen + llen),
        encoded_headers_,
        end_with_headers,
        data_prefix,
        data_body,
        StreamSendHighWater);
    if (wr == quic::QuicConnection::InlineH3WriteResult::Failed) {
        close_resp_fd();
        quic_.reset_stream(sid, h3_error::InternalError);
        release_request_stream(sid);
        return true;
    }
    if (wr == quic::QuicConnection::InlineH3WriteResult::Complete) {
        if (end_with_headers) close_resp_fd();
        ++streams_completed_delta_;
        release_request_stream(sid);
        return true;
    }

    // Release oversized request buffers while preserving warm small capacities for recycling.
    st.request.reset_non_headers_for_reuse();
    if (st.request.body.capacity() > 64 * 1024) std::vector<std::uint8_t>{}.swap(st.request.body);
    st.rx_buf.clear();
    if (st.rx_buf.capacity() > 64 * 1024) std::vector<std::uint8_t>{}.swap(st.rx_buf);
    st.phase = ReqPhase::Responding;
    st.body_sent = 0;

    if (is_file) {
        auto fd = sys::FileFd(std::exchange(response.sendfile_fd, -1));
        st.file = std::make_unique<FileStream>();
        st.file->fd = std::make_shared<sys::FileFd>(std::move(fd));
        st.file->offset = response.sendfile_offset;
        st.file->length = response.sendfile_length;
        st.file->burst_bytes = response.sendfile_burst_bytes;
        st.file->pace_bytes_per_sec = response.sendfile_pace_bytes_per_sec;
        st.file->still_valid = std::move(response.sendfile_still_valid);
        st.file->next_pace_ns = 0;
        if (st.file->pace_bytes_per_sec > 0 && !st.counted_paced_file) {
            st.counted_paced_file = true;
            ++paced_file_streams_;
        }
    } else {
        // Promote any borrowed RcuBorrowPin before buffering across QUIC network RTTs!
        response.materialize_lifetime_guard();
        st.owned_cost = owned_cost;
        owned_response_bytes_ += owned_cost;
        st.response = std::move(response);
    }

    if (st.respond_rr_pos == kNoReqSlot) {
        st.respond_rr_pos = respond_rr_order_.size();
        respond_rr_order_.push_back(st.slot_idx);
    }
    return true;
}

bool ServerConnection::process_peer_bidi_stream(std::uint64_t sid, bool fin, bool reset,
                                                DispatchRef dispatch, OnStreamResetRef on_reset) {
    if (reset) {
        if (on_reset) on_reset(sid);
        // RFC 9114 §4.1: abort send side on peer-cancelled request so QUIC closes & recycles the stream slot
        // and replenishes MAX_STREAMS (no-op if server already sent FIN or RESET_STREAM).
        quic_.reset_stream(sid, h3_error::RequestCancelled);
        release_request_stream(sid);
        return true;
    }

    std::size_t slot_idx = find_req_slot(sid);
    RequestStream* st_ptr = nullptr;
    if (slot_idx == kNoReqSlot) {
        if (local_goaway_sent_ && sid >= local_goaway_limit_) {
            // RFC 9114 §5.2: Reject streams >= GOAWAY limit with H3_REQUEST_REJECTED
            quic_.reset_stream(sid, h3_error::RequestRejected);
            quic_.stop_sending(sid, h3_error::RequestRejected);
            return true;
        }
        st_ptr = &open_req_slot(sid);
        if (!any_bidi_accepted_ || sid > highest_accepted_bidi_id_) {
            highest_accepted_bidi_id_ = sid;
            any_bidi_accepted_ = true;
        }
    } else {
        st_ptr = &req_slots_[slot_idx];
    }

    auto& st = *st_ptr;
    if (st.phase == ReqPhase::Dispatched || st.phase == ReqPhase::Responding) {
        // Already dispatched; discard any redundant empty FIN notification cleanly
        std::vector<std::uint8_t> discard;
        bool f = fin;
        (void)quic_.read_stream(sid, discard, 4096, f);
        return true;
    }

    // Bound each drain turn while letting large POSTs consume several chunks.
    constexpr std::size_t drain_chunk = 64 * 1024;
    for (int rounds = 0; rounds < 8; ++rounds) {
        bool read_fin = false;
        const auto received = quic_.read_stream(sid, st.rx_buf, drain_chunk, read_fin);
        if (read_fin) {
            st.rx_fin = true;
            break;
        }
        if (received < drain_chunk) break;
    }
    if (fin) st.rx_fin = true;

    while (st.rx_off < st.rx_buf.size()) {
        if (st.frame_phase == FramePhase::Header) {
            const auto rem = std::span(st.rx_buf).subspan(st.rx_off);
            std::uint64_t ftype = 0, flen = 0;
            const std::size_t n1 = decode_varint(rem, ftype);
            if (n1 == 0) break;
            const std::size_t n2 = decode_varint(rem.subspan(n1), flen);
            if (n2 == 0) break;
            st.rx_off += n1 + n2;
            st.frame_type = ftype;
            st.frame_remaining = flen;

            if (is_reserved_h2_frame(ftype) || ftype == frame_type::Settings ||
                ftype == frame_type::Goaway || ftype == frame_type::CancelPush ||
                ftype == frame_type::MaxPushId || ftype == frame_type::PushPromise) {
                close_h3_error(h3_error::FrameUnexpected, "control frame on request stream");
                return false;
            }
            if (ftype == frame_type::Headers) {
                if (st.phase == ReqPhase::ExpectFin) {
                    close_h3_error(h3_error::FrameUnexpected, "HEADERS after trailers");
                    return false;
                }
                if (flen > MaxRequestHeaderBlockBytes) {
                    quic_.reset_stream(sid, h3_error::ExcessiveLoad);
                    if (!st.rx_fin) quic_.stop_sending(sid, h3_error::NoError);
                    release_request_stream(sid);
                    return true;
                }
                st.frame_phase = FramePhase::Payload;
            } else if (ftype == frame_type::Data) {
                if (st.phase != ReqPhase::ExpectDataOrTrailers) {
                    close_h3_error(h3_error::FrameUnexpected, "DATA before HEADERS or after trailers");
                    return false;
                }
                // Check total size early before buffering
                if (flen > http::kMaxHttpBodyBytes ||
                    st.request.body.size() > http::kMaxHttpBodyBytes - static_cast<std::size_t>(flen)) {
                    return emit_413_and_reject(sid, st.rx_fin);
                }
                if (st.declared_length &&
                    (flen > *st.declared_length || st.request.body.size() > *st.declared_length - static_cast<std::size_t>(flen))) {
                    quic_.reset_stream(sid, h3_error::MessageError);
                    if (!st.rx_fin) quic_.stop_sending(sid, h3_error::MessageError);
                    release_request_stream(sid);
                    return true;
                }
                st.frame_phase = FramePhase::Payload;
            } else {
                // Unknown / GREASE frame on request stream: skip payload cleanly per RFC 9114 §9!
                st.frame_phase = FramePhase::SkipUnknown;
            }
        }

        if (st.frame_phase == FramePhase::SkipUnknown) {
            const std::size_t avail = st.rx_buf.size() - st.rx_off;
            const auto take = static_cast<std::size_t>(std::min<std::uint64_t>(avail, st.frame_remaining));
            st.rx_off += take;
            st.frame_remaining -= take;
            if (st.frame_remaining == 0) st.frame_phase = FramePhase::Header;
            continue;
        }

        if (st.frame_type == frame_type::Data) {
            const std::size_t avail = st.rx_buf.size() - st.rx_off;
            const auto take = static_cast<std::size_t>(std::min<std::uint64_t>(avail, st.frame_remaining));
            if (take > 0) {
                if (st.request.body.size() + take > http::kMaxHttpBodyBytes) {
                    return emit_413_and_reject(sid, st.rx_fin);
                }
                reserve_progressive_body(st.request.body, st.declared_length, st.request.body.size() + take);
                st.request.body.insert(st.request.body.end(),
                                       st.rx_buf.begin() + static_cast<std::ptrdiff_t>(st.rx_off),
                                       st.rx_buf.begin() + static_cast<std::ptrdiff_t>(st.rx_off + take));
                st.rx_off += take;
                st.frame_remaining -= take;
            }
            if (st.frame_remaining == 0) st.frame_phase = FramePhase::Header;
            continue;
        }

        // frame_type::Headers payload
        if (st.rx_buf.size() - st.rx_off < st.frame_remaining) break;
        const auto block = std::span(st.rx_buf).subspan(st.rx_off, static_cast<std::size_t>(st.frame_remaining));
        st.rx_off += static_cast<std::size_t>(st.frame_remaining);
        st.frame_remaining = 0;
        st.frame_phase = FramePhase::Header;

        const auto qst = qpack::decode_field_section(block, decoded_headers_, qpack::MaxHeaderListBytes);
        if (qst == qpack::DecodeStatus::DecompressionFailed) {
            close_h3_error(h3_error::QpackDecompressionFailed, "QPACK decompression failed");
            return false;
        }
        if (qst == qpack::DecodeStatus::LimitExceeded) {
            quic_.reset_stream(sid, h3_error::ExcessiveLoad);
            if (!st.rx_fin) quic_.stop_sending(sid, h3_error::NoError);
            release_request_stream(sid);
            return true;
        }

        if (st.phase == ReqPhase::ExpectHeaders) {
            const bool header_ends_stream = st.rx_fin && (st.rx_off == st.rx_buf.size());
            const auto pst = http::prepare_h3_request(decoded_headers_, header_ends_stream,
                                                      st.request, st.declared_length);
            if (pst == http::H2RequestStatus::BodyTooLarge) {
                return emit_413_and_reject(sid, st.rx_fin);
            }
            if (pst != http::H2RequestStatus::Ok) {
                quic_.reset_stream(sid, h3_error::MessageError);
                if (!st.rx_fin) quic_.stop_sending(sid, h3_error::MessageError);
                release_request_stream(sid);
                return true;
            }
            st.method = st.request.method;
            st.phase = ReqPhase::ExpectDataOrTrailers;
        } else {
            // Trailing HEADERS frame
            if (!is_valid_trailer_block(decoded_headers_)) {
                quic_.reset_stream(sid, h3_error::MessageError);
                if (!st.rx_fin) quic_.stop_sending(sid, h3_error::MessageError);
                release_request_stream(sid);
                return true;
            }
            st.phase = ReqPhase::ExpectFin;
        }
    }

    compact_rx_buf(st.rx_buf, st.rx_off);

    if (st.rx_fin) {
        // Verify no partial / truncated HTTP/3 frame left over at FIN (RFC 9114 §7.1)
        if (st.frame_phase != FramePhase::Header || st.rx_off < st.rx_buf.size()) {
            close_h3_error(h3_error::FrameError, "truncated H3 frame at stream FIN");
            return false;
        }
        if (st.phase == ReqPhase::ExpectHeaders) {
            quic_.reset_stream(sid, h3_error::RequestIncomplete);
            release_request_stream(sid);
            return true;
        }
        if (st.declared_length && *st.declared_length != st.request.body.size()) {
            quic_.reset_stream(sid, h3_error::MessageError);
            release_request_stream(sid);
            return true;
        }
        st.phase = ReqPhase::Dispatched;
        auto resp_opt = dispatch(sid, st.request);
        if (resp_opt) {
            const ResponseMeta meta{st.request.trace_id, {}};
            return respond_on_stream(st, std::move(*resp_opt), meta);
        }
    }
    return true;
}

bool ServerConnection::finish_datagram(std::int64_t now_ns,
                                       DispatchRef dispatch,
                                       OnStreamResetRef on_reset,
                                       FileReaderRef read_file) {
    ensure_local_uni_streams();

    quic_.drain_stream_events_into(events_scratch_);
    // Process peer unidirectional control/QPACK streams FIRST so SETTINGS is applied before bidi requests!
    for (const auto& ev : events_scratch_) {
        if ((ev.stream_id & 0x02u) != 0) {
            if (!process_peer_uni_stream(ev.stream_id, ev.fin, ev.reset_by_peer)) {
                return false;
            }
        }
    }
    for (const auto& ev : events_scratch_) {
        if ((ev.stream_id & 0x02u) == 0) {
            // Only client-initiated bidi streams (bit 0 == 0) are valid HTTP/3 requests
            if ((ev.stream_id & 0x01u) != 0) continue;
            if (ev.stop_sending_by_peer && !ev.reset_by_peer) {
                const std::size_t idx = find_req_slot(ev.stream_id);
                if (idx != kNoReqSlot && req_slots_[idx].file) {
                    if (on_reset) on_reset(ev.stream_id);
                    release_request_stream(ev.stream_id);
                    continue;
                }
            }
            if (!process_peer_bidi_stream(ev.stream_id, ev.fin, ev.reset_by_peer, dispatch, on_reset)) {
                return false;
            }
        }
    }
    (void)pump(now_ns, read_file);
    return !quic_.is_closed();
}

bool ServerConnection::on_datagram(std::span<const std::uint8_t> datagram,
                                   std::int64_t now_ns,
                                   DispatchRef dispatch,
                                   OnStreamResetRef on_reset,
                                   FileReaderRef read_file) {
    if (!quic_.on_datagram(datagram, now_ns)) return false;
    if (!quic_.accepted_datagram()) return true;
    return finish_datagram(now_ns, dispatch, on_reset, read_file);
}

bool ServerConnection::on_datagram_inplace(std::span<std::uint8_t> datagram,
                                           std::int64_t now_ns,
                                           DispatchRef dispatch,
                                           OnStreamResetRef on_reset,
                                           FileReaderRef read_file) {
    if (!quic_.on_datagram_inplace(datagram, now_ns)) return false;
    if (!quic_.accepted_datagram()) return true;
    return finish_datagram(now_ns, dispatch, on_reset, read_file);
}

bool ServerConnection::complete(std::uint64_t stream_id, http::Response response, ResponseMeta meta) {
    const std::size_t idx = find_req_slot(stream_id);
    if (idx == kNoReqSlot || req_slots_[idx].phase != ReqPhase::Dispatched || quic_.is_closed()) {
        if (response.sendfile_fd >= 0) sys::close_fd(response.sendfile_fd);
        return true;
    }
    return respond_on_stream(req_slots_[idx], std::move(response), meta);
}

bool ServerConnection::complete_file_read(std::uint64_t stream_id, const std::shared_ptr<FileRead>& read) noexcept {
    const std::size_t idx = find_req_slot(stream_id);
    if (idx == kNoReqSlot || !req_slots_[idx].file || req_slots_[idx].file->read != read) return false;
    req_slots_[idx].file->read_ready = true;
    return true;
}

std::size_t ServerConnection::pump(std::int64_t now_ns, FileReaderRef read_file) {
    file_window_retry_ns_ = 0;
    if (respond_rr_order_.empty() || quic_.is_closed() || quic_.is_draining()) return 0;
    std::size_t frames_written = 0;
    const std::size_t n = respond_rr_order_.size();
    std::array<std::uint64_t, 64> finished_sids;
    std::size_t finished_cnt = 0;
    auto mark_finished = [&](std::uint64_t sid) noexcept {
        if (finished_cnt < finished_sids.size()) finished_sids[finished_cnt++] = sid;
    };

    for (std::size_t step = 0; step < n && frames_written < 64 && finished_cnt < finished_sids.size(); ++step) {
        const std::size_t idx = (respond_rr_cursor_ + step) % n;
        const std::size_t slot_idx = respond_rr_order_[idx];
        auto& st = req_slots_[slot_idx];
        if (st.phase != ReqPhase::Responding) continue;
        const std::uint64_t sid = st.id;

        const std::size_t buffered = quic_.stream_send_buffered(sid);
        if (buffered >= StreamSendHighWater || !quic_.stream_can_send_more(sid)) {
            continue;
        }

        if (st.file) {
            auto& file = *st.file;
            if (file.still_valid && !file.still_valid()) {
                quic_.reset_stream(sid, h3_error::InternalError);
                mark_finished(sid);
                continue;
            }
            const bool paced = file.pace_bytes_per_sec > 0 && st.body_sent >= file.burst_bytes;
            if (paced && now_ns > 0 && file.next_pace_ns > now_ns) {
                continue;
            }
            const std::size_t remaining = file.length - st.body_sent;
            const std::size_t burst_remaining = (!paced && file.burst_bytes > st.body_sent)
                ? std::min(remaining, file.burst_bytes - st.body_sent) : remaining;
            // Also keep room for DATA frame header (max 16 bytes) inside QUIC stream buffer
            const std::size_t qroom = (quic::QuicConnection::MaxStreamSendBuffer > buffered + 32)
                ? (quic::QuicConnection::MaxStreamSendBuffer - buffered - 32) : 0;
            const std::size_t chunk = std::min({burst_remaining, OutboundDataFrameChunk, qroom});
            if (chunk == 0) continue;

            std::span<const std::uint8_t> payload_span{};
            if (read_file) {
                if (!file.read) {
                    if (now_ns > 0 && file_retry_ns_ > now_ns) continue;
                    // The last full frame may cross the soft high-water mark as in a single read.
                    const auto available = StreamSendHighWater - buffered;
                    const auto read_budget = ((available + OutboundDataFrameChunk - 1) / OutboundDataFrameChunk)
                        * OutboundDataFrameChunk;
                    const std::size_t window = (!paced && st.body_sent < FileReadAheadBurst)
                        ? std::min({burst_remaining, FileReadAheadBurst - st.body_sent, read_budget, qroom})
                        : 0;
                    file.read = read_file(sid, file.fd, file.offset + st.body_sent, std::max(chunk, window));
                    if (!file.read) {
                        if (now_ns > 0) file_retry_ns_ = now_ns + 5'000'000LL;
                    } else {
                        file_retry_ns_ = 0;
                    }
                    continue;
                }
                if (!file.read_ready) continue;
                const std::size_t received = file.read->received;
                if (received != file.read->length || file.read_sent >= received || received - file.read_sent > remaining) {
                    quic_.reset_stream(sid, h3_error::InternalError);
                    mark_finished(sid);
                    continue;
                }
                payload_span = std::span<const std::uint8_t>(
                    file.read->bytes.get() + file.read_sent, std::min(chunk, received - file.read_sent));
            } else {
                // Synchronous fallback for standalone unit tests without an async FileReader.
                file_scratch_.resize(chunk);
                std::size_t actual = 0;
                try {
                    actual = file.fd->pread_exact(std::span(file_scratch_).first(chunk), file.offset + st.body_sent);
                } catch (...) {
                    actual = 0;
                }
                if (actual != chunk) {
                    quic_.reset_stream(sid, h3_error::InternalError);
                    mark_finished(sid);
                    continue;
                }
                payload_span = std::span<const std::uint8_t>(file_scratch_.data(), actual);
            }

            const std::size_t actual = payload_span.size();
            const bool is_final = (st.body_sent + actual >= file.length);

            std::array<std::uint8_t, 16> fh_buf;
            const std::size_t tlen = quic::write_varint(fh_buf.data(), fh_buf.size(), frame_type::Data);
            const std::size_t llen = quic::write_varint(fh_buf.data() + tlen, fh_buf.size() - tlen, actual);
            const std::size_t queued = quic_.write_stream_pair(
                sid, std::span<const std::uint8_t>(fh_buf.data(), tlen + llen), payload_span, is_final);
            if (file.read) {
                if (file.read->length > OutboundDataFrameChunk && queued != tlen + llen + actual) {
                    quic_.reset_stream(sid, h3_error::InternalError);
                    mark_finished(sid);
                    continue;
                }
                file.read_sent += actual;
                if (file.read_sent == file.read->received) {
                    file.read.reset();
                    file.read_sent = 0;
                    file.read_ready = false;
                } else {
                    // The rest of this window has already arrived, so no worker will wake us again.
                    file_window_retry_ns_ = now_ns;
                }
            }
            st.body_sent += actual;
            ++frames_written;

            if (is_final) {
                ++streams_completed_delta_;
                mark_finished(sid);
            } else if (paced && now_ns > 0) {
                const std::int64_t delay_ns = (static_cast<std::int64_t>(actual) * 1'000'000'000LL) /
                                              static_cast<std::int64_t>(file.pace_bytes_per_sec);
                file.next_pace_ns = now_ns + std::max<std::int64_t>(delay_ns, 10'000LL);
            }
        } else {
            const auto mem = response_mem_body(st.response);
            const std::size_t remaining = (st.body_sent < mem.size()) ? (mem.size() - st.body_sent) : 0;
            if (remaining == 0) {
                ++streams_completed_delta_;
                mark_finished(sid);
                continue;
            }
            const std::size_t qroom = (quic::QuicConnection::MaxStreamSendBuffer > buffered + 32)
                ? (quic::QuicConnection::MaxStreamSendBuffer - buffered - 32) : 0;
            const std::size_t chunk = std::min<std::size_t>({remaining, OutboundDataFrameChunk, qroom});
            if (chunk == 0) continue;
            const bool is_final = (st.body_sent + chunk >= mem.size());

            std::array<std::uint8_t, 16> fh_buf;
            const std::size_t tlen = quic::write_varint(fh_buf.data(), fh_buf.size(), frame_type::Data);
            const std::size_t llen = quic::write_varint(fh_buf.data() + tlen, fh_buf.size() - tlen, chunk);
            (void)quic_.write_stream_pair(
                sid, std::span<const std::uint8_t>(fh_buf.data(), tlen + llen),
                mem.subspan(st.body_sent, chunk), is_final);
            st.body_sent += chunk;
            ++frames_written;
            if (is_final) {
                ++streams_completed_delta_;
                mark_finished(sid);
            }
        }
        respond_rr_cursor_ = (idx + 1) % n;
    }

    for (std::size_t i = 0; i < finished_cnt; ++i) {
        release_request_stream(finished_sids[i]);
    }
    return frames_written;
}

std::size_t ServerConnection::poll_transmit(std::int64_t now_ns,
                                            quic::QuicConnection::DatagramSinkRef sink,
                                            std::size_t max_datagrams,
                                            FileReaderRef read_file) {
    ensure_local_uni_streams();
    (void)pump(now_ns, read_file);
    return quic_.poll_transmit(now_ns, sink, max_datagrams);
}

std::size_t ServerConnection::poll_transmit_direct(std::int64_t now_ns,
                                                   quic::QuicConnection::DirectSlotAcquireRef acquire_slot,
                                                   quic::QuicConnection::DirectSlotCommitRef commit_slot,
                                                   std::size_t max_datagrams,
                                                   FileReaderRef read_file) {
    ensure_local_uni_streams();
    (void)pump(now_ns, read_file);
    return quic_.poll_transmit_direct(now_ns, acquire_slot, commit_slot, max_datagrams);
}

void ServerConnection::on_timeout(std::int64_t now_ns, FileReaderRef read_file) {
    quic_.on_timeout(now_ns);
    (void)pump(now_ns, read_file);
}

std::int64_t ServerConnection::next_deadline_ns() const noexcept {
    std::int64_t dl = quic_.next_deadline_ns();
    if (file_retry_ns_ > 0 && (dl == 0 || file_retry_ns_ < dl)) dl = file_retry_ns_;
    if (file_window_retry_ns_ > 0 && (dl == 0 || file_window_retry_ns_ < dl)) dl = file_window_retry_ns_;
    if (paced_file_streams_ > 0) {
        for (std::size_t slot_idx : respond_rr_order_) {
            const auto& st = req_slots_[slot_idx];
            if (st.phase == ReqPhase::Responding && st.file && st.file->next_pace_ns > 0) {
                if (dl == 0 || st.file->next_pace_ns < dl) dl = st.file->next_pace_ns;
            }
        }
    }
    return dl;
}

// =============================================================================
// ClientConnection (for in-process & loopback RFC 9114 verification)
// =============================================================================

ClientConnection::ClientConnection(const quic::QuicConnectionConfig& cfg,
                                   quic::ConnectionId local_scid,
                                   quic::ConnectionId initial_dcid,
                                   std::int64_t now_ns)
    : quic_(cfg, local_scid, initial_dcid, now_ns) {}

void ClientConnection::ensure_local_uni_streams() {
    if (local_uni_opened_ || !quic_.is_established() || quic_.is_draining() || quic_.is_closed()) return;
    local_uni_opened_ = true;

    if (auto ctrl = quic_.open_local_uni_stream()) {
        const auto bytes = build_settings_stream_bytes(65536);
        (void)quic_.write_stream(*ctrl, bytes, false);
    }
    if (auto enc = quic_.open_local_uni_stream()) {
        const std::array<std::uint8_t, 1> hdr{static_cast<std::uint8_t>(uni_stream_type::QpackEncoder)};
        (void)quic_.write_stream(*enc, hdr, false);
    }
    if (auto dec = quic_.open_local_uni_stream()) {
        const std::array<std::uint8_t, 1> hdr{static_cast<std::uint8_t>(uni_stream_type::QpackDecoder)};
        (void)quic_.write_stream(*dec, hdr, false);
    }
}

bool ClientConnection::on_datagram(std::span<const std::uint8_t> datagram, std::int64_t now_ns) {
    if (!quic_.on_datagram(datagram, now_ns)) return false;
    ensure_local_uni_streams();
    process_events();
    return !quic_.is_closed();
}

std::size_t ClientConnection::poll_transmit(std::int64_t now_ns,
                                            quic::QuicConnection::DatagramSinkRef sink,
                                            std::size_t max_datagrams) {
    ensure_local_uni_streams();
    return quic_.poll_transmit(now_ns, sink, max_datagrams);
}

std::optional<std::uint64_t> ClientConnection::send_request(
    std::string_view method,
    std::string_view authority,
    std::string_view path,
    std::span<const std::pair<std::string_view, std::string_view>> extra_headers,
    std::span<const std::uint8_t> body,
    std::span<const std::pair<std::string_view, std::string_view>> trailers,
    bool inject_grease_frame) {
    ensure_local_uni_streams();
    auto sid_opt = quic_.open_local_bidi_stream();
    if (!sid_opt) return std::nullopt;
    const std::uint64_t sid = *sid_opt;

    std::vector<std::uint8_t> qpack_hdrs;
    qpack::RequestEncoder enc(qpack_hdrs);
    if (!enc.begin(method, "https", authority, path)) return std::nullopt;
    for (const auto& [k, v] : extra_headers) {
        if (!enc.append(k, v)) return std::nullopt;
    }

    std::vector<std::uint8_t> wire;
    if (inject_grease_frame) {
        // RFC 9114 §9 GREASE frame type: 0x1f * 3 + 0x21 = 0x7E
        append_h3_frame_header(wire, 0x7Eu, 4);
        wire.insert(wire.end(), {0xDEu, 0xADu, 0xBEu, 0xEFu});
    }
    append_h3_frame_header(wire, frame_type::Headers, qpack_hdrs.size());
    wire.insert(wire.end(), qpack_hdrs.begin(), qpack_hdrs.end());

    if (!body.empty()) {
        append_h3_frame_header(wire, frame_type::Data, body.size());
        wire.insert(wire.end(), body.begin(), body.end());
    }

    if (!trailers.empty()) {
        std::vector<std::uint8_t> tb;
        tb.push_back(0x00u);
        tb.push_back(0x00u);
        // Simple literal name/value encoding for trailer test frames
        for (const auto& [k, v] : trailers) {
            if (k.size() < 7) {
                tb.push_back(static_cast<std::uint8_t>(0x20u | k.size()));
            } else {
                tb.push_back(0x27u);
                std::size_t rem = k.size() - 7;
                while (rem >= 128) { tb.push_back(static_cast<std::uint8_t>((rem & 0x7Fu) | 0x80u)); rem >>= 7; }
                tb.push_back(static_cast<std::uint8_t>(rem));
            }
            tb.insert(tb.end(), reinterpret_cast<const std::uint8_t*>(k.data()),
                      reinterpret_cast<const std::uint8_t*>(k.data() + k.size()));
            if (v.size() < 127) {
                tb.push_back(static_cast<std::uint8_t>(v.size()));
            } else {
                tb.push_back(0x7Fu);
                std::size_t rem = v.size() - 127;
                while (rem >= 128) { tb.push_back(static_cast<std::uint8_t>((rem & 0x7Fu) | 0x80u)); rem >>= 7; }
                tb.push_back(static_cast<std::uint8_t>(rem));
            }
            tb.insert(tb.end(), reinterpret_cast<const std::uint8_t*>(v.data()),
                      reinterpret_cast<const std::uint8_t*>(v.data() + v.size()));
        }
        append_h3_frame_header(wire, frame_type::Headers, tb.size());
        wire.insert(wire.end(), tb.begin(), tb.end());
    }

    // Write in bounded chunks if larger than MaxStreamSendBuffer, else one shot
    if (wire.size() <= quic::QuicConnection::MaxStreamSendBuffer) {
        if (quic_.write_stream(sid, wire, true) != wire.size()) return std::nullopt;
    } else {
        return std::nullopt;
    }
    streams_.emplace(sid, ClientStream{});
    return sid;
}

bool ClientConnection::send_grease_uni_stream() {
    ensure_local_uni_streams();
    auto sid = quic_.open_local_uni_stream();
    if (!sid) return false;
    std::vector<std::uint8_t> data;
    append_varint(data, 0x21u + 0x1Fu * 5); // GREASE uni stream type
    data.insert(data.end(), {1, 2, 3, 4, 5, 6, 7, 8});
    return quic_.write_stream(*sid, data, true) == data.size();
}

void ClientConnection::process_events() {
    quic_.drain_stream_events_into(events_scratch_);
    for (const auto& ev : events_scratch_) {
        if ((ev.stream_id & 0x02u) != 0) {
            auto& u = peer_uni_[ev.stream_id];
            bool fin = ev.fin;
            (void)quic_.read_stream(ev.stream_id, u.rx_buf, 65536, fin);
            if (u.kind == 0 && u.rx_off < u.rx_buf.size()) {
                std::uint64_t stype = 0;
                const std::size_t n = decode_varint(std::span(u.rx_buf).subspan(u.rx_off), stype);
                if (n > 0) {
                    u.rx_off += n;
                    if (stype == uni_stream_type::Control) u.kind = 1;
                    else if (stype == uni_stream_type::QpackEncoder) u.kind = 2;
                    else if (stype == uni_stream_type::QpackDecoder) u.kind = 3;
                    else u.kind = 4;
                }
            }
            if (u.kind == 1) {
                while (u.rx_off < u.rx_buf.size()) {
                    if (u.frame_phase == 0) {
                        const auto rem = std::span(u.rx_buf).subspan(u.rx_off);
                        std::uint64_t ft = 0, fl = 0;
                        const std::size_t n1 = decode_varint(rem, ft);
                        if (n1 == 0) break;
                        const std::size_t n2 = decode_varint(rem.subspan(n1), fl);
                        if (n2 == 0) break;
                        u.rx_off += n1 + n2;
                        u.frame_type = ft;
                        u.frame_remaining = fl;
                        u.frame_phase = 1;
                    }
                    if (u.rx_buf.size() - u.rx_off < u.frame_remaining) break;
                    const auto payload = std::span(u.rx_buf).subspan(u.rx_off, static_cast<std::size_t>(u.frame_remaining));
                    u.rx_off += static_cast<std::size_t>(u.frame_remaining);
                    u.frame_remaining = 0;
                    u.frame_phase = 0;
                    if (u.frame_type == frame_type::Settings) {
                        peer_settings_received_ = true;
                    } else if (u.frame_type == frame_type::Goaway) {
                        std::uint64_t gid = 0;
                        if (decode_varint(payload, gid) > 0) peer_goaway_id_ = gid;
                    }
                }
                compact_rx_buf(u.rx_buf, u.rx_off);
            }
            continue;
        }

        auto it = streams_.find(ev.stream_id);
        if (it == streams_.end()) continue;
        auto& cs = it->second;
        if (ev.reset_by_peer) {
            cs.view.reset = true;
            cs.view.reset_error_code = ev.peer_error_code;
            continue;
        }
        bool fin = ev.fin;
        for (int r = 0; r < 8; ++r) {
            const std::size_t before = cs.rx_buf.size();
            bool f = false;
            (void)quic_.read_stream(ev.stream_id, cs.rx_buf, 65536, f);
            if (f) fin = true;
            if (cs.rx_buf.size() == before) break;
        }
        while (cs.rx_off < cs.rx_buf.size()) {
            if (cs.frame_phase == 0) {
                const auto rem = std::span(cs.rx_buf).subspan(cs.rx_off);
                std::uint64_t ft = 0, fl = 0;
                const std::size_t n1 = decode_varint(rem, ft);
                if (n1 == 0) break;
                const std::size_t n2 = decode_varint(rem.subspan(n1), fl);
                if (n2 == 0) break;
                cs.rx_off += n1 + n2;
                cs.frame_type = ft;
                cs.frame_remaining = fl;
                cs.frame_phase = (ft == frame_type::Headers || ft == frame_type::Data) ? 1 : 2;
            }
            if (cs.frame_phase == 2) {
                const auto take = static_cast<std::size_t>(
                    std::min<std::uint64_t>(cs.rx_buf.size() - cs.rx_off, cs.frame_remaining));
                cs.rx_off += take;
                cs.frame_remaining -= take;
                if (cs.frame_remaining == 0) cs.frame_phase = 0;
                continue;
            }
            if (cs.frame_type == frame_type::Data) {
                const auto take = static_cast<std::size_t>(
                    std::min<std::uint64_t>(cs.rx_buf.size() - cs.rx_off, cs.frame_remaining));
                cs.view.body.insert(cs.view.body.end(),
                                    cs.rx_buf.begin() + static_cast<std::ptrdiff_t>(cs.rx_off),
                                    cs.rx_buf.begin() + static_cast<std::ptrdiff_t>(cs.rx_off + take));
                cs.rx_off += take;
                cs.frame_remaining -= take;
                if (cs.frame_remaining == 0) cs.frame_phase = 0;
                continue;
            }
            // HEADERS
            if (cs.rx_buf.size() - cs.rx_off < cs.frame_remaining) break;
            const auto block = std::span(cs.rx_buf).subspan(cs.rx_off, static_cast<std::size_t>(cs.frame_remaining));
            cs.rx_off += static_cast<std::size_t>(cs.frame_remaining);
            cs.frame_remaining = 0;
            cs.frame_phase = 0;
            std::vector<qpack::Header> hdrs;
            if (qpack::decode_field_section(block, hdrs) == qpack::DecodeStatus::Ok) {
                for (auto& h : hdrs) {
                    if (h.name == ":status") {
                        int code = 0;
                        (void)std::from_chars(h.value.data(), h.value.data() + h.value.size(), code);
                        cs.view.status = code;
                    } else {
                        cs.view.headers.push_back(std::move(h));
                    }
                }
                cs.view.headers_received = true;
            }
        }
        compact_rx_buf(cs.rx_buf, cs.rx_off);
        if (fin) cs.view.complete = true;
    }
}

const ClientConnection::ResponseView* ClientConnection::response(std::uint64_t stream_id) const noexcept {
    auto it = streams_.find(stream_id);
    return (it != streams_.end()) ? &it->second.view : nullptr;
}

} // namespace fsus::http3
