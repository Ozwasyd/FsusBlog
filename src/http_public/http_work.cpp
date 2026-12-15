module fsus.http.work;

import std;
import fsus.types;
import fsus.sys;

namespace fsus::http::work {

Pool::Pool(std::size_t capacity)
    : capacity(std::max<std::size_t>(1, capacity)),
      ring_cap_(std::max<std::size_t>(2, std::bit_ceil(this->capacity))),
      mask_(ring_cap_ - 1),
      slots_(std::make_unique_for_overwrite<Slot[]>(ring_cap_)) {}

Pool::~Pool() {
    if (!threads_.empty()) {
        close(false);
        join();
    }
}

std::size_t Pool::stripe_index() noexcept {
    static std::atomic<std::size_t> next{0};
    thread_local const auto stripe = next.fetch_add(1, std::memory_order_relaxed) & (Stripes - 1);
    return stripe;
}

Pool::Slot* Pool::reserve(std::size_t& pos) noexcept {
    pos = enqueue_.load(std::memory_order_relaxed);
    for (;;) {
        auto& slot = slots_[pos & mask_];
        const auto seq = slot.seq.load(std::memory_order_acquire);
        const auto diff = static_cast<std::ptrdiff_t>(seq - pos);
        if (diff == 0) {
            if (capacity < ring_cap_ &&
                static_cast<std::ptrdiff_t>(pos - dequeue_.load(std::memory_order_relaxed)) >=
                    static_cast<std::ptrdiff_t>(capacity)) return nullptr;
            if (enqueue_.compare_exchange_weak(pos, pos + 1, std::memory_order_relaxed)) return &slot;
        } else if (diff < 0) {
            return nullptr;
        } else {
            pos = enqueue_.load(std::memory_order_relaxed);
        }
    }
}

bool Pool::pop(InlineTask& out, std::size_t& out_pos) noexcept {
    auto pos = dequeue_.load(std::memory_order_relaxed);
    for (;;) {
        auto& slot = slots_[pos & mask_];
        const auto diff = static_cast<std::ptrdiff_t>(slot.seq.load(std::memory_order_acquire) - (pos + 1));
        if (diff == 0) {
            if (dequeue_.compare_exchange_weak(pos, pos + 1, std::memory_order_relaxed)) {
                out_pos = pos;
                out = std::move(slot.task);
                slot.seq.store(pos + ring_cap_, std::memory_order_release);
                return true;
            }
        } else if (diff < 0) {
            return false;
        } else {
            pos = dequeue_.load(std::memory_order_relaxed);
        }
    }
}

void Pool::wake_parked(std::uint32_t count) noexcept {
    while (count > 0) {
        const std::uint64_t ws = worker_state_.load(std::memory_order_relaxed);
        const std::uint32_t parked = static_cast<std::uint32_t>(ws);
        if (parked == 0) return;
        const unsigned w = static_cast<unsigned>(std::countr_zero(parked));
        const std::uint64_t bit = 1ULL << w;
        if ((worker_state_.fetch_and(~bit, std::memory_order_acq_rel) & bit) != 0) {
            worker_slots_[w].wake_seq.fetch_add(1, std::memory_order_release);
            worker_slots_[w].wake_seq.notify_one();
            --count;
        }
    }
}

void Pool::run(std::size_t worker_id) noexcept {
    if (priority_ == Priority::CryptoInteractive) {
        sys::set_thread_crypto_worker_priority();
    } else {
        sys::set_thread_worker_priority();
    }
    const bool fast_slot = worker_id < kFastWorkerBits;
    const std::uint64_t park_bit = fast_slot ? (1ULL << worker_id) : 0ULL;
    const std::uint64_t spin_bit = fast_slot ? (1ULL << (worker_id + 32)) : 0ULL;

    auto maybe_cascade_wake = [&](std::uint64_t prev_ws, std::size_t popped_pos) noexcept {
        if ((prev_ws >> 32) == (1ULL << worker_id) && static_cast<std::uint32_t>(prev_ws) != 0) {
            // Check next ring slot before touching enqueue_ (clean cache line on batch=1!).
            if (slots_[(popped_pos + 1) & mask_].seq.load(std::memory_order_seq_cst) != popped_pos + 1) {
                wake_parked(1);
            }
        }
    };

    for (;;) {
        InlineTask task;
        std::size_t pos = 0;
        bool got = pop(task, pos);
        if (!got) {
            if (fast_slot) {
                auto& my_slot = worker_slots_[worker_id];
                worker_state_.fetch_or(spin_bit, std::memory_order_relaxed);
                for (unsigned spin = 0; spin < 128; ++spin) {
                    cpu_pause();
                    got = pop(task, pos);
                    if (got) break;
                }
                if (got) {
                    const std::uint64_t prev = worker_state_.fetch_and(~spin_bit, std::memory_order_seq_cst);
                    maybe_cascade_wake(prev, pos);
                } else {
                    const auto observed = my_slot.wake_seq.load(std::memory_order_acquire);
                    // Atomically clear spin_bit and set park_bit with seq_cst before final Dekker pop().
                    std::uint64_t prev = worker_state_.load(std::memory_order_relaxed);
                    while (!worker_state_.compare_exchange_weak(
                        prev, (prev & ~spin_bit) | park_bit,
                        std::memory_order_seq_cst, std::memory_order_relaxed)) {}
                    const bool settled = settled_.load(std::memory_order_acquire);
                    if (pop(task, pos)) {
                        worker_state_.fetch_and(~park_bit, std::memory_order_relaxed);
                        maybe_cascade_wake(prev, pos);
                    } else {
                        if (settled) {
                            worker_state_.fetch_and(~park_bit, std::memory_order_relaxed);
                            return;
                        }
                        while (my_slot.wake_seq.load(std::memory_order_acquire) == observed &&
                               !settled_.load(std::memory_order_acquire)) {
                            my_slot.wake_seq.wait(observed, std::memory_order_relaxed);
                        }
                        // Producer clears park_bit before bumping wake_seq; guard only against rare reclaim race.
                        if (worker_state_.load(std::memory_order_relaxed) & park_bit) [[unlikely]] {
                            worker_state_.fetch_and(~park_bit, std::memory_order_relaxed);
                        }
                        got = pop(task, pos);
                        if (!got) continue;
                    }
                }
            } else {
                const auto observed = overflow_gen_.load(std::memory_order_acquire);
                overflow_parked_.fetch_add(1, std::memory_order_seq_cst);
                const bool settled = settled_.load(std::memory_order_acquire);
                if (pop(task, pos)) {
                    overflow_parked_.fetch_sub(1, std::memory_order_relaxed);
                } else {
                    if (settled) {
                        overflow_parked_.fetch_sub(1, std::memory_order_relaxed);
                        return;
                    }
                    if (overflow_gen_.load(std::memory_order_acquire) == observed) {
                        overflow_gen_.wait(observed, std::memory_order_relaxed);
                    }
                    overflow_parked_.fetch_sub(1, std::memory_order_relaxed);
                    got = pop(task, pos);
                    if (!got) continue;
                }
            }
        }
        if (drain_.load(std::memory_order_acquire)) task.run();
    }
}

void Pool::start(std::size_t workers, Priority priority) {
    if (!workers || !threads_.empty()) throw std::logic_error("Invalid HTTP worker pool start");
    worker_count_ = workers;
    priority_ = priority;
    const std::size_t fast_slots = std::min(workers, kFastWorkerBits);
    worker_slots_ = std::make_unique<WorkerSlot[]>(fast_slots);
    threads_.reserve(workers);
    enqueue_.store(0, std::memory_order_relaxed);
    dequeue_.store(0, std::memory_order_relaxed);
    worker_state_.store(0, std::memory_order_relaxed);
    overflow_parked_.store(0, std::memory_order_relaxed);
    overflow_gen_.store(0, std::memory_order_relaxed);
    for (std::size_t i = 0; i < ring_cap_; ++i) slots_[i].seq.store(i, std::memory_order_relaxed);
    drain_.store(true, std::memory_order_relaxed);
    settled_.store(false, std::memory_order_relaxed);
    closed_.store(false, std::memory_order_release);
    for (std::size_t i = 0; i < workers; ++i) threads_.emplace_back([this, i] { run(i); });
}

void Pool::close(bool drain) noexcept {
    drain_.store(drain, std::memory_order_release);
    closed_.store(true, std::memory_order_seq_cst);
    // The SC gate pairs with each producer's registration and second closed
    // check. No successful producer can still be publishing past this point.
    for (auto& gate : gates_) {
        while (gate.active.load(std::memory_order_seq_cst)) std::this_thread::yield();
    }
    if (!drain) {
        InlineTask discard;
        while (pop(discard)) discard.reset();
    }
    settled_.store(true, std::memory_order_seq_cst);
    const std::size_t fast_slots = std::min(worker_count_, kFastWorkerBits);
    for (std::size_t w = 0; w < fast_slots; ++w) {
        worker_slots_[w].wake_seq.fetch_add(1, std::memory_order_release);
        worker_slots_[w].wake_seq.notify_one();
    }
    if (worker_count_ > kFastWorkerBits) {
        overflow_gen_.fetch_add(1, std::memory_order_acq_rel);
        overflow_gen_.notify_all();
    }
}

std::size_t Pool::approx_depth() const noexcept {
    const auto enq = enqueue_.load(std::memory_order_relaxed);
    const auto diff = enq - dequeue_.load(std::memory_order_relaxed);
    return diff <= capacity ? diff : 0;
}

BulkPool::~BulkPool() {
    if (!threads_.empty()) {
        close();
        join();
    }
}

void BulkPool::prune() noexcept {
    std::size_t kept = 0;
    for (std::size_t i = 0; i < count_; ++i) {
        if (at(i).cancel.stop_requested()) {
            at(i) = Entry{};
        } else {
            if (kept != i) at(kept) = std::move(at(i));
            ++kept;
        }
    }
    count_ = kept;
}

void BulkPool::run() noexcept {
    sys::set_thread_worker_priority();
    for (;;) {
        Entry item;
        {
            std::unique_lock lock(mu_);
            ready_.wait(lock, [this] { return closed_ || count_ != 0; });
            if (closed_) return;
            item = std::move(at(0));
            head_ = (head_ + 1) % Capacity;
            --count_;
        }
        if (!item.cancel.stop_requested()) item.task.run();
    }
}

void BulkPool::start(std::size_t workers) {
    if (!workers || !threads_.empty()) throw std::logic_error("Invalid bulk worker pool start");
    threads_.reserve(workers);
    {
        std::lock_guard lock(mu_);
        closed_ = false;
    }
    for (std::size_t i = 0; i < workers; ++i) threads_.emplace_back([this] { run(); });
}

void BulkPool::close() noexcept {
    {
        std::lock_guard lock(mu_);
        closed_ = true;
        for (std::size_t i = 0; i < count_; ++i) at(i) = Entry{};
        count_ = 0;
        head_ = 0;
    }
    ready_.notify_all();
}

} // namespace fsus::http::work
