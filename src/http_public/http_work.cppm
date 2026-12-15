export module fsus.http.work;

import std;
import fsus.types;

namespace fsus::http::work {

// A producer may not abandon a claimed slot. Enforce storage and construction
// constraints at the call site, before the enqueue cursor can move.
class InlineTask {
    static constexpr std::size_t Capacity = 224;
    struct Ops {
        void (*invoke)(void*);
        void (*move)(void*, void*) noexcept;
        void (*destroy)(void*) noexcept;
    };
    template<class F>
    static constexpr Ops ops{
        [](void* p) { (*std::launder(static_cast<F*>(p)))(); },
        [](void* src, void* dst) noexcept {
            auto* from = std::launder(static_cast<F*>(src));
            std::construct_at(static_cast<F*>(dst), std::move(*from));
            std::destroy_at(from);
        },
        [](void* p) noexcept { std::destroy_at(std::launder(static_cast<F*>(p))); },
    };

    alignas(std::max_align_t) std::byte storage_[Capacity];
    const Ops* ops_ = nullptr;

public:
    InlineTask() noexcept = default;
    InlineTask(const InlineTask&) = delete;
    InlineTask& operator=(const InlineTask&) = delete;
    ~InlineTask() { reset(); }

    InlineTask& operator=(InlineTask&& other) noexcept {
        if (this != &other) {
            reset();
            ops_ = std::exchange(other.ops_, nullptr);
            if (ops_) ops_->move(other.storage_, storage_);
        }
        return *this;
    }

    template<class F>
    void emplace(F&& fn) noexcept {
        using Fn = std::remove_cvref_t<F>;
        static_assert(sizeof(Fn) <= Capacity && alignof(Fn) <= alignof(std::max_align_t));
        static_assert(std::is_nothrow_constructible_v<Fn, F&&> &&
                      std::is_nothrow_move_constructible_v<Fn> && std::is_nothrow_destructible_v<Fn>);
        std::construct_at(reinterpret_cast<Fn*>(storage_), std::forward<F>(fn));
        ops_ = &ops<Fn>;
    }

    void reset() noexcept {
        if (const auto* op = std::exchange(ops_, nullptr)) op->destroy(storage_);
    }

    // User callbacks, including deferred handlers, cannot unwind out of a worker.
    void run() noexcept {
        try { ops_->invoke(storage_); } catch (...) {}
    }
};

} // namespace fsus::http::work

export namespace fsus::http::work {

// General, cold and file lanes. Lifecycle calls are serialized by the server.
// close() may run concurrently with producers. Restart only after join().
class Pool {
public:
    enum class Priority : std::uint8_t { Worker, CryptoInteractive };

    explicit Pool(std::size_t capacity);
    ~Pool();
    Pool(const Pool&) = delete;
    Pool& operator=(const Pool&) = delete;

    void start(std::size_t workers, Priority priority = Priority::Worker);
    void close(bool drain) noexcept;
    void join() noexcept { threads_.clear(); }
    [[nodiscard]] std::size_t approx_depth() const noexcept;

    template<class F>
    [[nodiscard]] bool enqueue_inline(F&& fn) noexcept {
        if (closed_.load(std::memory_order_relaxed)) [[unlikely]] return false;
        auto& active = gates_[stripe_index()].active;
        active.fetch_add(1, std::memory_order_seq_cst);
        struct Guard {
            std::atomic<std::size_t>& active;
            ~Guard() { active.fetch_sub(1, std::memory_order_release); }
        } guard{active};
        if (closed_.load(std::memory_order_seq_cst)) [[unlikely]] return false;

        std::size_t pos;
        auto* slot = reserve(pos);
        if (!slot) return false;
        slot->task.emplace(std::forward<F>(fn));
        slot->seq.store(pos + 1, std::memory_order_seq_cst);
        // Pair seq_cst store on slot->seq with seq_cst load on worker_state_ (STLR+LDAR on ARM64).
        // Lower 32 bits = parked bitmask (workers 0..31); upper 32 bits = spinning bitmask.
        // Waking lowest-set parked bit keeps worker 0's stack/L1/L2/TLB hot across idle intervals.
        const std::uint64_t ws = worker_state_.load(std::memory_order_seq_cst);
        const std::uint32_t parked = static_cast<std::uint32_t>(ws);
        if (parked != 0) {
            const std::uint32_t spinning = static_cast<std::uint32_t>(ws >> 32);
            const std::size_t enq = enqueue_.load(std::memory_order_relaxed);
            if (spinning == 0) {
                if (enq == pos + 1) [[likely]] {
                    wake_parked(1);
                } else {
                    const std::size_t deq = dequeue_.load(std::memory_order_relaxed);
                    const std::size_t pending = (enq > deq) ? (enq - deq) : 1;
                    wake_parked(static_cast<std::uint32_t>(std::min<std::size_t>(pending, kFastWorkerBits)));
                }
            } else {
                const std::size_t deq = dequeue_.load(std::memory_order_relaxed);
                const std::size_t pending = (enq > deq) ? (enq - deq) : 1;
                const unsigned spin_cnt = static_cast<unsigned>(std::popcount(spinning));
                const bool gap_behind = (enq != pos + 1);
                if (pending > spin_cnt || (gap_behind && spin_cnt < 2)) {
                    const std::size_t need = (pending > spin_cnt) ? (pending - spin_cnt) : 1;
                    wake_parked(static_cast<std::uint32_t>(std::min<std::size_t>(need, kFastWorkerBits)));
                }
            }
        }
        if (worker_count_ > kFastWorkerBits && overflow_parked_.load(std::memory_order_seq_cst) != 0) [[unlikely]] {
            overflow_gen_.fetch_add(1, std::memory_order_acq_rel);
            overflow_gen_.notify_one();
        }
        return true;
    }

    const std::size_t capacity;

private:
    static constexpr std::size_t kFastWorkerBits = 32;
    struct alignas(kCacheLine) Slot {
        std::atomic<std::size_t> seq{0};
        InlineTask task;
    };
    static_assert(sizeof(Slot) == 256);
    struct alignas(kCacheLine) Gate {
        std::atomic<std::size_t> active{0};
    };
    // Match libc++'s native wait word to avoid the shared contention table.
#if defined(__APPLE__)
    using Generation = std::int64_t;
#else
    using Generation = std::int32_t;
#endif
    struct alignas(kCacheLine) WorkerSlot {
        std::atomic<Generation> wake_seq{0};
    };
    static constexpr std::size_t Stripes = 64;
    static std::size_t stripe_index() noexcept;
    Slot* reserve(std::size_t& pos) noexcept;
    bool pop(InlineTask& out, std::size_t& out_pos) noexcept;
    bool pop(InlineTask& out) noexcept {
        std::size_t pos = 0;
        return pop(out, pos);
    }
    void wake_parked(std::uint32_t count) noexcept;
    void run(std::size_t worker_id) noexcept;

    const std::size_t ring_cap_;
    const std::size_t mask_;
    std::unique_ptr<Slot[]> slots_;
    std::unique_ptr<WorkerSlot[]> worker_slots_;
    std::size_t worker_count_ = 0;
    Priority priority_ = Priority::Worker;
    std::vector<std::jthread> threads_;
    alignas(kCacheLine) std::atomic<std::size_t> enqueue_{0};
    alignas(kCacheLine) std::atomic<std::size_t> dequeue_{0};
    // These flags change only during lifecycle transitions. A worker reads
    // drain_ for every task, even when it never needs to sample wake_seq.
    alignas(kCacheLine) std::atomic<bool> closed_{true};
    std::atomic<bool> drain_{true};
    std::atomic<bool> settled_{true};
    std::array<Gate, Stripes> gates_{};

    // Lower 32 bits = parked bitmask (workers 0..31); upper 32 bits = spinning bitmask.
    alignas(kCacheLine) std::atomic<std::uint64_t> worker_state_{0};
    alignas(kCacheLine) std::atomic<std::uint32_t> overflow_parked_{0};
    alignas(kCacheLine) std::atomic<Generation> overflow_gen_{0};
};

// Only bulk export needs to reclaim cancelled entries while the queue is full.
// No stop tokens, locks or compaction branches are needed in the MPMC slots.
class BulkPool {
public:
    BulkPool() = default;
    ~BulkPool();
    BulkPool(const BulkPool&) = delete;
    BulkPool& operator=(const BulkPool&) = delete;

    void start(std::size_t workers);
    void close() noexcept;
    void join() noexcept { threads_.clear(); }

    template<class F>
    [[nodiscard]] bool enqueue_inline(F&& fn, std::stop_token cancel) {
        {
            std::lock_guard lock(mu_);
            if (closed_ || cancel.stop_requested()) return false;
            if (count_ == Capacity) prune();
            if (count_ == Capacity) return false;
            auto& slot = at(count_++);
            slot.task.emplace(std::forward<F>(fn));
            slot.cancel = std::move(cancel);
        }
        ready_.notify_one();
        return true;
    }

private:
    static constexpr std::size_t Capacity = 6;
    struct Entry {
        InlineTask task;
        std::stop_token cancel;
    };
    Entry& at(std::size_t index) noexcept { return ring_[(head_ + index) % Capacity]; }
    void prune() noexcept;
    void run() noexcept;

    std::mutex mu_;
    std::condition_variable ready_;
    std::array<Entry, Capacity> ring_;
    std::size_t head_ = 0;
    std::size_t count_ = 0;
    bool closed_ = true;
    std::vector<std::jthread> threads_;
};

} // namespace fsus::http::work
