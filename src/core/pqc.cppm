export module fsus.pqc;

import std;
import fsus.types;
import fsus.secure_mem;
import fsus.crypto;

export namespace fsus::pqc {

// =============================================================================
// 1. FIPS 202: Keccak-f[1600], SHA3-256/384/512, SHAKE128/256 & 4-Way Batched XOF
// =============================================================================
void keccak_f1600(std::uint64_t state[25]) noexcept;
void keccak_f1600_x4(std::uint64_t state_x4[100]) noexcept; // interleaved [4*lane + idx]

class KeccakSponge {
public:
    explicit KeccakSponge(std::size_t rate_bytes, std::uint8_t domain_sep) noexcept;
    ~KeccakSponge() noexcept { wipe(); }

    void reset() noexcept;
    void wipe() noexcept;
    void absorb(std::span<const std::uint8_t> data) noexcept;
    void absorb(std::string_view text) noexcept {
        absorb(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()));
    }
    void finalize_absorb() noexcept;
    void squeeze(std::span<std::uint8_t> out) noexcept;
    void squeeze_blocks(std::uint8_t* out, std::size_t nblocks) noexcept;
    [[nodiscard]] std::size_t rate() const noexcept { return rate_; }

private:
    alignas(64) std::uint64_t state_[25]{};
    std::size_t rate_ = 168;
    std::size_t pos_ = 0;
    std::uint8_t domain_sep_ = 0x1Fu;
    bool finalized_ = false;
};

// 4-way batched SHAKE128 / SHAKE256 sponge (uses ARM64 2-way FEAT_SHA3 .S or x86_64 AVX2/AVX-512 .S)
class Shake4x {
public:
    explicit Shake4x(std::size_t rate_bytes) noexcept;
    ~Shake4x() noexcept { wipe(); }

    void wipe() noexcept;
    void absorb_once(
        std::span<const std::uint8_t> in0,
        std::span<const std::uint8_t> in1,
        std::span<const std::uint8_t> in2,
        std::span<const std::uint8_t> in3) noexcept;
    void squeeze_block(std::uint8_t* out0, std::uint8_t* out1, std::uint8_t* out2, std::uint8_t* out3) noexcept;
    void squeeze_bytes(std::span<std::uint8_t> out0, std::span<std::uint8_t> out1,
                       std::span<std::uint8_t> out2, std::span<std::uint8_t> out3) noexcept;

    // Zero-copy fixed-layout FIPS 205 SLH-DSA-192s 4-way SHAKE256 helpers (80B/104B -> 24B)
    static void shake256_x4_80_24(
        const std::uint8_t pk_seed[24],
        const std::uint8_t* a0, const std::uint8_t* a1, const std::uint8_t* a2, const std::uint8_t* a3,
        const std::uint8_t* m0, const std::uint8_t* m1, const std::uint8_t* m2, const std::uint8_t* m3,
        std::uint8_t* out0, std::uint8_t* out1, std::uint8_t* out2, std::uint8_t* out3) noexcept;
    static void shake256_x4_104_24(
        const std::uint8_t pk_seed[24],
        const std::uint8_t* a0, const std::uint8_t* a1, const std::uint8_t* a2, const std::uint8_t* a3,
        const std::uint8_t* l0, const std::uint8_t* l1, const std::uint8_t* l2, const std::uint8_t* l3,
        const std::uint8_t* r0, const std::uint8_t* r1, const std::uint8_t* r2, const std::uint8_t* r3,
        std::uint8_t* out0, std::uint8_t* out1, std::uint8_t* out2, std::uint8_t* out3) noexcept;

private:
    alignas(64) std::uint64_t state_x4_[100]{};
    std::size_t rate_ = 168;
};

[[nodiscard]] std::array<std::uint8_t, 32> sha3_256(std::span<const std::uint8_t> data) noexcept;
[[nodiscard]] std::array<std::uint8_t, 48> sha3_384(std::span<const std::uint8_t> data) noexcept;
[[nodiscard]] std::array<std::uint8_t, 64> sha3_512(std::span<const std::uint8_t> data) noexcept;
void shake128(std::span<const std::uint8_t> data, std::span<std::uint8_t> out) noexcept;
void shake256(std::span<const std::uint8_t> data, std::span<std::uint8_t> out) noexcept;
[[nodiscard]] std::array<std::uint8_t, 48> shake256_384(std::span<const std::uint8_t> data) noexcept;

// =============================================================================
// 2. RFC 8452 AES-256-GCM-SIV (Nonce-Misuse-Resistant AEAD) & Layered EnvelopeV3
// =============================================================================
class alignas(64) Aes256GcmSivContext {
public:
    Aes256GcmSivContext() noexcept = default;
    ~Aes256GcmSivContext() noexcept { wipe(); }

    Aes256GcmSivContext(const Aes256GcmSivContext&) = delete;
    Aes256GcmSivContext& operator=(const Aes256GcmSivContext&) = delete;

    void init(std::span<const std::uint8_t, 32> key) noexcept;
    void wipe() noexcept;
    [[nodiscard]] bool initialized() const noexcept { return initialized_; }

    // Zero-allocation seal: writes ciphertext (len == plaintext.size()) and 16-byte tag.
    void seal(
        std::span<const std::uint8_t, 12> nonce,
        std::span<const std::uint8_t> aad,
        std::span<const std::uint8_t> plaintext,
        std::uint8_t* dst_ciphertext,
        std::array<std::uint8_t, 16>& out_tag) const noexcept;

    // Zero-allocation open: returns false and securely zeroes dst_plaintext on tag failure.
    [[nodiscard]] bool open(
        std::span<const std::uint8_t, 12> nonce,
        std::span<const std::uint8_t> aad,
        std::span<const std::uint8_t> ciphertext,
        std::span<const std::uint8_t, 16> tag,
        std::uint8_t* dst_plaintext) const noexcept;

private:
    crypto::AesGcmContext kgen_aes_{};
    bool initialized_ = false;
};

// Layered Versioned Envelope V3:
//   [magic 'F','3' (2B) | ver=3 (1B) | alg=1(AES-256-GCM-SIV) (1B) | kek_id_len (1B) | kek_id |
//    salt (32B) | nonce (12B) | ciphertext | tag (16B)]
// Derives a unique per-record 256-bit DEK via HKDF-SHA384(KEK, salt, "fsus:envelope:v3:" || kek_id || aad).
[[nodiscard]] std::vector<std::uint8_t> envelope_v3_seal(
    std::string_view kek_id,
    std::span<const std::uint8_t, 32> kek,
    std::span<const std::uint8_t> plaintext,
    std::span<const std::uint8_t> aad = {});

[[nodiscard]] std::optional<std::vector<std::uint8_t>> envelope_v3_open(
    const std::function<std::optional<std::array<std::uint8_t, 32>>(std::string_view)>& kek_lookup,
    std::span<const std::uint8_t> envelope,
    std::span<const std::uint8_t> aad = {});

[[nodiscard]] std::optional<std::vector<std::uint8_t>> envelope_v3_open_single(
    std::string_view expected_kek_id,
    std::span<const std::uint8_t, 32> kek,
    std::span<const std::uint8_t> envelope,
    std::span<const std::uint8_t> aad = {});

[[nodiscard]] std::optional<std::string> envelope_v3_peek_kek_id(std::span<const std::uint8_t> envelope);

// =============================================================================
// 3. FIPS 203: ML-KEM-768 (NIST Level-3 Key Encapsulation Mechanism)
// =============================================================================
inline constexpr std::size_t kMlKem768EkBytes = 1184;
inline constexpr std::size_t kMlKem768DkBytes = 2400;
inline constexpr std::size_t kMlKem768CtBytes = 1088;
inline constexpr std::size_t kMlKem768SsBytes = 32;

struct MlKem768KeyPair {
    std::array<std::uint8_t, kMlKem768EkBytes> ek{};
    sec::SecretBytes<kMlKem768DkBytes> dk{};
};

struct MlKem768EncapsResult {
    std::array<std::uint8_t, kMlKem768CtBytes> ct{};
    sec::SecretBytes<kMlKem768SsBytes> ss{};
};

// FIPS 203 §7.2 encapsulation key modulus check (each 12-bit coeff < 3329)
[[nodiscard]] bool ml_kem_768_validate_ek(std::span<const std::uint8_t, kMlKem768EkBytes> ek) noexcept;

// Internal deterministic APIs (FIPS 203 Algorithms 16, 17, 18) for NIST ACVP KAT verification
[[nodiscard]] MlKem768KeyPair ml_kem_768_keygen_internal(
    std::span<const std::uint8_t, 32> d,
    std::span<const std::uint8_t, 32> z) noexcept;

[[nodiscard]] std::optional<MlKem768EncapsResult> ml_kem_768_encaps_internal(
    std::span<const std::uint8_t, kMlKem768EkBytes> ek,
    std::span<const std::uint8_t, 32> m) noexcept;

[[nodiscard]] bool ml_kem_768_decaps_internal(
    std::span<const std::uint8_t, kMlKem768DkBytes> dk,
    std::span<const std::uint8_t, kMlKem768CtBytes> ct,
    std::span<std::uint8_t, kMlKem768SsBytes> out_ss) noexcept;

// Production randomized APIs using per-thread SP 800-90A CTR_DRBG (+ PCT on keygen)
[[nodiscard]] MlKem768KeyPair ml_kem_768_keygen();
[[nodiscard]] std::optional<MlKem768EncapsResult> ml_kem_768_encaps(
    std::span<const std::uint8_t, kMlKem768EkBytes> ek);
[[nodiscard]] std::optional<sec::SecretBytes<kMlKem768SsBytes>> ml_kem_768_decaps(
    std::span<const std::uint8_t, kMlKem768DkBytes> dk,
    std::span<const std::uint8_t, kMlKem768CtBytes> ct) noexcept;

// =============================================================================
// 4. FIPS 204: ML-DSA-65 (NIST Level-3 Digital Signature Algorithm)
// =============================================================================
inline constexpr std::size_t kMlDsa65SeedBytes = 32;
inline constexpr std::size_t kMlDsa65PkBytes   = 1952;
inline constexpr std::size_t kMlDsa65SkBytes   = 4032;
inline constexpr std::size_t kMlDsa65SigBytes  = 3309;

struct MlDsa65KeyPair {
    std::array<std::uint8_t, kMlDsa65PkBytes> pk{};
    sec::SecretBytes<kMlDsa65SkBytes> sk{};
    sec::SecretBytes<kMlDsa65SeedBytes> seed{};
};

// HFT pre-expanded immutable ML-DSA-65 signing context:
// Caches expanded NTT(A_hat) [6x5x256], NTT(s1), NTT(s2), NTT(t0), K, tr in locked memory!
// Eliminates 30 SHAKE128 matrix expansions + 11 NTTs per signature.
class alignas(64) MlDsa65SigningContext {
public:
    MlDsa65SigningContext() noexcept = default;
    ~MlDsa65SigningContext() noexcept { wipe(); }

    MlDsa65SigningContext(const MlDsa65SigningContext&) = delete;
    MlDsa65SigningContext& operator=(const MlDsa65SigningContext&) = delete;

    [[nodiscard]] bool init_from_sk(std::span<const std::uint8_t, kMlDsa65SkBytes> sk) noexcept;
    [[nodiscard]] bool init_from_seed(std::span<const std::uint8_t, kMlDsa65SeedBytes> seed) noexcept;
    void wipe() noexcept;
    [[nodiscard]] bool initialized() const noexcept { return initialized_; }

    [[nodiscard]] bool sign_hedged(
        std::span<const std::uint8_t> msg,
        std::span<std::uint8_t, kMlDsa65SigBytes> out_sig,
        std::span<const std::uint8_t> ctx = {},
        bool verify_after_sign = false) const;

    [[nodiscard]] bool sign_internal(
        std::span<const std::uint8_t> msg,
        std::span<const std::uint8_t> ctx,
        std::span<const std::uint8_t, 32> rnd,
        std::span<std::uint8_t, kMlDsa65SigBytes> out_sig,
        bool external_domain_sep = true) const noexcept;

    [[nodiscard]] const std::array<std::uint8_t, kMlDsa65PkBytes>& public_key() const noexcept { return pk_; }

private:
    alignas(64) std::int32_t a_hat_[6][5][256]{};
    alignas(64) std::int32_t s1_hat_[5][256]{};
    alignas(64) std::int32_t s2_hat_[6][256]{};
    alignas(64) std::int32_t t0_hat_[6][256]{};
    alignas(64) std::int32_t t1_2d_hat_[6][256]{};
    sec::SecretBytes<32> K_{};
    std::array<std::uint8_t, 64> tr_{};
    std::array<std::uint8_t, kMlDsa65PkBytes> pk_{};
    bool initialized_ = false;
};

// HFT pre-expanded immutable ML-DSA-65 verification context:
// Caches NTT(A_hat) [6x5x256], NTT(t1 * 2^13), and tr = H(pk, 64).
class alignas(64) MlDsa65VerifyContext {
public:
    MlDsa65VerifyContext() noexcept = default;
    [[nodiscard]] bool init_from_pk(std::span<const std::uint8_t, kMlDsa65PkBytes> pk) noexcept;
    [[nodiscard]] bool initialized() const noexcept { return initialized_; }

    [[nodiscard]] bool verify(
        std::span<const std::uint8_t> msg,
        std::span<const std::uint8_t, kMlDsa65SigBytes> sig,
        std::span<const std::uint8_t> ctx = {},
        bool external_domain_sep = true) const noexcept;

private:
    alignas(64) std::int32_t a_hat_[6][5][256]{};
    alignas(64) std::int32_t t1_2d_hat_[6][256]{};
    std::array<std::uint8_t, 64> tr_{};
    bool initialized_ = false;
};

// Stateless FIPS 204 APIs
[[nodiscard]] MlDsa65KeyPair ml_dsa_65_keygen_internal(std::span<const std::uint8_t, 32> xi) noexcept;
[[nodiscard]] MlDsa65KeyPair ml_dsa_65_keygen(); // Randomized + Pair-Wise Consistency Test (PCT)

[[nodiscard]] std::array<std::uint8_t, kMlDsa65SigBytes> ml_dsa_65_sign(
    std::span<const std::uint8_t, kMlDsa65SkBytes> sk,
    std::span<const std::uint8_t> msg,
    std::span<const std::uint8_t> ctx = {},
    bool verify_after_sign = false);

[[nodiscard]] bool ml_dsa_65_sign_internal(
    std::span<const std::uint8_t, kMlDsa65SkBytes> sk,
    std::span<const std::uint8_t> msg,
    std::span<const std::uint8_t> ctx,
    std::span<const std::uint8_t, 32> rnd,
    std::span<std::uint8_t, kMlDsa65SigBytes> out_sig,
    bool external_domain_sep = true) noexcept;

[[nodiscard]] bool ml_dsa_65_verify(
    std::span<const std::uint8_t, kMlDsa65PkBytes> pk,
    std::span<const std::uint8_t> msg,
    std::span<const std::uint8_t, kMlDsa65SigBytes> sig,
    std::span<const std::uint8_t> ctx = {},
    bool external_domain_sep = true) noexcept;

// RFC 9881 ML-DSA-65 X.509 SPKI / PKCS#8 DER codecs (OID 2.16.840.1.101.3.4.3.18)
[[nodiscard]] std::vector<std::uint8_t> ml_dsa_65_encode_spki(std::span<const std::uint8_t, kMlDsa65PkBytes> pk);
[[nodiscard]] std::optional<std::array<std::uint8_t, kMlDsa65PkBytes>> ml_dsa_65_parse_spki(std::span<const std::uint8_t> spki_der);
[[nodiscard]] std::vector<std::uint8_t> ml_dsa_65_encode_pkcs8_seed(std::span<const std::uint8_t, 32> seed);
[[nodiscard]] std::optional<MlDsa65KeyPair> ml_dsa_65_parse_pkcs8(std::span<const std::uint8_t> pkcs8_or_pem);

// =============================================================================
// 5. FIPS 205: SLH-DSA-SHAKE-192s (Stateless Hash-Based Offline Root Anchor)
// =============================================================================
inline constexpr std::size_t kSlhDsa192sN        = 24;
inline constexpr std::size_t kSlhDsa192sPkBytes  = 48;
inline constexpr std::size_t kSlhDsa192sSkBytes  = 96;
inline constexpr std::size_t kSlhDsa192sSigBytes = 16224;

struct SlhDsa192sKeyPair {
    std::array<std::uint8_t, kSlhDsa192sPkBytes> pk{};
    sec::SecretBytes<kSlhDsa192sSkBytes> sk{};
};

[[nodiscard]] SlhDsa192sKeyPair slh_dsa_shake_192s_keygen_internal(
    std::span<const std::uint8_t, 24> sk_seed,
    std::span<const std::uint8_t, 24> sk_prf,
    std::span<const std::uint8_t, 24> pk_seed) noexcept;
[[nodiscard]] SlhDsa192sKeyPair slh_dsa_shake_192s_keygen(); // Randomized + PCT

[[nodiscard]] bool slh_dsa_shake_192s_sign_internal(
    std::span<const std::uint8_t, kSlhDsa192sSkBytes> sk,
    std::span<const std::uint8_t> msg,
    std::span<const std::uint8_t> ctx,
    std::span<const std::uint8_t, 24> opt_rand,
    std::span<std::uint8_t, kSlhDsa192sSigBytes> out_sig,
    bool external_domain_sep = true) noexcept;

[[nodiscard]] std::vector<std::uint8_t> slh_dsa_shake_192s_sign(
    std::span<const std::uint8_t, kSlhDsa192sSkBytes> sk,
    std::span<const std::uint8_t> msg,
    std::span<const std::uint8_t> ctx = {},
    bool verify_after_sign = true);

[[nodiscard]] bool slh_dsa_shake_192s_verify(
    std::span<const std::uint8_t, kSlhDsa192sPkBytes> pk,
    std::span<const std::uint8_t> msg,
    std::span<const std::uint8_t, kSlhDsa192sSigBytes> sig,
    std::span<const std::uint8_t> ctx = {},
    bool external_domain_sep = true) noexcept;

// =============================================================================
// 6. FIPS 140-3 Startup Power-On Self-Tests (POST / ACVP KAT)
// =============================================================================
struct PostReport {
    bool ok = false;
    bool sha384_ok = false;
    bool fips202_ok = false;
    bool aes256_gcm_siv_ok = false;
    bool ctr_drbg_ok = false;
    bool ml_kem_768_ok = false;
    bool ml_dsa_65_ok = false;
    bool slh_dsa_192s_ok = false;
    double elapsed_ms = 0.0;
    std::string error;
};

// Runs fail-closed FIPS 140-3 POST using official NIST ACVP / RFC 8452 / SP 800-90A vectors.
// Throws std::runtime_error on any failure!
PostReport run_power_on_self_tests(bool include_slh_sign = false);
[[nodiscard]] bool is_post_passed() noexcept;

} // namespace fsus::pqc
