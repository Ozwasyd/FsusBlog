import std;
import fsus.contracts;
import fsus.crypto;
import fsus.types;

using namespace fsus;
using Clock = std::chrono::steady_clock;

int main(int argc, char** argv) {
    const std::size_t n = argc > 1 ? std::stoull(argv[1]) : 1200;
    const int tokens = argc > 2 ? std::stoi(argv[2]) : 800;
    const std::size_t cap = argc > 3 ? std::stoull(argv[3]) : 1;
    const bool local = argc > 4 && std::stoi(argv[4]) != 0;
    std::string body;
    for (int i = 0; i < tokens; ++i) body += std::format("token{} ", i % 96);
    std::vector<contracts::PublishedArticleRecord> corpus(n);
    for (std::size_t i = 0; i < n; ++i) {
        auto& a = corpus[i];
        a.id = static_cast<std::int32_t>(i + 1);
        a.revision = 1;
        a.published_generation = static_cast<std::int64_t>(i + 1);
        a.published_at_ms = 1730000000000LL;
        a.revision_text = std::make_shared<const contracts::PublishedRevisionText>(
            contracts::PublishedRevisionText{"Wide fixture", body, "Fixture"});
    }
    auto measure = [&](std::string_view label, auto&& work) {
        std::cerr << "MARK " << label << " BEGIN\n";
        const auto cpu_begin = std::clock();
        auto t = Clock::now();
        work();
        const auto ms = std::chrono::duration<double, std::milli>(Clock::now() - t).count();
        const auto cpu_ticks = std::clock() - cpu_begin;
        std::cerr << "CPU_TICKS " << label << ' ' << cpu_ticks << '\n';
        std::cerr << "MARK " << label << " END " << ms << " ms\n";
    };
    contracts::PublicSearchEngine base, unchanged, edited;
    measure("cold", [&] { base.build_incremental(21, corpus, nullptr, local, true, cap, 1); });
    measure("warm", [&] { unchanged.build_incremental(22, corpus, &base, local, true, cap, 1); });
    ++corpus.front().revision;
    measure("edit", [&] { edited.build_incremental(23, corpus, &unchanged, local, true, cap, 1); });
    if (base.local_fspk_page_count() || unchanged.local_fspk_page_count() || edited.local_fspk_page_count() ||
        base.wide_shard_page_count() != edited.wide_shard_page_count() ||
        base.wide_manifest_digest() != unchanged.wide_manifest_digest()) return 2;
    std::size_t bytes = 0, compressed = 0, retained = 0;
    crypto::Sha256 raw_sha, gzip_sha;
    for (std::size_t i = 0; i < edited.wide_shard_page_count(); ++i) {
        auto a = base.wide_shard_spool_slice(i), b = edited.wide_shard_spool_slice(i);
        auto raw = edited.read_wide_shard_page_bytes(i);
        auto gz = edited.wide_shard_page_gzip(i);
        if (!a || !b || !raw || raw->size() != b->length || gz.empty()) return 3;
        bytes += b->length;
        compressed += gz.size();
        if (a->fd == b->fd && a->offset == b->offset) retained += b->length;
        raw_sha.update(*raw);
        gzip_sha.update(gz);
    }
    std::cout << "CHECK " << bytes << ' ' << compressed << ' ' << retained << ' '
              << edited.wide_manifest_digest() << ' ' << to_lower_hex(raw_sha.finalize()) << ' '
              << to_lower_hex(gzip_sha.finalize()) << '\n';
}
