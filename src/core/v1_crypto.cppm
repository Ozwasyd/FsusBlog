export module fsus.v1_crypto;

import std;
import fsus.types;

export namespace fsus::v1_crypto {

// =============================================================================
// 1. Pure-Std Arbitrary-Precision Unsigned Integer (for TLS X.509 RSA Verification)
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
// 2. RFC 9106 Argon2id (Pure-Std BLAKE2b + Memory-Hard KDF / Recovery Key Verifier)
// =============================================================================
[[nodiscard]] std::vector<std::uint8_t> blake2b(
    std::span<const std::uint8_t> data,
    std::size_t out_len = 64,
    std::span<const std::uint8_t> key = {});

struct Argon2Params {
    std::uint32_t time_cost = 2;       // iterations t >= 1
    std::uint32_t memory_kib = 64;     // memory m in KiB (>= 8 * lanes)
    std::uint32_t parallelism = 1;     // lanes p >= 1
    std::uint32_t tag_len = 48;        // output bytes >= 4 (default 48B / 384-bit)
};

[[nodiscard]] std::vector<std::uint8_t> argon2id_hash(
    std::span<const std::uint8_t> password,
    std::span<const std::uint8_t> salt,
    const Argon2Params& params,
    std::span<const std::uint8_t> secret = {},
    std::span<const std::uint8_t> associated_data = {});

} // namespace fsus::v1_crypto
