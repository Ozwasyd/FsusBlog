export module fsus.quic.crypto;

import std;
import fsus.types;
import fsus.crypto;
import fsus.quic.wire;

export namespace fsus::quic {

enum class CipherSuite : std::uint16_t {
    Aes128GcmSha256 = 0x1301,
    Aes256GcmSha384 = 0x1302,
};

enum class EncryptionLevel : std::uint8_t {
    Initial = 0,
    Handshake = 1,
    Application = 2,
};

[[nodiscard]] constexpr std::size_t cipher_hash_len(CipherSuite suite) noexcept {
    return (suite == CipherSuite::Aes256GcmSha384) ? 48u : 32u;
}

[[nodiscard]] constexpr std::size_t cipher_key_len(CipherSuite suite) noexcept {
    return (suite == CipherSuite::Aes256GcmSha384) ? 32u : 16u;
}

// Pre-expanded zero-allocation QUIC packet protection keys (RFC 9001 §5)
struct PacketKeys {
    crypto::AesGcmContext aead{};
    crypto::AesGcmContext hp{};
    std::array<std::uint8_t, 12> iv{};
    std::array<std::uint8_t, 48> secret{};
    std::uint8_t secret_len = 0;
    CipherSuite suite = CipherSuite::Aes128GcmSha256;
    bool ready = false;

    PacketKeys() noexcept = default;
    PacketKeys(const PacketKeys&) noexcept = default;
    PacketKeys& operator=(const PacketKeys&) noexcept = default;
    PacketKeys(PacketKeys&& o) noexcept
        : aead(o.aead), hp(o.hp), iv(o.iv), secret(o.secret),
          secret_len(o.secret_len), suite(o.suite), ready(o.ready) {
        o.wipe();
    }
    PacketKeys& operator=(PacketKeys&& o) noexcept {
        if (this != &o) {
            wipe();
            aead = o.aead;
            hp = o.hp;
            iv = o.iv;
            secret = o.secret;
            secret_len = o.secret_len;
            suite = o.suite;
            ready = o.ready;
            o.wipe();
        }
        return *this;
    }
    ~PacketKeys() noexcept { wipe(); }

    void init_from_secret(CipherSuite cs, std::span<const std::uint8_t> traffic_secret, bool light_ghash = false) noexcept;
    void wipe() noexcept;
    [[nodiscard]] std::array<std::uint8_t, 12> make_nonce(std::uint64_t packet_number) const noexcept;
    [[nodiscard]] std::array<std::uint8_t, 5> header_mask(std::span<const std::uint8_t, 16> sample) const noexcept;
};

struct InitialKeys {
    PacketKeys client{};
    PacketKeys server{};
};

// RFC 9001 §5.2 QUIC v1 Initial Key Derivation
[[nodiscard]] InitialKeys derive_initial_keys(std::span<const std::uint8_t> dcid) noexcept;

// RFC 9001 §6 1-RTT Key Phase Update ("quic ku")
[[nodiscard]] PacketKeys derive_next_key_phase(const PacketKeys& current) noexcept;

// Applies an already-computed 5-byte RFC 9001 §5.4 header protection mask in place.
inline void apply_header_protection_mask(
    std::span<std::uint8_t> packet_buf,
    std::size_t pn_offset,
    std::size_t pn_len,
    std::span<const std::uint8_t, 5> mask) noexcept {
    if ((packet_buf[0] & 0x80u) != 0) {
        packet_buf[0] ^= static_cast<std::uint8_t>(mask[0] & 0x0Fu);
    } else {
        packet_buf[0] ^= static_cast<std::uint8_t>(mask[0] & 0x1Fu);
    }
    for (std::size_t i = 0; i < pn_len; ++i) {
        packet_buf[pn_offset + i] ^= mask[1 + i];
    }
}

// AEAD-only variants (skip single-block HP so caller can batch 8-way AES-ECB HP across a burst).
[[nodiscard]] bool protect_packet_from_no_hp(
    const PacketKeys& keys,
    std::span<std::uint8_t> packet_buf,
    std::size_t header_len,
    std::size_t pn_offset,
    std::size_t pn_len,
    std::uint64_t packet_number,
    std::span<const std::uint8_t> plaintext) noexcept;

[[nodiscard]] bool protect_packet_parts_no_hp(
    const PacketKeys& keys,
    std::span<std::uint8_t> packet_buf,
    std::size_t header_len,
    std::size_t pn_offset,
    std::size_t pn_len,
    std::uint64_t packet_number,
    std::span<const std::uint8_t> part0,
    std::span<const std::uint8_t> part1) noexcept;

// Zero-allocation QUIC packet protection from disjoint plaintext (single-pass stitched AES-GCM + HP).
// packet_buf must hold [0..header_len) header and have total size == header_len + plaintext.size() + 16.
[[nodiscard]] bool protect_packet_from(
    const PacketKeys& keys,
    std::span<std::uint8_t> packet_buf,
    std::size_t header_len,
    std::size_t pn_offset,
    std::size_t pn_len,
    std::uint64_t packet_number,
    std::span<const std::uint8_t> plaintext) noexcept;

// Two-part zero-copy scatter-gather QUIC packet protection (e.g. frame headers + tail STREAM payload slice).
[[nodiscard]] bool protect_packet_parts(
    const PacketKeys& keys,
    std::span<std::uint8_t> packet_buf,
    std::size_t header_len,
    std::size_t pn_offset,
    std::size_t pn_len,
    std::uint64_t packet_number,
    std::span<const std::uint8_t> part0,
    std::span<const std::uint8_t> part1) noexcept;

// Zero-allocation in-place QUIC packet protection (AEAD seal + RFC 9001 §5.4 Header Protection)
// packet_buf must hold [0..header_len) header, [header_len..header_len+plaintext_len) plaintext,
// and 16 trailing bytes for AEAD tag (total size == header_len + plaintext_len + 16).
[[nodiscard]] bool protect_packet(
    const PacketKeys& keys,
    std::span<std::uint8_t> packet_buf,
    std::size_t header_len,
    std::size_t pn_offset,
    std::size_t pn_len,
    std::uint64_t packet_number,
    std::size_t plaintext_len) noexcept;

struct UnprotectedHeaderInfo {
    std::uint64_t packet_number = 0;
    std::size_t pn_len = 0;
    std::size_t header_len = 0;
    bool key_phase = false;
    std::array<std::uint8_t, 5> applied_mask{};
};

// Removes RFC 9001 §5.4 header protection in place using a caller-supplied 5-byte mask (for 8-way batched HP).
[[nodiscard]] bool remove_header_protection_with_mask(
    std::span<std::uint8_t> packet_buf,
    std::size_t pn_offset,
    std::uint64_t largest_pn,
    std::span<const std::uint8_t, 5> mask,
    UnprotectedHeaderInfo& out) noexcept;

// Removes RFC 9001 §5.4 header protection in place and validates reserved bits.
[[nodiscard]] bool remove_header_protection(
    const PacketKeys& hp_keys,
    std::span<std::uint8_t> packet_buf,
    std::size_t pn_offset,
    std::uint64_t largest_pn,
    UnprotectedHeaderInfo& out) noexcept;

// Decrypts payload in place after remove_header_protection(); returns false on AEAD failure.
[[nodiscard]] bool decrypt_packet_payload(
    const PacketKeys& aead_keys,
    std::span<std::uint8_t> packet_buf,
    const UnprotectedHeaderInfo& info,
    std::size_t& out_payload_len) noexcept;

// Decrypts payload into a disjoint destination buffer (zero copy-back, preserves packet_buf on auth failure).
[[nodiscard]] bool decrypt_packet_payload_to(
    const PacketKeys& aead_keys,
    std::span<const std::uint8_t> packet_buf,
    const UnprotectedHeaderInfo& info,
    std::span<std::uint8_t> plaintext_dst,
    std::size_t& out_payload_len) noexcept;

// Convenience single-shot unprotect (remove HP + decrypt payload in place)
[[nodiscard]] bool unprotect_packet(
    const PacketKeys& keys,
    std::span<std::uint8_t> packet_buf,
    std::size_t pn_offset,
    std::uint64_t largest_pn,
    std::uint64_t& out_pn,
    std::size_t& out_payload_offset,
    std::size_t& out_payload_len,
    bool* out_key_phase = nullptr) noexcept;

} // namespace fsus::quic
