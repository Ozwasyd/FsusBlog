module fsus.pg;

import std;
import fsus.sys;

namespace fsus::pg {

struct PgQueryScheduler::Impl {
    using Step = PgConnection::QueryStep;
    static constexpr std::uint64_t kClosedBit = 1ULL << 63;
    static constexpr std::uint64_t kCountMask = kClosedBit - 1ULL;

    struct Job {
        std::optional<PgPool::Lease> lease;
        Clock::time_point deadline;
        std::stop_token cancel;
        Done done;
        std::optional<std::stop_callback<std::function<void()>>> wake_on_cancel;
        int fd = -1;
        bool needs_slice = true;
    };

    const std::size_t capacity;
    sys::EventPoller poller;
    // Top bit = closed flag; low 63 bits = exact count of reserved + active jobs (zero mutexes!).
    alignas(64) std::atomic<std::uint64_t> state_{0};
    LockFreeMpscQueue<std::unique_ptr<Job>> pending_;

    // Everything below is confined to the readiness thread.
    struct Slot {
        std::unique_ptr<Job> job;
        std::uint64_t key = 0;
        std::size_t dense_pos = 0;
    };
    std::vector<Slot> slots;
    std::array<std::uint8_t, 128> free_slots{};
    std::size_t free_count = 0;
    std::array<std::uint8_t, 128> active_slots{};
    std::size_t active_count = 0;
    std::uint64_t serial = 0;
    std::jthread worker;

    explicit Impl(std::size_t cap) : capacity(std::clamp<std::size_t>(cap, 1, 128)), slots(capacity) {
        for (std::size_t i = 0; i < capacity; ++i) {
            free_slots[free_count++] = static_cast<std::uint8_t>(capacity - 1 - i);
        }
        worker = std::jthread([this](std::stop_token stop) { run(stop); });
    }

    void finish(std::unique_ptr<Job> job, std::exception_ptr error) noexcept {
        if (error) (*job->lease)->cancel_query();
        job->wake_on_cancel.reset();
        job->lease.reset();
        state_.fetch_sub(1, std::memory_order_acq_rel);
        try { job->done(std::move(error)); } catch (...) {}
    }

    void retire_slot(std::uint8_t idx, std::exception_ptr error) noexcept {
        Slot& sl = slots[idx];
        if (!sl.job) return;
        auto job = std::move(sl.job);
        sl.key = 0;
        const std::size_t pos = sl.dense_pos;
        const std::size_t last = --active_count;
        if (pos != last) {
            const std::uint8_t moved_idx = active_slots[last];
            active_slots[pos] = moved_idx;
            slots[moved_idx].dense_pos = pos;
        }
        free_slots[free_count++] = idx;
        poller.queue_remove(job->fd);
        finish(std::move(job), std::move(error));
    }

    void advance_slot(std::uint8_t idx) noexcept {
        Slot& sl = slots[idx];
        if (!sl.job) return;
        Job& job = *sl.job;
        if (job.cancel.stop_requested()) {
            retire_slot(idx, std::make_exception_ptr(PgError("PostgreSQL scheduled query cancelled.")));
            return;
        }
        std::exception_ptr err;
        const auto step = (*job.lease)->advance_query_nothrow(err);
        if (err || step == Step::Complete) {
            retire_slot(idx, std::move(err));
            return;
        }
        job.needs_slice = step == Step::Yield;
        if (!job.needs_slice) {
            try {
                poller.queue_modify(job.fd, sl.key, true, step == Step::NeedReadWrite);
            } catch (...) {
                retire_slot(idx, std::current_exception());
            }
        }
    }

    void accept_pending() noexcept {
        if (!pending_.has_ready()) return;
        pending_.try_drain([&](std::unique_ptr<Job>& job) {
            if (free_count == 0) {
                finish(std::move(job), std::make_exception_ptr(
                    PgError("PostgreSQL scheduler slot table exhausted.")));
                return;
            }
            const std::uint8_t idx = free_slots[--free_count];
            const std::uint64_t key = (++serial << 8) | static_cast<std::uint64_t>(idx);
            Slot& sl = slots[idx];
            sl.job = std::move(job);
            sl.key = key;
            sl.dense_pos = active_count;
            active_slots[active_count++] = idx;
        });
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
                    // Iterate backwards so swap-with-last removal in retire_slot never skips an element!
                    for (std::size_t i = active_count; i > 0; --i) {
                        const std::uint8_t idx = active_slots[i - 1];
                        const Job& job = *slots[idx].job;
                        if (job.needs_slice || job.cancel.stop_requested() || now >= job.deadline) {
                            advance_slot(idx);
                            advanced_any = true;
                        }
                    }
                    int timeout_ms = -1;
                    if (active_count > 0) {
                        if (advanced_any) now = Clock::now();
                        for (std::size_t i = 0; i < active_count; ++i) {
                            const Job& job = *slots[active_slots[i]].job;
                            if (job.needs_slice) {
                                timeout_ms = 0;
                                break;
                            }
                            const auto delay = std::chrono::ceil<std::chrono::milliseconds>(job.deadline - now).count();
                            const int wait = static_cast<int>(std::clamp<std::int64_t>(delay, 0, 60'000));
                            timeout_ms = timeout_ms < 0 ? wait : std::min(timeout_ms, wait);
                        }
                    }
                    const auto count = poller.wait(events, timeout_ms);
                    if (stop.stop_requested()) break;
                    for (const auto& event : std::span(events).first(count)) {
                        const auto idx = static_cast<std::uint8_t>(event.user_data & 0x7Fu);
                        if (idx < capacity && slots[idx].job && slots[idx].key == event.user_data) {
                            advance_slot(idx);
                        }
                    }
                } else {
                    (void)poller.wait(events, -1);
                }
            }
            reason = std::make_exception_ptr(PgError("PostgreSQL query scheduler stopped."));
        } catch (...) {
            reason = std::current_exception();
        }

        state_.fetch_or(kClosedBit, std::memory_order_acq_rel);
        while (active_count > 0) retire_slot(active_slots[active_count - 1], reason);
        // Drain every pending job, including any concurrent submit() that reserved a slot
        // right before kClosedBit was published (bounded wait until kCountMask reaches 0).
        while ((state_.load(std::memory_order_acquire) & kCountMask) > 0) {
            const std::size_t drained = pending_.drain([&](std::unique_ptr<Job>& job) {
                finish(std::move(job), reason);
            });
            if (drained == 0) std::this_thread::yield();
        }
    }
};

PgQueryScheduler::PgQueryScheduler(std::size_t capacity) : impl_(std::make_unique<Impl>(capacity)) {}
PgQueryScheduler::~PgQueryScheduler() { stop(); }

bool PgQueryScheduler::submit(PgPool::Lease lease, std::string_view sql, std::span<const PgParam> params,
                              Clock::time_point deadline, std::stop_token cancel, Row row, Done done, bool binary_results) {
    if (cancel.stop_requested() || !done) return false;
    auto job = std::make_unique<Impl::Job>();
    job->deadline = deadline;
    job->cancel = cancel;
    job->done = std::move(done);
    job->wake_on_cancel.emplace(cancel, [poller = &impl_->poller] { poller->wake(); });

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

    // Encode stepped PG wire query and enqueue completely outside any lock!
    try {
        lease->start_query(sql, params, std::move(row), deadline, binary_results);
        job->fd = lease->query_socket();
        job->lease.emplace(std::move(lease));
        impl_->pending_.push(std::move(job));
    } catch (...) {
        if (job && job->lease) {
            (*job->lease)->cancel_query();
            job->lease.reset();
        }
        impl_->state_.fetch_sub(1, std::memory_order_acq_rel);
        throw;
    }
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
