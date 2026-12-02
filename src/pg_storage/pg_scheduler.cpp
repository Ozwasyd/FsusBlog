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
    std::unordered_map<std::uint64_t, std::unique_ptr<Job>> active;
    std::uint32_t serial = 0;
    std::jthread worker;

    explicit Impl(std::size_t cap) : capacity(std::clamp<std::size_t>(cap, 1, 128)) {
        active.reserve(capacity);
        worker = std::jthread([this](std::stop_token stop) { run(stop); });
    }

    void finish(std::unique_ptr<Job> job, std::exception_ptr error) noexcept {
        if (error) (*job->lease)->cancel_query();
        job->wake_on_cancel.reset();
        job->lease.reset();
        state_.fetch_sub(1, std::memory_order_acq_rel);
        try { job->done(std::move(error)); } catch (...) {}
    }

    void retire(std::uint64_t key, std::exception_ptr error) noexcept {
        auto it = active.find(key);
        if (it == active.end()) return;
        auto job = std::move(it->second);
        active.erase(it);
        poller.remove(job->fd);
        finish(std::move(job), std::move(error));
    }

    void advance(std::uint64_t key, Job& job) noexcept {
        if (job.cancel.stop_requested()) {
            retire(key, std::make_exception_ptr(PgError("PostgreSQL scheduled query cancelled.")));
            return;
        }
        std::exception_ptr err;
        const auto step = (*job.lease)->advance_query_nothrow(err);
        if (err || step == Step::Complete) {
            retire(key, std::move(err));
            return;
        }
        job.needs_slice = step == Step::Yield;
        if (!job.needs_slice) {
            try {
                poller.add_or_modify(job.fd, key, true, step == Step::NeedReadWrite);
            } catch (...) {
                retire(key, std::current_exception());
            }
        }
    }

    void accept_pending() {
        if (!pending_.has_ready()) return;
        pending_.try_drain([&](std::unique_ptr<Job>& job) {
            const auto key = (std::uint64_t{++serial} << 32) | static_cast<std::uint32_t>(job->fd);
            try {
                // Insert an empty entry first: if allocation fails, retain
                // the lease locally so that we can deliver its completion.
                auto [it, inserted] = active.try_emplace(key);
                if (!inserted) {
                    finish(std::move(job), std::make_exception_ptr(
                        PgError("PostgreSQL scheduler reused an active socket key.")));
                    return;
                }
                it->second = std::move(job);
            } catch (...) {
                finish(std::move(job), std::current_exception());
            }
        });
    }

    void run(std::stop_token stop) noexcept {
        std::exception_ptr reason;
        try {
            std::array<sys::EventPoller::Event, 64> events{};
            while (!stop.stop_requested()) {
                accept_pending();
                for (auto it = active.begin(); it != active.end();) {
                    auto& [key, job] = *it++;
                    if (job->needs_slice || job->cancel.stop_requested() || Clock::now() >= job->deadline) {
                        advance(key, *job);
                    }
                }
                int timeout_ms = -1;
                const auto now = Clock::now();
                for (const auto& [_, job] : active) {
                    const auto delay = job->needs_slice ? 0 : std::chrono::ceil<std::chrono::milliseconds>(job->deadline - now).count();
                    const int wait = static_cast<int>(std::clamp<std::int64_t>(delay, 0, 60'000));
                    timeout_ms = timeout_ms < 0 ? wait : std::min(timeout_ms, wait);
                }
                const auto count = poller.wait(events, timeout_ms);
                if (stop.stop_requested()) break;
                for (const auto& event : std::span(events).first(count)) {
                    auto it = active.find(event.user_data);
                    if (it != active.end()) advance(it->first, *it->second);
                }
            }
            reason = std::make_exception_ptr(PgError("PostgreSQL query scheduler stopped."));
        } catch (...) {
            reason = std::current_exception();
        }

        state_.fetch_or(kClosedBit, std::memory_order_acq_rel);
        while (!active.empty()) retire(active.begin()->first, reason);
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
