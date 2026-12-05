export module fsus.drbg;

import std;
import fsus.secure_mem;
import fsus.crypto;

export namespace fsus::drbg {

// NIST SP 800-90B Continuous Entropy Health Tester (RCT + APT).
class EntropyHealthTester {
public:
    static constexpr std::size_t kAptWindowBytes = 512;
    static constexpr std::size_t kAptCutoff = 55; // Safe for H_min >= 4 bits/byte; P(FP) < 2^-40 for uniform bytes
    static constexpr std::size_t kRctWordCutoff = 3; // Identical 64-bit words in a row -> P(FP) = 2^-128

    // Feeds raw OS entropy bytes; returns false (fail-closed) on RCT or APT violation.
    [[nodiscard]] bool check(std::span<const std::uint8_t> raw) noexcept;
    void reset() noexcept;

private:
    std::uint64_t last_word_ = 0;
    std::size_t rct_count_ = 0;
    bool rct_initialized_ = false;

    std::uint8_t apt_anchor_ = 0;
    std::size_t apt_seen_ = 0;
    std::size_t apt_matches_ = 0;
};

// NIST SP 800-90A Rev.1 CTR_DRBG (AES-256 with Derivation Function, seedlen = 48 bytes).
// Zero-allocation hot path using pre-expanded hardware-accelerated AesGcmContext ECB.
class alignas(64) CtrDrbgAes256 {
public:
    static constexpr std::size_t KeyLen = 32;
    static constexpr std::size_t BlockLen = 16;
    static constexpr std::size_t SeedLen = 48;
    static constexpr std::uint64_t ReseedInterval = 1ULL << 20; // Conservative (SP 800-90A max is 2^48)
    static constexpr std::size_t MaxBytesPerRequest = 65536;    // SP 800-90A Table 3 limit (2^19 bits)

    CtrDrbgAes256() noexcept = default;
    ~CtrDrbgAes256() noexcept { wipe(); }

    CtrDrbgAes256(const CtrDrbgAes256&) = delete;
    CtrDrbgAes256& operator=(const CtrDrbgAes256&) = delete;

    // Instantiates from OS entropy + SP 800-90B health tests + optional personalization string.
    void instantiate_from_os(std::span<const std::uint8_t> personalization = {});

    // Deterministic instantiation for official NIST ACVP KAT verification only.
    void instantiate_deterministic_kat(
        std::span<const std::uint8_t> entropy,
        std::span<const std::uint8_t> nonce,
        std::span<const std::uint8_t> personalization = {}) noexcept;

    void reseed_deterministic_kat(
        std::span<const std::uint8_t> entropy,
        std::span<const std::uint8_t> additional_input = {}) noexcept;

    void reseed_from_os(std::span<const std::uint8_t> additional_input = {});

    // Generates arbitrary-length output (automatically chunks <= 64 KiB and reseeds on fork / interval).
    void generate(std::span<std::uint8_t> out, std::span<const std::uint8_t> additional_input = {});

    // Pure deterministic generate step for NIST ACVP KAT (does not pull OS entropy).
    void generate_kat(std::span<std::uint8_t> out, std::span<const std::uint8_t> additional_input = {}) noexcept;

    [[nodiscard]] bool initialized() const noexcept { return initialized_; }
    [[nodiscard]] std::uint64_t reseed_counter() const noexcept { return reseed_counter_; }
    void wipe() noexcept;

private:
    sec::SecretBytes<KeyLen> key_{};
    sec::SecretBytes<BlockLen> v_{};
    crypto::AesGcmContext aes_{};
    std::uint64_t reseed_counter_ = 0;
    std::uint64_t fork_epoch_ = 0;
    bool initialized_ = false;
    bool is_os_backed_ = false;
    EntropyHealthTester health_{};

    static void block_cipher_df(
        std::span<const std::uint8_t> s1,
        std::span<const std::uint8_t> s2,
        std::span<const std::uint8_t> s3,
        std::span<std::uint8_t, SeedLen> out) noexcept;
    void update(std::span<const std::uint8_t, SeedLen> provided_data) noexcept;
    void increment_v() noexcept;
    void check_fork_and_reseed();
};

// Per-thread lock-free SP 800-90A CTR_DRBG-AES256 backed by OS entropy & SP 800-90B health tests.
void fill_random(std::span<std::uint8_t> out);
[[nodiscard]] std::vector<std::uint8_t> random_bytes(std::size_t count);
void force_reseed_current_thread();
[[nodiscard]] std::uint64_t current_fork_epoch() noexcept;

} // namespace fsus::drbg
