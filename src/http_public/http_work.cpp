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

bool Pool::pop(InlineTask& out) noexcept {
    auto pos = dequeue_.load(std::memory_order_relaxed);
    for (;;) {
        auto& slot = slots_[pos & mask_];
        const auto diff = static_cast<std::ptrdiff_t>(slot.seq.load(std::memory_order_acquire) - (pos + 1));
        if (diff == 0) {
            if (dequeue_.compare_exchange_weak(pos, pos + 1, std::memory_order_relaxed)) {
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

void Pool::run() noexcept {
    sys::set_thread_worker_priority();
    for (;;) {
        InlineTask task;
        bool got = pop(task);
        for (unsigned spin = 0; !got && spin < 48; ++spin) {
            cpu_pause();
            got = pop(task);
        }
        if (!got) {
            const auto observed = generation_.load(std::memory_order_acquire);
            const bool settled = settled_.load(std::memory_order_acquire);
            if (!pop(task)) {
                if (settled) return;
                generation_.wait(observed, std::memory_order_acquire);
                continue;
            }
        }
        if (drain_.load(std::memory_order_acquire)) task.run();
    }
}

void Pool::start(std::size_t workers) {
    if (!workers || !threads_.empty()) throw std::logic_error("Invalid HTTP worker pool start");
    threads_.reserve(workers);
    enqueue_.store(0, std::memory_order_relaxed);
    dequeue_.store(0, std::memory_order_relaxed);
    for (std::size_t i = 0; i < ring_cap_; ++i) slots_[i].seq.store(i, std::memory_order_relaxed);
    drain_.store(true, std::memory_order_relaxed);
    settled_.store(false, std::memory_order_relaxed);
    closed_.store(false, std::memory_order_release);
    for (std::size_t i = 0; i < workers; ++i) threads_.emplace_back([this] { run(); });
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
    settled_.store(true, std::memory_order_release);
    generation_.fetch_add(1, std::memory_order_release);
    generation_.notify_all();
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
