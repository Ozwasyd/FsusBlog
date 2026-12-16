module fsus.quic.crypto;

import std;
import fsus.types;
import fsus.secure_mem;
import fsus.crypto;
import fsus.quic.wire;

namespace fsus::quic {

void PacketKeys::init_from_secret(CipherSuite cs, std::span<const std::uint8_t> traffic_secret, bool light_ghash) noexcept {
    ready = false;
    suite = cs;
    const std::size_t hlen = cipher_hash_len(cs);
    if (traffic_secret.size() != hlen) return;
    secret.fill(0);
    std::memcpy(secret.data(), traffic_secret.data(), hlen);
    secret_len = static_cast<std::uint8_t>(hlen);

    if (cs == CipherSuite::Aes128GcmSha256) {
        std::span<const std::uint8_t, 32> sec(secret.data(), 32);
        std::array<std::uint8_t, 16> key{};
        std::array<std::uint8_t, 16> hp_key{};
        crypto::hkdf_expand_label_sha256(sec, "quic key", {}, key);
        crypto::hkdf_expand_label_sha256(sec, "quic iv", {}, iv);
        crypto::hkdf_expand_label_sha256(sec, "quic hp", {}, hp_key);
        if (light_ghash) aead.init_aes128_light(key);
        else aead.init_aes128(key);
        hp.init_aes128_ecb_only(hp_key);
        sec::secure_zero(key);
        sec::secure_zero(hp_key);
    } else {
        std::span<const std::uint8_t, 48> sec(secret.data(), 48);
        std::array<std::uint8_t, 32> key{};
        std::array<std::uint8_t, 32> hp_key{};
        crypto::hkdf_expand_label_sha384(sec, "quic key", {}, key);
        crypto::hkdf_expand_label_sha384(sec, "quic iv", {}, iv);
        crypto::hkdf_expand_label_sha384(sec, "quic hp", {}, hp_key);
        if (light_ghash) aead.init_aes256_light(key);
        else aead.init_aes256(key);
        hp.init_aes256_ecb_only(hp_key);
        sec::secure_zero(key);
        sec::secure_zero(hp_key);
    }
    ready = true;
}

void PacketKeys::wipe() noexcept {
    aead.wipe();
    hp.wipe_ecb_only();
    sec::secure_zero(iv);
    sec::secure_zero(secret);
    secret_len = 0;
    ready = false;
}

std::array<std::uint8_t, 12> PacketKeys::make_nonce(std::uint64_t packet_number) const noexcept {
    std::array<std::uint8_t, 12> nonce = iv;
    write_u64_be(nonce.data() + 4, read_u64_be(nonce.data() + 4) ^ packet_number);
    return nonce;
}

std::array<std::uint8_t, 5> PacketKeys::header_mask(std::span<const std::uint8_t, 16> sample) const noexcept {
    const auto enc = hp.encrypt_block(sample);
    std::array<std::uint8_t, 5> mask{};
    std::memcpy(mask.data(), enc.data(), 5);
    return mask;
}

InitialKeys derive_initial_keys(std::span<const std::uint8_t> dcid) noexcept {
    // RFC 9001 §5.2 QUIC v1 Initial Salt
    static constexpr std::array<std::uint8_t, 20> kQuicV1Salt{
        0x38, 0x76, 0x2c, 0xf7, 0xf5, 0x59, 0x34, 0xb3, 0x4d, 0x17,
        0x9a, 0xe6, 0xa4, 0xc8, 0x0c, 0xad, 0xcc, 0xbb, 0x7f, 0x0a,
    };
    const auto initial_secret = crypto::hkdf_extract_sha256(kQuicV1Salt, dcid);
    std::array<std::uint8_t, 32> client_secret{};
    std::array<std::uint8_t, 32> server_secret{};
    crypto::hkdf_expand_label_sha256(initial_secret, "client in", {}, client_secret);
    crypto::hkdf_expand_label_sha256(initial_secret, "server in", {}, server_secret);

    InitialKeys out{};
    out.client.init_from_secret(CipherSuite::Aes128GcmSha256, client_secret);
    out.server.init_from_secret(CipherSuite::Aes128GcmSha256, server_secret);
    sec::secure_zero(client_secret);
    sec::secure_zero(server_secret);
    return out;
}

PacketKeys derive_next_key_phase(const PacketKeys& current) noexcept {
    PacketKeys next{};
    if (!current.ready) return next;
    next.suite = current.suite;
    next.secret_len = current.secret_len;
    next.hp = current.hp; // RFC 9001 §6.1: Header protection key does NOT change across key updates!
    if (current.suite == CipherSuite::Aes128GcmSha256) {
        std::span<const std::uint8_t, 32> cur_sec(current.secret.data(), 32);
        std::span<std::uint8_t, 32> nxt_sec(next.secret.data(), 32);
        crypto::hkdf_expand_label_sha256(cur_sec, "quic ku", {}, nxt_sec);
        std::array<std::uint8_t, 16> key{};
        crypto::hkdf_expand_label_sha256(nxt_sec, "quic key", {}, key);
        crypto::hkdf_expand_label_sha256(nxt_sec, "quic iv", {}, next.iv);
        next.aead.init_aes128(key);
        sec::secure_zero(key);
    } else {
        std::span<const std::uint8_t, 48> cur_sec(current.secret.data(), 48);
        std::span<std::uint8_t, 48> nxt_sec(next.secret.data(), 48);
        crypto::hkdf_expand_label_sha384(cur_sec, "quic ku", {}, nxt_sec);
        std::array<std::uint8_t, 32> key{};
        crypto::hkdf_expand_label_sha384(nxt_sec, "quic key", {}, key);
        crypto::hkdf_expand_label_sha384(nxt_sec, "quic iv", {}, next.iv);
        next.aead.init_aes256(key);
        sec::secure_zero(key);
    }
    next.ready = true;
    return next;
}

bool protect_packet_from_no_hp(
    const PacketKeys& keys,
    std::span<std::uint8_t> packet_buf,
    std::size_t header_len,
    std::size_t pn_offset,
    std::size_t pn_len,
    std::uint64_t packet_number,
    std::span<const std::uint8_t> plaintext) noexcept {
    if (!keys.ready || pn_len < 1 || pn_len > 4 || pn_offset + pn_len != header_len) return false;
    const std::size_t plaintext_len = plaintext.size();
    const std::size_t total_len = header_len + plaintext_len + AeadTagSize;
    if (total_len > packet_buf.size() || pn_offset + 4 + 16 > total_len) return false;

    const auto nonce = keys.make_nonce(packet_number);
    std::array<std::uint8_t, 16> tag;
    keys.aead.seal(
        nonce,
        packet_buf.first(header_len),
        plaintext,
        packet_buf.data() + header_len,
        tag);
    std::memcpy(packet_buf.data() + header_len + plaintext_len, tag.data(), 16);
    return true;
}

bool protect_packet_from(
    const PacketKeys& keys,
    std::span<std::uint8_t> packet_buf,
    std::size_t header_len,
    std::size_t pn_offset,
    std::size_t pn_len,
    std::uint64_t packet_number,
    std::span<const std::uint8_t> plaintext) noexcept {
    if (!protect_packet_from_no_hp(keys, packet_buf, header_len, pn_offset, pn_len, packet_number, plaintext)) {
        return false;
    }
    // RFC 9001 §5.4.1 / §5.4.2 Header Protection
    const std::span<const std::uint8_t, 16> sample(packet_buf.data() + pn_offset + 4, 16);
    const auto mask = keys.header_mask(sample);
    apply_header_protection_mask(packet_buf, pn_offset, pn_len, mask);
    return true;
}

bool protect_packet_parts_no_hp(
    const PacketKeys& keys,
    std::span<std::uint8_t> packet_buf,
    std::size_t header_len,
    std::size_t pn_offset,
    std::size_t pn_len,
    std::uint64_t packet_number,
    std::span<const std::uint8_t> part0,
    std::span<const std::uint8_t> part1) noexcept {
    if (!keys.ready || pn_len < 1 || pn_len > 4 || pn_offset + pn_len != header_len) return false;
    const std::size_t plaintext_len = part0.size() + part1.size();
    const std::size_t total_len = header_len + plaintext_len + AeadTagSize;
    if (total_len > packet_buf.size() || pn_offset + 4 + 16 > total_len) return false;

    const auto nonce = keys.make_nonce(packet_number);
    std::array<std::uint8_t, 16> tag;
    keys.aead.seal_parts(
        nonce,
        packet_buf.first(header_len),
        part0,
        part1,
        packet_buf.data() + header_len,
        tag);
    std::memcpy(packet_buf.data() + header_len + plaintext_len, tag.data(), 16);
    return true;
}

bool protect_packet_parts(
    const PacketKeys& keys,
    std::span<std::uint8_t> packet_buf,
    std::size_t header_len,
    std::size_t pn_offset,
    std::size_t pn_len,
    std::uint64_t packet_number,
    std::span<const std::uint8_t> part0,
    std::span<const std::uint8_t> part1) noexcept {
    if (!protect_packet_parts_no_hp(keys, packet_buf, header_len, pn_offset, pn_len, packet_number, part0, part1)) {
        return false;
    }
    const std::span<const std::uint8_t, 16> sample(packet_buf.data() + pn_offset + 4, 16);
    const auto mask = keys.header_mask(sample);
    apply_header_protection_mask(packet_buf, pn_offset, pn_len, mask);
    return true;
}

bool protect_packet(
    const PacketKeys& keys,
    std::span<std::uint8_t> packet_buf,
    std::size_t header_len,
    std::size_t pn_offset,
    std::size_t pn_len,
    std::uint64_t packet_number,
    std::size_t plaintext_len) noexcept {
    if (!keys.ready || pn_len < 1 || pn_len > 4 || pn_offset + pn_len != header_len) return false;
    const std::size_t total_len = header_len + plaintext_len + AeadTagSize;
    if (total_len > packet_buf.size() || pn_offset + 4 + 16 > total_len) return false;
    if (plaintext_len <= MaxUdpDatagramBytes) [[likely]] {
        std::uint8_t pt_stack[MaxUdpDatagramBytes];
        if (plaintext_len > 0) std::memcpy(pt_stack, packet_buf.data() + header_len, plaintext_len);
        return protect_packet_from(
            keys, packet_buf, header_len, pn_offset, pn_len, packet_number,
            std::span<const std::uint8_t>(pt_stack, plaintext_len));
    }
    return protect_packet_from(
        keys, packet_buf, header_len, pn_offset, pn_len, packet_number,
        packet_buf.subspan(header_len, plaintext_len));
}

bool remove_header_protection_with_mask(
    std::span<std::uint8_t> packet_buf,
    std::size_t pn_offset,
    std::uint64_t largest_pn,
    std::span<const std::uint8_t, 5> mask,
    UnprotectedHeaderInfo& out) noexcept {
    if (packet_buf.empty() || pn_offset + 4 + 16 > packet_buf.size()) return false;
    const bool is_long = (packet_buf[0] & 0x80u) != 0;
    packet_buf[0] ^= static_cast<std::uint8_t>(mask[0] & (is_long ? 0x0Fu : 0x1Fu));

    const std::size_t pn_len = static_cast<std::size_t>(packet_buf[0] & 0x03u) + 1;
    if (pn_offset + pn_len + AeadTagSize > packet_buf.size()) return false;

    // RFC 9000 §17.2/17.3: Reserved bits MUST be zero after removing header protection.
    if (is_long) {
        if ((packet_buf[0] & 0x0Cu) != 0) return false;
        out.key_phase = false;
    } else {
        if ((packet_buf[0] & 0x18u) != 0) return false;
        out.key_phase = (packet_buf[0] & 0x04u) != 0;
    }

    std::uint32_t trunc_pn = 0;
    for (std::size_t i = 0; i < pn_len; ++i) {
        packet_buf[pn_offset + i] ^= mask[1 + i];
        trunc_pn = (trunc_pn << 8) | packet_buf[pn_offset + i];
    }

    out.pn_len = pn_len;
    out.header_len = pn_offset + pn_len;
    out.packet_number = decode_packet_number(largest_pn, trunc_pn, pn_len * 8);
    std::memcpy(out.applied_mask.data(), mask.data(), 5);
    return true;
}

bool remove_header_protection(
    const PacketKeys& hp_keys,
    std::span<std::uint8_t> packet_buf,
    std::size_t pn_offset,
    std::uint64_t largest_pn,
    UnprotectedHeaderInfo& out) noexcept {
    if (!hp_keys.ready || packet_buf.empty() || pn_offset + 4 + 16 > packet_buf.size()) {
        out = UnprotectedHeaderInfo{};
        return false;
    }
    const std::span<const std::uint8_t, 16> sample(packet_buf.data() + pn_offset + 4, 16);
    const auto mask = hp_keys.header_mask(sample);
    if (!remove_header_protection_with_mask(packet_buf, pn_offset, largest_pn, mask, out)) {
        out = UnprotectedHeaderInfo{};
        return false;
    }
    return true;
}

bool decrypt_packet_payload(
    const PacketKeys& aead_keys,
    std::span<std::uint8_t> packet_buf,
    const UnprotectedHeaderInfo& info,
    std::size_t& out_payload_len) noexcept {
    if (!aead_keys.ready || info.header_len + AeadTagSize > packet_buf.size()) return false;
    const std::size_t ct_len = packet_buf.size() - info.header_len - AeadTagSize;
    const auto nonce = aead_keys.make_nonce(info.packet_number);
    const std::span<const std::uint8_t, 16> tag(packet_buf.data() + info.header_len + ct_len, 16);
    const auto aad = packet_buf.first(info.header_len);
    const auto ct = packet_buf.subspan(info.header_len, ct_len);

    // Use a disjoint output buffer so AesGcmContext::open() executes the single-pass stitched 8-way
    // hardware AES-GCM pipeline AND leaves packet_buf untouched on authentication failure (RFC 9001 §6).
    if (ct_len <= MaxUdpDatagramBytes) [[likely]] {
        std::uint8_t pt_stack[MaxUdpDatagramBytes];
        if (!aead_keys.aead.open(nonce, aad, ct, tag, pt_stack)) {
            return false;
        }
        if (ct_len > 0) {
            std::memcpy(packet_buf.data() + info.header_len, pt_stack, ct_len);
            sec::secure_zero(pt_stack, ct_len);
        }
        out_payload_len = ct_len;
        return true;
    }
    if (!aead_keys.aead.open(nonce, aad, ct, tag, packet_buf.data() + info.header_len)) {
        return false;
    }
    out_payload_len = ct_len;
    return true;
}

bool decrypt_packet_payload_to(
    const PacketKeys& aead_keys,
    std::span<const std::uint8_t> packet_buf,
    const UnprotectedHeaderInfo& info,
    std::span<std::uint8_t> plaintext_dst,
    std::size_t& out_payload_len) noexcept {
    if (!aead_keys.ready || info.header_len + AeadTagSize > packet_buf.size()) return false;
    const std::size_t ct_len = packet_buf.size() - info.header_len - AeadTagSize;
    if (ct_len > plaintext_dst.size()) return false;
    const auto nonce = aead_keys.make_nonce(info.packet_number);
    const std::span<const std::uint8_t, 16> tag(packet_buf.data() + info.header_len + ct_len, 16);
    const auto aad = packet_buf.first(info.header_len);
    const auto ct = packet_buf.subspan(info.header_len, ct_len);
    if (!aead_keys.aead.open(nonce, aad, ct, tag, plaintext_dst.data())) {
        return false;
    }
    out_payload_len = ct_len;
    return true;
}

bool unprotect_packet(
    const PacketKeys& keys,
    std::span<std::uint8_t> packet_buf,
    std::size_t pn_offset,
    std::uint64_t largest_pn,
    std::uint64_t& out_pn,
    std::size_t& out_payload_offset,
    std::size_t& out_payload_len,
    bool* out_key_phase) noexcept {
    UnprotectedHeaderInfo info{};
    if (!remove_header_protection(keys, packet_buf, pn_offset, largest_pn, info)) return false;
    if (!decrypt_packet_payload(keys, packet_buf, info, out_payload_len)) return false;
    out_pn = info.packet_number;
    out_payload_offset = info.header_len;
    if (out_key_phase) *out_key_phase = info.key_phase;
    return true;
}

} // namespace fsus::quic
