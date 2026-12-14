export module fsus.quic.tls;

import std;
import fsus.types;
import fsus.secure_mem;
import fsus.crypto;
import fsus.pqc;
import fsus.tls;
import fsus.quic.wire;
import fsus.quic.crypto;

export namespace fsus::quic {

// RFC 8446 §6.2 TLS Alert Descriptions (mapped to QUIC 0x0100 + alert per RFC 9001 §4.8)
namespace tls_alert {
inline constexpr std::uint8_t UnexpectedMessage       = 10;
inline constexpr std::uint8_t BadRecordMac            = 20;
inline constexpr std::uint8_t HandshakeFailure        = 40;
inline constexpr std::uint8_t IllegalParameter        = 47;
inline constexpr std::uint8_t DecodeError             = 50;
inline constexpr std::uint8_t DecryptError            = 51;
inline constexpr std::uint8_t ProtocolVersion         = 70;
inline constexpr std::uint8_t InternalError           = 80;
inline constexpr std::uint8_t MissingExtension        = 109;
inline constexpr std::uint8_t UnsupportedExtension    = 110;
inline constexpr std::uint8_t NoApplicationProtocol   = 120;
} // namespace tls_alert

struct TlsHandshakeOutput {
    std::vector<std::uint8_t> initial_crypto;   // ServerHello / HelloRetryRequest
    std::vector<std::uint8_t> handshake_crypto; // EncryptedExtensions + [Certificate + CertificateVerify] + Finished
    std::vector<std::uint8_t> app_crypto;       // Post-handshake NewSessionTicket (1-RTT CRYPTO stream, zero 0-RTT)
    std::optional<PacketKeys> client_handshake_keys;
    std::optional<PacketKeys> server_handshake_keys;
    std::optional<PacketKeys> client_app_keys;
    std::optional<PacketKeys> server_app_keys;
    bool handshake_complete = false;
    bool sent_hello_retry_request = false;
};

struct TlsServerConfig {
    std::shared_ptr<const crypto::TlsIdentity> identity;
    std::string alpn = "h3";
    TransportParameters local_transport_params{};
    bool pq_only = false;
    bool defer_client_hello = false; // If true, stage complete ClientHello for off-reactor worker execution
    std::optional<tls::Tls13SessionTicket> resumption_ticket; // Optional stateless psk_dhe_ke ticket (zero 0-RTT)
};

// Pure C++23 RFC 8446 + RFC 9001 TLS 1.3 Server Handshake State Machine for QUIC.
class Tls13QuicServer {
public:
    static constexpr std::size_t MaxHandshakeBufferBytes = 64 * 1024;

    explicit Tls13QuicServer(TlsServerConfig cfg);
    ~Tls13QuicServer() noexcept;

    // Feed ordered bytes received from a QUIC CRYPTO stream at the given EncryptionLevel.
    // Returns false on protocol/crypto failure and sets quic_error_code().
    [[nodiscard]] bool on_crypto_data(EncryptionLevel level, std::span<const std::uint8_t> data, TlsHandshakeOutput& out);

    // When cfg.defer_client_hello is true, on_crypto_data() buffers a complete ClientHello
    // without running PQ/classical KEX or signing. Move this object to a worker thread and
    // call complete_staged_client_hello() to generate the ServerHello/Handshake flight.
    [[nodiscard]] bool has_staged_client_hello() const noexcept { return staged_ch_len_ > 0; }
    [[nodiscard]] bool complete_staged_client_hello(TlsHandshakeOutput& out);

    [[nodiscard]] bool is_complete() const noexcept { return state_ == State::Complete; }
    [[nodiscard]] bool is_failed() const noexcept { return state_ == State::Failed; }
    [[nodiscard]] bool resumed_psk() const noexcept { return resumed_psk_; }
    [[nodiscard]] std::uint64_t quic_error_code() const noexcept { return quic_error_; }
    [[nodiscard]] CipherSuite selected_cipher() const noexcept { return cipher_; }
    [[nodiscard]] std::uint16_t negotiated_group() const noexcept { return selected_group_; }
    [[nodiscard]] const std::string& client_sni() const noexcept { return client_sni_; }
    [[nodiscard]] const std::string& negotiated_alpn() const noexcept { return negotiated_alpn_; }
    [[nodiscard]] const TransportParameters& peer_transport_params() const noexcept { return peer_tp_; }
    [[nodiscard]] bool has_peer_transport_params() const noexcept { return has_peer_tp_; }

private:
    enum class State : std::uint8_t {
        ExpectClientHello = 0,
        ExpectClientHelloAfterHrr = 1,
        ExpectClientFinished = 2,
        Complete = 3,
        Failed = 4,
    };

    TlsServerConfig cfg_;
    State state_ = State::ExpectClientHello;
    CipherSuite cipher_ = CipherSuite::Aes256GcmSha384;
    std::uint16_t selected_group_ = 0;
    std::uint16_t hrr_group_ = 0;
    std::uint64_t quic_error_ = 0;
    std::string client_sni_;
    std::string negotiated_alpn_;
    TransportParameters peer_tp_{};
    bool has_peer_tp_ = false;
    bool resumed_psk_ = false;

    std::vector<std::uint8_t> recv_buf_;
    std::size_t staged_ch_len_ = 0;
    tls::TlsTranscriptHash transcript_{}; // Zero-alloc incremental SHA-256 / SHA-384 handshake transcript
    std::array<std::uint8_t, 48> client_hs_secret_{};
    std::array<std::uint8_t, 48> server_hs_secret_{};
    std::array<std::uint8_t, 48> master_secret_{};
    std::array<std::uint8_t, 48> th_server_finished_{};
    std::size_t hash_len_ = 32;

    bool fail_alert(std::uint8_t alert) noexcept;
    bool fail_quic(std::uint64_t err) noexcept;
    [[nodiscard]] bool handle_client_hello(std::span<const std::uint8_t> full_msg, std::span<const std::uint8_t> body, TlsHandshakeOutput& out);
    [[nodiscard]] bool handle_client_finished(std::span<const std::uint8_t> full_msg, std::span<const std::uint8_t> body, TlsHandshakeOutput& out);
    void compute_transcript_hash(std::span<std::uint8_t> out_digest) const noexcept;
    void compute_empty_hash(std::span<std::uint8_t> out_digest) const noexcept;
    void hkdf_extract(std::span<const std::uint8_t> salt, std::span<const std::uint8_t> ikm, std::span<std::uint8_t> out) const noexcept;
    void hkdf_expand_label(std::span<const std::uint8_t> secret, std::string_view label,
                           std::span<const std::uint8_t> context, std::span<std::uint8_t> out) const noexcept;
    void hmac_hash(std::span<const std::uint8_t> key, std::span<const std::uint8_t> msg, std::span<std::uint8_t> out) const noexcept;
};

// Lightweight RFC 8446 + RFC 9001 TLS 1.3 Client Handshake driver (used by self-tests & in-process QUIC client).
struct TlsClientConfig {
    std::string sni = "localhost";
    std::string alpn = "h3";
    CipherSuite preferred_cipher = CipherSuite::Aes256GcmSha384;
    std::uint16_t key_share_group = tls::kGroupX25519MlKem768; // 0x11EC=X25519MLKEM768, 0x0201=MLKEM768, 0x001D=x25519, 0x0017=P256, 0=HRR
    TransportParameters local_transport_params{};
    bool pq_only = false;
    std::optional<tls::Tls13SessionTicket> resumption_ticket; // Optional stateless psk_dhe_ke ticket (zero 0-RTT)
};

struct TlsClientOutput {
    std::vector<std::uint8_t> initial_crypto;   // ClientHello (and CH2 after HRR)
    std::vector<std::uint8_t> handshake_crypto; // Client Finished
    std::optional<PacketKeys> client_handshake_keys;
    std::optional<PacketKeys> server_handshake_keys;
    std::optional<PacketKeys> client_app_keys;
    std::optional<PacketKeys> server_app_keys;
    bool handshake_complete = false;
};

class Tls13QuicClient {
public:
    explicit Tls13QuicClient(TlsClientConfig cfg);
    ~Tls13QuicClient() noexcept;
    [[nodiscard]] bool start(TlsClientOutput& out);
    [[nodiscard]] bool on_crypto_data(EncryptionLevel level, std::span<const std::uint8_t> data, TlsClientOutput& out);
    [[nodiscard]] bool is_complete() const noexcept { return complete_; }
    [[nodiscard]] bool resumed_psk() const noexcept { return resumed_psk_; }
    [[nodiscard]] std::optional<tls::Tls13SessionTicket> take_received_ticket() noexcept {
        auto t = std::move(received_ticket_);
        received_ticket_.reset();
        return t;
    }
    [[nodiscard]] const TransportParameters& peer_transport_params() const noexcept { return peer_tp_; }
    [[nodiscard]] const std::string& negotiated_alpn() const noexcept { return negotiated_alpn_; }
    [[nodiscard]] CipherSuite negotiated_cipher() const noexcept { return cipher_; }
    [[nodiscard]] std::uint16_t negotiated_group() const noexcept { return selected_group_; }

private:
    TlsClientConfig cfg_;
    CipherSuite cipher_ = CipherSuite::Aes256GcmSha384;
    std::uint16_t selected_group_ = 0;
    std::size_t hash_len_ = 48;
    std::array<std::uint8_t, 32> x25519_priv_{};
    std::array<std::uint8_t, 32> x25519_pub_{};
    pqc::MlKem768KeyPair mlkem_kp_{};
    crypto::P256KeyPair p256_kp_{};
    bool has_p256_kp_ = false;
    tls::TlsTranscriptHash transcript_{};
    std::vector<std::uint8_t> recv_buf_;
    std::array<std::uint8_t, 48> handshake_secret_{};
    std::array<std::uint8_t, 48> client_hs_secret_{};
    std::array<std::uint8_t, 48> server_hs_secret_{};
    std::array<std::uint8_t, 48> resumption_master_secret_{};
    std::optional<tls::Tls13SessionTicket> received_ticket_;
    TransportParameters peer_tp_{};
    std::string negotiated_alpn_;
    bool saw_server_hello_ = false;
    bool offered_psk_ = false;
    bool resumed_psk_ = false;
    bool saw_ee_ = false;
    bool saw_cert_ = false;
    bool saw_cv_ = false;
    bool complete_ = false;

    std::vector<std::uint8_t> build_client_hello(std::uint16_t share_group);
    void compute_transcript_hash(std::span<std::uint8_t> out) const noexcept;
    void compute_empty_hash(std::span<std::uint8_t> out) const noexcept;
    void hkdf_extract(std::span<const std::uint8_t> salt, std::span<const std::uint8_t> ikm, std::span<std::uint8_t> out) const noexcept;
    void hkdf_expand_label(std::span<const std::uint8_t> secret, std::string_view label,
                           std::span<const std::uint8_t> context, std::span<std::uint8_t> out) const noexcept;
    void hmac_hash(std::span<const std::uint8_t> key, std::span<const std::uint8_t> msg, std::span<std::uint8_t> out) const noexcept;
};

} // namespace fsus::quic
