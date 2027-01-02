module;
#if defined(__linux__)
#include <sys/socket.h>
#endif
#if defined(__aarch64__) || defined(__ARM_NEON)
#include <arm_neon.h>
#elif defined(__SSSE3__)
#include <tmmintrin.h>
#elif defined(__SSE2__)
#include <emmintrin.h>
#endif
#if defined(__x86_64__)
#include <immintrin.h>
#endif
module fsus.http;

import std;
import fsus.types;
import fsus.sys;
import fsus.crypto;
import fsus.secure_mem;
import fsus.drbg;
import fsus.tls;
import fsus.zip;
import fsus.aeds;
import fsus.pg;
import fsus.http.types;
import fsus.http.work;
import fsus.http2.hpack;
import fsus.http2.frames;
import fsus.http2.connection;
import fsus.http2.output;
import fsus.quic.wire;
import fsus.quic.tls;
import fsus.quic.connection;
import fsus.http3.connection;

namespace fsus::http {

namespace {

template <class Key>
class FlatCancelMap {
public:
    struct Entry {
        Key id;
        std::stop_source stop;
    };

    [[nodiscard]] std::size_t size() const noexcept { return entries_.size(); }
    [[nodiscard]] bool empty() const noexcept { return entries_.empty(); }

    std::pair<std::stop_source*, bool> try_emplace(Key id) {
        for (auto& e : entries_) {
            if (e.id == id) return {&e.stop, false};
        }
        entries_.push_back(Entry{id, std::stop_source{}});
        return {&entries_.back().stop, true};
    }

    void erase(Key id) noexcept {
        for (std::size_t i = 0; i < entries_.size(); ++i) {
            if (entries_[i].id == id) {
                if (i + 1 < entries_.size()) entries_[i] = std::move(entries_.back());
                entries_.pop_back();
                return;
            }
        }
    }

    void cancel_and_erase(Key id) noexcept {
        for (std::size_t i = 0; i < entries_.size(); ++i) {
            if (entries_[i].id == id) {
                entries_[i].stop.request_stop();
                if (i + 1 < entries_.size()) entries_[i] = std::move(entries_.back());
                entries_.pop_back();
                return;
            }
        }
    }

    void cancel_all() noexcept {
        for (auto& e : entries_) e.stop.request_stop();
        entries_.clear();
    }

private:
    std::vector<Entry> entries_;
};

template <class Value>
class FlatCidMap {
public:
    explicit FlatCidMap(std::size_t initial_cap = 128) {
        std::array<std::uint8_t, 8> seed;
        drbg::fill_random(seed);
        hash_cid.seed = std::bit_cast<std::uint64_t>(seed);
        rehash(std::max<std::size_t>(16, std::bit_ceil(initial_cap)));
    }

    [[nodiscard]] Value* find(const quic::ConnectionId& key) noexcept {
        if (slots_.empty()) return nullptr;
        std::size_t idx = hash_cid(key) & mask_;
        while (slots_[idx].occupied) {
            if (slots_[idx].key == key) return &slots_[idx].val;
            idx = (idx + 1u) & mask_;
        }
        return nullptr;
    }

    [[nodiscard]] bool contains(const quic::ConnectionId& key) const noexcept {
        if (slots_.empty()) return false;
        std::size_t idx = hash_cid(key) & mask_;
        while (slots_[idx].occupied) {
            if (slots_[idx].key == key) return true;
            idx = (idx + 1u) & mask_;
        }
        return false;
    }

    bool emplace(const quic::ConnectionId& key, Value val) {
        if ((count_ + 1u) * 10u >= slots_.size() * 7u) {
            rehash(slots_.size() * 2u);
        }
        std::size_t idx = hash_cid(key) & mask_;
        while (slots_[idx].occupied) {
            if (slots_[idx].key == key) return false;
            idx = (idx + 1u) & mask_;
        }
        slots_[idx].key = key;
        slots_[idx].val = std::move(val);
        slots_[idx].occupied = true;
        ++count_;
        return true;
    }

    void erase(const quic::ConnectionId& key) noexcept {
        if (slots_.empty()) return;
        std::size_t idx = hash_cid(key) & mask_;
        while (slots_[idx].occupied) {
            if (slots_[idx].key == key) {
                --count_;
                std::size_t hole = idx;
                std::size_t cur = (hole + 1u) & mask_;
                while (slots_[cur].occupied) {
                    const std::size_t ideal = hash_cid(slots_[cur].key) & mask_;
                    const std::size_t dist_cur = (cur - ideal) & mask_;
                    const std::size_t dist_hole = (cur - hole) & mask_;
                    if (dist_cur >= dist_hole) {
                        slots_[hole] = std::move(slots_[cur]);
                        hole = cur;
                    }
                    cur = (cur + 1u) & mask_;
                }
                slots_[hole].occupied = false;
                slots_[hole].val = Value{};
                return;
            }
            idx = (idx + 1u) & mask_;
        }
    }

    void clear() noexcept {
        for (auto& s : slots_) {
            if (s.occupied) {
                s.occupied = false;
                s.val = Value{};
            }
        }
        count_ = 0;
    }

private:
    struct Slot {
        quic::ConnectionId key{};
        bool occupied = false;
        Value val{};
    };

    quic::ConnectionIdHash hash_cid;

    void rehash(std::size_t new_cap) {
        std::vector<Slot> next(new_cap);
        const std::size_t new_mask = new_cap - 1u;
        for (auto& s : slots_) {
            if (!s.occupied) continue;
            std::size_t idx = hash_cid(s.key) & new_mask;
            while (next[idx].occupied) idx = (idx + 1u) & new_mask;
            next[idx] = std::move(s);
        }
        slots_ = std::move(next);
        mask_ = new_mask;
    }

    std::vector<Slot> slots_;
    std::size_t mask_ = 0;
    std::size_t count_ = 0;
};

[[nodiscard]] constexpr std::string_view status_reason(int code) noexcept {
    switch (code) {
        case 101: return "Switching Protocols";
        case 200: return "OK";
        case 201: return "Created";
        case 204: return "No Content";
        case 206: return "Partial Content";
        case 301: return "Moved Permanently";
        case 302: return "Found";
        case 304: return "Not Modified";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 409: return "Conflict";
        case 411: return "Length Required";
        case 412: return "Precondition Failed";
        case 413: return "Payload Too Large";
        case 415: return "Unsupported Media Type";
        case 422: return "Unprocessable Entity";
        case 423: return "Locked";
        case 425: return "Too Early";
        case 428: return "Precondition Required";
        case 429: return "Too Many Requests";
        case 500: return "Internal Server Error";
        case 503: return "Service Unavailable";
        default: return "Response";
    }
}

[[nodiscard]] constexpr std::string_view method_name(Method m) noexcept {
    switch (m) {
        case Method::Get: return "GET";
        case Method::Head: return "HEAD";
        case Method::Post: return "POST";
        case Method::Put: return "PUT";
        case Method::Delete: return "DELETE";
        case Method::Options: return "OPTIONS";
        default: return "OTHER";
    }
}

[[nodiscard]] bool is_binary_api_path(std::string_view path) noexcept {
    return path.starts_with("/api/binary/") || path.starts_with("/api/v2/") || path.ends_with(".aeds");
}

// Zero-syscall thread-local Xoshiro256** Trace ID generator (seeded ONCE per thread from OS CSPRNG; reuses buffer in-place!)
void fill_trace_id_in_place(std::string& out) {
    struct FastTracePrng {
        std::array<std::uint64_t, 4> s{};
        FastTracePrng() {
            std::array<std::uint8_t, 32> seed{};
            sys::fill_entropy(seed);
            std::memcpy(s.data(), seed.data(), 32);
            if ((s[0] | s[1] | s[2] | s[3]) == 0) s[0] = 0x9E3779B97F4A7C15ULL;
        }
        std::uint64_t next() noexcept {
            const std::uint64_t res = std::rotl(s[1] * 5ULL, 7) * 9ULL;
            const std::uint64_t t = s[1] << 17;
            s[2] ^= s[0];
            s[3] ^= s[1];
            s[1] ^= s[2];
            s[0] ^= s[3];
            s[2] ^= t;
            s[3] = std::rotl(s[3], 45);
            return res;
        }
    };
    thread_local FastTracePrng prng;
    alignas(16) std::uint64_t words[2] = {prng.next(), prng.next()};
    out.resize_and_overwrite(32, [&](char* dst, std::size_t) noexcept {
        to_lower_hex_into(
            dst,
            std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(words), 16));
        return 32;
    });
}

[[nodiscard]] std::string_view guess_static_mime(std::string_view rel_path) noexcept {
    if (rel_path.ends_with(".html")) return "text/html; charset=utf-8";
    if (rel_path.ends_with(".js") || rel_path.ends_with(".mjs")) return "text/javascript; charset=utf-8";
    if (rel_path.ends_with(".css")) return "text/css; charset=utf-8";
    if (rel_path.ends_with(".json") || rel_path.ends_with(".webmanifest")) return "application/json; charset=utf-8";
    if (rel_path.ends_with(".wasm")) return "application/wasm";
    if (rel_path.ends_with(".svg")) return "image/svg+xml";
    if (rel_path.ends_with(".png")) return "image/png";
    if (rel_path.ends_with(".jpg") || rel_path.ends_with(".jpeg")) return "image/jpeg";
    if (rel_path.ends_with(".webp")) return "image/webp";
    if (rel_path.ends_with(".ico")) return "image/x-icon";
    if (rel_path.ends_with(".woff2")) return "font/woff2";
    if (rel_path.ends_with(".woff")) return "font/woff";
    if (rel_path.ends_with(".txt")) return "text/plain; charset=utf-8";
    if (rel_path.ends_with(".xml")) return "application/xml; charset=utf-8";
    return "application/octet-stream";
}

struct TransparentStrHash {
    using is_transparent = void;
    [[nodiscard]] std::size_t operator()(std::string_view sv) const noexcept {
        constexpr std::uint64_t kMul = 0x9E3779B97F4A7C15ULL;
        std::uint64_t h = 0x517CC1B727220A95ULL ^ (sv.size() * kMul);
        const auto* p = reinterpret_cast<const std::uint8_t*>(sv.data());
        std::size_t n = sv.size();
        while (n >= 8) {
            h = std::rotl(h ^ read_u64_le(p), 27) * kMul;
            p += 8;
            n -= 8;
        }
        if (n >= 4) {
            h = std::rotl(h ^ read_u32_le(p), 23) * kMul;
            p += 4;
            n -= 4;
        }
        while (n > 0) {
            h = (h ^ static_cast<std::uint64_t>(*p++)) * kMul;
            --n;
        }
        h ^= h >> 33;
        h *= 0xFF51AFD7ED558CCDULL;
        h ^= h >> 33;
        return static_cast<std::size_t>(h);
    }
    [[nodiscard]] std::size_t operator()(const std::string& s) const noexcept {
        return (*this)(std::string_view(s));
    }
};

// Per-connection cached GCRA batch lease (eliminates IP hashing, TLS table scan & memcmp on keep-alive hits)
struct ConnGcraLease {
    std::uint64_t ip_hash = 0;
    std::int64_t expires_ns = 0;
    int remaining = 0;
    int rate = 0;
    std::uint8_t slot = 0xFF;
};

// =============================================================================
// Lock-Free 8-Way Set-Associative Atomic GCRA Per-IP Rate Limiter
// (16384 x 8 = 131,072 slots, ZERO mutexes, ZERO heap allocations per IP,
//  per-connection / 16-slot thread-local batch lease + 64-bit lock-free CAS TAT updates)
// =============================================================================
class ShardedGcraLimiter {
    static_assert(std::atomic<std::uint64_t>::is_always_lock_free, "64-bit lock-free atomics required");
    static_assert(std::atomic<std::int64_t>::is_always_lock_free, "64-bit lock-free atomics required");
public:
    static constexpr std::size_t NumBuckets = 16384;
    static constexpr std::size_t Ways = 8; // 16384 * 8 = 131,072 IP/policy slots

    ShardedGcraLimiter()
        : instance_id_(next_instance_id()),
          buckets_(std::make_unique<std::array<Bucket, NumBuckets>>()) {}

    [[nodiscard]] bool allow(std::string_view ip, std::size_t policy_slot, int rate_per_sec,
                             std::int64_t now_ns = 0, ConnGcraLease* conn_lease = nullptr) noexcept {
        if (rate_per_sec <= 0) return false;
        const std::size_t slot = std::min<std::size_t>(policy_slot, 3);
        if (now_ns <= 0) now_ns = monotonic_ns();

        // Ultra-fast per-connection lease hit: 2 compares + 1 decrement (0 hash, 0 TLS scan, 0 memcmp, 0 atomics!)
        if (conn_lease && conn_lease->remaining > 0 &&
            conn_lease->slot == static_cast<std::uint8_t>(slot) &&
            conn_lease->rate == rate_per_sec &&
            now_ns < conn_lease->expires_ns) [[likely]] {
            --conn_lease->remaining;
            return true;
        }

        const std::uint64_t hash = conn_lease
            ? conn_lease->ip_hash
            : static_cast<std::uint64_t>(TransparentStrHash{}(ip));

        const int max_batch = (rate_per_sec >= 128 && ip.size() <= 46)
            ? std::min<int>(32, std::max<int>(1, rate_per_sec / 32))
            : 1;

        struct LocalLease {
            std::uint64_t owner_id = 0;
            std::uint64_t hash = 0;
            std::size_t slot = 0;
            int rate = 0;
            int remaining = 0;
            std::int64_t expires_ns = 0;
            std::uint8_t ip_len = 0;
            char ip_buf[48]{};
        };
        static constexpr std::size_t kTlsSlots = 16;
        thread_local std::array<LocalLease, kTlsSlots> tls_cache{};
        thread_local std::size_t tls_evict_idx = 0;

        LocalLease* matched_tls = nullptr;
        bool hot_refill = false;
        int expired_unused = 0;
        if (conn_lease) {
            if (max_batch > 1 && conn_lease->slot == static_cast<std::uint8_t>(slot) &&
                conn_lease->rate == rate_per_sec) {
                hot_refill = (conn_lease->remaining == 0 && now_ns < conn_lease->expires_ns);
                expired_unused = conn_lease->remaining;
                conn_lease->remaining = 0;
            }
        } else if (max_batch > 1) {
            for (auto& le : tls_cache) {
                if (le.owner_id == instance_id_ && le.hash == hash && le.slot == slot &&
                    le.rate == rate_per_sec && le.ip_len == ip.size() &&
                    std::memcmp(le.ip_buf, ip.data(), ip.size()) == 0) {
                    if (le.remaining > 0 && now_ns < le.expires_ns) [[likely]] {
                        --le.remaining;
                        return true;
                    }
                    hot_refill = (le.remaining == 0 && now_ns < le.expires_ns);
                    expired_unused = le.remaining;
                    le.remaining = 0;
                    matched_tls = &le;
                    break;
                }
            }
        }

        const std::uint64_t key_mix = mix64(hash ^ (static_cast<std::uint64_t>(slot + 1) * 0xD6E8FEB86659FD93ULL));
        const std::size_t bucket_idx = static_cast<std::size_t>(key_mix & (NumBuckets - 1));
        const std::uint64_t tag = mix64(key_mix ^ (static_cast<std::uint64_t>(ip.size()) * 0xA0761D6478BD642FULL)) | 1ULL;

        Bucket& b = (*buckets_)[bucket_idx];
        const std::int64_t emission_ns = std::max<std::int64_t>(1LL, 1'000'000'000LL / static_cast<std::int64_t>(rate_per_sec));
        const std::int64_t burst_tokens = std::max<std::int64_t>(4, rate_per_sec);
        const std::int64_t burst_ns = emission_ns * burst_tokens;
        int granted = 1;

        for (unsigned attempt = 0; ; ++attempt) {
            if ((attempt & 15u) == 15u) std::this_thread::yield();

            std::size_t hit_way = Ways;
            std::size_t empty_way = Ways;
            std::size_t victim_way = 0;
            std::int64_t victim_tat = std::numeric_limits<std::int64_t>::max();
            std::uint64_t victim_tag = 0;

            for (std::size_t w = 0; w < Ways; ++w) {
                const std::uint64_t t = b.ways[w].tag.load(std::memory_order_acquire);
                if (t == tag) {
                    hit_way = w;
                    break;
                }
                if (t == 0) {
                    if (empty_way == Ways) empty_way = w;
                } else if (empty_way == Ways) {
                    const std::int64_t wt = b.ways[w].tat_ns.load(std::memory_order_relaxed);
                    if (wt < victim_tat) {
                        victim_tat = wt;
                        victim_way = w;
                        victim_tag = t;
                    }
                }
            }

            if (hit_way < Ways) {
                Slot& sl = b.ways[hit_way];
                std::int64_t cur_tat = sl.tat_ns.load(std::memory_order_acquire);
                bool ok = false;
                while (sl.tag.load(std::memory_order_acquire) == tag) {
                    std::int64_t adj_tat = cur_tat;
                    if (expired_unused > 0) {
                        adj_tat -= emission_ns * expired_unused;
                    }
                    const std::int64_t tat = std::max(now_ns, adj_tat);
                    if (tat - now_ns > burst_ns) {
                        return false;
                    }
                    granted = 1;
                    if (hot_refill && max_batch > 1) {
                        const std::int64_t headroom = burst_ns - (tat - now_ns);
                        const std::int64_t affordable = 1 + (headroom / emission_ns);
                        granted = static_cast<int>(std::min<std::int64_t>(max_batch, std::max<std::int64_t>(1, affordable / 4)));
                    }
                    const std::int64_t next_tat = tat + emission_ns * granted;
                    if (sl.tat_ns.compare_exchange_weak(
                            cur_tat, next_tat, std::memory_order_acq_rel, std::memory_order_acquire)) {
                        ok = true;
                        break;
                    }
                }
                if (ok) break;
                continue;
            }

            if (empty_way < Ways) {
                // Tags transition 0 -> non-zero monotonically, so racing inserts pick the same lowest empty_way.
                Slot& sl = b.ways[empty_way];
                std::uint64_t expected = 0;
                if (sl.tag.compare_exchange_strong(
                        expected, tag, std::memory_order_acq_rel, std::memory_order_acquire)) {
                    std::int64_t cur = sl.tat_ns.load(std::memory_order_acquire);
                    bool ok = false;
                    while (sl.tag.load(std::memory_order_acquire) == tag) {
                        const std::int64_t tat = std::max(now_ns, cur);
                        if (tat - now_ns > burst_ns) return false;
                        if (sl.tat_ns.compare_exchange_weak(
                                cur, tat + emission_ns, std::memory_order_acq_rel, std::memory_order_acquire)) {
                            granted = 1;
                            ok = true;
                            break;
                        }
                    }
                    if (ok) break;
                }
                continue;
            }

            // Bucket full: evict oldest (minimum TAT) way lock-free
            Slot& sl = b.ways[victim_way];
            std::uint64_t expected = victim_tag;
            if (expected != 0 && sl.tag.compare_exchange_strong(
                    expected, tag, std::memory_order_acq_rel, std::memory_order_acquire)) {
                sl.tat_ns.store(now_ns + emission_ns, std::memory_order_release);
                granted = 1;
                break;
            }
        }

        if (max_batch > 1) {
            if (conn_lease) {
                conn_lease->slot = static_cast<std::uint8_t>(slot);
                conn_lease->rate = rate_per_sec;
                conn_lease->remaining = granted - 1;
                conn_lease->expires_ns = now_ns + 10'000'000LL; // 10ms adaptive lease window
            } else {
                LocalLease& dst = matched_tls ? *matched_tls : tls_cache[(tls_evict_idx++) & (kTlsSlots - 1)];
                dst.owner_id = instance_id_;
                dst.hash = hash;
                dst.slot = slot;
                dst.rate = rate_per_sec;
                dst.remaining = granted - 1;
                dst.expires_ns = now_ns + 10'000'000LL; // 10ms adaptive lease window
                dst.ip_len = static_cast<std::uint8_t>(ip.size());
                std::memcpy(dst.ip_buf, ip.data(), ip.size());
            }
        }
        return true;
    }

private:
    static constexpr std::uint64_t mix64(std::uint64_t x) noexcept {
        x += 0x9E3779B97F4A7C15ULL;
        x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL;
        x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL;
        return x ^ (x >> 31);
    }

    static std::uint64_t next_instance_id() noexcept {
        static std::atomic<std::uint64_t> seq{1};
        return seq.fetch_add(1, std::memory_order_relaxed);
    }

    struct Slot {
        std::atomic<std::uint64_t> tag{0};
        std::atomic<std::int64_t> tat_ns{0};
    };

    struct alignas(kCacheLine) Bucket {
        std::array<Slot, Ways> ways{};
    };

    std::uint64_t instance_id_ = 0;
    std::unique_ptr<std::array<Bucket, NumBuckets>> buckets_;
};

// Coalesced single-cache-line (128B) server telemetry counters:
// - All 16 counters for a thread share ONE 128B cache line (32x smaller footprint than 16 StripedCounters).
// - Dedicated reactor threads use single-writer relaxed load+store (zero atomic LDADD/LOCK XADD on hot path).
// - Worker/external threads use atomic fetch_add on shared fallback stripes.
enum class ServerStat : std::size_t {
    Requests = 0,
    FastInline = 1,
    FastDeferred = 2,
    WorkerPool = 3,
    GzipServed = 4,
    RateLimited = 5,
    SlowClientsEvicted = 6,
    H2Connections = 7,
    H2Streams = 8,
    H2BdpGrows = 9,
    H2SettingsAdjustments = 10,
    H3Connections = 11,
    H3Streams = 12,
    H3PacketsIn = 13,
    H3PacketsOut = 14,
    H3BdpGrows = 15,
    Count = 16,
};

class ShardedServerStats {
public:
    static constexpr std::size_t kMaxDedicated = 32; // slots 0..30 TCP reactors, slot 31 H3 reactor
    static constexpr std::size_t kSharedStripes = 16;
    static constexpr std::size_t kTotalStripes = kMaxDedicated + kSharedStripes;

    struct alignas(kCacheLine) Stripe {
        std::array<std::atomic<std::uint64_t>, static_cast<std::size_t>(ServerStat::Count)> vals{};
    };
    static_assert(sizeof(Stripe) == kCacheLine, "All 16 server stats must fit in one 128B cache line");

    struct DedicatedScope {
        const ShardedServerStats* prev_owner = nullptr;
        std::size_t prev_slot = 0;
        bool active = false;

        DedicatedScope(const ShardedServerStats* owner, std::size_t slot) noexcept {
            if (slot < kMaxDedicated) {
                auto& b = tls_dedicated();
                prev_owner = b.owner;
                prev_slot = b.slot;
                b.owner = owner;
                b.slot = slot;
                active = true;
            }
        }
        ~DedicatedScope() noexcept {
            if (active) {
                auto& b = tls_dedicated();
                b.owner = prev_owner;
                b.slot = prev_slot;
            }
        }
        DedicatedScope(const DedicatedScope&) = delete;
        DedicatedScope& operator=(const DedicatedScope&) = delete;
    };

    void add(ServerStat f, std::uint64_t delta = 1) noexcept {
        const std::size_t fi = static_cast<std::size_t>(f);
        const auto& ded = tls_dedicated();
        if (ded.owner == this) [[likely]] {
            auto& cell = stripes_[ded.slot].vals[fi];
            cell.store(cell.load(std::memory_order_relaxed) + delta, std::memory_order_relaxed);
            return;
        }
        stripes_[kMaxDedicated + shared_stripe()].vals[fi].fetch_add(delta, std::memory_order_relaxed);
    }

    [[nodiscard]] std::uint64_t sum(ServerStat f) const noexcept {
        const std::size_t fi = static_cast<std::size_t>(f);
        std::uint64_t total = 0;
        for (const auto& s : stripes_) {
            total += s.vals[fi].load(std::memory_order_relaxed);
        }
        return total;
    }

private:
    struct DedicatedBinding {
        const ShardedServerStats* owner = nullptr;
        std::size_t slot = 0;
    };
    static DedicatedBinding& tls_dedicated() noexcept {
        thread_local DedicatedBinding b{};
        return b;
    }
    static std::size_t shared_stripe() noexcept {
        static std::atomic<std::size_t> next_id{0};
        thread_local const std::size_t id = next_id.fetch_add(1, std::memory_order_relaxed) & (kSharedStripes - 1);
        return id;
    }

    std::array<Stripe, kTotalStripes> stripes_{};
};

// Tracks whether the current reactor thread has attached StaticDistCache's DirWatcher fd
// to its EventPoller, enabling zero-syscall static asset cache freshness checks.
thread_local int tls_attached_dir_watcher_fd = -1;

struct AttachedDirWatcherScope {
    int prev = -1;
    explicit AttachedDirWatcherScope(int fd) noexcept : prev(tls_attached_dir_watcher_fd) {
        tls_attached_dir_watcher_fd = fd;
    }
    ~AttachedDirWatcherScope() noexcept { tls_attached_dir_watcher_fd = prev; }
    AttachedDirWatcherScope(const AttachedDirWatcherScope&) = delete;
    AttachedDirWatcherScope& operator=(const AttachedDirWatcherScope&) = delete;
};

} // namespace

struct HttpServer::Impl : std::enable_shared_from_this<Impl> {
    Router& router;
    RequestPipelineConfig cfg;
    ImmediateConcurrencyLimiter query_limiter;
    ImmediateConcurrencyLimiter command_limiter;
    ImmediateConcurrencyLimiter pdf_limiter;
    ShardedGcraLimiter gcra_limiter;

    ShardedServerStats server_stats;
    static constexpr int kMaxH3Connections = 4096;
    ImmediateConcurrencyLimiter h3_connection_limit{kMaxH3Connections};
    std::atomic<std::uint64_t> h3_udp_shards{0};
    alignas(kCacheLine) std::atomic<std::uint64_t> h3_forwarded_packets{0};
    alignas(kCacheLine) std::atomic<std::uint64_t> h3_forwarding_admission_drops{0};
    struct alignas(kCacheLine) StaticCacheCounters {
        std::atomic<std::uint64_t> reads{0};
        std::atomic<std::uint64_t> hashes{0};
        std::atomic<std::uint64_t> gzips{0};
        std::atomic<std::uint64_t> map_copies{0};
        std::atomic<std::uint64_t> rcu_publications{0};
        std::atomic<std::uint64_t> admission_rejections{0};
        std::atomic<std::uint64_t> coalesced_waits{0};
        std::atomic<std::uint64_t> stale_drops{0};
    };
    const std::shared_ptr<StaticCacheCounters> static_cache_counters = std::make_shared<StaticCacheCounters>();
    std::function<void()> cancel_static_cache;
    int static_dir_watcher_fd = -1;
    std::function<void()> sync_static_dir_watcher;
    alignas(kCacheLine) std::atomic<std::uint8_t> live_pressure{0};
    alignas(kCacheLine) std::atomic<std::int64_t> last_pressure_eval_ns{0};

    int listener_fd = -1;
    std::vector<int> extra_listener_fds;
    std::uint16_t local_port = 0;
    int udp_fd = -1;
    std::vector<int> extra_udp_fds;
    std::array<std::uint8_t, 16> h3_cid_route_key{};
    std::uint16_t local_h3_port = 0;
    std::string alt_svc_header;
    std::atomic<bool> internal_stop{false};
    std::mutex wake_mu;
    std::vector<std::function<void()>> wake_reactors;
    std::vector<std::jthread> workers;

    struct alignas(kCacheLine) BulkSendBudget {
        std::atomic<std::size_t> outstanding{0};

        bool try_charge(std::size_t bytes) noexcept {
            auto used = outstanding.load(std::memory_order_relaxed);
            do {
                // A single oversize export still works, but only when alone.
                if (!bulk_export_send_fits(used, bytes)) return false;
            } while (!outstanding.compare_exchange_weak(used, used + bytes, std::memory_order_relaxed));
            return true;
        }
    };
    struct BulkSendCharge {
        std::shared_ptr<BulkSendBudget> budget;
        std::shared_ptr<const void> previous_guard;
        std::size_t bytes = 0;
        ~BulkSendCharge() {
            if (bytes != 0) budget->outstanding.fetch_sub(bytes, std::memory_order_relaxed);
        }
    };
    const std::shared_ptr<BulkSendBudget> bulk_send_budget = std::make_shared<BulkSendBudget>();

    bool hold_bulk_send_budget(Response& response) {
        const auto bytes = response.owned_body.capacity();
        if (response.status != 200 || bytes == 0) return true;
        auto charge = std::make_shared<BulkSendCharge>();
        charge->budget = bulk_send_budget;
        if (!bulk_send_budget->try_charge(bytes)) return false;
        charge->bytes = bytes;
        response.materialize_lifetime_guard();
        charge->previous_guard = std::move(response.lifetime_guard);
        response.lifetime_guard = std::move(charge);
        return true;
    }

    struct ResumeGate {
        static constexpr std::uint64_t kClosedBit = 1ULL << 63;
        alignas(kCacheLine) std::atomic<std::uint64_t> state{0};

        struct Guard {
            std::atomic<std::uint64_t>* st = nullptr;
            Guard() noexcept = default;
            explicit Guard(std::atomic<std::uint64_t>* p) noexcept : st(p) {}
            ~Guard() noexcept {
                if (st) st->fetch_sub(1, std::memory_order_release);
            }
            Guard(const Guard&) = delete;
            Guard& operator=(const Guard&) = delete;
            Guard(Guard&& o) noexcept : st(std::exchange(o.st, nullptr)) {}
            explicit operator bool() const noexcept { return st != nullptr; }
        };

        [[nodiscard]] Guard try_enter() noexcept {
            std::uint64_t cur = state.load(std::memory_order_relaxed);
            for (;;) {
                if (cur & kClosedBit) return Guard{};
                if (state.compare_exchange_weak(cur, cur + 1, std::memory_order_acquire, std::memory_order_relaxed)) {
                    return Guard{&state};
                }
            }
        }

        void close_and_drain() noexcept {
            state.fetch_or(kClosedBit, std::memory_order_acq_rel);
            while ((state.load(std::memory_order_acquire) & ~kClosedBit) != 0) {
                std::this_thread::yield();
            }
        }
    };
    // Never reopen a previous listener's continuation gate. Parked callbacks
    // may outlive stop() and even a later bind_and_start() on the same server.
    std::shared_ptr<ResumeGate> resume_gate;

    // CPU-heavy cold renders never park threads that are needed by DB/disk work.
    work::Pool general_work{4096};
    work::Pool cold_work;
    work::BulkPool bulk_export_work;

    template<class F>
    bool post_task(WorkerLane lane, const std::stop_token& cancel, F&& task) {
        if (lane == WorkerLane::BulkExport) {
            return bulk_export_work.enqueue_inline(std::forward<F>(task), cancel);
        }
        auto& pool = lane == WorkerLane::ColdArticle ? cold_work : general_work;
        return pool.enqueue_inline(std::forward<F>(task));
    }

    static constexpr std::ptrdiff_t FileReadCap = 128;
    using FileSlots = std::counting_semaphore<FileReadCap>;
    struct ChargedFileRead : FileRead {
        explicit ChargedFileRead(FileSlots& slots) : slots(slots) {}
        ~ChargedFileRead() {
            if (charged_slots > 0) {
                this->bytes.reset();
                slots.release(charged_slots);
            }
        }

        [[nodiscard]] bool admit(std::size_t length) noexcept {
            constexpr std::size_t slot_bytes = 64 * 1024;
            const auto wanted = static_cast<std::ptrdiff_t>((length + slot_bytes - 1) / slot_bytes);
            while (charged_slots < wanted && slots.try_acquire()) {
                ++charged_slots;
            }
            if (charged_slots == 0) return false;
            this->length = std::min(length, static_cast<std::size_t>(charged_slots) * slot_bytes);
            return true;
        }

    private:
        FileSlots& slots;
        std::ptrdiff_t charged_slots = 0;
    };
    FileSlots file_slots{FileReadCap};
    work::Pool file_work{FileReadCap};
    // Pure-CPU non-blocking pool dedicated to PQ-TLS 1.3 (TCP & QUIC) ClientHello KEX + CertVerify signing.
    // Never executes DB/disk/app handlers so handshake floods cannot stall established reactor traffic
    // and saturated app workers cannot deadlock new TLS connections.
    work::Pool tls_handshake_work{4096};

    template<class Publish>
    std::shared_ptr<FileRead> submit_file_read(
        const std::shared_ptr<const sys::FileFd>& file, std::uint64_t offset,
        std::size_t length, Publish publish) {
        if (!length) return {};
        auto read = std::make_shared<ChargedFileRead>(file_slots);
        if (!read->admit(length)) return {};
        if (!file_work.enqueue_inline([read, file, offset, publish = std::move(publish)] {
                if (read->cancel.stop_requested()) return;
                constexpr auto max_offset = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
                if (file && offset <= max_offset && read->length - 1 <= max_offset - offset) {
                    read->bytes.reset(new (std::nothrow) std::uint8_t[read->length]);
                }
                // Every protocol rejects a short window before exposing any of its bytes.
                while (read->bytes && read->received < read->length) {
                    if (read->cancel.stop_requested()) return;
                    auto dst = std::span(read->bytes.get(), read->length).subspan(read->received);
                    const auto got = sys::pread_fd(file->native(), dst, offset + read->received);
                    if (got <= 0) break;
                    read->received += static_cast<std::size_t>(got);
                }
                if (!read->cancel.stop_requested()) publish(read);
            })) return {};
        return read;
    }

    Impl(Router& r, RequestPipelineConfig pcfg)
        : router(r),
          cfg(std::move(pcfg)),
          query_limiter(std::max(1, pcfg.query_permits)),
          command_limiter(std::max(1, pcfg.command_permits)),
          pdf_limiter(std::max(1, pcfg.pdf_permits)),
          cold_work(static_cast<std::size_t>(std::clamp(cfg.query_permits, 1, 4096))) {}

    void start_work_pool() {
        resume_gate = std::make_shared<ResumeGate>();
        std::size_t n = cfg.work_threads;
        if (n == 0) {
            unsigned hw = std::thread::hardware_concurrency();
            n = std::clamp<std::size_t>(hw == 0 ? 8 : static_cast<std::size_t>(hw) * 2, 8, 32);
        }
        general_work.start(n);
        cold_work.start(4);
        bulk_export_work.start(3);
        if (cfg.enable_tcp_tls || cfg.enable_http2 || cfg.enable_http3) {
            file_work.start(4);
        }
        if (cfg.enable_tcp_tls || cfg.enable_http3) {
            unsigned hw = std::thread::hardware_concurrency();
            const std::size_t hs_threads = std::clamp<std::size_t>(hw == 0 ? 2 : static_cast<std::size_t>(hw) / 2, 2, 4);
            tls_handshake_work.start(hs_threads, work::Pool::Priority::CryptoInteractive);
        }
    }

    void wake_all_reactors() noexcept {
        std::vector<std::function<void()>> wakes;
        {
            std::lock_guard lock(wake_mu);
            wakes = wake_reactors;
        }
        for (auto& fn : wakes) {
            try { fn(); } catch (...) {}
        }
    }

    void stop_work_pool() noexcept {
        internal_stop.store(true, std::memory_order_release);
        wake_all_reactors();
        if (resume_gate) resume_gate->close_and_drain();
        general_work.close(true);
        cold_work.close(false); // Queued reads have no effects; the reactor is closing their sockets.
        bulk_export_work.close();
        file_work.close(false);
        tls_handshake_work.close(false);
        general_work.join();
        cold_work.join();
        bulk_export_work.join();
        file_work.join();
        tls_handshake_work.join();
    }

    bool check_ip_rate(std::string_view ip, std::size_t policy_slot, int limit_per_sec,
                       std::int64_t now_ns = 0, ConnGcraLease* conn_lease = nullptr) {
        bool ok = gcra_limiter.allow(ip, policy_slot, limit_per_sec, now_ns, conn_lease);
        if (!ok) server_stats.add(ServerStat::RateLimited);
        return ok;
    }

    [[nodiscard]] bool check_lease_fast(std::int64_t now_ns) const {
        if (cfg.lease_valid_until_ns && now_ns > 0) [[likely]] {
            const std::int64_t deadline = cfg.lease_valid_until_ns->load(std::memory_order_acquire);
            if (deadline > 0 && now_ns < deadline) [[likely]] return true;
            return cfg.lease_is_current ? cfg.lease_is_current() : false;
        }
        return !cfg.lease_is_current || cfg.lease_is_current();
    }

    [[nodiscard]] ServerPressureLevel current_pressure() const noexcept {
        return static_cast<ServerPressureLevel>(live_pressure.load(std::memory_order_relaxed));
    }

    ServerPressureLevel evaluate_pressure(std::int64_t now_ns) noexcept {
        if (!cfg.adaptive_transport) {
            live_pressure.store(static_cast<std::uint8_t>(ServerPressureLevel::Normal), std::memory_order_relaxed);
            return ServerPressureLevel::Normal;
        }
        auto prev_eval = last_pressure_eval_ns.load(std::memory_order_relaxed);
        if (now_ns > 0 && prev_eval > 0 && (now_ns - prev_eval) < 20'000'000LL) {
            return current_pressure();
        }
        if (!last_pressure_eval_ns.compare_exchange_strong(prev_eval, now_ns, std::memory_order_relaxed)) {
            return current_pressure();
        }

        auto pct = [](std::size_t used, std::size_t cap) noexcept -> std::size_t {
            if (cap == 0) return 0;
            return (used >= cap) ? 100 : (used * 100) / cap;
        };

        // Measure system-wide CPU/DB/RAM saturation (bulk_export_work stays lane-isolated;
        // only its shared 256 MiB send-RAM budget contributes to global transport pressure).
        const std::size_t gen_pct = pct(general_work.approx_depth(), general_work.capacity);
        const std::size_t cold_pct = pct(cold_work.approx_depth(), cold_work.capacity);
        const std::size_t queue_pct = std::max(gen_pct, cold_pct);
        const std::size_t bulk_send_pct = pct(
            bulk_send_budget->outstanding.load(std::memory_order_relaxed),
            BulkExportSendBudgetBytes);
        const std::size_t q_lim_pct = pct(
            static_cast<std::size_t>(std::max(0, query_limiter.active_approx())),
            static_cast<std::size_t>(std::max(1, query_limiter.limit())));
        const std::size_t c_lim_pct = pct(
            static_cast<std::size_t>(std::max(0, command_limiter.active_approx())),
            static_cast<std::size_t>(std::max(1, command_limiter.limit())));
        const std::size_t lim_pct = std::max(q_lim_pct, c_lim_pct);

        const auto prev = current_pressure();
        ServerPressureLevel next = prev;
        if (queue_pct >= 75 || bulk_send_pct >= 80 || lim_pct >= 85) {
            next = ServerPressureLevel::High;
        } else if (prev == ServerPressureLevel::High) {
            if (queue_pct < 60 && bulk_send_pct < 65 && lim_pct < 70) {
                next = (queue_pct >= 40 || bulk_send_pct >= 50 || lim_pct >= 60)
                    ? ServerPressureLevel::Elevated
                    : ServerPressureLevel::Normal;
            }
        } else if (queue_pct >= 40 || bulk_send_pct >= 50 || lim_pct >= 60) {
            next = ServerPressureLevel::Elevated;
        } else if (prev == ServerPressureLevel::Elevated) {
            if (queue_pct < 25 && bulk_send_pct < 35 && lim_pct < 45) {
                next = ServerPressureLevel::Normal;
            }
        }
        live_pressure.store(static_cast<std::uint8_t>(next), std::memory_order_relaxed);
        return next;
    }

    void apply_security_headers(const Request& req, Response& resp) const {
        resp.set_header(wire::headers::TraceId, req.trace_id);
        resp.set_header("X-Content-Type-Options", "nosniff");
        resp.set_header("X-Frame-Options", "DENY");
        resp.set_header("Referrer-Policy", "same-origin");
        resp.set_header("Permissions-Policy", "camera=(), microphone=(), geolocation=()");
        resp.set_header("Content-Security-Policy", kStaticCspHeader);
        if (req.is_https) {
            resp.set_header("Strict-Transport-Security", kStaticHstsHeader);
        }
    }

    Response make_pipeline_error(const Request& req, int status, std::string_view msg, std::string_view details = {}) const {
        Response resp = is_binary_api_path(req.path)
            ? Response::aeds_error(status, msg, details, req.trace_id)
            : Response::text(std::string(msg), status);
        resp.set_no_store();
        if (status == 503 || status == 429) resp.set_header("Retry-After", "1");
        apply_security_headers(req, resp);
        return resp;
    }

    static bool is_valid_forwarded_ip(std::string_view ip, std::optional<std::uint32_t>& out_v4) noexcept {
        out_v4.reset();
        if (ip.empty() || ip.size() > 45) return false;
        if (ip.find('%') != std::string_view::npos || ip.find('[') != std::string_view::npos ||
            ip.find(',') != std::string_view::npos || ip.find(' ') != std::string_view::npos) {
            return false;
        }
        if (auto v4 = IpCidrTable::parse_ipv4(ip)) {
            out_v4 = *v4;
            return true;
        }
        // Strict IPv6 hex/colon syntax validation (no zone IDs, no brackets)
        bool has_colon = false;
        for (char c : ip) {
            if (c == ':') { has_colon = true; continue; }
            if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F') || c == '.') continue;
            return false;
        }
        return has_colon;
    }

    static bool is_admin_surface_path(std::string_view path) noexcept {
        if (path.size() < 6 || path[0] != '/' || path[1] != 'a') [[likely]] return false;
        auto seg = [&](std::string_view prefix) noexcept {
            return path == prefix || (path.size() > prefix.size() && path.starts_with(prefix) && path[prefix.size()] == '/');
        };
        if (path[2] == 'd') return seg("/admin");
        if (path[2] != 'p' || path.size() < 12 || path[3] != 'i' || path[4] != '/') return false;
        if (path[5] == 'v') {
            return seg("/api/v2/admin/identity") || seg("/api/v2/authoring") || seg("/api/v2/media");
        }
        if (path[5] == 'b' && path.size() >= 23 && path.starts_with("/api/binary/")) {
            if (path[12] == 's') return path == "/api/binary/system/page";
            if (path[12] == 'a' && path[13] == 'u') return seg("/api/binary/author/comments");
        }
        return false;
    }

    [[nodiscard]] static bool origin_matches(std::string_view origin, std::string_view scheme, std::string_view authority) noexcept {
        if (origin.size() != scheme.size() + 3 + authority.size()) return false;
        return ascii_iequals(origin.substr(0, scheme.size()), scheme) &&
               origin[scheme.size()] == ':' &&
               origin[scheme.size() + 1] == '/' &&
               origin[scheme.size() + 2] == '/' &&
               ascii_iequals(origin.substr(scheme.size() + 3), authority);
    }

    bool verify_same_origin_mutation(const Request& req, bool admin_only_route) const noexcept {
        if (!req.is_https && !req.peer_is_loopback) return false;
        const auto site = req.match_header("Sec-Fetch-Site");
        if (site.count > 1 || (site.count && !ascii_iequals(site.first, "same-origin"))) return false;
        const auto origin = req.match_header("Origin");
        if (origin.count > 1) return false;
        if (origin.count == 1) {
            if (origin.first == "null" || !origin_matches(origin.first, req.scheme, req.host)) return false;
            if (admin_only_route && cfg.public_origin_authority && cfg.public_origin_scheme &&
                !origin_matches(origin.first, *cfg.public_origin_scheme, *cfg.public_origin_authority)) return false;
        }
        return true;
    }

    // Returns true if dynamic gzip exceeded reactor CPU budget and requires WorkPool offload
    bool maybe_apply_gzip(const Request& req, Response& resp) {
        if (resp.status != 200 || req.method == Method::Head || resp.has_sendfile()) return false;
        if (!resp.allow_dynamic_gzip && resp.precompressed_gzip_body.empty()) return false;
        if (resp.has_fast_content_encoding()) return false;
        if (!resp.headers.empty()) {
            for (const auto& h : resp.headers) {
                if (ascii_iequals(h.name, "Content-Encoding")) return false;
            }
        }
        if (!req.accepts_gzip()) return false;

        std::span<const std::uint8_t> raw = !resp.shared_body.empty()
            ? resp.shared_body
            : std::span<const std::uint8_t>(resp.owned_body);
        if (raw.empty()) {
            if (resp.precompressed_gzip_body.empty()) return false;
            resp.shared_body = resp.precompressed_gzip_body;
            resp.set_header("Content-Encoding", "gzip");
            resp.set_header("Vary", "Accept-Encoding");
            server_stats.add(ServerStat::GzipServed);
            return false;
        }

        if (!resp.precompressed_gzip_body.empty() && resp.precompressed_gzip_body.size() < raw.size()) {
            resp.shared_body = resp.precompressed_gzip_body;
            resp.owned_body.clear();
            resp.set_header("Content-Encoding", "gzip");
            resp.set_header("Vary", "Accept-Encoding");
            server_stats.add(ServerStat::GzipServed);
            return false;
        }

        if (resp.allow_dynamic_gzip && dynamic_gzip_size_eligible(raw.size())) {
            // Keep DEFLATE off the reactor. Precompressed gzip still serves inline above.
            if (req.on_reactor_thread) {
                return true;
            }
            auto gz = zip::gzip_compress(raw, 1);
            if (gz.size() + 64 < raw.size()) {
                resp.shared_body = {};
                resp.lifetime_guard.reset();
                resp.rcu_pin.release();
                resp.owned_body = std::move(gz);
                resp.set_header("Content-Encoding", "gzip");
                resp.set_header("Vary", "Accept-Encoding");
                server_stats.add(ServerStat::GzipServed);
            }
        }
        return false;
    }

    [[gnu::cold, gnu::noinline]] Response translate_current_exception(
        const Request& req, const RouteMetadata& meta) const {
        try {
            throw;
        } catch (const BadHttpRequestError& e) {
            return make_pipeline_error(req, e.status_code, e.what());
        } catch (const ProtocolError& e) {
            return make_pipeline_error(req, 400, e.what(), "protocol_error");
        } catch (const PublicListError& e) {
            return make_pipeline_error(req, e.status, e.what(), e.details);
        } catch (const PublicSearchError& e) {
            return make_pipeline_error(req, e.status, e.what(), e.details);
        } catch (const AuthorHeadingBudgetError& e) {
            return make_pipeline_error(req, 422, e.what(), "heading_budget_exceeded");
        } catch (const BusinessError& e) {
            int st = meta.private_media_hide_errors && (e.http_status() == 403 || e.http_status() == 404)
                         ? 404
                         : e.http_status();
            return make_pipeline_error(req, st, st == 404 && meta.private_media_hide_errors ? "Not found." : e.what(), e.details);
        } catch (const PublicUnavailableError& e) {
            return make_pipeline_error(req, 503, e.what(), "temporarily_unavailable");
        } catch (const pg::PgError& e) {
            if (e.is_serialization_failure() || e.is_unique_violation()) {
                return make_pipeline_error(req, 409, "Concurrent modification conflict.", "db_conflict");
            }
            return make_pipeline_error(req, 500, "Internal server error.");
        } catch (const std::exception&) {
            return make_pipeline_error(req, 500, "Internal server error.");
        }
    }

    template<class Producer>
    Response invoke_and_finish(const Request& req, const RouteMetadata& meta,
                               bool materialize_static_headers, Producer&& produce) {
        Response resp;
        if (meta.noexcept_fast_path && req.on_reactor_thread) [[likely]] {
            resp = produce();
        } else {
            try {
                resp = produce();
            } catch (...) {
                resp = translate_current_exception(req, meta);
            }
        }

        // Cooperative Reactor Offload: return sentinel immediately without finalizing headers or gzip!
        if (resp.worker_lane != WorkerLane::None || resp.is_deferred()) {
            resp.close_sendfile();
            return resp;
        }

        // Final post-commit lease verification for non-error responses on protected endpoints.
        // Pure in-memory nonblocking fast-path routes already checked lease_is_current() microseconds
        // earlier on the reactor thread and perform no DB/I/O writes, so skip the duplicate check.
        if (resp.status < 500 && cfg.lease_is_current &&
            !(req.on_reactor_thread && meta.nonblocking_fast_path) &&
            !cfg.lease_is_current()) {
            return make_pipeline_error(req, 503, "This operation is temporarily unavailable.", "lease_unavailable");
        }

        if (maybe_apply_gzip(req, resp)) {
            return Response::defer_to_work_pool();
        }
        if (materialize_static_headers) {
            apply_security_headers(req, resp);
        } else {
            resp.use_static_security_headers = true;
        }
        if (cfg.observe_traffic_fn) [[likely]] {
            cfg.observe_traffic_fn(cfg.observe_traffic_ctx, req, resp.status);
        } else if (cfg.observe_traffic) {
            try { cfg.observe_traffic(req, resp.status); } catch (...) {}
        }
        return resp;
    }

    std::optional<Response> admit_loopback_proxy(Request& req) {
        if (!req.peer_is_loopback) {
            return make_pipeline_error(req, 403, "A local reverse proxy is required.");
        }
        const auto xff = req.match_header("X-Forwarded-For");
        const auto xfp = req.match_header("X-Forwarded-Proto");
        std::optional<std::uint32_t> parsed_v4;
        if (xff.count != 1 || xfp.count != 1 || !is_valid_forwarded_ip(xff.first, parsed_v4) ||
            (xfp.first != "https" && xfp.first != "http")) {
            return make_pipeline_error(req, 400, "Invalid forwarding headers.");
        }
        req.remote_ip.assign(xff.first);
        req.has_remote_ipv4 = parsed_v4.has_value();
        req.remote_ipv4 = parsed_v4.value_or(0);
        req.scheme.assign(xfp.first);
        req.is_https = xfp.first == "https";
        if (!req.is_https) {
            return make_pipeline_error(req, 403, "Secure transport is required.");
        }
        return std::nullopt;
    }

    Response dispatch_internal(
        Request& req,
        const Router::MatchResult* prematched,
        bool materialize_static_headers,
        bool already_admitted = false,
        std::optional<ImmediateConcurrencyLimiter::Permit>* waiting_permit = nullptr,
        std::int64_t now_ns = 0,
        ConnGcraLease* conn_lease = nullptr) {
        if (!already_admitted) {
            server_stats.add(ServerStat::Requests);
            if (req.trace_id.empty()) fill_trace_id_in_place(req.trace_id);

            if (cfg.trust_loopback_proxy) [[unlikely]] {
                conn_lease = nullptr;
                if (auto error = admit_loopback_proxy(req)) {
                    return std::move(*error);
                }
            }

            // Reject retired V1 / legacy-media paths immediately
            if (req.path.size() >= 13 && req.path[1] == 'l' &&
                (req.path == "/legacy-media" || req.path.starts_with("/legacy-media/"))) [[unlikely]] {
                return make_pipeline_error(req, 404, "Not found.");
            }
        }

        // Fail-closed InstanceLease check (always verified before execution)
        if (!check_lease_fast(now_ns)) [[unlikely]] {
            return make_pipeline_error(req, 503, "This operation is temporarily unavailable.", "lease_unavailable");
        }

        const bool path_is_admin = is_admin_surface_path(req.path);
        if (!already_admitted) {
            // Single-Origin Admin Gate (before routing & rate limiting so disabled/non-canonical origins return 404 and never leak 429)
            if (path_is_admin) [[unlikely]] {
                if (!cfg.admin_enabled) {
                    return make_pipeline_error(req, 404, "This route is unavailable on the current origin.");
                }
                if (cfg.public_origin_authority.has_value() && !ascii_iequals(req.host, *cfg.public_origin_authority)) {
                    return make_pipeline_error(req, 404, "This route is unavailable on the current origin.");
                }
                if (cfg.public_origin_scheme.has_value() && !ascii_iequals(req.scheme, *cfg.public_origin_scheme)) {
                    return make_pipeline_error(req, 404, "This route is unavailable on the current origin.");
                }
            }

            // V1 WAF Shield & Read-Only Load Circuit-Breaker (64-slot lock-free IpCidrTable + zero-alloc rules)
            if (cfg.pre_route_shield_into) {
                std::optional<Response> blocked;
                if (cfg.pre_route_shield_into(req, blocked) && blocked) [[unlikely]] {
                    if (materialize_static_headers) apply_security_headers(req, *blocked);
                    else blocked->use_static_security_headers = true;
                    return std::move(*blocked);
                }
            } else if (cfg.pre_route_shield) {
                if (auto blocked = cfg.pre_route_shield(req)) [[unlikely]] {
                    if (materialize_static_headers) apply_security_headers(req, *blocked);
                    else blocked->use_static_security_headers = true;
                    return std::move(*blocked);
                }
            }
        }

        Router::MatchResult local_match;
        const Router::MatchResult& matched = prematched ? *prematched : (local_match = router.match(req.method, req.path, req.route_params));
        if (!matched.handler) {
            if (matched.path_matched_other_method) {
                char allow_buf[80];
                std::size_t used = 0;
                for (std::size_t i = 0; i < matched.allowed_methods.size(); ++i) {
                    if (i > 0) {
                        allow_buf[used++] = ',';
                        allow_buf[used++] = ' ';
                    }
                    const auto name = method_name(matched.allowed_methods[i]);
                    std::memcpy(allow_buf + used, name.data(), name.size());
                    used += name.size();
                }
                auto r = make_pipeline_error(req, 405, "Method not allowed.");
                r.set_header("Allow", std::string_view(allow_buf, used));
                return r;
            }
            return make_pipeline_error(req, 404, "Not found.");
        }

        const bool admin_only_route = path_is_admin || matched.meta.admin_only_origin;
        if (!already_admitted) {
            if (admin_only_route) {
                if (!cfg.admin_enabled) {
                    return make_pipeline_error(req, 404, "This route is unavailable on the current origin.");
                }
                if (cfg.public_origin_authority.has_value() && !ascii_iequals(req.host, *cfg.public_origin_authority)) {
                    return make_pipeline_error(req, 404, "This route is unavailable on the current origin.");
                }
                if (cfg.public_origin_scheme.has_value() && !ascii_iequals(req.scheme, *cfg.public_origin_scheme)) {
                    return make_pipeline_error(req, 404, "This route is unavailable on the current origin.");
                }
            }

            const bool is_mutation = (req.method == Method::Post || req.method == Method::Put || req.method == Method::Delete);
            if (is_mutation) {
                // Treat an ambiguous or invalid Early-Data signal conservatively.
                if (req.header("Early-Data")) {
                    return make_pipeline_error(
                        req, 425, "Replay-sensitive mutation rejected in 0-RTT early data.", "early_data_rejected");
                }
                if (!verify_same_origin_mutation(req, admin_only_route)) {
                    return make_pipeline_error(req, 403, "Cross-site mutation rejected.", "csrf_origin_rejected");
                }
            }
        }

        // Sharded O(1) GCRA Rate (once per request) & Immediate Concurrency Limiters
        std::optional<ImmediateConcurrencyLimiter::Permit> permit;
        if (matched.meta.rate_policy == RatePolicy::Query) [[likely]] {
            if (!already_admitted && !check_ip_rate(req.remote_ip, 0, cfg.query_rate_per_sec, now_ns, conn_lease)) [[unlikely]] {
                return make_pipeline_error(req, 429, "Too many requests.");
            }
            const bool reactor_headroom_ok = req.on_reactor_thread && query_limiter.limit() >= 32 &&
                                             query_limiter.active_approx() < query_limiter.limit() - 16;
            if (!reactor_headroom_ok) {
                permit.emplace(query_limiter.try_acquire());
                if (!*permit) return make_pipeline_error(req, 503, "Server query concurrency budget exhausted.");
            }
        } else if (matched.meta.rate_policy == RatePolicy::PublicMedia) {
            if (!already_admitted && !check_ip_rate(req.remote_ip, 3, cfg.query_rate_per_sec, now_ns, conn_lease)) [[unlikely]] {
                return make_pipeline_error(req, 429, "Too many requests.");
            }
            const bool reactor_headroom_ok = req.on_reactor_thread && query_limiter.limit() >= 32 &&
                                             query_limiter.active_approx() < query_limiter.limit() - 16;
            if (!reactor_headroom_ok) {
                permit.emplace(query_limiter.try_acquire());
                if (!*permit) return make_pipeline_error(req, 503, "Server query concurrency budget exhausted.");
            }
        } else if (matched.meta.rate_policy == RatePolicy::Command) {
            if (!already_admitted && !check_ip_rate(req.remote_ip, 1, 60, now_ns, conn_lease)) [[unlikely]] {
                return make_pipeline_error(req, 429, "Too many requests.");
            }
            permit.emplace(command_limiter.try_acquire());
            if (!*permit) return make_pipeline_error(req, 503, "Server command concurrency budget exhausted.");
        } else if (matched.meta.rate_policy == RatePolicy::PdfExport) {
            if (!already_admitted && !check_ip_rate(req.remote_ip, 2, 6, now_ns, conn_lease)) [[unlikely]] {
                return make_pipeline_error(req, 429, "Too many PDF export requests.");
            }
            permit.emplace(pdf_limiter.try_acquire());
            if (!*permit) return make_pipeline_error(req, 503, "PDF export worker capacity busy.");
        }

        auto resp = invoke_and_finish(req, matched.meta, materialize_static_headers, [&] {
            return (*matched.handler)(req);
        });
        if (resp.is_deferred() && waiting_permit && permit) {
            waiting_permit->emplace(std::move(*permit));
        }
        return resp;
    }

    // Only parked requests need a shared continuation. Keep the permit's
    // owner alive until after the permit and the request have been destroyed.
    template<class Publish>
    struct HeldAdmission {
        std::shared_ptr<Impl> owner;
        std::shared_ptr<ResumeGate> gate;
        std::optional<ImmediateConcurrencyLimiter::Permit> permit;
        std::shared_ptr<Request> request;
        std::stop_token cancel;
        RouteMetadata meta;
        Publish publish;
        std::atomic_flag claimed{};

        bool stopped() const noexcept {
            return cancel.stop_requested() || owner->internal_stop.load(std::memory_order_acquire);
        }
        bool claim() noexcept {
            return !stopped() && !claimed.test_and_set(std::memory_order_acq_rel);
        }
        // Only the winner calls complete. A retained copy of reply, resume or
        // post must not keep a finished request charged to the limiter.
        template<class Build>
        void complete(Build&& build) {
            auto admission = std::move(permit);
            if (stopped()) return;
            auto out = build();
            if (stopped()) return;
            admission.reset(); // A pipelined request may run as soon as we publish.
            publish(request, std::move(out));
        }
    };

    // TCP and QUIC share admission, cancellation, lease checks and completion
    // policy. Only the destination of the completion depends on the protocol.
    // The server holds each reactor context through gate closure and worker join.
    template<class Publish>
    bool enqueue_request(WorkerLane lane, const std::shared_ptr<Request>& request,
                         Router::MatchResult matched, bool already_admitted,
                         const std::stop_token& cancel, Publish publish) {
        return post_task(lane, cancel,
            [this, lane, req = request, matched, already_admitted, cancel, publish]() mutable {
                if (cancel.stop_requested()) return;
                std::optional<ImmediateConcurrencyLimiter::Permit> permit;
                req->allow_deferred_response = true;
                auto resp = dispatch_internal(*req, &matched, false, already_admitted, &permit);
                if (cancel.stop_requested() || internal_stop.load(std::memory_order_acquire)) return;
                if (!resp.is_deferred()) [[likely]] {
                    if (lane == WorkerLane::BulkExport && req->method != Method::Head && !hold_bulk_send_budget(resp))
                        resp = make_pipeline_error(*req, 503, "Bulk export sending capacity busy.");
                    publish(std::move(req), std::move(resp));
                    return;
                }

                std::shared_ptr<HeldAdmission<Publish>> held;
                try {
                    held = std::make_shared<HeldAdmission<Publish>>(
                        shared_from_this(), resume_gate, std::move(permit), req, cancel, matched.meta, publish);
                    auto* cold = resp.cold();
                    if (cold && cold->deferred_work) {
                        auto post = [held, inline_post = cold->deferred_post_inline](std::function<void()> work) {
                            auto guard = held->gate->try_enter();
                            if (!guard || held->stopped() || held->claimed.test(std::memory_order_acquire)) return false;
                            if (inline_post) {
                                work();
                                return true;
                            }
                            return held->owner->general_work.enqueue_inline([held, work = std::move(work)] {
                                if (!held->stopped() && !held->claimed.test(std::memory_order_acquire)) work();
                            });
                        };
                        const bool inline_resume = cold->deferred_resume_inline;
                        auto resume = [held, inline_resume](Response::DeferredWork work) {
                            auto guard = held->gate->try_enter();
                            if (!guard || !held->claim()) return;
                            auto finish_work = [held, work = std::move(work)]() mutable {
                                held->complete([&] {
                                    auto& impl = *held->owner;
                                    return impl.invoke_and_finish(*held->request, held->meta, false, [&] {
                                        if (impl.cfg.lease_is_current && !impl.cfg.lease_is_current())
                                            throw PublicUnavailableError();
                                        return work();
                                    });
                                });
                            };
                            if (inline_resume) {
                                finish_work();
                                return;
                            }
                            if (held->owner->general_work.enqueue_inline(std::move(finish_work))) return;
                            held->complete([&] {
                                return held->owner->make_pipeline_error(
                                    *held->request, 503, "Server execution queue saturated.");
                            });
                        };
                        (*cold->deferred_work)(*req, cancel, std::move(resume), std::move(post));
                    } else if (cold && cold->deferred_registration) {
                        (*cold->deferred_registration)([held](Response out, std::exception_ptr error) {
                            auto guard = held->gate->try_enter();
                            if (!guard || !held->claim()) return;
                            held->complete([&] {
                                return held->owner->invoke_and_finish(*held->request, held->meta, false, [&] {
                                    if (error) std::rethrow_exception(error);
                                    return std::move(out);
                                });
                            });
                        });
                    }
                } catch (...) {
                    // A registration may have already replied synchronously before throwing.
                    auto error = [&] { return make_pipeline_error(*req, 500, "Internal server error."); };
                    if (held) {
                        if (held->claim()) held->complete(error);
                    } else {
                        auto out = error();
                        publish(std::move(req), std::move(out));
                    }
                }
            });
    }

    Response dispatch(Request& req) {
        auto resp = dispatch_internal(req, nullptr, true);
        resp.materialize_lifetime_guard();
        return resp;
    }
};

namespace {

// Zero-copy shared pre-framed WebSocket connection with bounded backpressure & writev batching
class SocketWsConn final : public WebSocketConnection {
public:
    static constexpr std::size_t kMaxPendingFrames = 64;
    static constexpr std::size_t kMaxPendingBytes = 512 * 1024;

    SocketWsConn(int fd, std::uint64_t conn_id, sys::EventPoller& poller,
                 LockFreeMpscQueue<std::pair<int, std::uint64_t>>& wake_queue)
        : fd_(fd), conn_id_(conn_id), poller_(&poller), wake_queue_(&wake_queue) {}

    bool send_binary(std::span<const std::uint8_t> payload) override {
        return send_preframed(WebSocketConnection::encode_binary_frame(payload));
    }

    bool send_text(std::string_view payload) override {
        auto frm = std::make_shared<std::vector<std::uint8_t>>();
        frm->reserve(10 + payload.size());
        frm->push_back(0x81u);
        if (payload.size() < 126) {
            frm->push_back(static_cast<std::uint8_t>(payload.size()));
        } else if (payload.size() <= 0xFFFFu) {
            frm->push_back(126);
            std::uint8_t len2[2];
            write_u16_be(len2, static_cast<std::uint16_t>(payload.size()));
            frm->insert(frm->end(), len2, len2 + 2);
        } else {
            frm->push_back(127);
            std::uint8_t len8[8];
            write_u64_be(len8, static_cast<std::uint64_t>(payload.size()));
            frm->insert(frm->end(), len8, len8 + 8);
        }
        const auto* p = reinterpret_cast<const std::uint8_t*>(payload.data());
        if (!payload.empty()) frm->insert(frm->end(), p, p + payload.size());
        return send_preframed(std::move(frm));
    }

    bool send_preframed(std::shared_ptr<const std::vector<std::uint8_t>> shared_frame) override {
        if (!is_open() || !shared_frame || shared_frame->empty()) return false;
        return enqueue_shared(std::move(shared_frame), false);
    }

    void close(std::uint16_t code, std::string_view reason) override {
        bool expected = true;
        if (!open_.compare_exchange_strong(expected, false, std::memory_order_acq_rel)) return;
        auto frm = std::make_shared<std::vector<std::uint8_t>>();
        std::size_t plen = 2 + std::min<std::size_t>(123, reason.size());
        frm->reserve(2 + plen);
        frm->push_back(0x88u);
        frm->push_back(static_cast<std::uint8_t>(plen));
        std::uint8_t c2[2];
        write_u16_be(c2, code);
        frm->insert(frm->end(), c2, c2 + 2);
        if (plen > 2) {
            const auto* p = reinterpret_cast<const std::uint8_t*>(reason.data());
            frm->insert(frm->end(), p, p + (plen - 2));
        }
        (void)enqueue_shared(std::move(frm), true);
    }

    bool is_open() const noexcept override { return open_.load(std::memory_order_acquire); }
    void mark_closed() noexcept {
        // Application threads can retain this socket after the reactor exits.
        // Detach under the same lock that protects publication and the wake.
        std::lock_guard lk(mu_);
        open_.store(false, std::memory_order_release);
        poller_ = nullptr;
        wake_queue_ = nullptr;
    }

    bool flush_pending() {
        // Producers may refill while writev runs outside the lock. Bound a
        // turn even when the socket remains writable and the queue never empties.
        for (unsigned pass = 0; pass < 4; ++pass) {
            std::array<PendingChunk, 16> batch{};
            std::array<sys::IoSpan, 16> spans{};
            std::size_t cnt = 0;
            {
                std::lock_guard lk(mu_);
                for (const auto& item : queue_) {
                    if (cnt >= batch.size()) break;
                    batch[cnt] = item;
                    spans[cnt] = sys::IoSpan{item.buf->data() + item.off, item.buf->size() - item.off};
                    ++cnt;
                }
            }
            if (cnt == 0) return false;

            // Execute kernel writev completely outside mu_ so producers never block on socket I/O!
            bool wb = false;
            auto n = sys::writev_nonblocking(fd_, std::span<const sys::IoSpan>(spans.data(), cnt), wb);
            if (n > 0) {
                std::size_t rem = static_cast<std::size_t>(n);
                std::lock_guard lk(mu_);
                pending_bytes_ = (rem <= pending_bytes_) ? (pending_bytes_ - rem) : 0;
                while (rem > 0 && !queue_.empty()) {
                    auto& front = queue_.front();
                    std::size_t avail = front.buf->size() - front.off;
                    if (rem < avail) {
                        front.off += rem;
                        rem = 0;
                    } else {
                        rem -= avail;
                        queue_.pop_front();
                    }
                }
                if (queue_.empty()) return false;
            } else if (wb) {
                return true;
            } else {
                open_.store(false, std::memory_order_release);
                std::lock_guard lk(mu_);
                queue_.clear();
                pending_bytes_ = 0;
                return false;
            }
        }
        return true;
    }

    bool drain_plain_into(std::vector<std::uint8_t>& out_tx, std::size_t max_bytes = 65536) {
        std::size_t moved = 0;
        while (moved < max_bytes) {
            std::shared_ptr<const std::vector<std::uint8_t>> chunk;
            std::size_t off = 0;
            std::size_t take = 0;
            {
                std::lock_guard lk(mu_);
                if (queue_.empty()) return false;
                auto& front = queue_.front();
                const std::size_t avail = front.buf->size() - front.off;
                take = std::min(avail, max_bytes - moved);
                chunk = front.buf;
                off = front.off;
                if (take < avail) {
                    front.off += take;
                } else {
                    queue_.pop_front();
                }
                pending_bytes_ = (take <= pending_bytes_) ? (pending_bytes_ - take) : 0;
            }
            out_tx.insert(out_tx.end(), chunk->data() + off, chunk->data() + off + take);
            moved += take;
        }
        std::lock_guard lk(mu_);
        return !queue_.empty();
    }

    bool drain_into_tls(tls::Tls13TcpServer& tls_srv, std::vector<std::uint8_t>& out_tx, std::size_t max_bytes = 65536) {
        std::size_t moved = 0;
        while (moved < max_bytes) {
            std::shared_ptr<const std::vector<std::uint8_t>> chunk;
            std::size_t off = 0;
            std::size_t take = 0;
            {
                std::lock_guard lk(mu_);
                if (queue_.empty()) return false;
                auto& front = queue_.front();
                const std::size_t avail = front.buf->size() - front.off;
                take = std::min(avail, max_bytes - moved);
                chunk = front.buf;
                off = front.off;
                if (take < avail) {
                    front.off += take;
                } else {
                    queue_.pop_front();
                }
                pending_bytes_ = (take <= pending_bytes_) ? (pending_bytes_ - take) : 0;
            }
            tls_srv.encrypt_app_data(std::span<const std::uint8_t>(chunk->data() + off, take), out_tx);
            moved += take;
        }
        std::lock_guard lk(mu_);
        return !queue_.empty();
    }

    bool enqueue_raw(std::span<const std::uint8_t> raw) {
        auto buf = std::make_shared<std::vector<std::uint8_t>>(raw.begin(), raw.end());
        return enqueue_shared(std::move(buf), false);
    }

private:
    struct PendingChunk {
        std::shared_ptr<const std::vector<std::uint8_t>> buf;
        std::size_t off = 0;
    };

    bool enqueue_shared(std::shared_ptr<const std::vector<std::uint8_t>> buf, bool allow_when_closing) {
        std::lock_guard lk(mu_);
        if (!poller_ || (!allow_when_closing && !is_open())) return false;
        const bool notify = queue_.empty();
        const bool overflow = !allow_when_closing &&
            (queue_.size() >= kMaxPendingFrames || buf->size() > kMaxPendingBytes - pending_bytes_);
        if (overflow) {
            open_.store(false, std::memory_order_release);
        } else {
            queue_.push_back(PendingChunk{std::move(buf), 0});
            pending_bytes_ += queue_.back().buf->size();
        }
        // A nonempty queue is already scheduled or waiting for writability.
        // An oversized first frame still needs a wake to close the socket.
        if (notify) {
            wake_queue_->emplace(fd_, conn_id_);
            poller_->wake();
        }
        return !overflow;
    }

    int fd_;
    std::uint64_t conn_id_;
    sys::EventPoller* poller_;
    LockFreeMpscQueue<std::pair<int, std::uint64_t>>* wake_queue_;
    std::atomic<bool> open_{true};
    std::mutex mu_;
    std::deque<PendingChunk> queue_;
    std::size_t pending_bytes_ = 0;
};

enum class ConnProtocol : std::uint8_t { Probing, Http1, Http2 };

struct H2PendingCompletion {
    std::uint32_t stream_id = 0;
    std::string trace_id;
    bool is_https = false;
    Response response;
};

struct H2ConnState {
    static constexpr std::size_t InputCap = 64 * 1024 + 2 * http2::FrameHeaderSize;

    explicit H2ConnState(http2::ConnectionConfig cfg = {}) : connection(cfg) {}
    ~H2ConnState() {
        in_flight_cancels.cancel_all();
    }
    H2ConnState(const H2ConnState&) = delete;
    H2ConnState& operator=(const H2ConnState&) = delete;

    void reset_for_reuse(http2::ConnectionConfig cfg) noexcept {
        in_flight_cancels.cancel_all();
        pending_completions.clear();
        retained.reset();
        retained_cap = 0;
        input_end = 0;
        consumed = 0;
        connection.reset_for_reuse(std::move(cfg));
        output.reset_for_reuse();
        next_send_wake_ns = 0;
        file_read_ready_for_drive = false;
        read_eof = false;
        closing = false;
    }

    // Incomplete frame tails live in a reactor-leased slab between turns.
    // Steady-state complete-frame reads parse from the reactor scratch buffer.
    std::unique_ptr<std::uint8_t[]> retained;
    std::uint32_t retained_cap = 0;
    std::size_t input_end = 0;
    std::size_t consumed = 0;
    http2::Connection connection;
    http2::OutputQueue output;
    FlatCancelMap<std::uint32_t> in_flight_cancels;
    std::deque<H2PendingCompletion> pending_completions;
    std::int64_t next_send_wake_ns = 0;
    bool file_read_ready_for_drive = false;
    bool read_eof = false;
    bool closing = false;
};

struct TlsFileTransfer {
    explicit TlsFileTransfer(sys::FileFd file) : fd(std::make_shared<sys::FileFd>(std::move(file))) {}
    ~TlsFileTransfer() { if (read) read->cancel.request_stop(); }
    std::shared_ptr<const sys::FileFd> fd;
    std::shared_ptr<FileRead> read;
    bool ready = false;
};

struct alignas(kCacheLine) ConnState {
    // Hot keep-alive reactor fields packed into the leading cache lines
    int fd = -1;
    std::uint32_t remote_ipv4 = 0;
    std::uint64_t conn_id = 0;
    std::int64_t last_activity_ns = 0;
    ConnProtocol protocol = ConnProtocol::Http1;
    bool keep_alive = true;
    bool want_read = false;
    bool want_write = false;
    bool is_loopback = false;
    bool has_ipv4 = false;
    bool in_flight_async = false;
    bool is_websocket = false;
    bool has_active_resp = false;
    bool in_lru_list = false;
    bool in_hdr_list = false;
    bool in_h2_list = false;
    bool bulk_export_in_flight = false;
    bool bulk_export_read_eof = false;
    bool tls_peer_eof = false;
    bool tls_handshake_in_flight = false;
    ConnState* lru_prev = nullptr;
    ConnState* lru_next = nullptr;
    ConnGcraLease gcra_lease{};
    std::size_t in_consumed = 0;
    std::size_t header_scan_from = 0;
    std::string in_buf;
    std::string remote_ip;

    // Ordered wire bytes, including a short write of a cleartext HTTP/1 batch.
    std::vector<std::uint8_t> wire_tx;
    std::size_t wire_sent = 0;
    [[nodiscard]] bool wire_pending() const noexcept { return wire_sent < wire_tx.size(); }

    // Native HTTP/2 (h2 / h2c) & TCP PQ-TLS 1.3 state
    std::unique_ptr<H2ConnState> h2;
    std::unique_ptr<tls::Tls13TcpServer> tls;

    // Scatter-gather zero-copy HTTP/1.1 response state + progressive paced sendfile state
    std::string resp_header_bytes;
    Response active_resp;
    std::size_t hdr_sent = 0;
    std::size_t body_sent = 0;
    std::int64_t sendfile_next_ns = 0;

    // Cold lifecycle, timer, async body, WS & TLS file fields
    std::size_t active_idx = std::numeric_limits<std::size_t>::max();
    std::int64_t header_start_ns = 0;
    ConnState* hdr_prev = nullptr;
    ConnState* hdr_next = nullptr;
    ConnState* h2_prev = nullptr;
    ConnState* h2_next = nullptr;
    std::shared_ptr<Request> pending_request;
    std::size_t pending_body_size = 0;
    std::string last_h1_header_block;
    std::size_t last_h1_content_len = 0;
    bool last_h1_keep_alive = true;
    std::string h1_resp_hdr_cache;
    std::uint16_t h1_resp_trace_off = 0;
    int h1_resp_status = 0;
    std::size_t h1_resp_content_len = 0;
    bool h1_resp_keep_alive = false;
    bool h1_resp_https = false;
    bool h1_resp_static_sec = false;
    std::uint8_t h1_resp_ct = 0;
    std::uint8_t h1_resp_fast_count = 0;
    std::array<Response::FastHeaderSlot, Response::kInlineFastHeaders> h1_resp_fast{};
    std::uint8_t h1_resp_etag_len = 0;
    char h1_resp_etag[Response::kInlineEtagMaxVal]{};
    std::uint8_t h1_resp_digest_len = 0;
    std::uint8_t h1_resp_digest_id = 0;
    char h1_resp_digest[Response::kInlineDigestMaxVal]{};
    std::size_t h1_resp_alt_svc_size = 0;
    std::optional<std::stop_source> deferred_stop;
    std::shared_ptr<SocketWsConn> ws_conn;
    const WebSocketHandler* ws_handler = nullptr;
    std::unique_ptr<TlsFileTransfer> tls_file;

    void reset_for_reuse() noexcept {
        fd = -1;
        remote_ipv4 = 0;
        conn_id = 0;
        active_idx = std::numeric_limits<std::size_t>::max();
        remote_ip.clear();
        is_loopback = false;
        has_ipv4 = false;
        protocol = ConnProtocol::Http1;
        keep_alive = true;
        is_websocket = false;
        in_flight_async = false;
        bulk_export_in_flight = false;
        bulk_export_read_eof = false;
        deferred_stop.reset();
        want_read = false;
        want_write = false;
        last_activity_ns = 0;
        header_start_ns = 0;
        lru_prev = nullptr;
        lru_next = nullptr;
        hdr_prev = nullptr;
        hdr_next = nullptr;
        h2_prev = nullptr;
        h2_next = nullptr;
        in_lru_list = false;
        in_hdr_list = false;
        in_h2_list = false;
        gcra_lease = {};
        if (in_buf.capacity() > 16384) std::string{}.swap(in_buf);
        else in_buf.clear();
        in_consumed = 0;
        header_scan_from = 0;
        pending_request.reset();
        pending_body_size = 0;
        if (last_h1_header_block.capacity() > 4096) std::string{}.swap(last_h1_header_block);
        else last_h1_header_block.clear();
        last_h1_content_len = 0;
        last_h1_keep_alive = true;
        if (h1_resp_hdr_cache.capacity() > 2048) std::string{}.swap(h1_resp_hdr_cache);
        else h1_resp_hdr_cache.clear();
        h1_resp_trace_off = 0;
        h1_resp_status = 0;
        h1_resp_content_len = 0;
        h1_resp_keep_alive = false;
        h1_resp_https = false;
        h1_resp_static_sec = false;
        h1_resp_ct = 0;
        h1_resp_fast_count = 0;
        h1_resp_etag_len = 0;
        h1_resp_digest_len = 0;
        h1_resp_digest_id = 0;
        h1_resp_alt_svc_size = 0;
        if (resp_header_bytes.capacity() > 8192) std::string{}.swap(resp_header_bytes);
        else resp_header_bytes.clear();
        active_resp = Response{};
        hdr_sent = 0;
        body_sent = 0;
        sendfile_next_ns = 0;
        has_active_resp = false;
        ws_conn.reset();
        ws_handler = nullptr;
        h2.reset();
        tls.reset();
        tls_file.reset();
        if (wire_tx.capacity() > 65536) std::vector<std::uint8_t>{}.swap(wire_tx);
        else wire_tx.clear();
        wire_sent = 0;
        tls_peer_eof = false;
        tls_handshake_in_flight = false;
        ktls_tx = false;
        ktls_record_type = 23;
        ktls_tx_records = 0;
        zerocopy = false;
        zerocopy_closing = false;
        zerocopy_seq = 0;
        async_handoffs = 0;
        zerocopy_holds.clear();
    }

    bool ktls_tx = false;
    std::uint8_t ktls_record_type = 23;
    std::uint64_t ktls_tx_records = 0;
    bool zerocopy = false;
    bool zerocopy_closing = false;
    std::uint32_t zerocopy_seq = 0;
    unsigned async_handoffs = 0;
    struct ZeroCopyHold {
        std::uint32_t seq = 0;
        std::shared_ptr<Response> owner;
    };
    std::vector<ZeroCopyHold> zerocopy_holds;
};

std::ptrdiff_t recv_http_input(int fd, std::string& input, std::size_t max_bytes, bool& would_block) {
    const auto old_size = input.size();
    std::ptrdiff_t received = 0;
    // recv overwrites the spare tail. Keep the old prefix and expose only the bytes received.
    input.resize_and_overwrite(old_size + max_bytes, [&](char* storage, std::size_t size) noexcept {
        auto* tail = reinterpret_cast<std::uint8_t*>(storage + old_size);
        received = sys::recv_nonblocking(fd, std::span(tail, size - old_size), would_block);
        return old_size + (received > 0 ? static_cast<std::size_t>(received) : 0);
    });
    return received;
}

enum class ParseStep { Incomplete, AwaitBody, Ready, BadRequest, PayloadTooLarge };

consteval std::array<bool, 256> build_h1_token_lut() noexcept {
    std::array<bool, 256> t{};
    for (int c = 'a'; c <= 'z'; ++c) t[static_cast<std::size_t>(c)] = true;
    for (int c = 'A'; c <= 'Z'; ++c) t[static_cast<std::size_t>(c)] = true;
    for (int c = '0'; c <= '9'; ++c) t[static_cast<std::size_t>(c)] = true;
    for (char c : std::string_view("!#$%&'*+-.^_`|~")) {
        t[static_cast<unsigned char>(c)] = true;
    }
    return t;
}

consteval std::array<bool, 256> build_h1_value_lut() noexcept {
    std::array<bool, 256> t{};
    t['\t'] = true;
    for (int c = 0x20; c <= 0xFF; ++c) {
        if (c != 0x7F) t[static_cast<std::size_t>(c)] = true;
    }
    return t;
}

consteval std::array<std::uint8_t, 16> build_h1_token_lo_mask() noexcept {
    constexpr auto lut = build_h1_token_lut();
    std::array<std::uint8_t, 16> m{};
    for (std::size_t hi = 0; hi < 8; ++hi) {
        for (std::size_t lo = 0; lo < 16; ++lo) {
            if (lut[(hi << 4) | lo]) m[lo] |= static_cast<std::uint8_t>(1u << hi);
        }
    }
    return m;
}

alignas(64) constexpr auto kH1TokenLut = build_h1_token_lut();
alignas(64) constexpr auto kH1ValueLut = build_h1_value_lut();
alignas(16) constexpr auto kH1TokenLoMask = build_h1_token_lo_mask();
alignas(16) constexpr std::array<std::uint8_t, 16> kH1TokenHiBit = {
    0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
};

#if defined(__x86_64__)
[[nodiscard]] inline bool is_valid_h1_token(std::string_view s) noexcept;

__attribute__((target("avx2")))
bool is_valid_h1_token_avx2(std::string_view s) noexcept {
    const auto* p = reinterpret_cast<const std::uint8_t*>(s.data());
    std::size_t i = 0;
    const auto lo_tbl = _mm256_broadcastsi128_si256(_mm_load_si128(reinterpret_cast<const __m128i*>(kH1TokenLoMask.data())));
    const auto hi_tbl = _mm256_broadcastsi128_si256(_mm_load_si128(reinterpret_cast<const __m128i*>(kH1TokenHiBit.data())));
    const auto mask = _mm256_set1_epi8(0xf);
    for (; s.size() - i >= 32; i += 32) {
        const auto v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + i));
        const auto lo = _mm256_shuffle_epi8(lo_tbl, _mm256_and_si256(v, mask));
        const auto hi = _mm256_shuffle_epi8(hi_tbl, _mm256_and_si256(_mm256_srli_epi16(v, 4), mask));
        if (_mm256_movemask_epi8(_mm256_cmpeq_epi8(_mm256_and_si256(lo, hi), _mm256_setzero_si256()))) {
            _mm256_zeroupper();
            return false;
        }
    }
    const bool ok = i == s.size() ? i != 0 : is_valid_h1_token(s.substr(i));
    _mm256_zeroupper();
    return ok;
}

#if !defined(__AVX2__)
__attribute__((target("avx2")))
std::size_t unmask_websocket_avx2(std::uint8_t* p, std::size_t n, std::uint32_t m) noexcept {
    const auto mask = _mm256_set1_epi32(std::bit_cast<std::int32_t>(m));
    std::size_t i = 0;
    for (; n - i >= 32; i += 32) {
        const auto v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + i));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(p + i), _mm256_xor_si256(v, mask));
    }
    return i;
}
#endif
#endif

[[nodiscard]] inline bool is_valid_h1_token(std::string_view s) noexcept {
#if defined(__x86_64__)
    if (s.size() >= 32 && fsus::detail::has_avx2()) return is_valid_h1_token_avx2(s);
#endif
    const std::size_t n = s.size();
    if (n == 0) return false;
    const auto* p = reinterpret_cast<const std::uint8_t*>(s.data());
    std::size_t i = 0;
#if defined(__aarch64__) || defined(__ARM_NEON)
    const uint8x16_t lo_tbl = vld1q_u8(kH1TokenLoMask.data());
    const uint8x16_t hi_tbl = vld1q_u8(kH1TokenHiBit.data());
    const uint8x16_t mask0f = vdupq_n_u8(0x0fu);
    const uint8x16_t zero = vdupq_n_u8(0u);
    for (; i + 16 <= n; i += 16) {
        const uint8x16_t v = vld1q_u8(p + i);
        const uint8x16_t lo = vqtbl1q_u8(lo_tbl, vandq_u8(v, mask0f));
        const uint8x16_t hi = vqtbl1q_u8(hi_tbl, vshrq_n_u8(v, 4));
        if (vmaxvq_u8(vceqq_u8(vandq_u8(lo, hi), zero)) != 0) [[unlikely]] return false;
    }
    if (i + 8 <= n) {
        const uint8x8_t v = vld1_u8(p + i);
        const uint8x8_t lo = vqtbl1_u8(lo_tbl, vand_u8(v, vdup_n_u8(0x0fu)));
        const uint8x8_t hi = vqtbl1_u8(hi_tbl, vshr_n_u8(v, 4));
        if (vmaxv_u8(vceq_u8(vand_u8(lo, hi), vdup_n_u8(0u))) != 0) [[unlikely]] return false;
        i += 8;
    }
#elif defined(__SSSE3__)
    const __m128i lo_tbl = _mm_load_si128(reinterpret_cast<const __m128i*>(kH1TokenLoMask.data()));
    const __m128i hi_tbl = _mm_load_si128(reinterpret_cast<const __m128i*>(kH1TokenHiBit.data()));
    const __m128i mask0f = _mm_set1_epi8(0x0f);
    const __m128i zero = _mm_setzero_si128();
    for (; i + 16 <= n; i += 16) {
        const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i));
        const __m128i lo = _mm_shuffle_epi8(lo_tbl, _mm_and_si128(v, mask0f));
        const __m128i hi_idx = _mm_and_si128(_mm_srli_epi16(v, 4), mask0f);
        const __m128i hi = _mm_shuffle_epi8(hi_tbl, hi_idx);
        if (_mm_movemask_epi8(_mm_cmpeq_epi8(_mm_and_si128(lo, hi), zero)) != 0) [[unlikely]] return false;
    }
#endif
    for (; i < n; ++i) {
        if (!kH1TokenLut[p[i]]) [[unlikely]] return false;
    }
    return true;
}

[[nodiscard]] inline bool is_valid_h1_value(std::string_view s) noexcept {
#if defined(__x86_64__)
    if (s.size() >= 32 && fsus::detail::has_avx2())
        return fsus::detail::valid_text_avx2(s, fsus::detail::ByteRule::FieldValue);
#endif
    const auto* p = reinterpret_cast<const std::uint8_t*>(s.data());
    const std::size_t n = s.size();
    std::size_t i = 0;
#if defined(__aarch64__) || defined(__ARM_NEON)
    const uint8x16_t v20 = vdupq_n_u8(0x20u);
    const uint8x16_t vtab = vdupq_n_u8('\t');
    const uint8x16_t v7f = vdupq_n_u8(0x7fu);
    for (; i + 16 <= n; i += 16) {
        const uint8x16_t v = vld1q_u8(p + i);
        const uint8x16_t bad = vorrq_u8(
            vandq_u8(vcltq_u8(v, v20), vmvnq_u8(vceqq_u8(v, vtab))),
            vceqq_u8(v, v7f));
        if (vmaxvq_u8(bad) != 0) [[unlikely]] return false;
    }
#elif defined(__SSE2__)
    const __m128i v80 = _mm_set1_epi8(static_cast<char>(0x80u));
    const __m128i v20_bias = _mm_set1_epi8(static_cast<char>(0x20u ^ 0x80u));
    const __m128i vtab = _mm_set1_epi8('\t');
    const __m128i v7f = _mm_set1_epi8(0x7f);
    for (; i + 16 <= n; i += 16) {
        const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i));
        const __m128i lt20 = _mm_cmplt_epi8(_mm_xor_si128(v, v80), v20_bias);
        const __m128i bad = _mm_or_si128(
            _mm_andnot_si128(_mm_cmpeq_epi8(v, vtab), lt20),
            _mm_cmpeq_epi8(v, v7f));
        if (_mm_movemask_epi8(bad) != 0) [[unlikely]] return false;
    }
#endif
    for (; i < n; ++i) {
        if (!kH1ValueLut[p[i]]) [[unlikely]] return false;
    }
    return true;
}

// Single-pass SIMD-framed HTTP/1.x request parser operating directly over any contiguous view
// (either stack rbuf on the L1-hot zero-copy fast path, or cs.in_buf for fragmented/large inputs).
ParseStep finish_http1_headers(ConnState& cs, const char* base, std::size_t avail,
                              std::size_t hdr_end, std::size_t content_len,
                              std::size_t& out_consumed, Request& out_req) {
    cs.header_scan_from = 0;
    const std::size_t total_needed = hdr_end + 4 + content_len;
    if (avail < total_needed) {
        out_consumed = hdr_end + 4;
        cs.pending_body_size = content_len;
        return ParseStep::AwaitBody;
    }
    if (content_len > 0) {
        const auto* bstart = reinterpret_cast<const std::uint8_t*>(base + hdr_end + 4);
        out_req.body.assign(bstart, bstart + content_len);
    }
    out_consumed = total_needed;
    return ParseStep::Ready;
}

void remember_http1_headers(ConnState& cs, std::string_view hdr_block,
                            std::size_t content_len) {
    if (!cs.keep_alive) {
        cs.last_h1_header_block.clear();
        cs.last_h1_content_len = 0;
        cs.last_h1_keep_alive = false;
        return;
    }
    cs.last_h1_header_block.assign(hdr_block);
    cs.last_h1_content_len = content_len;
    cs.last_h1_keep_alive = true;
}

ParseStep try_parse_http_view(ConnState& cs, const char* base, std::size_t avail,
                              std::size_t& out_consumed, Request& out_req,
                              bool allow_identical_header_skip) {
    const std::string_view sv(base, avail);
    const auto hdr_end = find_crlfcrlf(sv, cs.header_scan_from);
    if (hdr_end == std::string_view::npos) {
        // Only the last three bytes can start a delimiter crossing recv calls.
        cs.header_scan_from = avail > 3 ? avail - 3 : 0;
        return (avail > kMaxHttpHeaderBytes) ? ParseStep::BadRequest : ParseStep::Incomplete;
    }
    if (hdr_end > kMaxHttpHeaderBytes) [[unlikely]] return ParseStep::BadRequest;

    const std::string_view hdr_block = sv.substr(0, hdr_end);
    if (allow_identical_header_skip &&
        !cs.last_h1_header_block.empty() &&
        cs.last_h1_header_block.size() == hdr_block.size() &&
        std::memcmp(cs.last_h1_header_block.data(), hdr_block.data(), hdr_block.size()) == 0 &&
        out_req.headers_indexed() && !out_req.path.empty()) {
        out_req.trace_id.clear();
        out_req.body.recycle_request();
        out_req.on_reactor_thread = false;
        out_req.bulk_export_stop = {};
        out_req.bulk_export_send_used = nullptr;
        out_req.allow_deferred_response = false;
        cs.keep_alive = cs.last_h1_keep_alive;
        return finish_http1_headers(cs, base, avail, hdr_end, cs.last_h1_content_len,
                                    out_consumed, out_req);
    }
    const std::size_t line_end = find_crlf(hdr_block);
    const std::string_view req_line = (line_end == std::string_view::npos) ? hdr_block : hdr_block.substr(0, line_end);

    const bool fast_get = (req_line.size() >= 14 && std::memcmp(req_line.data(), "GET ", 4) == 0);
    std::string_view m_str;
    std::string_view target;
    std::string_view ver;
    if (fast_get) [[likely]] {
        const auto sp2 = req_line.find(' ', 4);
        if (sp2 == std::string_view::npos) [[unlikely]] return ParseStep::BadRequest;
        target = req_line.substr(4, sp2 - 4);
        ver = req_line.substr(sp2 + 1);
    } else {
        const auto sp1 = req_line.find(' ');
        if (sp1 == std::string_view::npos) [[unlikely]] return ParseStep::BadRequest;
        const auto sp2 = req_line.find(' ', sp1 + 1);
        if (sp2 == std::string_view::npos) [[unlikely]] return ParseStep::BadRequest;
        m_str = req_line.substr(0, sp1);
        if (!is_valid_h1_token(m_str)) [[unlikely]] return ParseStep::BadRequest;
        target = req_line.substr(sp1 + 1, sp2 - sp1 - 1);
        ver = req_line.substr(sp2 + 1);
    }
    if (ver.size() != 8 || std::memcmp(ver.data(), "HTTP/1.", 7) != 0 ||
        (ver[7] != '1' && ver[7] != '0')) [[unlikely]] {
        return ParseStep::BadRequest;
    }
    if (target.empty() || target[0] != '/') [[unlikely]] return ParseStep::BadRequest;

    // The old index still records the exact Cookie multiplicity. Only a
    // populated parsed cookie map can be reused; a missing map needs no scan.
    const auto prev_cookie_headers = out_req.cookies.empty()
        ? std::size_t{0} : out_req.header_count("Cookie");

    // Recycle BOTH out_req.headers vector storage AND inner std::string/route_params capacities in place!
    out_req.reset_http1_parse_for_reuse();
    const std::size_t prev_hdr_cnt = out_req.headers.size();
    if (out_req.headers.capacity() < 16) out_req.headers.reserve(16);
    assign_if_changed(out_req.remote_ip, cs.remote_ip);
    out_req.remote_ipv4 = cs.remote_ipv4;
    out_req.has_remote_ipv4 = cs.has_ipv4;
    out_req.peer_is_loopback = cs.is_loopback;
    if (cs.tls) {
        assign_if_changed(out_req.scheme, "https");
        out_req.is_https = true;
    } else {
        assign_if_changed(out_req.scheme, "http");
        out_req.is_https = false;
    }
    if (fast_get) [[likely]] {
        out_req.method = Method::Get;
        assign_if_changed(out_req.raw_method, "GET");
    } else {
        assign_request_method(m_str, out_req);
    }
    if (!assign_request_target(target, out_req)) [[unlikely]] {
        out_req.headers.clear();
        return ParseStep::BadRequest;
    }

    bool has_host = false;
    bool has_content_len = false;
    bool conn_close = false;
    std::size_t content_len = 0;
    const bool is_http11 = (ver[7] == '1');
    cs.keep_alive = is_http11;

    std::size_t pos = (line_end == std::string_view::npos) ? hdr_block.size() : line_end + 2;
    std::size_t hdr_idx = 0;
    std::size_t cookie_headers = 0;
    bool cookie_headers_same = prev_cookie_headers != 0;
    while (pos < hdr_block.size()) {
        const std::size_t nl = find_crlf(hdr_block, pos);
        const std::string_view line = (nl == std::string_view::npos) ? hdr_block.substr(pos) : hdr_block.substr(pos, nl - pos);
        pos = (nl == std::string_view::npos) ? hdr_block.size() : nl + 2;
        if (line.empty()) continue;
        const auto* colon = static_cast<const char*>(std::memchr(line.data(), ':', line.size()));
        if (colon == nullptr || colon == line.data()) [[unlikely]] {
            out_req.headers.resize(hdr_idx);
            return ParseStep::BadRequest;
        }
        const auto col = static_cast<std::size_t>(colon - line.data());
        const std::string_view hname = line.substr(0, col);
        const std::string_view hval = trim_ows(line.substr(col + 1));
        // RFC 9112 §5.1 / §5.5 anti-smuggling fail-closed validation:
        // reject whitespace-before-colon, non-token field names, bare CR/LF, NUL, and CTLs.
        if (!is_valid_h1_token(hname) || !is_valid_h1_value(hval)) [[unlikely]] {
            out_req.headers.resize(hdr_idx);
            return ParseStep::BadRequest;
        }

        // Fused single-pass HTTP/1.1 framing + Request fast-header slot classification (0 double ascii_iequals!).
        int fast_slot = -1;
        switch (hname.size()) {
            case 4:
                if (ascii_iequals(hname, "Host")) {
                    if (has_host) [[unlikely]] { out_req.headers.resize(hdr_idx); return ParseStep::BadRequest; }
                    has_host = true;
                    assign_if_changed(out_req.host, hval);
                    fast_slot = 0;
                }
                break;
            case 5:
                if (ascii_iequals(hname, "Range")) fast_slot = 1;
                break;
            case 6:
                if (ascii_iequals(hname, "Cookie")) {
                    if (cookie_headers_same) {
                        if (hdr_idx >= prev_hdr_cnt ||
                            out_req.headers[hdr_idx].name.size() != 6 ||
                            !ascii_iequals(out_req.headers[hdr_idx].name, "Cookie") ||
                            out_req.headers[hdr_idx].value.size() != hval.size() ||
                            (!hval.empty() &&
                             std::memcmp(out_req.headers[hdr_idx].value.data(), hval.data(), hval.size()) != 0)) {
                            cookie_headers_same = false;
                        }
                    }
                    ++cookie_headers;
                    fast_slot = 2;
                } else if (ascii_iequals(hname, "Origin")) {
                    fast_slot = 3;
                }
                break;
            case 7:
                if (ascii_iequals(hname, "Referer")) fast_slot = 4;
                else if (ascii_iequals(hname, "Upgrade")) fast_slot = 16;
                break;
            case 10:
                if (ascii_iequals(hname, "Connection")) {
                    if (hval.find(',') == std::string_view::npos) [[likely]] {
                        if (ascii_iequals(hval, "close")) {
                            conn_close = true;
                            cs.keep_alive = false;
                        } else if (!conn_close && ascii_iequals(hval, "keep-alive")) {
                            cs.keep_alive = true;
                        }
                    } else {
                        std::string_view rem = hval;
                        while (!rem.empty()) {
                            const auto comma = rem.find(',');
                            const std::string_view tok = trim_ows(
                                comma == std::string_view::npos ? rem : rem.substr(0, comma));
                            if (ascii_iequals(tok, "close")) {
                                conn_close = true;
                                cs.keep_alive = false;
                            } else if (!conn_close && ascii_iequals(tok, "keep-alive")) {
                                cs.keep_alive = true;
                            }
                            if (comma == std::string_view::npos) break;
                            rem.remove_prefix(comma + 1);
                        }
                    }
                } else if (ascii_iequals(hname, "User-Agent")) {
                    fast_slot = 5;
                } else if (ascii_iequals(hname, "Early-Data")) {
                    fast_slot = 6;
                }
                break;
            case 12:
                if (ascii_iequals(hname, "Content-Type")) fast_slot = 7;
                break;
            case 13:
                if (ascii_iequals(hname, "If-None-Match")) fast_slot = 8;
                else if (ascii_iequals(hname, "Authorization")) fast_slot = 9;
                break;
            case 14:
                if (ascii_iequals(hname, "Content-Length")) {
                    if (has_content_len) [[unlikely]] { out_req.headers.resize(hdr_idx); return ParseStep::BadRequest; }
                    has_content_len = true;
                    auto [p, ec] = std::from_chars(hval.data(), hval.data() + hval.size(), content_len);
                    if (ec != std::errc{} || p != hval.data() + hval.size()) [[unlikely]] {
                        out_req.headers.resize(hdr_idx);
                        return ParseStep::BadRequest;
                    }
                    if (content_len > kMaxHttpBodyBytes) [[unlikely]] {
                        out_req.headers.resize(hdr_idx);
                        return ParseStep::PayloadTooLarge;
                    }
                    fast_slot = 10;
                } else if (ascii_iequals(hname, "Sec-Fetch-Site")) {
                    fast_slot = 17;
                }
                break;
            case 15:
                if (ascii_iequals(hname, "Accept-Encoding")) fast_slot = 11;
                else if (ascii_iequals(hname, "Accept-Language")) fast_slot = 12;
                else if (ascii_iequals(hname, "X-Forwarded-For")) fast_slot = 13;
                break;
            case 17:
                if (ascii_iequals(hname, "Transfer-Encoding")) [[unlikely]] {
                    out_req.headers.resize(hdr_idx);
                    return ParseStep::BadRequest;
                } else if (ascii_iequals(hname, "X-Forwarded-Proto")) {
                    fast_slot = 14;
                }
                break;
            case 25:
                if (ascii_iequals(hname, "X-Fsus-Client-Mutation-Id")) fast_slot = 15;
                break;
            default:
                break;
        }
        if (hdr_idx < prev_hdr_cnt) {
            auto& slot = out_req.headers[hdr_idx];
            assign_if_changed(slot.name, hname);
            assign_if_changed(slot.value, hval);
        } else {
            out_req.headers.emplace_back(std::string(hname), std::string(hval));
        }
        if (fast_slot >= 0) {
            out_req.set_fast_header_slot(static_cast<std::size_t>(fast_slot), hdr_idx);
        }
        ++hdr_idx;
        if (hdr_idx > 96) [[unlikely]] {
            out_req.headers.resize(hdr_idx);
            return ParseStep::BadRequest;
        }
    }
    if (hdr_idx < prev_hdr_cnt) out_req.headers.resize(hdr_idx);
    if (cookie_headers == 0) {
        out_req.cookies.clear();
    } else if (!cookie_headers_same || cookie_headers != prev_cookie_headers) {
        out_req.cookies.clear();
        // The validated header loop has already recorded the first Cookie
        // slot. Single-field requests avoid a second pass over unrelated fields.
        const auto first_cookie = out_req.fast_headers_[2].first;
        parse_cookies(out_req.headers[first_cookie].value, out_req.cookies);
        if (cookie_headers > 1) {
            for (std::size_t i = static_cast<std::size_t>(first_cookie) + 1; i < out_req.headers.size(); ++i) {
                const auto& header = out_req.headers[i];
                if (header.name.size() == 6 && ascii_iequals(header.name, "Cookie")) {
                    parse_cookies(header.value, out_req.cookies);
                }
            }
        }
    }
    out_req.mark_headers_indexed();

    if (!has_host) out_req.host.clear();
    if (is_http11 && out_req.host.empty()) [[unlikely]] return ParseStep::BadRequest;

    remember_http1_headers(cs, hdr_block, content_len);
    return finish_http1_headers(cs, base, avail, hdr_end, content_len, out_consumed, out_req);
}

// Only the next receive window can grow the allocation. In particular, a
// series of short reads must not reserve and recopy a growing prefix each time.
void reserve_http_input(ConnState& cs, std::size_t used, std::size_t extra, Http1UploadSlot* slot = nullptr) {
    const auto limit = cs.pending_body_size;
    const auto need = std::min(limit, std::max<std::size_t>(65536, used + extra));
    if (need <= cs.in_buf.capacity()) return;
    const auto target = body_reserve_target(need, limit);
    if (slot && target < limit && slot->try_take(cs.fd, cs.in_buf, limit)) return;
    OwnedBody::grow_input(cs.in_buf, need, target);
}

// Both borrowed recv storage and connection-owned plaintext use the same
// parser. Only an unconsumed suffix can outlive the current dispatch turn.
void retain_http_input(ConnState& cs, std::string_view tail, bool borrowed) {
    if (tail.empty()) {
        if (!borrowed) {
            if (cs.in_buf.capacity() > 64 * 1024) std::string{}.swap(cs.in_buf);
            else cs.in_buf.clear();
            cs.in_consumed = 0;
        }
        return;
    }
    if (!borrowed) {
        cs.in_consumed = cs.in_buf.size() - tail.size();
        if (!cs.pending_body_size) return;
        if (cs.in_consumed) cs.in_buf.erase(0, cs.in_consumed);
    }
    cs.in_consumed = 0;
    // For larger uploads wait for the next receive window. Its reservation
    // can then include the current prefix without an intermediate 64 KiB copy.
    if (cs.pending_body_size && cs.pending_body_size <= 65536) reserve_http_input(cs, tail.size(), 1);
    if (borrowed) cs.in_buf.assign(tail);
}

inline constexpr std::string_view kStaticSecBlockH1 =
    "X-Content-Type-Options: nosniff\r\n"
    "X-Frame-Options: DENY\r\n"
    "Referrer-Policy: same-origin\r\n"
    "Permissions-Policy: camera=(), microphone=(), geolocation=()\r\n"
    "Content-Security-Policy: default-src 'self'; script-src 'self' 'wasm-unsafe-eval'; style-src 'self' 'unsafe-inline'; "
    "img-src 'self' data: blob: https:; worker-src 'self' blob:; connect-src 'self' ws: wss:; "
    "object-src 'none'; base-uri 'none'; frame-ancestors 'none'\r\n";

// Raw-pointer zero-allocation HTTP/1.1 header serializer directly into a stack buffer.
// Returns serialized byte count on success, or 0 to fall back to serialize_http_headers_into
// (when custom dynamic resp.headers are present or buffer would overflow).
[[nodiscard]] std::size_t serialize_http_headers_fast(
    const Request& req, const Response& resp, bool keep_alive,
    std::string_view alt_svc, char* dst, std::size_t dst_cap) noexcept {
    if (!resp.headers.empty()) {
        for (const auto& h : resp.headers) {
            const std::size_t hlen = h.name.size();
            switch (hlen) {
                case 7:  if (ascii_iequals(h.name, "Alt-Svc")) return 0; break;
                case 10: if (ascii_iequals(h.name, "Connection")) return 0; break;
                case 12: if (ascii_iequals(h.name, "Content-Type")) return 0; break;
                case 14: if (ascii_iequals(h.name, "Content-Length")) return 0; break;
                case 15:
                    if (resp.use_static_security_headers &&
                        (ascii_iequals(h.name, "X-Frame-Options") ||
                         ascii_iequals(h.name, "Referrer-Policy") ||
                         ascii_iequals(h.name, wire::headers::TraceId))) return 0;
                    break;
                case 18: if (resp.use_static_security_headers && ascii_iequals(h.name, "Permissions-Policy")) return 0; break;
                case 22: if (resp.use_static_security_headers && ascii_iequals(h.name, "X-Content-Type-Options")) return 0; break;
                case 23: if (resp.use_static_security_headers && ascii_iequals(h.name, "Content-Security-Policy")) return 0; break;
                case 25: if (resp.use_static_security_headers && ascii_iequals(h.name, "Strict-Transport-Security")) return 0; break;
                default:
                    if (resp.use_static_security_headers && hlen == wire::headers::TraceId.size() &&
                        ascii_iequals(h.name, wire::headers::TraceId)) return 0;
                    break;
            }
        }
    }

    char* p = dst;
    char* const end = dst + dst_cap;
    auto put_raw = [&](const char* s, std::size_t n) noexcept -> bool {
        if (static_cast<std::size_t>(end - p) < n) [[unlikely]] return false;
        std::memcpy(p, s, n);
        p += n;
        return true;
    };
    auto put_sv = [&](std::string_view sv) noexcept -> bool {
        return put_raw(sv.data(), sv.size());
    };

    static constexpr std::array<std::string_view, static_cast<std::size_t>(Response::ContentTypeKind::Custom)> kKnownCtH1Lines = {
        "Content-Type: application/octet-stream\r\n",
        "Content-Type: text/html; charset=utf-8\r\n",
        "Content-Type: text/javascript; charset=utf-8\r\n",
        "Content-Type: text/css; charset=utf-8\r\n",
        "Content-Type: text/plain; charset=utf-8\r\n",
        "Content-Type: application/json; charset=utf-8\r\n",
        "Content-Type: application/manifest+json; charset=utf-8\r\n",
        "Content-Type: application/xml; charset=utf-8\r\n",
        "Content-Type: application/rss+xml; charset=utf-8\r\n",
        "Content-Type: application/atom+xml; charset=utf-8\r\n",
        "Content-Type: application/feed+json; charset=utf-8\r\n",
        "Content-Type: application/wasm\r\n",
        "Content-Type: image/svg+xml\r\n",
        "Content-Type: font/woff2\r\n",
        "Content-Type: image/webp\r\n",
        "Content-Type: image/png\r\n",
        "Content-Type: image/jpeg\r\n",
        "Content-Type: image/gif\r\n",
    };

    std::size_t content_len = 0;
    if (resp.has_sendfile()) content_len = resp.sendfile_length();
    else if (!resp.shared_body.empty()) content_len = resp.shared_body.size();
    else content_len = resp.owned_body.size();

    if (resp.status == 200) [[likely]] {
        if (!put_raw("HTTP/1.1 200 OK\r\n", 17)) return 0;
    } else {
        if (!put_raw("HTTP/1.1 ", 9)) return 0;
        if (static_cast<std::size_t>(end - p) < 16) return 0;
        auto [ep, ec] = std::to_chars(p, end, resp.status);
        if (ec != std::errc{}) return 0;
        p = ep;
        if (!put_raw(" ", 1)) return 0;
        if (!put_sv(status_reason(resp.status))) return 0;
        if (!put_raw("\r\n", 2)) return 0;
    }

    if (resp.status != 204 && resp.status != 304) [[likely]] {
        const auto ct_kind = resp.content_type_kind();
        if (ct_kind != Response::ContentTypeKind::Custom) [[likely]] {
            if (!put_sv(kKnownCtH1Lines[static_cast<std::size_t>(ct_kind)])) return 0;
        } else if (const auto type = resp.content_type(); !type.empty()) {
            if (!put_raw("Content-Type: ", 14)) return 0;
            if (!put_sv(type)) return 0;
            if (!put_raw("\r\n", 2)) return 0;
        }
        if (!put_raw("Content-Length: ", 16)) return 0;
        if (static_cast<std::size_t>(end - p) < 24) return 0;
        auto [ep, ec] = std::to_chars(p, end, content_len);
        if (ec != std::errc{}) return 0;
        p = ep;
        if (!put_raw("\r\n", 2)) return 0;
    } else {
        if (!put_raw("Content-Length: 0\r\n", 19)) return 0;
    }

    if (keep_alive) [[likely]] {
        if (!put_raw("Connection: keep-alive\r\n", 24)) return 0;
    } else {
        if (!put_raw("Connection: close\r\n", 19)) return 0;
    }

    for (const auto& fh : resp.fast_headers()) {
        if (!put_sv(Response::fast_header_h1_prefix(fh.id))) return 0;
        if (!put_raw(fh.val, fh.len)) return 0;
        if (!put_raw("\r\n", 2)) return 0;
    }
    if (const auto etag = resp.fast_etag(); !etag.empty()) {
        if (!put_raw("ETag: ", 6)) return 0;
        if (!put_raw(etag.data(), etag.size())) return 0;
        if (!put_raw("\r\n", 2)) return 0;
    }
    if (const auto digest = resp.fast_digest(); !digest.empty()) {
        if (!put_sv(Response::fast_header_h1_prefix(resp.fast_digest_id()))) return 0;
        if (!put_raw(digest.data(), digest.size())) return 0;
        if (!put_raw("\r\n", 2)) return 0;
    }

    if (!resp.headers.empty()) {
        for (const auto& h : resp.headers) {
            if (!put_raw(h.name.data(), h.name.size())) return 0;
            if (!put_raw(": ", 2)) return 0;
            if (!put_raw(h.value.data(), h.value.size())) return 0;
            if (!put_raw("\r\n", 2)) return 0;
        }
    }

    if (!alt_svc.empty()) {
        if (!put_raw("Alt-Svc: ", 9)) return 0;
        if (!put_sv(alt_svc)) return 0;
        if (!put_raw("\r\n", 2)) return 0;
    }

    if (resp.use_static_security_headers) [[likely]] {
        if (!req.trace_id.empty()) [[likely]] {
            if (!put_sv(wire::headers::TraceId)) return 0;
            if (!put_raw(": ", 2)) return 0;
            if (!put_raw(req.trace_id.data(), req.trace_id.size())) return 0;
            if (!put_raw("\r\n", 2)) return 0;
        }
        if (!resp.has_fast_header(Response::FastHeaderId::ReferrerPolicy)) {
            if (!put_sv(kStaticSecBlockH1)) return 0;
        } else {
            if (!put_raw("X-Content-Type-Options: nosniff\r\n", 33)) return 0;
            if (!put_raw("X-Frame-Options: DENY\r\n", 23)) return 0;
            if (!put_raw("Permissions-Policy: camera=(), microphone=(), geolocation=()\r\n", 61)) return 0;
            if (!put_raw("Content-Security-Policy: ", 25)) return 0;
            if (!put_sv(kStaticCspHeader)) return 0;
            if (!put_raw("\r\n", 2)) return 0;
        }
        if (req.is_https) {
            if (!put_raw("Strict-Transport-Security: ", 27)) return 0;
            if (!put_sv(kStaticHstsHeader)) return 0;
            if (!put_raw("\r\n", 2)) return 0;
        }
    }
    if (!put_raw("\r\n", 2)) return 0;
    return static_cast<std::size_t>(p - dst);
}

[[nodiscard]] std::size_t response_content_length(const Response& resp) noexcept {
    if (resp.has_sendfile()) return resp.sendfile_length();
    if (!resp.shared_body.empty()) return resp.shared_body.size();
    return resp.owned_body.size();
}

[[nodiscard]] bool h1_resp_cache_matches(const ConnState& cs, const Request& req, const Response& resp,
                                         bool keep_alive, std::string_view alt_svc) noexcept {
    if (cs.h1_resp_hdr_cache.empty() || req.trace_id.size() != 32 || !resp.headers.empty() ||
        resp.content_type_kind() == Response::ContentTypeKind::Custom) {
        return false;
    }
    if (cs.h1_resp_status != resp.status || cs.h1_resp_content_len != response_content_length(resp) ||
        cs.h1_resp_keep_alive != keep_alive || cs.h1_resp_https != req.is_https ||
        cs.h1_resp_static_sec != resp.use_static_security_headers ||
        cs.h1_resp_ct != static_cast<std::uint8_t>(resp.content_type_kind()) ||
        cs.h1_resp_alt_svc_size != alt_svc.size()) {
        return false;
    }
    const auto fast = resp.fast_headers();
    if (cs.h1_resp_fast_count != fast.size()) return false;
    for (std::size_t i = 0; i < fast.size(); ++i) {
        if (cs.h1_resp_fast[i].id != fast[i].id || cs.h1_resp_fast[i].len != fast[i].len ||
            (fast[i].len != 0 &&
             std::memcmp(cs.h1_resp_fast[i].val, fast[i].val, fast[i].len) != 0)) {
            return false;
        }
    }
    const auto etag = resp.fast_etag();
    if (cs.h1_resp_etag_len != etag.size() ||
        (etag.size() != 0 && std::memcmp(cs.h1_resp_etag, etag.data(), etag.size()) != 0)) {
        return false;
    }
    const auto digest = resp.fast_digest();
    if (cs.h1_resp_digest_len != digest.size() ||
        (digest.size() != 0 &&
         (cs.h1_resp_digest_id != static_cast<std::uint8_t>(resp.fast_digest_id()) ||
          std::memcmp(cs.h1_resp_digest, digest.data(), digest.size()) != 0))) {
        return false;
    }
    return cs.h1_resp_trace_off + 32 <= cs.h1_resp_hdr_cache.size();
}

void remember_h1_resp_cache(ConnState& cs, const Request& req, const Response& resp, bool keep_alive,
                            std::string_view alt_svc, std::string_view serialized) {
    cs.h1_resp_hdr_cache.clear();
    if (req.trace_id.size() != 32 || !resp.headers.empty() ||
        resp.content_type_kind() == Response::ContentTypeKind::Custom ||
        serialized.size() > 2048) {
        return;
    }
    constexpr std::string_view kTracePrefix = "X-Fsus-Trace-Id: ";
    const auto pos = serialized.find(kTracePrefix);
    if (pos == std::string_view::npos || pos + kTracePrefix.size() + 32 > serialized.size()) return;
    cs.h1_resp_hdr_cache.assign(serialized);
    cs.h1_resp_trace_off = static_cast<std::uint16_t>(pos + kTracePrefix.size());
    cs.h1_resp_status = resp.status;
    cs.h1_resp_content_len = response_content_length(resp);
    cs.h1_resp_keep_alive = keep_alive;
    cs.h1_resp_https = req.is_https;
    cs.h1_resp_static_sec = resp.use_static_security_headers;
    cs.h1_resp_ct = static_cast<std::uint8_t>(resp.content_type_kind());
    const auto fast = resp.fast_headers();
    cs.h1_resp_fast_count = static_cast<std::uint8_t>(fast.size());
    for (std::size_t i = 0; i < fast.size(); ++i) cs.h1_resp_fast[i] = fast[i];
    const auto etag = resp.fast_etag();
    cs.h1_resp_etag_len = static_cast<std::uint8_t>(etag.size());
    if (!etag.empty()) std::memcpy(cs.h1_resp_etag, etag.data(), etag.size());
    const auto digest = resp.fast_digest();
    cs.h1_resp_digest_len = static_cast<std::uint8_t>(digest.size());
    cs.h1_resp_digest_id = static_cast<std::uint8_t>(resp.fast_digest_id());
    if (!digest.empty()) std::memcpy(cs.h1_resp_digest, digest.data(), digest.size());
    cs.h1_resp_alt_svc_size = alt_svc.size();
}

[[nodiscard]] std::size_t serialize_http_headers_cached(
    ConnState& cs, const Request& req, const Response& resp, bool keep_alive,
    std::string_view alt_svc, char* dst, std::size_t dst_cap) {
    if (h1_resp_cache_matches(cs, req, resp, keep_alive, alt_svc) &&
        cs.h1_resp_hdr_cache.size() <= dst_cap) {
        std::memcpy(dst, cs.h1_resp_hdr_cache.data(), cs.h1_resp_hdr_cache.size());
        std::memcpy(dst + cs.h1_resp_trace_off, req.trace_id.data(), 32);
        return cs.h1_resp_hdr_cache.size();
    }
    const auto len = serialize_http_headers_fast(req, resp, keep_alive, alt_svc, dst, dst_cap);
    if (len != 0) remember_h1_resp_cache(cs, req, resp, keep_alive, alt_svc, {dst, len});
    return len;
}

void serialize_http_headers_into(const Request& req, const Response& resp, bool keep_alive,
                                 std::string& out, std::string_view alt_svc = {}) {
    static constexpr std::string_view kStaticSecBlock = kStaticSecBlockH1;

    std::size_t content_len = 0;
    if (resp.has_sendfile()) content_len = resp.sendfile_length();
    else if (!resp.shared_body.empty()) content_len = resp.shared_body.size();
    else content_len = resp.owned_body.size();

    out.clear();
    if (out.capacity() < 640) [[unlikely]] out.reserve(640);
    char num_buf[32];
    if (resp.status == 200) [[likely]] {
        out.append("HTTP/1.1 200 OK\r\n", 17);
    } else {
        out.append("HTTP/1.1 ", 9);
        auto [ep1, ec1] = std::to_chars(num_buf, num_buf + sizeof(num_buf), resp.status);
        out.append(num_buf, ep1);
        out.push_back(' ');
        out += status_reason(resp.status);
        out.append("\r\n", 2);
    }

    if (resp.status != 204 && resp.status != 304) [[likely]] {
        if (const auto type = resp.content_type(); !type.empty()) {
            out.append("Content-Type: ", 14);
            out.append(type);
            out.append("\r\n", 2);
        }
        out.append("Content-Length: ", 16);
        auto [ep2, ec2] = std::to_chars(num_buf, num_buf + sizeof(num_buf), content_len);
        out.append(num_buf, ep2);
        out.append("\r\n", 2);
    } else {
        out.append("Content-Length: 0\r\n", 19);
    }
    if (keep_alive) [[likely]] {
        out.append("Connection: keep-alive\r\n", 24);
    } else {
        out.append("Connection: close\r\n", 19);
    }

    // Emit inline zero-alloc fast headers first (guaranteed non-security, non-hop-by-hop).
    for (const auto& fh : resp.fast_headers()) {
        const auto pfx = Response::fast_header_h1_prefix(fh.id);
        out.append(pfx.data(), pfx.size());
        out.append(fh.val, fh.len);
        out.append("\r\n", 2);
    }
    if (const auto etag = resp.fast_etag(); !etag.empty()) {
        out.append("ETag: ", 6);
        out.append(etag.data(), etag.size());
        out.append("\r\n", 2);
    }
    if (const auto digest = resp.fast_digest(); !digest.empty()) {
        const auto pfx = Response::fast_header_h1_prefix(resp.fast_digest_id());
        out.append(pfx.data(), pfx.size());
        out.append(digest.data(), digest.size());
        out.append("\r\n", 2);
    }

    bool has_trace = false, has_alt_svc = false;
    bool ov_nosniff = false, ov_xfo = false, ov_ref = resp.has_fast_header(Response::FastHeaderId::ReferrerPolicy);
    bool ov_perm = false, ov_csp = false, ov_hsts = false;
    if (!resp.headers.empty()) {
        for (const auto& h : resp.headers) {
            const std::size_t hlen = h.name.size();
            if (hlen == 7 && ascii_iequals(h.name, "Alt-Svc")) has_alt_svc = true;
            if (hlen == 10 && ascii_iequals(h.name, "Connection")) continue;
            if (hlen == 12 && ascii_iequals(h.name, "Content-Type")) continue;
            if (hlen == 14 && ascii_iequals(h.name, "Content-Length")) continue;
            if (resp.use_static_security_headers) {
                switch (hlen) {
                    case 15:
                        if (ascii_iequals(h.name, "X-Frame-Options")) ov_xfo = true;
                        else if (ascii_iequals(h.name, "Referrer-Policy")) ov_ref = true;
                        else if (ascii_iequals(h.name, wire::headers::TraceId)) has_trace = true;
                        break;
                    case 18:
                        if (ascii_iequals(h.name, "Permissions-Policy")) ov_perm = true;
                        break;
                    case 22:
                        if (ascii_iequals(h.name, "X-Content-Type-Options")) ov_nosniff = true;
                        break;
                    case 23:
                        if (ascii_iequals(h.name, "Content-Security-Policy")) ov_csp = true;
                        break;
                    case 25:
                        if (ascii_iequals(h.name, "Strict-Transport-Security")) ov_hsts = true;
                        break;
                    default:
                        if (hlen == wire::headers::TraceId.size() && ascii_iequals(h.name, wire::headers::TraceId)) has_trace = true;
                        break;
                }
            }
            out.append(h.name.data(), h.name.size());
            out.append(": ", 2);
            out.append(h.value.data(), h.value.size());
            out.append("\r\n", 2);
        }
    }
    if (!has_alt_svc && !alt_svc.empty()) {
        out.append("Alt-Svc: ", 9);
        out.append(alt_svc.data(), alt_svc.size());
        out.append("\r\n", 2);
    }
    if (resp.use_static_security_headers) {
        if (!has_trace && !req.trace_id.empty()) {
            out += wire::headers::TraceId;
            out += ": ";
            out += req.trace_id;
            out += "\r\n";
        }
        if (!ov_nosniff && !ov_xfo && !ov_ref && !ov_perm && !ov_csp) {
            out.append(kStaticSecBlock.data(), kStaticSecBlock.size());
        } else {
            if (!ov_nosniff) out += "X-Content-Type-Options: nosniff\r\n";
            if (!ov_xfo) out += "X-Frame-Options: DENY\r\n";
            if (!ov_ref) out += "Referrer-Policy: same-origin\r\n";
            if (!ov_perm) out += "Permissions-Policy: camera=(), microphone=(), geolocation=()\r\n";
            if (!ov_csp) {
                out += "Content-Security-Policy: ";
                out += kStaticCspHeader;
                out += "\r\n";
            }
        }
        if (req.is_https && !ov_hsts) {
            out += "Strict-Transport-Security: ";
            out += kStaticHstsHeader;
            out += "\r\n";
        }
    }
    out += "\r\n";
}

void strip_head_body(Response& resp) noexcept {
    resp.close_sendfile();
    resp.shared_body = {};
    resp.precompressed_gzip_body = {};
    resp.rcu_pin.release();
    resp.owned_body.clear();
}

} // namespace

HttpServer::HttpServer(Router& router, RequestPipelineConfig pipeline_cfg)
    : impl_(std::make_shared<Impl>(router, std::move(pipeline_cfg))) {
    if (!impl_->cfg.web_dist_dir.empty()) {
        constexpr std::size_t kMinCachedBytes = 512;
        constexpr std::size_t kMaxFileBytes = 2 * 1024 * 1024;
        constexpr std::size_t kMaxWaitersPerKey = 64;
        const std::size_t max_cache_bytes = impl_->cfg.static_dist_cache_max_bytes;
        const std::size_t max_inflight_keys = std::max<std::size_t>(1, impl_->cfg.static_dist_inflight_max_keys);
        const std::size_t max_inflight_waiters = std::max<std::size_t>(1, impl_->cfg.static_dist_inflight_max_waiters);
        const std::size_t max_inflight_bytes = std::max<std::size_t>(kMaxFileBytes, impl_->cfg.static_dist_inflight_max_bytes);
        struct StaticDistAsset {
            std::uint64_t dev = 0;
            std::uint64_t ino = 0;
            std::size_t size = 0;
            std::int64_t mtime_ns = 0;
            std::string mime;
            std::string etag;
            std::vector<std::uint8_t> raw;
            std::vector<std::uint8_t> gzip;
            bool gzip_attempted = false;
            bool negotiates_gzip = true;
            mutable std::atomic<std::uint64_t> verified_epoch{0};
        };
        struct VersionedAssetKey {
            std::string rel;
            std::uint64_t dev = 0;
            std::uint64_t ino = 0;
            std::size_t size = 0;
            std::int64_t mtime_ns = 0;
            bool operator==(const VersionedAssetKey&) const noexcept = default;
        };
        struct VersionedAssetKeyHash {
            std::size_t operator()(const VersionedAssetKey& k) const noexcept {
                std::size_t h = TransparentStrHash{}(k.rel);
                auto mix = [&h](std::uint64_t v) noexcept {
                    v ^= v >> 33;
                    v *= 0xff51afd7ed558ccdULL;
                    v ^= v >> 33;
                    h ^= static_cast<std::size_t>(v) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
                };
                mix(k.dev);
                mix(k.ino);
                mix(static_cast<std::uint64_t>(k.size));
                mix(static_cast<std::uint64_t>(k.mtime_ns));
                return h;
            }
        };
        struct InflightBuild {
            std::mutex mu;
            std::condition_variable cv;
            bool done = false;
            bool cancelled = false;
            std::shared_ptr<const StaticDistAsset> result;
            std::size_t reserved_bytes = 0;
            std::size_t waiters = 0;
        };
        struct StaticDistCache {
            using AssetMap = std::unordered_map<std::string, std::shared_ptr<const StaticDistAsset>, TransparentStrHash, std::equal_to<>>;

            std::string dist_root;
            std::size_t max_cache_bytes = 64 * 1024 * 1024;
            std::size_t max_inflight_keys = 64;
            std::size_t max_inflight_waiters = 256;
            std::size_t max_inflight_bytes = 32 * 1024 * 1024;
            std::function<void(std::string_view, std::uint64_t, std::size_t)> build_hook;
            std::shared_ptr<Impl::StaticCacheCounters> counters;
            sys::DirWatcher dir_watcher;
            std::atomic<std::uint64_t> dirty_epoch{1};
            WaitFreeStripedRcu<AssetMap, 32, 8> map_rcu;
            std::mutex writer_mu;
            std::shared_ptr<const AssetMap> canonical_map = std::make_shared<AssetMap>();
            StaticDistCacheBudget budget;

            std::mutex inflight_mu;
            std::unordered_map<VersionedAssetKey, std::shared_ptr<InflightBuild>, VersionedAssetKeyHash> inflight;
            std::size_t inflight_bytes = 0;
            std::size_t inflight_total_waiters = 0;
            bool shutting_down = false;

            explicit StaticDistCache(std::size_t cache_limit) noexcept : max_cache_bytes(cache_limit), budget(cache_limit) {}

            static bool is_compressible_ext(std::string_view p) noexcept {
                return p.ends_with(".js") || p.ends_with(".mjs") || p.ends_with(".css") ||
                       p.ends_with(".html") || p.ends_with(".svg") || p.ends_with(".json") ||
                       p.ends_with(".wasm") || p.ends_with(".webmanifest") ||
                       p.ends_with(".xml") || p.ends_with(".txt") || p.ends_with(".map");
            }

            void cancel_all_inflight() noexcept {
                std::vector<std::shared_ptr<InflightBuild>> active;
                {
                    std::lock_guard lk(inflight_mu);
                    shutting_down = true;
                    active.reserve(inflight.size());
                    for (auto& [_, entry] : inflight) active.push_back(entry);
                }
                for (auto& entry : active) {
                    {
                        std::lock_guard elk(entry->mu);
                        entry->cancelled = true;
                    }
                    entry->cv.notify_all();
                }
            }

            std::string parent_dir_for(std::string_view rel) const {
                const auto slash = rel.rfind('/');
                if (slash == std::string_view::npos) return dist_root;
                std::string out;
                out.reserve(dist_root.size() + 1 + slash);
                out.append(dist_root);
                if (!out.empty() && out.back() != '/') out.push_back('/');
                out.append(rel.data(), slash);
                return out;
            }

            bool watch_dir_locked(std::string_view dir_path) noexcept {
                return dir_watcher.valid() && dir_watcher.watch_dir(dir_path);
            }

            void sync_dirty_watcher() noexcept {
                if (!dir_watcher.valid()) return;
                if (!dir_watcher.has_pending_nonblocking()) return;
                std::lock_guard lk(writer_mu);
                if (!dir_watcher.has_pending_nonblocking()) return;
                // Bump dirty_epoch BEFORE draining kernel events so no concurrent reactor can observe
                // a cleared watcher while still comparing against the stale epoch!
                dirty_epoch.fetch_add(1, std::memory_order_seq_cst);
                (void)dir_watcher.poll_dirty();
            }

            std::shared_ptr<const StaticDistAsset> build_asset(
                std::string_view rel, sys::RegularFile& opened, std::uint64_t epoch, bool compress) const {
                if (counters) counters->reads.fetch_add(1, std::memory_order_relaxed);
                auto raw = opened.file.read_all(kMaxFileBytes);
                if (raw.size() != opened.size) return nullptr;
                auto asset = std::make_shared<StaticDistAsset>();
                asset->dev = opened.dev;
                asset->ino = opened.ino;
                asset->size = opened.size;
                asset->mtime_ns = opened.mtime_ns;
                asset->mime = std::string(guess_static_mime(rel));
                if (counters) counters->hashes.fetch_add(1, std::memory_order_relaxed);
                const auto dig = crypto::Sha256::hash(raw);
                asset->etag = "W/\"" + to_lower_hex(std::span<const std::uint8_t>(dig.data(), 12)) + "\"";
                asset->negotiates_gzip = true;
                if (compress) {
                    if (counters) counters->gzips.fetch_add(1, std::memory_order_relaxed);
                    auto gz = zip::gzip_compress(raw, 6);
                    if (!gz.empty() && gz.size() + 64 < raw.size()) {
                        asset->gzip = std::move(gz);
                    }
                    asset->gzip_attempted = true;
                }
                asset->raw = std::move(raw);
                asset->verified_epoch.store(epoch, std::memory_order_release);
                return asset;
            }

            void prewarm_dir(const sys::DirFd& dir, const std::string& prefix, int depth, AssetMap& staging) {
                if (depth > 6) return;
                const std::string cur_dir = prefix.empty() ? dist_root : (dist_root + "/" + prefix);
                const bool dir_watched = watch_dir_locked(cur_dir);
                const std::uint64_t init_epoch = dir_watched ? dirty_epoch.load(std::memory_order_relaxed) : 0;
                for (const auto& entry : dir.list_entries()) {
                    if (entry.empty() || entry[0] == '.') continue;
                    const auto st = dir.stat_no_follow(entry);
                    if (!st.exists || st.is_symlink) continue;
                    const std::string rel = prefix.empty() ? entry : (prefix + "/" + entry);
                    if (st.is_directory) {
                        if (rel == "assets/sfc" || rel == "sfc") continue;
                        try {
                            auto sub = dir.open_subdir_no_follow(entry, false);
                            prewarm_dir(sub, rel, depth + 1, staging);
                        } catch (...) {}
                        continue;
                    }
                    if (!st.is_regular || st.size < kMinCachedBytes || st.size > kMaxFileBytes ||
                        rel.starts_with("assets/sfc/") || rel.starts_with("sfc/") ||
                        !is_compressible_ext(rel)) {
                        continue;
                    }
                    if (st.size > max_cache_bytes || budget.used() > max_cache_bytes - st.size) continue;
                    try {
                        auto opened = sys::try_open_static_file(dist_root, rel);
                        if (!opened) continue;
                        if (auto asset = build_asset(rel, *opened, init_epoch, true)) {
                            const auto cost = asset->raw.size() + asset->gzip.size();
                            if (budget.try_replace(0, cost)) {
                                staging.emplace(rel, std::move(asset));
                            }
                        }
                    } catch (...) {}
                }
            }

            void evict_locked(std::string_view rel) {
                auto cur_it = canonical_map->find(rel);
                if (cur_it == canonical_map->end()) return;
                auto next_map = std::make_shared<AssetMap>(*canonical_map);
                if (counters) counters->map_copies.fetch_add(1, std::memory_order_relaxed);
                auto it = next_map->find(rel);
                if (it != next_map->end()) {
                    const auto old_cost = it->second ? it->second->raw.size() + it->second->gzip.size() : 0;
                    next_map->erase(it);
                    budget.release(old_cost);
                    canonical_map = next_map;
                    map_rcu.store(std::move(next_map));
                    if (counters) counters->rcu_publications.fetch_add(1, std::memory_order_relaxed);
                }
            }

            void retain(std::string_view rel, const std::shared_ptr<const StaticDistAsset>& fresh) {
                std::lock_guard lock(writer_mu);
                // Re-validate the current on-disk file version (no-follow) so a slow/paused builder
                // can never overwrite a newer atomic replacement, deletion, or symlink.
                auto current_file = sys::try_open_static_file(dist_root, rel);
                if (!current_file) {
                    if (counters) counters->stale_drops.fetch_add(1, std::memory_order_relaxed);
                    evict_locked(rel);
                    return;
                }
                if (current_file->dev != fresh->dev || current_file->ino != fresh->ino ||
                    current_file->size != fresh->size || current_file->mtime_ns != fresh->mtime_ns) {
                    if (counters) counters->stale_drops.fetch_add(1, std::memory_order_relaxed);
                    if (auto cur_it = canonical_map->find(rel); cur_it != canonical_map->end() && cur_it->second &&
                        (cur_it->second->dev != current_file->dev || cur_it->second->ino != current_file->ino ||
                         cur_it->second->size != current_file->size || cur_it->second->mtime_ns != current_file->mtime_ns)) {
                        evict_locked(rel);
                    }
                    return;
                }

                if (dir_watcher.valid() && dir_watcher.has_pending_nonblocking()) {
                    dirty_epoch.fetch_add(1, std::memory_order_seq_cst);
                    (void)dir_watcher.poll_dirty();
                }
                const std::uint64_t cur_epoch = dirty_epoch.load(std::memory_order_acquire);
                const bool watched = watch_dir_locked(parent_dir_for(rel));
                fresh->verified_epoch.store(watched ? cur_epoch : 0, std::memory_order_release);

                auto cur_it = canonical_map->find(rel);
                const bool existed = (cur_it != canonical_map->end());
                if (existed && cur_it->second &&
                    cur_it->second->dev == fresh->dev && cur_it->second->ino == fresh->ino &&
                    cur_it->second->size == fresh->size && cur_it->second->mtime_ns == fresh->mtime_ns) {
                    if (watched) cur_it->second->verified_epoch.store(cur_epoch, std::memory_order_release);
                    return;
                }

                const auto old_cost = (existed && cur_it->second)
                    ? (cur_it->second->raw.size() + cur_it->second->gzip.size())
                    : 0;
                const auto fresh_cost = fresh->raw.size() + fresh->gzip.size();

                // Check admission BEFORE copying AssetMap.
                if (budget.try_replace(old_cost, fresh_cost)) {
                    auto next_map = std::make_shared<AssetMap>(*canonical_map);
                    if (counters) counters->map_copies.fetch_add(1, std::memory_order_relaxed);
                    next_map->insert_or_assign(std::string(rel), fresh);
                    canonical_map = next_map;
                    map_rcu.store(std::move(next_map));
                    if (counters) counters->rcu_publications.fetch_add(1, std::memory_order_relaxed);
                    return;
                }

                if (counters) counters->admission_rejections.fetch_add(1, std::memory_order_relaxed);
                if (!existed) {
                    // Rejected new key: do not copy or republish the index!
                    return;
                }
                // Rejected replacement: invalidate stale entry so old bytes are never served.
                evict_locked(rel);
            }

            void evict(std::string_view rel) {
                {
                    const auto g = map_rcu.read_guard();
                    if (!g || g->find(rel) == g->end()) return;
                }
                std::lock_guard lock(writer_mu);
                evict_locked(rel);
            }

            std::shared_ptr<const StaticDistAsset> get_or_refresh(
                std::string_view rel, sys::RegularFile& opened, std::uint64_t cur_epoch, bool want_gzip) {
                // 1. Wait-free RCU hit check
                bool had_stale_entry = false;
                std::size_t existing_cost = 0;
                if (auto g = map_rcu.read_guard(); g) {
                    if (auto it = g->find(rel); it != g->end() && it->second) {
                        const auto& a = it->second;
                        if (a->dev == opened.dev && a->ino == opened.ino &&
                            a->size == opened.size && a->mtime_ns == opened.mtime_ns) {
                            if (a->verified_epoch.load(std::memory_order_acquire) != cur_epoch) {
                                std::lock_guard lock(writer_mu);
                                if (watch_dir_locked(parent_dir_for(rel))) {
                                    a->verified_epoch.store(cur_epoch, std::memory_order_release);
                                }
                            }
                            return a;
                        }
                        had_stale_entry = true;
                        existing_cost = a->raw.size() + a->gzip.size();
                    }
                }

                // 2. Early impossible admission check (even the raw payload alone cannot fit in the retained budget)
                bool impossible_admission = false;
                {
                    const std::size_t used = budget.used();
                    const std::size_t base = (existing_cost <= used) ? (used - existing_cost) : 0;
                    if (opened.size > max_cache_bytes || opened.size > max_cache_bytes - base) {
                        impossible_admission = true;
                    }
                }
                if (impossible_admission && had_stale_entry) {
                    // Re-verify under writer_mu and invalidate stale entry if replacement truly cannot fit!
                    std::lock_guard lock(writer_mu);
                    if (auto it = canonical_map->find(rel); it != canonical_map->end() && it->second) {
                        const auto& cur = it->second;
                        if (cur->dev == opened.dev && cur->ino == opened.ino &&
                            cur->size == opened.size && cur->mtime_ns == opened.mtime_ns) {
                            return cur;
                        }
                        const std::size_t old_cost = cur->raw.size() + cur->gzip.size();
                        const std::size_t used = budget.used();
                        const std::size_t base = (old_cost <= used) ? (used - old_cost) : 0;
                        if (opened.size > max_cache_bytes || opened.size > max_cache_bytes - base) {
                            if (counters) counters->admission_rejections.fetch_add(1, std::memory_order_relaxed);
                            evict_locked(rel);
                        } else {
                            impossible_admission = false;
                        }
                    } else {
                        const std::size_t used = budget.used();
                        impossible_admission = (opened.size > max_cache_bytes || opened.size > max_cache_bytes - used);
                    }
                }

                // 3. Singleflight coalescing by (path, dev, ino, size, mtime_ns) with bounded keys, waiters & bytes
                VersionedAssetKey vkey{std::string(rel), opened.dev, opened.ino, opened.size, opened.mtime_ns};
                std::shared_ptr<InflightBuild> entry;
                bool is_leader = false;
                bool bypass_coalesce = false;
                {
                    std::lock_guard lk(inflight_mu);
                    if (shutting_down) return nullptr;
                    if (auto it = inflight.find(vkey); it != inflight.end()) {
                        if (it->second->waiters < kMaxWaitersPerKey &&
                            inflight_total_waiters < max_inflight_waiters) {
                            entry = it->second;
                            ++entry->waiters;
                            ++inflight_total_waiters;
                            if (counters) counters->coalesced_waits.fetch_add(1, std::memory_order_relaxed);
                        } else {
                            bypass_coalesce = true;
                        }
                    } else {
                        // Re-check wait-free RCU before starting a new build in case a leader just completed!
                        if (auto g = map_rcu.read_guard(); g) {
                            if (auto rit = g->find(rel); rit != g->end() && rit->second) {
                                const auto& a = rit->second;
                                if (a->dev == opened.dev && a->ino == opened.ino &&
                                    a->size == opened.size && a->mtime_ns == opened.mtime_ns) {
                                    return a;
                                }
                            }
                        }
                        const std::size_t est_bytes = impossible_admission
                            ? opened.size
                            : (opened.size + opened.size / 2);
                        if (inflight.size() < max_inflight_keys &&
                            est_bytes <= max_inflight_bytes &&
                            inflight_bytes <= max_inflight_bytes - est_bytes) {
                            entry = std::make_shared<InflightBuild>();
                            entry->reserved_bytes = est_bytes;
                            inflight.emplace(vkey, entry);
                            inflight_bytes += est_bytes;
                            is_leader = true;
                        } else {
                            bypass_coalesce = true;
                        }
                    }
                }

                if (bypass_coalesce) {
                    if (impossible_admission && !had_stale_entry && counters) {
                        counters->admission_rejections.fetch_add(1, std::memory_order_relaxed);
                    }
                    return nullptr;
                }

                if (!is_leader) {
                    struct WaiterGuard {
                        StaticDistCache& cache;
                        std::shared_ptr<InflightBuild>& entry;
                        ~WaiterGuard() {
                            std::lock_guard lk(cache.inflight_mu);
                            if (entry->waiters > 0) --entry->waiters;
                            if (cache.inflight_total_waiters > 0) --cache.inflight_total_waiters;
                        }
                    } waiter_guard{*this, entry};

                    std::unique_lock elk(entry->mu);
                    entry->cv.wait_for(elk, std::chrono::seconds(10), [&] {
                        return entry->done || entry->cancelled;
                    });
                    return entry->done ? entry->result : nullptr;
                }

                // Leader builds the asset once, publishes/retains if admissible, then wakes all followers.
                struct LeaderGuard {
                    StaticDistCache& cache;
                    const VersionedAssetKey& key;
                    std::shared_ptr<InflightBuild>& entry;
                    std::shared_ptr<const StaticDistAsset> result;
                    bool completed = false;
                    ~LeaderGuard() {
                        {
                            std::lock_guard lk(cache.inflight_mu);
                            if (auto it = cache.inflight.find(key); it != cache.inflight.end() && it->second == entry) {
                                cache.inflight.erase(it);
                            }
                            cache.inflight_bytes = (cache.inflight_bytes >= entry->reserved_bytes)
                                ? (cache.inflight_bytes - entry->reserved_bytes)
                                : 0;
                        }
                        {
                            std::lock_guard elk(entry->mu);
                            entry->result = result;
                            entry->done = true;
                            if (!completed) entry->cancelled = true;
                        }
                        entry->cv.notify_all();
                    }
                } leader_guard{*this, vkey, entry, nullptr, false};

                if (build_hook) build_hook(rel, opened.ino, opened.size);

                // When admission is impossible for a new key, avoid compressing solely for retention on identity requests.
                const bool should_compress = !impossible_admission || want_gzip;
                auto fresh = build_asset(rel, opened, 0, should_compress);
                if (!fresh) {
                    leader_guard.completed = true;
                    return nullptr;
                }
                if (!impossible_admission) {
                    retain(rel, fresh);
                } else if (!had_stale_entry) {
                    if (counters) counters->admission_rejections.fetch_add(1, std::memory_order_relaxed);
                }
                leader_guard.result = fresh;
                leader_guard.completed = true;
                return fresh;
            }
        };

        auto cache = std::make_shared<StaticDistCache>(max_cache_bytes);
        cache->dist_root = impl_->cfg.web_dist_dir;
        cache->max_inflight_keys = max_inflight_keys;
        cache->max_inflight_waiters = max_inflight_waiters;
        cache->max_inflight_bytes = max_inflight_bytes;
        cache->build_hook = impl_->cfg.static_dist_build_hook;
        cache->counters = impl_->static_cache_counters;
        impl_->cancel_static_cache = [weak_cache = std::weak_ptr<StaticDistCache>(cache)]() {
            if (auto c = weak_cache.lock()) c->cancel_all_inflight();
        };
        impl_->static_dir_watcher_fd = cache->dir_watcher.native_fd();
        impl_->sync_static_dir_watcher = [weak_cache = std::weak_ptr<StaticDistCache>(cache)]() noexcept {
            if (auto c = weak_cache.lock()) c->sync_dirty_watcher();
        };
        if (auto root_dir = sys::DirFd::try_open_dir(cache->dist_root, false)) {
            auto initial_map = std::make_shared<StaticDistCache::AssetMap>();
            cache->prewarm_dir(*root_dir, "", 0, *initial_map);
            cache->canonical_map = initial_map;
            cache->map_rcu.store(std::move(initial_map));
        } else {
            cache->map_rcu.store(cache->canonical_map);
        }

        router.set_fallback([cache](const Request& req) -> Response {
            if (req.path == "/api" || req.path.starts_with("/api/")) {
                return Response::aeds_error(404, "Unknown API route.", {}, req.trace_id);
            }
            if (req.method != Method::Get && req.method != Method::Head) {
                return Response::text("Not found.", 404, "text/plain; charset=utf-8");
            }

            auto cache_control_for = [](std::string_view name, std::optional<std::string_view> explicit_cache)
                noexcept -> std::optional<std::string_view> {
                if (explicit_cache) return explicit_cache;
                if (name.starts_with("assets/favicon/")) return std::string_view("public, max-age=86400");
                if (name.starts_with("assets/")) return std::string_view("public, max-age=31536000, immutable");
                return std::nullopt;
            };

            // Strictly wait-free reactor-inline static asset fast path:
            // Serves clean precompressed gzip/raw + ETag/304 straight from WaitFreeStripedRcu with RcuBorrowPin
            // (0 WorkPool handoffs, 0 locks, 0 syscalls when DirWatcher fd is attached to the reactor's EventPoller,
            // 0 shared_ptr refcount bounces). Any DirWatcher mutation, uncached file, symlink, sendfile asset, or
            // assets/sfc/* defers to WorkPool.
            if (req.on_reactor_thread) {
                const int watcher_fd = cache->dir_watcher.native_fd();
                if (watcher_fd < 0 ||
                    (tls_attached_dir_watcher_fd != watcher_fd && cache->dir_watcher.has_pending_nonblocking())) {
                    return Response::defer_to_work_pool();
                }
                const std::uint64_t cur_epoch = cache->dirty_epoch.load(std::memory_order_acquire);
                auto try_serve_inline = [&](std::string_view rel_path, std::optional<std::string_view> explicit_cache)
                    -> std::optional<Response> {
                    auto name = rel_path;
                    while (name.starts_with('/')) name.remove_prefix(1);
                    if (name.empty() || name.starts_with("assets/sfc/") || name.starts_with("sfc/") ||
                        !StaticDistCache::is_compressible_ext(name)) {
                        return std::nullopt;
                    }
                    auto g = cache->map_rcu.read_guard();
                    if (!g) return std::nullopt;
                    auto it = g->find(name);
                    if (it == g->end()) return std::nullopt;
                    const StaticDistAsset* asset = it->second.get();
                    if (!asset || asset->verified_epoch.load(std::memory_order_acquire) != cur_epoch) {
                        return std::nullopt;
                    }
                    const auto cc = cache_control_for(name, explicit_cache);
                    if (const auto inm = req.header("if-none-match"); inm && *inm == asset->etag) {
                        Response r;
                        r.status = 304;
                        r.set_header("ETag", asset->etag);
                        if (cc) r.set_header("Cache-Control", *cc);
                        r.allow_dynamic_gzip = false;
                        return r;
                    }
                    const bool want_gz = !asset->gzip.empty() && req.accepts_gzip();
                    Response r;
                    r.set_content_type(asset->mime);
                    r.set_header("ETag", asset->etag);
                    if (cc) r.set_header("Cache-Control", *cc);
                    if (want_gz) {
                        r.set_header("Content-Encoding", "gzip");
                        r.set_header("Vary", "Accept-Encoding");
                        r.shared_body = asset->gzip;
                    } else {
                        if (!asset->gzip.empty()) r.set_header("Vary", "Accept-Encoding");
                        r.shared_body = asset->raw;
                    }
                    r.rcu_pin = g.detach_pin();
                    r.allow_dynamic_gzip = false;
                    return r;
                };
                if (ascii_iequals(req.path, "/favicon.ico")) {
                    for (std::string_view cand : {"favicon.ico", "assets/favicon/favicon.ico", "public/favicon.ico"}) {
                        if (auto r = try_serve_inline(cand, "public, max-age=86400")) return std::move(*r);
                    }
                    return Response::defer_to_work_pool();
                }
                const std::string_view path = req.path;
                const auto rel = path.empty() || path == "/" ? std::string_view("index.html") : path.substr(1);
                if (auto r = try_serve_inline(rel, std::nullopt)) return std::move(*r);
                return Response::defer_to_work_pool();
            }

            cache->sync_dirty_watcher();
            const std::uint64_t cur_epoch = cache->dirty_epoch.load(std::memory_order_acquire);

            auto serve = [&](std::string_view rel_path, std::optional<std::string_view> explicit_cache) -> std::optional<Response> {
                auto name = rel_path;
                while (name.starts_with('/')) name.remove_prefix(1);
                auto opened = sys::try_open_static_file(cache->dist_root, name);
                if (!opened) {
                    cache->evict(name);
                    return std::nullopt;
                }

                const auto cc = cache_control_for(name, explicit_cache);

                // For compressible non-SFC static assets (>=512 B, <=2 MiB), serve stat-validated precompressed gzip + ETag/304 from RAM!
                // Public-article SFC assets (`assets/sfc/*`) have their own explicit startup budget & admission contract
                // (docs/architecture/vue-sfc-artifacts.md); unbudgeted/deferred/disabled SFC files must use the ordinary sendfile path.
                if (opened->size >= kMinCachedBytes &&
                    opened->size <= kMaxFileBytes &&
                    !name.starts_with("assets/sfc/") &&
                    !name.starts_with("sfc/") &&
                    StaticDistCache::is_compressible_ext(name)) {
                    if (auto asset = cache->get_or_refresh(name, *opened, cur_epoch, req.accepts_gzip())) {
                        if (const auto inm = req.header("if-none-match"); inm && *inm == asset->etag) {
                            Response r;
                            r.status = 304;
                            r.set_header("ETag", asset->etag);
                            if (cc) r.set_header("Cache-Control", *cc);
                            r.allow_dynamic_gzip = false;
                            return r;
                        }
                        const bool client_accepts_gz = req.accepts_gzip();
                        Response r;
                        r.set_content_type(asset->mime);
                        r.set_header("ETag", asset->etag);
                        if (cc) r.set_header("Cache-Control", *cc);
                        if (client_accepts_gz && !asset->gzip.empty()) {
                            r.set_header("Content-Encoding", "gzip");
                            r.set_header("Vary", "Accept-Encoding");
                            r.shared_body = asset->gzip;
                            r.lifetime_guard = std::move(asset);
                        } else if (client_accepts_gz && !asset->gzip_attempted) {
                            if (cache->counters) cache->counters->gzips.fetch_add(1, std::memory_order_relaxed);
                            auto gz = zip::gzip_compress(asset->raw, 6);
                            if (!gz.empty() && gz.size() + 64 < asset->raw.size()) {
                                r.set_header("Content-Encoding", "gzip");
                                r.set_header("Vary", "Accept-Encoding");
                                r.owned_body = std::move(gz);
                            } else {
                                if (asset->negotiates_gzip) r.set_header("Vary", "Accept-Encoding");
                                r.shared_body = asset->raw;
                                r.lifetime_guard = std::move(asset);
                            }
                        } else {
                            if (!asset->gzip.empty() || asset->negotiates_gzip) {
                                r.set_header("Vary", "Accept-Encoding");
                            }
                            r.shared_body = asset->raw;
                            r.lifetime_guard = std::move(asset);
                        }
                        r.allow_dynamic_gzip = false;
                        return r;
                    }
                }

                Response r;
                r.set_content_type(guess_static_mime(rel_path));
                if (cc) r.set_header("Cache-Control", *cc);
                auto& cold = r.ensure_cold();
                cold.sendfile_length = opened->size;
                cold.sendfile_fd = std::move(opened->file);
                return r;
            };
            if (ascii_iequals(req.path, "/favicon.ico")) {
                for (std::string_view cand : {"favicon.ico", "assets/favicon/favicon.ico", "public/favicon.ico"}) {
                    if (auto r = serve(cand, "public, max-age=86400")) return std::move(*r);
                }
                return Response::text("Not found.", 404);
            }
            const std::string_view path = req.path;
            const auto rel = path.empty() || path == "/" ? std::string_view("index.html") : path.substr(1);
            if (auto r = serve(rel, std::nullopt)) return std::move(*r);
            return Response::text("Not found.", 404);
        }, RouteMetadata{RatePolicy::None, false, false, true, false, true});
    }
}

HttpServer::~HttpServer() { stop(); }

Response HttpServer::dispatch_through_pipeline(Request& req) {
    return impl_->dispatch(req);
}

HttpServerStats HttpServer::stats() const noexcept {
    if (!impl_) return {};
    return HttpServerStats{
        .requests_total = impl_->server_stats.sum(ServerStat::Requests),
        .fast_path_inline_total = impl_->server_stats.sum(ServerStat::FastInline),
        .fast_path_deferred_total = impl_->server_stats.sum(ServerStat::FastDeferred),
        .worker_pool_total = impl_->server_stats.sum(ServerStat::WorkerPool),
        .gzip_responses_total = impl_->server_stats.sum(ServerStat::GzipServed),
        .rate_limited_total = impl_->server_stats.sum(ServerStat::RateLimited),
        .slow_clients_evicted_total = impl_->server_stats.sum(ServerStat::SlowClientsEvicted),
        .h2_connections_total = impl_->server_stats.sum(ServerStat::H2Connections),
        .h2_streams_total = impl_->server_stats.sum(ServerStat::H2Streams),
        .h2_bdp_window_grows_total = impl_->server_stats.sum(ServerStat::H2BdpGrows),
        .h2_settings_adjustments_total = impl_->server_stats.sum(ServerStat::H2SettingsAdjustments),
        .h3_connections_total = impl_->server_stats.sum(ServerStat::H3Connections),
        .h3_streams_total = impl_->server_stats.sum(ServerStat::H3Streams),
        .h3_packets_in_total = impl_->server_stats.sum(ServerStat::H3PacketsIn),
        .h3_packets_out_total = impl_->server_stats.sum(ServerStat::H3PacketsOut),
        .h3_bdp_window_grows_total = impl_->server_stats.sum(ServerStat::H3BdpGrows),
        .static_cache_reads_total = impl_->static_cache_counters->reads.load(std::memory_order_relaxed),
        .static_cache_hashes_total = impl_->static_cache_counters->hashes.load(std::memory_order_relaxed),
        .static_cache_gzips_total = impl_->static_cache_counters->gzips.load(std::memory_order_relaxed),
        .static_cache_map_copies_total = impl_->static_cache_counters->map_copies.load(std::memory_order_relaxed),
        .static_cache_rcu_publications_total = impl_->static_cache_counters->rcu_publications.load(std::memory_order_relaxed),
        .static_cache_admission_rejections_total = impl_->static_cache_counters->admission_rejections.load(std::memory_order_relaxed),
        .static_cache_coalesced_waits_total = impl_->static_cache_counters->coalesced_waits.load(std::memory_order_relaxed),
        .static_cache_stale_drops_total = impl_->static_cache_counters->stale_drops.load(std::memory_order_relaxed),
        .pressure_level = impl_->current_pressure(),
        .h3_udp_shards = impl_->h3_udp_shards.load(std::memory_order_relaxed),
        .h3_active_peers = static_cast<std::uint64_t>(impl_->h3_connection_limit.active_approx()),
        .h3_forwarded_packets_total = impl_->h3_forwarded_packets.load(std::memory_order_relaxed),
        .h3_forwarding_admission_drops_total = impl_->h3_forwarding_admission_drops.load(std::memory_order_relaxed),
    };
}

void HttpServer::bind_and_start(std::string_view host, std::uint16_t port, std::size_t io_threads) {
    if (impl_->cfg.http3_reactors < 1 || impl_->cfg.http3_reactors > 4) {
        throw std::runtime_error("HTTP/3 reactor count must be an integer from 1 to 4.");
    }
    impl_->listener_fd = sys::create_nonblocking_listener(host, port, 4096);
    impl_->local_port = sys::socket_local_port(impl_->listener_fd);
    impl_->local_h3_port = 0;
    impl_->alt_svc_header.clear();
    if (io_threads == 0) {
        unsigned hw = std::thread::hardware_concurrency();
        io_threads = std::clamp<std::size_t>(hw == 0 ? 4 : hw, 2, 8);
    }

    if (impl_->cfg.enable_http3 && impl_->cfg.tls_identity) {
        const std::uint16_t req_udp_port = impl_->cfg.http3_port;
#if defined(__linux__) && defined(SO_REUSEPORT)
        bool use_udp_reuseport = impl_->cfg.http3_reactors > 1;
        const auto bind_udp = [&](std::uint16_t udp_port) {
            if (use_udp_reuseport) {
                try {
                    return sys::create_nonblocking_udp_listener(host, udp_port, true);
                } catch (...) {
                    // Fall back to one ordinary listener if the requested group
                    // cannot be established. Do not attempt to add group members.
                    use_udp_reuseport = false;
                }
            }
            return sys::create_nonblocking_udp_listener(host, udp_port, false);
        };
#else
        const auto bind_udp = [&](std::uint16_t udp_port) {
            return sys::create_nonblocking_udp_listener(host, udp_port, false);
        };
#endif
        if (req_udp_port == 0) {
            try {
                impl_->udp_fd = bind_udp(impl_->local_port);
            } catch (...) {
                if (port != 0) throw;
                impl_->udp_fd = bind_udp(0);
            }
        } else {
            impl_->udp_fd = bind_udp(req_udp_port);
        }
        impl_->local_h3_port = sys::socket_local_port(impl_->udp_fd);
        drbg::fill_random(impl_->h3_cid_route_key);
#if defined(__linux__) && defined(SO_REUSEPORT)
        if (use_udp_reuseport && impl_->local_h3_port != 0) {
            const std::size_t target_h3 = impl_->cfg.http3_reactors;
            struct sockaddr_storage first_address{};
            socklen_t first_length = sizeof(first_address);
            if (::getsockname(impl_->udp_fd, reinterpret_cast<sockaddr*>(&first_address), &first_length) == 0) {
                impl_->extra_udp_fds.reserve(target_h3 - 1);
                for (std::size_t i = 1; i < target_h3; ++i) {
                    try {
                        sys::FileFd extra(sys::create_nonblocking_udp_listener(host, impl_->local_h3_port, true));
                        struct sockaddr_storage address{};
                        socklen_t length = sizeof(address);
                        // A differently resolved listener must not be treated as
                        // another member of the original reuseport group.
                        if (::getsockname(extra.native(), reinterpret_cast<sockaddr*>(&address), &length) != 0 ||
                            length != first_length || length > sizeof(address) ||
                            std::memcmp(&address, &first_address, length) != 0) break;
                        impl_->extra_udp_fds.push_back(extra.native());
                        (void)extra.release();
                    } catch (...) {
                        break;
                    }
                }
            }
        }
#endif
        if (impl_->cfg.advertise_alt_svc && impl_->local_h3_port != 0) {
            impl_->alt_svc_header = std::format("h3=\":{}\"; ma=86400", impl_->local_h3_port);
        }
    }
    impl_->internal_stop.store(false, std::memory_order_release);
    impl_->start_work_pool();

    struct CompletedResp {
        int fd = -1;
        std::uint64_t conn_id = 0;
        std::uint32_t h2_stream_id = 0;
        bool keep_alive = true;
        std::shared_ptr<Request> req_ptr;
        Response resp;
    };

    struct CompletedTcpFileRead {
        int fd;
        std::uint64_t conn_id;
        std::uint32_t stream_id; // HTTP/1.1 uses zero, HTTP/2 stream IDs are nonzero.
        std::shared_ptr<FileRead> read;
    };

    struct CompletedTlsHandshake {
        int fd = -1;
        std::uint64_t conn_id = 0;
        std::unique_ptr<tls::Tls13TcpServer> tls;
        std::vector<std::uint8_t> wire_tx;
        bool ok = false;
    };

    static constexpr std::uint64_t kListenerEventTag = std::numeric_limits<std::uint64_t>::max() - 1ULL;
    static constexpr std::uint64_t kDirWatchEventTag = std::numeric_limits<std::uint64_t>::max() - 2ULL;
    static constexpr std::size_t kMaxAcceptBatch = 64;

    struct alignas(kCacheLine) WorkerCtx {
        sys::EventPoller poller{sys::EventPoller::WakeMode::RecheckQueues};
        int own_listener_fd = -1; // Per-reactor direct accept FD (io_threads==1 or Linux SO_REUSEPORT)
        LockFreeMpscQueue<sys::AcceptedClient> incoming_clients;
        LockFreeMpscQueue<CompletedResp> completed;
        LockFreeMpscQueue<CompletedTcpFileRead> completed_file_reads;
        LockFreeMpscQueue<CompletedTlsHandshake> completed_tls_handshakes;
        LockFreeMpscQueue<std::pair<int, std::uint64_t>> ws_flush_wakes;

        ~WorkerCtx() {
            // The fallback acceptor also owns this context. Its last batch
            // can arrive after the reactor has stopped consuming handoffs.
            incoming_clients.drain([](sys::AcceptedClient& ac) {
                if (ac.fd >= 0) sys::close_fd(ac.fd);
            });
        }
    };
    auto worker_ctxs = std::make_shared<std::vector<std::unique_ptr<WorkerCtx>>>();
    for (std::size_t i = 0; i < io_threads; ++i) {
        worker_ctxs->push_back(std::make_unique<WorkerCtx>());
    }

    // Shared-Nothing direct accept:
    // - io_threads == 1: single reactor owns listener_fd directly (zero acceptor thread, zero handoff).
    // - Linux io_threads > 1: bind per-reactor SO_REUSEPORT listeners for kernel 4-tuple RSS distribution.
    // - macOS io_threads > 1 (or fallback): central acceptor feeds wait-free LockFreeMpscQueue per reactor.
    bool direct_accept = false;
    if (io_threads == 1) {
        (*worker_ctxs)[0]->own_listener_fd = impl_->listener_fd;
        direct_accept = true;
    }
#if defined(__linux__)
    else if (io_threads > 1 && impl_->local_port != 0) {
        std::vector<int> extras;
        extras.reserve(io_threads - 1);
        try {
            for (std::size_t i = 1; i < io_threads; ++i) {
                extras.push_back(sys::create_nonblocking_listener(host, impl_->local_port, 4096));
            }
            (*worker_ctxs)[0]->own_listener_fd = impl_->listener_fd;
            for (std::size_t i = 1; i < io_threads; ++i) {
                (*worker_ctxs)[i]->own_listener_fd = extras[i - 1];
            }
            impl_->extra_listener_fds = std::move(extras);
            direct_accept = true;
        } catch (...) {
            for (int fd : extras) sys::close_fd(fd);
            extras.clear();
        }
    }
#endif

    const auto available_cpus = sys::process_affinity_cpus();
    const bool pin_capable = !available_cpus.empty() && sys::thread_affinity_available();
    const bool affinity_capable = pin_capable && available_cpus.size() >= 2;
    const bool enable_affinity = impl_->cfg.reactor_affinity == 0
        ? false
        : (impl_->cfg.reactor_affinity > 0 ? pin_capable : affinity_capable);
    const bool incoming_cpu_capable = enable_affinity && sys::socket_incoming_cpu_available();
    const bool busy_poll_capable = sys::socket_busy_poll_available();
    const bool enable_ktls_tx = impl_->cfg.enable_tcp_tls && impl_->cfg.ktls_tx != 0 && sys::ktls_tx_available();
    const bool enable_msg_zerocopy = impl_->cfg.msg_zerocopy != 0 && sys::socket_zerocopy_available();
    const auto reactor_cpus = enable_affinity ? available_cpus : std::vector<int>{};
    int busy_poll_us = 0;
    if (impl_->cfg.busy_poll_us > 0) {
        busy_poll_us = busy_poll_capable ? impl_->cfg.busy_poll_us : 0;
    } else if (impl_->cfg.busy_poll_us < 0 && busy_poll_capable && available_cpus.size() >= 2) {
        busy_poll_us = 50;
    }
    auto apply_listener_locality = [&](int fd, std::size_t idx) {
        if (fd < 0) return;
        if (incoming_cpu_capable && !reactor_cpus.empty()) {
            sys::set_socket_incoming_cpu(fd, reactor_cpus[idx % reactor_cpus.size()]);
        }
        sys::set_socket_busy_poll(fd, busy_poll_us);
    };
    apply_listener_locality(impl_->listener_fd, 0);
    for (std::size_t i = 0; i < impl_->extra_listener_fds.size(); ++i) {
        apply_listener_locality(impl_->extra_listener_fds[i], i + 1);
    }
    apply_listener_locality(impl_->udp_fd, 0);
    for (std::size_t i = 0; i < impl_->extra_udp_fds.size(); ++i) {
        apply_listener_locality(impl_->extra_udp_fds[i], i + 1);
    }

    {
        std::lock_guard lock(impl_->wake_mu);
        impl_->wake_reactors.clear();
        for (std::size_t i = 0; i < io_threads; ++i) {
            impl_->wake_reactors.push_back([worker_ctxs, i]() noexcept {
                (*worker_ctxs)[i]->poller.wake();
            });
        }
    }

    for (std::size_t wi = 0; wi < io_threads; ++wi) {
        impl_->workers.emplace_back([this, worker_ctxs, wi, reactor_cpus, busy_poll_us, enable_ktls_tx, enable_msg_zerocopy]() {
            sys::set_thread_io_priority();
            if (!reactor_cpus.empty()) {
                sys::pin_current_thread_cpu(reactor_cpus[wi % reactor_cpus.size()]);
            }
            ShardedServerStats::DedicatedScope stat_scope(
                &impl_->server_stats,
                wi < (ShardedServerStats::kMaxDedicated - 1) ? wi : ShardedServerStats::kMaxDedicated);
            auto& wctx = *(*worker_ctxs)[wi];
            std::uint64_t local_conn_seq = 1;
            const std::uint64_t reactor_id_prefix = static_cast<std::uint64_t>(wi) << 48;

            // O(1) 2-level paged direct-indexed FD table (up to 1,048,576 FDs with zero hash-map cliff) + ConnState freelist
            constexpr std::size_t kPageBits = 12;
            constexpr std::size_t kPageSize = 1u << kPageBits;
            constexpr std::size_t kMaxPages = 256;
            constexpr std::size_t kMaxConnFreePool = 256;
            constexpr std::size_t kMaxH2FreePool = 16;
            constexpr std::size_t kMaxTlsFreePool = 32;
            constexpr std::size_t kMaxReqFreePool = 64;
            struct FlatConnTable {
                std::vector<std::unique_ptr<std::array<std::unique_ptr<ConnState>, kPageSize>>> pages;
                std::unordered_map<int, std::unique_ptr<ConnState>> overflow;
                std::vector<int> active_fds;
                std::vector<std::unique_ptr<ConnState>> free_pool;
                std::vector<std::unique_ptr<H2ConnState>> h2_free_pool;
                std::vector<std::unique_ptr<tls::Tls13TcpServer>> tls_free_pool;
                ConnState* lru_head = nullptr;
                ConnState* lru_tail = nullptr;
                ConnState* hdr_head = nullptr;
                ConnState* hdr_tail = nullptr;
                ConnState* h2_head = nullptr;
                ConnState* h2_tail = nullptr;

                void link_lru_tail(ConnState& cs) noexcept {
                    cs.lru_prev = lru_tail;
                    cs.lru_next = nullptr;
                    if (lru_tail) lru_tail->lru_next = &cs;
                    else lru_head = &cs;
                    lru_tail = &cs;
                    cs.in_lru_list = true;
                }

                void unlink_lru(ConnState& cs) noexcept {
                    if (!cs.in_lru_list) return;
                    if (cs.lru_prev) cs.lru_prev->lru_next = cs.lru_next;
                    else lru_head = cs.lru_next;
                    if (cs.lru_next) cs.lru_next->lru_prev = cs.lru_prev;
                    else lru_tail = cs.lru_prev;
                    cs.lru_prev = nullptr;
                    cs.lru_next = nullptr;
                    cs.in_lru_list = false;
                }

                void touch_activity(ConnState& cs, std::int64_t now_ns) noexcept {
                    cs.last_activity_ns = now_ns;
                    if (!cs.in_lru_list) {
                        link_lru_tail(cs);
                        return;
                    }
                    if (lru_tail == &cs) return;
                    unlink_lru(cs);
                    link_lru_tail(cs);
                }

                void set_header_timer(ConnState& cs, std::int64_t ts) noexcept {
                    if (ts > 0) {
                        if (cs.header_start_ns == 0) {
                            cs.header_start_ns = ts;
                            if (!cs.in_hdr_list) {
                                cs.hdr_prev = hdr_tail;
                                cs.hdr_next = nullptr;
                                if (hdr_tail) hdr_tail->hdr_next = &cs;
                                else hdr_head = &cs;
                                hdr_tail = &cs;
                                cs.in_hdr_list = true;
                            }
                        }
                    } else if (cs.header_start_ns != 0 || cs.in_hdr_list) {
                        cs.header_start_ns = 0;
                        if (cs.in_hdr_list) {
                            if (cs.hdr_prev) cs.hdr_prev->hdr_next = cs.hdr_next;
                            else hdr_head = cs.hdr_next;
                            if (cs.hdr_next) cs.hdr_next->hdr_prev = cs.hdr_prev;
                            else hdr_tail = cs.hdr_prev;
                            cs.hdr_prev = nullptr;
                            cs.hdr_next = nullptr;
                            cs.in_hdr_list = false;
                        }
                    }
                }

                void link_h2(ConnState& cs) noexcept {
                    if (cs.in_h2_list) return;
                    cs.h2_prev = h2_tail;
                    cs.h2_next = nullptr;
                    if (h2_tail) h2_tail->h2_next = &cs;
                    else h2_head = &cs;
                    h2_tail = &cs;
                    cs.in_h2_list = true;
                }

                void unlink_h2(ConnState& cs) noexcept {
                    if (!cs.in_h2_list) return;
                    if (cs.h2_prev) cs.h2_prev->h2_next = cs.h2_next;
                    else h2_head = cs.h2_next;
                    if (cs.h2_next) cs.h2_next->h2_prev = cs.h2_prev;
                    else h2_tail = cs.h2_prev;
                    cs.h2_prev = nullptr;
                    cs.h2_next = nullptr;
                    cs.in_h2_list = false;
                }

                void unlink_all(ConnState& cs) noexcept {
                    unlink_lru(cs);
                    set_header_timer(cs, 0);
                    unlink_h2(cs);
                }

                std::unique_ptr<ConnState> acquire() {
                    if (!free_pool.empty()) {
                        auto ptr = std::move(free_pool.back());
                        free_pool.pop_back();
                        return ptr;
                    }
                    return std::make_unique<ConnState>();
                }

                std::unique_ptr<H2ConnState> acquire_h2(http2::ConnectionConfig cfg) {
                    if (!h2_free_pool.empty()) {
                        auto ptr = std::move(h2_free_pool.back());
                        h2_free_pool.pop_back();
                        ptr->reset_for_reuse(std::move(cfg));
                        return ptr;
                    }
                    return std::make_unique<H2ConnState>(std::move(cfg));
                }

                std::unique_ptr<tls::Tls13TcpServer> acquire_tls(tls::TlsTcpServerConfig cfg) {
                    if (!tls_free_pool.empty()) {
                        auto ptr = std::move(tls_free_pool.back());
                        tls_free_pool.pop_back();
                        ptr->reset_for_reuse(std::move(cfg));
                        return ptr;
                    }
                    return std::make_unique<tls::Tls13TcpServer>(std::move(cfg));
                }

                ConnState* find(int fd) noexcept {
                    if (fd < 0) return nullptr;
                    const std::size_t ufd = static_cast<std::size_t>(fd);
                    const std::size_t pi = ufd >> kPageBits;
                    if (pi < pages.size()) {
                        const auto& pg = pages[pi];
                        return pg ? (*pg)[ufd & (kPageSize - 1)].get() : nullptr;
                    }
                    if (pi >= kMaxPages) {
                        auto it = overflow.find(fd);
                        return (it != overflow.end()) ? it->second.get() : nullptr;
                    }
                    return nullptr;
                }

                ConnState& insert(std::unique_ptr<ConnState> ptr) {
                    int fd = ptr->fd;
                    ptr->active_idx = active_fds.size();
                    active_fds.push_back(fd);
                    if (fd >= 0) {
                        const std::size_t ufd = static_cast<std::size_t>(fd);
                        const std::size_t pi = ufd >> kPageBits;
                        if (pi < kMaxPages) {
                            if (pi >= pages.size()) pages.resize(pi + 1);
                            if (!pages[pi]) pages[pi] = std::make_unique<std::array<std::unique_ptr<ConnState>, kPageSize>>();
                            auto& slot = (*pages[pi])[ufd & (kPageSize - 1)];
                            slot = std::move(ptr);
                            return *slot;
                        }
                    }
                    auto [it, _] = overflow.emplace(fd, std::move(ptr));
                    return *it->second;
                }

                void erase(int fd) noexcept {
                    ConnState* cs = find(fd);
                    if (!cs) return;
                    unlink_all(*cs);
                    const std::size_t idx = cs->active_idx;
                    if (idx < active_fds.size()) {
                        int last_fd = active_fds.back();
                        active_fds[idx] = last_fd;
                        active_fds.pop_back();
                        if (last_fd != fd) {
                            if (ConnState* moved = find(last_fd)) moved->active_idx = idx;
                        }
                    }
                    std::unique_ptr<ConnState> recycled;
                    if (fd >= 0) {
                        const std::size_t ufd = static_cast<std::size_t>(fd);
                        const std::size_t pi = ufd >> kPageBits;
                        if (pi < pages.size() && pages[pi]) {
                            recycled = std::move((*pages[pi])[ufd & (kPageSize - 1)]);
                        } else if (auto it = overflow.find(fd); it != overflow.end()) {
                            recycled = std::move(it->second);
                            overflow.erase(it);
                        }
                    }
                    if (recycled) {
                        if (recycled->h2 && h2_free_pool.size() < kMaxH2FreePool) {
                            recycled->h2->reset_for_reuse(http2::ConnectionConfig{});
                            h2_free_pool.push_back(std::move(recycled->h2));
                        }
                        if (recycled->tls && tls_free_pool.size() < kMaxTlsFreePool) {
                            recycled->tls->reset_for_reuse(tls::TlsTcpServerConfig{});
                            tls_free_pool.push_back(std::move(recycled->tls));
                        }
                        if (free_pool.size() < kMaxConnFreePool) {
                            recycled->reset_for_reuse();
                            free_pool.push_back(std::move(recycled));
                        }
                    }
                }
            } conns;

            std::vector<std::shared_ptr<Request>> req_free_pool;
            req_free_pool.reserve(kMaxReqFreePool);
            std::uint64_t reusable_req_owner = 0;
            auto acquire_work_req = [&](Request& src) -> std::shared_ptr<Request> {
                reusable_req_owner = 0;
                if (!req_free_pool.empty()) {
                    auto ptr = std::move(req_free_pool.back());
                    req_free_pool.pop_back();
                    if (ptr && ptr.use_count() == 1) {
                        std::swap(*ptr, src);
                        return ptr;
                    }
                }
                auto ptr = std::make_shared<Request>(std::move(src));
                src = Request{};
                src.headers.reserve(16);
                src.route_params.reserve(4);
                src.trace_id.reserve(32);
                return ptr;
            };
            auto recycle_work_req = [&](std::shared_ptr<Request>& ptr) noexcept {
                if (!ptr || ptr.use_count() != 1 || req_free_pool.size() >= kMaxReqFreePool) {
                    ptr.reset();
                    return;
                }
                ptr->reset_non_headers_for_reuse();
                // Retain bounded field storage on up to 8 pooled requests (~8 KiB/reactor cap)
                // to avoid repeated header string allocations on concurrent worker handoffs,
                // while wiping all live bytes before reuse.
                auto& fields = ptr->headers;
                const auto keep = req_free_pool.size() < 8 && fields.capacity() <= 64
                    ? std::min<std::size_t>(fields.size(), 16) : 0;
                for (auto& [name, value] : fields) {
                    sec::secure_zero(name.data(), name.size());
                    sec::secure_zero(value.data(), value.size());
                    if (name.capacity() > 64) std::string{}.swap(name);
                    else name.clear();
                    if (value.capacity() > 128) std::string{}.swap(value);
                    else value.clear();
                }
                if (fields.capacity() > 64) std::vector<HeaderPair>{}.swap(fields);
                else fields.resize(keep);
                req_free_pool.push_back(std::move(ptr));
            };

            // Synchronous RX and TX reuse the same wire storage. Keep the first
            // HTTP/1 plaintext separate so an inline response cannot overwrite
            // its pipelined suffix. A read can also finish one previous record.
            using TcpTls = tls::Tls13TcpServer;
            constexpr auto record_wire = TcpTls::kMaxRecordPlaintext + TcpTls::kRecordOverhead;
            constexpr auto head_capacity = 2 * record_wire;
            auto tls_scratch = impl_->cfg.enable_tcp_tls
                ? std::make_unique_for_overwrite<std::uint8_t[]>(TcpTls::kBurstWireBytes + head_capacity) : nullptr;
            alignas(64) std::array<std::uint8_t, H2ConnState::InputCap> h2_rx_scratch{};
            constexpr std::size_t kH2PartialTierCap[3] = {4096, 16384, H2ConnState::InputCap};
            constexpr std::size_t kH2PartialMaxPerTier = 32;
            struct H2PartialPool {
                std::vector<std::unique_ptr<std::uint8_t[]>> free[3];

                static std::size_t tier_for(std::size_t n) noexcept {
                    if (n <= kH2PartialTierCap[0]) return 0;
                    if (n <= kH2PartialTierCap[1]) return 1;
                    return 2;
                }

                void release(H2ConnState& h2) noexcept {
                    if (!h2.retained) {
                        h2.retained_cap = 0;
                        return;
                    }
                    const auto tier = tier_for(h2.retained_cap == 0 ? 1 : h2.retained_cap);
                    if (h2.retained_cap == kH2PartialTierCap[tier] && free[tier].size() < kH2PartialMaxPerTier) {
                        free[tier].push_back(std::move(h2.retained));
                    } else {
                        h2.retained.reset();
                    }
                    h2.retained_cap = 0;
                }

                [[nodiscard]] bool retain(H2ConnState& h2, const std::uint8_t* src, std::size_t n) {
                    if (n == 0) {
                        release(h2);
                        h2.input_end = 0;
                        h2.consumed = 0;
                        return true;
                    }
                    if (n > H2ConnState::InputCap || src == nullptr) return false;
                    const auto tier = tier_for(n);
                    const auto cap = kH2PartialTierCap[tier];
                    if (!h2.retained || h2.retained_cap < n) {
                        release(h2);
                        if (!free[tier].empty()) {
                            h2.retained = std::move(free[tier].back());
                            free[tier].pop_back();
                        } else {
                            h2.retained = std::make_unique_for_overwrite<std::uint8_t[]>(cap);
                        }
                        h2.retained_cap = static_cast<std::uint32_t>(cap);
                    }
                    std::memcpy(h2.retained.get(), src, n);
                    h2.consumed = 0;
                    h2.input_end = n;
                    return true;
                }

                [[nodiscard]] bool load(H2ConnState& h2, std::uint8_t* scratch) noexcept {
                    if (h2.input_end < h2.consumed || h2.input_end > H2ConnState::InputCap) return false;
                    const auto n = h2.input_end - h2.consumed;
                    if (n == 0) {
                        release(h2);
                        h2.input_end = 0;
                        h2.consumed = 0;
                        return true;
                    }
                    if (!h2.retained || h2.retained_cap < h2.input_end) return false;
                    std::memcpy(scratch, h2.retained.get() + h2.consumed, n);
                    h2.consumed = 0;
                    h2.input_end = n;
                    return true;
                }
            } h2_partial_pool;
            struct TlsHttpInput {
                std::uint8_t* data;
                std::size_t used = 0;
                ~TlsHttpInput() { if (used) sec::secure_zero(data, used); }
                [[nodiscard]] std::string_view view() const noexcept {
                    return {reinterpret_cast<const char*>(data), used};
                }
            };
            std::vector<int> evict_fds;
            std::vector<int> graceful_h2_fds;
            evict_fds.reserve(32);
            graceful_h2_fds.reserve(32);
            ServerPressureLevel last_pushed_pressure = ServerPressureLevel::Normal;
            bool pressure_converged = true;
            std::int64_t last_pressure_change_ns = 0;

            // Min-heap of active file send timers, including HTTP/2 read-admission retries.
            struct PacedEntry {
                std::int64_t due_ns = 0;
                int fd = -1;
                std::uint64_t conn_id = 0;
                bool operator>(const PacedEntry& o) const noexcept { return due_ns > o.due_ns; }
            };
            std::priority_queue<PacedEntry, std::vector<PacedEntry>, std::greater<PacedEntry>> paced_heap;

            const std::int64_t hdr_timeout_ns = static_cast<std::int64_t>(std::max(50, impl_->cfg.header_read_timeout_ms)) * 1'000'000LL;
            const std::int64_t idle_ka_ns = static_cast<std::int64_t>(std::max(100, impl_->cfg.idle_keepalive_timeout_ms)) * 1'000'000LL;
            const std::int64_t write_stall_ns = static_cast<std::int64_t>(std::max(100, impl_->cfg.write_stall_timeout_ms)) * 1'000'000LL;
            const std::int64_t min_to_ns = std::min({hdr_timeout_ns, idle_ka_ns, write_stall_ns});
            const std::int64_t sweep_interval_ns = std::clamp<std::int64_t>(min_to_ns / 4, 20'000'000LL, 1'000'000'000LL);
            std::int64_t last_sweep_ns = monotonic_ns();

            std::array<sys::EventPoller::Event, 128> evs{};
            std::array<std::uint8_t, 16384> rbuf{};

            auto set_interest = [&](ConnState& cs, bool want_r, bool want_w) {
                if (cs.want_read == want_r && cs.want_write == want_w) return;
                cs.want_read = want_r;
                cs.want_write = want_w;
                wctx.poller.queue_modify(cs.fd, static_cast<std::uint64_t>(cs.fd), want_r, want_w);
            };

            Http1UploadSlot upload_slot;
            unsigned reactor_in_flight = 0;
            auto note_handoff = [&](ConnState& cs) noexcept {
                ++cs.async_handoffs;
                ++reactor_in_flight;
            };
            auto complete_handoff = [&](ConnState* cs) noexcept {
                if (!cs || cs->async_handoffs == 0) return;
                --cs->async_handoffs;
                if (reactor_in_flight) --reactor_in_flight;
            };
            auto retire_zerocopy_response = [&](ConnState& cs) {
                if (cs.zerocopy_holds.empty()) return;
                bool pending = false;
                for (const auto& hold : cs.zerocopy_holds) {
                    if (!hold.owner) {
                        pending = true;
                        break;
                    }
                }
                if (!pending) return;
                auto owner = std::make_shared<Response>(std::move(cs.active_resp));
                for (auto& hold : cs.zerocopy_holds) {
                    if (!hold.owner) hold.owner = owner;
                }
            };
            auto release_zerocopy_range = [&](ConnState& cs, std::uint32_t start, std::uint32_t end) {
                auto in_range = [](std::uint32_t seq, std::uint32_t lo, std::uint32_t hi) noexcept {
                    return lo <= hi ? (seq >= lo && seq <= hi) : (seq >= lo || seq <= hi);
                };
                std::erase_if(cs.zerocopy_holds, [&](const ConnState::ZeroCopyHold& hold) {
                    return in_range(hold.seq, start, end);
                });
            };
            auto drain_conn_zerocopy = [&](ConnState& cs) -> bool {
                if (!cs.zerocopy && cs.zerocopy_holds.empty()) return true;
                struct Ctx {
                    ConnState* cs;
                    decltype(release_zerocopy_range)* release;
                } ctx{&cs, &release_zerocopy_range};
                const auto drained = sys::drain_zerocopy_completions(
                    cs.fd,
                    [](void* raw, std::uint32_t start, std::uint32_t end) noexcept {
                        auto* c = static_cast<Ctx*>(raw);
                        (*c->release)(*c->cs, start, end);
                    },
                    &ctx);
                return drained != sys::ZeroCopyDrain::Fatal;
            };

            auto finish_close_conn = [&](int cfd) {
                upload_slot.release(cfd);
                if (ConnState* cs = conns.find(cfd)) {
                    if (cs->async_handoffs) {
                        reactor_in_flight -= std::min(reactor_in_flight, cs->async_handoffs);
                        cs->async_handoffs = 0;
                    }
                    if (cs->h2) h2_partial_pool.release(*cs->h2);
                    if (cs->deferred_stop) cs->deferred_stop->request_stop();
                    if (cs->is_websocket && cs->ws_conn) {
                        cs->ws_conn->mark_closed();
                        if (cs->ws_handler && cs->ws_handler->on_close) {
                            try { cs->ws_handler->on_close(cs->ws_conn); } catch (...) {}
                        }
                    }
                    conns.erase(cfd);
                }
                wctx.poller.forget_closed_fd(cfd);
                sys::close_fd(cfd);
            };
            auto close_conn = [&](int cfd) {
                ConnState* cs = conns.find(cfd);
                if (!cs) {
                    finish_close_conn(cfd);
                    return;
                }
                if (cs->zerocopy || !cs->zerocopy_holds.empty()) {
                    const bool drained_ok = drain_conn_zerocopy(*cs);
                    if (!drained_ok || cs->zerocopy_holds.empty()) {
                        finish_close_conn(cfd);
                        return;
                    }
                    if (!cs->zerocopy_closing) {
                        cs->zerocopy_closing = true;
                        upload_slot.release(cfd);
                        if (cs->async_handoffs) {
                            reactor_in_flight -= std::min(reactor_in_flight, cs->async_handoffs);
                            cs->async_handoffs = 0;
                        }
                        if (cs->h2) {
                            h2_partial_pool.release(*cs->h2);
                            cs->h2.reset();
                        }
                        if (cs->deferred_stop) cs->deferred_stop->request_stop();
                        if (cs->is_websocket && cs->ws_conn) {
                            cs->ws_conn->mark_closed();
                            if (cs->ws_handler && cs->ws_handler->on_close) {
                                try { cs->ws_handler->on_close(cs->ws_conn); } catch (...) {}
                            }
                            cs->ws_conn.reset();
                            cs->ws_handler = nullptr;
                        }
                        sys::shutdown_fd(cfd);
                        set_interest(*cs, false, false);
                    }
                    return;
                }
                finish_close_conn(cfd);
            };
            auto finish_zerocopy_close = [&](ConnState& cs) {
                if (!cs.zerocopy_closing) return false;
                if (!drain_conn_zerocopy(cs) || cs.zerocopy_holds.empty()) {
                    finish_close_conn(cs.fd);
                }
                return true;
            };

            auto note_ktls_tx_bytes = [&](ConnState& cs, std::size_t bytes) noexcept {
                if (!cs.ktls_tx || bytes == 0) return;
                std::uint64_t seq = 0;
                if (sys::ktls_tx_next_seq(cs.fd, seq)) cs.ktls_tx_records = seq;
                else cs.ktls_tx_records += (bytes + TcpTls::kMaxRecordPlaintext - 1) / TcpTls::kMaxRecordPlaintext;
            };
            auto note_ktls_control = [&](ConnState& cs) noexcept {
                if (!cs.ktls_tx || !cs.tls) return;
                if (const auto type = cs.tls->take_ktls_tx_control_type()) cs.ktls_record_type = type;
            };
            auto maybe_ktls_rekey = [&](ConnState& cs) -> bool {
                if (!cs.ktls_tx || !cs.tls || !cs.tls->take_ktls_tx_rekey()) return true;
                tls::KtlsTxKeys keys;
                if (!cs.tls->export_ktls_tx_keys(keys)) return false;
                sys::KtlsTxMaterial material;
                material.cipher = keys.cipher;
                material.key = std::span<const std::uint8_t>(keys.key.data(), keys.key_len);
                material.iv = keys.iv;
                material.seq = keys.seq;
                const bool ok = sys::update_ktls_tx(cs.fd, material);
                keys.wipe();
                if (!ok) return false;
                cs.ktls_tx_records = 0;
                return true;
            };
            auto maybe_enable_ktls = [&](ConnState& cs) -> bool {
                if (!enable_ktls_tx || !cs.tls || cs.ktls_tx || !cs.tls->is_complete() || cs.wire_pending()) {
                    return true;
                }
                tls::KtlsTxKeys keys;
                if (!cs.tls->export_ktls_tx_keys(keys)) return true;
                sys::KtlsTxMaterial material;
                material.cipher = keys.cipher;
                material.key = std::span<const std::uint8_t>(keys.key.data(), keys.key_len);
                material.iv = keys.iv;
                material.seq = keys.seq;
                const auto result = sys::enable_ktls_tx(cs.fd, material);
                const auto seq = keys.seq;
                keys.wipe();
                if (result == sys::KtlsTxResult::Unavailable) return true;
                if (result != sys::KtlsTxResult::Enabled) return false;
                cs.ktls_tx = true;
                cs.ktls_record_type = 23;
                cs.ktls_tx_records = seq;
                cs.tls->set_ktls_tx_offload(true);
                return true;
            };

            auto flush_wire_tx = [&](ConnState& cs, std::int64_t now_ns) -> int {
                while (cs.wire_pending()) {
                    bool wb = false;
                    const auto pending = std::span<const std::uint8_t>(
                        cs.wire_tx.data() + cs.wire_sent, cs.wire_tx.size() - cs.wire_sent);
                    const bool control = cs.ktls_tx && cs.ktls_record_type != 23;
                    const auto n = control
                        ? sys::send_ktls_control_nonblocking(cs.fd, cs.ktls_record_type, pending, wb)
                        : sys::send_nonblocking(cs.fd, pending, wb);
                    if (n > 0) {
                        conns.touch_activity(cs, now_ns);
                        cs.wire_sent += static_cast<std::size_t>(n);
                        if (cs.ktls_tx && !control) note_ktls_tx_bytes(cs, static_cast<std::size_t>(n));
                    } else if (wb) {
                        // Amortized O(1) dead-prefix compaction prevents unbounded multi-GB growth under sustained backpressure!
                        if (cs.wire_sent >= 32768 && cs.wire_sent * 2 >= cs.wire_tx.size()) {
                            const std::size_t rem = cs.wire_tx.size() - cs.wire_sent;
                            std::memmove(cs.wire_tx.data(), cs.wire_tx.data() + cs.wire_sent, rem);
                            cs.wire_tx.resize(rem);
                            cs.wire_sent = 0;
                        }
                        return 0;
                    } else {
                        return -1;
                    }
                }
                if (cs.wire_tx.capacity() > 131072) {
                    std::vector<std::uint8_t>{}.swap(cs.wire_tx);
                } else {
                    cs.wire_tx.clear();
                }
                cs.wire_sent = 0;
                if (cs.ktls_tx) {
                    cs.ktls_record_type = 23;
                    if (!maybe_ktls_rekey(cs)) return -1;
                    if (!maybe_enable_ktls(cs)) return -1;
                } else if (!maybe_enable_ktls(cs)) {
                    return -1;
                }
                return 1;
            };

            // All older bytes must be drained first. Only the unsent suffix
            // survives the turn, including when the first send would block.
            auto send_wire = [&](ConnState& cs, std::span<const std::uint8_t> wire,
                                 std::int64_t now_ns, bool more = false) -> int {
                while (!wire.empty()) {
                    bool blocked = false;
                    const auto n = sys::send_nonblocking(cs.fd, wire, blocked, more);
                    if (n <= 0) [[unlikely]] {
                        if (!blocked) return -1;
                        cs.wire_tx.assign(wire.begin(), wire.end());
                        cs.wire_sent = 0;
                        return 0;
                    }
                    conns.touch_activity(cs, now_ns);
                    if (cs.ktls_tx && cs.ktls_record_type == 23) {
                        note_ktls_tx_bytes(cs, static_cast<std::size_t>(n));
                    }
                    wire = wire.subspan(static_cast<std::size_t>(n));
                }
                return 1;
            };

            // Call only after consuming all HTTP input. A partial TLS record
            // starts the same fixed deadline as a partial request. Neither
            // record fragments nor a transition to HTTP parsing renew it.
            auto track_tls_prefix = [&](ConnState& cs, std::int64_t now_ns) noexcept {
                if (!cs.tls || !cs.tls->is_complete() || cs.pending_request || cs.in_flight_async ||
                    cs.has_active_resp || cs.is_websocket || cs.protocol == ConnProtocol::Http2) return;
                if (cs.tls->has_partial_input()) conns.set_header_timer(cs, now_ns);
                else if (cs.header_start_ns) conns.set_header_timer(cs, 0);
            };

            auto maybe_ktls_key_update = [&](ConnState& cs, std::int64_t now_ns) -> int {
                if (!cs.ktls_tx || !cs.tls || !cs.tls->ktls_tx_needs_key_update(cs.ktls_tx_records)) return 1;
                if (cs.wire_pending()) {
                    const int pre = flush_wire_tx(cs, now_ns);
                    if (pre <= 0) return pre;
                }
                cs.tls->emit_ktls_tx_key_update(cs.wire_tx);
                note_ktls_control(cs);
                return flush_wire_tx(cs, now_ns);
            };

            auto send_tls_burst = [&](ConnState& cs, std::span<const std::span<const std::uint8_t>> parts,
                                      std::int64_t now_ns, bool more = false) -> int {
                if (!maybe_enable_ktls(cs)) return -1;
                if (cs.ktls_tx) {
                    if (cs.wire_pending()) {
                        const int pre = flush_wire_tx(cs, now_ns);
                        if (pre <= 0) return pre;
                    }
                    const int keyed = maybe_ktls_key_update(cs, now_ns);
                    if (keyed <= 0) return keyed;
                    std::size_t total = 0;
                    for (const auto& part : parts) total += part.size();
                    if (total == 0) return 1;
                    if (parts.size() == 1) return send_wire(cs, parts[0], now_ns, more);
                    std::array<sys::IoSpan, TcpTls::kBurstMaxParts> iov{};
                    std::size_t count = 0;
                    for (const auto& part : parts) {
                        if (part.empty()) continue;
                        if (count == iov.size()) return -1;
                        iov[count++] = sys::IoSpan{part.data(), part.size()};
                    }
                    std::size_t sent_total = 0;
                    while (sent_total < total) {
                        bool blocked = false;
                        const auto n = sys::writev_nonblocking(
                            cs.fd, std::span<const sys::IoSpan>(iov.data(), count), blocked);
                        if (n <= 0) {
                            if (!blocked) return -1;
                            cs.wire_tx.clear();
                            std::size_t skip = sent_total;
                            for (const auto& part : parts) {
                                if (skip >= part.size()) {
                                    skip -= part.size();
                                    continue;
                                }
                                cs.wire_tx.insert(cs.wire_tx.end(), part.begin() + static_cast<std::ptrdiff_t>(skip),
                                                  part.end());
                                skip = 0;
                            }
                            cs.wire_sent = 0;
                            cs.ktls_record_type = 23;
                            note_ktls_tx_bytes(cs, sent_total);
                            return 0;
                        }
                        conns.touch_activity(cs, now_ns);
                        sent_total += static_cast<std::size_t>(n);
                        std::size_t remain = static_cast<std::size_t>(n);
                        for (std::size_t i = 0; i < count && remain; ++i) {
                            const auto take = std::min(remain, iov[i].size);
                            iov[i].data += take;
                            iov[i].size -= take;
                            remain -= take;
                        }
                        while (count && iov[0].size == 0) {
                            for (std::size_t i = 1; i < count; ++i) iov[i - 1] = iov[i];
                            --count;
                        }
                    }
                    note_ktls_tx_bytes(cs, total);
                    return 1;
                }
                const auto size = cs.tls->encrypt_app_data_burst(parts, {tls_scratch.get(), TcpTls::kBurstWireBytes});
                if (!size) [[unlikely]] return -1;
                return send_wire(cs, {tls_scratch.get(), size}, now_ns, more);
            };

            // Return the wire byte count, zero on EOF or would-block, and -1 on failure.
            auto pump_tls_rx = [&](ConnState& cs, std::int64_t now_ns, TlsHttpInput* head = nullptr) -> int {
                if (!cs.tls) return 0;
                const bool was_complete = cs.tls->is_complete();
                // Control responses must also stay bounded if a peer stops reading.
                if (was_complete && cs.wire_tx.size() - cs.wire_sent > 2 * TcpTls::kBurstWireBytes) return -1;
                bool wb = false;
                const auto limit = cs.pending_body_size > TcpTls::kMaxRecordPlaintext
                    ? TcpTls::kBurstWireBytes : record_wire;
                const auto n = sys::recv_nonblocking(cs.fd, {tls_scratch.get(), limit}, wb);
                if (n < 0) return wb ? 0 : -1;
                if (n == 0) {
                    if (wb) return 0;
                    cs.tls_peer_eof = true;
                    return cs.tls->is_complete() ? 0 : -1;
                }
                conns.touch_activity(cs, now_ns);
                if (cs.pending_body_size > cs.in_buf.capacity()) {
                    reserve_http_input(cs, cs.in_buf.size(), TcpTls::kBurstPlaintext, &upload_slot);
                }
                const bool tx_idle = !cs.wire_pending();
                const auto wire = std::span<const std::uint8_t>(tls_scratch.get(), static_cast<std::size_t>(n));
                const bool accepted = head
                    ? cs.tls->feed_encrypted_into(wire, head->data, head->used, head_capacity, cs.in_buf, cs.wire_tx)
                    : cs.tls->feed_encrypted(wire, cs.in_buf, cs.wire_tx);
                note_ktls_control(cs);
                if (!accepted) {
                    (void)flush_wire_tx(cs, now_ns);
                    return -1;
                }
                if (cs.tls->peer_closed()) cs.tls_peer_eof = true;
                if (tx_idle && cs.wire_pending()) {
                    const int fl = flush_wire_tx(cs, now_ns);
                    if (fl < 0) return -1;
                    if (fl == 0) set_interest(cs, cs.want_read, true);
                }
                if (!cs.wire_pending() && !maybe_enable_ktls(cs)) return -1;
                if (!was_complete && cs.tls->is_complete()) {
                    if (cs.tls->negotiated_alpn() == "http/1.1" && cs.protocol == ConnProtocol::Probing) {
                        cs.protocol = ConnProtocol::Http1;
                    }
                    if (cs.in_buf.size() == cs.in_consumed) {
                        conns.set_header_timer(cs, 0);
                        if (cs.protocol == ConnProtocol::Http1 || cs.tls->negotiated_alpn().empty())
                            track_tls_prefix(cs, now_ns);
                    }
                }
                return static_cast<int>(n);
            };

            auto pump_tls_rx_h2 = [&](ConnState& cs, std::int64_t now_ns) -> int {
                if (!cs.tls || !cs.h2) return 0;
                if (cs.wire_tx.size() - cs.wire_sent > 2 * TcpTls::kBurstWireBytes) return -1;
                auto& h2 = *cs.h2;
                const auto buffered_now = h2.input_end - h2.consumed;
                if (buffered_now == 0) {
                    h2.input_end = h2.consumed = 0;
                } else if (h2.consumed > 0 && (H2ConnState::InputCap - h2.input_end) < 16384) {
                    std::memmove(h2_rx_scratch.data(), h2_rx_scratch.data() + h2.consumed, buffered_now);
                    h2.input_end = buffered_now;
                    h2.consumed = 0;
                }
                bool wb = false;
                const auto n = sys::recv_nonblocking(cs.fd, {tls_scratch.get(), TcpTls::kBurstWireBytes}, wb);
                if (n < 0) return wb ? 0 : -1;
                if (n == 0) {
                    if (wb) return 0;
                    cs.tls_peer_eof = true;
                    return 1;
                }
                conns.touch_activity(cs, now_ns);
                if (!cs.tls->feed_encrypted_into(
                        std::span<const std::uint8_t>(tls_scratch.get(), static_cast<std::size_t>(n)),
                        h2_rx_scratch.data(), h2.input_end, H2ConnState::InputCap,
                        cs.in_buf, cs.wire_tx)) {
                    note_ktls_control(cs);
                    (void)flush_wire_tx(cs, now_ns);
                    return -1;
                }
                note_ktls_control(cs);
                if (cs.tls->peer_closed()) cs.tls_peer_eof = true;
                if (!cs.wire_pending() && !maybe_enable_ktls(cs)) return -1;
                // The H2 drive below flushes new TLS control records in wire order.
                return 1;
            };

            auto flush_ws_conn = [&](ConnState& cs, std::int64_t now_ns) -> bool {
                if (!cs.ws_conn) return false;
                const int pre = cs.wire_pending() ? flush_wire_tx(cs, now_ns) : 1;
                if (pre < 0) {
                    cs.ws_conn->mark_closed();
                    return false;
                }
                if (pre == 0) return true;
                if (!cs.tls) return cs.ws_conn->flush_pending();
                if (!maybe_enable_ktls(cs)) {
                    cs.ws_conn->mark_closed();
                    return false;
                }
                const bool more_ws = cs.ktls_tx
                    ? cs.ws_conn->drain_plain_into(cs.wire_tx, 65536)
                    : cs.ws_conn->drain_into_tls(*cs.tls, cs.wire_tx, 65536);
                const int fl = flush_wire_tx(cs, now_ns);
                if (fl < 0) {
                    cs.ws_conn->mark_closed();
                    return false;
                }
                return more_ws || cs.wire_pending();
            };

            // Bound synchronous encryption per drive. Level-triggered writable
            // readiness will resume large bodies after other sockets get a turn.
            constexpr unsigned TlsBurstsPerTurn = 4;
            // Recheck the poller sooner only during real multi-socket contention
            // (not merely when idle keep-alive connections exist).
            unsigned http1_burst_limit = TlsBurstsPerTurn;
            unsigned h2_burst_limit = TlsBurstsPerTurn;
            std::int64_t last_tls_contention_ns = 0;
            auto flush_h2_output = [&](ConnState& cs, std::int64_t now_ns,
                                       unsigned* bursts_left = nullptr) -> http2::WriteResult {
                auto& h2 = *cs.h2;
                if (cs.tls && !maybe_enable_ktls(cs)) return http2::WriteResult::Failed;
                if (!cs.tls || cs.ktls_tx) {
                    if (cs.wire_pending()) {
                        const int pre = flush_wire_tx(cs, now_ns);
                        if (pre < 0) return http2::WriteResult::Failed;
                        if (pre == 0) return http2::WriteResult::Blocked;
                    }
                    if (cs.ktls_tx) {
                        const int keyed = maybe_ktls_key_update(cs, now_ns);
                        if (keyed < 0) return http2::WriteResult::Failed;
                        if (keyed == 0) return http2::WriteResult::Blocked;
                    }
                    http2::WriteResult last = http2::WriteResult::Empty;
                    for (unsigned i = 0; i < 32 && !h2.output.empty(); ++i) {
                        last = h2.output.flush_fd(cs.fd);
                        if (last == http2::WriteResult::Failed) return last;
                        if (last == http2::WriteResult::Progress) {
                            conns.touch_activity(cs, now_ns);
                            note_ktls_tx_bytes(cs, TcpTls::kMaxRecordPlaintext);
                        } else break;
                    }
                    return last;
                }
                if (cs.wire_pending()) {
                    const int pre = flush_wire_tx(cs, now_ns);
                    if (pre < 0) return http2::WriteResult::Failed;
                    if (pre == 0) return http2::WriteResult::Blocked;
                }
                static_assert(http2::OutputQueue::TlsSpanCap <= TcpTls::kBurstMaxParts);
                auto seal = [&](std::span<const http2::OutputQueue::Plaintext> parts) {
                    return send_tls_burst(cs, parts, now_ns) >= 0;
                };
                auto last = http2::WriteResult::Empty;
                for (unsigned i = 0; i < 32 && !h2.output.empty(); ++i) {
                    if (bursts_left) {
                        if (!*bursts_left) return http2::WriteResult::Blocked;
                        --*bursts_left;
                    }
                    last = h2.output.flush_tls(TcpTls::kBurstPlaintext, seal);
                    if (last != http2::WriteResult::Progress) break;
                    if (cs.wire_pending()) return http2::WriteResult::Blocked;
                }
                return last;
            };

            auto submit_tcp_file_read = [&](ConnState& cs, std::uint32_t stream_id,
                                            const std::shared_ptr<const sys::FileFd>& file,
                                            std::uint64_t offset, std::size_t length) {
                auto read = impl_->submit_file_read(file, offset, length,
                    [worker_ctxs, wi, fd = cs.fd, conn_id = cs.conn_id, stream_id](std::shared_ptr<FileRead> read) {
                        auto& dst = *(*worker_ctxs)[wi];
                        dst.completed_file_reads.push({fd, conn_id, stream_id, std::move(read)});
                        dst.poller.wake();
                    });
                if (read) note_handoff(cs);
                return read;
            };

            auto try_flush_http = [&](ConnState& cs, std::int64_t now_ns) -> bool {
                if (!cs.has_active_resp) return true;
                const auto& r = cs.active_resp;
                std::span<const std::uint8_t> body_span =
                    !r.shared_body.empty() ? r.shared_body : std::span<const std::uint8_t>(r.owned_body);

                if (cs.wire_pending()) {
                    const int pre = flush_wire_tx(cs, now_ns);
                    if (pre < 0) return false;
                    if (pre == 0) { set_interest(cs, false, true); return true; }
                }
                if (!drain_conn_zerocopy(cs)) return false;
                if (cs.tls && !maybe_enable_ktls(cs)) return false;
                if (cs.tls && !cs.ktls_tx) {
                    auto* cold = cs.active_resp.cold();
                    if (cold && cold->sendfile_fd.valid()) {
                        // Transfer descriptor ownership once. A worker may still be in pread
                        // when the reactor cancels this transfer or reuses its socket number.
                        cs.tls_file = std::make_unique<TlsFileTransfer>(std::move(cold->sendfile_fd));
                    }
                    const auto length = cs.tls_file ? cold->sendfile_length : body_span.size();
                    unsigned bursts = 0;
                    while (cs.hdr_sent < cs.resp_header_bytes.size() || cs.body_sent < length) {
                        if (bursts++ == http1_burst_limit) {
                            set_interest(cs, false, true);
                            return true;
                        }
                        const auto hdr = std::min(cs.resp_header_bytes.size() - cs.hdr_sent, TcpTls::kBurstPlaintext);
                        auto take = std::min(length - cs.body_sent, TcpTls::kBurstPlaintext - hdr);
                        bool paced = false;
                        std::span<const std::uint8_t> body;
                        if (cs.tls_file && take) {
                            auto& file = *cs.tls_file;
                            if (cs.sendfile_next_ns > now_ns || (file.read && !file.ready)) {
                                set_interest(cs, false, false);
                                return true;
                            }
                            // Revalidate after asynchronous I/O as well as before each read.
                            if (cold->sendfile_still_valid && !cold->sendfile_still_valid()) return false;
                            if (cs.body_sent < cold->sendfile_burst_bytes) {
                                take = std::min(take, cold->sendfile_burst_bytes - cs.body_sent);
                            } else if (cold->sendfile_burst_bytes && cold->sendfile_pace_bytes_per_sec) {
                                paced = true;
                                take = std::min(take, TcpTls::kMaxRecordPlaintext);
                            }
                            if (!file.read) {
                                file.read = submit_tcp_file_read(cs, 0, file.fd, cold->sendfile_offset + cs.body_sent, take);
                                if (!file.read) {
                                    cs.sendfile_next_ns = now_ns + 5'000'000LL;
                                    paced_heap.push({cs.sendfile_next_ns, cs.fd, cs.conn_id});
                                }
                                set_interest(cs, false, false);
                                return true;
                            }
                            if (file.read->length != take || file.read->received != take) return false;
                            body = {file.read->bytes.get(), take};
                        } else if (take) {
                            body = body_span.subspan(cs.body_sent, take);
                        }

                        const auto header = as_bytes(std::string_view(cs.resp_header_bytes).substr(cs.hdr_sent, hdr));
                        const std::array parts{header, body};
                        // Only hint when the next seal is synchronous. Never cork across
                        // a file read, pacing wait, reactor yield or saved short-write suffix.
                        const bool more = !cs.tls_file && bursts < http1_burst_limit && cs.body_sent + take < length;
                        const int fl = send_tls_burst(cs, parts, now_ns, more);
                        if (fl < 0) return false;
                        cs.hdr_sent += hdr;
                        cs.body_sent += take;
                        if (cs.tls_file) {
                            cs.tls_file->read.reset();
                            cs.tls_file->ready = false;
                        }
                        if (paced && cs.body_sent < length) {
                            const auto delay_ns = (static_cast<std::int64_t>(take) * 1'000'000'000LL) /
                                                  static_cast<std::int64_t>(cold->sendfile_pace_bytes_per_sec);
                            cs.sendfile_next_ns = now_ns + std::max<std::int64_t>(delay_ns, 1'000'000LL);
                            paced_heap.push({cs.sendfile_next_ns, cs.fd, cs.conn_id});
                            set_interest(cs, false, fl == 0);
                            return true;
                        }
                        if (fl == 0) { set_interest(cs, false, true); return true; }
                    }

                    cs.tls_file.reset();
                    cs.has_active_resp = false;
                    cs.active_resp = Response{};
                    if (cs.resp_header_bytes.capacity() > 8192) std::string{}.swap(cs.resp_header_bytes);
                    else cs.resp_header_bytes.clear();
                    cs.hdr_sent = 0;
                    cs.body_sent = 0;
                    cs.sendfile_next_ns = 0;
                    conns.touch_activity(cs, now_ns);
                    if (!cs.keep_alive) {
                        cs.tls->append_close_notify(cs.wire_tx);
                        note_ktls_control(cs);
                        (void)flush_wire_tx(cs, now_ns);
                        return false;
                    }
                    set_interest(cs, true, false);
                    return true;
                }

                // Step 1a: Coalesce HTTP/1.1 headers + initial sendfile burst in 1 syscall (macOS sf_hdtr / Linux MSG_MORE).
                const auto* sf_cold = r.cold();
                const bool has_sf = sf_cold && sf_cold->sendfile_fd.valid();
                if (cs.ktls_tx && has_sf && cs.hdr_sent == 0 && cs.body_sent == 0) {
                    const auto st = sf_cold->sendfile_fd.fstat_info();
                    if (!st.is_regular || sf_cold->sendfile_offset > st.size ||
                        sf_cold->sendfile_length > st.size - sf_cold->sendfile_offset) {
                        return false;
                    }
                }
                while (has_sf && cs.hdr_sent < cs.resp_header_bytes.size() &&
                       cs.body_sent == 0 && sf_cold->sendfile_length > 0) {
                    if (sf_cold->sendfile_still_valid && !sf_cold->sendfile_still_valid()) return false;
                    const std::size_t hdr_rem = cs.resp_header_bytes.size() - cs.hdr_sent;
                    std::size_t to_send = sf_cold->sendfile_length;
                    if (sf_cold->sendfile_burst_bytes > 0) {
                        to_send = std::min<std::size_t>(to_send, sf_cold->sendfile_burst_bytes);
                    }
                    bool wb = false;
                    const auto sent = sys::sendfile_with_headers_nonblocking(
                        cs.fd,
                        std::span<const std::uint8_t>(
                            reinterpret_cast<const std::uint8_t*>(cs.resp_header_bytes.data()) + cs.hdr_sent,
                            hdr_rem),
                        sf_cold->sendfile_fd.native(),
                        sf_cold->sendfile_offset,
                        to_send,
                        wb);
                    if (sent > 0) {
                        conns.touch_activity(cs, now_ns);
                        const auto nsent = static_cast<std::size_t>(sent);
                        note_ktls_tx_bytes(cs, nsent);
                        if (nsent <= hdr_rem) {
                            cs.hdr_sent += nsent;
                        } else {
                            cs.hdr_sent = cs.resp_header_bytes.size();
                            cs.body_sent += (nsent - hdr_rem);
                        }
                        if (wb && (cs.hdr_sent < cs.resp_header_bytes.size() || cs.body_sent < sf_cold->sendfile_length)) {
                            set_interest(cs, false, true);
                            return true;
                        }
                    } else if (wb) {
                        set_interest(cs, false, true);
                        return true;
                    } else {
                        return false;
                    }
                }

                // Step 1b: Scatter-gather writev(header + memory body) in a single syscall.
                // Large MSG_ZEROCOPY bodies wait until headers have left so writev cannot
                // copy the payload before the zerocopy send.
                while (cs.hdr_sent < cs.resp_header_bytes.size() ||
                       (!has_sf && cs.body_sent < body_span.size())) {
                    const std::size_t body_rem = has_sf ? 0 : (body_span.size() - cs.body_sent);
                    const bool zerocopy_eligible = enable_msg_zerocopy && cs.zerocopy &&
                        !has_sf && body_span.size() >= sys::kZeroCopyMinBytes &&
                        (!cs.tls || cs.ktls_tx);
                    const bool zerocopy_body = zerocopy_eligible &&
                        cs.hdr_sent == cs.resp_header_bytes.size() &&
                        body_rem >= sys::kZeroCopyMinBytes;
                    bool wb = false;
                    if (zerocopy_body) {
                        bool used_zerocopy = false;
                        const auto written = sys::send_zerocopy_nonblocking(
                            cs.fd, body_span.subspan(cs.body_sent, body_rem), wb, used_zerocopy);
                        if (written > 0) {
                            conns.touch_activity(cs, now_ns);
                            note_ktls_tx_bytes(cs, static_cast<std::size_t>(written));
                            cs.body_sent += static_cast<std::size_t>(written);
                            if (used_zerocopy) {
                                cs.zerocopy_holds.push_back({cs.zerocopy_seq++, {}});
                            }
                            continue;
                        }
                        if (wb) {
                            set_interest(cs, false, true);
                            return true;
                        }
                        return false;
                    }
                    std::array<sys::IoSpan, 2> iov{};
                    std::size_t iov_cnt = 0;
                    if (cs.hdr_sent < cs.resp_header_bytes.size()) {
                        iov[iov_cnt++] = sys::IoSpan{
                            reinterpret_cast<const std::uint8_t*>(cs.resp_header_bytes.data()) + cs.hdr_sent,
                            cs.resp_header_bytes.size() - cs.hdr_sent
                        };
                    }
                    if (!has_sf && cs.body_sent < body_span.size() &&
                        !(zerocopy_eligible && cs.hdr_sent < cs.resp_header_bytes.size())) {
                        iov[iov_cnt++] = sys::IoSpan{
                            body_span.data() + cs.body_sent,
                            body_span.size() - cs.body_sent
                        };
                    }
                    auto written = sys::writev_nonblocking(cs.fd, std::span<const sys::IoSpan>(iov.data(), iov_cnt), wb);
                    if (written > 0) {
                        conns.touch_activity(cs, now_ns);
                        note_ktls_tx_bytes(cs, static_cast<std::size_t>(written));
                        auto rem = static_cast<std::size_t>(written);
                        std::size_t hdr_rem = cs.resp_header_bytes.size() - cs.hdr_sent;
                        if (rem <= hdr_rem) {
                            cs.hdr_sent += rem;
                        } else {
                            cs.hdr_sent = cs.resp_header_bytes.size();
                            cs.body_sent += (rem - hdr_rem);
                        }
                    } else if (wb) {
                        set_interest(cs, false, true);
                        return true;
                    } else {
                        return false;
                    }
                }

                // Step 2: Zero-copy sendfile (with optional progressive burst+paced streaming & revocation checks)
                while (has_sf && cs.body_sent < sf_cold->sendfile_length) {
                    const bool paced = (sf_cold->sendfile_burst_bytes > 0 && sf_cold->sendfile_pace_bytes_per_sec > 0 &&
                                        cs.body_sent >= sf_cold->sendfile_burst_bytes);
                    if (paced && cs.sendfile_next_ns > now_ns) {
                        set_interest(cs, false, false);
                        return true;
                    }
                    if (sf_cold->sendfile_still_valid && !sf_cold->sendfile_still_valid()) return false;
                    std::size_t to_send = sf_cold->sendfile_length - cs.body_sent;
                    if (paced) {
                        to_send = std::min<std::size_t>(to_send, 65536);
                    } else if (sf_cold->sendfile_burst_bytes > 0 && cs.body_sent < sf_cold->sendfile_burst_bytes) {
                        to_send = std::min<std::size_t>(to_send, sf_cold->sendfile_burst_bytes - cs.body_sent);
                    }
                    bool wb = false;
                    auto sent = sys::sendfile_nonblocking(
                        cs.fd, sf_cold->sendfile_fd.native(), sf_cold->sendfile_offset + cs.body_sent, to_send, wb);
                    if (sent > 0) {
                        conns.touch_activity(cs, now_ns);
                        note_ktls_tx_bytes(cs, static_cast<std::size_t>(sent));
                        cs.body_sent += static_cast<std::size_t>(sent);
                        if (paced && cs.body_sent < sf_cold->sendfile_length) {
                            std::int64_t delay_ns =
                                (static_cast<std::int64_t>(sent) * 1'000'000'000LL) /
                                static_cast<std::int64_t>(sf_cold->sendfile_pace_bytes_per_sec);
                            cs.sendfile_next_ns = now_ns + std::max<std::int64_t>(delay_ns, 1'000'000LL);
                            paced_heap.push(PacedEntry{cs.sendfile_next_ns, cs.fd, cs.conn_id});
                            set_interest(cs, false, false);
                            return true;
                        }
                        if (wb && cs.body_sent < sf_cold->sendfile_length) {
                            set_interest(cs, false, true);
                            return true;
                        }
                    } else if (wb) {
                        set_interest(cs, false, true);
                        return true;
                    } else {
                        return false;
                    }
                }

                retire_zerocopy_response(cs);
                cs.has_active_resp = false;
                cs.active_resp = Response{};
                if (cs.resp_header_bytes.capacity() > 8192) {
                    std::string{}.swap(cs.resp_header_bytes);
                } else {
                    cs.resp_header_bytes.clear();
                }
                cs.hdr_sent = 0;
                cs.body_sent = 0;
                cs.sendfile_next_ns = 0;
                conns.touch_activity(cs, now_ns);
                if (!cs.keep_alive) {
                    if (cs.tls) {
                        cs.tls->append_close_notify(cs.wire_tx);
                        note_ktls_control(cs);
                        (void)flush_wire_tx(cs, now_ns);
                    }
                    return false;
                }
                set_interest(cs, true, false);
                return true;
            };

            // Shortest-path zero-copy direct synchronous flush for inline HTTP/1.1 responses:
            // - Fast stack header serialization directly into L1-hot tx_buf[4096] (0 std::string heap touch).
            // - Coalesces header + <=4 KiB body into ONE single sys::send_nonblocking() syscall (0 iovec overhead).
            // - Keeps resp.rcu_pin on stack (0 shared_ptr refcount atomics across cores, 0 cs.active_resp move).
            // - Only spills remaining bytes + promotes rcu_pin -> lifetime_guard on EAGAIN or sendfile.
            auto try_flush_inline_http = [&](ConnState& cs, const Request& req, Response& resp, std::int64_t now_ns) -> bool {
                if (resp.has_sendfile() || cs.wire_pending()) [[unlikely]] {
                    serialize_http_headers_into(req, resp, cs.keep_alive, cs.resp_header_bytes, impl_->alt_svc_header);
                    if (req.method == Method::Head) strip_head_body(resp);
                    resp.materialize_lifetime_guard();
                    cs.active_resp = std::move(resp);
                    cs.has_active_resp = true;
                    return try_flush_http(cs, now_ns);
                }

                alignas(64) char tx_buf[4096];
                std::size_t hdr_len = serialize_http_headers_cached(
                    cs, req, resp, cs.keep_alive, impl_->alt_svc_header, tx_buf, sizeof(tx_buf));
                const char* hdr_ptr = tx_buf;
                bool used_heap_hdr = false;
                if (hdr_len == 0) [[unlikely]] {
                    serialize_http_headers_into(req, resp, cs.keep_alive, cs.resp_header_bytes, impl_->alt_svc_header);
                    hdr_ptr = cs.resp_header_bytes.data();
                    hdr_len = cs.resp_header_bytes.size();
                    used_heap_hdr = true;
                }
                if (req.method == Method::Head) [[unlikely]] strip_head_body(resp);

                const std::span<const std::uint8_t> body_span =
                    !resp.shared_body.empty() ? resp.shared_body : std::span<const std::uint8_t>(resp.owned_body);

                if (cs.tls != nullptr) {
                    const std::size_t total_plain = hdr_len + body_span.size();
                    const std::array<std::span<const std::uint8_t>, 2> parts = {
                        std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(hdr_ptr), hdr_len),
                        body_span,
                    };
                    const std::size_t pcnt = body_span.empty() ? 1u : 2u;

                    if (total_plain <= TcpTls::kBurstPlaintext) [[likely]] {
                        const int fl = send_tls_burst(cs, std::span(parts).first(pcnt), now_ns);
                        if (used_heap_hdr) {
                            if (cs.resp_header_bytes.capacity() > 8192) std::string{}.swap(cs.resp_header_bytes);
                            else cs.resp_header_bytes.clear();
                        }
                        if (fl < 0) return false;
                        if (fl == 0) {
                            cs.resp_header_bytes.clear();
                            cs.hdr_sent = 0;
                            cs.body_sent = 0;
                            cs.active_resp = Response{};
                            cs.has_active_resp = true;
                            set_interest(cs, false, true);
                            return true;
                        }
                        if (!cs.keep_alive) {
                            cs.tls->append_close_notify(cs.wire_tx);
                            note_ktls_control(cs);
                            (void)flush_wire_tx(cs, now_ns);
                            return false;
                        }
                        set_interest(cs, true, false);
                        return true;
                    }

                    // Preserve ordering behind pending ciphertext and stream large responses progressively.
                    if (!used_heap_hdr) cs.resp_header_bytes.assign(hdr_ptr, hdr_len);
                    resp.materialize_lifetime_guard();
                    cs.active_resp = std::move(resp);
                    cs.hdr_sent = 0;
                    cs.body_sent = 0;
                    cs.has_active_resp = true;
                    return try_flush_http(cs, now_ns);
                }

                if (enable_msg_zerocopy && cs.zerocopy && body_span.size() >= sys::kZeroCopyMinBytes) {
                    if (!used_heap_hdr) cs.resp_header_bytes.assign(hdr_ptr, hdr_len);
                    resp.materialize_lifetime_guard();
                    cs.active_resp = std::move(resp);
                    cs.hdr_sent = 0;
                    cs.body_sent = 0;
                    cs.has_active_resp = true;
                    return try_flush_http(cs, now_ns);
                }

                if (!used_heap_hdr && hdr_len + body_span.size() <= sizeof(tx_buf)) [[likely]] {
                    if (!body_span.empty()) {
                        std::memcpy(tx_buf + hdr_len, body_span.data(), body_span.size());
                    }
                    const std::size_t total = hdr_len + body_span.size();
                    std::size_t sent_total = 0;
                    while (sent_total < total) {
                        bool wb = false;
                        const auto written = sys::send_nonblocking(
                            cs.fd,
                            std::span<const std::uint8_t>(
                                reinterpret_cast<const std::uint8_t*>(tx_buf) + sent_total,
                                total - sent_total),
                            wb);
                        if (written > 0) [[likely]] {
                            conns.touch_activity(cs, now_ns);
                            sent_total += static_cast<std::size_t>(written);
                        } else if (wb) {
                            if (sent_total < hdr_len) {
                                cs.resp_header_bytes.assign(tx_buf + sent_total, hdr_len - sent_total);
                                cs.hdr_sent = 0;
                                cs.body_sent = 0;
                            } else {
                                cs.resp_header_bytes.clear();
                                cs.hdr_sent = 0;
                                cs.body_sent = sent_total - hdr_len;
                            }
                            resp.materialize_lifetime_guard();
                            cs.active_resp = std::move(resp);
                            cs.has_active_resp = true;
                            set_interest(cs, false, true);
                            return true;
                        } else {
                            return false;
                        }
                    }
                    if (!cs.keep_alive) return false;
                    set_interest(cs, true, false);
                    return true;
                }

                std::size_t hdr_sent = 0;
                std::size_t body_sent = 0;
                while (hdr_sent < hdr_len || body_sent < body_span.size()) {
                    std::array<sys::IoSpan, 2> iov{};
                    std::size_t iov_cnt = 0;
                    if (hdr_sent < hdr_len) {
                        iov[iov_cnt++] = sys::IoSpan{
                            reinterpret_cast<const std::uint8_t*>(hdr_ptr) + hdr_sent,
                            hdr_len - hdr_sent
                        };
                    }
                    if (body_sent < body_span.size()) {
                        iov[iov_cnt++] = sys::IoSpan{
                            body_span.data() + body_sent,
                            body_span.size() - body_sent
                        };
                    }
                    bool wb = false;
                    const auto written = sys::writev_nonblocking(cs.fd, std::span<const sys::IoSpan>(iov.data(), iov_cnt), wb);
                    if (written > 0) [[likely]] {
                        conns.touch_activity(cs, now_ns);
                        auto rem = static_cast<std::size_t>(written);
                        const std::size_t hdr_rem = hdr_len - hdr_sent;
                        if (rem <= hdr_rem) {
                            hdr_sent += rem;
                        } else {
                            hdr_sent = hdr_len;
                            body_sent += (rem - hdr_rem);
                        }
                    } else if (wb) {
                        if (!used_heap_hdr) {
                            if (hdr_sent < hdr_len) {
                                cs.resp_header_bytes.assign(hdr_ptr + hdr_sent, hdr_len - hdr_sent);
                            } else {
                                cs.resp_header_bytes.clear();
                            }
                            cs.hdr_sent = 0;
                        } else {
                            cs.hdr_sent = hdr_sent;
                        }
                        cs.body_sent = body_sent;
                        resp.materialize_lifetime_guard();
                        cs.active_resp = std::move(resp);
                        cs.has_active_resp = true;
                        set_interest(cs, false, true);
                        return true;
                    } else {
                        return false;
                    }
                }
                if (used_heap_hdr) {
                    if (cs.resp_header_bytes.capacity() > 8192) {
                        std::string{}.swap(cs.resp_header_bytes);
                    } else {
                        cs.resp_header_bytes.clear();
                    }
                }
                if (!cs.keep_alive) return false;
                set_interest(cs, true, false);
                return true;
            };

            auto enqueue_worker_execution = [&](
                WorkerLane lane, int cfd, std::uint64_t cid, std::uint32_t h2_stream_id, bool ka,
                bool already_admitted, const std::shared_ptr<Request>& req_ptr, Router::MatchResult matched,
                const std::stop_token& cancel) {
                return impl_->enqueue_request(lane, req_ptr, matched, already_admitted, cancel,
                    [&wctx, cfd, cid, h2_stream_id, ka](std::shared_ptr<Request> request, Response&& out) {
                        wctx.completed.emplace(cfd, cid, h2_stream_id, ka, std::move(request), std::move(out));
                        wctx.poller.wake();
                    });
            };

            auto offload_to_work_pool = [&](ConnState& cs, Request& req, Router::MatchResult matched, std::int64_t now_ns, bool already_admitted, WorkerLane lane) -> bool {
                impl_->server_stats.add(ServerStat::WorkerPool);
                cs.in_flight_async = true;
                conns.touch_activity(cs, now_ns);
                std::stop_token cancel;
                cs.bulk_export_in_flight = lane == WorkerLane::BulkExport;
                cs.bulk_export_read_eof = false;
                if (matched.meta.cancellable_deferred || cs.bulk_export_in_flight) {
                    cancel = cs.deferred_stop.emplace().get_token();
                }
                // Lazy EPOLLIN disarm: keep want_read armed for non-pipelined H1 requests (saving 2 epoll_ctl/kevent
                // syscalls per WorkPool request!). Only disarm if ev_readable actually fires during in_flight_async.
                if (cs.want_write) {
                    // Keep earlier pipeline bytes and TLS control records armed.
                    set_interest(cs, true, cs.wire_pending());
                }
                req.on_reactor_thread = false;
                if (cs.bulk_export_in_flight) {
                    req.bulk_export_stop = cancel;
                    if (req.method != Method::Head) req.bulk_export_send_used = &impl_->bulk_send_budget->outstanding;
                }
                auto req_ptr = cs.pending_request ? std::move(cs.pending_request) : acquire_work_req(req);
                bool queued = enqueue_worker_execution(
                    lane, cs.fd, cs.conn_id, 0, cs.keep_alive, already_admitted,
                    req_ptr, std::move(matched), cancel);
                if (queued) note_handoff(cs);
                if (!queued) {
                    cs.deferred_stop.reset();
                    cs.in_flight_async = false;
                    cs.bulk_export_in_flight = false;
                    cs.keep_alive = false;
                    fill_trace_id_in_place(req_ptr->trace_id);
                    Response err_resp = impl_->make_pipeline_error(*req_ptr, 503,
                        lane == WorkerLane::BulkExport ? "Bulk export capacity busy." : "Server execution queue saturated.");
                    if (lane == WorkerLane::BulkExport) err_resp.set_header("Retry-After", "1");
                    const bool ok = try_flush_inline_http(cs, *req_ptr, err_resp, now_ns);
                    recycle_work_req(req_ptr);
                    return ok;
                }
                return true;
            };

            auto offload_h2_stream = [&](ConnState& cs, std::uint32_t stream_id, Request& req,
                                         Router::MatchResult matched, std::int64_t now_ns,
                                         bool already_admitted, WorkerLane lane) -> std::optional<Response> {
                auto& h2 = *cs.h2;
                if (h2.in_flight_cancels.size() >= http2::Connection::StreamCap) {
                    if (req.trace_id.empty()) fill_trace_id_in_place(req.trace_id);
                    return impl_->make_pipeline_error(req, 503,
                        lane == WorkerLane::BulkExport ? "Bulk export capacity busy." : "Server execution queue saturated.");
                }
                auto [src_ptr, inserted] = h2.in_flight_cancels.try_emplace(stream_id);
                if (!inserted) {
                    if (req.trace_id.empty()) fill_trace_id_in_place(req.trace_id);
                    return impl_->make_pipeline_error(req, 500, "Duplicate stream dispatch.");
                }
                std::stop_token cancel = src_ptr->get_token();
                impl_->server_stats.add(ServerStat::WorkerPool);
                conns.touch_activity(cs, now_ns);
                req.on_reactor_thread = false;
                if (lane == WorkerLane::BulkExport) {
                    req.bulk_export_stop = cancel;
                    if (req.method != Method::Head) req.bulk_export_send_used = &impl_->bulk_send_budget->outstanding;
                }
                auto req_ptr = acquire_work_req(req);
                if (enqueue_worker_execution(
                        lane, cs.fd, cs.conn_id, stream_id, true, already_admitted,
                        req_ptr, std::move(matched), cancel)) {
                    note_handoff(cs);
                    return std::nullopt;
                }
                h2.in_flight_cancels.erase(stream_id);
                if (req_ptr->trace_id.empty()) fill_trace_id_in_place(req_ptr->trace_id);
                Response err = impl_->make_pipeline_error(*req_ptr, 503,
                    lane == WorkerLane::BulkExport ? "Bulk export capacity busy." : "Server execution queue saturated.");
                recycle_work_req(req_ptr);
                return err;
            };

            auto drive_h2 = [&](ConnState& cs, bool readable, bool writable, std::int64_t now_ns) -> bool {
                auto& h2 = *cs.h2;
                if (!h2_partial_pool.load(h2, h2_rx_scratch.data())) return false;
                struct H2RxCommit {
                    H2PartialPool& pool;
                    H2ConnState& h2;
                    std::uint8_t* scratch;
                    bool done = false;
                    ~H2RxCommit() {
                        if (!done) {
                            try { (void)commit(); } catch (...) {}
                        }
                    }
                    bool commit() {
                        done = true;
                        if (h2.consumed >= h2.input_end) {
                            pool.release(h2);
                            h2.consumed = 0;
                            h2.input_end = 0;
                            return true;
                        }
                        return pool.retain(h2, scratch + h2.consumed, h2.input_end - h2.consumed);
                    }
                } h2_rx_commit{h2_partial_pool, h2, h2_rx_scratch.data()};
                const int fd = cs.fd;
                const auto sink = [&](auto header, auto payload, const http2::Connection::Owner& owner) {
                    return h2.output.push(header, payload, owner);
                };
                const auto read_file = [&cs, &submit_tcp_file_read](
                    std::uint32_t stream_id, const std::shared_ptr<const sys::FileFd>& file,
                    std::uint64_t offset, std::size_t length) {
                    return submit_tcp_file_read(cs, stream_id, file, offset, length);
                };
                const auto dispatch = [&](std::uint32_t stream_id, Request& request) -> std::optional<Response> {
                    impl_->server_stats.add(ServerStat::H2Streams);
                    assign_if_changed(request.remote_ip, cs.remote_ip);
                    request.remote_ipv4 = cs.remote_ipv4;
                    request.has_remote_ipv4 = cs.has_ipv4;
                    request.peer_is_loopback = cs.is_loopback;
                    if (cs.tls) {
                        assign_if_changed(request.scheme, "https");
                        request.is_https = true;
                    }
                    auto matched = impl_->router.match(request.method, request.path, request.route_params);
                    const bool can_try_inline =
                        (request.method == Method::Get || request.method == Method::Head) &&
                        request.body.empty() &&
                        matched.handler != nullptr &&
                        matched.meta.nonblocking_fast_path;
                    if (can_try_inline) {
                        request.on_reactor_thread = true;
                        ConnGcraLease* conn_lease = impl_->cfg.trust_loopback_proxy ? nullptr : &cs.gcra_lease;
                        Response resp = impl_->dispatch_internal(request, &matched, false, false, nullptr, now_ns, conn_lease);
                        request.on_reactor_thread = false;
                        if (resp.worker_lane != WorkerLane::None) {
                            impl_->server_stats.add(ServerStat::FastDeferred);
                            return offload_h2_stream(cs, stream_id, request, std::move(matched), now_ns, true, resp.worker_lane);
                        }
                        impl_->server_stats.add(ServerStat::FastInline);
                        // Keep RcuBorrowPin stack-borrowed through synchronous http2::Connection::respond();
                        // respond() promotes to lifetime_guard only if the body cannot copy into OutputQueue::copy_slab_.
                        return resp;
                    }
                    return offload_h2_stream(cs, stream_id, request, std::move(matched), now_ns, false, WorkerLane::General);
                };

                unsigned bursts_left = h2_burst_limit;
                auto flush_output = [&]() -> http2::WriteResult {
                    return flush_h2_output(cs, now_ns, &bursts_left);
                };

                // 1. Drain pending socket output if already writable
                bool write_blocked = cs.wire_pending();
                if (writable && (!h2.output.empty() || write_blocked)) {
                    const auto wr = flush_output();
                    if (wr == http2::WriteResult::Failed) return false;
                    write_blocked = wr == http2::WriteResult::Blocked;
                }

                // 2. Receive incoming bytes directly into bounded per-connection buffer (adaptive recv quantum)
                auto drain_tls_into_h2 = [&]() -> bool {
                    if (!cs.tls) return false;
                    bool drained = false;
                    while (cs.in_consumed < cs.in_buf.size()) {
                        const auto buffered_now = h2.input_end - h2.consumed;
                        if (buffered_now >= H2ConnState::InputCap) break;
                        const auto avail_room = H2ConnState::InputCap - buffered_now;
                        if (buffered_now == 0) {
                            h2.input_end = h2.consumed = 0;
                        } else if (avail_room > H2ConnState::InputCap - h2.input_end) {
                            std::memmove(h2_rx_scratch.data(), h2_rx_scratch.data() + h2.consumed, buffered_now);
                            h2.input_end = buffered_now;
                            h2.consumed = 0;
                        }
                        const auto take = std::min<std::size_t>(
                            cs.in_buf.size() - cs.in_consumed, H2ConnState::InputCap - h2.input_end);
                        if (take == 0) break;
                        std::memcpy(h2_rx_scratch.data() + h2.input_end, cs.in_buf.data() + cs.in_consumed, take);
                        h2.input_end += take;
                        cs.in_consumed += take;
                        drained = true;
                    }
                    if (cs.in_consumed == cs.in_buf.size()) {
                        cs.in_buf.clear();
                        cs.in_consumed = 0;
                    }
                    if (cs.tls_peer_eof && cs.in_consumed == cs.in_buf.size()) {
                        h2.read_eof = true;
                        if (!h2.connection.active() && h2.pending_completions.empty()) h2.closing = true;
                    }
                    return drained;
                };
                if (cs.tls) {
                    drain_tls_into_h2();
                    // Level-triggered readiness will re-arm a busy socket. Read at most one
                    // four-record burst per turn, without probing EAGAIN after a short read.
                    if (readable && !h2.closing && !h2.read_eof && !cs.tls_peer_eof &&
                        h2.output.can_accept() && cs.in_buf.empty() &&
                        h2.input_end - h2.consumed < H2ConnState::InputCap) {
                        if (pump_tls_rx_h2(cs, now_ns) < 0) return false;
                    }
                    drain_tls_into_h2();
                } else {
                    for (unsigned rpass = 0; rpass < 4 && readable && !h2.closing && !h2.read_eof && h2.output.can_accept(); ++rpass) {
                        const auto buffered = h2.input_end - h2.consumed;
                        if (buffered >= H2ConnState::InputCap) break;
                        const std::size_t desired_read = h2.connection.has_receiving_stream()
                            ? (32 * 1024)
                            : http2::DefaultMaxFramePayload;
                        const auto limit = std::min<std::size_t>(desired_read, H2ConnState::InputCap - buffered);
                        if (buffered == 0) {
                            h2.input_end = h2.consumed = 0;
                        } else if (limit > H2ConnState::InputCap - h2.input_end) {
                            std::memmove(h2_rx_scratch.data(), h2_rx_scratch.data() + h2.consumed, buffered);
                            h2.input_end = buffered;
                            h2.consumed = 0;
                        }
                        bool blocked = false;
                        const auto n = sys::recv_nonblocking(
                            fd, std::span(h2_rx_scratch).subspan(h2.input_end, limit), blocked);
                        if (n < 0 && !blocked) return false;
                        if (n == 0 && !blocked) {
                            h2.read_eof = true;
                            if (!h2.connection.active() && h2.pending_completions.empty()) h2.closing = true;
                            break;
                        }
                        if (n > 0) {
                            h2.input_end += static_cast<std::size_t>(n);
                            conns.touch_activity(cs, now_ns);
                            if (static_cast<std::size_t>(n) < limit) break;
                        }
                        if (blocked) break;
                    }
                }

                // 3. Bounded interleaved completion -> parse -> pump -> immediate flush loop.
                //    Immediate writev eliminates extra kevent/epoll round-trips on nonblocking sockets,
                //    while the round bound prevents any single large loopback transfer from starving peers.
                bool more_buffered_work = false;
                for (unsigned round = 0; round < 16; ++round) {
                    bool progressed = false;

                    // 3a. Apply ready async worker completions
                    while (!h2.closing && !h2.pending_completions.empty() && h2.output.can_accept()) {
                        auto item = std::move(h2.pending_completions.front());
                        h2.pending_completions.pop_front();
                        h2.in_flight_cancels.erase(item.stream_id);
                        progressed = true;
                        if (!h2.connection.complete(item.stream_id, std::move(item.response), sink,
                                                    {item.trace_id, item.is_https})) {
                            h2.closing = true;
                            break;
                        }
                    }

                    // 3b. Parse complete incoming HTTP/2 frames
                    bool incomplete_frame = false;
                    while (!h2.closing && h2.consumed < h2.input_end && h2.output.can_accept()) {
                        http2::FrameView frame;
                        const auto state = http2::read_frame(
                            std::span(h2_rx_scratch).subspan(h2.consumed, h2.input_end - h2.consumed),
                            http2::DefaultMaxFramePayload, frame);
                        if (state == http2::FrameState::Incomplete) {
                            incomplete_frame = true;
                            break;
                        }
                        if (state == http2::FrameState::TooLarge) {
                            h2.connection.reject_frame_size(sink);
                            h2.closing = true;
                            break;
                        }
                        h2.consumed += frame.wire_size();
                        progressed = true;
                        if (!h2.connection.accept(frame, sink, dispatch, now_ns)) {
                            h2.closing = true;
                            break;
                        }
                        if (const auto grows = h2.connection.take_bdp_window_grows(); grows > 0) {
                            impl_->server_stats.add(ServerStat::H2BdpGrows, grows);
                        }
                        // On RST_STREAM, immediately cancel any in-flight worker or queued completion.
                        constexpr std::uint8_t kRstStreamFrame = 3;
                        if (frame.type == kRstStreamFrame && frame.payload.size() == 4) {
                            h2.in_flight_cancels.cancel_and_erase(frame.stream_id);
                            for (auto pit = h2.pending_completions.begin(); pit != h2.pending_completions.end();) {
                                if (pit->stream_id == frame.stream_id) {
                                    pit = h2.pending_completions.erase(pit);
                                } else {
                                    ++pit;
                                }
                            }
                        }
                    }
                    if (h2.consumed == h2.input_end) {
                        h2.consumed = h2.input_end = 0;
                    }
                    bool tls_drained = false;
                    if (cs.tls && cs.in_consumed < cs.in_buf.size()) {
                        tls_drained = drain_tls_into_h2();
                    }

                    // Accept control frames (especially RST_STREAM) even when
                    // the earlier send stalled. Defer further DATA and writes.
                    if (write_blocked) break;

                    // 3c. Pump flow-controlled DATA frames (memory & file-backed) with adaptive frame sizing
                    while (!h2.closing) {
                        const auto frame_cap = h2.connection.recommended_data_frame_cap();
                        const auto budget = h2.output.pump_frame_budget(frame_cap);
                        if (budget == 0) break;
                        const auto n = h2.connection.pump(sink, now_ns, budget, read_file);
                        if (!n) { h2.closing = true; break; }
                        if (*n == 0) break;
                        progressed = true;
                    }

                    // 3d. Immediate nonblocking gather write
                    if (!h2.output.empty() || cs.wire_pending()) {
                        const auto wr = flush_output();
                        if (wr == http2::WriteResult::Failed) return false;
                        if (wr == http2::WriteResult::Blocked) write_blocked = true;
                    }

                    const bool has_unparsed_complete = (!h2.closing && h2.consumed < h2.input_end && (!incomplete_frame || tls_drained));
                    const bool has_more_completions = (!h2.closing && !h2.pending_completions.empty());
                    const bool has_more_data = (!h2.closing && h2.connection.has_ready_data_now(now_ns));
                    more_buffered_work = has_unparsed_complete || has_more_completions || has_more_data;
                    if (!more_buffered_work && h2.output.empty()) break;
                    if (!progressed && !more_buffered_work) break;
                }

                // Track header-block Slowloris deadline
                if (h2.connection.has_pending_headers()) {
                    conns.set_header_timer(cs, now_ns);
                } else {
                    conns.set_header_timer(cs, 0);
                }

                // Waiting reads wake via their completion queue. Pacing and admission retries use timers.
                const std::int64_t next_wake = h2.closing ? 0 : h2.connection.next_send_wake_ns(now_ns);
                if (next_wake != h2.next_send_wake_ns) {
                    h2.next_send_wake_ns = next_wake;
                    if (next_wake > 0) paced_heap.push(PacedEntry{next_wake, cs.fd, cs.conn_id});
                }

                // Finish draining connections once all active streams & queued completions finish
                if ((h2.connection.is_draining() || h2.read_eof || h2.connection.is_stopped()) &&
                    !h2.connection.active() && h2.pending_completions.empty()) {
                    h2.closing = true;
                }

                const bool tx_pending = !h2.output.empty() || cs.wire_pending();
                if (h2.closing && !tx_pending) return false;

                const bool want_r = !h2.closing && !h2.read_eof && h2.output.can_accept() &&
                    (!cs.tls || (cs.in_buf.empty() && h2.input_end - h2.consumed < H2ConnState::InputCap));
                const bool want_w = tx_pending || (!h2.closing && more_buffered_work);
                set_interest(cs, want_r, want_w);
                return h2_rx_commit.commit();
            };

            Request reusable_req;
            reusable_req.headers.reserve(16);
            reusable_req.route_params.reserve(4);
            reusable_req.trace_id.reserve(32);

            // Never wait for more requests to fill a batch. A turn owns the
            // scratch only until it sends, changes protocol or hands work off.
            std::unique_ptr<char[]> pipeline_scratch;
            struct HttpBatch {
                std::size_t bytes = 0;
                unsigned count = 0;
            };
            auto flush_batch = [&](ConnState& cs, HttpBatch& batch, std::int64_t now_ns) -> bool {
                if (!batch.bytes) return true;
                const auto bytes = as_bytes(std::string_view(pipeline_scratch.get(), batch.bytes));
                batch = {};
                const int sent = cs.tls ? send_tls_burst(cs, std::array{bytes}, now_ns)
                                        : send_wire(cs, bytes, now_ns);
                if (sent == 0) set_interest(cs, true, true);
                return sent >= 0;
            };
            auto stage_response = [&](ConnState& cs, HttpBatch& batch, const Request& req, const Response& resp) {
                if (!cs.keep_alive || cs.wire_pending() || resp.has_sendfile()) return false;
                const auto body = req.method == Method::Head ? std::span<const std::uint8_t>{} :
                    !resp.shared_body.empty() ? resp.shared_body : std::span<const std::uint8_t>(resp.owned_body);
                constexpr std::size_t limit = 4096;
                static_assert(16 * limit <= TcpTls::kBurstPlaintext);
                if (body.size() >= limit) return false;
                if (!pipeline_scratch) pipeline_scratch = std::make_unique_for_overwrite<char[]>(TcpTls::kBurstPlaintext);
                auto* dst = pipeline_scratch.get() + batch.bytes;
                const auto hdr = serialize_http_headers_cached(
                    cs, req, resp, true, impl_->alt_svc_header, dst, limit - body.size());
                if (!hdr) return false;
                if (!body.empty()) std::memcpy(dst + hdr, body.data(), body.size());
                batch.bytes += hdr + body.size();
                ++batch.count;
                return true;
            };

            auto dispatch_parsed_http1 = [&](ConnState& cs, Request& req, std::int64_t now_ns, bool& stop_loop,
                                             HttpBatch& batch, bool more) -> bool {
                if (cs.tls) {
                    assign_if_changed(req.scheme, "https");
                    req.is_https = true;
                }
                // WebSocket Upgrade (HTTP/1.1 only)
                auto upg = req.header("Upgrade");
                if (req.method == Method::Get && upg && ascii_iequals(*upg, "websocket")) [[unlikely]] {
                    if (!flush_batch(cs, batch, now_ns)) return false;
                    fill_trace_id_in_place(req.trace_id);
                    auto reject_upgrade = [&](Response response) {
                        cs.keep_alive = false;
                        cs.active_resp = std::move(response);
                        serialize_http_headers_into(req, cs.active_resp, false, cs.resp_header_bytes);
                        cs.has_active_resp = true;
                        stop_loop = true;
                        return try_flush_http(cs, now_ns);
                    };
                    if (impl_->cfg.trust_loopback_proxy) {
                        if (auto error = impl_->admit_loopback_proxy(req)) {
                            return reject_upgrade(std::move(*error));
                        }
                    }
                    bool admin_only = false;
                    const auto* wsh = impl_->router.match_websocket(req.path, admin_only);
                    auto ws_key = req.header("Sec-WebSocket-Key");
                    auto ws_ver = req.header("Sec-WebSocket-Version");
                    if (!wsh || !ws_key || !ws_ver || *ws_ver != "13" ||
                        !impl_->verify_same_origin_mutation(req, admin_only)) {
                        return reject_upgrade(impl_->make_pipeline_error(req, wsh ? 403 : 404, "WebSocket upgrade rejected."));
                    }
                    Response reject_resp;
                    if (wsh->authorize && !wsh->authorize(req, reject_resp)) {
                        impl_->apply_security_headers(req, reject_resp);
                        return reject_upgrade(std::move(reject_resp));
                    }

                    std::string accept_in = std::string(*ws_key) + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
                    auto sha1_dig = crypto::sha1(std::span<const std::uint8_t>(
                        reinterpret_cast<const std::uint8_t*>(accept_in.data()), accept_in.size()));
                    std::string accept_b64 = base64_encode(sha1_dig);
                    std::string selected_proto;
                    if (auto proto_hdr = req.header("Sec-WebSocket-Protocol"); proto_hdr && !proto_hdr->empty()) {
                        std::string_view rem = *proto_hdr;
                        while (!rem.empty()) {
                            auto comma = rem.find(',');
                            std::string_view tok = trim_ows(comma == std::string_view::npos ? rem : rem.substr(0, comma));
                            if (tok == "fsus-inbox-wake.v2") {
                                selected_proto = "fsus-inbox-wake.v2";
                                break;
                            }
                            if (comma == std::string_view::npos) break;
                            rem.remove_prefix(comma + 1);
                        }
                    }
                    std::string hs = std::format(
                        "HTTP/1.1 101 Switching Protocols\r\n"
                        "Upgrade: websocket\r\n"
                        "Connection: Upgrade\r\n"
                        "Sec-WebSocket-Accept: {}\r\n"
                        "{}"
                        "X-Fsus-Trace-Id: {}\r\n\r\n",
                        accept_b64,
                        selected_proto.empty() ? std::string{} : std::format("Sec-WebSocket-Protocol: {}\r\n", selected_proto),
                        req.trace_id);

                    cs.is_websocket = true;
                    cs.ws_handler = wsh;
                    cs.ws_conn = std::make_shared<SocketWsConn>(cs.fd, cs.conn_id, wctx.poller, wctx.ws_flush_wakes);
                    cs.ws_conn->enqueue_raw(std::span<const std::uint8_t>(
                        reinterpret_cast<const std::uint8_t*>(hs.data()), hs.size()));
                    bool still_ws = flush_ws_conn(cs, now_ns);
                    set_interest(cs, true, still_ws);
                    if (wsh->on_open) {
                        try { wsh->on_open(cs.ws_conn, req); } catch (...) {}
                    }
                    stop_loop = true;
                    return true;
                }

                // Single-pass Radix Route Match + Cooperative Non-Blocking Fast-Path / WorkPool Handoff
                auto matched = impl_->router.match(req.method, req.path, req.route_params);
                const bool can_try_inline =
                    (req.method == Method::Get || req.method == Method::Head) &&
                    matched.handler != nullptr &&
                    matched.meta.nonblocking_fast_path;

                if (can_try_inline) [[likely]] {
                    req.on_reactor_thread = true;
                    ConnGcraLease* conn_lease = impl_->cfg.trust_loopback_proxy ? nullptr : &cs.gcra_lease;
                    Response resp = impl_->dispatch_internal(req, &matched, false, false, nullptr, now_ns, conn_lease);
                    if (resp.worker_lane != WorkerLane::None) [[unlikely]] {
                        impl_->server_stats.add(ServerStat::FastDeferred);
                        stop_loop = true;
                        if (!flush_batch(cs, batch, now_ns)) return false;
                        return offload_to_work_pool(cs, req, std::move(matched), now_ns, true, resp.worker_lane);
                    }
                    impl_->server_stats.add(ServerStat::FastInline);
                    if (more || batch.bytes) {
                        if (stage_response(cs, batch, req, resp)) {
                            if (batch.count < 16) return true;
                            if (!flush_batch(cs, batch, now_ns)) return false;
                            if (cs.wire_pending()) {
                                cs.has_active_resp = true;
                                set_interest(cs, false, true);
                                stop_loop = true;
                            }
                            return true;
                        }
                        if (!flush_batch(cs, batch, now_ns)) return false;
                    }
                    if (!try_flush_inline_http(cs, req, resp, now_ns)) return false;
                    if (cs.has_active_resp) stop_loop = true;
                    return true;
                }

                stop_loop = true;
                if (!flush_batch(cs, batch, now_ns)) return false;
                return offload_to_work_pool(cs, req, std::move(matched), now_ns, false, WorkerLane::General);
            };

            auto process_http_requests = [&](ConnState& cs, std::int64_t now_ns, std::string_view borrowed = {}) -> bool {
                HttpBatch batch;
                unsigned dispatched = 0;
                auto input = borrowed.empty() ? std::string_view(cs.in_buf).substr(cs.in_consumed) : borrowed;
                while (!input.empty() && !cs.has_active_resp && !cs.in_flight_async && !cs.is_websocket) {
                    Request& req = cs.pending_request ? *cs.pending_request : reusable_req;
                    std::size_t consumed = 0;
                    ParseStep step = ParseStep::Ready;
                    if (cs.pending_request) {
                        // The header was parsed and consumed exactly once. Input starts
                        // at body byte zero, including after TLS record fragmentation.
                        const auto size = cs.pending_body_size;
                        if (input.size() < size) break;
                        if (size >= 16384) {
                            // Keep just the pipelined suffix on this connection. Move
                            // the upload into the request before crossing threads.
                            std::string suffix(input.substr(size));
                            if (!suffix.empty()) sec::secure_zero(cs.in_buf.data() + size, suffix.size());
                            cs.in_buf.resize(size);
                            req.body.adopt(std::move(cs.in_buf));
                            cs.in_buf = std::move(suffix);
                            input = cs.in_buf;
                        } else {
                            const auto part = as_bytes(input.substr(0, size));
                            req.body.assign(part.begin(), part.end());
                            consumed = size;
                        }
                        upload_slot.release(cs.fd);
                        cs.pending_body_size = 0;
                    } else {
                        const bool allow_identical_header_skip =
                            reusable_req_owner == cs.conn_id && &req == &reusable_req;
                        step = try_parse_http_view(cs, input.data(), input.size(), consumed, req,
                                                   allow_identical_header_skip);
                        if (step == ParseStep::Ready || step == ParseStep::AwaitBody) {
                            reusable_req_owner = cs.conn_id;
                        }
                        if (step == ParseStep::Incomplete || step == ParseStep::AwaitBody) {
                            if (step == ParseStep::AwaitBody) {
                                cs.pending_request = acquire_work_req(req);
                                input.remove_prefix(consumed);
                            }
                            conns.set_header_timer(cs, now_ns);
                            break;
                        }
                    }
                    conns.set_header_timer(cs, 0);
                    if (step == ParseStep::BadRequest || step == ParseStep::PayloadTooLarge) {
                        if (!flush_batch(cs, batch, now_ns)) return false;
                        cs.keep_alive = false;
                        fill_trace_id_in_place(req.trace_id);
                        const int st = (step == ParseStep::PayloadTooLarge) ? 413 : 400;
                        cs.active_resp = Response::text(st == 413 ? "Payload too large." : "Bad HTTP request.", st);
                        serialize_http_headers_into(req, cs.active_resp, false, cs.resp_header_bytes);
                        cs.has_active_resp = true;
                        return try_flush_http(cs, now_ns);
                    }
                    input.remove_prefix(consumed);
                    bool stop_loop = false;
                    if (!dispatch_parsed_http1(cs, req, now_ns, stop_loop, batch, !input.empty())) return false;
                    if (cs.pending_request) recycle_work_req(cs.pending_request);
                    if (stop_loop) break;
                    if (++dispatched == 64 && !input.empty()) {
                        // Yield even if the socket accepted every byte. The
                        // writable event drains any suffix and resumes parsing.
                        if (!flush_batch(cs, batch, now_ns)) return false;
                        cs.has_active_resp = true;
                        set_interest(cs, false, true);
                        break;
                    }
                }
                const bool drained = input.empty();
                retain_http_input(cs, input, !borrowed.empty());
                if (!flush_batch(cs, batch, now_ns)) return false;
                if (drained) track_tls_prefix(cs, now_ns);
                return true;
            };

            auto adopt_client = [&](sys::AcceptedClient&& ac, std::int64_t now_ns) {
                sys::set_socket_busy_poll(ac.fd, busy_poll_us);
                const bool zerocopy_ok = enable_msg_zerocopy && sys::enable_socket_zerocopy(ac.fd);
                auto cs_ptr = conns.acquire();
                cs_ptr->fd = ac.fd;
                cs_ptr->conn_id = reactor_id_prefix | (local_conn_seq++);
                cs_ptr->remote_ip = std::move(ac.remote_ip);
                cs_ptr->remote_ipv4 = ac.remote_ipv4;
                cs_ptr->has_ipv4 = ac.has_ipv4;
                cs_ptr->is_loopback = ac.is_loopback;
                cs_ptr->protocol = impl_->cfg.enable_http2 ? ConnProtocol::Probing : ConnProtocol::Http1;
                bool start_tls_hdr_timer = false;
                if (impl_->cfg.enable_tcp_tls && impl_->cfg.tls_identity) {
                    tls::TlsTcpServerConfig tcfg;
                    tcfg.identity = impl_->cfg.tls_identity;
                    tcfg.supported_alpns = impl_->cfg.enable_http2
                        ? std::vector<std::string>{"h2", "http/1.1"}
                        : std::vector<std::string>{"http/1.1"};
                    tcfg.pq_only = impl_->cfg.tls_pq_only;
                    cs_ptr->tls = conns.acquire_tls(std::move(tcfg));
                    start_tls_hdr_timer = true;
                }
                cs_ptr->gcra_lease = ConnGcraLease{};
                cs_ptr->gcra_lease.ip_hash = static_cast<std::uint64_t>(TransparentStrHash{}(cs_ptr->remote_ip));
                ConnState& cs = conns.insert(std::move(cs_ptr));
                cs.zerocopy = zerocopy_ok;
                conns.touch_activity(cs, now_ns);
                if (start_tls_hdr_timer) conns.set_header_timer(cs, now_ns);
                set_interest(cs, true, false);
            };

            if (wctx.own_listener_fd >= 0) {
                wctx.poller.add_or_modify(wctx.own_listener_fd, kListenerEventTag, true, false);
            }
            const int attached_dw_fd = impl_->static_dir_watcher_fd;
            if (attached_dw_fd >= 0) {
                wctx.poller.add_or_modify(attached_dw_fd, kDirWatchEventTag, true, false);
            }
            AttachedDirWatcherScope dw_scope(attached_dw_fd);

            std::int64_t now_ns = monotonic_ns();
            while (!impl_->internal_stop.load(std::memory_order_acquire)) {

                // 1. Accept handoffs from acceptor (wait-free nonblocking MPSC drain; zero mutex, zero yield!)
                if (wctx.incoming_clients.has_ready()) {
                    wctx.incoming_clients.try_drain([&](sys::AcceptedClient& ac) {
                        adopt_client(std::move(ac), now_ns);
                    });
                }

                // 2. Drain completed responses from Work Thread Pools (wait-free nonblocking MPSC; zero QoS inversion!)
                if (wctx.completed.has_ready()) {
                    wctx.completed.try_drain([&](CompletedResp& item) {
                        ConnState* cs = conns.find(item.fd);
                        if (!cs || cs->conn_id != item.conn_id) {
                            recycle_work_req(item.req_ptr);
                            return;
                        }
                        complete_handoff(cs);
                        if (cs->zerocopy_closing) {
                            recycle_work_req(item.req_ptr);
                            (void)finish_zerocopy_close(*cs);
                            return;
                        }
                        if (item.h2_stream_id != 0) {
                            if (cs->protocol != ConnProtocol::Http2 || !cs->h2 || cs->h2->closing) {
                                recycle_work_req(item.req_ptr);
                                return;
                            }
                            std::string tr = item.req_ptr ? std::move(item.req_ptr->trace_id) : std::string{};
                            const bool https = item.req_ptr ? item.req_ptr->is_https : false;
                            recycle_work_req(item.req_ptr);
                            cs->h2->pending_completions.push_back(H2PendingCompletion{
                                item.h2_stream_id,
                                std::move(tr),
                                https,
                                std::move(item.resp),
                            });
                            if (!drive_h2(*cs, false, false, now_ns)) close_conn(cs->fd);
                            return;
                        }
                        cs->in_flight_async = false;
                        cs->deferred_stop.reset();
                        cs->keep_alive = item.keep_alive && !cs->bulk_export_read_eof;
                        cs->bulk_export_in_flight = false;
                        cs->bulk_export_read_eof = false;
                        conns.touch_activity(*cs, now_ns);
                        const bool flushed = item.req_ptr
                            ? try_flush_inline_http(*cs, *item.req_ptr, item.resp, now_ns)
                            : false;
                        recycle_work_req(item.req_ptr);
                        if (!flushed) {
                            close_conn(cs->fd);
                            return;
                        }
                        if (!cs->has_active_resp && !cs->in_flight_async && cs->in_buf.size() > cs->in_consumed) {
                            if (!process_http_requests(*cs, now_ns)) {
                                close_conn(cs->fd);
                            }
                        } else {
                            track_tls_prefix(*cs, now_ns);
                        }
                    });
                }

                if (wctx.completed_tls_handshakes.has_ready()) {
                    wctx.completed_tls_handshakes.try_drain([&](CompletedTlsHandshake& item) {
                        ConnState* cs = conns.find(item.fd);
                        if (!cs || cs->conn_id != item.conn_id || !cs->tls_handshake_in_flight) {
                            if (item.tls && conns.tls_free_pool.size() < kMaxTlsFreePool) {
                                item.tls->reset_for_reuse(tls::TlsTcpServerConfig{});
                                conns.tls_free_pool.push_back(std::move(item.tls));
                            }
                            return;
                        }
                        complete_handoff(cs);
                        if (cs->zerocopy_closing) {
                            if (item.tls && conns.tls_free_pool.size() < kMaxTlsFreePool) {
                                item.tls->reset_for_reuse(tls::TlsTcpServerConfig{});
                                conns.tls_free_pool.push_back(std::move(item.tls));
                            }
                            (void)finish_zerocopy_close(*cs);
                            return;
                        }
                        cs->tls = std::move(item.tls);
                        cs->tls_handshake_in_flight = false;
                        conns.touch_activity(*cs, now_ns);
                        if (!item.wire_tx.empty()) {
                            if (!cs->wire_pending()) {
                                cs->wire_tx.swap(item.wire_tx);
                                cs->wire_sent = 0;
                            } else {
                                cs->wire_tx.insert(cs->wire_tx.end(), item.wire_tx.begin(), item.wire_tx.end());
                            }
                        }
                        const int fl = cs->wire_pending() ? flush_wire_tx(*cs, now_ns) : 1;
                        if (!item.ok || fl < 0) {
                            close_conn(cs->fd);
                            return;
                        }
                        if (!cs->tls->awaiting_client_hello() && cs->tls->has_buffered_wire_rx()) {
                            if (!cs->tls->feed_encrypted({}, cs->in_buf, cs->wire_tx)) {
                                (void)flush_wire_tx(*cs, now_ns);
                                close_conn(cs->fd);
                                return;
                            }
                            if (cs->tls->peer_closed()) cs->tls_peer_eof = true;
                            if (cs->wire_pending() && flush_wire_tx(*cs, now_ns) < 0) {
                                close_conn(cs->fd);
                                return;
                            }
                        }
                        set_interest(*cs, true, cs->wire_pending());
                    });
                }

                if (wctx.ws_flush_wakes.has_ready()) {
                    wctx.ws_flush_wakes.try_drain([&](std::pair<int, std::uint64_t>& item) {
                        ConnState* cs = conns.find(item.first);
                        if (!cs || cs->conn_id != item.second || !cs->is_websocket || !cs->ws_conn) return;
                        bool still_pending = flush_ws_conn(*cs, now_ns);
                        if (!cs->ws_conn->is_open() && !still_pending) {
                            close_conn(cs->fd);
                        } else {
                            set_interest(*cs, true, still_pending);
                        }
                    });
                }

                if (wctx.completed_file_reads.has_ready()) {
                    // Each ready connection holds at least one charged slot through this drain.
                    std::array<ConnState*, Impl::FileReadCap> ready;
                    std::size_t count = 0;
                    wctx.completed_file_reads.try_drain([&](CompletedTcpFileRead& item) {
                        ConnState* cs = conns.find(item.fd);
                        if (!cs || cs->conn_id != item.conn_id) return;
                        complete_handoff(cs);
                        if (cs->zerocopy_closing) {
                            (void)finish_zerocopy_close(*cs);
                            return;
                        }
                        if (item.stream_id == 0) {
                            if (cs->tls_file && cs->tls_file->read == item.read && !cs->tls_file->ready) {
                                cs->tls_file->ready = true;
                                ready[count++] = cs;
                            }
                            return;
                        }
                        if (!cs->h2 || cs->h2->closing) return;
                        auto& h2 = *cs->h2;
                        if (h2.connection.complete_file_read(item.stream_id, item.read) && !h2.file_read_ready_for_drive) {
                            h2.file_read_ready_for_drive = true;
                            ready[count++] = cs;
                        }
                    });
                    for (auto* cs : std::span(ready).first(count)) {
                        const auto fd = cs->fd;
                        if (cs->h2) {
                            cs->h2->file_read_ready_for_drive = false;
                            if (!drive_h2(*cs, false, false, now_ns)) close_conn(fd);
                        } else if (!try_flush_http(*cs, now_ns) || !process_http_requests(*cs, now_ns)) {
                            close_conn(fd);
                        }
                    }
                }

                // 3. O(log P) Min-Heap Flush for active file send timers (HTTP/1.1 + HTTP/2)
                while (!paced_heap.empty() && paced_heap.top().due_ns <= now_ns) {
                    PacedEntry pe = paced_heap.top();
                    paced_heap.pop();
                    ConnState* cs = conns.find(pe.fd);
                    if (!cs || cs->conn_id != pe.conn_id) continue;
                    if (cs->protocol == ConnProtocol::Http2 && cs->h2) {
                        if (cs->h2->next_send_wake_ns != pe.due_ns) continue;
                        cs->h2->next_send_wake_ns = 0;
                        if (!drive_h2(*cs, false, false, now_ns)) close_conn(pe.fd);
                        continue;
                    }
                    if (!cs->has_active_resp || cs->sendfile_next_ns != pe.due_ns) {
                        continue;
                    }
                    cs->sendfile_next_ns = 0;
                    if (!try_flush_http(*cs, now_ns) || !process_http_requests(*cs, now_ns)) {
                        close_conn(pe.fd);
                    }
                }

                // 4. Periodic Pressure Evaluation, Adaptive HTTP/2 SETTINGS, and O(expired) Intrusive LRU/Header Eviction Sweep
                if (now_ns - last_sweep_ns >= sweep_interval_ns) {
                    last_sweep_ns = now_ns;
                    const auto pressure = impl_->evaluate_pressure(now_ns);
                    if (pressure != last_pushed_pressure) {
                        last_pushed_pressure = pressure;
                        pressure_converged = false;
                        last_pressure_change_ns = now_ns;
                    }
                    std::int64_t effective_idle_ka_ns = idle_ka_ns;
                    if (impl_->cfg.adaptive_transport) {
                        if (pressure == ServerPressureLevel::High) {
                            effective_idle_ka_ns = std::min(idle_ka_ns, std::max<std::int64_t>(1'000'000'000LL, idle_ka_ns / 4));
                        } else if (pressure == ServerPressureLevel::Elevated) {
                            effective_idle_ka_ns = std::min(idle_ka_ns, std::max<std::int64_t>(1'000'000'000LL, idle_ka_ns / 2));
                        }
                    }
                    evict_fds.clear();
                    graceful_h2_fds.clear();

                    // 4a. O(expired_slowloris) intrusive header-read deadline sweep (catches dripping Slowloris attacks!)
                    for (ConnState* cs = conns.hdr_head; cs != nullptr; cs = cs->hdr_next) {
                        if ((now_ns - cs->header_start_ns) < hdr_timeout_ns) break;
                        if (!cs->is_websocket) evict_fds.push_back(cs->fd);
                    }

                    // 4b. O(expired_idle_or_stalled) intrusive LRU sweep (stops at first connection below min timeout!)
                    const std::int64_t min_activity_to = std::min(write_stall_ns, effective_idle_ka_ns);
                    for (ConnState* cs = conns.lru_head; cs != nullptr; cs = cs->lru_next) {
                        const std::int64_t idle_for = now_ns - cs->last_activity_ns;
                        if (idle_for < min_activity_to) break;
                        if (cs->is_websocket) continue;
                        if (cs->protocol == ConnProtocol::Http2 && cs->h2) {
                            auto& h2 = *cs->h2;
                            const bool tx_pending = !h2.output.empty() || cs->wire_pending();
                            if ((tx_pending || h2.connection.has_stalled_response(now_ns)) &&
                                idle_for >= write_stall_ns) {
                                evict_fds.push_back(cs->fd);
                            } else if (h2.connection.has_receiving_stream() && idle_for >= write_stall_ns) {
                                evict_fds.push_back(cs->fd);
                            } else if (!h2.connection.active() && !tx_pending && h2.pending_completions.empty() &&
                                       idle_for >= effective_idle_ka_ns) {
                                graceful_h2_fds.push_back(cs->fd);
                            }
                            continue;
                        }
                        if ((cs->has_active_resp || cs->wire_pending()) &&
                            cs->sendfile_next_ns == 0 && idle_for >= write_stall_ns) {
                            evict_fds.push_back(cs->fd);
                        } else if (!cs->has_active_resp && !cs->in_flight_async && cs->header_start_ns == 0 &&
                                   idle_for >= effective_idle_ka_ns) {
                            evict_fds.push_back(cs->fd);
                        }
                    }

                    // 4c. Adaptive HTTP/2 pressure push ONLY when pressure changed or recovery hysteresis is pending.
                    if (impl_->cfg.adaptive_transport && !pressure_converged) {
                        bool any_emitted = false;
                        for (ConnState* cs = conns.h2_head; cs != nullptr; cs = cs->h2_next) {
                            if (cs->is_websocket || !cs->h2) continue;
                            auto& h2 = *cs->h2;
                            if (h2.closing || h2.connection.is_draining() || !h2.output.can_accept()) continue;
                            bool emitted_settings = false;
                            const auto sink = [&](auto header, auto payload, const http2::Connection::Owner& owner) {
                                return h2.output.push(header, payload, owner);
                            };
                            if (!h2.connection.apply_pressure(pressure, sink, now_ns, &emitted_settings)) {
                                evict_fds.push_back(cs->fd);
                            } else if (emitted_settings) {
                                any_emitted = true;
                                impl_->server_stats.add(ServerStat::H2SettingsAdjustments);
                                const auto wr = flush_h2_output(*cs, now_ns);
                                if (wr == http2::WriteResult::Failed) {
                                    evict_fds.push_back(cs->fd);
                                } else if (!h2.output.empty() || cs->wire_pending()) {
                                    set_interest(*cs, !h2.closing && !h2.read_eof && h2.output.can_accept(), true);
                                }
                            }
                        }
                        if (!any_emitted && (now_ns - last_pressure_change_ns) >= 2'500'000'000LL) {
                            pressure_converged = true;
                        }
                    }

                    for (ConnState* cs = conns.lru_head; cs != nullptr; ) {
                        ConnState* next = cs->lru_next;
                        if (cs->zerocopy_closing) {
                            const bool stalled = (now_ns - cs->last_activity_ns) >= write_stall_ns;
                            if (!drain_conn_zerocopy(*cs) || cs->zerocopy_holds.empty() || stalled) {
                                finish_close_conn(cs->fd);
                            }
                        }
                        cs = next;
                    }
                    for (int dfd : evict_fds) {
                        if (conns.find(dfd)) {
                            impl_->server_stats.add(ServerStat::SlowClientsEvicted);
                            close_conn(dfd);
                        }
                    }
                    for (int dfd : graceful_h2_fds) {
                        if (ConnState* cs = conns.find(dfd); cs && cs->h2 && !cs->h2->closing) {
                            auto& h2 = *cs->h2;
                            const auto sink = [&](auto header, auto payload, const http2::Connection::Owner& owner) {
                                return h2.output.push(header, payload, owner);
                            };
                            (void)h2.connection.goaway(sink, 0);
                            h2.closing = true;
                            (void)flush_h2_output(*cs, now_ns);
                            if (h2.output.empty() && !cs->wire_pending()) {
                                impl_->server_stats.add(ServerStat::SlowClientsEvicted);
                                close_conn(dfd);
                            } else {
                                set_interest(*cs, false, true);
                            }
                        }
                    }
                }

                std::int64_t poll_wait_ns = std::clamp<std::int64_t>(sweep_interval_ns, 10'000'000LL, 200'000'000LL);
                if (!paced_heap.empty()) {
                    const std::int64_t rem_ns = paced_heap.top().due_ns - now_ns;
                    poll_wait_ns = std::clamp<std::int64_t>(rem_ns, 50'000LL, poll_wait_ns);
                }

                // Bounded micro-spin only while this reactor still expects an imminent handoff.
                if (reactor_in_flight > 0 &&
                    (paced_heap.empty() || paced_heap.top().due_ns > now_ns)) {
                    for (unsigned spin = 0; spin < 64; ++spin) {
                        if (impl_->internal_stop.load(std::memory_order_acquire) ||
                            wctx.incoming_clients.has_ready() ||
                            wctx.completed.has_ready() ||
                            wctx.completed_tls_handshakes.has_ready() ||
                            wctx.ws_flush_wakes.has_ready() ||
                            wctx.completed_file_reads.has_ready()) {
                            break;
                        }
                        fsus::cpu_pause();
                    }
                    if (impl_->internal_stop.load(std::memory_order_acquire) ||
                        wctx.incoming_clients.has_ready() ||
                        wctx.completed.has_ready() ||
                        wctx.completed_tls_handshakes.has_ready() ||
                        wctx.ws_flush_wakes.has_ready() ||
                        wctx.completed_file_reads.has_ready()) {
                        now_ns = monotonic_ns();
                        continue;
                    }
                }

                // Queue-aware wakeup check: avoids kernel wake syscalls while reactor is awake!
                wctx.poller.enter_wait_check();
                if (impl_->internal_stop.load(std::memory_order_acquire) ||
                    wctx.incoming_clients.has_ready() ||
                    wctx.completed.has_ready() ||
                    wctx.completed_tls_handshakes.has_ready() ||
                    wctx.ws_flush_wakes.has_ready() ||
                    wctx.completed_file_reads.has_ready()) {
                    wctx.poller.cancel_wait();
                    now_ns = monotonic_ns();
                    continue;
                }
                std::size_t nev = wctx.poller.wait_ns(evs, poll_wait_ns);
                now_ns = monotonic_ns();
                if (nev == 0) continue;

                if (tls_scratch) {
                    // Use real multi-socket contention (nev > 1 within the last 5 ms) instead of
                    // total open keep-alive count so solo bulk transfers with idle peers keep full
                    // 4x64 KiB bursts while active mixed bulk+probe workloads yield every 64 KiB.
                    if (nev > 1) {
                        last_tls_contention_ns = now_ns;
                        // Every event still runs once, including write-only continuations, with reads prioritized first.
                        std::partition(evs.begin(), evs.begin() + nev, [](const auto& ev) { return ev.readable; });
                        http1_burst_limit = 1;
                        h2_burst_limit = 1;
                    } else if (last_tls_contention_ns != 0 && (now_ns - last_tls_contention_ns) < 5'000'000LL) {
                        http1_burst_limit = 1;
                        h2_burst_limit = 1;
                    } else {
                        http1_burst_limit = TlsBurstsPerTurn;
                        h2_burst_limit = TlsBurstsPerTurn;
                    }
                }
                for (std::size_t ei = 0; ei < nev; ++ei) {
                    if (evs[ei].user_data == kDirWatchEventTag) [[unlikely]] {
                        if (impl_->sync_static_dir_watcher) impl_->sync_static_dir_watcher();
                        break;
                    }
                }
                bool accept_ready = false;
                for (std::size_t ei = 0; ei < nev; ++ei) {
                    if (evs[ei].user_data == kDirWatchEventTag) [[unlikely]] {
                        continue;
                    }
                    if (evs[ei].user_data == kListenerEventTag && wctx.own_listener_fd >= 0) {
                        accept_ready = true;
                        continue;
                    }
                    int cfd = evs[ei].fd;
                    ConnState* cs_ptr = conns.find(cfd);
                    if (!cs_ptr) continue;
                    ConnState& cs = *cs_ptr;
                    if (finish_zerocopy_close(cs)) continue;

                    if (evs[ei].hangup_or_error) {
                        const bool zerocopy_sock = cs.zerocopy || !cs.zerocopy_holds.empty();
                        if (zerocopy_sock && !drain_conn_zerocopy(cs)) {
                            close_conn(cfd);
                            continue;
                        }
                        if (!evs[ei].readable && !evs[ei].writable) {
                            // MSG_ZEROCOPY completions surface as EPOLLERR with SO_ERROR clear.
                            if (zerocopy_sock && sys::socket_so_error(cs.fd) == 0) continue;
                            close_conn(cfd);
                            continue;
                        }
                    }

                    bool ev_readable = evs[ei].readable;
                    bool ev_writable = evs[ei].writable;
                    // Active protocol writers drain their own suffix. A worker
                    // can still be processing the request behind an earlier batch.
                    if (ev_writable && cs.wire_pending() && !cs.has_active_resp &&
                        !cs.is_websocket && cs.protocol != ConnProtocol::Http2) {
                        const int fl = flush_wire_tx(cs, now_ns);
                        if (fl < 0) {
                            close_conn(cfd);
                            continue;
                        }
                        if (fl == 1) set_interest(cs, cs.want_read, false);
                    }
                    if (cs.tls_handshake_in_flight) {
                        if (evs[ei].hangup_or_error && !ev_writable) {
                            close_conn(cfd);
                        } else {
                            set_interest(cs, false, cs.wire_pending());
                        }
                        continue;
                    }
                    if (cs.tls) {
                        if (!cs.tls->is_complete()) {
                            if (ev_readable) {
                                if (cs.tls->awaiting_client_hello()) {
                                    bool wb = false;
                                    const auto n = sys::recv_nonblocking(cs.fd, {tls_scratch.get(), record_wire}, wb);
                                    if (n < 0) {
                                        if (!wb) {
                                            close_conn(cfd);
                                            continue;
                                        }
                                    } else if (n == 0) {
                                        if (!wb) {
                                            close_conn(cfd);
                                            continue;
                                        }
                                    } else {
                                        conns.touch_activity(cs, now_ns);
                                        const auto wire = std::span<const std::uint8_t>(
                                            tls_scratch.get(), static_cast<std::size_t>(n));
                                        const auto stage = cs.tls->stage_client_hello(wire, cs.wire_tx);
                                        if (stage == TcpTls::ClientHelloStage::Error) {
                                            (void)flush_wire_tx(cs, now_ns);
                                            close_conn(cfd);
                                            continue;
                                        }
                                        if (stage == TcpTls::ClientHelloStage::ReadyToOffload) {
                                            auto tls_obj = std::move(cs.tls);
                                            cs.tls_handshake_in_flight = true;
                                            note_handoff(cs);
                                            set_interest(cs, false, cs.wire_pending());
                                            WorkerCtx* wctx_raw = &wctx;
                                            const std::uint64_t cid = cs.conn_id;
                                            if (!impl_->tls_handshake_work.enqueue_inline(
                                                    [wctx_raw, cfd, cid, tls_obj = std::move(tls_obj)]() mutable {
                                                        std::vector<std::uint8_t> out_tx;
                                                        out_tx.reserve(4096);
                                                        const bool ok = tls_obj->complete_staged_client_hello(out_tx);
                                                        wctx_raw->completed_tls_handshakes.emplace(
                                                            cfd, cid, std::move(tls_obj), std::move(out_tx), ok);
                                                        wctx_raw->poller.wake();
                                                    })) {
                                                close_conn(cfd);
                                            }
                                            continue;
                                        }
                                        if (stage == TcpTls::ClientHelloStage::NeedMore) {
                                            set_interest(cs, true, cs.wire_pending());
                                            continue;
                                        }
                                        // Inline fallback (should not occur while awaiting_client_hello)
                                    }
                                    ev_readable = false;
                                } else {
                                    if (pump_tls_rx(cs, now_ns) < 0) {
                                        close_conn(cfd);
                                        continue;
                                    }
                                    ev_readable = false;
                                }
                            }
                            if (!cs.tls->is_complete()) {
                                set_interest(cs, true, cs.wire_pending());
                                continue;
                            }
                            if (cs.in_buf.size() == cs.in_consumed) {
                                set_interest(cs, true, cs.wire_pending());
                                continue;
                            }
                        }
                    }

                    if (cs.protocol == ConnProtocol::Http2 && cs.h2) {
                        if (!drive_h2(cs, ev_readable, ev_writable, now_ns)) {
                            close_conn(cfd);
                        }
                        continue;
                    }

                    if (evs[ei].hangup_or_error && !ev_readable && !(cs.tls && cs.in_buf.size() > cs.in_consumed)) {
                        close_conn(cfd);
                        continue;
                    }

                    if (cs.deferred_stop && ev_readable) {
                        const auto pending = cs.in_buf.size() - cs.in_consumed;
                        if (pending >= rbuf.size()) {
                            set_interest(cs, false, cs.wire_pending());
                            continue;
                        }
                        if (cs.tls) {
                            const int pr = pump_tls_rx(cs, now_ns);
                            if (pr < 0 || (cs.tls_peer_eof && cs.in_buf.size() == cs.in_consumed)) {
                                if (cs.tls_peer_eof && cs.bulk_export_in_flight) {
                                    cs.bulk_export_read_eof = true;
                                    set_interest(cs, false, cs.wire_pending());
                                } else {
                                    close_conn(cfd);
                                }
                                continue;
                            }
                            if (cs.in_buf.size() - cs.in_consumed >= rbuf.size()) {
                                set_interest(cs, false, cs.wire_pending());
                            }
                            continue;
                        }
                        bool blocked = false;
                        const auto n = sys::recv_nonblocking(cfd, std::span(rbuf).first(rbuf.size() - pending), blocked);
                        if (n <= 0 && !blocked) {
                            if (n == 0 && cs.bulk_export_in_flight) {
                                cs.bulk_export_read_eof = true;
                                set_interest(cs, false, cs.wire_pending());
                            } else {
                                close_conn(cfd);
                            }
                            continue;
                        }
                        if (n > 0) cs.in_buf.append(reinterpret_cast<const char*>(rbuf.data()), static_cast<std::size_t>(n));
                        if (cs.in_buf.size() - cs.in_consumed >= rbuf.size()) set_interest(cs, false, cs.wire_pending());
                        continue;
                    }

                    // Lazy EPOLLIN disarm for pipelined H1 bytes arriving while an async WorkPool task is in flight.
                    if (cs.in_flight_async && !cs.deferred_stop) {
                        if (evs[ei].hangup_or_error) {
                            close_conn(cfd);
                        } else if (ev_readable) {
                            set_interest(cs, false, cs.wire_pending());
                        }
                        continue;
                    }

                    if (cs.is_websocket) {
                        if (ev_writable && cs.ws_conn) {
                            bool still_pending = flush_ws_conn(cs, now_ns);
                            if (!cs.ws_conn->is_open() && !still_pending) {
                                close_conn(cfd);
                                continue;
                            }
                            set_interest(cs, true, still_pending);
                        }
                        if (ev_readable || (cs.tls && cs.in_buf.size() > cs.in_consumed)) {
                            std::ptrdiff_t nr = 0;
                            if (cs.tls) {
                                const std::size_t before_sz = cs.in_buf.size();
                                if (ev_readable) {
                                    if (pump_tls_rx(cs, now_ns) < 0) {
                                        close_conn(cfd);
                                        continue;
                                    }
                                }
                                nr = static_cast<std::ptrdiff_t>(cs.in_buf.size() - before_sz);
                                if (cs.tls_peer_eof && cs.in_buf.size() == cs.in_consumed) {
                                    close_conn(cfd);
                                    continue;
                                }
                            } else {
                                bool wb = false;
                                nr = sys::recv_nonblocking(cfd, rbuf, wb);
                                if (nr <= 0 && !wb) {
                                    close_conn(cfd);
                                    continue;
                                }
                                if (nr > 0) {
                                    conns.touch_activity(cs, now_ns);
                                    cs.in_buf.append(reinterpret_cast<const char*>(rbuf.data()), static_cast<std::size_t>(nr));
                                }
                            }
                            if (nr > 0 || (cs.tls && cs.in_buf.size() > cs.in_consumed)) {
                                bool fatal_ws = false;
                                while (cs.in_buf.size() - cs.in_consumed >= 2) {
                                    const auto* p = as_bytes(cs.in_buf).data() + cs.in_consumed;
                                    const std::size_t rem = cs.in_buf.size() - cs.in_consumed;
                                    std::uint8_t op = p[0] & 0x0Fu;
                                    bool masked = (p[1] & 0x80u) != 0;
                                    if (!masked) { fatal_ws = true; break; }
                                    std::uint64_t plen = p[1] & 0x7Fu;
                                    std::size_t hdr_sz = 2;
                                    if (plen == 126) {
                                        if (rem < 4) break;
                                        plen = read_u16_be(p + 2);
                                        hdr_sz = 4;
                                    } else if (plen == 127) {
                                        if (rem < 10) break;
                                        plen = read_u64_be(p + 2);
                                        hdr_sz = 10;
                                    }
                                    if (plen > 64 * 1024) { fatal_ws = true; break; }
                                    if (rem < hdr_sz + 4 + plen) break;
                                    std::uint8_t* payload_ptr = reinterpret_cast<std::uint8_t*>(cs.in_buf.data()) + cs.in_consumed + hdr_sz + 4;
                                    const std::size_t nbytes = static_cast<std::size_t>(plen);
                                    std::uint32_t mask4 = 0;
                                    std::memcpy(&mask4, p + hdr_sz, 4);
                                    const std::uint64_t mask8 = static_cast<std::uint64_t>(mask4) | (static_cast<std::uint64_t>(mask4) << 32);
                                    std::size_t bi = 0;
#if defined(__x86_64__) && !defined(__AVX2__)
                                    if (nbytes >= 256 && fsus::detail::has_avx2())
                                        bi = unmask_websocket_avx2(payload_ptr, nbytes, mask4);
#endif
                                    for (; bi + 8 <= nbytes; bi += 8) {
                                        std::uint64_t w;
                                        std::memcpy(&w, payload_ptr + bi, 8);
                                        w ^= mask8;
                                        std::memcpy(payload_ptr + bi, &w, 8);
                                    }
                                    const std::uint8_t* mask_key = p + hdr_sz;
                                    for (; bi < nbytes; ++bi) {
                                        payload_ptr[bi] ^= mask_key[bi & 3];
                                    }
                                    const std::span<const std::uint8_t> msg_data(payload_ptr, nbytes);
                                    cs.in_consumed += hdr_sz + 4 + nbytes;
                                    if (op == 0x8) {
                                        fatal_ws = true;
                                        break;
                                    } else if (op == 0x9) {
                                        const std::size_t pong_len = std::min<std::size_t>(125, msg_data.size());
                                        std::array<std::uint8_t, 127> pong_buf;
                                        pong_buf[0] = 0x8Au;
                                        pong_buf[1] = static_cast<std::uint8_t>(pong_len);
                                        if (pong_len > 0) std::memcpy(pong_buf.data() + 2, msg_data.data(), pong_len);
                                        cs.ws_conn->enqueue_raw(std::span<const std::uint8_t>(pong_buf.data(), 2 + pong_len));
                                    } else if ((op == 0x1 || op == 0x2) && cs.ws_handler && cs.ws_handler->on_message) {
                                        try { cs.ws_handler->on_message(cs.ws_conn, msg_data, op == 0x2); } catch (...) {}
                                    }
                                }
                                if (cs.in_consumed == cs.in_buf.size()) {
                                    cs.in_buf.clear();
                                    cs.in_consumed = 0;
                                } else if (cs.in_consumed >= 32768 && cs.in_consumed * 2 >= cs.in_buf.size()) {
                                    cs.in_buf.erase(0, cs.in_consumed);
                                    cs.in_consumed = 0;
                                }
                                if (fatal_ws || !cs.ws_conn->is_open()) {
                                    close_conn(cfd);
                                    continue;
                                }
                            }
                        }
                        continue;
                    }

                    // HTTP/1.1 & Protocol-Probing connection handling
                    if (ev_writable && cs.has_active_resp) {
                        if (!try_flush_http(cs, now_ns)) {
                            close_conn(cfd);
                            continue;
                        }
                    }

                    if (cs.tls && !cs.has_active_resp && !cs.in_flight_async) {
                        if (ev_readable) {
                            if (cs.protocol == ConnProtocol::Http1 && cs.tls->is_complete() &&
                                !cs.pending_request && !cs.pending_body_size && cs.in_buf.empty()) {
                                TlsHttpInput head{tls_scratch.get() + TcpTls::kBurstWireBytes};
                                // Even a control-only read must update the fixed
                                // deadline for a partial following record.
                                if (pump_tls_rx(cs, now_ns, &head) < 0 || !cs.in_buf.empty() ||
                                    (cs.tls_peer_eof && !head.used) || !process_http_requests(cs, now_ns, head.view())) {
                                    close_conn(cfd);
                                }
                                continue;
                            }
                            auto received = pump_tls_rx(cs, now_ns);
                            // Retry once after a full burst, only while waiting for
                            // the same body. Yield on a short read or control output.
                            if (received == static_cast<int>(TcpTls::kBurstWireBytes) &&
                                cs.pending_body_size > cs.in_buf.size() && !cs.tls_peer_eof && !cs.wire_pending()) {
                                received = pump_tls_rx(cs, now_ns);
                            }
                            if (received < 0) {
                                close_conn(cfd);
                                continue;
                            }
                        }
                        if (cs.tls_peer_eof && cs.in_buf.size() == cs.in_consumed) {
                            close_conn(cfd);
                            continue;
                        }
                    } else if (ev_readable && !cs.has_active_resp && !cs.in_flight_async) {
                        const std::size_t buffered = cs.in_buf.size() - cs.in_consumed;
                        if (buffered == 0 && cs.pending_body_size == 0) [[likely]] {
                            // L1-hot stack direct-receive shortest path:
                            // recv() directly into stack rbuf, probe/parse in-place, dispatch & send in 1 turn
                            // with ZERO cs.in_buf heap allocation/copy on complete keep-alive HTTP/1.1 requests!
                            if (cs.in_consumed != 0) {
                                cs.in_buf.clear();
                                cs.in_consumed = 0;
                            }
                            bool wb = false;
                            const auto nr = sys::recv_nonblocking(cfd, rbuf, wb);
                            if (nr <= 0) {
                                if (!wb) close_conn(cfd);
                                continue;
                            }
                            conns.touch_activity(cs, now_ns);
                            const char* ptr = reinterpret_cast<const char*>(rbuf.data());
                            const std::size_t rem = static_cast<std::size_t>(nr);

                            if (cs.protocol == ConnProtocol::Probing) {
                                const auto detected = http2::probe_preface(std::span<const std::uint8_t>(rbuf.data(), rem));
                                if (detected == http2::PrefaceState::Incomplete) {
                                    cs.in_buf.assign(ptr, rem);
                                    conns.set_header_timer(cs, now_ns);
                                    continue;
                                }
                                if (detected == http2::PrefaceState::Match) {
                                    const std::size_t tail = rem - http2::ClientPreface.size();
                                    if (tail > H2ConnState::InputCap) {
                                        close_conn(cfd);
                                        continue;
                                    }
                                    cs.protocol = ConnProtocol::Http2;
                                    conns.set_header_timer(cs, 0);
                                    conns.link_h2(cs);
                                    impl_->server_stats.add(ServerStat::H2Connections);
                                    cs.h2 = conns.acquire_h2(http2::ConnectionConfig{
                                        .max_concurrent_streams = impl_->cfg.h2_max_concurrent_streams,
                                        .adaptive_bdp = impl_->cfg.adaptive_transport,
                                        .initial_pressure = impl_->current_pressure(),
                                        .alt_svc_header = impl_->alt_svc_header,
                                        .is_tls = (cs.tls != nullptr),
                                        .inline_single_frame_data = true,
                                    });
                                    if (tail > 0) {
                                        if (!h2_partial_pool.retain(
                                                *cs.h2,
                                                reinterpret_cast<const std::uint8_t*>(ptr + http2::ClientPreface.size()),
                                                tail)) {
                                            close_conn(cfd);
                                            continue;
                                        }
                                    }
                                    const auto begin_sink = [&](auto header, auto payload, const http2::Connection::Owner& owner) {
                                        return cs.h2->output.push(header, payload, owner);
                                    };
                                    if (!cs.h2->connection.begin(begin_sink) ||
                                        !drive_h2(cs, false, false, now_ns)) {
                                        close_conn(cfd);
                                    }
                                    continue;
                                }
                                cs.protocol = ConnProtocol::Http1;
                            }

                            if (!process_http_requests(cs, now_ns, {ptr, rem})) close_conn(cfd);
                            continue;
                        }

                        if (cs.pending_body_size > buffered + rbuf.size()) {
                            // Preserve the per-turn budget. Smaller reads on
                            // multi-turn bodies reduce pauses between bursts.
                            constexpr std::size_t turn = 256 * 1024;
                            const bool narrow = cs.pending_body_size > turn * 4;
                            const std::size_t chunk = narrow ? 32768 : 65536;
                            const unsigned chunks = narrow ? 8 : 4;
                            bool closed_peer = false;
                            for (unsigned chunk_iter = 0; chunk_iter < chunks; ++chunk_iter) {
                                const std::size_t cur_buffered = cs.in_buf.size() - cs.in_consumed;
                                if (cs.pending_body_size <= cur_buffered) break;
                                const std::size_t rem = cs.pending_body_size - cur_buffered;
                                const auto want = std::min(rem, chunk);
                                reserve_http_input(cs, cur_buffered, want, &upload_slot);
                                bool wb = false;
                                const auto nr = recv_http_input(cfd, cs.in_buf, want, wb);
                                if (nr <= 0) {
                                    if (!wb) closed_peer = true;
                                    break;
                                }
                                if (chunk_iter == 0) conns.touch_activity(cs, now_ns);
                                if (static_cast<std::size_t>(nr) < want) break;
                            }
                            if (closed_peer) {
                                close_conn(cfd);
                                continue;
                            }
                        } else {
                            if (cs.in_consumed == cs.in_buf.size()) {
                                cs.in_buf.clear();
                                cs.in_consumed = 0;
                            }
                            const std::size_t want = cs.pending_body_size > buffered
                                ? cs.pending_body_size - buffered : (cs.in_buf.empty() ? 4096 : 16384);
                            bool wb = false;
                            const auto nr = recv_http_input(cfd, cs.in_buf, want, wb);
                            if (nr > 0) {
                                conns.touch_activity(cs, now_ns);
                            } else if (!wb) {
                                close_conn(cfd);
                                continue;
                            }
                        }
                    }

                    if (cs.protocol == ConnProtocol::Probing) {
                        const auto detected = http2::probe_preface(as_bytes(cs.in_buf));
                        if (detected == http2::PrefaceState::Incomplete) {
                            if (!cs.in_buf.empty()) conns.set_header_timer(cs, now_ns);
                            else if (cs.tls && cs.tls->negotiated_alpn().empty()) track_tls_prefix(cs, now_ns);
                            continue;
                        }
                        if (detected == http2::PrefaceState::Match) {
                            const std::size_t tail = cs.in_buf.size() - http2::ClientPreface.size();
                            if (tail > H2ConnState::InputCap) {
                                close_conn(cfd);
                                continue;
                            }
                            cs.protocol = ConnProtocol::Http2;
                            conns.set_header_timer(cs, 0);
                            conns.link_h2(cs);
                            impl_->server_stats.add(ServerStat::H2Connections);
                            cs.h2 = conns.acquire_h2(http2::ConnectionConfig{
                                .max_concurrent_streams = impl_->cfg.h2_max_concurrent_streams,
                                .adaptive_bdp = impl_->cfg.adaptive_transport,
                                .initial_pressure = impl_->current_pressure(),
                                .alt_svc_header = impl_->alt_svc_header,
                                .is_tls = (cs.tls != nullptr),
                                .inline_single_frame_data = true,
                            });
                            if (tail > 0) {
                                if (!h2_partial_pool.retain(
                                        *cs.h2,
                                        reinterpret_cast<const std::uint8_t*>(cs.in_buf.data() + http2::ClientPreface.size()),
                                        tail)) {
                                    close_conn(cfd);
                                    continue;
                                }
                            }
                            std::string{}.swap(cs.in_buf);
                            cs.in_consumed = 0;
                            const auto begin_sink = [&](auto header, auto payload, const http2::Connection::Owner& owner) {
                                return cs.h2->output.push(header, payload, owner);
                            };
                            if (!cs.h2->connection.begin(begin_sink) ||
                                !drive_h2(cs, false, false, now_ns)) {
                                close_conn(cfd);
                            }
                            continue;
                        }
                        cs.protocol = ConnProtocol::Http1;
                    }

                    if (!cs.has_active_resp && !cs.in_flight_async && !cs.is_websocket) {
                        if (!process_http_requests(cs, now_ns)) {
                            close_conn(cfd);
                            continue;
                        }
                    }
                }
                http1_burst_limit = TlsBurstsPerTurn;
                h2_burst_limit = TlsBurstsPerTurn;
                // kqueue may have separate read/write events for one descriptor.
                // Process both before accept can recycle a socket number.
                if (accept_ready) {
                    for (std::size_t i = 0; i < kMaxAcceptBatch; ++i) {
                        auto client = sys::accept_nonblocking(wctx.own_listener_fd);
                        if (!client) break;
                        adopt_client(std::move(*client), now_ns);
                    }
                }
            }

            // Graceful shutdown: emit GOAWAY(NO_ERROR) and best-effort flush on live HTTP/2 connections.
            std::vector<int> open_fds = conns.active_fds;
            for (int cfd : open_fds) {
                if (ConnState* cs = conns.find(cfd); cs && cs->protocol == ConnProtocol::Http2 && cs->h2 && !cs->h2->closing) {
                    auto& h2 = *cs->h2;
                    const auto sink = [&](auto header, auto payload, const http2::Connection::Owner& owner) {
                        return h2.output.push(header, payload, owner);
                    };
                    (void)h2.connection.goaway(sink, 0);
                    (void)flush_h2_output(*cs, monotonic_ns());
                }
                close_conn(cfd);
            }
            open_fds = conns.active_fds;
            for (int cfd : open_fds) {
                if (ConnState* cs = conns.find(cfd)) {
                    (void)drain_conn_zerocopy(*cs);
                    finish_close_conn(cfd);
                }
            }
            if (wctx.own_listener_fd >= 0) {
                wctx.poller.remove(wctx.own_listener_fd);
            }
            wctx.completed.drain([](CompletedResp&) {});
            wctx.completed_file_reads.drain([](CompletedTcpFileRead&) {});
            wctx.completed_tls_handshakes.drain([](CompletedTlsHandshake&) {});
            wctx.ws_flush_wakes.drain([](std::pair<int, std::uint64_t>&) {});
        });
    }

    // Acceptor thread multiplexing listener_fd across I/O workers when per-reactor direct accept is not active
    if (!direct_accept) {
        auto accept_poller = std::make_shared<sys::EventPoller>();
        {
            std::lock_guard lock(impl_->wake_mu);
            impl_->wake_reactors.push_back([accept_poller]() noexcept { accept_poller->wake(); });
        }
        impl_->workers.emplace_back([this, worker_ctxs, io_threads, accept_poller]() {
            sys::set_thread_io_priority();
            accept_poller->add_or_modify(impl_->listener_fd, 1, true, false);
            std::array<sys::EventPoller::Event, 16> evs{};
            std::size_t rr = 0;

            while (!impl_->internal_stop.load(std::memory_order_acquire)) {
                std::size_t n = accept_poller->wait(evs, 200);
                if (n == 0) continue;
                std::uint64_t wake_mask = 0;
                for (std::size_t i = 0; i < kMaxAcceptBatch; ++i) {
                    auto client = sys::accept_nonblocking(impl_->listener_fd);
                    if (!client) break;
                    const std::size_t idx = rr % io_threads;
                    ++rr;
                    auto& target = *(*worker_ctxs)[idx];
                    target.incoming_clients.push(std::move(*client));
                    if (idx < 64) {
                        wake_mask |= (1ULL << idx);
                    } else {
                        target.poller.wake();
                    }
                }
                while (wake_mask != 0) {
                    const auto idx = static_cast<std::size_t>(std::countr_zero(wake_mask));
                    wake_mask &= wake_mask - 1ULL;
                    (*worker_ctxs)[idx]->poller.wake();
                }
            }
        });
    }

    // Dedicated Native QUIC v1 / TLS 1.3 / HTTP/3 UDP Reactor Shard(s) (RFC 9000/9001/9002/9114/9204)
    if (impl_->udp_fd >= 0 && impl_->cfg.tls_identity) {
        struct CompletedH3Resp {
            quic::ConnectionId cid{};
            std::uint64_t stream_id = 0;
            std::shared_ptr<Request> req_ptr;
            Response resp;
        };
        struct CompletedH3FileRead {
            quic::ConnectionId cid{};
            std::uint64_t stream_id = 0;
            std::shared_ptr<http3::ServerConnection::FileRead> read;
        };
        struct CompletedH3Handshake {
            quic::ConnectionId cid{};
            std::unique_ptr<quic::Tls13QuicServer> tls;
            quic::TlsHandshakeOutput output{};
            bool ok = false;
        };
        struct ForwardedH3Datagram {
            sys::UdpEndpoint from{};
            std::uint16_t len = 0;
            std::array<std::uint8_t, quic::MaxUdpDatagramBytes> data{};
        };
        struct alignas(kCacheLine) H3ReactorCtx {
            sys::EventPoller poller{sys::EventPoller::WakeMode::RecheckQueues};
            LockFreeMpscQueue<CompletedH3Resp> completed;
            LockFreeMpscQueue<CompletedH3FileRead> completed_file_reads;
            LockFreeMpscQueue<CompletedH3Handshake> completed_handshakes;
            // At most 256 admitted datagrams per destination, including in-flight
            // producers and the active consumer callback.
            std::unique_ptr<BoundedHandoffQueue<ForwardedH3Datagram>> forwarded_rx;

            explicit H3ReactorCtx(bool sharded) {
                if (sharded) forwarded_rx = std::make_unique<BoundedHandoffQueue<ForwardedH3Datagram>>(256);
            }
        };

        std::vector<int> h3_fds;
        h3_fds.reserve(1 + impl_->extra_udp_fds.size());
        h3_fds.push_back(impl_->udp_fd);
        for (int efd : impl_->extra_udp_fds) {
            if (efd >= 0) h3_fds.push_back(efd);
        }
        const std::size_t h3_shards = h3_fds.size();
        impl_->h3_udp_shards.store(h3_shards, std::memory_order_relaxed);
        auto h3_ctxs = std::make_shared<std::vector<std::shared_ptr<H3ReactorCtx>>>();
        h3_ctxs->reserve(h3_shards);
        for (std::size_t s = 0; s < h3_shards; ++s) {
            h3_ctxs->push_back(std::make_shared<H3ReactorCtx>(h3_shards > 1));
        }
        {
            std::lock_guard lock(impl_->wake_mu);
            for (std::size_t s = 0; s < h3_shards; ++s) {
                auto ctx_s = (*h3_ctxs)[s];
                impl_->wake_reactors.push_back([ctx_s]() noexcept { ctx_s->poller.wake(); });
            }
        }

        // Keyed 1-byte CID shard mask (RFC 9000 §5.1.1): hides shard ownership from network observers
        // while allowing any SO_REUSEPORT shard to route migrated 1-RTT packets to their owner in O(1).
        const auto cid_route_key = impl_->h3_cid_route_key;
        auto cid_shard_mask = [cid_route_key](const std::uint8_t* tail7) noexcept -> std::uint8_t {
            std::uint64_t k0 = 0, k1 = 0, v = 0;
            std::memcpy(&k0, cid_route_key.data(), 8);
            std::memcpy(&k1, cid_route_key.data() + 8, 8);
            std::memcpy(&v, tail7, 7);
            std::uint64_t x = (v ^ k0) * 0x9E3779B97F4A7C15ULL;
            x ^= (x >> 30);
            x = (x ^ k1) * 0xBF58476D1CE4E5B9ULL;
            x ^= (x >> 27);
            x *= 0x94D049BB133111EBULL;
            return static_cast<std::uint8_t>((x >> 56) ^ (x & 0xFFu));
        };

        for (std::size_t h3_idx = 0; h3_idx < h3_shards; ++h3_idx) {
            const int shard_udp_fd = h3_fds[h3_idx];
            auto h3_ctx = (*h3_ctxs)[h3_idx];
            impl_->workers.emplace_back([this, h3_ctx, h3_ctxs, h3_idx, h3_shards, shard_udp_fd, cid_shard_mask, reactor_cpus]() {
                sys::set_thread_io_priority();
                if (!reactor_cpus.empty()) {
                    sys::pin_current_thread_cpu(reactor_cpus[h3_idx % reactor_cpus.size()]);
                }
                const std::size_t stat_slot = (h3_idx < ShardedServerStats::kMaxDedicated)
                    ? (ShardedServerStats::kMaxDedicated - 1 - h3_idx)
                    : ShardedServerStats::kMaxDedicated;
                ShardedServerStats::DedicatedScope h3_stat_scope(&impl_->server_stats, stat_slot);
                constexpr auto kLocalCidLen = quic::ServerConnectionIdLen;
                constexpr std::size_t kBatch = 64;
                constexpr unsigned kRxBatchRounds = 4;
#if defined(__APPLE__)
                constexpr bool kYieldDirtyBurstToReceive = true;
#else
                constexpr bool kYieldDirtyBurstToReceive = false;
#endif

                auto mint_shard_cid = [&](quic::ConnectionId& out) noexcept {
                    out.len = kLocalCidLen;
                    drbg::fill_random(std::span(out.bytes).first(kLocalCidLen));
                    if (h3_shards > 1) {
                        const std::uint8_t mask = cid_shard_mask(out.bytes.data() + 1);
                        const std::uint8_t plain = static_cast<std::uint8_t>(
                            (out.bytes[0] & 0xC0u) | static_cast<std::uint8_t>(h3_idx & 0x3Fu));
                        out.bytes[0] = static_cast<std::uint8_t>(plain ^ mask);
                    }
                };
                auto decode_cid_owner = [&](const quic::ConnectionId& cid) noexcept -> std::size_t {
                    if (h3_shards <= 1 || cid.len != kLocalCidLen) return h3_idx;
                    const std::uint8_t mask = cid_shard_mask(cid.bytes.data() + 1);
                    return static_cast<std::size_t>((cid.bytes[0] ^ mask) & 0x3Fu);
                };

                static constexpr std::size_t kNoIdx = std::numeric_limits<std::size_t>::max();
                struct PendingPath {
                    sys::UdpEndpoint endpoint{};
                    quic::QuicConnection::PathToken challenge{};
                    std::int64_t expires_ns = 0;
                    std::uint64_t number = 0;
                    std::vector<std::uint8_t> first_packet;
                };
                struct alignas(kCacheLine) H3PeerState {
                    quic::ConnectionId local_scid{};
                    quic::ConnectionId orig_dcid{};
                    sys::UdpEndpoint peer_ep{};
                    std::unique_ptr<PendingPath> path;
                    std::optional<std::uint64_t> last_probe_pn;
                    std::int64_t next_probe_ns = 0;
                    bool rx_dirty = false;
                    bool h3_rx_pending = false;
                    bool tx_interrupted = false;
                    std::int8_t rx_1rtt_grp = -1;
                    std::string remote_ip;
                    std::uint32_t remote_ipv4 = 0;
                    bool has_ipv4 = false;
                    bool is_loopback = false;
                    ConnGcraLease gcra_lease{};
                    http3::ServerConnection conn;
                    FlatCancelMap<std::uint64_t> in_flight_cancels;
                    std::size_t peers_idx = kNoIdx;
                    std::size_t responding_idx = kNoIdx;
                    std::size_t timer_idx = kNoIdx;
                    std::int64_t scheduled_deadline_ns = 0;
                    bool alive = true;

                    H3PeerState(const quic::QuicConnectionConfig& qcfg,
                                quic::ConnectionId lscid,
                                quic::ConnectionId odcid,
                                quic::ConnectionId pscid,
                                const sys::UdpEndpoint& ep,
                                std::int64_t now_ns)
                        : local_scid(lscid),
                          orig_dcid(odcid),
                          peer_ep(ep),
                          remote_ip(ep.to_ip_string()),
                          is_loopback(ep.is_loopback),
                          conn(qcfg, lscid, odcid, pscid, now_ns) {
                        if (auto v4 = ep.ipv4_host_order()) {
                            remote_ipv4 = *v4;
                            has_ipv4 = true;
                        }
                        gcra_lease.ip_hash = static_cast<std::uint64_t>(TransparentStrHash{}(remote_ip));
                    }
                };

                FlatCidMap<H3PeerState*> by_cid{128};
                const auto register_spare_cid = [&](H3PeerState& peer) {
                    quic::ConnectionId spare{};
                    for (int tries = 0; tries < 8; ++tries) {
                        mint_shard_cid(spare);
                        if (!by_cid.emplace(spare, &peer)) continue;
                        if (!peer.conn.quic().offer_registered_cid(spare)) by_cid.erase(spare);
                        break;
                    }
                };
                // Admission lives with the cold owner; the pointed-to peer retains its
                // original cache-line layout for packet and stream processing.
                std::vector<AdmittedPayload<H3PeerState>> peers;
                std::vector<H3PeerState*> responding_peers;
                std::vector<H3PeerState*> timer_heap;
                std::vector<H3PeerState*> due_peers;
                peers.reserve(64);
                responding_peers.reserve(64);
                timer_heap.reserve(64);
                due_peers.reserve(64);

                h3_ctx->poller.add_or_modify(shard_udp_fd, 1, true, false);
                const int h3_attached_dw_fd = impl_->static_dir_watcher_fd;
                if (h3_attached_dw_fd >= 0) {
                    h3_ctx->poller.add_or_modify(h3_attached_dw_fd, kDirWatchEventTag, true, false);
                }
                AttachedDirWatcherScope h3_dw_scope(h3_attached_dw_fd);
                std::array<sys::EventPoller::Event, 8> evs{};

                constexpr std::size_t kMaxH3ReqFreePool = 64;
                std::vector<std::shared_ptr<Request>> h3_req_free_pool;
                h3_req_free_pool.reserve(kMaxH3ReqFreePool);
                auto acquire_h3_req = [&](Request& src) -> std::shared_ptr<Request> {
                    if (!h3_req_free_pool.empty()) {
                        auto ptr = std::move(h3_req_free_pool.back());
                        h3_req_free_pool.pop_back();
                        if (ptr && ptr.use_count() == 1) {
                            std::swap(*ptr, src);
                            return ptr;
                        }
                    }
                    return std::make_shared<Request>(std::move(src));
                };
                auto recycle_h3_req = [&](std::shared_ptr<Request>& ptr) noexcept {
                    if (!ptr || ptr.use_count() != 1 || h3_req_free_pool.size() >= kMaxH3ReqFreePool) {
                        ptr.reset();
                        return;
                    }
                    ptr->reset_non_headers_for_reuse();
                    auto& fields = ptr->headers;
                    const auto keep = h3_req_free_pool.size() < 8 && fields.capacity() <= 64
                        ? std::min<std::size_t>(fields.size(), 16) : 0;
                    for (auto& [name, value] : fields) {
                        sec::secure_zero(name.data(), name.size());
                        sec::secure_zero(value.data(), value.size());
                        if (name.capacity() > 64) std::string{}.swap(name);
                        else name.clear();
                        if (value.capacity() > 128) std::string{}.swap(value);
                        else value.clear();
                    }
                    if (fields.capacity() > 64) std::vector<HeaderPair>{}.swap(fields);
                    else fields.resize(keep);
                    h3_req_free_pool.push_back(std::move(ptr));
                };

                // The fixed slots are only touched when receive coalescing is unavailable.
                auto rx_storage = std::make_unique_for_overwrite<std::array<std::uint8_t, quic::MaxUdpDatagramBytes>[]>(kBatch);
                std::array<std::uint8_t*, kBatch> rx_ptrs{};
                for (std::size_t i = 0; i < kBatch; ++i) rx_ptrs[i] = rx_storage[i].data();
                std::array<sys::UdpPacketMeta, kBatch> rx_meta{};
                sys::UdpReceiveBatch receiver(rx_ptrs, rx_storage[0].size());
                (void)receiver.enable_coalescing(shard_udp_fd);

                static_assert(kBatch == sys::UdpSendBatch::Capacity);
                std::vector<std::uint8_t> tx_storage(kBatch * quic::MaxUdpDatagramBytes);
                sys::UdpSendBatch sender(tx_storage);
                constexpr std::int64_t kTxRetryNs = 1'000'000;
                std::int64_t tx_retry_until = 0;
                bool write_watched = false;

                const auto send_pending = [&]() noexcept {
                    const auto sent = sender.send(shard_udp_fd);
                    if (sent) impl_->server_stats.add(ServerStat::H3PacketsOut, sent);
                };
                const auto flush_tx_batch = [&]() noexcept {
                    if (!sender.pending() || sender.blocked()) return;
                    send_pending();
                    if (sender.blocked()) tx_retry_until = monotonic_ns() + kTxRetryNs;
                };

                auto sync_responding_membership = [&](H3PeerState& peer) noexcept {
                    const bool need = peer.alive && !peer.conn.is_closed() &&
                        (peer.tx_interrupted || peer.conn.has_responding_streams() || peer.conn.wants_file_window_poll());
                    if (need) {
                        if (peer.responding_idx == kNoIdx) {
                            peer.responding_idx = responding_peers.size();
                            responding_peers.push_back(&peer);
                        }
                    } else if (peer.responding_idx != kNoIdx) {
                        const std::size_t ridx = peer.responding_idx;
                        H3PeerState* last = responding_peers.back();
                        responding_peers[ridx] = last;
                        responding_peers.pop_back();
                        if (last != &peer) last->responding_idx = ridx;
                        peer.responding_idx = kNoIdx;
                    }
                };

                auto heap_swap = [&](std::size_t a, std::size_t b) noexcept {
                    std::swap(timer_heap[a], timer_heap[b]);
                    timer_heap[a]->timer_idx = a;
                    timer_heap[b]->timer_idx = b;
                };
                auto heap_sift_up = [&](std::size_t i) noexcept {
                    while (i > 0) {
                        const std::size_t p = (i - 1) >> 1;
                        if (timer_heap[i]->scheduled_deadline_ns >= timer_heap[p]->scheduled_deadline_ns) break;
                        heap_swap(i, p);
                        i = p;
                    }
                };
                auto heap_sift_down = [&](std::size_t i) noexcept {
                    const std::size_t n = timer_heap.size();
                    for (;;) {
                        const std::size_t l = (i << 1) + 1;
                        if (l >= n) break;
                        const std::size_t r = l + 1;
                        const std::size_t best =
                            (r < n && timer_heap[r]->scheduled_deadline_ns < timer_heap[l]->scheduled_deadline_ns) ? r : l;
                        if (timer_heap[i]->scheduled_deadline_ns <= timer_heap[best]->scheduled_deadline_ns) break;
                        heap_swap(i, best);
                        i = best;
                    }
                };
                auto remove_peer_timer = [&](H3PeerState& peer) noexcept {
                    const std::size_t idx = peer.timer_idx;
                    if (idx == kNoIdx) return;
                    const std::size_t last = timer_heap.size() - 1;
                    if (idx != last) {
                        H3PeerState* moved = timer_heap[last];
                        timer_heap[idx] = moved;
                        moved->timer_idx = idx;
                        timer_heap.pop_back();
                        peer.timer_idx = kNoIdx;
                        peer.scheduled_deadline_ns = 0;
                        if (idx > 0 && moved->scheduled_deadline_ns < timer_heap[(idx - 1) >> 1]->scheduled_deadline_ns) {
                            heap_sift_up(idx);
                        } else {
                            heap_sift_down(idx);
                        }
                    } else {
                        timer_heap.pop_back();
                        peer.timer_idx = kNoIdx;
                        peer.scheduled_deadline_ns = 0;
                    }
                };
                auto schedule_peer_timer = [&](H3PeerState* peer, std::int64_t now_ns) noexcept {
                    if (!peer || !peer->alive || peer->conn.is_closed()) {
                        if (peer) remove_peer_timer(*peer);
                        return;
                    }
                    const std::int64_t dl = peer->conn.next_deadline_ns();
                    if (dl <= 0) {
                        remove_peer_timer(*peer);
                        return;
                    }
                    if (peer->timer_idx == kNoIdx) {
                        peer->scheduled_deadline_ns = dl;
                        peer->timer_idx = timer_heap.size();
                        timer_heap.push_back(peer);
                        heap_sift_up(peer->timer_idx);
                    } else if (dl != peer->scheduled_deadline_ns) {
                        const std::int64_t old_dl = peer->scheduled_deadline_ns;
                        // Coalesce sliding idle-only deadline extensions (when old_dl is >= 1 s away and
                        // moved forward by < 5 s) to eliminate per-packet binary-heap sift-downs.
                        if (dl > old_dl && old_dl >= now_ns + 1'000'000'000LL && (dl - old_dl) < 5'000'000'000LL) {
                            return;
                        }
                        peer->scheduled_deadline_ns = dl;
                        if (dl < old_dl) heap_sift_up(peer->timer_idx);
                        else heap_sift_down(peer->timer_idx);
                    }
                };

                // Zero-refcount wrapper on the per-datagram hot path: only copies h3_ctx when a file read is actually submitted.
                auto make_file_reader = [&](const H3PeerState& peer) noexcept {
                    const quic::ConnectionId cid = peer.local_scid;
                    return [this, &h3_ctx, cid](
                        std::uint64_t stream_id,
                        const std::shared_ptr<const sys::FileFd>& file,
                        std::uint64_t offset,
                        std::size_t length) -> std::shared_ptr<http3::ServerConnection::FileRead> {
                        auto ctx_ref = h3_ctx;
                        return impl_->submit_file_read(file, offset, length,
                            [ctx_ref = std::move(ctx_ref), cid, stream_id](std::shared_ptr<FileRead> read) {
                                ctx_ref->completed_file_reads.push({cid, stream_id, std::move(read)});
                                ctx_ref->poller.wake();
                            });
                    };
                };

                auto flush_peer = [&](H3PeerState& peer, std::int64_t now_ns, bool immediate_send = false,
                                      bool* receive_again = nullptr) {
                    if (sender.blocked()) {
                        peer.tx_interrupted = true;
                        sync_responding_membership(peer);
                        return;
                    }
                    peer.tx_interrupted = false;
                    const auto read_file = make_file_reader(peer);
                    std::size_t total_sent = 0;
                    for (unsigned burst = 0; burst < 4; ++burst) {
                        if (sender.full()) flush_tx_batch();
                        if (sender.blocked()) {
                            peer.tx_interrupted = true;
                            break;
                        }
                        const std::size_t avail = std::min(kBatch, sender.available_slots());
                        const auto alloc_slot = [&]() noexcept -> std::span<std::uint8_t> {
                            return sender.acquire();
                        };
                        const auto commit_slot = [&](std::size_t n) noexcept -> bool {
                            return sender.commit(n, peer.peer_ep);
                        };
                        const std::size_t n = peer.conn.poll_transmit_direct_batched(now_ns, alloc_slot, commit_slot, avail, read_file);
                        total_sent += n;
                        if (n < avail && !peer.conn.wants_file_window_poll()) break;
                        if (receive_again && total_sent >= kBatch &&
                            !peer.conn.is_closed() && !peer.conn.quic().is_draining() &&
                            peer.conn.has_responding_streams()) {
                            // The active response sweep will resume this peer after receive.
                            *receive_again = true;
                            break;
                        }
                    }
                    if (immediate_send) flush_tx_batch();
                    if (const auto done = peer.conn.take_streams_completed_delta(); done > 0) {
                        impl_->server_stats.add(ServerStat::H3Streams, done);
                    }
                    if (const auto grows = peer.conn.take_bdp_window_grows(); grows > 0) {
                        impl_->server_stats.add(ServerStat::H3BdpGrows, grows);
                    }
                    sync_responding_membership(peer);
                };

                auto maybe_offload_h3_handshake = [&](H3PeerState& peer) {
                    if (!peer.conn.quic().has_staged_client_hello()) return;
                    auto tls_srv = peer.conn.quic().take_tls_server_for_async_handshake();
                    if (!tls_srv) return;
                    H3ReactorCtx* ctx_raw = h3_ctx.get();
                    const quic::ConnectionId cid = peer.local_scid;
                    if (!impl_->tls_handshake_work.enqueue_inline(
                            [ctx_raw, cid, tls_srv = std::move(tls_srv)]() mutable {
                                quic::TlsHandshakeOutput tout{};
                                const bool ok = tls_srv->complete_staged_client_hello(tout);
                                ctx_raw->completed_handshakes.emplace(cid, std::move(tls_srv), std::move(tout), ok);
                                ctx_raw->poller.wake();
                            })) {
                        peer.conn.quic().close(false, quic::transport_error::InternalError, "handshake queue saturated");
                    }
                };

                auto offload_h3_stream = [&](H3PeerState& peer, std::uint64_t stream_id, Request& req,
                                             Router::MatchResult matched, bool already_admitted, WorkerLane lane) -> std::optional<Response> {
                    impl_->server_stats.add(ServerStat::WorkerPool);
                    auto req_ptr = acquire_h3_req(req);
                    auto [src_ptr, _] = peer.in_flight_cancels.try_emplace(stream_id);
                    std::stop_token cancel = src_ptr->get_token();
                    const quic::ConnectionId cid = peer.local_scid;
                    const bool is_bulk = (lane == WorkerLane::BulkExport);
                    if (is_bulk) {
                        req_ptr->bulk_export_stop = cancel;
                        req_ptr->bulk_export_send_used = &impl_->bulk_send_budget->outstanding;
                    }

                    const bool ok = impl_->enqueue_request(lane, req_ptr, matched, already_admitted, cancel,
                        [ctx = h3_ctx.get(), cid, stream_id](std::shared_ptr<Request> request, Response&& out) {
                            ctx->completed.emplace(cid, stream_id, std::move(request), std::move(out));
                            ctx->poller.wake();
                        });

                    if (!ok) {
                        peer.in_flight_cancels.erase(stream_id);
                        if (req_ptr->trace_id.empty()) fill_trace_id_in_place(req_ptr->trace_id);
                        req.trace_id = req_ptr->trace_id;
                        return impl_->make_pipeline_error(*req_ptr, 503, "Server execution queue saturated.");
                    }
                    return std::nullopt;
                };

                auto make_dispatch = [&](H3PeerState& peer, std::int64_t now_ns) {
                    return [&, peer_ptr = &peer, now_ns](std::uint64_t stream_id, Request& request) -> std::optional<Response> {
                        H3PeerState& p = *peer_ptr;
                        assign_if_changed(request.remote_ip, p.remote_ip);
                        request.remote_ipv4 = p.remote_ipv4;
                        request.has_remote_ipv4 = p.has_ipv4;
                        request.peer_is_loopback = p.is_loopback;
                        assign_if_changed(request.scheme, "https");
                        request.is_https = true;
                        auto matched = impl_->router.match(request.method, request.path, request.route_params);
                        const bool can_try_inline =
                            (request.method == Method::Get || request.method == Method::Head) &&
                            request.body.empty() &&
                            matched.handler != nullptr &&
                            matched.meta.nonblocking_fast_path;
                        if (can_try_inline) {
                            request.on_reactor_thread = true;
                            ConnGcraLease* conn_lease = impl_->cfg.trust_loopback_proxy ? nullptr : &p.gcra_lease;
                            Response resp = impl_->dispatch_internal(request, &matched, false, false, nullptr, now_ns, conn_lease);
                            request.on_reactor_thread = false;
                            if (resp.worker_lane != WorkerLane::None) {
                                impl_->server_stats.add(ServerStat::FastDeferred);
                                return offload_h3_stream(p, stream_id, request, std::move(matched), true, resp.worker_lane);
                            }
                            impl_->server_stats.add(ServerStat::FastInline);
                            // Keep RcuBorrowPin stack-borrowed through synchronous http3::ServerConnection::respond_on_stream();
                            // respond_on_stream() copies <=OutboundDataFrameChunk into QUIC send buffers and only promotes on spill.
                            return resp;
                        }
                        return offload_h3_stream(p, stream_id, request, std::move(matched), false, WorkerLane::General);
                    };
                };

                auto make_on_reset = [](H3PeerState& peer) {
                    return [&peer](std::uint64_t stream_id) {
                        peer.in_flight_cancels.cancel_and_erase(stream_id);
                    };
                };

                // Validate a changed source without moving the established path's response
                // traffic or exposing the previous address's policy context to a new request.
                auto validate_path = [&](H3PeerState& peer, const sys::UdpEndpoint& from,
                                         std::span<const std::uint8_t> dg, std::int64_t now_ns) {
                    auto& conn = peer.conn.quic();
                    auto& pending = peer.path;
                    if (pending && (now_ns >= pending->expires_ns || !conn.newer_path_packet(pending->number))) {
                        pending.reset();
                    }
                    const bool same = pending && pending->endpoint == from;
                    const auto packet = conn.inspect_path(dg, same ? &pending->challenge : nullptr);
                    if (!packet) return false;
                    if (same && packet->confirmed && packet->number > pending->number) {
                        peer.peer_ep = from;
                        peer.remote_ip = from.to_ip_string();
                        if (auto v4 = from.ipv4_host_order()) {
                            peer.remote_ipv4 = *v4;
                            peer.has_ipv4 = true;
                        } else {
                            peer.remote_ipv4 = 0;
                            peer.has_ipv4 = false;
                        }
                        peer.is_loopback = from.is_loopback;
                        peer.gcra_lease = ConnGcraLease{};
                        peer.gcra_lease.ip_hash = static_cast<std::uint64_t>(TransparentStrHash{}(peer.remote_ip));
                        return true;
                    }
                    if (now_ns < peer.next_probe_ns || (peer.last_probe_pn && packet->number <= *peer.last_probe_pn) ||
                        (!packet->non_probing && !packet->challenge)) return false;

                    // One bounded deferred datagram per connection. Loss is recovered by
                    // the client's normal retransmission with a fresh packet number.
                    // Retries on this candidate reuse the token and the original deadline.
                    // Otherwise a busy path with RTT > 25 ms can invalidate every response.
                    if (packet->non_probing && !same) {
                        if (!pending) pending = std::make_unique<PendingPath>();
                        pending->endpoint = from;
                        pending->number = packet->number;
                        pending->expires_ns = now_ns + 3'000'000'000LL;
                        pending->first_packet.assign(dg.begin(), dg.end());
                        drbg::fill_random(pending->challenge);
                    }
                    if (sender.full()) flush_tx_batch();
                    const auto slot = sender.acquire();
                    if (slot.empty()) return false;
                    const auto n = conn.build_path_probe(slot, now_ns,
                        packet->non_probing ? &pending->challenge : nullptr,
                        packet->challenge ? &*packet->challenge : nullptr, dg.size());
                    if (n && sender.commit(n, from)) {
                        peer.last_probe_pn = packet->number;
                        peer.next_probe_ns = now_ns + 25'000'000LL;
                        schedule_peer_timer(&peer, now_ns);
                    }
                    return false;
                };

                auto erase_peer = [&](H3PeerState* peer) {
                    if (!peer || !peer->alive) return;
                    peer->alive = false;
                    remove_peer_timer(*peer);
                    sync_responding_membership(*peer);
                    peer->in_flight_cancels.cancel_all();
                    by_cid.erase(peer->local_scid);
                    const auto& spare = peer->conn.quic().spare_cid();
                    if (!spare.empty()) by_cid.erase(spare);
                    if (auto* found = by_cid.find(peer->orig_dcid); found && *found == peer) {
                        by_cid.erase(peer->orig_dcid);
                    }
                    const std::size_t pidx = peer->peers_idx;
                    peer->peers_idx = kNoIdx;
                    if (pidx < peers.size() && peers[pidx].get() == peer) {
                        if (pidx + 1 < peers.size()) {
                            peers[pidx] = std::move(peers.back());
                            peers[pidx]->peers_idx = pidx;
                        }
                        peers.pop_back();
                    }
                };

                std::int64_t last_pressure_push_ns = monotonic_ns();
                ServerPressureLevel last_h3_pressure = ServerPressureLevel::Normal;
                bool udp_ready = true;
                std::size_t udp_readable_hint = 0;

                // Select the loop once from the actual listener group, not the
                // requested configuration. The ordinary one-socket loop neither
                // checks forwarding queues nor carries forwarding counters.
                const auto run_loop = [&]<bool Sharded>() {
                    const auto forwarded_ready = [&]() noexcept {
                        if constexpr (Sharded) return h3_ctx->forwarded_rx->has_ready();
                        else return false;
                    };
                    while (!impl_->internal_stop.load(std::memory_order_acquire)) {
                        std::int64_t now_ns = monotonic_ns();

                        // Retry only the unsent encrypted suffix, before processing any
                        // new peer state. One turn and at most 1 ms of retry eligibility.
                        // Further loss is handled by ordinary QUIC recovery.
                        if (sender.blocked()) {
                            if (now_ns < tx_retry_until) send_pending();
                            sender.clear();
                        }

                        // 1. Drain completed async PQ-TLS handshakes, WorkPool responses, file reads & cross-shard migrated packets
                        bool did_work = false;
                        if (h3_ctx->completed_handshakes.has_ready()) {
                            did_work = true;
                            h3_ctx->completed_handshakes.try_drain([&](CompletedH3Handshake& item) {
                                auto* found = by_cid.find(item.cid);
                                if (!found) return;
                                H3PeerState* peer = *found;
                                const bool was_established = peer->conn.is_established();
                                (void)peer->conn.quic().apply_async_client_hello_result(
                                    std::move(item.tls), item.output, item.ok, now_ns);
                                if (!was_established && peer->conn.is_established()) register_spare_cid(*peer);
                                flush_peer(*peer, now_ns);
                                if (peer->conn.is_closed()) erase_peer(peer);
                                else schedule_peer_timer(peer, now_ns);
                            });
                            flush_tx_batch();
                        }
                        if (h3_ctx->completed.has_ready()) {
                            did_work = true;
                            h3_ctx->completed.try_drain([&](CompletedH3Resp& item) {
                                auto* found = by_cid.find(item.cid);
                                if (!found) {
                                    recycle_h3_req(item.req_ptr);
                                    return;
                                }
                                H3PeerState* peer = *found;
                                peer->in_flight_cancels.erase(item.stream_id);
                                const std::string_view tr = item.req_ptr ? std::string_view(item.req_ptr->trace_id) : std::string_view{};
                                (void)peer->conn.complete(item.stream_id, std::move(item.resp),
                                                          http3::ResponseMeta{tr, impl_->alt_svc_header});
                                recycle_h3_req(item.req_ptr);
                                flush_peer(*peer, now_ns);
                                if (peer->conn.is_closed()) erase_peer(peer);
                                else schedule_peer_timer(peer, now_ns);
                            });
                            flush_tx_batch();
                        }
                        if (h3_ctx->completed_file_reads.has_ready()) {
                            did_work = true;
                            // The active response sweep can send these windows after UDP receive this turn.
                            h3_ctx->completed_file_reads.try_drain([&](CompletedH3FileRead& item) {
                                if (auto* found = by_cid.find(item.cid)) {
                                    (void)(*found)->conn.complete_file_read(item.stream_id, item.read);
                                }
                            });
                        }
                        if constexpr (Sharded) {
                            if (h3_ctx->forwarded_rx->has_ready()) {
                                did_work = true;
                                h3_ctx->forwarded_rx->try_drain_bounded(kBatch, [&](ForwardedH3Datagram& fwd) {
                                    const auto dg = std::span<std::uint8_t>(fwd.data.data(), fwd.len);
                                    quic::ParsedPacketHeader hdr{};
                                    if (!quic::parse_packet_header(dg, kLocalCidLen, hdr)) return;
                                    auto* found = by_cid.find(hdr.dcid);
                                    if (!found) return;
                                    H3PeerState* peer = *found;
                                    const bool address_changed = peer->peer_ep != fwd.from;
                                    const bool was_established = peer->conn.is_established();
                                    if (address_changed &&
                                        (!was_established || !validate_path(*peer, fwd.from, dg, now_ns))) return;
                                    const auto dispatch = make_dispatch(*peer, now_ns);
                                    const auto on_reset = make_on_reset(*peer);
                                    const auto read_file = make_file_reader(*peer);
                                    if (address_changed) [[unlikely]] {
                                        auto pending = std::move(peer->path);
                                        if (!peer->conn.on_datagram_inplace(
                                                pending->first_packet, now_ns, dispatch, on_reset, read_file, false)) {
                                            flush_peer(*peer, now_ns);
                                            if (peer->conn.is_closed()) erase_peer(peer);
                                            else schedule_peer_timer(peer, now_ns);
                                            return;
                                        }
                                    }
                                    const bool ok = peer->conn.on_datagram_inplace(dg, now_ns, dispatch, on_reset, read_file, false);
                                    maybe_offload_h3_handshake(*peer);
                                    if (!ok || peer->conn.quic().accepted_datagram()) {
                                        if (!was_established && peer->conn.is_established()) register_spare_cid(*peer);
                                        flush_peer(*peer, now_ns);
                                        if (peer->conn.is_closed()) erase_peer(peer);
                                        else schedule_peer_timer(peer, now_ns);
                                    }
                                });
                                flush_tx_batch();
                            }
                        }

                        // 2. Receive incoming UDP datagrams in batches (recvmmsg+UDP_GRO on Linux, nonblocking batch on macOS)
                        bool did_rx = false;
                        bool retried_short_receive = false;
                        for (unsigned batch_round = 0; udp_ready && !sender.blocked() && batch_round < kRxBatchRounds; ++batch_round) {
                            bool would_block = false;
                            const std::size_t cnt = receiver.receive(
                                shard_udp_fd, rx_meta, would_block,
                                batch_round == 0 ? std::exchange(udp_readable_hint, 0) : 0);
                            if (cnt == 0) break;
                            if (batch_round > 0 || did_work) now_ns = monotonic_ns();
                            did_rx = true;
                            std::array<H3PeerState*, kBatch> dirty_peers{};
                            std::size_t dirty_cnt = 0;
                            std::size_t batch_pkts_in = 0;
                            [[maybe_unused]] std::size_t batch_forwarded = 0;
                            [[maybe_unused]] std::size_t batch_forward_drops = 0;
                            auto mark_dirty = [&](H3PeerState* p) noexcept {
                                // Each datagram can touch at most one connection in this batch.
                                if (p->rx_dirty) return;
                                p->rx_dirty = true;
                                dirty_peers[dirty_cnt++] = p;
                            };
                            // O(1) per-peer 1-RTT datagram grouping across interleaved multi-client batches:
                            // preserves strict per-peer arrival order while keeping 8-way AES-ECB HP and
                            // QuicConnection L1d locality saturated even under N >= 8 concurrent clients.
                            std::array<H3PeerState*, kBatch> grp_peer{};
                            std::array<std::int8_t, kBatch> grp_head{};
                            std::array<std::int8_t, kBatch> grp_tail{};
                            std::array<std::int8_t, kBatch> grp_next{};
                            std::array<std::span<std::uint8_t>, kBatch> grp_dgrams{};
                            std::size_t grp_cnt = 0;
                            std::size_t grp_pkt_cnt = 0;
                            auto flush_peer_1rtt = [&](H3PeerState* target) {
                                const std::int8_t g = target->rx_1rtt_grp;
                                if (g < 0) return;
                                target->rx_1rtt_grp = -1;
                                const auto gu = static_cast<std::size_t>(g);
                                std::array<std::span<std::uint8_t>, kBatch> batch;
                                std::size_t n = 0;
                                for (int idx = grp_head[gu]; idx >= 0; idx = grp_next[static_cast<std::size_t>(idx)]) {
                                    batch[n++] = grp_dgrams[static_cast<std::size_t>(idx)];
                                }
                                grp_peer[gu] = nullptr;
                                grp_head[gu] = -1;
                                grp_tail[gu] = -1;
                                if (n > 0) {
                                    const bool ok = target->conn.quic().on_datagrams_1rtt_batch(
                                        std::span<const std::span<std::uint8_t>>(batch.data(), n), now_ns);
                                    if (!ok || target->conn.quic().accepted_datagram()) {
                                        target->h3_rx_pending = true;
                                        mark_dirty(target);
                                    }
                                }
                            };
                            auto flush_all_1rtt = [&]() {
                                if (grp_cnt == 0) return;
                                std::array<std::span<std::uint8_t>, kBatch> batch;
                                for (std::size_t gu = 0; gu < grp_cnt; ++gu) {
                                    H3PeerState* p = grp_peer[gu];
                                    if (!p) continue;
                                    p->rx_1rtt_grp = -1;
                                    std::size_t n = 0;
                                    for (int idx = grp_head[gu]; idx >= 0; idx = grp_next[static_cast<std::size_t>(idx)]) {
                                        batch[n++] = grp_dgrams[static_cast<std::size_t>(idx)];
                                    }
                                    if (n > 0) {
                                        const bool ok = p->conn.quic().on_datagrams_1rtt_batch(
                                            std::span<const std::span<std::uint8_t>>(batch.data(), n), now_ns);
                                        if (!ok || p->conn.quic().accepted_datagram()) {
                                            p->h3_rx_pending = true;
                                            mark_dirty(p);
                                        }
                                    }
                                }
                                grp_cnt = 0;
                                grp_pkt_cnt = 0;
                            };
                            for (std::size_t i = 0; i < cnt; ++i) {
                                if (rx_meta[i].truncated) continue;
                                ++batch_pkts_in;
                                const auto dg = std::span<std::uint8_t>(rx_meta[i].data, rx_meta[i].size);
                                const auto& from_ep = rx_meta[i].peer;

                                quic::ParsedPacketHeader hdr{quic::UninitTag{}};
                                if (!quic::parse_packet_header(dg, kLocalCidLen, hdr)) continue;

                                if (auto* found = by_cid.find(hdr.dcid)) {
                                    H3PeerState* peer = *found;
                                    const bool address_changed = peer->peer_ep != from_ep;
                                    // The handshake's amplification budget and validation belong to the initial endpoint.
                                    const bool was_established = peer->conn.is_established();
                                    if (was_established && !address_changed && hdr.type == quic::PacketType::OneRtt) [[likely]] {
                                        const auto pslot = static_cast<std::int8_t>(grp_pkt_cnt++);
                                        grp_dgrams[static_cast<std::size_t>(pslot)] = dg;
                                        grp_next[static_cast<std::size_t>(pslot)] = -1;
                                        if (peer->rx_1rtt_grp < 0) {
                                            const auto gu = grp_cnt++;
                                            peer->rx_1rtt_grp = static_cast<std::int8_t>(gu);
                                            grp_peer[gu] = peer;
                                            grp_head[gu] = pslot;
                                            grp_tail[gu] = pslot;
                                        } else {
                                            const auto gu = static_cast<std::size_t>(peer->rx_1rtt_grp);
                                            grp_next[static_cast<std::size_t>(grp_tail[gu])] = pslot;
                                            grp_tail[gu] = pslot;
                                        }
                                        continue;
                                    }
                                    flush_peer_1rtt(peer);
                                    if (address_changed &&
                                        (!was_established || !validate_path(*peer, from_ep, dg, now_ns))) continue;

                                    if (was_established && !address_changed) {
                                        const bool ok = peer->conn.quic().on_datagram_inplace(dg, now_ns);
                                        if (!ok || peer->conn.quic().accepted_datagram()) {
                                            peer->h3_rx_pending = true;
                                            mark_dirty(peer);
                                        }
                                        continue;
                                    }
                                    const auto dispatch = make_dispatch(*peer, now_ns);
                                    const auto on_reset = make_on_reset(*peer);
                                    const auto read_file = make_file_reader(*peer);
                                    if (address_changed) [[unlikely]] {
                                        auto pending = std::move(peer->path);
                                        mark_dirty(peer);
                                        if (!peer->conn.on_datagram_inplace(
                                                pending->first_packet, now_ns, dispatch, on_reset, read_file, false)) continue;
                                    }
                                    const bool ok = peer->conn.on_datagram_inplace(dg, now_ns, dispatch, on_reset, read_file, false);
                                    maybe_offload_h3_handshake(*peer);
                                    if (!ok || peer->conn.quic().accepted_datagram()) {
                                        if (!was_established && peer->conn.is_established()) register_spare_cid(*peer);
                                        mark_dirty(peer);
                                    }
                                    continue;
                                }

                                if constexpr (Sharded) {
                                    // Cross-shard 1-RTT/Handshake forwarding on multi-socket SO_REUSEPORT connection migration
                                    if (hdr.dcid.len == kLocalCidLen &&
                                        (hdr.type == quic::PacketType::OneRtt || hdr.type == quic::PacketType::Handshake) &&
                                        dg.size() <= quic::MaxUdpDatagramBytes) {
                                        const std::size_t owner = decode_cid_owner(hdr.dcid);
                                        if (owner < h3_shards && owner != h3_idx) {
                                            ForwardedH3Datagram fwd{};
                                            fwd.from = from_ep;
                                            fwd.len = static_cast<std::uint16_t>(dg.size());
                                            std::memcpy(fwd.data.data(), dg.data(), dg.size());
                                            auto& target = *(*h3_ctxs)[owner];
                                            if (target.forwarded_rx->try_emplace(std::move(fwd))) {
                                                ++batch_forwarded;
                                                target.poller.wake();
                                            } else {
                                                // A full destination queue is ordinary UDP loss;
                                                // never allocate or wait beyond its admission cap.
                                                ++batch_forward_drops;
                                            }
                                            continue;
                                        }
                                    }
                                }

                                // Unknown CID: check Version Negotiation or new RFC 9000 Initial
                                if (hdr.type != quic::PacketType::OneRtt &&
                                    hdr.version != quic::QuicVersion1 && hdr.version != 0) {
                                    const auto vn = quic::encode_version_negotiation(hdr.scid, hdr.dcid);
                                    bool wb = false;
                                    if (sys::udp_sendto_nonblocking(shard_udp_fd, vn, from_ep, wb) > 0) {
                                        impl_->server_stats.add(ServerStat::H3PacketsOut);
                                    }
                                    continue;
                                }

                                if (hdr.type == quic::PacketType::Initial && hdr.dcid.len >= 8 &&
                                    dg.size() >= quic::MinInitialDatagramBytes) {
                                    auto permit = impl_->h3_connection_limit.try_acquire();
                                    if (!permit) continue;
                                    quic::ConnectionId lscid{};
                                    for (int tries = 0; tries < 8; ++tries) {
                                        mint_shard_cid(lscid);
                                        if (!by_cid.contains(lscid)) break;
                                    }
                                    if (by_cid.contains(lscid)) continue;

                                    quic::QuicConnectionConfig qcfg{};
                                    qcfg.role = quic::QuicRole::Server;
                                    qcfg.tls_identity = impl_->cfg.tls_identity;
                                    qcfg.alpn = "h3";
                                    qcfg.tls_pq_only = impl_->cfg.tls_pq_only;
                                    qcfg.max_idle_timeout_ms = static_cast<std::uint64_t>(
                                        std::clamp(impl_->cfg.idle_keepalive_timeout_ms, 5'000, 120'000));
                                    qcfg.max_concurrent_bidi_streams = impl_->cfg.h2_max_concurrent_streams;
                                    qcfg.adaptive_transport = impl_->cfg.adaptive_transport;
                                    qcfg.async_client_hello = true;

                                    AdmittedPayload<H3PeerState> peer_owner(std::move(permit), qcfg, lscid, hdr.dcid, hdr.scid, from_ep, now_ns);
                                    H3PeerState* peer = peer_owner.get();
                                    peer->conn.set_alt_svc(impl_->alt_svc_header);
                                    peer->conn.apply_pressure(impl_->current_pressure());

                                    const auto dispatch = make_dispatch(*peer, now_ns);
                                    const auto on_reset = make_on_reset(*peer);
                                    const auto read_file = make_file_reader(*peer);
                                    if (peer->conn.on_datagram_inplace(dg, now_ns, dispatch, on_reset, read_file, false) &&
                                        peer->conn.quic().accepted_datagram()) {
                                        by_cid.emplace(lscid, peer);
                                        if (!(hdr.dcid == lscid) && !by_cid.contains(hdr.dcid)) {
                                            by_cid.emplace(hdr.dcid, peer);
                                        }
                                        peer->peers_idx = peers.size();
                                        peers.push_back(std::move(peer_owner));
                                        impl_->server_stats.add(ServerStat::H3Connections);
                                        maybe_offload_h3_handshake(*peer);
                                        mark_dirty(peer);
                                    }
                                }
                            }
                            flush_all_1rtt();
                            if (batch_pkts_in > 0) {
                                impl_->server_stats.add(ServerStat::H3PacketsIn, batch_pkts_in);
                            }
                            if constexpr (Sharded) {
                                if (batch_forwarded) impl_->h3_forwarded_packets.fetch_add(batch_forwarded, std::memory_order_relaxed);
                                if (batch_forward_drops) impl_->h3_forwarding_admission_drops.fetch_add(batch_forward_drops, std::memory_order_relaxed);
                            }
                            // Cross-peer TX batch coalescing across all dirty peers!
                            bool receive_again = false;
                            const bool can_receive_again = kYieldDirtyBurstToReceive && !would_block &&
                                batch_round + 1 < kRxBatchRounds && (cnt == kBatch || !retried_short_receive);
                            for (std::size_t di = 0; di < dirty_cnt; ++di) {
                                H3PeerState* p = dirty_peers[di];
                                p->rx_dirty = false;
                                if (p->h3_rx_pending) {
                                    p->h3_rx_pending = false;
                                    const auto dispatch = make_dispatch(*p, now_ns);
                                    const auto on_reset = make_on_reset(*p);
                                    const auto read_file = make_file_reader(*p);
                                    (void)p->conn.finish_datagram(now_ns, dispatch, on_reset, read_file, false);
                                    maybe_offload_h3_handshake(*p);
                                }
                                flush_peer(*p, now_ns, false, can_receive_again ? &receive_again : nullptr);
                                if (p->conn.is_closed()) erase_peer(p);
                                else schedule_peer_timer(p, now_ns);
                            }
                            flush_tx_batch();
                            if (would_block) break;
                            if (cnt < kBatch) {
                                if (!receive_again) break;
                                retried_short_receive = true;
                            }
                        }

                        // 3. Drive O(log P) intrusive indexed min-heap timers, active responding peers, and 100ms pressure feedback
                        if (did_rx) now_ns = monotonic_ns();
                        const bool push_pressure = (now_ns - last_pressure_push_ns) >= 100'000'000LL;
                        if (push_pressure) {
                            last_pressure_push_ns = now_ns;
                            const ServerPressureLevel cur_pressure = impl_->evaluate_pressure(now_ns);
                            if (cur_pressure != last_h3_pressure) {
                                last_h3_pressure = cur_pressure;
                                for (std::size_t i = 0; i < peers.size(); ++i) {
                                    peers[i]->conn.apply_pressure(cur_pressure);
                                }
                            }
                        }

                        // Include peers whose ACK or handshake output was interrupted by a full batch.
                        if (!responding_peers.empty()) {
                            for (std::size_t ri = responding_peers.size(); ri-- > 0;) {
                                if (ri >= responding_peers.size()) continue;
                                H3PeerState* peer = responding_peers[ri];
                                flush_peer(*peer, now_ns);
                                if (peer->conn.is_closed()) erase_peer(peer);
                                else schedule_peer_timer(peer, now_ns);
                            }
                            flush_tx_batch();
                        }

                        // Pop ONLY due timers from intrusive indexed min-heap (O(due * log P), zero weak_ptr, zero stale entries!).
                        due_peers.clear();
                        while (!timer_heap.empty() && timer_heap.front()->scheduled_deadline_ns <= now_ns) {
                            H3PeerState* peer = timer_heap.front();
                            remove_peer_timer(*peer);
                            due_peers.push_back(peer);
                        }
                        if (!due_peers.empty()) {
                            for (H3PeerState* peer : due_peers) {
                                peer->conn.on_timeout(now_ns, make_file_reader(*peer));
                                flush_peer(*peer, now_ns);
                                if (peer->conn.is_closed()) {
                                    erase_peer(peer);
                                } else {
                                    schedule_peer_timer(peer, now_ns);
                                }
                            }
                            flush_tx_batch();
                        }

                        const std::int64_t earliest_dl = timer_heap.empty() ? 0 : timer_heap.front()->scheduled_deadline_ns;

                        std::int64_t poll_wait_ns = peers.empty() ? 200'000'000LL : 25'000'000LL;
                        if (earliest_dl > 0) {
                            const std::int64_t rem_ns = earliest_dl - now_ns;
                            poll_wait_ns = std::clamp<std::int64_t>(rem_ns, 10'000LL, poll_wait_ns);
                        }
                        // A coalesced read can outlive the four-round packet budget.
                        // The socket may already be empty even with segments waiting.
                        const bool buffered_rx = receiver.buffered();
                        h3_ctx->poller.enter_wait_check();
                        if (impl_->internal_stop.load(std::memory_order_acquire) ||
                            h3_ctx->completed_handshakes.has_ready() ||
                            h3_ctx->completed.has_ready() || h3_ctx->completed_file_reads.has_ready() ||
                            forwarded_ready() ||
                            (buffered_rx && !sender.blocked())) {
                            h3_ctx->poller.cancel_wait();
                            udp_ready = true; // Check the socket even under continuous worker completions.
                            continue;
                        }
                        if (sender.blocked() != write_watched) {
                            write_watched = sender.blocked();
                            h3_ctx->poller.queue_modify(shard_udp_fd, 1, true, write_watched);
                        }
                        if (write_watched) {
                            poll_wait_ns = std::clamp<std::int64_t>(tx_retry_until - monotonic_ns(), 0, poll_wait_ns);
                        }
                        // Idle timers and worker wakes need no speculative receive syscall.
                        // The poller consumes wake notifications internally; DirWatcher events
                        // refresh dirty_epoch immediately without triggering a spurious UDP read.
                        const std::size_t h3_nev = h3_ctx->poller.wait_ns(evs, poll_wait_ns);
                        bool saw_udp_event = false;
                        udp_readable_hint = 0;
                        for (std::size_t ei = 0; ei < h3_nev; ++ei) {
                            if (evs[ei].user_data == kDirWatchEventTag) [[unlikely]] {
                                if (impl_->sync_static_dir_watcher) impl_->sync_static_dir_watcher();
                            } else {
                                saw_udp_event = true;
                                if (evs[ei].readable && evs[ei].readable_bytes_hint > 0) {
                                    udp_readable_hint = evs[ei].readable_bytes_hint;
                                }
                            }
                        }
                        udp_ready = saw_udp_event || buffered_rx;
                    }
                };
                if (h3_shards > 1) run_loop.template operator()<true>();
                else run_loop.template operator()<false>();

                // Graceful HTTP/3 shutdown: send GOAWAY + CONNECTION_CLOSE(H3_NO_ERROR) and best-effort flush
                const std::int64_t stop_ns = monotonic_ns();
                sender.clear();
                while (!peers.empty()) {
                    H3PeerState* peer = peers.back().get();
                    peer->conn.goaway();
                    peer->conn.quic().close(true, http3::h3_error::NoError, "shutdown");
                    flush_peer(*peer, stop_ns, true);
                    erase_peer(peer);
                }
                timer_heap.clear();
                responding_peers.clear();
                by_cid.clear();
                h3_ctx->completed_handshakes.drain([](CompletedH3Handshake&) {});
                h3_ctx->completed.drain([](CompletedH3Resp&) {});
                h3_ctx->completed_file_reads.drain([](CompletedH3FileRead&) {});
                if (h3_ctx->forwarded_rx) h3_ctx->forwarded_rx->drain([](ForwardedH3Datagram&) {});
            });
        }
    }
}

std::uint16_t HttpServer::bound_port() const noexcept {
    return impl_ ? impl_->local_port : 0;
}

std::uint16_t HttpServer::bound_http3_port() const noexcept {
    return impl_ ? impl_->local_h3_port : 0;
}

void HttpServer::run_until_stopped(std::atomic<bool>& stop_flag) {
    while (!stop_flag.load(std::memory_order_acquire) &&
           !impl_->internal_stop.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    stop();
}

void HttpServer::stop() noexcept {
    if (!impl_) return;
    if (impl_->cancel_static_cache) impl_->cancel_static_cache();
    impl_->stop_work_pool();
    impl_->workers.clear();
    {
        std::lock_guard lock(impl_->wake_mu);
        impl_->wake_reactors.clear();
    }
    for (int fd : impl_->extra_listener_fds) {
        if (fd >= 0) sys::close_fd(fd);
    }
    impl_->extra_listener_fds.clear();
    if (impl_->listener_fd >= 0) {
        sys::close_fd(impl_->listener_fd);
        impl_->listener_fd = -1;
    }
    for (int fd : impl_->extra_udp_fds) {
        if (fd >= 0) sys::close_fd(fd);
    }
    impl_->extra_udp_fds.clear();
    impl_->h3_udp_shards.store(0, std::memory_order_relaxed);
    if (impl_->udp_fd >= 0) {
        sys::close_fd(impl_->udp_fd);
        impl_->udp_fd = -1;
        impl_->local_h3_port = 0;
    }
}

} // namespace fsus::http
