import std;
import fsus.types;
import fsus.sys;
import fsus.crypto;
import fsus.zip;
import fsus.aeds;
import fsus.contracts;
import fsus.json;
import fsus.markdown;
import fsus.redis;
import fsus.http;
import fsus.server.context;
import fsus.test;
import fsus.test.http;

using namespace fsus;
using fsus::test::check;
using fsus::test::require;

namespace {

void set_revision_text(contracts::PublishedArticleRecord& article, std::string title,
                       std::string body = {}, std::string summary = {}) {
    article.revision_text = std::make_shared<const contracts::PublishedRevisionText>(
        contracts::PublishedRevisionText{std::move(title), std::move(body), std::move(summary)});
}

void replace_revision_title(contracts::PublishedArticleRecord& article, std::string title) {
    set_revision_text(article, std::move(title), std::string(article.body_markdown()), std::string(article.summary()));
}

void replace_revision_body(contracts::PublishedArticleRecord& article, std::string body) {
    set_revision_text(article, std::string(article.title()), std::move(body), std::string(article.summary()));
}

void check_snippet_window_boundaries() {
    std::array<contracts::PublishedArticleRecord, 2> docs{};
    // The first 128-byte word chunk is immediately followed by "needle".
    // That match starts at 128 and selects the byte window [48, 368).
    std::string prefix = std::string(128, 'x') + "needle";
    prefix.resize(362, ' ');
    docs[0].id = 1;
    set_revision_text(docs[0], "🚀 orbital", "Body with no query matches.", prefix + "needle needle");
    docs[1].id = 2;
    set_revision_text(docs[1], "Crossing the boundary", {}, prefix + "needles needle");

    contracts::PublicSearchEngine engine;
    engine.build(1, docs, false, false);
    const auto page = engine.search_page("needle needles", {}, {}, false, 0, 10);
    require(page.page_hits.size() == docs.size(), "Both window boundaries have matches");
    for (const auto& hit : page.page_hits) {
        std::vector<wire::PublicSearchHighlight> expected{{80, 86}};
        if (hit.article_id == 1) expected.push_back({314, 320});
        check(hit.snippet_field == wire::PublicSearchSnippetField::Summary &&
              hit.snippet == docs[0].summary().substr(48, 320) && hit.highlights == expected,
              "Keep complete matches ending at the window edge and exclude a clipped token with a matching prefix");
    }

    const auto title = engine.search_page("orbital", {}, {}, false, 0, 1);
    require(title.page_hits.size() == 1, "Title-only query finds its article");
    const auto& hit = title.page_hits.front();
    check(hit.snippet_field == wire::PublicSearchSnippetField::Title && hit.snippet == docs[0].title() &&
          hit.highlights == std::vector<wire::PublicSearchHighlight>{{3, 10}},
          "A miss in ASCII summary and body falls back to the Unicode title with UTF-16 highlight positions");

    // Regression guard: ASCII word immediately followed by UTF-8 bytes without whitespace (0xFF fold LUT)
    // must bail to the UTF-8 snippet extractor so UTF-16 highlight offsets and CJK tokens match accurately.
    std::array<contracts::PublishedArticleRecord, 1> mixed_docs{};
    mixed_docs[0].id = 3;
    set_revision_text(mixed_docs[0], "Mixed Title", "prefix hello世界 suffix", {});
    contracts::PublicSearchEngine mixed_engine;
    mixed_engine.build(1, mixed_docs, false, false);
    const auto mixed = mixed_engine.search_page("hello suffix", {}, {}, false, 0, 1);
    require(mixed.page_hits.size() == 1, "Mixed ASCII+UTF-8 adjacent token query matches");
    check(mixed.page_hits[0].snippet_field == wire::PublicSearchSnippetField::Body &&
          mixed.page_hits[0].highlights == std::vector<wire::PublicSearchHighlight>{{7, 12}, {15, 21}},
          "Adjacent ASCII+CJK words produce exact UTF-16 highlight spans without ASCII fast-path corruption");

    const auto term = std::string(32, 'A') + "29";
    const auto lowered = std::string(32, 'a') + "29";
    set_revision_text(mixed_docs[0], "Wide ASCII", term + "\t" + std::string(30, '.') + "\r\nneedle", {});
    mixed_engine.build(2, mixed_docs, false, false);
    const auto wide = mixed_engine.search_page(lowered + " needle", {}, {}, false, 0, 1);
    require(wide.page_hits.size() == 1, "Fold ASCII letters while keeping digits across a vector boundary");
    // Markdown extraction normalizes CRLF to one newline and appends a final newline.
    check(wide.page_hits[0].snippet == term + " " + std::string(30, '.') + " needle " &&
        wide.page_hits[0].highlights == std::vector<wire::PublicSearchHighlight>{{0, 34}, {66, 72}},
        "Body snippet offsets refer to extracted text");
    set_revision_text(mixed_docs[0], "Wide ASCII", {}, term + "\t" + std::string(30, '.') + "\r\nneedle");
    mixed_engine.build(3, mixed_docs, false, false);
    const auto raw = mixed_engine.search_page(lowered + " needle", {}, {}, false, 0, 1);
    require(raw.page_hits.size() == 1, "Match raw summary whitespace");
    check(raw.page_hits[0].snippet_field == wire::PublicSearchSnippetField::Summary &&
        raw.page_hits[0].snippet == term + " " + std::string(30, '.') + "  needle" &&
        raw.page_hits[0].highlights == std::vector<wire::PublicSearchHighlight>{{0, 34}, {67, 73}},
        "Summary replaces tabs and CRLF without changing highlight offsets");


    set_revision_text(mixed_docs[0], "Mixed Title", term + "世界 suffix", {});
    mixed_engine.build(4, mixed_docs, false, false);
    const auto rewound = mixed_engine.search_page(lowered + " suffix", {}, {}, false, 0, 1);
    require(rewound.page_hits.size() == 1, "Mixed token rewinds before the ASCII prefix");
    check(rewound.page_hits[0].highlights == std::vector<wire::PublicSearchHighlight>{{0, 34}, {37, 43}},
          "UTF-16 spans survive a long mixed word");
}

void check_search_frame_gzip_cache(contracts::PublicSearchEngine& engine) {
    constexpr std::size_t shard_bytes = 512 * 1024;
    constexpr std::size_t frame_bytes = 4096;
    constexpr std::string_view key = "gzip-cache";
    const auto shard = [](std::string_view k) { return std::hash<std::string_view>{}(k) & 15; };
    std::string pressure_key = "gzip-cache-pressure";
    while (shard(pressure_key) != shard(key)) pressure_key.push_back('a');
    const auto make_pressure = [] {
        std::vector<std::uint8_t> bytes;
        bytes.reserve(shard_bytes - frame_bytes);
        bytes.push_back(1);
        return bytes;
    };
    const auto pressure = engine.get_or_compute_cached_frame(pressure_key, make_pressure);
    const auto frame = engine.get_or_compute_cached_frame(key, [] {
        return std::vector<std::uint8_t>(frame_bytes, 'x');
    });
    require(pressure->raw.capacity() + frame->raw.capacity() == shard_bytes, "Pressure fills the shared shard budget");
    check(!frame->gzip(), "A raw owner starts without a gzip verdict");
    auto borrowed = engine.try_borrow_cached_frame_nonblocking(key);
    check(borrowed && borrowed.get() == frame.get() && borrowed.get()->raw.size() == frame_bytes,
          "Search frame borrow returns the resident cached frame");

    std::array<const std::uint8_t*, 8> seen{};
    {
        std::vector<std::jthread> callers;
        for (std::size_t i = 0; i < seen.size(); ++i) {
            callers.emplace_back([&, i] {
                engine.prepare_cached_frame_gzip(key, *frame);
                if (auto gzip = frame->gzip(); gzip && !gzip->empty()) seen[i] = gzip->data();
            });
        }
    }
    const auto gzip = frame->gzip();
    require(gzip && !gzip->empty(), "An eligible gzip request publishes a compressed frame");
    check(std::ranges::all_of(seen, [&](auto p) { return p == gzip->data(); }),
          "Concurrent requests observe one compressed buffer from the pinned frame");
    check(std::ranges::equal(*gzip, zip::gzip_compress(frame->raw, 1)), "Cached gzip bytes match level 1");

    const auto replacement = engine.get_or_compute_cached_frame(pressure_key, make_pressure);
    check(replacement != pressure && pressure->raw[0] == 1, "Gzip admission charges capacity and evicts the older entry");
    const auto new_frame = engine.get_or_compute_cached_frame(key, [] {
        return std::vector<std::uint8_t>(frame_bytes, 'y');
    });
    check(new_frame != frame && std::ranges::equal(*gzip, zip::gzip_compress(frame->raw, 1)),
          "Evicting a cached pair keeps its raw and gzip bytes alive for existing replies");
    check(borrowed.get() == frame.get() && borrowed.get()->raw.size() == frame_bytes &&
          borrowed.get()->raw.front() == static_cast<std::uint8_t>('x'),
          "Search frame borrow keeps retired frame bytes alive through the RCU pin");
    check(engine.try_borrow_cached_frame_nonblocking(key).get() == new_frame.get(),
          "Search frame borrow returns the replacement owner after eviction");
    std::string replacement_key = "gzip-cache-replacement";
    while (shard(replacement_key) != shard(key) || replacement_key == pressure_key) replacement_key.push_back('a');
    (void)engine.get_or_compute_cached_frame(replacement_key, [] {
        return std::vector<std::uint8_t>(shard_bytes, 'z');
    });
    engine.prepare_cached_frame_gzip(key, *new_frame);
    check(!new_frame->gzip(), "An evicted raw owner cannot acquire a new shared gzip buffer");

    constexpr std::string_view noise_key = "gzip-cache-no-benefit";
    const auto noise = engine.get_or_compute_cached_frame(noise_key, [] {
        std::mt19937 generator(0x46535553);
        std::vector<std::uint8_t> bytes(frame_bytes);
        for (auto& byte : bytes) byte = static_cast<std::uint8_t>(generator());
        return bytes;
    });
    require(zip::gzip_compress(noise->raw, 1).size() + 64 >= noise->raw.size(), "Fixture should stay identity");
    engine.prepare_cached_frame_gzip(noise_key, *noise);
    const auto rejected = noise->gzip();
    check(rejected && rejected->empty(), "Cache the decision to keep identity without retaining a gzip allocation");
}

void test_live_search_ranked_blocks() {
    using contracts::PublicSearchEngine;
    using contracts::PublishedArticleRecord;
    using wire::PublicSearchTotalRelation;
    const auto hit_ids = [](const contracts::SearchPageResult& page) {
        std::vector<std::int32_t> ids;
        for (const auto& hit : page.page_hits) ids.push_back(hit.article_id);
        return ids;
    };

    constexpr std::int32_t count = 640;
    std::vector<PublishedArticleRecord> docs;
    for (std::int32_t id = count; id > 0; --id) {
        auto& doc = docs.emplace_back();
        doc.id = id;
        doc.revision = 1;
        doc.published_at_ms = id / 8;
        doc.category_id = id % 2 + 1;
        doc.tags.push_back({id % 3 + 1, "Engineering"});
        set_revision_text(doc, id > count - 128 ? "reactor reactor reactor" : "reactor storage scheduler");
    }

    PublicSearchEngine base;
    base.build(1, docs, false, false);
    const auto relevance = base.search_page("reactor", {}, {}, false, 1, 2);
    check(hit_ids(relevance) == std::vector<std::int32_t>{639, 638} && relevance.has_more &&
          relevance.total_relation == PublicSearchTotalRelation::LowerBound &&
          relevance.total_matches == 128 && relevance.primary_count == 128 && relevance.relaxed_count == 0,
          "Only strictly weaker WAND blocks reduce the relevance count; equal scores retain all live matches");

    const auto exact = base.search_page("reactor absentunindexedterm", {}, {}, false, 1, 2);
    check(hit_ids(exact) == std::vector<std::int32_t>{639, 638} && exact.has_more &&
          exact.total_relation == PublicSearchTotalRelation::Exact &&
          exact.total_matches == count && exact.primary_count == 0 && exact.relaxed_count == count,
          "Rank-only skips still count relaxed matches exactly when the query contains an unknown word");

    auto updated = docs;
    updated.erase(updated.begin() + 1);
    auto& republished = updated[128];
    republished.revision = 2;
    republished.published_at_ms = count;
    const auto republished_id = republished.id;
    PublicSearchEngine next;
    next.build_incremental(2, updated, &base, false, false);
    require(next.build_stats().segment_count == 2, "Retain the base segment and append the republished article");
    const auto latest = next.search_page("reactor absentunindexedterm", {}, {}, true, 0, 3);
    check(hit_ids(latest) == std::vector<std::int32_t>{republished_id, 640, 638} && latest.has_more &&
          latest.total_relation == PublicSearchTotalRelation::Exact &&
          latest.total_matches == count - 1 && latest.primary_count == 0 && latest.relaxed_count == count - 1,
          "Latest search merges live prefixes, counts a republished article once and excludes a deletion");
    const auto shifted = next.search_page("reactor", {}, {}, true, 1, 2);
    check(hit_ids(shifted) == std::vector<std::int32_t>{640, 638} &&
          shifted.total_matches == count - 1 && shifted.primary_count == count - 1,
          "Latest offsets apply after merging both segments");
    const auto filtered = next.search_page("reactor", 1, 1, true, 0, 2);
    check(hit_ids(filtered) == std::vector<std::int32_t>{636, 630} &&
          filtered.total_matches == count / 6 && filtered.primary_count == count / 6,
          "Latest search preserves category and tag filtering instead of applying unfiltered DF");

    // Publication order can differ from input order, for example after a delayed publication.
    std::ranges::rotate(docs, docs.begin() + 32);
    for (auto& doc : docs) set_revision_text(doc, "reactor reactor reactor");
    PublicSearchEngine unordered;
    unordered.build(3, docs, false, false);
    for (const bool sort_latest : {false, true}) {
        const auto result = unordered.search_page("reactor", {}, {}, sort_latest, 0, 2);
        check(hit_ids(result) == std::vector<std::int32_t>{640, 639} &&
              result.total_relation == PublicSearchTotalRelation::Exact && result.total_matches == count,
              "An unordered segment keeps newer matches near the physical tail in both sort modes");
    }

    // The incremental API preserves duplicate live slots. DF can exceed the input row count,
    // making IDF negative and turning the highest TF into a lower score.
    docs.clear();
    for (std::int32_t id = 130; id > 0; --id) {
        auto& doc = docs.emplace_back();
        doc.id = id;
        doc.published_at_ms = id;
        set_revision_text(doc, id == 48 ? "reactor worker process" : "reactor reactor reactor");
    }
    const auto duplicate = docs[10];
    docs.insert(docs.begin() + 10, duplicate);
    PublicSearchEngine duplicates, carried;
    duplicates.build(4, docs, false, false);
    docs.erase(docs.begin() + 10);
    ++docs.back().revision;
    set_revision_text(docs.back(), "Reactor reactor reactor");
    carried.build_incremental(5, docs, &duplicates, false, false);
    require(carried.build_stats().segment_count == 2, "A revision appends to the segment with duplicate live slots");
    const auto negative = carried.search_page("reactor", {}, {}, false, 0, 1);
    check(hit_ids(negative) == std::vector<std::int32_t>{48} && negative.page_hits[0].score < 0.0 &&
          negative.total_relation == PublicSearchTotalRelation::Exact && negative.total_matches == 131 &&
          negative.primary_count == 131 && negative.relaxed_count == 0,
          "Negative IDF preserves the winning lower-TF document in a later block");
    const auto duplicate_latest = carried.search_page("reactor", {}, {}, true, 10, 3);
    check(hit_ids(duplicate_latest) == std::vector<std::int32_t>{120, 120, 119} &&
          duplicate_latest.total_relation == PublicSearchTotalRelation::Exact && duplicate_latest.total_matches == 131,
          "Latest search counts retained duplicate slots and preserves their pagination order");
}

void test_two_term_latest_exact_suffix() {
    using contracts::PublicSearchEngine;
    using contracts::PublishedArticleRecord;
    using wire::PublicSearchTotalRelation;
    constexpr std::int32_t count = 640;

    // Every document has category 1. Adding this redundant filter forces the
    // existing general two-term route without changing the result set or IDF.
    const auto compare = [](const PublicSearchEngine& engine) {
        for (const std::string_view query : {"reactor 搜索", "reactor 搜索 absentunindexedterm"}) {
            for (const std::size_t offset : {0u, 1u, 63u, 123u, 500u}) {
                for (const std::size_t size : {1u, 10u, 64u}) {
                    const auto a = engine.search_page(query, {}, {}, true, offset, size);
                    const auto b = engine.search_page(query, 1, {}, true, offset, size);
                    require(a.total_matches == b.total_matches && a.primary_count == b.primary_count &&
                            a.relaxed_count == b.relaxed_count && a.total_relation == PublicSearchTotalRelation::Exact &&
                            a.total_relation == b.total_relation && a.has_more == b.has_more &&
                            a.page_hits.size() == b.page_hits.size(),
                            "Latest two-term suffix counts and pagination match exhaustive filtered traversal");
                    for (std::size_t i = 0; i < a.page_hits.size(); ++i) {
                        const auto& x = a.page_hits[i];
                        const auto& y = b.page_hits[i];
                        check(x.article_id == y.article_id && std::bit_cast<std::uint64_t>(x.score) ==
                              std::bit_cast<std::uint64_t>(y.score) && x.match_tier == y.match_tier &&
                              x.snippet_field == y.snippet_field && x.snippet == y.snippet && x.highlights == y.highlights,
                              "Latest two-term top-K retains the exact score, ordering, tier and UTF-16 snippets");
                    }
                }
            }
        }
    };
    for (const int shape : {0, 1, 2, 3}) {
        std::vector<PublishedArticleRecord> docs;
        for (std::int32_t id = count; id > 0; --id) {
            auto& d = docs.emplace_back();
            d.id = id;
            d.revision = 1;
            d.published_at_ms = id / 8;
            d.category_id = 1;
            // Dense coincident, overlapping, disjoint and sparse posting lists.
            const bool a = shape == 0 || (shape == 1 ? id > 100 : shape == 2 ? id > 320 : id % 2 == 0);
            const bool b = shape == 0 || (shape == 1 ? id < 500 : shape == 2 ? id <= 320 : id % 3 == 0);
            std::string title = "Document";
            if (a) title += id % 5 ? " reactor" : " reactor reactor";
            if (b) title += id % 7 ? " 搜索" : " 搜索 搜索";
            set_revision_text(d, std::move(title));
        }
        PublicSearchEngine base;
        base.build(1, docs, false, false);
        const auto page = base.search_page("reactor 搜索", {}, {}, true, 0, 1);
        const std::int32_t expected_total = shape == 3 ? count / 2 + count / 3 - count / 6 : count;
        const std::int32_t expected_primary = shape == 0 ? count : shape == 1 ? 399 : shape == 3 ? count / 6 : 0;
        check(page.total_matches == expected_total && page.primary_count == expected_primary &&
              page.relaxed_count == expected_total - expected_primary,
              "Two-term union and intersection counts are exact for every posting distribution");
        compare(base);

        // Tombstones near the prefix and in the suffix, plus a one-document
        // segment republished with later timestamp. Keep the base segment live.
        auto changed = docs;
        changed.erase(changed.begin() + 1);
        changed.erase(changed.begin() + 130);
        changed.erase(changed.begin() + 300);
        auto& republished = changed[100];
        ++republished.revision;
        republished.published_at_ms = count;
        PublicSearchEngine next;
        next.build_incremental(2, changed, &base, false, false);
        require(next.build_stats().segment_count == 2, "The changed fixture retains a tombstoned base and a delta segment");
        compare(next);

        std::ranges::rotate(docs, docs.begin() + 32);
        PublicSearchEngine unordered;
        unordered.build(3, docs, false, false);
        compare(unordered);
    }
}

void test_wand_lsm_fspt_and_disk_spooled_wide_search() {
    check_snippet_window_boundaries();
    // Generate 1,500 synthetic bilingual articles (newest-first)
    constexpr std::size_t N = 1500;
    std::vector<contracts::PublishedArticleRecord> docs;
    docs.reserve(N);
    for (std::size_t i = 0; i < N; ++i) {
        contracts::PublishedArticleRecord r;
        r.id = static_cast<std::int32_t>(N - i);
        r.revision = 1;
        r.revision_no = 1;
        r.published_generation = static_cast<std::int64_t>(r.id);
        r.publication_no = 1;
        r.views = static_cast<std::int32_t>((i * 37) % 1000);
        r.created_at_ms = 1730000000000LL - static_cast<std::int64_t>(i) * 60000LL;
        r.published_at_ms = r.created_at_ms;
        r.updated_at_ms = r.created_at_ms;
        r.category_id = static_cast<std::int32_t>((i % 5) + 1);
        r.category_name = std::format("Cat{}", r.category_id);
        if (r.id == 777) {
            set_revision_text(r, "Quantum BlockMax WAND 繁體軟體架構",
                              "使用硬件加速 SHA256 與 64-doc 區塊剪枝，達成毫秒級全站檢索。",
                              "深度剖析 Block-Max WAND 與增量 LSM 檢索索引。");
        } else if (r.id == 333) {
            set_revision_text(r, "Quantum Compiler Optimization Guide",
                              "Regular engineering article discussing compiler pipelines and software performance.",
                              "ThinLTO and PGO for native engines.");
        } else {
            set_revision_text(r, std::format("Engineering Article #{} Systems Architecture", r.id),
                              std::format("Paragraph body for document {}. Covers storage engines, HTTP reactor loops, "
                                          "and PostgreSQL binary wire format batch {}.", r.id, r.id % 17),
                              std::format("Summary notes for module {} with C++23 runtime telemetry.", r.id));
        }
        r.tags.push_back({static_cast<std::int32_t>((i % 8) + 1), std::format("Tag{}", (i % 8) + 1)});
        docs.push_back(std::move(r));
    }

    // 1. Build generation 1 with tight wide_ram_cap_bytes (32 KiB) to exercise disk-spooled wide corpus!
    contracts::PublicSearchEngine eng1;
    eng1.build_incremental(1, docs, nullptr, true, true, 32 * 1024);
    auto st1 = eng1.build_stats();
    check(st1.total_docs == N && st1.analyzed_docs == N && st1.reused_docs == 0, "Initial full LSM build stats");
    check(st1.wide_spooled_to_disk, "Wide corpus auto-spools to unlinked temp file above RAM cap");
    check(eng1.wide_shard_page_count() >= 1, "Wide shard page count >= 1");
    for (std::size_t p = 0; p < eng1.wide_shard_page_count(); ++p) {
        auto bytes = eng1.read_wide_shard_page_bytes(p);
        check(bytes.has_value() && !bytes->empty(), "Disk-spooled wide shard pread succeeds");
        check(to_lower_hex(crypto::Sha256::hash(*bytes)) == eng1.wide_shard_page_sha256(p),
              "Disk-spooled wide shard SHA-256 bit-exact");
        const auto spool_gzip = eng1.wide_shard_page_gzip(p);
        const auto spool_plain = zip::gzip_decompress(spool_gzip);
        check(!spool_gzip.empty() && spool_plain.has_value() && std::ranges::equal(*spool_plain, *bytes),
              "Disk-spooled wide shards retain profitable gzip");
    }
    {
        contracts::PublicSearchEngine ram;
        ram.build_incremental(1, docs, nullptr, true, true);
        check(!ram.build_stats().wide_spooled_to_disk && ram.wide_shard_page_count() >= 1,
              "Default wide corpus stays resident under the RAM cap");
        bool saw_wide_gzip = false;
        for (std::size_t p = 0; p < ram.wide_shard_page_count(); ++p) {
            const auto raw = ram.wide_shard_page(p);
            const auto gzip = ram.wide_shard_page_gzip(p);
            check(raw.has_value() && !raw->empty(), "Resident wide shard exposes raw bytes");
            if (p < ram.local_fspk_page_count()) {
                check(std::ranges::equal(gzip, ram.local_fspk_page_gzip(p)),
                      "Resident wide shard reuses the local corpus gzip representation");
            }
            if (!gzip.empty()) {
                saw_wide_gzip = true;
                const auto plain = zip::gzip_decompress(gzip);
                check(plain.has_value() && std::ranges::equal(*plain, *raw),
                      "Resident wide shard gzip decompresses bit-exact");
            }
        }
        check(saw_wide_gzip, "Resident wide corpus retains at least one profitable gzip shard");
    }

    // 2. Block-Max WAND multi-term + SC/TC search ("软体" matches Traditional "軟體" via BMP table!) + lazy snippet extraction
    auto page = eng1.search_page("quantum 软体", std::nullopt, std::nullopt, false, 0, 10);
    check(!page.page_hits.empty() && page.page_hits[0].article_id == 777,
          "Block-Max WAND ranks multi-term SC/TC hit #777 first");
    check(!page.page_hits[0].snippet.empty() && !page.page_hits[0].highlights.empty(),
          "Lazy snippet & UTF-16 highlights populated on returned page");

    // Verify direct-streamed encode_public_search_v2_frame decodes cleanly via wire::Aeds::decode_record<PublicSearchResult>
    {
        auto v2_frame = eng1.encode_public_search_v2_frame(1, page.total_matches, page.page_hits, docs, "cursorABC",
                                                           page.total_relation, page.primary_count, page.relaxed_count);
        auto decoded = wire::Aeds::decode_record<wire::PublicSearchResult>(v2_frame);
        check(decoded.generation == 1 && decoded.total_count == page.total_matches &&
              decoded.has_more && decoded.next_cursor == "cursorABC" &&
              decoded.items.size() == page.page_hits.size() &&
              decoded.items[0].id == 777 && !decoded.items[0].snippet.empty() && !decoded.items[0].highlights.empty(),
              "Direct-streamed PublicSearchResult frame decodes identically via wire::Aeds::decode_record");
    }

    // Single-term high-frequency query over 1,500 docs -> verify WAND Top-K + cache SingleFlight
    auto broad = eng1.search_page("engineering", std::nullopt, std::nullopt, false, 0, 10);
    check(broad.page_hits.size() == 10 && broad.total_matches >= 1400 && broad.has_more,
          "Block-Max WAND broad 1500-doc query returns top 10 with has_more");

    std::atomic<int> compute_calls{0};
    {
        std::vector<std::jthread> workers;
        for (int t = 0; t < 8; ++t) {
            workers.emplace_back([&]() {
                auto f = eng1.get_or_compute_cached_frame("v2|q=quantum|p=0", [&]() {
                    compute_calls.fetch_add(1, std::memory_order_relaxed);
                    std::this_thread::sleep_for(std::chrono::milliseconds(15));
                    return eng1.encode_public_search_v2_frame(1, page.total_matches, page.page_hits, docs);
                });
                check(f && !f->raw.empty(), "PublicSearchCache returns valid frame");
            });
        }
    }
    check(compute_calls.load() == 1, "PublicSearchCache SingleFlight deduplicated 8 concurrent callers to 1");
    check_search_frame_gzip_cache(eng1);
    const auto fas4 = eng1.get_or_compute_cached_frame("fas4|0|0|10|quantum", [&] {
        return std::pair{
            eng1.encode_legacy_fas4_frame(1, page.page_hits, docs),
            static_cast<std::uint32_t>(page.total_matches)};
    });
    auto fas4_borrow = eng1.try_borrow_cached_frame_nonblocking("fas4|0|0|10|quantum");
    check(fas4 && fas4_borrow && fas4_borrow.get() == fas4.get() &&
          fas4->search_total == static_cast<std::uint32_t>(page.total_matches) &&
          !fas4->raw.empty(),
          "Legacy FAS4 search cache retains the frame and total match count");

    // 3. LSM Incremental Rebuild: modify 1 doc (#777) + add 1 new doc (#1501) + delete 1 doc (#333)
    auto docs2 = docs;
    std::erase_if(docs2, [](const auto& a) { return a.id == 333; });
    for (auto& a : docs2) {
        if (a.id == 777) {
            a.revision = 2;
            replace_revision_title(a, "Quantum BlockMax WAND Updated V2");
        }
    }
    contracts::PublishedArticleRecord added = docs2.front();
    added.id = 1501;
    added.published_generation = 1501;
    set_revision_text(added, "Freshly Published Hypernova Engine",
                      "Unique hypernova keyword for incremental LSM test.", std::string(added.summary()));
    docs2.insert(docs2.begin(), std::move(added));

    contracts::PublicSearchEngine eng2;
    eng2.build_incremental(2, docs2, &eng1, true, true, 32 * 1024 * 1024);
    auto st2 = eng2.build_stats();
    check(st2.total_docs == N && st2.reused_docs == N - 2 && st2.analyzed_docs == 2,
          "LSM incremental build reuses N-2 unchanged docs and analyzes only 2");
    check(st2.segment_count == 2, "LSM incremental build appends delta segment");

    auto hit_added = eng2.search_page("hypernova", std::nullopt, std::nullopt, false, 0, 10);
    check(hit_added.total_matches == 1 && hit_added.page_hits[0].article_id == 1501, "New doc searchable in delta segment");
    auto hit_deleted = eng2.search_page("compiler", std::nullopt, std::nullopt, false, 0, 10);
    for (const auto& h : hit_deleted.page_hits) {
        check(h.article_id != 333, "Deleted doc masked out by 64-bit tombstone bitset");
    }

    // 4. FSPT v4 Binary Delta Patch roundtrip (gen 1 -> gen 2)
    auto delta = eng2.local_fspk_delta_for(eng1.local_fspk_etag());
    check(delta.has_value() && !delta->empty(), "FSPT v4 delta patch generated for previous ETag");
    auto reconstructed = contracts::apply_fspk_delta_patch(eng1.local_fspk_package(), *delta);
    check(reconstructed.has_value() && crypto::fixed_time_equals(*reconstructed, eng2.local_fspk_package()),
          "FSPT v4 delta patch reconstructs gen 2 FSPK corpus bit-for-bit");

    auto check_worker_parity = [&](const auto& serial, const auto& parallel, const auto& corpus, std::int64_t gen,
                                  bool compare_ranking = true) {
        check(std::ranges::equal(serial.local_fspk_package(), parallel.local_fspk_package()) &&
              serial.local_fspk_etag() == parallel.local_fspk_etag(),
              "Serial and parallel search builds emit identical local corpus bytes");
        check(serial.local_fspk_page_count() == parallel.local_fspk_page_count(), "Local shard count matches");
        for (std::size_t p = 0; p < serial.local_fspk_page_count(); ++p) {
            check(std::ranges::equal(serial.local_fspk_page(p), parallel.local_fspk_page(p)) &&
                  std::ranges::equal(serial.local_fspk_page_gzip(p), parallel.local_fspk_page_gzip(p)),
                  "Serial and parallel local shard bytes match");
        }
        check(std::ranges::equal(serial.wide_manifest_frame(), parallel.wide_manifest_frame()) &&
              serial.wide_manifest_digest() == parallel.wide_manifest_digest() &&
              serial.wide_shard_page_count() == parallel.wide_shard_page_count(),
              "Serial and parallel search builds emit identical wide manifest and page count");
        for (std::size_t p = 0; p < serial.wide_shard_page_count(); ++p) {
            check(std::ranges::equal(serial.wide_shard_page_gzip(p), parallel.wide_shard_page_gzip(p)),
                  "Serial and parallel wide shard gzip bytes match");
            auto serial_page = serial.read_wide_shard_page_bytes(p);
            auto parallel_page = parallel.read_wide_shard_page_bytes(p);
            check(serial_page.has_value() && parallel_page.has_value() && serial_page == parallel_page &&
                  serial.wide_shard_page_sha256(p) == parallel.wide_shard_page_sha256(p),
                  "Serial and parallel wide shard bytes and digest match");
        }
        if (!compare_ranking) return;
        for (std::string_view query : {"quantum 软体", "engineering", "hypernova"}) {
            for (bool latest : {false, true}) {
                const auto x = serial.search_page(query, std::nullopt, std::nullopt, latest, 0, 10);
                const auto y = parallel.search_page(query, std::nullopt, std::nullopt, latest, 0, 10);
                check(x.has_more == y.has_more &&
                      serial.encode_public_search_v2_frame(gen, x.total_matches, x.page_hits, corpus, {},
                          x.total_relation, x.primary_count, x.relaxed_count) ==
                      parallel.encode_public_search_v2_frame(gen, y.total_matches, y.page_hits, corpus, {},
                          y.total_relation, y.primary_count, y.relaxed_count),
                      "Serial and parallel search ranking, highlights and encoded results match");
            }
        }
    };

    contracts::PublicSearchEngine serial_cold;
    contracts::PublicSearchEngine parallel_cold;
    serial_cold.build_incremental(1, docs, nullptr, true, true, 32 * 1024, 1);
    parallel_cold.build_incremental(1, docs, nullptr, true, true, 32 * 1024, 4);
    check_worker_parity(serial_cold, parallel_cold, docs, 1);

    auto edited = docs;
    for (std::size_t i = 0; i < 64; ++i) {
        ++edited[i].revision;
        replace_revision_body(edited[i],
            std::string(edited[i].body_markdown()) + " Updated architecture hypernova.");
    }
    contracts::PublicSearchEngine serial_delta;
    contracts::PublicSearchEngine parallel_delta;
    serial_delta.build_incremental(2, edited, &serial_cold, true, true, 32 * 1024, 1);
    parallel_delta.build_incremental(2, edited, &parallel_cold, true, true, 32 * 1024, 4);
    check(serial_delta.build_stats().analyzed_docs == 64 && parallel_delta.build_stats().analyzed_docs == 64 &&
          parallel_delta.build_stats().reused_docs == N - 64, "Parallel incremental build analyzes only changed documents");
    check_worker_parity(serial_delta, parallel_delta, edited, 2);
    auto serial_patch = serial_delta.local_fspk_delta_for(serial_cold.local_fspk_etag());
    auto parallel_patch = parallel_delta.local_fspk_delta_for(parallel_cold.local_fspk_etag());
    check(serial_patch.has_value() == parallel_patch.has_value() &&
          (!serial_patch || std::ranges::equal(*serial_patch, *parallel_patch)),
          "Serial and parallel incremental builds emit identical FSPT patches");

    {
        // More than 32 uncached shards exercises actual shard worker fanout
        // on both the cold build and a warm update with a small reused tail.
        constexpr std::size_t kPages = 34;
        constexpr std::size_t kChangedPages = 32;
        constexpr auto kDocsPerPage = wire::limits::SearchIndexPageSize;
        std::vector<contracts::PublishedArticleRecord> sharded(kPages * kDocsPerPage, docs.front());
        for (std::size_t i = 0; i < sharded.size(); ++i) {
            sharded[i].id = static_cast<std::int32_t>(i + 1);
        }
        contracts::PublicSearchEngine serial, parallel;
        serial.build_incremental(1, sharded, nullptr, true, true, 1, 1);
        parallel.build_incremental(1, sharded, nullptr, true, true, 1, 4);
        check(serial.local_fspk_page_count() == kPages &&
              serial.build_stats().wide_spooled_to_disk && parallel.build_stats().wide_spooled_to_disk,
              "Parallel shard regression fixture fans out and spools wide pages");
        check_worker_parity(serial, parallel, sharded, 1);
        check(!serial.wide_manifest_frame_gzip().empty() &&
              std::ranges::equal(serial.wide_manifest_frame_gzip(), parallel.wide_manifest_frame_gzip()) &&
              !serial.local_fspk_page_gzip(0).empty() && !serial.wide_shard_page_gzip(0).empty(),
              "Compressed wide manifest and local shard are exercised; spooled wide pages retain gzip");

        for (std::size_t p = 0; p < kChangedPages; ++p) ++sharded[p * kDocsPerPage].revision;
        contracts::PublicSearchEngine serial_next, parallel_next;
        serial_next.build_incremental(2, sharded, &serial, true, true, 1, 1);
        parallel_next.build_incremental(2, sharded, &parallel, true, true, 1, 4);
        check(serial_next.build_stats().reused_fspk_pages == kPages - kChangedPages &&
              parallel_next.build_stats().reused_fspk_pages == kPages - kChangedPages &&
              parallel_next.build_stats().wide_spooled_to_disk,
              "Warm shard build preserves unchanged pages and spools wide corpus");
        check_worker_parity(serial_next, parallel_next, sharded, 2);
        const auto sp = serial_next.local_fspk_delta_for(serial.local_fspk_etag());
        const auto pp = parallel_next.local_fspk_delta_for(parallel.local_fspk_etag());
        check(sp && pp && std::ranges::equal(*sp, *pp),
              "Parallel encoding emits identical first-page FSPT patch");
        for (std::size_t p = 1; p < kPages; ++p) {
            const auto sv = serial_next.local_fspk_v2_patch_for(p, 1, serial.local_fspk_page_etag(p));
            const auto pv = parallel_next.local_fspk_v2_patch_for(p, 1, parallel.local_fspk_page_etag(p));
            check(sv.has_value() == (p < kChangedPages) && sv.has_value() == pv.has_value() &&
                  (!sv || (sv->target_digest_hex == pv->target_digest_hex &&
                           std::ranges::equal(sv->bytes, pv->bytes))),
                  "Parallel encoding emits identical continuation patches only for changed pages");
        }
    }

    {
        // Warm reuse after no edit, a tail edit, a front edit and tail
        // removal must still hash the exact ordered raw page concatenation.
        std::vector<contracts::PublishedArticleRecord> corpus(docs.begin(), docs.end());
        contracts::PublicSearchEngine previous;
        previous.build_incremental(1, corpus, nullptr, true, false, 1, 1);
        auto check_etag = [&](std::int64_t gen, bool expect_shared_first_page_patch = false) {
            contracts::PublicSearchEngine warm, cold;
            warm.build_incremental(gen, corpus, &previous, true, false, 1, 1);
            cold.build_incremental(gen, corpus, nullptr, true, false, 1, 1);
            std::vector<std::uint8_t> raw_corpus;
            for (std::size_t p = 0; p < cold.local_fspk_page_count(); ++p) {
                const auto bytes = cold.local_fspk_page(p);
                check(std::ranges::equal(bytes, warm.local_fspk_page(p)),
                      "Warm and cold builds emit the same raw page bytes");
                raw_corpus.insert(raw_corpus.end(), bytes.begin(), bytes.end());
            }
            const auto expected = std::format("\"{}\"", to_lower_hex(crypto::Sha256::hash(raw_corpus)));
            check(warm.local_fspk_page_count() == cold.local_fspk_page_count() &&
                  warm.local_fspk_etag() == expected && cold.local_fspk_etag() == expected,
                  "Whole-corpus ETag is SHA-256 of the ordered raw page bytes");
            if (expect_shared_first_page_patch) {
                const auto old_first = previous.local_fspk_page(0);
                const auto first = warm.local_fspk_page(0);
                const auto patch = warm.local_fspk_delta_for(previous.local_fspk_etag());
                require(!first.empty() && first.data() == old_first.data() && patch.has_value(),
                        "A continuation edit carries the first-page buffer and emits a legacy patch");
                std::array<std::uint8_t, 24> identity{'F', 'S', 'P', 'T'};
                const auto length = static_cast<std::uint32_t>(first.size());
                write_u32_le(identity.data() + 4, wire::layouts::SearchArtifactVersion);
                write_u32_le(identity.data() + 8, length);
                write_u32_le(identity.data() + 12, length);
                check(std::ranges::equal(*patch, identity), "The shared first page emits the exact identity patch");
                const auto replayed = contracts::apply_fspk_delta_patch(old_first, *patch);
                check(replayed && std::ranges::equal(*replayed, first), "The identity patch replays the shared first page");
            }
            previous = std::move(warm);
        };
        check_etag(2);
        ++corpus.back().revision;
        check_etag(3);
        ++corpus.front().revision;
        check_etag(4, true);
        corpus.resize(1200);
        check_etag(5);
        corpus.clear();
        check_etag(6);
        check_etag(7);
    }

    {
        // Pin the legacy corpus bytes with overlapping title/body positions,
        // repeated terms, Unicode folds, and an incremental dirty-shard update.
        constexpr std::size_t kPages = 40;
        constexpr auto kPerPage = wire::limits::SearchIndexPageSize;
        std::vector<contracts::PublishedArticleRecord> corpus(kPages * kPerPage, docs.front());
        for (std::size_t i = 0; i < corpus.size(); ++i) {
            corpus[i].id = static_cast<std::int32_t>(i + 1);
            if (i % 4 == 0) {
                set_revision_text(corpus[i], "ABC ABC 中文ＡＢＣ 世界",
                                  "ABC *ABC* 中文ABC 世界 世界 ABC. Straße ﬃ", std::string(corpus[i].summary()));
            }
        }
        contracts::PublicSearchEngine base, updated;
        base.build_incremental(1, corpus, nullptr, true, true, 1, 4);
        check(base.local_fspk_page_count() == kPages, "Posting fixture page geometry");
        for (std::size_t p = 0; p < kPages; ++p) ++corpus[p * kPerPage].revision;
        updated.build_incremental(2, corpus, &base, true, true, 1, 4);
        check(updated.build_stats().analyzed_docs == kPages &&
              updated.build_stats().reused_fspk_pages == 0,
              "Posting fixture rebuilds every shard with retained document analysis");
        crypto::Sha256 gzip_hash, patch_hash;
        const auto head = updated.local_fspk_delta_for(base.local_fspk_etag());
        check(head.has_value(), "Posting fixture produces its first-page patch");
        patch_hash.update(*head);
        for (std::size_t p = 0; p < kPages; ++p) {
            gzip_hash.update(updated.local_fspk_page_gzip(p));
            if (p == 0) continue;
            const auto part = updated.local_fspk_v2_patch_for(p, 1, base.local_fspk_page_etag(p));
            check(part.has_value(), "Posting fixture produces each continuation patch");
            patch_hash.update(part->bytes);
        }
        check(updated.local_fspk_etag() == "\"d3dd8e3bb5c3e78951ab734527dfcb2bd26030b82dd9af112d58a6b79adc3c3d\"" &&
              updated.wide_manifest_digest() == "5b5b72753d7049c71848f42c2cde24c7677192e0f2cf1265f67d82fbd6942256" &&
              to_lower_hex(gzip_hash.finalize()) == "8ebfe49192674620febb2fc79ce6eee5ad05c9525330b606f58ebaac429e597e" &&
              to_lower_hex(patch_hash.finalize()) == "c7bf2d521f19c3b900730fb9fa1f92699b39ceeb256a2af56924deb4701e18ae",
              "Canonical posting positions preserve legacy raw, wide, gzip and patch bytes");
    }

    {
        // Tiny budget forces the production spool path without a large fixture.
        auto corpus = std::span(docs).first(400);
        contracts::PublicSearchEngine original, same, edited_index, ram, spilled, wide_only;
        original.build_incremental(10, corpus, nullptr, true, true, 1, 1);
        same.build_incremental(11, corpus, &original, true, true, 1, 1);
        const auto start_slice = original.wide_shard_spool_slice(0);
        const auto same_slice = same.wide_shard_spool_slice(0);
        const auto old_bytes = original.read_wide_shard_page_bytes(0);
        check(start_slice && same_slice && old_bytes && start_slice->fd == same_slice->fd &&
              same_slice->offset == start_slice->offset && same_slice->length == start_slice->length &&
              same.wide_manifest_digest() == original.wide_manifest_digest() &&
              !std::ranges::equal(same.wide_manifest_frame(), original.wide_manifest_frame()),
              "Unchanged bytes share a file but versioned manifest differs");
        for (std::size_t p = 0; p < same.wide_shard_page_count(); ++p) {
            auto src = original.read_wide_shard_page_bytes(p);
            auto dst = same.read_wide_shard_page_bytes(p);
            check(src && dst && src == dst, "Shared spool returns all original shard bytes");
        }

        auto changed = std::vector(corpus.begin(), corpus.end());
        ++changed.back().revision; // Lowest ID is on the first corpus page.
        edited_index.build_incremental(12, changed, &same, true, true, 1, 1);
        const auto new_slice = edited_index.wide_shard_spool_slice(0);
        const auto new_bytes = edited_index.read_wide_shard_page_bytes(0);
        check(new_slice && new_bytes && new_slice->fd != same_slice->fd && new_bytes != old_bytes &&
              original.read_wide_shard_page_bytes(0) == old_bytes,
              "Changed bytes use a distinct file without disturbing old readers");
        original = contracts::PublicSearchEngine{};
        check(same.read_wide_shard_page_bytes(0) == old_bytes &&
              edited_index.read_wide_shard_page_bytes(0) == new_bytes,
              "Old file remains readable through its remaining snapshot owner");

        ram.build_incremental(13, corpus, nullptr, true, true, 32 * 1024 * 1024, 1);
        spilled.build_incremental(14, corpus, &ram, true, true, 1, 1);
        check(!ram.wide_shard_spool_slice(0) && spilled.wide_shard_spool_slice(0) &&
              spilled.read_wide_shard_page_bytes(0) == old_bytes,
              "RAM to disk transition creates a compatible spool");
        wide_only.build_incremental(15, corpus, &same, false, true, 1, 1);
        contracts::PublicSearchEngine wide_only_next;
        wide_only_next.build_incremental(16, corpus, &wide_only, false, true, 1, 1);
        const auto wide_slice = wide_only.wide_shard_spool_slice(0);
        const auto wide_next_slice = wide_only_next.wide_shard_spool_slice(0);
        check(wide_slice && wide_next_slice && wide_slice->fd == wide_next_slice->fd &&
              wide_only_next.local_fspk_page_count() == 0 &&
              wide_only_next.read_wide_shard_page_bytes(0) == old_bytes,
              "Wide-only unchanged rebuild preserves identical file reuse");
        check(wide_only_next.build_stats().reused_fspk_pages == wide_only_next.wide_shard_page_count() &&
              wide_only_next.build_stats().wide_raw_restore_bytes == 0,
              "Wide-only unchanged rebuild skips encoding and staging spooled raw pages");

        const auto expect_wide_equal = [](const auto& fast, const auto& fresh) {
            check(fast.wide_shard_page_count() == fresh.wide_shard_page_count() &&
                  fast.wide_manifest_digest() == fresh.wide_manifest_digest() &&
                  std::ranges::equal(fast.wide_manifest_frame(), fresh.wide_manifest_frame()) &&
                  std::ranges::equal(fast.wide_manifest_frame_gzip(), fresh.wide_manifest_frame_gzip()),
                  "Wide manifest bytes and digest equal a fresh rebuild");
            for (std::size_t i = 0; i < fresh.wide_shard_page_count(); ++i) {
                auto reference = fresh.read_wide_shard_page_bytes(i);
                check(reference && fast.read_wide_shard_page_bytes(i) == reference &&
                      std::ranges::equal(fast.wide_shard_page_gzip(i), fresh.wide_shard_page_gzip(i)),
                      "Each wide shard and gzip representation match a fresh rebuild");
            }
        };
        contracts::PublicSearchEngine fresh, changed_wide, removed_wide, back_in_ram, restored_local;
        fresh.build_incremental(16, corpus, nullptr, false, true, 1, 1);
        expect_wide_equal(wide_only_next, fresh);
        wide_only = contracts::PublicSearchEngine{};
        check(wide_only_next.read_wide_shard_page_bytes(0) == old_bytes,
              "An unchanged wide-only reader owns its shared descriptor");
        changed_wide.build_incremental(17, changed, &wide_only_next, false, true, 1, 1);
        fresh.build_incremental(17, changed, nullptr, false, true, 1, 1);
        expect_wide_equal(changed_wide, fresh);
        const auto changed_slice = changed_wide.wide_shard_spool_slice(0);
        check(changed_slice && changed_slice->fd != wide_next_slice->fd &&
              changed_wide.build_stats().wide_raw_restore_bytes == 0,
              "An edited wide-only page uses a new file without staging unchanged raw pages");
        changed.pop_back();
        removed_wide.build_incremental(18, changed, &wide_only_next, false, true, 1, 1);
        fresh.build_incremental(18, changed, nullptr, false, true, 1, 1);
        expect_wide_equal(removed_wide, fresh);
        constexpr std::size_t ram_cap = 32 * 1024 * 1024;
        back_in_ram.build_incremental(19, corpus, &wide_only_next, false, true, ram_cap, 1);
        fresh.build_incremental(19, corpus, nullptr, false, true, ram_cap, 1);
        expect_wide_equal(back_in_ram, fresh);
        check(!back_in_ram.wide_shard_spool_slice(0) && back_in_ram.wide_shard_page(0) &&
              back_in_ram.build_stats().wide_raw_restore_bytes > 0,
              "A larger RAM budget restores resident wide pages");
        restored_local.build_incremental(20, corpus, &wide_only_next, true, true, 1, 1);
        fresh.build_incremental(20, corpus, nullptr, true, true, 1, 1);
        expect_wide_equal(restored_local, fresh);
        check(restored_local.local_fspk_page_count() == fresh.local_fspk_page_count() &&
              restored_local.local_fspk_page_count() > 0 &&
              restored_local.local_fspk_etag() == fresh.local_fspk_etag() &&
              restored_local.build_stats().wide_raw_restore_bytes > 0,
              "Enabling local again rebuilds its resident pages and aggregate digest");
        for (std::size_t i = 0; i < fresh.local_fspk_page_count(); ++i) {
            check(std::ranges::equal(restored_local.local_fspk_page_gzip(i), fresh.local_fspk_page_gzip(i)),
                  "Restored local gzip pages match a fresh build");
        }

        contracts::PublicSearchEngine local_from_ram;
        local_from_ram.build_incremental(20, corpus, &back_in_ram, true, true, ram_cap, 1);
        expect_wide_equal(local_from_ram, fresh);
        check(local_from_ram.build_stats().reused_fspk_pages == fresh.local_fspk_page_count() &&
              local_from_ram.local_fspk_etag() == fresh.local_fspk_etag(),
              "Restoring local after wide-only in RAM reuses raw pages and their digests");
        bool found_gzip = false;
        for (std::size_t i = 0; i < fresh.local_fspk_page_count(); ++i) {
            found_gzip |= !fresh.local_fspk_page_gzip(i).empty();
            check(std::ranges::equal(local_from_ram.local_fspk_page_gzip(i), fresh.local_fspk_page_gzip(i)),
                  "Restoring local after wide-only in RAM produces the canonical gzip");
        }
        check(found_gzip, "Wide-only RAM transition exercises a compressible page");
    }

    // Every indexed input invalidates independently, even when revision is
    // unchanged. Same-length body edits must compare contents, not size.
    std::array fields{docs[0], docs[1]};
    contracts::PublicSearchEngine fields_baseline;
    fields_baseline.build_incremental(1, fields, nullptr, true, true, 32 * 1024, 1);
    auto expect_search_reuse = [&](auto modify, bool expect_reuse) {
        auto changed = fields;
        modify(changed[0]);
        contracts::PublicSearchEngine warm, cold;
        warm.build_incremental(2, changed, &fields_baseline, true, true, 32 * 1024, 1);
        cold.build_incremental(2, changed, nullptr, true, true, 32 * 1024, 1);
        check(warm.build_stats().reused_docs == (expect_reuse ? 2uz : 1uz),
              "Search reuse tracks the exact indexed fields");
        // Compare serialized corpus bytes across layouts. Ranking parity
        // above compares serial and parallel runs with the same history.
        check_worker_parity(cold, warm, changed, 2, expect_reuse);
    };
    expect_search_reuse([](auto& a) { a.id += 10000; }, false);
    expect_search_reuse([](auto& a) { ++a.revision; }, false);
    expect_search_reuse([](auto& a) { ++a.published_generation; }, false);
    expect_search_reuse([](auto& a) { ++a.published_at_ms; }, false);
    expect_search_reuse([](auto& a) { ++a.category_id; }, false);
    expect_search_reuse([](auto& a) { a.category_name += " renamed"; }, false);
    expect_search_reuse([](auto& a) { replace_revision_title(a, std::string(a.title()) + " edited"); }, false);
    expect_search_reuse([](auto& a) {
        set_revision_text(a, std::string(a.title()), std::string(a.body_markdown()), std::string(a.summary()) + " edited");
    }, false);
    expect_search_reuse([](auto& a) {
        const auto prior = a.revision_text;
        replace_revision_body(a, std::string(a.body_markdown()));
        check(a.revision_text != prior && !prior->body_markdown.empty() &&
                  a.body_markdown().data() != prior->body_markdown.data() && a.body_markdown() == prior->body_markdown,
              "Equal revision text uses independent immutable owners");
    }, true);
    expect_search_reuse([](auto& a) {
        auto body = std::string(a.body_markdown());
        body.front() = 'Z';
        replace_revision_body(a, std::move(body));
    }, false);
    {
        contracts::PublishedArticleRecord retained;
        {
            contracts::PublishedArticleRecord original;
            set_revision_text(original, "Original title", "Original article body owned by two snapshots.", "Original summary");
            retained = original;
            check(retained.revision_text == original.revision_text, "Identical article copies share one revision text owner");
            set_revision_text(original, "Replacement title", "Replacement article body.", "Replacement summary");
            check(retained.revision_text != original.revision_text, "Replacing an article creates a separate revision text owner");
        }
        check(retained.title() == "Original title" && retained.body_markdown() == "Original article body owned by two snapshots." &&
                  retained.summary() == "Original summary",
              "Retained title, body, and summary survive replacement and destruction of the original");
    }
    expect_search_reuse([](auto& a) { ++a.tags.front().id; }, false);
    expect_search_reuse([](auto& a) { a.tags.front().name += " renamed"; }, false);
    expect_search_reuse([](auto& a) { a.tags.push_back({42, "new tag"}); }, false);

    std::cout << "  [PASS] Serial/parallel search parity (1500 docs cold, 64 changes incremental)\n";

    // 5. LSM bounded compaction trigger (>6 live segments by editing 7 distinct docs across generations)
    contracts::PublicSearchEngine prev_eng = std::move(eng2);
    auto cur_docs = docs2;
    bool saw_compaction = false;
    for (int g = 3; g <= 10; ++g) {
        const std::size_t target_idx = static_cast<std::size_t>(g);
        cur_docs[target_idx].revision = 2;
        replace_revision_title(cur_docs[target_idx], std::format("Compaction Edited Doc Gen {}", g));
        contracts::PublicSearchEngine next_eng;
        next_eng.build_incremental(g, cur_docs, &prev_eng, false, false);
        if (next_eng.build_stats().segment_count == 1) saw_compaction = true;
        prev_eng = std::move(next_eng);
    }
    check(saw_compaction, "LSM bounded physical compaction coalesces segments back to 1");
    auto after_compact = prev_eng.search_page("hypernova", std::nullopt, std::nullopt, false, 0, 10);
    check(after_compact.total_matches == 1 && after_compact.page_hits[0].article_id == 1501,
          "Post-compaction search accuracy preserved");

    {
        auto corpus = std::vector<contracts::PublishedArticleRecord>(96);
        for (std::size_t i = 0; i < corpus.size(); ++i) {
            corpus[i].id = static_cast<std::int32_t>(i + 1);
            set_revision_text(corpus[i], "Quantum engineering");
        }
        contracts::PublicSearchEngine base;
        base.build_incremental(1, corpus, nullptr, true, true, 1, 1);
        for (const auto edited : {32uz, 33uz}) {
            auto changed = corpus;
            // Include slots on both sides of the bitmap word boundary.
            for (auto& article : std::span(changed).subspan(48, edited)) {
                set_revision_text(article, "Hypernova engineering");
            }
            contracts::PublicSearchEngine warm;
            warm.build_incremental(2, changed, &base, true, true, 1, 1);
            check(warm.build_stats().segment_count == (edited == 32 ? 2uz : 1uz),
                  "Compaction triggers strictly above 25 percent tombstones");
            const auto quantum = warm.search_page("quantum", {}, {}, false, 0, 10);
            const auto hypernova = warm.search_page("hypernova", {}, {}, false, 0, 10);
            check(std::cmp_equal(quantum.total_matches, corpus.size() - edited) &&
                  std::cmp_equal(hypernova.total_matches, edited),
                  "Each term matches its live documents across the compaction boundary");
            if (edited == 33) {
                contracts::PublicSearchEngine cold;
                cold.build_incremental(2, changed, nullptr, true, true, 1, 1);
                check_worker_parity(cold, warm, changed, 2);
            }
        }
    }

    {
        std::array repeated_id{docs[0], docs[0]};
        replace_revision_title(repeated_id[0], "Quasar");
        replace_revision_title(repeated_id[1], "Pulsar");
        contracts::PublicSearchEngine base, warm;
        base.build_incremental(1, repeated_id, nullptr, false, false, 1, 1);
        warm.build_incremental(2, std::span(repeated_id).last(1), &base, false, false, 1, 1);
        check(warm.build_stats().reused_docs == 1 &&
              warm.search_page("quasar", {}, {}, false, 0, 10).total_matches == 1 &&
              warm.search_page("pulsar", {}, {}, false, 0, 10).total_matches == 1,
              "Reusing a repeated ID retains all its prior live slots");
    }

    std::cout << "  [PASS] Block-Max WAND (1500 docs), LSM Incremental + Compaction, FSPT v4 Delta & Disk-Spooled Wide Search\n";
}

void test_filtered_list_frame_cache() {
    using Cache = server::FilteredListFrameCache;
    Cache before;
    Cache after;
    const Cache::Key key{"archive|popular|fixture|0|0", 0, 20, {}, {}};
    check(!before.find(key) && !before.observe_miss(key), "single list query does not populate the cache");
    check(!before.find(key) && before.observe_miss(key), "repeat list query may populate the cache");
    const auto frame = before.add(key, {1});
    check(before.find(key) == frame, "cached list frame shares ownership");
    {
        auto admitted = before.try_borrow(key);
        check(admitted && admitted.frame() == frame.get() && admitted.frame()->size() == 1,
              "FilteredListFrameCache borrow hits the frame just admitted by add");
    }
    auto other = key;
    other.offset = 20;
    check(!before.find(other), "different list offset misses");
    other = key;
    other.size = 10;
    check(!before.find(other), "different page size misses");
    other = key;
    other.scope = "archive|popular|other|0|0";
    check(!before.find(other), "different filter misses");
    check(!after.find(key) && !after.observe_miss(key), "rebuilt snapshot starts with an empty list cache");
    check(before.find(key) == frame, "in-flight old snapshot retains its own frame");
    const Cache::Key gzip_key{"archive|popular|gzip-fixture|0|0", 0, 20, {}, {}};
    std::vector<std::uint8_t> compressible(2048, static_cast<std::uint8_t>('A'));
    const auto gzip_frame = before.add(gzip_key, std::vector<std::uint8_t>(compressible));
    check(gzip_frame && !before.gzip_resolved(gzip_key) && !before.find_gzip(gzip_key),
          "filtered list cache stores the raw frame before gzip preparation");
    before.prepare_gzip(gzip_key);
    const auto gzip = before.find_gzip(gzip_key);
    check(before.gzip_resolved(gzip_key) && gzip && gzip->size() + 64 < gzip_frame->size(),
          "filtered list cache retains one profitable gzip representation");
    before.prepare_gzip(gzip_key);
    check(before.find_gzip(gzip_key) == gzip, "filtered list gzip preparation is idempotent");
    {
        auto borrowed = before.try_borrow(gzip_key);
        check(borrowed && borrowed.frame() == gzip_frame.get() && borrowed.gzip_resolved() &&
              borrowed.gzip() == gzip.get(),
              "FilteredListFrameCache borrow returns the resident raw and gzip frames");
        Cache::Key collide = gzip_key;
        for (std::size_t offset = 1; offset < 4096; ++offset) {
            collide.offset = offset;
            if ((collide.hash() & (Cache::kNumSlots - 1)) == (gzip_key.hash() & (Cache::kNumSlots - 1))) break;
        }
        check((collide.hash() & (Cache::kNumSlots - 1)) == (gzip_key.hash() & (Cache::kNumSlots - 1)),
              "FilteredListFrameCache fixture finds a colliding replacement key");
        const auto replacement = before.add(collide, {7, 7, 7});
        check(!before.find(gzip_key) && before.find(collide) == replacement,
              "FilteredListFrameCache slot replacement hides the borrowed key from later lookups");
        check(borrowed.frame() && borrowed.frame()->size() == gzip_frame->size() &&
              borrowed.gzip() && borrowed.gzip()->size() == gzip->size(),
              "FilteredListFrameCache borrow keeps retired frame bytes alive through the RCU pin");
        check(!before.try_borrow(gzip_key), "FilteredListFrameCache borrow misses a replaced key");
    }
    std::cout << "  [PASS] Filtered list reuse, exact keys and snapshot isolation\n";
}

void test_tiered_caches_and_projections() {
    // 1. ColdArticleCache LRU + SingleFlight dedup
    server::ColdArticleCache cold(1024 * 1024);
    std::atomic<int> render_calls{0};
    {
        std::vector<std::jthread> ths;
        for (int i = 0; i < 8; ++i) {
            ths.emplace_back([&]() {
                auto art = cold.get_or_render(42, server::ArticleArtifactFormat::Aeds, [&]() {
                    render_calls.fetch_add(1, std::memory_order_relaxed);
                    std::this_thread::sleep_for(std::chrono::milliseconds(15));
                    auto a = std::make_shared<server::PublishedArticleArtifact>();
                    a->detail_aeds = {1, 2, 3, 4};
                    return a;
                });
                check(art && art->detail_aeds.size() == 4, "ColdArticleCache returned artifact");
            });
        }
    }
    check(render_calls.load() == 1, "ColdArticleCache SingleFlight collapsed 8 threads to 1 render");
    using Format = server::ArticleArtifactFormat;
    check(!cold.try_get_nonblocking(42, Format::Html), "AEDS hit does not populate the HTML entry");
    std::binary_semaphore aeds_started(0), release_aeds(0);
    std::jthread aeds([&] {
        (void)cold.get_or_render(43, Format::Aeds, [&] {
            aeds_started.release();
            release_aeds.acquire();
            auto result = std::make_shared<server::PublishedArticleArtifact>();
            result->detail_aeds = {1};
            return result;
        });
    });
    aeds_started.acquire();
    std::promise<bool> html_ready;
    auto html_result = html_ready.get_future();
    std::jthread html([&] {
        auto out = cold.get_or_render(43, Format::Html, [] {
            auto result = std::make_shared<server::PublishedArticleArtifact>();
            result->page_html = {2};
            return result;
        });
        html_ready.set_value(out && out->page_html == std::vector<std::uint8_t>{2});
    });
    const bool html_finished_independently = html_result.wait_for(std::chrono::seconds(2)) == std::future_status::ready;
    release_aeds.release();
    aeds.join();
    html.join();
    check(html_finished_independently && html_result.get() &&
          cold.try_get_nonblocking(43, Format::Aeds) && cold.try_get_nonblocking(43, Format::Html),
          "Cold HTML can finish while same-article AEDS is in flight; both are cached independently");


    // A render failure is not cached, and a subsequent attempt can publish normally.
    bool saw_render_failure = false;
    try {
        (void)cold.get_or_render(44, Format::Html, []() -> std::shared_ptr<const server::PublishedArticleArtifact> {
            throw std::runtime_error("cold fixture render failed");
        });
    } catch (const std::runtime_error& err) {
        saw_render_failure = std::string_view(err.what()) == "cold fixture render failed";
    }
    check(saw_render_failure && !cold.try_get_nonblocking(44, Format::Html),
          "Cold render failure reaches its caller without caching a result");

    constexpr int shard_step = static_cast<int>(server::ColdArticleCache::NumShards);
    server::ColdArticleCache tiny(server::ColdArticleCache::NumShards * 64 * 1024); // 64 KiB per shard
    auto render_sized = [](std::size_t bytes) {
        auto result = std::make_shared<server::PublishedArticleArtifact>();
        result->page_html.resize(bytes);
        return result;
    };
    const int id0 = 44;
    const int id1 = id0 + shard_step;
    const int id2 = id0 + 2 * shard_step;
    const int id3 = id0 + 3 * shard_step;
    const int id4 = id0 + 4 * shard_step;
    auto first = tiny.get_or_render(id0, Format::Html, [&] { return render_sized(20 * 1024); });
    (void)tiny.get_or_render(id1, Format::Html, [&] { return render_sized(20 * 1024); });
    auto pinned = tiny.get_or_render(id2, Format::Html, [&] { return render_sized(20 * 1024); });
    auto uncached = tiny.get_or_render(id3, Format::Html, [&] { return render_sized(64 * 1024); });
    check(uncached && !tiny.try_get_nonblocking(id3, Format::Html) &&
          tiny.try_get_nonblocking(id0, Format::Html) == first,
          "Oversized cold render is served without clearing the shard");
    auto newest = tiny.get_or_render(id4, Format::Html, [&] { return render_sized(40 * 1024); });
    check(newest && tiny.try_get_nonblocking(id4, Format::Html) == newest &&
          !tiny.try_get_nonblocking(id0, Format::Html) && !tiny.try_get_nonblocking(id1, Format::Html) &&
          tiny.try_get_nonblocking(id2, Format::Html) == pinned && first->page_html.size() == 20 * 1024,
          "Cold eviction honors the shard byte cap while existing response owners retain their buffers");

    const auto retried = cold.get_or_render(44, Format::Html, [&] { return render_sized(4); });
    check(retried && cold.try_get_nonblocking(44, Format::Html) == retried,
          "A failed cold render can be retried and cached");

    server::ColdArticleCache hashed(8 * 1024 * 1024);
    std::vector<int> same_shard;
    const auto shard_of = [](int id) {
        return static_cast<std::size_t>(static_cast<std::uint32_t>(id) * 2654435761u) &
            (server::ColdArticleCache::NumShards - 1);
    };
    const auto target_shard = shard_of(1000);
    for (int id = 1000; same_shard.size() < 48; ++id) {
        if (shard_of(id) == target_shard) same_shard.push_back(id);
    }
    for (int id : same_shard) {
        auto art = hashed.get_or_render(id, Format::Aeds, [&] {
            auto a = std::make_shared<server::PublishedArticleArtifact>();
            a->detail_aeds = {static_cast<std::uint8_t>(id), 2, 3, 4};
            return a;
        });
        check(art && hashed.try_get_nonblocking(id, Format::Aeds) == art,
              "Hashed cold-shard lookup returns the inserted article");
    }
    int missing_id = same_shard.back() + 1;
    while (shard_of(missing_id) != target_shard) ++missing_id;
    check(!hashed.try_get_nonblocking(missing_id, Format::Aeds),
          "Hashed cold-shard lookup misses an absent key");
    check(!hashed.try_get_nonblocking(same_shard.back(), Format::Html),
          "Hashed cold-shard lookup distinguishes artifact format");
    {
        server::ColdArticleCache borrow_cache(server::ColdArticleCache::NumShards * 64 * 1024);
        const int borrowed_id = 44;
        const auto borrowed_shard = shard_of(borrowed_id);
        auto render_sized = [](std::size_t bytes) {
            auto result = std::make_shared<server::PublishedArticleArtifact>();
            result->detail_aeds.assign(bytes, 9);
            return result;
        };
        (void)borrow_cache.get_or_render(borrowed_id, Format::Aeds, [&] { return render_sized(20 * 1024); });
        auto borrowed = borrow_cache.try_borrow_nonblocking(borrowed_id, Format::Aeds);
        check(borrowed && borrowed.get()->detail_aeds.size() == 20 * 1024 &&
              borrowed.get()->detail_aeds.front() == 9,
              "ColdArticleCache borrow returns the resident artifact");
        for (int extra = 0, id = borrowed_id + 1; extra < 8; ++id) {
            if (shard_of(id) != borrowed_shard) continue;
            (void)borrow_cache.get_or_render(id, Format::Aeds, [&] { return render_sized(20 * 1024); });
            ++extra;
        }
        check(!borrow_cache.try_get_nonblocking(borrowed_id, Format::Aeds),
              "ColdArticleCache evicts the borrowed key from later lookups");
        check(borrowed.get()->detail_aeds.size() == 20 * 1024 && borrowed.get()->detail_aeds.front() == 9,
              "ColdArticleCache borrow keeps retired artifact bytes alive through the RCU pin");
        check(!borrow_cache.try_borrow_nonblocking(borrowed_id, Format::Aeds),
              "ColdArticleCache borrow misses an evicted key");
    }


    // 2. RelatedReadingLru bounded eviction (MaxEntries = 256)
    server::RelatedReadingLru rlru;
    for (int i = 1; i <= 300; ++i) {
        rlru.put(i, std::make_shared<std::vector<std::uint8_t>>(16, static_cast<std::uint8_t>(i & 0xFF)));
    }
    check(rlru.get(1) == nullptr, "RelatedReadingLru evicted oldest entry past 256 cap");
    check(rlru.get(300) != nullptr, "RelatedReadingLru retained newest entry");
    {
        server::RelatedReadingLru concurrent;
        auto blob = std::make_shared<server::PrecompressedBlob>();
        blob->raw.assign(16, 7);
        concurrent.put_blob(7, blob);
        std::atomic<bool> reader_ready{false};
        std::atomic<bool> stop{false};
        std::atomic<int> hits{0};
        std::jthread reader([&] {
            reader_ready.store(true, std::memory_order_release);
            while (!stop.load(std::memory_order_acquire)) {
                if (concurrent.try_get_blob_nonblocking(7)) hits.fetch_add(1, std::memory_order_relaxed);
            }
        });
        const auto ready_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (!reader_ready.load(std::memory_order_acquire)) {
            check(std::chrono::steady_clock::now() < ready_deadline,
                  "RelatedReadingLru concurrent reader starts before bucket replacement");
            std::this_thread::yield();
        }
        const auto hit_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (hits.load(std::memory_order_relaxed) == 0) {
            check(std::chrono::steady_clock::now() < hit_deadline,
                  "RelatedReadingLru concurrent reader observes the resident key");
            std::this_thread::yield();
        }
        const int hits_before = hits.load(std::memory_order_relaxed);
        for (int i = 0; i < 2000; ++i) concurrent.put_blob(7, blob);
        const auto overlap_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (hits.load(std::memory_order_relaxed) <= hits_before) {
            check(std::chrono::steady_clock::now() < overlap_deadline,
                  "RelatedReadingLru concurrent reader continues through bucket replacement");
            std::this_thread::yield();
        }
        stop.store(true, std::memory_order_release);
        reader.join();
        check(hits.load(std::memory_order_relaxed) > hits_before && concurrent.get(7) != nullptr,
              "RelatedReadingLru wait-free readers survive concurrent bucket replacement");
    }
    {
        server::RelatedReadingLru borrowed;
        auto blob = std::make_shared<server::PrecompressedBlob>();
        blob->raw.assign(24, 9);
        borrowed.put_blob(11, blob);
        auto pin = borrowed.try_borrow_nonblocking(11);
        check(pin && pin.get()->raw.size() == 24 && pin.get()->raw.front() == 9,
              "RelatedReadingLru borrow returns the resident blob");
        for (int i = 100; i < 400; ++i) {
            auto next = std::make_shared<server::PrecompressedBlob>();
            next->raw.assign(8, static_cast<std::uint8_t>(i));
            borrowed.put_blob(i, next);
        }
        check(borrowed.get(11) == nullptr, "RelatedReadingLru evicts the borrowed key from later lookups");
        check(pin.get()->raw.size() == 24 && pin.get()->raw.front() == 9,
              "RelatedReadingLru borrow keeps retired blob bytes alive through the RCU pin");
        check(!borrowed.try_borrow_nonblocking(11), "RelatedReadingLru borrow misses an evicted key");
    }

    // 3. SessionProjection positive, negative, explicit digest & actor revocation
    server::SessionProjection sc;
    std::array<std::uint8_t, 48> d1{}, d2{}, d3{};
    d1[0] = 1; d2[0] = 2; d3[0] = 3;
    Uuid u1{}; u1.bytes[0] = 0xAA;
    server::AuthenticatedActor actor{};
    actor.uuid = u1;
    actor.handle_or_name = "alice";
    actor.expires_at_ms = unix_ms_now() + 60'000;
    actor.token_digest = d1;

    sc.store_positive(d1, actor, 15'000);
    auto r1 = sc.lookup(d1);
    check(r1.hit && r1.actor.has_value() && r1.actor->handle_or_name == "alice", "SessionProjection positive hit");

    sc.store_negative(d2, 5'000);
    auto r2 = sc.lookup(d2);
    check(r2.hit && !r2.actor.has_value(), "SessionProjection negative hit");

    sc.invalidate_digest(d1);
    check(!sc.lookup(d1).hit, "SessionProjection invalidate_digest immediate eviction");

    actor.token_digest = d3;
    sc.store_positive(d3, actor, 15'000);
    sc.invalidate_actor(u1, false);
    check(!sc.lookup(d3).hit, "SessionProjection invalidate_actor evicts all actor sessions");

    // 4. WebSocket shared pre-framed RFC 6455 binary frame builder
    auto ws_frame = http::WebSocketConnection::encode_binary_frame(wire::Aeds::empty_success_frame_view());
    check(ws_frame && ws_frame->size() == 2 + 20 && (*ws_frame)[0] == 0x82 && (*ws_frame)[1] == 20,
          "WebSocket encode_binary_frame RFC 6455 framing");

    std::cout << "  [PASS] Tiered ColdArticleCache SingleFlight, RelatedReadingLru, SessionProjection & Shared WS Frame\n";
}

void test_search_disk_spool_over_cap() {
    constexpr std::size_t wide_cap = 32uz * 1024 * 1024;
    contracts::PublishedArticleRecord seed{};
    seed.id = 1;
    seed.revision = 1;
    seed.published_generation = 1;
    seed.published_at_ms = 1730000000000LL;
    seed.category_id = 1;
    seed.category_name = "Systems";
    seed.tags = {{1, "cpp23"}};
    std::string body;
    for (int i = 0; i < 2400; ++i) body += std::format("token{} ", i % 96);
    std::vector<contracts::PublishedArticleRecord> corpus(9000, seed);
    for (std::size_t i = 0; i < corpus.size(); ++i) {
        corpus[i].id = static_cast<std::int32_t>(i + 1);
        corpus[i].published_generation = static_cast<std::int64_t>(i + 1);
        set_revision_text(corpus[i], "Over-Capacity Disk Spool Fixture", body,
                          "Exercises 64 MiB local and 32 MiB wide spool budgets.");
    }

    contracts::PublicSearchEngine base, unchanged;
    base.build_incremental(21, corpus, nullptr, true, true, wide_cap, 4);
    unchanged.build_incremental(22, corpus, &base, true, true, wide_cap, 4);
    check(base.local_fspk_page_count() == 0 && unchanged.local_fspk_page_count() == 0 &&
          unchanged.wide_shard_page_count() == base.wide_shard_page_count() &&
          unchanged.build_stats().reused_fspk_pages == unchanged.wide_shard_page_count() &&
          unchanged.build_stats().wide_raw_restore_bytes == 0 &&
          unchanged.wide_manifest_digest() == base.wide_manifest_digest() &&
          !std::ranges::equal(unchanged.wide_manifest_frame(), base.wide_manifest_frame()),
          "Default over-capacity rebuild skips all shard encoding but renews its manifest");
    std::size_t bytes = 0;
    for (std::size_t j = 0; j < base.wide_shard_page_count(); ++j) {
        const auto a = base.wide_shard_spool_slice(j);
        const auto b = unchanged.wide_shard_spool_slice(j);
        check(a && b && a->fd == b->fd && a->offset == b->offset && a->length == b->length &&
              unchanged.read_wide_shard_page_bytes(j) == base.read_wide_shard_page_bytes(j),
              "Default over-capacity rebuild keeps each file slice unchanged");
        bytes += a->length;
        const auto gzip = base.wide_shard_page_gzip(j);
        const auto raw = base.read_wide_shard_page_bytes(j);
        const auto plain = zip::gzip_decompress(gzip);
        check(!gzip.empty() && raw && plain && std::ranges::equal(*plain, *raw),
              "Over-capacity wide shards retain gzip that decompresses to the spooled page");
    }
    check(bytes > wire::limits::SearchCorpusTotalBytes, "Fixture exceeds local artifact byte cap");
    base = contracts::PublicSearchEngine{};

    auto stays_under_cap = std::span(corpus).first(8000);
    contracts::PublicSearchEngine smaller;
    smaller.build_incremental(23, stays_under_cap, &unchanged, true, true, wide_cap, 4);
    check(smaller.local_fspk_page_count() > 0 && smaller.wide_shard_spool_slice(0) &&
          smaller.wide_manifest_digest() != unchanged.wide_manifest_digest() &&
          smaller.build_stats().wide_raw_restore_bytes > 0,
          "Deleting enough docs restores local artifacts without dropping wide disk backing");
    const auto local_page_count = smaller.local_fspk_page_count();
    for (std::size_t j = 0; j < local_page_count; ++j) {
        const auto raw = smaller.local_fspk_page(j);
        auto from_disk = smaller.read_wide_shard_page_bytes(j);
        check(from_disk && std::ranges::equal(raw, *from_disk),
              "Restored local pages agree byte-for-byte with wide pages");
        if (j == 0 || j + 1 == local_page_count) {
            const auto gzip = smaller.local_fspk_page_gzip(j);
            const auto decoded = zip::gzip_decompress(gzip, raw.size());
            check(!gzip.empty() && decoded && std::ranges::equal(raw, *decoded),
                  "Restored local gzip agrees byte-for-byte with its raw page");
        }
    }

    const auto check_fresh_wide = [](const auto& incremental, const auto& fresh) {
        check(incremental.wide_shard_page_count() == fresh.wide_shard_page_count() &&
              incremental.wide_manifest_digest() == fresh.wide_manifest_digest() &&
              std::ranges::equal(incremental.wide_manifest_frame(), fresh.wide_manifest_frame()) &&
              std::ranges::equal(incremental.wide_manifest_frame_gzip(), fresh.wide_manifest_frame_gzip()),
              "Spool updates match a fresh wide manifest and its logical offsets");
        for (std::size_t j = 0; j < fresh.wide_shard_page_count(); ++j) {
            const auto raw = fresh.read_wide_shard_page_bytes(j);
            check(raw && incremental.read_wide_shard_page_bytes(j) == raw &&
                  incremental.wide_shard_page_sha256(j) == fresh.wide_shard_page_sha256(j),
                  "Spool updates match fresh shard bytes and digests");
        }
    };

    constexpr std::size_t docs_per_page = wire::limits::SearchIndexPageSize;
    const auto base_pages = unchanged.wide_shard_page_count();
    require(base_pages == corpus.size() / docs_per_page && base_pages > 2,
            "Spool edit fixture has full shards and multiple unchanged pages");
    const auto base_slice = unchanged.wide_shard_spool_slice(0);
    const auto original_first = unchanged.read_wide_shard_page_bytes(0);
    const auto original_second = unchanged.read_wide_shard_page_bytes(1);
    require(base_slice && original_first && original_second, "Read the unchanged spool before editing");
    const auto check_base_slices = [&](const auto& index, std::size_t first_retained) {
        check(index.local_fspk_page_count() == 0 && index.wide_shard_page_count() == base_pages &&
              index.build_stats().wide_raw_restore_bytes == 0,
              "Sparse edits keep the over-capacity corpus spooled without staging unchanged raw pages");
        for (std::size_t j = first_retained; j < base_pages; ++j) {
            const auto old_slice = unchanged.wide_shard_spool_slice(j);
            const auto slice = index.wide_shard_spool_slice(j);
            check(old_slice && slice && slice->fd == old_slice->fd &&
                  slice->offset == old_slice->offset && slice->length == old_slice->length,
                  "Unchanged wide pages retain their original file slices");
        }
    };

    smaller = contracts::PublicSearchEngine{};
    ++corpus.front().revision;
    contracts::PublicSearchEngine first_edit;
    first_edit.build_incremental(24, corpus, &unchanged, true, true, wide_cap, 4);
    const auto first_delta = first_edit.wide_shard_spool_slice(0);
    const auto edited_first = first_edit.read_wide_shard_page_bytes(0);
    require(first_delta && first_delta->fd != base_slice->fd && edited_first && edited_first != original_first,
            "First edited page uses a new file with different bytes");
    check_base_slices(first_edit, 1);

    ++corpus[docs_per_page].revision;
    contracts::PublicSearchEngine second_edit;
    second_edit.build_incremental(25, corpus, &first_edit, true, true, wide_cap, 4);
    const auto final_first = second_edit.wide_shard_spool_slice(0);
    const auto final_second = second_edit.wide_shard_spool_slice(1);
    const auto edited_second = second_edit.read_wide_shard_page_bytes(1);
    check(final_first && final_second && final_first->fd == final_second->fd &&
          final_second->fd != base_slice->fd && final_second->fd != first_delta->fd &&
          edited_second && edited_second != original_second,
          "Two edited pages share one new delta beside the original base file");
    check_base_slices(second_edit, 2);
    check(unchanged.read_wide_shard_page_bytes(0) == original_first &&
          unchanged.read_wide_shard_page_bytes(1) == original_second &&
          first_edit.read_wide_shard_page_bytes(0) == edited_first &&
          first_edit.read_wide_shard_page_bytes(1) == original_second,
          "Held predecessors keep both original and first-edited shard bytes");

    unchanged = contracts::PublicSearchEngine{};
    first_edit = contracts::PublicSearchEngine{};
    {
        contracts::PublicSearchEngine fresh;
        fresh.build_incremental(25, corpus, nullptr, true, true, wide_cap, 4);
        check_fresh_wide(second_edit, fresh);
    }
    second_edit = contracts::PublicSearchEngine{};

    // Keep a small spool while testing the threshold that consolidates its files.
    constexpr std::size_t small_spool_budget = 1;
    auto small = std::span(corpus).first(3 * docs_per_page);
    contracts::PublicSearchEngine small_base, small_delta, consolidated, fresh_small;
    small_base.build_incremental(26, small, nullptr, false, true, small_spool_budget, 4);
    require(small_base.wide_shard_page_count() == 3, "Consolidation fixture has three disk-backed shards");
    const auto retained = small_base.wide_shard_spool_slice(2);
    ++small.front().revision;
    small_delta.build_incremental(27, small, &small_base, false, true, small_spool_budget, 4);
    const auto small_changed = small_delta.wide_shard_spool_slice(0);
    const auto small_retained = small_delta.wide_shard_spool_slice(2);
    require(retained && small_changed && small_retained &&
            small_changed->fd != retained->fd && small_retained->fd == retained->fd,
            "A single edit retains the base for two of three shards");

    ++small[docs_per_page].revision;
    consolidated.build_incremental(28, small, &small_delta, false, true, small_spool_budget, 4);
    const auto compact = consolidated.wide_shard_spool_slice(0);
    require(compact && compact->fd != retained->fd && compact->fd != small_changed->fd,
            "The second edit consolidates the spool into one new file");
    for (std::size_t j = 1; j < 3; ++j) {
        const auto slice = consolidated.wide_shard_spool_slice(j);
        check(slice && slice->fd == compact->fd, "All consolidated shards use the same file");
    }
    fresh_small.build_incremental(28, small, nullptr, false, true, small_spool_budget, 4);
    check_fresh_wide(consolidated, fresh_small);
    check(consolidated.build_stats().wide_raw_restore_bytes == 0,
          "Spool consolidation copies surviving slices without staging their entire raw pages");
}

void test_phase32_cow_overlay_mutex_cache_md() {
    // 1. FastParkingMutex multi-threaded contention stress (8 threads x 20,000 updates + try_lock)
    {
        FastParkingMutex mu;
        std::uint64_t counter = 0;
        std::atomic<std::uint64_t> try_wins{0};
        constexpr int kThreads = 8;
        constexpr int kIters = 20000;
        {
            std::vector<std::jthread> workers;
            workers.reserve(kThreads);
            for (int t = 0; t < kThreads; ++t) {
                workers.emplace_back([&, t]() {
                    for (int i = 0; i < kIters; ++i) {
                        if (((i + t) & 7) == 0 && mu.try_lock()) {
                            ++counter;
                            try_wins.fetch_add(1, std::memory_order_relaxed);
                            mu.unlock();
                        } else {
                            std::lock_guard lk(mu);
                            ++counter;
                        }
                    }
                });
            }
        }
        require(counter == static_cast<std::uint64_t>(kThreads) * kIters,
                "FastParkingMutex preserves exact mutual exclusion under 8-thread contention");
    }

    // 2. TieredL2Cache fast_monotonic_ticks + multi-threaded striped stats + Wyhash TransparentStringHash
    {
        require(fast_monotonic_ticks_per_sec() > 0ULL, "fast_monotonic_ticks_per_sec is positive");
        const auto t0 = fast_monotonic_ticks();
        redis::TieredL2Cache cache(256, nullptr);
        cache.put("hot-key-0", "val-0", 120);
        cache.put("hot-key-1", "val-1", 120);
        constexpr int kThreads = 4;
        constexpr int kIters = 4000;
        {
            std::vector<std::jthread> readers;
            readers.reserve(kThreads);
            for (int t = 0; t < kThreads; ++t) {
                readers.emplace_back([&, t]() {
                    const std::string_view hit_k = (t & 1) ? "hot-key-1" : "hot-key-0";
                    const std::string_view expected = (t & 1) ? "val-1" : "val-0";
                    for (int i = 0; i < kIters; ++i) {
                        auto v = cache.get(hit_k);
                        require(v.has_value() && *v == expected, "TieredL2Cache concurrent hit returns exact value");
                    }
                    check(!cache.get("absent-key").has_value(), "TieredL2Cache miss returns nullopt");
                });
            }
        }
        cache.invalidate_local_only("hot-key-0");
        check(!cache.get("hot-key-0").has_value(), "TieredL2Cache invalidated key misses");
        const auto st = cache.stats();
        check(st.l1_hits == static_cast<std::uint64_t>(kThreads) * kIters, "Striped l1_hits sums exact total across threads");
        check(st.misses == static_cast<std::uint64_t>(kThreads) + 1ULL, "Striped misses sums exact total across threads");
        check(st.invalidations == 1ULL, "Striped invalidations sums exact total");
        check(fast_monotonic_ticks() >= t0, "fast_monotonic_ticks is monotonic non-decreasing");
    }

    // 3. SharedOverlayU32Map LSM CoW isolation + >256 delta compaction + parity against cold build
    {
        std::vector<contracts::PublishedArticleRecord> docs(320);
        for (std::size_t i = 0; i < docs.size(); ++i) {
            docs[i].id = static_cast<std::int32_t>(320 - i);
            docs[i].revision = 1;
            docs[i].published_generation = docs[i].id;
            docs[i].published_at_ms = 1730000000000LL - static_cast<std::int64_t>(i) * 1000LL;
            set_revision_text(docs[i],
                              std::format("Overlay Article {}", i),
                              std::format("alphabase{} sharedword commonbody", i),
                              "summary");
        }
        contracts::PublicSearchEngine prev;
        prev.build_incremental(1, docs, nullptr, false, false);

        // Update doc 0 -> verify prev remains isolated while cur sees new term & drops old term
        docs[0].revision = 2;
        replace_revision_body(docs[0], "betaupdated0 sharedword commonbody");
        contracts::PublicSearchEngine cur;
        cur.build_incremental(2, docs, &prev, false, false);
        check(prev.search_page("alphabase0", std::nullopt, std::nullopt, false, 0, 10).total_matches == 1,
              "Previous generation CoW base remains immutable after incremental fork");
        check(cur.search_page("alphabase0", std::nullopt, std::nullopt, false, 0, 10).total_matches == 0,
              "Updated generation drops removed term via overlay decrement");
        check(cur.search_page("betaupdated0", std::nullopt, std::nullopt, false, 0, 10).total_matches == 1,
              "Updated generation indexes new term via 1-doc fast path & overlay increment");

        // Push >260 unique term deltas across incremental steps to trigger SharedOverlayU32Map auto-compaction
        contracts::PublicSearchEngine rolling = std::move(cur);
        for (int step = 0; step < 6; ++step) {
            for (int k = 0; k < 55; ++k) {
                const std::size_t idx = static_cast<std::size_t>(step * 55 + k);
                if (idx >= docs.size()) break;
                docs[idx].revision += 1;
                replace_revision_body(docs[idx], std::format("gammastep{}doc{} sharedword", step, idx));
            }
            contracts::PublicSearchEngine nxt;
            nxt.build_incremental(3 + step, docs, &rolling, false, false);
            rolling = std::move(nxt);
        }
        // Delete 2 docs, prepend 1 new doc to stress positional segment-0 cursor
        docs.erase(docs.begin() + 10);
        docs.erase(docs.begin() + 50);
        contracts::PublishedArticleRecord prepended{};
        prepended.id = 9999;
        prepended.revision = 1;
        prepended.published_generation = 9999;
        prepended.published_at_ms = 1740000000000LL;
        set_revision_text(prepended, "Prepended Fresh", "deltaprependedunique sharedword", "summary");
        docs.insert(docs.begin(), std::move(prepended));

        contracts::PublicSearchEngine final_inc;
        final_inc.build_incremental(20, docs, &rolling, false, false);
        contracts::PublicSearchEngine cold_ref;
        cold_ref.build(20, docs, false, false);

        for (std::string_view q : {"deltaprependedunique", "gammastep0doc5", "gammastep4doc240", "sharedword", "alphabase0"}) {
            const auto inc_r = final_inc.search_page(q, std::nullopt, std::nullopt, false, 0, 20);
            const auto col_r = cold_ref.search_page(q, std::nullopt, std::nullopt, false, 0, 20);
            require(inc_r.total_matches == col_r.total_matches, "Incremental CoW overlay matches cold build total_matches");
            require(inc_r.page_hits.size() == col_r.page_hits.size(), "Incremental CoW overlay matches cold build hit count");
        }
    }

    // 4. In-place JSON Array/Object parsing & SIMD double-delimiter Markdown edge cases
    {
        const std::string raw = R"({"arr":[1,{"k":"v","nested":[true,false,null,-42,3.25]},[],"tail"],"empty":{}})";
        auto parsed = json::parse(raw);
        require(parsed.has_value(), "Nested in-place JSON array/object parses cleanly");
        check(json::stringify(*parsed) == raw, "In-place JSON roundtrips identically");

        const std::string md = "A **bold *and* text** with ~~strike~~, $$a+b$$, $x$, unmatched **tail and ~~end\n\n"
                               "| Col1 | Col2 |\n| --- | --- |\n| `c1` | [lnk](/ok) |\n";
        const std::string html = markdown::render_safe_html(md);
        check(html.find("<strong>bold <em>and</em> text</strong>") != std::string::npos, "SIMD ** strong delimiter exact");
        check(html.find("<del>strike</del>") != std::string::npos, "SIMD ~~ del delimiter exact");
        check(html.find("<span class=\"fsus-math-display\">a+b</span>") != std::string::npos, "SIMD $$ display math exact");
        check(html.find("<span class=\"fsus-math-inline\">x</span>") != std::string::npos, "SIMD $ inline math exact");
        check(html.find("<table><thead><tr><th>Col1</th><th>Col2</th></tr></thead><tbody><tr><td><code>c1</code></td>") != std::string::npos,
              "SIMD | GFM table render exact");
    }
    std::cout << "  [PASS] Phase 32 FastParkingMutex, CoW LSM Overlay, Tick-TTL Cache, In-Place JSON & SIMD Markdown\n";
}

const fsus::test::Registrar reg_wand_lsm{"search", "wand_lsm_fspt_wide", fsus::test::Tier::Fast, test_wand_lsm_fspt_and_disk_spooled_wide_search};
const fsus::test::Registrar reg_ranked_blocks{"search", "ranked_blocks", fsus::test::Tier::Fast, test_live_search_ranked_blocks};
const fsus::test::Registrar reg_two_term_latest{"search", "two_term_latest_exact_suffix", fsus::test::Tier::Fast, test_two_term_latest_exact_suffix};
const fsus::test::Registrar reg_over_cap{"search", "disk_spool_over_cap", fsus::test::Tier::Full, test_search_disk_spool_over_cap};
const fsus::test::Registrar reg_filtered_cache{"cache", "filtered_list_frame", fsus::test::Tier::Fast, test_filtered_list_frame_cache};
const fsus::test::Registrar reg_tiered_cache{"cache", "tiered_and_projections", fsus::test::Tier::Fast, test_tiered_caches_and_projections};
const fsus::test::Registrar reg_phase32{"search", "phase32_cow_overlay_mutex_cache_md", fsus::test::Tier::Fast, test_phase32_cow_overlay_mutex_cache_md};

} // namespace
