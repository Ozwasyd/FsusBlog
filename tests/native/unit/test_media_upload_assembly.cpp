import std;
import fsus.types;
import fsus.crypto;
import fsus.image;
import fsus.test;

using namespace fsus;
using fsus::test::check;
using fsus::test::require;

namespace {

struct AllocStats {
    std::size_t allocations = 0;
    std::size_t deallocations = 0;
    std::size_t live_bytes = 0;
    std::size_t peak_live_bytes = 0;
};

template <class T>
struct CountingAllocator {
    using value_type = T;
    AllocStats* stats = nullptr;

    constexpr CountingAllocator() noexcept = default;
    explicit constexpr CountingAllocator(AllocStats* s) noexcept : stats(s) {}
    template <class U>
    constexpr CountingAllocator(const CountingAllocator<U>& other) noexcept : stats(other.stats) {}

    [[nodiscard]] T* allocate(std::size_t n) {
        if (stats) {
            ++stats->allocations;
            stats->live_bytes += n * sizeof(T);
            if (stats->live_bytes > stats->peak_live_bytes) stats->peak_live_bytes = stats->live_bytes;
        }
        return std::allocator<T>{}.allocate(n);
    }

    void deallocate(T* p, std::size_t n) noexcept {
        if (stats) {
            ++stats->deallocations;
            stats->live_bytes -= n * sizeof(T);
        }
        std::allocator<T>{}.deallocate(p, n);
    }

    template <class U>
    bool operator==(const CountingAllocator<U>& other) const noexcept {
        return stats == other.stats;
    }
};

void test_single_buffer_8mib_assembly_and_reuse() {
    constexpr std::size_t kPartSize = 512 * 1024;
    constexpr std::size_t kParts = 16;
    constexpr std::size_t kTotalSize = kPartSize * kParts; // 8 MiB

    // Compute reference SHA-384 without retaining all parts simultaneously
    crypto::Sha384 ref_hasher;
    std::vector<std::uint8_t> reusable_row(kPartSize);

    AllocStats stats{};
    image::BasicResumableUploadAssembler<CountingAllocator<std::uint8_t>> assembler{
        image::MaxImageBytes, CountingAllocator<std::uint8_t>{&stats}};

    require(assembler.begin(static_cast<std::int64_t>(kTotalSize)), "8 MiB manifest accepted");
    const std::uint8_t* const initial_ptr = assembler.bytes().data();
    const std::size_t initial_cap = assembler.bytes().capacity();

    for (std::size_t p = 0; p < kParts; ++p) {
        for (std::size_t i = 0; i < kPartSize; ++i) {
            reusable_row[i] = static_cast<std::uint8_t>((p * 37u + i * 13u + (i >> 8)) & 0xFFu);
        }
        ref_hasher.update(reusable_row);
        require(assembler.append_part(static_cast<std::int32_t>(p), reusable_row),
                "Ordered 512 KiB part appended in place");
        // Immediately poison the reused row buffer to prove no borrowed span is retained.
        std::fill(reusable_row.begin(), reusable_row.end(), std::uint8_t{0xA5});
    }

    const auto expected_digest = ref_hasher.finalize();
    const auto actual_digest = crypto::Sha384::hash(assembler.bytes());

    check(stats.allocations == 1, "Assembling 16 x 512 KiB rows performs exactly 1 payload allocation");
    check(stats.peak_live_bytes == kTotalSize, "Peak live payload bytes equals 8 MiB (no duplicate part vector)");
    check(assembler.bytes_copied() == kTotalSize, "Bytes copied equals exactly 8 MiB (single copy)");
    check(assembler.bytes().data() == initial_ptr, "Buffer pointer never moved / reallocated");
    check(assembler.bytes().capacity() == initial_cap && initial_cap == kTotalSize, "Exact bounded capacity");
    check(assembler.bytes().size() == kTotalSize, "Final assembled length matches declared size");
    check(crypto::fixed_time_equals(actual_digest, expected_digest), "Assembled payload is byte-identical");

    // Verify cold-statement PostgreSQL hex bytea path also achieves 1 allocation and exact output
    AllocStats hex_stats{};
    image::BasicResumableUploadAssembler<CountingAllocator<std::uint8_t>> hex_assembler{
        image::MaxImageBytes, CountingAllocator<std::uint8_t>{&hex_stats}};
    require(hex_assembler.begin(static_cast<std::int64_t>(kTotalSize)), "Hex bytea manifest accepted");
    std::string reusable_hex;
    reusable_hex.reserve(2 + kPartSize * 2);
    for (std::size_t p = 0; p < kParts; ++p) {
        for (std::size_t i = 0; i < kPartSize; ++i) {
            reusable_row[i] = static_cast<std::uint8_t>((p * 37u + i * 13u + (i >> 8)) & 0xFFu);
        }
        reusable_hex = "\\x";
        reusable_hex += to_lower_hex(reusable_row);
        const auto res = hex_assembler.append_pg_bytea_hex_part(static_cast<std::int32_t>(p), reusable_hex);
        require(res.has_value() && *res, "Hex bytea part decoded directly into bounded buffer");
        std::fill(reusable_hex.begin(), reusable_hex.end(), '0');
    }
    check(hex_stats.allocations == 1 && hex_stats.peak_live_bytes == kTotalSize,
          "Cold PostgreSQL hex bytea path also uses 1 allocation and 8 MiB peak");
    check(crypto::fixed_time_equals(crypto::Sha384::hash(hex_assembler.bytes()), expected_digest),
          "Hex bytea assembled payload is byte-identical");
}

void test_short_final_part_and_error_guards() {
    // 1. Short final part (2 x 64 KiB + 137 B)
    {
        AllocStats stats{};
        image::BasicResumableUploadAssembler<CountingAllocator<std::uint8_t>> a{
            image::MaxImageBytes, CountingAllocator<std::uint8_t>{&stats}};
        constexpr std::size_t kFull = 65536;
        constexpr std::size_t kShort = 137;
        constexpr std::size_t kTotal = 2 * kFull + kShort;
        require(a.begin(static_cast<std::int64_t>(kTotal)), "Short final part manifest accepted");
        std::vector<std::uint8_t> full_chunk(kFull, std::uint8_t{0x3C});
        std::vector<std::uint8_t> tail_chunk(kShort, std::uint8_t{0x7E});
        require(a.append_part(0, full_chunk) && a.append_part(1, full_chunk) && a.append_part(2, tail_chunk),
                "Full parts + short final part assemble cleanly");
        check(stats.allocations == 1 && stats.peak_live_bytes == kTotal && a.bytes().size() == kTotal,
              "Short final part uses single exact-sized allocation");
        check(a.bytes().back() == 0x7E && a.bytes()[2 * kFull - 1] == 0x3C, "Short final part boundary bytes exact");
    }

    // 2. Declared size validation BEFORE reserving (0 allocations on invalid length)
    for (const std::int64_t bad_len : {std::int64_t{0}, std::int64_t{-5}, static_cast<std::int64_t>(image::MaxImageBytes) + 1}) {
        AllocStats stats{};
        image::BasicResumableUploadAssembler<CountingAllocator<std::uint8_t>> a{
            image::MaxImageBytes, CountingAllocator<std::uint8_t>{&stats}};
        check(!a.begin(bad_len) && a.failure() == image::UploadAssemblyFailure::InvalidManifestLength,
              "Invalid manifest length rejected before reserving");
        check(stats.allocations == 0 && stats.peak_live_bytes == 0 && !a.accepting(),
              "Rejected manifest performs zero allocations");
    }

    // 3. Uninitialized assembler (missing / already-complete manifest) ignores part rows with zero allocations
    {
        AllocStats stats{};
        image::BasicResumableUploadAssembler<CountingAllocator<std::uint8_t>> a{
            image::MaxImageBytes, CountingAllocator<std::uint8_t>{&stats}};
        const std::array<std::uint8_t, 16> chunk{};
        check(!a.accepting() && !a.append_part(0, chunk) && stats.allocations == 0,
              "Uninitialized assembler ignores rows without allocating");
    }

    // 4. Gaps (missing part 0, skipped middle part, duplicate part) -> MissingPart
    {
        AllocStats stats{};
        image::BasicResumableUploadAssembler<CountingAllocator<std::uint8_t>> a{
            image::MaxImageBytes, CountingAllocator<std::uint8_t>{&stats}};
        require(a.begin(64), "Gap test begin");
        const std::array<std::uint8_t, 16> chunk{};
        check(a.append_part(0, chunk), "Part 0 accepted");
        check(!a.append_part(2, chunk) && a.failure() == image::UploadAssemblyFailure::MissingPart && !a.accepting(),
              "Skipped part 1 rejected as MissingPart before appending");
        check(a.bytes().size() == 16 && stats.allocations == 1, "No bytes appended on gap");
        check(!a.append_part(3, chunk) && a.bytes().size() == 16, "Subsequent parts ignored after gap");
    }
    {
        image::ResumableUploadAssembler a;
        require(a.begin(64), "Non-zero start begin");
        const std::array<std::uint8_t, 16> chunk{};
        check(!a.append_part(1, chunk) && a.failure() == image::UploadAssemblyFailure::MissingPart,
              "Starting at part 1 rejected as MissingPart");
    }

    // 5. Overrun validated BEFORE appending; buffer NEVER grows past declared size
    {
        AllocStats stats{};
        image::BasicResumableUploadAssembler<CountingAllocator<std::uint8_t>> a{
            image::MaxImageBytes, CountingAllocator<std::uint8_t>{&stats}};
        require(a.begin(32), "Overrun test begin");
        const std::array<std::uint8_t, 24> p0{};
        const std::array<std::uint8_t, 16> p1{}; // 24 + 16 = 40 > 32
        check(a.append_part(0, p0), "First 24 B fits");
        check(!a.append_part(1, p1) && a.failure() == image::UploadAssemblyFailure::SizeOverrun && !a.accepting(),
              "Overrunning part rejected before appending");
        check(a.bytes().size() == 24 && a.bytes().capacity() == 32 && stats.allocations == 1 && stats.peak_live_bytes == 32,
              "Buffer never grew past declared 32 B size");
    }

    // 6. Underrun (incomplete bytes)
    {
        image::ResumableUploadAssembler a;
        require(a.begin(100), "Underrun test begin");
        const std::array<std::uint8_t, 40> p0{};
        check(a.append_part(0, p0) && a.failure() == image::UploadAssemblyFailure::None && a.bytes().size() == 40 &&
                  a.bytes().size() != a.expected_length(),
              "Underrun detected via final assembled length check");
    }
}

const fsus::test::Registrar reg_upload_8mib{
    "media", "upload_single_buffer_8mib", fsus::test::Tier::Fast, test_single_buffer_8mib_assembly_and_reuse};
const fsus::test::Registrar reg_upload_guards{
    "media", "upload_assembly_error_guards", fsus::test::Tier::Fast, test_short_final_part_and_error_guards};

} // namespace
