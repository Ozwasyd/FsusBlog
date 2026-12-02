import std;
import fsus.types;
import fsus.crypto;
import fsus.v1_crypto;
import fsus.zip;
import fsus.aeds;
import fsus.contracts;
import fsus.http;
import fsus.markdown;
import fsus.test.http;

using namespace fsus;

namespace {

void run_markdown_microbenchmarks() {
    std::string prose;
    std::string mixed;
    for (int i = 0; i < 64; ++i) {
        prose += "The design describes background processing and indexing. After a publication the reactor can "
                 "continue receiving requests while the worker prepares the read snapshot. Readers can navigate immediately.\n";
        mixed += "## Publication title with *an emphasis*\n\n"
                 "- A `worker runs` and [reads a snapshot](/read/route) before the change is fetched.\n"
                 "> **Important**: there is a ~~deprecated~~ value and an ![image](/image).\n"
                 "~~~cpp\nif (value > 0) { run(); }\n~~~\n\n";
    }
    constexpr int iterations = 12000;
    for (const auto& [label, input] : std::array{
             std::pair{"prose", std::string_view(prose)},
             std::pair{"mixed", std::string_view(mixed)},
         }) {
        volatile std::size_t sink = 0;
        const auto start = monotonic_ns();
        for (int i = 0; i < iterations; ++i) {
            const auto extracted = markdown::extract_for_search(input);
            sink = sink + extracted.body_text.size();
        }
        const double micros = static_cast<double>(monotonic_ns() - start) / (iterations * 1000.0);
        std::cout << std::format("  Markdown search ({:5s})    : {:8.2f} us/op\n", label, micros);
    }
}

void run_microbenchmarks() {
    std::cout << "\n--- FsusBlogV3 Low-Level Native Microbenchmarks ---\n";

    // 1. SHA-256 throughput (1 MiB x 16 = 16 MiB)
    std::vector<std::uint8_t> buf(1024 * 1024, 0x5Au);
    auto t0 = monotonic_ns();
    volatile std::uint8_t sink = 0;
    for (int i = 0; i < 16; ++i) {
        buf[0] = static_cast<std::uint8_t>(i);
        sink = static_cast<std::uint8_t>(sink ^ crypto::Sha256::hash(buf)[0]);
    }
    double sha_s = static_cast<double>(monotonic_ns() - t0) / 1e9;
    std::cout << std::format("  SHA-256 (HW/SW)             : {:8.1f} MB/s\n", 16.0 / sha_s);

    // Sign & verify distinct receipt-sized messages (includes RFC 6979 nonce generation).
    std::array<std::uint8_t, 32> signing_scalar;
    signing_scalar.fill(0x5a);
    const auto p256_kp = crypto::p256_load_pkcs8(signing_scalar).value();
    std::array<std::uint8_t, 384> receipt{};
    constexpr int sign_count = 64;
    std::array<std::uint8_t, 64> last_sig{};
    t0 = monotonic_ns();
    for (int i = 0; i < sign_count; ++i) {
        receipt[0] = static_cast<std::uint8_t>(i);
        last_sig = crypto::p256_sign_p1363(signing_scalar, receipt);
        sink = static_cast<std::uint8_t>(sink ^ last_sig[0]);
    }
    const double sign_ms = static_cast<double>(monotonic_ns() - t0) / (1e6 * sign_count);
    std::cout << std::format("  P-256 RFC 6979 sign (384 B) : {:8.3f} ms/op\n", sign_ms);

    t0 = monotonic_ns();
    for (int i = 0; i < sign_count; ++i) {
        const bool ok = crypto::p256_verify_p1363(p256_kp.uncompressed_public, receipt, last_sig);
        sink = static_cast<std::uint8_t>(sink ^ static_cast<std::uint8_t>(ok));
    }
    const double p256_vfy_ms = static_cast<double>(monotonic_ns() - t0) / (1e6 * sign_count);
    std::cout << std::format("  P-256 ECDSA verify (384 B)  : {:8.3f} ms/op\n", p256_vfy_ms);

    std::array<std::uint8_t, 32> ed_seed{};
    ed_seed.fill(0x3c);
    const auto ed_pub = crypto::ed25519_public_from_seed(ed_seed);
    std::array<std::uint8_t, 64> last_ed_sig{};
    t0 = monotonic_ns();
    for (int i = 0; i < sign_count; ++i) {
        receipt[0] = static_cast<std::uint8_t>(i);
        last_ed_sig = crypto::ed25519_sign(ed_seed, receipt);
        sink = static_cast<std::uint8_t>(sink ^ last_ed_sig[0]);
    }
    const double ed_sign_ms = static_cast<double>(monotonic_ns() - t0) / (1e6 * sign_count);
    std::cout << std::format("  Ed25519 sign (384 B)        : {:8.3f} ms/op\n", ed_sign_ms);

    t0 = monotonic_ns();
    for (int i = 0; i < sign_count; ++i) {
        const bool ok = crypto::ed25519_verify(ed_pub, receipt, last_ed_sig);
        sink = static_cast<std::uint8_t>(sink ^ static_cast<std::uint8_t>(ok));
    }
    const double ed_vfy_ms = static_cast<double>(monotonic_ns() - t0) / (1e6 * sign_count);
    std::cout << std::format("  Ed25519 verify (384 B)      : {:8.3f} ms/op\n", ed_vfy_ms);

    std::array<std::uint8_t, 64> rsa_bytes;
    rsa_bytes.fill(0xdb);
    const auto rsa_modulus = v1_crypto::BigUint::from_be_bytes(rsa_bytes);
    rsa_bytes.fill(0xa5);
    const auto rsa_exponent = v1_crypto::BigUint::from_be_bytes(rsa_bytes);
    constexpr int rsa_power_count = 8;
    t0 = monotonic_ns();
    for (int i = 0; i < rsa_power_count; ++i) {
        const auto result = v1_crypto::BigUint::mod_pow(v1_crypto::BigUint(3 + i), rsa_exponent, rsa_modulus);
        sink = static_cast<std::uint8_t>(sink ^ result.get_bit(i));
    }
    const double rsa_power_ms = static_cast<double>(monotonic_ns() - t0) / (1e6 * rsa_power_count);
    std::cout << std::format("  V1 RSA mod_pow (512-bit) : {:8.2f} ms/op\n", rsa_power_ms);

    // 2. AES-256-GCM throughput (1 MiB x 8 = 8 MiB)
    std::array<std::uint8_t, 32> key{};
    std::array<std::uint8_t, 12> nonce{};
    std::array<std::uint8_t, 16> tag{};
    t0 = monotonic_ns();
    for (int i = 0; i < 8; ++i) {
        nonce[0] = static_cast<std::uint8_t>(i);
        auto ct = crypto::aes256_gcm_seal(key, nonce, buf, {}, tag);
        sink = static_cast<std::uint8_t>(sink ^ ct[0] ^ tag[0]);
    }
    double aes_s = static_cast<double>(monotonic_ns() - t0) / 1e9;
    std::cout << std::format("  AES-256-GCM (HW/SW)         : {:8.1f} MB/s\n", 8.0 / aes_s);

    // 3. CRC-32 throughput (1 MiB x 64 = 64 MiB; mutate input byte + volatile sink to prevent ThinLTO LICM/DCE!)
    t0 = monotonic_ns();
    volatile std::uint32_t crc_sink = 0;
    for (int i = 0; i < 64; ++i) {
        buf[0] = static_cast<std::uint8_t>(i);
        crc_sink = crc_sink ^ zip::crc32(buf);
    }
    double crc_s = static_cast<double>(monotonic_ns() - t0) / 1e9;
    std::cout << std::format("  CRC-32 (HW/Slice-8)         : {:8.1f} MB/s\n", 64.0 / crc_s);

    // 3b. DEFLATE level-1 throughput (16 KiB text x 256 = 4 MiB)
    std::string def_sample;
    def_sample.reserve(16384);
    while (def_sample.size() < 16384) {
        def_sample += "<h2>FsusBlogV3 Machine-Code Performance</h2><p>Pure C++23 named module reactor with zero external dependencies.</p>\n";
    }
    def_sample.resize(16384);
    t0 = monotonic_ns();
    for (int i = 0; i < 256; ++i) {
        def_sample[0] = static_cast<char>('A' + (i & 15));
        auto gz = zip::gzip_compress(as_bytes(def_sample), 1);
        sink = static_cast<std::uint8_t>(sink ^ gz.back());
    }
    double gz_s = static_cast<double>(monotonic_ns() - t0) / 1e9;
    std::cout << std::format("  Gzip Level-1 (16 KiB)       : {:8.1f} MB/s\n", 4.0 / gz_s);

    // 4. CRC-16/MODBUS latency across frame sizes (16 MiB per size).
    for (const std::size_t size : {64u, 256u, 4096u, 65536u, 1048576u}) {
        const auto payload = std::span<const std::uint8_t>(buf).first(size);
        const auto iterations = 16 * 1024 * 1024 / size;
        t0 = monotonic_ns();
        for (std::size_t i = 0; i < iterations; ++i) {
            buf[0] = static_cast<std::uint8_t>(i);
            crc_sink = crc_sink ^ wire::Aeds::crc16(payload);
        }
        const auto ns = static_cast<double>(monotonic_ns() - t0) / static_cast<double>(iterations);
        std::cout << std::format("  AEDS CRC-16 ({:7} B)     : {:8.1f} ns/op\n", size, ns);
    }

    // 4b. In-place AEDS encode_record latency (100,000 ops)
    wire::Draft draft{42, 7, "FsusBlogV3 Benchmark", "Short payload body for AEDS v2 framing.", true};
    t0 = monotonic_ns();
    for (int i = 0; i < 100000; ++i) {
        draft.id = 42 + i;
        auto f = wire::Aeds::encode_record(draft);
        sink = static_cast<std::uint8_t>(sink ^ f[15]);
    }
    double aeds_ns = static_cast<double>(monotonic_ns() - t0) / 100000.0;
    std::cout << std::format("  AEDS v2 In-Place Encode     : {:8.1f} ns/op\n", aeds_ns);

    // 5. Radix Trie Router lookup latency (200,000 lookups)
    http::Router r;
    auto dummy_h = [](const http::Request&) { return http::Response::aeds_empty_success(); };
    r.add(http::Method::Get, "/api/binary/articles.aeds", dummy_h);
    r.add(http::Method::Get, "/api/binary/article/{id:int}.aeds", dummy_h);
    r.add(http::Method::Get, "/api/v2/public/search.aeds", dummy_h);
    r.add(http::Method::Get, "/public-media/{articleId:int}/{publicationId:long}/{digest}", dummy_h);
    std::vector<std::pair<std::string, std::string>> params;
    t0 = monotonic_ns();
    for (int i = 0; i < 200000; ++i) {
        auto m = r.match(http::Method::Get, "/api/binary/article/12345.aeds", params);
        sink = static_cast<std::uint8_t>(sink ^ static_cast<std::uint8_t>(m.handler != nullptr));
    }
    double route_ns = static_cast<double>(monotonic_ns() - t0) / 200000.0;
    std::cout << std::format("  Radix Router Param Match    : {:8.1f} ns/op\n", route_ns);

    // 6. Block-Max WAND search latency & LSM incremental 1-doc rebuild on 1,500 docs
    std::vector<contracts::PublishedArticleRecord> docs(1500);
    for (std::size_t i = 0; i < docs.size(); ++i) {
        docs[i].id = static_cast<std::int32_t>(1500 - i);
        docs[i].revision = 1;
        docs[i].published_generation = docs[i].id;
        docs[i].published_at_ms = 1730000000000LL - static_cast<std::int64_t>(i) * 1000LL;
        docs[i].title = std::format("System Engine Architecture Article {}", i);
        docs[i].summary = "Native C++23 module search and storage engine performance notes.";
        docs[i].body_markdown = std::format("Detailed benchmark body {} for PostgreSQL wire and HTTP kqueue reactor.", i);
    }
    contracts::PublicSearchEngine e1;
    e1.build_incremental(1, docs, nullptr, false, false);
    t0 = monotonic_ns();
    for (int i = 0; i < 1000; ++i) {
        auto p = e1.search_page("engine reactor", std::nullopt, std::nullopt, false, 0, 10);
        sink ^= static_cast<std::uint8_t>(p.page_hits.size());
    }
    double wand_us = static_cast<double>(monotonic_ns() - t0) / (1000.0 * 1000.0);
    std::cout << std::format("  Block-Max WAND (1500 docs)  : {:8.1f} us/query\n", wand_us);

    docs[0].revision = 2;
    docs[0].title = "Updated System Engine Architecture Article 0";
    contracts::PublicSearchEngine e2;
    t0 = monotonic_ns();
    e2.build_incremental(2, docs, &e1, false, false);
    double lsm_ms = static_cast<double>(monotonic_ns() - t0) / 1e6;
    std::cout << std::format("  LSM 1-Doc Incremental Index : {:8.3f} ms (1500 docs, {} reused)\n",
                             lsm_ms, e2.build_stats().reused_docs);

    if (sink == 0xFF && crc_sink == 0xFFFFFFFFu) std::cout << "";
}

void run_search_worker_compare() {
    std::vector<contracts::PublishedArticleRecord> docs(1500);
    for (std::size_t i = 0; i < docs.size(); ++i) {
        docs[i].id = static_cast<std::int32_t>(1500 - i);
        docs[i].revision = 1;
        docs[i].published_generation = docs[i].id;
        docs[i].published_at_ms = 1730000000000LL - static_cast<std::int64_t>(i) * 1000LL;
        docs[i].category_id = static_cast<std::int32_t>(1 + (i % 5));
        docs[i].category_name = std::format("Category {}", docs[i].category_id);
        docs[i].tags = {{static_cast<std::int32_t>(1 + (i % 7)), std::format("tag-{}", 1 + (i % 7)), ""}};
        docs[i].title = std::format("System Engine Architecture Article {}", i);
        docs[i].summary = "Native C++23 module search and storage engine performance notes.";
        docs[i].body_markdown = std::format("Detailed benchmark body {} for PostgreSQL wire and HTTP kqueue reactor.", i);
    }
    std::array<std::array<double, 3>, 2> samples{};
    for (std::size_t round = 0; round < 3; ++round) {
        for (std::size_t offset = 0; offset < 2; ++offset) {
            const auto mode = (round + offset) % 2;
            contracts::PublicSearchEngine engine;
            const auto start = std::chrono::steady_clock::now();
            engine.build_incremental(1, docs, nullptr, true, true, 32 * 1024, mode == 0 ? 1 : 4);
            samples[mode][round] = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - start).count();
        }
    }
    for (auto& timings : samples) std::sort(timings.begin(), timings.end());
    std::cout << std::format("  Search index cold build (3 paired runs): 1 worker={:.2f} ms | 4 workers={:.2f} ms | {:.2f}x\n",
                             samples[0][1], samples[1][1], samples[0][1] / samples[1][1]);
}

} // namespace

int main(int argc, char** argv) {
    bool compare_search = false;
    for (int i = 1; i < argc; ++i) {
        if (std::string_view(argv[i]) == "--search-compare") compare_search = true;
    }
    run_microbenchmarks();
    run_markdown_microbenchmarks();
    if (compare_search) run_search_worker_compare();
    return 0;
}
