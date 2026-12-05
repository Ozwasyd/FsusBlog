export module fsus.keystore;

import std;
import fsus.types;
import fsus.secure_mem;
import fsus.crypto;
import fsus.pqc;
import fsus.pkcs11;

export namespace fsus::keystore {

// =============================================================================
// 1. Bank-Grade Master KEK Keyring (mlock'd SecretBuffer + Key Rotation + EnvelopeV3)
// =============================================================================
class MasterKeyring {
public:
    MasterKeyring() noexcept = default;
    ~MasterKeyring() noexcept { wipe(); }

    MasterKeyring(const MasterKeyring&) = delete;
    MasterKeyring& operator=(const MasterKeyring&) = delete;

    // Loads from environment variables:
    //   FSUSBLOG_MASTER_KEK_FILE (0600, raw 32B or 64-hex) OR FSUSBLOG_MASTER_KEK_HEX (64-hex)
    //   FSUSBLOG_MASTER_KEK_ID (default "kek-v1")
    //   FSUSBLOG_MASTER_KEK_PREV_HEX (comma-separated "id:hex" or raw 64-hex for zero-downtime rotation)
    void load_from_environment();

    void set_primary_kek(std::string_view kek_id, std::span<const std::uint8_t, 32> kek);
    void add_previous_kek(std::string_view kek_id, std::span<const std::uint8_t, 32> kek);
    void wipe() noexcept;

    [[nodiscard]] bool has_primary_kek() const noexcept { return !primary_id_.empty() && primary_kek_.size() == 32; }
    [[nodiscard]] std::string_view primary_kek_id() const noexcept { return primary_id_; }

    // Seal/Open using EnvelopeV3 (AES-256-GCM-SIV + per-record HKDF-SHA384 DEK)
    [[nodiscard]] std::vector<std::uint8_t> seal(
        std::span<const std::uint8_t> plaintext,
        std::span<const std::uint8_t> aad = {}) const;

    [[nodiscard]] std::optional<std::vector<std::uint8_t>> open(
        std::span<const std::uint8_t> envelope,
        std::span<const std::uint8_t> aad = {}) const;

    // Persistent domain-separated 48-byte (384-bit) key derivation via HKDF-SHA384
    [[nodiscard]] sec::SecretBytes<48> derive_subkey_48(std::string_view domain) const;

    // Re-wrap an older envelope under the current primary KEK (for CLI key rotation)
    [[nodiscard]] std::optional<std::vector<std::uint8_t>> rewrap(
        std::span<const std::uint8_t> old_envelope,
        std::span<const std::uint8_t> aad = {}) const;

private:
    struct KekSlot {
        std::string id;
        sec::SecretBuffer key;
    };
    std::string primary_id_;
    sec::SecretBuffer primary_kek_;
    std::vector<KekSlot> previous_keks_;
};

// =============================================================================
// 2. Unified Post-Quantum Signing Provider (Pre-Expanded Local ML-DSA-65 OR PKCS#11 v3.2 HSM)
// =============================================================================
class PqSigningProvider {
public:
    PqSigningProvider() noexcept = default;
    ~PqSigningProvider() noexcept { clear(); }

    PqSigningProvider(const PqSigningProvider&) = delete;
    PqSigningProvider& operator=(const PqSigningProvider&) = delete;

    // Initializes from local ML-DSA-65 key file (supports RFC 9881 PKCS#8 DER/PEM, raw 32B seed,
    // raw 4032B sk, OR EnvelopeV3-sealed key decrypted via keyring).
    void init_local_file(
        std::string_view key_id,
        const std::string& key_file_path,
        const MasterKeyring* keyring = nullptr);

    // Initializes directly from raw ML-DSA-65 key bytes (seed or PKCS#8 or EnvelopeV3).
    void init_local_bytes(
        std::string_view key_id,
        std::span<const std::uint8_t> raw_bytes,
        const MasterKeyring* keyring = nullptr);

    // Initializes via dynamic PKCS#11 v3.2 HSM (private key stays inside HSM!).
    void init_pkcs11(
        std::string_view key_id,
        const pkcs11::Pkcs11Config& cfg,
        std::optional<std::string_view> pin_override = std::nullopt);

    void clear() noexcept;

    [[nodiscard]] bool ready() const noexcept { return ready_; }
    [[nodiscard]] bool is_hsm_backed() const noexcept { return hsm_backed_; }
    [[nodiscard]] std::string_view key_id() const noexcept { return key_id_; }

    [[nodiscard]] const std::array<std::uint8_t, pqc::kMlDsa65PkBytes>& public_key() const noexcept { return pk_; }
    [[nodiscard]] const std::vector<std::uint8_t>& spki_der() const noexcept { return spki_der_; }
    [[nodiscard]] const std::array<std::uint8_t, 48>& spki_sha384() const noexcept { return spki_sha384_; }
    [[nodiscard]] const std::array<std::uint8_t, 32>& spki_sha256() const noexcept { return spki_sha256_; }

    // HFT sign (< 70 us local pre-expanded, or delegated to PKCS#11 HSM).
    // If verify_after_sign is true, re-verifies the generated signature against public_key() before returning!
    [[nodiscard]] std::array<std::uint8_t, pqc::kMlDsa65SigBytes> sign_ml_dsa_65(
        std::span<const std::uint8_t> msg,
        std::span<const std::uint8_t> ctx = {},
        bool verify_after_sign = false) const;

private:
    std::string key_id_;
    std::array<std::uint8_t, pqc::kMlDsa65PkBytes> pk_{};
    std::vector<std::uint8_t> spki_der_;
    std::array<std::uint8_t, 48> spki_sha384_{};
    std::array<std::uint8_t, 32> spki_sha256_{};

    pqc::MlDsa65SigningContext local_ctx_{};
    pqc::MlDsa65VerifyContext verify_ctx_{};
    std::unique_ptr<pkcs11::Pkcs11Client> hsm_client_;
    pkcs11::CK_OBJECT_HANDLE hsm_priv_handle_ = pkcs11::CK_INVALID_HANDLE;
    bool hsm_backed_ = false;
    bool ready_ = false;
};

// =============================================================================
// 3. Offline SLH-DSA-SHAKE-192s Key File Helpers (Raw 96B or EnvelopeV3 Sealed)
// =============================================================================
inline constexpr std::string_view kSlhDsaEnvelopeAad = "fsus:slh-dsa-192s-sk:v3";
inline constexpr std::string_view kMlDsaEnvelopeAad  = "fsus:ml-dsa-65-sk:v3";

[[nodiscard]] std::vector<std::uint8_t> serialize_slh_dsa_192s_key(
    const pqc::SlhDsa192sKeyPair& kp,
    const MasterKeyring* keyring = nullptr);

[[nodiscard]] std::optional<pqc::SlhDsa192sKeyPair> load_slh_dsa_192s_key(
    std::span<const std::uint8_t> raw,
    const MasterKeyring* keyring = nullptr);

// =============================================================================
// 4. Pinned ML-DSA-65 Public Key Trust Store (Appearance / Extensions / Plugins)
// =============================================================================
struct PinnedMlDsa65Key {
    std::string key_id;
    std::array<std::uint8_t, pqc::kMlDsa65PkBytes> pk{};
    std::array<std::uint8_t, 48> fingerprint_sha384{};
    std::shared_ptr<pqc::MlDsa65VerifyContext> vctx;
};

// Parses pinned keys from JSON array or comma-separated "keyId:base64url(pk_or_spki)" list.
[[nodiscard]] std::vector<PinnedMlDsa65Key> parse_pinned_mldsa65_keys(std::string_view spec);

// Verifies (msg, sig, ctx) strictly against the pinned trust store (fail-closed if trust store is empty!).
[[nodiscard]] bool verify_against_pinned_keys(
    std::span<const PinnedMlDsa65Key> trust_store,
    std::span<const std::uint8_t> msg,
    std::span<const std::uint8_t> sig,
    std::span<const std::uint8_t> ctx = {},
    std::string* matched_key_id = nullptr) noexcept;

} // namespace fsus::keystore
