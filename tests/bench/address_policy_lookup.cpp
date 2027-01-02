// Compile this driver against each worktree's no-LTO fsus.types module.
// Define FSUS_BASELINE_POLICY only for a revision predating IpPolicyTable.
// The timed loop takes numeric socket addresses. Parsing and publication are
// outside the measurement. Every batch must contain exactly 50% hits.
import std;
import fsus.types;

int main(int argc, char** argv) {
    using namespace fsus;
    using namespace std::chrono;
    constexpr unsigned count = 32768;
    const bool v6 = argc > 1 && std::string_view(argv[1]) == "v6";
    const int seconds_per_run = argc > 2 ? std::stoi(argv[2]) : 60;
    if (seconds_per_run < 1 || seconds_per_run > 3600) return 2;
#ifdef FSUS_BASELINE_POLICY
    if (v6) return 2;
    IpCidrTable table;
#else
    IpPolicyTable table;
#endif
    for (unsigned i = 0; i < count; ++i) {
        auto prefix = v6 ? std::format("2001:db8:{:x}::/48", i * 2)
                         : std::format("10.{}.{}.0/24", i / 128, (i % 128) * 2);
#ifdef FSUS_BASELINE_POLICY
        if (!table.add_cidr_v4(prefix)) return 1;
#else
        table.add(PolicyPrefix::parse(prefix).value());
#endif
    }
    table.finalize();
    if (table.interval_count() != count) return 1;

    unsigned x = 42;
    std::uint64_t hits = 0, total = 0;
    const auto start = steady_clock::now();
    do {
        for (unsigned j = 0; j < 262144; ++j) {
            x = x * 1664525u + 1013904223u;
            auto v4 = 0x0a000000u | (x & 0xffffffu);
#ifdef FSUS_BASELINE_POLICY
            hits += table.contains_v4(v4);
#else
            auto ip = v6 ? PolicyAddress{{0x20010db800000000ULL | (std::uint64_t((x >> 8) & 65535) << 16), x}, false}
                         : PolicyAddress::ipv4(v4);
            hits += table.contains(ip, 1000);
#endif
        }
        total += 262144;
    } while (steady_clock::now() - start < seconds(seconds_per_run));
    const double elapsed = duration<double>(steady_clock::now() - start).count();
    std::cout << total << " lookups, " << hits << " hits, " << elapsed << " seconds, "
              << total / elapsed / 1e6 << " M/s\n";
    return 2 * hits == total ? 0 : 1;
}
