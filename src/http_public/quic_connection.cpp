module fsus.quic.connection;

import std;
import fsus.types;
import fsus.secure_mem;
import fsus.crypto;
import fsus.drbg;
import fsus.http.types;
import fsus.quic.wire;
import fsus.quic.crypto;
import fsus.quic.tls;

namespace fsus::quic {

namespace {

// A reactor may reuse one cleared allocation for a complete inline response
// (64 KiB DATA plus room for framing and headers). Never pin a response owner.
constexpr std::size_t kMaxSpareSendBytes = 96 * 1024;
struct SpareSendAlloc {
    std::unique_ptr<std::uint8_t[]> ptr;
    std::size_t cap = 0;
};
thread_local SpareSendAlloc spare_send_buffer;

constexpr std::uint64_t kPacketThreshold = 3;
// RFC 9001 §6.6, for both AES-128-GCM and AES-256-GCM.
constexpr std::uint64_t kSealsPerKey = 1ULL << 23;
constexpr std::uint64_t kFailedOpensPerConnection = 1ULL << 52;
constexpr auto kAwaitKeyAck = std::numeric_limits<std::int64_t>::max();
constexpr std::size_t kMaxRxRanges = 32;
constexpr std::int64_t kGranularityNs = 1'000'000LL; // 1 ms
constexpr std::int64_t kMaxAckDelayNs = 25'000'000LL; // 25 ms
constexpr std::size_t kMaxCryptoReasmBytes = 64 * 1024;
constexpr std::size_t kMaxStreamRxRanges = 4096;

inline EncryptionLevel space_to_level(std::size_t space) noexcept {
    if (space == 0) return EncryptionLevel::Initial;
    if (space == 1) return EncryptionLevel::Handshake;
    return EncryptionLevel::Application;
}

inline void merge_rx_range(std::vector<AckRange>& ranges, std::uint64_t pn) {
    // Keep ranges sorted descending by largest PN and merge adjacent/overlapping ranges.
    for (std::size_t i = 0; i < ranges.size(); ++i) {
        if (pn >= ranges[i].smallest && pn <= ranges[i].largest) return;
        if (pn == ranges[i].largest + 1) {
            ranges[i].largest = pn;
            if (i > 0 && ranges[i - 1].smallest <= ranges[i].largest + 1) {
                ranges[i - 1].smallest = std::min(ranges[i - 1].smallest, ranges[i].smallest);
                ranges.erase(ranges.begin() + static_cast<std::ptrdiff_t>(i));
            }
            return;
        }
        if (ranges[i].smallest > 0 && pn == ranges[i].smallest - 1) {
            ranges[i].smallest = pn;
            if (i + 1 < ranges.size() && ranges[i + 1].largest + 1 >= ranges[i].smallest) {
                ranges[i].smallest = std::min(ranges[i].smallest, ranges[i + 1].smallest);
                ranges.erase(ranges.begin() + static_cast<std::ptrdiff_t>(i + 1));
            }
            return;
        }
        if (pn > ranges[i].largest) {
            ranges.insert(ranges.begin() + static_cast<std::ptrdiff_t>(i), AckRange{pn, pn});
            if (ranges.size() > kMaxRxRanges) ranges.pop_back();
            return;
        }
    }
    if (ranges.size() < kMaxRxRanges) ranges.push_back(AckRange{pn, pn});
}

} // namespace

QuicConnection::QuicConnection(
    QuicConnectionConfig cfg, ConnectionId local_scid, ConnectionId client_initial_dcid,
    ConnectionId client_scid, std::int64_t now_ns)
    : cfg_(std::move(cfg)),
      local_scid_(local_scid),
      peer_cid_(client_scid),
      original_dcid_(client_initial_dcid) {
    cfg_.role = QuicRole::Server;
    init_common(now_ns);

    local_tp_.original_destination_connection_id = original_dcid_;
    local_tp_.initial_source_connection_id = local_scid_;
    local_tp_.stateless_reset_token = stateless_reset_token_;

    TlsServerConfig scfg{};
    scfg.identity = cfg_.tls_identity;
    scfg.alpn = cfg_.alpn;
    scfg.local_transport_params = local_tp_;
    scfg.pq_only = cfg_.tls_pq_only;
    scfg.defer_client_hello = cfg_.async_client_hello;
    tls_server_ = std::make_unique<Tls13QuicServer>(std::move(scfg));

    const auto ik = derive_initial_keys(original_dcid_.span());
    spaces_[SpaceInitial].rx_keys = ik.client;
    spaces_[SpaceInitial].tx_keys = ik.server;
    next_local_bidi_id_ = 1; // Server-initiated bidi: 1, 5, 9, ...
    next_local_uni_id_ = 3;  // Server-initiated uni:  3, 7, 11, ...
}

QuicConnection::QuicConnection(
    QuicConnectionConfig cfg, ConnectionId local_scid, ConnectionId server_initial_dcid, std::int64_t now_ns)
    : cfg_(std::move(cfg)),
      local_scid_(local_scid),
      peer_cid_(server_initial_dcid),
      original_dcid_(server_initial_dcid) {
    cfg_.role = QuicRole::Client;
    peer_address_validated_ = true;
    init_common(now_ns);

    local_tp_.initial_source_connection_id = local_scid_;

    TlsClientConfig ccfg{};
    ccfg.sni = cfg_.client_sni;
    ccfg.alpn = cfg_.alpn;
    ccfg.preferred_cipher = cfg_.client_preferred_cipher;
    ccfg.key_share_group = cfg_.client_key_share_group;
    ccfg.local_transport_params = local_tp_;
    ccfg.pq_only = cfg_.tls_pq_only;
    ccfg.resumption_ticket = cfg_.resumption_ticket;
    tls_client_ = std::make_unique<Tls13QuicClient>(std::move(ccfg));

    const auto ik = derive_initial_keys(original_dcid_.span());
    spaces_[SpaceInitial].tx_keys = ik.client;
    spaces_[SpaceInitial].rx_keys = ik.server;
    next_local_bidi_id_ = 0; // Client-initiated bidi: 0, 4, 8, ...
    next_local_uni_id_ = 2;  // Client-initiated uni:  2, 6, 10, ...

    TlsClientOutput cout{};
    if (tls_client_->start(cout) && !cout.initial_crypto.empty()) {
        spaces_[SpaceInitial].tx_crypto.insert(
            spaces_[SpaceInitial].tx_crypto.end(), cout.initial_crypto.begin(), cout.initial_crypto.end());
    }
}

void QuicConnection::init_common(std::int64_t now_ns) {
    created_ns_ = now_ns;
    last_activity_ns_ = now_ns;
    last_bdp_eval_ns_ = now_ns;
    drbg::fill_random(stateless_reset_token_);

    max_peer_bidi_streams_ = std::clamp<std::uint64_t>(cfg_.max_concurrent_bidi_streams, 4, 256);
    max_peer_uni_streams_ = std::clamp<std::uint64_t>(cfg_.max_concurrent_uni_streams, 4, 64);

    local_tp_.max_idle_timeout_ms = cfg_.max_idle_timeout_ms;
    local_tp_.max_udp_payload_size = std::clamp<std::size_t>(cfg_.max_udp_payload_size, 1200, MaxUdpDatagramBytes);
    local_tp_.initial_max_data = InitialConnRecvWindow;
    local_tp_.initial_max_stream_data_bidi_local = InitialStreamRecvWindow;
    local_tp_.initial_max_stream_data_bidi_remote = InitialStreamRecvWindow;
    local_tp_.initial_max_stream_data_uni = InitialStreamRecvWindow;
    local_tp_.initial_max_streams_bidi = max_peer_bidi_streams_;
    local_tp_.initial_max_streams_uni = max_peer_uni_streams_;
    local_tp_.ack_delay_exponent = 3;
    local_tp_.max_ack_delay_ms = 25;
    local_tp_.active_connection_id_limit = 4;
}

bool QuicConnection::offer_registered_cid(const ConnectionId& cid) {
    if (cfg_.role != QuicRole::Server || !is_established() || !spare_scid_.empty() ||
        cid.empty() || cid.len != local_scid_.len || cid == local_scid_ || cid == original_dcid_ ||
        !peer_tp_ready_ || peer_tp_.active_connection_id_limit < 2) return false;
    drbg::fill_random(spare_reset_token_);
    spare_scid_ = cid;
    send_new_cid_ = true;
    return true;
}

bool QuicConnection::rotate_peer_cid() noexcept {
    if (!is_established() || spare_peer_cid_.empty() || peer_cid_rotated_) return false;
    peer_cid_ = spare_peer_cid_;
    peer_cid_rotated_ = true;
    return true;
}

const std::string& QuicConnection::peer_sni() const noexcept {
    static const std::string empty;
    return tls_server_ ? tls_server_->client_sni() : empty;
}

const std::string& QuicConnection::negotiated_alpn() const noexcept {
    static const std::string empty;
    if (tls_server_) return tls_server_->negotiated_alpn();
    if (tls_client_) return tls_client_->negotiated_alpn();
    return empty;
}

bool QuicConnection::resumed_psk() const noexcept {
    if (tls_server_) return tls_server_->resumed_psk();
    return tls_client_ ? tls_client_->resumed_psk() : false;
}

std::optional<tls::Tls13SessionTicket> QuicConnection::take_received_ticket() noexcept {
    return tls_client_ ? tls_client_->take_received_ticket() : std::nullopt;
}

QuicConnectionStats QuicConnection::stats() const noexcept {
    return QuicConnectionStats{
        .packets_in = stat_packets_in_,
        .packets_out = stat_packets_out_,
        .packets_lost = stat_packets_lost_,
        .bytes_in = stat_bytes_in_,
        .bytes_out = stat_bytes_out_,
        .bdp_window_grows = bdp_window_grows_total_,
        .smoothed_rtt_ns = smoothed_rtt_ns_,
        .min_rtt_ns = min_rtt_ns_,
        .cwnd_bytes = cwnd_,
        .bytes_in_flight = bytes_in_flight_,
        .recovery_packets = spaces_[SpaceApp].sent_packets.live_count,
        .recovery_slots = spaces_[SpaceApp].sent_packets.slots.size(),
        .key_updates = key_updates_,
        .failed_auth = failed_auth_,
    };
}

bool QuicConnection::is_local_stream(std::uint64_t stream_id) const noexcept {
    const bool client_init = (stream_id & 1ULL) == 0;
    return (cfg_.role == QuicRole::Client) ? client_init : !client_init;
}

std::int64_t QuicConnection::effective_idle_timeout_ns() const noexcept {
    std::uint64_t ms = local_tp_.max_idle_timeout_ms;
    if (peer_tp_ready_ && peer_tp_.max_idle_timeout_ms > 0) {
        ms = (ms == 0) ? peer_tp_.max_idle_timeout_ms : std::min(ms, peer_tp_.max_idle_timeout_ms);
    }
    if (ms == 0) ms = 30'000;
    std::int64_t base_ns = static_cast<std::int64_t>(ms) * 1'000'000LL;
    if (cfg_.adaptive_transport) {
        if (pressure_ == http::ServerPressureLevel::High) {
            base_ns = std::min(base_ns, std::max<std::int64_t>(1'000'000'000LL, base_ns / 4));
        } else if (pressure_ == http::ServerPressureLevel::Elevated) {
            base_ns = std::min(base_ns, std::max<std::int64_t>(1'000'000'000LL, base_ns / 2));
        }
    }
    // RFC 9000 §10.1: Idle timeout is at least 3x current PTO.
    return std::max(base_ns, 3 * base_pto_ns(SpaceApp));
}

void QuicConnection::apply_pressure(http::ServerPressureLevel level) noexcept {
    pressure_ = level;
    if (!cfg_.adaptive_transport) return;
    if (level == http::ServerPressureLevel::High) {
        target_stream_recv_window_ = InitialStreamRecvWindow;
        target_conn_recv_window_ = InitialConnRecvWindow;
    }
}

void QuicConnection::set_transport_error(std::uint64_t code, std::uint64_t frame_type, std::string_view reason) {
    if (state_ == QuicState::Closed || state_ == QuicState::Draining) return;
    close(false, code, reason);
    close_frame_type_ = frame_type;
}

void QuicConnection::close(bool is_application, std::uint64_t error_code, std::string_view reason) {
    if (is_closed() || is_draining()) return;
    // RFC 9000 §10.2.3: the peer can have retired Handshake keys while
    // its HANDSHAKE_DONE is still in transit. Cover both encryption levels.
    for (std::size_t s = handshake_confirmed_ ? SpaceApp : SpaceInitial; s < NumSpaces; ++s) {
        if (!spaces_[s].discarded && spaces_[s].tx_keys.ready) close_spaces_ |= 1u << s;
    }
    close_is_app_ = is_application;
    close_error_code_ = error_code;
    close_frame_type_ = 0;
    close_reason_.assign(reason);
    state_ = QuicState::Draining;
    const std::int64_t pto = smoothed_rtt_ns_ + std::max<std::int64_t>(4 * rttvar_ns_, kGranularityNs);
    drain_until_ns_ = last_activity_ns_ + std::max<std::int64_t>(3 * pto, 50'000'000LL);
}

void QuicConnection::apply_peer_transport_params(const TransportParameters& tp) {
    peer_tp_ = tp;
    peer_tp_ready_ = true;
    conn_tx_max_data_ = std::max(conn_tx_max_data_, tp.initial_max_data);
    peer_max_bidi_streams_ = std::max(peer_max_bidi_streams_, tp.initial_max_streams_bidi);
    peer_max_uni_streams_ = std::max(peer_max_uni_streams_, tp.initial_max_streams_uni);
    if (tp.max_udp_payload_size >= 1200) {
        max_datagram_size_ = std::clamp<std::size_t>(
            static_cast<std::size_t>(tp.max_udp_payload_size), 1200, DefaultMaxUdpPayload);
        pmtud_max_target_ = std::clamp<std::size_t>(
            static_cast<std::size_t>(tp.max_udp_payload_size),
            1200,
            std::min<std::size_t>(static_cast<std::size_t>(local_tp_.max_udp_payload_size), MaxUdpDatagramBytes));
    }
    for (std::size_t i = 0; i < stream_slots_.size(); ++i) {
        const std::uint64_t sid = stream_slots_.id(i);
        if (sid == StreamSlots<StreamState>::empty) continue;
        auto& st = stream_slots_[i];
        if (st.tx_max_data == 0) {
            if (is_bidi_stream(sid)) {
                st.tx_max_data = is_local_stream(sid)
                    ? tp.initial_max_stream_data_bidi_remote
                    : tp.initial_max_stream_data_bidi_local;
            } else if (is_local_stream(sid)) {
                st.tx_max_data = tp.initial_max_stream_data_uni;
            }
            if (st.tx_max_data > 0 && st.tx_next_off < st.tx_ack_base_off + st.tx_buf.size()) {
                mark_stream_tx_ready(st);
            }
        }
    }
}

void QuicConnection::discard_space(PnSpace space) noexcept {
    auto& sp = spaces_[space];
    if (sp.discarded) return;
    sp.sent_packets.retire_range(0, sp.next_tx_pn, [&](const SentPacket& pkt) {
        bytes_in_flight_ -= pkt.bytes;
        return true;
    });
    if (space == SpaceApp) {
        for (std::size_t i = 0; i < stream_slots_.size(); ++i) {
            if (stream_slots_.id(i) != StreamSlots<StreamState>::empty) stream_slots_[i].in_flight_chunks = 0;
        }
    }
    sp.sent_packets = {};
    probe_packets_[space] = 0;
    sp.ack_eliciting_in_flight = 0;
    sp.last_ack_eliciting_sent_ns = 0;
    sp.tx_crypto_retransmit.clear();
    sp.sent_crypto_ranges.clear();
    sp.rx_crypto_reasm.clear();
    sp.rx_ranges.clear();
    sp.tx_keys.wipe();
    sp.rx_keys.wipe();
    sp.ack_needed = false;
    sp.loss_time_ns = 0;
    sp.discarded = true;
}

bool QuicConnection::on_datagram(std::span<const std::uint8_t> datagram, std::int64_t now_ns) {
    if (is_closed() || is_draining() || datagram.empty()) {
        accepted_datagram_ = false;
        return state_ != QuicState::Closed;
    }

    // Uninitialized stack scratch avoids zero-fill on every datagram for non-mutable callers.
    std::array<std::uint8_t, MaxUdpDatagramBytes> local_copy;
    std::vector<std::uint8_t> big_copy;
    std::span<std::uint8_t> work;
    if (datagram.size() <= local_copy.size()) [[likely]] {
        std::memcpy(local_copy.data(), datagram.data(), datagram.size());
        work = std::span(local_copy).first(datagram.size());
    } else {
        big_copy.assign(datagram.begin(), datagram.end());
        work = big_copy;
    }
    return on_datagram_inplace(work, now_ns);
}

bool QuicConnection::on_datagram_inplace(std::span<std::uint8_t> work, std::int64_t now_ns) {
    accepted_datagram_ = false;
    if (is_closed() || is_draining() || work.empty()) return !is_closed();

    expire_previous_keys(now_ns);
    stat_bytes_in_ += work.size();

    std::array<std::uint8_t, MaxUdpDatagramBytes> pt_stack;
    std::vector<std::uint8_t> pt_heap;

    std::size_t off = 0;
    while (off < work.size()) {
        auto slice = work.subspan(off);
        ParsedPacketHeader hdr{UninitTag{}};
        if (!parse_packet_header(slice, local_scid_.len, hdr)) break;
        if (hdr.payload_end == 0 || hdr.payload_end > slice.size()) break;
        auto pkt = slice.first(hdr.payload_end);
        off += hdr.payload_end;

        if (hdr.type == PacketType::VersionNegotiation || hdr.type == PacketType::Retry || hdr.type == PacketType::ZeroRtt) {
            continue;
        }

        PnSpace space = SpaceApp;
        if (hdr.type == PacketType::Initial) {
            if (hdr.version != QuicVersion1) continue;
            space = SpaceInitial;
        } else if (hdr.type == PacketType::Handshake) {
            if (hdr.version != QuicVersion1) continue;
            space = SpaceHandshake;
        } else {
            // RFC 9001 §5.7: the server derives 1-RTT keys before verifying
            // Client Finished. A reordered packet must wait for retransmission.
            // Check per packet so a coalesced Finished can establish the connection.
            if (!is_established() || !accepts_app_cid(hdr.dcid)) continue;
            space = SpaceApp;
        }

        auto& sp = spaces_[space];
        if (sp.discarded || !sp.rx_keys.ready) continue;

        const std::uint64_t largest_seen = sp.largest_rx_pn.value_or(0);
        UnprotectedHeaderInfo uinfo{};
        if (!remove_header_protection(sp.rx_keys, pkt, hdr.pn_offset, largest_seen, uinfo)) {
            continue;
        }

        // Never process an already accepted packet number twice. A duplicate cannot
        // advance address validation, reset PTO or extend the idle deadline.
        if (sp.largest_rx_pn && uinfo.packet_number <= *sp.largest_rx_pn) [[unlikely]] {
            if (uinfo.packet_number < sp.rx_floor || std::ranges::any_of(sp.rx_ranges, [&](const AckRange& r) {
                    return uinfo.packet_number >= r.smallest && uinfo.packet_number <= r.largest;
                })) continue;
        }

        std::span<std::uint8_t> pt_dst;
        if (pkt.size() <= pt_stack.size()) [[likely]] {
            pt_dst = pt_stack;
        } else {
            pt_heap.resize(pkt.size());
            pt_dst = pt_heap;
        }

        std::size_t payload_len = 0;
        // RFC 9001 §§6.2–6.5. Select one precomputed key and attempt one open.
        // Never derive a phase from the unauthenticated header bit on demand.
        const bool changed_phase = space == SpaceApp && uinfo.key_phase != rx_key_phase_;
        const bool previous = changed_phase && prev_rx_app_keys_.ready &&
            sp.largest_rx_pn && uinfo.packet_number < *sp.largest_rx_pn;
        const auto& keys = !changed_phase ? sp.rx_keys : (previous ? prev_rx_app_keys_ : next_rx_app_keys_);
        if (!decrypt_packet_payload_to(keys, pkt, uinfo, pt_dst, payload_len)) [[unlikely]] {
            account_auth_failure();
            if (is_closed()) return false;
            continue;
        }
        if (changed_phase) [[unlikely]] {
            if (previous) {
                if (uinfo.packet_number >= rx_key_min_pn_) {
                    set_transport_error(transport_error::KeyUpdateError, 0, "old phase above new packet");
                    return false;
                }
                rx_key_floor_ = std::max(rx_key_floor_, uinfo.packet_number + 1);
            } else {
                if (!newer_path_packet(uinfo.packet_number)) {
                    set_transport_error(transport_error::KeyUpdateError, 0, "nonmonotonic key update");
                    return false;
                }
                rx_key_floor_ = sp.largest_rx_pn ? *sp.largest_rx_pn + 1 : 0;
                rx_key_min_pn_ = uinfo.packet_number;
                prev_rx_app_keys_ = std::move(sp.rx_keys);
                prev_rx_until_ns_ = now_ns + 3 * base_pto_ns(SpaceApp);
                sp.rx_keys = std::move(next_rx_app_keys_);
                next_rx_app_keys_ = derive_next_key_phase(sp.rx_keys);
                rx_key_phase_ = uinfo.key_phase;
                if (tx_key_phase_ != rx_key_phase_) rotate_tx_keys();
            }
        } else if (space == SpaceApp && uinfo.packet_number < rx_key_min_pn_) [[unlikely]] {
            if (uinfo.packet_number < rx_key_floor_) {
                set_transport_error(transport_error::KeyUpdateError, 0, "overlapping key phases");
                return false;
            }
            rx_key_min_pn_ = uinfo.packet_number;
        }
        if (space == SpaceInitial && cfg_.role == QuicRole::Client && peer_cid_ == original_dcid_ && !hdr.scid.empty()) {
            peer_cid_ = hdr.scid;
        }

        bool ack_eliciting = false;
        std::uint8_t ack_urgency = 0; // 0=normal, 1=fin(thresh 2), 2=probe(immediate)
        if (!process_decrypted_payload(space, hdr.dcid, pt_dst.first(payload_len), now_ns, ack_eliciting, ack_urgency)) {
            return false;
        }

        accepted_datagram_ = true;
        ++stat_packets_in_;
        last_activity_ns_ = now_ns;
        if (is_draining()) return true; // CONNECTION_CLOSE ends the whole datagram.

        if (cfg_.role == QuicRole::Server && space == SpaceHandshake) {
            // Validate the address after authenticating and processing a new Handshake packet.
            peer_address_validated_ = true;
            // RFC 9001 §§4.9.1–4.9.2: retire each space at its receive-side transition.
            discard_space(SpaceInitial);
            if (handshake_confirmed_) {
                discard_space(SpaceHandshake);
                continue;
            }
        }
        record_rx_pn(space, uinfo.packet_number, ack_eliciting, ack_urgency, payload_len, now_ns);
    }

    if (accepted_datagram_) {
        if (!peer_address_validated_) pre_val_bytes_rx_ += work.size();
        arm_loss_and_pto_timers();
    }
    return state_ != QuicState::Closed;
}

bool QuicConnection::on_datagrams_1rtt_batch(
    std::span<const std::span<std::uint8_t>> datagrams,
    std::int64_t now_ns) {
    accepted_datagram_ = false;
    if (is_closed() || is_draining() || datagrams.empty()) return !is_closed();
    auto& sp = spaces_[SpaceApp];
    if (!is_established() || sp.discarded || !sp.rx_keys.ready) return true;

    expire_previous_keys(now_ns);
    const std::size_t cid_len = local_scid_.len;
    const std::size_t pn_offset = 1 + cid_len;

    std::array<std::uint8_t, MaxUdpDatagramBytes> pt_stack;
    std::vector<std::uint8_t> pt_heap;
    bool any_accepted = false;

    for (std::size_t base = 0; base < datagrams.size(); base += 8) {
        const std::size_t chunk_n = std::min<std::size_t>(8, datagrams.size() - base);
        alignas(16) std::uint8_t samples[8 * 16];
        alignas(16) std::uint8_t masks[8 * 16];
        std::array<std::size_t, 8> valid_idx;
        std::array<ConnectionId, 8> dcids;
        std::size_t k = 0;

        for (std::size_t j = 0; j < chunk_n; ++j) {
            const auto dg = datagrams[base + j];
            stat_bytes_in_ += dg.size();
            if (dg.size() < pn_offset + 20) continue;
            if ((dg[0] & 0xC0u) != 0x40u) continue;
            ConnectionId dcid{UninitTag{}};
            if (!accepts_app_cid_bytes(dg.data() + 1, cid_len, dcid)) continue;
            std::memcpy(samples + k * 16, dg.data() + pn_offset + 4, 16);
            valid_idx[k] = base + j;
            dcids[k] = dcid;
            ++k;
        }
        if (k == 0) continue;

        // RFC 9001 §6.1: Header Protection key never changes across 1-RTT key updates.
        sp.rx_keys.hp.encrypt_blocks_ecb(samples, masks, k);

        for (std::size_t j = 0; j < k; ++j) {
            auto pkt = datagrams[valid_idx[j]];
            const std::uint64_t largest_seen = sp.largest_rx_pn.value_or(0);
            UnprotectedHeaderInfo uinfo{};
            if (!remove_header_protection_with_mask(
                    pkt, pn_offset, largest_seen,
                    std::span<const std::uint8_t, 5>(masks + j * 16, 5), uinfo)) {
                continue;
            }

            if (sp.largest_rx_pn && uinfo.packet_number <= *sp.largest_rx_pn) [[unlikely]] {
                if (uinfo.packet_number < sp.rx_floor || std::ranges::any_of(sp.rx_ranges, [&](const AckRange& r) {
                        return uinfo.packet_number >= r.smallest && uinfo.packet_number <= r.largest;
                    })) continue;
            }

            std::span<std::uint8_t> pt_dst;
            if (pkt.size() <= pt_stack.size()) [[likely]] {
                pt_dst = pt_stack;
            } else {
                pt_heap.resize(pkt.size());
                pt_dst = pt_heap;
            }

            std::size_t payload_len = 0;
            const bool changed_phase = uinfo.key_phase != rx_key_phase_;
            const bool previous = changed_phase && prev_rx_app_keys_.ready &&
                sp.largest_rx_pn && uinfo.packet_number < *sp.largest_rx_pn;
            const auto& keys = !changed_phase ? sp.rx_keys : (previous ? prev_rx_app_keys_ : next_rx_app_keys_);
            if (!decrypt_packet_payload_to(keys, pkt, uinfo, pt_dst, payload_len)) [[unlikely]] {
                account_auth_failure();
                if (is_closed()) {
                    accepted_datagram_ = any_accepted;
                    return false;
                }
                continue;
            }
            if (changed_phase) [[unlikely]] {
                if (previous) {
                    if (uinfo.packet_number >= rx_key_min_pn_) {
                        set_transport_error(transport_error::KeyUpdateError, 0, "old phase above new packet");
                        accepted_datagram_ = any_accepted;
                        return false;
                    }
                    rx_key_floor_ = std::max(rx_key_floor_, uinfo.packet_number + 1);
                } else {
                    if (!newer_path_packet(uinfo.packet_number)) {
                        set_transport_error(transport_error::KeyUpdateError, 0, "nonmonotonic key update");
                        accepted_datagram_ = any_accepted;
                        return false;
                    }
                    rx_key_floor_ = sp.largest_rx_pn ? *sp.largest_rx_pn + 1 : 0;
                    rx_key_min_pn_ = uinfo.packet_number;
                    prev_rx_app_keys_ = std::move(sp.rx_keys);
                    prev_rx_until_ns_ = now_ns + 3 * base_pto_ns(SpaceApp);
                    sp.rx_keys = std::move(next_rx_app_keys_);
                    next_rx_app_keys_ = derive_next_key_phase(sp.rx_keys);
                    rx_key_phase_ = uinfo.key_phase;
                    if (tx_key_phase_ != rx_key_phase_) rotate_tx_keys();
                }
            } else if (uinfo.packet_number < rx_key_min_pn_) [[unlikely]] {
                if (uinfo.packet_number < rx_key_floor_) {
                    set_transport_error(transport_error::KeyUpdateError, 0, "overlapping key phases");
                    accepted_datagram_ = any_accepted;
                    return false;
                }
                rx_key_min_pn_ = uinfo.packet_number;
            }

            bool ack_eliciting = false;
            std::uint8_t ack_urgency = 0;
            if (!process_decrypted_payload(SpaceApp, dcids[j], pt_dst.first(payload_len), now_ns, ack_eliciting, ack_urgency)) {
                accepted_datagram_ = any_accepted;
                return false;
            }

            any_accepted = true;
            ++stat_packets_in_;
            last_activity_ns_ = now_ns;
            if (is_draining()) {
                accepted_datagram_ = true;
                arm_loss_and_pto_timers();
                return true;
            }
            record_rx_pn(SpaceApp, uinfo.packet_number, ack_eliciting, ack_urgency, payload_len, now_ns);
        }
    }

    accepted_datagram_ = any_accepted;
    if (any_accepted) arm_loss_and_pto_timers();
    return state_ != QuicState::Closed;
}

void QuicConnection::record_rx_pn(PnSpace space, std::uint64_t pn, bool ack_eliciting, std::uint8_t ack_urgency, std::size_t payload_len, std::int64_t now_ns) {
    auto& sp = spaces_[space];
    if (!sp.largest_rx_pn || pn > *sp.largest_rx_pn) {
        sp.largest_rx_pn = pn;
        sp.largest_rx_time_ns = now_ns;
    }
    merge_rx_range(sp.rx_ranges, pn);
    if (sp.rx_ranges.size() == kMaxRxRanges) {
        sp.rx_floor = std::max(sp.rx_floor, sp.rx_ranges.back().smallest);
    }
    if (ack_eliciting) {
        ++sp.ack_eliciting_rx;
        // Adaptive bulk-RX ACK decimation: keep threshold=2 for handshake, slow-start,
        // reordering, small interactive packets (<1 KiB), and stream FIN; immediate ACK
        // (threshold=1) for PING/DPLPMTUD probes; decimate to 8 packets during sustained
        // in-order bulk 1-RTT reception (eager_ack still piggybacks on any outgoing packet).
        const std::uint32_t ack_threshold =
            (ack_urgency >= 2) ? 1u :
            (space == SpaceApp && handshake_confirmed_ && stat_bytes_in_ >= 32768 &&
             payload_len >= 1024 && sp.rx_ranges.size() == 1 && ack_urgency == 0)
                ? 8u
                : 2u;
        if (space != SpaceApp || sp.ack_eliciting_rx >= ack_threshold || sp.rx_ranges.size() > 1) {
            sp.ack_needed = true;
            sp.ack_deadline_ns = 0;
        } else if (sp.ack_deadline_ns == 0) {
            sp.ack_deadline_ns = now_ns + kMaxAckDelayNs;
        }
    }
}

bool QuicConnection::process_decrypted_payload(
    PnSpace space, const ConnectionId& dcid, std::span<const std::uint8_t> payload,
    std::int64_t now_ns, bool& out_ack_eliciting, std::uint8_t& out_ack_urgency) {
    out_ack_eliciting = false;
    out_ack_urgency = 0;
    if (payload.empty()) {
        set_transport_error(transport_error::ProtocolViolation, 0, "empty packet payload");
        return false;
    }
    std::size_t pos = 0;
    ParsedFrame f{UninitTag{}};
    bool saw_stream_frame = false;
    while (pos < payload.size()) {
        if (!parse_frame(payload, pos, f)) {
            set_transport_error(transport_error::FrameEncodingError, 0, "malformed frame");
            return false;
        }
        // RFC 9000 §12.4: ACK, PADDING, CONNECTION_CLOSE are non-ack-eliciting
        if (f.kind != FrameKind::Padding && f.kind != FrameKind::Ack &&
            f.kind != FrameKind::ConnectionCloseTransport && f.kind != FrameKind::ConnectionCloseApp) {
            out_ack_eliciting = true;
        }

        // Enforce packet-space frame rules (RFC 9000 Table 3)
        if (space != SpaceApp) {
            if (f.kind != FrameKind::Padding && f.kind != FrameKind::Ping &&
                f.kind != FrameKind::Ack && f.kind != FrameKind::Crypto &&
                f.kind != FrameKind::ConnectionCloseTransport) {
                set_transport_error(transport_error::ProtocolViolation, 0, "disallowed frame in handshake space");
                return false;
            }
        }

        switch (f.kind) {
            case FrameKind::Padding:
                break;
            case FrameKind::Ping:
                out_ack_urgency = 2;
                break;
            case FrameKind::Ack:
                if (f.largest_acked >= spaces_[space].next_tx_pn) {
                    set_transport_error(transport_error::ProtocolViolation, 0x02, "ACK of unsent packet");
                    return false;
                }
                on_ack_frame(space, f, now_ns);
                break;
            case FrameKind::Crypto:
                if (!on_crypto_frame(space, f.offset, f.data, now_ns)) return false;
                break;
            case FrameKind::Stream:
                if (!on_stream_frame(f, now_ns)) return false;
                saw_stream_frame = true;
                if (f.fin && out_ack_urgency < 1) out_ack_urgency = 1;
                break;
            case FrameKind::MaxData:
                if (f.value > conn_tx_max_data_) {
                    const bool was_blocked = (conn_tx_sent_ >= conn_tx_max_data_);
                    conn_tx_max_data_ = f.value;
                    if (was_blocked) {
                        for (std::size_t slot : stream_rr_slots_) {
                            auto& st = stream_slots_[slot];
                            if (st.tx_next_off < st.tx_ack_base_off + st.tx_buf.size()) {
                                mark_stream_tx_ready(st);
                            }
                        }
                    }
                }
                break;
            case FrameKind::MaxStreamData: {
                if (auto* st = find_stream(f.stream_id)) {
                    if (f.value > st->tx_max_data) {
                        st->tx_max_data = f.value;
                        if (st->tx_next_off < st->tx_ack_base_off + st->tx_buf.size()) {
                            mark_stream_tx_ready(*st);
                        }
                    }
                }
                break;
            }
            case FrameKind::MaxStreamsBidi:
                if (f.value > peer_max_bidi_streams_) peer_max_bidi_streams_ = f.value;
                break;
            case FrameKind::MaxStreamsUni:
                if (f.value > peer_max_uni_streams_) peer_max_uni_streams_ = f.value;
                break;
            case FrameKind::ResetStream: {
                if ((!is_local_stream(f.stream_id) && is_peer_stream_closed(f.stream_id)) ||
                    (is_local_stream(f.stream_id) && is_bidi_stream(f.stream_id) &&
                     f.stream_id < next_local_bidi_id_ && find_stream(f.stream_id) == nullptr)) {
                    break;
                }
                auto* st = get_or_open_peer_stream(f.stream_id);
                if (!st || (is_local_stream(f.stream_id) && !is_bidi_stream(f.stream_id))) {
                    set_transport_error(transport_error::StreamStateError, 0x04, "invalid reset stream");
                    return false;
                }
                if (st->rx_fin_offset && *st->rx_fin_offset != f.value2) {
                    set_transport_error(transport_error::FinalSizeError, 0x04, "reset final size mismatch");
                    return false;
                }
                if (f.value2 < st->rx_highest_off) {
                    set_transport_error(transport_error::FinalSizeError, 0x04, "reset final size below received");
                    return false;
                }
                if (st->rx_reset) break;
                // RFC 9000 §4.5 includes missing bytes up to the final size.
                // Retire unread bytes exactly once, including gaps in the stream.
                if (!account_receive_extent(*st, f.value2, 0x04)) return false;
                retire_unread(*st);
                st->stop_sending_queued = false;
                st->rx_fin_offset = f.value2;
                st->rx_fin_seen = false;
                st->rx_reset = true;
                st->discard_rx_storage();
                mark_stream_event(*st, false, false, true, false, f.value);
                close_stream_state_if_done(*st);
                break;
            }
            case FrameKind::StopSending: {
                if (auto* st = find_stream(f.stream_id)) {
                    if (st->peer_stopped_sending) break;
                    st->peer_stopped_sending = true;
                    reset_stream(f.stream_id, f.value);
                    mark_stream_event(*st, false, false, false, true, f.value);
                }
                break;
            }
            case FrameKind::PathChallenge:
                pending_path_response_ = f.path_data;
                break;
            case FrameKind::NewConnectionId:
                if (cfg_.role == QuicRole::Client && f.value == 1) {
                    if (!spare_peer_cid_.empty() &&
                        (spare_peer_cid_ != f.new_cid || spare_reset_token_ != f.reset_token)) {
                        set_transport_error(transport_error::ProtocolViolation, 0x18, "inconsistent connection ID");
                        return false;
                    }
                    spare_peer_cid_ = f.new_cid;
                    spare_reset_token_ = f.reset_token;
                    if (f.value2 == 1) (void)rotate_peer_cid();
                }
                break;
            case FrameKind::RetireConnectionId:
                if (f.value > 1 || (f.value == 1 && !spare_cid_issued_) ||
                    (f.value == 0 ? local_scid_ : spare_scid_) == dcid) {
                    set_transport_error(transport_error::ProtocolViolation, 0x19, "invalid connection ID retirement");
                    return false;
                }
                if (f.value == 0) {
                    initial_cid_retired_ = true;
                } else {
                    spare_cid_retired_ = true;
                    send_new_cid_ = false;
                }
                break;
            case FrameKind::PathResponse:
            case FrameKind::NewToken:
            case FrameKind::DataBlocked:
            case FrameKind::StreamDataBlocked:
            case FrameKind::StreamsBlockedBidi:
            case FrameKind::StreamsBlockedUni:
                break;
            case FrameKind::HandshakeDone:
                if (cfg_.role == QuicRole::Server) {
                    set_transport_error(transport_error::ProtocolViolation, 0x1E, "client sent HANDSHAKE_DONE");
                    return false;
                }
                handshake_confirmed_ = true;
                discard_space(SpaceHandshake);
                break;
            case FrameKind::ConnectionCloseTransport:
            case FrameKind::ConnectionCloseApp:
                state_ = QuicState::Draining;
                close_spaces_ = 0;
                drain_until_ns_ = now_ns + std::max<std::int64_t>(3 * smoothed_rtt_ns_, 50'000'000LL);
                return true;
        }
    }
    if (saw_stream_frame) maybe_grow_bdp_windows(now_ns);
    return true;
}

bool QuicConnection::apply_server_tls_output(TlsHandshakeOutput& tout) {
    if (tls_server_->has_peer_transport_params() && !peer_tp_ready_) {
        const auto& ptp = tls_server_->peer_transport_params();
        // RFC 9000 §7.3: Verify client's initial_source_connection_id matches SCID from Initial header!
        if (ptp.initial_source_connection_id && *ptp.initial_source_connection_id != peer_cid_) {
            set_transport_error(transport_error::TransportParameterError, 0x06, "initial_scid mismatch");
            return false;
        }
        apply_peer_transport_params(ptp);
    }
    if (!tout.initial_crypto.empty()) {
        auto& dst = spaces_[SpaceInitial].tx_crypto;
        dst.insert(dst.end(), tout.initial_crypto.begin(), tout.initial_crypto.end());
    }
    if (tout.client_handshake_keys) spaces_[SpaceHandshake].rx_keys = *tout.client_handshake_keys;
    if (tout.server_handshake_keys) spaces_[SpaceHandshake].tx_keys = *tout.server_handshake_keys;
    if (!tout.handshake_crypto.empty()) {
        auto& dst = spaces_[SpaceHandshake].tx_crypto;
        dst.insert(dst.end(), tout.handshake_crypto.begin(), tout.handshake_crypto.end());
    }
    if (tout.client_app_keys) {
        spaces_[SpaceApp].rx_keys = *tout.client_app_keys;
        next_rx_app_keys_ = derive_next_key_phase(*tout.client_app_keys);
    }
    if (tout.server_app_keys) spaces_[SpaceApp].tx_keys = *tout.server_app_keys;
    if (!tout.app_crypto.empty()) {
        auto& dst = spaces_[SpaceApp].tx_crypto;
        dst.insert(dst.end(), tout.app_crypto.begin(), tout.app_crypto.end());
    }
    if (tout.handshake_complete) {
        state_ = QuicState::Established;
        handshake_confirmed_ = true;
        send_handshake_done_ = true;
    }
    return true;
}

bool QuicConnection::apply_async_client_hello_result(
    std::unique_ptr<Tls13QuicServer> srv,
    TlsHandshakeOutput& tout,
    bool ok,
    std::int64_t now_ns) {
    tls_server_ = std::move(srv);
    if (is_closed() || is_draining()) return !is_closed();
    last_activity_ns_ = now_ns;
    if (!tls_server_ || !ok) {
        const std::uint64_t code = tls_server_ ? tls_server_->quic_error_code()
            : (transport_error::CryptoErrorBase + tls_alert::InternalError);
        set_transport_error(code, 0x06, "tls handshake failed");
        return false;
    }
    if (!apply_server_tls_output(tout)) return false;

    // Drain any CRYPTO bytes that arrived while the async handshake was in flight.
    for (std::size_t s = 0; s < NumSpaces; ++s) {
        auto& sp = spaces_[s];
        if (sp.discarded || sp.rx_crypto_reasm.empty()) continue;
        auto it = sp.rx_crypto_reasm.begin();
        if (it->first > sp.rx_crypto_next) continue;
        std::vector<std::uint8_t> pending = std::move(it->second);
        const std::uint64_t off = it->first;
        sp.rx_crypto_buffered = (sp.rx_crypto_buffered >= pending.size()) ? (sp.rx_crypto_buffered - pending.size()) : 0;
        sp.rx_crypto_reasm.erase(it);
        if (!on_crypto_frame(static_cast<PnSpace>(s), off, pending, now_ns)) return false;
    }
    arm_loss_and_pto_timers();
    return true;
}

bool QuicConnection::on_crypto_frame(PnSpace space, std::uint64_t offset, std::span<const std::uint8_t> data, std::int64_t now_ns) {
    if (data.empty()) return true;
    auto& sp = spaces_[space];
    if (offset + data.size() <= sp.rx_crypto_next) return true; // Fully duplicate

    if (offset < sp.rx_crypto_next) {
        const auto skip = static_cast<std::size_t>(sp.rx_crypto_next - offset);
        data = data.subspan(skip);
        offset = sp.rx_crypto_next;
    }

    // Defer contiguous delivery while the server TLS engine is offloaded to a PQ-TLS worker thread.
    if (offset > sp.rx_crypto_next || (cfg_.role == QuicRole::Server && !tls_server_)) {
        if (sp.rx_crypto_buffered + data.size() > kMaxCryptoReasmBytes) {
            set_transport_error(transport_error::CryptoBufferExceeded, 0x06, "crypto reasm overflow");
            return false;
        }
        auto& slot = sp.rx_crypto_reasm[offset];
        if (data.size() > slot.size()) {
            sp.rx_crypto_buffered += (data.size() - slot.size());
            slot.assign(data.begin(), data.end());
        }
        return true;
    }

    // Contiguous delivery into TLS 1.3 handshake engine
    std::vector<std::uint8_t> contiguous(data.begin(), data.end());
    sp.rx_crypto_next += data.size();
    while (!sp.rx_crypto_reasm.empty()) {
        auto it = sp.rx_crypto_reasm.begin();
        if (it->first > sp.rx_crypto_next) break;
        const std::uint64_t end = it->first + it->second.size();
        if (end > sp.rx_crypto_next) {
            const auto skip = static_cast<std::size_t>(sp.rx_crypto_next - it->first);
            contiguous.insert(contiguous.end(), it->second.begin() + static_cast<std::ptrdiff_t>(skip), it->second.end());
            sp.rx_crypto_next = end;
        }
        sp.rx_crypto_buffered = (sp.rx_crypto_buffered >= it->second.size()) ? (sp.rx_crypto_buffered - it->second.size()) : 0;
        sp.rx_crypto_reasm.erase(it);
    }

    if (cfg_.role == QuicRole::Server) {
        TlsHandshakeOutput tout{};
        if (!tls_server_->on_crypto_data(space_to_level(space), contiguous, tout)) {
            set_transport_error(tls_server_->quic_error_code(), 0x06, "tls handshake failed");
            return false;
        }
        if (!apply_server_tls_output(tout)) return false;
    } else {
        TlsClientOutput cout{};
        if (!tls_client_->on_crypto_data(space_to_level(space), contiguous, cout)) {
            set_transport_error(transport_error::CryptoErrorBase + tls_alert::HandshakeFailure, 0x06, "client tls failed");
            return false;
        }
        if (!cout.initial_crypto.empty()) {
            auto& dst = spaces_[SpaceInitial].tx_crypto;
            dst.insert(dst.end(), cout.initial_crypto.begin(), cout.initial_crypto.end());
        }
        if (cout.client_handshake_keys) spaces_[SpaceHandshake].tx_keys = *cout.client_handshake_keys;
        if (cout.server_handshake_keys) spaces_[SpaceHandshake].rx_keys = *cout.server_handshake_keys;
        if (!cout.handshake_crypto.empty()) {
            auto& dst = spaces_[SpaceHandshake].tx_crypto;
            dst.insert(dst.end(), cout.handshake_crypto.begin(), cout.handshake_crypto.end());
        }
        if (cout.client_app_keys) spaces_[SpaceApp].tx_keys = *cout.client_app_keys;
        if (cout.server_app_keys) {
            spaces_[SpaceApp].rx_keys = *cout.server_app_keys;
            next_rx_app_keys_ = derive_next_key_phase(*cout.server_app_keys);
        }
        if (cout.handshake_complete) {
            apply_peer_transport_params(tls_client_->peer_transport_params());
            state_ = QuicState::Established;
            discard_space(SpaceInitial);
        }
    }
    (void)now_ns;
    return true;
}

void QuicConnection::mark_stream_tx_ready(StreamState& st) noexcept {
    if (st.tx_ready_pos != kNoStreamSlot) return;
    st.tx_ready_pos = tx_ready_slots_.size();
    tx_ready_slots_.push_back(st.slot_idx);
}

void QuicConnection::unmark_stream_tx_ready(StreamState& st) noexcept {
    const std::size_t pos = st.tx_ready_pos;
    if (pos == kNoStreamSlot) return;
    const std::size_t last_slot = tx_ready_slots_.back();
    tx_ready_slots_[pos] = last_slot;
    tx_ready_slots_.pop_back();
    if (last_slot != st.slot_idx) {
        stream_slots_[last_slot].tx_ready_pos = pos;
    }
    st.tx_ready_pos = kNoStreamSlot;
}

void QuicConnection::record_stream_tx_ack(StreamState& st, std::uint64_t offset, std::size_t length) noexcept {
    if (length == 0) return;
    const std::uint64_t end = offset + length;
    if (end <= st.tx_ack_base_off) return;
    const std::uint64_t old_base = st.tx_ack_base_off;
    if (offset <= st.tx_ack_base_off) {
        st.tx_ack_base_off = end;
        std::size_t consumed = 0;
        while (consumed < st.tx_acked_gaps.size() && st.tx_acked_gaps[consumed].first <= st.tx_ack_base_off) {
            if (st.tx_acked_gaps[consumed].second > st.tx_ack_base_off) {
                st.tx_ack_base_off = st.tx_acked_gaps[consumed].second;
            }
            ++consumed;
        }
        if (consumed > 0) {
            st.tx_acked_gaps.erase(st.tx_acked_gaps.begin(), st.tx_acked_gaps.begin() + static_cast<std::ptrdiff_t>(consumed));
        }
        const std::uint64_t advance = st.tx_ack_base_off - old_base;
        auto& bytes = st.tx_buf.buf;
        // Retain a fully acknowledged large stream buffer in per-connection spare_tx_buf_
        // (zero cross-connection sharing, zero secure_zero overhead on persistent connections).
        if (advance == st.tx_buf.size() && bytes.size() > RetainedSendBytes &&
            bytes.size() == st.tx_ack_base_off &&
            st.tx_fin_sent && !st.tx_reset_queued && !st.tx_reset_sent) {
            if (bytes.capacity() <= MaxConnSpareTxBytes && bytes.capacity() >= spare_tx_buf_.capacity()) {
                st.tx_buf.clear();
                spare_tx_buf_ = std::move(bytes);
            } else if (cfg_.role == QuicRole::Server && bytes.capacity() <= kMaxSpareSendBytes &&
                       bytes.capacity() >= spare_send_buffer.cap) {
                sec::secure_zero(bytes.data(), bytes.size());
                spare_send_buffer.ptr = std::move(bytes.ptr);
                spare_send_buffer.cap = bytes.cap;
                bytes.sz = 0;
                bytes.cap = 0;
                st.tx_buf.head = 0;
            } else {
                st.tx_buf.discard_prefix(static_cast<std::size_t>(advance));
            }
        } else {
            st.tx_buf.discard_prefix(static_cast<std::size_t>(advance));
        }
        return;
    }
    // Out-of-order ACK: merge [offset, end) into sorted disjoint tx_acked_gaps
    auto& g = st.tx_acked_gaps;
    std::size_t pos = 0;
    while (pos < g.size() && g[pos].second < offset) ++pos;
    std::uint64_t ns = offset, ne = end;
    std::size_t merge_end = pos;
    while (merge_end < g.size() && g[merge_end].first <= ne) {
        ns = std::min(ns, g[merge_end].first);
        ne = std::max(ne, g[merge_end].second);
        ++merge_end;
    }
    if (pos == merge_end) {
        g.insert(g.begin() + static_cast<std::ptrdiff_t>(pos), {ns, ne});
    } else {
        g[pos] = {ns, ne};
        if (merge_end > pos + 1) {
            g.erase(g.begin() + static_cast<std::ptrdiff_t>(pos + 1), g.begin() + static_cast<std::ptrdiff_t>(merge_end));
        }
    }
}

std::size_t QuicConnection::find_stream_slot(std::uint64_t stream_id) const noexcept {
    return stream_slots_.find(stream_id);
}

QuicConnection::StreamState* QuicConnection::find_stream(std::uint64_t stream_id) noexcept {
    const std::size_t idx = find_stream_slot(stream_id);
    return (idx == kNoStreamSlot) ? nullptr : &stream_slots_[idx];
}

const QuicConnection::StreamState* QuicConnection::find_stream(std::uint64_t stream_id) const noexcept {
    const std::size_t idx = find_stream_slot(stream_id);
    return (idx == kNoStreamSlot) ? nullptr : &stream_slots_[idx];
}

QuicConnection::StreamState& QuicConnection::open_stream_slot(std::uint64_t stream_id) {
    auto& st = stream_slots_.open(stream_id);
    st.rr_pos = stream_rr_slots_.size();
    stream_rr_slots_.push_back(st.slot_idx);
    return st;
}

QuicConnection::StreamState* QuicConnection::get_or_open_peer_stream(std::uint64_t stream_id) {
    if (auto* existing = find_stream(stream_id)) return existing;
    if (is_local_stream(stream_id) || is_peer_stream_closed(stream_id)) return nullptr;

    const bool bidi = is_bidi_stream(stream_id);
    const std::uint64_t seq = stream_id >> 2;
    if (bidi) {
        if (seq >= max_peer_bidi_streams_) return nullptr;
    } else {
        if (seq >= max_peer_uni_streams_) return nullptr;
    }

    auto& st = open_stream_slot(stream_id);
    // New streams start with the advertised transport parameter. The
    // adaptive target becomes usable only through MAX_STREAM_DATA.
    st.rx_max_data = bidi ? local_tp_.initial_max_stream_data_bidi_remote
                          : local_tp_.initial_max_stream_data_uni;
    if (bidi && peer_tp_ready_) {
        st.tx_max_data = peer_tp_.initial_max_stream_data_bidi_local;
    }
    return &st;
}

bool QuicConnection::account_receive_extent(StreamState& st, std::uint64_t end, std::uint64_t frame_type) {
    if (end > st.rx_max_data) {
        set_transport_error(transport_error::FlowControlError, frame_type, "stream flow control exceeded");
        return false;
    }
    if (end > st.rx_highest_off) {
        const auto delta = end - st.rx_highest_off;
        if (delta > conn_rx_max_data_ - conn_rx_highest_) {
            set_transport_error(transport_error::FlowControlError, frame_type, "conn flow control exceeded");
            return false;
        }
        conn_rx_highest_ += delta;
        st.rx_highest_off = end;
    }
    return true;
}

void QuicConnection::consume_connection_credit(std::uint64_t bytes) noexcept {
    conn_rx_consumed_ += bytes;
    if (conn_rx_max_data_ - conn_rx_consumed_ <= target_conn_recv_window_ / 2) {
        conn_rx_max_data_ = conn_rx_consumed_ + target_conn_recv_window_;
        conn_max_data_dirty_ = true;
    }
}

void QuicConnection::retire_unread(StreamState& st) noexcept {
    consume_connection_credit(st.rx_highest_off - st.rx_consumed);
    st.rx_consumed = st.rx_next_off = st.rx_highest_off;
}

bool QuicConnection::insert_stream_fragment(StreamState& st, std::uint64_t off, std::span<const std::uint8_t> data) {
    const auto end = off + data.size();
    auto& ranges = st.rx_ranges;
    auto& store = st.rx_store;
    // Lower bound includes an adjacent predecessor. An arriving fragment can
    // bridge multiple holes or be wholly covered by a previous transmission.
    auto first = std::lower_bound(ranges.begin(), ranges.end(), off,
        [](const auto& range, std::uint64_t pos) { return range.end < pos; });
    auto last = first;
    while (last != ranges.end() && last->start <= end) {
        const auto lo = std::max(off, last->start);
        const auto hi = std::min(end, last->end);
        if (lo < hi && std::memcmp(store.buf.data() + store.head + (lo - st.rx_consumed),
                                  data.data() + (lo - off), hi - lo) != 0) {
            set_transport_error(transport_error::ProtocolViolation, 0x08, "inconsistent stream data");
            return false;
        }
        if (lo == off && hi == end) return true;
        ++last;
    }
    if (first == last && off != st.rx_next_off && ranges.size() >= kMaxStreamRxRanges) {
        set_transport_error(transport_error::InternalError, 0x08, "stream reassembly capacity exhausted");
        return false;
    }

    // Flow control bounds even a sparse write by the outstanding receive
    // window. Store it in its final position without zero-filling gaps; every
    // readable prefix is bounded by rx_next_off via rx_ranges.
    const auto extent = static_cast<std::size_t>(end - st.rx_consumed);
    if (extent > store.size()) store.buf.grow_uninitialized(store.head + extent);
    std::memcpy(store.buf.data() + store.head + (off - st.rx_consumed), data.data(), data.size());
    const auto merged_end = first == last ? end : std::max(end, (last - 1)->end);
    if (off == st.rx_next_off) {
        st.rx_next_off = merged_end;
        ranges.erase(first, last);
    } else if (first == last) {
        ranges.insert(first, StreamState::RxRange{off, end});
    } else {
        *first = {std::min(off, first->start), merged_end};
        ranges.erase(first + 1, last);
    }
    return true;
}

bool QuicConnection::on_stream_frame(const ParsedFrame& f, std::int64_t now_ns) {
    if ((!is_local_stream(f.stream_id) && is_peer_stream_closed(f.stream_id)) ||
        (is_local_stream(f.stream_id) && is_bidi_stream(f.stream_id) &&
         f.stream_id < next_local_bidi_id_ && find_stream(f.stream_id) == nullptr)) {
        // RFC 9000 §3.2: ignore retransmitted/late STREAM frames for already-closed streams.
        return true;
    }
    auto* st = get_or_open_peer_stream(f.stream_id);
    if (!st) {
        set_transport_error(transport_error::StreamLimitError, 0x08, "stream limit or invalid id");
        return false;
    }
    if (is_local_stream(f.stream_id) && !is_bidi_stream(f.stream_id)) {
        // Peer cannot send STREAM frames on a local-initiated unidirectional stream!
        set_transport_error(transport_error::StreamStateError, 0x08, "data on send-only uni stream");
        return false;
    }
    const std::uint64_t end_off = f.offset + f.data.size();
    if (st->rx_fin_offset) {
        if (end_off > *st->rx_fin_offset || (f.fin && end_off != *st->rx_fin_offset)) {
            set_transport_error(transport_error::FinalSizeError, 0x08, "stream final size violated");
            return false;
        }
    }
    if (f.fin) {
        if (end_off < st->rx_highest_off) {
            set_transport_error(transport_error::FinalSizeError, 0x08, "fin below received offset");
            return false;
        }
        st->rx_fin_offset = end_off;
    }

    if (st->rx_reset) return true;
    if (!account_receive_extent(*st, end_off, 0x08)) return false;
    if (st->rx_stopped) {
        // In-flight data still counts toward flow control. Never expose it
        // to a new reader after the application has rejected this stream.
        retire_unread(*st);
        if (st->rx_fin_offset) {
            st->stop_sending_queued = false;
            close_stream_state_if_done(*st);
        }
        return true;
    }

    if (!f.data.empty() && end_off > st->rx_next_off) {
        const auto off = std::max(f.offset, st->rx_next_off);
        auto chunk = f.data.subspan(static_cast<std::size_t>(off - f.offset));
        if (off == st->rx_next_off && st->rx_ranges.empty()) {
            if (direct_rx_fn_ && st->rx_store.empty()) {
                const std::size_t direct = direct_rx_fn_(direct_rx_ctx_, f.stream_id, chunk);
                if (direct > 0) {
                    st->rx_next_off += direct;
                    st->rx_consumed += direct;
                    consume_connection_credit(direct);
                    if (!st->rx_fin_offset && !st->rx_reset) {
                        const std::uint64_t remaining_win = (st->rx_max_data > st->rx_consumed)
                            ? (st->rx_max_data - st->rx_consumed) : 0;
                        if (remaining_win <= std::min(st->rx_max_data, target_stream_recv_window_) / 2) {
                            const std::uint64_t next_max = st->rx_consumed + target_stream_recv_window_;
                            if (next_max > st->rx_max_data) {
                                st->rx_max_data = next_max;
                                st->rx_max_data_dirty = true;
                                mark_stream_tx_ready(*st);
                            }
                        }
                    }
                    chunk = chunk.subspan(direct);
                }
            }
            if (!chunk.empty()) {
                st->rx_store.append(chunk);
                st->rx_next_off = end_off;
            }
        } else if (!insert_stream_fragment(*st, off, chunk)) {
            return false;
        }
    }

    // Notify the consumer once when the final offset first becomes contiguous.
    const bool newly_fin = !st->rx_fin_seen && st->rx_fin_offset.has_value() &&
                           st->rx_next_off >= *st->rx_fin_offset;
    if (newly_fin) st->rx_fin_seen = true;
    if (st->readable() != 0 || newly_fin) {
        mark_stream_event(*st, st->readable() != 0, newly_fin);
    }
    return true;
}

void QuicConnection::on_ack_frame(PnSpace space, const ParsedFrame& f, std::int64_t now_ns) {
    auto& sp = spaces_[space];
    if (sp.discarded) return;
    const bool advances = !sp.largest_acked || f.largest_acked > *sp.largest_acked;
    if (advances) sp.largest_acked = f.largest_acked;
    if (space == SpaceApp && tx_update_after_ns_ == kAwaitKeyAck && f.largest_acked >= tx_key_first_pn_) {
        tx_update_after_ns_ = now_ns + 3 * base_pto_ns(SpaceApp);
    }
    if (sp.sent_packets.empty()) return;

    std::size_t newly_acked_bytes = 0;
    bool newly_acked_largest = false;
    std::int64_t largest_sent_ns = 0;
    bool newly_acked_ack_eliciting = false;
    auto process_acked = [&](const SentPacket& pkt) {
        if (pkt.pn == f.largest_acked) {
            newly_acked_largest = true;
            largest_sent_ns = pkt.sent_ns;
        }
        if (pkt.ack_eliciting()) {
            newly_acked_ack_eliciting = true;
            if (sp.ack_eliciting_in_flight > 0) --sp.ack_eliciting_in_flight;
        }
        if (pkt.has_crypto()) [[unlikely]] {
            std::erase_if(sp.sent_crypto_ranges, [&](const auto& e) { return e.first == pkt.pn; });
        }
        if (pkt.is_pmtud_probe()) [[unlikely]] {
            if (pmtud_probe_pn_ && pkt.pn == *pmtud_probe_pn_) {
                max_datagram_size_ = std::max(max_datagram_size_, pmtud_probe_size_);
                pmtud_probe_pn_.reset();
                pmtud_probe_size_ = 0;
                pmtud_state_ = (next_pmtud_probe_target(MaxUdpDatagramBytes) > max_datagram_size_) ? 0 : 2;
            }
        }
        newly_acked_bytes += pkt.bytes;
        bytes_in_flight_ -= pkt.bytes;
        if (space == SpaceApp) {
            pkt.for_each_tx_chunk([&](const SentStreamChunk& sc) {
                if (auto* st = find_stream(sc)) {
                    if (st->in_flight_chunks > 0) --st->in_flight_chunks;
                    if (sc.length > 0) record_stream_tx_ack(*st, sc.offset, sc.length);
                    if (sc.fin || sc.kind == StreamFrame::Reset) {
                        st->tx_terminal_acked = true;
                        st->tx_fin_retransmit = st->tx_reset_queued = false;
                    }
                    // Only the final packet reference can retire a stream.
                    // This reference pins the slot until its chunk is processed.
                    if (st->tx_terminal_acked && st->in_flight_chunks == 0)
                        close_stream_state_if_done(*st);
                }
            });
        }
    };

    // Process ACK ranges in ascending order to trim stream prefixes in order.
    const auto ranges = f.ack_ranges();
    for (std::size_t ri = ranges.size(); ri-- > 0 && !sp.sent_packets.empty();) {
        const auto& range = ranges[ri];
        sp.sent_packets.retire_range(range.smallest, range.largest, [&](const SentPacket& pkt) {
            process_acked(pkt);
            return true;
        });
    }
    // An ACK-only largest packet can provide the RTT sample for a mixed ACK.
    // Skip the sample when its timestamp is no longer available.
    if (advances && !newly_acked_largest && f.largest_acked == sp.last_ack_only_pn && sp.last_ack_only_sent_ns) {
        largest_sent_ns = sp.last_ack_only_sent_ns;
        newly_acked_largest = true;
    }

    if (newly_acked_ack_eliciting) {
        pto_count_ = 0;
        probe_packets_[space] = 0;
    }
    if (newly_acked_largest && newly_acked_ack_eliciting && now_ns >= largest_sent_ns) {
        update_rtt(now_ns - largest_sent_ns, (space == SpaceApp) ? f.ack_delay : 0);
    }

    if (newly_acked_bytes > 0) {
        // RFC 9002 Slow Start + RFC 9438 CUBIC Congestion Avoidance (C=0.4, beta=0.7, TCP-friendly W_est)
        if (cwnd_ < ssthresh_) {
            cwnd_ += newly_acked_bytes;
        } else {
            const double mss = static_cast<double>(max_datagram_size_);
            if (cubic_epoch_start_ns_ == 0) {
                cubic_epoch_start_ns_ = now_ns;
                cubic_origin_point_ = std::max(cwnd_, cubic_w_last_max_);
                cubic_w_est_ = static_cast<double>(cwnd_);
                if (cwnd_ < cubic_origin_point_) {
                    const double diff_segs = static_cast<double>(cubic_origin_point_ - cwnd_) / mss;
                    cubic_k_sec_ = std::cbrt(diff_segs / 0.4);
                } else {
                    cubic_k_sec_ = 0.0;
                }
            }
            const double t_sec = static_cast<double>(std::max<std::int64_t>(0, now_ns - cubic_epoch_start_ns_)) * 1e-9;
            const double rtt_sec = static_cast<double>(std::max<std::int64_t>(smoothed_rtt_ns_, 50'000LL)) * 1e-9;
            const double dt = (t_sec + rtt_sec) - cubic_k_sec_;
            const double w_cubic = static_cast<double>(cubic_origin_point_) + (0.4 * dt * dt * dt) * mss;
            // RFC 9438 §4.3 TCP-friendly region guarantees cwnd growth >= NewReno on low-BDP paths
            cubic_w_est_ += (mss * static_cast<double>(newly_acked_bytes)) / static_cast<double>(std::max<std::size_t>(cwnd_, 1));
            const double w_target = std::clamp(std::max(w_cubic, cubic_w_est_), static_cast<double>(cwnd_), 16.0 * 1024.0 * 1024.0);
            if (w_target > static_cast<double>(cwnd_)) {
                const auto gain = static_cast<std::size_t>(
                    ((w_target - static_cast<double>(cwnd_)) * static_cast<double>(newly_acked_bytes)) /
                    static_cast<double>(std::max<std::size_t>(cwnd_, 1)));
                cwnd_ += std::max<std::size_t>(1, gain);
            } else {
                cwnd_ += std::max<std::size_t>(1, (max_datagram_size_ * newly_acked_bytes) / (100 * std::max<std::size_t>(cwnd_, 1)));
            }
        }
        cwnd_ = std::min<std::size_t>(cwnd_, 16 * 1024 * 1024); // Cap at 16 MiB
    }

    // The enclosing datagram arms recovery once after processing all ACKs.
    detect_lost_packets(space, now_ns);
}

void QuicConnection::update_rtt(std::int64_t latest_rtt, std::uint64_t ack_delay_raw) noexcept {
    latest_rtt_ns_ = std::max<std::int64_t>(latest_rtt, 10'000LL); // Floor at 10 us (RFC 9002 loss/PTO still floor at 1 ms)
    if (!has_rtt_sample_) {
        min_rtt_ns_ = latest_rtt_ns_;
        smoothed_rtt_ns_ = latest_rtt_ns_;
        rttvar_ns_ = latest_rtt_ns_ / 2;
        has_rtt_sample_ = true;
        return;
    }
    if (latest_rtt_ns_ < min_rtt_ns_) min_rtt_ns_ = latest_rtt_ns_;

    std::int64_t ack_delay_ns = 0;
    if (handshake_confirmed_ && ack_delay_raw > 0) {
        const std::uint64_t exp = peer_tp_ready_ ? std::min<std::uint64_t>(peer_tp_.ack_delay_exponent, 20) : 3;
        const std::uint64_t delay_us = ack_delay_raw << exp;
        const std::uint64_t max_us = (peer_tp_ready_ ? peer_tp_.max_ack_delay_ms : 25) * 1000ULL;
        ack_delay_ns = static_cast<std::int64_t>(std::min(delay_us, max_us)) * 1000LL;
    }
    std::int64_t adjusted = latest_rtt_ns_;
    if (adjusted >= min_rtt_ns_ + ack_delay_ns) adjusted -= ack_delay_ns;

    const std::int64_t diff = std::abs(smoothed_rtt_ns_ - adjusted);
    rttvar_ns_ = (3 * rttvar_ns_ + diff) / 4;
    smoothed_rtt_ns_ = (7 * smoothed_rtt_ns_ + adjusted) / 8;
}

void QuicConnection::detect_lost_packets(PnSpace space, std::int64_t now_ns) {
    auto& sp = spaces_[space];
    sp.loss_time_ns = 0;
    if (!sp.largest_acked) return;

    const std::int64_t loss_delay = std::max<std::int64_t>(
        (9 * std::max(latest_rtt_ns_, smoothed_rtt_ns_)) / 8, kGranularityNs);
    const std::int64_t lost_send_time = now_ns - loss_delay;

    std::int64_t latest_lost_sent_ns = 0;
    bool any_in_flight_lost = false;
    const std::uint64_t largest_acked = *sp.largest_acked;
    auto handle_lost = [&](const SentPacket& pkt) {
        if (pkt.ack_eliciting() && sp.ack_eliciting_in_flight > 0) {
            --sp.ack_eliciting_in_flight;
        }
        bytes_in_flight_ -= pkt.bytes;
        // RFC 9000 §14.4.1 / RFC 8899: A lost DPLPMTUD probe is not a congestion signal.
        if (pkt.is_pmtud_probe()) [[unlikely]] {
            if (pmtud_probe_pn_ && pkt.pn == *pmtud_probe_pn_) {
                pmtud_state_ = 3;
                pmtud_probe_pn_.reset();
                pmtud_probe_size_ = 0;
            }
            return;
        }
        any_in_flight_lost = true;
        latest_lost_sent_ns = std::max(latest_lost_sent_ns, pkt.sent_ns);
        ++stat_packets_lost_;
        if (space == SpaceApp) {
            pkt.for_each_tx_chunk([&](const SentStreamChunk& sc) {
                if (auto* st = find_stream(sc)) {
                    if (st->in_flight_chunks > 0) --st->in_flight_chunks;
                }
            });
        }
        on_packet_lost(space, pkt);
        if (pkt.has_crypto()) [[unlikely]] {
            std::erase_if(sp.sent_crypto_ranges, [&](const auto& e) { return e.first == pkt.pn; });
        }
    };

    sp.sent_packets.retire_range(0, largest_acked, [&](const SentPacket& pkt) {
        if (largest_acked >= pkt.pn + kPacketThreshold || pkt.sent_ns <= lost_send_time) {
            handle_lost(pkt);
            return true;
        }
        const std::int64_t due = pkt.sent_ns + loss_delay;
        if (sp.loss_time_ns == 0 || due < sp.loss_time_ns) sp.loss_time_ns = due;
        return false;
    });

    if (any_in_flight_lost) {
        on_congestion_event(latest_lost_sent_ns);
    }
}

void QuicConnection::on_packet_lost(PnSpace space, const SentPacket& pkt) {
    auto& sp = spaces_[space];
    if (pkt.has_crypto()) [[unlikely]] {
        for (const auto& [pn, cr] : sp.sent_crypto_ranges) {
            if (pn == pkt.pn) sp.tx_crypto_retransmit.push_back(cr);
        }
    }
    if (pkt.has_handshake_done()) send_handshake_done_ = true;
    if (pkt.has_new_cid() && !spare_cid_retired_) send_new_cid_ = true;
    // RFC 9000 §13.3: repeat current limits on loss or a PTO probe. The
    // receive window may have advanced since the original frame was sent.
    if (pkt.has_max_data()) conn_max_data_dirty_ = true;
    if (pkt.has_max_streams_bidi()) max_streams_bidi_dirty_ = true;
    if (pkt.has_max_streams_uni()) max_streams_uni_dirty_ = true;
    pkt.stream_chunks.for_each([&](const SentStreamChunk& sc) {
        if (auto* st = find_stream(sc)) {
            if (sc.kind == StreamFrame::Credit) {
                if (!st->rx_reset && !st->rx_stopped && !st->rx_fin_offset && st->rx_max_data == sc.offset) {
                    st->rx_max_data_dirty = true;
                    mark_stream_tx_ready(*st);
                }
            } else if (sc.kind == StreamFrame::Stop) {
                if (!st->rx_reset && !st->rx_fin_offset && st->stop_sending_error == sc.offset) {
                    st->stop_sending_queued = true;
                    mark_stream_tx_ready(*st);
                }
            } else if (sc.kind == StreamFrame::Reset) {
                if (!st->tx_terminal_acked) {
                    st->tx_reset_queued = true;
                    mark_stream_tx_ready(*st);
                }
            } else if (!st->tx_reset_sent && !st->tx_reset_queued) {
                if (sc.length > 0 && sc.offset + sc.length > st->tx_ack_base_off) {
                    st->tx_retransmit.push_back(ByteRange{sc.offset, sc.length});
                    mark_stream_tx_ready(*st);
                }
                if (sc.fin && !st->tx_terminal_acked) {
                    st->tx_fin_retransmit = true;
                    mark_stream_tx_ready(*st);
                }
            }
            // The last reference may be a lost duplicate of an ACKed probe.
            if (st->tx_terminal_acked && st->in_flight_chunks == 0) close_stream_state_if_done(sc.stream_id);
        }
    });
}

void QuicConnection::on_congestion_event(std::int64_t sent_time_ns) noexcept {
    if (sent_time_ns <= congestion_recovery_start_ns_) return;
    congestion_recovery_start_ns_ = last_activity_ns_;
    // RFC 9438 §4.6–§4.7: Fast convergence + beta_cubic = 0.7 multiplicative decrease
    if (cwnd_ < cubic_w_last_max_) {
        cubic_w_last_max_ = (cwnd_ * 17) / 20; // (1 + beta) / 2 = 0.85
    } else {
        cubic_w_last_max_ = cwnd_;
    }
    cubic_epoch_start_ns_ = 0;
    ssthresh_ = std::max<std::size_t>((cwnd_ * 7) / 10, 2 * max_datagram_size_);
    cwnd_ = ssthresh_;
}

void QuicConnection::rotate_tx_keys() noexcept {
    auto& sp = spaces_[SpaceApp];
    sp.tx_keys = derive_next_key_phase(sp.tx_keys);
    tx_key_phase_ = !tx_key_phase_;
    tx_key_first_pn_ = sp.next_tx_pn;
    tx_update_after_ns_ = kAwaitKeyAck;
    ++key_updates_;
}

bool QuicConnection::initiate_key_update(std::int64_t now_ns) noexcept {
    if (!is_established() || !handshake_confirmed_ || !spaces_[SpaceApp].tx_keys.ready ||
        tx_key_phase_ != rx_key_phase_ || tx_update_after_ns_ == kAwaitKeyAck ||
        now_ns < tx_update_after_ns_) return false;
    rotate_tx_keys();
    key_probe_pending_ = true; // Even a receive-only endpoint needs an ACK in the new phase.
    return true;
}

void QuicConnection::expire_previous_keys(std::int64_t now_ns) noexcept {
    if (prev_rx_until_ns_ && now_ns >= prev_rx_until_ns_) {
        prev_rx_app_keys_.wipe();
        prev_rx_until_ns_ = 0;
    }
}

void QuicConnection::account_auth_failure() noexcept {
    if (++failed_auth_ >= kFailedOpensPerConnection) {
        close_error_code_ = transport_error::AeadLimitReached;
        state_ = QuicState::Closed;
    }
}

bool QuicConnection::prepare_tx_keys(PnSpace space, std::int64_t now_ns) {
    const auto pn = spaces_[space].next_tx_pn;
    const auto seals = pn - (space == SpaceApp ? tx_key_first_pn_ : 0);
    if (seals < kSealsPerKey / 2 && pn < MaxVarInt) [[likely]] return true;
    if (pn >= MaxVarInt || seals >= kSealsPerKey) {
        state_ = QuicState::Closed;
        return false;
    }
    if (space == SpaceApp && initiate_key_update(now_ns)) return true;
    if (seals == kSealsPerKey - 1) {
        // Reserve the last invocation for an authenticated close.
        set_transport_error(transport_error::AeadLimitReached, 0, "packet protection limit");
        return close_spaces_ != 0;
    }
    return true;
}

std::int64_t QuicConnection::base_pto_ns(PnSpace space) const noexcept {
    const auto delay = (space == SpaceApp && handshake_confirmed_)
        ? (peer_tp_ready_ ? static_cast<std::int64_t>(peer_tp_.max_ack_delay_ms) * 1'000'000LL : kMaxAckDelayNs)
        : 0;
    return smoothed_rtt_ns_ + std::max<std::int64_t>(4 * rttvar_ns_, kGranularityNs) + delay;
}

void QuicConnection::arm_loss_and_pto_timers() noexcept {
    // RFC 9002 §6.2.1. Anchor PTO at the last ack-eliciting send in its
    // own space. Incoming data and outgoing ACKs must not postpone it.
    if (handshake_confirmed_ && spaces_[SpaceInitial].discarded && spaces_[SpaceHandshake].discarded) [[likely]] {
        const auto& sp = spaces_[SpaceApp];
        if (sp.discarded) {
            pto_deadline_ns_ = 0;
            return;
        }
        if (sp.loss_time_ns) {
            pto_deadline_ns_ = sp.loss_time_ns;
            return;
        }
        if (!sp.ack_eliciting_in_flight || probe_packets_[SpaceApp]) {
            pto_deadline_ns_ = 0;
            return;
        }
        const auto delay = base_pto_ns(SpaceApp) << std::min<std::uint32_t>(pto_count_, 6);
        pto_space_ = SpaceApp;
        pto_deadline_ns_ = sp.last_ack_eliciting_sent_ns + delay;
        return;
    }
    std::int64_t loss = 0;
    std::int64_t probe = 0;
    for (std::size_t s = 0; s < NumSpaces; ++s) {
        const auto& sp = spaces_[s];
        if (sp.discarded) continue;
        if (sp.loss_time_ns && (!loss || sp.loss_time_ns < loss)) loss = sp.loss_time_ns;
        if (!sp.ack_eliciting_in_flight || probe_packets_[s]) continue;
        if (s == SpaceApp && !handshake_confirmed_) continue;
        const auto space = static_cast<PnSpace>(s);
        const auto delay = base_pto_ns(space) << std::min<std::uint32_t>(pto_count_, 6);
        const auto due = sp.last_ack_eliciting_sent_ns + delay;
        if (!probe || due < probe) {
            probe = due;
            pto_space_ = space;
        }
    }
    pto_deadline_ns_ = loss ? loss : probe;
}

std::int64_t QuicConnection::next_deadline_ns() const noexcept {
    if (state_ == QuicState::Closed) return 0;
    if (state_ == QuicState::Draining) return drain_until_ns_;
    std::int64_t earliest = last_activity_ns_ + effective_idle_timeout_ns();
    if (prev_rx_until_ns_ && prev_rx_until_ns_ < earliest) earliest = prev_rx_until_ns_;
    if (pto_deadline_ns_ > 0 && pto_deadline_ns_ < earliest) earliest = pto_deadline_ns_;
    if (next_pace_ns_ > 0 && pace_burst_budget_ < max_datagram_size_ && next_pace_ns_ < earliest) {
        earliest = next_pace_ns_;
    }
    if (handshake_confirmed_ && spaces_[SpaceInitial].discarded && spaces_[SpaceHandshake].discarded) [[likely]] {
        const auto& sp = spaces_[SpaceApp];
        if (!sp.discarded && sp.ack_deadline_ns > 0 && sp.ack_deadline_ns < earliest) {
            earliest = sp.ack_deadline_ns;
        }
        return earliest;
    }
    for (std::size_t s = 0; s < NumSpaces; ++s) {
        if (!spaces_[s].discarded && spaces_[s].ack_deadline_ns > 0 && spaces_[s].ack_deadline_ns < earliest) {
            earliest = spaces_[s].ack_deadline_ns;
        }
    }
    return earliest;
}

void QuicConnection::on_timeout(std::int64_t now_ns) {
    expire_previous_keys(now_ns);
    if (state_ == QuicState::Closed) return;
    if (state_ == QuicState::Draining) {
        if (now_ns >= drain_until_ns_) state_ = QuicState::Closed;
        return;
    }
    if (now_ns - last_activity_ns_ >= effective_idle_timeout_ns()) {
        state_ = QuicState::Closed;
        return;
    }

    bool loss_due = false;
    for (std::size_t s = 0; s < NumSpaces; ++s) {
        auto& sp = spaces_[s];
        if (sp.discarded) continue;
        if (sp.ack_deadline_ns > 0 && now_ns >= sp.ack_deadline_ns) {
            sp.ack_needed = true;
            sp.ack_deadline_ns = 0;
        }
        if (sp.loss_time_ns > 0 && now_ns >= sp.loss_time_ns) {
            detect_lost_packets(static_cast<PnSpace>(s), now_ns);
            loss_due = true;
        }
    }

    if (loss_due) {
        // A time-threshold loss is separate from PTO. Retransmit the lost
        // ranges without also probing an unrelated packet or backing off.
        arm_loss_and_pto_timers();
    } else if (pto_deadline_ns_ > 0 && now_ns >= pto_deadline_ns_) {
        const auto space = pto_space_;
        if (const auto* pkt = spaces_[space].sent_packets.first_ack_eliciting()) {
            ++pto_count_;
            probe_packets_[space] = 1;
            on_packet_lost(space, *pkt);
        }
        arm_loss_and_pto_timers();
    }
}

void QuicConnection::maybe_grow_bdp_windows(std::int64_t now_ns) noexcept {
    if (!cfg_.adaptive_transport || !has_rtt_sample_ || pressure_ != http::ServerPressureLevel::Normal) return;
    if (target_stream_recv_window_ >= MaxStreamRecvWindow) return;
    if (!bdp_eval_started_) {
        bdp_eval_started_ = true;
        last_bdp_eval_ns_ = now_ns;
        bdp_bytes_mark_ = 0;
        return;
    }

    // Textbook RTT-paced BDP receive-window auto-tuning (Chromium/Linux/RFC 9000 §4):
    // If peer delivers >= 50% of current stream window within 2*RTT, double target receive window
    // (rate-limited to at most one doubling per 1*RTT / 2ms floor). Slow trickles slide the epoch without growing.
    const std::int64_t min_cooldown = std::max<std::int64_t>(smoothed_rtt_ns_, 2'000'000LL);
    const std::int64_t max_epoch = std::max<std::int64_t>(2 * smoothed_rtt_ns_, 10'000'000LL);
    const std::int64_t elapsed = now_ns - last_bdp_eval_ns_;
    const std::uint64_t received_since = conn_rx_highest_ - bdp_bytes_mark_;

    if (received_since >= target_stream_recv_window_ / 2) {
        if (elapsed <= max_epoch && (last_bdp_grow_ns_ == 0 || (now_ns - last_bdp_grow_ns_) >= min_cooldown)) {
            target_stream_recv_window_ = std::min(target_stream_recv_window_ * 2, MaxStreamRecvWindow);
            target_conn_recv_window_ = std::clamp(
                std::max(target_stream_recv_window_ * 2, InitialConnRecvWindow),
                InitialConnRecvWindow, MaxConnRecvWindow);
            ++bdp_window_grows_total_;
            ++bdp_window_grows_delta_;
            last_bdp_grow_ns_ = now_ns;
            if (conn_rx_consumed_ + target_conn_recv_window_ > conn_rx_max_data_) {
                conn_rx_max_data_ = conn_rx_consumed_ + target_conn_recv_window_;
                conn_max_data_dirty_ = true;
            }
        }
        last_bdp_eval_ns_ = now_ns;
        bdp_bytes_mark_ = conn_rx_highest_;
        return;
    }
    if (elapsed >= max_epoch) {
        last_bdp_eval_ns_ = now_ns;
        bdp_bytes_mark_ = conn_rx_highest_;
    }
}

void QuicConnection::maybe_replenish_peer_streams() noexcept {
    const std::uint64_t base_bidi = std::clamp<std::uint64_t>(cfg_.max_concurrent_bidi_streams, 4, 256);
    std::uint64_t desired_headroom = base_bidi;
    if (cfg_.adaptive_transport) {
        if (pressure_ == http::ServerPressureLevel::High) desired_headroom = std::max<std::uint64_t>(4, base_bidi / 4);
        else if (pressure_ == http::ServerPressureLevel::Elevated) desired_headroom = std::max<std::uint64_t>(8, base_bidi / 2);
    }
    const std::uint64_t target_bidi = completed_peer_bidi_streams_ + desired_headroom;
    if (target_bidi > max_peer_bidi_streams_ && (target_bidi - max_peer_bidi_streams_) >= std::max<std::uint64_t>(1, desired_headroom / 4)) {
        max_peer_bidi_streams_ = target_bidi;
        max_streams_bidi_dirty_ = true;
    }
    const auto uni_headroom = std::clamp<std::uint64_t>(cfg_.max_concurrent_uni_streams, 4, 64);
    const std::uint64_t target_uni = completed_peer_uni_streams_ + uni_headroom;
    // A five-stream batch alone is unreachable with the minimum limit of four.
    const auto uni_batch = std::clamp<std::uint64_t>(uni_headroom / 4, 1, 5);
    if (target_uni > max_peer_uni_streams_ && target_uni - max_peer_uni_streams_ >= uni_batch) {
        max_peer_uni_streams_ = target_uni;
        max_streams_uni_dirty_ = true;
    }
}

bool QuicConnection::can_send_more_bytes(std::size_t bytes) const noexcept {
    if (!peer_address_validated_) {
        // RFC 9000 §8.1: Strict 3x anti-amplification budget before peer address validation
        if (pre_val_bytes_tx_ + bytes > pre_val_bytes_rx_ * 3) return false;
    }
    return true;
}

std::optional<QuicConnection::PathPacket> QuicConnection::inspect_path(
    std::span<const std::uint8_t> datagram, const PathToken* expected) {
    if (!is_established() || datagram.empty() || datagram.size() > local_tp_.max_udp_payload_size ||
        datagram.size() > MaxUdpDatagramBytes) return std::nullopt;
    ParsedPacketHeader hdr{};
    if (!parse_packet_header(datagram, local_scid_.len, hdr) ||
        hdr.type != PacketType::OneRtt || !accepts_app_cid(hdr.dcid)) return std::nullopt;

    // Only changed endpoints take this copy and the additional authentication pass.
    std::array<std::uint8_t, MaxUdpDatagramBytes> copy;
    std::memcpy(copy.data(), datagram.data(), datagram.size());
    auto wire = std::span(copy).first(datagram.size());
    const auto& sp = spaces_[SpaceApp];
    UnprotectedHeaderInfo header{};
    if (!remove_header_protection(sp.rx_keys, wire, hdr.pn_offset, sp.largest_rx_pn.value_or(0), header) ||
        !newer_path_packet(header.packet_number)) return std::nullopt;

    std::array<std::uint8_t, MaxUdpDatagramBytes> plaintext;
    std::size_t count = 0;
    const auto& keys = header.key_phase == rx_key_phase_ ? sp.rx_keys : next_rx_app_keys_;
    if (!decrypt_packet_payload_to(keys, wire, header, plaintext, count)) {
        account_auth_failure();
        return std::nullopt;
    }
    PathPacket result{};
    result.number = header.packet_number;
    ParsedFrame f{UninitTag{}};
    for (std::size_t pos = 0; pos < count;) {
        if (!parse_frame(std::span(plaintext).first(count), pos, f)) return std::nullopt;
        switch (f.kind) {
            case FrameKind::PathResponse:
                if (expected && *expected == f.path_data) result.confirmed = true;
                break;
            case FrameKind::PathChallenge: result.challenge = f.path_data; break;
            case FrameKind::Padding:
            case FrameKind::NewConnectionId: break;
            default: result.non_probing = true; break;
        }
    }
    return result;
}

std::size_t QuicConnection::build_path_probe(std::span<std::uint8_t> dst, std::int64_t now_ns,
                                            const PathToken* challenge, const PathToken* response,
                                            std::size_t received) {
    if (!is_established() || (!challenge && !response) || !received || received > MaxUdpDatagramBytes) return 0;
    auto& sp = spaces_[SpaceApp];
    if (!prepare_tx_keys(SpaceApp, now_ns) || !is_established()) return 0;
    const auto pn_len = packet_number_length(sp.next_tx_pn, sp.largest_acked);
    const auto overhead = 1 + peer_cid_.len + pn_len + AeadTagSize;
    // A probe cannot borrow the validated path's amplification credit or include STREAM data.
    const auto size = std::min({dst.size(), MinInitialDatagramBytes, 3 * received});
    if (size < overhead + (challenge && response ? 18 : 9)) return 0;
    std::array<std::uint8_t, MinInitialDatagramBytes> frames;
    auto payload = std::span(frames).first(size - overhead);
    std::size_t n = 0;
    if (challenge) n += write_path_challenge_frame(payload, *challenge);
    if (response) n += write_path_response_frame(payload.subspan(n), *response);
    std::memset(payload.data() + n, 0, payload.size() - n);
    SentPacket packet{};
    packet.pn = sp.next_tx_pn;
    packet.sent_ns = now_ns;
    packet.flags = SentPacket::kAckEliciting;
    const auto sent = seal_packet(SpaceApp, dst.first(size), pn_len, payload, std::move(packet));
    stat_bytes_out_ += sent;
    if (sent) arm_loss_and_pto_timers();
    return sent;
}

std::size_t QuicConnection::next_pmtud_probe_target(std::size_t slot_cap) const noexcept {
    const std::size_t ceiling = std::min(pmtud_max_target_, slot_cap);
    if (ceiling <= max_datagram_size_) return 0;
    constexpr std::array<std::size_t, 3> kLadder{1452, 4096, LocalMaxUdpPayload};
    for (const std::size_t rung : kLadder) {
        const std::size_t candidate = std::min(rung, ceiling);
        if (candidate > max_datagram_size_) return candidate;
    }
    return ceiling;
}

std::size_t QuicConnection::build_pmtud_probe(
    std::span<std::uint8_t> dst, std::size_t target_size, std::int64_t now_ns,
    bool defer_hp, std::size_t* out_pn_offset, std::size_t* out_pn_len) {
    auto& sp = spaces_[SpaceApp];
    if (sp.discarded || !sp.tx_keys.ready || !prepare_tx_keys(SpaceApp, now_ns)) return 0;
    const std::uint64_t pn = sp.next_tx_pn;
    const std::size_t pn_len = packet_number_length(pn, sp.largest_acked);
    const std::size_t hdr_len = 1 + peer_cid_.len + pn_len;
    if (target_size > dst.size() || target_size > MaxUdpDatagramBytes || target_size <= hdr_len + AeadTagSize + 1) return 0;
    const std::size_t payload_len = target_size - hdr_len - AeadTagSize;
    static constexpr auto kPingPad = []() constexpr {
        std::array<std::uint8_t, MaxUdpDatagramBytes> buf{};
        buf[0] = 0x01u; // PING + trailing PADDING
        return buf;
    }();
    SentPacket rec{};
    rec.pn = pn;
    rec.sent_ns = now_ns;
    rec.flags = SentPacket::kAckEliciting | SentPacket::kPmtudProbe;
    if (out_pn_len) *out_pn_len = pn_len;
    const auto sent = seal_packet(
        SpaceApp, dst.first(target_size), pn_len,
        std::span<const std::uint8_t>(kPingPad.data(), payload_len),
        std::move(rec), defer_hp, out_pn_offset);
    if (sent == target_size) {
        pmtud_probe_pn_ = pn;
        pmtud_probe_size_ = target_size;
        pmtud_state_ = 1;
    }
    return sent;
}

std::size_t QuicConnection::build_space_packet(
    PnSpace space, std::span<std::uint8_t> dst, std::size_t max_bytes,
    std::int64_t now_ns, std::size_t min_packet_bytes, bool& out_ack_eliciting,
    bool defer_hp, std::size_t* out_pn_offset, std::size_t* out_pn_len) {
    out_ack_eliciting = false;
    auto& sp = spaces_[space];
    if (sp.discarded || !sp.tx_keys.ready || !prepare_tx_keys(space, now_ns)) return 0;

    // Reserve worst-case header size first, build frames in scratch, then write exact header + seal!
    const std::uint64_t pn = sp.next_tx_pn;
    const std::size_t pn_len = packet_number_length(pn, sp.largest_acked);
    const std::size_t approx_hdr = (space == SpaceApp)
        ? (1 + peer_cid_.len + pn_len)
        : (1 + 4 + 1 + peer_cid_.len + 1 + local_scid_.len + (space == SpaceInitial ? 1 : 0) + 2 + pn_len);
    if (approx_hdr + AeadTagSize + 4 > max_bytes || max_bytes > dst.size()) return 0;
    std::size_t max_payload = max_bytes - approx_hdr - AeadTagSize;

    std::array<std::uint8_t, MaxUdpDatagramBytes> frame_buf;
    std::size_t flen = 0;
    std::span<const std::uint8_t> tail_stream_data{};
    auto rem_span = [&]() { return std::span(frame_buf).subspan(flen, max_payload - flen); };

    // RFC 9000 §19.8: when LEN would spill data into a second packet OR when this is the
    // final stream frame in the packet, omit LEN and encrypt large payloads directly via
    // scatter-gather (zero frame_buf copy!).
    const auto append_stream = [&](std::uint64_t sid, std::uint64_t offset,
                                   std::span<const std::uint8_t> data, bool fin, std::size_t room,
                                   bool is_last_stream_frame) -> std::size_t {
        const bool omit_len_zero_copy = (space == SpaceApp && min_packet_bytes == 0 && data.size() >= 64) &&
                                        (is_last_stream_frame || (room - data.size() < 2));
        if (omit_len_zero_copy) [[likely]] {
            const auto hn = write_stream_frame_header(rem_span(), sid, offset, fin);
            if (hn) {
                tail_stream_data = data;
                max_payload = flen + hn;
            }
            return hn;
        }
        const bool include_length = room - data.size() >= 2;
        const auto n = write_stream_frame(rem_span(), sid, offset, data, fin, include_length);
        if (n && !include_length) max_payload = flen + n;
        return n;
    };

    SentPacket rec{};
    rec.pn = pn;
    rec.sent_ns = now_ns;

    if (is_draining()) [[unlikely]] {
        const auto bit = 1u << space;
        if (!(close_spaces_ & bit)) return 0;
        const bool redact = close_is_app_ && space != SpaceApp;
        const auto code = redact ? transport_error::ApplicationError : close_error_code_;
        const auto reason = redact ? std::string_view{} : std::string_view(close_reason_);
        const bool app = close_is_app_ && !redact;
        flen = write_connection_close_frame(rem_span(), app, code, close_frame_type_, reason);
        if (!flen && !reason.empty()) {
            flen = write_connection_close_frame(rem_span(), app, code, close_frame_type_, {});
        }
        if (!flen) return 0;
        if (min_packet_bytes > approx_hdr + AeadTagSize + flen) {
            const auto target = std::min(max_payload, min_packet_bytes - approx_hdr - AeadTagSize);
            std::memset(frame_buf.data() + flen, 0, target - flen);
            flen = target;
        }
        if (out_pn_len) *out_pn_len = pn_len;
        const auto n = seal_packet(space, dst, pn_len, std::span(frame_buf).first(flen), std::move(rec), defer_hp, out_pn_offset);
        if (n) close_spaces_ &= ~bit;
        return n;
    }

    // 2. Pending ACK frame (including eager ping-pong piggyback before STREAM so tail_stream_data can omit LEN!)
    const bool eager_ack = (space == SpaceApp && state_ == QuicState::Established &&
                            sp.ack_eliciting_rx > 0 && !sp.rx_ranges.empty() &&
                            (!tx_ready_slots_.empty() || send_handshake_done_ || send_new_cid_ ||
                             pending_path_response_ || conn_max_data_dirty_ ||
                             max_streams_bidi_dirty_ || max_streams_uni_dirty_));
    if ((sp.ack_needed || eager_ack) && !sp.rx_ranges.empty()) {
        std::uint64_t delay_enc = 0;
        if (space == SpaceApp && now_ns > sp.largest_rx_time_ns) {
            const std::uint64_t delay_us = static_cast<std::uint64_t>((now_ns - sp.largest_rx_time_ns) / 1000LL);
            delay_enc = delay_us >> local_tp_.ack_delay_exponent;
        }
        const std::size_t n = write_ack_frame(rem_span(), sp.rx_ranges, delay_enc);
        if (n > 0) {
            flen += n;
            sp.ack_needed = false;
            sp.ack_eliciting_rx = 0;
            sp.ack_deadline_ns = 0;
        }
    }

    // 3. CRYPTO frames (retransmits first, then fresh)
    if (space != SpaceApp || !sp.tx_crypto_retransmit.empty() || sp.tx_crypto_next < sp.tx_crypto.size()) [[unlikely]] {
        while (!sp.tx_crypto_retransmit.empty() && flen + 16 < max_payload) {
            auto cr = sp.tx_crypto_retransmit.front();
            const std::size_t avail = max_payload - flen;
            const std::size_t hdr_cost = 1 + varint_encoded_len(cr.offset) + 2;
            if (avail <= hdr_cost) break;
            const std::size_t take = std::min<std::size_t>(cr.length, avail - hdr_cost);
            const std::size_t n = write_crypto_frame(rem_span(), cr.offset, std::span(sp.tx_crypto).subspan(cr.offset, take));
            if (n == 0) break;
            flen += n;
            sp.sent_crypto_ranges.emplace_back(pn, ByteRange{cr.offset, take});
            rec.flags |= SentPacket::kHasCrypto | SentPacket::kAckEliciting;
            if (take == cr.length) sp.tx_crypto_retransmit.pop_front();
            else { sp.tx_crypto_retransmit.front().offset += take; sp.tx_crypto_retransmit.front().length -= take; }
        }
        if (sp.tx_crypto_next < sp.tx_crypto.size() && flen + 16 < max_payload) {
            const std::size_t avail = max_payload - flen;
            const std::size_t hdr_cost = 1 + varint_encoded_len(sp.tx_crypto_next) + 2;
            if (avail > hdr_cost) {
                const std::size_t take = std::min<std::size_t>(sp.tx_crypto.size() - sp.tx_crypto_next, avail - hdr_cost);
                const std::size_t n = write_crypto_frame(rem_span(), sp.tx_crypto_next, std::span(sp.tx_crypto).subspan(sp.tx_crypto_next, take));
                if (n > 0) {
                    flen += n;
                    sp.sent_crypto_ranges.emplace_back(pn, ByteRange{sp.tx_crypto_next, take});
                    sp.tx_crypto_next += take;
                    rec.flags |= SentPacket::kHasCrypto | SentPacket::kAckEliciting;
                }
            }
        }
    }

    // 4. Application-space control & STREAM frames
    if (space == SpaceApp && state_ == QuicState::Established) {
        if (send_handshake_done_) [[unlikely]] {
            if (const std::size_t n = write_handshake_done_frame(rem_span()); n > 0) {
                flen += n;
                send_handshake_done_ = false;
                rec.flags |= SentPacket::kHandshakeDone | SentPacket::kAckEliciting;
            }
        }
        if (send_new_cid_) [[unlikely]] {
            if (const auto n = write_new_connection_id_frame(rem_span(), 1, 0, spare_scid_, spare_reset_token_); n > 0) {
                flen += n;
                send_new_cid_ = false;
                spare_cid_issued_ = true;
                rec.flags |= SentPacket::kNewCid | SentPacket::kAckEliciting;
            }
        }
        if (pending_path_response_) [[unlikely]] {
            if (const std::size_t n = write_path_response_frame(rem_span(), *pending_path_response_); n > 0) {
                flen += n;
                pending_path_response_.reset();
                rec.flags |= SentPacket::kAckEliciting;
            }
        }
        if (conn_max_data_dirty_) {
            if (const std::size_t n = write_max_data_frame(rem_span(), conn_rx_max_data_); n > 0) {
                flen += n;
                conn_max_data_dirty_ = false;
                rec.flags |= SentPacket::kMaxData | SentPacket::kAckEliciting;
            }
        }
        if (max_streams_bidi_dirty_) {
            if (const std::size_t n = write_max_streams_frame(rem_span(), true, max_peer_bidi_streams_); n > 0) {
                flen += n;
                max_streams_bidi_dirty_ = false;
                rec.flags |= SentPacket::kMaxStreamsBidi | SentPacket::kAckEliciting;
            }
        }
        if (max_streams_uni_dirty_) {
            if (const std::size_t n = write_max_streams_frame(rem_span(), false, max_peer_uni_streams_); n > 0) {
                flen += n;
                max_streams_uni_dirty_ = false;
                rec.flags |= SentPacket::kMaxStreamsUni | SentPacket::kAckEliciting;
            }
        }

        // O(active_ready) fair round-robin sweep across ONLY ready streams (zero O(S) idle scans or 64-bit % divs!)
        std::size_t nready = tx_ready_slots_.size();
        if (nready > rec.stream_chunks.inline_buf.size()) sp.sent_packets.reuse_stream_storage(rec);
        std::size_t visited = 0;
        std::size_t ridx = (nready > 0 && stream_rr_cursor_ < nready) ? stream_rr_cursor_ : 0;
        while (visited < nready && !tx_ready_slots_.empty() && flen + 16 < max_payload) {
            const std::size_t cur_sz = tx_ready_slots_.size();
            if (ridx >= cur_sz) ridx = 0;
            const std::size_t slot_idx = tx_ready_slots_[ridx];
            auto& st = stream_slots_[slot_idx];
            const std::uint64_t sid = st.id;

            const auto record_frame = [&](StreamFrame kind, std::uint64_t off,
                                          std::size_t length = 0, bool fin = false) {
                static_assert(MaxUdpDatagramBytes <= std::numeric_limits<std::uint16_t>::max());
                rec.stream_chunks.push_back(SentStreamChunk{
                    sid, off, static_cast<std::uint32_t>(slot_idx), static_cast<std::uint16_t>(length), fin, kind});
                if (kind == StreamFrame::Data || kind == StreamFrame::Reset) ++st.in_flight_chunks;
                rec.flags |= SentPacket::kAckEliciting;
            };
            if (st.rx_max_data_dirty) {
                if (st.rx_reset || st.rx_fin_offset) {
                    st.rx_max_data_dirty = false;
                } else if (const std::size_t n = write_max_stream_data_frame(rem_span(), sid, st.rx_max_data); n > 0) {
                    flen += n;
                    st.rx_max_data_dirty = false;
                    record_frame(StreamFrame::Credit, st.rx_max_data);
                }
            }
            if (st.stop_sending_queued) {
                if (const std::size_t n = write_stop_sending_frame(rem_span(), sid, st.stop_sending_error); n > 0) {
                    flen += n;
                    st.stop_sending_queued = false;
                    record_frame(StreamFrame::Stop, st.stop_sending_error);
                }
            }
            if (st.tx_reset_queued) {
                if (const std::size_t n = write_reset_stream_frame(rem_span(), sid, st.tx_reset_error, st.tx_next_off); n > 0) {
                    flen += n;
                    st.tx_reset_queued = false;
                    st.tx_reset_sent = true;
                    record_frame(StreamFrame::Reset, st.tx_next_off);
                }
                if (!st.rx_max_data_dirty && !st.stop_sending_queued && !st.tx_reset_queued) {
                    unmark_stream_tx_ready(st);
                    if (nready > 0) --nready;
                } else {
                    ++visited;
                    if (++ridx == cur_sz) ridx = 0;
                }
                continue;
            }
            if (!st.tx_reset_sent) {
                // Retransmit lost STREAM chunks first
                while (!st.tx_retransmit.empty() && flen + 16 < max_payload) {
                    auto sr = st.tx_retransmit.front();
                    if (sr.offset + sr.length <= st.tx_ack_base_off) { st.tx_retransmit.pop_front(); continue; }
                    if (sr.offset < st.tx_ack_base_off) {
                        const auto trim = static_cast<std::size_t>(st.tx_ack_base_off - sr.offset);
                        sr.offset = st.tx_ack_base_off;
                        sr.length -= trim;
                        st.tx_retransmit.front() = sr;
                    }
                    const std::size_t buf_off = static_cast<std::size_t>(sr.offset - st.tx_ack_base_off);
                    if (buf_off >= st.tx_buf.size()) { st.tx_retransmit.pop_front(); continue; }
                    const std::size_t max_len = std::min(sr.length, st.tx_buf.size() - buf_off);
                    const std::size_t hdr_cost = 1 + varint_encoded_len(sid) + (sr.offset ? varint_encoded_len(sr.offset) : 0);
                    if (max_payload - flen <= hdr_cost) break;
                    const std::size_t room = max_payload - flen - hdr_cost;
                    const std::size_t take = std::min(max_len, room);
                    const bool send_fin = st.tx_fin_retransmit && (sr.offset + take == st.tx_ack_base_off + st.tx_buf.size());
                    const bool last_frame = (visited + 1 == nready) && (st.tx_retransmit.size() == 1) &&
                                            (st.tx_next_off >= st.tx_ack_base_off + st.tx_buf.size()) &&
                                            (sp.ack_eliciting_rx == 0);
                    const std::size_t n = append_stream(sid, sr.offset, st.tx_buf.slice(buf_off, take), send_fin, room, last_frame);
                    if (n == 0) break;
                    flen += n;
                    record_frame(StreamFrame::Data, sr.offset, take, send_fin);
                    if (send_fin) st.tx_fin_retransmit = false;
                    if (take == sr.length) st.tx_retransmit.pop_front();
                    else { st.tx_retransmit.front().offset += take; st.tx_retransmit.front().length -= take; }
                }

                // Fresh STREAM bytes respecting stream & connection flow control
                const std::uint64_t total_queued_end = st.tx_ack_base_off + st.tx_buf.size();
                const bool has_fresh_bytes = (st.tx_next_off < total_queued_end);
                const bool need_fin_only = (!has_fresh_bytes && ((st.tx_fin_queued && !st.tx_fin_sent) || st.tx_fin_retransmit));
                if ((has_fresh_bytes || need_fin_only) && flen + 16 <= max_payload) {
                    const std::uint64_t stream_credit = (st.tx_max_data > st.tx_next_off) ? (st.tx_max_data - st.tx_next_off) : 0;
                    const std::uint64_t conn_credit = (conn_tx_max_data_ > conn_tx_sent_) ? (conn_tx_max_data_ - conn_tx_sent_) : 0;
                    const std::uint64_t credit = std::min(stream_credit, conn_credit);
                    const std::size_t hdr_cost = 1 + varint_encoded_len(sid) + (st.tx_next_off > 0 ? varint_encoded_len(st.tx_next_off) : 0);
                    if (max_payload - flen > hdr_cost || (need_fin_only && max_payload - flen >= hdr_cost)) {
                        const std::size_t room = (max_payload - flen) - hdr_cost;
                        const std::size_t avail_data = static_cast<std::size_t>(total_queued_end - st.tx_next_off);
                        const std::size_t take = static_cast<std::size_t>(std::min<std::uint64_t>({avail_data, room, credit}));
                        const bool reaches_end = (st.tx_next_off + take == total_queued_end);
                        const bool send_fin = reaches_end && ((st.tx_fin_queued && !st.tx_fin_sent) || st.tx_fin_retransmit);
                        if (take > 0 || send_fin) {
                            const std::size_t buf_off = static_cast<std::size_t>(st.tx_next_off - st.tx_ack_base_off);
                            const bool last_frame = (visited + 1 == nready) && (sp.ack_eliciting_rx == 0);
                            const std::size_t n = append_stream(
                                sid, st.tx_next_off,
                                take > 0 ? st.tx_buf.slice(buf_off, take) : std::span<const std::uint8_t>{},
                                send_fin, room, last_frame);
                            if (n > 0) {
                                flen += n;
                                record_frame(StreamFrame::Data, st.tx_next_off, take, send_fin);
                                st.tx_next_off += take;
                                conn_tx_sent_ += take;
                                if (send_fin) {
                                    st.tx_fin_sent = true;
                                    st.tx_fin_retransmit = false;
                                }
                                stream_rr_cursor_ = (ridx + 1 < cur_sz) ? (ridx + 1) : 0;
                            }
                        }
                    }
                }
            }

            // Retire stream from tx_ready_slots_ if no immediately sendable work remains!
            const std::uint64_t rem_end = st.tx_ack_base_off + st.tx_buf.size();
            const bool more_fresh = !st.tx_reset_sent && (st.tx_next_off < rem_end) &&
                (st.tx_max_data > st.tx_next_off) && (conn_tx_max_data_ > conn_tx_sent_);
            const bool more_fin = !st.tx_reset_sent && (st.tx_next_off == rem_end) &&
                ((st.tx_fin_queued && !st.tx_fin_sent) || st.tx_fin_retransmit);
            const bool still_ready = st.rx_max_data_dirty || st.stop_sending_queued ||
                st.tx_reset_queued ||
                (!st.tx_reset_sent && !st.tx_retransmit.empty()) || more_fresh || more_fin;
            if (!still_ready) {
                unmark_stream_tx_ready(st);
                if (nready > 0) --nready;
            } else {
                ++visited;
                if (++ridx == cur_sz) ridx = 0;
            }
        }
        if (!tx_ready_slots_.empty()) {
            if (stream_rr_cursor_ >= tx_ready_slots_.size()) stream_rr_cursor_ %= tx_ready_slots_.size();
        } else {
            stream_rr_cursor_ = 0;
        }
    }

    // 5. Piggyback pending ACK frame on any outgoing packet (eliminates delayed-ACK latency on ping-pong RPCs!)
    if (flen > 0 && sp.ack_eliciting_rx > 0 && !sp.rx_ranges.empty() && flen + 16 < max_payload) {
        std::uint64_t delay_enc = 0;
        if (space == SpaceApp && now_ns > sp.largest_rx_time_ns) {
            const std::uint64_t delay_us = static_cast<std::uint64_t>((now_ns - sp.largest_rx_time_ns) / 1000LL);
            delay_enc = delay_us >> local_tp_.ack_delay_exponent;
        }
        const std::size_t n = write_ack_frame(rem_span(), sp.rx_ranges, delay_enc);
        if (n > 0) {
            flen += n;
            sp.ack_needed = false;
            sp.ack_eliciting_rx = 0;
            sp.ack_deadline_ns = 0;
        }
    }

    // 6. A key update or a PTO requires an ack-eliciting packet.
    if (probe_packets_[space] > 0 || (space == SpaceApp && key_probe_pending_)) [[unlikely]] {
        if (!rec.ack_eliciting() && flen < max_payload) {
            flen += write_ping_frame(rem_span());
            rec.flags |= SentPacket::kAckEliciting;
        }
        if (rec.ack_eliciting()) {
            if (probe_packets_[space]) --probe_packets_[space];
            if (space == SpaceApp) key_probe_pending_ = false;
        }
    }

    if (flen == 0 && tail_stream_data.empty()) return 0;

    if (out_pn_len) *out_pn_len = pn_len;
    if (!tail_stream_data.empty()) [[likely]] {
        out_ack_eliciting = rec.ack_eliciting();
        return seal_packet_parts(space, dst, pn_len, std::span(frame_buf).first(flen), tail_stream_data,
                                 std::move(rec), defer_hp, out_pn_offset);
    }

    // RFC 9001 §5.4.2: Packet payload + pn_len must provide at least 20 bytes after pn_offset (4 + 16 sample).
    while (pn_len + flen + AeadTagSize < 20 && flen < max_payload) {
        frame_buf[flen++] = 0x00u; // PADDING
    }

    // Pad Initial/coalesced-Handshake datagrams to >= 1200 bytes per RFC 9000 §14.1
    if (min_packet_bytes > 0) {
        const std::size_t target_payload = std::min(max_payload,
            min_packet_bytes > approx_hdr + AeadTagSize ? min_packet_bytes - approx_hdr - AeadTagSize : 0);
        if (flen < target_payload) {
            std::memset(frame_buf.data() + flen, 0, target_payload - flen);
            flen = target_payload;
        }
    }

    out_ack_eliciting = rec.ack_eliciting();
    return seal_packet(space, dst, pn_len, std::span(frame_buf).first(flen), std::move(rec), defer_hp, out_pn_offset);
}

std::size_t QuicConnection::seal_packet(PnSpace space, std::span<std::uint8_t> dst, std::size_t pn_len,
                                        std::span<const std::uint8_t> payload, SentPacket&& rec,
                                        bool defer_hp, std::size_t* out_pn_offset) {
    auto& sp = spaces_[space];
    const auto pn = rec.pn;
    const auto flen = payload.size();
    const bool in_flight = rec.ack_eliciting() || space == SpaceInitial;
    if (in_flight && sp.sent_packets.full()) [[unlikely]] {
        if (rec.has_crypto()) std::erase_if(sp.sent_crypto_ranges, [&](const auto& e) { return e.first == pn; });
        set_transport_error(transport_error::InternalError, 0, "recovery capacity exhausted");
        return 0;
    }
    std::size_t pn_offset = 0;
    std::size_t header_len = 0;
    if (space == SpaceApp) {
        header_len = write_short_header(dst, peer_cid_, tx_key_phase_, pn, pn_len, pn_offset);
    } else {
        const PacketType ptype = (space == SpaceInitial) ? PacketType::Initial : PacketType::Handshake;
        header_len = write_long_header(dst, ptype, peer_cid_, local_scid_, {}, pn, pn_len, flen, pn_offset);
    }
    if (header_len == 0 || header_len + flen + AeadTagSize > dst.size()) {
        if (rec.has_crypto()) std::erase_if(sp.sent_crypto_ranges, [&](const auto& e) { return e.first == pn; });
        if (space == SpaceApp) {
            rec.for_each_tx_chunk([&](const SentStreamChunk& sc) {
                if (auto* st = find_stream(sc)) {
                    if (st->in_flight_chunks > 0) --st->in_flight_chunks;
                }
            });
        }
        return 0;
    }

    const std::size_t total_len = header_len + flen + AeadTagSize;
    const bool ok = defer_hp
        ? protect_packet_from_no_hp(sp.tx_keys, dst.first(total_len), header_len, pn_offset, pn_len, pn, payload)
        : protect_packet_from(sp.tx_keys, dst.first(total_len), header_len, pn_offset, pn_len, pn, payload);
    if (!ok) {
        if (rec.has_crypto()) std::erase_if(sp.sent_crypto_ranges, [&](const auto& e) { return e.first == pn; });
        if (space == SpaceApp) {
            rec.for_each_tx_chunk([&](const SentStreamChunk& sc) {
                if (auto* st = find_stream(sc)) {
                    if (st->in_flight_chunks > 0) --st->in_flight_chunks;
                }
            });
        }
        return 0;
    }

    if (out_pn_offset) *out_pn_offset = pn_offset;
    ++sp.next_tx_pn;
    ++stat_packets_out_;
    if (!in_flight) {
        sp.last_ack_only_pn = pn;
        sp.last_ack_only_sent_ns = rec.sent_ns;
        return total_len;
    }
    rec.bytes = static_cast<std::uint32_t>(total_len);
    bytes_in_flight_ += total_len;
    if (rec.ack_eliciting()) {
        ++sp.ack_eliciting_in_flight;
        sp.last_ack_eliciting_sent_ns = rec.sent_ns;
    }
    sp.sent_packets.push_back(std::move(rec));
    return total_len;
}

std::size_t QuicConnection::seal_packet_parts(PnSpace space, std::span<std::uint8_t> dst, std::size_t pn_len,
                                              std::span<const std::uint8_t> part0, std::span<const std::uint8_t> part1,
                                              SentPacket&& rec,
                                              bool defer_hp, std::size_t* out_pn_offset) {
    auto& sp = spaces_[space];
    const auto pn = rec.pn;
    const auto flen = part0.size() + part1.size();
    const bool in_flight = rec.ack_eliciting() || space == SpaceInitial;
    if (in_flight && sp.sent_packets.full()) [[unlikely]] {
        if (rec.has_crypto()) std::erase_if(sp.sent_crypto_ranges, [&](const auto& e) { return e.first == pn; });
        set_transport_error(transport_error::InternalError, 0, "recovery capacity exhausted");
        return 0;
    }
    std::size_t pn_offset = 0;
    std::size_t header_len = 0;
    if (space == SpaceApp) {
        header_len = write_short_header(dst, peer_cid_, tx_key_phase_, pn, pn_len, pn_offset);
    } else {
        const PacketType ptype = (space == SpaceInitial) ? PacketType::Initial : PacketType::Handshake;
        header_len = write_long_header(dst, ptype, peer_cid_, local_scid_, {}, pn, pn_len, flen, pn_offset);
    }
    if (header_len == 0 || header_len + flen + AeadTagSize > dst.size()) {
        if (rec.has_crypto()) std::erase_if(sp.sent_crypto_ranges, [&](const auto& e) { return e.first == pn; });
        if (space == SpaceApp) {
            rec.for_each_tx_chunk([&](const SentStreamChunk& sc) {
                if (auto* st = find_stream(sc)) {
                    if (st->in_flight_chunks > 0) --st->in_flight_chunks;
                }
            });
        }
        return 0;
    }

    const std::size_t total_len = header_len + flen + AeadTagSize;
    const bool ok = defer_hp
        ? protect_packet_parts_no_hp(sp.tx_keys, dst.first(total_len), header_len, pn_offset, pn_len, pn, part0, part1)
        : protect_packet_parts(sp.tx_keys, dst.first(total_len), header_len, pn_offset, pn_len, pn, part0, part1);
    if (!ok) {
        if (rec.has_crypto()) std::erase_if(sp.sent_crypto_ranges, [&](const auto& e) { return e.first == pn; });
        if (space == SpaceApp) {
            rec.for_each_tx_chunk([&](const SentStreamChunk& sc) {
                if (auto* st = find_stream(sc)) {
                    if (st->in_flight_chunks > 0) --st->in_flight_chunks;
                }
            });
        }
        return 0;
    }

    if (out_pn_offset) *out_pn_offset = pn_offset;
    ++sp.next_tx_pn;
    ++stat_packets_out_;
    if (!in_flight) {
        sp.last_ack_only_pn = pn;
        sp.last_ack_only_sent_ns = rec.sent_ns;
        return total_len;
    }
    rec.bytes = static_cast<std::uint32_t>(total_len);
    bytes_in_flight_ += total_len;
    if (rec.ack_eliciting()) {
        ++sp.ack_eliciting_in_flight;
        sp.last_ack_eliciting_sent_ns = rec.sent_ns;
    }
    sp.sent_packets.push_back(std::move(rec));
    return total_len;
}

std::size_t QuicConnection::poll_transmit(std::int64_t now_ns, DatagramSinkRef sink, std::size_t max_datagrams) {
    std::array<std::uint8_t, MaxUdpDatagramBytes> dgram;
    const auto acquire = [&]() noexcept -> std::span<std::uint8_t> { return dgram; };
    const auto commit = [&](std::size_t len) -> bool { return sink(std::span<const std::uint8_t>(dgram.data(), len)); };
    return poll_transmit_direct(now_ns, acquire, commit, max_datagrams);
}

std::size_t QuicConnection::poll_transmit_direct(
    std::int64_t now_ns,
    DirectSlotAcquireRef acquire_slot,
    DirectSlotCommitRef commit_slot,
    std::size_t max_datagrams) {
    if (state_ == QuicState::Closed || max_datagrams == 0) return 0;
    if (state_ == QuicState::Draining && !close_spaces_) return 0;

    // Fast steady-state 1-RTT path (skips 3-space scan and trailing idle build_space_packet).
    const bool app_only = (state_ == QuicState::Established && !close_spaces_ &&
                           spaces_[SpaceInitial].discarded && spaces_[SpaceHandshake].discarded);
    auto has_app_ctrl = [&]() noexcept {
        return !spaces_[SpaceApp].discarded &&
               (spaces_[SpaceApp].ack_needed || probe_packets_[SpaceApp] || key_probe_pending_ ||
                send_handshake_done_ || send_new_cid_ || pending_path_response_ ||
                conn_max_data_dirty_ || max_streams_bidi_dirty_ || max_streams_uni_dirty_);
    };
    if (app_only && tx_ready_slots_.empty() && !has_app_ctrl()) return 0;

    // Refill GSO-aligned token-bucket pacing burst budget only when actually needed.
    if (state_ == QuicState::Established && has_rtt_sample_ && now_ns >= next_pace_ns_) {
        const std::size_t min_burst = std::clamp<std::size_t>(cwnd_ / 4, 16 * max_datagram_size_, 64 * max_datagram_size_);
        const std::size_t max_burst = std::max<std::size_t>(cwnd_, min_burst);
        if (pace_burst_budget_ < max_burst) {
            const std::int64_t srtt = std::max<std::int64_t>(smoothed_rtt_ns_, 10'000LL);
            const std::int64_t elapsed = (next_pace_ns_ > 0) ? std::min<std::int64_t>(now_ns - next_pace_ns_, srtt) : srtt;
            const std::uint64_t earned = (static_cast<std::uint64_t>(elapsed) * cwnd_ * 5ULL) /
                                         (static_cast<std::uint64_t>(srtt) * 4ULL);
            pace_burst_budget_ = std::min<std::size_t>(
                max_burst,
                std::max<std::size_t>(pace_burst_budget_ + static_cast<std::size_t>(earned), min_burst));
        }
        next_pace_ns_ = now_ns;
    }

    std::size_t sent_dgrams = 0;
    bool rearm = false;

    while (sent_dgrams < max_datagrams) {
        const bool has_handshake_work = !app_only && (
            close_spaces_ ||
            (!spaces_[SpaceInitial].discarded && (spaces_[SpaceInitial].ack_needed || spaces_[SpaceInitial].tx_crypto_next < spaces_[SpaceInitial].tx_crypto.size() || !spaces_[SpaceInitial].tx_crypto_retransmit.empty() || probe_packets_[SpaceInitial] > 0)) ||
            (!spaces_[SpaceHandshake].discarded && (spaces_[SpaceHandshake].ack_needed || spaces_[SpaceHandshake].tx_crypto_next < spaces_[SpaceHandshake].tx_crypto.size() || !spaces_[SpaceHandshake].tx_crypto_retransmit.empty() || probe_packets_[SpaceHandshake] > 0)));
        const bool app_control_pending = has_app_ctrl();
        const bool app_stream_pending = (state_ == QuicState::Established && !spaces_[SpaceApp].discarded && !tx_ready_slots_.empty());

        if (!has_handshake_work && !app_control_pending && !app_stream_pending) break;
        if (!has_handshake_work && !app_control_pending && bytes_in_flight_ >= cwnd_) break;
        if (!has_handshake_work && !app_control_pending && next_pace_ns_ > now_ns && pace_burst_budget_ < max_datagram_size_) {
            break;
        }

        const auto slot = acquire_slot();
        if (slot.empty()) break;

        std::size_t dgram_len = 0;
        bool any_ack_eliciting = false;

        if (app_only) [[likely]] {
            // Multi-stage RFC 8899 DPLPMTUD ladder (1232 -> 1452 -> 4096 -> 8940) on established
            // bulk connections; emit after datagram 0 so application data is never delayed.
            const std::size_t probe_target =
                (sent_dgrams > 0 && pmtud_state_ == 0 && handshake_confirmed_ &&
                 stat_bytes_out_ >= max_datagram_size_ * 6 && max_datagrams >= 4 && !app_control_pending &&
                 !tx_ready_slots_.empty())
                    ? next_pmtud_probe_target(slot.size())
                    : 0;
            if (probe_target > 0 && bytes_in_flight_ + probe_target <= cwnd_) [[unlikely]] {
                dgram_len = build_pmtud_probe(slot, probe_target, now_ns, false, nullptr, nullptr);
                any_ack_eliciting = (dgram_len > 0);
            } else {
                const std::size_t cap = std::min<std::size_t>(max_datagram_size_, slot.size());
                if (cap >= 48 && can_send_more_bytes(64)) {
                    std::size_t allowed = cap;
                    if (!peer_address_validated_) [[unlikely]] {
                        const std::uint64_t budget = (pre_val_bytes_rx_ * 3 > pre_val_bytes_tx_)
                            ? (pre_val_bytes_rx_ * 3 - pre_val_bytes_tx_) : 0;
                        allowed = std::min<std::size_t>(allowed, static_cast<std::size_t>(budget));
                    }
                    if (allowed >= 48) {
                        dgram_len = build_space_packet(SpaceApp, slot, allowed, now_ns, 0, any_ack_eliciting);
                    }
                }
            }
        } else {
            const std::size_t cap = std::min<std::size_t>(max_datagram_size_, slot.size());
            // Coalesce Initial + Handshake + 1-RTT into a single UDP datagram when space allows!
            bool dgram_has_ack_eliciting_initial = false;
            for (std::size_t s = 0; s < NumSpaces; ++s) {
                if (spaces_[s].discarded || !spaces_[s].tx_keys.ready) continue;
                const std::size_t room = cap - dgram_len;
                if (room < 48) break;
                if (!can_send_more_bytes(dgram_len + 64)) break;
                std::size_t allowed = room;
                if (!peer_address_validated_) {
                    const std::uint64_t budget = (pre_val_bytes_rx_ * 3 > pre_val_bytes_tx_ + dgram_len)
                        ? (pre_val_bytes_rx_ * 3 - pre_val_bytes_tx_ - dgram_len) : 0;
                    allowed = std::min<std::size_t>(allowed, static_cast<std::size_t>(budget));
                    if (allowed < 48) break;
                }
                std::size_t min_pkt_bytes = 0;
                if (s == SpaceInitial) {
                    const bool hs_ready_to_coalesce = !spaces_[SpaceHandshake].discarded && spaces_[SpaceHandshake].tx_keys.ready &&
                        (spaces_[SpaceHandshake].tx_crypto_next < spaces_[SpaceHandshake].tx_crypto.size() || !spaces_[SpaceHandshake].tx_crypto_retransmit.empty());
                    if (cfg_.role == QuicRole::Client || (!hs_ready_to_coalesce && allowed >= MinInitialDatagramBytes)) {
                        min_pkt_bytes = MinInitialDatagramBytes;
                    }
                } else if (s == SpaceHandshake && dgram_has_ack_eliciting_initial && dgram_len < MinInitialDatagramBytes) {
                    min_pkt_bytes = std::min(allowed, MinInitialDatagramBytes - dgram_len);
                }
                bool ae = false;
                const std::size_t n = build_space_packet(
                    static_cast<PnSpace>(s), slot.subspan(dgram_len), allowed, now_ns, min_pkt_bytes, ae);
                if (n > 0) {
                    dgram_len += n;
                    any_ack_eliciting = any_ack_eliciting || ae;
                    if (s == SpaceInitial && ae) dgram_has_ack_eliciting_initial = true;
                    if (s == SpaceApp) break; // Short header 1-RTT must be the last packet in a coalesced datagram
                }
            }
        }

        if (dgram_len == 0) break;
        rearm |= any_ack_eliciting;

        if (!commit_slot(dgram_len)) break;

        stat_bytes_out_ += dgram_len;
        if (!peer_address_validated_) pre_val_bytes_tx_ += dgram_len;
        ++sent_dgrams;

        // Update GSO-aligned pacing budget for 1-RTT bulk traffic.
        // Guard on min_rtt_ns_ > 500 us so loopback / datacenter LAN bursts (where transient
        // socket queuing can inflate smoothed_rtt_ns_) never hit artificial kernel timer stalls.
        if (state_ == QuicState::Established && any_ack_eliciting && has_rtt_sample_ && min_rtt_ns_ > 500'000LL) {
            if (pace_burst_budget_ >= dgram_len) {
                pace_burst_budget_ -= dgram_len;
            } else {
                pace_burst_budget_ = 0;
                const std::int64_t srtt = std::max<std::int64_t>(smoothed_rtt_ns_, 10'000LL);
                const std::size_t burst_bytes = std::clamp<std::size_t>(cwnd_ / 4, 16 * max_datagram_size_, 64 * max_datagram_size_);
                const std::int64_t quantum_ns = (static_cast<std::int64_t>(burst_bytes) * srtt * 4) /
                                                static_cast<std::int64_t>(std::max<std::size_t>(cwnd_ * 5, 1));
                next_pace_ns_ = std::max(now_ns, next_pace_ns_) + std::clamp<std::int64_t>(quantum_ns, 10'000LL, 1'000'000LL);
            }
        }
    }

    if (rearm) arm_loss_and_pto_timers();
    return sent_dgrams;
}

std::size_t QuicConnection::poll_transmit_direct_batched(
    std::int64_t now_ns,
    DirectSlotAcquireRef acquire_slot,
    DirectSlotCommitRef commit_slot,
    std::size_t max_datagrams) {
    if (state_ != QuicState::Established || close_spaces_ ||
        !spaces_[SpaceInitial].discarded || !spaces_[SpaceHandshake].discarded ||
        !peer_address_validated_ || max_datagrams <= 1) {
        return poll_transmit_direct(now_ns, acquire_slot, commit_slot, max_datagrams);
    }

    auto has_app_ctrl = [&]() noexcept {
        return !spaces_[SpaceApp].discarded &&
               (spaces_[SpaceApp].ack_needed || probe_packets_[SpaceApp] || key_probe_pending_ ||
                send_handshake_done_ || send_new_cid_ || pending_path_response_ ||
                conn_max_data_dirty_ || max_streams_bidi_dirty_ || max_streams_uni_dirty_);
    };
    if (tx_ready_slots_.empty() && !has_app_ctrl()) return 0;

    if (has_rtt_sample_ && now_ns >= next_pace_ns_) {
        const std::size_t min_burst = std::clamp<std::size_t>(cwnd_ / 4, 16 * max_datagram_size_, 64 * max_datagram_size_);
        const std::size_t max_burst = std::max<std::size_t>(cwnd_, min_burst);
        if (pace_burst_budget_ < max_burst) {
            const std::int64_t srtt = std::max<std::int64_t>(smoothed_rtt_ns_, 10'000LL);
            const std::int64_t elapsed = (next_pace_ns_ > 0) ? std::min<std::int64_t>(now_ns - next_pace_ns_, srtt) : srtt;
            const std::uint64_t earned = (static_cast<std::uint64_t>(elapsed) * cwnd_ * 5ULL) /
                                         (static_cast<std::uint64_t>(srtt) * 4ULL);
            pace_burst_budget_ = std::min<std::size_t>(
                max_burst,
                std::max<std::size_t>(pace_burst_budget_ + static_cast<std::size_t>(earned), min_burst));
        }
        next_pace_ns_ = now_ns;
    }

    struct PendingHp {
        std::uint8_t* ptr;
        std::uint8_t pn_offset;
        std::uint8_t pn_len;
    };
    std::array<PendingHp, 8> pending_hp;
    std::size_t pending_n = 0;

    auto flush_hp = [&]() noexcept {
        if (pending_n == 0) return;
        alignas(16) std::uint8_t samples[8 * 16];
        alignas(16) std::uint8_t masks[8 * 16];
        for (std::size_t i = 0; i < pending_n; ++i) {
            std::memcpy(samples + i * 16, pending_hp[i].ptr + pending_hp[i].pn_offset + 4, 16);
        }
        spaces_[SpaceApp].tx_keys.hp.encrypt_blocks_ecb(samples, masks, pending_n);
        for (std::size_t i = 0; i < pending_n; ++i) {
            apply_header_protection_mask(
                std::span<std::uint8_t>(pending_hp[i].ptr,
                                        static_cast<std::size_t>(pending_hp[i].pn_offset) + pending_hp[i].pn_len),
                pending_hp[i].pn_offset,
                pending_hp[i].pn_len,
                std::span<const std::uint8_t, 5>(masks + i * 16, 5));
        }
        pending_n = 0;
    };

    std::size_t sent_dgrams = 0;
    bool rearm = false;

    while (sent_dgrams < max_datagrams) {
        const bool app_control_pending = has_app_ctrl();
        const bool app_stream_pending = !spaces_[SpaceApp].discarded && !tx_ready_slots_.empty();
        if (!app_control_pending && !app_stream_pending) break;
        if (!app_control_pending && bytes_in_flight_ >= cwnd_) break;
        if (!app_control_pending && next_pace_ns_ > now_ns && pace_burst_budget_ < max_datagram_size_) break;

        const auto slot = acquire_slot();
        if (slot.empty()) break;

        std::size_t dgram_len = 0;
        std::size_t pn_offset = 0;
        std::size_t pn_len = 0;
        bool any_ack_eliciting = false;

        const std::size_t probe_target =
            (sent_dgrams > 0 && pmtud_state_ == 0 && handshake_confirmed_ &&
             stat_bytes_out_ >= max_datagram_size_ * 6 && max_datagrams >= 4 && !app_control_pending &&
             !tx_ready_slots_.empty())
                ? next_pmtud_probe_target(slot.size())
                : 0;
        if (probe_target > 0 && bytes_in_flight_ + probe_target <= cwnd_) [[unlikely]] {
            dgram_len = build_pmtud_probe(slot, probe_target, now_ns, true, &pn_offset, &pn_len);
            any_ack_eliciting = (dgram_len > 0);
        } else {
            const std::size_t cap = std::min<std::size_t>(max_datagram_size_, slot.size());
            if (cap < 48) break;
            dgram_len = build_space_packet(SpaceApp, slot, cap, now_ns, 0, any_ack_eliciting, true, &pn_offset, &pn_len);
        }

        if (dgram_len == 0) break;
        rearm |= any_ack_eliciting;

        if (!commit_slot(dgram_len)) {
            flush_hp();
            break;
        }
        pending_hp[pending_n++] = {slot.data(), static_cast<std::uint8_t>(pn_offset), static_cast<std::uint8_t>(pn_len)};
        if (pending_n == 8) flush_hp();

        stat_bytes_out_ += dgram_len;
        ++sent_dgrams;

        if (any_ack_eliciting && has_rtt_sample_ && min_rtt_ns_ > 500'000LL) {
            if (pace_burst_budget_ >= dgram_len) {
                pace_burst_budget_ -= dgram_len;
            } else {
                pace_burst_budget_ = 0;
                const std::int64_t srtt = std::max<std::int64_t>(smoothed_rtt_ns_, 10'000LL);
                const std::size_t burst_bytes = std::clamp<std::size_t>(cwnd_ / 4, 16 * max_datagram_size_, 64 * max_datagram_size_);
                const std::int64_t quantum_ns = (static_cast<std::int64_t>(burst_bytes) * srtt * 4) /
                                                static_cast<std::int64_t>(std::max<std::size_t>(cwnd_ * 5, 1));
                next_pace_ns_ = std::max(now_ns, next_pace_ns_) + std::clamp<std::int64_t>(quantum_ns, 10'000LL, 1'000'000LL);
            }
        }
        if (is_draining() || is_closed()) break;
    }

    flush_hp();
    if (rearm) arm_loss_and_pto_timers();
    return sent_dgrams;
}

void QuicConnection::promote_warm_stream_window(std::uint64_t stream_id, std::uint64_t hinted_bytes) noexcept {
    if (!cfg_.adaptive_transport || pressure_ != http::ServerPressureLevel::Normal) return;
    auto* st = find_stream(stream_id);
    if (!st || st->rx_fin_offset || st->rx_reset || st->rx_stopped) return;
    if (target_stream_recv_window_ <= st->rx_max_data) return;
    const std::uint64_t desired = std::min<std::uint64_t>(
        st->rx_consumed + std::max<std::uint64_t>(hinted_bytes + 64, InitialStreamRecvWindow),
        st->rx_consumed + target_stream_recv_window_);
    if (desired > st->rx_max_data) {
        st->rx_max_data = desired;
        st->rx_max_data_dirty = true;
        mark_stream_tx_ready(*st);
    }
}

std::optional<std::uint64_t> QuicConnection::open_local_bidi_stream() {
    const std::uint64_t seq = next_local_bidi_id_ >> 2;
    if (peer_tp_ready_ && seq >= peer_max_bidi_streams_) return std::nullopt;
    const std::uint64_t id = next_local_bidi_id_;
    next_local_bidi_id_ += 4;
    auto& st = open_stream_slot(id);
    st.rx_max_data = local_tp_.initial_max_stream_data_bidi_local;
    st.tx_max_data = peer_tp_ready_ ? peer_tp_.initial_max_stream_data_bidi_remote : InitialStreamRecvWindow;
    return id;
}

std::optional<std::uint64_t> QuicConnection::open_local_uni_stream() {
    const std::uint64_t seq = next_local_uni_id_ >> 2;
    if (peer_tp_ready_ && seq >= peer_max_uni_streams_) return std::nullopt;
    const std::uint64_t id = next_local_uni_id_;
    next_local_uni_id_ += 4;
    auto& st = open_stream_slot(id);
    st.rx_max_data = 0;
    st.tx_max_data = peer_tp_ready_ ? peer_tp_.initial_max_stream_data_uni : InitialStreamRecvWindow;
    return id;
}

std::size_t QuicConnection::write_stream(std::uint64_t stream_id, std::span<const std::uint8_t> data, bool fin) {
    return write_stream_pair(stream_id, data, {}, fin);
}

std::size_t QuicConnection::write_stream_pair(
    std::uint64_t stream_id,
    std::span<const std::uint8_t> head,
    std::span<const std::uint8_t> body,
    bool fin,
    std::size_t reserve_tail) {
    auto* st = find_stream(stream_id);
    if (!st || !st->accepts_writes()) return 0;
    st->trim_sent_prefix();
    const auto room = st->send_room();
    const auto take_head = std::min(head.size(), room);
    const auto take_body = std::min(body.size(), room - take_head);
    const auto take = take_head + take_body;
    if (take > RetainedSendBytes && st->tx_buf.empty() && st->tx_buf.buf.capacity() < take &&
        spare_tx_buf_.capacity() >= take && spare_tx_buf_.capacity() <= take * 2 + 4096) {
        st->tx_buf.buf = std::move(spare_tx_buf_);
        st->tx_buf.clear();
    }
    if (take_body) {
        const auto extra = fin ? 0 : std::min({room - take, reserve_tail, MaxSendReserveHint});
        st->tx_buf.append_parts(head.first(take_head), body.first(take_body), {}, {}, extra);
    } else if (take_head) st->tx_buf.append(head.first(take_head));
    if (fin && take_head == head.size() && take_body == body.size()) st->tx_fin_queued = true;
    if (take || st->tx_fin_queued) mark_stream_tx_ready(*st);
    return take;
}

QuicConnection::InlineH3WriteResult QuicConnection::write_h3_response_inline(
    std::uint64_t stream_id,
    std::span<const std::uint8_t> hdr_prefix,
    std::span<const std::uint8_t> hdr_block,
    bool end_with_headers,
    std::span<const std::uint8_t> data_prefix,
    std::span<const std::uint8_t> data_body,
    std::size_t send_high_water) {
    auto* st = find_stream(stream_id);
    if (!st || !st->accepts_writes()) return InlineH3WriteResult::Failed;
    st->trim_sent_prefix();
    const auto room = st->send_room();
    if (hdr_prefix.size() > room || hdr_block.size() > room - hdr_prefix.size()) {
        return InlineH3WriteResult::Failed;
    }

    // Apply the high-water check to the queue as it will be after HEADERS.
    // DATA is either queued in full with FIN or left to the stream writer.
    const auto headers = hdr_prefix.size() + hdr_block.size();
    const auto end = st->tx_ack_base_off + st->tx_buf.size() + headers;
    const auto buffered = end > st->tx_next_off ? end - st->tx_next_off : 0;
    const auto remaining = room - headers;
    const bool include_data = !end_with_headers && (!data_prefix.empty() || !data_body.empty()) &&
        buffered < send_high_water && data_prefix.size() <= remaining &&
        data_body.size() <= remaining - data_prefix.size();
    if (!include_data) {
        data_prefix = {};
        data_body = {};
    }
    const auto required = headers + data_prefix.size() + data_body.size();
    if (include_data && required > RetainedSendBytes && st->tx_buf.empty() &&
        st->tx_buf.buf.capacity() < required) {
        if (spare_tx_buf_.capacity() >= required && spare_tx_buf_.capacity() <= required * 2) {
            st->tx_buf.buf = std::move(spare_tx_buf_);
            st->tx_buf.clear();
        } else if (spare_send_buffer.cap >= required && spare_send_buffer.cap <= required * 2) {
            st->tx_buf.buf.ptr = std::move(spare_send_buffer.ptr);
            st->tx_buf.buf.cap = std::exchange(spare_send_buffer.cap, 0);
            st->tx_buf.buf.sz = 0;
            st->tx_buf.head = 0;
        }
    }
    st->tx_buf.append_parts(hdr_prefix, hdr_block, data_prefix, data_body);
    st->tx_fin_queued = end_with_headers || include_data;
    mark_stream_tx_ready(*st);
    return st->tx_fin_queued ? InlineH3WriteResult::Complete : InlineH3WriteResult::HeadersOnly;
}

QuicConnection::StreamSendWindow QuicConnection::stream_send_window(std::uint64_t stream_id) const noexcept {
    const auto* st = find_stream(stream_id);
    if (!st) return {};
    const std::uint64_t end = st->tx_ack_base_off + st->tx_buf.size();
    const auto buffered = end > st->tx_next_off ? static_cast<std::size_t>(end - st->tx_next_off) : 0;
    return {buffered, st->accepts_writes() ? st->send_room() : 0};
}

bool QuicConnection::stream_can_send_more(std::uint64_t stream_id) const noexcept {
    return stream_send_room(stream_id) != 0;
}

std::size_t QuicConnection::read_stream(std::uint64_t stream_id, std::vector<std::uint8_t>& out, std::size_t max_bytes, bool& out_fin) {
    out_fin = false;
    auto* st_ptr = find_stream(stream_id);
    if (!st_ptr) return 0;
    auto& st = *st_ptr;
    const std::size_t take = std::min(max_bytes, st.readable());
    if (take > 0) {
        st.rx_store.read_into(out, take);
    }
    out_fin = finish_stream_read(st, take);
    return take;
}

QuicConnection::StreamView QuicConnection::peek_stream(std::uint64_t stream_id) const noexcept {
    const auto* st = find_stream(stream_id);
    if (!st || st->rx_stopped || st->rx_reset) return {};
    if (!st->readable()) return {{}, st->rx_fin_seen};
    return {st->rx_store.slice(0, st->readable()), st->rx_fin_seen};
}

bool QuicConnection::consume_stream(std::uint64_t stream_id, std::size_t bytes) {
    auto* st = find_stream(stream_id);
    if (!st || st->rx_stopped || st->rx_reset || bytes > st->readable()) return false;
    if (bytes) st->rx_store.consume_prefix(bytes);
    finish_stream_read(*st, bytes);
    return true;
}

bool QuicConnection::finish_stream_read(StreamState& st, std::size_t take) {
    if (take) {
        st.rx_consumed += take;
        consume_connection_credit(take);

        // Batched half-window MAX_STREAM_DATA / MAX_DATA replenishment
        if (!st.rx_fin_offset && !st.rx_reset) {
            const std::uint64_t remaining_win = (st.rx_max_data > st.rx_consumed) ? (st.rx_max_data - st.rx_consumed) : 0;
            // A new stream has only its initial grant, even on a warm link.
            // Avoid sending a credit frame for the first byte of every tiny stream.
            if (remaining_win <= std::min(st.rx_max_data, target_stream_recv_window_) / 2) {
                const std::uint64_t next_max = st.rx_consumed + target_stream_recv_window_;
                if (next_max > st.rx_max_data) {
                    st.rx_max_data = next_max;
                    st.rx_max_data_dirty = true;
                    mark_stream_tx_ready(st);
                }
            }
        }
    }
    const bool fin = st.rx_fin_seen && st.readable() == 0;
    if (fin) close_stream_state_if_done(st);
    return fin;
}

std::size_t QuicConnection::stream_readable_bytes(std::uint64_t stream_id) const noexcept {
    const auto* st = find_stream(stream_id);
    return st ? st->readable() : 0;
}

bool QuicConnection::stream_is_fin(std::uint64_t stream_id) const noexcept {
    const auto* st = find_stream(stream_id);
    return st && st->rx_fin_seen && st->readable() == 0;
}

void QuicConnection::reset_stream(std::uint64_t stream_id, std::uint64_t app_error_code) {
    if (auto* st = find_stream(stream_id)) {
        if (st->tx_fin_sent || st->tx_reset_sent || st->tx_reset_queued) return;
        st->tx_reset_queued = true;
        st->tx_reset_error = app_error_code;
        st->tx_buf.clear();
        st->tx_retransmit.clear();
        mark_stream_tx_ready(*st);
    }
}

void QuicConnection::stop_sending(std::uint64_t stream_id, std::uint64_t app_error_code) {
    if (auto* st = find_stream(stream_id)) {
        if (st->rx_stopped || st->rx_reset || (is_local_stream(stream_id) && !is_bidi_stream(stream_id))) return;
        st->rx_stopped = true;
        st->rx_max_data_dirty = false;
        retire_unread(*st);
        st->discard_rx_storage();
        if (st->event_pos < pending_events_.size() && pending_events_[st->event_pos].stream_id == stream_id) {
            auto& event = pending_events_[st->event_pos];
            event.readable = event.fin = false;
            prune_read_events_ = true;
        }
        if (st->rx_fin_offset) {
            close_stream_state_if_done(*st);
            return;
        }
        st->stop_sending_queued = true;
        st->stop_sending_error = app_error_code;
        mark_stream_tx_ready(*st);
    }
}

void QuicConnection::close_stream_state_if_done(std::uint64_t stream_id) {
    const std::size_t idx = find_stream_slot(stream_id);
    if (idx == kNoStreamSlot) return;
    close_stream_state_if_done(stream_slots_[idx]);
}

void QuicConnection::close_stream_state_if_done(StreamState& st) {
    const std::uint64_t stream_id = st.id;
    const std::size_t idx = st.slot_idx;
    const bool rx_done = !is_bidi_stream(stream_id) && is_local_stream(stream_id)
        ? true : ((st.rx_fin_seen && st.readable() == 0) || st.rx_reset || (st.rx_stopped && st.rx_fin_offset));
    const bool tx_done = !is_bidi_stream(stream_id) && !is_local_stream(stream_id)
        ? true : (st.tx_terminal_acked && (st.tx_reset_sent || st.tx_buf.empty()));
    if (!rx_done || !tx_done) return;

    // O(1) check: ensure no in-flight packets still carry unacked chunks of this stream.
    if (st.in_flight_chunks != 0) return;

    if (!is_local_stream(stream_id)) {
        const std::uint64_t seq = stream_id >> 2;
        if (is_bidi_stream(stream_id)) {
            closed_peer_bidi_.mark_closed(seq);
            ++completed_peer_bidi_streams_;
        } else {
            closed_peer_uni_.mark_closed(seq);
            ++completed_peer_uni_streams_;
        }
        maybe_replenish_peer_streams();
    }
    unmark_stream_tx_ready(st);
    const std::size_t rpos = st.rr_pos;
    if (rpos < stream_rr_slots_.size()) {
        const std::size_t last_slot = stream_rr_slots_.back();
        stream_rr_slots_[rpos] = last_slot;
        stream_rr_slots_.pop_back();
        if (last_slot != idx) stream_slots_[last_slot].rr_pos = rpos;
    }
    if (st.tx_buf.buf.capacity() > RetainedSendBytes && st.tx_buf.buf.capacity() <= MaxConnSpareTxBytes &&
        st.tx_buf.buf.capacity() >= spare_tx_buf_.capacity()) {
        st.tx_buf.clear();
        spare_tx_buf_ = std::move(st.tx_buf.buf);
    }
    stream_slots_.release(idx);
    if (!tx_ready_slots_.empty()) stream_rr_cursor_ %= tx_ready_slots_.size();
    else stream_rr_cursor_ = 0;
}

void QuicConnection::mark_stream_event(StreamState& st, bool readable, bool fin, bool reset, bool stop_sending, std::uint64_t err) {
    // A drain swaps out the whole array. Verify the ID before reusing the
    // cached index, including after a slot is recycled for another stream.
    if (st.event_pos >= pending_events_.size() || pending_events_[st.event_pos].stream_id != st.id) {
        st.event_pos = pending_events_.size();
        pending_events_.push_back(QuicStreamEvent{st.id, readable, fin, reset, stop_sending, err});
        return;
    }
    auto& target = pending_events_[st.event_pos];
    if (readable) target.readable = true;
    if (fin) target.fin = true;
    if (reset) {
        target.readable = target.fin = false;
        target.reset_by_peer = true;
        target.peer_error_code = err;
    }
    if (stop_sending) { target.stop_sending_by_peer = true; target.peer_error_code = err; }
}

void QuicConnection::drain_stream_events_into(std::vector<QuicStreamEvent>& out) {
    out.clear();
    out.swap(pending_events_);
    if (prune_read_events_) [[unlikely]] {
        std::erase_if(out, [](const auto& ev) {
            return !ev.readable && !ev.fin && !ev.reset_by_peer && !ev.stop_sending_by_peer;
        });
        prune_read_events_ = false;
    }
}

std::vector<QuicStreamEvent> QuicConnection::take_stream_events() {
    std::vector<QuicStreamEvent> out;
    drain_stream_events_into(out);
    return out;
}

} // namespace fsus::quic
