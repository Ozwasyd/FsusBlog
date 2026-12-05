module;

#include <pthread.h>
#include <unistd.h>

module fsus.drbg;

import std;
import fsus.types;
import fsus.sys;
import fsus.secure_mem;
import fsus.crypto;

namespace fsus::drbg {

namespace {

std::atomic<std::uint64_t> g_fork_epoch{1};
std::atomic<std::uint64_t> g_thread_seq{1};
std::once_flag g_atfork_once;

void on_child_after_fork() noexcept {
    g_fork_epoch.fetch_add(1, std::memory_order_release);
}

void ensure_atfork_registered() noexcept {
    std::call_once(g_atfork_once, []() noexcept {
        (void)::pthread_atfork(nullptr, nullptr, &on_child_after_fork);
    });
}

void bcc_aes256_x3(
    const crypto::AesGcmContext& ctx,
    std::span<const std::uint8_t> s_data,
    std::span<std::uint8_t, 48> out_mac3) noexcept {
    // Run all 3 NIST SP 800-90A §10.3.3 BCC chains (IV = BE32(0), BE32(1), BE32(2)) in parallel!
    alignas(16) std::array<std::uint8_t, 48> chains{};
    write_u32_be(chains.data() + 0, 0u);
    write_u32_be(chains.data() + 16, 1u);
    write_u32_be(chains.data() + 32, 2u);
    ctx.encrypt_blocks_ecb(chains.data(), chains.data(), 3);
    for (std::size_t off = 0; off < s_data.size(); off += 16) {
        const std::uint8_t* blk = s_data.data() + off;
        for (std::size_t j = 0; j < 16; ++j) {
            const std::uint8_t b = blk[j];
            chains[0 + j] ^= b;
            chains[16 + j] ^= b;
            chains[32 + j] ^= b;
        }
        ctx.encrypt_blocks_ecb(chains.data(), chains.data(), 3);
    }
    std::memcpy(out_mac3.data(), chains.data(), 48);
    sec::secure_zero(chains);
}

} // namespace

void EntropyHealthTester::reset() noexcept {
    last_word_ = 0;
    rct_count_ = 0;
    rct_initialized_ = false;
    apt_anchor_ = 0;
    apt_seen_ = 0;
    apt_matches_ = 0;
}

bool EntropyHealthTester::check(std::span<const std::uint8_t> raw) noexcept {
    if (raw.empty()) return false;

    // 1. SP 800-90B Repetition Count Test (64-bit word granularity)
    const std::size_t words = raw.size() / 8;
    for (std::size_t i = 0; i < words; ++i) {
        std::uint64_t w = 0;
        std::memcpy(&w, raw.data() + i * 8, 8);
        if (!rct_initialized_) {
            last_word_ = w;
            rct_count_ = 1;
            rct_initialized_ = true;
        } else if (w == last_word_) {
            ++rct_count_;
            if (rct_count_ >= kRctWordCutoff) return false;
        } else {
            last_word_ = w;
            rct_count_ = 1;
        }
    }

    // 2. SP 800-90B Adaptive Proportion Test (512-byte sliding windows)
    for (std::uint8_t b : raw) {
        if (apt_seen_ == 0) {
            apt_anchor_ = b;
            apt_seen_ = 1;
            apt_matches_ = 1;
        } else {
            if (b == apt_anchor_) {
                ++apt_matches_;
                if (apt_matches_ >= kAptCutoff) return false;
            }
            ++apt_seen_;
            if (apt_seen_ >= kAptWindowBytes) {
                apt_seen_ = 0;
                apt_matches_ = 0;
            }
        }
    }
    return true;
}

void CtrDrbgAes256::block_cipher_df(
    std::span<const std::uint8_t> s1,
    std::span<const std::uint8_t> s2,
    std::span<const std::uint8_t> s3,
    std::span<std::uint8_t, SeedLen> out) noexcept {
    // Fixed NIST SP 800-90A §10.3.2 key K = 0x00..0x1F (32 bytes)
    static constexpr std::array<std::uint8_t, 32> kDfKey = {
        0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
        0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f,
        0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17,
        0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f,
    };
    static const crypto::AesGcmContext kDfCtx = []() noexcept {
        crypto::AesGcmContext c;
        c.init_aes256_ecb_only(kDfKey);
        return c;
    }();

    const std::size_t in_len = s1.size() + s2.size() + s3.size();
    // S = BE32(L) || BE32(N=48) || input || 0x80 || 0x00... (multiple of 16)
    const std::size_t unpadded = 8 + in_len + 1;
    const std::size_t s_len = ((unpadded + 15) / 16) * 16;

    // Stack fast path for all normal inputs <= 512 bytes (zero heap allocation!)
    std::array<std::uint8_t, 512> stack_buf{};
    std::vector<std::uint8_t> heap_buf;
    std::uint8_t* sp = stack_buf.data();
    if (s_len > stack_buf.size()) {
        heap_buf.resize(s_len, 0);
        sp = heap_buf.data();
    } else {
        std::memset(sp, 0, s_len);
    }

    write_u32_be(sp + 0, static_cast<std::uint32_t>(in_len));
    write_u32_be(sp + 4, static_cast<std::uint32_t>(SeedLen));
    std::size_t off = 8;
    if (!s1.empty()) { std::memcpy(sp + off, s1.data(), s1.size()); off += s1.size(); }
    if (!s2.empty()) { std::memcpy(sp + off, s2.data(), s2.size()); off += s2.size(); }
    if (!s3.empty()) { std::memcpy(sp + off, s3.data(), s3.size()); off += s3.size(); }
    sp[off] = 0x80u;

    sec::SecretBytes<SeedLen> temp{};
    bcc_aes256_x3(kDfCtx, std::span<const std::uint8_t>(sp, s_len), temp.span());

    sec::secure_zero(sp, s_len);

    crypto::AesGcmContext kprime;
    kprime.init_aes256_ecb_only(std::span<const std::uint8_t, 32>(temp.data(), 32));
    std::array<std::uint8_t, 16> x{};
    std::memcpy(x.data(), temp.data() + 32, 16);
    for (std::size_t i = 0; i < 3; ++i) {
        x = kprime.encrypt_block(x);
        std::memcpy(out.data() + i * 16, x.data(), 16);
    }
    sec::secure_zero(x);
    sec::secure_zero(&kprime, sizeof(kprime));
}

void CtrDrbgAes256::increment_v() noexcept {
    // Big-endian 128-bit increment mod 2^128
    for (int i = 15; i >= 0; --i) {
        std::uint8_t val = static_cast<std::uint8_t>(v_[static_cast<std::size_t>(i)] + 1u);
        v_[static_cast<std::size_t>(i)] = val;
        if (val != 0u) break;
    }
}

void CtrDrbgAes256::update(std::span<const std::uint8_t, SeedLen> provided_data) noexcept {
    sec::SecretBytes<SeedLen> temp{};
    aes_.generate_ctr_be128_blocks(v_.span(), temp.data(), 3);
    for (std::size_t i = 0; i < SeedLen; ++i) {
        temp[i] ^= provided_data[i];
    }
    std::memcpy(key_.data(), temp.data(), KeyLen);
    std::memcpy(v_.data(), temp.data() + KeyLen, BlockLen);
    aes_.init_aes256_ecb_only(key_.cspan());
}

void CtrDrbgAes256::wipe() noexcept {
    key_.wipe();
    v_.wipe();
    sec::secure_zero(&aes_, sizeof(aes_));
    reseed_counter_ = 0;
    fork_epoch_ = 0;
    initialized_ = false;
    is_os_backed_ = false;
    health_.reset();
}

void CtrDrbgAes256::instantiate_deterministic_kat(
    std::span<const std::uint8_t> entropy,
    std::span<const std::uint8_t> nonce,
    std::span<const std::uint8_t> personalization) noexcept {
    wipe();
    sec::SecretBytes<SeedLen> seed_material{};
    block_cipher_df(entropy, nonce, personalization, seed_material.span());
    aes_.init_aes256_ecb_only(key_.cspan()); // All-zero Key
    update(seed_material.cspan());
    reseed_counter_ = 1;
    initialized_ = true;
    is_os_backed_ = false;
}

void CtrDrbgAes256::reseed_deterministic_kat(
    std::span<const std::uint8_t> entropy,
    std::span<const std::uint8_t> additional_input) noexcept {
    sec::SecretBytes<SeedLen> seed_material{};
    block_cipher_df(entropy, additional_input, {}, seed_material.span());
    update(seed_material.cspan());
    reseed_counter_ = 1;
}

void CtrDrbgAes256::instantiate_from_os(std::span<const std::uint8_t> personalization) {
    ensure_atfork_registered();
    wipe();

    // Pull 48 bytes OS entropy + 16 bytes nonce = 64 bytes, validated via SP 800-90B RCT+APT
    sec::SecretBytes<64> raw{};
    sys::fill_entropy(raw.span());
    if (!health_.check(raw.cspan())) {
        throw std::runtime_error("SP 800-90B OS entropy health test failed during DRBG instantiation.");
    }

    // Domain-separated per-thread personalization suffix (pid + thread_seq + monotonic ns)
    std::array<std::uint8_t, 24> ctx{};
    write_u64_le(ctx.data() + 0, static_cast<std::uint64_t>(::getpid()));
    write_u64_le(ctx.data() + 8, g_thread_seq.fetch_add(1, std::memory_order_relaxed));
    write_u64_le(ctx.data() + 16, static_cast<std::uint64_t>(monotonic_ns()));

    sec::SecretBytes<SeedLen> seed_material{};
    if (personalization.empty()) {
        block_cipher_df(raw.cspan(), ctx, {}, seed_material.span());
    } else {
        block_cipher_df(raw.cspan(), personalization, ctx, seed_material.span());
    }

    aes_.init_aes256_ecb_only(key_.cspan());
    update(seed_material.cspan());
    reseed_counter_ = 1;
    fork_epoch_ = g_fork_epoch.load(std::memory_order_acquire);
    initialized_ = true;
    is_os_backed_ = true;
}

void CtrDrbgAes256::reseed_from_os(std::span<const std::uint8_t> additional_input) {
    sec::SecretBytes<48> raw{};
    sys::fill_entropy(raw.span());
    if (!health_.check(raw.cspan())) {
        throw std::runtime_error("SP 800-90B OS entropy health test failed during DRBG reseed.");
    }
    sec::SecretBytes<SeedLen> seed_material{};
    block_cipher_df(raw.cspan(), additional_input, {}, seed_material.span());
    update(seed_material.cspan());
    reseed_counter_ = 1;
    fork_epoch_ = g_fork_epoch.load(std::memory_order_acquire);
}

void CtrDrbgAes256::check_fork_and_reseed() {
    if (!initialized_) {
        instantiate_from_os();
        return;
    }
    if (!is_os_backed_) return;
    const std::uint64_t cur_epoch = g_fork_epoch.load(std::memory_order_acquire);
    if (cur_epoch != fork_epoch_ || reseed_counter_ >= ReseedInterval) [[unlikely]] {
        std::array<std::uint8_t, 16> fork_ctx{};
        write_u64_le(fork_ctx.data() + 0, static_cast<std::uint64_t>(::getpid()));
        write_u64_le(fork_ctx.data() + 8, cur_epoch);
        reseed_from_os(fork_ctx);
    }
}

void CtrDrbgAes256::generate_kat(std::span<std::uint8_t> out, std::span<const std::uint8_t> additional_input) noexcept {
    // HFT fused fast path: when additional_input is empty and out.size() <= 80 bytes (1..5 output blocks),
    // fuse output generation + 3-block forward-secrecy update into ONE single pipelined hardware AES burst!
    if (additional_input.empty() && out.size() <= 80) [[likely]] {
        const std::size_t out_blocks = (out.size() + 15) / 16;
        const std::size_t total_blocks = out_blocks + 3; // <= 8 blocks
        alignas(16) std::array<std::uint8_t, 8 * 16> burst{};
        aes_.generate_ctr_be128_blocks(v_.span(), burst.data(), total_blocks);
        if (!out.empty()) {
            std::memcpy(out.data(), burst.data(), out.size());
        }
        const std::size_t upd_off = out_blocks * 16;
        std::memcpy(key_.data(), burst.data() + upd_off, KeyLen);
        std::memcpy(v_.data(), burst.data() + upd_off + KeyLen, BlockLen);
        aes_.init_aes256_ecb_only(key_.cspan());
        sec::secure_zero(burst);
        ++reseed_counter_;
        return;
    }

    sec::SecretBytes<SeedLen> add_seed{};
    if (!additional_input.empty()) {
        block_cipher_df(additional_input, {}, {}, add_seed.span());
        update(add_seed.cspan());
    }

    const std::size_t full_blocks = out.size() / 16;
    if (full_blocks > 0) {
        aes_.generate_ctr_be128_blocks(v_.span(), out.data(), full_blocks);
    }
    const std::size_t rem_off = full_blocks * 16;
    if (rem_off < out.size()) {
        alignas(16) std::array<std::uint8_t, 16> tail{};
        aes_.generate_ctr_be128_blocks(v_.span(), tail.data(), 1);
        std::memcpy(out.data() + rem_off, tail.data(), out.size() - rem_off);
        sec::secure_zero(tail);
    }

    update(add_seed.cspan());
    ++reseed_counter_;
}

void CtrDrbgAes256::generate(std::span<std::uint8_t> out, std::span<const std::uint8_t> additional_input) {
    if (out.empty()) return;
    std::size_t off = 0;
    bool first = true;
    while (off < out.size()) {
        check_fork_and_reseed();
        const std::size_t chunk = std::min<std::size_t>(MaxBytesPerRequest, out.size() - off);
        generate_kat(out.subspan(off, chunk), first ? additional_input : std::span<const std::uint8_t>{});
        first = false;
        off += chunk;
    }
}

namespace {
thread_local CtrDrbgAes256 tl_drbg;
}

void fill_random(std::span<std::uint8_t> out) {
    tl_drbg.generate(out);
}

std::vector<std::uint8_t> random_bytes(std::size_t count) {
    std::vector<std::uint8_t> out(count);
    if (count > 0) tl_drbg.generate(out);
    return out;
}

void force_reseed_current_thread() {
    if (!tl_drbg.initialized()) {
        tl_drbg.instantiate_from_os();
    } else {
        tl_drbg.reseed_from_os();
    }
}

std::uint64_t current_fork_epoch() noexcept {
    return g_fork_epoch.load(std::memory_order_acquire);
}

} // namespace fsus::drbg
