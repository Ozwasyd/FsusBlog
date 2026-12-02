export module fsus.v1_crypto;

import std;
import fsus.types;

export namespace fsus::v1_crypto {

// =============================================================================
// 1. Pure-Std Arbitrary-Precision Unsigned Integer (for Blind RSA & BN254 Init)
// =============================================================================
struct BigUint {
    std::vector<std::uint64_t> limbs; // little-endian base 2^64, trimmed (no trailing zeros)

    BigUint() = default;
    explicit BigUint(std::uint64_t v) {
        if (v != 0) limbs.push_back(v);
    }

    [[nodiscard]] bool is_zero() const noexcept { return limbs.empty(); }
    [[nodiscard]] bool is_odd() const noexcept { return !limbs.empty() && (limbs[0] & 1ULL) != 0; }
    [[nodiscard]] std::size_t bit_length() const noexcept;
    [[nodiscard]] bool get_bit(std::size_t idx) const noexcept;
    void trim() noexcept;

    [[nodiscard]] static BigUint from_be_bytes(std::span<const std::uint8_t> bytes);
    [[nodiscard]] static std::optional<BigUint> from_hex(std::string_view hex);
    [[nodiscard]] static std::optional<BigUint> from_dec(std::string_view dec);
    [[nodiscard]] std::vector<std::uint8_t> to_be_bytes(std::size_t min_len = 0) const;
    [[nodiscard]] std::string to_hex() const;

    [[nodiscard]] static int cmp(const BigUint& a, const BigUint& b) noexcept;
    [[nodiscard]] static BigUint add(const BigUint& a, const BigUint& b);
    [[nodiscard]] static BigUint sub(const BigUint& a, const BigUint& b);
    [[nodiscard]] static BigUint mul(const BigUint& a, const BigUint& b);
    [[nodiscard]] static std::pair<BigUint, BigUint> divmod(const BigUint& a, const BigUint& b);
    [[nodiscard]] static BigUint mod(const BigUint& a, const BigUint& m);
    [[nodiscard]] static BigUint mod_mul(const BigUint& a, const BigUint& b, const BigUint& m);
    [[nodiscard]] static BigUint mod_pow(const BigUint& base, const BigUint& exp, const BigUint& m);
    [[nodiscard]] static BigUint gcd(const BigUint& a, const BigUint& b);
    [[nodiscard]] static std::optional<BigUint> mod_inv(const BigUint& a, const BigUint& m);

    [[nodiscard]] static bool is_probable_prime(const BigUint& n, int rounds = 20);
    [[nodiscard]] static BigUint random_bits(std::size_t bits);
    [[nodiscard]] static BigUint generate_prime(std::size_t bits);
};

// =============================================================================
// 2. RFC 9474 Blind RSA-PSS (SHA-256 + MGF1-SHA256)
// =============================================================================
struct BlindRsaPublicKey {
    BigUint n;
    BigUint e;
    std::size_t mod_bytes = 0;
};

struct BlindRsaKeyPair {
    BlindRsaPublicKey pub;
    BigUint d;
    // Optional CRT parameters populated by blind_rsa_generate_key (empty when loaded from (n, e, d)-only storage)
    BigUint p;
    BigUint q;
    BigUint dp;
    BigUint dq;
    BigUint qinv;
};

struct BlindState {
    std::vector<std::uint8_t> blinded_msg;
    BigUint inv_r;
    std::vector<std::uint8_t> prepared_msg;
};

[[nodiscard]] BlindRsaKeyPair blind_rsa_generate_key(std::size_t bits = 1024);
[[nodiscard]] std::optional<BlindState> blind_rsa_blind(
    const BlindRsaPublicKey& pub,
    std::span<const std::uint8_t> message,
    std::span<const std::uint8_t> salt = {});
[[nodiscard]] std::optional<std::vector<std::uint8_t>> blind_rsa_sign(
    const BlindRsaKeyPair& kp,
    std::span<const std::uint8_t> blinded_msg);
[[nodiscard]] std::optional<std::vector<std::uint8_t>> blind_rsa_finalize(
    const BlindRsaPublicKey& pub,
    const BlindState& state,
    std::span<const std::uint8_t> blind_sig);
[[nodiscard]] bool blind_rsa_verify(
    const BlindRsaPublicKey& pub,
    std::span<const std::uint8_t> message,
    std::span<const std::uint8_t> signature);

// =============================================================================
// 3. RFC 9106 Argon2id (Pure-Std BLAKE2b + Memory-Hard PoSpace / KDF)
// =============================================================================
[[nodiscard]] std::vector<std::uint8_t> blake2b(
    std::span<const std::uint8_t> data,
    std::size_t out_len = 64,
    std::span<const std::uint8_t> key = {});

struct Argon2Params {
    std::uint32_t time_cost = 2;       // iterations t >= 1
    std::uint32_t memory_kib = 64;     // memory m in KiB (>= 8 * lanes)
    std::uint32_t parallelism = 1;     // lanes p >= 1
    std::uint32_t tag_len = 32;        // output bytes >= 4
};

[[nodiscard]] std::vector<std::uint8_t> argon2id_hash(
    std::span<const std::uint8_t> password,
    std::span<const std::uint8_t> salt,
    const Argon2Params& params,
    std::span<const std::uint8_t> secret = {},
    std::span<const std::uint8_t> associated_data = {});

// =============================================================================
// 4. BN254 (alt_bn128) Optimal Ate Pairing & Groth16 Verifier (Pure-Std C++23)
// =============================================================================
struct Bn254Scalar {
    std::array<std::uint64_t, 4> limbs{}; // little-endian canonical mod r

    [[nodiscard]] static Bn254Scalar from_u64(std::uint64_t v) noexcept;
    [[nodiscard]] static std::optional<Bn254Scalar> from_be_bytes(std::span<const std::uint8_t> bytes);
    [[nodiscard]] static std::optional<Bn254Scalar> from_dec_or_hex(std::string_view s);
    [[nodiscard]] static Bn254Scalar hash_to_fr(std::span<const std::uint8_t> msg);
    [[nodiscard]] static Bn254Scalar add(const Bn254Scalar& a, const Bn254Scalar& b) noexcept;
    [[nodiscard]] static Bn254Scalar mul(const Bn254Scalar& a, const Bn254Scalar& b) noexcept;
    [[nodiscard]] std::string to_hex() const;
    bool operator==(const Bn254Scalar&) const noexcept = default;
};

struct Bn254G1 {
    std::array<std::uint64_t, 4> x{}; // standard (non-Montgomery) canonical mod p
    std::array<std::uint64_t, 4> y{};
    bool infinity = true;

    [[nodiscard]] static Bn254G1 generator() noexcept;
    [[nodiscard]] bool is_on_curve() const noexcept;
    [[nodiscard]] static Bn254G1 add(const Bn254G1& a, const Bn254G1& b) noexcept;
    [[nodiscard]] static Bn254G1 neg(const Bn254G1& a) noexcept;
    [[nodiscard]] static Bn254G1 mul(const Bn254G1& p, const Bn254Scalar& s) noexcept;
    bool operator==(const Bn254G1&) const noexcept = default;
};

struct Bn254Fp2Coord {
    std::array<std::uint64_t, 4> c0{}; // standard canonical mod p
    std::array<std::uint64_t, 4> c1{};
    bool operator==(const Bn254Fp2Coord&) const noexcept = default;
};

struct Bn254G2 {
    Bn254Fp2Coord x{};
    Bn254Fp2Coord y{};
    bool infinity = true;

    [[nodiscard]] static Bn254G2 generator() noexcept;
    [[nodiscard]] bool is_on_curve() const noexcept;
    [[nodiscard]] static Bn254G2 add(const Bn254G2& a, const Bn254G2& b) noexcept;
    [[nodiscard]] static Bn254G2 neg(const Bn254G2& a) noexcept;
    [[nodiscard]] static Bn254G2 mul(const Bn254G2& p, const Bn254Scalar& s) noexcept;
    bool operator==(const Bn254G2&) const noexcept = default;
};

struct Groth16VerifyingKey {
    Bn254G1 alpha_g1;
    Bn254G2 beta_g2;
    Bn254G2 gamma_g2;
    Bn254G2 delta_g2;
    std::vector<Bn254G1> ic; // length = num_public_inputs + 1
};

struct Groth16Proof {
    Bn254G1 a;
    Bn254G2 b;
    Bn254G1 c;
};

// Pairing check: returns true iff prod_i e(pairs[i].first, pairs[i].second) == 1 in GT
[[nodiscard]] bool bn254_pairing_check(std::span<const std::pair<Bn254G1, Bn254G2>> pairs);

// Groth16 verification over BN254: e(A, B) == e(alpha, beta) * e(vk_x, gamma) * e(C, delta)
[[nodiscard]] bool groth16_verify(
    const Groth16VerifyingKey& vk,
    const Groth16Proof& proof,
    std::span<const Bn254Scalar> public_inputs);

// Parses Groth16 VK & Proof from standard snarkjs JSON strings (decimal or 0x-hex coordinates)
[[nodiscard]] std::optional<Groth16VerifyingKey> parse_groth16_vk_json(std::string_view json_str);
[[nodiscard]] std::optional<Groth16Proof> parse_groth16_proof_json(std::string_view json_str);

} // namespace fsus::v1_crypto
