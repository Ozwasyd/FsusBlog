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
constexpr std::uint8_t kHsEncryptedExtensions = 8;
constexpr std::uint8_t kHsCertificate        = 11;
constexpr std::uint8_t kHsCertificateVerify  = 15;
constexpr std::uint8_t kHsFinished           = 20;
constexpr std::uint8_t kHsMessageHash        = 254;

constexpr std::uint16_t kExtServerName       = 0x0000;
constexpr std::uint16_t kExtSupportedGroups  = 0x000A;
constexpr std::uint16_t kExtSigAlgs          = 0x000D;
constexpr std::uint16_t kExtAlpn             = 0x0010;
constexpr std::uint16_t kExtSupportedVers    = 0x002B;
constexpr std::uint16_t kExtKeyShare         = 0x0033;
constexpr std::uint16_t kExtQuicTp           = 0x0039;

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

std::vector<std::uint8_t> make_cert_verify_input(std::span<const std::uint8_t> transcript_hash) {
    // RFC 8446 §4.4.3: 64 * 0x20 || "TLS 1.3, server CertificateVerify" || 0x00 || Transcript-Hash
    static constexpr std::string_view kContext = "TLS 1.3, server CertificateVerify";
    std::vector<std::uint8_t> out;
    out.reserve(64 + kContext.size() + 1 + transcript_hash.size());
    out.insert(out.end(), 64, 0x20u);
    out.insert(out.end(), kContext.begin(), kContext.end());
    out.push_back(0x00u);
    out.insert(out.end(), transcript_hash.begin(), transcript_hash.end());
    return out;
}

} // namespace

Tls13QuicServer::Tls13QuicServer(TlsServerConfig cfg) : cfg_(std::move(cfg)) {}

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
    if (cipher_ == CipherSuite::Aes256GcmSha384) {
        auto d = crypto::Sha384::hash(transcript_);
        std::memcpy(out_digest.data(), d.data(), 48);
    } else {
        auto d = crypto::Sha256::hash(transcript_);
        std::memcpy(out_digest.data(), d.data(), 32);
    }
}

void Tls13QuicServer::compute_empty_hash(std::span<std::uint8_t> out_digest) const noexcept {
    if (cipher_ == CipherSuite::Aes256GcmSha384) {
        auto d = crypto::Sha384::hash(std::span<const std::uint8_t>{});
        std::memcpy(out_digest.data(), d.data(), 48);
    } else {
        auto d = crypto::Sha256::hash(std::span<const std::uint8_t>{});
        std::memcpy(out_digest.data(), d.data(), 32);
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

        std::vector<std::uint8_t> full(recv_buf_.begin(), recv_buf_.begin() + static_cast<std::ptrdiff_t>(4 + msg_len));
        recv_buf_.erase(recv_buf_.begin(), recv_buf_.begin() + static_cast<std::ptrdiff_t>(4 + msg_len));
        const auto body = std::span<const std::uint8_t>(full).subspan(4);

        if (state_ == State::ExpectClientHello || state_ == State::ExpectClientHelloAfterHrr) {
            if (msg_type != kHsClientHello) return fail_alert(tls_alert::UnexpectedMessage);
            if (!recv_buf_.empty()) return fail_alert(tls_alert::UnexpectedMessage);
            if (!handle_client_hello(full, body, out)) return false;
        } else if (state_ == State::ExpectClientFinished) {
            if (msg_type != kHsFinished) return fail_alert(tls_alert::UnexpectedMessage);
            if (!handle_client_finished(body, out)) return false;
        } else {
            return fail_alert(tls_alert::UnexpectedMessage);
        }
    }
    return true;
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
        transcript_.assign(full_msg.begin(), full_msg.end());
        std::array<std::uint8_t, 48> ch1_hash{};
        compute_transcript_hash(std::span(ch1_hash).first(hash_len_));
        transcript_.clear();
        transcript_.push_back(kHsMessageHash);
        push_u24(transcript_, hash_len_);
        transcript_.insert(transcript_.end(), ch1_hash.begin(), ch1_hash.begin() + static_cast<std::ptrdiff_t>(hash_len_));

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
        transcript_.insert(transcript_.end(), hrr_msg.begin(), hrr_msg.end());
        out.initial_crypto.insert(out.initial_crypto.end(), hrr_msg.begin(), hrr_msg.end());
        out.sent_hello_retry_request = true;
        state_ = State::ExpectClientHelloAfterHrr;
        return true;
    }

    if (state_ == State::ExpectClientHelloAfterHrr && selected_group != hrr_group_) {
        return fail_alert(tls_alert::IllegalParameter);
    }

    selected_group_ = selected_group;
    // Compute PQ / Hybrid / Classical shared secret
    std::vector<std::uint8_t> shared_secret;
    std::vector<std::uint8_t> server_key_share_pub;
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
        shared_secret.resize(64);
        std::memcpy(shared_secret.data(), kem_enc->ss.data(), 32);
        std::memcpy(shared_secret.data() + 32, xss->data(), 32);
        server_key_share_pub.resize(pqc::kMlKem768CtBytes + 32);
        std::memcpy(server_key_share_pub.data(), kem_enc->ct.data(), pqc::kMlKem768CtBytes);
        std::memcpy(server_key_share_pub.data() + pqc::kMlKem768CtBytes, pub.data(), 32);
    } else if (selected_group == kGroupMlKem768) {
        auto kem_enc = pqc::ml_kem_768_encaps(*peer_mlkem_pub);
        if (!kem_enc) return fail_alert(tls_alert::IllegalParameter);
        shared_secret.assign(kem_enc->ss.data(), kem_enc->ss.data() + 32);
        server_key_share_pub.assign(kem_enc->ct.begin(), kem_enc->ct.end());
    } else if (selected_group == kGroupX25519) {
        sec::SecretBytes<32> priv{};
        drbg::fill_random(priv.span());
        auto pub = crypto::x25519_public_from_private(priv.cspan());
        auto ss = crypto::x25519_shared_secret(priv.cspan(), *peer_x25519_pub);
        if (!ss) return fail_alert(tls_alert::IllegalParameter);
        shared_secret.assign(ss->begin(), ss->end());
        server_key_share_pub.assign(pub.begin(), pub.end());
    } else {
        auto kp = crypto::p256_generate_keypair();
        auto ss = crypto::p256_ecdhe_shared_secret(kp.private_scalar, *peer_p256_pub);
        if (!ss) return fail_alert(tls_alert::IllegalParameter);
        shared_secret.assign(ss->begin(), ss->end());
        server_key_share_pub.assign(kp.uncompressed_public.begin(), kp.uncompressed_public.end());
    }

    // Append ClientHello to transcript
    transcript_.insert(transcript_.end(), full_msg.begin(), full_msg.end());

    // 1. Build ServerHello (Initial encryption level)
    std::vector<std::uint8_t> sh_body;
    push_u16(sh_body, 0x0303u);
    std::array<std::uint8_t, 32> srv_random{};
    crypto::fill_random(srv_random);
    // Avoid colliding with RFC 8446 §4.1.3 downgrade sentinels or HRR magic
    srv_random[24] ^= 0x01u;
    sh_body.insert(sh_body.end(), srv_random.begin(), srv_random.end());
    sh_body.push_back(static_cast<std::uint8_t>(legacy_session_id.size()));
    sh_body.insert(sh_body.end(), legacy_session_id.begin(), legacy_session_id.end());
    push_u16(sh_body, static_cast<std::uint16_t>(cipher_));
    sh_body.push_back(0x00u);

    std::vector<std::uint8_t> sh_exts;
    const std::array<std::uint8_t, 2> v13{0x03, 0x04};
    push_ext(sh_exts, kExtSupportedVers, v13);
    std::vector<std::uint8_t> ks_entry;
    push_u16(ks_entry, selected_group);
    push_u16(ks_entry, static_cast<std::uint16_t>(server_key_share_pub.size()));
    ks_entry.insert(ks_entry.end(), server_key_share_pub.begin(), server_key_share_pub.end());
    push_ext(sh_exts, kExtKeyShare, ks_entry);
    push_u16(sh_body, static_cast<std::uint16_t>(sh_exts.size()));
    sh_body.insert(sh_body.end(), sh_exts.begin(), sh_exts.end());

    auto sh_msg = wrap_hs_msg(kHsServerHello, sh_body);
    transcript_.insert(transcript_.end(), sh_msg.begin(), sh_msg.end());
    out.initial_crypto.insert(out.initial_crypto.end(), sh_msg.begin(), sh_msg.end());

    // 2. Derive Handshake Traffic Secrets (RFC 8446 §7.1)
    std::array<std::uint8_t, 48> zeros{};
    std::array<std::uint8_t, 48> empty_hash{};
    compute_empty_hash(std::span(empty_hash).first(hash_len_));

    std::array<std::uint8_t, 48> early_secret{};
    hkdf_extract(std::span(zeros).first(hash_len_), std::span(zeros).first(hash_len_), std::span(early_secret).first(hash_len_));

    std::array<std::uint8_t, 48> derived1{};
    hkdf_expand_label(std::span(early_secret).first(hash_len_), "derived", std::span(empty_hash).first(hash_len_),
                      std::span(derived1).first(hash_len_));

    std::array<std::uint8_t, 48> handshake_secret{};
    hkdf_extract(std::span(derived1).first(hash_len_), shared_secret, std::span(handshake_secret).first(hash_len_));

    std::array<std::uint8_t, 48> th_sh{};
    compute_transcript_hash(std::span(th_sh).first(hash_len_));

    hkdf_expand_label(std::span(handshake_secret).first(hash_len_), "c hs traffic", std::span(th_sh).first(hash_len_),
                      std::span(client_hs_secret_).first(hash_len_));
    hkdf_expand_label(std::span(handshake_secret).first(hash_len_), "s hs traffic", std::span(th_sh).first(hash_len_),
                      std::span(server_hs_secret_).first(hash_len_));

    PacketKeys chs_keys{}, shs_keys{};
    chs_keys.init_from_secret(cipher_, std::span(client_hs_secret_).first(hash_len_));
    shs_keys.init_from_secret(cipher_, std::span(server_hs_secret_).first(hash_len_));
    out.client_handshake_keys = chs_keys;
    out.server_handshake_keys = shs_keys;

    // 3. Build EncryptedExtensions (Handshake encryption level)
    std::vector<std::uint8_t> ee_exts;
    if (saw_sni) push_ext(ee_exts, kExtServerName, {});
    {
        std::vector<std::uint8_t> alpn_val;
        push_u16(alpn_val, static_cast<std::uint16_t>(1 + negotiated_alpn_.size()));
        alpn_val.push_back(static_cast<std::uint8_t>(negotiated_alpn_.size()));
        alpn_val.insert(alpn_val.end(), negotiated_alpn_.begin(), negotiated_alpn_.end());
        push_ext(ee_exts, kExtAlpn, alpn_val);
    }
    {
        const auto tp_bytes = encode_transport_parameters(cfg_.local_transport_params);
        push_ext(ee_exts, kExtQuicTp, tp_bytes);
    }
    std::vector<std::uint8_t> ee_body;
    push_u16(ee_body, static_cast<std::uint16_t>(ee_exts.size()));
    ee_body.insert(ee_body.end(), ee_exts.begin(), ee_exts.end());
    auto ee_msg = wrap_hs_msg(kHsEncryptedExtensions, ee_body);
    transcript_.insert(transcript_.end(), ee_msg.begin(), ee_msg.end());
    out.handshake_crypto.insert(out.handshake_crypto.end(), ee_msg.begin(), ee_msg.end());

    // 4. Build Certificate
    std::vector<std::uint8_t> cert_entries;
    for (const auto& der : cfg_.identity->cert_chain_der) {
        push_u24(cert_entries, der.size());
        cert_entries.insert(cert_entries.end(), der.begin(), der.end());
        push_u16(cert_entries, 0); // Empty per-certificate extensions
    }
    std::vector<std::uint8_t> cert_body;
    cert_body.push_back(0x00u); // Empty certificate_request_context
    push_u24(cert_body, cert_entries.size());
    cert_body.insert(cert_body.end(), cert_entries.begin(), cert_entries.end());
    auto cert_msg = wrap_hs_msg(kHsCertificate, cert_body);
    transcript_.insert(transcript_.end(), cert_msg.begin(), cert_msg.end());
    out.handshake_crypto.insert(out.handshake_crypto.end(), cert_msg.begin(), cert_msg.end());

    // 5. Build CertificateVerify (RFC 8446 §4.4.3 — supports ML-DSA-65, Ed25519, and ECDSA P-256)
    std::array<std::uint8_t, 48> th_cert{};
    compute_transcript_hash(std::span(th_cert).first(hash_len_));
    const auto cv_input = make_cert_verify_input(std::span(th_cert).first(hash_len_));
    std::uint16_t used_sig = required_sig;
    const auto sig_bytes = tls::sign_tls_cert_verify(*cfg_.identity, cv_input, used_sig);
    std::vector<std::uint8_t> cv_body;
    push_u16(cv_body, used_sig);
    push_u16(cv_body, static_cast<std::uint16_t>(sig_bytes.size()));
    cv_body.insert(cv_body.end(), sig_bytes.begin(), sig_bytes.end());
    auto cv_msg = wrap_hs_msg(kHsCertificateVerify, cv_body);
    transcript_.insert(transcript_.end(), cv_msg.begin(), cv_msg.end());
    out.handshake_crypto.insert(out.handshake_crypto.end(), cv_msg.begin(), cv_msg.end());

    // 6. Build Server Finished (RFC 8446 §4.4.4)
    std::array<std::uint8_t, 48> srv_fin_key{};
    hkdf_expand_label(std::span(server_hs_secret_).first(hash_len_), "finished", {}, std::span(srv_fin_key).first(hash_len_));
    std::array<std::uint8_t, 48> th_cv{};
    compute_transcript_hash(std::span(th_cv).first(hash_len_));
    std::array<std::uint8_t, 48> srv_verify_data{};
    hmac_hash(std::span(srv_fin_key).first(hash_len_), std::span(th_cv).first(hash_len_), std::span(srv_verify_data).first(hash_len_));

    auto sf_msg = wrap_hs_msg(kHsFinished, std::span(srv_verify_data).first(hash_len_));
    transcript_.insert(transcript_.end(), sf_msg.begin(), sf_msg.end());
    out.handshake_crypto.insert(out.handshake_crypto.end(), sf_msg.begin(), sf_msg.end());

    // 7. Derive Application (1-RTT) Traffic Secrets
    compute_transcript_hash(std::span(th_server_finished_).first(hash_len_));
    std::array<std::uint8_t, 48> derived2{};
    hkdf_expand_label(std::span(handshake_secret).first(hash_len_), "derived", std::span(empty_hash).first(hash_len_),
                      std::span(derived2).first(hash_len_));
    std::array<std::uint8_t, 48> master_secret{};
    hkdf_extract(std::span(derived2).first(hash_len_), std::span(zeros).first(hash_len_), std::span(master_secret).first(hash_len_));

    std::array<std::uint8_t, 48> c_app_sec{}, s_app_sec{};
    hkdf_expand_label(std::span(master_secret).first(hash_len_), "c ap traffic", std::span(th_server_finished_).first(hash_len_),
                      std::span(c_app_sec).first(hash_len_));
    hkdf_expand_label(std::span(master_secret).first(hash_len_), "s ap traffic", std::span(th_server_finished_).first(hash_len_),
                      std::span(s_app_sec).first(hash_len_));

    PacketKeys capp_keys{}, sapp_keys{};
    capp_keys.init_from_secret(cipher_, std::span(c_app_sec).first(hash_len_));
    sapp_keys.init_from_secret(cipher_, std::span(s_app_sec).first(hash_len_));
    out.client_app_keys = capp_keys;
    out.server_app_keys = sapp_keys;

    state_ = State::ExpectClientFinished;
    return true;
}

bool Tls13QuicServer::handle_client_finished(std::span<const std::uint8_t> body, TlsHandshakeOutput& out) {
    if (body.size() != hash_len_) return fail_alert(tls_alert::DecodeError);
    std::array<std::uint8_t, 48> cli_fin_key{};
    hkdf_expand_label(std::span(client_hs_secret_).first(hash_len_), "finished", {}, std::span(cli_fin_key).first(hash_len_));
    std::array<std::uint8_t, 48> expected{};
    hmac_hash(std::span(cli_fin_key).first(hash_len_), std::span(th_server_finished_).first(hash_len_),
              std::span(expected).first(hash_len_));
    if (!crypto::fixed_time_equals(std::span(expected).first(hash_len_), body)) {
        return fail_alert(tls_alert::DecryptError);
    }
    state_ = State::Complete;
    out.handshake_complete = true;
    // Free transcript buffer after handshake finishes
    std::vector<std::uint8_t>{}.swap(transcript_);
    return true;
}

// ============================================================================
// Lightweight TLS 1.3 QUIC Client (used by selftests & in-process verification)
// ============================================================================
Tls13QuicClient::Tls13QuicClient(TlsClientConfig cfg) : cfg_(std::move(cfg)) {
    drbg::fill_random(x25519_priv_);
    x25519_pub_ = crypto::x25519_public_from_private(x25519_priv_);
    mlkem_kp_ = pqc::ml_kem_768_keygen();
    p256_kp_ = crypto::p256_generate_keypair();
}

void Tls13QuicClient::compute_transcript_hash(std::span<std::uint8_t> out) const noexcept {
    if (cipher_ == CipherSuite::Aes256GcmSha384) {
        auto d = crypto::Sha384::hash(transcript_);
        std::memcpy(out.data(), d.data(), 48);
    } else {
        auto d = crypto::Sha256::hash(transcript_);
        std::memcpy(out.data(), d.data(), 32);
    }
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
    crypto::fill_random(rnd);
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
    push_u16(body, static_cast<std::uint16_t>(exts.size()));
    body.insert(body.end(), exts.begin(), exts.end());
    return wrap_hs_msg(kHsClientHello, body);
}

bool Tls13QuicClient::start(TlsClientOutput& out) {
    auto ch = build_client_hello(cfg_.key_share_group);
    transcript_.assign(ch.begin(), ch.end());
    out.initial_crypto.insert(out.initial_crypto.end(), ch.begin(), ch.end());
    return true;
}

bool Tls13QuicClient::on_crypto_data(EncryptionLevel level, std::span<const std::uint8_t> data, TlsClientOutput& out) {
    if (complete_ || data.empty()) return !data.empty() ? false : true;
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
                }
                ep += el;
            }

            if (is_hrr) {
                if (srv_group != kGroupX25519MlKem768 && srv_group != kGroupMlKem768 &&
                    srv_group != kGroupX25519 && srv_group != kGroupSecp256r1) return false;
                if (cfg_.pq_only && !tls::is_pq_group(srv_group)) return false;
                std::array<std::uint8_t, 48> ch1_h{};
                compute_transcript_hash(std::span(ch1_h).first(hash_len_));
                transcript_.clear();
                transcript_.push_back(kHsMessageHash);
                push_u24(transcript_, hash_len_);
                transcript_.insert(transcript_.end(), ch1_h.begin(), ch1_h.begin() + static_cast<std::ptrdiff_t>(hash_len_));
                transcript_.insert(transcript_.end(), full.begin(), full.end());
                auto ch2 = build_client_hello(srv_group);
                transcript_.insert(transcript_.end(), ch2.begin(), ch2.end());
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

            transcript_.insert(transcript_.end(), full.begin(), full.end());
            std::array<std::uint8_t, 48> zeros{}, empty_h{}, early{}, derived1{}, th_sh{};
            compute_empty_hash(std::span(empty_h).first(hash_len_));
            hkdf_extract(std::span(zeros).first(hash_len_), std::span(zeros).first(hash_len_), std::span(early).first(hash_len_));
            hkdf_expand_label(std::span(early).first(hash_len_), "derived", std::span(empty_h).first(hash_len_), std::span(derived1).first(hash_len_));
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
            transcript_.insert(transcript_.end(), full.begin(), full.end());
            saw_ee_ = true;
        } else if (!saw_cert_) {
            if (msg_type != kHsCertificate || body.size() < 4) return false;
            transcript_.insert(transcript_.end(), full.begin(), full.end());
            saw_cert_ = true;
        } else if (!saw_cv_) {
            if (msg_type != kHsCertificateVerify || body.size() < 4) return false;
            transcript_.insert(transcript_.end(), full.begin(), full.end());
            saw_cv_ = true;
        } else {
            if (msg_type != kHsFinished || body.size() != hash_len_) return false;
            std::array<std::uint8_t, 48> srv_fk{}, th_cv{}, exp_sf{};
            hkdf_expand_label(std::span(server_hs_secret_).first(hash_len_), "finished", {}, std::span(srv_fk).first(hash_len_));
            compute_transcript_hash(std::span(th_cv).first(hash_len_));
            hmac_hash(std::span(srv_fk).first(hash_len_), std::span(th_cv).first(hash_len_), std::span(exp_sf).first(hash_len_));
            if (!crypto::fixed_time_equals(std::span(exp_sf).first(hash_len_), body)) return false;

            transcript_.insert(transcript_.end(), full.begin(), full.end());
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
            out.handshake_complete = true;
            complete_ = true;
        }
    }
    return true;
}

} // namespace fsus::quic
