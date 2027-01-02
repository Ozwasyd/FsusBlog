module fsus.server.context;

import std;
import fsus.types;
import fsus.sys;
import fsus.crypto;
import fsus.zip;
import fsus.json;
import fsus.image;
import fsus.aeds;
import fsus.contracts;
import fsus.pg;
import fsus.http;

namespace fsus::server {

namespace {

template <typename Guard>
void attach_rcu_owner(const http::Request&, http::Response& resp, Guard& guard) noexcept {
    resp.rcu_pin = guard.detach_pin();
}

template <typename Guard>
[[nodiscard]] http::Response make_aeds_borrowed(
    const http::Request&, Guard& guard, std::span<const std::uint8_t> raw, int status = 200) {
    return http::Response::aeds_shared_pinned(guard.detach_pin(), raw, status);
}

template <typename Guard>
[[nodiscard]] http::Response make_aeds_borrowed_gz(
    const http::Request&, Guard& guard,
    std::span<const std::uint8_t> raw, std::span<const std::uint8_t> gz, int status = 200) {
    return http::Response::aeds_shared_gz_pinned(guard.detach_pin(), raw, gz, status);
}

template <typename Guard>
[[nodiscard]] http::Response make_html_borrowed(
    const http::Request&, Guard& guard, std::span<const std::uint8_t> raw, int status = 200) {
    return http::Response::html_shared_pinned(guard.detach_pin(), raw, status);
}

template <typename Guard>
[[nodiscard]] http::Response make_html_borrowed_gz(
    const http::Request&, Guard& guard,
    std::span<const std::uint8_t> raw, std::span<const std::uint8_t> gz, int status = 200) {
    return http::Response::html_shared_gz_pinned(guard.detach_pin(), raw, gz, status);
}

[[nodiscard]] const PrecompressedBlob* find_site_page_blob(
    const SitePagesProjection::BlobMap& blobs, std::string_view slug) noexcept {
    const auto it = blobs.find(slug);
    return it == blobs.end() ? nullptr : &it->second;
}

template<class MakeResponse>
http::Response defer_article_response(ColdArticleCache::WaitRegistration wait,
                                      const std::shared_ptr<const PublicSnapshot>& snapshot,
                                      Publications& pubs, MakeResponse make) {
    http::Response pending;
    pending.ensure_cold().deferred_registration = std::make_shared<http::Response::DeferredRegistration>(
        [wait = std::move(wait), weak = std::weak_ptr(snapshot), &pubs, make](http::Response::DeferredReply reply) {
            wait([reply = std::move(reply), weak, &pubs, make](ColdArticleCache::Artifact artifact, std::exception_ptr error) {
                http::Response out;
                if (!error) {
                    try {
                        auto snap = weak.lock();
                        if (!artifact || !snap) throw PublicUnavailableError();
                        pubs.require_same(snap);
                        out = make(*snap, std::move(artifact));
                    } catch (...) {
                        error = std::current_exception();
                    }
                }
                reply(std::move(out), error);
            });
        });
    return pending;
}

using ListCursor = crypto::SignedCursor<16, std::uint32_t, std::int32_t, std::int64_t, std::int32_t>;
using SearchCursor = crypto::SignedCursor<16, std::int64_t, std::int32_t, std::array<std::uint8_t, 48>>;

[[nodiscard]] std::string make_list_cursor(
    const std::array<std::uint8_t, 48>& key,
    std::int64_t generation,
    std::string_view scope,
    std::int32_t offset) {
    return ListCursor::encode_scoped(
        key, scope, wire::layouts::ArticleListCursorMagic,
        static_cast<std::int32_t>(wire::layouts::ArticleListCursorVersion), generation, offset);
}

[[nodiscard]] std::string make_search_cursor(
    const std::array<std::uint8_t, 48>& key,
    std::int64_t generation,
    std::string_view query,
    std::string_view sort_mode,
    std::int32_t offset) {
    crypto::Sha384 sha;
    sha.update(as_bytes(sort_mode));
    const std::uint8_t sep = static_cast<std::uint8_t>('|');
    sha.update(std::span<const std::uint8_t>(&sep, 1));
    sha.update(as_bytes(query));
    auto qhash = sha.finalize();
    return SearchCursor::encode(key, generation, offset, qhash);
}

enum class SearchCursorError : std::uint8_t { Ok, Invalid, Mismatch, Conflict, BadOffset };

[[nodiscard]] SearchCursorError try_verify_search_cursor(
    const std::array<std::uint8_t, 48>& key,
    std::string_view token,
    std::int64_t expected_gen,
    std::string_view query,
    std::string_view sort_mode,
    std::int32_t& out_offset) noexcept {
    auto fields = SearchCursor::decode(key, token);
    if (!fields) return SearchCursorError::Invalid;
    auto [gen, offset, qhash] = *fields;
    crypto::Sha384 sha;
    sha.update(as_bytes(sort_mode));
    const std::uint8_t sep = static_cast<std::uint8_t>('|');
    sha.update(std::span<const std::uint8_t>(&sep, 1));
    sha.update(as_bytes(query));
    auto expected_hash = sha.finalize();
    if (!crypto::fixed_time_equals(qhash, expected_hash)) return SearchCursorError::Mismatch;
    if (gen != expected_gen) return SearchCursorError::Conflict;
    if (offset < 0) return SearchCursorError::BadOffset;
    out_offset = offset;
    return SearchCursorError::Ok;
}

[[nodiscard]] http::Response make_fast_aeds_error(
    const http::Request& req, int status, std::string_view msg, std::string_view details = {}) {
    auto resp = http::Response::aeds_error(status, msg, details, req.trace_id);
    resp.set_no_store();
    if (status == 503 || status == 429) resp.set_header("Retry-After", "1");
    return resp;
}

[[nodiscard]] http::Response make_unavailable_error(const http::Request& req) {
    return make_fast_aeds_error(req, 503, "This operation is temporarily unavailable.", "temporarily_unavailable");
}

[[nodiscard]] http::Response make_unavailable_text_error() {
    auto resp = http::Response::text("This operation is temporarily unavailable.", 503);
    resp.set_no_store();
    resp.set_header("Retry-After", "1");
    return resp;
}

enum class FastQueryResult : std::uint8_t { Missing, Ok, Duplicate, TooLong };

[[nodiscard]] FastQueryResult try_query_bounded_fast(
    const http::Request& req, std::string_view name, std::size_t max_chars, std::string_view& out) noexcept {
    if (req.query_params.empty()) [[likely]] return FastQueryResult::Missing;
    bool found = false;
    for (std::size_t i = 0; i < req.query_params.size(); ++i) {
        if (req.query_params.key(i, req.raw_query) == name) {
            const auto v = req.query_params.value(i, req.raw_query);
            if (found) return FastQueryResult::Duplicate;
            if (utf8_codepoints(v) > max_chars) return FastQueryResult::TooLong;
            out = v;
            found = true;
        }
    }
    return found ? FastQueryResult::Ok : FastQueryResult::Missing;
}

[[nodiscard]] std::optional<http::Response> query_result_to_error(
    const http::Request& req, FastQueryResult r) {
    if (r == FastQueryResult::Duplicate) return make_fast_aeds_error(req, 400, "Duplicate query parameter.");
    if (r == FastQueryResult::TooLong) return make_fast_aeds_error(req, 400, "Query parameter exceeds length limit.");
    return std::nullopt;
}

[[nodiscard]] bool is_base64url_sv(std::string_view s) noexcept {
    for (char c : s) {
        const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                        (c >= '0' && c <= '9') || c == '-' || c == '_';
        if (!ok) return false;
    }
    return true;
}

[[nodiscard]] http::Response serve_article_list(
    ServerRuntimeContext& runtime,
    const http::Request& req,
    std::string_view scope_tag,
    int page,
    int size,
    std::optional<std::int32_t> filter_cat,
    std::optional<std::int32_t> filter_tag) {
    if (page < 1 || page > 10000 || size < 1 || size > 100) {
        return make_fast_aeds_error(req, 400, "Invalid article pagination parameters.");
    }
    auto guard = runtime.publications.current_guard();
    if (!guard) [[unlikely]] return make_unavailable_error(req);
    const PublicSnapshot* snap = guard.get();

    std::string_view kw_sv;
    const auto kw_res = try_query_bounded_fast(req, "keyword", 256, kw_sv);
    if (auto err = query_result_to_error(req, kw_res)) return std::move(*err);
    const bool has_kw = (kw_res == FastQueryResult::Ok && !kw_sv.empty());

    std::string_view sort_mode = "latest";
    std::string_view sort_sv;
    const auto sort_res = try_query_bounded_fast(req, "sort", 20, sort_sv);
    if (auto err = query_result_to_error(req, sort_res)) return std::move(*err);
    if (sort_res == FastQueryResult::Ok) sort_mode = sort_sv;
    if (sort_mode != "latest" && sort_mode != "popular" && sort_mode != "oldest") {
        return make_fast_aeds_error(req, 400, "Invalid article sort mode.");
    }

    std::string_view cursor_sv;
    const auto cur_res = try_query_bounded_fast(req, "cursor", wire::layouts::ArticleListCursorMaxBytes, cursor_sv);
    if (auto err = query_result_to_error(req, cur_res)) return std::move(*err);
    const bool has_cursor = (cur_res == FastQueryResult::Ok && !cursor_sv.empty());
    if (has_cursor && !is_base64url_sv(cursor_sv)) {
        return make_fast_aeds_error(req, 400, "Invalid article cursor.", "article_cursor_invalid");
    }

    // 1. Zero-copy Pre-Encoded Hot Page Fast Path (Home10 / Home20 / Archive10 — V2 PublicListProjection parity!)
    if (page == 1 && !has_cursor && !has_kw &&
        !filter_cat && !filter_tag && sort_mode == "latest") {
        const PublicSnapshot::ListPages* pages = nullptr;
        if (scope_tag == "home" && size == 10) pages = &snap->preencoded_home_10_pages;
        else if (scope_tag == "home" && size == 20) pages = &snap->preencoded_home_20_pages;
        else if (scope_tag == "archive" && size == 10) pages = &snap->preencoded_archive_10_pages;
        else if (scope_tag == "archive" && size == 20) pages = &snap->preencoded_archive_20_pages;
        if (pages && !pages->empty() && pages->front() && !pages->front()->raw.empty()) {
            const auto& hot_blob = pages->front();
            if (!runtime.publications.is_current_raw(snap)) [[unlikely]] return make_unavailable_error(req);
            auto resp = make_aeds_borrowed_gz(req, guard, hot_blob->raw, hot_blob->gzip);
            resp.set_header(wire::headers::SearchIndexGeneration, snap->generation_header);
            return resp;
        }
    }

    const bool popular = sort_mode == "popular";
    const bool oldest = sort_mode == "oldest";
    const bool single_taxonomy = filter_cat.has_value() != filter_tag.has_value();
    const bool direct_taxonomy = !has_kw && !popular && single_taxonomy;
    const bool direct = direct_taxonomy || (!has_kw && !filter_cat && !filter_tag &&
        (!popular || snap->popular_article_order.size() == snap->articles.size()));
    const bool large_reactor_list = req.on_reactor_thread && snap->articles.size() > 64;

    char scope_buf[512];
    std::string full_scope_heap;
    std::string_view full_scope_sv;
    bool scope_built = false;
    auto get_full_scope = [&]() -> std::string_view {
        if (scope_built) return full_scope_sv;
        scope_built = true;
        const std::string_view kw_part = has_kw ? kw_sv : std::string_view{};
        const std::size_t max_needed = scope_tag.size() + sort_mode.size() + kw_part.size() + 32;
        if (max_needed <= sizeof(scope_buf)) [[likely]] {
            char* p = scope_buf;
            std::memcpy(p, scope_tag.data(), scope_tag.size()); p += scope_tag.size();
            *p++ = '|';
            std::memcpy(p, sort_mode.data(), sort_mode.size()); p += sort_mode.size();
            *p++ = '|';
            if (!kw_part.empty()) { std::memcpy(p, kw_part.data(), kw_part.size()); p += kw_part.size(); }
            *p++ = '|';
            p = std::to_chars(p, scope_buf + sizeof(scope_buf), filter_cat.value_or(0)).ptr;
            *p++ = '|';
            p = std::to_chars(p, scope_buf + sizeof(scope_buf), filter_tag.value_or(0)).ptr;
            full_scope_sv = std::string_view(scope_buf, static_cast<std::size_t>(p - scope_buf));
        } else {
            full_scope_heap = std::format("{}|{}|{}|{}|{}",
                scope_tag, sort_mode, kw_part, filter_cat.value_or(0), filter_tag.value_or(0));
            full_scope_sv = full_scope_heap;
        }
        return full_scope_sv;
    };

    std::size_t start_idx = static_cast<std::size_t>(page - 1) * static_cast<std::size_t>(size);
    if (has_cursor) {
        auto fields = ListCursor::decode_scoped(runtime.cursor_key, cursor_sv, get_full_scope());
        if (!fields) return make_fast_aeds_error(req, 400, "Invalid pagination cursor.");
        auto [magic, ver, gen, offset] = *fields;
        if (magic != wire::layouts::ArticleListCursorMagic ||
            ver != static_cast<std::int32_t>(wire::layouts::ArticleListCursorVersion)) {
            return make_fast_aeds_error(req, 400, "Invalid pagination cursor version.");
        }
        if (gen != snap->generation) {
            return make_fast_aeds_error(req, 409, "The public articles changed. Reload from page 1.");
        }
        if (offset < 0) return make_fast_aeds_error(req, 400, "Invalid cursor offset.");
        start_idx = static_cast<std::size_t>(offset);
    }

    if (!has_kw && !filter_cat && !filter_tag && sort_mode == "latest" && size == 10 &&
        start_idx % 10 == 0 && (scope_tag == "home" || scope_tag == "archive")) {
        const auto& pages = scope_tag == "home"
            ? snap->preencoded_home_10_pages : snap->preencoded_archive_10_pages;
        const std::size_t page_index = start_idx / 10;
        if (page_index < pages.size() && pages[page_index] && !pages[page_index]->raw.empty()) {
            if (!runtime.publications.is_current_raw(snap)) [[unlikely]] return make_unavailable_error(req);
            auto resp = make_aeds_borrowed_gz(req, guard, pages[page_index]->raw, pages[page_index]->gzip);
            resp.set_header(wire::headers::SearchIndexGeneration, snap->generation_header);
            return resp;
        }
    }

    if (!has_kw && !filter_cat && !filter_tag && sort_mode == "latest" && size == 20 &&
        start_idx % 20 == 0 && (scope_tag == "home" || scope_tag == "archive")) {
        const auto& pages = scope_tag == "home"
            ? snap->preencoded_home_20_pages : snap->preencoded_archive_20_pages;
        const std::size_t page_index = start_idx / 20;
        if (page_index < pages.size() && pages[page_index] && !pages[page_index]->raw.empty()) {
            if (!runtime.publications.is_current_raw(snap)) [[unlikely]] return make_unavailable_error(req);
            auto resp = make_aeds_borrowed_gz(req, guard, pages[page_index]->raw, pages[page_index]->gzip);
            resp.set_header(wire::headers::SearchIndexGeneration, snap->generation_header);
            return resp;
        }
    }

    if (!has_kw && sort_mode == "latest" && size == 10 && start_idx % 10 == 0 &&
        (filter_cat.has_value() != filter_tag.has_value())) {
        const PublicSnapshot::ListPages* pages = nullptr;
        if (filter_cat) {
            if (auto it = snap->category_index_by_id.find(*filter_cat); it != snap->category_index_by_id.end() &&
                it->second < snap->preencoded_category_10_pages.size()) {
                pages = &snap->preencoded_category_10_pages[it->second];
            }
        } else if (auto it = snap->tag_index_by_id.find(*filter_tag); it != snap->tag_index_by_id.end() &&
                   it->second < snap->preencoded_tag_10_pages.size()) {
            pages = &snap->preencoded_tag_10_pages[it->second];
        }
        const std::size_t page_index = start_idx / 10;
        if (pages && page_index < pages->size() && (*pages)[page_index] && !(*pages)[page_index]->raw.empty()) {
            if (!runtime.publications.is_current_raw(snap)) [[unlikely]] return make_unavailable_error(req);
            auto resp = make_aeds_borrowed_gz(req, guard, (*pages)[page_index]->raw, (*pages)[page_index]->gzip);
            resp.set_header(wire::headers::SearchIndexGeneration, snap->generation_header);
            return resp;
        }
    }

    auto finish = [&](http::Response resp) {
        if (!runtime.publications.is_current_raw(snap)) [[unlikely]] return make_unavailable_error(req);
        resp.set_header(wire::headers::SearchIndexGeneration, snap->generation_header);
        return resp;
    };
    const bool reuse = snap->articles.size() > 64 &&
        (has_kw || filter_cat || filter_tag);
    FilteredListFrameCache::Key cache_key{};
    if (reuse) {
        cache_key = FilteredListFrameCache::Key{get_full_scope(), start_idx, size, filter_cat, filter_tag};
        if (auto borrowed = snap->filtered_list_frames.try_borrow(cache_key)) {
            const auto* frame = borrowed.frame();
            const bool wants_gzip = req.method == http::Method::Get && req.accepts_gzip() &&
                http::dynamic_gzip_size_eligible(frame->size());
            if (wants_gzip && !borrowed.gzip_resolved()) {
                if (req.on_reactor_thread) return http::Response::defer_to_work_pool();
                snap->filtered_list_frames.prepare_gzip(cache_key);
                borrowed = snap->filtered_list_frames.try_borrow(cache_key);
                if (!borrowed) return make_unavailable_error(req);
                frame = borrowed.frame();
            }
            const auto* gzip = wants_gzip ? borrowed.gzip() : nullptr;
            auto resp = !gzip
                ? http::Response::aeds_shared_pinned(borrowed.detach_pin(), *frame)
                : http::Response::aeds_shared_gz_pinned(borrowed.detach_pin(), *frame, *gzip);
            resp.allow_dynamic_gzip = false;
            return finish(std::move(resp));
        }
    }

    if (large_reactor_list && !direct) return http::Response::defer_to_work_pool();

    std::span<const std::uint32_t> order;
    if (single_taxonomy && !popular) {
        const auto& positions = filter_cat ? snap->articles_by_category : snap->articles_by_tag;
        const auto id = filter_cat ? *filter_cat : *filter_tag;
        if (auto it = positions.find(id); it != positions.end()) order = it->second;
    } else if (direct && popular) {
        order = snap->popular_article_order;
    }

    std::vector<const contracts::PublishedArticleRecord*> filtered;
    if (!direct) {
        auto matches_kw = [&](const contracts::PublishedArticleRecord& a) noexcept {
            return !has_kw || a.title().contains(kw_sv) || a.summary().contains(kw_sv);
        };

        if (has_kw && !filter_cat && !filter_tag &&
            snap->article_literal_text.size() == snap->articles.size()) {
            filtered.reserve(snap->articles.size());
            const auto append_matches = [&](const auto& slots) {
                for (const auto slot : slots) {
                    const auto& text = snap->article_literal_text[slot];
                    if (text.title.contains(kw_sv) || text.summary.contains(kw_sv)) {
                        filtered.push_back(&snap->articles[slot]);
                    }
                }
            };
            if (popular && !snap->popular_article_order.empty()) {
                append_matches(snap->popular_article_order);
            } else {
                append_matches(std::views::iota(std::size_t{0}, snap->articles.size()));
            }
        } else if (single_taxonomy && !popular) {
            filtered.reserve(order.size());
            for (const auto idx : order) {
                const auto& article = snap->articles[idx];
                if (matches_kw(article)) filtered.push_back(&article);
            }
        } else if (popular && !snap->popular_article_order.empty()) {
            filtered.reserve(snap->popular_article_order.size());
            for (std::uint32_t idx : snap->popular_article_order) {
                const auto& a = snap->articles[idx];
                if (filter_cat && a.category_id != *filter_cat) continue;
                if (filter_tag) {
                    bool has_t = false;
                    for (const auto& tg : a.tags) if (tg.id == *filter_tag) { has_t = true; break; }
                    if (!has_t) continue;
                }
                if (matches_kw(a)) filtered.push_back(&a);
            }
        } else {
            filtered.reserve(snap->articles.size());
            for (const auto& a : snap->articles) {
                if (filter_cat && a.category_id != *filter_cat) continue;
                if (filter_tag) {
                    bool has_t = false;
                    for (const auto& tg : a.tags) if (tg.id == *filter_tag) { has_t = true; break; }
                    if (!has_t) continue;
                }
                if (matches_kw(a)) filtered.push_back(&a);
            }
        }

        if (popular && snap->popular_article_order.empty()) {
            std::sort(filtered.begin(), filtered.end(), [](const auto* x, const auto* y) {
                if (x->views != y->views) return x->views > y->views;
                return x->id > y->id;
            });
        }
        if (oldest) {
            std::reverse(filtered.begin(), filtered.end());
        }
    }

    const std::size_t direct_total = direct_taxonomy ? order.size() : snap->articles.size();
    const std::size_t total = direct ? direct_total : filtered.size();
    std::array<const contracts::PublishedArticleRecord*, 100> page_ptrs;
    std::span<const contracts::PublishedArticleRecord* const> slice{};
    std::string next_cursor;
    if (start_idx < total) {
        const std::size_t count = std::min<std::size_t>(static_cast<std::size_t>(size), total - start_idx);
        if (direct) {
            // Leave room for the list envelope and cursor below the reactor gzip cutoff.
            constexpr std::size_t kInlineRecordBytes = 7 * 1024;
            std::size_t record_bytes = 0;
            for (std::size_t i = 0; i < count; ++i) {
                auto idx = start_idx + i;
                if (oldest) idx = total - 1 - idx;
                const auto& article = snap->articles[order.empty() ? idx : order[idx]];
                page_ptrs[i] = &article;
                if (large_reactor_list) {
                    record_bytes += wire::layouts::ArticleListRecordSizeCurrent + article.title().size() + article.summary().size();
                    if (article.category_id > 0) record_bytes += article.category_name.size();
                    for (const auto& tag : article.tags) record_bytes += wire::layouts::ArticleTagRecordSize + tag.name.size();
                    if (record_bytes > kInlineRecordBytes) return http::Response::defer_to_work_pool();
                }
            }
            slice = std::span(page_ptrs).first(count);
        } else {
            slice = std::span<const contracts::PublishedArticleRecord* const>(filtered.data() + start_idx, count);
        }
        if (start_idx + count < total) {
            next_cursor = make_list_cursor(
                runtime.cursor_key, snap->generation, get_full_scope(),
                static_cast<std::int32_t>(start_idx + count));
        }
    }

    // Record a miss only after determining where the page can be encoded.
    const bool admit = reuse && snap->filtered_list_frames.observe_miss(cache_key);
    if (admit && large_reactor_list) return http::Response::defer_to_work_pool();

    auto frame = contracts::encode_article_list_frame_ptrs(
        snap->generation, static_cast<std::int32_t>(total), slice, next_cursor);
    if (admit && frame.capacity() <= FilteredListFrameCache::kMaxFrameCapacity) {
        auto shared = snap->filtered_list_frames.add(cache_key, std::move(frame));
        const bool wants_gzip = req.method == http::Method::Get && req.accepts_gzip() &&
            http::dynamic_gzip_size_eligible(shared->size());
        if (wants_gzip && !req.on_reactor_thread) {
            snap->filtered_list_frames.prepare_gzip(cache_key);
        }
        if (auto borrowed = snap->filtered_list_frames.try_borrow(cache_key)) {
            const auto* cached = borrowed.frame();
            const auto* gzip = wants_gzip ? borrowed.gzip() : nullptr;
            auto resp = gzip
                ? http::Response::aeds_shared_gz_pinned(borrowed.detach_pin(), *cached, *gzip)
                : http::Response::aeds_shared_pinned(borrowed.detach_pin(), *cached);
            resp.allow_dynamic_gzip = !gzip && http::dynamic_gzip_size_eligible(cached->size());
            if (wants_gzip && !gzip) resp.allow_dynamic_gzip = false;
            return finish(std::move(resp));
        }
        auto resp = http::Response::aeds_shared(shared, *shared);
        resp.allow_dynamic_gzip = http::dynamic_gzip_size_eligible(shared->size());
        return finish(std::move(resp));
    }
    auto resp = http::Response::aeds_owned(std::move(frame));
    resp.allow_dynamic_gzip = true;
    return finish(std::move(resp));
}

struct PrivateMediaQuery {
    std::string_view sql;
    std::array<pg::PgParam, 4> params;
    std::size_t count;
};

PrivateMediaQuery private_media_query(Uuid owner, std::optional<Uuid> single_id,
                                     std::optional<std::int64_t> before_ms, std::optional<Uuid> before_id) {
    if (single_id) {
        return {"SELECT id, name, format, length, width, height, created_at "
                "FROM public.private_media WHERE owner_id = $1 AND id = $2 AND phase = 1",
                {pg::PgParam::uuid(owner), pg::PgParam::uuid(*single_id), {}, {}}, 2};
    }
    if (before_ms && before_id) {
        // Exact sargable equivalent of (FLOOR(EXTRACT(EPOCH FROM created_at)*1000)::bigint, id) < (before_ms, before_id),
        // enabling direct B-tree index range scan on private_media_owner_listing(owner_id, created_at DESC, id DESC)!
        return {"SELECT id, name, format, length, width, height, created_at "
                "FROM public.private_media WHERE owner_id = $1 AND phase = 1 "
                "  AND created_at < $3 AND (created_at < $2 OR id < $4) "
                "ORDER BY created_at DESC, id DESC LIMIT 51",
                {pg::PgParam::uuid(owner), pg::PgParam::timestamptz_ms(*before_ms),
                 pg::PgParam::timestamptz_ms(*before_ms + 1), pg::PgParam::uuid(*before_id)}, 4};
    }
    return {"SELECT id, name, format, length, width, height, created_at "
            "FROM public.private_media WHERE owner_id = $1 AND phase = 1 "
            "ORDER BY created_at DESC, id DESC LIMIT 51",
            {pg::PgParam::uuid(owner), {}, {}, {}}, 1};
}

struct PrivateMediaRows {
    wire::Writer items;
    std::int32_t count = 0;
    bool has_more = false;

    void append(const pg::PgRowView& row) {
        if (count == 50) { has_more = true; return; }
        items.uuid(row.as_uuid(0));
        items.i32(row.as_i16(2));
        items.i32(row.as_i32(3));
        items.i32(row.as_i32(4));
        items.i32(row.as_i32(5));
        items.i64(row.as_unix_ms(6));
        items.text(row.as_str_view(1), 255);
        ++count;
    }

    [[nodiscard]] std::vector<std::uint8_t> frame(bool single_only = false) const {
        wire::Writer w;
        w.i32(static_cast<std::int32_t>(wire::layouts::PrivateMediaVersion));
        w.boolean(!single_only && has_more);
        w.i32(count);
        return wire::Aeds::encode(wire::FrameType::PrivateMediaItems, w.written(), items.written());
    }
};

[[nodiscard]] std::vector<std::uint8_t> build_private_media_items_frame(
    pg::PgConnection& db, Uuid owner_id, bool single_only = false,
    std::optional<Uuid> single_id = std::nullopt,
    std::optional<std::int64_t> before_ms = std::nullopt,
    std::optional<Uuid> before_id = std::nullopt) {
    const auto query = private_media_query(owner_id, single_only ? single_id : std::nullopt, before_ms, before_id);
    PrivateMediaRows rows;
    (void)db.query_each(query.sql, std::span(query.params).first(query.count),
                       [&](const pg::PgRowView& row) { rows.append(row); });
    return rows.frame(single_only);
}

[[nodiscard]] bool if_none_match_matches(const http::Request& req, std::string_view quoted_etag) noexcept {
    auto inm = req.header("If-None-Match");
    if (!inm) return false;
    std::string_view raw = *inm;
    while (!raw.empty()) {
        auto comma = raw.find(',');
        std::string_view part = (comma == std::string_view::npos) ? raw : raw.substr(0, comma);
        while (!part.empty() && (part.front() == ' ' || part.front() == '\t')) part.remove_prefix(1);
        while (!part.empty() && (part.back() == ' ' || part.back() == '\t')) part.remove_suffix(1);
        if (part == "*" || part == quoted_etag) return true;
        if (comma == std::string_view::npos) break;
        raw.remove_prefix(comma + 1);
    }
    return false;
}

} // namespace

void map_public_and_media_endpoints(http::Router& router, ServerRuntimeContext& runtime) {
    using http::Method;
    using http::RatePolicy;
    using http::RouteMetadata;
    static constexpr std::array<Method, 2> kReadMethods = {Method::Get, Method::Head};
    // Pure in-memory zero-DB PublicSnapshot routes run inline on the kqueue/epoll reactor (zero thread-hop)!
    static constexpr RouteMetadata kFastQueryNoexcept{RatePolicy::Query, false, false, true, false, true};
    static constexpr RouteMetadata kFastOpenNoexcept{RatePolicy::None, false, false, true, false, true};
    static constexpr RouteMetadata kFastMediaNoexcept{RatePolicy::PublicMedia, false, false, true, false, true};
    runtime.publications.map_sfc_startup_assets(router);

    // 1. Public Article Lists & Detail (Tiered Prewarm + Cold LRU + SingleFlight, zero-throw reactor fast path)
    router.add(Method::Get, wire::routes::PublicList, [&runtime](const http::Request& req) {
        int page = req.route_i32("page").value_or(0);
        int size = req.route_i32("size").value_or(0);
        return serve_article_list(runtime, req, "home", page, size, std::nullopt, std::nullopt);
    }, kFastQueryNoexcept);

    router.add(Method::Get, wire::routes::PublicArchive, [&runtime](const http::Request& req) {
        int page = req.route_i32("page").value_or(0);
        int size = req.route_i32("size").value_or(0);
        return serve_article_list(runtime, req, "archive", page, size, std::nullopt, std::nullopt);
    }, kFastQueryNoexcept);

    router.add(Method::Get, wire::routes::PublicArticle, [&runtime](const http::Request& req) {
        auto id_sv = req.route_param("id");
        auto id_opt = id_sv ? parse_int<std::int32_t>(*id_sv, true) : std::nullopt;
        if (!id_opt || *id_opt <= 0) {
            return http::Response::aeds_error(404, "Article not found.", "article_not_found", req.trace_id);
        }
        auto guard = runtime.publications.current_guard();
        if (!guard) [[unlikely]] return make_unavailable_error(req);
        const PublicSnapshot* snap = guard.get();
        http::Response resp;
        const std::string& gen_hdr = snap->generation_header;
        bool has_cover = false;
        if (auto pit = snap->prewarmed_articles.find(*id_opt);
            pit != snap->prewarmed_articles.end() && pit->second) {
            // Zero-refcount-bounce fast path: pin snap via RcuBorrowPin on reactor (0 shared_ptr atomics across cores!).
            if (!runtime.publications.is_current_raw(snap)) [[unlikely]] return make_unavailable_error(req);
            const PublishedArticleArtifact* art = pit->second.get();
            has_cover = art->has_cover;
            resp = make_aeds_borrowed_gz(req, guard, art->detail_aeds, art->detail_aeds_gzip);
        } else if (req.on_reactor_thread) {
            // Strictly wait-free reactor fast path: NEVER acquires render_sem_, NEVER waits on SingleFlight CV, NEVER renders!
            if (auto borrowed = snap->cold_article_cache
                    ? snap->cold_article_cache->try_borrow_nonblocking(*id_opt, ArticleArtifactFormat::Aeds)
                    : ColdArticleCache::Borrow{}) {
                if (!runtime.publications.is_current_raw(snap)) [[unlikely]] return make_unavailable_error(req);
                const PublishedArticleArtifact* ap = borrowed.get();
                has_cover = ap->has_cover;
                resp = http::Response::aeds_shared_gz_pinned(
                    borrowed.detach_pin(), ap->detail_aeds, ap->detail_aeds_gzip);
            } else if (auto it = snap->preencoded_article_detail_aeds.find(*id_opt);
                       it != snap->preencoded_article_detail_aeds.end()) {
                if (!runtime.publications.is_current_raw(snap)) [[unlikely]] return make_unavailable_error(req);
                if (auto idx_it = snap->article_index_by_id.find(*id_opt); idx_it != snap->article_index_by_id.end()) {
                    has_cover = !snap->articles[idx_it->second].cover_url.empty() ||
                                snap->articles_with_published_media.contains(*id_opt);
                }
                std::span<const std::uint8_t> raw = it->second;
                resp = make_aeds_borrowed(req, guard, raw);
                resp.allow_dynamic_gzip = true;
            } else if (snap->article_index_by_id.contains(*id_opt)) {
                // Cold miss (or busy shard): keep CPU work off the network and general work threads.
                return http::Response::defer_to_work_pool(http::WorkerLane::ColdArticle);
            } else {
                if (!runtime.publications.is_current_raw(snap)) [[unlikely]] return make_unavailable_error(req);
                return http::Response::aeds_error(404, "Article not found.", "article_not_found", req.trace_id);
            }
        } else {
            ColdArticleCache::WaitRegistration wait;
            if (auto art = snap->resolve_article_artifact(*id_opt, ArticleArtifactFormat::Aeds,
                                                         req.allow_deferred_response ? &wait : nullptr)) {
                if (!runtime.publications.is_current_raw(snap)) [[unlikely]] return make_unavailable_error(req);
                if (snap->cold_article_cache) {
                    if (auto borrowed = snap->cold_article_cache->try_borrow_nonblocking(
                            *id_opt, ArticleArtifactFormat::Aeds)) {
                        const PublishedArticleArtifact* ap = borrowed.get();
                        has_cover = ap->has_cover;
                        resp = http::Response::aeds_shared_gz_pinned(
                            borrowed.detach_pin(), ap->detail_aeds, ap->detail_aeds_gzip);
                    }
                }
                if (resp.shared_body.empty()) {
                    const PublishedArticleArtifact* ap = art.get();
                    has_cover = ap->has_cover;
                    resp = http::Response::aeds_shared_gz(std::move(art), ap->detail_aeds, ap->detail_aeds_gzip);
                }
            } else if (wait) {
                return defer_article_response(std::move(wait), guard.to_shared(), runtime.publications, [id = *id_opt](const auto& completed_snap, auto art) {
                    http::Response out;
                    if (completed_snap.cold_article_cache) {
                        if (auto borrowed = completed_snap.cold_article_cache->try_borrow_nonblocking(
                                id, ArticleArtifactFormat::Aeds)) {
                            const PublishedArticleArtifact* ap = borrowed.get();
                            out = http::Response::aeds_shared_gz_pinned(
                                borrowed.detach_pin(), ap->detail_aeds, ap->detail_aeds_gzip);
                            out.set_header(wire::headers::SearchIndexGeneration, completed_snap.generation_header);
                            if (ap->has_cover) out.set_header(wire::headers::PublicArticleMediaPresent, "1");
                            return out;
                        }
                    }
                    out = http::Response::aeds_shared_gz(art, art->detail_aeds, art->detail_aeds_gzip);
                    out.set_header(wire::headers::SearchIndexGeneration, completed_snap.generation_header);
                    if (art->has_cover) out.set_header(wire::headers::PublicArticleMediaPresent, "1");
                    return out;
                });
            } else if (auto it = snap->preencoded_article_detail_aeds.find(*id_opt);
                       it != snap->preencoded_article_detail_aeds.end()) {
                if (!runtime.publications.is_current_raw(snap)) [[unlikely]] return make_unavailable_error(req);
                if (auto idx_it = snap->article_index_by_id.find(*id_opt); idx_it != snap->article_index_by_id.end()) {
                    has_cover = !snap->articles[idx_it->second].cover_url.empty() ||
                                snap->articles_with_published_media.contains(*id_opt);
                }
                std::span<const std::uint8_t> raw = it->second;
                resp = make_aeds_borrowed(req, guard, raw);
                resp.allow_dynamic_gzip = true;
            } else {
                if (!runtime.publications.is_current_raw(snap)) [[unlikely]] return make_unavailable_error(req);
                return http::Response::aeds_error(404, "Article not found.", "article_not_found", req.trace_id);
            }
        }
        resp.set_header(wire::headers::SearchIndexGeneration, gen_hdr);
        if (has_cover) {
            resp.set_header(wire::headers::PublicArticleMediaPresent, "1");
        }
        return resp;
    }, kFastQueryNoexcept);

    // 2. Hot Articles (Zero-Sort Zero-Hash Pre-Encoded Slices 1..N) & Windowed Related Reading
    if (runtime.capabilities.public_hot_articles) {
        router.add_methods(kReadMethods, wire::routes::PublicArticleHot, [&runtime](const http::Request& req) {
            auto sz_sv = req.route_param("size");
            auto count = sz_sv ? parse_int<std::int32_t>(*sz_sv, true) : std::nullopt;
            if (!count || *count < 1 || *count > static_cast<std::int32_t>(wire::limits::PublicArticleHotMaxSize)) {
                return http::Response::aeds_error(404, "Public article ranking size is unavailable.", {}, req.trace_id);
            }
            auto guard = runtime.publications.current_guard();
            if (!guard) [[unlikely]] return make_unavailable_error(req);
            const PublicSnapshot* snap = guard.get();
            const bool is_head = (req.method == Method::Head);
            std::string_view gen_sv;
            const auto gen_res = try_query_bounded_fast(req, "generation", 20, gen_sv);
            if (auto err = query_result_to_error(req, gen_res)) return std::move(*err);
            const bool has_gen = (gen_res == FastQueryResult::Ok);
            if (is_head && !has_gen) {
                return http::Response::aeds_error(400, "A publication generation is required.", {}, req.trace_id);
            }
            if (has_gen && gen_sv != snap->generation_header) {
                return http::Response::aeds_error(409, "The public articles changed. Reload the ranking.", {}, req.trace_id);
            }

            // O(1) lock-free pre-encoded hot projection for ALL sizes 1..PublicArticleHotMaxSize (0 sort, 0 SHA-256, 0 refcount bounce!)
            auto hot_guard = runtime.publications.current_hot_guard();
            const HotArticlesProjection* hot = hot_guard.get();
            const std::size_t sz = static_cast<std::size_t>(*count);
            if (hot && hot->generation == snap->generation &&
                sz < hot->frames_by_size.size() && !hot->frames_by_size[sz].raw.empty()) {
                const std::string& etag = hot->etags_by_size[sz];
                if (!runtime.publications.is_current_raw(snap)) [[unlikely]] return make_unavailable_error(req);
                if (!is_head && if_none_match_matches(req, etag)) {
                    http::Response not_mod;
                    not_mod.status = 304;
                    not_mod.set_header("ETag", etag);
                    not_mod.set_header(wire::headers::SearchIndexGeneration, snap->generation_header);
                    return not_mod;
                }
                http::Response resp = is_head
                    ? http::Response{}
                    : make_aeds_borrowed_gz(req, hot_guard, hot->frames_by_size[sz].raw, hot->frames_by_size[sz].gzip);
                if (is_head) resp.status = 204;
                resp.set_header("ETag", etag);
                resp.set_header(wire::headers::SearchIndexGeneration, snap->generation_header);
                return resp;
            }

            // Fallback when unit test built PublicSnapshot manually without HotArticlesProjection
            if (req.on_reactor_thread && snap->articles.size() > 64) {
                return http::Response::defer_to_work_pool();
            }
            std::vector<const contracts::PublishedArticleRecord*> ptrs;
            ptrs.reserve(snap->articles.size());
            for (const auto& a : snap->articles) ptrs.push_back(&a);
            std::sort(ptrs.begin(), ptrs.end(), [](const auto* x, const auto* y) {
                if (x->views != y->views) return x->views > y->views;
                return x->id > y->id;
            });
            if (ptrs.size() > sz) ptrs.resize(sz);
            auto frame = contracts::encode_article_hot_frame_ptrs(snap->generation, ptrs);
            std::string etag = std::format("\"{}\"", to_lower_hex(crypto::Sha384::hash(frame)));
            if (!runtime.publications.is_current_raw(snap)) [[unlikely]] return make_unavailable_error(req);
            if (!is_head && if_none_match_matches(req, etag)) {
                http::Response not_mod;
                not_mod.status = 304;
                not_mod.set_header("ETag", etag);
                return not_mod;
            }
            http::Response resp = is_head ? http::Response{} : http::Response::aeds_owned(std::move(frame));
            if (is_head) resp.status = 204;
            resp.allow_dynamic_gzip = true;
            resp.set_header("ETag", etag);
            resp.set_header(wire::headers::SearchIndexGeneration, snap->generation_header);
            return resp;
        }, kFastQueryNoexcept);
    }

    router.add(Method::Get, wire::routes::PublicRelatedReading, [&runtime](const http::Request& req) {
        std::int32_t article_id = req.route_i32("articleId").value_or(0);
        auto guard = runtime.publications.current_guard();
        if (!guard) [[unlikely]] return make_unavailable_error(req);
        const PublicSnapshot* snap = guard.get();
        auto idx_it = snap->article_index_by_id.find(article_id);
        if (idx_it == snap->article_index_by_id.end()) {
            return http::Response::aeds_error(404, "Article not found.", "article_not_found", req.trace_id);
        }
        const std::size_t idx = idx_it->second;
        const auto& target = snap->articles[idx];
        std::string_view pub_sv;
        const auto pub_res = try_query_bounded_fast(req, "publication", 19, pub_sv);
        if (auto err = query_result_to_error(req, pub_res)) return std::move(*err);
        const bool has_pub = (pub_res == FastQueryResult::Ok);
        if (has_pub) {
            char pub_buf[24];
            auto [ep, ec] = std::to_chars(pub_buf, pub_buf + sizeof(pub_buf), target.published_generation);
            if (pub_sv != std::string_view(pub_buf, static_cast<std::size_t>(ep - pub_buf))) {
                return http::Response::aeds_error(
                    409, "The article changed. Reload its latest publication.", "article_publication_changed", req.trace_id);
            }
        }

        const auto encode_reading = [&](std::span<const contracts::RelatedReadingEntry> related, bool include_summaries) {
            constexpr std::string_view chronological_reason = "chronological";
            const auto chronological = [include_summaries, chronological_reason](const contracts::PublishedArticleRecord& article) {
                return contracts::RelatedReadingEntry{
                    article.id, article.created_at_ms, article.title(),
                    include_summaries ? std::optional{article.summary()} : std::nullopt,
                    chronological_reason};
            };
            std::optional<contracts::RelatedReadingEntry> previous;
            std::optional<contracts::RelatedReadingEntry> next;
            if (idx + 1 < snap->articles.size()) previous = chronological(snap->articles[idx + 1]);
            if (idx > 0) next = chronological(snap->articles[idx - 1]);
            return contracts::encode_related_reading_frame(snap->generation, previous, next, related);
        };

        std::string_view neigh_sv;
        const auto neigh_res = try_query_bounded_fast(req, "neighbors", 1, neigh_sv);
        if (auto err = query_result_to_error(req, neigh_res)) return std::move(*err);
        if (neigh_res == FastQueryResult::Ok) {
            if (neigh_sv != "1") return make_fast_aeds_error(req, 400, "Invalid neighbors selector.");
            if (!has_pub) return make_fast_aeds_error(req, 400, "Neighbors require a publication coordinate.");
            http::Response resp;
            if (const auto& frames = snap->preencoded_neighbor_aeds;
                frames && idx < frames->size() && !(*frames)[idx].empty()) {
                resp = make_aeds_borrowed(req, guard, (*frames)[idx]);
            } else {
                resp = http::Response::aeds_owned(encode_reading({}, false));
            }
            if (!runtime.publications.is_current_raw(snap)) [[unlikely]] return make_unavailable_error(req);
            resp.set_header(wire::headers::SearchIndexGeneration, snap->generation_header);
            return resp;
        }

        // Strictly wait-free 64-shard 4-way RCU probe (zero mutex locks on reactor or worker).
        if (auto borrowed = snap->related_lru.try_borrow_nonblocking(article_id)) {
            if (!runtime.publications.is_current_raw(snap)) [[unlikely]] return make_unavailable_error(req);
            const auto* bp = borrowed.get();
            http::Response resp;
            if (!bp->gzip.empty()) {
                resp = http::Response::aeds_shared_gz_pinned(borrowed.detach_pin(), bp->raw, bp->gzip);
            } else {
                resp = http::Response::aeds_shared_pinned(borrowed.detach_pin(), bp->raw);
                resp.allow_dynamic_gzip = false;
            }
            resp.set_header(wire::headers::SearchIndexGeneration, snap->generation_header);
            return resp;
        }
        if (req.on_reactor_thread) return http::Response::defer_to_work_pool();
        std::shared_ptr<const PrecompressedBlob> cached_blob;
        {
            // Related reading visits only the latest positions in each taxonomy list.
            const auto window = [](std::span<const std::uint32_t> positions) {
                return positions.first(std::min(positions.size(), PublicSnapshot::kRelatedCandidateWindow));
            };
            struct CandScore { int score = 0; std::string_view reason; };
            std::unordered_map<std::uint32_t, CandScore> cand_scores;
            cand_scores.reserve(64);
            if (target.category_id > 0) {
                if (auto cit = snap->articles_by_category.find(target.category_id); cit != snap->articles_by_category.end()) {
                    const auto category_reason = target.category_name.empty()
                        ? std::string_view{"category"} : std::string_view{target.category_name};
                    for (std::uint32_t ci : window(cit->second)) {
                        if (ci == idx) continue;
                        auto& cs = cand_scores[ci];
                        cs.score += 10;
                        if (cs.reason.empty()) cs.reason = category_reason;
                    }
                }
            }
            for (const auto& t1 : target.tags) {
                if (auto tit = snap->articles_by_tag.find(t1.id); tit != snap->articles_by_tag.end()) {
                    for (std::uint32_t ci : window(tit->second)) {
                        if (ci == idx) continue;
                        auto& cs = cand_scores[ci];
                        cs.score += 15;
                        cs.reason = t1.name;
                    }
                }
            }

            using RankedCandidate = std::pair<std::uint32_t, CandScore>;
            std::array<RankedCandidate, wire::limits::RelatedReadingMaxItems> best;
            const auto end = std::partial_sort_copy(
                cand_scores.begin(), cand_scores.end(), best.begin(), best.end(),
                [&](const auto& a, const auto& b) {
                    if (a.second.score != b.second.score) return a.second.score > b.second.score;
                    return snap->articles[a.first].id > snap->articles[b.first].id;
                });
            std::array<contracts::RelatedReadingEntry, wire::limits::RelatedReadingMaxItems> related;
            auto item = related.begin();
            for (auto it = best.begin(); it != end; ++it) {
                const auto& c = snap->articles[it->first];
                *item++ = {c.id, c.created_at_ms, c.title(), c.summary(), it->second.reason};
            }
            auto next_blob = std::make_shared<PrecompressedBlob>();
            next_blob->raw = encode_reading(std::span{related.begin(), item}, true);
            if (next_blob->raw.size() >= 1024) {
                auto gz = zip::gzip_compress(next_blob->raw, 1);
                if (gz.size() + 64 < next_blob->raw.size()) {
                    next_blob->gzip = std::move(gz);
                }
            }
            cached_blob = std::move(next_blob);
            snap->related_lru.put_blob(article_id, cached_blob);
        }

        if (!runtime.publications.is_current_raw(snap)) [[unlikely]] return make_unavailable_error(req);
        if (auto borrowed = snap->related_lru.try_borrow_nonblocking(article_id)) {
            const auto* bp = borrowed.get();
            http::Response resp;
            if (!bp->gzip.empty()) {
                resp = http::Response::aeds_shared_gz_pinned(borrowed.detach_pin(), bp->raw, bp->gzip);
            } else {
                resp = http::Response::aeds_shared_pinned(borrowed.detach_pin(), bp->raw);
                resp.allow_dynamic_gzip = false;
            }
            resp.set_header(wire::headers::SearchIndexGeneration, snap->generation_header);
            return resp;
        }
        http::Response resp;
        if (!cached_blob->gzip.empty()) {
            const PrecompressedBlob* bp = cached_blob.get();
            resp = http::Response::aeds_shared_gz(std::move(cached_blob), bp->raw, bp->gzip);
        } else {
            const PrecompressedBlob* bp = cached_blob.get();
            resp = http::Response::aeds_shared(std::move(cached_blob), bp->raw);
            resp.allow_dynamic_gzip = true;
        }
        resp.set_header(wire::headers::SearchIndexGeneration, snap->generation_header);
        return resp;
    }, kFastQueryNoexcept);

    // 3. Taxonomy & Filtered Article Lists (O(1) lookup + Zero-Copy Gzip, zero-throw reactor fast path)
    router.add(Method::Get, wire::routes::CategoryList, [&runtime](const http::Request& req) {
        auto guard = runtime.publications.current_guard();
        if (!guard) [[unlikely]] return make_unavailable_error(req);
        const PublicSnapshot* snap = guard.get();
        if (!runtime.publications.is_current_raw(snap)) [[unlikely]] return make_unavailable_error(req);
        auto resp = make_aeds_borrowed_gz(req, guard, snap->preencoded_categories_aeds, snap->preencoded_categories_gzip);
        resp.set_header(wire::headers::SearchIndexGeneration, snap->generation_header);
        return resp;
    }, kFastQueryNoexcept);

    router.add(Method::Get, wire::routes::TagList, [&runtime](const http::Request& req) {
        auto guard = runtime.publications.current_guard();
        if (!guard) [[unlikely]] return make_unavailable_error(req);
        const PublicSnapshot* snap = guard.get();
        if (!runtime.publications.is_current_raw(snap)) [[unlikely]] return make_unavailable_error(req);
        auto resp = make_aeds_borrowed_gz(req, guard, snap->preencoded_tags_aeds, snap->preencoded_tags_gzip);
        resp.set_header(wire::headers::SearchIndexGeneration, snap->generation_header);
        return resp;
    }, kFastQueryNoexcept);

    router.add(Method::Get, wire::routes::CategoryMetadata, [&runtime](const http::Request& req) {
        std::int32_t cid = req.route_i32("id").value_or(0);
        auto guard = runtime.publications.current_guard();
        if (!guard) [[unlikely]] return make_unavailable_error(req);
        const PublicSnapshot* snap = guard.get();
        if (auto it = snap->category_index_by_id.find(cid); it != snap->category_index_by_id.end()) {
            const std::size_t i = it->second;
            if (!runtime.publications.is_current_raw(snap)) [[unlikely]] return make_unavailable_error(req);
            if (i < snap->preencoded_category_metadata.size() &&
                !snap->preencoded_category_metadata[i].raw.empty()) {
                const auto& blob = snap->preencoded_category_metadata[i];
                return make_aeds_borrowed_gz(req, guard, blob.raw, blob.gzip);
            }
            const auto& c = snap->categories[i];
            auto frame = contracts::encode_taxonomy_exact_metadata_frame(
                snap->generation, c.id, false, c.name, c.description, c.article_count);
            return http::Response::aeds_owned(std::move(frame));
        }
        for (std::size_t i = 0; i < snap->categories.size(); ++i) {
            const auto& c = snap->categories[i];
            if (c.id == cid) {
                if (!runtime.publications.is_current_raw(snap)) [[unlikely]] return make_unavailable_error(req);
                if (i < snap->preencoded_category_metadata.size() &&
                    !snap->preencoded_category_metadata[i].raw.empty()) {
                    const auto& blob = snap->preencoded_category_metadata[i];
                    return make_aeds_borrowed_gz(req, guard, blob.raw, blob.gzip);
                }
                auto frame = contracts::encode_taxonomy_exact_metadata_frame(
                    snap->generation, c.id, false, c.name, c.description, c.article_count);
                return http::Response::aeds_owned(std::move(frame));
            }
        }
        return http::Response::aeds_error(404, "Category not found.", {}, req.trace_id);
    }, kFastQueryNoexcept);

    router.add(Method::Get, wire::routes::TagMetadata, [&runtime](const http::Request& req) {
        std::int32_t tid = req.route_i32("id").value_or(0);
        auto guard = runtime.publications.current_guard();
        if (!guard) [[unlikely]] return make_unavailable_error(req);
        const PublicSnapshot* snap = guard.get();
        if (auto it = snap->tag_index_by_id.find(tid); it != snap->tag_index_by_id.end()) {
            std::size_t i = it->second;
            if (!runtime.publications.is_current_raw(snap)) [[unlikely]] return make_unavailable_error(req);
            if (i < snap->preencoded_tag_metadata.size() && !snap->preencoded_tag_metadata[i].raw.empty()) {
                const auto& blob = snap->preencoded_tag_metadata[i];
                return make_aeds_borrowed_gz(req, guard, blob.raw, blob.gzip);
            }
            auto frame = contracts::encode_taxonomy_exact_metadata_frame(
                snap->generation, tid, true, snap->tags[i].name, snap->tags[i].description, snap->tag_counts[i]);
            return http::Response::aeds_owned(std::move(frame));
        }
        for (std::size_t i = 0; i < snap->tags.size(); ++i) {
            if (snap->tags[i].id == tid) {
                if (!runtime.publications.is_current_raw(snap)) [[unlikely]] return make_unavailable_error(req);
                if (i < snap->preencoded_tag_metadata.size() && !snap->preencoded_tag_metadata[i].raw.empty()) {
                    const auto& blob = snap->preencoded_tag_metadata[i];
                    return make_aeds_borrowed_gz(req, guard, blob.raw, blob.gzip);
                }
                auto frame = contracts::encode_taxonomy_exact_metadata_frame(
                    snap->generation, tid, true, snap->tags[i].name, snap->tags[i].description, snap->tag_counts[i]);
                return http::Response::aeds_owned(std::move(frame));
            }
        }
        return http::Response::aeds_error(404, "Tag not found.", {}, req.trace_id);
    }, kFastQueryNoexcept);

    router.add(Method::Get, wire::routes::TagMetadataByName, [&runtime](const http::Request& req) {
        std::string_view name_sv;
        const auto nr = try_query_bounded_fast(req, "name", wire::limits::TaxonomyNameBytes, name_sv);
        if (nr != FastQueryResult::Ok || name_sv.empty()) {
            if (nr == FastQueryResult::Duplicate) return make_fast_aeds_error(req, 400, "Duplicate query parameter.");
            if (nr == FastQueryResult::TooLong) return make_fast_aeds_error(req, 400, "Query parameter exceeds length limit.");
            return http::Response::aeds_error(400, "Tag name is required.", {}, req.trace_id);
        }
        auto guard = runtime.publications.current_guard();
        if (!guard) [[unlikely]] return make_unavailable_error(req);
        const PublicSnapshot* snap = guard.get();
        if (auto it = snap->tag_index_by_name.find(name_sv); it != snap->tag_index_by_name.end()) {
            std::size_t i = it->second;
            if (!runtime.publications.is_current_raw(snap)) [[unlikely]] return make_unavailable_error(req);
            if (i < snap->preencoded_tag_metadata.size() && !snap->preencoded_tag_metadata[i].raw.empty()) {
                const auto& blob = snap->preencoded_tag_metadata[i];
                return make_aeds_borrowed_gz(req, guard, blob.raw, blob.gzip);
            }
            auto frame = contracts::encode_taxonomy_exact_metadata_frame(
                snap->generation, snap->tags[i].id, true, snap->tags[i].name, snap->tags[i].description, snap->tag_counts[i]);
            return http::Response::aeds_owned(std::move(frame));
        }
        for (std::size_t i = 0; i < snap->tags.size(); ++i) {
            if (snap->tags[i].name == name_sv) {
                if (!runtime.publications.is_current_raw(snap)) [[unlikely]] return make_unavailable_error(req);
                if (i < snap->preencoded_tag_metadata.size() && !snap->preencoded_tag_metadata[i].raw.empty()) {
                    const auto& blob = snap->preencoded_tag_metadata[i];
                    return make_aeds_borrowed_gz(req, guard, blob.raw, blob.gzip);
                }
                auto frame = contracts::encode_taxonomy_exact_metadata_frame(
                    snap->generation, snap->tags[i].id, true, snap->tags[i].name, snap->tags[i].description, snap->tag_counts[i]);
                return http::Response::aeds_owned(std::move(frame));
            }
        }
        return http::Response::aeds_error(404, "Tag not found.", {}, req.trace_id);
    }, kFastQueryNoexcept);

    router.add(Method::Get, wire::routes::CategoryArticles, [&runtime](const http::Request& req) {
        std::int32_t cid = req.route_i32("id").value_or(0);
        int page = req.route_i32("page").value_or(0);
        int size = req.route_i32("size").value_or(0);
        return serve_article_list(runtime, req, "category", page, size, cid, std::nullopt);
    }, kFastQueryNoexcept);

    router.add(Method::Get, wire::routes::TagArticles, [&runtime](const http::Request& req) {
        std::int32_t tid = req.route_i32("id").value_or(0);
        int page = req.route_i32("page").value_or(0);
        int size = req.route_i32("size").value_or(0);
        return serve_article_list(runtime, req, "tag", page, size, std::nullopt, tid);
    }, kFastQueryNoexcept);

    // 4. SEO, Compliance & Site Pages (zero-throw reactor fast path, zero-alloc heterogeneous map lookup)
    router.add(Method::Get, wire::routes::PublicSeo, [&runtime](const http::Request& req) {
        auto guard = runtime.publications.current_guard();
        if (!guard) [[unlikely]] return make_unavailable_error(req);
        const PublicSnapshot* snap = guard.get();
        if (!runtime.publications.is_current_raw(snap)) [[unlikely]] return make_unavailable_error(req);
        return make_aeds_borrowed(req, guard, snap->preencoded_seo_aeds);
    }, kFastQueryNoexcept);

    router.add(Method::Get, wire::routes::PublicCompliance, [&runtime](const http::Request& req) {
        auto guard = runtime.publications.current_guard();
        if (!guard) [[unlikely]] return make_unavailable_error(req);
        const PublicSnapshot* snap = guard.get();
        if (!runtime.publications.is_current_raw(snap)) [[unlikely]] return make_unavailable_error(req);
        return make_aeds_borrowed(req, guard, snap->preencoded_compliance_aeds);
    }, kFastQueryNoexcept);

    router.add(Method::Get, wire::routes::PublicSitePage, [&runtime](const http::Request& req) {
        auto slug = req.route_param("slug");
        if (!slug || slug->empty()) {
            return http::Response::aeds_error(404, "Page not found.", {}, req.trace_id);
        }
        auto guard = runtime.publications.current_guard();
        if (!guard) [[unlikely]] return make_unavailable_error(req);
        const PublicSnapshot* snap = guard.get();
        const auto* pages = snap->site_pages.get();
        const auto* blob = pages ? find_site_page_blob(pages->aeds_by_slug, *slug) : nullptr;
        if (!runtime.publications.is_current_raw(snap)) [[unlikely]] return make_unavailable_error(req);
        if (!blob) {
            return http::Response::aeds_error(404, "Page not found.", {}, req.trace_id);
        }
        return make_aeds_borrowed_gz(req, guard, blob->raw, blob->gzip);
    }, kFastQueryNoexcept);

    // 5. Public Search (Block-Max WAND + Bounded LRU/SingleFlight + Lazy Snippets + FSPT Delta + Spooled Wide)
    router.add(Method::Get, wire::routes::PublicSearch, [&runtime](const http::Request& req) {
        std::string_view q_sv;
        const auto qr = try_query_bounded_fast(req, "q", 256, q_sv);
        if (auto err = query_result_to_error(req, qr)) return std::move(*err);
        if (qr != FastQueryResult::Ok) return http::Response::aeds_error(400, "A search term is required.", {}, req.trace_id);
        std::string_view keyword = q_sv;
        while (!keyword.empty() && (keyword.front() == ' ' || keyword.front() == '\t')) keyword.remove_prefix(1);
        while (!keyword.empty() && (keyword.back() == ' ' || keyword.back() == '\t')) keyword.remove_suffix(1);
        if (keyword.empty() || !is_valid_utf8(keyword) || utf8_codepoints(keyword) > wire::limits::SearchQueryChars) {
            return http::Response::aeds_error(400, "A search term is required.", {}, req.trace_id);
        }

        std::string_view sort_sv;
        const auto sort_r = try_query_bounded_fast(req, "sort", 20, sort_sv);
        if (auto err = query_result_to_error(req, sort_r)) return std::move(*err);
        std::string_view sort_mode = (sort_r == FastQueryResult::Ok) ? sort_sv : std::string_view("relevance");
        if (sort_mode != "relevance" && sort_mode != "latest") {
            return http::Response::aeds_error(400, "Invalid search sort mode.", {}, req.trace_id);
        }

        std::string_view page_sv, size_sv;
        const auto pr = try_query_bounded_fast(req, "page", 10, page_sv);
        if (auto err = query_result_to_error(req, pr)) return std::move(*err);
        const auto sr_q = try_query_bounded_fast(req, "size", 10, size_sv);
        if (auto err = query_result_to_error(req, sr_q)) return std::move(*err);
        const bool paginated = (pr == FastQueryResult::Ok) || (sr_q == FastQueryResult::Ok);
        int page = 1;
        int size = paginated ? 10 : 200;
        if (pr == FastQueryResult::Ok) {
            auto p = parse_int<std::int32_t>(page_sv, true);
            if (!p || *p < 1 || *p > 10000) return http::Response::aeds_error(400, "Invalid search page.", {}, req.trace_id);
            page = *p;
        }
        if (sr_q == FastQueryResult::Ok) {
            auto s = parse_int<std::int32_t>(size_sv, true);
            if (!s || *s < 1 || *s > 100) return http::Response::aeds_error(400, "Invalid search page size.", {}, req.trace_id);
            size = *s;
        }

        auto guard = runtime.publications.current_guard();
        if (!guard) [[unlikely]] return make_unavailable_error(req);
        const PublicSnapshot* snap = guard.get();
        const std::size_t offset = paginated ? static_cast<std::size_t>(page - 1) * static_cast<std::size_t>(size) : 0;
        const bool sort_latest = (sort_mode == "latest");
        char key_buf[320];
        std::string cache_key_heap;
        std::string_view cache_key;
        {
            char* p = key_buf;
            std::memcpy(p, sort_latest ? "fas4|1|" : "fas4|0|", 7);
            p += 7;
            p = std::to_chars(p, key_buf + 48, offset).ptr;
            *p++ = '|';
            p = std::to_chars(p, key_buf + 64, size).ptr;
            *p++ = '|';
            const std::size_t prefix_len = static_cast<std::size_t>(p - key_buf);
            if (prefix_len + keyword.size() <= sizeof(key_buf)) [[likely]] {
                std::memcpy(p, keyword.data(), keyword.size());
                cache_key = std::string_view(key_buf, prefix_len + keyword.size());
            } else {
                cache_key_heap.reserve(prefix_len + keyword.size());
                cache_key_heap.append(key_buf, prefix_len);
                cache_key_heap.append(keyword);
                cache_key = cache_key_heap;
            }
        }

        auto finish_cached = [&](http::Response resp, std::uint32_t total) {
            char tot_buf[24];
            auto [tep, tec] = std::to_chars(tot_buf, tot_buf + sizeof(tot_buf), total);
            resp.set_no_store();
            resp.set_header(wire::headers::SearchIndexGeneration, snap->generation_header);
            resp.set_header(wire::headers::SearchTotal, std::string_view(tot_buf, static_cast<std::size_t>(tep - tot_buf)));
            return resp;
        };

        if (req.on_reactor_thread) {
            auto borrowed = snap->search_engine.try_borrow_cached_frame_nonblocking(cache_key);
            if (!borrowed) return http::Response::defer_to_work_pool();
            const auto* cached_frame = borrowed.get();
            const bool need_worker_gz = cached_frame->may_cache_gzip && !cached_frame->gzip() &&
                http::dynamic_gzip_size_eligible(cached_frame->raw.size()) &&
                req.method == Method::Get && req.accepts_gzip();
            if (need_worker_gz) return http::Response::defer_to_work_pool();
            if (!runtime.publications.is_current_raw(snap)) [[unlikely]] return make_unavailable_error(req);
            const std::span<const std::uint8_t> raw = cached_frame->raw;
            auto gzip = cached_frame->gzip();
            auto resp = http::Response::aeds_shared_gz_pinned(
                borrowed.detach_pin(), raw, gzip.value_or(std::span<const std::uint8_t>{}));
            resp.allow_dynamic_gzip = !gzip && http::dynamic_gzip_size_eligible(raw.size());
            return finish_cached(std::move(resp), cached_frame->search_total);
        }

        auto cached_frame = snap->search_engine.get_or_compute_cached_frame(cache_key, [&]() {
            auto sr = snap->search_engine.search_page(
                keyword, std::nullopt, std::nullopt, sort_latest, offset, static_cast<std::size_t>(size));
            return std::pair{
                snap->search_engine.encode_legacy_fas4_frame(snap->generation, sr.page_hits, snap->articles),
                static_cast<std::uint32_t>(sr.total_matches)};
        });

        if (!runtime.publications.is_current_raw(snap)) [[unlikely]] return make_unavailable_error(req);
        const std::span<const std::uint8_t> raw = cached_frame->raw;
        const std::uint32_t search_total = cached_frame->search_total;
        auto gzip = cached_frame->gzip();
        bool allow_dynamic_gzip = !gzip && http::dynamic_gzip_size_eligible(raw.size());
        if (allow_dynamic_gzip && cached_frame->may_cache_gzip && req.method == Method::Get) {
            if (req.accepts_gzip()) {
                snap->search_engine.prepare_cached_frame_gzip(cache_key, *cached_frame);
                gzip = cached_frame->gzip();
                allow_dynamic_gzip = !gzip;
            } else {
                allow_dynamic_gzip = false;
            }
        }
        if (auto borrowed = snap->search_engine.try_borrow_cached_frame_nonblocking(cache_key)) {
            const auto* borrowed_frame = borrowed.get();
            auto borrowed_gzip = borrowed_frame->gzip();
            bool borrowed_allow_gzip = !borrowed_gzip && http::dynamic_gzip_size_eligible(borrowed_frame->raw.size());
            if (borrowed_allow_gzip && borrowed_frame->may_cache_gzip && req.method == Method::Get &&
                !req.accepts_gzip()) {
                borrowed_allow_gzip = false;
            }
            auto resp = http::Response::aeds_shared_gz_pinned(
                borrowed.detach_pin(), borrowed_frame->raw,
                borrowed_gzip.value_or(std::span<const std::uint8_t>{}));
            resp.allow_dynamic_gzip = borrowed_allow_gzip;
            return finish_cached(std::move(resp), borrowed_frame->search_total);
        }
        auto resp = http::Response::aeds_shared_gz(
            std::move(cached_frame), raw, gzip.value_or(std::span<const std::uint8_t>{}));
        resp.allow_dynamic_gzip = allow_dynamic_gzip;
        return finish_cached(std::move(resp), search_total);
    }, kFastQueryNoexcept);

    router.add(Method::Get, wire::routes::PublicSearchV2, [&runtime](const http::Request& req) {
        std::string_view q_sv;
        const auto qr = try_query_bounded_fast(req, "q", 512, q_sv);
        if (auto err = query_result_to_error(req, qr)) return std::move(*err);
        if (qr != FastQueryResult::Ok) {
            return make_fast_aeds_error(req, 400, "Search query is required.");
        }
        std::string_view keyword = q_sv;
        while (!keyword.empty() && (keyword.front() == ' ' || keyword.front() == '\t')) keyword.remove_prefix(1);
        while (!keyword.empty() && (keyword.back() == ' ' || keyword.back() == '\t')) keyword.remove_suffix(1);
        if (keyword.empty() || !is_valid_utf8(keyword) || utf8_codepoints(keyword) > wire::limits::SearchQueryChars) {
            return make_fast_aeds_error(req, 400, "Search query is empty or exceeds the maximum length.");
        }

        std::string_view sort_sv;
        const auto sort_r = try_query_bounded_fast(req, "sort", 20, sort_sv);
        if (auto err = query_result_to_error(req, sort_r)) return std::move(*err);
        std::string_view sort_mode = (sort_r != FastQueryResult::Ok || sort_sv.empty()) ? std::string_view("relevance") : sort_sv;
        if (sort_mode != "relevance" && sort_mode != "latest") {
            return make_fast_aeds_error(req, 400, "Invalid search sort mode.");
        }

        int size = 10;
        std::string_view sz_sv;
        const auto sz_r = try_query_bounded_fast(req, "size", 10, sz_sv);
        if (auto err = query_result_to_error(req, sz_r)) return std::move(*err);
        if (sz_r == FastQueryResult::Ok) {
            auto s = parse_int<std::int32_t>(sz_sv, true);
            if (!s || *s < 1 || *s > static_cast<std::int32_t>(wire::limits::PublicSearchMaxPageSize)) {
                return make_fast_aeds_error(req, 400, "Invalid search page size.");
            }
            size = *s;
        }

        std::string_view prof_sv;
        const auto prof_r = try_query_bounded_fast(req, "profile", 32, prof_sv);
        if (auto err = query_result_to_error(req, prof_r)) return std::move(*err);
        if (prof_r == FastQueryResult::Ok) {
            if (prof_sv != "3" && prof_sv != "bm25f-concept-v3") {
                return make_fast_aeds_error(req, 400, "Unsupported public search profile.");
            }
        }

        auto guard = runtime.publications.current_guard();
        if (!guard) [[unlikely]] return make_unavailable_error(req);
        const PublicSnapshot* snap = guard.get();
        std::size_t offset = 0;
        std::string_view cur_sv;
        const auto cur_r = try_query_bounded_fast(req, "cursor", wire::limits::PublicSearchCursorMaxBytes, cur_sv);
        if (auto err = query_result_to_error(req, cur_r)) return std::move(*err);
        if (cur_r == FastQueryResult::Ok && !cur_sv.empty()) {
            if (!is_base64url_sv(cur_sv)) {
                return make_fast_aeds_error(req, 400, "Invalid search cursor.", "search_cursor_invalid");
            }
            std::int32_t parsed_off = 0;
            const auto cerr = try_verify_search_cursor(runtime.cursor_key, cur_sv, snap->generation, keyword, sort_mode, parsed_off);
            if (cerr != SearchCursorError::Ok) {
                switch (cerr) {
                    case SearchCursorError::Invalid: return make_fast_aeds_error(req, 400, "Invalid search cursor.");
                    case SearchCursorError::Mismatch: return make_fast_aeds_error(req, 400, "Search cursor does not match query.");
                    case SearchCursorError::Conflict: return make_fast_aeds_error(req, 409, "The public search index changed. Reload from the first page.");
                    case SearchCursorError::BadOffset: return make_fast_aeds_error(req, 400, "Invalid search cursor offset.");
                    default: break;
                }
            }
            offset = static_cast<std::size_t>(parsed_off);
        }

        const bool sort_latest = (sort_mode == "latest");
        char key_buf[640];
        std::string cache_key_heap;
        std::string_view cache_key;
        {
            char* p = key_buf;
            std::memcpy(p, sort_latest ? "v2|1|" : "v2|0|", 5);
            p += 5;
            p = std::to_chars(p, key_buf + 48, offset).ptr;
            *p++ = '|';
            p = std::to_chars(p, key_buf + 64, size).ptr;
            *p++ = '|';
            const std::size_t prefix_len = static_cast<std::size_t>(p - key_buf);
            if (prefix_len + keyword.size() <= sizeof(key_buf)) [[likely]] {
                std::memcpy(p, keyword.data(), keyword.size());
                cache_key = std::string_view(key_buf, prefix_len + keyword.size());
            } else {
                cache_key_heap.reserve(prefix_len + keyword.size());
                cache_key_heap.append(key_buf, prefix_len);
                cache_key_heap.append(keyword);
                cache_key = cache_key_heap;
            }
        }

        if (req.on_reactor_thread) {
            auto borrowed = snap->search_engine.try_borrow_cached_frame_nonblocking(cache_key);
            if (!borrowed) return http::Response::defer_to_work_pool();
            const auto* cached_frame = borrowed.get();
            const bool need_worker_gz = cached_frame->may_cache_gzip && !cached_frame->gzip() &&
                http::dynamic_gzip_size_eligible(cached_frame->raw.size()) &&
                req.method == Method::Get && req.accepts_gzip();
            if (need_worker_gz) return http::Response::defer_to_work_pool();
            if (!runtime.publications.is_current_raw(snap)) [[unlikely]] return make_unavailable_error(req);
            const std::span<const std::uint8_t> raw = cached_frame->raw;
            auto gzip = cached_frame->gzip();
            auto resp = http::Response::aeds_shared_gz_pinned(
                borrowed.detach_pin(), raw, gzip.value_or(std::span<const std::uint8_t>{}));
            resp.allow_dynamic_gzip = !gzip && http::dynamic_gzip_size_eligible(raw.size());
            resp.set_no_store();
            resp.set_header(wire::headers::SearchIndexGeneration, snap->generation_header);
            return resp;
        }

        auto cached_frame = snap->search_engine.get_or_compute_cached_frame(cache_key, [&]() {
            auto sr = snap->search_engine.search_page(keyword, std::nullopt, std::nullopt, sort_latest, offset, static_cast<std::size_t>(size));
            std::string next_cursor;
            if (sr.has_more && !sr.page_hits.empty()) {
                next_cursor = make_search_cursor(
                    runtime.cursor_key, snap->generation, keyword, sort_mode,
                    static_cast<std::int32_t>(offset + sr.page_hits.size()));
            }
            return snap->search_engine.encode_public_search_v2_frame(
                snap->generation, sr.total_matches, sr.page_hits, snap->articles, next_cursor,
                sr.total_relation, sr.primary_count, sr.relaxed_count);
        });

        if (!runtime.publications.is_current_raw(snap)) [[unlikely]] return make_unavailable_error(req);
        const std::span<const std::uint8_t> raw = cached_frame->raw;
        auto gzip = cached_frame->gzip();
        bool allow_dynamic_gzip = !gzip && http::dynamic_gzip_size_eligible(raw.size());
        if (allow_dynamic_gzip && cached_frame->may_cache_gzip && req.method == Method::Get) {
            if (req.accepts_gzip()) {
                snap->search_engine.prepare_cached_frame_gzip(cache_key, *cached_frame);
                gzip = cached_frame->gzip();
                allow_dynamic_gzip = !gzip;
            } else {
                allow_dynamic_gzip = false;
            }
        }
        if (auto borrowed = snap->search_engine.try_borrow_cached_frame_nonblocking(cache_key)) {
            const auto* borrowed_frame = borrowed.get();
            auto borrowed_gzip = borrowed_frame->gzip();
            bool borrowed_allow_gzip = !borrowed_gzip && http::dynamic_gzip_size_eligible(borrowed_frame->raw.size());
            if (borrowed_allow_gzip && borrowed_frame->may_cache_gzip && req.method == Method::Get &&
                !req.accepts_gzip()) {
                borrowed_allow_gzip = false;
            }
            auto resp = http::Response::aeds_shared_gz_pinned(
                borrowed.detach_pin(), borrowed_frame->raw,
                borrowed_gzip.value_or(std::span<const std::uint8_t>{}));
            resp.allow_dynamic_gzip = borrowed_allow_gzip;
            resp.set_no_store();
            resp.set_header(wire::headers::SearchIndexGeneration, snap->generation_header);
            return resp;
        }
        auto resp = http::Response::aeds_shared_gz(
            std::move(cached_frame), raw, gzip.value_or(std::span<const std::uint8_t>{}));
        resp.allow_dynamic_gzip = allow_dynamic_gzip;
        resp.set_no_store();
        resp.set_header(wire::headers::SearchIndexGeneration, snap->generation_header);
        return resp;
    }, kFastQueryNoexcept);

    router.add(Method::Get, wire::routes::PublicIndex, [&runtime](const http::Request& req) {
        auto guard = runtime.publications.current_guard();
        if (!guard) [[unlikely]] return make_unavailable_error(req);
        const PublicSnapshot* snap = guard.get();
        std::string_view gen_sv;
        const auto gr = try_query_bounded_fast(req, "generation", 20, gen_sv);
        if (gr == FastQueryResult::Duplicate) return make_fast_aeds_error(req, 400, "Duplicate query parameter.");
        if (gr == FastQueryResult::TooLong) return make_fast_aeds_error(req, 400, "Query parameter exceeds length limit.");
        const bool has_gen = (gr == FastQueryResult::Ok);
        if (has_gen && gen_sv != snap->generation_header) {
            return http::Response::aeds_error(409, "The search index changed. Reload it from page 1.", {}, req.trace_id);
        }
        int page = 1;
        std::string_view page_sv;
        const auto pr = try_query_bounded_fast(req, "page", 10, page_sv);
        if (pr == FastQueryResult::Duplicate) return make_fast_aeds_error(req, 400, "Duplicate query parameter.");
        if (pr == FastQueryResult::TooLong) return make_fast_aeds_error(req, 400, "Query parameter exceeds length limit.");
        if (pr == FastQueryResult::Ok) {
            auto p = parse_int<std::int32_t>(page_sv, true);
            if (!p || *p < 1 || (*p > 1 && !has_gen)) {
                return http::Response::aeds_error(400, "Invalid search index page or missing generation.", {}, req.trace_id);
            }
            page = *p;
        }
        constexpr std::size_t kPageSize = wire::limits::SearchIndexPageSize;
        const std::size_t total_articles = snap->articles.size();
        const std::size_t total_pages = std::max<std::size_t>(1, (total_articles + kPageSize - 1) / kPageSize);
        if (static_cast<std::size_t>(page) > total_pages || total_pages > wire::limits::SearchIndexMaxPages) {
            return http::Response::aeds_error(404, "Index page not found.", {}, req.trace_id);
        }
        const std::size_t page_index = static_cast<std::size_t>(page - 1);
        if (page_index < snap->preencoded_search_index_pages.size() &&
            !snap->preencoded_search_index_pages[page_index].empty()) {
            if (!runtime.publications.is_current_raw(snap)) [[unlikely]] return make_unavailable_error(req);
            char pages_buf[24];
            auto [pep, pec] = std::to_chars(pages_buf, pages_buf + sizeof(pages_buf), total_pages);
            auto resp = make_aeds_borrowed(req, guard, snap->preencoded_search_index_pages[page_index]);
            resp.set_no_store();
            resp.set_header(wire::headers::SearchIndexGeneration, snap->generation_header);
            resp.set_header(wire::headers::SearchIndexPages, std::string_view(pages_buf, static_cast<std::size_t>(pep - pages_buf)));
            return resp;
        }
        const std::size_t start = page_index * kPageSize;
        const std::size_t end = std::min(total_articles, start + kPageSize);
        std::vector<contracts::SearchHit> hits;
        hits.reserve(end - start);
        for (std::size_t i = start; i < end; ++i) {
            contracts::SearchHit h;
            h.article_id = snap->articles[i].id;
            hits.push_back(h);
        }
        auto frame = snap->search_engine.encode_legacy_fas4_frame(snap->generation, hits, snap->articles);
        if (!runtime.publications.is_current_raw(snap)) [[unlikely]] return make_unavailable_error(req);
        char pages_buf[24];
        auto [pep, pec] = std::to_chars(pages_buf, pages_buf + sizeof(pages_buf), total_pages);
        auto resp = http::Response::aeds_owned(std::move(frame));
        resp.set_no_store();
        resp.set_header(wire::headers::SearchIndexGeneration, snap->generation_header);
        resp.set_header(wire::headers::SearchIndexPages, std::string_view(pages_buf, static_cast<std::size_t>(pep - pages_buf)));
        return resp;
    }, kFastQueryNoexcept);

    if (runtime.capabilities.local_search_corpus) {
        router.add_methods(kReadMethods, wire::routes::PublicSearchCorpus, [&runtime](const http::Request& req) {
            auto guard = runtime.publications.current_guard();
            if (!guard) [[unlikely]] return make_unavailable_error(req);
            const PublicSnapshot* snap = guard.get();
            std::string_view gen_sv, page_sv;
            const auto gr = try_query_bounded_fast(req, "generation", 20, gen_sv);
            if (gr == FastQueryResult::Duplicate) return make_fast_aeds_error(req, 400, "Duplicate query parameter.");
            if (gr == FastQueryResult::TooLong) return make_fast_aeds_error(req, 400, "Query parameter exceeds length limit.");
            const auto pr = try_query_bounded_fast(req, "page", 10, page_sv);
            if (pr == FastQueryResult::Duplicate) return make_fast_aeds_error(req, 400, "Duplicate query parameter.");
            if (pr == FastQueryResult::TooLong) return make_fast_aeds_error(req, 400, "Query parameter exceeds length limit.");
            const bool has_gen = (gr == FastQueryResult::Ok);
            int page = 1;
            if (pr == FastQueryResult::Ok) {
                auto p = parse_int<std::int32_t>(page_sv, true);
                if (!p || *p < 1) {
                    return http::Response::aeds_error(400, "Invalid search corpus page.", {}, req.trace_id);
                }
                page = *p;
            }
            const bool is_head = (req.method == Method::Head);
            if ((is_head || page > 1) && !has_gen) {
                return http::Response::aeds_error(400, "A search generation is required.", {}, req.trace_id);
            }
            if (has_gen && gen_sv != snap->generation_header) {
                return http::Response::aeds_error(409, "The search corpus changed. Reload it from page 1.", {}, req.trace_id);
            }
            const std::size_t page_count = snap->search_engine.local_fspk_page_count();
            if (page_count == 0) {
                return http::Response::aeds_error(503, "The search corpus is unavailable.", {}, req.trace_id);
            }
            if (static_cast<std::size_t>(page) > page_count) {
                return http::Response::aeds_error(404, "Search corpus page not found.", {}, req.trace_id);
            }

            const std::size_t pidx = static_cast<std::size_t>(page - 1);
            auto page_bytes = snap->search_engine.local_fspk_page(pidx);
            std::string_view etag = snap->search_engine.local_fspk_page_etag(pidx);
            if (!runtime.publications.is_current_raw(snap)) [[unlikely]] return make_unavailable_error(req);
            char pages_buf[24];
            auto [pep, pec] = std::to_chars(pages_buf, pages_buf + sizeof(pages_buf), page_count);
            const std::string_view pages_sv(pages_buf, static_cast<std::size_t>(pep - pages_buf));

            if (is_head) {
                http::Response head_resp;
                head_resp.status = 204;
                head_resp.set_no_store();
                head_resp.set_header(wire::headers::SearchIndexGeneration, snap->generation_header);
                head_resp.set_header(wire::headers::SearchIndexPages, pages_sv);
                head_resp.set_header("ETag", etag);
                return head_resp;
            }

            if (if_none_match_matches(req, etag)) {
                http::Response not_mod;
                not_mod.status = 304;
                not_mod.set_no_store();
                not_mod.set_header(wire::headers::SearchIndexGeneration, snap->generation_header);
                not_mod.set_header(wire::headers::SearchIndexPages, pages_sv);
                not_mod.set_header("ETag", etag);
                return not_mod;
            }

            // V2 SearchCorpusPatch (application/vnd.fsus.search-patch) on continuation pages (page >= 2)
            if (page > 1) {
                std::string_view base_gen_sv;
                const auto bgr = try_query_bounded_fast(req, "baseGeneration", 20, base_gen_sv);
                if (bgr == FastQueryResult::Duplicate) return make_fast_aeds_error(req, 400, "Duplicate query parameter.");
                if (bgr == FastQueryResult::TooLong) return make_fast_aeds_error(req, 400, "Query parameter exceeds length limit.");
                auto accept_hdr = req.header("Accept");
                auto inm_hdr = req.header("If-None-Match");
                if (bgr == FastQueryResult::Ok && accept_hdr && inm_hdr &&
                    accept_hdr->find("application/vnd.fsus.search-patch") != std::string_view::npos) {
                    if (auto base_gen = parse_int<std::int64_t>(base_gen_sv, true)) {
                        if (auto v2p = snap->search_engine.local_fspk_v2_patch_for(pidx, *base_gen, *inm_hdr)) {
                            http::Response resp;
                            resp.status = 200;
                            resp.set_content_type("application/vnd.fsus.search-patch");
                            attach_rcu_owner(req, resp, guard);
                            resp.shared_body = v2p->bytes;
                            resp.set_no_store();
                            resp.set_header(wire::headers::SearchIndexGeneration, snap->generation_header);
                            resp.set_header(wire::headers::SearchIndexPages, pages_sv);
                            resp.set_header(wire::headers::SearchCorpusTargetDigest, v2p->target_digest_hex);
                            return resp;
                        }
                    }
                }
            }

            // Optional V3 FSPT v4 binary delta patch when client sends X-Fsus-Search-Corpus-Delta-From
            if (page == 1) {
                if (auto delta_base = req.header("X-Fsus-Search-Corpus-Delta-From")) {
                    if (auto patch = snap->search_engine.local_fspk_delta_for(*delta_base)) {
                        auto resp = make_aeds_borrowed(req, guard, *patch);
                        resp.set_no_store();
                        resp.set_header("X-Fsus-Search-Corpus-Delta", "fspt-v4");
                        resp.set_header(wire::headers::SearchIndexGeneration, snap->generation_header);
                        resp.set_header(wire::headers::SearchIndexPages, pages_sv);
                        resp.set_header("ETag", etag);
                        return resp;
                    }
                }
            }

            auto resp = make_aeds_borrowed_gz(req, guard, page_bytes, snap->search_engine.local_fspk_page_gzip(pidx));
            resp.set_no_store();
            resp.set_header(wire::headers::SearchIndexGeneration, snap->generation_header);
            resp.set_header(wire::headers::SearchIndexPages, pages_sv);
            resp.set_header("ETag", etag);
            return resp;
        }, kFastQueryNoexcept);
    }

    if (runtime.capabilities.wide_search_corpus) {
        router.add_methods(kReadMethods, wire::routes::PublicSearchWideManifest, [&runtime](const http::Request& req) {
            if (!runtime.lease.is_current()) [[unlikely]] return make_unavailable_error(req);
            auto guard = runtime.publications.current_guard();
            if (!guard) [[unlikely]] return make_unavailable_error(req);
            const PublicSnapshot* snap = guard.get();
            auto manifest_bytes = snap->search_engine.wide_manifest_frame();
            if (manifest_bytes.empty()) return make_unavailable_error(req);

            const bool is_head = (req.method == Method::Head);
            if (is_head) {
                std::string_view gen_sv, dig_sv;
                const auto gr = try_query_bounded_fast(req, "generation", 19, gen_sv);
                if (auto err = query_result_to_error(req, gr)) return std::move(*err);
                const auto dr = try_query_bounded_fast(req, "digest", 64, dig_sv);
                if (auto err = query_result_to_error(req, dr)) return std::move(*err);
                if (gr != FastQueryResult::Ok || dr != FastQueryResult::Ok) {
                    return make_fast_aeds_error(req, 400, "Provide the exact wide search corpus coordinates.");
                }
                auto parsed_gen = parse_int<std::int64_t>(gen_sv, true);
                if (!parsed_gen) {
                    return make_fast_aeds_error(req, 400, "Use a canonical public search generation.");
                }
                if (!is_lower_hex(dig_sv, 64)) {
                    return make_fast_aeds_error(req, 400, "Use the bound wide search manifest digest.");
                }
                if (*parsed_gen != snap->generation || dig_sv != snap->search_engine.wide_manifest_digest()) {
                    return make_fast_aeds_error(req, 409, "The wide search corpus changed.");
                }
            }

            const std::size_t wide_pages = snap->search_engine.wide_shard_page_count();
            if (!runtime.lease.is_current() || !runtime.publications.is_current_raw(snap)) [[unlikely]] {
                return make_unavailable_error(req);
            }

            char pages_buf[24];
            auto [pep, pec] = std::to_chars(pages_buf, pages_buf + sizeof(pages_buf), wide_pages);
            const std::string_view pages_sv(pages_buf, static_cast<std::size_t>(pep - pages_buf));
            http::Response resp = is_head
                ? http::Response{}
                : make_aeds_borrowed_gz(req, guard, manifest_bytes, snap->search_engine.wide_manifest_frame_gzip());
            if (is_head) resp.status = 204;
            resp.set_no_store();
            resp.set_header(wire::headers::SearchIndexGeneration, snap->generation_header);
            resp.set_header(wire::headers::SearchCorpusDigest, snap->search_engine.wide_manifest_digest());
            resp.set_header(wire::headers::SearchIndexPages, pages_sv);
            return resp;
        }, kFastQueryNoexcept);

        router.add(Method::Get, wire::routes::PublicSearchWidePage, [&runtime](const http::Request& req) {
            auto page_sv = req.route_param("page");
            auto page_num = page_sv ? parse_int<std::int32_t>(*page_sv, true) : std::nullopt;
            if (!page_num || *page_num < 1) {
                return make_fast_aeds_error(req, 400, "Use a canonical wide search page number.");
            }
            if (!runtime.lease.is_current()) [[unlikely]] return make_unavailable_error(req);
            auto guard = runtime.publications.current_guard();
            if (!guard) [[unlikely]] return make_unavailable_error(req);
            const PublicSnapshot* snap = guard.get();

            std::string_view gen_sv, dig_sv;
            const auto gr = try_query_bounded_fast(req, "generation", 19, gen_sv);
            if (auto err = query_result_to_error(req, gr)) return std::move(*err);
            const auto dr = try_query_bounded_fast(req, "digest", 64, dig_sv);
            if (auto err = query_result_to_error(req, dr)) return std::move(*err);
            if (gr != FastQueryResult::Ok || dr != FastQueryResult::Ok) {
                return make_fast_aeds_error(req, 400, "Provide the exact wide search corpus coordinates.");
            }
            auto parsed_gen = parse_int<std::int64_t>(gen_sv, true);
            if (!parsed_gen) {
                return make_fast_aeds_error(req, 400, "Use a canonical public search generation.");
            }
            if (!is_lower_hex(dig_sv, 64)) {
                return make_fast_aeds_error(req, 400, "Use the bound wide search manifest digest.");
            }
            if (*parsed_gen != snap->generation || dig_sv != snap->search_engine.wide_manifest_digest()) {
                return make_fast_aeds_error(req, 409, "The wide search corpus changed.");
            }

            const std::size_t wide_pages = snap->search_engine.wide_shard_page_count();
            const std::size_t idx = static_cast<std::size_t>(*page_num - 1);
            if (idx >= wide_pages) {
                return make_fast_aeds_error(req, 404, "Wide search corpus page not found.");
            }
            const std::string_view sha_sv = snap->search_engine.wide_shard_page_sha256(idx);
            char etag_buf[80];
            std::string etag_heap;
            std::string_view etag;
            if (sha_sv.size() + 2 <= sizeof(etag_buf)) [[likely]] {
                etag_buf[0] = '"';
                std::memcpy(etag_buf + 1, sha_sv.data(), sha_sv.size());
                etag_buf[sha_sv.size() + 1] = '"';
                etag = std::string_view(etag_buf, sha_sv.size() + 2);
            } else {
                etag_heap = std::format("\"{}\"", sha_sv);
                etag = etag_heap;
            }

            if (!runtime.lease.is_current() || !runtime.publications.is_current_raw(snap)) [[unlikely]] {
                return make_unavailable_error(req);
            }

            char pages_buf[24];
            auto [pep, pec] = std::to_chars(pages_buf, pages_buf + sizeof(pages_buf), wide_pages);
            const std::string_view pages_sv(pages_buf, static_cast<std::size_t>(pep - pages_buf));

            if (if_none_match_matches(req, etag)) {
                http::Response not_mod;
                not_mod.status = 304;
                not_mod.set_no_store();
                not_mod.set_header(wire::headers::SearchIndexGeneration, snap->generation_header);
                not_mod.set_header(wire::headers::SearchCorpusDigest, snap->search_engine.wide_manifest_digest());
                not_mod.set_header(wire::headers::SearchIndexPages, pages_sv);
                not_mod.set_header("ETag", etag);
                return not_mod;
            }

            if (auto shard = snap->search_engine.wide_shard_page(idx)) {
                auto resp = make_aeds_borrowed_gz(
                    req, guard, *shard, snap->search_engine.wide_shard_page_gzip(idx));
                resp.set_no_store();
                resp.set_header(wire::headers::SearchIndexGeneration, snap->generation_header);
                resp.set_header(wire::headers::SearchCorpusDigest, snap->search_engine.wide_manifest_digest());
                resp.set_header(wire::headers::SearchIndexPages, pages_sv);
                resp.set_header("ETag", etag);
                return resp;
            }

            // Disk-spooled identity still needs a worker pread. Gzip clients can
            // borrow the retained representation on the reactor.
            const auto spool_gzip = snap->search_engine.wide_shard_page_gzip(idx);
            if (req.method == Method::Get && req.accepts_gzip() && !spool_gzip.empty()) {
                auto resp = make_aeds_borrowed_gz(req, guard, {}, spool_gzip);
                resp.set_no_store();
                resp.set_header(wire::headers::SearchIndexGeneration, snap->generation_header);
                resp.set_header(wire::headers::SearchCorpusDigest, snap->search_engine.wide_manifest_digest());
                resp.set_header(wire::headers::SearchIndexPages, pages_sv);
                resp.set_header("ETag", etag);
                return resp;
            }

            // Disk-spooled wide shard (> 32 MiB): never execute blocking pread on reactor thread!
            if (req.on_reactor_thread) {
                return http::Response::defer_to_work_pool();
            }
            auto bytes = snap->search_engine.read_wide_shard_page_bytes(idx);
            if (!bytes) {
                return make_fast_aeds_error(req, 404, "Wide search corpus page not found.");
            }
            auto resp = http::Response::aeds_owned(std::move(*bytes));
            resp.allow_dynamic_gzip = true;
            resp.set_no_store();
            resp.set_header(wire::headers::SearchIndexGeneration, snap->generation_header);
            resp.set_header(wire::headers::SearchCorpusDigest, snap->search_engine.wide_manifest_digest());
            resp.set_header(wire::headers::SearchIndexPages, pages_sv);
            resp.set_header("ETag", etag);
            return resp;
        }, kFastQueryNoexcept);
    }

    // 6. Feeds, Sitemap, Robots, Manifest, Integrity Keys & Shell Pages (Zero-Copy Precompressed Gzip, zero-throw reactor fast path!)
    auto serve_rss = [&runtime](const http::Request& req) {
        auto guard = runtime.publications.current_guard();
        if (!guard) [[unlikely]] return make_unavailable_text_error();
        const PublicSnapshot* snap = guard.get();
        if (!runtime.publications.is_current_raw(snap)) [[unlikely]] return make_unavailable_text_error();
        http::Response r;
        r.status = 200;
        r.set_content_type("application/rss+xml; charset=utf-8");
        r.set_no_store();
        r.set_header(wire::headers::SearchIndexGeneration, snap->generation_header);
        attach_rcu_owner(req, r, guard);
        r.shared_body = snap->preencoded_rss.raw;
        r.precompressed_gzip_body = snap->preencoded_rss.gzip;
        return r;
    };
    router.add_methods(kReadMethods, "/feed/rss.xml", serve_rss, kFastQueryNoexcept);
    router.add_methods(kReadMethods, "/api/Article/rss", serve_rss, kFastQueryNoexcept);
    router.add_methods(kReadMethods, "/rss.xml", serve_rss, kFastQueryNoexcept);

    auto serve_atom = [&runtime](const http::Request& req) {
        auto guard = runtime.publications.current_guard();
        if (!guard) [[unlikely]] return make_unavailable_text_error();
        const PublicSnapshot* snap = guard.get();
        if (!runtime.publications.is_current_raw(snap)) [[unlikely]] return make_unavailable_text_error();
        http::Response r;
        r.status = 200;
        r.set_content_type("application/atom+xml; charset=utf-8");
        r.set_no_store();
        r.set_header(wire::headers::SearchIndexGeneration, snap->generation_header);
        attach_rcu_owner(req, r, guard);
        r.shared_body = snap->preencoded_atom.raw;
        r.precompressed_gzip_body = snap->preencoded_atom.gzip;
        return r;
    };
    router.add_methods(kReadMethods, "/feed/atom.xml", serve_atom, kFastQueryNoexcept);
    router.add_methods(kReadMethods, "/atom.xml", serve_atom, kFastQueryNoexcept);

    auto serve_json_feed = [&runtime](const http::Request& req) {
        auto guard = runtime.publications.current_guard();
        if (!guard) [[unlikely]] return make_unavailable_text_error();
        const PublicSnapshot* snap = guard.get();
        if (!runtime.publications.is_current_raw(snap)) [[unlikely]] return make_unavailable_text_error();
        http::Response r;
        r.status = 200;
        r.set_content_type("application/feed+json; charset=utf-8");
        r.set_no_store();
        r.set_header(wire::headers::SearchIndexGeneration, snap->generation_header);
        attach_rcu_owner(req, r, guard);
        r.shared_body = snap->preencoded_feed_json_blob.raw;
        r.precompressed_gzip_body = snap->preencoded_feed_json_blob.gzip;
        return r;
    };
    router.add_methods(kReadMethods, "/feed/feed.json", serve_json_feed, kFastQueryNoexcept);
    router.add_methods(kReadMethods, "/feed.json", serve_json_feed, kFastQueryNoexcept);

    router.add_methods(kReadMethods, "/sitemap.xml", [&runtime](const http::Request& req) {
        auto guard = runtime.publications.current_guard();
        if (!guard) [[unlikely]] return make_unavailable_text_error();
        const PublicSnapshot* snap = guard.get();
        if (!runtime.publications.is_current_raw(snap)) [[unlikely]] return make_unavailable_text_error();
        http::Response r;
        r.status = 200;
        r.set_content_type("application/xml; charset=utf-8");
        r.set_no_store();
        r.set_header(wire::headers::SearchIndexGeneration, snap->generation_header);
        attach_rcu_owner(req, r, guard);
        r.shared_body = snap->sitemap->root.raw;
        r.precompressed_gzip_body = snap->sitemap->root.gzip;
        return r;
    }, kFastQueryNoexcept);

    router.add_methods(kReadMethods, "/sitemap/{page:int}.xml", [&runtime](const http::Request& req) {
        std::int32_t page = req.route_i32("page").value_or(0);
        auto guard = runtime.publications.current_guard();
        if (!guard) [[unlikely]] return make_unavailable_text_error();
        const PublicSnapshot* snap = guard.get();
        if (page <= 0 || static_cast<std::size_t>(page) > snap->sitemap->pages.size()) {
            return http::Response::text("Sitemap page not found.", 404);
        }
        const auto& blob = *snap->sitemap->pages[static_cast<std::size_t>(page - 1)];
        if (!runtime.publications.is_current_raw(snap)) [[unlikely]] return make_unavailable_text_error();
        http::Response r;
        r.status = 200;
        r.set_content_type("application/xml; charset=utf-8");
        r.set_no_store();
        r.set_header(wire::headers::SearchIndexGeneration, snap->generation_header);
        attach_rcu_owner(req, r, guard);
        r.shared_body = blob.raw;
        r.precompressed_gzip_body = blob.gzip;
        return r;
    }, kFastQueryNoexcept);

    router.add_methods(kReadMethods, "/robots.txt", [&runtime](const http::Request& req) {
        auto guard = runtime.publications.current_guard();
        if (!guard) [[unlikely]] return make_unavailable_text_error();
        const PublicSnapshot* snap = guard.get();
        if (!runtime.publications.is_current_raw(snap)) [[unlikely]] return make_unavailable_text_error();
        http::Response r;
        r.status = 200;
        r.set_content_type("text/plain; charset=utf-8");
        r.set_no_store();
        attach_rcu_owner(req, r, guard);
        r.shared_body = snap->preencoded_robots_txt;
        return r;
    }, kFastOpenNoexcept);

    router.add(Method::Get, "/manifest.webmanifest", [&runtime](const http::Request& req) {
        auto guard = runtime.publications.current_guard();
        if (!guard) [[unlikely]] return make_unavailable_text_error();
        const PublicSnapshot* snap = guard.get();
        if (!runtime.publications.is_current_raw(snap)) [[unlikely]] return make_unavailable_text_error();
        http::Response r;
        r.status = 200;
        r.set_content_type("application/manifest+json; charset=utf-8");
        attach_rcu_owner(req, r, guard);
        r.shared_body = snap->preencoded_manifest_json;
        return r;
    }, kFastOpenNoexcept);

    {
        // Pre-encode and pre-gzip immutable /integrity/keys.json once at route registration (zero per-request JSON/gzip work).
        json::Array keys_arr;
        bool found_current = false;
        for (const auto& k : runtime.capabilities.integrity_keys) {
            if (k.key_id == runtime.capabilities.current_signing_key_id) found_current = true;
            json::Object ko;
            ko.emplace_back("keyId", k.key_id);
            ko.emplace_back("algorithm", k.algorithm);
            ko.emplace_back("version", static_cast<std::int64_t>(k.version));
            ko.emplace_back("publicKey", k.public_key_b64url);
            if (k.revoked_at_utc) ko.emplace_back("revokedAtUtc", *k.revoked_at_utc);
            if (k.compromised_at_utc) ko.emplace_back("compromisedAtUtc", *k.compromised_at_utc);
            keys_arr.emplace_back(std::move(ko));
        }
        json::Object root;
        root.emplace_back("manifestVersion", std::int64_t{1});
        root.emplace_back("kind", "integrity-key-registry");
        root.emplace_back("hashAlgorithm", "sha256");
        if (found_current) {
            root.emplace_back("currentKeyId", runtime.capabilities.current_signing_key_id);
        }
        root.emplace_back("keys", std::move(keys_arr));
        const std::string body_str = json::stringify(json::Value(std::move(root)));
        auto keys_blob = std::make_shared<PrecompressedBlob>();
        keys_blob->raw.assign(
            reinterpret_cast<const std::uint8_t*>(body_str.data()),
            reinterpret_cast<const std::uint8_t*>(body_str.data()) + body_str.size());
        if (keys_blob->raw.size() >= 256) {
            auto gz = zip::gzip_compress(keys_blob->raw, 6);
            if (gz.size() + 32 < keys_blob->raw.size()) {
                keys_blob->gzip = std::move(gz);
            }
        }
        router.add(Method::Get, "/integrity/keys.json", [keys_blob = std::move(keys_blob)](const http::Request&) {
            http::Response resp;
            resp.status = 200;
            resp.set_content_type("application/json; charset=utf-8");
            resp.lifetime_guard = keys_blob;
            resp.shared_body = keys_blob->raw;
            resp.precompressed_gzip_body = keys_blob->gzip;
            resp.set_header("Cache-Control", "public, max-age=60, stale-while-revalidate=300");
            resp.set_header("Vary", "Accept-Encoding");
            return resp;
        }, kFastOpenNoexcept);
    }

    auto serve_article_html = [&runtime](const http::Request& req) {
        std::int32_t id = req.route_i32("id").value_or(0);
        auto guard = runtime.publications.current_guard();
        if (!guard) [[unlikely]] return make_unavailable_text_error();
        const PublicSnapshot* snap = guard.get();
        http::Response resp;
        if (auto pit = snap->prewarmed_articles.find(id);
            pit != snap->prewarmed_articles.end() && pit->second && !pit->second->page_html.empty()) {
            if (!runtime.publications.is_current_raw(snap)) [[unlikely]] return make_unavailable_text_error();
            const PublishedArticleArtifact* art = pit->second.get();
            resp = make_html_borrowed_gz(req, guard, art->page_html, art->page_html_gzip);
            if (art->has_cover) {
                resp.set_header(wire::headers::PublicArticleMediaPresent, "1");
            }
            return resp;
        }
        bool has_cover = false;
        bool known_cover = false;
        if (req.on_reactor_thread) {
            if (auto borrowed = snap->cold_article_cache
                    ? snap->cold_article_cache->try_borrow_nonblocking(id, ArticleArtifactFormat::Html)
                    : ColdArticleCache::Borrow{}) {
                if (!runtime.publications.is_current_raw(snap)) [[unlikely]] return make_unavailable_text_error();
                const PublishedArticleArtifact* ap = borrowed.get();
                has_cover = ap->has_cover;
                known_cover = true;
                resp = http::Response::html_shared_gz_pinned(
                    borrowed.detach_pin(), ap->page_html, ap->page_html_gzip);
            } else if (auto it = snap->preencoded_article_html.find(id); it != snap->preencoded_article_html.end()) {
                if (!runtime.publications.is_current_raw(snap)) [[unlikely]] return make_unavailable_text_error();
                resp = make_html_borrowed(req, guard, it->second);
            } else if (snap->article_index_by_id.contains(id)) {
                return http::Response::defer_to_work_pool(http::WorkerLane::ColdArticle);
            } else {
                if (!runtime.publications.is_current_raw(snap)) [[unlikely]] return make_unavailable_text_error();
                return http::Response::text("Article not found.", 404, "text/plain; charset=utf-8");
            }
        } else {
            ColdArticleCache::WaitRegistration wait;
            if (auto art = snap->resolve_article_artifact(id, ArticleArtifactFormat::Html,
                                                         req.allow_deferred_response ? &wait : nullptr)) {
                if (!runtime.publications.is_current_raw(snap)) [[unlikely]] return make_unavailable_text_error();
                if (snap->cold_article_cache) {
                    if (auto borrowed = snap->cold_article_cache->try_borrow_nonblocking(
                            id, ArticleArtifactFormat::Html)) {
                        const PublishedArticleArtifact* ap = borrowed.get();
                        has_cover = ap->has_cover;
                        known_cover = true;
                        resp = http::Response::html_shared_gz_pinned(
                            borrowed.detach_pin(), ap->page_html, ap->page_html_gzip);
                    }
                }
                if (resp.shared_body.empty()) {
                    const PublishedArticleArtifact* ap = art.get();
                    has_cover = ap->has_cover;
                    known_cover = true;
                    resp = http::Response::html_shared_gz(std::move(art), ap->page_html, ap->page_html_gzip);
                }
            } else if (wait) {
                return defer_article_response(std::move(wait), guard.to_shared(), runtime.publications, [id](const auto& completed_snap, auto art) {
                    http::Response out;
                    if (completed_snap.cold_article_cache) {
                        if (auto borrowed = completed_snap.cold_article_cache->try_borrow_nonblocking(
                                id, ArticleArtifactFormat::Html)) {
                            const PublishedArticleArtifact* ap = borrowed.get();
                            out = http::Response::html_shared_gz_pinned(
                                borrowed.detach_pin(), ap->page_html, ap->page_html_gzip);
                            if (ap->has_cover) out.set_header(wire::headers::PublicArticleMediaPresent, "1");
                            return out;
                        }
                    }
                    out = http::Response::html_shared_gz(art, art->page_html, art->page_html_gzip);
                    if (art->has_cover) out.set_header(wire::headers::PublicArticleMediaPresent, "1");
                    return out;
                });
            } else if (auto it = snap->preencoded_article_html.find(id); it != snap->preencoded_article_html.end()) {
                if (!runtime.publications.is_current_raw(snap)) [[unlikely]] return make_unavailable_text_error();
                resp = make_html_borrowed(req, guard, it->second);
                resp.allow_dynamic_gzip = true;
            } else {
                if (!runtime.publications.is_current_raw(snap)) [[unlikely]] return make_unavailable_text_error();
                return http::Response::text("Article not found.", 404, "text/plain; charset=utf-8");
            }
        }
        if (known_cover) {
            if (has_cover) resp.set_header(wire::headers::PublicArticleMediaPresent, "1");
        } else if (auto idx_it = snap->article_index_by_id.find(id);
                   idx_it != snap->article_index_by_id.end() &&
                   (!snap->articles[idx_it->second].cover_url.empty() || snap->articles_with_published_media.contains(id))) {
            resp.set_header(wire::headers::PublicArticleMediaPresent, "1");
        }
        return resp;
    };
    router.add(Method::Get, "/article/{id:int}", serve_article_html, kFastQueryNoexcept);
    router.add(Method::Get, "/articles/{id:int}", serve_article_html, kFastQueryNoexcept);

    auto is_en_locale = [](const http::Request& req) noexcept -> bool {
        auto loc = req.cookie("fsus_locale");
        if (!loc) loc = req.cookie("fsus-locale");
        return loc && (*loc == "en" || *loc == "en-US");
    };
    auto serve_shell = [&runtime, is_en_locale](const http::Request& req, bool public_index, bool no_store) {
        auto guard = runtime.publications.current_guard();
        if (!guard) [[unlikely]] return make_unavailable_text_error();
        const PublicSnapshot* snap = guard.get();
        if (!runtime.publications.is_current_raw(snap)) [[unlikely]] return make_unavailable_text_error();
        const bool en = is_en_locale(req) && !snap->preencoded_index_shell_en_html.empty();
        const auto& index = en ? snap->preencoded_public_index_en : snap->preencoded_public_index;
        const bool bootstrapped = public_index && !index.raw.empty();
        const auto& raw = bootstrapped ? index.raw
            : en ? snap->preencoded_index_shell_en_html : snap->preencoded_index_shell_html;
        const auto& gzip = bootstrapped ? index.gzip
            : en ? snap->preencoded_index_shell_en_gzip : snap->preencoded_index_shell_gzip;
        auto r = make_html_borrowed_gz(req, guard, raw, gzip);
        if (no_store) r.set_no_store();
        return r;
    };
    router.add(Method::Get, "/", [serve_shell](const http::Request& req) {
        return serve_shell(req, true, false);
    }, kFastOpenNoexcept);
    for (std::string_view slug : {"about", "privacy", "guidelines", "copyright"}) {
        std::string route = "/" + std::string(slug);
        router.add_methods(kReadMethods, route, [&runtime, is_en_locale, s_slug = std::string(slug)](const http::Request& req) {
            auto guard = runtime.publications.current_guard();
            if (!guard) [[unlikely]] return make_unavailable_text_error();
            const PublicSnapshot* snap = guard.get();
            if (!runtime.publications.is_current_raw(snap)) [[unlikely]] return make_unavailable_text_error();
            const bool en = is_en_locale(req);
            const auto* pages = snap->site_pages.get();
            const auto* blob = pages ? find_site_page_blob(en ? pages->en_html_by_slug : pages->html_by_slug, s_slug) : nullptr;
            http::Response r = (blob && !blob->raw.empty())
                ? make_html_borrowed_gz(req, guard, blob->raw, blob->gzip)
                : make_html_borrowed_gz(req, guard, snap->preencoded_index_shell_html, snap->preencoded_index_shell_gzip);
            r.set_no_store();
            r.set_header("Content-Language", "zh-CN");
            bool configured = false;
            if (pages) {
                const auto cfg_it = pages->configured_by_slug.find(s_slug);
                configured = cfg_it != pages->configured_by_slug.end() && cfg_it->second;
            }
            if (!configured) {
                r.set_header("X-Robots-Tag", "noindex, follow");
            }
            return r;
        }, kFastOpenNoexcept);
    }
    for (std::string_view p : {"/archive", "/search", "/category/{id:int}", "/tag/{id:int}"}) {
        router.add(Method::Get, p, [serve_shell](const http::Request& req) {
            return serve_shell(req, true, true);
        }, kFastOpenNoexcept);
    }
    for (std::string_view p : {
             "/login", "/register", "/recover", "/user/identity/mfa", "/user/messagebox", "/tag/{name}"}) {
        router.add(Method::Get, p, [serve_shell](const http::Request& req) {
            return serve_shell(req, false, true);
        }, kFastOpenNoexcept);
    }
    if (runtime.capabilities.subscription_hmac_key.has_value()) {
        router.add(Method::Get, "/subscribe", [&runtime, is_en_locale](const http::Request& req) {
            if (runtime.capabilities.public_scheme == "https" && !req.is_https) {
                return http::Response::text("Not found.", 404);
            }
            auto guard = runtime.publications.current_guard();
            if (!guard) [[unlikely]] return make_unavailable_text_error();
            const PublicSnapshot* snap = guard.get();
            if (!runtime.publications.is_current_raw(snap)) [[unlikely]] return make_unavailable_text_error();
            const bool en = is_en_locale(req) && !snap->preencoded_index_shell_en_html.empty();
            auto r = en
                ? make_html_borrowed_gz(req, guard, snap->preencoded_index_shell_en_html, snap->preencoded_index_shell_en_gzip)
                : make_html_borrowed_gz(req, guard, snap->preencoded_index_shell_html, snap->preencoded_index_shell_gzip);
            r.set_no_store();
            r.set_header("X-Robots-Tag", "noindex, nofollow");
            r.set_header("Referrer-Policy", "no-referrer");
            return r;
        }, kFastOpenNoexcept);
    }
    if (runtime.capabilities.admin_enabled) {
        auto serve_admin_shell = [&runtime](const http::Request& req) {
            auto guard = runtime.publications.current_guard();
            if (!guard) [[unlikely]] return make_unavailable_text_error();
            const PublicSnapshot* snap = guard.get();
            if (!runtime.publications.is_current_raw(snap)) [[unlikely]] return make_unavailable_text_error();
            const auto& raw = snap->preencoded_admin_shell_html.empty()
                ? snap->preencoded_index_shell_html
                : snap->preencoded_admin_shell_html;
            const auto& gz = snap->preencoded_admin_shell_html.empty()
                ? snap->preencoded_index_shell_gzip
                : snap->preencoded_admin_shell_gzip;
            auto r = make_html_borrowed_gz(req, guard, raw, gz);
            r.set_no_store();
            r.set_header("X-Robots-Tag", "noindex");
            return r;
        };
        const http::RouteMetadata kAdminHtml{RatePolicy::None, true, false, true, false, true};
        for (std::string_view p : {
                 "/admin", "/admin/articles", "/admin/articles/write", "/admin/articles/workspace",
                 "/admin/canvas", "/admin/assets", "/admin/interaction", "/admin/site", "/admin/analytics", "/admin/identity",
                 "/admin/shield", "/admin/ops",
                 "/admin/articles/edit/{id:int}", "/admin/canvas/{id:guid}"}) {
            router.add(Method::Get, p, serve_admin_shell, kAdminHtml);
        }
    }
    router.add(Method::Get, "/user/comments", [&runtime](const http::Request& req) {
        auto guard = runtime.publications.current_guard();
        if (!guard) [[unlikely]] return make_unavailable_text_error();
        const PublicSnapshot* snap = guard.get();
        if (!runtime.publications.is_current_raw(snap)) [[unlikely]] return make_unavailable_text_error();
        auto r = make_html_borrowed_gz(req, guard, snap->preencoded_index_shell_html, snap->preencoded_index_shell_gzip);
        r.set_no_store();
        r.set_header("X-Robots-Tag", "noindex, nofollow");
        return r;
    }, kFastOpenNoexcept);
    router.add(Method::Get, "/user", [](const http::Request&) {
        http::Response r;
        r.status = 302;
        r.set_no_store();
        r.set_header("Location", "/user/identity/mfa");
        return r;
    }, kFastOpenNoexcept);

    router.add(Method::Get, "/health/ready", [&runtime](const http::Request&) {
        http::Response r;
        r.set_no_store();
        r.status = (runtime.lease.is_current() && runtime.publications.has_current()) ? 204 : 503;
        return r;
    }, kFastOpenNoexcept);
    router.add(Method::Get, "/healthz", [](const http::Request&) {
        auto r = http::Response::text("ok", 200);
        r.set_no_store();
        return r;
    }, kFastOpenNoexcept);
    router.add(Method::Get, "/readyz", [&runtime](const http::Request&) {
        bool ready = runtime.lease.is_current() && runtime.publications.has_current();
        auto r = http::Response::text(ready ? "ready" : "unavailable", ready ? 200 : 503);
        r.set_no_store();
        return r;
    }, kFastOpenNoexcept);

    // 7. Public Media (ZERO-DB PublishedMediaProjection + Wait-Free RCU 304/404 + Progressive Paced Kernel sendfile)
    router.add_methods(kReadMethods, wire::routes::PublicArticleMediaFile, [&runtime](const http::Request& req) {
        std::int32_t art_id = req.route_i32("id").value_or(0);
        auto pub_sv = req.route_param("publication");
        auto pub_id = pub_sv ? parse_int<std::int64_t>(*pub_sv, true) : std::nullopt;
        auto dig_sv = req.route_param("digest");
        if (art_id <= 0 || !pub_id || *pub_id <= 0 || !dig_sv || dig_sv->size() != 96) {
            return http::Response::text("Not found.", 404);
        }
        PublishedMediaKey mkey{};
        mkey.article_id = art_id;
        mkey.publication_id = *pub_id;
        if (!from_hex_into(*dig_sv, mkey.digest, true)) {
            return http::Response::text("Not found.", 404);
        }

        auto guard = runtime.publications.current_guard();
        if (!guard) [[unlikely]] return make_unavailable_error(req);
        const PublicSnapshot* snap = guard.get();
        auto idx_it = snap->article_index_by_id.find(art_id);
        if (idx_it == snap->article_index_by_id.end() ||
            snap->articles[idx_it->second].published_generation != *pub_id) {
            return http::Response::text("Not found.", 404);
        }

        // Zero-DB O(1) RAM projection lookup!
        auto mit = snap->published_media.find(mkey);
        if (mit == snap->published_media.end()) {
            return http::Response::text("Not found.", 404);
        }

        auto fmt = static_cast<image::MediaFormat>(mit->second.format);
        const std::size_t expected_len = mit->second.length;
        char etag_buf[98];
        etag_buf[0] = '"';
        std::memcpy(etag_buf + 1, dig_sv->data(), 96);
        etag_buf[97] = '"';
        const std::string_view etag(etag_buf, 98);

        if (if_none_match_matches(req, etag)) {
            if (!runtime.publications.is_current_raw(snap)) [[unlikely]] return make_unavailable_error(req);
            http::Response not_mod;
            not_mod.status = 304;
            not_mod.set_header("ETag", etag);
            not_mod.set_header("Cache-Control", "public, max-age=31536000, immutable");
            return not_mod;
        }

        // Never execute blocking disk openat()/fstat() syscalls on the network reactor thread!
        // 304/404 stay wait-free inline at ~100ns; 200 OK offloads disk open to WorkPool, which hands back sendfile_fd.
        if (req.on_reactor_thread) {
            return http::Response::defer_to_work_pool();
        }

        struct CachedPublicMediaDir {
            struct Entry {
                std::string path;
                sys::DirFd dir;
            };
            WaitFreeStripedRcu<Entry, 16, 16> rcu;
            std::mutex writer_mu;

            std::shared_ptr<const Entry> get_slow(const std::string& p) {
                std::lock_guard lk(writer_mu);
                if (auto cur = rcu.load(); cur && cur->dir.valid() && cur->path == p) {
                    return cur;
                }
                auto opened = sys::DirFd::try_open_dir(p, false);
                if (!opened) return nullptr;
                auto next = std::make_shared<Entry>(Entry{p, std::move(*opened)});
                rcu.store(next);
                return next;
            }
        };
        static CachedPublicMediaDir cached_root;
        std::size_t file_size = 0;
        std::optional<sys::FileFd> f;
        if (auto dir_guard = cached_root.rcu.read_guard();
            dir_guard && dir_guard->dir.valid() && dir_guard->path == runtime.capabilities.public_media_root) [[likely]] {
            f = dir_guard->dir.try_open_readonly_no_follow(*dig_sv, &file_size);
        } else {
            auto root = cached_root.get_slow(runtime.capabilities.public_media_root);
            if (!root) return http::Response::text("Not found.", 404);
            f = root->dir.try_open_readonly_no_follow(*dig_sv, &file_size);
        }
        if (!f || file_size != expected_len) return http::Response::text("Not found.", 404);
        if (!runtime.publications.is_current_raw(snap)) {
            return http::Response::text("Not found.", 404);
        }
        http::Response resp;
        resp.status = 200;
        resp.set_content_type(image::content_type_for(fmt));
        resp.set_header("ETag", etag);
        resp.set_header("Cache-Control", "public, max-age=31536000, immutable");
        resp.set_header("Incremental", "?1");
        if (req.method != Method::Head) {
            auto snap_owner = guard.to_shared();
            auto& cold = resp.ensure_cold();
            cold.sendfile_offset = 0;
            cold.sendfile_length = expected_len;
            // Progressive burst (1 MiB) + paced 8 MiB/s streaming + lock-free inter-chunk revocation check
            cold.sendfile_burst_bytes = 1024 * 1024;
            cold.sendfile_pace_bytes_per_sec = 8 * 1024 * 1024;
            cold.sendfile_still_valid = [&runtime, address = reinterpret_cast<std::uintptr_t>(snap),
                                         owner = std::weak_ptr(snap_owner)]() noexcept {
                return runtime.lease.is_current() && runtime.publications.is_current_media_owner(address, owner);
            };
            cold.sendfile_fd = std::move(*f);
        }
        return resp;
    }, kFastMediaNoexcept);

    router.add(Method::Get, wire::routes::PrivateMediaList, [&runtime](const http::Request& req) {
        auto before_q = req.query_bounded("before", 24);
        auto before_id_q = req.query_bounded("beforeId", 64);
        std::optional<std::int64_t> before_ms;
        std::optional<Uuid> before_id;
        if (before_q.has_value() || before_id_q.has_value()) {
            if (!before_q || !before_id_q) {
                throw BusinessError(Rejection::Invalid, "Invalid private media cursor.");
            }
            before_ms = parse_int<std::int64_t>(*before_q, true);
            before_id = Uuid::parse(*before_id_q);
            constexpr std::int64_t kMaxCalendarUnixMs = 253'402'300'799'999LL; // 9999-12-31T23:59:59.999Z
            if (!before_ms || *before_ms < 0 || *before_ms > kMaxCalendarUnixMs || !before_id || before_id->is_empty()) {
                throw BusinessError(Rejection::Invalid, "Invalid private media cursor.");
            }
        }
        auto finish = [&runtime](std::vector<std::uint8_t> frame) {
            auto resp = http::Response::aeds_owned(std::move(frame));
            resp.set_no_store();
            if (runtime.capabilities.private_media_resumable) {
                resp.set_header(wire::headers::PrivateMediaResumable, "1");
            }
            if (runtime.lease.webp_media()) {
                resp.set_header(wire::headers::PrivateMediaWebp, "1");
            }
            return resp;
        };
        runtime.precheck_admin_request(req);
        std::optional<Uuid> cached_admin_uuid;
        if (req.on_reactor_thread) {
            auto auth = runtime.try_admin_cached_nonblocking(req, false);
            if (auth.status == ServerRuntimeContext::CachedAuthStatus::Miss) {
                return http::Response::defer_to_work_pool();
            }
            if (auth.status != ServerRuntimeContext::CachedAuthStatus::Hit) {
                if (auth.status == ServerRuntimeContext::CachedAuthStatus::NotFound) {
                    throw BusinessError(Rejection::NotFound, "Not found.");
                }
                if (auth.status == ServerRuntimeContext::CachedAuthStatus::Forbidden) {
                    throw BusinessError(Rejection::Forbidden, "Invalid or missing administrator permission session binding.");
                }
                throw BusinessError(Rejection::Unauthorized, "Authentication required.");
            }
            cached_admin_uuid = auth.actor->uuid;
        }
        constexpr auto cls = pg::DbClass::PublicRead;
        if (!req.allow_deferred_response || !runtime.query_scheduler) {
            auto conn = runtime.pool.acquire(cls);
            const Uuid actor_uuid = cached_admin_uuid ? *cached_admin_uuid : runtime.require_admin(conn.get(), req, false).uuid;
            return finish(build_private_media_items_frame(conn.get(), actor_uuid, false, std::nullopt, before_ms, before_id));
        }

        auto start = [&runtime, before_ms, before_id, finish, cached_admin_uuid](pg::PgPool::Lease lease,
                const http::Request& current, std::stop_token cancel, const http::Response::DeferredResume& resume) {
            try {
                if (cancel.stop_requested()) return;
                if (!runtime.lease.is_current()) throw PublicUnavailableError();
                const Uuid actor_uuid = cached_admin_uuid
                    ? *cached_admin_uuid
                    : runtime.require_admin(lease.get(), current, false).uuid;
                const auto query = private_media_query(actor_uuid, std::nullopt, before_ms, before_id);
                const auto deadline = std::chrono::steady_clock::now() +
                    std::chrono::milliseconds(std::max(1, runtime.pool.config().command_timeout_ms));
                auto rows = std::make_shared<PrivateMediaRows>();
                if (!runtime.query_scheduler->submit(std::move(lease), query.sql,
                    std::span(query.params).first(query.count), deadline, cancel,
                    [rows](const pg::PgRowView& row) { rows->append(row); },
                    [rows, finish, resume](std::exception_ptr error) {
                        resume([rows, finish, error] {
                            if (error) std::rethrow_exception(error);
                            return finish(rows->frame());
                        });
                    }, true)) throw PublicUnavailableError();
            } catch (...) {
                resume([error = std::current_exception()]() -> http::Response {
                    std::rethrow_exception(error);
                });
            }
        };
        auto available = runtime.pool.try_acquire_available(cls);
        auto ready = available ? std::make_shared<pg::PgPool::Lease>(std::move(*available)) : nullptr;
        http::Response pending;
        auto& cold = pending.ensure_cold();
        cold.deferred_resume_inline = true;
        cold.deferred_work = std::make_shared<http::Response::DeferredWorkRegistration>(
            [&pool = runtime.pool, start, ready](const http::Request& current, std::stop_token cancel,
                                               http::Response::DeferredResume resume, http::Response::DeferredPost post) {
                if (ready) {
                    start(std::move(*ready), current, cancel, resume);
                    return;
                }
                auto unavailable = []() -> http::Response { throw PublicUnavailableError(); };
                if (!pool.acquire_idle_async(cls, std::chrono::steady_clock::now() + std::chrono::seconds(2), cancel,
                    [start, &current, resume, post, cancel, unavailable](pg::PgPool::AsyncStatus status,
                                                                       std::optional<pg::PgPool::Lease> lease) {
                        if (cancel.stop_requested() || status == pg::PgPool::AsyncStatus::Cancelled) return;
                        if (!lease) { resume(unavailable); return; }
                        try {
                            auto held = std::make_shared<pg::PgPool::Lease>(std::move(*lease));
                            if (post([start, &current, resume, cancel, held] {
                                start(std::move(*held), current, cancel, resume);
                            })) return;
                        } catch (...) {}
                        resume(unavailable);
                    })) resume(unavailable);
            });
        return pending;
    }, {RatePolicy::Command, false, false, false, true});

    router.add(Method::Post, wire::routes::PrivateMediaUpload, [&runtime](const http::Request& req) {
        if (!req.header("Content-Length")) {
            return http::Response::aeds_error(411, "Set Content-Length for private media.", {}, req.trace_id);
        }
        if (req.body.empty() || req.body.size() > image::MaxImageBytes) {
            return http::Response::aeds_error(413, "Image exceeds the supported size limit.", {}, req.trace_id);
        }
        auto mut_id_sv = req.header(wire::headers::ClientMutationId);
        auto cmd_uuid = mut_id_sv ? Uuid::parse(*mut_id_sv) : std::nullopt;
        if (!cmd_uuid || cmd_uuid->is_empty()) {
            throw BusinessError(Rejection::Invalid, "Invalid private media identifier.");
        }
        auto name_q = req.query_bounded("name", 255);
        if (!name_q || name_q->empty()) {
            throw BusinessError(Rejection::Invalid, "Set an image name.");
        }
        auto ctype = req.header("Content-Type").value_or("");
        auto fmt = image::validate_format_and_name(*name_q, ctype, runtime.lease.webp_media());
        auto norm = image::normalize_media_image(*name_q, fmt, req.body);

        auto conn = std::optional{runtime.pool.acquire(pg::DbClass::Mutation)};
        auto actor = runtime.require_admin(conn->get(), req, false);

        // Fast idempotency check outside write transaction & before any disk I/O.
        auto encode_existing_if_present = [&](pg::PgConnection& db) -> std::optional<std::vector<std::uint8_t>> {
            bool found_existing = false;
            PrivateMediaRows existing_rows;
            (void)db.query_each_args(
                "SELECT id, request_hash, name, format, length, width, height, created_at, phase "
                "FROM public.private_media WHERE owner_id = $1 AND command_id = $2",
                [&](const pg::PgRowView& rv) {
                    if (found_existing) return;
                    const bool hash_match = rv.is_binary(1)
                        ? crypto::fixed_time_equals(rv.as_bytes_view(1), norm.request_hash)
                        : crypto::fixed_time_equals(rv.as_bytes(1), norm.request_hash);
                    if (!hash_match) {
                        throw BusinessError(Rejection::Conflict, "Idempotency key reused with different image payload.");
                    }
                    found_existing = true;
                    if (rv.as_i16(8) == 1) {
                        existing_rows.items.uuid(rv.as_uuid(0));
                        existing_rows.items.i32(rv.as_i16(3));
                        existing_rows.items.i32(rv.as_i32(4));
                        existing_rows.items.i32(rv.as_i32(5));
                        existing_rows.items.i32(rv.as_i32(6));
                        existing_rows.items.i64(rv.as_unix_ms(7));
                        existing_rows.items.text(rv.as_str_view(2), 255);
                        existing_rows.count = 1;
                    }
                },
                actor.uuid, *cmd_uuid);
            if (!found_existing) return std::nullopt;
            return existing_rows.frame(true);
        };

        if (auto existing = encode_existing_if_present(conn->get())) {
            return http::Response::aeds_owned(std::move(*existing));
        }

        // Release PG Mutation connection slot before writing up to 20 MiB + F_FULLFSYNC to disk.
        conn.reset();

        Uuid asset_id = crypto::make_uuid_v4();
        bool committed_new_asset = false;
        struct OrphanFileGuard {
            const ServerRuntimeContext& rt;
            Uuid id;
            bool& committed;
            ~OrphanFileGuard() {
                if (!committed) {
                    try {
                        if (auto root = sys::DirFd::try_open_dir(rt.capabilities.private_media_root, false)) {
                            (void)root->unlink_file(id.to_string());
                        }
                    } catch (...) {}
                }
            }
        } orphan_guard{runtime, asset_id, committed_new_asset};

        {
            auto root = sys::DirFd::open_dir(runtime.capabilities.private_media_root, true, true);
            root.atomic_write_file(asset_id.to_string(), norm.bytes);
        }

        // Minimal sub-millisecond critical section under publication lease (1 RTT INSERT RETURNING, zero disk I/O inside tx).
        bool inserted_new = false;
        std::int64_t created_ms = 0;
        std::optional<std::vector<std::uint8_t>> raced_frame;
        conn.emplace(runtime.pool.acquire(pg::DbClass::Mutation));
        runtime.lease.run_protected_on(conn->get(), [&](pg::PgConnection& db) {
            (void)db.query_each_args(
                "INSERT INTO public.private_media "
                "(id, owner_id, command_id, request_hash, content_hash, name, format, length, width, height, phase) "
                "VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10, 1) "
                "ON CONFLICT (owner_id, command_id) DO NOTHING RETURNING created_at",
                [&](const pg::PgRowView& rv) {
                    if (!inserted_new && rv.size() > 0) {
                        created_ms = rv.as_unix_ms(0);
                        inserted_new = true;
                    }
                },
                asset_id,
                actor.uuid,
                *cmd_uuid,
                norm.request_hash,
                norm.content_hash,
                norm.name,
                static_cast<std::int16_t>(norm.format),
                static_cast<std::int32_t>(norm.bytes.size()),
                norm.width,
                norm.height);
            if (!inserted_new) {
                raced_frame = encode_existing_if_present(db);
            }
        });

        if (!inserted_new) {
            // Concurrent idempotent race: orphan_guard unlinks our unused file on scope exit.
            if (raced_frame) return http::Response::aeds_owned(std::move(*raced_frame));
            throw BusinessError(Rejection::Conflict, "Idempotency key conflict.");
        }
        committed_new_asset = true;

        PrivateMediaRows rows;
        rows.items.uuid(asset_id);
        rows.items.i32(static_cast<std::int16_t>(norm.format));
        rows.items.i32(static_cast<std::int32_t>(norm.bytes.size()));
        rows.items.i32(norm.width);
        rows.items.i32(norm.height);
        rows.items.i64(created_ms);
        rows.items.text(norm.name, 255);
        rows.count = 1;
        return http::Response::aeds_owned(rows.frame(true));
    }, {RatePolicy::Command});

    router.add(Method::Post, wire::routes::PrivateMediaRemove, [&runtime](const http::Request& req) {
        auto id_sv = req.route_param("id");
        auto asset_uuid = id_sv ? Uuid::parse(*id_sv) : std::nullopt;
        if (!asset_uuid || asset_uuid->is_empty()) {
            throw BusinessError(Rejection::Invalid, "Invalid private media identifier.");
        }
        auto conn = std::optional{runtime.pool.acquire(pg::DbClass::Mutation)};
        auto actor = runtime.require_admin(conn->get(), req, false);
        const std::array<pg::PgParam, 2> p = {pg::PgParam::uuid(*asset_uuid), pg::PgParam::uuid(actor.uuid)};

        // Phase 1 -> Phase 2 (deleting): fused 1-RTT lock + reference check + durable state transition.
        runtime.lease.run_protected_on(conn->get(), [&](pg::PgConnection& db) {
            bool found = false;
            std::int16_t phase = 0;
            bool in_use = false;
            (void)db.query_each(
                "SELECT phase, "
                "  (EXISTS (SELECT 1 FROM public.article_revision_media WHERE asset_id = $1) "
                "   OR EXISTS (SELECT 1 FROM public.article_publication_media WHERE asset_id = $1)) "
                "FROM public.private_media WHERE id = $1 AND owner_id = $2 FOR UPDATE",
                p,
                [&](const pg::PgRowView& rv) {
                    if (found) return;
                    phase = rv.as_i16(0);
                    in_use = rv.as_bool(1);
                    found = true;
                });
            if (!found || phase != 1) {
                throw BusinessError(Rejection::NotFound, "Private media not found.");
            }
            if (in_use) {
                throw BusinessError(Rejection::Conflict, "Private media is still referenced by an article.");
            }
            db.execute("UPDATE public.private_media SET phase = 2 WHERE id = $1 AND owner_id = $2 AND phase = 1", p);
        });

        // Release PG Mutation slot & perform filesystem unlink strictly outside any open PG transaction.
        conn.reset();
        try {
            auto root = sys::DirFd::open_dir(runtime.capabilities.private_media_root, false, false);
            (void)root.unlink_file(asset_uuid->to_string());
            (void)root.unlink_file(to_lower_hex(asset_uuid->bytes) + ".media");
        } catch (...) {}

        // Phase 2 -> Phase 3 (deleted).
        conn.emplace(runtime.pool.acquire(pg::DbClass::Mutation));
        runtime.lease.run_protected_on(conn->get(), [&](pg::PgConnection& db) {
            db.execute("UPDATE public.private_media SET phase = 3 WHERE id = $1 AND owner_id = $2 AND phase = 2", p);
        });
        return http::Response::aeds_empty_success();
    }, {RatePolicy::Command});

    router.add_methods(kReadMethods, wire::routes::PrivateMediaRead, [&runtime](const http::Request& req) {
        auto hidden_404 = []() {
            http::Response r;
            r.status = 404;
            r.set_content_type({});
            r.set_header("Cache-Control", "private,no-store");
            r.set_header("Pragma", "no-cache");
            r.set_header("Referrer-Policy", "no-referrer");
            return r;
        };
        if (req.header("Range").has_value()) return hidden_404();
        if (!req.is_https && !req.peer_is_loopback) return hidden_404();
        auto id_sv = req.route_param("id");
        auto asset_uuid = id_sv ? Uuid::parse(*id_sv) : std::nullopt;
        if (!asset_uuid || asset_uuid->is_empty()) return hidden_404();

        try {
            auto pre = runtime.precheck_admin_request(req);
            bool found = false;
            image::MediaFormat fmt{};
            std::size_t len = 0;
            {
                auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
                auto actor = runtime.require_admin_with_digest(
                    conn.get(), pre.digest, std::move(pre.expected_perm), false, true);
                (void)conn.get().query_each_args(
                    "SELECT format, length FROM public.private_media WHERE id = $1 AND owner_id = $2 AND phase = 1",
                    [&](const pg::PgRowView& rv) {
                        if (found) return;
                        fmt = static_cast<image::MediaFormat>(rv.as_i16(0));
                        len = static_cast<std::size_t>(rv.as_i32(1));
                        found = true;
                    },
                    *asset_uuid, actor.uuid);
            }
            if (!found) return hidden_404();

            auto root = sys::DirFd::try_open_dir(runtime.capabilities.private_media_root, false);
            if (!root) return hidden_404();
            std::size_t file_size = 0;
            auto f = root->try_open_readonly_no_follow(asset_uuid->to_string(), &file_size);
            if (!f || file_size != len) return hidden_404();

            http::Response resp;
            resp.status = 200;
            resp.set_content_type(image::content_type_for(fmt));
            resp.set_header("Cache-Control", "private,no-store");
            resp.set_header("Pragma", "no-cache");
            resp.set_header("Referrer-Policy", "no-referrer");
            if (req.method != Method::Head) {
                auto& cold = resp.ensure_cold();
                cold.sendfile_fd = std::move(*f);
                cold.sendfile_offset = 0;
                cold.sendfile_length = len;
            }
            return resp;
        } catch (...) {
            return hidden_404();
        }
    }, {RatePolicy::Query, false, true});

    // 8. Article Read Proof & Site Subscription Endpoints
    if (runtime.capabilities.article_read_proof) {
        router.add(Method::Post, wire::routes::ArticleReadChallenge, [&runtime](const http::Request& req) {
            std::int32_t art_id = req.route_i32("id").value_or(0);
            auto pub_sv = req.route_param("publication");
            auto pub_id = pub_sv ? parse_int<std::int64_t>(*pub_sv, true) : std::nullopt;
            if (art_id <= 0 || !pub_id || *pub_id <= 0) {
                throw BusinessError(Rejection::NotFound, "Article publication not found.");
            }
            auto guard = runtime.publications.current_guard();
            if (!guard) throw PublicUnavailableError();
            const PublicSnapshot* snap = guard.get();
            auto idx_it = snap->article_index_by_id.find(art_id);
            if (idx_it == snap->article_index_by_id.end() ||
                snap->articles[idx_it->second].published_generation != *pub_id) {
                throw BusinessError(Rejection::Conflict, "Article publication changed.");
            }

            (void)wire::Aeds::decode(req.require_aeds_body(64), wire::FrameType::ArticleReadChallengeRequest);

            const std::int64_t issued_ms = unix_ms_now();
            std::array<std::uint8_t, 24> ticket_body{};
            write_i32_le(ticket_body.data(), art_id);
            write_i64_le(ticket_body.data() + 4, *pub_id);
            write_i64_le(ticket_body.data() + 12, issued_ms);
            auto nonce4 = crypto::random_bytes(4);
            std::memcpy(ticket_body.data() + 20, nonce4.data(), 4);
            auto mac = crypto::hmac_sha384(runtime.read_ticket_key, ticket_body);

            std::array<std::uint8_t, wire::layouts::ArticleReadTicketSize> ticket{};
            std::memcpy(ticket.data(), ticket_body.data(), 24);
            std::memcpy(ticket.data() + 24, mac.data(), 32);

            // V2 article-read.ts exact raw layout: [i32 minDwellMs (4B)][raw ticket (56B)] = 60B
            std::array<std::uint8_t, 4 + wire::layouts::ArticleReadTicketSize> chall_pay{};
            write_i32_le(chall_pay.data(), static_cast<std::int32_t>(wire::layouts::ArticleReadDwellMs));
            std::memcpy(chall_pay.data() + 4, ticket.data(), ticket.size());
            auto resp = http::Response::aeds_owned(wire::Aeds::encode(wire::FrameType::ArticleReadChallenge, chall_pay));
            resp.set_no_store();
            return resp;
        }, {RatePolicy::Command});

        router.add(Method::Post, wire::routes::ArticleReadSubmit, [&runtime](const http::Request& req) {
            std::int32_t art_id = req.route_i32("id").value_or(0);
            auto pub_sv = req.route_param("publication");
            auto pub_id = pub_sv ? parse_int<std::int64_t>(*pub_sv, true) : std::nullopt;
            if (art_id <= 0 || !pub_id || *pub_id <= 0) {
                throw BusinessError(Rejection::NotFound, "Article publication not found.");
            }
            // V2 article-read.ts exact raw layout: [i32 dwellMs (4B)][raw ticket (56B)] = 60B
            auto pay = wire::Aeds::decode(req.require_aeds_body(256), wire::FrameType::ArticleReadSubmit);
            if (pay.size() != 4 + wire::layouts::ArticleReadTicketSize) {
                throw BusinessError(Rejection::Invalid, "Invalid article read submit payload.");
            }
            const std::int32_t dwell_ms = read_i32_le(pay.data());
            if (dwell_ms < 0) {
                throw BusinessError(Rejection::Invalid, "Invalid article read dwell.");
            }
            auto ticket = pay.subspan(4, wire::layouts::ArticleReadTicketSize);
            std::span<const std::uint8_t> tb(ticket.data(), 24);
            std::span<const std::uint8_t> sig(ticket.data() + 24, 32);
            auto expected_mac = crypto::hmac_sha384(runtime.read_ticket_key, tb);
            if (!crypto::fixed_time_equals(sig, std::span<const std::uint8_t>(expected_mac.data(), 32))) {
                throw BusinessError(Rejection::Invalid, "Invalid article read ticket signature.");
            }
            if (read_i32_le(tb.data()) != art_id || read_i64_le(tb.data() + 4) != *pub_id) {
                throw BusinessError(Rejection::Invalid, "Article read ticket coordinate mismatch.");
            }
            const std::int64_t issued_ms = read_i64_le(tb.data() + 12);
            const std::int64_t now_ms = unix_ms_now();
            if (now_ms - issued_ms < static_cast<std::int64_t>(wire::layouts::ArticleReadDwellMs) - 500 ||
                now_ms - issued_ms > 3600'000LL) {
                throw BusinessError(Rejection::Invalid, "Article read dwell window not satisfied.");
            }

            // Exclude active admin sessions and automated bots/crawlers from verified read counts
            // so verified reads stay aligned with human-only SiteTraffic analytics (including per-article regions).
            const std::string_view ua = req.header("User-Agent").value_or("");
            if (runtime.is_active_admin_request(req) || classify_user_agent(ua).is_bot) {
                std::array<std::uint8_t, 1> rcpt = {0};
                auto resp = http::Response::aeds_owned(wire::Aeds::encode(wire::FrameType::ArticleReadReceipt, rcpt));
                resp.set_no_store();
                return resp;
            }

            int bucket = 0;
            if (dwell_ms >= 180'000) bucket = 3;
            else if (dwell_ms >= 60'000) bucket = 2;
            else if (dwell_ms >= 20'000) bucket = 1;

            // Wait-free 65,536-slot (16384 x 4-way) atomic read-ticket dedup filter + single atomic CTE SQL (1 DB roundtrip!)
            // 14-bit bucket + 63-bit tag = 77-bit SHA-256 fingerprint; PG ON CONFLICT DO NOTHING enforces exact durability.
            struct ReadTicketDedup {
                enum : std::size_t { NumBuckets = 16384, Ways = 4 };
                struct alignas(kCacheLine) Bucket {
                    std::array<std::atomic<std::uint64_t>, Ways> tags{};
                    std::atomic<std::uint32_t> next_evict{0};
                };
                std::unique_ptr<std::array<Bucket, NumBuckets>> buckets =
                    std::make_unique<std::array<Bucket, NumBuckets>>();

                bool try_mark_seen(const std::array<std::uint8_t, 48>& d) noexcept {
                    const std::size_t bidx = static_cast<std::size_t>(read_u64_le(d.data())) & (NumBuckets - 1);
                    const std::uint64_t tag = read_u64_le(d.data() + 8) | 1ULL;
                    Bucket& b = (*buckets)[bidx];
                    std::size_t empty_way = Ways;
                    for (std::size_t w = 0; w < Ways; ++w) {
                        const std::uint64_t cur = b.tags[w].load(std::memory_order_acquire);
                        if (cur == tag) return true;
                        if (cur == 0 && empty_way == Ways) empty_way = w;
                    }
                    if (empty_way < Ways) {
                        std::uint64_t expected = 0;
                        if (b.tags[empty_way].compare_exchange_strong(
                                expected, tag, std::memory_order_acq_rel, std::memory_order_acquire)) {
                            return false;
                        }
                        if (expected == tag) return true;
                    }
                    const std::size_t victim = b.next_evict.fetch_add(1, std::memory_order_relaxed) & (Ways - 1);
                    const std::uint64_t prev = b.tags[victim].exchange(tag, std::memory_order_acq_rel);
                    return prev == tag;
                }
            };
            static ReadTicketDedup ticket_dedup;

            auto ticket_digest = crypto::Sha384::hash(ticket);
            bool counted = false;
            if (!ticket_dedup.try_mark_seen(ticket_digest)) {
                auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
                const std::array<pg::PgParam, 3> params = {
                    pg::PgParam::bytea(ticket_digest),
                    pg::PgParam::i32(art_id),
                    pg::PgParam::i32(bucket),
                };
                counted = runtime.lease.run_protected_returning_i64_on(
                    conn.get(),
                    "WITH ins_ticket AS ("
                    "  INSERT INTO public.scoped_pow_consumed (digest, expires_at) "
                    "  VALUES ($1, pg_catalog.clock_timestamp() + interval '2 hours') "
                    "  ON CONFLICT DO NOTHING RETURNING 1 AS ok"
                    "), ins_total AS ("
                    "  INSERT INTO public.article_read_total (article_id, views) "
                    "  SELECT $2, 1 FROM ins_ticket "
                    "  ON CONFLICT (article_id) DO UPDATE SET views = public.article_read_total.views + 1 "
                    "  RETURNING views"
                    "), ins_hour AS ("
                    "  INSERT INTO public.article_read_hour (article_id, hour_utc, count) "
                    "  SELECT $2, date_trunc('hour', pg_catalog.clock_timestamp(), 'UTC'), 1 FROM ins_ticket "
                    "  ON CONFLICT (article_id, hour_utc) DO UPDATE SET count = public.article_read_hour.count + 1"
                    "), ins_dwell AS ("
                    "  INSERT INTO public.article_read_dwell (article_id, day_utc, bucket, count) "
                    "  SELECT $2, (pg_catalog.clock_timestamp() AT TIME ZONE 'UTC')::date, $3, 1 FROM ins_ticket "
                    "  ON CONFLICT (article_id, day_utc, bucket) DO UPDATE SET count = public.article_read_dwell.count + 1"
                    ") "
                    "SELECT CASE WHEN EXISTS(SELECT 1 FROM ins_ticket) THEN 1::bigint ELSE 0::bigint END",
                    params) != 0;
            }

            // V2 article-read.ts exact 1-byte receipt: 0=already counted, 1=counted
            std::array<std::uint8_t, 1> rcpt = {static_cast<std::uint8_t>(counted ? 1 : 0)};
            auto resp = http::Response::aeds_owned(wire::Aeds::encode(wire::FrameType::ArticleReadReceipt, rcpt));
            resp.set_no_store();
            return resp;
        }, {RatePolicy::Command});
    }

    // SPA in-app route transition cookieless pageview beacon (zero DB hit on hot path)
    router.add(Method::Post, wire::routes::PublicTrafficPageview, [&runtime](const http::Request& req) {
        auto pay = wire::Aeds::decode(req.require_aeds_body(256), wire::FrameType::PublicTrafficPageview);
        wire::Reader r(pay);
        const std::string raw_path = r.text(128);
        r.finish();

        http::Response resp;
        resp.status = 204;
        resp.set_no_store();
        if (!(runtime.capabilities.site_traffic_collect || runtime.capabilities.site_traffic) ||
            !runtime.traffic_agg || runtime.is_active_admin_request(req)) {
            return resp;
        }
        auto norm_path = normalize_public_traffic_path(raw_path);
        if (!norm_path) {
            return resp;
        }
        const std::string_view ua = req.header("User-Agent").value_or("");
        const auto client = classify_user_agent(ua);
        if (client.is_bot) {
            return resp;
        }
        const std::size_t region_idx = runtime.traffic_regions
            ? (req.has_remote_ipv4 ? runtime.traffic_regions->lookup_v4(req.remote_ipv4)
                                   : runtime.traffic_regions->lookup(req.remote_ip))
            : 0u;
        TrafficObservation obs{};
        obs.region_idx = region_idx;
        obs.path = *norm_path;
        obs.domain = "";
        obs.remote_ip = req.remote_ip;
        obs.channel = TrafficChannel::Direct;
        obs.device = client.device;
        obs.browser = client.browser;
        obs.is_bot = false;
        obs.record_referrer = false; // External acquisition referrer belongs strictly to initial entry
        runtime.traffic_agg->record_observation(obs);
        return resp;
    }, {RatePolicy::Query});

    if (runtime.capabilities.subscription_hmac_key.has_value()) {
        auto handle_sub = [&runtime](const http::Request& req, bool cancel) {
            if (!req.raw_query.empty()) {
                throw BusinessError(Rejection::Invalid, "Invalid subscription preference request.");
            }
            if (runtime.capabilities.public_scheme == "https" && !req.is_https) {
                throw BusinessError(Rejection::NotFound, "This route is unavailable on the current origin.");
            }
            auto pref = wire::Aeds::decode_record<wire::SubscriptionPreferenceRequest>(
                req.require_aeds_body(wire::limits::MaxSubscriptionPreferenceFrameBytes),
                wire::limits::MaxSubscriptionPreferenceFrameBytes);
            if ((pref.channel != 1 && pref.channel != 2) || pref.email.empty() || pref.email.find('@') == std::string::npos) {
                throw BusinessError(Rejection::Invalid, "Invalid subscription preference request.");
            }
            std::optional<std::array<std::uint8_t, 48>> proof_digest;
            const std::size_t proof_hdr_count = req.header_count(wire::headers::SubscriptionProof);
            if (cancel) {
                if (proof_hdr_count != 1) {
                    throw BusinessError(Rejection::Invalid, "Subscription cancel proof is required.");
                }
                auto raw_proof = req.header(wire::headers::SubscriptionProof);
                if (!raw_proof || raw_proof->empty() || raw_proof->size() > 256) {
                    throw BusinessError(Rejection::Invalid, "Invalid subscription cancel proof.");
                }
                if (auto hex_b = from_hex(*raw_proof, false); hex_b && (hex_b->size() == 32 || hex_b->size() == 48)) {
                    proof_digest = crypto::Sha384::hash(*hex_b);
                } else if (auto b64_b = base64url_decode(*raw_proof); b64_b && (b64_b->size() == 32 || b64_b->size() == 48)) {
                    proof_digest = crypto::Sha384::hash(*b64_b);
                } else {
                    proof_digest = crypto::Sha384::hash(*raw_proof);
                }
            } else if (proof_hdr_count != 0) {
                throw BusinessError(Rejection::Invalid, "Unexpected subscription proof header.");
            }

            std::string norm_email = pref.email;
            while (!norm_email.empty() && (norm_email.front() == ' ' || norm_email.front() == '\t')) norm_email.erase(norm_email.begin());
            while (!norm_email.empty() && (norm_email.back() == ' ' || norm_email.back() == '\t')) norm_email.pop_back();
            for (char& c : norm_email) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
            auto email_key = crypto::hmac_sha384(*runtime.capabilities.subscription_hmac_key, as_bytes(norm_email));

            auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
            if (cancel && proof_digest.has_value()) {
                const std::array<pg::PgParam, 3> p = {
                    pg::PgParam::bytea(email_key),
                    pg::PgParam::i16(static_cast<std::int16_t>(pref.channel)),
                    pg::PgParam::bytea(*proof_digest),
                };
                const std::array<pg::PgPipelineItem, 1> pipe = {{
                    {
                        "UPDATE public.site_subscription "
                        "SET enabled = false, unsubscribed_at = pg_catalog.clock_timestamp(), "
                        "    proof_digest = NULL, proof_expires_at = NULL "
                        "WHERE email_key = $1 AND channel = $2 AND enabled AND proof_digest = $3 "
                        "  AND proof_expires_at > pg_catalog.clock_timestamp()",
                        p, {}, true,
                    },
                }};
                runtime.lease.run_protected_pipeline_discard_on(conn.get(), pipe);
            } else {
                const std::array<pg::PgParam, 2> p = {
                    pg::PgParam::bytea(email_key),
                    pg::PgParam::i16(static_cast<std::int16_t>(pref.channel)),
                };
                const std::array<pg::PgPipelineItem, 1> pipe = {{
                    {
                        "INSERT INTO public.site_subscription (email_key, channel, enabled, created_at) "
                        "VALUES ($1, $2, true, pg_catalog.clock_timestamp()) "
                        "ON CONFLICT (email_key) DO NOTHING",
                        p, {}, true,
                    },
                }};
                runtime.lease.run_protected_pipeline_discard_on(conn.get(), pipe);
            }
            auto resp = http::Response::aeds_empty_success();
            resp.set_no_store();
            return resp;
        };

        router.add(Method::Post, wire::routes::SubscriptionEnroll, [handle_sub](const http::Request& req) {
            return handle_sub(req, false);
        }, {RatePolicy::Command});

        router.add(Method::Post, wire::routes::SubscriptionCancel, [handle_sub](const http::Request& req) {
            return handle_sub(req, true);
        }, {RatePolicy::Command});
    }
}

} // namespace fsus::server
