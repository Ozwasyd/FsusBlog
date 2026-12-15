module fsus.quic.tls;

import std;
import fsus.types;
import fsus.secure_mem;
import fsus.crypto;
import fsus.drbg;
import fsus.pqc;
import fsus.tls;
import fsus.quic.wire;
import fsus.quic.crypto;

namespace fsus::quic {

namespace {

constexpr std::uint8_t kHsClientHello        = 1;
constexpr std::uint8_t kHsServerHello        = 2;
constexpr std::uint8_t kHsNewSessionTicket   = 4;
constexpr std::uint8_t kHsEncryptedExtensions = 8;
constexpr std::uint8_t kHsCertificate        = 11;
constexpr std::uint8_t kHsCertificateVerify  = 15;
constexpr std::uint8_t kHsFinished           = 20;

constexpr std::uint16_t kExtServerName           = 0x0000;
constexpr std::uint16_t kExtSupportedGroups      = 0x000A;
constexpr std::uint16_t kExtSigAlgs              = 0x000D;
constexpr std::uint16_t kExtAlpn                 = 0x0010;
constexpr std::uint16_t kExtPreSharedKey         = 0x0029;
constexpr std::uint16_t kExtSupportedVers        = 0x002B;
constexpr std::uint16_t kExtPskKeyExchangeModes  = 0x002D;
constexpr std::uint16_t kExtKeyShare             = 0x0033;
constexpr std::uint16_t kExtQuicTp               = 0x0039;

constexpr std::uint8_t kPskModeDheKe             = 0x01;

constexpr std::uint16_t kGroupSecp256r1      = tls::kGroupSecp256r1;
constexpr std::uint16_t kGroupX25519         = tls::kGroupX25519;
constexpr std::uint16_t kGroupMlKem768       = tls::kGroupMlKem768;
constexpr std::uint16_t kGroupX25519MlKem768 = tls::kGroupX25519MlKem768;

constexpr std::uint16_t kSigEcdsaP256Sha256  = tls::kSigEcdsaP256Sha256;
constexpr std::uint16_t kSigEd25519          = tls::kSigEd25519;
constexpr std::uint16_t kSigMlDsa65          = tls::kSigMlDsa65;

// RFC 8446 §4.1.3 HelloRetryRequest sentinel random
constexpr std::array<std::uint8_t, 32> kHrrRandom = {
    0xCF, 0x21, 0xAD, 0x74, 0xE5, 0x9A, 0x61, 0x11,
    0xBE, 0x1D, 0x8C, 0x02, 0x1E, 0x65, 0xB8, 0x91,
    0xC2, 0xA2, 0x11, 0x16, 0x7A, 0xBB, 0x8C, 0x5E,
    0x07, 0x9E, 0x09, 0xE2, 0xC8, 0xA8, 0x33, 0x9C,
};

void push_u16(std::vector<std::uint8_t>& out, std::uint16_t v) {
    out.push_back(static_cast<std::uint8_t>(v >> 8));
    out.push_back(static_cast<std::uint8_t>(v & 0xFFu));
}

void push_u24(std::vector<std::uint8_t>& out, std::size_t v) {
    out.push_back(static_cast<std::uint8_t>((v >> 16) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>(v & 0xFFu));
}

std::vector<std::uint8_t> wrap_hs_msg(std::uint8_t type, std::span<const std::uint8_t> body) {
    std::vector<std::uint8_t> out;
    out.reserve(4 + body.size());
    out.push_back(type);
    push_u24(out, body.size());
    out.insert(out.end(), body.begin(), body.end());
    return out;
}

void push_ext(std::vector<std::uint8_t>& exts, std::uint16_t id, std::span<const std::uint8_t> data) {
    push_u16(exts, id);
    push_u16(exts, static_cast<std::uint16_t>(data.size()));
    exts.insert(exts.end(), data.begin(), data.end());
}

void push_u32(std::vector<std::uint8_t>& out, std::uint32_t v) {
    out.push_back(static_cast<std::uint8_t>((v >> 24) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((v >> 16) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>(v & 0xFFu));
}

[[nodiscard]] inline std::int64_t steady_now_ms() noexcept {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

[[nodiscard]] inline std::int64_t steady_now_s() noexcept {
    return steady_now_ms() / 1000;
}

std::size_t make_cert_verify_input_into(
    std::span<const std::uint8_t> transcript_hash,
    std::array<std::uint8_t, 160>& buf) noexcept {
    static constexpr std::string_view kContext = "TLS 1.3, server CertificateVerify";
    std::memset(buf.data(), 0x20, 64);
    std::memcpy(buf.data() + 64, kContext.data(), kContext.size());
    buf[64 + kContext.size()] = 0x00u;
    std::memcpy(buf.data() + 64 + kContext.size() + 1, transcript_hash.data(), transcript_hash.size());
    return 64 + kContext.size() + 1 + transcript_hash.size();
}

} // namespace

Tls13QuicServer::Tls13QuicServer(TlsServerConfig cfg) : cfg_(std::move(cfg)) {}

Tls13QuicServer::~Tls13QuicServer() noexcept {
    sec::secure_zero(client_hs_secret_);
    sec::secure_zero(server_hs_secret_);
    sec::secure_zero(master_secret_);
    sec::secure_zero(th_server_finished_);
    transcript_.wipe();
}

bool Tls13QuicServer::fail_alert(std::uint8_t alert) noexcept {
    state_ = State::Failed;
    quic_error_ = transport_error::CryptoErrorBase + static_cast<std::uint64_t>(alert);
    return false;
}

bool Tls13QuicServer::fail_quic(std::uint64_t err) noexcept {
    state_ = State::Failed;
    quic_error_ = err;
    return false;
}

void Tls13QuicServer::compute_transcript_hash(std::span<std::uint8_t> out_digest) const noexcept {
    transcript_.snapshot(out_digest, cipher_ == CipherSuite::Aes256GcmSha384);
}

void Tls13QuicServer::compute_empty_hash(std::span<std::uint8_t> out_digest) const noexcept {
    if (cipher_ == CipherSuite::Aes256GcmSha384) {
        static const auto kEmpty384 = crypto::Sha384::hash(std::span<const std::uint8_t>{});
        std::memcpy(out_digest.data(), kEmpty384.data(), 48);
    } else {
        static const auto kEmpty256 = crypto::Sha256::hash(std::span<const std::uint8_t>{});
        std::memcpy(out_digest.data(), kEmpty256.data(), 32);
    }
}

void Tls13QuicServer::hkdf_extract(std::span<const std::uint8_t> salt, std::span<const std::uint8_t> ikm,
                                   std::span<std::uint8_t> out) const noexcept {
    if (cipher_ == CipherSuite::Aes256GcmSha384) {
        auto prk = crypto::hkdf_extract_sha384(salt, ikm);
        std::memcpy(out.data(), prk.data(), 48);
    } else {
        auto prk = crypto::hkdf_extract_sha256(salt, ikm);
        std::memcpy(out.data(), prk.data(), 32);
    }
}

void Tls13QuicServer::hkdf_expand_label(std::span<const std::uint8_t> secret, std::string_view label,
                                        std::span<const std::uint8_t> context, std::span<std::uint8_t> out) const noexcept {
    if (cipher_ == CipherSuite::Aes256GcmSha384) {
        crypto::hkdf_expand_label_sha384(std::span<const std::uint8_t, 48>(secret.data(), 48), label, context, out);
    } else {
        crypto::hkdf_expand_label_sha256(std::span<const std::uint8_t, 32>(secret.data(), 32), label, context, out);
    }
}

void Tls13QuicServer::hmac_hash(std::span<const std::uint8_t> key, std::span<const std::uint8_t> msg,
                                std::span<std::uint8_t> out) const noexcept {
    if (cipher_ == CipherSuite::Aes256GcmSha384) {
        auto m = crypto::hmac_sha384(key, msg);
        std::memcpy(out.data(), m.data(), 48);
    } else {
        auto m = crypto::hmac_sha256(key, msg);
        std::memcpy(out.data(), m.data(), 32);
    }
}

bool Tls13QuicServer::on_crypto_data(EncryptionLevel level, std::span<const std::uint8_t> data, TlsHandshakeOutput& out) {
    if (state_ == State::Failed) return false;
    if (data.empty()) return true;
    if (staged_ch_len_ > 0) return fail_alert(tls_alert::UnexpectedMessage);

    if (state_ == State::ExpectClientHello || state_ == State::ExpectClientHelloAfterHrr) {
        if (level != EncryptionLevel::Initial) return fail_alert(tls_alert::UnexpectedMessage);
    } else if (state_ == State::ExpectClientFinished) {
        if (level != EncryptionLevel::Handshake) return fail_alert(tls_alert::UnexpectedMessage);
    } else {
        // Post-handshake messages from client (e.g. KeyUpdate is forbidden in QUIC per RFC 9001 §6!)
        return fail_alert(tls_alert::UnexpectedMessage);
    }

    if (data.size() > MaxHandshakeBufferBytes - recv_buf_.size()) {
        return fail_quic(transport_error::CryptoBufferExceeded);
    }
    recv_buf_.insert(recv_buf_.end(), data.begin(), data.end());

    while (recv_buf_.size() >= 4) {
        const std::uint8_t msg_type = recv_buf_[0];
        const std::size_t msg_len = (std::size_t{recv_buf_[1]} << 16) | (std::size_t{recv_buf_[2]} << 8) | recv_buf_[3];
        if (msg_len > MaxHandshakeBufferBytes) return fail_alert(tls_alert::DecodeError);
        if (recv_buf_.size() < 4 + msg_len) break;

        if (state_ == State::ExpectClientHello || state_ == State::ExpectClientHelloAfterHrr) {
            if (msg_type != kHsClientHello) return fail_alert(tls_alert::UnexpectedMessage);
            if (recv_buf_.size() != 4 + msg_len) return fail_alert(tls_alert::UnexpectedMessage);
            if (cfg_.defer_client_hello) {
                staged_ch_len_ = 4 + msg_len;
                return true;
            }
            std::vector<std::uint8_t> full = std::move(recv_buf_);
            recv_buf_.clear();
            const auto body = std::span<const std::uint8_t>(full).subspan(4);
            if (!handle_client_hello(full, body, out)) return false;
        } else if (state_ == State::ExpectClientFinished) {
            std::vector<std::uint8_t> full(recv_buf_.begin(), recv_buf_.begin() + static_cast<std::ptrdiff_t>(4 + msg_len));
            recv_buf_.erase(recv_buf_.begin(), recv_buf_.begin() + static_cast<std::ptrdiff_t>(4 + msg_len));
            const auto body = std::span<const std::uint8_t>(full).subspan(4);
            if (msg_type != kHsFinished) return fail_alert(tls_alert::UnexpectedMessage);
            if (!handle_client_finished(full, body, out)) return false;
        } else {
            return fail_alert(tls_alert::UnexpectedMessage);
        }
    }
    return true;
}

bool Tls13QuicServer::complete_staged_client_hello(TlsHandshakeOutput& out) {
    if (state_ == State::Failed) return false;
    if (staged_ch_len_ < 4 || recv_buf_.size() != staged_ch_len_) {
        return fail_alert(tls_alert::InternalError);
    }
    std::vector<std::uint8_t> full = std::move(recv_buf_);
    recv_buf_.clear();
    staged_ch_len_ = 0;
    const auto body = std::span<const std::uint8_t>(full).subspan(4);
    return handle_client_hello(full, body, out);
}

bool Tls13QuicServer::handle_client_hello(
    std::span<const std::uint8_t> full_msg,
    std::span<const std::uint8_t> body,
    TlsHandshakeOutput& out) {
    if (!cfg_.identity || cfg_.identity->cert_chain_der.empty()) {
        return fail_alert(tls_alert::InternalError);
    }
    if (body.size() < 2 + 32 + 1) return fail_alert(tls_alert::DecodeError);
    std::size_t pos = 0;
    const std::uint16_t legacy_ver = read_u16_be(body.data() + pos);
    pos += 2;
    if (legacy_ver != 0x0303u) return fail_alert(tls_alert::ProtocolVersion);
    pos += 32; // client_random

    const std::uint8_t sess_len = body[pos++];
    if (sess_len > 32 || pos + sess_len + 2 > body.size()) return fail_alert(tls_alert::DecodeError);
    const auto legacy_session_id = body.subspan(pos, sess_len);
    pos += sess_len;

    const std::uint16_t cs_len = read_u16_be(body.data() + pos);
    pos += 2;
    if (cs_len < 2 || (cs_len & 1u) != 0 || pos + cs_len + 1 > body.size()) return fail_alert(tls_alert::DecodeError);
    bool offered_256 = false;
    bool offered_128 = false;
    for (std::size_t i = 0; i < cs_len; i += 2) {
        const std::uint16_t cs = read_u16_be(body.data() + pos + i);
        if (cs == 0x1302u) offered_256 = true;
        else if (cs == 0x1301u) offered_128 = true;
    }
    pos += cs_len;
    std::optional<CipherSuite> chosen_cipher;
    if (offered_256) chosen_cipher = CipherSuite::Aes256GcmSha384;
    else if (offered_128 && !cfg_.pq_only) chosen_cipher = CipherSuite::Aes128GcmSha256;
    if (!chosen_cipher) return fail_alert(tls_alert::HandshakeFailure);

    const std::uint8_t comp_len = body[pos++];
    if (comp_len != 1 || pos + comp_len + 2 > body.size() || body[pos] != 0x00u) {
        return fail_alert(tls_alert::IllegalParameter);
    }
    pos += comp_len;

    const std::uint16_t exts_len = read_u16_be(body.data() + pos);
    pos += 2;
    if (pos + exts_len != body.size()) return fail_alert(tls_alert::DecodeError);
    const auto exts_span = body.subspan(pos, exts_len);

    bool supports_tls13 = false;
    bool supports_hybrid = false;
    bool supports_mlkem = false;
    bool supports_x25519 = false;
    bool supports_p256 = false;
    bool supports_our_sig = false;
    bool alpn_matched = false;
    bool saw_alpn = false;
    bool saw_quic_tp = false;
    bool saw_sni = false;
    bool supports_psk_dhe_ke = false;
    std::vector<std::span<const std::uint8_t>> offered_psk_ids;
    std::vector<std::span<const std::uint8_t>> offered_psk_binders;
    std::size_t psk_binders_wire_len = 0;
    const std::uint16_t required_sig = (cfg_.identity->key_type == crypto::TlsKeyType::MlDsa65)
        ? kSigMlDsa65
        : ((cfg_.identity->key_type == crypto::TlsKeyType::Ed25519) ? kSigEd25519 : kSigEcdsaP256Sha256);

    std::optional<std::array<std::uint8_t, pqc::kMlKem768EkBytes + 32>> peer_hybrid_pub;
    std::optional<std::array<std::uint8_t, pqc::kMlKem768EkBytes>> peer_mlkem_pub;
    std::optional<std::array<std::uint8_t, 32>> peer_x25519_pub;
    std::optional<std::array<std::uint8_t, 65>> peer_p256_pub;

    std::vector<std::uint16_t> seen_exts;
    std::size_t epos = 0;
    while (epos < exts_span.size()) {
        if (epos + 4 > exts_span.size()) return fail_alert(tls_alert::DecodeError);
        const std::uint16_t etype = read_u16_be(exts_span.data() + epos);
        const std::uint16_t elen = read_u16_be(exts_span.data() + epos + 2);
        epos += 4;
        if (epos + elen > exts_span.size()) return fail_alert(tls_alert::DecodeError);
        for (std::uint16_t prev : seen_exts) {
            if (prev == etype) return fail_alert(tls_alert::IllegalParameter);
        }
        seen_exts.push_back(etype);
        const auto edata = exts_span.subspan(epos, elen);
        epos += elen;

        if (etype == kExtServerName) {
            if (edata.size() < 5) return fail_alert(tls_alert::DecodeError);
            const std::uint16_t list_len = read_u16_be(edata.data());
            if (2 + list_len != edata.size()) return fail_alert(tls_alert::DecodeError);
            std::size_t sp = 2;
            while (sp < edata.size()) {
                if (sp + 3 > edata.size()) return fail_alert(tls_alert::DecodeError);
                const std::uint8_t nt = edata[sp];
                const std::uint16_t nlen = read_u16_be(edata.data() + sp + 1);
                sp += 3;
                if (sp + nlen > edata.size()) return fail_alert(tls_alert::DecodeError);
                if (nt == 0 && nlen > 0 && nlen <= 255) {
                    client_sni_.assign(reinterpret_cast<const char*>(edata.data() + sp), nlen);
                    saw_sni = true;
                }
                sp += nlen;
            }
        } else if (etype == kExtSupportedVers) {
            if (edata.size() < 3) return fail_alert(tls_alert::DecodeError);
            const std::uint8_t vlen = edata[0];
            if (vlen < 2 || (vlen & 1u) != 0 || 1 + vlen != edata.size()) return fail_alert(tls_alert::DecodeError);
            for (std::size_t i = 1; i < edata.size(); i += 2) {
                if (read_u16_be(edata.data() + i) == 0x0304u) supports_tls13 = true;
            }
        } else if (etype == kExtSupportedGroups) {
            if (edata.size() < 4) return fail_alert(tls_alert::DecodeError);
            const std::uint16_t glen = read_u16_be(edata.data());
            if ((glen & 1u) != 0 || 2 + glen != edata.size()) return fail_alert(tls_alert::DecodeError);
            for (std::size_t i = 2; i < edata.size(); i += 2) {
                const std::uint16_t g = read_u16_be(edata.data() + i);
                if (g == kGroupX25519MlKem768) supports_hybrid = true;
                else if (g == kGroupMlKem768) supports_mlkem = true;
                else if (g == kGroupX25519) supports_x25519 = true;
                else if (g == kGroupSecp256r1) supports_p256 = true;
            }
        } else if (etype == kExtSigAlgs) {
            if (edata.size() < 4) return fail_alert(tls_alert::DecodeError);
            const std::uint16_t slen = read_u16_be(edata.data());
            if ((slen & 1u) != 0 || 2 + slen != edata.size()) return fail_alert(tls_alert::DecodeError);
            for (std::size_t i = 2; i < edata.size(); i += 2) {
                if (read_u16_be(edata.data() + i) == required_sig) supports_our_sig = true;
            }
        } else if (etype == kExtAlpn) {
            saw_alpn = true;
            if (edata.size() < 3) return fail_alert(tls_alert::DecodeError);
            const std::uint16_t alen = read_u16_be(edata.data());
            if (2 + alen != edata.size()) return fail_alert(tls_alert::DecodeError);
            std::size_t ap = 2;
            while (ap < edata.size()) {
                const std::uint8_t plen = edata[ap++];
                if (plen == 0 || ap + plen > edata.size()) return fail_alert(tls_alert::DecodeError);
                std::string_view proto(reinterpret_cast<const char*>(edata.data() + ap), plen);
                if (proto == cfg_.alpn) {
                    alpn_matched = true;
                    negotiated_alpn_ = cfg_.alpn;
                }
                ap += plen;
            }
        } else if (etype == kExtKeyShare) {
            if (edata.size() < 2) return fail_alert(tls_alert::DecodeError);
            const std::uint16_t klen = read_u16_be(edata.data());
            if (2 + klen != edata.size()) return fail_alert(tls_alert::DecodeError);
            std::size_t kp = 2;
            while (kp < edata.size()) {
                if (kp + 4 > edata.size()) return fail_alert(tls_alert::DecodeError);
                const std::uint16_t grp = read_u16_be(edata.data() + kp);
                const std::uint16_t dlen = read_u16_be(edata.data() + kp + 2);
                kp += 4;
                if (kp + dlen > edata.size()) return fail_alert(tls_alert::DecodeError);
                if (grp == kGroupX25519MlKem768 && dlen == pqc::kMlKem768EkBytes + 32 && !peer_hybrid_pub) {
                    std::array<std::uint8_t, pqc::kMlKem768EkBytes + 32> pub{};
                    std::memcpy(pub.data(), edata.data() + kp, pub.size());
                    peer_hybrid_pub = pub;
                } else if (grp == kGroupMlKem768 && dlen == pqc::kMlKem768EkBytes && !peer_mlkem_pub) {
                    std::array<std::uint8_t, pqc::kMlKem768EkBytes> pub{};
                    std::memcpy(pub.data(), edata.data() + kp, pub.size());
                    peer_mlkem_pub = pub;
                } else if (grp == kGroupX25519 && dlen == 32 && !peer_x25519_pub) {
                    std::array<std::uint8_t, 32> pub{};
                    std::memcpy(pub.data(), edata.data() + kp, 32);
                    peer_x25519_pub = pub;
                } else if (grp == kGroupSecp256r1 && dlen == 65 && edata[kp] == 0x04 && !peer_p256_pub) {
                    std::array<std::uint8_t, 65> pub{};
                    std::memcpy(pub.data(), edata.data() + kp, 65);
                    peer_p256_pub = pub;
                }
                kp += dlen;
            }
        } else if (etype == kExtQuicTp) {
            saw_quic_tp = true;
            if (!decode_transport_parameters(edata, peer_tp_)) {
                return fail_quic(transport_error::TransportParameterError);
            }
            has_peer_tp_ = true;
        } else if (etype == kExtPskKeyExchangeModes) {
            if (edata.size() < 2) return fail_alert(tls_alert::DecodeError);
            const std::uint8_t mlen = edata[0];
            if (1u + mlen != edata.size()) return fail_alert(tls_alert::DecodeError);
            for (std::size_t i = 1; i < edata.size(); ++i) {
                if (edata[i] == kPskModeDheKe) supports_psk_dhe_ke = true;
            }
        } else if (etype == kExtPreSharedKey) {
            // RFC 8446 §4.2.11: pre_shared_key MUST be the final extension in ClientHello!
            if (epos != exts_span.size() || edata.size() < 6) return fail_alert(tls_alert::IllegalParameter);
            std::size_t pp = 0;
            const std::uint16_t ids_len = read_u16_be(edata.data() + pp); pp += 2;
            if (ids_len < 7 || pp + ids_len + 2 > edata.size()) return fail_alert(tls_alert::DecodeError);
            const std::size_t ids_end = pp + ids_len;
            while (pp < ids_end) {
                if (pp + 2 > ids_end) return fail_alert(tls_alert::DecodeError);
                const std::uint16_t id_len = read_u16_be(edata.data() + pp); pp += 2;
                if (id_len == 0 || pp + id_len + 4 > ids_end) return fail_alert(tls_alert::DecodeError);
                offered_psk_ids.push_back(edata.subspan(pp, id_len));
                pp += id_len + 4; // skip obfuscated_ticket_age
            }
            const std::size_t binders_start = pp;
            const std::uint16_t blen = read_u16_be(edata.data() + pp); pp += 2;
            if (blen < 33 || pp + blen != edata.size()) return fail_alert(tls_alert::DecodeError);
            while (pp < edata.size()) {
                const std::uint8_t b = edata[pp++];
                if (b < 32 || pp + b > edata.size()) return fail_alert(tls_alert::DecodeError);
                offered_psk_binders.push_back(edata.subspan(pp, b));
                pp += b;
            }
            if (offered_psk_ids.size() != offered_psk_binders.size()) return fail_alert(tls_alert::IllegalParameter);
            psk_binders_wire_len = edata.size() - binders_start;
        }
    }

    if (!supports_tls13) return fail_alert(tls_alert::ProtocolVersion);
    if (!saw_alpn || !alpn_matched) return fail_alert(tls_alert::NoApplicationProtocol);
    if (!saw_quic_tp) return fail_alert(tls_alert::MissingExtension);
    if (!supports_our_sig) return fail_alert(tls_alert::HandshakeFailure);

    if (state_ == State::ExpectClientHello) {
        cipher_ = *chosen_cipher;
        hash_len_ = cipher_hash_len(cipher_);
    } else if (*chosen_cipher != cipher_) {
        return fail_alert(tls_alert::IllegalParameter);
    }

    // Select key share: prioritize X25519MLKEM768 > ML-KEM-768 > X25519 > P-256 (fail-closed if pq_only!).
    std::uint16_t selected_group = 0;
    if (peer_hybrid_pub) selected_group = kGroupX25519MlKem768;
    else if (peer_mlkem_pub) selected_group = kGroupMlKem768;
    else if (!cfg_.pq_only && peer_x25519_pub) selected_group = kGroupX25519;
    else if (!cfg_.pq_only && peer_p256_pub) selected_group = kGroupSecp256r1;

    if (selected_group == 0) {
        if (state_ == State::ExpectClientHelloAfterHrr) {
            return fail_alert(tls_alert::IllegalParameter);
        }
        if (supports_hybrid) hrr_group_ = kGroupX25519MlKem768;
        else if (supports_mlkem) hrr_group_ = kGroupMlKem768;
        else if (!cfg_.pq_only && supports_x25519) hrr_group_ = kGroupX25519;
        else if (!cfg_.pq_only && supports_p256) hrr_group_ = kGroupSecp256r1;
        else return fail_alert(tls_alert::HandshakeFailure);

        // RFC 8446 §4.4.1: Replace CH1 in transcript with synthetic message_hash(Hash(CH1))
        transcript_.init_from_message_hash(full_msg, cipher_ == CipherSuite::Aes256GcmSha384);

        std::vector<std::uint8_t> hrr_body;
        push_u16(hrr_body, 0x0303u);
        hrr_body.insert(hrr_body.end(), kHrrRandom.begin(), kHrrRandom.end());
        hrr_body.push_back(static_cast<std::uint8_t>(legacy_session_id.size()));
        hrr_body.insert(hrr_body.end(), legacy_session_id.begin(), legacy_session_id.end());
        push_u16(hrr_body, static_cast<std::uint16_t>(cipher_));
        hrr_body.push_back(0x00u);
        std::vector<std::uint8_t> hrr_exts;
        const std::array<std::uint8_t, 2> v13{0x03, 0x04};
        push_ext(hrr_exts, kExtSupportedVers, v13);
        const std::array<std::uint8_t, 2> grp_bytes{
            static_cast<std::uint8_t>(hrr_group_ >> 8), static_cast<std::uint8_t>(hrr_group_ & 0xFFu)};
        push_ext(hrr_exts, kExtKeyShare, grp_bytes);
        push_u16(hrr_body, static_cast<std::uint16_t>(hrr_exts.size()));
        hrr_body.insert(hrr_body.end(), hrr_exts.begin(), hrr_exts.end());

        auto hrr_msg = wrap_hs_msg(kHsServerHello, hrr_body);
        transcript_.update(hrr_msg);
        out.initial_crypto.insert(out.initial_crypto.end(), hrr_msg.begin(), hrr_msg.end());
        out.sent_hello_retry_request = true;
        state_ = State::ExpectClientHelloAfterHrr;
        return true;
    }

    if (state_ == State::ExpectClientHelloAfterHrr && selected_group != hrr_group_) {
        return fail_alert(tls_alert::IllegalParameter);
    }
    if (state_ == State::ExpectClientHello) {
        transcript_.select_hash(cipher_ == CipherSuite::Aes256GcmSha384);
    }

    selected_group_ = selected_group;
    // Compute PQ / Hybrid / Classical shared secret on fixed stack buffers (zero heap allocs!)
    std::array<std::uint8_t, 64> shared_secret_buf{};
    std::size_t shared_secret_len = 0;
    std::array<std::uint8_t, pqc::kMlKem768CtBytes + 32> server_key_share_buf{};
    std::size_t server_key_share_len = 0;
    if (selected_group == kGroupX25519MlKem768) {
        auto ek_span = std::span<const std::uint8_t, pqc::kMlKem768EkBytes>(peer_hybrid_pub->data(), pqc::kMlKem768EkBytes);
        auto xpub_span = std::span<const std::uint8_t, 32>(peer_hybrid_pub->data() + pqc::kMlKem768EkBytes, 32);
        auto kem_enc = pqc::ml_kem_768_encaps(ek_span);
        if (!kem_enc) return fail_alert(tls_alert::IllegalParameter);
        sec::SecretBytes<32> priv{};
        drbg::fill_random(priv.span());
        auto pub = crypto::x25519_public_from_private(priv.cspan());
        auto xss = crypto::x25519_shared_secret(priv.cspan(), xpub_span);
        if (!xss) return fail_alert(tls_alert::IllegalParameter);
        shared_secret_len = 64;
        std::memcpy(shared_secret_buf.data(), kem_enc->ss.data(), 32);
        std::memcpy(shared_secret_buf.data() + 32, xss->data(), 32);
        server_key_share_len = pqc::kMlKem768CtBytes + 32;
        std::memcpy(server_key_share_buf.data(), kem_enc->ct.data(), pqc::kMlKem768CtBytes);
        std::memcpy(server_key_share_buf.data() + pqc::kMlKem768CtBytes, pub.data(), 32);
    } else if (selected_group == kGroupMlKem768) {
        auto kem_enc = pqc::ml_kem_768_encaps(*peer_mlkem_pub);
        if (!kem_enc) return fail_alert(tls_alert::IllegalParameter);
        shared_secret_len = 32;
        std::memcpy(shared_secret_buf.data(), kem_enc->ss.data(), 32);
        server_key_share_len = pqc::kMlKem768CtBytes;
        std::memcpy(server_key_share_buf.data(), kem_enc->ct.data(), pqc::kMlKem768CtBytes);
    } else if (selected_group == kGroupX25519) {
        sec::SecretBytes<32> priv{};
        drbg::fill_random(priv.span());
        auto pub = crypto::x25519_public_from_private(priv.cspan());
        auto ss = crypto::x25519_shared_secret(priv.cspan(), *peer_x25519_pub);
        if (!ss) return fail_alert(tls_alert::IllegalParameter);
        shared_secret_len = 32;
        std::memcpy(shared_secret_buf.data(), ss->data(), 32);
        server_key_share_len = 32;
        std::memcpy(server_key_share_buf.data(), pub.data(), 32);
    } else {
        auto kp = crypto::p256_generate_keypair();
        auto ss = crypto::p256_ecdhe_shared_secret(kp.private_scalar, *peer_p256_pub);
        if (!ss) return fail_alert(tls_alert::IllegalParameter);
        shared_secret_len = 32;
        std::memcpy(shared_secret_buf.data(), ss->data(), 32);
        server_key_share_len = 65;
        std::memcpy(server_key_share_buf.data(), kp.uncompressed_public.data(), 65);
    }
    const auto shared_secret = std::span<const std::uint8_t>(shared_secret_buf.data(), shared_secret_len);

    // Stateless RFC 8446 §4.2.11 psk_dhe_ke resumption (zero 0-RTT early_data!)
    resumed_psk_ = false;
    std::uint16_t selected_psk_identity = 0;
    std::array<std::uint8_t, 48> zeros{}, empty_hash{}, early_secret{};
    compute_empty_hash(std::span(empty_hash).first(hash_len_));
    if (supports_psk_dhe_ke && !offered_psk_ids.empty() && psk_binders_wire_len < full_msg.size()) {
        const std::int64_t now_s = steady_now_s();
        const auto truncated_ch = full_msg.first(full_msg.size() - psk_binders_wire_len);
        for (std::size_t idx = 0; idx < offered_psk_ids.size(); ++idx) {
            tls::TlsSealedTicketPayload tkt{};
            if (!tls::open_stateless_session_ticket(offered_psk_ids[idx], tkt)) continue;
            const bool compatible =
                (now_s >= tkt.issued_s && now_s <= tkt.expires_s) &&
                (tkt.cipher == static_cast<std::uint16_t>(cipher_)) &&
                (tkt.psk_len == hash_len_) &&
                (!cfg_.pq_only || tkt.pq_only) &&
                (tkt.alpn == negotiated_alpn_) &&
                (tkt.sni == client_sni_);
            if (!compatible) {
                sec::secure_zero(tkt.psk);
                continue;
            }
            if (offered_psk_binders[idx].size() != hash_len_) {
                sec::secure_zero(tkt.psk);
                return fail_alert(tls_alert::DecryptError);
            }
            hkdf_extract(std::span(zeros).first(hash_len_), std::span(tkt.psk).first(hash_len_), std::span(early_secret).first(hash_len_));
            sec::secure_zero(tkt.psk);

            std::array<std::uint8_t, 48> binder_key{}, fin_key{}, partial_th{}, expected_binder{};
            hkdf_expand_label(std::span(early_secret).first(hash_len_), "res binder", std::span(empty_hash).first(hash_len_), std::span(binder_key).first(hash_len_));
            hkdf_expand_label(std::span(binder_key).first(hash_len_), "finished", {}, std::span(fin_key).first(hash_len_));
            transcript_.snapshot_with_extra(truncated_ch, std::span(partial_th).first(hash_len_), cipher_ == CipherSuite::Aes256GcmSha384);
            hmac_hash(std::span(fin_key).first(hash_len_), std::span(partial_th).first(hash_len_), std::span(expected_binder).first(hash_len_));
            const bool binder_ok = sec::ct_equal(std::span(expected_binder).first(hash_len_), offered_psk_binders[idx]);
            sec::secure_zero(binder_key);
            sec::secure_zero(fin_key);
            if (!binder_ok) {
                sec::secure_zero(early_secret);
                return fail_alert(tls_alert::DecryptError);
            }
            resumed_psk_ = true;
            selected_psk_identity = static_cast<std::uint16_t>(idx);
            break;
        }
    }

    // Append ClientHello to transcript
    transcript_.update(full_msg);

    // 1. Build ServerHello directly into out.initial_crypto (zero intermediate heap allocs!)
    const std::size_t sh_exts_len = 6u + (8u + server_key_share_len) + (resumed_psk_ ? 6u : 0u);
    const std::size_t sh_body_len = 2u + 32u + 1u + legacy_session_id.size() + 2u + 1u + 2u + sh_exts_len;
    const std::size_t sh_off = out.initial_crypto.size();
    out.initial_crypto.reserve(sh_off + 4u + sh_body_len);
    out.initial_crypto.push_back(kHsServerHello);
    push_u24(out.initial_crypto, sh_body_len);
    push_u16(out.initial_crypto, 0x0303u);
    {
        std::array<std::uint8_t, 32> srv_random{};
        drbg::fill_random(srv_random);
        // Avoid colliding with RFC 8446 §4.1.3 downgrade sentinels or HRR magic
        srv_random[24] ^= 0x01u;
        out.initial_crypto.insert(out.initial_crypto.end(), srv_random.begin(), srv_random.end());
    }
    out.initial_crypto.push_back(static_cast<std::uint8_t>(legacy_session_id.size()));
    out.initial_crypto.insert(out.initial_crypto.end(), legacy_session_id.begin(), legacy_session_id.end());
    push_u16(out.initial_crypto, static_cast<std::uint16_t>(cipher_));
    out.initial_crypto.push_back(0x00u);
    push_u16(out.initial_crypto, static_cast<std::uint16_t>(sh_exts_len));
    push_u16(out.initial_crypto, kExtSupportedVers);
    push_u16(out.initial_crypto, 2u);
    out.initial_crypto.push_back(0x03u);
    out.initial_crypto.push_back(0x04u);
    push_u16(out.initial_crypto, kExtKeyShare);
    push_u16(out.initial_crypto, static_cast<std::uint16_t>(4u + server_key_share_len));
    push_u16(out.initial_crypto, selected_group);
    push_u16(out.initial_crypto, static_cast<std::uint16_t>(server_key_share_len));
    out.initial_crypto.insert(out.initial_crypto.end(), server_key_share_buf.data(), server_key_share_buf.data() + server_key_share_len);
    if (resumed_psk_) {
        push_u16(out.initial_crypto, kExtPreSharedKey);
        push_u16(out.initial_crypto, 2u);
        push_u16(out.initial_crypto, selected_psk_identity);
    }
    transcript_.update(std::span<const std::uint8_t>(out.initial_crypto.data() + sh_off, out.initial_crypto.size() - sh_off));

    // 2. Derive Handshake Traffic Secrets (reuse cached RFC 8446 §7.1 Derived(Early(0,0)) for non-PSK!)
    std::array<std::uint8_t, 48> derived1{};
    if (!resumed_psk_) {
        if (cipher_ == CipherSuite::Aes256GcmSha384) {
            static const auto kDerivedZeroEarly384 = []() noexcept {
                std::array<std::uint8_t, 48> z{}, d{};
                const auto e = crypto::hkdf_extract_sha384(z, z);
                const auto eh = crypto::Sha384::hash(std::span<const std::uint8_t>{});
                crypto::hkdf_expand_label_sha384(e, "derived", eh, d);
                return d;
            }();
            std::memcpy(derived1.data(), kDerivedZeroEarly384.data(), 48);
        } else {
            static const auto kDerivedZeroEarly256 = []() noexcept {
                std::array<std::uint8_t, 32> z{}, d{};
                const auto e = crypto::hkdf_extract_sha256(z, z);
                const auto eh = crypto::Sha256::hash(std::span<const std::uint8_t>{});
                crypto::hkdf_expand_label_sha256(e, "derived", eh, d);
                return d;
            }();
            std::memcpy(derived1.data(), kDerivedZeroEarly256.data(), 32);
        }
    } else {
        hkdf_expand_label(std::span(early_secret).first(hash_len_), "derived", std::span(empty_hash).first(hash_len_),
                          std::span(derived1).first(hash_len_));
        sec::secure_zero(early_secret);
    }

    std::array<std::uint8_t, 48> handshake_secret{};
    hkdf_extract(std::span(derived1).first(hash_len_), shared_secret, std::span(handshake_secret).first(hash_len_));
    sec::secure_zero(shared_secret_buf);

    std::array<std::uint8_t, 48> th_sh{};
    compute_transcript_hash(std::span(th_sh).first(hash_len_));

    hkdf_expand_label(std::span(handshake_secret).first(hash_len_), "c hs traffic", std::span(th_sh).first(hash_len_),
                      std::span(client_hs_secret_).first(hash_len_));
    hkdf_expand_label(std::span(handshake_secret).first(hash_len_), "s hs traffic", std::span(th_sh).first(hash_len_),
                      std::span(server_hs_secret_).first(hash_len_));

    PacketKeys chs_keys{}, shs_keys{};
    // Client handshake packets only carry ClientFinished (~52B) + ACKs -> skip H^2..H^8 precomputation!
    chs_keys.init_from_secret(cipher_, std::span(client_hs_secret_).first(hash_len_), /*light_ghash=*/true);
    shs_keys.init_from_secret(cipher_, std::span(server_hs_secret_).first(hash_len_), /*light_ghash=*/false);
    out.client_handshake_keys = chs_keys;
    out.server_handshake_keys = shs_keys;

    // 3. Build EncryptedExtensions directly into out.handshake_crypto (zero intermediate vectors!)
    const auto tp_bytes = encode_transport_parameters(cfg_.local_transport_params);
    const std::size_t ee_exts_len = (saw_sni ? 4u : 0u) + (7u + negotiated_alpn_.size()) + (4u + tp_bytes.size());
    const std::size_t ee_body_len = 2u + ee_exts_len;
    const std::size_t est_cert = resumed_psk_ ? 0uz : (cfg_.identity->tls13_cert_handshake_msg.size() + pqc::kMlDsa65SigBytes + 64u);
    const std::size_t ee_off = out.handshake_crypto.size();
    out.handshake_crypto.reserve(ee_off + 4u + ee_body_len + est_cert + 4u + hash_len_);
    out.handshake_crypto.push_back(kHsEncryptedExtensions);
    push_u24(out.handshake_crypto, ee_body_len);
    push_u16(out.handshake_crypto, static_cast<std::uint16_t>(ee_exts_len));
    if (saw_sni) {
        push_u16(out.handshake_crypto, kExtServerName);
        push_u16(out.handshake_crypto, 0u);
    }
    push_u16(out.handshake_crypto, kExtAlpn);
    push_u16(out.handshake_crypto, static_cast<std::uint16_t>(3u + negotiated_alpn_.size()));
    push_u16(out.handshake_crypto, static_cast<std::uint16_t>(1u + negotiated_alpn_.size()));
    out.handshake_crypto.push_back(static_cast<std::uint8_t>(negotiated_alpn_.size()));
    out.handshake_crypto.insert(out.handshake_crypto.end(), negotiated_alpn_.begin(), negotiated_alpn_.end());
    push_u16(out.handshake_crypto, kExtQuicTp);
    push_u16(out.handshake_crypto, static_cast<std::uint16_t>(tp_bytes.size()));
    out.handshake_crypto.insert(out.handshake_crypto.end(), tp_bytes.begin(), tp_bytes.end());
    transcript_.update(std::span<const std::uint8_t>(out.handshake_crypto.data() + ee_off, out.handshake_crypto.size() - ee_off));

    if (!resumed_psk_) {
        // 4. Build Certificate (zero-alloc reuse of pre-serialized RFC 8446 Certificate message)
        if (!cfg_.identity->tls13_cert_handshake_msg.empty()) [[likely]] {
            const auto& cert_msg = cfg_.identity->tls13_cert_handshake_msg;
            transcript_.update(cert_msg);
            out.handshake_crypto.insert(out.handshake_crypto.end(), cert_msg.begin(), cert_msg.end());
        } else {
            auto cert_msg = crypto::encode_tls13_certificate_message(cfg_.identity->cert_chain_der);
            transcript_.update(cert_msg);
            out.handshake_crypto.insert(out.handshake_crypto.end(), cert_msg.begin(), cert_msg.end());
        }

        // 5. Build CertificateVerify (zero-alloc stack buffer using pre-expanded ML-DSA-65 context!)
        std::array<std::uint8_t, 48> th_cert{};
        compute_transcript_hash(std::span(th_cert).first(hash_len_));
        std::array<std::uint8_t, 160> cv_in_buf{};
        const std::size_t cv_in_len = make_cert_verify_input_into(std::span(th_cert).first(hash_len_), cv_in_buf);
        std::uint16_t used_sig = required_sig;
        std::array<std::uint8_t, pqc::kMlDsa65SigBytes> sig_buf{};
        const std::size_t sig_len = tls::sign_tls_cert_verify_into(
            *cfg_.identity, std::span(cv_in_buf).first(cv_in_len), sig_buf, used_sig);
        const std::size_t cv_body_len = 4u + sig_len;
        const std::size_t cv_off = out.handshake_crypto.size();
        out.handshake_crypto.reserve(cv_off + 4u + cv_body_len + 4u + hash_len_);
        out.handshake_crypto.push_back(kHsCertificateVerify);
        push_u24(out.handshake_crypto, cv_body_len);
        push_u16(out.handshake_crypto, used_sig);
        push_u16(out.handshake_crypto, static_cast<std::uint16_t>(sig_len));
        out.handshake_crypto.insert(out.handshake_crypto.end(), sig_buf.data(), sig_buf.data() + sig_len);
        transcript_.update(std::span<const std::uint8_t>(out.handshake_crypto.data() + cv_off, 4u + cv_body_len));
    }

    // 6. Build Server Finished directly into out.handshake_crypto (RFC 8446 §4.4.4)
    std::array<std::uint8_t, 48> srv_fin_key{};
    hkdf_expand_label(std::span(server_hs_secret_).first(hash_len_), "finished", {}, std::span(srv_fin_key).first(hash_len_));
    std::array<std::uint8_t, 48> th_cv{};
    compute_transcript_hash(std::span(th_cv).first(hash_len_));
    std::array<std::uint8_t, 48> srv_verify_data{};
    hmac_hash(std::span(srv_fin_key).first(hash_len_), std::span(th_cv).first(hash_len_), std::span(srv_verify_data).first(hash_len_));

    const std::size_t sf_off = out.handshake_crypto.size();
    out.handshake_crypto.push_back(kHsFinished);
    push_u24(out.handshake_crypto, hash_len_);
    out.handshake_crypto.insert(out.handshake_crypto.end(), srv_verify_data.data(), srv_verify_data.data() + hash_len_);
    transcript_.update(std::span<const std::uint8_t>(out.handshake_crypto.data() + sf_off, 4u + hash_len_));

    // 7. Derive Application (1-RTT) Traffic Secrets (retain master_secret_ until ClientFinished for NewSessionTicket)
    compute_transcript_hash(std::span(th_server_finished_).first(hash_len_));
    std::array<std::uint8_t, 48> derived2{};
    hkdf_expand_label(std::span(handshake_secret).first(hash_len_), "derived", std::span(empty_hash).first(hash_len_),
                      std::span(derived2).first(hash_len_));
    hkdf_extract(std::span(derived2).first(hash_len_), std::span(zeros).first(hash_len_), std::span(master_secret_).first(hash_len_));
    sec::secure_zero(handshake_secret);

    std::array<std::uint8_t, 48> c_app_sec{}, s_app_sec{};
    hkdf_expand_label(std::span(master_secret_).first(hash_len_), "c ap traffic", std::span(th_server_finished_).first(hash_len_),
                      std::span(c_app_sec).first(hash_len_));
    hkdf_expand_label(std::span(master_secret_).first(hash_len_), "s ap traffic", std::span(th_server_finished_).first(hash_len_),
                      std::span(s_app_sec).first(hash_len_));

    PacketKeys capp_keys{}, sapp_keys{};
    capp_keys.init_from_secret(cipher_, std::span(c_app_sec).first(hash_len_));
    sapp_keys.init_from_secret(cipher_, std::span(s_app_sec).first(hash_len_));
    sec::secure_zero(c_app_sec);
    sec::secure_zero(s_app_sec);
    out.client_app_keys = capp_keys;
    out.server_app_keys = sapp_keys;

    state_ = State::ExpectClientFinished;
    return true;
}

bool Tls13QuicServer::handle_client_finished(
    std::span<const std::uint8_t> full_msg,
    std::span<const std::uint8_t> body,
    TlsHandshakeOutput& out) {
    if (body.size() != hash_len_) return fail_alert(tls_alert::DecodeError);
    std::array<std::uint8_t, 48> cli_fin_key{};
    hkdf_expand_label(std::span(client_hs_secret_).first(hash_len_), "finished", {}, std::span(cli_fin_key).first(hash_len_));
    std::array<std::uint8_t, 48> expected{};
    hmac_hash(std::span(cli_fin_key).first(hash_len_), std::span(th_server_finished_).first(hash_len_),
              std::span(expected).first(hash_len_));
    if (!crypto::fixed_time_equals(std::span(expected).first(hash_len_), body)) {
        return fail_alert(tls_alert::DecryptError);
    }

    // Derive stateless RFC 8446 §4.6.1 NewSessionTicket (psk_dhe_ke only; strictly NO early_data!)
    transcript_.update(full_msg);
    std::array<std::uint8_t, 48> th_cf{}, res_master{};
    compute_transcript_hash(std::span(th_cf).first(hash_len_));
    hkdf_expand_label(std::span(master_secret_).first(hash_len_), "res master", std::span(th_cf).first(hash_len_),
                      std::span(res_master).first(hash_len_));

    std::array<std::uint8_t, 8> ticket_nonce{};
    std::array<std::uint8_t, 4> age_add_bytes{};
    drbg::fill_random(ticket_nonce);
    drbg::fill_random(age_add_bytes);
    const std::uint32_t age_add = read_u32_be(age_add_bytes.data());

    std::array<std::uint8_t, 48> psk{};
    hkdf_expand_label(std::span(res_master).first(hash_len_), "resumption", ticket_nonce,
                      std::span(psk).first(hash_len_));
    const std::int64_t issued_s = steady_now_s();
    const std::int64_t expires_s = issued_s + static_cast<std::int64_t>(tls::kDefaultTlsTicketLifetimeS);

    std::array<std::uint8_t, 4u + 19u + tls::kMaxSealedSessionTicketBytes + 2u> nst_msg;
    const std::size_t sealed_len = tls::seal_stateless_session_ticket_into(
        static_cast<std::uint16_t>(cipher_), cfg_.pq_only, std::span(psk).first(hash_len_),
        issued_s, expires_s, age_add, negotiated_alpn_, client_sni_,
        std::span<std::uint8_t>(nst_msg.data() + 4u + 19u, tls::kMaxSealedSessionTicketBytes));
    sec::secure_zero(psk);
    sec::secure_zero(res_master);
    sec::secure_zero(master_secret_);

    const std::size_t body_len = 19u + sealed_len + 2u;
    std::uint8_t* p = nst_msg.data();
    *p++ = kHsNewSessionTicket;
    *p++ = static_cast<std::uint8_t>((body_len >> 16) & 0xFFu);
    *p++ = static_cast<std::uint8_t>((body_len >> 8) & 0xFFu);
    *p++ = static_cast<std::uint8_t>(body_len & 0xFFu);
    write_u32_be(p, tls::kDefaultTlsTicketLifetimeS); p += 4;
    write_u32_be(p, age_add); p += 4;
    *p++ = static_cast<std::uint8_t>(ticket_nonce.size());
    std::memcpy(p, ticket_nonce.data(), ticket_nonce.size()); p += ticket_nonce.size();
    write_u16_be(p, static_cast<std::uint16_t>(sealed_len)); p += 2;
    p += sealed_len;
    write_u16_be(p, 0u); // Zero extensions (strictly NO early_data!)
    out.app_crypto.insert(out.app_crypto.end(), nst_msg.data(), nst_msg.data() + 4u + body_len);

    state_ = State::Complete;
    out.handshake_complete = true;
    transcript_.wipe();
    return true;
}

// ============================================================================
// Lightweight TLS 1.3 QUIC Client (used by selftests & in-process verification)
// ============================================================================
Tls13QuicClient::Tls13QuicClient(TlsClientConfig cfg) : cfg_(std::move(cfg)) {
    drbg::fill_random(x25519_priv_);
    x25519_pub_ = crypto::x25519_public_from_private(x25519_priv_);
    mlkem_kp_ = pqc::ml_kem_768_keygen();
    // Lazy P-256 keygen: only computed if caller selects P-256 or server sends HRR(secp256r1).
}

Tls13QuicClient::~Tls13QuicClient() noexcept {
    sec::secure_zero(x25519_priv_);
    sec::secure_zero(p256_kp_.private_scalar);
    sec::secure_zero(handshake_secret_);
    sec::secure_zero(client_hs_secret_);
    sec::secure_zero(server_hs_secret_);
    sec::secure_zero(resumption_master_secret_);
    if (cfg_.resumption_ticket) sec::secure_zero(cfg_.resumption_ticket->psk);
    if (received_ticket_) sec::secure_zero(received_ticket_->psk);
    transcript_.wipe();
}

void Tls13QuicClient::compute_transcript_hash(std::span<std::uint8_t> out) const noexcept {
    transcript_.snapshot(out, cipher_ == CipherSuite::Aes256GcmSha384);
}

void Tls13QuicClient::compute_empty_hash(std::span<std::uint8_t> out) const noexcept {
    if (cipher_ == CipherSuite::Aes256GcmSha384) {
        auto d = crypto::Sha384::hash(std::span<const std::uint8_t>{});
        std::memcpy(out.data(), d.data(), 48);
    } else {
        auto d = crypto::Sha256::hash(std::span<const std::uint8_t>{});
        std::memcpy(out.data(), d.data(), 32);
    }
}

void Tls13QuicClient::hkdf_extract(std::span<const std::uint8_t> salt, std::span<const std::uint8_t> ikm,
                                   std::span<std::uint8_t> out) const noexcept {
    if (cipher_ == CipherSuite::Aes256GcmSha384) {
        auto prk = crypto::hkdf_extract_sha384(salt, ikm);
        std::memcpy(out.data(), prk.data(), 48);
    } else {
        auto prk = crypto::hkdf_extract_sha256(salt, ikm);
        std::memcpy(out.data(), prk.data(), 32);
    }
}

void Tls13QuicClient::hkdf_expand_label(std::span<const std::uint8_t> secret, std::string_view label,
                                        std::span<const std::uint8_t> context, std::span<std::uint8_t> out) const noexcept {
    if (cipher_ == CipherSuite::Aes256GcmSha384) {
        crypto::hkdf_expand_label_sha384(std::span<const std::uint8_t, 48>(secret.data(), 48), label, context, out);
    } else {
        crypto::hkdf_expand_label_sha256(std::span<const std::uint8_t, 32>(secret.data(), 32), label, context, out);
    }
}

void Tls13QuicClient::hmac_hash(std::span<const std::uint8_t> key, std::span<const std::uint8_t> msg,
                                std::span<std::uint8_t> out) const noexcept {
    if (cipher_ == CipherSuite::Aes256GcmSha384) {
        auto m = crypto::hmac_sha384(key, msg);
        std::memcpy(out.data(), m.data(), 48);
    } else {
        auto m = crypto::hmac_sha256(key, msg);
        std::memcpy(out.data(), m.data(), 32);
    }
}

std::vector<std::uint8_t> Tls13QuicClient::build_client_hello(std::uint16_t share_group) {
    std::vector<std::uint8_t> body;
    push_u16(body, 0x0303u);
    std::array<std::uint8_t, 32> rnd{};
    drbg::fill_random(rnd);
    body.insert(body.end(), rnd.begin(), rnd.end());
    body.push_back(0x00u); // Empty legacy_session_id (QUIC standard)
    if (cfg_.pq_only) {
        push_u16(body, 2);
        push_u16(body, 0x1302u);
    } else {
        push_u16(body, 4); // 2 cipher suites
        if (cfg_.preferred_cipher == CipherSuite::Aes256GcmSha384) {
            push_u16(body, 0x1302u);
            push_u16(body, 0x1301u);
        } else {
            push_u16(body, 0x1301u);
            push_u16(body, 0x1302u);
        }
    }
    body.push_back(1);
    body.push_back(0); // null compression

    std::vector<std::uint8_t> exts;
    if (!cfg_.sni.empty()) {
        std::vector<std::uint8_t> sni_v;
        push_u16(sni_v, static_cast<std::uint16_t>(3 + cfg_.sni.size()));
        sni_v.push_back(0x00u);
        push_u16(sni_v, static_cast<std::uint16_t>(cfg_.sni.size()));
        sni_v.insert(sni_v.end(), cfg_.sni.begin(), cfg_.sni.end());
        push_ext(exts, kExtServerName, sni_v);
    }
    {
        const std::array<std::uint8_t, 3> sv{2, 0x03, 0x04};
        push_ext(exts, kExtSupportedVers, sv);
    }
    {
        std::vector<std::uint8_t> sg;
        if (cfg_.pq_only) {
            push_u16(sg, 4);
            push_u16(sg, kGroupX25519MlKem768);
            push_u16(sg, kGroupMlKem768);
        } else {
            push_u16(sg, 8);
            push_u16(sg, kGroupX25519MlKem768);
            push_u16(sg, kGroupMlKem768);
            push_u16(sg, kGroupX25519);
            push_u16(sg, kGroupSecp256r1);
        }
        push_ext(exts, kExtSupportedGroups, sg);
    }
    {
        const std::array<std::uint8_t, 8> sa{0, 6, 0x09, 0x05, 0x04, 0x03, 0x08, 0x07};
        push_ext(exts, kExtSigAlgs, sa);
    }
    if (!cfg_.alpn.empty()) {
        std::vector<std::uint8_t> av;
        push_u16(av, static_cast<std::uint16_t>(1 + cfg_.alpn.size()));
        av.push_back(static_cast<std::uint8_t>(cfg_.alpn.size()));
        av.insert(av.end(), cfg_.alpn.begin(), cfg_.alpn.end());
        push_ext(exts, kExtAlpn, av);
    }
    {
        std::vector<std::uint8_t> ks;
        if (share_group == kGroupX25519MlKem768) {
            push_u16(ks, static_cast<std::uint16_t>(4 + pqc::kMlKem768EkBytes + 32));
            push_u16(ks, kGroupX25519MlKem768);
            push_u16(ks, static_cast<std::uint16_t>(pqc::kMlKem768EkBytes + 32));
            ks.insert(ks.end(), mlkem_kp_.ek.begin(), mlkem_kp_.ek.end());
            ks.insert(ks.end(), x25519_pub_.begin(), x25519_pub_.end());
        } else if (share_group == kGroupMlKem768) {
            push_u16(ks, static_cast<std::uint16_t>(4 + pqc::kMlKem768EkBytes));
            push_u16(ks, kGroupMlKem768);
            push_u16(ks, static_cast<std::uint16_t>(pqc::kMlKem768EkBytes));
            ks.insert(ks.end(), mlkem_kp_.ek.begin(), mlkem_kp_.ek.end());
        } else if (share_group == kGroupX25519) {
            push_u16(ks, static_cast<std::uint16_t>(4 + 32));
            push_u16(ks, kGroupX25519);
            push_u16(ks, 32);
            ks.insert(ks.end(), x25519_pub_.begin(), x25519_pub_.end());
        } else if (share_group == kGroupSecp256r1) {
            if (!has_p256_kp_) {
                p256_kp_ = crypto::p256_generate_keypair();
                has_p256_kp_ = true;
            }
            push_u16(ks, static_cast<std::uint16_t>(4 + 65));
            push_u16(ks, kGroupSecp256r1);
            push_u16(ks, 65);
            ks.insert(ks.end(), p256_kp_.uncompressed_public.begin(), p256_kp_.uncompressed_public.end());
        } else {
            push_u16(ks, 0); // Empty key_share to test HelloRetryRequest
        }
        push_ext(exts, kExtKeyShare, ks);
    }
    {
        auto tp = encode_transport_parameters(cfg_.local_transport_params);
        push_ext(exts, kExtQuicTp, tp);
    }

    // RFC 8446 §4.2.11 PSK resumption (psk_dhe_ke only; pre_shared_key MUST be last extension!)
    offered_psk_ = false;
    bool emit_psk = false;
    std::size_t psk_binder_len = 0;
    if (cfg_.resumption_ticket) {
        const auto& tkt = *cfg_.resumption_ticket;
        const std::size_t expected_hlen = (tkt.cipher == 0x1302u) ? 48u : ((tkt.cipher == 0x1301u) ? 32u : 0u);
        const std::int64_t elapsed_ms = std::max<std::int64_t>(0, steady_now_ms() - tkt.received_mono_ms);
        const bool cipher_ok = (tkt.cipher == 0x1302u) || (tkt.cipher == 0x1301u && !cfg_.pq_only);
        if (!tkt.ticket.empty() && tkt.ticket.size() <= 4096 && cipher_ok &&
            tkt.psk_len == expected_hlen && tkt.lifetime_s > 0 &&
            elapsed_ms < static_cast<std::int64_t>(tkt.lifetime_s) * 1000) {
            const std::array<std::uint8_t, 2> ke_modes{1u, kPskModeDheKe};
            push_ext(exts, kExtPskKeyExchangeModes, ke_modes);

            std::vector<std::uint8_t> psk_ext;
            const std::size_t id_entry_len = 2u + tkt.ticket.size() + 4u;
            const std::size_t binders_list_len = 1u + tkt.psk_len;
            psk_ext.reserve(2u + id_entry_len + 2u + binders_list_len);
            push_u16(psk_ext, static_cast<std::uint16_t>(id_entry_len));
            push_u16(psk_ext, static_cast<std::uint16_t>(tkt.ticket.size()));
            psk_ext.insert(psk_ext.end(), tkt.ticket.begin(), tkt.ticket.end());
            const std::uint32_t obf_age = static_cast<std::uint32_t>(elapsed_ms) + tkt.age_add;
            push_u32(psk_ext, obf_age);
            push_u16(psk_ext, static_cast<std::uint16_t>(binders_list_len));
            psk_ext.push_back(static_cast<std::uint8_t>(tkt.psk_len));
            psk_ext.insert(psk_ext.end(), tkt.psk_len, 0u);
            push_ext(exts, kExtPreSharedKey, psk_ext);

            emit_psk = true;
            psk_binder_len = tkt.psk_len;
        }
    }

    push_u16(body, static_cast<std::uint16_t>(exts.size()));
    body.insert(body.end(), exts.begin(), exts.end());
    auto full_ch = wrap_hs_msg(kHsClientHello, body);
    if (emit_psk) {
        const auto& tkt = *cfg_.resumption_ticket;
        const bool tkt_is_384 = (tkt.cipher == 0x1302u);
        const std::size_t hlen = psk_binder_len;
        const std::size_t binders_wire_len = 2u + 1u + hlen;
        const auto truncated_ch = std::span<const std::uint8_t>(full_ch).first(full_ch.size() - binders_wire_len);

        std::array<std::uint8_t, 48> zeros{}, empty_h{}, early_s{}, binder_key{}, fin_key{}, partial_th{}, binder{};
        transcript_.snapshot_with_extra(truncated_ch, std::span(partial_th).first(hlen), tkt_is_384);
        if (tkt_is_384) {
            const auto eh = crypto::Sha384::hash(std::span<const std::uint8_t>{});
            std::memcpy(empty_h.data(), eh.data(), 48);
            const auto es = crypto::hkdf_extract_sha384(std::span(zeros).first(48), std::span(tkt.psk).first(48));
            std::memcpy(early_s.data(), es.data(), 48);
            crypto::hkdf_expand_label_sha384(std::span<const std::uint8_t, 48>(early_s.data(), 48), "res binder", std::span(empty_h).first(48), std::span(binder_key).first(48));
            crypto::hkdf_expand_label_sha384(std::span<const std::uint8_t, 48>(binder_key.data(), 48), "finished", {}, std::span(fin_key).first(48));
            const auto b = crypto::hmac_sha384(std::span(fin_key).first(48), std::span(partial_th).first(48));
            std::memcpy(binder.data(), b.data(), 48);
        } else {
            const auto eh = crypto::Sha256::hash(std::span<const std::uint8_t>{});
            std::memcpy(empty_h.data(), eh.data(), 32);
            const auto es = crypto::hkdf_extract_sha256(std::span(zeros).first(32), std::span(tkt.psk).first(32));
            std::memcpy(early_s.data(), es.data(), 32);
            crypto::hkdf_expand_label_sha256(std::span<const std::uint8_t, 32>(early_s.data(), 32), "res binder", std::span(empty_h).first(32), std::span(binder_key).first(32));
            crypto::hkdf_expand_label_sha256(std::span<const std::uint8_t, 32>(binder_key.data(), 32), "finished", {}, std::span(fin_key).first(32));
            const auto b = crypto::hmac_sha256(std::span(fin_key).first(32), std::span(partial_th).first(32));
            std::memcpy(binder.data(), b.data(), 32);
        }
        std::memcpy(full_ch.data() + full_ch.size() - hlen, binder.data(), hlen);
        sec::secure_zero(early_s);
        sec::secure_zero(binder_key);
        sec::secure_zero(fin_key);
        offered_psk_ = true;
    }
    return full_ch;
}

bool Tls13QuicClient::start(TlsClientOutput& out) {
    transcript_.reset();
    auto ch = build_client_hello(cfg_.key_share_group);
    transcript_.update(ch);
    out.initial_crypto.insert(out.initial_crypto.end(), ch.begin(), ch.end());
    return true;
}

bool Tls13QuicClient::on_crypto_data(EncryptionLevel level, std::span<const std::uint8_t> data, TlsClientOutput& out) {
    if (data.empty()) return true;
    if (complete_) {
        if (level != EncryptionLevel::Application) return false;
        if (recv_buf_.size() + data.size() > 64 * 1024) return false;
        recv_buf_.insert(recv_buf_.end(), data.begin(), data.end());
        while (recv_buf_.size() >= 4) {
            const std::uint8_t mtype = recv_buf_[0];
            const std::size_t mlen = (std::size_t{recv_buf_[1]} << 16) | (std::size_t{recv_buf_[2]} << 8) | recv_buf_[3];
            if (mlen > 64 * 1024) return false;
            if (recv_buf_.size() < 4 + mlen) break;
            const auto body = std::span<const std::uint8_t>(recv_buf_.data() + 4, mlen);
            if (mtype == kHsNewSessionTicket && body.size() >= 13) {
                const std::uint32_t lifetime = read_u32_be(body.data());
                const std::uint32_t age_add = read_u32_be(body.data() + 4);
                const std::uint8_t nlen = body[8];
                std::size_t np = 9u + nlen;
                if (np + 2u <= body.size()) {
                    const auto nonce = body.subspan(9, nlen);
                    const std::uint16_t tlen = read_u16_be(body.data() + np);
                    np += 2u;
                    if (tlen > 0 && tlen <= 4096 && np + tlen + 2u <= body.size() &&
                        lifetime > 0 && lifetime <= 604800u) {
                        tls::Tls13SessionTicket tkt{};
                        tkt.ticket.assign(body.data() + np, body.data() + np + tlen);
                        tkt.psk_len = hash_len_;
                        hkdf_expand_label(std::span(resumption_master_secret_).first(hash_len_),
                                          "resumption", nonce, std::span(tkt.psk).first(hash_len_));
                        tkt.cipher = static_cast<std::uint16_t>(cipher_);
                        tkt.lifetime_s = lifetime;
                        tkt.age_add = age_add;
                        tkt.received_mono_ms = steady_now_ms();
                        tkt.alpn = negotiated_alpn_;
                        tkt.sni = cfg_.sni;
                        received_ticket_ = std::move(tkt);
                    }
                }
            }
            recv_buf_.erase(recv_buf_.begin(), recv_buf_.begin() + static_cast<std::ptrdiff_t>(4 + mlen));
        }
        return true;
    }
    recv_buf_.insert(recv_buf_.end(), data.begin(), data.end());

    while (recv_buf_.size() >= 4) {
        const std::uint8_t msg_type = recv_buf_[0];
        const std::size_t msg_len = (std::size_t{recv_buf_[1]} << 16) | (std::size_t{recv_buf_[2]} << 8) | recv_buf_[3];
        if (recv_buf_.size() < 4 + msg_len) break;

        std::vector<std::uint8_t> full(recv_buf_.begin(), recv_buf_.begin() + static_cast<std::ptrdiff_t>(4 + msg_len));
        recv_buf_.erase(recv_buf_.begin(), recv_buf_.begin() + static_cast<std::ptrdiff_t>(4 + msg_len));
        const auto body = std::span<const std::uint8_t>(full).subspan(4);

        if (!saw_server_hello_) {
            if (level != EncryptionLevel::Initial || msg_type != kHsServerHello || body.size() < 38) return false;
            const bool is_hrr = std::memcmp(body.data() + 2, kHrrRandom.data(), 32) == 0;
            const std::uint8_t sid_len = body[34];
            if (35 + sid_len + 5 > body.size()) return false;
            const std::uint16_t cs_raw = read_u16_be(body.data() + 35 + sid_len);
            if (cs_raw == 0x1301u) cipher_ = CipherSuite::Aes128GcmSha256;
            else if (cs_raw == 0x1302u) cipher_ = CipherSuite::Aes256GcmSha384;
            else return false;
            hash_len_ = cipher_hash_len(cipher_);

            std::size_t pos = 35 + sid_len + 3;
            const std::uint16_t elen_tot = read_u16_be(body.data() + pos);
            pos += 2;
            if (pos + elen_tot != body.size()) return false;
            const auto exts = body.subspan(pos, elen_tot);

            std::uint16_t srv_group = 0;
            std::span<const std::uint8_t> srv_pub{};
            bool server_selected_psk = false;
            std::size_t ep = 0;
            while (ep + 4 <= exts.size()) {
                const std::uint16_t et = read_u16_be(exts.data() + ep);
                const std::uint16_t el = read_u16_be(exts.data() + ep + 2);
                ep += 4;
                if (ep + el > exts.size()) return false;
                if (et == kExtKeyShare) {
                    if (is_hrr && el == 2) {
                        srv_group = read_u16_be(exts.data() + ep);
                    } else if (!is_hrr && el >= 4) {
                        srv_group = read_u16_be(exts.data() + ep);
                        const std::uint16_t klen = read_u16_be(exts.data() + ep + 2);
                        if (4 + klen != el) return false;
                        srv_pub = exts.subspan(ep + 4, klen);
                    }
                } else if (!is_hrr && et == kExtPreSharedKey && el == 2) {
                    if (!offered_psk_ || read_u16_be(exts.data() + ep) != 0u) return false;
                    server_selected_psk = true;
                }
                ep += el;
            }
            resumed_psk_ = server_selected_psk;
            if (resumed_psk_) {
                if (!cfg_.resumption_ticket || cfg_.resumption_ticket->cipher != static_cast<std::uint16_t>(cipher_) ||
                    cfg_.resumption_ticket->psk_len != hash_len_) return false;
            }

            if (is_hrr) {
                if (srv_group != kGroupX25519MlKem768 && srv_group != kGroupMlKem768 &&
                    srv_group != kGroupX25519 && srv_group != kGroupSecp256r1) return false;
                if (cfg_.pq_only && !tls::is_pq_group(srv_group)) return false;
                transcript_.replace_with_current_message_hash(cipher_ == CipherSuite::Aes256GcmSha384);
                transcript_.update(full);
                auto ch2 = build_client_hello(srv_group);
                transcript_.update(ch2);
                out.initial_crypto.insert(out.initial_crypto.end(), ch2.begin(), ch2.end());
                continue;
            }

            if (cfg_.pq_only && !tls::is_pq_group(srv_group)) return false;
            selected_group_ = srv_group;
            std::vector<std::uint8_t> shared;
            if (srv_group == kGroupX25519MlKem768 && srv_pub.size() == pqc::kMlKem768CtBytes + 32) {
                auto ct_span = std::span<const std::uint8_t, pqc::kMlKem768CtBytes>(srv_pub.data(), pqc::kMlKem768CtBytes);
                auto xpub_span = std::span<const std::uint8_t, 32>(srv_pub.data() + pqc::kMlKem768CtBytes, 32);
                auto kem_ss = pqc::ml_kem_768_decaps(mlkem_kp_.dk.cspan(), ct_span);
                auto xss = crypto::x25519_shared_secret(x25519_priv_, xpub_span);
                if (!kem_ss || !xss) return false;
                shared.resize(64);
                std::memcpy(shared.data(), kem_ss->data(), 32);
                std::memcpy(shared.data() + 32, xss->data(), 32);
            } else if (srv_group == kGroupMlKem768 && srv_pub.size() == pqc::kMlKem768CtBytes) {
                auto kem_ss = pqc::ml_kem_768_decaps(
                    mlkem_kp_.dk.cspan(),
                    std::span<const std::uint8_t, pqc::kMlKem768CtBytes>(srv_pub.data(), pqc::kMlKem768CtBytes));
                if (!kem_ss) return false;
                shared.assign(kem_ss->data(), kem_ss->data() + 32);
            } else if (srv_group == kGroupX25519 && srv_pub.size() == 32) {
                auto ss = crypto::x25519_shared_secret(x25519_priv_, std::span<const std::uint8_t, 32>(srv_pub.data(), 32));
                if (!ss) return false;
                shared.assign(ss->begin(), ss->end());
            } else if (srv_group == kGroupSecp256r1 && srv_pub.size() == 65) {
                auto ss = crypto::p256_ecdhe_shared_secret(p256_kp_.private_scalar, std::span<const std::uint8_t, 65>(srv_pub.data(), 65));
                if (!ss) return false;
                shared.assign(ss->begin(), ss->end());
            } else {
                return false;
            }

            transcript_.select_hash(cipher_ == CipherSuite::Aes256GcmSha384);
            transcript_.update(full);
            std::array<std::uint8_t, 48> zeros{}, empty_h{}, early{}, derived1{}, th_sh{};
            compute_empty_hash(std::span(empty_h).first(hash_len_));
            if (resumed_psk_) {
                hkdf_extract(std::span(zeros).first(hash_len_),
                             std::span(cfg_.resumption_ticket->psk).first(hash_len_),
                             std::span(early).first(hash_len_));
            } else {
                hkdf_extract(std::span(zeros).first(hash_len_), std::span(zeros).first(hash_len_), std::span(early).first(hash_len_));
            }
            hkdf_expand_label(std::span(early).first(hash_len_), "derived", std::span(empty_h).first(hash_len_), std::span(derived1).first(hash_len_));
            sec::secure_zero(early);
            hkdf_extract(std::span(derived1).first(hash_len_), shared, std::span(handshake_secret_).first(hash_len_));
            compute_transcript_hash(std::span(th_sh).first(hash_len_));
            hkdf_expand_label(std::span(handshake_secret_).first(hash_len_), "c hs traffic", std::span(th_sh).first(hash_len_), std::span(client_hs_secret_).first(hash_len_));
            hkdf_expand_label(std::span(handshake_secret_).first(hash_len_), "s hs traffic", std::span(th_sh).first(hash_len_), std::span(server_hs_secret_).first(hash_len_));

            PacketKeys chs{}, shs{};
            chs.init_from_secret(cipher_, std::span(client_hs_secret_).first(hash_len_));
            shs.init_from_secret(cipher_, std::span(server_hs_secret_).first(hash_len_));
            out.client_handshake_keys = chs;
            out.server_handshake_keys = shs;
            saw_server_hello_ = true;
            continue;
        }

        if (level != EncryptionLevel::Handshake) return false;
        if (!saw_ee_) {
            if (msg_type != kHsEncryptedExtensions || body.size() < 2) return false;
            const std::uint16_t elen_tot = read_u16_be(body.data());
            if (2 + elen_tot != body.size()) return false;
            const auto exts = body.subspan(2, elen_tot);
            std::size_t ep = 0;
            while (ep + 4 <= exts.size()) {
                const std::uint16_t et = read_u16_be(exts.data() + ep);
                const std::uint16_t el = read_u16_be(exts.data() + ep + 2);
                ep += 4;
                if (ep + el > exts.size()) return false;
                if (et == kExtAlpn && el >= 3) {
                    const std::uint8_t pl = exts[ep + 2];
                    if (3 + pl <= el) negotiated_alpn_.assign(reinterpret_cast<const char*>(exts.data() + ep + 3), pl);
                } else if (et == kExtQuicTp) {
                    if (!decode_transport_parameters(exts.subspan(ep, el), peer_tp_)) return false;
                }
                ep += el;
            }
            transcript_.update(full);
            saw_ee_ = true;
            if (resumed_psk_) {
                saw_cert_ = true;
                saw_cv_ = true;
            }
        } else if (!saw_cert_) {
            if (msg_type != kHsCertificate || body.size() < 4) return false;
            transcript_.update(full);
            saw_cert_ = true;
        } else if (!saw_cv_) {
            if (msg_type != kHsCertificateVerify || body.size() < 4) return false;
            transcript_.update(full);
            saw_cv_ = true;
        } else {
            if (msg_type != kHsFinished || body.size() != hash_len_) return false;
            std::array<std::uint8_t, 48> srv_fk{}, th_cv{}, exp_sf{};
            hkdf_expand_label(std::span(server_hs_secret_).first(hash_len_), "finished", {}, std::span(srv_fk).first(hash_len_));
            compute_transcript_hash(std::span(th_cv).first(hash_len_));
            hmac_hash(std::span(srv_fk).first(hash_len_), std::span(th_cv).first(hash_len_), std::span(exp_sf).first(hash_len_));
            if (!crypto::fixed_time_equals(std::span(exp_sf).first(hash_len_), body)) return false;

            transcript_.update(full);
            std::array<std::uint8_t, 48> th_sf{}, zeros{}, empty_h{}, derived2{}, master{}, c_app{}, s_app{}, cli_fk{}, cli_vd{};
            compute_transcript_hash(std::span(th_sf).first(hash_len_));
            compute_empty_hash(std::span(empty_h).first(hash_len_));
            hkdf_expand_label(std::span(handshake_secret_).first(hash_len_), "derived", std::span(empty_h).first(hash_len_), std::span(derived2).first(hash_len_));
            hkdf_extract(std::span(derived2).first(hash_len_), std::span(zeros).first(hash_len_), std::span(master).first(hash_len_));
            hkdf_expand_label(std::span(master).first(hash_len_), "c ap traffic", std::span(th_sf).first(hash_len_), std::span(c_app).first(hash_len_));
            hkdf_expand_label(std::span(master).first(hash_len_), "s ap traffic", std::span(th_sf).first(hash_len_), std::span(s_app).first(hash_len_));

            PacketKeys capp{}, sapp{};
            capp.init_from_secret(cipher_, std::span(c_app).first(hash_len_));
            sapp.init_from_secret(cipher_, std::span(s_app).first(hash_len_));
            out.client_app_keys = capp;
            out.server_app_keys = sapp;

            hkdf_expand_label(std::span(client_hs_secret_).first(hash_len_), "finished", {}, std::span(cli_fk).first(hash_len_));
            hmac_hash(std::span(cli_fk).first(hash_len_), std::span(th_sf).first(hash_len_), std::span(cli_vd).first(hash_len_));
            auto cf_msg = wrap_hs_msg(kHsFinished, std::span(cli_vd).first(hash_len_));
            out.handshake_crypto.insert(out.handshake_crypto.end(), cf_msg.begin(), cf_msg.end());
            // Derive resumption_master_secret for incoming NewSessionTicket on 1-RTT CRYPTO stream
            transcript_.update(cf_msg);
            std::array<std::uint8_t, 48> th_cf{};
            compute_transcript_hash(std::span(th_cf).first(hash_len_));
            hkdf_expand_label(std::span(master).first(hash_len_), "res master", std::span(th_cf).first(hash_len_),
                              std::span(resumption_master_secret_).first(hash_len_));
            sec::secure_zero(master);
            sec::secure_zero(c_app);
            sec::secure_zero(s_app);
            transcript_.wipe();
            out.handshake_complete = true;
            complete_ = true;
        }
    }
    return true;
}

} // namespace fsus::quic
