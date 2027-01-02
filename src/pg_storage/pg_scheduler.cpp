module fsus.pg;

import std;
import fsus.sys;

namespace fsus::pg {

struct PgQueryScheduler::Impl {
    using Step = PgConnection::QueryStep;
    static constexpr std::uint64_t kClosedBit = 1ULL << 63;
    static constexpr std::uint64_t kCountMask = kClosedBit - 1ULL;

    struct PollerWaker {
        sys::EventPoller* poller = nullptr;
        std::atomic<bool>* cancel_pending = nullptr;
        void operator()() const noexcept {
            if (cancel_pending) cancel_pending->store(true, std::memory_order_seq_cst);
            poller->wake();
        }
    };

    // Fixed-capacity cache-line-aligned slot pool (eliminates per-submit heap allocs & MPSC nodes!)
    struct alignas(kCacheLine) Slot {
        std::optional<PgPool::Lease> lease;
        Clock::time_point deadline{};
        std::stop_token cancel;
        Done done;
        std::optional<std::stop_callback<PollerWaker>> wake_on_cancel;
        std::uint64_t key = 0;
        std::size_t dense_pos = 0;
        int fd = -1;
        std::int8_t armed_events = -1; // -1=unarmed, 0=read-only, 1=read+write
        bool needs_slice = true;
        bool active = false;
    };

    const std::size_t capacity;
    sys::EventPoller poller{sys::EventPoller::WakeMode::RecheckQueues};
    // Top bit = closed flag; low 63 bits = exact count of reserved + active jobs (zero mutexes!).
    alignas(kCacheLine) std::atomic<std::uint64_t> state_{0};
    alignas(kCacheLine) std::array<std::atomic<std::uint64_t>, 2> free_mask_{};
    alignas(kCacheLine) std::array<std::atomic<std::uint64_t>, 2> ready_mask_{};
    alignas(kCacheLine) std::atomic<bool> cancel_pending_{false};
    std::vector<Slot> slots;

    // Everything below is confined to the readiness thread.
    std::array<std::uint8_t, 128> active_slots{};
    std::size_t active_count = 0;
    std::uint64_t serial = 0;
    std::jthread worker;

    explicit Impl(std::size_t cap) : capacity(std::clamp<std::size_t>(cap, 1, 128)), slots(capacity) {
        const std::uint64_t m0 = (capacity >= 64) ? ~0ULL : ((1ULL << capacity) - 1ULL);
        const std::uint64_t m1 = (capacity > 64)
            ? ((capacity == 128) ? ~0ULL : ((1ULL << (capacity - 64)) - 1ULL))
            : 0ULL;
        free_mask_[0].store(m0, std::memory_order_relaxed);
        free_mask_[1].store(m1, std::memory_order_relaxed);
        ready_mask_[0].store(0, std::memory_order_relaxed);
        ready_mask_[1].store(0, std::memory_order_relaxed);
        worker = std::jthread([this](std::stop_token stop) { run(stop); });
    }

    [[nodiscard]] std::uint8_t pop_free_slot() noexcept {
        for (;;) {
            for (std::size_t w = 0; w < (capacity > 64 ? 2uz : 1uz); ++w) {
                std::uint64_t m = free_mask_[w].load(std::memory_order_acquire);
                while (m != 0) {
                    const unsigned b = static_cast<unsigned>(std::countr_zero(m));
                    const std::uint64_t bit = 1ULL << b;
                    if (free_mask_[w].compare_exchange_weak(
                            m, m & ~bit, std::memory_order_acq_rel, std::memory_order_acquire)) {
                        return static_cast<std::uint8_t>((w << 6) | b);
                    }
                }
            }
            std::this_thread::yield();
        }
    }

    void release_free_slot(std::uint8_t idx) noexcept {
        free_mask_[idx >> 6].fetch_or(1ULL << (idx & 63u), std::memory_order_release);
    }

    void finish_slot(std::uint8_t idx, std::exception_ptr error) noexcept {
        Slot& sl = slots[idx];
        if (error && sl.lease) (*sl.lease)->cancel_query();
        sl.wake_on_cancel.reset();
        // A waiter can immediately submit on the connection being returned.
        // Publish capacity first, but keep the lease local until the slot is clear.
        auto finished_lease = std::move(sl.lease);
        sl.lease.reset();
        Done done = std::move(sl.done);
        sl.done = {};
        sl.cancel = {};
        sl.fd = -1;
        sl.key = 0;
        sl.armed_events = -1;
        sl.active = false;
        release_free_slot(idx);
        state_.fetch_sub(1, std::memory_order_acq_rel);
        finished_lease.reset();
        try { if (done) done(std::move(error)); } catch (...) {}
    }

    void retire_slot(std::uint8_t idx, std::exception_ptr error) noexcept {
        Slot& sl = slots[idx];
        if (!sl.active) return;
        const int fd = sl.fd;
        const std::size_t pos = sl.dense_pos;
        const std::size_t last = --active_count;
        if (pos != last) {
            const std::uint8_t moved_idx = active_slots[last];
            active_slots[pos] = moved_idx;
            slots[moved_idx].dense_pos = pos;
        }
        sl.active = false;
        if (fd >= 0) poller.queue_remove(fd);
        finish_slot(idx, std::move(error));
    }

    void advance_slot(std::uint8_t idx) noexcept {
        Slot& sl = slots[idx];
        if (!sl.active) return;
        if (sl.cancel.stop_requested()) {
            retire_slot(idx, std::make_exception_ptr(PgError("PostgreSQL scheduled query cancelled.")));
            return;
        }
        std::exception_ptr err;
        const auto step = (*sl.lease)->advance_query_nothrow(err);
        if (err || step == Step::Complete) {
            retire_slot(idx, std::move(err));
            return;
        }
        sl.needs_slice = step == Step::Yield;
        if (!sl.needs_slice) {
            const bool want_write = (step == Step::NeedReadWrite);
            const std::int8_t desired = want_write ? 1 : 0;
            if (sl.armed_events != desired) {
                try {
                    poller.queue_modify(sl.fd, sl.key, true, want_write);
                    sl.armed_events = desired;
                } catch (...) {
                    retire_slot(idx, std::current_exception());
                }
            }
        }
    }

    void accept_pending() noexcept {
        const std::size_t words = capacity > 64 ? 2uz : 1uz;
        for (std::size_t w = 0; w < words; ++w) {
            // Pair seq_cst load (LDAR on ARM64) with EventPoller::wait()'s seq_cst clear (STLR)
            // so StoreLoad reordering cannot miss a wake-suppressed ready bit.
            if (ready_mask_[w].load(std::memory_order_seq_cst) == 0) continue;
            std::uint64_t m = ready_mask_[w].exchange(0, std::memory_order_acq_rel);
            while (m != 0) {
                const unsigned b = static_cast<unsigned>(std::countr_zero(m));
                m &= m - 1ULL;
                const auto idx = static_cast<std::uint8_t>((w << 6) | b);
                Slot& sl = slots[idx];
                sl.key = (++serial << 8) | static_cast<std::uint64_t>(idx);
                sl.dense_pos = active_count;
                sl.armed_events = -1;
                sl.active = true;
                active_slots[active_count++] = idx;
            }
        }
    }

    void run(std::stop_token stop) noexcept {
        std::exception_ptr reason;
        try {
            std::array<sys::EventPoller::Event, 64> events{};
            while (!stop.stop_requested()) {
                accept_pending();
                if (active_count > 0) {
                    auto now = Clock::now();
                    bool advanced_any = false;
                    int timeout_ms = -1;
                    // Single pass computes min timeout while advancing due/yielding slots (zero 2nd scan when idle!).
                    for (std::size_t i = active_count; i > 0; --i) {
                        const std::uint8_t idx = active_slots[i - 1];
                        const Slot& sl = slots[idx];
                        if (sl.needs_slice || sl.cancel.stop_requested() || now >= sl.deadline) {
                            advance_slot(idx);
                            advanced_any = true;
                        } else if (!advanced_any) {
                            const auto delay = std::chrono::ceil<std::chrono::milliseconds>(sl.deadline - now).count();
                            const int wait = static_cast<int>(std::clamp<std::int64_t>(delay, 0, 60'000));
                            timeout_ms = timeout_ms < 0 ? wait : std::min(timeout_ms, wait);
                        }
                    }
                    if (advanced_any && active_count > 0) {
                        timeout_ms = -1;
                        now = Clock::now();
                        for (std::size_t i = 0; i < active_count; ++i) {
                            const Slot& sl = slots[active_slots[i]];
                            if (sl.needs_slice) {
                                timeout_ms = 0;
                                break;
                            }
                            const auto delay = std::chrono::ceil<std::chrono::milliseconds>(sl.deadline - now).count();
                            const int wait = static_cast<int>(std::clamp<std::int64_t>(delay, 0, 60'000));
                            timeout_ms = timeout_ms < 0 ? wait : std::min(timeout_ms, wait);
                        }
                    }
                    poller.enter_wait_check();
                    const bool has_new = (ready_mask_[0].load(std::memory_order_seq_cst) |
                                          ready_mask_[1].load(std::memory_order_seq_cst)) != 0ULL;
                    const bool has_cancel = cancel_pending_.exchange(false, std::memory_order_seq_cst);
                    if (stop.stop_requested() || has_new || has_cancel) {
                        poller.cancel_wait();
                        continue;
                    }
                    const auto count = poller.wait(events, timeout_ms);
                    if (stop.stop_requested()) break;
                    for (const auto& event : std::span(events).first(count)) {
                        const auto idx = static_cast<std::uint8_t>(event.user_data & 0x7Fu);
                        if (idx < capacity && slots[idx].active && slots[idx].key == event.user_data) {
                            advance_slot(idx);
                        }
                    }
                } else {
                    poller.enter_wait_check();
                    const bool has_new = (ready_mask_[0].load(std::memory_order_seq_cst) |
                                          ready_mask_[1].load(std::memory_order_seq_cst)) != 0ULL;
                    if (stop.stop_requested() || has_new) {
                        poller.cancel_wait();
                        continue;
                    }
                    (void)poller.wait(events, -1);
                }
            }
            reason = std::make_exception_ptr(PgError("PostgreSQL query scheduler stopped."));
        } catch (...) {
            reason = std::current_exception();
        }

        state_.fetch_or(kClosedBit, std::memory_order_acq_rel);
        while (active_count > 0) retire_slot(active_slots[active_count - 1], reason);
        // Drain every pending slot, including any concurrent submit() that reserved capacity
        // right before kClosedBit was published (bounded wait until kCountMask reaches 0).
        const std::size_t words = capacity > 64 ? 2uz : 1uz;
        while ((state_.load(std::memory_order_acquire) & kCountMask) > 0) {
            std::size_t drained = 0;
            for (std::size_t w = 0; w < words; ++w) {
                std::uint64_t m = ready_mask_[w].exchange(0, std::memory_order_acquire);
                while (m != 0) {
                    const unsigned b = static_cast<unsigned>(std::countr_zero(m));
                    m &= m - 1ULL;
                    const auto idx = static_cast<std::uint8_t>((w << 6) | b);
                    finish_slot(idx, reason);
                    ++drained;
                }
            }
            if (drained == 0) std::this_thread::yield();
        }
    }
};

PgQueryScheduler::PgQueryScheduler(std::size_t capacity) : impl_(std::make_unique<Impl>(capacity)) {}
PgQueryScheduler::~PgQueryScheduler() { stop(); }

bool PgQueryScheduler::submit(PgPool::Lease lease, std::string_view sql, std::span<const PgParam> params,
                              Clock::time_point deadline, std::stop_token cancel, Row row, Done done, bool binary_results) {
    if (cancel.stop_requested() || !done) return false;

    // Lock-free atomic admission + slot reservation (also rejects once closed)
    std::uint64_t cur = impl_->state_.load(std::memory_order_acquire);
    while (true) {
        if ((cur & Impl::kClosedBit) != 0 || (cur & Impl::kCountMask) >= impl_->capacity || cancel.stop_requested()) {
            return false;
        }
        if (impl_->state_.compare_exchange_weak(cur, cur + 1, std::memory_order_acq_rel, std::memory_order_acquire)) {
            break;
        }
    }

    const std::uint8_t idx = impl_->pop_free_slot();
    auto& sl = impl_->slots[idx];
    // Encode stepped PG wire query and publish lock-free bitmask completely outside any lock!
    try {
        sl.deadline = deadline;
        sl.cancel = cancel;
        sl.done = std::move(done);
        sl.needs_slice = true;
        sl.active = false;
        lease->start_query(sql, params, std::move(row), deadline, binary_results);
        sl.fd = lease->query_socket();
        sl.lease.emplace(std::move(lease));
        sl.wake_on_cancel.emplace(cancel, Impl::PollerWaker{&impl_->poller, &impl_->cancel_pending_});
    } catch (...) {
        sl.wake_on_cancel.reset();
        if (sl.lease) {
            (*sl.lease)->cancel_query();
            sl.lease.reset();
        }
        sl.done = {};
        sl.cancel = {};
        sl.fd = -1;
        impl_->release_free_slot(idx);
        impl_->state_.fetch_sub(1, std::memory_order_acq_rel);
        throw;
    }
    impl_->ready_mask_[idx >> 6].fetch_or(1ULL << (idx & 63u), std::memory_order_seq_cst);
    impl_->poller.wake();
    return true;
}

void PgQueryScheduler::stop() noexcept {
    impl_->state_.fetch_or(Impl::kClosedBit, std::memory_order_acq_rel);
    impl_->worker.request_stop();
    impl_->poller.wake();
    if (impl_->worker.joinable()) impl_->worker.join();
}

} // namespace fsus::pg
