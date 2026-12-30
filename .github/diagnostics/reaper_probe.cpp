import std;
import fsus.server.context;
import fsus.pg;

namespace {
std::atomic<bool> counting{false};
std::atomic<std::size_t> allocs{0};
std::atomic<std::size_t> bytes{0};
}
void* operator new(std::size_t n) {
    if (auto p = std::malloc(n ? n : 1)) {
        if (counting.load(std::memory_order_relaxed)) {
            allocs.fetch_add(1, std::memory_order_relaxed);
            bytes.fetch_add(n, std::memory_order_relaxed);
        }
        return p;
    }
    throw std::bad_alloc();
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
int main(int argc, char** argv) {
    if (argc != 2) return 1;
    const auto count = std::strtoull(argv[1], nullptr, 10);
    fsus::server::SiteCapabilities caps{};
    fsus::pg::InstanceLease lease(fsus::pg::PgConnectionConfig{});
    std::atomic<std::size_t> destroyed{0};
    fsus::server::Publications publication(caps, lease);
    std::vector<std::shared_ptr<const void>> pins;
    pins.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        pins.emplace_back(new std::size_t(i), [&](const void* ptr) {
            delete static_cast<const std::size_t*>(ptr);
            destroyed.fetch_add(1, std::memory_order_relaxed);
        });
        publication.retire_off_reactor(pins.back());
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    const auto begin = std::clock();
    counting.store(true, std::memory_order_release);
    std::this_thread::sleep_for(std::chrono::seconds(2));
    counting.store(false, std::memory_order_release);
    const auto end = std::clock();
    const auto a = allocs.load();
    const auto b = bytes.load();
    if (destroyed.load() != 0) return 2;
    pins.clear();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (destroyed.load() != count && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (destroyed.load() != count) return 3;
    std::cout << count << ',' << a << ',' << b << ',' << (end - begin) << '\n';
}
