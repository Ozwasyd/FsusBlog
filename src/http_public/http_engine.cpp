module;
#if defined(__aarch64__) || defined(__ARM_NEON)
#include <arm_neon.h>
#elif defined(__SSE2__)
#include <emmintrin.h>
#endif
module fsus.http;

import std;
import fsus.types;
import fsus.sys;
import fsus.crypto;
import fsus.drbg;
import fsus.tls;
import fsus.zip;
import fsus.aeds;
import fsus.pg;
import fsus.http.types;
import fsus.http2.hpack;
import fsus.http2.frames;
import fsus.http2.connection;
import fsus.http2.output;
import fsus.quic.wire;
import fsus.quic.connection;
import fsus.http3.connection;

namespace fsus::http {

namespace {

inline void cpu_pause_hint() noexcept {
#if defined(__aarch64__)
    asm volatile("isb" ::: "memory");
#elif defined(__x86_64__) || defined(_M_X64)
    asm volatile("pause" ::: "memory");
#endif
}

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
        Value val{};
        bool occupied = false;
    };

    static std::size_t hash_cid(const quic::ConnectionId& cid) noexcept {
        return quic::ConnectionIdHash{}(cid);
    }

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
    out.resize(32);
    alignas(16) std::uint64_t words[2] = {prng.next(), prng.next()};
    to_lower_hex_into(
        out.data(),
        std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(words), 16));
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
    static constexpr std::size_t kMaxDedicated = 16; // slots 0..14 TCP reactors, slot 15 H3 reactor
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

} // namespace

struct HttpServer::Impl {
    Router& router;
    RequestPipelineConfig cfg;
    ImmediateConcurrencyLimiter query_limiter;
    ImmediateConcurrencyLimiter command_limiter;
    ImmediateConcurrencyLimiter pdf_limiter;
    ShardedGcraLimiter gcra_limiter;

    ShardedServerStats server_stats;
    alignas(kCacheLine) std::atomic<std::uint8_t> live_pressure{0};
    alignas(kCacheLine) std::atomic<std::int64_t> last_pressure_eval_ns{0};

    int listener_fd = -1;
    std::vector<int> extra_listener_fds;
    std::uint16_t local_port = 0;
    int udp_fd = -1;
    std::uint16_t local_h3_port = 0;
    std::string alt_svc_header;
    std::atomic<bool> internal_stop{false};
    std::mutex wake_mu;
    std::vector<std::function<void()>> wake_reactors;
    std::vector<std::jthread> workers;

    struct BulkSendBudget {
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
        charge->previous_guard = std::move(response.lifetime_guard);
        response.lifetime_guard = std::move(charge);
        return true;
    }

    struct WorkPool {
        // Move-only inline-buffered task callable: eliminates per-enqueue heap allocations
        // for all server worker closures (which exceed std::function's 24-byte SBO), with
        // automatic heap fallback if a future callable exceeds 256 bytes.
        template <std::size_t InlineCap = 256>
        class InlineTaskFn {
        public:
            InlineTaskFn() noexcept = default;
            InlineTaskFn(std::nullptr_t) noexcept {}
            InlineTaskFn(const InlineTaskFn&) = delete;
            InlineTaskFn& operator=(const InlineTaskFn&) = delete;

            InlineTaskFn(InlineTaskFn&& other) noexcept {
                if (other.ops_ != nullptr) {
                    other.ops_->move_to(&other.storage_, &storage_);
                    ops_ = other.ops_;
                    other.ops_ = nullptr;
                }
            }

            InlineTaskFn& operator=(InlineTaskFn&& other) noexcept {
                if (this != &other) {
                    reset();
                    if (other.ops_ != nullptr) {
                        other.ops_->move_to(&other.storage_, &storage_);
                        ops_ = other.ops_;
                        other.ops_ = nullptr;
                    }
                }
                return *this;
            }

            template <class F>
            static constexpr bool fits_inline() noexcept {
                using Fn = std::remove_cvref_t<F>;
                return sizeof(Fn) <= InlineCap &&
                       alignof(Fn) <= alignof(std::max_align_t) &&
                       std::is_nothrow_move_constructible_v<Fn>;
            }

            template <class F>
                requires (!std::same_as<std::remove_cvref_t<F>, InlineTaskFn> &&
                          std::invocable<std::remove_cvref_t<F>&>)
            InlineTaskFn(F&& fn) {
                using Fn = std::remove_cvref_t<F>;
                if constexpr (fits_inline<Fn>()) {
                    std::construct_at(reinterpret_cast<Fn*>(&storage_), std::forward<F>(fn));
                    ops_ = &kInlineOps<Fn>;
                } else {
                    auto* heap = new Fn(std::forward<F>(fn));
                    std::construct_at(reinterpret_cast<Fn**>(&storage_), heap);
                    ops_ = &kHeapOps<Fn>;
                }
            }

            ~InlineTaskFn() noexcept { reset(); }

            void reset() noexcept {
                if (ops_ != nullptr) {
                    ops_->destroy(&storage_);
                    ops_ = nullptr;
                }
            }

            explicit operator bool() const noexcept { return ops_ != nullptr; }

            void operator()() { ops_->invoke(&storage_); }

        private:
            struct Ops {
                void (*invoke)(void*);
                void (*move_to)(void* src, void* dst) noexcept;
                void (*destroy)(void*) noexcept;
            };

            template <class Fn>
            static constexpr Ops kInlineOps{
                [](void* p) { (*std::launder(static_cast<Fn*>(p)))(); },
                [](void* src, void* dst) noexcept {
                    auto* s = std::launder(static_cast<Fn*>(src));
                    std::construct_at(static_cast<Fn*>(dst), std::move(*s));
                    std::destroy_at(s);
                },
                [](void* p) noexcept { std::destroy_at(std::launder(static_cast<Fn*>(p))); },
            };

            template <class Fn>
            static constexpr Ops kHeapOps{
                [](void* p) { (**std::launder(static_cast<Fn**>(p)))(); },
                [](void* src, void* dst) noexcept {
                    auto* s = std::launder(static_cast<Fn**>(src));
                    std::construct_at(static_cast<Fn**>(dst), *s);
                    *s = nullptr;
                },
                [](void* p) noexcept {
                    auto* s = std::launder(static_cast<Fn**>(p));
                    delete *s;
                    std::destroy_at(s);
                },
            };

            alignas(std::max_align_t) std::byte storage_[InlineCap];
            const Ops* ops_ = nullptr;
        };

        explicit WorkPool(std::size_t capacity, bool prune_cancelled = false)
            : capacity(std::max<std::size_t>(1, capacity)),
              ring_cap(std::max<std::size_t>(2, std::bit_ceil(this->capacity))),
              ring_mask(ring_cap - 1),
              prune_cancelled(prune_cancelled) {
            if (prune_cancelled) {
                prune_ring.resize(ring_cap);
            } else {
                mpmc_ring = std::make_unique<MpmcSlot[]>(ring_cap);
                for (std::size_t i = 0; i < ring_cap; ++i) {
                    mpmc_ring[i].seq.store(i, std::memory_order_relaxed);
                }
            }
        }

        struct Task {
            InlineTaskFn<256> run;
            std::stop_token cancel;
        };

        struct alignas(kCacheLine) MpmcSlot {
            std::atomic<std::size_t> seq{0};
            Task task;
        };

        struct alignas(kCacheLine) GateStripe {
            std::atomic<std::uint64_t> active{0};
        };
        static constexpr std::size_t kGateStripes = 64;

        [[nodiscard]] static std::size_t gate_stripe_index() noexcept {
            static std::atomic<std::size_t> next_stripe{0};
            thread_local const std::size_t idx =
                next_stripe.fetch_add(1, std::memory_order_relaxed) & (kGateStripes - 1);
            return idx;
        }

        template <class F>
        bool enqueue_inline(F&& task, std::stop_token cancel = {}) {
            static_assert(InlineTaskFn<256>::fits_inline<F>(),
                          "Hot WorkPool task must fit in 256B inline buffer with nothrow move");
            return enqueue(std::forward<F>(task), std::move(cancel));
        }

        template <class F>
        bool enqueue(F&& task, std::stop_token cancel = {}) {
            if (cancel.stop_requested()) return false;
            InlineTaskFn<256> fn(std::forward<F>(task));
            if (prune_cancelled) [[unlikely]] {
                bool should_notify = false;
                {
                    std::lock_guard lock(mu);
                    if (closed || cancel.stop_requested()) return false;
                    if (count >= capacity) {
                        std::size_t write = 0;
                        for (std::size_t i = 0; i < count; ++i) {
                            const std::size_t src = (head + i) & ring_mask;
                            if (prune_ring[src].cancel.stop_requested()) {
                                prune_ring[src] = Task{};
                            } else {
                                const std::size_t dst = (head + write) & ring_mask;
                                if (dst != src) {
                                    prune_ring[dst] = std::move(prune_ring[src]);
                                    prune_ring[src] = Task{};
                                }
                                ++write;
                            }
                        }
                        count = write;
                        if (count == 0) head = 0;
                    }
                    if (count >= capacity) return false;
                    prune_ring[(head + count) & ring_mask] = Task{std::move(fn), std::move(cancel)};
                    ++count;
                    queued_approx.store(count, std::memory_order_relaxed);
                    should_notify = (waiting_threads > 0);
                }
                if (should_notify) cv.notify_one();
                return true;
            }

            // Lock-free Vyukov bounded MPMC ring enqueue with 64-stripe Dekker gate (zero shared gate CAS!).
            if (gate_closed.load(std::memory_order_relaxed)) [[unlikely]] return false;
            auto& gstripe = gate_stripes[gate_stripe_index()].active;
            gstripe.fetch_add(1, std::memory_order_seq_cst);
            if (gate_closed.load(std::memory_order_seq_cst)) [[unlikely]] {
                gstripe.fetch_sub(1, std::memory_order_release);
                return false;
            }
            struct GateGuard {
                std::atomic<std::uint64_t>& g;
                ~GateGuard() noexcept { g.fetch_sub(1, std::memory_order_release); }
            } gg{gstripe};

            if (cancel.stop_requested()) return false;
            std::size_t pos = enqueue_pos.load(std::memory_order_relaxed);
            for (;;) {
                MpmcSlot& sl = mpmc_ring[pos & ring_mask];
                const std::size_t seq = sl.seq.load(std::memory_order_acquire);
                const std::ptrdiff_t diff = static_cast<std::ptrdiff_t>(seq) - static_cast<std::ptrdiff_t>(pos);
                if (diff == 0) {
                    if (capacity < ring_cap) {
                        const std::size_t deq = dequeue_pos.load(std::memory_order_relaxed);
                        if (static_cast<std::ptrdiff_t>(pos - deq) >= static_cast<std::ptrdiff_t>(capacity)) {
                            return false;
                        }
                    }
                    if (enqueue_pos.compare_exchange_weak(pos, pos + 1, std::memory_order_relaxed)) {
                        sl.task = Task{std::move(fn), std::move(cancel)};
                        sl.seq.store(pos + 1, std::memory_order_release);
                        // seq_cst load pairs with worker's seq_cst increment of waiting_workers (zero lost wakeups).
                        if (waiting_workers.load(std::memory_order_seq_cst) > 0) {
                            wake_seq.fetch_add(1, std::memory_order_seq_cst);
                            wake_seq.notify_one();
                        }
                        return true;
                    }
                } else if (diff < 0) {
                    return false;
                } else {
                    pos = enqueue_pos.load(std::memory_order_relaxed);
                }
            }
        }

        bool try_dequeue_mpmc(Task& out) noexcept {
            std::size_t pos = dequeue_pos.load(std::memory_order_relaxed);
            for (;;) {
                MpmcSlot& sl = mpmc_ring[pos & ring_mask];
                const std::size_t seq = sl.seq.load(std::memory_order_acquire);
                const std::ptrdiff_t diff = static_cast<std::ptrdiff_t>(seq) - static_cast<std::ptrdiff_t>(pos + 1);
                if (diff == 0) {
                    if (dequeue_pos.compare_exchange_weak(pos, pos + 1, std::memory_order_relaxed)) {
                        out = std::move(sl.task);
                        sl.task = Task{};
                        sl.seq.store(pos + ring_cap, std::memory_order_release);
                        return true;
                    }
                } else if (diff < 0) {
                    return false;
                } else {
                    pos = dequeue_pos.load(std::memory_order_relaxed);
                }
            }
        }

        void start(std::size_t n) {
            if (prune_cancelled) {
                {
                    std::lock_guard lock(mu);
                    closed = false;
                }
                threads.reserve(n);
                for (std::size_t i = 0; i < n; ++i) {
                    threads.emplace_back([this] {
                        sys::set_thread_worker_priority();
                        while (true) {
                            Task task;
                            {
                                std::unique_lock lock(mu);
                                while (!closed && count == 0) {
                                    ++waiting_threads;
                                    cv.wait(lock);
                                    --waiting_threads;
                                }
                                if (count == 0) break;
                                task = std::move(prune_ring[head]);
                                prune_ring[head] = Task{};
                                head = (head + 1) & ring_mask;
                                --count;
                                if (count == 0) head = 0;
                                queued_approx.store(count, std::memory_order_relaxed);
                            }
                            if (!task.cancel.stop_requested()) try { task.run(); } catch (...) {}
                        }
                    });
                }
                return;
            }

            enqueue_pos.store(0, std::memory_order_relaxed);
            dequeue_pos.store(0, std::memory_order_relaxed);
            queued_approx.store(0, std::memory_order_relaxed);
            waiting_workers.store(0, std::memory_order_relaxed);
            for (std::size_t i = 0; i < ring_cap; ++i) {
                mpmc_ring[i].task = Task{};
                mpmc_ring[i].seq.store(i, std::memory_order_relaxed);
            }
            drain_flag.store(true, std::memory_order_relaxed);
            closed_settled.store(false, std::memory_order_relaxed);
            for (auto& gs : gate_stripes) gs.active.store(0, std::memory_order_relaxed);
            gate_closed.store(false, std::memory_order_release);

            threads.reserve(n);
            for (std::size_t i = 0; i < n; ++i) {
                threads.emplace_back([this] {
                    sys::set_thread_worker_priority();
                    while (true) {
                        Task task;
                        bool got = try_dequeue_mpmc(task);
                        if (!got) {
                            for (unsigned spin = 0; spin < 48; ++spin) {
                                cpu_pause_hint();
                                if (try_dequeue_mpmc(task)) {
                                    got = true;
                                    break;
                                }
                            }
                        }
                        if (got) {
                            if (!task.cancel.stop_requested()) try { task.run(); } catch (...) {}
                            continue;
                        }

                        waiting_workers.fetch_add(1, std::memory_order_seq_cst);
                        const std::uint32_t observed = wake_seq.load(std::memory_order_seq_cst);
                        if (try_dequeue_mpmc(task)) {
                            waiting_workers.fetch_sub(1, std::memory_order_relaxed);
                            if (!task.cancel.stop_requested()) try { task.run(); } catch (...) {}
                            continue;
                        }
                        if (closed_settled.load(std::memory_order_seq_cst)) {
                            if (!drain_flag.load(std::memory_order_acquire) || !try_dequeue_mpmc(task)) {
                                waiting_workers.fetch_sub(1, std::memory_order_relaxed);
                                break;
                            }
                            waiting_workers.fetch_sub(1, std::memory_order_relaxed);
                            if (!task.cancel.stop_requested()) try { task.run(); } catch (...) {}
                            continue;
                        }
                        wake_seq.wait(observed, std::memory_order_acquire);
                        waiting_workers.fetch_sub(1, std::memory_order_relaxed);
                    }
                });
            }
        }

        void close(bool drain) noexcept {
            if (prune_cancelled) {
                {
                    std::lock_guard lock(mu);
                    closed = true;
                    if (!drain) {
                        for (std::size_t i = 0; i < count; ++i) {
                            prune_ring[(head + i) & ring_mask] = Task{};
                        }
                        head = 0;
                        count = 0;
                        queued_approx.store(0, std::memory_order_relaxed);
                    }
                }
                cv.notify_all();
                return;
            }

            drain_flag.store(drain, std::memory_order_release);
            gate_closed.store(true, std::memory_order_seq_cst);
            for (auto& gs : gate_stripes) {
                while (gs.active.load(std::memory_order_acquire) != 0) {
                    std::this_thread::yield();
                }
            }
            if (!drain) {
                Task discard;
                while (try_dequeue_mpmc(discard)) {}
            }
            closed_settled.store(true, std::memory_order_seq_cst);
            wake_seq.fetch_add(1, std::memory_order_seq_cst);
            wake_seq.notify_all();
        }

        void join() noexcept { threads.clear(); }

        [[nodiscard]] std::size_t approx_depth() const noexcept {
            if (prune_cancelled) return queued_approx.load(std::memory_order_relaxed);
            const std::size_t enq = enqueue_pos.load(std::memory_order_relaxed);
            const std::size_t deq = dequeue_pos.load(std::memory_order_relaxed);
            const std::ptrdiff_t diff = static_cast<std::ptrdiff_t>(enq - deq);
            return diff > 0 ? static_cast<std::size_t>(diff) : 0;
        }

        const std::size_t capacity;
        const std::size_t ring_cap;
        const std::size_t ring_mask;
        const bool prune_cancelled;
        alignas(kCacheLine) std::atomic<std::size_t> enqueue_pos{0};
        alignas(kCacheLine) std::atomic<std::size_t> dequeue_pos{0};
        alignas(kCacheLine) std::atomic<std::size_t> queued_approx{0};
        alignas(kCacheLine) std::atomic<bool> gate_closed{true};
        std::array<GateStripe, kGateStripes> gate_stripes{};
        alignas(kCacheLine) std::atomic<std::uint32_t> waiting_workers{0};
        alignas(kCacheLine) std::atomic<std::uint32_t> wake_seq{0};
        std::atomic<bool> drain_flag{true};
        std::atomic<bool> closed_settled{true};
        std::unique_ptr<MpmcSlot[]> mpmc_ring;

        // Pruning fallback state (used solely by low-concurrency bulk_export_work)
        alignas(kCacheLine) std::mutex mu;
        std::condition_variable cv;
        std::vector<Task> prune_ring;
        std::size_t head = 0;
        std::size_t count = 0;
        std::size_t waiting_threads = 0;
        bool closed = true;

        std::vector<std::jthread> threads;
    };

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

        void open() noexcept { state.store(0, std::memory_order_release); }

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
    ResumeGate resume_gate;

    // CPU-heavy cold renders never park threads that are needed by DB/disk work.
    WorkPool general_work{4096};
    WorkPool cold_work;
    WorkPool bulk_export_work{6, true};
    static constexpr std::ptrdiff_t H2FileReadCap = 128;
    using H2FileSlots = std::counting_semaphore<H2FileReadCap>;
    template<class Read>
    struct ChargedFileRead : Read {
        explicit ChargedFileRead(H2FileSlots& slots) : slots(slots) {}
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
        H2FileSlots& slots;
        std::ptrdiff_t charged_slots = 0;
    };
    using H2FileRead = ChargedFileRead<http2::Connection::FileRead>;
    using H3FileRead = ChargedFileRead<http3::ServerConnection::FileRead>;
    H2FileSlots h2_file_slots{H2FileReadCap};
    WorkPool h2_file_work{H2FileReadCap};

    Impl(Router& r, RequestPipelineConfig pcfg)
        : router(r),
          cfg(std::move(pcfg)),
          query_limiter(std::max(1, pcfg.query_permits)),
          command_limiter(std::max(1, pcfg.command_permits)),
          pdf_limiter(std::max(1, pcfg.pdf_permits)),
          cold_work(static_cast<std::size_t>(std::clamp(cfg.query_permits, 1, 4096))) {}

    void start_work_pool() {
        resume_gate.open();
        std::size_t n = cfg.work_threads;
        if (n == 0) {
            unsigned hw = std::thread::hardware_concurrency();
            n = std::clamp<std::size_t>(hw == 0 ? 8 : static_cast<std::size_t>(hw) * 2, 8, 32);
        }
        general_work.start(n);
        cold_work.start(4);
        bulk_export_work.start(3);
        if (cfg.enable_http2 || cfg.enable_http3) h2_file_work.start(4);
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
        resume_gate.close_and_drain();
        general_work.close(true);
        cold_work.close(false); // Queued reads have no effects; the reactor is closing their sockets.
        bulk_export_work.close(false);
        h2_file_work.close(false);
        general_work.join();
        cold_work.join();
        bulk_export_work.join();
        h2_file_work.join();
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

    static bool is_valid_forwarded_ip(std::string_view ip) noexcept {
        if (ip.empty() || ip.size() > 45) return false;
        if (ip.find('%') != std::string_view::npos || ip.find('[') != std::string_view::npos ||
            ip.find(',') != std::string_view::npos || ip.find(' ') != std::string_view::npos) {
            return false;
        }
        if (IpCidrTable::parse_ipv4(ip).has_value()) return true;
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
        if (auto sfs = req.header("Sec-Fetch-Site")) {
            if (!ascii_iequals(*sfs, "same-origin")) return false;
        }
        const std::size_t orig_count = req.header_count("Origin");
        if (orig_count > 1) return false;
        if (orig_count == 1) {
            auto origin = req.header("Origin");
            if (!origin || *origin == "null") return false;
            if (!origin_matches(*origin, req.scheme, req.host)) return false;
            if (admin_only_route && cfg.public_origin_authority.has_value() && cfg.public_origin_scheme.has_value()) {
                if (!origin_matches(*origin, *cfg.public_origin_scheme, *cfg.public_origin_authority)) return false;
            }
        }
        return true;
    }

    // Returns true if dynamic gzip exceeded reactor CPU budget and requires WorkPool offload
    bool maybe_apply_gzip(const Request& req, Response& resp) {
        if (resp.status != 200 || req.method == Method::Head || resp.sendfile_fd >= 0) return false;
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
        if (raw.empty()) return false;

        if (!resp.precompressed_gzip_body.empty() && resp.precompressed_gzip_body.size() < raw.size()) {
            resp.shared_body = resp.precompressed_gzip_body;
            resp.owned_body.clear();
            resp.set_header("Content-Encoding", "gzip");
            resp.set_header("Vary", "Accept-Encoding");
            server_stats.add(ServerStat::GzipServed);
            return false;
        }

        if (resp.allow_dynamic_gzip && dynamic_gzip_size_eligible(raw.size())) {
            // Hard reactor CPU guard: never run >= 8 KiB dynamic DEFLATE synchronously on a network event loop thread!
            if (req.on_reactor_thread && raw.size() >= 8192) {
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
            if (resp.sendfile_fd >= 0) {
                sys::close_fd(resp.sendfile_fd);
                resp.sendfile_fd = -1;
            }
            return resp;
        }

        // Final post-commit lease verification for non-error responses on protected endpoints.
        // Pure in-memory nonblocking fast-path routes already checked lease_is_current() microseconds
        // earlier on the reactor thread and perform no DB/I/O writes, so skip the duplicate check.
        if (resp.status < 500 && cfg.lease_is_current &&
            !(req.on_reactor_thread && meta.nonblocking_fast_path) &&
            !cfg.lease_is_current()) {
            if (resp.sendfile_fd >= 0) {
                sys::close_fd(resp.sendfile_fd);
                resp.sendfile_fd = -1;
            }
            return make_pipeline_error(req, 503, "This operation is temporarily unavailable.", "lease_unavailable");
        }

        if (maybe_apply_gzip(req, resp)) {
            if (resp.sendfile_fd >= 0) {
                sys::close_fd(resp.sendfile_fd);
                resp.sendfile_fd = -1;
            }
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
        auto xff = req.header("X-Forwarded-For");
        auto xfp = req.header("X-Forwarded-Proto");
        if (req.header_count("X-Forwarded-For") != 1 || req.header_count("X-Forwarded-Proto") != 1 ||
            !xff || !xfp || !is_valid_forwarded_ip(*xff) || (*xfp != "https" && *xfp != "http")) {
            return make_pipeline_error(req, 400, "Invalid forwarding headers.");
        }
        req.remote_ip = std::string(*xff);
        req.scheme = std::string(*xfp);
        req.is_https = (*xfp == "https");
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
                std::string allow_hdr;
                for (std::size_t i = 0; i < matched.allowed_methods.size(); ++i) {
                    if (i > 0) allow_hdr += ", ";
                    allow_hdr += method_name(matched.allowed_methods[i]);
                }
                auto r = make_pipeline_error(req, 405, "Method not allowed.");
                r.set_header("Allow", allow_hdr);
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
                if (auto ed = req.header("Early-Data"); ed && *ed == "1") {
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
        : fd_(fd), conn_id_(conn_id), poller_(poller), wake_queue_(wake_queue) {}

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
    void mark_closed() noexcept { open_.store(false, std::memory_order_release); }

    bool flush_pending() {
        while (true) {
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
        return enqueue_shared(std::move(buf), true);
    }

private:
    struct PendingChunk {
        std::shared_ptr<const std::vector<std::uint8_t>> buf;
        std::size_t off = 0;
    };

    bool enqueue_shared(std::shared_ptr<const std::vector<std::uint8_t>> buf, bool allow_when_closing) {
        if (!allow_when_closing && !is_open()) return false;
        bool ok = false;
        {
            std::lock_guard lk(mu_);
            if (!allow_when_closing &&
                (queue_.size() >= kMaxPendingFrames || pending_bytes_ + buf->size() > kMaxPendingBytes)) {
                open_.store(false, std::memory_order_release);
            } else {
                pending_bytes_ += buf->size();
                queue_.push_back(PendingChunk{std::move(buf), 0});
                wake_queue_.push({fd_, conn_id_});
                ok = true;
            }
        }
        poller_.wake();
        return ok;
    }

    int fd_;
    std::uint64_t conn_id_;
    sys::EventPoller& poller_;
    LockFreeMpscQueue<std::pair<int, std::uint64_t>>& wake_queue_;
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
        for (auto& item : pending_completions) {
            if (item.response.sendfile_fd >= 0) sys::close_fd(item.response.sendfile_fd);
        }
    }
    H2ConnState(const H2ConnState&) = delete;
    H2ConnState& operator=(const H2ConnState&) = delete;

    void reset_for_reuse(http2::ConnectionConfig cfg) noexcept {
        in_flight_cancels.cancel_all();
        for (auto& item : pending_completions) {
            if (item.response.sendfile_fd >= 0) sys::close_fd(item.response.sendfile_fd);
        }
        pending_completions.clear();
        input_end = 0;
        consumed = 0;
        connection.reset_for_reuse(std::move(cfg));
        output.reset_for_reuse();
        next_send_wake_ns = 0;
        file_read_ready_for_drive = false;
        read_eof = false;
        closing = false;
    }

    // Leave receive buffer uninitialized: only bytes written by recv/handoff are read.
    std::array<std::uint8_t, InputCap> input;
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

struct ConnState {
    int fd = -1;
    std::uint64_t conn_id = 0;
    std::size_t active_idx = std::numeric_limits<std::size_t>::max();
    std::string remote_ip;
    bool is_loopback = false;
    ConnProtocol protocol = ConnProtocol::Http1;
    bool keep_alive = true;
    bool is_websocket = false;
    bool in_flight_async = false;
    bool bulk_export_in_flight = false;
    bool bulk_export_read_eof = false;
    std::optional<std::stop_source> deferred_stop;
    bool want_read = false;
    bool want_write = false;

    std::int64_t last_activity_ns = 0;
    std::int64_t header_start_ns = 0;
    ConnState* lru_prev = nullptr;
    ConnState* lru_next = nullptr;
    ConnState* hdr_prev = nullptr;
    ConnState* hdr_next = nullptr;
    ConnState* h2_prev = nullptr;
    ConnState* h2_next = nullptr;
    bool in_lru_list = false;
    bool in_hdr_list = false;
    bool in_h2_list = false;
    ConnGcraLease gcra_lease{};

    std::string in_buf;
    std::size_t in_consumed = 0;
    std::size_t header_scan_from = 0;
    std::size_t pending_header_end = 0;
    std::size_t pending_message_size = 0;

    // Scatter-gather zero-copy HTTP/1.1 response state + progressive paced sendfile state
    std::string resp_header_bytes;
    Response active_resp;
    std::size_t hdr_sent = 0;
    std::size_t body_sent = 0;
    std::int64_t sendfile_next_ns = 0;
    bool has_active_resp = false;

    // WebSocket state
    std::shared_ptr<SocketWsConn> ws_conn;
    const WebSocketHandler* ws_handler = nullptr;

    // Native HTTP/2 (h2 / h2c) state — allocated only once a connection selects HTTP/2.
    std::unique_ptr<H2ConnState> h2;

    // Native TCP PQ-TLS 1.3 state (active when RequestPipelineConfig::enable_tcp_tls == true)
    std::unique_ptr<tls::Tls13TcpServer> tls;
    std::vector<std::uint8_t> tls_tx_buf;
    std::size_t tls_tx_sent = 0;
    bool tls_peer_eof = false;

    void reset_for_reuse() noexcept {
        fd = -1;
        conn_id = 0;
        active_idx = std::numeric_limits<std::size_t>::max();
        remote_ip.clear();
        is_loopback = false;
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
        pending_header_end = 0;
        pending_message_size = 0;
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
        if (tls_tx_buf.capacity() > 65536) std::vector<std::uint8_t>{}.swap(tls_tx_buf);
        else tls_tx_buf.clear();
        tls_tx_sent = 0;
        tls_peer_eof = false;
    }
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

enum class ParseStep { Incomplete, Ready, BadRequest, PayloadTooLarge };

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

alignas(64) constexpr auto kH1TokenLut = build_h1_token_lut();
alignas(64) constexpr auto kH1ValueLut = build_h1_value_lut();

[[nodiscard]] inline bool is_valid_h1_token(std::string_view s) noexcept {
    if (s.empty()) return false;
    for (unsigned char c : s) {
        if (!kH1TokenLut[c]) [[unlikely]] return false;
    }
    return true;
}

[[nodiscard]] inline bool is_valid_h1_value(std::string_view s) noexcept {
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
ParseStep try_parse_http_view(ConnState& cs, const char* base, std::size_t avail,
                              std::size_t& out_consumed, Request& out_req) {
    if (avail == 0 || avail < cs.pending_message_size) return ParseStep::Incomplete;

    const std::string_view sv(base, avail);
    const auto hdr_end = cs.pending_message_size != 0
        ? cs.pending_header_end : find_crlfcrlf(sv, cs.header_scan_from);
    if (hdr_end == std::string_view::npos) {
        // Only the last three bytes can start a delimiter crossing recv calls.
        cs.header_scan_from = avail > 3 ? avail - 3 : 0;
        return (avail > kMaxHttpHeaderBytes) ? ParseStep::BadRequest : ParseStep::Incomplete;
    }
    if (hdr_end > kMaxHttpHeaderBytes) [[unlikely]] return ParseStep::BadRequest;

    const std::string_view hdr_block = sv.substr(0, hdr_end);
    const std::size_t line_end = hdr_block.find("\r\n");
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

    // Recycle BOTH out_req.headers vector storage AND inner std::string/route_params capacities in place!
    out_req.reset_non_headers_for_reuse(true);
    const std::size_t prev_hdr_cnt = out_req.headers.size();
    if (out_req.headers.capacity() < 16) out_req.headers.reserve(16);
    out_req.remote_ip.assign(cs.remote_ip);
    out_req.peer_is_loopback = cs.is_loopback;
    if (fast_get) [[likely]] {
        out_req.method = Method::Get;
        out_req.raw_method.assign("GET", 3);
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
    while (pos < hdr_block.size()) {
        const std::size_t nl = hdr_block.find("\r\n", pos);
        const std::string_view line = (nl == std::string_view::npos) ? hdr_block.substr(pos) : hdr_block.substr(pos, nl - pos);
        pos = (nl == std::string_view::npos) ? hdr_block.size() : nl + 2;
        if (line.empty()) continue;
        const auto col = line.find(':');
        if (col == std::string_view::npos || col == 0) [[unlikely]] {
            out_req.headers.resize(hdr_idx);
            return ParseStep::BadRequest;
        }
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
                    out_req.host.assign(hval);
                    fast_slot = 0;
                }
                break;
            case 5:
                if (ascii_iequals(hname, "Range")) fast_slot = 1;
                break;
            case 6:
                if (ascii_iequals(hname, "Cookie")) {
                    parse_cookies(hval, out_req.cookies);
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
            slot.name.assign(hname);
            slot.value.assign(hval);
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
    out_req.mark_headers_indexed();

    if (is_http11 && out_req.host.empty()) [[unlikely]] return ParseStep::BadRequest;

    const std::size_t total_needed = hdr_end + 4 + content_len;
    if (avail < total_needed) {
        cs.pending_header_end = hdr_end;
        cs.pending_message_size = total_needed;
        return ParseStep::Incomplete;
    }

    cs.pending_message_size = 0;
    cs.header_scan_from = 0;
    if (content_len > 0) {
        const auto* bstart = reinterpret_cast<const std::uint8_t*>(base + hdr_end + 4);
        out_req.body.assign(bstart, bstart + content_len);
    } else if (out_req.body.capacity() > 64 * 1024) {
        std::vector<std::uint8_t>{}.swap(out_req.body);
    }
    out_consumed = total_needed;
    return ParseStep::Ready;
}

ParseStep try_parse_http_request(ConnState& cs, Request& out_req) {
    const std::size_t avail = cs.in_buf.size() - cs.in_consumed;
    std::size_t consumed = 0;
    const auto step = try_parse_http_view(cs, cs.in_buf.data() + cs.in_consumed, avail, consumed, out_req);
    if (step == ParseStep::Incomplete) {
        if (cs.pending_message_size != 0) {
            if (cs.in_consumed > 0) {
                std::memmove(cs.in_buf.data(), cs.in_buf.data() + cs.in_consumed, avail);
                cs.in_buf.resize(avail);
                cs.in_consumed = 0;
            }
            // Progressive bounded pre-reservation: blocks spoofed large Content-Length memory bombs
            // while avoiding repeated geometric reallocs on genuine large uploads.
            const std::size_t body_have = avail > cs.pending_header_end + 4 ? avail - (cs.pending_header_end + 4) : 0;
            const std::size_t progressive = cs.pending_header_end + 4 + std::max<std::size_t>(64 * 1024, body_have * 4);
            const std::size_t target_cap = std::min(cs.pending_message_size, progressive);
            if (cs.in_buf.capacity() < target_cap) {
                cs.in_buf.reserve(target_cap);
            }
        }
        return ParseStep::Incomplete;
    }
    if (step == ParseStep::Ready) {
        cs.in_consumed += consumed;
        if (cs.in_consumed == cs.in_buf.size()) {
            if (cs.in_buf.capacity() > 64 * 1024) {
                std::string{}.swap(cs.in_buf);
            } else {
                cs.in_buf.clear();
            }
            cs.in_consumed = 0;
        }
    }
    return step;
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

    std::size_t content_len = 0;
    if (resp.sendfile_fd >= 0) content_len = resp.sendfile_length;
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
        if (const auto type = resp.content_type(); !type.empty()) {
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
        if (!put_sv(kStaticSecBlockH1)) return 0;
        if (req.is_https) {
            if (!put_raw("Strict-Transport-Security: ", 27)) return 0;
            if (!put_sv(kStaticHstsHeader)) return 0;
            if (!put_raw("\r\n", 2)) return 0;
        }
    }
    if (!put_raw("\r\n", 2)) return 0;
    return static_cast<std::size_t>(p - dst);
}

void serialize_http_headers_into(const Request& req, const Response& resp, bool keep_alive,
                                 std::string& out, std::string_view alt_svc = {}) {
    static constexpr std::string_view kStaticSecBlock = kStaticSecBlockH1;

    std::size_t content_len = 0;
    if (resp.sendfile_fd >= 0) content_len = resp.sendfile_length;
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

    bool has_trace = false, has_alt_svc = false;
    bool ov_nosniff = false, ov_xfo = false, ov_ref = false, ov_perm = false, ov_csp = false, ov_hsts = false;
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
    if (resp.sendfile_fd >= 0) {
        sys::close_fd(resp.sendfile_fd);
        resp.sendfile_fd = -1;
    }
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
        constexpr std::size_t kMaxCacheBytes = 64 * 1024 * 1024;
        struct StaticDistAsset {
            std::uint64_t dev = 0;
            std::uint64_t ino = 0;
            std::size_t size = 0;
            std::int64_t mtime_ns = 0;
            std::string mime;
            std::string etag;
            std::vector<std::uint8_t> raw;
            std::vector<std::uint8_t> gzip;
            mutable std::atomic<std::uint64_t> verified_epoch{0};
        };
        struct StaticDistCache {
            using AssetMap = std::unordered_map<std::string, std::shared_ptr<const StaticDistAsset>, TransparentStrHash, std::equal_to<>>;

            std::string dist_root;
            sys::DirWatcher dir_watcher;
            std::atomic<std::uint64_t> dirty_epoch{1};
            WaitFreeStripedRcu<AssetMap, 32, 8> map_rcu;
            std::mutex writer_mu;
            std::shared_ptr<const AssetMap> canonical_map = std::make_shared<AssetMap>();
            StaticDistCacheBudget budget{kMaxCacheBytes};

            static bool is_compressible_ext(std::string_view p) noexcept {
                return p.ends_with(".js") || p.ends_with(".mjs") || p.ends_with(".css") ||
                       p.ends_with(".html") || p.ends_with(".svg") || p.ends_with(".json") ||
                       p.ends_with(".wasm") || p.ends_with(".webmanifest") ||
                       p.ends_with(".xml") || p.ends_with(".txt") || p.ends_with(".map");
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
                std::string_view rel, sys::RegularFile& opened, std::uint64_t epoch) const {
                auto raw = opened.file.read_all(kMaxFileBytes);
                if (raw.size() != opened.size) return nullptr;
                auto asset = std::make_shared<StaticDistAsset>();
                asset->dev = opened.dev;
                asset->ino = opened.ino;
                asset->size = opened.size;
                asset->mtime_ns = opened.mtime_ns;
                asset->mime = std::string(guess_static_mime(rel));
                const auto dig = crypto::Sha256::hash(raw);
                asset->etag = "W/\"" + to_lower_hex(std::span<const std::uint8_t>(dig.data(), 12)) + "\"";
                auto gz = zip::gzip_compress(raw, 6);
                if (!gz.empty() && gz.size() + 64 < raw.size()) {
                    asset->gzip = std::move(gz);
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
                    if (budget.used() + st.size > kMaxCacheBytes) continue;
                    try {
                        auto opened = sys::try_open_static_file(dist_root, rel);
                        if (!opened) continue;
                        if (auto asset = build_asset(rel, *opened, init_epoch)) {
                            const auto cost = asset->raw.size() + asset->gzip.size();
                            if (budget.try_replace(0, cost)) {
                                staging.emplace(rel, std::move(asset));
                            }
                        }
                    } catch (...) {}
                }
            }

            void retain(std::string_view rel, const std::shared_ptr<const StaticDistAsset>& fresh, std::uint64_t epoch) {
                std::lock_guard lock(writer_mu);
                const bool watched = watch_dir_locked(parent_dir_for(rel));
                fresh->verified_epoch.store(watched ? epoch : 0, std::memory_order_release);
                auto next_map = std::make_shared<AssetMap>(*canonical_map);
                auto it = next_map->find(rel);
                if (it == next_map->end()) {
                    it = next_map->try_emplace(std::string(rel)).first;
                }
                const auto& previous = it->second;
                const auto old_cost = previous ? previous->raw.size() + previous->gzip.size() : 0;
                const auto fresh_cost = fresh->raw.size() + fresh->gzip.size();
                if (budget.try_replace(old_cost, fresh_cost)) {
                    it->second = fresh;
                } else {
                    next_map->erase(it);
                    budget.release(old_cost);
                }
                canonical_map = next_map;
                map_rcu.store(std::move(next_map));
            }

            void evict(std::string_view rel) {
                {
                    const auto g = map_rcu.read_guard();
                    if (!g || g->find(rel) == g->end()) return;
                }
                std::lock_guard lock(writer_mu);
                auto cur_it = canonical_map->find(rel);
                if (cur_it == canonical_map->end()) return;
                auto next_map = std::make_shared<AssetMap>(*canonical_map);
                auto it = next_map->find(rel);
                if (it != next_map->end()) {
                    const auto old_cost = it->second ? it->second->raw.size() + it->second->gzip.size() : 0;
                    next_map->erase(it);
                    budget.release(old_cost);
                    canonical_map = next_map;
                    map_rcu.store(std::move(next_map));
                }
            }

            std::shared_ptr<const StaticDistAsset> get_or_refresh(
                std::string_view rel, sys::RegularFile& opened, std::uint64_t cur_epoch) {
                if (auto g = map_rcu.read_guard(); g) {
                    if (auto it = g->find(rel); it != g->end()) {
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
                    }
                }
                auto fresh = build_asset(rel, opened, 0);
                if (!fresh) return nullptr;
                retain(rel, fresh, cur_epoch);
                return fresh;
            }
        };

        auto cache = std::make_shared<StaticDistCache>();
        cache->dist_root = impl_->cfg.web_dist_dir;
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
            // (0 WorkPool handoffs, 0 locks, 0 openat/fstat/close syscalls, 0 shared_ptr refcount bounces).
            // Any DirWatcher mutation, uncached file, symlink, sendfile asset, or assets/sfc/* defers to WorkPool.
            if (req.on_reactor_thread) {
                if (!cache->dir_watcher.valid() || cache->dir_watcher.has_pending_nonblocking()) {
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
                    if (auto asset = cache->get_or_refresh(name, *opened, cur_epoch)) {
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
                        r.lifetime_guard = std::move(asset);
                        r.allow_dynamic_gzip = false;
                        return r;
                    }
                }

                Response r;
                r.set_content_type(guess_static_mime(rel_path));
                if (cc) r.set_header("Cache-Control", *cc);
                r.sendfile_length = opened->size;
                r.sendfile_fd = opened->file.release();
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
        }, RouteMetadata{RatePolicy::None, false, false, true, false, false});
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
        .pressure_level = impl_->current_pressure(),
    };
}

void HttpServer::bind_and_start(std::string_view host, std::uint16_t port, std::size_t io_threads) {
    impl_->listener_fd = sys::create_nonblocking_listener(host, port, 1024);
    impl_->local_port = sys::socket_local_port(impl_->listener_fd);
    impl_->local_h3_port = 0;
    impl_->alt_svc_header.clear();
    if (impl_->cfg.enable_http3 && impl_->cfg.tls_identity) {
        const std::uint16_t req_udp_port = impl_->cfg.http3_port;
        if (req_udp_port == 0) {
            try {
                impl_->udp_fd = sys::create_nonblocking_udp_listener(host, impl_->local_port, false);
            } catch (...) {
                if (port != 0) throw;
                impl_->udp_fd = sys::create_nonblocking_udp_listener(host, 0, false);
            }
        } else {
            impl_->udp_fd = sys::create_nonblocking_udp_listener(host, req_udp_port, false);
        }
        impl_->local_h3_port = sys::socket_local_port(impl_->udp_fd);
        if (impl_->cfg.advertise_alt_svc && impl_->local_h3_port != 0) {
            impl_->alt_svc_header = std::format("h3=\":{}\"; ma=86400", impl_->local_h3_port);
        }
    }
    impl_->internal_stop.store(false, std::memory_order_release);
    impl_->start_work_pool();

    if (io_threads == 0) {
        unsigned hw = std::thread::hardware_concurrency();
        io_threads = std::clamp<std::size_t>(hw == 0 ? 4 : hw, 2, 8);
    }

    struct CompletedResp {
        int fd = -1;
        std::uint64_t conn_id = 0;
        std::uint32_t h2_stream_id = 0;
        bool keep_alive = true;
        std::shared_ptr<Request> req_ptr;
        Response resp;
    };

    struct CompletedH2FileRead {
        int fd;
        std::uint64_t conn_id;
        std::uint32_t stream_id;
        std::shared_ptr<http2::Connection::FileRead> read;
    };

    static constexpr std::uint64_t kListenerEventTag = std::numeric_limits<std::uint64_t>::max() - 1ULL;

    struct alignas(kCacheLine) WorkerCtx {
        sys::EventPoller poller;
        int own_listener_fd = -1; // Per-reactor direct accept FD (io_threads==1 or Linux SO_REUSEPORT)
        LockFreeMpscQueue<sys::AcceptedClient> incoming_clients;
        LockFreeMpscQueue<CompletedResp> completed;
        LockFreeMpscQueue<CompletedH2FileRead> completed_h2_file_reads;
        LockFreeMpscQueue<std::pair<int, std::uint64_t>> ws_flush_wakes;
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
                extras.push_back(sys::create_nonblocking_listener(host, impl_->local_port, 1024));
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
        impl_->workers.emplace_back([this, worker_ctxs, wi]() {
            sys::set_thread_io_priority();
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
            auto acquire_work_req = [&](Request& src) -> std::shared_ptr<Request> {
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
                ptr->reset_for_reuse();
                if (ptr->body.capacity() > 65536) std::vector<std::uint8_t>{}.swap(ptr->body);
                if (ptr->headers.capacity() > 64) std::vector<HeaderPair>{}.swap(ptr->headers);
                req_free_pool.push_back(std::move(ptr));
            };

            // Persistent reactor-local 4x16 KiB TLS burst encryption buffer (zero per-call heap alloc, L1/L2 warm).
            constexpr std::size_t kTlsBurstMaxRecs = 4;
            constexpr std::size_t kTlsBurstRecStride = 16448;
            auto tls_burst_buf = std::make_unique_for_overwrite<std::uint8_t[]>(kTlsBurstMaxRecs * kTlsBurstRecStride);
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

            auto close_conn = [&](int cfd) {
                if (ConnState* cs = conns.find(cfd)) {
                    if (cs->deferred_stop) cs->deferred_stop->request_stop();
                    if (cs->active_resp.sendfile_fd >= 0) {
                        sys::close_fd(cs->active_resp.sendfile_fd);
                        cs->active_resp.sendfile_fd = -1;
                    }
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

            auto flush_tls_tx = [&](ConnState& cs, std::int64_t now_ns) -> int {
                while (cs.tls_tx_sent < cs.tls_tx_buf.size()) {
                    bool wb = false;
                    const auto n = sys::send_nonblocking(
                        cs.fd,
                        std::span<const std::uint8_t>(cs.tls_tx_buf.data() + cs.tls_tx_sent,
                                                      cs.tls_tx_buf.size() - cs.tls_tx_sent),
                        wb);
                    if (n > 0) {
                        conns.touch_activity(cs, now_ns);
                        cs.tls_tx_sent += static_cast<std::size_t>(n);
                    } else if (wb) {
                        // Amortized O(1) dead-prefix compaction prevents unbounded multi-GB growth under sustained backpressure!
                        if (cs.tls_tx_sent >= 32768 && cs.tls_tx_sent * 2 >= cs.tls_tx_buf.size()) {
                            const std::size_t rem = cs.tls_tx_buf.size() - cs.tls_tx_sent;
                            std::memmove(cs.tls_tx_buf.data(), cs.tls_tx_buf.data() + cs.tls_tx_sent, rem);
                            cs.tls_tx_buf.resize(rem);
                            cs.tls_tx_sent = 0;
                        }
                        return 0;
                    } else {
                        return -1;
                    }
                }
                if (cs.tls_tx_buf.capacity() > 131072) {
                    std::vector<std::uint8_t>{}.swap(cs.tls_tx_buf);
                } else {
                    cs.tls_tx_buf.clear();
                }
                cs.tls_tx_sent = 0;
                return 1;
            };

            auto pump_tls_rx = [&](ConnState& cs, std::int64_t now_ns) -> int {
                if (!cs.tls) return 0;
                const bool was_complete = cs.tls->is_complete();
                bool wb = false;
                const auto n = sys::recv_nonblocking(cs.fd, rbuf, wb);
                if (n < 0) return wb ? 0 : -1;
                if (n == 0) {
                    if (wb) return 0;
                    cs.tls_peer_eof = true;
                    return cs.tls->is_complete() ? 1 : -1;
                }
                conns.touch_activity(cs, now_ns);
                if (!cs.tls->feed_encrypted(std::span<const std::uint8_t>(rbuf.data(), static_cast<std::size_t>(n)),
                                            cs.in_buf, cs.tls_tx_buf)) {
                    (void)flush_tls_tx(cs, now_ns);
                    return -1;
                }
                if (cs.tls->peer_closed()) cs.tls_peer_eof = true;
                if (flush_tls_tx(cs, now_ns) < 0) return -1;
                if (!was_complete && cs.tls->is_complete()) {
                    if (cs.in_buf.size() == cs.in_consumed) conns.set_header_timer(cs, 0);
                    if (cs.tls->negotiated_alpn() == "http/1.1" && cs.protocol == ConnProtocol::Probing) {
                        cs.protocol = ConnProtocol::Http1;
                    }
                }
                return 1;
            };

            auto pump_tls_rx_h2 = [&](ConnState& cs, std::int64_t now_ns) -> int {
                if (!cs.tls || !cs.h2) return 0;
                auto& h2 = *cs.h2;
                const auto buffered_now = h2.input_end - h2.consumed;
                if (buffered_now == 0) {
                    h2.input_end = h2.consumed = 0;
                } else if (h2.consumed > 0 && (H2ConnState::InputCap - h2.input_end) < 16384) {
                    std::memmove(h2.input.data(), h2.input.data() + h2.consumed, buffered_now);
                    h2.input_end = buffered_now;
                    h2.consumed = 0;
                }
                bool wb = false;
                const auto n = sys::recv_nonblocking(cs.fd, rbuf, wb);
                if (n < 0) return wb ? 0 : -1;
                if (n == 0) {
                    if (wb) return 0;
                    cs.tls_peer_eof = true;
                    return 1;
                }
                conns.touch_activity(cs, now_ns);
                if (!cs.tls->feed_encrypted_into(
                        std::span<const std::uint8_t>(rbuf.data(), static_cast<std::size_t>(n)),
                        h2.input.data(), h2.input_end, H2ConnState::InputCap,
                        cs.in_buf, cs.tls_tx_buf)) {
                    (void)flush_tls_tx(cs, now_ns);
                    return -1;
                }
                if (cs.tls->peer_closed()) cs.tls_peer_eof = true;
                if (flush_tls_tx(cs, now_ns) < 0) return -1;
                return 1;
            };

            auto flush_ws_conn = [&](ConnState& cs, std::int64_t now_ns) -> bool {
                if (!cs.ws_conn) return false;
                if (!cs.tls) return cs.ws_conn->flush_pending();
                if (flush_tls_tx(cs, now_ns) < 0) {
                    cs.ws_conn->mark_closed();
                    return false;
                }
                bool more_ws = false;
                if (cs.tls_tx_buf.size() - cs.tls_tx_sent < 65536) {
                    more_ws = cs.ws_conn->drain_into_tls(*cs.tls, cs.tls_tx_buf, 65536);
                } else {
                    more_ws = true;
                }
                const int fl = flush_tls_tx(cs, now_ns);
                if (fl < 0) {
                    cs.ws_conn->mark_closed();
                    return false;
                }
                return more_ws || (cs.tls_tx_sent < cs.tls_tx_buf.size());
            };

            auto flush_h2_output = [&](ConnState& cs, std::int64_t now_ns) -> http2::WriteResult {
                auto& h2 = *cs.h2;
                if (!cs.tls) {
                    http2::WriteResult last = http2::WriteResult::Empty;
                    for (unsigned i = 0; i < 32 && !h2.output.empty(); ++i) {
                        last = h2.output.flush_fd(cs.fd);
                        if (last == http2::WriteResult::Failed) return last;
                        if (last == http2::WriteResult::Progress) conns.touch_activity(cs, now_ns);
                        else break;
                    }
                    return last;
                }
                const int pre = flush_tls_tx(cs, now_ns);
                if (pre < 0) return http2::WriteResult::Failed;
                if (pre == 0) return http2::WriteResult::Blocked;
                http2::WriteResult last = http2::WriteResult::Empty;
                auto writer = [&](std::span<const sys::IoSpan> spans, bool& wb) -> std::ptrdiff_t {
                    wb = false;
                    if (cs.tls_tx_buf.size() - cs.tls_tx_sent >= 65536) {
                        const int fl = flush_tls_tx(cs, now_ns);
                        if (fl < 0) return -1;
                        if (fl == 0) { wb = true; return -1; }
                    }
                    // Coalesce multiple HTTP/2 frame spans (HEADERS hdr + HPACK + DATA hdr + body)
                    // into minimal <=16 KiB PQ-TLS 1.3 records with zero intermediate heap allocations!
                    std::array<std::span<const std::uint8_t>, 64> iov_parts{};
                    std::size_t iov_cnt = 0;
                    std::size_t accepted = 0;
                    const std::size_t cur_pending = cs.tls_tx_buf.size() - cs.tls_tx_sent;
                    const std::size_t budget = (cur_pending < 65536) ? (65536 - cur_pending) : 0;
                    for (const auto& sp : spans) {
                        if (sp.size == 0) continue;
                        if (iov_cnt >= iov_parts.size()) break;
                        const std::size_t take = (accepted == 0) ? sp.size : std::min(sp.size, budget - accepted);
                        if (take == 0) break;
                        iov_parts[iov_cnt++] = std::span<const std::uint8_t>(sp.data, take);
                        accepted += take;
                        if (accepted >= budget) break;
                    }
                    if (iov_cnt == 0) return 0;
                    // Zero-allocation multi-record PQ-TLS 1.3 encrypt (up to 4 x 16 KiB = 64 KiB) + single writev!
                    if (cs.tls_tx_buf.empty() && accepted <= kTlsBurstMaxRecs * 16384) [[likely]] {
                        std::array<sys::IoSpan, kTlsBurstMaxRecs> tx_iov{};
                        std::size_t rec_cnt = 0;
                        std::size_t p_idx = 0;
                        std::size_t p_off = 0;
                        bool encrypt_ok = true;
                        while (p_idx < iov_cnt && rec_cnt < kTlsBurstMaxRecs) {
                            std::array<std::span<const std::uint8_t>, 64> rec_parts{};
                            std::size_t rp_cnt = 0;
                            std::size_t rem_rec = 16384;
                            while (p_idx < iov_cnt && rem_rec > 0 && rp_cnt < rec_parts.size()) {
                                const auto& cur = iov_parts[p_idx];
                                const std::size_t avail = cur.size() - p_off;
                                const std::size_t chunk = std::min(avail, rem_rec);
                                rec_parts[rp_cnt++] = cur.subspan(p_off, chunk);
                                p_off += chunk;
                                rem_rec -= chunk;
                                if (p_off == cur.size()) {
                                    ++p_idx;
                                    p_off = 0;
                                }
                            }
                            std::uint8_t* dst_rec = tls_burst_buf.get() + rec_cnt * kTlsBurstRecStride;
                            const std::size_t rec_len = cs.tls->encrypt_app_data_into(
                                std::span<const std::span<const std::uint8_t>>(rec_parts.data(), rp_cnt),
                                dst_rec, kTlsBurstRecStride);
                            if (rec_len == 0) [[unlikely]] { encrypt_ok = false; break; }
                            tx_iov[rec_cnt++] = sys::IoSpan{dst_rec, rec_len};
                        }
                        if (encrypt_ok && p_idx == iov_cnt && rec_cnt > 0) [[likely]] {
                            std::size_t cur_iov = 0;
                            std::size_t cur_off = 0;
                            while (cur_iov < rec_cnt) {
                                bool swb = false;
                                std::ptrdiff_t written = 0;
                                if (rec_cnt - cur_iov == 1) {
                                    written = sys::send_nonblocking(
                                        cs.fd,
                                        std::span<const std::uint8_t>(tx_iov[cur_iov].data + cur_off,
                                                                      tx_iov[cur_iov].size - cur_off),
                                        swb);
                                } else {
                                    std::array<sys::IoSpan, kTlsBurstMaxRecs> rem_iov{};
                                    std::size_t rcnt = 0;
                                    rem_iov[rcnt++] = sys::IoSpan{
                                        tx_iov[cur_iov].data + cur_off, tx_iov[cur_iov].size - cur_off};
                                    for (std::size_t k = cur_iov + 1; k < rec_cnt; ++k) rem_iov[rcnt++] = tx_iov[k];
                                    written = sys::writev_nonblocking(
                                        cs.fd, std::span<const sys::IoSpan>(rem_iov.data(), rcnt), swb);
                                }
                                if (written > 0) [[likely]] {
                                    conns.touch_activity(cs, now_ns);
                                    std::size_t adv = static_cast<std::size_t>(written);
                                    while (cur_iov < rec_cnt && adv > 0) {
                                        const std::size_t rem_span = tx_iov[cur_iov].size - cur_off;
                                        if (adv < rem_span) {
                                            cur_off += adv;
                                            adv = 0;
                                        } else {
                                            adv -= rem_span;
                                            ++cur_iov;
                                            cur_off = 0;
                                        }
                                    }
                                } else if (swb) {
                                    std::size_t tail_bytes = 0;
                                    for (std::size_t k = cur_iov; k < rec_cnt; ++k) {
                                        tail_bytes += tx_iov[k].size - (k == cur_iov ? cur_off : 0);
                                    }
                                    cs.tls_tx_buf.reserve(tail_bytes);
                                    for (std::size_t k = cur_iov; k < rec_cnt; ++k) {
                                        const std::size_t off = (k == cur_iov) ? cur_off : 0;
                                        cs.tls_tx_buf.insert(cs.tls_tx_buf.end(),
                                                             tx_iov[k].data + off,
                                                             tx_iov[k].data + tx_iov[k].size);
                                    }
                                    cs.tls_tx_sent = 0;
                                    break;
                                } else {
                                    return -1;
                                }
                            }
                            return static_cast<std::ptrdiff_t>(accepted);
                        }
                    }
                    cs.tls->encrypt_app_data_iov(
                        std::span<const std::span<const std::uint8_t>>(iov_parts.data(), iov_cnt),
                        cs.tls_tx_buf);
                    const int fl = flush_tls_tx(cs, now_ns);
                    if (fl < 0) return -1;
                    return static_cast<std::ptrdiff_t>(accepted);
                };
                for (unsigned i = 0; i < 32 && !h2.output.empty(); ++i) {
                    last = h2.output.flush_wide(http2::OutputQueue::WriteRef(writer));
                    if (last == http2::WriteResult::Failed) return last;
                    if (last == http2::WriteResult::Progress) conns.touch_activity(cs, now_ns);
                    else break;
                    if (cs.tls_tx_sent < cs.tls_tx_buf.size()) break;
                }
                if (cs.tls_tx_sent < cs.tls_tx_buf.size()) {
                    const int post = flush_tls_tx(cs, now_ns);
                    if (post < 0) return http2::WriteResult::Failed;
                    if (post == 0) return http2::WriteResult::Blocked;
                }
                return last;
            };

            auto try_flush_http = [&](ConnState& cs, std::int64_t now_ns) -> bool {
                if (!cs.has_active_resp) return true;
                const auto& r = cs.active_resp;
                std::span<const std::uint8_t> body_span =
                    !r.shared_body.empty() ? r.shared_body : std::span<const std::uint8_t>(r.owned_body);

                if (cs.tls) {
                    const int pre = flush_tls_tx(cs, now_ns);
                    if (pre < 0) return false;
                    if (pre == 0) { set_interest(cs, false, true); return true; }

                    while (cs.hdr_sent < cs.resp_header_bytes.size() ||
                           (r.sendfile_fd < 0 && cs.body_sent < body_span.size())) {
                        std::array<std::span<const std::uint8_t>, 2> parts{};
                        std::size_t pcnt = 0;
                        std::size_t rem_budget = 65536;
                        if (cs.hdr_sent < cs.resp_header_bytes.size()) {
                            const std::size_t take = std::min<std::size_t>(
                                cs.resp_header_bytes.size() - cs.hdr_sent, rem_budget);
                            parts[pcnt++] = std::span<const std::uint8_t>(
                                reinterpret_cast<const std::uint8_t*>(cs.resp_header_bytes.data()) + cs.hdr_sent, take);
                            cs.hdr_sent += take;
                            rem_budget -= take;
                        }
                        if (r.sendfile_fd < 0 && cs.body_sent < body_span.size() && rem_budget > 0) {
                            const std::size_t take = std::min<std::size_t>(
                                body_span.size() - cs.body_sent, rem_budget);
                            parts[pcnt++] = body_span.subspan(cs.body_sent, take);
                            cs.body_sent += take;
                        }
                        if (pcnt > 0) {
                            cs.tls->encrypt_app_data_iov(
                                std::span<const std::span<const std::uint8_t>>(parts.data(), pcnt),
                                cs.tls_tx_buf);
                        }
                        const int fl = flush_tls_tx(cs, now_ns);
                        if (fl < 0) return false;
                        if (fl == 0) { set_interest(cs, false, true); return true; }
                    }

                    while (r.sendfile_fd >= 0 && cs.body_sent < r.sendfile_length) {
                        const bool paced = (r.sendfile_burst_bytes > 0 && r.sendfile_pace_bytes_per_sec > 0 &&
                                            cs.body_sent >= r.sendfile_burst_bytes);
                        if (paced) {
                            if (cs.sendfile_next_ns > now_ns) {
                                set_interest(cs, false, false);
                                return true;
                            }
                            if (r.sendfile_still_valid && !r.sendfile_still_valid()) return false;
                        }
                        std::size_t to_send = std::min<std::size_t>(r.sendfile_length - cs.body_sent, 16384);
                        if (r.sendfile_burst_bytes > 0 && cs.body_sent < r.sendfile_burst_bytes) {
                            to_send = std::min<std::size_t>(to_send, r.sendfile_burst_bytes - cs.body_sent);
                        }
                        const auto got = sys::pread_fd(r.sendfile_fd, std::span(rbuf).first(to_send), r.sendfile_offset + cs.body_sent);
                        if (got <= 0) return false;
                        cs.tls->encrypt_app_data(std::span<const std::uint8_t>(rbuf.data(), static_cast<std::size_t>(got)), cs.tls_tx_buf);
                        cs.body_sent += static_cast<std::size_t>(got);
                        const int fl = flush_tls_tx(cs, now_ns);
                        if (fl < 0) return false;
                        if (paced && cs.body_sent < r.sendfile_length) {
                            std::int64_t delay_ns =
                                (static_cast<std::int64_t>(got) * 1'000'000'000LL) /
                                static_cast<std::int64_t>(r.sendfile_pace_bytes_per_sec);
                            cs.sendfile_next_ns = now_ns + std::max<std::int64_t>(delay_ns, 1'000'000LL);
                            paced_heap.push(PacedEntry{cs.sendfile_next_ns, cs.fd, cs.conn_id});
                            set_interest(cs, false, fl == 0);
                            return true;
                        }
                        if (fl == 0) { set_interest(cs, false, true); return true; }
                    }

                    const int fin_fl = flush_tls_tx(cs, now_ns);
                    if (fin_fl < 0) return false;
                    if (fin_fl == 0) { set_interest(cs, false, true); return true; }

                    if (cs.active_resp.sendfile_fd >= 0) {
                        sys::close_fd(cs.active_resp.sendfile_fd);
                        cs.active_resp.sendfile_fd = -1;
                    }
                    cs.has_active_resp = false;
                    cs.active_resp = Response{};
                    if (cs.resp_header_bytes.capacity() > 8192) std::string{}.swap(cs.resp_header_bytes);
                    else cs.resp_header_bytes.clear();
                    cs.hdr_sent = 0;
                    cs.body_sent = 0;
                    cs.sendfile_next_ns = 0;
                    conns.touch_activity(cs, now_ns);
                    if (!cs.keep_alive) {
                        cs.tls->append_close_notify(cs.tls_tx_buf);
                        (void)flush_tls_tx(cs, now_ns);
                        return false;
                    }
                    set_interest(cs, true, false);
                    return true;
                }

                // Step 1a: Coalesce HTTP/1.1 headers + initial sendfile burst in 1 syscall (macOS sf_hdtr / Linux MSG_MORE).
                while (r.sendfile_fd >= 0 && cs.hdr_sent < cs.resp_header_bytes.size() &&
                       cs.body_sent == 0 && r.sendfile_length > 0) {
                    const std::size_t hdr_rem = cs.resp_header_bytes.size() - cs.hdr_sent;
                    std::size_t to_send = r.sendfile_length;
                    if (r.sendfile_burst_bytes > 0) {
                        to_send = std::min<std::size_t>(to_send, r.sendfile_burst_bytes);
                    }
                    bool wb = false;
                    const auto sent = sys::sendfile_with_headers_nonblocking(
                        cs.fd,
                        std::span<const std::uint8_t>(
                            reinterpret_cast<const std::uint8_t*>(cs.resp_header_bytes.data()) + cs.hdr_sent,
                            hdr_rem),
                        r.sendfile_fd,
                        r.sendfile_offset,
                        to_send,
                        wb);
                    if (sent > 0) {
                        conns.touch_activity(cs, now_ns);
                        const auto nsent = static_cast<std::size_t>(sent);
                        if (nsent <= hdr_rem) {
                            cs.hdr_sent += nsent;
                        } else {
                            cs.hdr_sent = cs.resp_header_bytes.size();
                            cs.body_sent += (nsent - hdr_rem);
                        }
                        if (wb && (cs.hdr_sent < cs.resp_header_bytes.size() || cs.body_sent < r.sendfile_length)) {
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

                // Step 1b: Scatter-gather writev(header + memory body) in a single syscall
                while (cs.hdr_sent < cs.resp_header_bytes.size() ||
                       (r.sendfile_fd < 0 && cs.body_sent < body_span.size())) {
                    std::array<sys::IoSpan, 2> iov{};
                    std::size_t iov_cnt = 0;
                    if (cs.hdr_sent < cs.resp_header_bytes.size()) {
                        iov[iov_cnt++] = sys::IoSpan{
                            reinterpret_cast<const std::uint8_t*>(cs.resp_header_bytes.data()) + cs.hdr_sent,
                            cs.resp_header_bytes.size() - cs.hdr_sent
                        };
                    }
                    if (r.sendfile_fd < 0 && cs.body_sent < body_span.size()) {
                        iov[iov_cnt++] = sys::IoSpan{
                            body_span.data() + cs.body_sent,
                            body_span.size() - cs.body_sent
                        };
                    }
                    bool wb = false;
                    auto written = sys::writev_nonblocking(cs.fd, std::span<const sys::IoSpan>(iov.data(), iov_cnt), wb);
                    if (written > 0) {
                        conns.touch_activity(cs, now_ns);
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
                while (r.sendfile_fd >= 0 && cs.body_sent < r.sendfile_length) {
                    const bool paced = (r.sendfile_burst_bytes > 0 && r.sendfile_pace_bytes_per_sec > 0 &&
                                        cs.body_sent >= r.sendfile_burst_bytes);
                    if (paced) {
                        if (cs.sendfile_next_ns > now_ns) {
                            set_interest(cs, false, false);
                            return true;
                        }
                        if (r.sendfile_still_valid && !r.sendfile_still_valid()) {
                            return false;
                        }
                    }
                    std::size_t to_send = r.sendfile_length - cs.body_sent;
                    if (paced) {
                        to_send = std::min<std::size_t>(to_send, 65536);
                    } else if (r.sendfile_burst_bytes > 0 && cs.body_sent < r.sendfile_burst_bytes) {
                        to_send = std::min<std::size_t>(to_send, r.sendfile_burst_bytes - cs.body_sent);
                    }
                    bool wb = false;
                    auto sent = sys::sendfile_nonblocking(
                        cs.fd, r.sendfile_fd, r.sendfile_offset + cs.body_sent, to_send, wb);
                    if (sent > 0) {
                        conns.touch_activity(cs, now_ns);
                        cs.body_sent += static_cast<std::size_t>(sent);
                        if (paced && cs.body_sent < r.sendfile_length) {
                            std::int64_t delay_ns =
                                (static_cast<std::int64_t>(sent) * 1'000'000'000LL) /
                                static_cast<std::int64_t>(r.sendfile_pace_bytes_per_sec);
                            cs.sendfile_next_ns = now_ns + std::max<std::int64_t>(delay_ns, 1'000'000LL);
                            paced_heap.push(PacedEntry{cs.sendfile_next_ns, cs.fd, cs.conn_id});
                            set_interest(cs, false, false);
                            return true;
                        }
                        if (wb && cs.body_sent < r.sendfile_length) {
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

                if (cs.active_resp.sendfile_fd >= 0) {
                    sys::close_fd(cs.active_resp.sendfile_fd);
                    cs.active_resp.sendfile_fd = -1;
                }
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
                if (!cs.keep_alive) return false;
                set_interest(cs, true, false);
                return true;
            };

            // Shortest-path zero-copy direct synchronous flush for inline HTTP/1.1 responses:
            // - Fast stack header serialization directly into L1-hot tx_buf[4096] (0 std::string heap touch).
            // - Coalesces header + <=4 KiB body into ONE single sys::send_nonblocking() syscall (0 iovec overhead).
            // - Keeps resp.rcu_pin on stack (0 shared_ptr refcount atomics across cores, 0 cs.active_resp move).
            // - Only spills remaining bytes + promotes rcu_pin -> lifetime_guard on EAGAIN or sendfile.
            auto try_flush_inline_http = [&](ConnState& cs, const Request& req, Response& resp, std::int64_t now_ns) -> bool {
                if (resp.sendfile_fd >= 0) [[unlikely]] {
                    serialize_http_headers_into(req, resp, cs.keep_alive, cs.resp_header_bytes, impl_->alt_svc_header);
                    if (req.method == Method::Head) strip_head_body(resp);
                    resp.materialize_lifetime_guard();
                    cs.active_resp = std::move(resp);
                    cs.has_active_resp = true;
                    return try_flush_http(cs, now_ns);
                }

                alignas(64) char tx_buf[4096];
                std::size_t hdr_len = serialize_http_headers_fast(
                    req, resp, cs.keep_alive, impl_->alt_svc_header, tx_buf, sizeof(tx_buf));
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

                    // Zero-allocation stack PQ-TLS 1.3 shortest path (coalesces header + body <=16 KiB into 1 single record + 1 send()!).
                    if (cs.tls_tx_buf.empty() && total_plain <= 16384) [[likely]] {
                        alignas(64) std::uint8_t tls_rec[16448];
                        const std::size_t rec_len = cs.tls->encrypt_app_data_into(
                            std::span<const std::span<const std::uint8_t>>(parts.data(), pcnt),
                            tls_rec, sizeof(tls_rec));
                        if (rec_len > 0) [[likely]] {
                            if (used_heap_hdr) {
                                if (cs.resp_header_bytes.capacity() > 8192) std::string{}.swap(cs.resp_header_bytes);
                                else cs.resp_header_bytes.clear();
                            }
                            std::size_t sent_total = 0;
                            while (sent_total < rec_len) {
                                bool wb = false;
                                const auto written = sys::send_nonblocking(
                                    cs.fd,
                                    std::span<const std::uint8_t>(tls_rec + sent_total, rec_len - sent_total),
                                    wb);
                                if (written > 0) [[likely]] {
                                    conns.touch_activity(cs, now_ns);
                                    sent_total += static_cast<std::size_t>(written);
                                } else if (wb) {
                                    cs.tls_tx_buf.assign(tls_rec + sent_total, tls_rec + rec_len);
                                    cs.tls_tx_sent = 0;
                                    cs.resp_header_bytes.clear();
                                    cs.hdr_sent = 0;
                                    cs.body_sent = 0;
                                    cs.active_resp = Response{};
                                    cs.has_active_resp = true;
                                    set_interest(cs, false, true);
                                    return true;
                                } else {
                                    return false;
                                }
                            }
                            if (!cs.keep_alive) {
                                cs.tls->append_close_notify(cs.tls_tx_buf);
                                (void)flush_tls_tx(cs, now_ns);
                                return false;
                            }
                            set_interest(cs, true, false);
                            return true;
                        }
                    }

                    // Coalesced <=64 KiB PQ-TLS 1.3 fast path (0 resp_header_bytes copy, 0 rcu_pin upgrade!).
                    if (total_plain <= 65536 && (cs.tls_tx_buf.size() - cs.tls_tx_sent) <= 16384) {
                        cs.tls->encrypt_app_data_iov(
                            std::span<const std::span<const std::uint8_t>>(parts.data(), pcnt),
                            cs.tls_tx_buf);
                        if (used_heap_hdr) {
                            if (cs.resp_header_bytes.capacity() > 8192) std::string{}.swap(cs.resp_header_bytes);
                            else cs.resp_header_bytes.clear();
                        }
                        const int fl = flush_tls_tx(cs, now_ns);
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
                            cs.tls->append_close_notify(cs.tls_tx_buf);
                            (void)flush_tls_tx(cs, now_ns);
                            return false;
                        }
                        set_interest(cs, true, false);
                        return true;
                    }

                    // >64 KiB response over TLS: stream progressively via try_flush_http.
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
                conns.touch_activity(cs, now_ns);
                if (!cs.keep_alive) return false;
                set_interest(cs, true, false);
                return true;
            };

            // Shared async WorkPool execution engine (handles direct responses, deferred_work, and deferred_registration)
            auto enqueue_worker_execution = [&](
                WorkerLane lane, int cfd, std::uint64_t cid, std::uint32_t h2_stream_id, bool ka,
                bool already_admitted, std::shared_ptr<Request> req_ptr, Router::MatchResult matched,
                std::stop_token cancel, bool prune_on_cancel) -> bool {
                auto& pool = lane == WorkerLane::ColdArticle ? impl_->cold_work
                    : lane == WorkerLane::BulkExport ? impl_->bulk_export_work : impl_->general_work;
                return pool.enqueue_inline([this, worker_ctxs, wi, cfd, cid, h2_stream_id, ka, already_admitted,
                                     req_ptr, matched = std::move(matched), cancel, lane]() {
                    if (cancel.stop_requested()) return;
                    auto send = [worker_ctxs, wi, cfd, cid, h2_stream_id, ka, req_ptr, cancel](Response resp) {
                        if (cancel.stop_requested()) {
                            if (resp.sendfile_fd >= 0) sys::close_fd(resp.sendfile_fd);
                            return;
                        }
                        resp.materialize_lifetime_guard();
                        auto& dst_ctx = *(*worker_ctxs)[wi];
                        dst_ctx.completed.emplace(cfd, cid, h2_stream_id, ka, req_ptr, std::move(resp));
                        dst_ctx.poller.wake();
                    };

                    std::optional<ImmediateConcurrencyLimiter::Permit> permit;
                    req_ptr->allow_deferred_response = true;
                    Response resp = impl_->dispatch_internal(*req_ptr, &matched, false, already_admitted, &permit);
                    if (!resp.is_deferred()) {
                        if (cancel.stop_requested()) {
                            if (resp.sendfile_fd >= 0) sys::close_fd(resp.sendfile_fd);
                            return;
                        }
                        if (lane == WorkerLane::BulkExport && req_ptr->method != Method::Head &&
                            !impl_->hold_bulk_send_budget(resp)) {
                            resp = impl_->make_pipeline_error(*req_ptr, 503, "Bulk export sending capacity busy.");
                        }
                        send(std::move(resp));
                        return;
                    }

                    if (resp.deferred_work) {
                        try {
                            struct HeldAdmission {
                                std::shared_ptr<Impl> impl;
                                std::optional<ImmediateConcurrencyLimiter::Permit> permit;
                            };
                            auto held = std::make_shared<HeldAdmission>(impl_, std::move(permit));
                            auto* impl = held->impl.get();
                            const auto meta = matched.meta;
                            auto post = [impl, held, cancel](std::function<void()> work) -> bool {
                                auto rg = impl->resume_gate.try_enter();
                                if (!rg || cancel.stop_requested()) return false;
                                try {
                                    return impl->general_work.enqueue_inline([impl, held, cancel, work = std::move(work)] {
                                        if (!cancel.stop_requested() &&
                                            !impl->internal_stop.load(std::memory_order_acquire)) work();
                                    });
                                } catch (...) { return false; }
                            };
                            (*resp.deferred_work)(*req_ptr, cancel,
                                [impl, req_ptr, meta, send, held, cancel](Response::DeferredWork work) {
                                    auto rg = impl->resume_gate.try_enter();
                                    if (!rg || cancel.stop_requested()) return;
                                    try {
                                        if (impl->general_work.enqueue_inline([impl, req_ptr, meta, send, held, cancel,
                                                                        work = std::move(work)] {
                                            if (cancel.stop_requested() ||
                                                impl->internal_stop.load(std::memory_order_acquire)) return;
                                            auto out = impl->invoke_and_finish(*req_ptr, meta, false, [&] {
                                                if (impl->cfg.lease_is_current && !impl->cfg.lease_is_current())
                                                    throw PublicUnavailableError();
                                                return work();
                                            });
                                            send(std::move(out));
                                        })) return;
                                    } catch (...) {}
                                    send(impl->make_pipeline_error(*req_ptr, 503, "Server execution queue saturated."));
                                }, std::move(post));
                        } catch (...) {
                            send(impl_->make_pipeline_error(*req_ptr, 500, "Internal server error."));
                        }
                        return;
                    }

                    // Deferred SingleFlight registration (cold article cache followers).
                    try {
                        auto held = std::make_shared<decltype(permit)>(std::move(permit));
                        const auto meta = matched.meta;
                        (*resp.deferred_registration)([this, req_ptr, meta, send, held, cancel](Response out, std::exception_ptr error) {
                            if (cancel.stop_requested()) {
                                if (out.sendfile_fd >= 0) sys::close_fd(out.sendfile_fd);
                                return;
                            }
                            send(impl_->invoke_and_finish(*req_ptr, meta, false, [&] {
                                if (error) std::rethrow_exception(error);
                                return std::move(out);
                            }));
                        });
                    } catch (...) {
                        send(impl_->make_pipeline_error(*req_ptr, 500, "Internal server error."));
                    }
                }, prune_on_cancel ? cancel : std::stop_token{});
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
                    set_interest(cs, true, false);
                }
                req.on_reactor_thread = false;
                if (cs.bulk_export_in_flight) {
                    req.bulk_export_stop = cancel;
                    if (req.method != Method::Head) req.bulk_export_send_used = &impl_->bulk_send_budget->outstanding;
                }
                auto req_ptr = acquire_work_req(req);
                bool queued = enqueue_worker_execution(
                    lane, cs.fd, cs.conn_id, 0, cs.keep_alive, already_admitted,
                    req_ptr, std::move(matched), cancel, cs.bulk_export_in_flight);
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
                        req_ptr, std::move(matched), cancel, lane == WorkerLane::BulkExport)) {
                    return std::nullopt;
                }
                h2.in_flight_cancels.erase(stream_id);
                if (req_ptr->trace_id.empty()) fill_trace_id_in_place(req_ptr->trace_id);
                Response err = impl_->make_pipeline_error(*req_ptr, 503,
                    lane == WorkerLane::BulkExport ? "Bulk export capacity busy." : "Server execution queue saturated.");
                recycle_work_req(req_ptr);
                return err;
            };

            auto submit_h2_file_read = [&](const ConnState& cs, std::uint32_t stream_id,
                                           const std::shared_ptr<const sys::FileFd>& file,
                                           std::uint64_t offset, std::size_t length)
                -> std::shared_ptr<http2::Connection::FileRead> {
                auto read = std::make_shared<Impl::H2FileRead>(impl_->h2_file_slots);
                if (!read->admit(length)) return {};
                length = read->length;
                auto cancel = read->cancel.get_token();
                if (!impl_->h2_file_work.enqueue_inline(
                        [worker_ctxs, wi, fd = cs.fd, conn_id = cs.conn_id, stream_id, read, file, offset, length, cancel] {
                            try {
                                read->bytes = std::make_unique_for_overwrite<std::uint8_t[]>(length);
                                if (cancel.stop_requested()) return;
                                read->received = file->pread_exact({read->bytes.get(), length}, offset);
                            } catch (...) {
                                read->received = 0;
                            }
                            if (cancel.stop_requested()) return;
                            auto& dst = *(*worker_ctxs)[wi];
                            dst.completed_h2_file_reads.push({fd, conn_id, stream_id, read});
                            dst.poller.wake();
                        }, cancel)) return {};
                return read;
                };

            auto drive_h2 = [&](ConnState& cs, bool readable, bool writable, std::int64_t now_ns) -> bool {
                auto& h2 = *cs.h2;
                const int fd = cs.fd;
                const auto sink = [&](auto header, auto payload, const http2::Connection::Owner& owner) {
                    return h2.output.push(header, payload, owner);
                };
                const auto read_file = [&cs, &submit_h2_file_read](
                    std::uint32_t stream_id, const std::shared_ptr<const sys::FileFd>& file,
                    std::uint64_t offset, std::size_t length) {
                    return submit_h2_file_read(cs, stream_id, file, offset, length);
                };
                const auto dispatch = [&](std::uint32_t stream_id, Request& request) -> std::optional<Response> {
                    impl_->server_stats.add(ServerStat::H2Streams);
                    request.remote_ip = cs.remote_ip;
                    request.peer_is_loopback = cs.is_loopback;
                    if (cs.tls) {
                        request.scheme = "https";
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

                auto flush_output = [&]() -> http2::WriteResult {
                    return flush_h2_output(cs, now_ns);
                };

                // 1. Drain pending socket output if already writable
                if (writable && (!h2.output.empty() || (cs.tls && cs.tls_tx_sent < cs.tls_tx_buf.size()))) {
                    if (flush_output() == http2::WriteResult::Failed) return false;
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
                            std::memmove(h2.input.data(), h2.input.data() + h2.consumed, buffered_now);
                            h2.input_end = buffered_now;
                            h2.consumed = 0;
                        }
                        const auto take = std::min<std::size_t>(
                            cs.in_buf.size() - cs.in_consumed, H2ConnState::InputCap - h2.input_end);
                        if (take == 0) break;
                        std::memcpy(h2.input.data() + h2.input_end, cs.in_buf.data() + cs.in_consumed, take);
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
                    for (unsigned rpass = 0; rpass < 4 && readable && !h2.closing && !h2.read_eof &&
                                             !cs.tls_peer_eof && h2.output.can_accept() &&
                                             (cs.in_buf.size() - cs.in_consumed) < H2ConnState::InputCap &&
                                             (h2.input_end - h2.consumed) < H2ConnState::InputCap; ++rpass) {
                        const int rc = pump_tls_rx_h2(cs, now_ns);
                        if (rc < 0) return false;
                        if (rc == 0) break;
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
                            std::memmove(h2.input.data(), h2.input.data() + h2.consumed, buffered);
                            h2.input_end = buffered;
                            h2.consumed = 0;
                        }
                        bool blocked = false;
                        const auto n = sys::recv_nonblocking(fd, std::span(h2.input).subspan(h2.input_end, limit), blocked);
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
                bool write_blocked = false;
                bool more_buffered_work = false;
                for (unsigned round = 0; round < 16 && !write_blocked; ++round) {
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
                            std::span(h2.input).subspan(h2.consumed, h2.input_end - h2.consumed),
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
                                    if (pit->response.sendfile_fd >= 0) sys::close_fd(pit->response.sendfile_fd);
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
                    if (!h2.output.empty()) {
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

                const bool tx_pending = !h2.output.empty() || (cs.tls && cs.tls_tx_sent < cs.tls_tx_buf.size());
                if (h2.closing && !tx_pending) return false;

                const bool want_r = !h2.closing && !h2.read_eof && h2.output.can_accept();
                const bool want_w = tx_pending || (!h2.closing && more_buffered_work);
                set_interest(cs, want_r, want_w);
                return true;
            };

            Request reusable_req;
            reusable_req.headers.reserve(16);
            reusable_req.route_params.reserve(4);
            reusable_req.trace_id.reserve(32);

            auto dispatch_parsed_http1 = [&](ConnState& cs, Request& req, std::int64_t now_ns, bool& stop_loop) -> bool {
                if (cs.tls) {
                    req.scheme = "https";
                    req.is_https = true;
                }
                // WebSocket Upgrade (HTTP/1.1 only)
                auto upg = req.header("Upgrade");
                if (req.method == Method::Get && upg && ascii_iequals(*upg, "websocket")) [[unlikely]] {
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
                        return offload_to_work_pool(cs, req, std::move(matched), now_ns, true, resp.worker_lane);
                    }
                    impl_->server_stats.add(ServerStat::FastInline);
                    if (!try_flush_inline_http(cs, req, resp, now_ns)) return false;
                    if (cs.has_active_resp) stop_loop = true;
                    return true;
                }

                stop_loop = true;
                return offload_to_work_pool(cs, req, std::move(matched), now_ns, false, WorkerLane::General);
            };

            auto process_http_requests = [&](ConnState& cs, std::int64_t now_ns) -> bool {
                while (!cs.has_active_resp && !cs.in_flight_async && !cs.is_websocket &&
                       (cs.in_buf.size() > cs.in_consumed)) {
                    Request& req = reusable_req;
                    auto step = try_parse_http_request(cs, req);
                    if (step == ParseStep::Incomplete) {
                        conns.set_header_timer(cs, now_ns);
                        break;
                    }
                    conns.set_header_timer(cs, 0);
                    if (step == ParseStep::BadRequest || step == ParseStep::PayloadTooLarge) {
                        cs.keep_alive = false;
                        fill_trace_id_in_place(req.trace_id);
                        int st = (step == ParseStep::PayloadTooLarge) ? 413 : 400;
                        cs.active_resp = Response::text(st == 413 ? "Payload too large." : "Bad HTTP request.", st);
                        serialize_http_headers_into(req, cs.active_resp, false, cs.resp_header_bytes);
                        cs.has_active_resp = true;
                        if (!try_flush_http(cs, now_ns)) return false;
                        break;
                    }
                    bool stop_loop = false;
                    if (!dispatch_parsed_http1(cs, req, now_ns, stop_loop)) return false;
                    if (stop_loop) break;
                }
                return true;
            };

            auto adopt_client = [&](sys::AcceptedClient&& ac, std::int64_t now_ns) {
                auto cs_ptr = conns.acquire();
                cs_ptr->fd = ac.fd;
                cs_ptr->conn_id = reactor_id_prefix | (local_conn_seq++);
                cs_ptr->remote_ip = std::move(ac.remote_ip);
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
                conns.touch_activity(cs, now_ns);
                if (start_tls_hdr_timer) conns.set_header_timer(cs, now_ns);
                set_interest(cs, true, false);
            };

            wctx.poller.enable_wait_elision();
            if (wctx.own_listener_fd >= 0) {
                wctx.poller.add_or_modify(wctx.own_listener_fd, kListenerEventTag, true, false);
            }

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
                            if (item.resp.sendfile_fd >= 0) sys::close_fd(item.resp.sendfile_fd);
                            recycle_work_req(item.req_ptr);
                            return;
                        }
                        if (item.h2_stream_id != 0) {
                            if (cs->protocol != ConnProtocol::Http2 || !cs->h2 || cs->h2->closing) {
                                if (item.resp.sendfile_fd >= 0) sys::close_fd(item.resp.sendfile_fd);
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
                            try {
                                if (!drive_h2(*cs, false, false, now_ns)) close_conn(cs->fd);
                            } catch (...) {
                                close_conn(cs->fd);
                            }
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
                        }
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

                if (wctx.completed_h2_file_reads.has_ready()) {
                    // Apply a batch before driving any connection, so pumping cannot extend this drain.
                    std::array<ConnState*, Impl::H2FileReadCap> ready;
                    std::size_t count = 0;
                    wctx.completed_h2_file_reads.try_drain([&](CompletedH2FileRead& item) {
                        ConnState* cs = conns.find(item.fd);
                        if (!cs || cs->conn_id != item.conn_id || !cs->h2 || cs->h2->closing) return;
                        auto& h2 = *cs->h2;
                        if (h2.connection.complete_file_read(item.stream_id, item.read) && !h2.file_read_ready_for_drive) {
                            h2.file_read_ready_for_drive = true;
                            ready[count++] = cs;
                        }
                    });
                    for (auto* cs : std::span(ready).first(count)) {
                        cs->h2->file_read_ready_for_drive = false;
                        const auto fd = cs->fd;
                        try {
                            if (!drive_h2(*cs, false, false, now_ns)) close_conn(fd);
                        } catch (...) {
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
                        try {
                            if (!drive_h2(*cs, false, false, now_ns)) close_conn(pe.fd);
                        } catch (...) {
                            close_conn(pe.fd);
                        }
                        continue;
                    }
                    if (!cs->has_active_resp || cs->sendfile_next_ns != pe.due_ns) {
                        continue;
                    }
                    cs->sendfile_next_ns = 0;
                    if (!try_flush_http(*cs, now_ns)) {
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
                            if ((!h2.output.empty() || h2.connection.has_stalled_response(now_ns)) &&
                                idle_for >= write_stall_ns) {
                                evict_fds.push_back(cs->fd);
                            } else if (h2.connection.has_receiving_stream() && idle_for >= write_stall_ns) {
                                evict_fds.push_back(cs->fd);
                            } else if (!h2.connection.active() && h2.output.empty() && h2.pending_completions.empty() &&
                                       idle_for >= effective_idle_ka_ns) {
                                graceful_h2_fds.push_back(cs->fd);
                            }
                            continue;
                        }
                        if (cs->has_active_resp && cs->sendfile_next_ns == 0 && idle_for >= write_stall_ns) {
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
                                } else if (!h2.output.empty() || (cs->tls && cs->tls_tx_sent < cs->tls_tx_buf.size())) {
                                    set_interest(*cs, !h2.closing && !h2.read_eof && h2.output.can_accept(), true);
                                }
                            }
                        }
                        if (!any_emitted && (now_ns - last_pressure_change_ns) >= 2'500'000'000LL) {
                            pressure_converged = true;
                        }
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
                            if (h2.output.empty() && (!cs->tls || cs->tls_tx_sent == cs->tls_tx_buf.size())) {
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

                // Dekker wait-elision check: avoids kernel wake syscalls while reactor is awake!
                wctx.poller.enter_wait_check();
                if (impl_->internal_stop.load(std::memory_order_acquire) ||
                    wctx.incoming_clients.has_ready() ||
                    wctx.completed.has_ready() ||
                    wctx.ws_flush_wakes.has_ready() ||
                    wctx.completed_h2_file_reads.has_ready()) {
                    wctx.poller.cancel_wait();
                    now_ns = monotonic_ns();
                    continue;
                }
                std::size_t nev = wctx.poller.wait_ns(evs, poll_wait_ns);
                now_ns = monotonic_ns();
                if (nev == 0) continue;

                for (std::size_t ei = 0; ei < nev; ++ei) {
                    if (evs[ei].user_data == kListenerEventTag && wctx.own_listener_fd >= 0) {
                        while (auto client = sys::accept_nonblocking(wctx.own_listener_fd)) {
                            adopt_client(std::move(*client), now_ns);
                        }
                        continue;
                    }
                    int cfd = evs[ei].fd;
                    ConnState* cs_ptr = conns.find(cfd);
                    if (!cs_ptr) continue;
                    ConnState& cs = *cs_ptr;

                    if (evs[ei].hangup_or_error && !evs[ei].readable && !evs[ei].writable) {
                        close_conn(cfd);
                        continue;
                    }

                    bool ev_readable = evs[ei].readable;
                    bool ev_writable = evs[ei].writable;
                    if (cs.tls) {
                        if (ev_writable && cs.tls_tx_sent < cs.tls_tx_buf.size()) {
                            if (flush_tls_tx(cs, now_ns) < 0) {
                                close_conn(cfd);
                                continue;
                            }
                        }
                        if (!cs.tls->is_complete()) {
                            if (ev_readable) {
                                if (pump_tls_rx(cs, now_ns) < 0) {
                                    close_conn(cfd);
                                    continue;
                                }
                                ev_readable = false;
                            }
                            if (!cs.tls->is_complete()) {
                                set_interest(cs, true, cs.tls_tx_sent < cs.tls_tx_buf.size());
                                continue;
                            }
                            if (cs.in_buf.size() == cs.in_consumed) {
                                set_interest(cs, true, cs.tls_tx_sent < cs.tls_tx_buf.size());
                                continue;
                            }
                        }
                    }

                    if (cs.protocol == ConnProtocol::Http2 && cs.h2) {
                        try {
                            if (!drive_h2(cs, ev_readable, ev_writable, now_ns)) {
                                close_conn(cfd);
                            }
                        } catch (...) {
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
                            set_interest(cs, false, cs.tls && cs.tls_tx_sent < cs.tls_tx_buf.size());
                            continue;
                        }
                        if (cs.tls) {
                            const int pr = pump_tls_rx(cs, now_ns);
                            if (pr < 0 || (cs.tls_peer_eof && cs.in_buf.size() == cs.in_consumed)) {
                                if (cs.tls_peer_eof && cs.bulk_export_in_flight) {
                                    cs.bulk_export_read_eof = true;
                                    set_interest(cs, false, cs.tls_tx_sent < cs.tls_tx_buf.size());
                                } else {
                                    close_conn(cfd);
                                }
                                continue;
                            }
                            if (cs.in_buf.size() - cs.in_consumed >= rbuf.size()) {
                                set_interest(cs, false, cs.tls_tx_sent < cs.tls_tx_buf.size());
                            }
                            continue;
                        }
                        bool blocked = false;
                        const auto n = sys::recv_nonblocking(cfd, std::span(rbuf).first(rbuf.size() - pending), blocked);
                        if (n <= 0 && !blocked) {
                            if (n == 0 && cs.bulk_export_in_flight) {
                                cs.bulk_export_read_eof = true;
                                set_interest(cs, false, false);
                            } else {
                                close_conn(cfd);
                            }
                            continue;
                        }
                        if (n > 0) cs.in_buf.append(reinterpret_cast<const char*>(rbuf.data()), static_cast<std::size_t>(n));
                        if (cs.in_buf.size() - cs.in_consumed >= rbuf.size()) set_interest(cs, false, false);
                        continue;
                    }

                    // Lazy EPOLLIN disarm for pipelined H1 bytes arriving while an async WorkPool task is in flight.
                    if (cs.in_flight_async && !cs.deferred_stop) {
                        if (evs[ei].hangup_or_error) {
                            close_conn(cfd);
                        } else if (ev_readable) {
                            set_interest(cs, false, cs.tls && cs.tls_tx_sent < cs.tls_tx_buf.size());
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
                                    const std::uint8_t* mask_key = p + hdr_sz;
                                    std::vector<std::uint8_t> msg_data(static_cast<std::size_t>(plen));
                                    const std::uint8_t* enc = p + hdr_sz + 4;
                                    for (std::size_t bi = 0; bi < msg_data.size(); ++bi) {
                                        msg_data[bi] = enc[bi] ^ mask_key[bi & 3];
                                    }
                                    cs.in_consumed += hdr_sz + 4 + static_cast<std::size_t>(plen);
                                    if (op == 0x8) {
                                        fatal_ws = true;
                                        break;
                                    } else if (op == 0x9) {
                                        std::vector<std::uint8_t> pong;
                                        pong.push_back(0x8Au);
                                        pong.push_back(static_cast<std::uint8_t>(std::min<std::size_t>(125, msg_data.size())));
                                        pong.insert(pong.end(), msg_data.begin(),
                                                    msg_data.begin() + std::min<std::size_t>(125, msg_data.size()));
                                        cs.ws_conn->enqueue_raw(pong);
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
                            if (pump_tls_rx(cs, now_ns) < 0) {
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
                        if (buffered == 0 && cs.pending_message_size == 0) [[likely]] {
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
                            std::size_t rem = static_cast<std::size_t>(nr);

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
                                        std::memcpy(cs.h2->input.data(), ptr + http2::ClientPreface.size(), tail);
                                        cs.h2->input_end = tail;
                                    }
                                    const auto begin_sink = [&](auto header, auto payload, const http2::Connection::Owner& owner) {
                                        return cs.h2->output.push(header, payload, owner);
                                    };
                                    try {
                                        if (!cs.h2->connection.begin(begin_sink) ||
                                            !drive_h2(cs, false, false, now_ns)) {
                                            close_conn(cfd);
                                        }
                                    } catch (...) {
                                        close_conn(cfd);
                                    }
                                    continue;
                                }
                                cs.protocol = ConnProtocol::Http1;
                            }

                            bool closed = false;
                            while (rem > 0 && !cs.has_active_resp && !cs.in_flight_async && !cs.is_websocket) {
                                std::size_t consumed = 0;
                                auto step = try_parse_http_view(cs, ptr, rem, consumed, reusable_req);
                                if (step == ParseStep::Incomplete) {
                                    if (cs.pending_message_size != 0) {
                                        const std::size_t body_have = rem > cs.pending_header_end + 4 ? rem - (cs.pending_header_end + 4) : 0;
                                        const std::size_t progressive = cs.pending_header_end + 4 + std::max<std::size_t>(64 * 1024, body_have * 4);
                                        const std::size_t target_cap = std::min(cs.pending_message_size, progressive);
                                        if (cs.in_buf.capacity() < target_cap) cs.in_buf.reserve(target_cap);
                                    }
                                    cs.in_buf.assign(ptr, rem);
                                    cs.in_consumed = 0;
                                    rem = 0;
                                    conns.set_header_timer(cs, now_ns);
                                    break;
                                }
                                conns.set_header_timer(cs, 0);
                                if (step == ParseStep::BadRequest || step == ParseStep::PayloadTooLarge) {
                                    cs.keep_alive = false;
                                    fill_trace_id_in_place(reusable_req.trace_id);
                                    int st = (step == ParseStep::PayloadTooLarge) ? 413 : 400;
                                    cs.active_resp = Response::text(st == 413 ? "Payload too large." : "Bad HTTP request.", st);
                                    serialize_http_headers_into(reusable_req, cs.active_resp, false, cs.resp_header_bytes);
                                    cs.has_active_resp = true;
                                    rem = 0;
                                    if (!try_flush_http(cs, now_ns)) closed = true;
                                    break;
                                }
                                ptr += consumed;
                                rem -= consumed;
                                bool stop_loop = false;
                                if (!dispatch_parsed_http1(cs, reusable_req, now_ns, stop_loop)) {
                                    closed = true;
                                    break;
                                }
                                if (stop_loop) break;
                            }
                            if (closed) {
                                close_conn(cfd);
                                continue;
                            }
                            if (rem > 0) {
                                cs.in_buf.assign(ptr, rem);
                                cs.in_consumed = 0;
                            }
                            continue;
                        }

                        if (cs.pending_message_size > buffered + rbuf.size()) {
                            // Large HTTP/1.1 body in flight: read directly into cs.in_buf in adaptive
                            // 64 KiB chunks (up to 256 KiB per event turn) to skip rbuf copies and cut syscalls.
                            bool closed_peer = false;
                            for (unsigned chunk_iter = 0; chunk_iter < 4; ++chunk_iter) {
                                const std::size_t cur_buffered = cs.in_buf.size() - cs.in_consumed;
                                if (cs.pending_message_size <= cur_buffered) break;
                                const std::size_t rem = cs.pending_message_size - cur_buffered;
                                const std::size_t want = std::min<std::size_t>(rem, 65536);
                                const std::size_t progressive_cap = cs.in_consumed + std::min<std::size_t>(
                                    cs.pending_message_size,
                                    cur_buffered + std::max<std::size_t>(want, cur_buffered * 3));
                                if (cs.in_buf.capacity() < progressive_cap) {
                                    cs.in_buf.reserve(progressive_cap);
                                }
                                bool wb = false;
                                const auto nr = recv_http_input(cfd, cs.in_buf, want, wb);
                                if (nr <= 0) {
                                    if (!wb) closed_peer = true;
                                    break;
                                }
                                conns.touch_activity(cs, now_ns);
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
                            const std::size_t want = cs.in_buf.empty() ? 4096 : 16384;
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
                                std::memcpy(cs.h2->input.data(), cs.in_buf.data() + http2::ClientPreface.size(), tail);
                                cs.h2->input_end = tail;
                            }
                            std::string{}.swap(cs.in_buf);
                            cs.in_consumed = 0;
                            const auto begin_sink = [&](auto header, auto payload, const http2::Connection::Owner& owner) {
                                return cs.h2->output.push(header, payload, owner);
                            };
                            try {
                                if (!cs.h2->connection.begin(begin_sink) ||
                                    !drive_h2(cs, false, false, now_ns)) {
                                    close_conn(cfd);
                                }
                            } catch (...) {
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
            if (wctx.own_listener_fd >= 0) {
                wctx.poller.remove(wctx.own_listener_fd);
            }
            wctx.incoming_clients.drain([](sys::AcceptedClient& ac) {
                if (ac.fd >= 0) sys::close_fd(ac.fd);
            });
            wctx.completed.drain([](CompletedResp& item) {
                if (item.resp.sendfile_fd >= 0) sys::close_fd(item.resp.sendfile_fd);
            });
            wctx.completed_h2_file_reads.drain([](CompletedH2FileRead&) {});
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
                while (auto client = sys::accept_nonblocking(impl_->listener_fd)) {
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

    // Dedicated Native QUIC v1 / TLS 1.3 / HTTP/3 UDP Reactor Thread (RFC 9000/9001/9002/9114/9204)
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
        struct alignas(kCacheLine) H3ReactorCtx {
            sys::EventPoller poller;
            LockFreeMpscQueue<CompletedH3Resp> completed;
            LockFreeMpscQueue<CompletedH3FileRead> completed_file_reads;
        };
        auto h3_ctx = std::make_shared<H3ReactorCtx>();
        {
            std::lock_guard lock(impl_->wake_mu);
            impl_->wake_reactors.push_back([h3_ctx]() noexcept { h3_ctx->poller.wake(); });
        }

        impl_->workers.emplace_back([this, h3_ctx]() {
            sys::set_thread_io_priority();
            ShardedServerStats::DedicatedScope h3_stat_scope(
                &impl_->server_stats, ShardedServerStats::kMaxDedicated - 1);
            constexpr std::size_t kMaxQuicConnections = 4096;
            constexpr std::size_t kLocalCidLen = 8;
            constexpr std::size_t kBatch = 64;
            constexpr unsigned kRxBatchRounds = 4;
#if defined(__APPLE__)
            constexpr bool kYieldDirtyBurstToReceive = true;
#else
            constexpr bool kYieldDirtyBurstToReceive = false;
#endif

            static constexpr std::size_t kNoIdx = std::numeric_limits<std::size_t>::max();
            struct H3PeerState {
                quic::ConnectionId local_scid{};
                quic::ConnectionId orig_dcid{};
                sys::UdpEndpoint peer_ep{};
                std::string remote_ip;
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
                    gcra_lease.ip_hash = static_cast<std::uint64_t>(TransparentStrHash{}(remote_ip));
                }
            };

            FlatCidMap<H3PeerState*> by_cid{128};
            std::vector<std::unique_ptr<H3PeerState>> peers;
            std::vector<H3PeerState*> responding_peers;
            std::vector<H3PeerState*> timer_heap;
            std::vector<H3PeerState*> due_peers;
            peers.reserve(64);
            responding_peers.reserve(64);
            timer_heap.reserve(64);
            due_peers.reserve(64);

            h3_ctx->poller.enable_wait_elision();
            h3_ctx->poller.add_or_modify(impl_->udp_fd, 1, true, false);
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
                ptr->reset_for_reuse();
                if (ptr->body.capacity() > 65536) std::vector<std::uint8_t>{}.swap(ptr->body);
                if (ptr->headers.capacity() > 64) std::vector<HeaderPair>{}.swap(ptr->headers);
                h3_req_free_pool.push_back(std::move(ptr));
            };

            std::vector<std::array<std::uint8_t, 2048>> rx_storage(kBatch);
            std::array<std::uint8_t*, kBatch> rx_ptrs{};
            for (std::size_t i = 0; i < kBatch; ++i) rx_ptrs[i] = rx_storage[i].data();
            std::array<sys::UdpPacketMeta, kBatch> rx_meta{};

            std::vector<std::array<std::uint8_t, quic::MaxUdpDatagramBytes>> tx_storage(kBatch);
            std::array<sys::UdpTxDatagram, kBatch> tx_batch{};
            std::size_t tx_queued = 0;

            auto flush_tx_batch = [&]() {
                if (tx_queued == 0) return;
                bool wb = false;
#if defined(__linux__)
                const std::size_t sent_cnt = sys::udp_send_segmented_batch(
                    impl_->udp_fd, std::span<const sys::UdpTxDatagram>(tx_batch.data(), tx_queued), wb);
#else
                const std::size_t sent_cnt = sys::udp_send_batch(
                    impl_->udp_fd, std::span<const sys::UdpTxDatagram>(tx_batch.data(), tx_queued), wb);
#endif
                if (sent_cnt > 0) impl_->server_stats.add(ServerStat::H3PacketsOut, sent_cnt);
                tx_queued = 0;
            };

            auto sync_responding_membership = [&](H3PeerState& peer) noexcept {
                const bool need = peer.alive && !peer.conn.is_closed() &&
                    (peer.conn.has_responding_streams() || peer.conn.wants_file_window_poll());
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
            auto schedule_peer_timer = [&](H3PeerState* peer) noexcept {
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
                    peer->scheduled_deadline_ns = dl;
                    if (dl < old_dl) heap_sift_up(peer->timer_idx);
                    else heap_sift_down(peer->timer_idx);
                }
            };

            auto make_file_reader = [&](const H3PeerState& peer) {
                const quic::ConnectionId cid = peer.local_scid;
                return [this, h3_ctx, cid](
                    std::uint64_t stream_id,
                    const std::shared_ptr<const sys::FileFd>& file,
                    std::uint64_t offset,
                    std::size_t length) -> std::shared_ptr<http3::ServerConnection::FileRead> {
                    auto read = std::make_shared<Impl::H3FileRead>(impl_->h2_file_slots);
                    if (!read->admit(length)) return {};
                    length = read->length;
                    auto cancel = read->cancel.get_token();
                    if (!impl_->h2_file_work.enqueue_inline(
                            [h3_ctx, cid, stream_id, read, file, offset, length, cancel] {
                                try {
                                    read->bytes = std::make_unique_for_overwrite<std::uint8_t[]>(length);
                                    if (cancel.stop_requested()) return;
                                    read->received = file->pread_exact({read->bytes.get(), length}, offset);
                                } catch (...) {
                                    read->received = 0;
                                }
                                if (cancel.stop_requested()) return;
                                h3_ctx->completed_file_reads.push({cid, stream_id, read});
                                h3_ctx->poller.wake();
                            }, cancel)) return {};
                    return read;
                };
            };

            auto flush_peer = [&](H3PeerState& peer, std::int64_t now_ns, bool immediate_send = false,
                                  bool* receive_again = nullptr) {
                const auto read_file = make_file_reader(peer);
                for (unsigned burst = 0; burst < 4; ++burst) {
                    bool hit_backpressure = false;
                    // Zero-memcpy direct QUIC packet protection straight into tx_storage[tx_queued] for sendmmsg!
                    const auto alloc_slot = [&]() noexcept -> std::span<std::uint8_t> {
                        if (tx_queued >= kBatch) flush_tx_batch();
                        if (tx_queued >= kBatch) {
                            hit_backpressure = true;
                            return {};
                        }
                        return tx_storage[tx_queued];
                    };
                    const auto commit_slot = [&](std::size_t n) noexcept -> bool {
                        if (n > 0) {
                            tx_batch[tx_queued] = sys::UdpTxDatagram{tx_storage[tx_queued].data(), n, peer.peer_ep};
                            ++tx_queued;
                        }
                        return true;
                    };
                    const std::size_t n = peer.conn.poll_transmit_direct(now_ns, alloc_slot, commit_slot, kBatch, read_file);
                    if (hit_backpressure || (n < kBatch && !peer.conn.wants_file_window_poll())) break;
                    if (burst == 0 && receive_again && n == kBatch &&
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

                auto& pool = lane == WorkerLane::ColdArticle ? impl_->cold_work
                    : lane == WorkerLane::BulkExport ? impl_->bulk_export_work : impl_->general_work;

                const bool ok = pool.enqueue_inline([this, h3_ctx, cid, stream_id, already_admitted, req_ptr,
                                              matched = std::move(matched), cancel, lane]() {
                    if (cancel.stop_requested()) return;
                    auto send = [h3_ctx, cid, stream_id, req_ptr, cancel](Response resp) {
                        if (cancel.stop_requested()) {
                            if (resp.sendfile_fd >= 0) sys::close_fd(resp.sendfile_fd);
                            return;
                        }
                        resp.materialize_lifetime_guard();
                        h3_ctx->completed.emplace(cid, stream_id, req_ptr, std::move(resp));
                        h3_ctx->poller.wake();
                    };

                    std::optional<ImmediateConcurrencyLimiter::Permit> permit;
                    req_ptr->allow_deferred_response = true;
                    Response resp = impl_->dispatch_internal(*req_ptr, &matched, false, already_admitted, &permit);
                    if (!resp.is_deferred()) {
                        if (cancel.stop_requested()) {
                            if (resp.sendfile_fd >= 0) sys::close_fd(resp.sendfile_fd);
                            return;
                        }
                        if (lane == WorkerLane::BulkExport && req_ptr->method != Method::Head &&
                            !impl_->hold_bulk_send_budget(resp)) {
                            resp = impl_->make_pipeline_error(*req_ptr, 503, "Bulk export sending capacity busy.");
                        }
                        send(std::move(resp));
                        return;
                    }

                    if (resp.deferred_work) {
                        try {
                            struct HeldAdmission {
                                std::shared_ptr<Impl> impl;
                                std::optional<ImmediateConcurrencyLimiter::Permit> permit;
                            };
                            auto held = std::make_shared<HeldAdmission>(impl_, std::move(permit));
                            auto* impl = held->impl.get();
                            const auto meta = matched.meta;
                            auto post = [impl, held, cancel](std::function<void()> work) -> bool {
                                auto rg = impl->resume_gate.try_enter();
                                if (!rg || cancel.stop_requested()) return false;
                                try {
                                    return impl->general_work.enqueue_inline([impl, held, cancel, work = std::move(work)] {
                                        if (!cancel.stop_requested() &&
                                            !impl->internal_stop.load(std::memory_order_acquire)) work();
                                    });
                                } catch (...) { return false; }
                            };
                            (*resp.deferred_work)(*req_ptr, cancel,
                                [impl, req_ptr, meta, send, held, cancel](Response::DeferredWork work) {
                                    auto rg = impl->resume_gate.try_enter();
                                    if (!rg || cancel.stop_requested()) return;
                                    try {
                                        if (impl->general_work.enqueue_inline([impl, req_ptr, meta, send, held, cancel,
                                                                        work = std::move(work)] {
                                            if (cancel.stop_requested() ||
                                                impl->internal_stop.load(std::memory_order_acquire)) return;
                                            auto out = impl->invoke_and_finish(*req_ptr, meta, false, [&] {
                                                if (impl->cfg.lease_is_current && !impl->cfg.lease_is_current())
                                                    throw PublicUnavailableError();
                                                return work();
                                            });
                                            send(std::move(out));
                                        })) return;
                                    } catch (...) {}
                                    send(impl->make_pipeline_error(*req_ptr, 503, "Server execution queue saturated."));
                                }, std::move(post));
                        } catch (...) {
                            send(impl_->make_pipeline_error(*req_ptr, 500, "Internal server error."));
                        }
                        return;
                    }

                    try {
                        auto held = std::make_shared<decltype(permit)>(std::move(permit));
                        const auto meta = matched.meta;
                        (*resp.deferred_registration)([this, req_ptr, meta, send, held, cancel](Response out, std::exception_ptr error) {
                            if (cancel.stop_requested()) {
                                if (out.sendfile_fd >= 0) sys::close_fd(out.sendfile_fd);
                                return;
                            }
                            send(impl_->invoke_and_finish(*req_ptr, meta, false, [&] {
                                if (error) std::rethrow_exception(error);
                                return std::move(out);
                            }));
                        });
                    } catch (...) {
                        send(impl_->make_pipeline_error(*req_ptr, 500, "Internal server error."));
                    }
                }, is_bulk ? cancel : std::stop_token{});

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
                    request.remote_ip = p.remote_ip;
                    request.peer_is_loopback = p.is_loopback;
                    request.scheme = "https";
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

            auto erase_peer = [&](H3PeerState* peer) {
                if (!peer || !peer->alive) return;
                peer->alive = false;
                remove_peer_timer(*peer);
                sync_responding_membership(*peer);
                peer->in_flight_cancels.cancel_all();
                by_cid.erase(peer->local_scid);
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

            while (!impl_->internal_stop.load(std::memory_order_acquire)) {
                std::int64_t now_ns = monotonic_ns();

                // 1. Drain completed async WorkPool responses & async file chunk reads (wait-free MPSC!)
                bool did_work = false;
                if (h3_ctx->completed.has_ready()) {
                    did_work = true;
                    h3_ctx->completed.try_drain([&](CompletedH3Resp& item) {
                        auto* found = by_cid.find(item.cid);
                        if (!found) {
                            if (item.resp.sendfile_fd >= 0) sys::close_fd(item.resp.sendfile_fd);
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
                        else schedule_peer_timer(peer);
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

                // 2. Receive incoming UDP datagrams in batches (recvmmsg on Linux, nonblocking batch on macOS)
                bool did_rx = false;
                bool retried_short_receive = false;
                for (unsigned batch_round = 0; batch_round < kRxBatchRounds; ++batch_round) {
                    bool would_block = false;
                    const std::size_t cnt = sys::udp_recv_batch(impl_->udp_fd, rx_ptrs, 2048, rx_meta, would_block);
                    if (cnt == 0) break;
                    if (batch_round > 0 || did_work) now_ns = monotonic_ns();
                    did_rx = true;
                    std::array<H3PeerState*, kBatch> dirty_peers{};
                    std::size_t dirty_cnt = 0;
                    auto mark_dirty = [&](H3PeerState* p) noexcept {
                        for (std::size_t di = 0; di < dirty_cnt; ++di) {
                            if (dirty_peers[di] == p) return;
                        }
                        if (dirty_cnt < kBatch) dirty_peers[dirty_cnt++] = p;
                    };
                    for (std::size_t i = 0; i < cnt; ++i) {
                        const auto dg = std::span<std::uint8_t>(rx_ptrs[i], rx_meta[i].size);
                        const auto& from_ep = rx_meta[i].peer;
                        impl_->server_stats.add(ServerStat::H3PacketsIn);

                        quic::ParsedPacketHeader hdr{};
                        if (!quic::parse_packet_header(dg, kLocalCidLen, hdr)) continue;

                        if (auto* found = by_cid.find(hdr.dcid)) {
                            H3PeerState* peer = *found;
                            const bool address_changed = peer->peer_ep != from_ep;
                            // The handshake's amplification budget and validation belong to the initial endpoint.
                            if (address_changed && !peer->conn.is_established()) continue;

                            const auto dispatch = make_dispatch(*peer, now_ns);
                            const auto on_reset = make_on_reset(*peer);
                            const auto read_file = make_file_reader(*peer);
                            if (peer->conn.on_datagram_inplace(dg, now_ns, dispatch, on_reset, read_file)) {
                                if (address_changed) {
                                    peer->peer_ep = from_ep;
                                    peer->remote_ip = from_ep.to_ip_string();
                                    peer->is_loopback = from_ep.is_loopback;
                                    peer->gcra_lease = ConnGcraLease{};
                                    peer->gcra_lease.ip_hash = static_cast<std::uint64_t>(TransparentStrHash{}(peer->remote_ip));
                                }
                                mark_dirty(peer);
                            }
                            continue;
                        }

                        // Unknown CID: check Version Negotiation or new RFC 9000 Initial
                        if (hdr.type != quic::PacketType::OneRtt &&
                            hdr.version != quic::QuicVersion1 && hdr.version != 0) {
                            const auto vn = quic::encode_version_negotiation(hdr.scid, hdr.dcid);
                            bool wb = false;
                            if (sys::udp_sendto_nonblocking(impl_->udp_fd, vn, from_ep, wb) > 0) {
                                impl_->server_stats.add(ServerStat::H3PacketsOut);
                            }
                            continue;
                        }

                        if (hdr.type == quic::PacketType::Initial &&
                            dg.size() >= quic::MinInitialDatagramBytes &&
                            peers.size() < kMaxQuicConnections) {
                            quic::ConnectionId lscid{};
                            lscid.len = kLocalCidLen;
                            for (int tries = 0; tries < 8; ++tries) {
                                drbg::fill_random(std::span(lscid.bytes).first(kLocalCidLen));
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

                            auto peer_owner = std::make_unique<H3PeerState>(qcfg, lscid, hdr.dcid, hdr.scid, from_ep, now_ns);
                            H3PeerState* peer = peer_owner.get();
                            peer->conn.set_alt_svc(impl_->alt_svc_header);
                            peer->conn.apply_pressure(impl_->current_pressure());

                            const auto dispatch = make_dispatch(*peer, now_ns);
                            const auto on_reset = make_on_reset(*peer);
                            const auto read_file = make_file_reader(*peer);
                            if (peer->conn.on_datagram_inplace(dg, now_ns, dispatch, on_reset, read_file)) {
                                by_cid.emplace(lscid, peer);
                                if (!(hdr.dcid == lscid) && !by_cid.contains(hdr.dcid)) {
                                    by_cid.emplace(hdr.dcid, peer);
                                }
                                peer->peers_idx = peers.size();
                                peers.push_back(std::move(peer_owner));
                                impl_->server_stats.add(ServerStat::H3Connections);
                                mark_dirty(peer);
                            }
                        }
                    }
                    // Cross-peer TX batch coalescing across all dirty peers!
                    bool receive_again = false;
                    const bool can_receive_again = kYieldDirtyBurstToReceive && !would_block &&
                        batch_round + 1 < kRxBatchRounds && (cnt == kBatch || !retried_short_receive);
                    for (std::size_t di = 0; di < dirty_cnt; ++di) {
                        H3PeerState* p = dirty_peers[di];
                        flush_peer(*p, now_ns, false, can_receive_again ? &receive_again : nullptr);
                        if (p->conn.is_closed()) erase_peer(p);
                        else schedule_peer_timer(p);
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

                // Pump ONLY peers with actively responding streams or file-window polling (O(active_responding))
                if (!responding_peers.empty()) {
                    for (std::size_t ri = responding_peers.size(); ri-- > 0;) {
                        if (ri >= responding_peers.size()) continue;
                        H3PeerState* peer = responding_peers[ri];
                        flush_peer(*peer, now_ns);
                        if (peer->conn.is_closed()) erase_peer(peer);
                        else schedule_peer_timer(peer);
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
                            schedule_peer_timer(peer);
                        }
                    }
                    flush_tx_batch();
                }

                const std::int64_t earliest_dl = timer_heap.empty() ? 0 : timer_heap.front()->scheduled_deadline_ns;

                std::int64_t poll_wait_ns = peers.empty() ? 200'000'000LL : 25'000'000LL;
                if (earliest_dl > 0) {
                    const std::int64_t rem_ns = earliest_dl - now_ns;
                    poll_wait_ns = std::clamp<std::int64_t>(rem_ns, 50'000LL, poll_wait_ns);
                }
                h3_ctx->poller.enter_wait_check();
                if (impl_->internal_stop.load(std::memory_order_acquire) ||
                    h3_ctx->completed.has_ready() ||
                    h3_ctx->completed_file_reads.has_ready()) {
                    h3_ctx->poller.cancel_wait();
                    continue;
                }
                (void)h3_ctx->poller.wait_ns(evs, poll_wait_ns);
            }

            // Graceful HTTP/3 shutdown: send GOAWAY + CONNECTION_CLOSE(H3_NO_ERROR) and best-effort flush
            const std::int64_t stop_ns = monotonic_ns();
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
            h3_ctx->completed.drain([](CompletedH3Resp& item) {
                if (item.resp.sendfile_fd >= 0) sys::close_fd(item.resp.sendfile_fd);
            });
            h3_ctx->completed_file_reads.drain([](CompletedH3FileRead&) {});
        });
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
    if (impl_->udp_fd >= 0) {
        sys::close_fd(impl_->udp_fd);
        impl_->udp_fd = -1;
        impl_->local_h3_port = 0;
    }
}

} // namespace fsus::http
