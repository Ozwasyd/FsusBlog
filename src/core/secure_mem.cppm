export module fsus.secure_mem;

import std;

export namespace fsus::sec {

// Guaranteed non-elidable memory zeroization (explicit_bzero / memset_s + compiler barrier).
void secure_zero(void* ptr, std::size_t len) noexcept;

inline void secure_zero(std::span<std::uint8_t> buf) noexcept {
    if (!buf.empty()) secure_zero(buf.data(), buf.size());
}

// Harden current process against core dumps and memory disclosure (RLIMIT_CORE=0, PR_SET_DUMPABLE=0).
// Idempotent; skips only if FSUSBLOG_ALLOW_CORE_DUMP=1 is explicitly set.
void harden_process_memory() noexcept;
[[nodiscard]] bool is_process_memory_hardened() noexcept;

// Compiler optimization barriers preventing LLVM from turning constant-time bitmasks into branches.
[[nodiscard]] inline std::uint8_t ct_barrier_u8(std::uint8_t v) noexcept {
#if defined(__clang__) || defined(__GNUC__)
    asm volatile("" : "+r"(v));
#endif
    return v;
}

[[nodiscard]] inline std::uint16_t ct_barrier_u16(std::uint16_t v) noexcept {
#if defined(__clang__) || defined(__GNUC__)
    asm volatile("" : "+r"(v));
#endif
    return v;
}

[[nodiscard]] inline std::uint32_t ct_barrier_u32(std::uint32_t v) noexcept {
#if defined(__clang__) || defined(__GNUC__)
    asm volatile("" : "+r"(v));
#endif
    return v;
}

[[nodiscard]] inline std::uint64_t ct_barrier_u64(std::uint64_t v) noexcept {
#if defined(__clang__) || defined(__GNUC__)
    asm volatile("" : "+r"(v));
#endif
    return v;
}

// Constant-time masks: return 0xFFFFFFFFu when true, 0u when false.
[[nodiscard]] inline std::uint32_t ct_is_nonzero_u32(std::uint32_t x) noexcept {
    x = ct_barrier_u32(x);
    const std::uint32_t nz = (x | (0u - x)) >> 31;
    return 0u - ct_barrier_u32(nz);
}

[[nodiscard]] inline std::uint32_t ct_is_zero_u32(std::uint32_t x) noexcept {
    return ~ct_is_nonzero_u32(x);
}

[[nodiscard]] inline std::uint32_t ct_eq_u32(std::uint32_t a, std::uint32_t b) noexcept {
    return ct_is_zero_u32(a ^ b);
}

// Unsigned a < b -> 0xFFFFFFFFu else 0u.
[[nodiscard]] inline std::uint32_t ct_lt_u32(std::uint32_t a, std::uint32_t b) noexcept {
    a = ct_barrier_u32(a);
    b = ct_barrier_u32(b);
    const std::uint32_t lt = ((a ^ ((a ^ b) | ((a - b) ^ b))) >> 31);
    return 0u - ct_barrier_u32(lt);
}

[[nodiscard]] inline std::uint32_t ct_ge_u32(std::uint32_t a, std::uint32_t b) noexcept {
    return ~ct_lt_u32(a, b);
}

[[nodiscard]] inline std::uint32_t ct_le_u32(std::uint32_t a, std::uint32_t b) noexcept {
    return ~ct_lt_u32(b, a);
}

[[nodiscard]] inline std::uint8_t ct_select_u8(std::uint32_t mask, std::uint8_t if_true, std::uint8_t if_false) noexcept {
    const auto m = static_cast<std::uint8_t>(ct_barrier_u32(mask) & 0xFFu);
    return static_cast<std::uint8_t>((if_true & m) | (if_false & static_cast<std::uint8_t>(~m)));
}

[[nodiscard]] inline std::uint16_t ct_select_u16(std::uint32_t mask, std::uint16_t if_true, std::uint16_t if_false) noexcept {
    const auto m = static_cast<std::uint16_t>(ct_barrier_u32(mask) & 0xFFFFu);
    return static_cast<std::uint16_t>((if_true & m) | (if_false & static_cast<std::uint16_t>(~m)));
}

[[nodiscard]] inline std::uint32_t ct_select_u32(std::uint32_t mask, std::uint32_t if_true, std::uint32_t if_false) noexcept {
    const std::uint32_t m = ct_barrier_u32(mask);
    return (if_true & m) | (if_false & ~m);
}

[[nodiscard]] inline std::int32_t ct_select_i32(std::uint32_t mask, std::int32_t if_true, std::int32_t if_false) noexcept {
    return static_cast<std::int32_t>(ct_select_u32(mask, static_cast<std::uint32_t>(if_true), static_cast<std::uint32_t>(if_false)));
}

[[nodiscard]] inline std::uint64_t ct_select_u64(std::uint32_t mask, std::uint64_t if_true, std::uint64_t if_false) noexcept {
    const std::uint64_t m = static_cast<std::uint64_t>(static_cast<std::int64_t>(static_cast<std::int32_t>(ct_barrier_u32(mask))));
    return (if_true & m) | (if_false & ~m);
}

// If mask == 0xFFFFFFFFu, overwrites dst[0..len) with src[0..len); if mask == 0u, preserves dst.
inline void ct_cmov_bytes(std::uint8_t* dst, const std::uint8_t* src, std::size_t len, std::uint32_t mask) noexcept {
    const auto m = static_cast<std::uint8_t>(ct_barrier_u32(mask) & 0xFFu);
    for (std::size_t i = 0; i < len; ++i) {
        dst[i] ^= static_cast<std::uint8_t>(m & (dst[i] ^ src[i]));
    }
}

[[nodiscard]] inline bool ct_equal(std::span<const std::uint8_t> a, std::span<const std::uint8_t> b) noexcept {
    if (a.size() != b.size()) return false;
    std::uint32_t diff = 0;
    for (std::size_t i = 0; i < a.size(); ++i) {
        diff |= static_cast<std::uint32_t>(a[i] ^ b[i]);
    }
    return ct_is_zero_u32(diff) != 0u;
}

// Stack-resident RAII secret buffer with non-elidable destruction zeroization and explicit cloning.
template <std::size_t N>
class alignas(32) SecretBytes {
public:
    static constexpr std::size_t Size = N;

    SecretBytes() noexcept = default;
    explicit SecretBytes(std::span<const std::uint8_t, N> src) noexcept {
        std::memcpy(data_.data(), src.data(), N);
    }

    SecretBytes(const SecretBytes&) = delete;
    SecretBytes& operator=(const SecretBytes&) = delete;

    SecretBytes(SecretBytes&& other) noexcept {
        std::memcpy(data_.data(), other.data_.data(), N);
        other.wipe();
    }

    SecretBytes& operator=(SecretBytes&& other) noexcept {
        if (this != &other) {
            wipe();
            std::memcpy(data_.data(), other.data_.data(), N);
            other.wipe();
        }
        return *this;
    }

    ~SecretBytes() noexcept { wipe(); }

    [[nodiscard]] SecretBytes clone() const noexcept {
        SecretBytes out;
        std::memcpy(out.data_.data(), data_.data(), N);
        return out;
    }

    void wipe() noexcept { secure_zero(data_.data(), N); }

    [[nodiscard]] std::uint8_t* data() noexcept { return data_.data(); }
    [[nodiscard]] const std::uint8_t* data() const noexcept { return data_.data(); }
    [[nodiscard]] constexpr std::size_t size() const noexcept { return N; }
    [[nodiscard]] std::span<std::uint8_t, N> span() noexcept { return std::span<std::uint8_t, N>(data_); }
    [[nodiscard]] std::span<const std::uint8_t, N> cspan() const noexcept { return std::span<const std::uint8_t, N>(data_); }
    [[nodiscard]] std::uint8_t& operator[](std::size_t i) noexcept { return data_[i]; }
    [[nodiscard]] const std::uint8_t& operator[](std::size_t i) const noexcept { return data_[i]; }

    [[nodiscard]] bool operator==(const SecretBytes& other) const noexcept {
        return ct_equal(cspan(), other.cspan());
    }

private:
    std::array<std::uint8_t, N> data_{};
};

// Page-aligned mmap + mlock + MADV_DONTDUMP secret memory buffer for sensitive long-lived key material.
class SecretBuffer {
public:
    SecretBuffer() noexcept = default;
    explicit SecretBuffer(std::size_t len);

    SecretBuffer(const SecretBuffer&) = delete;
    SecretBuffer& operator=(const SecretBuffer&) = delete;

    SecretBuffer(SecretBuffer&& other) noexcept;
    SecretBuffer& operator=(SecretBuffer&& other) noexcept;
    ~SecretBuffer() noexcept;

    [[nodiscard]] static SecretBuffer copy_from(std::span<const std::uint8_t> src);
    void resize_and_wipe(std::size_t new_len);
    void wipe_and_release() noexcept;

    [[nodiscard]] std::uint8_t* data() noexcept { return ptr_; }
    [[nodiscard]] const std::uint8_t* data() const noexcept { return ptr_; }
    [[nodiscard]] std::size_t size() const noexcept { return len_; }
    [[nodiscard]] bool empty() const noexcept { return len_ == 0; }
    [[nodiscard]] bool is_locked() const noexcept { return locked_; }
    [[nodiscard]] std::span<std::uint8_t> span() noexcept { return {ptr_, len_}; }
    [[nodiscard]] std::span<const std::uint8_t> cspan() const noexcept { return {ptr_, len_}; }

private:
    std::uint8_t* ptr_ = nullptr;
    std::size_t len_ = 0;
    std::size_t alloc_len_ = 0;
    bool locked_ = false;
};

} // namespace fsus::sec
