import std;
import fsus.types;
import fsus.sys;
import fsus.pg;
import fsus.http;
import fsus.http.work;
import fsus.server.context;
import fsus.test;

using namespace fsus;
using fsus::test::check;
using fsus::test::require;

namespace {

void test_reactor_locality_probes() {
    const auto cpus = sys::process_affinity_cpus();
#if defined(__linux__)
    if (sys::thread_affinity_available()) {
        check(!cpus.empty(), "Affinity probe succeeds only with a non-empty process CPU mask");
    }
#else
    check(cpus.empty(), "Non-Linux platforms report an empty affinity mask");
    check(!sys::thread_affinity_available(), "Non-Linux platforms report thread affinity unavailable");
    check(!sys::socket_incoming_cpu_available(), "Non-Linux platforms report SO_INCOMING_CPU unavailable");
    check(!sys::socket_busy_poll_available(), "Non-Linux platforms report SO_BUSY_POLL unavailable");
    check(!sys::ktls_tx_available(), "Non-Linux platforms report kTLS TLS_TX unavailable");
    check(!sys::socket_zerocopy_available(), "Non-Linux platforms report MSG_ZEROCOPY unavailable");
#endif
    (void)sys::socket_incoming_cpu_available();
    (void)sys::socket_busy_poll_available();
    (void)sys::ktls_tx_available();
    (void)sys::socket_zerocopy_available();
    sys::pin_current_thread_cpu(-1);
    sys::set_socket_incoming_cpu(-1, 0);
    sys::set_socket_busy_poll(-1, 50);
    bool blocked = false;
    check(sys::send_ktls_control_nonblocking(-1, 21, {}, blocked) == 0, "Empty kTLS control send is a no-op");
    std::uint64_t seq = 0;
    check(!sys::ktls_tx_next_seq(-1, seq), "Invalid descriptors have no kTLS TX sequence");
    check(!sys::enable_socket_zerocopy(-1), "Invalid descriptors cannot enable SO_ZEROCOPY");
    bool used_zerocopy = true;
    check(sys::send_zerocopy_nonblocking(-1, {}, blocked, used_zerocopy) == 0 && !used_zerocopy,
          "Empty zerocopy send is a no-op");
    check(sys::drain_zerocopy_completions(-1, nullptr, nullptr) == sys::ZeroCopyDrain::Empty,
          "Invalid descriptors have an empty zerocopy error queue");
    sys::shutdown_fd(-1);
    check(sys::socket_so_error(-1) != 0, "Invalid descriptors report a socket error");
}

void test_event_poller_wake() {
    using namespace std::chrono_literals;
    using Poller = sys::EventPoller;
    std::array<Poller::Event, 4> events{};
    {
        Poller always;
        for (int i = 0; i < 4; ++i) {
            always.wake();
            always.wake();
            const auto start = std::chrono::steady_clock::now();
            (void)always.wait(events, 2000);
            check(std::chrono::steady_clock::now() - start < 1s, "Coalesced unconditional wake rearms after drain");
        }
    }

    constexpr unsigned count = 2048;
    Poller checked(Poller::WakeMode::RecheckQueues);
    http::BoundedHandoffQueue<unsigned> queue(4);
    std::binary_semaphore issue(0);
    std::jthread producer([&] {
        for (unsigned i = 0; i < count; ++i) {
            if (!issue.try_acquire_for(3s)) return;
            if (!queue.try_emplace(i)) return;
            checked.wake();
        }
    });
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    for (unsigned i = 0; i < count; ++i) {
        // Race publication against both sides of the arm and final check.
        if (i % 2 == 0) issue.release();
        checked.enter_wait_check();
        if (i % 2 != 0) issue.release();
        for (;;) {
            if (queue.has_ready()) {
                checked.cancel_wait();
                break;
            }
            const auto start = std::chrono::steady_clock::now();
            (void)checked.wait(events, 2000);
            const auto now = std::chrono::steady_clock::now();
            check(now - start < 1s && now < deadline, "A producer cannot miss the queue-to-sleep transition");
            checked.enter_wait_check();
        }
        check(queue.try_drain_bounded(1, [&](unsigned value) { check(value == i, "Queue wake order"); }) == 1,
              "A single publication wakes the owner exactly once");
    }
}

void test_h3_admission_and_forwarding_bounds() {
    // The connection cap is shared across all reactors and reservations must
    // remain charged until their move-only permits are destroyed.
    http::ImmediateConcurrencyLimiter peers(4096);
    std::latch acquired(4), release(1);
    std::atomic<unsigned> accepted{0}, rejected{0};
    std::vector<std::jthread> producers;
    for (unsigned i = 0; i < 4; ++i) {
        producers.emplace_back([&] {
            std::vector<http::ImmediateConcurrencyLimiter::Permit> held;
            held.reserve(1025);
            for (unsigned n = 0; n < 1025; ++n) {
                auto slot = peers.try_acquire();
                if (slot) {
                    held.push_back(std::move(slot));
                    ++accepted;
                } else {
                    ++rejected;
                }
            }
            acquired.count_down();
            release.wait();
        });
    }
    acquired.wait();
    const auto peak = peers.active_approx();
    const bool over_admitted = static_cast<bool>(peers.try_acquire());
    release.count_down();
    producers.clear();
    require(peak == 4096 && accepted == 4096 && rejected == 4 && !over_admitted,
            "Four reactor reservations share the process-wide 4096 peer cap");
    check(peers.active_approx() == 0, "Every connection reservation is reclaimed");
    { auto slot = peers.try_acquire(); check(static_cast<bool>(slot), "Released connection slot is reusable"); }

    // Cold owners must preserve the exact slot through construction, vector
    // reallocation, swap-removal and complete payload destruction.
    struct PeerLifetime {
        http::ImmediateConcurrencyLimiter& slots;
        std::vector<int>& destroyed_at;
        PeerLifetime(http::ImmediateConcurrencyLimiter& limit, std::vector<int>& log, bool fail)
            : slots(limit), destroyed_at(log) {
            require(slots.active_approx() > 0, "Construction must reserve its slot");
            if (fail) throw std::runtime_error("fixture");
        }
        ~PeerLifetime() { destroyed_at.push_back(slots.active_approx()); }
    };
    {
        http::ImmediateConcurrencyLimiter slots(2);
        std::vector<int> destroyed_at;
        destroyed_at.reserve(3);
        using Owned = http::AdmittedPayload<PeerLifetime>;
        std::vector<Owned> owners;
        owners.reserve(1);
        owners.emplace_back(slots.try_acquire(), slots, destroyed_at, false);
        auto* first = owners.front().get();
        owners.emplace_back(slots.try_acquire(), slots, destroyed_at, false);
        auto* second = owners.back().get();
        require(first == owners.front().get() && slots.active_approx() == 2 &&
                destroyed_at.empty() && !slots.try_acquire(),
                "Growing the cold owner vector preserves addresses and charged slots");
        owners.front() = std::move(owners.back());
        owners.pop_back();
        require(owners.front().get() == second && slots.active_approx() == 1 &&
                destroyed_at == std::vector<int>{2},
                "Swap removal destroys the old peer before its permit while retaining the replacement");
        bool failed = false;
        try { Owned invalid(slots.try_acquire(), slots, destroyed_at, true); }
        catch (const std::runtime_error&) { failed = true; }
        check(failed && slots.active_approx() == 1 && destroyed_at == std::vector<int>{2},
              "Failed peer construction releases only its own permit");
        owners.clear();
        check(slots.active_approx() == 0 && destroyed_at == std::vector<int>{2, 1},
              "Final peer destruction precedes its admission release");
    }

    // A stalled producer reserves capacity before allocating/publishing, not
    // after it becomes visible to the consumer.
    struct Pending {
        Pending() noexcept = default;
        Pending(std::latch& entered, std::latch& resume) { entered.count_down(); resume.wait(); }
    };
    {
        http::BoundedHandoffQueue<Pending> queue(1);
        std::latch entered(1), resume(1);
        std::jthread producer([&] { (void)queue.try_emplace(entered, resume); });
        entered.wait();
        const bool charged = queue.active_approx() == 1 && !queue.has_ready();
        const bool refused = !queue.try_emplace();
        resume.count_down();
        producer.join();
        require(charged && refused, "Unpublished forwarding admission consumes the only slot");
        check(queue.try_drain_bounded(1, [&](Pending&) {
            check(queue.active_approx() == 1 && !queue.try_emplace(),
                  "Active consumer callback retains its permit");
        }) == 1 && queue.active_approx() == 0, "Consumer completion releases forwarding capacity");
    }

    // Four simultaneous producers, deliberately no consumer until they finish:
    // exactly the bounded prefix can be retained, even at saturation.
    http::BoundedHandoffQueue<std::pair<unsigned, unsigned>> queue(256);
    std::atomic<unsigned> forwarded{0}, dropped{0};
    for (unsigned i = 0; i < 4; ++i) {
        producers.emplace_back([&, i] {
            for (unsigned n = 0; n < 128; ++n) {
                if (queue.try_emplace(i, n)) ++forwarded;
                else ++dropped;
            }
        });
    }
    producers.clear();
    require(forwarded == 256 && dropped == 256 && queue.active_approx() == 256,
            "Concurrent forwarding admission remains bounded and rejected items are countable");
    std::array<int, 4> last{-1, -1, -1, -1};
    const auto consume = [&](const auto& item) {
        check(static_cast<int>(item.second) > last[item.first], "Forwarded producer order is preserved");
        last[item.first] = static_cast<int>(item.second);
    };
    check(queue.try_drain_bounded(0, consume) == 0 && queue.active_approx() == 256,
          "Zero work budget does not consume queued packets");
    for (unsigned remaining = 256; remaining != 0; remaining -= 64) {
        check(queue.has_ready() && queue.try_drain_bounded(64, consume) == 64,
              "Exactly one fair 64-packet turn is consumed");
        check(queue.active_approx() == static_cast<int>(remaining - 64), "Consumed capacity is released per packet");
    }
    check(!queue.has_ready(), "Bounded forwarding queue eventually drains");
    check(queue.try_emplace(0u, 1000u), "Forwarding capacity is reusable after saturation");
    check(queue.drain(consume) == 1 && queue.active_approx() == 0, "Shutdown drain reclaims forwarding permits");

    struct Throws {
        explicit Throws(bool fail) { if (fail) throw std::runtime_error("fixture"); }
    };
    http::BoundedHandoffQueue<Throws> failing(1);
    bool construction_threw = false;
    try { (void)failing.try_emplace(true); } catch (const std::runtime_error&) { construction_threw = true; }
    check(construction_threw && failing.active_approx() == 0 && !failing.has_ready(),
          "Failed payload construction returns admission capacity");
    require(failing.try_emplace(false), "Queue accepts after construction unwinds");
    bool callback_threw = false;
    try { failing.try_drain_bounded(1, [](Throws&) { throw std::runtime_error("fixture"); }); }
    catch (const std::runtime_error&) { callback_threw = true; }
    check(callback_threw && failing.active_approx() == 0 && !failing.has_ready(),
          "Failed callback returns admission capacity");
    require(failing.try_emplace(false), "Queue accepts after callback unwinds");
    // The final queued entry is destroyed before the permit owner at scope exit.
}

void test_http_worker_queue() {
    using namespace std::chrono_literals;
    using http::work::Pool;
    static_assert(noexcept(std::declval<Pool&>().enqueue_inline([] {})));
    std::binary_semaphore running(0), resume(0), completed(0);
    std::vector<int> results;
    // A producer can be descheduled between reserving a slot and publishing
    // its task. A later publication can wake a consumer too early, while
    // that slot still blocks the dequeue cursor.
    {
        std::binary_semaphore reserved(0), publish(0), executing(0), finish(0);
        std::counting_semaphore<2> followers(0), resume_followers(0);
        struct PausedTask {
            std::binary_semaphore &reserved, &publish, &executing, &finish;
            bool first = true;
            PausedTask(std::binary_semaphore& a, std::binary_semaphore& b,
                       std::binary_semaphore& c, std::binary_semaphore& d) noexcept
                : reserved(a), publish(b), executing(c), finish(d) {}
            PausedTask(PausedTask&& src) noexcept
                : reserved(src.reserved), publish(src.publish), executing(src.executing), finish(src.finish), first(false) {
                if (src.first) {
                    reserved.release();
                    publish.acquire();
                }
            }
            void operator()() noexcept {
                executing.release();
                finish.acquire();
            }
        };
        Pool blocked(3);
        blocked.start(3);
        bool accepted = false;
        std::jthread producer([&] {
            accepted = blocked.enqueue_inline(PausedTask(reserved, publish, executing, finish));
        });
        const bool paused = reserved.try_acquire_for(2s);
        auto follow = [&] {
            followers.release();
            resume_followers.acquire();
        };
        const bool queued = paused && blocked.enqueue_inline(follow) && blocked.enqueue_inline(follow);
        const bool early = followers.try_acquire_for(40ms);
        publish.release();
        producer.join();
        const bool started = executing.try_acquire_for(2s);
        const bool concurrent = !early && followers.try_acquire_for(1s) && followers.try_acquire_for(1s);
        resume_followers.release(2);
        finish.release();
        blocked.close(true);
        blocked.join();
        check(paused && queued && accepted && started && concurrent,
              "Closing a publication gap wakes both followers before the first task unblocks");
    }

    Pool pool(3);
    auto block = [&] {
        running.release();
        (void)resume.try_acquire_for(5s);
    };
    check(!pool.enqueue_inline([] {}), "Reject work before startup");
    pool.start(1);
    check(pool.enqueue_inline(block) && running.try_acquire_for(2s), "Worker takes first item");
    for (int i = 0; i < 3; ++i) {
        check(pool.enqueue_inline([&, value = std::make_unique<int>(i)] { results.push_back(*value); }),
              "Queue move-only tasks while the worker is busy");
    }
    bool rejected = !pool.enqueue_inline([] {});
    const auto depth = pool.approx_depth();
    resume.release();
    pool.close(true);
    pool.join();
    check(rejected && depth == 3 && results == std::vector<int>{0, 1, 2} && pool.approx_depth() == 0,
          "Non-power-of-two capacity, FIFO order and graceful drain");
    check(!pool.enqueue_inline([] {}), "Closed worker queue rejects new work");

    pool.start(1);
    check(pool.enqueue_inline([] { throw std::runtime_error("worker callback"); }), "Queue throwing callback");
    for (unsigned i = 0; i < 128; ++i) {
        check(pool.enqueue_inline([&] { completed.release(); }) && completed.try_acquire_for(2s),
              "One publication wakes a waiting worker after restart and callback failure");
    }
    check(pool.enqueue_inline(block) && running.try_acquire_for(2s), "Occupy restarted worker");
    auto pin = std::make_shared<int>(42);
    std::weak_ptr<int> life = pin;
    check(pool.enqueue_inline([&, held = std::move(pin)] { results.push_back(*held); }),
          "Enqueue work for cancellation");
    pool.close(false);
    resume.release();
    pool.join();
    check(life.expired() && results.size() == 3, "Dropping queued work releases captures without running it");

    http::work::BulkPool bulk;
    std::array<std::stop_source, 7> stops;
    bulk.start(1);
    check(bulk.enqueue_inline(block, {}) && running.try_acquire_for(2s), "Occupy bulk worker");
    results.clear();
    for (int i = 0; i < 6; ++i)
        check(bulk.enqueue_inline([&, i] { results.push_back(i); }, stops[i].get_token()), "Fill export queue");
    check(!bulk.enqueue_inline([] {}, {}), "Bulk queue rejects excess work");
    stops[1].request_stop();
    stops[4].request_stop();
    check(!bulk.enqueue_inline([] {}, stops[1].get_token()), "Reject already cancelled export");
    check(bulk.enqueue_inline([&] { results.push_back(6); }, stops[6].get_token()) &&
          bulk.enqueue_inline([&] { completed.release(); }, {}), "Reclaim two cancelled entries");
    stops[3].request_stop();
    resume.release();
    check(completed.try_acquire_for(2s), "Finish accepted exports");
    bulk.close();
    bulk.join();
    check(results == std::vector<int>{0, 2, 5, 6}, "Compact the wrapped export ring in order and skip late cancellations");
}

void test_http_worker_races() {
    using namespace std::chrono_literals;
    constexpr std::size_t producers = 8, each = 4096;
    std::vector<std::atomic<unsigned>> seen(producers * each);
    std::atomic<bool> timeout{false};
    http::work::Pool pool(31);
    pool.start(4);
    {
        std::vector<std::jthread> senders;
        const auto deadline = std::chrono::steady_clock::now() + 10s;
        for (std::size_t p = 0; p < producers; ++p) {
            senders.emplace_back([&, p, deadline] {
                for (std::size_t i = 0; i < each; ++i) {
                    while (!pool.enqueue_inline([&, id = p * each + i] {
                        seen[id].fetch_add(1, std::memory_order_relaxed);
                    })) {
                        if (std::chrono::steady_clock::now() > deadline) {
                            timeout.store(true);
                            return;
                        }
                        std::this_thread::yield();
                    }
                }
            });
        }
    }
    pool.close(true);
    pool.join();
    check(!timeout.load() && std::ranges::all_of(seen, [](const auto& n) { return n.load() == 1; }),
          "Every accepted task runs exactly once across wraparound and multiple producers and consumers");

    for (unsigned round = 0; round < 8; ++round) {
        std::atomic<unsigned> accepted{0}, finished{0};
        std::latch ready(producers), start(1);
        std::vector<std::jthread> senders;
        pool.start(2);
        for (std::size_t i = 0; i < producers; ++i) {
            senders.emplace_back([&] {
                auto send = [&] {
                    if (pool.enqueue_inline([&] { finished.fetch_add(1); })) accepted.fetch_add(1);
                };
                send();
                ready.count_down();
                start.wait();
                for (int n = 0; n < 512; ++n) send();
            });
        }
        ready.wait();
        start.count_down();
        std::this_thread::yield();
        pool.close(true);
        senders.clear();
        pool.join();
        check(accepted.load() >= producers && accepted.load() == finished.load(),
              "Close fences every producer before the last worker exits");
    }
}

void test_instance_lease_deadline_latch() {
    using pg::lease_detail::check_current;
    using pg::lease_detail::kDead;
    using pg::lease_detail::kStopped;
    using pg::lease_detail::mark_dead;
    using pg::lease_detail::replace_observed_deadline;
    constexpr std::int64_t first = 100;
    constexpr std::int64_t renewed = 200;

    for (const auto terminal : {kDead, kStopped}) {
        std::atomic<std::int64_t> deadline{first};
        std::latch observed{1};
        std::latch resume{1};
        bool extended = false;
        std::jthread heartbeat([&] {
            auto before_probe = deadline.load(std::memory_order_acquire);
            observed.count_down();
            resume.wait();
            extended = replace_observed_deadline(deadline, before_probe, renewed);
        });
        observed.wait();
        if (terminal == kDead) {
            mark_dead(deadline);
        } else {
            deadline.store(kStopped, std::memory_order_release);
        }
        resume.count_down();
        heartbeat.join();
        check(!extended && deadline.load(std::memory_order_acquire) == terminal,
              "A completed heartbeat cannot revive a dead or stopped lease");
        mark_dead(deadline);
        check(deadline.load(std::memory_order_acquire) == terminal,
              "Repeating hard failure preserves the existing negative lease state");
    }

    std::atomic<std::int64_t> deadline{first};
    std::latch observed{1};
    std::latch resume{1};
    bool still_current = false;
    std::jthread expiry([&] {
        auto before_renewal = deadline.load(std::memory_order_acquire);
        observed.count_down();
        resume.wait();
        still_current = check_current(deadline, before_renewal, [] { return first; });
    });
    observed.wait();
    auto before_probe = deadline.load(std::memory_order_acquire);
    const bool extended = replace_observed_deadline(deadline, before_probe, renewed);
    resume.count_down();
    expiry.join();
    check(extended && still_current && deadline.load(std::memory_order_acquire) == renewed,
          "An expiry check using the old deadline does not invalidate a successful renewal");

    auto stale = first;
    int clock_reads = 0;
    const auto sample_clock = [&]() { return clock_reads++ == 0 ? first : renewed; };
    check(!check_current(deadline, stale, sample_clock) && clock_reads == 2 &&
          deadline.load(std::memory_order_acquire) == kDead,
          "An expiry check samples the clock again before latching an already expired renewal");

    std::atomic<std::int64_t> expired{first};
    auto before_expired_probe = first;
    check(!check_current(expired, before_expired_probe, [] { return first; }) &&
          expired.load(std::memory_order_acquire) == kDead,
          "An expired deadline is latched before a heartbeat probe");
}

void test_publication_reaper_lifetimes() {
    server::SiteCapabilities caps{};
    pg::InstanceLease lease(pg::PgConnectionConfig{});
    auto publisher = std::make_unique<server::Publications>(caps, lease);
    const auto test_thread = std::this_thread::get_id();
    std::promise<std::thread::id> reclaimed;
    auto reclaimed_future = reclaimed.get_future();
    auto disposable = std::shared_ptr<server::PublicSnapshot>(
        new server::PublicSnapshot, [&](auto* ptr) {
            delete ptr;
            reclaimed.set_value(std::this_thread::get_id());
        });

    publisher->store_snapshot(disposable);
    auto old = std::make_shared<server::PublicSnapshot>();
    old->generation = 41;
    const std::weak_ptr<const server::PublicSnapshot> old_weak = old;
    const auto old_address = reinterpret_cast<std::uintptr_t>(old.get());
    publisher->store_snapshot(old);
    check(publisher->is_current_media_owner(old_address, old_weak),
          "Current publication authorizes its media stream owner");
    disposable.reset();
    check(reclaimed_future.wait_for(std::chrono::seconds(2)) == std::future_status::ready &&
          reclaimed_future.get() != test_thread, "Live publisher reclaims displaced snapshots off the caller thread");

    auto live = std::make_shared<server::PublicSnapshot>();
    live->generation = old->generation;
    const std::weak_ptr<const server::PublicSnapshot> live_weak = live;
    const auto live_address = reinterpret_cast<std::uintptr_t>(live.get());
    publisher->store_snapshot(live);
    check(!old_weak.expired() && !publisher->is_current_media_owner(old_address, old_weak) &&
          publisher->is_current_media_owner(live_address, live_weak),
          "A same-generation refresh revokes the superseded media stream owner");
    check(!publisher->is_current_media_owner(live_address, old_weak) &&
          !publisher->is_current_media_owner(live_address, {}),
          "The current media address requires its matching nonempty owner");
    auto hot = std::make_shared<server::HotArticlesProjection>();
    hot->bound_snapshot = live;
    check(publisher->store_hot_if_current(hot), "Current hot ranking is accepted");

    auto superseded = std::make_shared<server::HotArticlesProjection>();
    superseded->generation = hot->generation;
    superseded->bound_snapshot = old;
    check(!publisher->store_hot_if_current(superseded) && publisher->current_hot().get() == hot.get(),
          "Old snapshot hot ranking cannot replace current ranking, even at the same generation number");
    std::weak_ptr<const server::HotArticlesProjection> hot_weak = hot;

    std::promise<void> stopped;
    auto stopped_future = stopped.get_future();
    std::jthread closer([pub = std::move(publisher), &stopped]() mutable {
        pub.reset();
        stopped.set_value();
    });
    const bool stopped_without_readers = stopped_future.wait_for(std::chrono::seconds(2)) == std::future_status::ready;
    if (stopped_without_readers) {
        check(old->generation == 41 && live->generation == 41 && hot.use_count() == 1,
              "Outstanding snapshot and projection owners remain valid after publisher destruction");
    }
    // Release before joining so this regression also reports failure on the old code.
    old.reset();
    live.reset();
    hot.reset();
    closer.join();
    check(stopped_without_readers && old_weak.expired() && live_weak.expired() && hot_weak.expired(),
          "Publisher exits before outside readers release snapshots, without leaking ownership");
    std::cout << "  [PASS] Publication reaper keeps live off-thread reclamation and bounded shutdown\n";
}

void test_publication_reaper_mixed_retirements() {
    server::SiteCapabilities caps{};
    pg::InstanceLease lease(pg::PgConnectionConfig{});
    server::Publications publisher(caps, lease);
    constexpr std::size_t count = 64;
    constexpr std::uint64_t even = 0x5555555555555555ULL;
    constexpr std::uint64_t all = ~std::uint64_t{0};
    const auto caller = std::this_thread::get_id();
    struct Reclaimed {
        std::atomic<std::uint64_t> mask{0};
        std::atomic<bool> on_caller{false};
    };
    auto reclaimed = std::make_shared<Reclaimed>();
    std::array<std::shared_ptr<const int>, count> pins;
    for (std::size_t i = 0; i < count; ++i) {
        pins[i] = std::shared_ptr<const int>(new int(static_cast<int>(i)),
            [reclaimed, caller, i](const int* ptr) {
                delete ptr;
                if (std::this_thread::get_id() == caller) {
                    reclaimed->on_caller.store(true, std::memory_order_relaxed);
                }
                reclaimed->mask.fetch_or(std::uint64_t{1} << i, std::memory_order_release);
            });
        publisher.retire_off_reactor(pins[i]);
    }
    auto wait_for = [&](std::uint64_t bits) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while ((reclaimed->mask.load(std::memory_order_acquire) & bits) != bits &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return reclaimed->mask.load(std::memory_order_acquire);
    };

    // Alternate sole owners and pinned objects, forcing holes between survivors.
    for (std::size_t i = 0; i < count; i += 2) pins[i].reset();
    check(wait_for(even) == even, "Publication reaper compacts sole owners without destroying pinned ones");
    for (std::size_t i = 1; i < count; i += 2) {
        check(*pins[i] == static_cast<int>(i), "Compacted pinned publication stays readable");
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    check(reclaimed->mask.load(std::memory_order_acquire) == even,
          "Repeated reaper polling preserves all retained pins");

    // Drain nearly the whole burst while one old owner remains pinned, including
    // the queue's optional storage contraction path.
    for (std::size_t i = 1; i + 1 < count; i += 2) pins[i].reset();
    constexpr auto without_last = all >> 1;
    check(wait_for(without_last) == without_last && *pins.back() == static_cast<int>(count - 1),
          "The final pin survives contraction after a retirement burst");
    pins.back().reset();
    check(wait_for(all) == all && !reclaimed->on_caller.load(std::memory_order_relaxed),
          "Released survivors are reclaimed exactly once off the caller thread");
}

void test_wait_free_striped_rcu() {
    struct TrackedGen {
        std::int64_t gen = 0;
        std::atomic<std::int64_t>* destroyed = nullptr;
        std::atomic<bool>* alive_flag = nullptr;
        TrackedGen(std::int64_t g, std::atomic<std::int64_t>* d, std::atomic<bool>* a) noexcept
            : gen(g), destroyed(d), alive_flag(a) {}
        TrackedGen(const TrackedGen&) = delete;
        TrackedGen& operator=(const TrackedGen&) = delete;
        ~TrackedGen() {
            if (alive_flag) alive_flag->store(false, std::memory_order_release);
            if (destroyed) destroyed->fetch_add(1, std::memory_order_relaxed);
        }
    };

    std::atomic<std::int64_t> destroyed{0};
    std::atomic<bool> gen1_alive{true};
    WaitFreeStripedRcu<TrackedGen> rcu;
    auto first = std::make_shared<TrackedGen>(1, &destroyed, &gen1_alive);
    const std::weak_ptr<const TrackedGen> first_owner = first;
    rcu.store(std::move(first));

    // Hold generation 1 until the writer and all four readers have made progress.
    std::atomic<bool> guard_pinned{false};
    std::atomic<bool> release_guard{false};
    std::atomic<bool> paused_saw_live{false};
    std::jthread paused_reader([&]() {
        auto g = rcu.read_guard();
        guard_pinned.store(true, std::memory_order_release);
        while (!release_guard.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        // Gen 1 MUST still be alive and readable while ReadGuard is held!
        paused_saw_live.store(g && g->gen == 1 && g.matches_owner(first_owner) && gen1_alive.load(std::memory_order_acquire),
                              std::memory_order_release);
    });
    while (!guard_pinned.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }

    std::atomic<bool> stop_readers{false};
    std::array<std::uint64_t, 4> reads{};
    std::atomic<bool> invalid_gen{false};
    std::latch started(4), sampled(4);
    std::vector<std::jthread> readers;
    for (std::size_t t = 0; t < reads.size(); ++t) {
        readers.emplace_back([&, t]() {
            std::int64_t last_seen = 0;
            std::uint64_t pairs = 0;
            bool reported = false;
            while (!stop_readers.load(std::memory_order_acquire)) {
                auto sp = rcu.load();
                auto rg = rcu.read_guard();
                if (!sp || !rg || sp->gen < 1 || sp->gen > 501 || rg->gen < sp->gen || rg->gen > 501 || sp->gen < last_seen) {
                    invalid_gen.store(true, std::memory_order_release);
                    break;
                }
                last_seen = rg->gen;
                if (++pairs == 1) started.count_down();
                if (!reported && pairs >= 128 && last_seen >= 251) {
                    sampled.count_down();
                    reported = true;
                }
            }
            reads[t] = pairs * 2;
        });
    }

    // Thread construction does not guarantee scheduling. Checkpoint all readers
    // before the first publication and halfway through, without serializing loads.
    auto await_readers = [&](std::latch& checkpoint) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!checkpoint.try_wait() && !invalid_gen.load(std::memory_order_acquire) &&
               std::chrono::steady_clock::now() < deadline) std::this_thread::yield();
        return checkpoint.try_wait();
    };
    const bool all_started = await_readers(started);
    bool all_sampled = false;
    for (std::int64_t g = 2; g <= 501; ++g) {
        rcu.store(std::make_shared<TrackedGen>(g, &destroyed, nullptr));
        if (g == 251) all_sampled = await_readers(sampled);
    }
    check(gen1_alive.load(std::memory_order_acquire),
          "WaitFreeStripedRcu: gen 1 MUST NOT be destroyed while paused ReadGuard is active");

    release_guard.store(true, std::memory_order_release);
    paused_reader.join();
    check(paused_saw_live.load(std::memory_order_acquire),
          "WaitFreeStripedRcu: paused reader observed intact gen 1 across 500 concurrent swaps");

    stop_readers.store(true, std::memory_order_release);
    readers.clear();
    check(!invalid_gen.load(std::memory_order_acquire),
          "WaitFreeStripedRcu: consecutive loads and guards see monotonic valid generations");
    check(all_started && all_sampled && std::ranges::all_of(reads, [](auto n) { return n >= 256; }),
          "WaitFreeStripedRcu: all four readers saw the intermediate publication and made at least 256 reads each");

    rcu.try_reclaim_retired([](std::shared_ptr<const TrackedGen>) noexcept {});
    rcu.reset_all([](std::shared_ptr<const TrackedGen>) noexcept {});
    check(destroyed.load() == 501 && !gen1_alive.load(std::memory_order_acquire),
          "WaitFreeStripedRcu: all 501 generations reclaimed with zero memory leaks");

    // Verify zero-refcount-bounce RcuBorrowPin: detach_pin() keeps object alive with 0 shared_ptr refcount bumps,
    // and upgrade_and_release() promotes to shared_ptr<const void> while immediately freeing the RCU slot.
    {
        std::atomic<std::int64_t> pin_destroyed{0};
        std::atomic<bool> pin_gen1_alive{true};
        WaitFreeStripedRcu<TrackedGen> pin_rcu;
        auto p1 = std::make_shared<TrackedGen>(1, &pin_destroyed, &pin_gen1_alive);
        const std::weak_ptr<const TrackedGen> p1_weak = p1;
        pin_rcu.store(std::move(p1));

        auto g = pin_rcu.read_guard();
        const TrackedGen* borrowed_ptr = g.get();
        check(p1_weak.use_count() == 1, "RcuBorrowPin: ReadGuard does not bump shared_ptr refcount");
        RcuBorrowPin pin = g.detach_pin();
        check(bool(pin) && p1_weak.use_count() == 1, "RcuBorrowPin: detach_pin keeps refcount untouched");

        for (std::int64_t gen = 2; gen <= 100; ++gen) {
            pin_rcu.store(std::make_shared<TrackedGen>(gen, &pin_destroyed, nullptr));
        }
        check(pin_gen1_alive.load(std::memory_order_acquire) && borrowed_ptr->gen == 1,
              "RcuBorrowPin: detached pin protects gen 1 across 99 live swaps");

        RcuBorrowPin moved_pin = std::move(pin);
        check(!bool(pin) && bool(moved_pin), "RcuBorrowPin: move transfers pin cleanly");
        auto owned = moved_pin.upgrade_and_release();
        check(!bool(moved_pin) && owned && owned.get() == borrowed_ptr,
              "RcuBorrowPin: upgrade_and_release returns owning shared_ptr and clears pin");

        // RCU slot for gen 1 must now be immediately quiescent and reclaimable!
        pin_rcu.try_reclaim_retired([](std::shared_ptr<const TrackedGen>) noexcept {});
        check(pin_gen1_alive.load(std::memory_order_acquire) && p1_weak.use_count() == 1,
              "RcuBorrowPin: upgraded shared_ptr keeps object alive after RCU slot reclaimed");
        owned.reset();
        check(!pin_gen1_alive.load(std::memory_order_acquire),
              "RcuBorrowPin: dropping upgraded shared_ptr destroys gen 1 cleanly");

        pin_rcu.reset_all([](std::shared_ptr<const TrackedGen>) noexcept {});
        check(pin_destroyed.load() == 100, "RcuBorrowPin: all 100 generations reclaimed cleanly");
    }

    // Six readers detach, release, and upgrade pins over 1000 published generations.
    {
        constexpr int kReaders = 6;
        constexpr std::int64_t kGenerations = 1000;
        std::atomic<std::int64_t> mt_destroyed{0};
        WaitFreeStripedRcu<TrackedGen> mt_rcu;
        mt_rcu.store(std::make_shared<TrackedGen>(1, &mt_destroyed, nullptr));
        std::latch first_pins{kReaders};
        std::latch checked_pins{kReaders};
        std::mutex publication_mutex;
        std::condition_variable_any publication_ready;
        bool first_replacement_published = false;
        std::atomic<std::uint64_t> pin_ops{0};
        std::vector<std::jthread> readers;
        readers.reserve(kReaders);
        for (int t = 0; t < kReaders; ++t) {
            readers.emplace_back([&, t](std::stop_token stop) {
                std::uint64_t iter = 0;
                while (!stop.stop_requested()) {
                    auto g = mt_rcu.read_guard();
                    const TrackedGen* p = g.get();
                    if (p) {
                        RcuBorrowPin pin = g.detach_pin();
                        const std::int64_t gen_before = p->gen;
                        if (iter == 0) {
                            if (gen_before != 1) std::abort();
                            first_pins.count_down();
                            // Keep the detached pin across publication, even when this reader starts late.
                            std::unique_lock lock(publication_mutex);
                            if (!publication_ready.wait(lock, stop, [&] { return first_replacement_published; })) return;
                        }
                        if (((iter + static_cast<std::uint64_t>(t)) & 3u) == 0u) {
                            auto owned = pin.upgrade_and_release();
                            if (!owned || static_cast<const TrackedGen*>(owned.get())->gen != gen_before) {
                                std::abort();
                            }
                        } else {
                            if (p->gen != gen_before) std::abort();
                            pin.release();
                        }
                        pin_ops.fetch_add(1, std::memory_order_relaxed);
                        if (iter == 0) checked_pins.count_down();
                    } else if (iter == 0) {
                        std::abort();
                    }
                    ++iter;
                }
            });
        }
        first_pins.wait();
        mt_rcu.store(std::make_shared<TrackedGen>(2, &mt_destroyed, nullptr));
        {
            std::lock_guard lock(publication_mutex);
            first_replacement_published = true;
        }
        publication_ready.notify_all();
        checked_pins.wait();
        for (std::int64_t gen = 3; gen <= kGenerations; ++gen) {
            mt_rcu.store(std::make_shared<TrackedGen>(gen, &mt_destroyed, nullptr));
        }
        for (auto& reader : readers) reader.request_stop();
        readers.clear();
        mt_rcu.try_reclaim_retired([](std::shared_ptr<const TrackedGen>) noexcept {});
        mt_rcu.reset_all([](std::shared_ptr<const TrackedGen>) noexcept {});
        const auto reclaimed_count = mt_destroyed.load();
        check(reclaimed_count == kGenerations,
              std::format("RcuBorrowPin stress reclaimed {} of {} generations", reclaimed_count, kGenerations));
        const auto operation_count = pin_ops.load();
        check(operation_count >= kReaders,
              std::format("RcuBorrowPin stress completed {} pin operations for {} readers", operation_count, kReaders));
    }

    std::cout << std::format(
        "  [PASS] Strictly Wait-Free Striped RCU (paused-reader safety across 500 swaps, {} concurrent reads, 501/501 reclaimed, RcuBorrowPin verified)\n",
        std::accumulate(reads.begin(), reads.end(), std::uint64_t{0}));
}

void test_mpsc_in_place_lifetimes() {
    struct Message {
        int id;
        int& live;
        Message(int id, int& live) : id(id), live(live) {
            if (id < 0) throw std::invalid_argument("recycled node");
            ++live;
        }
        Message(Message&&) = delete;
        Message(const Message&) = delete;
        ~Message() { --live; }
    };
    int live = 0;
    LockFreeMpscQueue<Message> q;
    q.emplace(1, live);
    q.emplace(2, live);
    bool unwound = false;
    try {
        q.try_drain([&](Message& outer) {
            check(outer.id == 1 && live == 2, "First payload stays in its node");
            check(q.drain([&](Message& next) {
                check(next.id == 2 && live == 2, "Nested drain keeps the caller's reference valid");
            }) == 1, "Nested drain sees the next message");
            q.emplace(3, live);
            q.emplace(4, live);
            check(outer.id == 1 && live == 3, "Recycling cannot reuse a callback's live storage");
            throw std::runtime_error("consumer unwind");
        });
    } catch (const std::runtime_error& e) {
        unwound = std::string_view(e.what()) == "consumer unwind";
    }
    check(unwound && live == 2, "Unwind destroys only the current payload");
    int expected = 3;
    check(q.try_drain([&](Message& m) { check(m.id == expected++, "Order survives callback unwind"); }) == 2 &&
          live == 0 && q.empty_approx(), "Queue drains without copying or moving messages");
    bool rejected = false;
    try { q.emplace(-1, live); } catch (const std::invalid_argument&) { rejected = true; }
    check(rejected && !q.has_ready() && live == 0, "An unsuccessful construction publishes no node");
    q.emplace(5, live);
    check(q.drain([](Message& m) { check(m.id == 5, "Queue is reusable after construction failure"); }) == 1 &&
          live == 0, "The final in-place payload is destroyed exactly once");
}

void test_lock_free_primitives_and_hot_paths() {
    // 1. LockFreeMpscQueue: 8 producers x 50,000 items = 400,000 concurrent FIFO handoffs + move-only destruction
    {
        struct Msg {
            std::uint32_t producer = 0;
            std::uint32_t seq = 0;
            std::unique_ptr<std::uint64_t> payload;
        };
        constexpr std::uint32_t kProducers = 8;
        constexpr std::uint32_t kPerProducer = 50000;
        LockFreeMpscQueue<Msg> q;
        std::atomic<std::uint32_t> done_producers{0};
        std::vector<std::jthread> producers;
        producers.reserve(kProducers);
        for (std::uint32_t p = 0; p < kProducers; ++p) {
            producers.emplace_back([&, p]() {
                for (std::uint32_t s = 0; s < kPerProducer; ++s) {
                    q.emplace(p, s, std::make_unique<std::uint64_t>((std::uint64_t{p} << 32) | s));
                }
                done_producers.fetch_add(1, std::memory_order_release);
            });
        }
        std::array<std::uint32_t, kProducers> next_expected{};
        std::uint64_t total_received = 0;
        while (total_received < static_cast<std::uint64_t>(kProducers) * kPerProducer) {
            std::size_t n = q.has_ready() ? q.try_drain([&](Msg& m) {
                check(m.producer < kProducers, "MPSC producer id in range");
                check(m.seq == next_expected[m.producer], "MPSC preserves per-producer strict FIFO order");
                check(m.payload && *m.payload == ((std::uint64_t{m.producer} << 32) | m.seq), "MPSC move-only payload intact");
                ++next_expected[m.producer];
                ++total_received;
            }) : 0;
            if (n == 0) std::this_thread::yield();
        }
        producers.clear();
        check(!q.has_ready() && q.empty_approx(), "MPSC queue empty after full drain");
        // Verify destructor safely destroys remaining move-only items
        std::atomic<int> destroyed{0};
        struct Tracked {
            std::atomic<int>* d = nullptr;
            Tracked(std::atomic<int>* p) : d(p) {}
            Tracked(Tracked&& o) noexcept : d(std::exchange(o.d, nullptr)) {}
            ~Tracked() { if (d) d->fetch_add(1, std::memory_order_relaxed); }
        };
        {
            LockFreeMpscQueue<Tracked> dq;
            for (int i = 0; i < 16; ++i) dq.emplace(&destroyed);
        }
        check(destroyed.load() == 16, "MPSC destructor cleanly destroys unread items");
    }

    // 2. Compact WaitFreeStripedRcu<T, 16, 16> concurrent swap & reclamation
    {
        struct Box {
            int gen = 0;
            std::atomic<int>* reclaimed = nullptr;
            Box(int g, std::atomic<int>* r) noexcept : gen(g), reclaimed(r) {}
            Box(const Box&) = delete;
            Box& operator=(const Box&) = delete;
            ~Box() { if (reclaimed) reclaimed->fetch_add(1, std::memory_order_relaxed); }
        };
        std::atomic<int> reclaimed{0};
        WaitFreeStripedRcu<Box, 16, 16> rcu;
        rcu.store(std::make_shared<Box>(0, &reclaimed));
        std::atomic<bool> stop{false};
        constexpr int kReaders = 6;
        constexpr int kWrites = 250;
        std::latch initial_guards{kReaders};
        std::vector<std::jthread> readers;
        for (int t = 0; t < kReaders; ++t) {
            readers.emplace_back([&]() {
                const auto initial = rcu.read_guard();
                check(initial && initial->gen == 0, "Compact RCU reader sees the initial generation");
                int last = 0;
                initial_guards.count_down();
                while (!stop.load(std::memory_order_acquire)) {
                    auto g = rcu.read_guard();
                    check(g && g->gen >= last, "Compact RCU monotonic visibility");
                    last = g->gen;
                }
                const auto final = rcu.read_guard();
                check(final && final->gen == kWrites && final->gen >= last,
                      "Compact RCU reader sees the final generation after swaps");
                check(initial->gen == 0, "Compact RCU initial guard remains valid across swaps");
            });
        }
        // Every reader holds generation zero through all 250 replacements.
        initial_guards.wait();
        for (int i = 1; i <= kWrites; ++i) {
            rcu.store(std::make_shared<Box>(i, &reclaimed));
        }
        stop.store(true, std::memory_order_release);
        readers.clear();
        rcu.reset_all([](std::shared_ptr<const Box>) noexcept {});
        const auto reclaimed_count = reclaimed.load();
        check(reclaimed_count == kWrites + 1,
              std::format("Compact RCU reclaimed {} of {} generations", reclaimed_count, kWrites + 1));
    }

    // 3. Lock-free SiteTrafficAggregator: 8 threads x 20,000 hits across static + dynamic regions
    {
        server::SiteTrafficAggregator agg;
        const std::size_t idx_us = agg.register_region("US");
        const std::size_t idx_jp = agg.register_region("JP");
        const std::size_t idx_cn = agg.register_region("CN");
        check(idx_us > 0 && idx_jp > 0 && idx_cn > 0 && idx_us != idx_jp && idx_jp != idx_cn,
              "SiteTrafficAggregator distinct region slots");
        check(agg.register_region("US") == idx_us, "SiteTrafficAggregator idempotent region registration");
        check(agg.register_region("unknown") == 0, "SiteTrafficAggregator reserves slot 0 for unknown");

        constexpr int kThreads = 8;
        constexpr int kIters = 5000;
        {
            std::vector<std::jthread> workers;
            for (int t = 0; t < kThreads; ++t) {
                workers.emplace_back([&]() {
                    for (int i = 0; i < kIters; ++i) {
                        agg.record_hit_indexed(0);
                        agg.record_hit_indexed(idx_us);
                        agg.record_hit("JP");
                        agg.record_hit("DE"); // dynamically claimed under concurrency
                    }
                });
            }
        }
        std::vector<std::string> days, regions;
        std::vector<std::int64_t> counts;
        const std::size_t n = agg.drain_pending(days, regions, counts);
        check(n == 4, "SiteTrafficAggregator drained 4 distinct regions");
        std::unordered_map<std::string, std::int64_t> by_reg;
        for (std::size_t i = 0; i < n; ++i) {
            check(days[i].size() == 10 && days[i][4] == '-' && days[i][7] == '-', "UTC ISO date formatted");
            by_reg[regions[i]] += counts[i];
        }
        const std::int64_t expected = static_cast<std::int64_t>(kThreads) * kIters;
        check(by_reg["unknown"] == expected && by_reg["US"] == expected &&
              by_reg["JP"] == expected && by_reg["DE"] == expected,
              "SiteTrafficAggregator zero lost hits under 8-thread concurrency");
        check(agg.drain_pending(days, regions, counts) == 0, "SiteTrafficAggregator empty after drain");
    }

    // 4. Wait-free FilteredListFrameCache concurrent readers + writers
    {
        using Cache = server::FilteredListFrameCache;
        Cache cache;
        std::vector<std::jthread> workers;
        for (int t = 0; t < 8; ++t) {
            workers.emplace_back([&, t]() {
                for (int i = 0; i < 2000; ++i) {
                    const int k = (i + t * 7) & 63;
                    std::string scope = "cat|" + std::to_string(k);
                    Cache::Key key{scope, static_cast<std::size_t>(k * 10), 20, k, std::nullopt};
                    auto f = cache.find(key);
                    if (f) {
                        check(f->size() == 1 && (*f)[0] == static_cast<std::uint8_t>(k), "FilteredListFrameCache exact hit value");
                    } else if (cache.observe_miss(key)) {
                        auto stored = cache.add(key, {static_cast<std::uint8_t>(k)});
                        check(stored && stored->size() == 1 && (*stored)[0] == static_cast<std::uint8_t>(k),
                              "FilteredListFrameCache admitted value matches");
                    }
                }
            });
        }
    }

    // 5. Lock-free GCRA Rate Limiter: strict burst + 429 enforcement & multi-IP isolation via HttpServer pipeline
    {
        http::Router router;
        router.add(http::Method::Get, "/api/v2/gcra-test", [](const http::Request&) {
            return http::Response::text("ok", 200);
        }, {http::RatePolicy::Query, false, false, true});
        http::RequestPipelineConfig cfg;
        cfg.query_rate_per_sec = 10; // burst = 10 tokens (11 allowed immediately: tat starts at now+e, allows up to +10*e)
        http::HttpServer srv(router, cfg);

        int allowed = 0;
        int limited = 0;
        for (int i = 0; i < 30; ++i) {
            http::Request r;
            r.method = http::Method::Get;
            r.path = "/api/v2/gcra-test";
            r.remote_ip = "203.0.113.10";
            auto resp = srv.dispatch_through_pipeline(r);
            if (resp.status == 200) ++allowed;
            else if (resp.status == 429) ++limited;
            else check(false, "unexpected status from GCRA test");
        }
        check(allowed >= 10 && allowed <= 12 && limited >= 18, "Lock-free GCRA enforces strict burst + 429");

        // Distinct IP must remain completely unthrottled (multi-IP isolation under 512 distinct IPs)
        for (int ip = 1; ip <= 512; ++ip) {
            http::Request r;
            r.method = http::Method::Get;
            r.path = "/api/v2/gcra-test";
            r.remote_ip = std::format("198.51.{}.{}", (ip >> 8) & 255, ip & 255);
            auto resp = srv.dispatch_through_pipeline(r);
            check(resp.status == 200, "Lock-free GCRA isolates distinct IPs cleanly");
        }

        // Concurrent multi-thread hammer on the same IP under lock-free GCRA
        std::atomic<int> conc_ok{0};
        std::atomic<int> conc_429{0};
        {
            std::vector<std::jthread> ths;
            for (int t = 0; t < 8; ++t) {
                ths.emplace_back([&]() {
                    for (int i = 0; i < 20; ++i) {
                        http::Request r;
                        r.method = http::Method::Get;
                        r.path = "/api/v2/gcra-test";
                        r.remote_ip = "203.0.113.99";
                        auto resp = srv.dispatch_through_pipeline(r);
                        if (resp.status == 200) conc_ok.fetch_add(1, std::memory_order_relaxed);
                        else if (resp.status == 429) conc_429.fetch_add(1, std::memory_order_relaxed);
                    }
                });
            }
        }
        check(conc_ok.load() + conc_429.load() == 160 && conc_ok.load() <= 14 && conc_429.load() >= 146,
              "Lock-free GCRA preserves tight concurrent burst bound across 8 threads");

        // Long, dot-prefixed route segments exercise reverse scans across
        // all word and SIMD boundaries; a word borrow must not become a slash.
        router.add(http::Method::Get, "/backscan/{tail}", [](const http::Request&) {
            return http::Response::text("ok", 200);
        }, {.nonblocking_fast_path = true});
        for (std::size_t len = 1; len <= 128; ++len) {
            auto tail = std::string(len, '.');
            if (len > 4) tail[len - 1] = 'x';
            const std::string path = "/backscan/" + tail;
            http::RouteParams params;
            const auto matched = router.match(http::Method::Get, path, params);
            check(matched.handler != nullptr && params.size() == 1 &&
                  params.name(0) == "tail" && params.value(0, path) == tail &&
                  router.is_nonblocking_fast_path(http::Method::Get, path),
                  "Router reverse scan preserves dot-prefixed segment and fast-path classification");
        }

        for (std::size_t n : {63uz,64uz,65uz,127uz,128uz,129uz,255uz,256uz,257uz,511uz,1024uz}) {
            std::string plain(n, 'a');
            check(http::url_decode(plain, false) == plain, "Long undecoded path parity");
            check(http::url_decode(plain, true) == plain, "Long ordinary query parity");
            check(http::html_escape(plain) == plain, "Long ordinary HTML parity");
            std::string mixed = plain;
            mixed.replace(n / 2, 1, "+");
            auto spaces = mixed;
            spaces[n / 2] = ' ';
            check(http::url_decode(mixed, true) == spaces && http::url_decode(mixed, false) == mixed,
                  "Long query plus policy parity");
            mixed = plain;
            mixed.replace(n / 2, 1, "%2F");
            auto slash = plain;
            slash[n / 2] = '/';
            check(http::url_decode(mixed) == slash, "Long percent escape parity");
            mixed = plain; mixed[n / 2] = '\0';
            check(!http::url_decode(mixed), "Long raw NUL rejected");
            check(http::html_escape(mixed) == mixed, "HTML preserves existing NUL semantics");
            mixed = plain; mixed[n / 2] = static_cast<char>(0xc0);
            check(!http::url_decode(mixed), "Long invalid UTF-8 rejected");
            mixed = plain; mixed.replace(n / 2, 1, "&<>\x22'");
            auto escaped = plain;
            escaped.replace(n / 2, 1, "&amp;&lt;&gt;&quot;&#39;");
            check(http::html_escape(mixed) == escaped, "Long HTML special characters escaped");
        }
        // Router HEAD fallback with multi-param percent-encoded SSO segments must not dangle after decoded_pool growth
        router.add(http::Method::Get, "/r/{a}/{b}/{c}/{d}", [](const http::Request&) {
            return http::Response::text("ok", 200);
        });
        http::RouteParams hparams;
        constexpr std::string_view encoded_path = "/r/aa%201/bb%202/cc%203/dd%204";
        auto hm = router.match(http::Method::Head, encoded_path, hparams);
        check(hm.handler != nullptr && hparams.size() == 4 &&
              hparams.name(0) == "a" && hparams.value(0, encoded_path) == "aa 1" &&
              hparams.name(1) == "b" && hparams.value(1, encoded_path) == "bb 2" &&
              hparams.name(2) == "c" && hparams.value(2, encoded_path) == "cc 3" &&
              hparams.name(3) == "d" && hparams.value(3, encoded_path) == "dd 4",
              "Router HEAD fallback preserves all percent-encoded SSO params across decoded_pool growth");
        http::Request moved;
        moved.path = "/blob/1536";
        http::Router blob_router;
        blob_router.add(http::Method::Get, "/blob/{size:int}", [](const http::Request&) {
            return http::Response::text("ok", 200);
        });
        (void)blob_router.match(http::Method::Get, moved.path, moved.route_params);
        http::Request after_move = std::move(moved);
        check(after_move.route_param("size") == "1536",
              "Route param path offsets survive Request SSO move");
        http::Request cookie_query;
        check(http::assign_request_target("/reuse-probe?name=secret", cookie_query),
              "Cookie/query move fixture parses the query target");
        http::parse_cookies("sid=prev", cookie_query.cookies);
        http::Request moved_fields = std::move(cookie_query);
        check(moved_fields.query_bounded("name", 32) == "secret" && moved_fields.cookie("sid") == "prev",
              "Query and cookie offsets survive Request SSO move");
    }

    // 5. PersistentCpuBatchPool: repeated batches, nested re-entrancy & worker exception propagation
    {
        for (int round = 0; round < 5; ++round) {
            std::array<std::uint64_t, 128> out{};
            sys::run_bounded_cpu_batch(out.size(), 4, [&](std::size_t idx) {
                if (idx == 0) {
                    // Nested re-entrant call must execute inline without deadlocking the pool
                    std::array<int, 32> nested{};
                    sys::run_bounded_cpu_batch(nested.size(), 4, [&](std::size_t j) { nested[j] = static_cast<int>(j * 3); });
                    out[idx] = static_cast<std::uint64_t>(nested[31]);
                } else {
                    out[idx] = static_cast<std::uint64_t>(idx * idx + static_cast<std::size_t>(round));
                }
            });
            check(out[0] == 93, "PersistentCpuBatchPool nested re-entrant call succeeds");
            for (std::size_t i = 1; i < out.size(); ++i) {
                check(out[i] == i * i + static_cast<std::size_t>(round), "PersistentCpuBatchPool exact parallel results");
            }
        }
        bool threw = false;
        try {
            sys::run_bounded_cpu_batch(128, 4, [](std::size_t idx) {
                if (idx == 77) throw std::runtime_error("worker-boom");
            });
        } catch (const std::runtime_error& e) {
            threw = std::string_view(e.what()) == "worker-boom";
        }
        check(threw, "PersistentCpuBatchPool propagates worker exceptions to caller");
    }

    // 6. FlatIntMap boundary keys (0, negative, INT32_MIN/MAX), growth/rehash, at() throw, and order-independent equality
    {
        FlatIntMap<std::int32_t, std::size_t> m1;
        FlatIntMap<std::int32_t, std::size_t> m2;
        check(m1.empty() && m1.find(0) == m1.end() && !m1.contains(42), "Empty FlatIntMap lookup");
        const std::array<std::int32_t, 5> specials = {
            0, -1, 1, std::numeric_limits<std::int32_t>::min(), std::numeric_limits<std::int32_t>::max(),
        };
        for (std::size_t i = 0; i < specials.size(); ++i) {
            auto [it, inserted] = m1.emplace(specials[i], i + 100);
            check(inserted && it->first == specials[i] && it->second == i + 100, "FlatIntMap inserts boundary int32 keys");
            auto [it2, dup] = m1.emplace(specials[i], 999);
            check(!dup && it2->second == i + 100, "FlatIntMap emplace preserves existing value on duplicate key");
        }
        for (std::int32_t k = 2; k <= 2048; ++k) m1[k] = static_cast<std::size_t>(k) * 7;
        for (std::int32_t k = 2048; k >= 2; --k) m2.emplace(k, static_cast<std::size_t>(k) * 7);
        for (std::size_t i = specials.size(); i > 0; --i) m2.emplace(specials[i - 1], (i - 1) + 100);
        check(m1.size() == 2052 && m1 == m2, "FlatIntMap order-independent equality after rehash");
        check(m1.at(std::numeric_limits<std::int32_t>::max()) == 104 &&
              m1.at(std::numeric_limits<std::int32_t>::min()) == 103 &&
              m1.at(0) == 100 && m1.at(2048) == 2048 * 7, "FlatIntMap exact lookup across 2052 keys");
        bool threw_oor = false;
        try { (void)m1.at(999999); } catch (const std::out_of_range&) { threw_oor = true; }
        check(threw_oor, "FlatIntMap::at throws std::out_of_range on missing key");
        m1.clear();
        check(m1.empty() && !m1.contains(0) && !m1.contains(2048), "FlatIntMap clear resets cleanly");
    }

    std::cout << "  [PASS] Lock-Free Primitives & Hot Paths (MPSC 400K FIFO, Compact RCU, Striped Traffic, Wait-Free List Cache, Atomic GCRA, PersistentCpuBatchPool, FlatIntMap)\n";
}

void test_long_http_headers_and_websocket_masks() {
    http::Router router;
    router.add(http::Method::Get, "/header-test", [](const http::Request&) {
        return http::Response::text("ok", 200);
    });
    http::WebSocketHandler ws;
    ws.authorize = [](const http::Request&, http::Response&) { return true; };
    ws.on_message = [](std::shared_ptr<http::WebSocketConnection> connection,
                       std::span<const std::uint8_t> data, bool is_binary) {
        if (is_binary) (void)connection->send_binary(data);
    };
    router.add_websocket("/mask-test", std::move(ws));
    http::RequestPipelineConfig config;
    http::HttpServer server(router, config);
    server.bind_and_start("127.0.0.1", 0, 1);
    const auto port = server.bound_port();
    const auto host = std::format("127.0.0.1:{}", port);
    auto read_header = [](sys::BlockingSocket& socket) {
        std::string response;
        while (!response.ends_with("\r\n\r\n") && response.size() < 4096) {
            std::array<std::uint8_t,1> byte{};
            socket.read_exact(byte);
            response.push_back(static_cast<char>(byte[0]));
        }
        return response;
    };
    auto header_request = [&](std::string_view name, std::string_view value) {
        auto socket = sys::BlockingSocket::connect_tcp("127.0.0.1", port);
        const auto request = std::format("GET /header-test HTTP/1.1\r\nHost: {}\r\n{}: {}\r\nConnection: close\r\n\r\n", host, name, value);
        socket.write_all(as_bytes(request));
        return read_header(socket);
    };
    for (std::size_t n : {63uz,64uz,65uz,127uz,128uz,129uz,255uz,256uz,257uz,1024uz}) {
        auto name = std::string(n,'x');
        auto field = std::string(n,'a');
        field[n/2] = '\t';
        field.back() = static_cast<char>(0x80);
        check(header_request(name,field).starts_with("HTTP/1.1 200"), "Long valid H1 token and field");
        auto bad_name = name; bad_name[n-1] = '@';
        check(header_request(bad_name,field).starts_with("HTTP/1.1 400"), "Long H1 invalid token rejected");
        auto bad_field = field; bad_field[n-1] = static_cast<char>(0x7f);
        check(header_request(name,bad_field).starts_with("HTTP/1.1 400"), "Long H1 invalid field rejected");
    }
    auto socket = sys::BlockingSocket::connect_tcp("127.0.0.1",port);
    const auto upgrade = std::format("GET /mask-test HTTP/1.1\r\nHost: {}\r\nConnection: Upgrade\r\nUpgrade: websocket\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n",host);
    socket.write_all(as_bytes(upgrade));
    require(read_header(socket).starts_with("HTTP/1.1 101"), "Loopback websocket handshake");
    for (const std::size_t len : {0uz,1uz,31uz,32uz,125uz,126uz,255uz,256uz,257uz,1024uz,8192uz,65536uz}) {
        std::vector<std::uint8_t> input(len);
        for (std::size_t i=0;i<len;++i) input[i]=static_cast<std::uint8_t>(i*37+len);
        std::vector<std::uint8_t> frame{0x82};
        if (len<=125) frame.push_back(static_cast<std::uint8_t>(0x80u|len));
        else if (len<=65535) {
            frame.push_back(0xfe); frame.push_back(static_cast<std::uint8_t>(len>>8)); frame.push_back(static_cast<std::uint8_t>(len));
        } else {
            frame.push_back(0xff);
            for (int shift=56;shift>=0;shift-=8) frame.push_back(static_cast<std::uint8_t>(static_cast<std::uint64_t>(len)>>shift));
        }
        constexpr std::array<std::uint8_t,4> mask{0xa7,0x01,0xf2,0x98};
        frame.insert(frame.end(),mask.begin(),mask.end());
        for (std::size_t i=0;i<len;++i)frame.push_back(input[i]^mask[i&3]);
        socket.write_all(frame);
        std::array<std::uint8_t,2> hdr{};
        socket.read_exact(hdr);
        require(hdr[0]==0x82 && (hdr[1]&0x80u)==0, "Echo unmasked binary frame");
        std::size_t size=hdr[1];
        if(size==126){std::array<std::uint8_t,2> ext{};socket.read_exact(ext);size=read_u16_be(ext.data());}
        else if(size==127){std::array<std::uint8_t,8> ext{};socket.read_exact(ext);size=static_cast<std::size_t>(read_u64_be(ext.data()));}
        require(size==len,"Echo frame length preserved");
        std::vector<std::uint8_t> echoed(size);
        if (size) socket.read_exact(echoed);
        check(echoed==input,"WebSocket masked payload parity");
    }
    socket.close();
    server.stop();
}

const fsus::test::Registrar reg_long_http_ws{"concurrency","long_http_headers_and_websocket_masks",fsus::test::Tier::Fast,test_long_http_headers_and_websocket_masks};
const fsus::test::Registrar reg_locality_probes{"concurrency", "reactor_locality_probes", fsus::test::Tier::Fast, test_reactor_locality_probes};
const fsus::test::Registrar reg_h3_admission_bounds{"concurrency", "h3_admission_and_forwarding_bounds", fsus::test::Tier::Fast, test_h3_admission_and_forwarding_bounds};
const fsus::test::Registrar reg_poller_wake{"concurrency", "event_poller_wake", fsus::test::Tier::Fast, test_event_poller_wake};
const fsus::test::Registrar reg_mpsc_in_place{"concurrency", "mpsc_in_place_lifetimes", fsus::test::Tier::Fast, test_mpsc_in_place_lifetimes};
const fsus::test::Registrar reg_http_queue{"concurrency", "http_worker_queue", fsus::test::Tier::Fast, test_http_worker_queue};
const fsus::test::Registrar reg_http_races{"concurrency", "http_worker_races", fsus::test::Tier::Fast, test_http_worker_races};
const fsus::test::Registrar reg_lease_latch{"concurrency", "instance_lease_deadline_latch",
                                         fsus::test::Tier::Fast, test_instance_lease_deadline_latch};
const fsus::test::Registrar reg_reaper{"concurrency", "publication_reaper_lifetimes", fsus::test::Tier::Fast, test_publication_reaper_lifetimes};
const fsus::test::Registrar reg_reaper_mixed{"concurrency", "publication_reaper_mixed_retirements",
                                             fsus::test::Tier::Fast, test_publication_reaper_mixed_retirements};
const fsus::test::Registrar reg_rcu{"concurrency", "wait_free_striped_rcu", fsus::test::Tier::Fast, test_wait_free_striped_rcu};
const fsus::test::Registrar reg_lockfree{"concurrency", "lock_free_primitives", fsus::test::Tier::Fast, test_lock_free_primitives_and_hot_paths};

} // namespace
