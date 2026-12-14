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
    explicit Pool(std::size_t capacity);
    ~Pool();
    Pool(const Pool&) = delete;
    Pool& operator=(const Pool&) = delete;

    void start(std::size_t workers);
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
        // Pair seq_cst store on slot->seq with seq_cst load on wait_state_ (STLR+LDAR on ARM64, no extra DMB).
        // Skip generation RMW and kernel futex/ulock wake whenever either:
        //   1. zero workers are parked (all workers active or spinning), OR
        //   2. at least one worker is already spinning and can drain the pending queue without waking a sleeper.
        // Formal proof: any spinning worker leaving its spin loop atomically decrements spinning and increments
        // parked with seq_cst BEFORE its final pop(), which is therefore guaranteed to observe slot->seq == pos + 1.
        const std::uint64_t ws = wait_state_.load(std::memory_order_seq_cst);
        const std::uint32_t parked = static_cast<std::uint32_t>(ws >> 32);
        if (parked != 0) [[unlikely]] {
            const std::uint32_t spinning = static_cast<std::uint32_t>(ws);
            const std::size_t enq = enqueue_.load(std::memory_order_relaxed);
            const std::size_t deq = dequeue_.load(std::memory_order_relaxed);
            const std::size_t pending = (enq > deq) ? (enq - deq) : 1;
            const bool gap_behind = (enq != pos + 1);
            if (spinning == 0 || pending > spinning || (gap_behind && spinning < 2)) {
                generation_.fetch_add(1, std::memory_order_acq_rel);
                if (parked == 1 || (!gap_behind && pending <= spinning + 1)) {
                    generation_.notify_one();
                } else {
                    generation_.notify_all();
                }
            }
        }
        return true;
    }

    const std::size_t capacity;

private:
    struct alignas(kCacheLine) Slot {
        std::atomic<std::size_t> seq{0};
        InlineTask task;
    };
    static_assert(sizeof(Slot) == 256);
    struct alignas(kCacheLine) Gate {
        std::atomic<std::size_t> active{0};
    };
    static constexpr std::size_t Stripes = 64;
    static std::size_t stripe_index() noexcept;
    Slot* reserve(std::size_t& pos) noexcept;
    bool pop(InlineTask& out) noexcept;
    void run() noexcept;

    const std::size_t ring_cap_;
    const std::size_t mask_;
    std::unique_ptr<Slot[]> slots_;
    std::vector<std::jthread> threads_;
    alignas(kCacheLine) std::atomic<std::size_t> enqueue_{0};
    alignas(kCacheLine) std::atomic<std::size_t> dequeue_{0};
    // These flags change only during lifecycle transitions. A worker reads
    // drain_ for every task, even when it never needs to sample generation_.
    alignas(kCacheLine) std::atomic<bool> closed_{true};
    std::atomic<bool> drain_{true};
    std::atomic<bool> settled_{true};
    std::array<Gate, Stripes> gates_{};

    // Match libc++'s native wait word to avoid the shared contention table.
    // Correctness uses only atomic wait/notify, including on other libraries.
#if defined(__APPLE__)
    using Generation = std::int64_t;
#else
    using Generation = std::int32_t;
#endif
    // Packed wait state: upper 32 bits = parked workers, lower 32 bits = actively spinning workers.
    static constexpr std::uint64_t kSpinOne = 1ULL;
    static constexpr std::uint64_t kParkOne = 1ULL << 32;
    alignas(kCacheLine) std::atomic<std::uint64_t> wait_state_{0};
    alignas(kCacheLine) std::atomic<Generation> generation_{0};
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
