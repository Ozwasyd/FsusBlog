module fsus.quic.wire;

import std;
import fsus.types;

namespace fsus::quic {

bool read_varint(std::span<const std::uint8_t> buf, std::size_t& pos, std::uint64_t& out) noexcept {
    if (pos >= buf.size()) return false;
    const std::uint8_t first = buf[pos];
    const std::uint8_t prefix = first >> 6;
    const std::size_t len = std::size_t{1} << prefix;
    if (pos + len > buf.size()) return false;
    std::uint64_t v = first & 0x3Fu;
    for (std::size_t i = 1; i < len; ++i) {
        v = (v << 8) | buf[pos + i];
    }
    pos += len;
    out = v;
    return true;
}

std::size_t write_varint(std::uint8_t* dst, std::size_t cap, std::uint64_t v) noexcept {
    const std::size_t len = varint_encoded_len(v);
    if (len == 0 || len > cap) return 0;
    if (len == 1) {
        dst[0] = static_cast<std::uint8_t>(v);
    } else if (len == 2) {
        dst[0] = static_cast<std::uint8_t>(0x40u | ((v >> 8) & 0x3Fu));
        dst[1] = static_cast<std::uint8_t>(v & 0xFFu);
    } else if (len == 4) {
        dst[0] = static_cast<std::uint8_t>(0x80u | ((v >> 24) & 0x3Fu));
        dst[1] = static_cast<std::uint8_t>((v >> 16) & 0xFFu);
        dst[2] = static_cast<std::uint8_t>((v >> 8) & 0xFFu);
        dst[3] = static_cast<std::uint8_t>(v & 0xFFu);
    } else {
        dst[0] = static_cast<std::uint8_t>(0xC0u | ((v >> 56) & 0x3Fu));
        dst[1] = static_cast<std::uint8_t>((v >> 48) & 0xFFu);
        dst[2] = static_cast<std::uint8_t>((v >> 40) & 0xFFu);
        dst[3] = static_cast<std::uint8_t>((v >> 32) & 0xFFu);
        dst[4] = static_cast<std::uint8_t>((v >> 24) & 0xFFu);
        dst[5] = static_cast<std::uint8_t>((v >> 16) & 0xFFu);
        dst[6] = static_cast<std::uint8_t>((v >> 8) & 0xFFu);
        dst[7] = static_cast<std::uint8_t>(v & 0xFFu);
    }
    return len;
}

void append_varint(std::vector<std::uint8_t>& out, std::uint64_t v) {
    std::array<std::uint8_t, 8> tmp{};
    const std::size_t n = write_varint(tmp.data(), tmp.size(), v);
    if (n > 0) out.insert(out.end(), tmp.begin(), tmp.begin() + static_cast<std::ptrdiff_t>(n));
}

std::size_t packet_number_length(std::uint64_t full_pn, std::optional<std::uint64_t> largest_acked) noexcept {
    // RFC 9000 Appendix A.2
    const std::uint64_t num_unacked = largest_acked.has_value()
        ? (full_pn > *largest_acked ? full_pn - *largest_acked : 1ULL)
        : (full_pn + 1ULL);
    if (num_unacked < (1ULL << 7)) return 1;
    if (num_unacked < (1ULL << 15)) return 2;
    if (num_unacked < (1ULL << 23)) return 3;
    return 4;
}

std::uint64_t decode_packet_number(std::uint64_t largest_pn, std::uint32_t truncated_pn, std::size_t pn_nbits) noexcept {
    // Exact RFC 9000 Appendix A.3 algorithm
    const std::uint64_t expected_pn = largest_pn + 1ULL;
    const std::uint64_t pn_win = 1ULL << pn_nbits;
    const std::uint64_t pn_hwin = pn_win / 2ULL;
    const std::uint64_t pn_mask = pn_win - 1ULL;
    const std::uint64_t candidate_pn = (expected_pn & ~pn_mask) | static_cast<std::uint64_t>(truncated_pn);
    if (candidate_pn + pn_hwin <= expected_pn && candidate_pn < (1ULL << 62) - pn_win) {
        return candidate_pn + pn_win;
    }
    if (candidate_pn > expected_pn + pn_hwin && candidate_pn >= pn_win) {
        return candidate_pn - pn_win;
    }
    return candidate_pn;
}

bool parse_packet_header(
    std::span<const std::uint8_t> datagram,
    std::size_t expected_short_dcid_len,
    ParsedPacketHeader& out) noexcept {
    out = ParsedPacketHeader{};
    if (datagram.empty()) return false;
    const std::uint8_t first = datagram[0];

    if ((first & 0x80u) != 0) {
        // Long Header (RFC 9000 §17.2)
        if (datagram.size() < 7) return false;
        out.version = read_u32_be(datagram.data() + 1);
        std::size_t pos = 5;
        const std::uint8_t dcid_len = datagram[pos++];
        if (dcid_len > MaxConnectionIdLen || pos + dcid_len + 1 > datagram.size()) return false;
        out.dcid.len = dcid_len;
        if (dcid_len > 0) std::memcpy(out.dcid.bytes.data(), datagram.data() + pos, dcid_len);
        pos += dcid_len;
        const std::uint8_t scid_len = datagram[pos++];
        if (scid_len > MaxConnectionIdLen || pos + scid_len > datagram.size()) return false;
        out.scid.len = scid_len;
        if (scid_len > 0) std::memcpy(out.scid.bytes.data(), datagram.data() + pos, scid_len);
        pos += scid_len;

        if (out.version == 0) {
            out.type = PacketType::VersionNegotiation;
            out.pn_offset = pos;
            out.payload_end = datagram.size();
            return true;
        }
        // RFC 9000 §17.2: Fixed bit (0x40) MUST be 1 for QUIC v1 long headers.
        if ((first & 0x40u) == 0) return false;

        const std::uint8_t ltype = (first >> 4) & 0x03u;
        if (ltype == 0) out.type = PacketType::Initial;
        else if (ltype == 1) out.type = PacketType::ZeroRtt;
        else if (ltype == 2) out.type = PacketType::Handshake;
        else out.type = PacketType::Retry;

        if (out.type == PacketType::Retry) {
            out.pn_offset = pos;
            out.payload_end = datagram.size();
            return true;
        }
        if (out.type == PacketType::Initial) {
            std::uint64_t token_len = 0;
            if (!read_varint(datagram, pos, token_len) || token_len > datagram.size() - pos) return false;
            out.token = datagram.subspan(pos, static_cast<std::size_t>(token_len));
            pos += static_cast<std::size_t>(token_len);
        }
        std::uint64_t length = 0;
        if (!read_varint(datagram, pos, length)) return false;
        if (length > datagram.size() - pos) return false;
        out.pn_offset = pos;
        out.payload_end = pos + static_cast<std::size_t>(length);
        return true;
    }

    // Short Header 1-RTT (RFC 9000 §17.3)
    if ((first & 0x40u) == 0) return false;
    if (expected_short_dcid_len > MaxConnectionIdLen || 1 + expected_short_dcid_len > datagram.size()) return false;
    out.type = PacketType::OneRtt;
    out.version = QuicVersion1;
    out.dcid.len = static_cast<std::uint8_t>(expected_short_dcid_len);
    if (expected_short_dcid_len > 0) {
        std::memcpy(out.dcid.bytes.data(), datagram.data() + 1, expected_short_dcid_len);
    }
    out.pn_offset = 1 + expected_short_dcid_len;
    out.payload_end = datagram.size();
    return true;
}

std::size_t write_long_header(
    std::span<std::uint8_t> dst,
    PacketType type,
    const ConnectionId& dcid,
    const ConnectionId& scid,
    std::span<const std::uint8_t> token,
    std::uint64_t packet_number,
    std::size_t pn_len,
    std::size_t plaintext_len,
    std::size_t& out_pn_offset) noexcept {
    if (pn_len < 1 || pn_len > 4) return 0;
    std::uint8_t ltype = 0;
    if (type == PacketType::Initial) ltype = 0;
    else if (type == PacketType::ZeroRtt) ltype = 1;
    else if (type == PacketType::Handshake) ltype = 2;
    else return 0;

    const std::uint64_t length_val = static_cast<std::uint64_t>(pn_len + plaintext_len + AeadTagSize);
    const std::size_t length_vi = varint_encoded_len(length_val);
    const std::size_t tok_vi = (type == PacketType::Initial) ? (varint_encoded_len(token.size()) + token.size()) : 0;
    const std::size_t total_hdr = 1 + 4 + 1 + dcid.len + 1 + scid.len + tok_vi + length_vi + pn_len;
    if (total_hdr > dst.size()) return 0;

    std::size_t pos = 0;
    dst[pos++] = static_cast<std::uint8_t>(0xC0u | (ltype << 4) | ((pn_len - 1) & 0x03u));
    write_u32_be(dst.data() + pos, QuicVersion1);
    pos += 4;
    dst[pos++] = dcid.len;
    if (dcid.len > 0) { std::memcpy(dst.data() + pos, dcid.bytes.data(), dcid.len); pos += dcid.len; }
    dst[pos++] = scid.len;
    if (scid.len > 0) { std::memcpy(dst.data() + pos, scid.bytes.data(), scid.len); pos += scid.len; }
    if (type == PacketType::Initial) {
        pos += write_varint(dst.data() + pos, dst.size() - pos, token.size());
        if (!token.empty()) { std::memcpy(dst.data() + pos, token.data(), token.size()); pos += token.size(); }
    }
    pos += write_varint(dst.data() + pos, dst.size() - pos, length_val);
    out_pn_offset = pos;
    for (std::size_t i = 0; i < pn_len; ++i) {
        dst[pos + i] = static_cast<std::uint8_t>((packet_number >> ((pn_len - 1 - i) * 8)) & 0xFFu);
    }
    return pos + pn_len;
}

std::size_t write_short_header(
    std::span<std::uint8_t> dst,
    const ConnectionId& dcid,
    bool key_phase,
    std::uint64_t packet_number,
    std::size_t pn_len,
    std::size_t& out_pn_offset) noexcept {
    if (pn_len < 1 || pn_len > 4) return 0;
    const std::size_t total_hdr = 1 + dcid.len + pn_len;
    if (total_hdr > dst.size()) return 0;
    std::size_t pos = 0;
    dst[pos++] = static_cast<std::uint8_t>(0x40u | (key_phase ? 0x04u : 0x00u) | ((pn_len - 1) & 0x03u));
    if (dcid.len > 0) { std::memcpy(dst.data() + pos, dcid.bytes.data(), dcid.len); pos += dcid.len; }
    out_pn_offset = pos;
    for (std::size_t i = 0; i < pn_len; ++i) {
        dst[pos + i] = static_cast<std::uint8_t>((packet_number >> ((pn_len - 1 - i) * 8)) & 0xFFu);
    }
    return pos + pn_len;
}

std::vector<std::uint8_t> encode_version_negotiation(
    const ConnectionId& client_scid,
    const ConnectionId& client_dcid) {
    std::vector<std::uint8_t> out;
    out.reserve(1 + 4 + 1 + client_scid.len + 1 + client_dcid.len + 4);
    out.push_back(0x80u | 0x40u);
    out.insert(out.end(), {0, 0, 0, 0}); // Version = 0
    out.push_back(client_scid.len);
    out.insert(out.end(), client_scid.bytes.begin(), client_scid.bytes.begin() + client_scid.len);
    out.push_back(client_dcid.len);
    out.insert(out.end(), client_dcid.bytes.begin(), client_dcid.bytes.begin() + client_dcid.len);
    std::array<std::uint8_t, 4> v1{};
    write_u32_be(v1.data(), QuicVersion1);
    out.insert(out.end(), v1.begin(), v1.end());
    return out;
}

bool parse_frame(std::span<const std::uint8_t> payload, std::size_t& pos, ParsedFrame& out) noexcept {
    out = ParsedFrame{};
    if (pos >= payload.size()) return false;
    std::uint64_t ftype = 0;
    if (!read_varint(payload, pos, ftype)) return false;

    if (ftype == 0x00) {
        // Coalesce contiguous PADDING bytes into one Padding frame
        while (pos < payload.size() && payload[pos] == 0x00) ++pos;
        out.kind = FrameKind::Padding;
        return true;
    }
    if (ftype == 0x01) {
        out.kind = FrameKind::Ping;
        return true;
    }
    if (ftype == 0x02 || ftype == 0x03) {
        out.kind = FrameKind::Ack;
        out.has_ecn = (ftype == 0x03);
        std::uint64_t largest = 0, delay = 0, range_count = 0, first_range = 0;
        if (!read_varint(payload, pos, largest) || !read_varint(payload, pos, delay) ||
            !read_varint(payload, pos, range_count) || !read_varint(payload, pos, first_range)) {
            return false;
        }
        if (first_range > largest) return false;
        out.largest_acked = largest;
        out.ack_delay = delay;
        std::uint64_t cur_smallest = largest - first_range;
        out.ack_ranges[0] = AckRange{cur_smallest, largest};
        out.ack_range_count = 1;
        for (std::uint64_t i = 0; i < range_count; ++i) {
            std::uint64_t gap = 0, ack_len = 0;
            if (!read_varint(payload, pos, gap) || !read_varint(payload, pos, ack_len)) return false;
            if (cur_smallest < gap + 2) return false;
            const std::uint64_t next_largest = cur_smallest - gap - 2;
            if (ack_len > next_largest) return false;
            cur_smallest = next_largest - ack_len;
            if (out.ack_range_count < out.ack_ranges.size()) {
                out.ack_ranges[out.ack_range_count++] = AckRange{cur_smallest, next_largest};
            }
        }
        if (out.has_ecn) {
            std::uint64_t e0 = 0, e1 = 0, ce = 0;
            if (!read_varint(payload, pos, e0) || !read_varint(payload, pos, e1) || !read_varint(payload, pos, ce)) {
                return false;
            }
        }
        return true;
    }
    if (ftype == 0x04) {
        out.kind = FrameKind::ResetStream;
        return read_varint(payload, pos, out.stream_id) &&
               read_varint(payload, pos, out.value) &&
               read_varint(payload, pos, out.value2);
    }
    if (ftype == 0x05) {
        out.kind = FrameKind::StopSending;
        return read_varint(payload, pos, out.stream_id) && read_varint(payload, pos, out.value);
    }
    if (ftype == 0x06) {
        out.kind = FrameKind::Crypto;
        std::uint64_t len = 0;
        if (!read_varint(payload, pos, out.offset) || !read_varint(payload, pos, len)) return false;
        if (len > payload.size() - pos) return false;
        out.data = payload.subspan(pos, static_cast<std::size_t>(len));
        pos += static_cast<std::size_t>(len);
        return true;
    }
    if (ftype == 0x07) {
        out.kind = FrameKind::NewToken;
        std::uint64_t len = 0;
        if (!read_varint(payload, pos, len) || len == 0 || len > payload.size() - pos) return false;
        out.data = payload.subspan(pos, static_cast<std::size_t>(len));
        pos += static_cast<std::size_t>(len);
        return true;
    }
    if (ftype >= 0x08 && ftype <= 0x0F) {
        out.kind = FrameKind::Stream;
        const bool has_off = (ftype & 0x04u) != 0;
        const bool has_len = (ftype & 0x02u) != 0;
        out.fin = (ftype & 0x01u) != 0;
        if (!read_varint(payload, pos, out.stream_id)) return false;
        if (has_off && !read_varint(payload, pos, out.offset)) return false;
        std::size_t dlen = 0;
        if (has_len) {
            std::uint64_t l = 0;
            if (!read_varint(payload, pos, l) || l > payload.size() - pos) return false;
            dlen = static_cast<std::size_t>(l);
        } else {
            dlen = payload.size() - pos;
        }
        if (out.offset > MaxVarInt - dlen) return false;
        out.data = payload.subspan(pos, dlen);
        pos += dlen;
        return true;
    }
    if (ftype == 0x10) {
        out.kind = FrameKind::MaxData;
        return read_varint(payload, pos, out.value);
    }
    if (ftype == 0x11) {
        out.kind = FrameKind::MaxStreamData;
        return read_varint(payload, pos, out.stream_id) && read_varint(payload, pos, out.value);
    }
    if (ftype == 0x12 || ftype == 0x13) {
        out.kind = (ftype == 0x12) ? FrameKind::MaxStreamsBidi : FrameKind::MaxStreamsUni;
        if (!read_varint(payload, pos, out.value) || out.value > (1ULL << 60)) return false;
        return true;
    }
    if (ftype == 0x14) {
        out.kind = FrameKind::DataBlocked;
        return read_varint(payload, pos, out.value);
    }
    if (ftype == 0x15) {
        out.kind = FrameKind::StreamDataBlocked;
        return read_varint(payload, pos, out.stream_id) && read_varint(payload, pos, out.value);
    }
    if (ftype == 0x16 || ftype == 0x17) {
        out.kind = (ftype == 0x16) ? FrameKind::StreamsBlockedBidi : FrameKind::StreamsBlockedUni;
        if (!read_varint(payload, pos, out.value) || out.value > (1ULL << 60)) return false;
        return true;
    }
    if (ftype == 0x18) {
        out.kind = FrameKind::NewConnectionId;
        if (!read_varint(payload, pos, out.value) || !read_varint(payload, pos, out.value2)) return false;
        if (out.value2 > out.value || pos >= payload.size()) return false;
        const std::uint8_t clen = payload[pos++];
        if (clen == 0 || clen > MaxConnectionIdLen || pos + clen + 16 > payload.size()) return false;
        out.new_cid.len = clen;
        std::memcpy(out.new_cid.bytes.data(), payload.data() + pos, clen);
        pos += clen;
        std::memcpy(out.reset_token.data(), payload.data() + pos, 16);
        pos += 16;
        return true;
    }
    if (ftype == 0x19) {
        out.kind = FrameKind::RetireConnectionId;
        return read_varint(payload, pos, out.value);
    }
    if (ftype == 0x1A || ftype == 0x1B) {
        out.kind = (ftype == 0x1A) ? FrameKind::PathChallenge : FrameKind::PathResponse;
        if (pos + 8 > payload.size()) return false;
        std::memcpy(out.path_data.data(), payload.data() + pos, 8);
        pos += 8;
        return true;
    }
    if (ftype == 0x1C || ftype == 0x1D) {
        out.kind = (ftype == 0x1C) ? FrameKind::ConnectionCloseTransport : FrameKind::ConnectionCloseApp;
        if (!read_varint(payload, pos, out.value)) return false;
        if (ftype == 0x1C && !read_varint(payload, pos, out.value2)) return false;
        std::uint64_t rlen = 0;
        if (!read_varint(payload, pos, rlen) || rlen > payload.size() - pos) return false;
        out.data = payload.subspan(pos, static_cast<std::size_t>(rlen));
        pos += static_cast<std::size_t>(rlen);
        return true;
    }
    if (ftype == 0x1E) {
        out.kind = FrameKind::HandshakeDone;
        return true;
    }
    return false;
}

std::size_t write_ping_frame(std::span<std::uint8_t> dst) noexcept {
    if (dst.empty()) return 0;
    dst[0] = 0x01u;
    return 1;
}

std::size_t write_handshake_done_frame(std::span<std::uint8_t> dst) noexcept {
    if (dst.empty()) return 0;
    dst[0] = 0x1Eu;
    return 1;
}

std::size_t write_ack_frame(
    std::span<std::uint8_t> dst,
    std::span<const AckRange> ranges_desc,
    std::uint64_t ack_delay_encoded) noexcept {
    if (ranges_desc.empty() || ranges_desc[0].largest < ranges_desc[0].smallest) return 0;
    std::size_t pos = 0;
    auto put_vi = [&](std::uint64_t v) noexcept -> bool {
        const std::size_t n = write_varint(dst.data() + pos, dst.size() - pos, v);
        if (n == 0) return false;
        pos += n;
        return true;
    };
    if (!put_vi(0x02u)) return 0;
    if (!put_vi(ranges_desc[0].largest)) return 0;
    if (!put_vi(ack_delay_encoded)) return 0;
    if (!put_vi(ranges_desc.size() - 1)) return 0;
    if (!put_vi(ranges_desc[0].largest - ranges_desc[0].smallest)) return 0;
    std::uint64_t prev_smallest = ranges_desc[0].smallest;
    for (std::size_t i = 1; i < ranges_desc.size(); ++i) {
        const auto& r = ranges_desc[i];
        if (r.largest < r.smallest || prev_smallest < r.largest + 2) return 0;
        const std::uint64_t gap = prev_smallest - r.largest - 2;
        const std::uint64_t len = r.largest - r.smallest;
        if (!put_vi(gap) || !put_vi(len)) return 0;
        prev_smallest = r.smallest;
    }
    return pos;
}

std::size_t write_crypto_frame(
    std::span<std::uint8_t> dst,
    std::uint64_t offset,
    std::span<const std::uint8_t> data) noexcept {
    std::size_t pos = 0;
    auto put_vi = [&](std::uint64_t v) noexcept -> bool {
        const std::size_t n = write_varint(dst.data() + pos, dst.size() - pos, v);
        if (n == 0) return false;
        pos += n;
        return true;
    };
    if (!put_vi(0x06u) || !put_vi(offset) || !put_vi(data.size())) return 0;
    if (data.size() > dst.size() - pos) return 0;
    if (!data.empty()) std::memcpy(dst.data() + pos, data.data(), data.size());
    return pos + data.size();
}

std::size_t write_stream_frame(
    std::span<std::uint8_t> dst,
    std::uint64_t stream_id,
    std::uint64_t offset,
    std::span<const std::uint8_t> data,
    bool fin,
    bool include_length) noexcept {
    std::uint8_t ftype = 0x08u;
    if (offset > 0) ftype |= 0x04u;
    if (include_length) ftype |= 0x02u;
    if (fin) ftype |= 0x01u;
    std::size_t pos = 0;
    auto put_vi = [&](std::uint64_t v) noexcept -> bool {
        const std::size_t n = write_varint(dst.data() + pos, dst.size() - pos, v);
        if (n == 0) return false;
        pos += n;
        return true;
    };
    if (!put_vi(ftype) || !put_vi(stream_id)) return 0;
    if (offset > 0 && !put_vi(offset)) return 0;
    if (include_length && !put_vi(data.size())) return 0;
    if (data.size() > dst.size() - pos) return 0;
    if (!data.empty()) std::memcpy(dst.data() + pos, data.data(), data.size());
    return pos + data.size();
}

std::size_t write_max_data_frame(std::span<std::uint8_t> dst, std::uint64_t max_data) noexcept {
    if (dst.empty()) return 0;
    dst[0] = 0x10u;
    const std::size_t n = write_varint(dst.data() + 1, dst.size() - 1, max_data);
    return n == 0 ? 0 : 1 + n;
}

std::size_t write_max_stream_data_frame(std::span<std::uint8_t> dst, std::uint64_t stream_id, std::uint64_t max_data) noexcept {
    if (dst.empty()) return 0;
    dst[0] = 0x11u;
    std::size_t pos = 1;
    std::size_t n = write_varint(dst.data() + pos, dst.size() - pos, stream_id);
    if (n == 0) return 0;
    pos += n;
    n = write_varint(dst.data() + pos, dst.size() - pos, max_data);
    return n == 0 ? 0 : pos + n;
}

std::size_t write_max_streams_frame(std::span<std::uint8_t> dst, bool bidi, std::uint64_t max_streams) noexcept {
    if (dst.empty() || max_streams > (1ULL << 60)) return 0;
    dst[0] = bidi ? 0x12u : 0x13u;
    const std::size_t n = write_varint(dst.data() + 1, dst.size() - 1, max_streams);
    return n == 0 ? 0 : 1 + n;
}

std::size_t write_reset_stream_frame(
    std::span<std::uint8_t> dst,
    std::uint64_t stream_id,
    std::uint64_t app_error,
    std::uint64_t final_size) noexcept {
    if (dst.empty()) return 0;
    dst[0] = 0x04u;
    std::size_t pos = 1;
    for (std::uint64_t v : {stream_id, app_error, final_size}) {
        const std::size_t n = write_varint(dst.data() + pos, dst.size() - pos, v);
        if (n == 0) return 0;
        pos += n;
    }
    return pos;
}

std::size_t write_stop_sending_frame(std::span<std::uint8_t> dst, std::uint64_t stream_id, std::uint64_t app_error) noexcept {
    if (dst.empty()) return 0;
    dst[0] = 0x05u;
    std::size_t pos = 1;
    for (std::uint64_t v : {stream_id, app_error}) {
        const std::size_t n = write_varint(dst.data() + pos, dst.size() - pos, v);
        if (n == 0) return 0;
        pos += n;
    }
    return pos;
}

std::size_t write_path_challenge_frame(std::span<std::uint8_t> dst, std::span<const std::uint8_t, 8> data) noexcept {
    if (dst.size() < 9) return 0;
    dst[0] = 0x1Au;
    std::memcpy(dst.data() + 1, data.data(), 8);
    return 9;
}

std::size_t write_path_response_frame(std::span<std::uint8_t> dst, std::span<const std::uint8_t, 8> data) noexcept {
    if (dst.size() < 9) return 0;
    dst[0] = 0x1Bu;
    std::memcpy(dst.data() + 1, data.data(), 8);
    return 9;
}

std::size_t write_connection_close_frame(
    std::span<std::uint8_t> dst,
    bool is_application,
    std::uint64_t error_code,
    std::uint64_t offending_frame_type,
    std::string_view reason) noexcept {
    if (dst.empty()) return 0;
    std::size_t pos = 0;
    dst[pos++] = is_application ? 0x1Du : 0x1Cu;
    auto put_vi = [&](std::uint64_t v) noexcept -> bool {
        const std::size_t n = write_varint(dst.data() + pos, dst.size() - pos, v);
        if (n == 0) return false;
        pos += n;
        return true;
    };
    if (!put_vi(error_code)) return 0;
    if (!is_application && !put_vi(offending_frame_type)) return 0;
    if (!put_vi(reason.size())) return 0;
    if (reason.size() > dst.size() - pos) return 0;
    if (!reason.empty()) std::memcpy(dst.data() + pos, reason.data(), reason.size());
    return pos + reason.size();
}

std::size_t write_new_connection_id_frame(
    std::span<std::uint8_t> dst,
    std::uint64_t sequence_number,
    std::uint64_t retire_prior_to,
    const ConnectionId& cid,
    std::span<const std::uint8_t, 16> stateless_reset_token) noexcept {
    if (dst.empty() || cid.len == 0 || retire_prior_to > sequence_number) return 0;
    std::size_t pos = 0;
    dst[pos++] = 0x18u;
    std::size_t n = write_varint(dst.data() + pos, dst.size() - pos, sequence_number);
    if (n == 0) return 0;
    pos += n;
    n = write_varint(dst.data() + pos, dst.size() - pos, retire_prior_to);
    if (n == 0) return 0;
    pos += n;
    if (1 + cid.len + 16 > dst.size() - pos) return 0;
    dst[pos++] = cid.len;
    std::memcpy(dst.data() + pos, cid.bytes.data(), cid.len);
    pos += cid.len;
    std::memcpy(dst.data() + pos, stateless_reset_token.data(), 16);
    return pos + 16;
}

std::vector<std::uint8_t> encode_transport_parameters(const TransportParameters& tp) {
    std::vector<std::uint8_t> out;
    out.reserve(128);
    auto put_bytes = [&](std::uint64_t id, std::span<const std::uint8_t> val) {
        append_varint(out, id);
        append_varint(out, val.size());
        out.insert(out.end(), val.begin(), val.end());
    };
    auto put_vi = [&](std::uint64_t id, std::uint64_t val) {
        std::array<std::uint8_t, 8> buf{};
        const std::size_t n = write_varint(buf.data(), buf.size(), val);
        put_bytes(id, std::span<const std::uint8_t>(buf.data(), n));
    };

    if (tp.original_destination_connection_id) {
        put_bytes(0x00, tp.original_destination_connection_id->span());
    }
    if (tp.max_idle_timeout_ms > 0) put_vi(0x01, tp.max_idle_timeout_ms);
    if (tp.stateless_reset_token) put_bytes(0x02, *tp.stateless_reset_token);
    if (tp.max_udp_payload_size != 65527) put_vi(0x03, tp.max_udp_payload_size);
    if (tp.initial_max_data > 0) put_vi(0x04, tp.initial_max_data);
    if (tp.initial_max_stream_data_bidi_local > 0) put_vi(0x05, tp.initial_max_stream_data_bidi_local);
    if (tp.initial_max_stream_data_bidi_remote > 0) put_vi(0x06, tp.initial_max_stream_data_bidi_remote);
    if (tp.initial_max_stream_data_uni > 0) put_vi(0x07, tp.initial_max_stream_data_uni);
    if (tp.initial_max_streams_bidi > 0) put_vi(0x08, tp.initial_max_streams_bidi);
    if (tp.initial_max_streams_uni > 0) put_vi(0x09, tp.initial_max_streams_uni);
    if (tp.ack_delay_exponent != 3) put_vi(0x0A, tp.ack_delay_exponent);
    if (tp.max_ack_delay_ms != 25) put_vi(0x0B, tp.max_ack_delay_ms);
    if (tp.disable_active_migration) put_bytes(0x0C, {});
    if (tp.active_connection_id_limit != 2) put_vi(0x0E, tp.active_connection_id_limit);
    if (tp.initial_source_connection_id) put_bytes(0x0F, tp.initial_source_connection_id->span());
    if (tp.retry_source_connection_id) put_bytes(0x10, tp.retry_source_connection_id->span());
    return out;
}

bool decode_transport_parameters(std::span<const std::uint8_t> raw, TransportParameters& out) {
    out = TransportParameters{};
    out.max_idle_timeout_ms = 0;
    out.max_udp_payload_size = 65527;
    out.initial_max_data = 0;
    out.initial_max_stream_data_bidi_local = 0;
    out.initial_max_stream_data_bidi_remote = 0;
    out.initial_max_stream_data_uni = 0;
    out.initial_max_streams_bidi = 0;
    out.initial_max_streams_uni = 0;
    out.ack_delay_exponent = 3;
    out.max_ack_delay_ms = 25;
    out.active_connection_id_limit = 2;

    std::uint32_t seen_mask = 0;
    std::size_t pos = 0;
    while (pos < raw.size()) {
        std::uint64_t id = 0, len = 0;
        if (!read_varint(raw, pos, id) || !read_varint(raw, pos, len)) return false;
        if (len > raw.size() - pos) return false;
        const auto val = raw.subspan(pos, static_cast<std::size_t>(len));
        pos += static_cast<std::size_t>(len);

        if (id < 32) {
            const std::uint32_t bit = 1u << id;
            if ((seen_mask & bit) != 0) return false; // RFC 9000 §7.4: Duplicate transport parameter
            seen_mask |= bit;
        }
        auto read_exact_vi = [&](std::uint64_t& dst) noexcept -> bool {
            std::size_t vp = 0;
            return read_varint(val, vp, dst) && vp == val.size();
        };

        switch (id) {
            case 0x00: {
                auto cid = ConnectionId::from_span(val);
                if (!cid) return false;
                out.original_destination_connection_id = *cid;
                break;
            }
            case 0x01: if (!read_exact_vi(out.max_idle_timeout_ms)) return false; break;
            case 0x02: {
                if (val.size() != 16) return false;
                std::array<std::uint8_t, 16> tok{};
                std::memcpy(tok.data(), val.data(), 16);
                out.stateless_reset_token = tok;
                break;
            }
            case 0x03:
                if (!read_exact_vi(out.max_udp_payload_size) || out.max_udp_payload_size < 1200) return false;
                break;
            case 0x04: if (!read_exact_vi(out.initial_max_data)) return false; break;
            case 0x05: if (!read_exact_vi(out.initial_max_stream_data_bidi_local)) return false; break;
            case 0x06: if (!read_exact_vi(out.initial_max_stream_data_bidi_remote)) return false; break;
            case 0x07: if (!read_exact_vi(out.initial_max_stream_data_uni)) return false; break;
            case 0x08:
                if (!read_exact_vi(out.initial_max_streams_bidi) || out.initial_max_streams_bidi > (1ULL << 60)) return false;
                break;
            case 0x09:
                if (!read_exact_vi(out.initial_max_streams_uni) || out.initial_max_streams_uni > (1ULL << 60)) return false;
                break;
            case 0x0A:
                if (!read_exact_vi(out.ack_delay_exponent) || out.ack_delay_exponent > 20) return false;
                break;
            case 0x0B:
                if (!read_exact_vi(out.max_ack_delay_ms) || out.max_ack_delay_ms >= (1ULL << 14)) return false;
                break;
            case 0x0C:
                if (!val.empty()) return false;
                out.disable_active_migration = true;
                break;
            case 0x0E:
                if (!read_exact_vi(out.active_connection_id_limit) || out.active_connection_id_limit < 2) return false;
                break;
            case 0x0F: {
                auto cid = ConnectionId::from_span(val);
                if (!cid) return false;
                out.initial_source_connection_id = *cid;
                break;
            }
            case 0x10: {
                auto cid = ConnectionId::from_span(val);
                if (!cid) return false;
                out.retry_source_connection_id = *cid;
                break;
            }
            default:
                // RFC 9000 §18.1: Ignore unknown / GREASE transport parameters
                break;
        }
    }
    return true;
}

} // namespace fsus::quic
