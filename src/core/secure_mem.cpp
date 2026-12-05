module;

#define __STDC_WANT_LIB_EXT1__ 1
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <sys/mman.h>
#include <sys/resource.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/prctl.h>
#endif

module fsus.secure_mem;

import std;

namespace fsus::sec {

void secure_zero(void* ptr, std::size_t len) noexcept {
    if (ptr == nullptr || len == 0) return;
#if defined(__APPLE__)
    (void)::memset_s(ptr, len, 0, len);
#elif defined(__linux__) || defined(__FreeBSD__) || defined(__OpenBSD__)
    ::explicit_bzero(ptr, len);
#else
    volatile std::uint8_t* p = static_cast<volatile std::uint8_t*>(ptr);
    for (std::size_t i = 0; i < len; ++i) p[i] = 0;
#endif
#if defined(__clang__) || defined(__GNUC__)
    asm volatile("" : : "r"(ptr) : "memory");
#endif
}

namespace {
std::atomic<bool> g_memory_hardened{false};
std::once_flag g_harden_once;

[[nodiscard]] std::size_t page_size_bytes() noexcept {
    static const std::size_t ps = []() noexcept -> std::size_t {
        long v = ::sysconf(_SC_PAGESIZE);
        return (v > 0) ? static_cast<std::size_t>(v) : 4096uz;
    }();
    return ps;
}
} // namespace

void harden_process_memory() noexcept {
    std::call_once(g_harden_once, []() noexcept {
        if (const char* allow = ::getenv("FSUSBLOG_ALLOW_CORE_DUMP"); allow && allow[0] == '1' && allow[1] == '\0') {
            return;
        }
        bool ok = true;
        struct rlimit rl{};
        rl.rlim_cur = 0;
        rl.rlim_max = 0;
        if (::setrlimit(RLIMIT_CORE, &rl) != 0) {
            ok = false;
        }
#if defined(__linux__)
        if (::prctl(PR_SET_DUMPABLE, 0, 0, 0, 0) != 0) {
            ok = false;
        }
#endif
        g_memory_hardened.store(ok, std::memory_order_release);
    });
}

bool is_process_memory_hardened() noexcept {
    return g_memory_hardened.load(std::memory_order_acquire);
}

SecretBuffer::SecretBuffer(std::size_t len) {
    resize_and_wipe(len);
}

SecretBuffer::SecretBuffer(SecretBuffer&& other) noexcept
    : ptr_(other.ptr_), len_(other.len_), alloc_len_(other.alloc_len_), locked_(other.locked_) {
    other.ptr_ = nullptr;
    other.len_ = 0;
    other.alloc_len_ = 0;
    other.locked_ = false;
}

SecretBuffer& SecretBuffer::operator=(SecretBuffer&& other) noexcept {
    if (this != &other) {
        wipe_and_release();
        ptr_ = other.ptr_;
        len_ = other.len_;
        alloc_len_ = other.alloc_len_;
        locked_ = other.locked_;
        other.ptr_ = nullptr;
        other.len_ = 0;
        other.alloc_len_ = 0;
        other.locked_ = false;
    }
    return *this;
}

SecretBuffer::~SecretBuffer() noexcept {
    wipe_and_release();
}

SecretBuffer SecretBuffer::copy_from(std::span<const std::uint8_t> src) {
    SecretBuffer out(src.size());
    if (!src.empty()) {
        std::memcpy(out.data(), src.data(), src.size());
    }
    return out;
}

void SecretBuffer::resize_and_wipe(std::size_t new_len) {
    wipe_and_release();
    if (new_len == 0) return;

    const std::size_t ps = page_size_bytes();
    const std::size_t rounded = ((new_len + ps - 1) / ps) * ps;
    void* mem = ::mmap(nullptr, rounded, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED) {
        throw std::bad_alloc();
    }
    bool locked = (::mlock(mem, rounded) == 0);
#if defined(__linux__) && defined(MADV_DONTDUMP)
    (void)::madvise(mem, rounded, MADV_DONTDUMP);
#endif
#if defined(__APPLE__) && defined(MADV_ZERO_WIRED_PAGES)
    (void)::madvise(mem, rounded, MADV_ZERO_WIRED_PAGES);
#endif
    ptr_ = static_cast<std::uint8_t*>(mem);
    len_ = new_len;
    alloc_len_ = rounded;
    locked_ = locked;
}

void SecretBuffer::wipe_and_release() noexcept {
    if (ptr_ != nullptr && alloc_len_ > 0) {
        secure_zero(ptr_, alloc_len_);
        if (locked_) {
            (void)::munlock(ptr_, alloc_len_);
        }
        (void)::munmap(ptr_, alloc_len_);
    }
    ptr_ = nullptr;
    len_ = 0;
    alloc_len_ = 0;
    locked_ = false;
}

} // namespace fsus::sec
