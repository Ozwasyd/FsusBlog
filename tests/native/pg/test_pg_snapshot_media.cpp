import std;
import fsus.types;
import fsus.sys;
import fsus.crypto;
import fsus.aeds;
import fsus.contracts;
import fsus.pg;
import fsus.http;
import fsus.server.context;
import fsus.server.domains;
import fsus.zip;
import fsus.test;
import fsus.test.http;
import fsus.test.pg;

using namespace fsus;
using fsus::test::require;

namespace {

std::string check_indexed_article_lists(server::ServerRuntimeContext& runtime,
                                        std::string_view stale_category_cursor = {}) {
    const auto snapshot = runtime.publications.current();
    http::Router router;
    server::map_public_and_media_endpoints(router, runtime);
    http::RequestPipelineConfig config;
    config.lease_is_current = [&] { return runtime.lease.is_current(); };
    http::HttpServer server(router, config);
    const auto dispatch = [&](std::string_view target, bool reactor = true) {
        http::Request request;
        request.on_reactor_thread = reactor;
        require(http::assign_request_target(target, request), "Valid list request target");
        return server.dispatch_through_pipeline(request);
    };
    using Rows = std::vector<const contracts::PublishedArticleRecord*>;
    const auto check_page = [&](const http::Response& response, const Rows& matches, std::size_t offset) {
        require(response.status == 200 && response.worker_lane == http::WorkerLane::None, "List page is ready");
        const auto frame = fsus::test::resp_body_span(response);
        const auto payload = wire::Aeds::decode(frame, wire::FrameType::ArticleList);
        require(payload.size() >= wire::layouts::ArticleListCursorOffset, "List contains pagination header");
        const auto length = read_u32_le(payload.data() + wire::layouts::ArticleListCursorLengthOffset);
        const auto cursor_bytes = payload.subspan(wire::layouts::ArticleListCursorOffset);
        require(length <= cursor_bytes.size(), "List cursor fits in payload");
        const std::string cursor(reinterpret_cast<const char*>(cursor_bytes.data()), length);
        const auto remaining = std::span(matches).subspan(std::min(offset, matches.size()));
        const auto page = remaining.first(std::min(2uz, remaining.size()));
        require(cursor.empty() == (page.size() == remaining.size()), "Only nonterminal pages carry a cursor");
        const auto expected = contracts::encode_article_list_frame_ptrs(
            snapshot->generation, static_cast<std::int32_t>(matches.size()), page, cursor);
        require(std::ranges::equal(frame, expected), "List total, selected records and order match a full scan");
        return cursor;
    };

    std::string category_popular_cursor;
    for (const auto scope : {std::string_view("category"), std::string_view("tag")}) {
        Rows rows;
        for (const auto& article : snapshot->articles) {
            const bool include = scope == "category" ? article.category_id == 1 :
                std::ranges::any_of(article.tags, [](const auto& tag) { return tag.id == 1; });
            if (include) rows.push_back(&article);
        }
        require(rows.size() > 4, "Taxonomy fixture spans multiple pages");
        const auto prefix = std::format("/api/binary/article/list/{}/1/", scope);
        const auto first = prefix + "1/2.aeds";
        const auto cursor = check_page(dispatch(first), rows, 0);
        require(dispatch(first).worker_lane == http::WorkerLane::General, "Repeat miss admits on worker");
        const auto admitted = dispatch(first, false);
        const auto cached = dispatch(first);
        require(!admitted.shared_body.empty() && cached.shared_body.data() == admitted.shared_body.data(),
                "Subsequent reactor lookup reuses the admitted frame");
        check_page(cached, rows, 0);
        check_page(dispatch(first + "?cursor=" + cursor), rows, 2);
        require(dispatch(first + "?sort=oldest&cursor=" + cursor).status == 400, "Cursor binds sort order");
        std::ranges::reverse(rows);
        check_page(dispatch(prefix + "2/2.aeds?sort=oldest"), rows, 2);
        const auto keyword = first + "?sort=oldest&keyword=PostgreSQL";
        require(dispatch(keyword).worker_lane == http::WorkerLane::General, "Keyword scan uses a worker");
        const auto scan = dispatch(keyword, false);
        require(!scan.owned_body.empty(), "Replaying on worker counts as one client observation");
        check_page(scan, rows, 0);
        require(dispatch(keyword).worker_lane == http::WorkerLane::General, "Repeated scan admits on worker");
        const auto repeat_scan = dispatch(keyword, false);
        const auto cached_scan = dispatch(keyword);
        require(!repeat_scan.shared_body.empty() && cached_scan.shared_body.data() == repeat_scan.shared_body.data(),
                "Repeated scan is served from the cache on the reactor");
        check_page(cached_scan, rows, 0);
        std::ranges::sort(rows, [](const auto* a, const auto* b) {
            return std::tie(a->views, a->id) > std::tie(b->views, b->id);
        });
        const auto popular = first + "?sort=popular";
        require(dispatch(popular).worker_lane == http::WorkerLane::General,
                "Popularity-filtered taxonomy uses a worker");
        const auto popular_cursor = check_page(dispatch(popular, false), rows, 0);
        check_page(dispatch(popular + "&cursor=" + popular_cursor, false), rows, 2);
        if (scope == "category") {
            category_popular_cursor = popular_cursor;
            if (!stale_category_cursor.empty()) {
                auto stale = popular + "&cursor=";
                stale.append(stale_category_cursor);
                require(dispatch(stale, false).status == 409, "A publication invalidates the previous popular cursor");
            }
        }
    }
    check_page(dispatch("/api/binary/article/list/tag/999999/1/2.aeds"), {}, 0);
    require(dispatch("/api/binary/article/list/archive/1/100.aeds").worker_lane == http::WorkerLane::General,
            "Large indexed page defers encoding even without gzip negotiation");
    require(snapshot->articles.size() > 10 && snapshot->preencoded_archive_10_pages.size() > 1 &&
            snapshot->preencoded_home_10_pages.size() > 1,
            "Size-10 later list pages are preencoded on the snapshot");
    Rows latest;
    latest.reserve(snapshot->articles.size());
    for (const auto& article : snapshot->articles) latest.push_back(&article);
    const auto check_later_page = [&](std::string_view scope, const std::vector<server::PrecompressedBlob>& pages) {
        const auto first = dispatch(std::format("/api/binary/article/list/{}/1/10.aeds", scope));
        const auto first_frame = fsus::test::resp_body_span(first);
        const auto first_payload = wire::Aeds::decode(first_frame, wire::FrameType::ArticleList);
        const auto first_len = read_u32_le(first_payload.data() + wire::layouts::ArticleListCursorLengthOffset);
        const std::string cursor(
            reinterpret_cast<const char*>(first_payload.data() + wire::layouts::ArticleListCursorOffset), first_len);
        const auto later = dispatch(std::format("/api/binary/article/list/{}/2/10.aeds?cursor={}", scope, cursor));
        const auto later_body = fsus::test::resp_body_span(later);
        require(later.status == 200 && later.worker_lane == http::WorkerLane::None &&
                later_body.data() == pages[1].raw.data() && later_body.size() == pages[1].raw.size(),
                "A later size-10 latest page borrows the snapshot-preencoded frame");
        const auto expected = contracts::encode_article_list_frame_ptrs(
            snapshot->generation, static_cast<std::int32_t>(latest.size()),
            std::span(latest).subspan(10, 10),
            std::string(reinterpret_cast<const char*>(
                wire::Aeds::decode(later_body, wire::FrameType::ArticleList).data() +
                wire::layouts::ArticleListCursorOffset),
                read_u32_le(wire::Aeds::decode(later_body, wire::FrameType::ArticleList).data() +
                            wire::layouts::ArticleListCursorLengthOffset)));
        require(std::ranges::equal(later_body, expected),
                "A later size-10 latest page matches a full chronological scan");
    };
    check_later_page("home", snapshot->preencoded_home_10_pages);
    check_later_page("archive", snapshot->preencoded_archive_10_pages);
    require(snapshot->articles.size() > 20 && snapshot->preencoded_home_20_pages.size() > 1,
            "Size-20 later home pages are preencoded on the snapshot");
    const auto home20_first = dispatch("/api/binary/article/list/home/1/20.aeds");
    const auto home20_payload = wire::Aeds::decode(fsus::test::resp_body_span(home20_first), wire::FrameType::ArticleList);
    const auto home20_len = read_u32_le(home20_payload.data() + wire::layouts::ArticleListCursorLengthOffset);
    const std::string home20_cursor(
        reinterpret_cast<const char*>(home20_payload.data() + wire::layouts::ArticleListCursorOffset), home20_len);
    const auto home20_later = dispatch(std::format("/api/binary/article/list/home/2/20.aeds?cursor={}", home20_cursor));
    const auto home20_body = fsus::test::resp_body_span(home20_later);
    require(home20_later.status == 200 && home20_later.worker_lane == http::WorkerLane::None &&
            home20_body.data() == snapshot->preencoded_home_20_pages[1].raw.data() &&
            home20_body.size() == snapshot->preencoded_home_20_pages[1].raw.size(),
            "A later size-20 home page borrows the snapshot-preencoded frame");
    const auto home20_later_payload = wire::Aeds::decode(home20_body, wire::FrameType::ArticleList);
    const auto home20_later_len = read_u32_le(home20_later_payload.data() + wire::layouts::ArticleListCursorLengthOffset);
    const auto home20_expected = contracts::encode_article_list_frame_ptrs(
        snapshot->generation, static_cast<std::int32_t>(latest.size()),
        std::span(latest).subspan(20, 20),
        std::string(reinterpret_cast<const char*>(
            home20_later_payload.data() + wire::layouts::ArticleListCursorOffset), home20_later_len));
    require(std::ranges::equal(home20_body, home20_expected),
            "A later size-20 home page matches a full chronological scan");
    require(snapshot->preencoded_archive_20_pages.size() > 1,
            "Size-20 later archive pages are preencoded on the snapshot");
    const auto archive20_first = dispatch("/api/binary/article/list/archive/1/20.aeds");
    const auto archive20_first_body = fsus::test::resp_body_span(archive20_first);
    require(archive20_first.status == 200 && archive20_first.worker_lane == http::WorkerLane::None &&
            archive20_first_body.data() == snapshot->preencoded_archive_20.raw.data() &&
            archive20_first_body.size() == snapshot->preencoded_archive_20.raw.size(),
            "The first size-20 archive page borrows the snapshot-preencoded frame");
    const auto archive20_payload = wire::Aeds::decode(archive20_first_body, wire::FrameType::ArticleList);
    const auto archive20_len = read_u32_le(archive20_payload.data() + wire::layouts::ArticleListCursorLengthOffset);
    const std::string archive20_cursor(
        reinterpret_cast<const char*>(archive20_payload.data() + wire::layouts::ArticleListCursorOffset), archive20_len);
    const auto archive20_later = dispatch(std::format("/api/binary/article/list/archive/2/20.aeds?cursor={}", archive20_cursor));
    const auto archive20_body = fsus::test::resp_body_span(archive20_later);
    require(archive20_later.status == 200 && archive20_later.worker_lane == http::WorkerLane::None &&
            archive20_body.data() == snapshot->preencoded_archive_20_pages[1].raw.data() &&
            archive20_body.size() == snapshot->preencoded_archive_20_pages[1].raw.size(),
            "A later size-20 archive page borrows the snapshot-preencoded frame");
    const auto archive20_later_payload = wire::Aeds::decode(archive20_body, wire::FrameType::ArticleList);
    const auto archive20_later_len = read_u32_le(archive20_later_payload.data() + wire::layouts::ArticleListCursorLengthOffset);
    const auto archive20_expected = contracts::encode_article_list_frame_ptrs(
        snapshot->generation, static_cast<std::int32_t>(latest.size()),
        std::span(latest).subspan(20, 20),
        std::string(reinterpret_cast<const char*>(
            archive20_later_payload.data() + wire::layouts::ArticleListCursorOffset), archive20_later_len));
    require(std::ranges::equal(archive20_body, archive20_expected),
            "A later size-20 archive page matches a full chronological scan");
    require(!snapshot->categories.empty() && !snapshot->preencoded_category_10_pages.empty() &&
            !snapshot->preencoded_category_10_pages.front().empty(),
            "Size-10 category list pages are preencoded on the snapshot");
    const auto category_id = snapshot->categories.front().id;
    const auto category_page = dispatch(std::format("/api/binary/article/list/category/{}/1/10.aeds", category_id));
    const auto category_body = fsus::test::resp_body_span(category_page);
    require(category_page.status == 200 && category_page.worker_lane == http::WorkerLane::None &&
            category_body.data() == snapshot->preencoded_category_10_pages.front().front().raw.data() &&
            category_body.size() == snapshot->preencoded_category_10_pages.front().front().raw.size(),
            "A size-10 category page borrows the snapshot-preencoded frame");
    return category_popular_cursor;
}

void check_popular_order(pg::PgConnection& db, const server::PublicSnapshot& snapshot) {
    const auto ranked = db.query(
        "SELECT a.id, COALESCE(t.views,0) FROM public.article_publication ap "
        "JOIN public.article a ON a.id=ap.article_id "
        "LEFT JOIN public.article_read_total t ON t.article_id=a.id "
        "WHERE NOT a.deleted ORDER BY COALESCE(t.views,0) DESC, a.id DESC");
    require(std::ranges::equal(snapshot.popular_article_order, ranked.rows, [&](auto slot, const auto& row) {
        const auto& article = snapshot.articles.at(slot);
        return article.id == row[0].as_i32() && article.views == row[1].as_i32();
    }), "Every popularity slot matches the current PostgreSQL order and view count");
}

std::int64_t republish_snapshot_fixture_article(pg::PgConnection& db, std::int32_t id) {
    const std::array key{pg::PgParam::i32(id)};
    pg::PgTransaction tx(db);
    (void)db.execute(
        "INSERT INTO public.article_revision (article_id, revision, title, body, happened_at, author_summary) "
        "SELECT ar.article_id, ar.revision+1, ar.title, 'Baseline edit. ' || ar.body, now(), ar.author_summary "
        "FROM public.article_publication ap JOIN public.article_revision ar "
        "ON (ar.article_id, ar.revision) = (ap.article_id, ap.revision) WHERE ap.article_id=$1", key);
    (void)db.execute(
        "UPDATE public.article_publication SET revision=revision+1, publication_no=publication_no+1, "
        "publication_id=(SELECT MAX(publication_id)+1 FROM public.article_publication), published_at=now() "
        "WHERE article_id=$1", key);
    (void)db.execute(
        "UPDATE public.article a SET revision=ap.revision, published_revision=ap.revision, "
        "publication_count=ap.publication_no, body=ar.body, updated_at=now() "
        "FROM public.article_publication ap JOIN public.article_revision ar "
        "ON (ar.article_id, ar.revision) = (ap.article_id, ap.revision) WHERE a.id=ap.article_id AND a.id=$1", key);
    const auto xid = db.scalar("SELECT pg_catalog.pg_current_xact_id()::text")->as_i64();
    tx.commit();
    return xid;
}

void run_snapshot_incremental_read_suite(int num_articles, bool long_bodies, bool mixed_summaries) {
    using Class = pg::DbClass;
    const auto cfg = fsus::test::require_pg_config();
    pg::PgConnection db(cfg);
    fsus::test::SeedOptions opts{};
    opts.num_admins = 20;
    opts.num_users = 50;
    opts.num_cats = 12;
    opts.num_tags = 25;
    opts.num_articles = num_articles;
    opts.long_bodies = long_bodies;
    opts.include_tombstone_term = true;
    opts.mixed_summaries = mixed_summaries;
    (void)fsus::test::seed_dataset(db, opts);
    if (long_bodies) {
        (void)db.execute(
            "WITH extended AS ("
            "  UPDATE public.article_revision ar SET body = body || "
            "    repeat(chr(10) || chr(10) || 'A long published Markdown fixture paragraph for prewarm reuse.', 2048) "
            "  WHERE revision = 1 AND article_id IN ("
            "    SELECT id FROM public.article ORDER BY created_at DESC, id DESC LIMIT 3"
            "  ) RETURNING article_id, body"
            ") UPDATE public.article a SET body = ex.body FROM extended ex WHERE a.id = ex.article_id");
    }

    pg::InstanceLease lease(cfg);
    require(lease.start().ok, "InstanceLease::start schema verification");
    auto caps = fsus::test::make_test_capabilities(fsus::test::pg_conn_string());
    pg::PgPool pool(cfg, 1);
    pool.prewarm(1);
    server::Publications pubs(caps, lease);

    const auto initial = pubs.rebuild_from_db(pool, Class::PublicRead);
    require(initial && initial->articles.size() == static_cast<std::size_t>(num_articles) &&
            initial->body_rows_read == static_cast<std::size_t>(num_articles) && initial->body_bytes_read > 0,
            "Cold rebuild_from_db loads every article body");

    server::InboxStreamHub inbox;
    server::ServerRuntimeContext runtime{
        .capabilities = caps, .lease = lease, .pool = pool, .publications = pubs, .inbox_hub = inbox
    };
    const auto original_popular_cursor = check_indexed_article_lists(runtime);

    {
        const auto demoted = initial->articles[initial->popular_article_order.front()].id;
        const auto promoted = initial->articles[initial->popular_article_order.back()].id;
        const auto tied_views = initial->articles[initial->popular_article_order[1]].views;
        (void)db.execute_args("DELETE FROM public.article_read_total WHERE article_id=$1", demoted);
        (void)db.execute_args("UPDATE public.article_read_total SET views=$2 WHERE article_id=$1", promoted, tied_views);
        const auto view_drift = pubs.rebuild_from_db(pool, Class::PublicRead);
        require(view_drift->generation == initial->generation && view_drift->body_rows_read == 0 &&
                view_drift->popular_article_order != initial->popular_article_order,
                "View drift moves both rankings without advancing the publication generation");
        check_popular_order(db, *view_drift);
        require(check_indexed_article_lists(runtime) == original_popular_cursor,
                "View drift preserves the existing popular cursor and resolves it in the refreshed order");

        (void)db.execute("UPDATE public.article_read_total SET views=10000+article_id "
                         "WHERE article_id IN (SELECT id FROM public.article ORDER BY id LIMIT 160)");
        const auto dense_drift = pubs.rebuild_from_db(pool, Class::PublicRead);
        require(dense_drift->popular_article_order != view_drift->popular_article_order,
                "Broad drift forces a different popularity order");
        check_popular_order(db, *dense_drift);
    }

    const auto id = initial->articles.front().id;
    const auto retained_id = initial->articles[1].id;
    if (long_bodies) {
        require(initial->articles[0].body_markdown().size() > 120 * 1024 &&
                initial->articles[1].body_markdown().size() > 120 * 1024 &&
                initial->articles[2].body_markdown().size() > 120 * 1024,
                "The changed, retained and rights-only fixtures exercise long prewarmed bodies");
    }
    const std::array key{pg::PgParam::i32(id)};
    auto rebuild = [&](bool changed) {
        const auto previous = pubs.current();
        pg::PgPool single_pool(cfg, 1);
        single_pool.prewarm(1);
        const auto next = pubs.rebuild_from_db(single_pool, Class::PublicRead);
        const auto lease_us = single_pool.p99_lease_us(Class::PublicRead);
        require(next && next->articles.size() == previous->articles.size() && lease_us > 0 &&
                single_pool.p99_slot_wait_us(Class::PublicRead) == 0, "Isolate one snapshot DB lease");
        std::size_t changed_bytes = 0;
        std::size_t changed_bodies = 0;
        for (const auto& article : next->articles) {
            const auto& old = previous->articles[previous->article_index_by_id.at(article.id)];
            if (article.body_markdown() == old.body_markdown()) {
                if (article.revision == old.revision && article.published_generation == old.published_generation) {
                    require(article.revision_text && article.revision_text == old.revision_text,
                            "Unchanged revisions share their immutable title, body, and summary owner");
                }
                continue;
            }
            require(article.id == id && article.revision == old.revision + 1 &&
                    article.published_generation > old.published_generation,
                    "Only the fixture publication changes its body");
            require(article.revision_text && article.revision_text != old.revision_text,
                    "A changed revision receives a new immutable text owner");
            const auto new_body = article.body_markdown();
            const auto old_body = old.body_markdown();
            constexpr std::string_view edit = "Baseline edit. ";
            require(new_body.starts_with(edit) && new_body.substr(edit.size()) == old_body,
                    "A retained snapshot still has the preceding revision's exact body");
            changed_bytes += article.body_markdown().size();
            ++changed_bodies;
        }
        require(changed_bodies == static_cast<std::size_t>(changed) &&
                next->body_rows_read == changed_bodies && next->body_bytes_read == changed_bytes,
                "Warm snapshot reads only the changed body from PostgreSQL");
        require(next->prewarmed_articles.at(retained_id) == previous->prewarmed_articles.at(retained_id),
                "The unchanged article reuses its prewarmed artifact");
        const auto& before = previous->prewarmed_articles.at(id);
        const auto& after = next->prewarmed_articles.at(id);
        if (changed) {
            require(before != after && before->detail_aeds != after->detail_aeds && before->page_html != after->page_html,
                    "A new publication emits fresh prewarmed AEDS and HTML");
        } else {
            require(before == after, "An unchanged publication retains its prewarmed artifact");
        }
    };

    for (int i = 0; i < 3; ++i) {
        rebuild(false);
        republish_snapshot_fixture_article(db, id);
        rebuild(true);
    }

    const auto previous = pubs.current();
    const auto& with_category = previous->articles[1];
    const auto& rights_only = previous->articles[2];
    const auto category_id = with_category.category_id;
    const auto rights_id = rights_only.id;
    require(rights_only.category_id != category_id, "Rights-only fixture is outside the renamed category");
    const auto keep_id = with_category.id;
    const auto& removed = previous->articles.back();
    const auto remove_id = removed.id;
    constexpr std::string_view deleted_term = "tombstonefixtureterm";
    require(!removed.tags.empty(), "Deleted fixture must have published tag edges");
    const auto deleted_tag = removed.tags.front().id;
    const auto finds_removed = [&](const auto& snap) {
        const auto hits = snap->search_engine.search(deleted_term, std::nullopt, deleted_tag);
        return std::ranges::any_of(hits, [&](const auto& hit) { return hit.article_id == remove_id; });
    };
    require(finds_removed(previous), "Deleted fixture is searchable through its tag before deletion");
    (void)db.execute_args("UPDATE public.category SET name='Snapshot baseline renamed category' WHERE id=$1", category_id);
    (void)db.execute_args("UPDATE public.article_revision_rights SET max_excerpt_chars=17, allow_code_copy=false "
                          "WHERE article_id=$1 AND revision=$2", rights_id, rights_only.revision);
    (void)db.execute_args("UPDATE public.article SET deleted=true WHERE id=$1", remove_id);

    const auto changed_scope = pubs.rebuild_from_db(pool, Class::PublicRead);
    check_popular_order(db, *changed_scope);
    const auto& kept = changed_scope->articles[changed_scope->article_index_by_id.at(keep_id)];
    const auto& updated_rights = changed_scope->articles[changed_scope->article_index_by_id.at(rights_id)].rights;
    require(updated_rights && updated_rights->max_excerpt_chars == 17 && !updated_rights->allow_code_copy &&
            changed_scope->prewarmed_articles.at(rights_id)->detail_aeds !=
                previous->prewarmed_articles.at(rights_id)->detail_aeds,
            "A rights-only change invalidates the cached public AEDS bytes");
    require(changed_scope->body_rows_read == 0 && changed_scope->body_bytes_read == 0 &&
            changed_scope->articles.size() + 1 == previous->articles.size() &&
            !changed_scope->article_index_by_id.contains(remove_id) &&
            kept.category_name == "Snapshot baseline renamed category" &&
            kept.body_markdown() == with_category.body_markdown(),
            "A category rename and deletion are visible without refetching retained bodies");
    require(db.scalar("SELECT 1 FROM public.article_publication WHERE article_id=$1",
                      std::array{pg::PgParam::i32(remove_id)}).has_value() &&
            !finds_removed(changed_scope),
            "A retained publication row cannot make a deleted article searchable");
    for (const auto& tag : removed.tags) {
        const auto count = [&](const auto& snap) { return snap->tag_counts.at(snap->tag_index_by_id.at(tag.id)); };
        const auto& slots = changed_scope->articles_by_tag.at(tag.id);
        const bool no_deleted_posts = std::ranges::none_of(slots, [&](const auto slot) {
            return changed_scope->articles.at(slot).id == remove_id;
        });
        require(count(changed_scope) + 1 == count(previous) && no_deleted_posts,
                "Retained tag edges do not leak into counts, lists or related candidates");
    }

    server::Publications full(caps, lease);
    const auto cold = full.rebuild_from_db(pool, Class::PublicRead);
    require(cold->body_rows_read == changed_scope->articles.size() && cold->generation == changed_scope->generation &&
            cold->preencoded_home_10.raw == changed_scope->preencoded_home_10.raw &&
            cold->preencoded_rss.raw == changed_scope->preencoded_rss.raw,
            "Warm and full reads produce the same home and RSS bytes");
    require(cold->preencoded_tags_aeds == changed_scope->preencoded_tags_aeds &&
            cold->articles_by_tag == changed_scope->articles_by_tag && !finds_removed(cold),
            "Cold and warm tag projections both exclude the deleted publication");
    for (const auto& article : cold->articles) {
        const auto& warm = changed_scope->articles[changed_scope->article_index_by_id.at(article.id)];
        require(warm.summary() == article.summary(), "Every generated and authored summary matches cold build");
    }
    for (const auto& [article, artifact] : cold->prewarmed_articles) {
        const auto& warm = changed_scope->prewarmed_articles.at(article);
        require(artifact->detail_aeds == warm->detail_aeds && artifact->page_html == warm->page_html,
                "Warm and full reads produce the same prewarmed AEDS and HTML bytes");
    }

    if (mixed_summaries) {
        constexpr int blank_id = 2;
        const auto& blank = cold->articles[cold->article_index_by_id.at(blank_id)];
        require(blank.summary().empty(), "An unclosed code fence contributes no fallback text");
        require(initial->articles.front().summary() != previous->articles.front().summary() &&
                previous->articles.front().summary().starts_with("Baseline edit"),
                "The changed publication generates a fresh fallback summary");

        // Published revision text & author_summary are immutable once published (commit 9c0557d);
        // summary edits publish a new revision and refresh only that 1 changed row.
        auto publish_summary_revision = [&](std::optional<std::string_view> new_summary) {
            pg::PgTransaction tx(db);
            const std::array p_ins{
                pg::PgParam::i32(id),
                new_summary ? pg::PgParam::text(*new_summary) : pg::PgParam::null(pg::oid::Text),
            };
            (void)db.execute(
                "INSERT INTO public.article_revision (article_id, revision, title, body, happened_at, author_summary) "
                "SELECT ar.article_id, ar.revision+1, ar.title, ar.body, now(), $2 "
                "FROM public.article_publication ap JOIN public.article_revision ar "
                "ON (ar.article_id, ar.revision) = (ap.article_id, ap.revision) WHERE ap.article_id=$1", p_ins);
            (void)db.execute(
                "UPDATE public.article_publication SET revision=revision+1, publication_no=publication_no+1, "
                "publication_id=(SELECT MAX(publication_id)+1 FROM public.article_publication), published_at=now() "
                "WHERE article_id=$1", key);
            (void)db.execute(
                "UPDATE public.article a SET revision=ap.revision, published_revision=ap.revision, "
                "publication_count=ap.publication_no, updated_at=now() "
                "FROM public.article_publication ap WHERE a.id=ap.article_id AND a.id=$1", key);
            tx.commit();
        };

        publish_summary_revision("Authored override");
        const auto explicit_snapshot = pubs.rebuild_from_db(pool, Class::PublicRead);
        require(explicit_snapshot->body_rows_read == 1 && explicit_snapshot->articles.front().summary() == "Authored override",
                "Publishing a new revision with an authored summary fetches only that revision and takes priority");
        const auto explicit_warm = pubs.rebuild_from_db(pool, Class::PublicRead);
        require(explicit_warm->body_rows_read == 0 && explicit_warm->articles.front().summary() == "Authored override",
                "Unchanged warm rebuild retains the authored summary with zero body reads");

        publish_summary_revision(std::nullopt);
        const auto cleared = pubs.rebuild_from_db(pool, Class::PublicRead);
        require(cleared->body_rows_read == 1 && cleared->articles.front().summary() == previous->articles.front().summary(),
                "Publishing a revision with NULL author_summary clears the override and regenerates fallback text");
        const auto cleared_warm = pubs.rebuild_from_db(pool, Class::PublicRead);
        require(cleared_warm->body_rows_read == 0 && cleared_warm->articles.front().summary() == previous->articles.front().summary(),
                "Unchanged warm rebuild retains the regenerated fallback summary with zero body reads");
    }

    const auto before_tags = pubs.current();
    const auto link_it = std::ranges::find_if(before_tags->articles, [](const auto& a) {
        return a.tags.size() >= 2;
    });
    require(link_it != before_tags->articles.end(), "Tag fixture has at least two links");
    const auto& linked = *link_it;
    const auto renamed_id = linked.tags.front().id;
    const auto unlink_id = linked.tags.back().id;
    {
        http::Router router;
        server::map_public_and_media_endpoints(router, runtime);
        http::RequestPipelineConfig config;
        config.lease_is_current = [&] { return runtime.lease.is_current(); };
        http::HttpServer server(router, config);
        const auto read_body = [&](std::string_view target) {
            http::Request request;
            require(http::assign_request_target(target, request), "Valid public request target");
            const auto response = server.dispatch_through_pipeline(request);
            require(response.status == 200 && response.worker_lane == http::WorkerLane::None,
                    "The public response is available");
            const auto bytes = fsus::test::resp_body_span(response);
            return std::vector<std::uint8_t>(bytes.begin(), bytes.end());
        };
        const auto metadata_path = std::format("/api/binary/tag/{}.aeds", renamed_id);
        const auto by_name_path = std::format("/api/binary/tag/by-name.aeds?name={}", linked.tags.front().name);
        const auto detail_path = std::format("/api/binary/article/{}.aeds", linked.id);
        const auto article_path = std::format("/article/{}", linked.id);
        constexpr std::string_view list_path = "/api/binary/article/list/archive/1/10.aeds";
        const auto metadata_before = read_body(metadata_path);
        const auto detail_before = read_body(detail_path);
        const auto article_before = read_body(article_path);
        const auto list_before = read_body(list_path);
        constexpr std::string_view new_description = "Fixture tag description";
        (void)db.execute_args("UPDATE public.tag SET description=$2 WHERE id=$1", renamed_id, new_description);
        const auto description_only = pubs.rebuild_from_db(pool, Class::PublicRead);
        const auto tag_pos = before_tags->tag_index_by_id.at(renamed_id);
        const auto expected_metadata = contracts::encode_taxonomy_exact_metadata_frame(
            before_tags->generation, renamed_id, true, linked.tags.front().name,
            new_description, before_tags->tag_counts.at(tag_pos));
        require(expected_metadata != metadata_before && read_body(metadata_path) == expected_metadata &&
                read_body(by_name_path) == expected_metadata,
                "Tag metadata by ID and name both return the edited description");
        require(description_only->body_rows_read == 0 && read_body(detail_path) == detail_before &&
                read_body(article_path) == article_before && read_body(list_path) == list_before &&
                description_only->preencoded_tags_aeds == before_tags->preencoded_tags_aeds &&
                description_only->search_engine.local_fspk_etag() == before_tags->search_engine.local_fspk_etag() &&
                description_only->search_engine.build_stats().analyzed_docs == 0,
                "A tag description edit preserves article, list and search bytes");
    }

    (void)db.execute_args("UPDATE public.tag SET name='Fixture renamed tag' WHERE id=$1", renamed_id);
    (void)db.execute_args("DELETE FROM public.article_revision_tag WHERE article_id=$1 AND revision=$2 AND tag_id=$3",
                          linked.id, linked.revision, unlink_id);
    const auto edited_tags = pubs.rebuild_from_db(pool, Class::PublicRead);
    const auto& kept_tags = edited_tags->articles.at(edited_tags->article_index_by_id.at(linked.id)).tags;
    require(edited_tags->body_rows_read == 0 && kept_tags.size() == linked.tags.size() - 1 &&
            kept_tags.front().name == "Fixture renamed tag" &&
            std::ranges::is_sorted(kept_tags, {}, &contracts::ArticleTag::id) &&
            std::ranges::none_of(kept_tags, [&](const auto& tag) { return tag.id == unlink_id; }),
            "Tag name, sorted order and unlink are reflected without rereading bodies");
    require(edited_tags->tag_counts.at(edited_tags->tag_index_by_id.at(unlink_id)) + 1 ==
            before_tags->tag_counts.at(before_tags->tag_index_by_id.at(unlink_id)),
            "Removing one link decreases its taxonomy article count");

    server::Publications tag_reference(caps, lease);
    const auto cold_tags = tag_reference.rebuild_from_db(pool, Class::PublicRead);
    require(edited_tags->preencoded_tags_aeds == cold_tags->preencoded_tags_aeds &&
            edited_tags->preencoded_home_10.raw == cold_tags->preencoded_home_10.raw &&
            edited_tags->search_engine.local_fspk_etag() == cold_tags->search_engine.local_fspk_etag(),
            "Warm and cold tag projection preserves taxonomy, home and local search bytes");

    require(with_category.category_id > 0 && rights_only.category_id > 0, "Fixture starts with two category links");
    {
        pg::PgTransaction tx(db);
        (void)db.execute_args("UPDATE public.article_revision_category SET category_id=$3 "
                              "WHERE article_id=$1 AND revision=$2", with_category.id, with_category.revision, rights_only.category_id);
        (void)db.execute_args("DELETE FROM public.article_revision_category "
                              "WHERE article_id=$1 AND revision=$2", rights_only.id, rights_only.revision);
        tx.commit();
    }
    const auto category_edges = pubs.rebuild_from_db(pool, Class::PublicRead);
    const auto& reassigned = category_edges->articles.at(category_edges->article_index_by_id.at(with_category.id));
    const auto& absent = category_edges->articles.at(category_edges->article_index_by_id.at(rights_only.id));
    require(category_edges->body_rows_read == 0 &&
            reassigned.category_id == rights_only.category_id && reassigned.category_name == rights_only.category_name &&
            absent.category_id == 0 && absent.category_name.empty(),
            "Category hydration distinguishes reassigned and missing links without rereading bodies");
    {
        pg::PgTransaction tx(db);
        (void)db.execute_args("UPDATE public.article_revision_category SET category_id=$3 "
                              "WHERE article_id=$1 AND revision=$2", with_category.id, with_category.revision, with_category.category_id);
        (void)db.execute_args("INSERT INTO public.article_revision_category (article_id, revision, category_id) VALUES ($1,$2,$3)",
                              rights_only.id, rights_only.revision, rights_only.category_id);
        tx.commit();
    }

    const auto before_seo_snapshot = pubs.rebuild_from_db(pool, Class::PublicRead);
    constexpr std::string_view seo_author = "Snapshot fixture author";
    (void)db.execute_args("UPDATE public.site_config_override SET revision=1, seo_json=$1, compliance_json='{}' "
                          "WHERE singleton AND revision=0", R"({"author":"Snapshot fixture author"})");
    const auto seo_warm = pubs.rebuild_from_db(pool, Class::PublicRead);
    const auto art_id = seo_warm->articles.front().id;
    const auto& before_seo = before_seo_snapshot->prewarmed_articles.at(art_id);
    const auto& after_seo = seo_warm->prewarmed_articles.at(art_id);
    const std::string rendered(after_seo->page_html.begin(), after_seo->page_html.end());
    require(seo_warm->seo.author == seo_author && seo_warm->body_rows_read == 0 &&
            before_seo->detail_aeds == after_seo->detail_aeds && before_seo->page_html != after_seo->page_html &&
            rendered.find("<meta name=\"author\" content=\"Snapshot fixture author\">") != std::string::npos,
            "Changing only SEO author refreshes prewarmed HTML but not article AEDS");
    server::Publications seo_reference(caps, lease);
    const auto seo_cold = seo_reference.rebuild_from_db(pool, Class::PublicRead);
    const auto& seo_cold_article = seo_cold->prewarmed_articles.at(art_id);
    require(seo_cold_article->page_html == after_seo->page_html &&
            seo_cold_article->page_html_gzip == after_seo->page_html_gzip,
            "SEO-only update matches independently prepared HTML and gzip bytes");
    (void)db.execute("UPDATE public.site_config_override SET revision=0, seo_json=NULL, compliance_json=NULL WHERE singleton");

    if (!long_bodies) {
        const auto before_batch = pubs.current();
        constexpr std::size_t kVisibleRevisions = 10;
        constexpr std::size_t kDeletedPublications = 9;
        std::array<std::int32_t, kVisibleRevisions + kDeletedPublications + 1> ids;
        std::ranges::transform(std::span(before_batch->articles).first(ids.size()), ids.begin(),
                               &contracts::PublishedArticleRecord::id);
        const auto deleted_ids = std::span(ids).subspan(kVisibleRevisions, kDeletedPublications);
        const auto retracted_id = ids.back();
        const auto before_max = db.scalar("SELECT MAX(publication_id) FROM public.article_publication");
        require(before_max.has_value(), "Snapshot revision batch fixture has a publication watermark");
        const std::array batch_params{pg::PgParam::i32_array(ids), pg::PgParam::i64(before_max->as_i64())};

        // Keep one publication ID in place and retract the newest publication. The next nine
        // IDs are soft-deleted, filling the prefetch window ahead of the ten visible revisions.
        {
            pg::PgTransaction tx(db);
            (void)db.execute(
                "INSERT INTO public.article_revision (article_id, revision, title, body, happened_at, author_summary) "
                "SELECT ar.article_id, ar.revision+1, ar.title, 'Batch fallback. ' || ar.body, now(), ar.author_summary "
                "FROM public.article_publication ap JOIN public.article_revision ar "
                "ON (ar.article_id, ar.revision) = (ap.article_id, ap.revision) WHERE ap.article_id = ANY($1)",
                std::span(batch_params).first(1));
            (void)db.execute(
                "UPDATE public.article_publication ap SET revision=ap.revision+1, publication_no=ap.publication_no+1, "
                "publication_id=CASE WHEN wanted.ord=1 THEN ap.publication_id ELSE $2+wanted.ord END, published_at=now() "
                "FROM unnest($1::int4[]) WITH ORDINALITY AS wanted(id, ord) WHERE ap.article_id=wanted.id",
                batch_params);
            (void)db.execute(
                "UPDATE public.article a SET revision=ap.revision, published_revision=ap.revision, "
                "publication_count=ap.publication_no, body=ar.body, updated_at=now() "
                "FROM public.article_publication ap JOIN public.article_revision ar "
                "ON (ar.article_id, ar.revision) = (ap.article_id, ap.revision) "
                "WHERE a.id=ap.article_id AND a.id=ANY($1)", std::span(batch_params).first(1));
            const std::array deleted_params{pg::PgParam::i32_array(deleted_ids)};
            (void)db.execute("UPDATE public.article SET deleted=true WHERE id=ANY($1)", deleted_params);
            (void)db.execute_args("UPDATE public.article SET published_revision=NULL WHERE id=$1", retracted_id);
            (void)db.execute_args("DELETE FROM public.article_publication WHERE article_id=$1", retracted_id);
            tx.commit();
        }

        const auto combined = pubs.rebuild_from_db(pool, Class::PublicRead);
        require(combined->articles.size() + kDeletedPublications + 1 == before_batch->articles.size() &&
                !combined->article_index_by_id.contains(retracted_id) &&
                std::ranges::none_of(deleted_ids, [&](auto id) { return combined->article_index_by_id.contains(id); }),
                "Deleted and retracted publications do not appear among prefetched revisions");
        std::size_t changed_bytes = 0;
        for (const auto changed_id : std::span(ids).first(kVisibleRevisions)) {
            const auto& rec = combined->articles.at(combined->article_index_by_id.at(changed_id));
            const auto& old = before_batch->articles.at(before_batch->article_index_by_id.at(changed_id));
            const auto body = rec.body_markdown();
            constexpr std::string_view prefix = "Batch fallback. ";
            require(rec.revision == old.revision + 1 && body.starts_with(prefix) &&
                    body.substr(prefix.size()) == old.body_markdown(),
                    "Prefetch and fallback obtain the matching current revision body");
            changed_bytes += body.size();
        }
        require(combined->body_rows_read == kVisibleRevisions && combined->body_bytes_read == changed_bytes,
                "Unchanged publication ID and remaining revisions use fallback without loading retired bodies");

        constexpr auto largest_article = std::numeric_limits<std::int32_t>::max();
        constexpr std::array<std::int32_t, 3> expected_tags{
            largest_article - 11, largest_article - 7, largest_article};
        const std::array boundary_params{
            pg::PgParam::i32(largest_article), pg::PgParam::i32(retained_id), pg::PgParam::i32_array(expected_tags)};
        (void)db.execute(
            "WITH inserted AS ("
            " INSERT INTO public.article (id, owner_id, revision, title, body, published_revision, publication_count,"
            " deleted, created_at, updated_at) OVERRIDING SYSTEM VALUE"
            " SELECT $1, owner_id, 1, 'Upper edge', 'Upper edge body', 1, 1, false, created_at, updated_at"
            " FROM public.article WHERE id=$2 RETURNING id, title, body, created_at"
            "), revisions AS ("
            " INSERT INTO public.article_revision (article_id, revision, title, body, happened_at)"
            " SELECT id, 1, title, body, created_at FROM inserted RETURNING article_id, revision, happened_at"
            "), published AS ("
            " INSERT INTO public.article_publication (article_id, publication_id, revision, published_at)"
            " SELECT article_id, (SELECT MAX(publication_id)+1 FROM public.article_publication), revision, happened_at"
            " FROM revisions RETURNING article_id, revision"
            "), tags AS ("
            " INSERT INTO public.tag (id, name) SELECT id, 'Upper edge ' || id"
            " FROM unnest($3::int4[]) AS ids(id) RETURNING id"
            ") INSERT INTO public.article_revision_tag (article_id, revision, tag_id)"
            " SELECT article_id, revision, id FROM published CROSS JOIN tags", boundary_params);
        const auto with_boundary_edges = pubs.rebuild_from_db(pool, Class::PublicRead);
        check_popular_order(db, *with_boundary_edges);
        const auto& boundary_tags = with_boundary_edges->articles.at(
            with_boundary_edges->article_index_by_id.at(largest_article)).tags;
        require(std::ranges::equal(boundary_tags, expected_tags, {}, &contracts::ArticleTag::id),
                "Packed edges preserve the largest valid article and tag IDs in ascending tag order");

        const auto backend_pid = [&] {
            auto conn = pool.acquire(Class::PublicRead);
            const auto pid = conn->scalar("SELECT pg_backend_pid()");
            require(pid.has_value(), "Snapshot test connection reports a backend PID");
            return pid->as_i32();
        }();
        const std::array backend{pg::PgParam::i32(backend_pid)};
        // Keep the pending future outside the lock scope so failure also releases the SQL blocker.
        std::future<std::shared_ptr<const server::PublicSnapshot>> pending;
        {
            pg::PgConnection observer(cfg);
            pg::PgTransaction blocker(db);
            (void)db.execute("LOCK TABLE public.taxonomy_epoch IN ACCESS EXCLUSIVE MODE");
            pending = std::async(std::launch::async, [&] { return pubs.rebuild_from_db(pool, Class::PublicRead); });
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
            bool waiting = false;
            do {
                const auto state = observer.scalar(
                    "SELECT EXISTS(SELECT FROM pg_catalog.pg_stat_activity "
                    "WHERE pid=$1 AND wait_event_type='Lock' AND xact_start IS NOT NULL)", backend);
                waiting = state && state->as_bool();
                if (!waiting) std::this_thread::sleep_for(std::chrono::milliseconds(5));
            } while (!waiting && std::chrono::steady_clock::now() < deadline);
            require(waiting, "Snapshot metadata is blocked inside its pipelined read transaction");
            const auto cancel = observer.scalar("SELECT pg_catalog.pg_cancel_backend($1)", backend);
            require(cancel && cancel->as_bool(), "Cancel the blocked snapshot query");
            require(pending.wait_for(std::chrono::seconds(2)) == std::future_status::ready,
                    "Canceled snapshot drains and rolls back before the blocker releases");
        }
        bool canceled = false;
        try {
            (void)pending.get();
        } catch (const pg::PgError& e) {
            canceled = e.sqlstate == "57014";
        }
        require(canceled && pubs.current() == with_boundary_edges, "An aborted pipeline cannot publish a partial snapshot");
        auto conn = pool.acquire(Class::PublicRead);
        require(!conn->in_transaction(), "The canceled snapshot leaves no transaction on the pooled connection");
        const auto reused_pid = conn->scalar("SELECT pg_backend_pid()");
        require(reused_pid && reused_pid->as_i32() == backend_pid,
                "The same pooled connection is usable after the canceled transaction");
    } else {
        const auto before = pubs.current();
        (void)db.execute_args("UPDATE public.article_read_total SET views=views+1 WHERE article_id=$1",
                              before->articles.back().id);
        (void)db.execute_args(
            "WITH a AS ("
            " INSERT INTO public.article (owner_id, revision, title, body, published_revision, publication_count, deleted, created_at)"
            " SELECT owner_id, 1, 'New ranking fixture', 'Newly visible article', 1, 1, false, created_at + interval '1 second'"
            " FROM public.article WHERE id=$1 RETURNING id, title, body, created_at"
            "), r AS ("
            " INSERT INTO public.article_revision (article_id, revision, title, body, happened_at)"
            " SELECT id, 1, title, body, created_at FROM a RETURNING article_id, revision, happened_at"
            ") INSERT INTO public.article_publication (article_id, publication_id, revision, published_at)"
            " SELECT article_id, (SELECT MAX(publication_id)+1 FROM public.article_publication), revision, happened_at FROM r",
            before->articles.front().id);
        const auto inserted = pubs.rebuild_from_db(pool, Class::PublicRead);
        require(inserted->generation != before->generation && inserted->articles.size() == before->articles.size() + 1 &&
                inserted->articles.front().views == 0 && inserted->articles.front().title() == "New ranking fixture",
                "One new unread article prepends to the chronological order");
        check_popular_order(db, *inserted);
        check_indexed_article_lists(runtime, original_popular_cursor);
    }
    // Wave 18A: verify MonotonicPublish 1-RTT optimistic commit AND transparent fallback retry on non-monotonic SQL drift.
    {
        const auto before_opt = pubs.current();
        (void)db.execute_args(
            "WITH a AS ("
            " INSERT INTO public.article (owner_id, revision, title, body, published_revision, publication_count, deleted, created_at)"
            " SELECT owner_id, 1, 'Monotonic 1RTT fixture', 'Optimistic commit body', 1, 1, false, created_at + interval '2 seconds'"
            " FROM public.article WHERE id=$1 RETURNING id, title, body, created_at"
            "), r AS ("
            " INSERT INTO public.article_revision (article_id, revision, title, body, happened_at)"
            " SELECT id, 1, title, body, created_at FROM a RETURNING article_id, revision, happened_at"
            ") INSERT INTO public.article_publication (article_id, publication_id, revision, published_at)"
            " SELECT article_id, (SELECT MAX(publication_id)+1 FROM public.article_publication), revision, happened_at FROM r",
            before_opt->articles.front().id);
        const auto opt_snap = pubs.rebuild_from_db(
            pool, Class::PublicRead, server::Publications::RefreshHint::MonotonicPublish);
        require(opt_snap->articles.size() == before_opt->articles.size() + 1 &&
                opt_snap->body_rows_read == 1 &&
                opt_snap->articles.front().title() == "Monotonic 1RTT fixture",
                "MonotonicPublish 1-RTT optimistic commit loads the new article");
        // Now delete a row out-of-band and call MonotonicPublish to force the open-tx fallback retry path.
        const auto deleted_id = opt_snap->articles.front().id;
        (void)db.execute_args("DELETE FROM public.article_publication WHERE article_id=$1", deleted_id);
        const auto retried_snap = pubs.rebuild_from_db(
            pool, Class::PublicRead, server::Publications::RefreshHint::MonotonicPublish);
        require(retried_snap->articles.size() == before_opt->articles.size() &&
                !retried_snap->article_index_by_id.contains(deleted_id),
                "MonotonicPublish retries cleanly via open-tx fallback when non-monotonic changes occur");
    }
    lease.stop();
}

void test_pg_neighbor_frame_incremental_reuse() {
    using Class = pg::DbClass;
    const auto cfg = fsus::test::require_pg_config();
    pg::PgConnection db(cfg);
    fsus::test::SeedOptions opts{};
    opts.num_articles = 7;
    (void)fsus::test::seed_dataset(db, opts);

    pg::InstanceLease lease(cfg);
    require(lease.start().ok, "InstanceLease::start schema verification");
    auto caps = fsus::test::make_test_capabilities(fsus::test::pg_conn_string());
    pg::PgPool pool(cfg, 1);
    pool.prewarm(1);
    server::Publications pubs(caps, lease);
    server::InboxStreamHub inbox;
    server::ServerRuntimeContext runtime{
        .capabilities = caps, .lease = lease, .pool = pool, .publications = pubs, .inbox_hub = inbox
    };
    http::Router router;
    server::map_public_and_media_endpoints(router, runtime);
    http::RequestPipelineConfig config;
    config.lease_is_current = [&] { return lease.is_current(); };
    http::HttpServer http_server(router, config);
    const auto dispatch = [&](std::int32_t id, std::int64_t generation) {
        http::Request request;
        request.on_reactor_thread = true;
        require(http::assign_request_target(std::format(
            "/api/binary/article/{}/related.aeds?publication={}&neighbors=1", id, generation), request),
            "Valid neighbor request target");
        return http_server.dispatch_through_pipeline(request);
    };
    using Snapshot = std::shared_ptr<const server::PublicSnapshot>;
    const auto check = [&](const Snapshot& current, const Snapshot& old = {}) {
        const auto& owner = current->preencoded_neighbor_aeds;
        require(owner && owner->size() == current->articles.size(),
                "Every visible article has a neighbor frame");
        // The projection may only be reused as a whole, independent of whether
        // individual frame bytes happen to be unchanged.
        const bool same_inputs = old && std::ranges::equal(
            current->articles, old->articles, [](const auto& a, const auto& b) {
                return a.id == b.id && a.created_at_ms == b.created_at_ms && a.title() == b.title();
            });
        if (old) require((owner == old->preencoded_neighbor_aeds) == same_inputs,
                         "Only a completely unchanged ordered projection retains its owner");
        for (std::size_t i = 0; i < current->articles.size(); ++i) {
            const auto& article = current->articles[i];
            const auto entry = [](const auto& a) {
                return contracts::RelatedReadingEntry{a.id, a.created_at_ms, a.title(), std::nullopt, "chronological"};
            };
            std::optional<contracts::RelatedReadingEntry> previous, next;
            if (i + 1 < current->articles.size()) previous = entry(current->articles[i + 1]);
            if (i > 0) next = entry(current->articles[i - 1]);
            const auto expected = contracts::encode_related_reading_frame(current->generation, previous, next, {});
            const auto& frame = (*owner)[i];
            require(frame == expected, "Neighbor frame equals fresh encoding in chronological order");
            const auto response = dispatch(article.id, article.published_generation);
            const auto body = fsus::test::resp_body_span(response);
            require(response.status == 200 && response.worker_lane == http::WorkerLane::None &&
                    body.data() == frame.data() && std::ranges::equal(body, expected) &&
                    response.header(wire::headers::SearchIndexGeneration).value_or("") == current->generation_header,
                    "The reactor borrows the exact current bytes and emits the current generation header");
        }
        return same_inputs;
    };

    const auto initial = pubs.rebuild_from_db(pool, Class::PublicRead);
    require(initial->articles.size() == 7 && !check(initial), "Cold build includes all seven articles");
    const auto warm = pubs.rebuild_from_db(pool, Class::PublicRead);
    require(check(warm, initial), "Unchanged refresh shares the entire neighbor projection");

    // Body-only publication changes generation but none of the encoded neighbor fields.
    republish_snapshot_fixture_article(db, 4);
    const auto body_edit = pubs.rebuild_from_db(pool, Class::PublicRead);
    require(body_edit->generation != warm->generation && check(body_edit, warm),
            "A body-only publication retains the projection and refreshes response headers");
    require(dispatch(4, warm->articles[warm->article_index_by_id.at(4)].published_generation).status == 409,
            "Reused bytes do not bypass the current publication-coordinate check");

    {
        const std::array key{pg::PgParam::i32(4)};
        pg::PgTransaction tx(db);
        (void)db.execute(
            "INSERT INTO public.article_revision (article_id, revision, title, body, happened_at, author_summary) "
            "SELECT ar.article_id, ar.revision+1, ar.title || ' revised', ar.body, now(), ar.author_summary "
            "FROM public.article_publication ap JOIN public.article_revision ar "
            "ON (ar.article_id, ar.revision)=(ap.article_id, ap.revision) WHERE ap.article_id=$1", key);
        (void)db.execute(
            "UPDATE public.article_publication SET revision=revision+1, publication_no=publication_no+1, "
            "publication_id=(SELECT MAX(publication_id)+1 FROM public.article_publication), published_at=now() "
            "WHERE article_id=$1", key);
        (void)db.execute(
            "UPDATE public.article a SET revision=ap.revision, published_revision=ap.revision, "
            "publication_count=ap.publication_no, title=ar.title, updated_at=now() "
            "FROM public.article_publication ap JOIN public.article_revision ar "
            "ON (ar.article_id, ar.revision)=(ap.article_id, ap.revision) WHERE a.id=ap.article_id AND a.id=$1", key);
        tx.commit();
    }
    const auto renamed = pubs.rebuild_from_db(pool, Class::PublicRead);
    require(renamed->articles[renamed->article_index_by_id.at(4)].title().ends_with(" revised") &&
            !check(renamed, body_edit), "A middle title change rebuilds the neighbor projection");

    (void)db.execute(
        "WITH a AS ("
        " INSERT INTO public.article (owner_id, revision, title, body, published_revision, publication_count, deleted, created_at)"
        " SELECT owner_id, 1, 'Inserted neighbor', 'Neighbor body', 1, 1, false, created_at - interval '30 seconds'"
        " FROM public.article WHERE id=4 RETURNING id, title, body, created_at"
        "), r AS ("
        " INSERT INTO public.article_revision (article_id, revision, title, body, happened_at)"
        " SELECT id, 1, title, body, created_at FROM a RETURNING article_id, revision, happened_at"
        ") INSERT INTO public.article_publication (article_id, publication_id, revision, published_at)"
        " SELECT article_id, (SELECT MAX(publication_id)+1 FROM public.article_publication), revision, happened_at FROM r");
    const auto inserted = pubs.rebuild_from_db(pool, Class::PublicRead);
    const auto inserted_slot = inserted->article_index_by_id.at(8);
    require(inserted->articles.size() == 8 && inserted_slot == 4 &&
            !check(inserted, renamed), "Middle insertion rebuilds the projection in shifted order");

    // Same timestamp as another article tests the descending ID tie breaker as well.
    (void)db.execute("UPDATE public.article SET created_at=(SELECT created_at FROM public.article WHERE id=5) WHERE id=1");
    const auto reordered = pubs.rebuild_from_db(pool, Class::PublicRead);
    require(reordered->article_index_by_id.at(1) == reordered->article_index_by_id.at(5) + 1 &&
            !check(reordered, inserted), "Timestamp change and ID tie break replace the projection");

    // PostgreSQL retains microsecond ordering even when both wire timestamps
    // truncate to the same millisecond. Do not merge by the wire timestamp and
    // descending ID alone, or infer neighboring slots from those lossy keys.
    (void)db.execute("UPDATE public.article SET created_at=(SELECT created_at FROM public.article WHERE id=5) "
                     "+ interval '200 microseconds' WHERE id=1");
    const auto submillisecond = pubs.rebuild_from_db(pool, Class::PublicRead);
    require(submillisecond->article_index_by_id.at(1) + 1 == submillisecond->article_index_by_id.at(5) &&
            submillisecond->articles[submillisecond->article_index_by_id.at(1)].created_at_ms ==
                submillisecond->articles[submillisecond->article_index_by_id.at(5)].created_at_ms &&
            !check(submillisecond, reordered),
            "Sub-millisecond database order wins over the truncated wire timestamp and ID order");

    const auto withdrawn_pub = submillisecond->articles[submillisecond->article_index_by_id.at(8)].published_generation;
    auto held_response = dispatch(8, withdrawn_pub);
    const auto held_body = fsus::test::resp_body_span(held_response);
    const std::vector<std::uint8_t> held_bytes(held_body.begin(), held_body.end());
    {
        pg::PgTransaction tx(db);
        (void)db.execute("UPDATE public.article SET published_revision=NULL WHERE id=8");
        (void)db.execute("DELETE FROM public.article_publication WHERE article_id=8");
        tx.commit();
    }
    const auto withdrawn = pubs.rebuild_from_db(pool, Class::PublicRead);
    require(withdrawn->articles.size() == 7 && !withdrawn->article_index_by_id.contains(8) &&
            !check(withdrawn, submillisecond) && dispatch(8, withdrawn_pub).status == 404,
            "Withdrawal removes the article and rebuilds the projection");
    require(std::ranges::equal(fsus::test::resp_body_span(held_response), held_bytes),
            "In-flight responses retain immutable prior bytes without re-exposing them to new requests");
    held_response = {};

    (void)db.execute("UPDATE public.article SET deleted=true WHERE id<>7");
    const auto single = pubs.rebuild_from_db(pool, Class::PublicRead);
    require(single->articles.size() == 1 && !check(single, withdrawn),
            "The sole remaining article has neither neighbor despite retained deleted publication rows");
    (void)db.execute("UPDATE public.article SET created_at=created_at+interval '1 second' WHERE id=7");
    const auto single_shifted = pubs.rebuild_from_db(pool, Class::PublicRead);
    require(single_shifted->articles.size() == 1 && !check(single_shifted, single) &&
            *single_shifted->preencoded_neighbor_aeds == *single->preencoded_neighbor_aeds,
            "Even byte-identical singleton output receives a new owner when its exact input changes");
    (void)db.execute("UPDATE public.article SET deleted=true WHERE id=7");
    const auto empty = pubs.rebuild_from_db(pool, Class::PublicRead);
    require(empty->articles.empty() && !check(empty, single_shifted) &&
            dispatch(7, single_shifted->articles.front().published_generation).status == 404,
            "Empty publication set holds no neighbor frames and rejects the last deleted article");
    lease.stop();
}

void test_pg_comment_roots_pipeline_timeout() {
    auto cfg = fsus::test::require_pg_config();
    cfg.command_timeout_ms = 6'000;
    pg::PgConnection db(cfg);
    fsus::test::SeedOptions opts{};
    opts.num_articles = 1;
    (void)fsus::test::seed_dataset(db, opts);

    pg::InstanceLease lease(cfg);
    require(lease.start().ok, "InstanceLease::start schema verification");
    auto caps = fsus::test::make_test_capabilities(fsus::test::pg_conn_string());
    pg::PgPool pool(cfg, 1);
    pool.prewarm(1);
    server::Publications pubs(caps, lease);
    const auto snap = pubs.rebuild_from_db(pool, pg::DbClass::PublicRead);
    require(snap && snap->articles.size() == 1, "One published article is available for the comment route");

    server::InboxStreamHub inbox;
    server::ServerRuntimeContext runtime{
        .capabilities = caps, .lease = lease, .pool = pool, .publications = pubs, .inbox_hub = inbox
    };
    http::Router router;
    server::map_identity_authoring_community_admin_endpoints(router, runtime);
    http::Request req;
    req.method = http::Method::Get;
    require(http::assign_request_target(std::format("/api/binary/comment/{}", snap->articles.front().id), req),
            "Build the ordinary comment roots request");
    const auto matched = router.match(req.method, req.path, req.route_params);
    require(matched.handler != nullptr, "Resolve the comment roots handler");

    const auto backend_pid = [&] {
        auto conn = pool.acquire(pg::DbClass::PublicRead);
        (void)conn->execute("SET statement_timeout = 0");
        return conn->backend_pid();
    }();
    const auto before = (*matched.handler)(req);
    require(before.status == 200 && !before.owned_body.empty(), "The initial comment roots request succeeds");

    bool timed_out = false;
    {
        pg::PgTransaction blocker(db);
        (void)db.execute("LOCK TABLE public.comment IN ACCESS EXCLUSIVE MODE");
        try {
            (void)(*matched.handler)(req);
        } catch (const pg::PgError& e) {
            timed_out = e.sqlstate == "57014";
        }
    }
    require(timed_out, "The transaction-local statement timeout cancels the blocked read");
    {
        auto conn = pool.acquire(pg::DbClass::PublicRead);
        require(conn->backend_pid() == backend_pid && !conn->in_transaction(),
                "The aborted pipeline rolls back and returns the same backend");
        const auto timeout = conn->scalar("SHOW statement_timeout");
        require(timeout && timeout->as_str_view() == "0", "The failed read leaves the session timeout intact");
    }
    const auto after = (*matched.handler)(req);
    require(after.status == 200 && after.owned_body == before.owned_body,
            "The recovered backend serves the same comment roots response");
    lease.stop();
}

void test_pg_public_media_projection() {
    const auto cfg = fsus::test::require_pg_config();
    pg::PgConnection db(cfg);
    fsus::test::SeedOptions opts{};
    opts.num_articles = 20;
    (void)fsus::test::seed_dataset(db, opts);
    fsus::test::seed_public_media_projection(db);

    pg::InstanceLease lease(cfg);
    require(lease.start().ok, "InstanceLease::start schema verification");
    auto caps = fsus::test::make_test_capabilities(fsus::test::pg_conn_string());
    const auto scratch = std::filesystem::canonical(std::filesystem::temp_directory_path()) /
        std::format("fsus-cover-retry-{}-{}", sys::current_pid(), monotonic_ns());
    struct RemoveScratch {
        const std::filesystem::path& path;
        ~RemoveScratch() { std::error_code error; std::filesystem::remove_all(path, error); }
    } remove_scratch{scratch};
    caps.public_media_root = (scratch / "public").string();
    caps.private_media_root = (scratch / "private").string();
    std::filesystem::create_directories(caps.public_media_root);

    pg::PgPool pool(cfg, 1);
    pool.prewarm(1);
    server::Publications pubs(caps, lease);

    server::InboxStreamHub inbox;
    server::ServerRuntimeContext runtime{
        .capabilities = caps, .lease = lease, .pool = pool, .publications = pubs, .inbox_hub = inbox
    };
    (void)db.execute(
        "INSERT INTO public.article_revision_cover (article_id, revision, asset_id) "
        "SELECT article_id, revision, asset_id FROM public.article_publication_media WHERE article_id=1 AND ordinal=1");
    const auto media = db.query(
        "SELECT publication_id, revision, encode(content_hash, 'hex') "
        "FROM public.article_publication_media WHERE article_id=1 AND ordinal=1");
    require(media.row_count() == 1, "Cover retry fixture starts with a matching ledger row");
    const auto& selected = media[0];
    for (int attempt = 0; attempt < 2; ++attempt) {
        lease.run_protected_on(db, [&](pg::PgConnection& conn) {
            server::materialize_publication_media(runtime, conn, 1, selected[0].as_i64(), selected[1].as_i64());
        });
    }
    const auto cover = db.scalar("SELECT encode(content_hash, 'hex') FROM public.article_publication_cover WHERE article_id=1");
    require(cover && cover->as_str_view() == selected[2].as_str_view() &&
            std::filesystem::is_empty(caps.public_media_root),
            "A repeated cover selection keeps the same digest when no media file can be added");
    const auto snapshot = pubs.rebuild_from_db(pool, pg::DbClass::PublicRead);
    require(snapshot->articles.at(snapshot->article_index_by_id.at(1)).cover_url ==
            std::format("/public-media/1/{}/{}", selected[0].as_i64(), selected[2].as_str_view()),
            "The cover digest resolves through its exact published coordinate");

    http::Router router;
    server::map_media_and_export_endpoints(router, runtime);
    http::RequestPipelineConfig config;
    config.work_threads = 1;
    config.lease_is_current = [&] { return lease.is_current(); };
    http::HttpServer srv(router, config);
    srv.bind_and_start("127.0.0.1", 0, 1);

    auto read = [port = srv.bound_port()](std::string_view path) {
        auto client = sys::BlockingSocket::connect_tcp("127.0.0.1", port, 2000);
        const auto request = std::format("GET {} HTTP/1.1\r\nHost: localhost:{}\r\nConnection: close\r\n\r\n", path, port);
        client.write_all(as_bytes(request));
        std::string reply;
        std::array<std::uint8_t, 512> chunk{};
        while (const auto size = client.read_some(chunk)) {
            reply.append(reinterpret_cast<const char*>(chunk.data()), size);
        }
        return reply;
    };

    auto hold = pool.acquire(pg::DbClass::Background);
    for (const int art : {1, 2}) {
        const auto pub = pubs.current();
        const auto id = pub->articles.at(pub->article_index_by_id.at(art)).published_generation;
        const std::array p{pg::PgParam::i32(art), pg::PgParam::i64(id)};
        auto rows = db.query("SELECT content_hash, format, length, width, height FROM public.article_publication_media "
                             "WHERE article_id=$1 AND publication_id=$2 ORDER BY ordinal LIMIT 32", p);
        require(rows.row_count() == (art == 1 ? 2u : 0u), "Fixture has both populated and empty lists");
        wire::Writer w;
        w.i32(art).i64(id).i32(static_cast<std::int32_t>(rows.row_count()));
        for (const auto& r : rows.rows) {
            w.fixed_bytes(r[0].as_bytes()).i32(r[1].as_i16()).i32(r[2].as_i32()).i32(r[3].as_i32()).i32(r[4].as_i32());
        }
        const auto expected = wire::Aeds::encode(wire::FrameType::PublicArticleMedia, w.written());
        const auto reply = read(std::format("/api/v2/public/articles/{}/{}/media.aeds", art, id));
        const auto split = reply.find("\r\n\r\n");
        require(reply.starts_with("HTTP/1.1 200") && split != std::string::npos &&
                reply.substr(0, split).find("no-store") != std::string::npos &&
                std::string_view(reply).substr(split + 4) == std::string_view(reinterpret_cast<const char*>(expected.data()), expected.size()),
                "Live media projection returns former SQL bytes with no-store while its sole pooled connection is pinned");
        require(read(std::format("/api/v2/public/articles/{}/{}/media.aeds", art, id + 1)).starts_with("HTTP/1.1 404"),
                "Media projection still rejects publication mismatch");
    }
    const auto stats = srv.stats();
    require(stats.fast_path_inline_total == 4 && stats.worker_pool_total == 0,
            "All media projection requests completed on the reactor without occupying a worker");
    srv.stop();
    lease.stop();
}

void test_pg_hot_articles_refresh_parity() {
    const auto cfg = fsus::test::require_pg_config();
    pg::PgConnection db(cfg);
    fsus::test::SeedOptions opts{};
    opts.num_articles = 40;
    (void)fsus::test::seed_dataset(db, opts);

    pg::InstanceLease lease(cfg);
    require(lease.start().ok, "InstanceLease::start schema verification");
    auto caps = fsus::test::make_test_capabilities(fsus::test::pg_conn_string());
    pg::PgPool snapshot_pool(cfg, 1);
    snapshot_pool.prewarm(1);
    server::Publications pubs(caps, lease);
    (void)pubs.rebuild_from_db(snapshot_pool, pg::DbClass::PublicRead);

    constexpr std::int32_t first_id = 1;
    constexpr std::int32_t views = 9'000'000;
    const std::array p = {pg::PgParam::i32(first_id), pg::PgParam::i32(views)};
    (void)db.execute("UPDATE public.article_read_total SET views=$2 WHERE article_id=$1", p);

    const auto before = pubs.current();
    require(before && before->article_index_by_id.contains(first_id), "Known hot article exists in snapshot");
    auto expected = before->articles[before->article_index_by_id.at(first_id)];
    expected.views = views;
    const std::array<const contracts::PublishedArticleRecord*, 1> first_rank = {&expected};
    const auto frame = contracts::encode_article_hot_frame_ptrs(before->generation, first_rank);

    pubs.refresh_hot_articles_from_db(snapshot_pool, pg::DbClass::Background);
    const auto hot = pubs.current_hot();
    require(hot && hot->bound_snapshot.lock().get() == before.get() &&
            hot->frames_by_size.size() > 1 && hot->frames_by_size[1].raw == frame &&
            snapshot_pool.p99_lease_us(pg::DbClass::Background) > 0,
            "Hot refresh on a one-slot pool returns its lease and preserves ranking and exact bytes");

    pubs.refresh_hot_articles_from_db(snapshot_pool, pg::DbClass::Background);
    require(pubs.current_hot().get() == hot.get(), "An identical hot refresh retains the published projection");

    ++expected.views;
    (void)db.execute_args("UPDATE public.article_read_total SET views=$2 WHERE article_id=$1", first_id, expected.views);
    pubs.refresh_hot_articles_from_db(snapshot_pool, pg::DbClass::Background);
    const auto changed = pubs.current_hot();
    require(changed && changed.get() != hot.get() && changed->bound_snapshot.lock().get() == before.get() &&
            changed->frames_by_size[1].raw == contracts::encode_article_hot_frame_ptrs(before->generation, first_rank) &&
            changed->etags_by_size[1] != hot->etags_by_size[1],
            "A changed view count rebuilds the frame and ETag even when ranks stay the same");

    const auto rebuilt = pubs.rebuild_from_db(snapshot_pool, pg::DbClass::PublicRead);
    const auto rebound = pubs.current_hot();
    require(rebuilt && rebuilt.get() != before.get() && rebuilt->generation == before->generation &&
            rebound && rebound->bound_snapshot.lock().get() == rebuilt.get() &&
            rebound->frames_by_size[1].raw == changed->frames_by_size[1].raw &&
            rebound->frames_by_size[40].raw == changed->frames_by_size[40].raw &&
            rebound->etags_by_size[40] == changed->etags_by_size[40],
            "A new snapshot owns its ranking even when the generation and frame are identical");
    // Unchanged warm rebuild reuses all list, taxonomy, hot, and search projections bit-for-bit
    const auto rebuilt_same = pubs.rebuild_from_db(snapshot_pool, pg::DbClass::PublicRead);
    const auto rebound_same = pubs.current_hot();
    require(rebuilt_same && rebuilt_same->generation == rebuilt->generation &&
            rebuilt_same->preencoded_home_10.raw == rebuilt->preencoded_home_10.raw &&
            rebuilt_same->preencoded_home_20.raw == rebuilt->preencoded_home_20.raw &&
            rebuilt_same->preencoded_archive_10.raw == rebuilt->preencoded_archive_10.raw &&
            rebuilt_same->preencoded_archive_20.raw == rebuilt->preencoded_archive_20.raw &&
            rebuilt_same->preencoded_home_10_pages.size() == rebuilt->preencoded_home_10_pages.size() &&
            rebuilt_same->preencoded_archive_20_pages.size() == rebuilt->preencoded_archive_20_pages.size() &&
            !rebuilt->preencoded_home_10_pages.empty() &&
            rebuilt_same->preencoded_home_10_pages.back().raw == rebuilt->preencoded_home_10_pages.back().raw &&
            !rebuilt->preencoded_archive_20_pages.empty() &&
            rebuilt_same->preencoded_archive_20_pages.back().raw == rebuilt->preencoded_archive_20_pages.back().raw &&
            rebuilt_same->preencoded_categories_aeds == rebuilt->preencoded_categories_aeds &&
            rebuilt_same->preencoded_tags_aeds == rebuilt->preencoded_tags_aeds &&
            rebound_same && rebound_same->frames_by_size[40].raw == rebound->frames_by_size[40].raw &&
            rebound_same->etags_by_size[40] == rebound->etags_by_size[40] &&
            rebuilt_same->search_engine.local_fspk_etag() == rebuilt->search_engine.local_fspk_etag() &&
            rebuilt_same->search_engine.wide_manifest_digest() == rebuilt->search_engine.wide_manifest_digest(),
            "Unchanged warm rebuild reuses exact list, taxonomy, hot, and search projections");
    // Verify partial hot-prefix reuse + parallel tail rebuild when a mid-rank article's views change
    const std::int32_t fifth_id = rebound_same->ranked_views[4].first;
    const std::int32_t bumped_views = rebound_same->ranked_views[4].second + 1;
    (void)db.execute_args("UPDATE public.article_read_total SET views=$2 WHERE article_id=$1", fifth_id, bumped_views);
    const auto rebuilt_mid = pubs.rebuild_from_db(snapshot_pool, pg::DbClass::PublicRead);
    const auto hot_mid = pubs.current_hot();
    require(hot_mid && hot_mid->bound_snapshot.lock().get() == rebuilt_mid.get() &&
            hot_mid->frames_by_size[4].raw == rebound_same->frames_by_size[4].raw &&
            hot_mid->etags_by_size[4] == rebound_same->etags_by_size[4] &&
            hot_mid->frames_by_size[5].raw != rebound_same->frames_by_size[5].raw &&
            hot_mid->etags_by_size[5] != rebound_same->etags_by_size[5],
            "Partial hot-prefix reuse preserves slices 1..4 and updates slice 5+ cleanly");
    pubs.refresh_hot_articles_from_db(snapshot_pool, pg::DbClass::Background);
    require(pubs.current_hot().get() == hot_mid.get(), "The new snapshot retains its own identical ranking");
    lease.stop();
}

void test_pg_cold_artifact_format_parity() {
    const auto cfg = fsus::test::require_pg_config();
    pg::PgConnection db(cfg);
    fsus::test::SeedOptions opts{};
    opts.num_articles = 20;
    (void)fsus::test::seed_dataset(db, opts);
    (void)db.execute(
        "WITH extended AS ("
        "  UPDATE public.article_revision SET body = ("
        "    SELECT string_agg(format('Publication record %s reviews archive %s and chapter %s. "
        "      The published edition remains available alongside its supporting references.', n, n % 97, n % 61), "
        "      chr(10) || chr(10) ORDER BY n) FROM generate_series(1, 2600) AS series(n)"
        "  ) WHERE revision = 1 AND article_id = ("
        "    SELECT id FROM public.article ORDER BY created_at, id LIMIT 1"
        "  ) RETURNING article_id, body"
        ") UPDATE public.article a SET body = ex.body FROM extended ex WHERE a.id = ex.article_id");

    pg::InstanceLease lease(cfg);
    require(lease.start().ok, "InstanceLease::start schema verification");
    auto caps = fsus::test::make_test_capabilities(fsus::test::pg_conn_string());
    pg::PgPool snapshot_pool(cfg, 1);
    snapshot_pool.prewarm(1);
    server::Publications pubs(caps, lease);
    const auto snap1 = pubs.rebuild_from_db(snapshot_pool, pg::DbClass::PublicRead);

    const auto& src = snap1->articles.front();
    const auto warm = snap1->prewarmed_articles.at(src.id);
    server::PublicSnapshot cold;
    cold.generation = snap1->generation;
    cold.seo = snap1->seo;
    cold.base_url = snap1->base_url;
    cold.web_template_html = snap1->web_template_html;
    cold.appearance_active = snap1->appearance_active;
    cold.articles_with_published_media = snap1->articles_with_published_media;
    cold.articles.push_back(src);
    cold.articles.front().body_html.clear();
    cold.article_index_by_id.emplace(src.id, 0);
    cold.cold_article_cache = std::make_unique<server::ColdArticleCache>();

    using Format = server::ArticleArtifactFormat;
    const auto aeds = cold.resolve_article_artifact(src.id, Format::Aeds);
    require(aeds && aeds->detail_aeds == warm->detail_aeds && aeds->detail_aeds_gzip == warm->detail_aeds_gzip &&
            aeds->page_html.empty() && aeds->page_html_gzip.empty() && aeds->has_cover == warm->has_cover &&
            !cold.try_resolve_article_artifact_nonblocking(src.id, Format::Html),
            "Cold AEDS matches prewarm bytes without doing HTML work");
    const auto html = cold.resolve_article_artifact(src.id, Format::Html);
    require(html && html->page_html == warm->page_html && html->page_html_gzip == warm->page_html_gzip &&
            html->detail_aeds.empty() && html->detail_aeds_gzip.empty() &&
            cold.try_resolve_article_artifact_nonblocking(src.id, Format::Aeds) == aeds,
            "Cold HTML matches prewarm bytes without doing AEDS work or displacing the cached AEDS");

    const auto& large = snap1->articles.back();
    const auto warm_large = snap1->prewarmed_articles.at(large.id);
    cold.article_index_by_id.emplace(large.id, cold.articles.size());
    cold.articles.push_back(large);
    const auto cold_large = cold.resolve_article_artifact(large.id, Format::Aeds);
    const auto& frame = warm_large->detail_aeds;
    require(frame.size() >= 256 * 1024 && cold_large && cold_large->detail_aeds == frame,
            "Large ArticleDetail has the same raw frame on prewarm and cold paths");
    const auto level1 = zip::gzip_compress(frame, 1);
    const auto adaptive = zip::gzip_compress_adaptive(frame);
    require(adaptive.size() < level1.size(), "The large fixture exercises the smaller prewarm gzip representation");
    require(warm_large->detail_aeds_gzip == adaptive && cold_large->detail_aeds_gzip == level1 &&
            !warm_large->detail_gzip_has_views_prefix && !cold_large->detail_gzip_has_views_prefix,
            "Initial prewarm uses whole-frame adaptive gzip, and cold encoding remains level 1");
    const auto decoded = zip::gzip_decompress(warm_large->detail_aeds_gzip, frame.size());
    require(decoded && *decoded == frame, "Prewarm gzip decodes to the exact raw ArticleDetail");

    constexpr std::size_t views_offset = wire::Aeds::HeaderSize + wire::layouts::ArticleDetailHeaderSize +
                                         wire::layouts::ArticleViewsOffset;
    constexpr std::size_t prefix_size = views_offset + sizeof(std::int32_t);
    constexpr std::size_t gzip_header_size = 10;
    constexpr std::size_t stored_data_offset = gzip_header_size + 5;
    constexpr std::size_t gzip_suffix_offset = stored_data_offset + prefix_size;
    constexpr std::size_t gzip_trailer_size = 8;
    const auto set_views = [&](std::int32_t views) {
        (void)db.execute_args("UPDATE public.article_read_total SET views=$2 WHERE article_id=$1", large.id, views);
    };
    const auto check_view_member = [&](const server::PublicSnapshot& snapshot, std::int32_t views) {
        const auto& row = snapshot.articles.at(snapshot.article_index_by_id.at(large.id));
        const auto artifact = snapshot.prewarmed_articles.at(large.id);
        const auto raw = std::span(artifact->detail_aeds);
        const auto gzip = std::span(artifact->detail_aeds_gzip);
        require(row.views == views && snapshot.generation == snap1->generation &&
                artifact->detail_aeds == contracts::encode_article_detail_frame(snapshot.generation, row) &&
                read_i32_le(raw.data() + views_offset) == views &&
                std::ranges::equal(raw.subspan(prefix_size), std::span(frame).subspan(prefix_size)),
                "A view-only refresh changes the framed view count and preserves the raw suffix");
        require(artifact->detail_gzip_has_views_prefix && gzip.size() > gzip_suffix_offset + gzip_trailer_size &&
                (gzip[gzip_header_size] & 7u) == 0 &&
                read_u16_le(gzip.data() + gzip_header_size + 1) == prefix_size &&
                read_u16_le(gzip.data() + gzip_header_size + 3) == (0xffffu ^ prefix_size) &&
                std::ranges::equal(gzip.subspan(stored_data_offset, prefix_size), raw.first(prefix_size)),
                "A view-only refresh stores the exact framed prefix in a nonfinal DEFLATE block");
        require(read_u32_le(gzip.data() + gzip.size() - 8) == zip::crc32(raw) &&
                read_u32_le(gzip.data() + gzip.size() - 4) == raw.size(),
                "The gzip trailer contains the CRC32 and ISIZE of the exact frame");
        const auto inflated = zip::gzip_decompress(gzip, raw.size());
        require(inflated && std::ranges::equal(*inflated, raw), "The prefixed gzip decodes to the exact frame");
        require(artifact->page_html == warm_large->page_html && artifact->page_html_gzip == warm_large->page_html_gzip,
                "Changing views preserves the raw and compressed prewarmed HTML");
        return artifact;
    };

    set_views(large.views + 1);
    const auto first_snapshot = pubs.rebuild_from_db(snapshot_pool, pg::DbClass::PublicRead);
    const auto first = check_view_member(*first_snapshot, large.views + 1);
    require(first != warm_large, "The first prefixed gzip uses a new immutable artifact");
    const auto first_raw = first->detail_aeds;
    const auto first_gzip = first->detail_aeds_gzip;

    set_views(large.views + 257);
    const auto second_snapshot = pubs.rebuild_from_db(snapshot_pool, pg::DbClass::PublicRead);
    const auto second = check_view_member(*second_snapshot, large.views + 257);
    const auto first_suffix = std::span(first_gzip).subspan(gzip_suffix_offset,
        first_gzip.size() - gzip_suffix_offset - gzip_trailer_size);
    const auto second_gzip = std::span(second->detail_aeds_gzip);
    require(second != first && second_gzip.size() == first_gzip.size() &&
            std::ranges::equal(second_gzip.subspan(gzip_suffix_offset, first_suffix.size()), first_suffix) &&
            std::ranges::equal(second_gzip.last(4), std::span(first_gzip).last(4)),
            "The next view change keeps the compressed suffix and ISIZE byte for byte");

    const auto unchanged = pubs.rebuild_from_db(snapshot_pool, pg::DbClass::PublicRead);
    require(unchanged->prewarmed_articles.at(large.id) == second,
            "An unchanged rebuild reuses the prefixed artifact owner");

    server::PublicSnapshot current_cold;
    current_cold.generation = second_snapshot->generation;
    current_cold.article_index_by_id.emplace(large.id, 0);
    current_cold.articles.push_back(second_snapshot->articles.at(second_snapshot->article_index_by_id.at(large.id)));
    const auto cold_after_views = current_cold.resolve_article_artifact(large.id, Format::Aeds);
    require(cold_after_views && !cold_after_views->detail_gzip_has_views_prefix &&
            cold_after_views->detail_aeds == second->detail_aeds &&
            cold_after_views->detail_aeds_gzip == zip::gzip_compress(second->detail_aeds, 1),
            "A cold request after both view changes still uses the ordinary level-1 gzip member");

    set_views(large.views + 258);
    republish_snapshot_fixture_article(db, large.id);
    const auto republished = pubs.rebuild_from_db(snapshot_pool, pg::DbClass::PublicRead);
    const auto& new_row = republished->articles.at(republished->article_index_by_id.at(large.id));
    const auto fresh = republished->prewarmed_articles.at(large.id);
    require(republished->generation != unchanged->generation && new_row.revision != large.revision &&
            new_row.published_generation != large.published_generation && new_row.views == large.views + 258 &&
            fresh != second && !fresh->detail_gzip_has_views_prefix &&
            fresh->detail_aeds == contracts::encode_article_detail_frame(republished->generation, new_row) &&
            fresh->detail_aeds_gzip == zip::gzip_compress_adaptive(fresh->detail_aeds) &&
            fresh->page_html != second->page_html,
            "Republishing with a view change invalidates the prior coordinates and rebuilds ordinary artifacts");
    require(first->detail_aeds == first_raw && first->detail_aeds_gzip == first_gzip &&
            warm_large->detail_aeds == cold_large->detail_aeds && warm_large->detail_aeds_gzip == adaptive,
            "Snapshots still holding the old artifacts observe their original immutable bytes");
    lease.stop();
}

void test_pg_cold_html_reuse() {
    using Class = pg::DbClass;
    using Format = server::ArticleArtifactFormat;
    constexpr std::int32_t covered_id = 1, edited_id = 2, retracted_id = 3, retained_id = 4;
    constexpr std::int32_t unchanged_id = 5, rights_id = 6, tagged_id = 7;
    const auto cfg = fsus::test::require_pg_config();
    pg::PgConnection db(cfg);
    fsus::test::SeedOptions opts{};
    opts.num_articles = static_cast<int>(server::PublicSnapshot::kArticlePrewarmLimit) + 8;
    opts.long_bodies = true;
    (void)fsus::test::seed_dataset(db, opts);

    pg::InstanceLease lease(cfg);
    require(lease.start().ok, "InstanceLease::start schema verification");
    auto caps = fsus::test::make_test_capabilities(fsus::test::pg_conn_string());
    pg::PgPool pool(cfg, 1);
    pool.prewarm(1);
    server::Publications pubs(caps, lease);
    const auto initial = pubs.rebuild_from_db(pool, Class::PublicRead);
    server::InboxStreamHub inbox;
    server::ServerRuntimeContext runtime{
        .capabilities = caps, .lease = lease, .pool = pool, .publications = pubs, .inbox_hub = inbox
    };
    http::Router router;
    server::map_public_and_media_endpoints(router, runtime);
    http::RequestPipelineConfig config;
    config.lease_is_current = [&] { return lease.is_current(); };
    http::HttpServer server(router, config);
    const auto read_on_reactor = [&](std::string_view path) {
        http::Request request;
        request.on_reactor_thread = true;
        require(http::assign_request_target(path, request), "Valid article request target");
        return server.dispatch_through_pipeline(request);
    };
    const auto read_html = [&](std::int32_t id) { return read_on_reactor(std::format("/article/{}", id)); };
    const auto read_aeds = [&](std::int32_t id) {
        return read_on_reactor(std::format("/api/binary/article/{}.aeds", id));
    };
    for (auto id : {covered_id, edited_id, retracted_id, retained_id}) {
        require(!initial->prewarmed_articles.contains(id) && initial->resolve_article_artifact(id, Format::Html),
                "Warm each fixture article through the ordinary cold HTML path");
    }
    for (auto id : {covered_id, edited_id, retracted_id, retained_id, unchanged_id, rights_id, tagged_id}) {
        require(!initial->prewarmed_articles.contains(id) && initial->resolve_article_artifact(id, Format::Aeds),
                "Warm each fixture article through the ordinary cold AEDS path");
    }
    const auto retained = initial->try_resolve_article_artifact_nonblocking(retained_id, Format::Html);
    const auto initial_edited = initial->try_resolve_article_artifact_nonblocking(edited_id, Format::Html);
    const auto initial_aeds = initial->try_resolve_article_artifact_nonblocking(retained_id, Format::Aeds);
    const auto unchanged_aeds = initial->try_resolve_article_artifact_nonblocking(unchanged_id, Format::Aeds);
    require(retained && initial_edited && initial_aeds && unchanged_aeds && !unchanged_aeds->detail_aeds_gzip.empty(),
            "The old raw and gzip cold artifacts are ready to compare");

    republish_snapshot_fixture_article(db, initial->articles.front().id);
    (void)db.execute_args("UPDATE public.article_read_total SET views=views+1 WHERE article_id=$1", retained_id);
    const auto after_publish = pubs.rebuild_from_db(pool, Class::PublicRead);
    require(after_publish->generation != initial->generation &&
            after_publish->try_resolve_article_artifact_nonblocking(retained_id, Format::Html) == retained &&
            !after_publish->try_resolve_article_artifact_nonblocking(retained_id, Format::Aeds),
            "An unrelated publication carries ordinary cold HTML through a view count change and leaves AEDS cold");
    const auto inline_html = read_html(retained_id);
    require(inline_html.status == 200 && inline_html.worker_lane == http::WorkerLane::None &&
            std::ranges::equal(fsus::test::resp_body_span(inline_html), retained->page_html),
            "The first HTML request after publication returns the shared page directly on the reactor");
    const auto inline_aeds = read_aeds(unchanged_id);
    require(inline_aeds.status == 200 && inline_aeds.worker_lane == http::WorkerLane::None &&
            inline_aeds.header(wire::headers::SearchIndexGeneration).value_or("") == after_publish->generation_header &&
            std::ranges::equal(fsus::test::resp_body_span(inline_aeds), unchanged_aeds->detail_aeds) &&
            after_publish->try_resolve_article_artifact_nonblocking(unchanged_id, Format::Aeds) == unchanged_aeds,
            "Unchanged cold AEDS is inline with the new snapshot generation header");
    require(read_aeds(retained_id).worker_lane == http::WorkerLane::ColdArticle,
            "A view count change keeps the binary detail on the cold path");
    const auto fresh_aeds = after_publish->resolve_article_artifact(retained_id, Format::Aeds);
    require(fresh_aeds && fresh_aeds->detail_aeds != initial_aeds->detail_aeds,
            "The binary detail renders with the new view count");
    {
        server::Publications reference(caps, lease);
        const auto rebuilt = reference.rebuild_from_db(pool, Class::PublicRead);
        const auto expected = rebuilt->resolve_article_artifact(retained_id, Format::Html);
        require(expected && retained->page_html == expected->page_html &&
                retained->page_html_gzip == expected->page_html_gzip,
                "Reused raw and gzip HTML match an independent render from the current database state");
        const auto stable_reference = rebuilt->resolve_article_artifact(unchanged_id, Format::Aeds);
        const auto updated_reference = rebuilt->resolve_article_artifact(retained_id, Format::Aeds);
        require(stable_reference && updated_reference &&
                unchanged_aeds->detail_aeds == stable_reference->detail_aeds &&
                unchanged_aeds->detail_aeds_gzip == stable_reference->detail_aeds_gzip &&
                fresh_aeds->detail_aeds == updated_reference->detail_aeds &&
                fresh_aeds->detail_aeds_gzip == updated_reference->detail_aeds_gzip,
                "Reused and view-updated raw and gzip AEDS match independent current renders");
    }

    republish_snapshot_fixture_article(db, edited_id);
    (void)db.execute_args("DELETE FROM public.article_publication WHERE article_id=$1", retracted_id);
    fsus::test::seed_public_media_projection(db);
    const auto& tagged = initial->articles.at(initial->article_index_by_id.at(tagged_id));
    require(!tagged.tags.empty(), "The tag-only fixture has a published tag to rename");
    (void)db.execute_args("UPDATE public.tag SET name='Cold snapshot fixture tag' WHERE id=$1", tagged.tags.back().id);
    (void)db.execute_args("UPDATE public.article_revision_rights SET max_excerpt_chars=17 WHERE article_id=$1 AND revision=1",
                          rights_id);
    const auto changed = pubs.rebuild_from_db(pool, Class::PublicRead);
    require(!changed->try_resolve_article_artifact_nonblocking(edited_id, Format::Html) &&
            !changed->try_resolve_article_artifact_nonblocking(covered_id, Format::Html) &&
            !changed->resolve_article_artifact(retracted_id, Format::Html) &&
            changed->try_resolve_article_artifact_nonblocking(retained_id, Format::Html) == retained,
            "An edit, new published media, and a retraction prevent reuse of the affected HTML");
    require(read_html(edited_id).worker_lane == http::WorkerLane::ColdArticle &&
            read_html(covered_id).worker_lane == http::WorkerLane::ColdArticle && read_html(retracted_id).status == 404,
            "The reactor defers changed pages and rejects the retracted article");
    const auto covered = changed->resolve_article_artifact(covered_id, Format::Html);
    require(covered && covered->has_cover,
            "Fresh ordinary HTML carries the current media marker");
    const auto edited = changed->resolve_article_artifact(edited_id, Format::Html);
    require(edited && edited->page_html != initial_edited->page_html,
            "The edited article has a freshly rendered page");
    require(read_aeds(retracted_id).status == 404, "The retracted article also disappears from the AEDS route");
    for (auto id : {edited_id, rights_id, tagged_id}) {
        require(read_aeds(id).worker_lane == http::WorkerLane::ColdArticle,
                "Edits, rights changes, and renamed tags invalidate the affected cold AEDS");
        const auto current = changed->resolve_article_artifact(id, Format::Aeds);
        const auto old = initial->try_resolve_article_artifact_nonblocking(id, Format::Aeds);
        const auto& row = changed->articles.at(changed->article_index_by_id.at(id));
        require(current && old && current->detail_aeds != old->detail_aeds &&
                current->detail_aeds == contracts::encode_article_detail_frame(changed->generation, row),
                "Regenerated affected AEDS matches the current record");
    }
    require(read_aeds(covered_id).worker_lane == http::WorkerLane::ColdArticle,
            "Adding gallery media invalidates a cached media response marker");
    const auto with_gallery = changed->resolve_article_artifact(covered_id, Format::Aeds);
    const auto before_media = initial->try_resolve_article_artifact_nonblocking(covered_id, Format::Aeds);
    require(with_gallery && before_media && with_gallery->detail_aeds == before_media->detail_aeds &&
            read_aeds(covered_id).header(wire::headers::PublicArticleMediaPresent).value_or("") == "1",
            "The new media marker is returned even when the detail payload itself remains identical");

    (void)db.execute_args(
        "INSERT INTO public.article_publication_cover (article_id, publication_id, content_hash) "
        "SELECT article_id, publication_id, content_hash FROM public.article_publication_media "
        "WHERE article_id=$1 AND ordinal=1", covered_id);
    (void)db.execute_args("UPDATE public.site_config_override SET revision=1, seo_json=$1, compliance_json='{}' "
                          "WHERE singleton",
                          R"({"author":"Cold HTML fixture author"})");
    const auto changed_shell = pubs.rebuild_from_db(pool, Class::PublicRead);
    require(!changed_shell->try_resolve_article_artifact_nonblocking(retained_id, Format::Html),
            "A shell SEO change invalidates otherwise reusable ordinary HTML");
    const auto updated_shell = changed_shell->resolve_article_artifact(retained_id, Format::Html);
    require(updated_shell && updated_shell->page_html != retained->page_html,
            "Fresh ordinary HTML carries the current shell SEO");
    const auto shell_aeds = read_aeds(unchanged_id);
    require(changed_shell->try_resolve_article_artifact_nonblocking(unchanged_id, Format::Aeds) == unchanged_aeds &&
            shell_aeds.header(wire::headers::SearchIndexGeneration).value_or("") == changed_shell->generation_header,
            "A shell change carries unchanged AEDS with the latest generation header");
    require(read_aeds(covered_id).worker_lane == http::WorkerLane::ColdArticle,
            "Changing the cover URL invalidates AEDS even when published media was already present");
    const auto with_cover = changed_shell->resolve_article_artifact(covered_id, Format::Aeds);
    require(with_cover && with_cover->detail_aeds != with_gallery->detail_aeds,
            "Regenerated detail carries the new cover URL");
    lease.stop();
}

void test_pg_prewarm_parallel_parity() {
    const auto cfg = fsus::test::require_pg_config();
    pg::PgConnection db(cfg);
    fsus::test::SeedOptions opts{};
    opts.num_articles = 240;
    (void)fsus::test::seed_dataset(db, opts);

    pg::InstanceLease lease(cfg);
    require(lease.start().ok, "InstanceLease::start schema verification");
    auto caps = fsus::test::make_test_capabilities(fsus::test::pg_conn_string());
    pg::PgPool snapshot_pool(cfg, 1);
    snapshot_pool.prewarm(1);
    server::Publications ref_pubs(caps, lease);
    const auto reference = ref_pubs.rebuild_from_db(snapshot_pool, pg::DbClass::PublicRead);

    for (const std::size_t workers : {1uz, 4uz}) {
        caps.snapshot_prewarm_workers = workers;
        server::Publications candidate(caps, lease);
        const auto result = candidate.rebuild_from_db(snapshot_pool, pg::DbClass::PublicRead);
        require(result && result->articles.size() == static_cast<std::size_t>(opts.num_articles) &&
                result->prewarmed_articles.size() == std::min<std::size_t>(opts.num_articles, server::PublicSnapshot::kArticlePrewarmLimit),
                "Both worker modes must build the full expected prewarm set");
        require(reference->generation == result->generation, "Prewarm snapshot generation parity");
        for (const auto& [id, expected] : reference->prewarmed_articles) {
            const auto actual = result->prewarmed_articles.find(id);
            require(actual != result->prewarmed_articles.end() && expected && actual->second &&
                    expected->has_cover == actual->second->has_cover &&
                    expected->fingerprint == actual->second->fingerprint &&
                    expected->detail_aeds == actual->second->detail_aeds &&
                    expected->detail_aeds_gzip == actual->second->detail_aeds_gzip &&
                    expected->page_html == actual->second->page_html &&
                    expected->page_html_gzip == actual->second->page_html_gzip,
                    "Serial and parallel prewarm artifacts must be byte-identical");
        }
    }
    lease.stop();
}

void check_single_article_manifest() {
    using Hint = server::Publications::RefreshHint;
    using Change = server::Publications::ArticleMutation;
    const auto cfg = fsus::test::require_pg_config();
    pg::PgConnection db(cfg);
    (void)fsus::test::seed_dataset(db, {.num_articles = 36});
    pg::InstanceLease lease(cfg);
    require(lease.start().ok, "Acquire manifest test lease");
    auto caps = fsus::test::make_test_capabilities(fsus::test::pg_conn_string());
    pg::PgPool pool(cfg, 1);
    server::Publications pubs(caps, lease);
    const auto original = pubs.rebuild_from_db(pool, pg::DbClass::PublicRead);
    server::Publications full(caps, lease);
    (void)full.rebuild_from_db(pool, pg::DbClass::PublicRead);
    const auto compare = [&](const auto& next) {
        const auto full_manifest = full.rebuild_from_db(pool, pg::DbClass::PublicRead, Hint::DirtyMutation);
        require(full_manifest->preencoded_search_index_pages == next->preencoded_search_index_pages,
                "Full manifest produces identical serialized search pages");
        server::Publications reference(caps, lease);
        const auto cold = reference.rebuild_from_db(pool, pg::DbClass::PublicRead);
        require(cold->generation == next->generation && cold->max_publication_id == next->max_publication_id,
                "Sparse and cold generation and publication watermark agree");
        require(cold->popular_article_order == next->popular_article_order, "Cold popularity order agrees");
        // The existing incremental search engine retains analyzed documents on
        // view-only drift. Always compare its pages against a full warm manifest
        // above, and against a cold build for isolated single-article changes.
        if (next->manifest_rows_read <= 1) {
            require(cold->preencoded_search_index_pages == next->preencoded_search_index_pages,
                    "Cold and sparse search pages agree");
        }
        require(cold->preencoded_rss.raw == next->preencoded_rss.raw, "Cold RSS agrees");
        require(*cold->preencoded_neighbor_aeds == *next->preencoded_neighbor_aeds, "Cold neighbor frames agree");
        require(std::ranges::equal(next->articles, cold->articles, [](const auto& a, const auto& b) {
            return a.id == b.id && a.revision == b.revision && a.published_generation == b.published_generation &&
                a.publication_no == b.publication_no && a.created_at_ms == b.created_at_ms &&
                a.updated_at_ms == b.updated_at_ms && a.published_at_ms == b.published_at_ms &&
                a.views == b.views && a.category_id == b.category_id && a.title() == b.title() &&
                a.body_markdown() == b.body_markdown() && a.summary() == b.summary();
        }), "Every sparse row matches the cold manifest in database order");
    };
    const auto change = [&](std::string_view sql) {
        const auto row = db.scalar(sql);
        require(row && row->as_i64() > 0, "Read the full transaction ID of a committed change");
        return row->as_i64();
    };
    auto withdraw = [&] {
        const auto xid = change("DELETE FROM public.article_publication WHERE article_id=7 "
                                "RETURNING pg_catalog.pg_current_xact_id()::text");
        return pubs.refresh_coalesced(pool, Hint::DirtyMutation, Change{7, xid});
    };
    auto insert = [&] {
        const auto xid = change(
            "INSERT INTO public.article_publication (article_id, publication_id, revision, published_at) "
            "SELECT 7,MAX(publication_id)+1,1,now() FROM public.article_publication "
            "RETURNING pg_catalog.pg_current_xact_id()::text");
        return pubs.refresh_coalesced(pool, Hint::MonotonicPublish, Change{7, xid});
    };
    bool sparse_pair = false;
    for (int attempt = 0; attempt < 4 && !sparse_pair; ++attempt) {
        const auto removed = withdraw();
        compare(removed);
        require(!removed->article_index_by_id.contains(7) && original->article_index_by_id.contains(7),
                "Withdrawal cannot invalidate a retained generation");
        const auto added = insert();
        compare(added);
        sparse_pair = removed->manifest_rows_read == 0 && added->manifest_rows_read == 1;
    }
    require(sparse_pair, "One isolated withdrawal and insertion read zero and one manifest rows");
    const auto edited = pubs.refresh_coalesced(
        pool, Hint::MonotonicPublish, Change{9, republish_snapshot_fixture_article(db, 9)});
    compare(edited);
    require(edited->body_rows_read == 1 && edited->articles.front().revision_text == original->articles.front().revision_text,
            "A single edit keeps every unaffected text owner");
    const auto xid = republish_snapshot_fixture_article(db, 9);
    pg::PgConnection other(cfg);
    (void)other.execute("UPDATE public.article_read_total SET views=54321 WHERE article_id=6");
    const auto drift = pubs.refresh_coalesced(pool, Hint::MonotonicPublish, Change{9, xid});
    require(drift->manifest_rows_read >= drift->articles.size() &&
            drift->articles[drift->article_index_by_id.at(6)].views == 54321,
            "A second writer after the receipt forces reconciliation");
    compare(drift);
    {
        pg::PgTransaction pending(other);
        (void)other.execute("UPDATE public.article_read_total SET views=12345 WHERE article_id=6");
        const auto concurrent = pubs.refresh_coalesced(
            pool, Hint::MonotonicPublish, Change{9, republish_snapshot_fixture_article(db, 9)});
        require(concurrent->manifest_rows_read >= concurrent->articles.size() &&
                concurrent->articles[concurrent->article_index_by_id.at(6)].views == 54321,
                "An earlier transaction in progress cannot leak uncommitted views");
        compare(concurrent);
        pending.commit();
        const auto committed = pubs.refresh_coalesced(
            pool, Hint::MonotonicPublish, Change{9, republish_snapshot_fixture_article(db, 9)});
        require(committed->articles[committed->article_index_by_id.at(6)].views == 12345,
                "A previously outstanding writer must be reconciled after commit");
        compare(committed);
    }
    (void)withdraw();
    (void)other.execute("UPDATE public.article SET created_at=(SELECT created_at FROM public.article WHERE id=8) "
                        "+ interval '1 microsecond' WHERE id=7");
    (void)pubs.refresh_coalesced(pool);
    const auto tied = insert();
    require(tied->manifest_rows_read >= tied->articles.size(), "Microsecond ties use PostgreSQL ordering");
    compare(tied);
    const auto final_xid = republish_snapshot_fixture_article(db, 9);
    lease.stop();
    bool rejected = false;
    try {
        (void)pubs.refresh_coalesced(pool, Hint::MonotonicPublish, Change{9, final_xid});
    } catch (const PublicUnavailableError&) {
        rejected = true;
    }
    require(rejected && pubs.current() == tied, "A failed lease cannot publish a sparse candidate");
}

void test_pg_snapshot_incremental_read_and_taxonomy() {
    check_single_article_manifest();
    run_snapshot_incremental_read_suite(120, false, true);
}

void test_pg_sitemap_page_boundary() {
    const auto cfg = fsus::test::require_pg_config();
    pg::PgConnection db(cfg);
    fsus::test::SeedOptions opts{.num_admins = 1, .num_users = 0, .num_cats = 1, .num_tags = 3, .num_articles = 1};
    (void)fsus::test::seed_dataset(db, opts);
    pg::InstanceLease lease(cfg);
    require(lease.start().ok, "Acquire snapshot test lease");
    auto caps = fsus::test::make_test_capabilities(fsus::test::pg_conn_string());
    pg::PgPool pool(cfg, 1);
    server::Publications pubs(caps, lease);
    server::InboxStreamHub inbox;
    server::ServerRuntimeContext runtime{
        .capabilities = caps, .lease = lease, .pool = pool, .publications = pubs, .inbox_hub = inbox
    };
    http::Router router;
    server::map_public_and_media_endpoints(router, runtime);
    http::RequestPipelineConfig config;
    config.lease_is_current = [&] { return lease.is_current(); };
    http::HttpServer server(router, config);
    const auto check_route = [&](const auto& snapshot, std::string_view target,
                                 std::span<const std::uint8_t> expected, bool gzip, bool english = false) {
        http::Request request;
        require(http::assign_request_target(target, request), "Valid snapshot projection request target");
        if (gzip) request.headers.emplace_back("Accept-Encoding", "gzip");
        if (english) http::parse_cookies("fsus_locale=en", request.cookies);
        const auto response = server.dispatch_through_pipeline(request);
        const auto body = fsus::test::resp_body_span(response);
        require(response.status == 200 && response.lifetime_guard.get() == snapshot.get() &&
                body.data() == expected.data() && body.size() == expected.size() &&
                (fsus::test::resp_header(response, "Content-Encoding") == "gzip") == gzip,
                "Response borrows exact raw or gzip bytes through its snapshot guard");
    };

    const auto xml = [](const server::PrecompressedBlob& blob) {
        return std::string_view(reinterpret_cast<const char*>(blob.raw.data()), blob.raw.size());
    };
    const auto count = [](std::string_view doc, std::string_view element) {
        return std::ranges::distance(std::views::split(doc, element)) - 1;
    };
    auto extend = [&](int first_tag, int last_tag) {
        (void)db.execute_args("INSERT INTO public.tag (id, name) SELECT i, i::text "
                              "FROM generate_series($1::int, $2::int) AS i", first_tag, last_tag);
        return pubs.rebuild_from_db(pool, pg::DbClass::PublicRead);
    };

    const auto rebuild_at = [&](std::string_view published, std::string_view updated) {
        (void)db.execute_args("UPDATE public.article_publication SET published_at = $1::timestamptz", published);
        (void)db.execute_args("UPDATE public.article SET updated_at = $1::timestamptz", updated);
        return pubs.rebuild_from_db(pool, pg::DbClass::PublicRead);
    };
    constexpr std::string_view pre_epoch_publication = "1969-12-31 23:59:59.999+00";
    constexpr std::string_view midnight = "1970-01-02 02:00:00+02";
    const auto no_lastmod = rebuild_at(pre_epoch_publication, "1970-01-01 00:00:00+00");
    const auto epoch_day = rebuild_at(pre_epoch_publication, "1970-01-01 00:00:00.001+00");
    const auto same_day = rebuild_at(pre_epoch_publication, "1970-01-01 23:59:59.999+00");
    const auto next_day = rebuild_at(pre_epoch_publication, midnight);
    const auto expected_xml = [&](std::string_view article_day, std::string_view latest_day) {
        std::string result(xml(no_lastmod->sitemap->root));
        const auto add_date = [&](std::string_view path, std::string_view day) {
            const auto end_loc = std::format("<loc>{}{}</loc>", no_lastmod->base_url, path);
            const auto pos = result.find(end_loc);
            require(pos != std::string::npos, "Sitemap fixture contains URL for lastmod");
            result.insert(pos + end_loc.size(), std::format("<lastmod>{}</lastmod>", day));
        };
        add_date(std::format("/article/{}", no_lastmod->articles.front().id), article_day);
        if (!latest_day.empty()) {
            add_date("/", latest_day);
            add_date("/archive", latest_day);
            for (const auto& category : no_lastmod->categories) add_date(std::format("/category/{}", category.id), latest_day);
            for (const auto& tag : no_lastmod->tags) add_date(std::format("/tag/{}", tag.id), latest_day);
        }
        return result;
    };
    require(!xml(no_lastmod->sitemap->root).contains("<lastmod>") && epoch_day->sitemap != no_lastmod->sitemap &&
            xml(epoch_day->sitemap->root) == expected_xml("1970-01-01", {}),
            "A positive timestamp on the epoch day adds the article lastmod");
    const auto static_routes = std::format("<url><loc>{0}/about</loc></url>"
                                           "<url><loc>{0}/privacy</loc></url>"
                                           "<url><loc>{0}/guidelines</loc></url>"
                                           "<url><loc>{0}/copyright</loc></url>", no_lastmod->base_url);
    require(xml(no_lastmod->sitemap->root).contains(static_routes),
            "Sitemap renders the fixed site pages in their declared order");
    require(same_day->sitemap == epoch_day->sitemap && next_day->sitemap != same_day->sitemap &&
            xml(next_day->sitemap->root) == expected_xml("1970-01-02", {}),
            "Sitemap shares its backing until the article lastmod crosses midnight UTC");
    const auto latest_day = rebuild_at(midnight, midnight);
    require(latest_day->sitemap != next_day->sitemap &&
            xml(latest_day->sitemap->root) == expected_xml("1970-01-02", "1970-01-02"),
            "The latest publication date also drives the root, archive and taxonomy dates");
    check_route(latest_day, "/sitemap.xml", latest_day->sitemap->root.raw, false);
    require(latest_day->site_pages && latest_day->site_pages == no_lastmod->site_pages,
            "Article-only refreshes share the site-page projection");
    check_route(latest_day, "/about", latest_day->site_pages->html_by_slug.at("about").raw, false);
    check_route(latest_day, "/about", latest_day->site_pages->en_html_by_slug.at("about").raw, false, true);

    {
        const auto site_pages = std::filesystem::temp_directory_path() /
            std::format("fsus-sitemap-static-pages-{}", monotonic_ns());
        require(std::filesystem::create_directory(site_pages), "Create isolated site-page directory");
        struct DirCleanup {
            std::filesystem::path path;
            ~DirCleanup() { std::error_code error; std::filesystem::remove_all(path, error); }
        } cleanup{site_pages};
        const auto write_invalid = [&](std::string_view filename) {
            std::ofstream file(site_pages / filename, std::ios::binary);
            file.put('\0');
            file.close();
            require(file.good(), "Write local site-page fixture with an invalid Markdown byte");
        };
        auto file_caps = caps;
        file_caps.site_pages_dir = site_pages.string();
        server::Publications file_publications(file_caps, lease);
        write_invalid("privacy.md");
        const auto absent_privacy = file_publications.rebuild_from_db(pool, pg::DbClass::PublicRead);
        const auto reused = file_publications.rebuild_from_db(pool, pg::DbClass::PublicRead);
        require(!xml(absent_privacy->sitemap->root).contains("/privacy</loc>") &&
                xml(absent_privacy->sitemap->root).contains("/about</loc>") && reused->sitemap == absent_privacy->sitemap &&
                reused->site_pages == absent_privacy->site_pages &&
                reused->site_pages->configured_by_slug.at("privacy") &&
                !reused->site_pages->aeds_by_slug.contains(std::string_view("privacy")),
                "Sitemap omits a local page with no frame and reuses the unchanged projection");
        require(std::filesystem::remove(site_pages / "privacy.md"), "Remove invalid privacy page fixture");
        write_invalid("about.md");
        const auto absent_about = file_publications.rebuild_from_db(pool, pg::DbClass::PublicRead);
        require(!xml(absent_about->sitemap->root).contains("/about</loc>") &&
                xml(absent_about->sitemap->root).contains("/privacy</loc>") && absent_about->sitemap != reused->sitemap &&
                absent_about->site_pages != reused->site_pages &&
                count(xml(absent_about->sitemap->root), "<url>") == count(xml(reused->sitemap->root), "<url>"),
                "Same-size changes to the fixed sitemap URLs replace the projection");
    }

    (void)db.execute("UPDATE public.site_page_content SET revision=1, "
                     "markdown=repeat('Published site-page content. ', 80) WHERE slug='about'");
    const auto configured_about = pubs.rebuild_from_db(pool, pg::DbClass::PublicRead);
    const auto& about_frame = configured_about->site_pages->aeds_by_slug.at("about");
    require(configured_about->site_pages != latest_day->site_pages && !about_frame.gzip.empty(),
            "A configured site page creates a new immutable raw and gzip projection");
    check_route(configured_about, "/api/binary/system/page/about", about_frame.gzip, true);

    (void)db.execute("UPDATE public.site_page_content SET markdown=markdown || 'Updated text.' WHERE slug='about'");
    const auto edited_about = pubs.rebuild_from_db(pool, pg::DbClass::PublicRead);
    (void)db.execute("UPDATE public.site_page_content SET revision=0, markdown=NULL WHERE slug='about'");
    const auto& edited_frame = edited_about->site_pages->aeds_by_slug.at("about");
    require(edited_about->generation == configured_about->generation &&
            edited_about->site_pages != configured_about->site_pages && edited_frame.raw != about_frame.raw,
            "A site-page body change invalidates the projection at the same revision");
    check_route(edited_about, "/api/binary/system/page/about", edited_frame.raw, false);

    // Six site routes, one article and one category precede all tags.
    constexpr std::string_view late = "1970-01-02 23:59:59.999+00";
    constexpr std::string_view following_day = "1970-01-03 00:00:00+00";
    const auto single = extend(4, 44'992);
    const auto root = xml(single->sitemap->root);
    require(single->sitemap->pages.empty() && root.contains("<urlset ") &&
            count(root, "<url>") == 45'000 && root.contains("/tag/44992</loc>"),
            "Exactly 45,000 URLs fit in the root sitemap");
    for (const auto [first_tag, last_tag] : {std::pair{44'993, 44'993}, std::pair{44'994, 89'992}}) {
        const auto split = extend(first_tag, last_tag);
        const auto& pages = split->sitemap->pages;
        const auto index = xml(split->sitemap->root);
        const auto links = std::format("<sitemap><loc>{0}/sitemap/1.xml</loc></sitemap>"
                                       "<sitemap><loc>{0}/sitemap/2.xml</loc></sitemap>", split->base_url);
        require(pages.size() == 2 && index.contains("<sitemapindex ") && count(index, "<sitemap>") == 2 &&
                index.contains(links) && xml(*pages[0]) == root,
                "The index links both pages and the first page retains its original bytes");
        const auto last = xml(*pages[1]);
        require(last.contains("<urlset ") && count(last, "<url>") == last_tag - 44'992 &&
                last.contains("/tag/44993</loc>") && last.contains(std::format("/tag/{}</loc>", last_tag)),
                "The second page contains the remaining URLs at both the first overflow and an exact multiple");
        if (first_tag == last_tag) {
            const auto warm = rebuild_at(late, late);
            require(warm->sitemap == split->sitemap && !pages.front()->gzip.empty(),
                    "A same-day refresh shares the index and numbered pages, including gzip");

            check_route(warm, "/sitemap.xml", warm->sitemap->root.raw, false);
            check_route(warm, "/sitemap/1.xml", pages.front()->raw, false);
            check_route(warm, "/sitemap/1.xml", pages.front()->gzip, true);
        }
    }
    auto previous = pubs.current();
    const auto article_id = previous->articles.front().id;
    {
        const auto daily_edit = rebuild_at(late, following_day);
        const auto& before = previous->sitemap->pages;
        const auto& after = daily_edit->sitemap->pages;
        const auto article_loc = std::format("/article/{}</loc><lastmod>", article_id);
        std::string expected(xml(*before[0]));
        const auto lastmod = expected.find(article_loc);
        require(lastmod != std::string::npos, "The published article occurs on the first sitemap page");
        expected.replace(lastmod + article_loc.size(), 10, "1970-01-03");
        require(after.size() == 2 && before[0] != after[0] && before[1] == after[1] &&
                xml(*after[0]) == expected && xml(daily_edit->sitemap->root) == xml(previous->sitemap->root),
                "An edited article replaces just its numbered page when the latest publication date is unchanged");
        check_route(daily_edit, "/sitemap/2.xml", after[1]->gzip, true);
        previous = daily_edit;
    }
    {
        const auto latest_edit = rebuild_at(following_day, following_day);
        const auto& before = previous->sitemap->pages;
        const auto& after = latest_edit->sitemap->pages;
        require(after.size() == 2 && before[0] != after[0] && before[1] != after[1] &&
                count(xml(*after[0]), "<lastmod>1970-01-03</lastmod>") == 44'996 &&
                count(xml(*after[1]), "<lastmod>1970-01-03</lastmod>") == 45'000,
                "Advancing the latest publication date replaces all numbered pages with dates derived from it");
        previous = latest_edit;
    }
    {
        (void)db.execute("DELETE FROM public.tag WHERE id = 89992");
        const auto fewer_tags = pubs.rebuild_from_db(pool, pg::DbClass::PublicRead);
        const auto& pages = fewer_tags->sitemap->pages;
        require(pages.size() == 2 && pages[0] != previous->sitemap->pages[0] &&
                xml(*pages[0]) == xml(*previous->sitemap->pages[0]) &&
                count(xml(*pages[1]), "<url>") == 44'999 && !xml(*pages[1]).contains("/tag/89992</loc>"),
                "A change in taxonomy group size rebuilds the layout and preserves page numbering");
        previous = fewer_tags;
    }

    (void)db.execute_args(
        "WITH a AS ("
        " INSERT INTO public.article (id, owner_id, revision, title, body, published_revision, publication_count, deleted, created_at, updated_at)"
        " OVERRIDING SYSTEM VALUE SELECT id + 1, owner_id, 1, title || ' later', body, 1, 1, false,"
        " created_at + interval '1 hour', updated_at FROM public.article WHERE id = $1"
        " RETURNING id, title, body, updated_at"
        "), r AS ("
        " INSERT INTO public.article_revision (article_id, revision, title, body, happened_at)"
        " SELECT id, 1, title, body, updated_at FROM a RETURNING article_id, revision, happened_at"
        ") INSERT INTO public.article_publication (article_id, publication_id, revision, publication_no, published_at)"
        " SELECT article_id, (SELECT max(publication_id) + 1 FROM public.article_publication), revision, 1, happened_at FROM r",
        article_id);
    const auto inserted = pubs.rebuild_from_db(pool, pg::DbClass::PublicRead);
    const auto& pages = inserted->sitemap->pages;
    require(pages.size() == 2 && pages[0] != previous->sitemap->pages[0] && pages[1] != previous->sitemap->pages[1] &&
            xml(*pages[0]).contains(std::format("/article/{}</loc>", article_id + 1)) &&
            count(xml(*pages[0]), "<url>") == 45'000 && count(xml(*pages[1]), "<url>") == 45'000 &&
            xml(*pages[1]).contains("/tag/44992</loc>"),
            "An inserted article shifts the partition from the first page into the second");
    lease.stop();
}

void test_pg_publish_media_staging_outside_tx() {
    const auto cfg = fsus::test::require_pg_config();
    pg::PgConnection db(cfg);
    fsus::test::SeedOptions opts{};
    opts.num_admins = 1;
    opts.num_users = 0;
    opts.num_cats = 1;
    opts.num_tags = 3;
    opts.num_articles = 1;
    const auto seeded = fsus::test::seed_dataset(db, opts);
    require(!seeded.admin_ids.empty(), "Seeded admin exists for staging test");
    (void)db.execute(
        "SELECT setval(pg_get_serial_sequence('public.article', 'id'), "
        "       COALESCE((SELECT MAX(id) FROM public.article), 1))");
    (void)db.execute(
        "SELECT setval(pg_get_serial_sequence('public.article_publication', 'publication_id'), "
        "       COALESCE((SELECT MAX(publication_id) FROM public.article_publication), 1))");
    const Uuid admin_id = seeded.admin_ids.front();

    const std::string session_token = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
    const auto session_digest = crypto::hash_session_token_384(session_token);
    require(session_digest.has_value(), "Test session token hashes cleanly");
    (void)db.execute_args(
        "INSERT INTO public.user_session (digest, user_id, generation, expires_at) "
        "VALUES ($1, $2, 1, pg_catalog.clock_timestamp() + INTERVAL '1 hour')",
        *session_digest, admin_id);

    const auto scratch = std::filesystem::canonical(std::filesystem::temp_directory_path()) /
        std::format("fsus-stage-media-{}-{}", sys::current_pid(), monotonic_ns());
    struct RemoveScratch {
        const std::filesystem::path& path;
        ~RemoveScratch() { std::error_code ec; std::filesystem::remove_all(path, ec); }
    } remove_scratch{scratch};
    const auto pub_dir = scratch / "public";
    const auto priv_dir = scratch / "private";
    std::filesystem::create_directories(pub_dir);
    std::filesystem::create_directories(priv_dir);
    std::filesystem::permissions(priv_dir, std::filesystem::perms::owner_all);

    pg::InstanceLease lease(cfg);
    require(lease.start().ok, "InstanceLease::start schema verification");
    auto caps = fsus::test::make_test_capabilities(fsus::test::pg_conn_string());
    caps.admin_enabled = true;
    caps.public_media_root = pub_dir.string();
    caps.private_media_root = priv_dir.string();

    pg::PgPool pool(cfg, 1);
    pool.prewarm(1);
    server::Publications pubs(caps, lease);
    server::InboxStreamHub inbox;
    server::ServerRuntimeContext runtime{
        .capabilities = caps, .lease = lease, .pool = pool, .publications = pubs, .inbox_hub = inbox
    };
    (void)pubs.rebuild_from_db(pool, pg::DbClass::PublicRead);

    http::Router router;
    server::map_identity_authoring_community_admin_endpoints(router, runtime);
    http::RequestPipelineConfig http_cfg;
    http_cfg.admin_enabled = true;
    http_cfg.public_origin_authority = caps.public_authority;
    http_cfg.public_origin_scheme = caps.public_scheme;
    http_cfg.lease_is_current = [&] { return lease.is_current(); };
    http::HttpServer server_app(router, http_cfg);

    auto make_blob = [](std::size_t size, std::uint8_t seed) {
        std::vector<std::uint8_t> data(size);
        std::uint64_t state = 0x9e3779b97f4a7c15ULL ^ seed;
        for (std::size_t i = 0; i < size; ++i) {
            state ^= state >> 12;
            state ^= state << 25;
            state ^= state >> 27;
            data[i] = static_cast<std::uint8_t>((state * 2685821657736338717ULL) >> 56);
        }
        return data;
    };

    struct AssetFixture {
        Uuid asset_id{};
        std::array<std::uint8_t, 48> hash{};
        std::string hex;
        std::vector<std::uint8_t> bytes;
    };

    auto create_draft = [&](std::string_view title, std::string_view body) -> std::int32_t {
        pg::PgTransaction tx(db);
        const auto id_cell = db.scalar_args(
            "INSERT INTO public.article (owner_id, revision, title, body, published_revision, publication_count, deleted) "
            "VALUES ($1, 1, $2, $3, NULL, 0, false) RETURNING id",
            admin_id, title, body);
        require(id_cell.has_value(), "Inserted test draft article");
        const std::int32_t art_id = id_cell->as_i32();
        (void)db.execute_args(
            "INSERT INTO public.article_revision (article_id, revision, title, body, happened_at) "
            "VALUES ($1, 1, $2, $3, pg_catalog.clock_timestamp())",
            art_id, title, body);
        tx.commit();
        return art_id;
    };

    auto attach_asset = [&](std::int32_t art_id, std::int64_t rev, const std::vector<std::uint8_t>& bytes,
                            bool set_cover, std::string_view name = "fixture.png", bool write_disk = true) -> AssetFixture {
        AssetFixture f{};
        f.asset_id = crypto::make_uuid_v4();
        f.bytes = bytes;
        f.hash = crypto::Sha384::hash(bytes);
        f.hex = to_lower_hex(f.hash);
        const auto req_hash = crypto::Sha384::hash(f.asset_id.to_string());
        (void)db.execute_args(
            "INSERT INTO public.private_media "
            "(id, owner_id, command_id, request_hash, content_hash, name, format, length, width, height, phase) "
            "VALUES ($1, $2, $3, $4, $5, $6, 1, $7, 800, 800, 1)",
            f.asset_id, admin_id, crypto::make_uuid_v4(), req_hash, f.hash, name,
            static_cast<std::int32_t>(bytes.size()));
        (void)db.execute_args(
            "INSERT INTO public.article_revision_media (article_id, revision, asset_id) VALUES ($1, $2, $3)",
            art_id, rev, f.asset_id);
        if (set_cover) {
            (void)db.execute_args(
                "INSERT INTO public.article_revision_cover (article_id, revision, asset_id) VALUES ($1, $2, $3) "
                "ON CONFLICT (article_id, revision) DO UPDATE SET asset_id = EXCLUDED.asset_id",
                art_id, rev, f.asset_id);
        }
        if (write_disk) {
            auto root = sys::DirFd::open_dir(caps.private_media_root, true, true);
            root.atomic_write_file(f.asset_id.to_string(), bytes);
        }
        return f;
    };

    auto dispatch_publish = [&](http::HttpServer& srv, std::int32_t art_id, std::int64_t expected_rev,
                                std::string_view title, std::string_view body) {
        wire::ArticleCommand cmd{
            .id = art_id,
            .expected_revision = expected_rev,
            .idempotency_key = crypto::make_uuid_v4(),
            .title = std::string(title),
            .body = std::string(body),
        };
        http::Request req;
        req.method = http::Method::Post;
        req.peer_is_loopback = true;
        req.scheme = caps.public_scheme.value_or("http");
        req.host = caps.public_authority.value_or("127.0.0.1:5080");
        require(http::assign_request_target(wire::routes::Publish, req), "Valid publish route target");
        req.headers.emplace_back("Host", req.host);
        req.headers.emplace_back("Origin", caps.public_origin.value_or("http://127.0.0.1:5080"));
        req.headers.emplace_back("Content-Type", "application/octet-stream");
        req.headers.emplace_back("X-Fsus-Request", "1");
        http::parse_cookies(std::format("{}={}", caps.session_cookie_name(), session_token), req.cookies);
        req.body = wire::Aeds::encode_record(cmd);
        return srv.dispatch_through_pipeline(req);
    };

    auto staging_file_count = [&]() -> std::size_t {
        const auto sdir = pub_dir / ".staging";
        if (!std::filesystem::exists(sdir)) return 0;
        std::size_t n = 0;
        for (const auto& _ : std::filesystem::directory_iterator(sdir)) {
            (void)_;
            ++n;
        }
        return n;
    };

    auto read_file_bytes = [](const std::filesystem::path& p) {
        auto fd = sys::DirFd::open_dir(p.parent_path().string(), false, false)
            .open_readonly_no_follow(p.filename().string());
        return fd.read_all(32 * 1024 * 1024);
    };

    // -------------------------------------------------------------------------
    // 1. Manual publish: pause during staging copy on a 1-slot pool and prove
    //    unrelated DB work acquires the sole slot without waiting.
    // -------------------------------------------------------------------------
    {
        const std::int32_t art1 = create_draft("Stage Manual 1", "Body 1");
        const auto a1 = attach_asset(art1, 1, make_blob(1536 * 1024, 11), true, "manual-1.png");

        std::mutex mu;
        std::condition_variable cv;
        bool hook_entered = false;
        bool release_hook = false;
        runtime.test_media_stage_copy_hook = [&](const Uuid& aid, std::string_view hex) {
            require(aid == a1.asset_id && hex == a1.hex, "Staging hook observes the expected manual asset");
            std::unique_lock lk(mu);
            hook_entered = true;
            cv.notify_all();
            cv.wait(lk, [&] { return release_hook; });
        };

        http::Response pub_resp;
        std::thread worker([&] {
            pub_resp = dispatch_publish(server_app, art1, 1, "Stage Manual 1 Published", "Published body 1");
        });
        struct JoinGuard {
            std::mutex& mu;
            std::condition_variable& cv;
            bool& release;
            std::thread& t;
            ~JoinGuard() {
                {
                    std::lock_guard lk(mu);
                    release = true;
                }
                cv.notify_all();
                if (t.joinable()) t.join();
            }
        } guard{mu, cv, release_hook, worker};
        {
            std::unique_lock lk(mu);
            const bool entered = cv.wait_for(lk, std::chrono::seconds(5), [&] { return hook_entered; });
            if (!entered) {
                lk.unlock();
                if (worker.joinable()) worker.join();
                require(false, std::format("Manual publish did not enter staging hook (status={})", pub_resp.status));
            }
        }
        // Sole pool slot must be completely free while bulk copy is paused!
        {
            auto probe = pool.acquire(pg::DbClass::PublicRead, std::chrono::milliseconds(1500));
            const auto cnt = probe->scalar("SELECT count(*) FROM public.article");
            require(cnt && cnt->as_i64() >= 2, "Unrelated DB query succeeds on 1-slot pool during manual media copy");
        }
        require(!std::filesystem::exists(pub_dir / a1.hex), "Uncommitted media must not be visible under public_media_root during staging");
        require(staging_file_count() == 1, "Staging directory holds the in-flight temporary file");
        {
            std::lock_guard lk(mu);
            release_hook = true;
        }
        cv.notify_all();
        worker.join();
        runtime.test_media_stage_copy_hook = {};

        require(pub_resp.status == 200,
                std::format("Manual publish succeeds after releasing staging copy hook (got status={})", pub_resp.status));
        require(std::filesystem::exists(pub_dir / a1.hex) && read_file_bytes(pub_dir / a1.hex) == a1.bytes,
                "Installed public media matches original bytes bit-for-bit");
        require(staging_file_count() == 0, "Staging directory is clean after manual publish commit");
        const auto mrow = db.query_args(
            "SELECT pm.ordinal, encode(pm.content_hash, 'hex'), pm.length, encode(pc.content_hash, 'hex') "
            "FROM public.article_publication_media pm "
            "LEFT JOIN public.article_publication_cover pc ON pc.article_id = pm.article_id AND pc.publication_id = pm.publication_id "
            "WHERE pm.article_id = $1", art1);
        require(mrow.row_count() == 1 && mrow[0][0].as_i32() == 1 &&
                mrow[0][1].as_str_view() == a1.hex && mrow[0][2].as_i32() == static_cast<std::int32_t>(a1.bytes.size()) &&
                mrow[0][3].as_str_view() == a1.hex,
                "Manual publish recorded exact media ledger and cover rows");
        const auto snap = pubs.rebuild_from_db(pool, pg::DbClass::PublicRead);
        require(snap->article_index_by_id.contains(art1) &&
                snap->articles.at(snap->article_index_by_id.at(art1)).cover_url.ends_with(a1.hex),
                "PublicSnapshot exposes the committed publication cover URL");
    }

    // -------------------------------------------------------------------------
    // 2. Scheduled publish: pause during staging copy on a 1-slot pool and prove
    //    unrelated DB work acquires the sole slot without waiting.
    // -------------------------------------------------------------------------
    {
        const std::int32_t art2 = create_draft("Stage Scheduled 2", "Scheduled body 2");
        const auto a2 = attach_asset(art2, 1, make_blob(1536 * 1024, 22), true, "sched-2.png");
        const Uuid sched_cmd = crypto::make_uuid_v4();
        const auto sched_fp = crypto::Sha384::hash(sched_cmd.to_string());
        (void)db.execute_args(
            "INSERT INTO public.article_command (actor_id, command_id, fingerprint, article_id, revision, title, body, published) "
            "VALUES ($1, $2, $3, $4, 1, 'Stage Scheduled 2', 'Scheduled body 2', false)",
            admin_id, sched_cmd, sched_fp, art2);
        (void)db.execute_args(
            "INSERT INTO public.article_schedule_receipt (actor_id, command_id, due_at, published_revision) "
            "VALUES ($1, $2, pg_catalog.clock_timestamp() - INTERVAL '1 second', 0)",
            admin_id, sched_cmd);
        (void)db.execute_args(
            "INSERT INTO public.article_schedule (article_id, revision, actor_id, generation, command_id, due_at) "
            "VALUES ($1, 1, $2, 1, $3, pg_catalog.clock_timestamp() - INTERVAL '1 second')",
            art2, admin_id, sched_cmd);

        std::mutex mu;
        std::condition_variable cv;
        bool hook_entered = false;
        bool release_hook = false;
        runtime.test_media_stage_copy_hook = [&](const Uuid& aid, std::string_view hex) {
            require(aid == a2.asset_id && hex == a2.hex, "Scheduled staging hook observes expected asset");
            std::unique_lock lk(mu);
            hook_entered = true;
            cv.notify_all();
            cv.wait(lk, [&] { return release_hook; });
        };

        std::thread sched_worker([&] { server::run_scheduled_publish_tick(runtime); });
        struct JoinGuard {
            std::mutex& mu;
            std::condition_variable& cv;
            bool& release;
            std::thread& t;
            ~JoinGuard() {
                {
                    std::lock_guard lk(mu);
                    release = true;
                }
                cv.notify_all();
                if (t.joinable()) t.join();
            }
        } guard{mu, cv, release_hook, sched_worker};
        {
            std::unique_lock lk(mu);
            require(cv.wait_for(lk, std::chrono::seconds(5), [&] { return hook_entered; }),
                    "Scheduled publish entered media staging copy hook");
        }
        {
            auto probe = pool.acquire(pg::DbClass::PublicRead, std::chrono::milliseconds(1500));
            const auto cnt = probe->scalar("SELECT count(*) FROM public.article_schedule");
            require(cnt && cnt->as_i64() == 1, "Unrelated DB query succeeds on 1-slot pool during scheduled media copy");
        }
        require(!std::filesystem::exists(pub_dir / a2.hex), "Scheduled media is not installed before commit");
        {
            std::lock_guard lk(mu);
            release_hook = true;
        }
        cv.notify_all();
        sched_worker.join();
        runtime.test_media_stage_copy_hook = {};

        const auto rem = db.scalar_args("SELECT count(*) FROM public.article_schedule WHERE article_id = $1", art2);
        const auto mrow = db.query_args(
            "SELECT encode(pm.content_hash, 'hex'), encode(pc.content_hash, 'hex') "
            "FROM public.article_publication_media pm "
            "JOIN public.article_publication_cover pc ON pc.article_id = pm.article_id AND pc.publication_id = pm.publication_id "
            "WHERE pm.article_id = $1", art2);
        require(rem && rem->as_i64() == 0 && mrow.row_count() == 1 &&
                mrow[0][0].as_str_view() == a2.hex && mrow[0][1].as_str_view() == a2.hex &&
                std::filesystem::exists(pub_dir / a2.hex) && read_file_bytes(pub_dir / a2.hex) == a2.bytes &&
                staging_file_count() == 0,
                "Scheduled publish committed exact media, cover, bytes, and cleaned staging");
    }

    // -------------------------------------------------------------------------
    // 3. Revision change between staging and commit -> 409, no exposure, clean staging
    // -------------------------------------------------------------------------
    {
        const std::int32_t art3 = create_draft("Stage Rev Drift 3", "Body 3");
        const auto a3 = attach_asset(art3, 1, make_blob(512 * 1024, 33), true, "rev-drift.png");
        runtime.test_media_after_stage_before_commit_hook = [&](std::int32_t aid, std::int64_t rev) {
            require(aid == art3 && rev == 1, "After-stage hook sees target draft");
            (void)db.execute_args(
                "INSERT INTO public.article_revision (article_id, revision, title, body, happened_at) "
                "VALUES ($1, 2, 'Concurrent Edit', 'Concurrent Body', pg_catalog.clock_timestamp())", art3);
            (void)db.execute_args("UPDATE public.article SET revision = 2 WHERE id = $1", art3);
        };
        const auto resp = dispatch_publish(server_app, art3, 1, "Stale Publish", "Stale Body");
        runtime.test_media_after_stage_before_commit_hook = {};
        const auto pub_cnt = db.scalar_args("SELECT count(*) FROM public.article_publication WHERE article_id = $1", art3);
        require(resp.status == 409 && pub_cnt && pub_cnt->as_i64() == 0 &&
                !std::filesystem::exists(pub_dir / a3.hex) && staging_file_count() == 0,
                "Revision drift between staging and commit rejects with 409, installs nothing, and cleans staging");
    }

    // -------------------------------------------------------------------------
    // 4. Asset removal between staging and commit -> never installed or linked
    // -------------------------------------------------------------------------
    {
        const std::int32_t art4 = create_draft("Stage Asset Remove 4", "Body 4");
        const auto a4 = attach_asset(art4, 1, make_blob(512 * 1024, 44), true, "removed.png");
        runtime.test_media_after_stage_before_commit_hook = [&](std::int32_t, std::int64_t) {
            (void)db.execute_args("UPDATE public.private_media SET phase = 2 WHERE id = $1", a4.asset_id);
        };
        const auto resp = dispatch_publish(server_app, art4, 1, "Publish Without Removed Asset", "Body 4");
        runtime.test_media_after_stage_before_commit_hook = {};
        const auto mcnt = db.scalar_args("SELECT count(*) FROM public.article_publication_media WHERE article_id = $1", art4);
        const auto ccnt = db.scalar_args("SELECT count(*) FROM public.article_publication_cover WHERE article_id = $1", art4);
        require(resp.status == 200 && mcnt && mcnt->as_i64() == 0 && ccnt && ccnt->as_i64() == 0 &&
                !std::filesystem::exists(pub_dir / a4.hex) && staging_file_count() == 0,
                "Asset deleted between staging and commit is never installed or referenced, and staging is cleaned");
    }

    // -------------------------------------------------------------------------
    // 5. Lease loss between staging and commit -> 503 fail-closed, clean staging
    // -------------------------------------------------------------------------
    {
        const std::int32_t art5 = create_draft("Stage Lease Loss 5", "Body 5");
        const auto a5 = attach_asset(art5, 1, make_blob(512 * 1024, 55), true, "lease-loss.png");
        runtime.test_media_after_stage_before_commit_hook = [&](std::int32_t, std::int64_t) {
            lease.stop();
        };
        const auto resp = dispatch_publish(server_app, art5, 1, "Lease Lost Publish", "Body 5");
        runtime.test_media_after_stage_before_commit_hook = {};
        const auto pub_cnt = db.scalar_args("SELECT count(*) FROM public.article_publication WHERE article_id = $1", art5);
        require(resp.status == 503 && pub_cnt && pub_cnt->as_i64() == 0 &&
                !std::filesystem::exists(pub_dir / a5.hex) && staging_file_count() == 0,
                "Lease loss between staging and commit fails closed with 503 and leaves no staged files");
        require(lease.start().ok, "Re-acquire lease after lease-loss subtest");
    }

    // -------------------------------------------------------------------------
    // 6. Disk failure (corrupt/truncated private file) during staging
    // -------------------------------------------------------------------------
    {
        const std::int32_t art6 = create_draft("Stage Disk Fail 6", "Body 6");
        const auto good_bytes = make_blob(256 * 1024, 66);
        const auto a6 = attach_asset(art6, 1, good_bytes, true, "corrupt.png", false);
        // Write a same-length corrupted file on disk (SHA-384 mismatch) to trigger staging verification failure.
        auto bad_bytes = good_bytes;
        bad_bytes[100] ^= 0xFFu;
        sys::DirFd::open_dir(caps.private_media_root, true, true).atomic_write_file(a6.asset_id.to_string(), bad_bytes);
        const auto resp = dispatch_publish(server_app, art6, 1, "Disk Fail Publish", "Body 6");
        const auto pub_cnt = db.scalar_args("SELECT count(*) FROM public.article_publication WHERE article_id = $1", art6);
        const auto mcnt = db.scalar_args("SELECT count(*) FROM public.article_publication_media WHERE article_id = $1", art6);
        require(resp.status == 500 && pub_cnt && pub_cnt->as_i64() == 0 && mcnt && mcnt->as_i64() == 0 &&
                !std::filesystem::exists(pub_dir / a6.hex) && staging_file_count() == 0,
                "Corrupt private file fails cleanly during staging before commit with zero partial files left");
    }

    // -------------------------------------------------------------------------
    // 7. DB rollback after installation (explicit non-undo protocol) + restart recovery
    // -------------------------------------------------------------------------
    {
        const std::int32_t art7 = create_draft("Stage Rollback 7", "Body 7");
        const auto a7 = attach_asset(art7, 1, make_blob(256 * 1024, 77), true, "rollback.png");
        const std::array<server::PublicationMediaManifestEntry, 1> man{{
            server::PublicationMediaManifestEntry{a7.asset_id, a7.hash, static_cast<std::int32_t>(a7.bytes.size())}
        }};
        auto staged7 = server::stage_publication_media_files(runtime, man);
        bool rolled_back = false;
        try {
            lease.run_protected_on(db, [&](pg::PgConnection& tx_db) {
                const auto pid = tx_db.scalar_args(
                    "INSERT INTO public.article_publication (article_id, revision, publication_no, published_at) "
                    "VALUES ($1, 1, 1, pg_catalog.clock_timestamp()) RETURNING publication_id", art7)->as_i64();
                server::materialize_publication_media(runtime, tx_db, art7, pid, 1, &staged7);
                throw std::runtime_error("forced rollback after install");
            });
        } catch (const std::runtime_error&) {
            rolled_back = true;
        }
        const auto mcnt = db.scalar_args("SELECT count(*) FROM public.article_publication_media WHERE article_id = $1", art7);
        const auto snap = pubs.rebuild_from_db(pool, pg::DbClass::PublicRead);
        require(rolled_back && mcnt && mcnt->as_i64() == 0 &&
                std::filesystem::exists(pub_dir / a7.hex) && read_file_bytes(pub_dir / a7.hex) == a7.bytes &&
                !snap->article_index_by_id.contains(art7) && staging_file_count() == 0,
                "DB rollback preserves content-addressed finalized blob while exposing zero unpublished snapshot refs");

        // Plant an abandoned staging file from a crashed foreign instance and verify startup recovery sweeps only .staging/
        auto sdir = sys::DirFd::open_dir((pub_dir / ".staging").string(), true, false);
        sdir.atomic_write_file("stage-00000000000000000000000000000000-deadbeefcafebabe-0123456789abcdef.tmp",
                               as_bytes(std::string_view("abandoned partial bytes")));
        require(staging_file_count() == 1, "Abandoned staging file exists before startup recovery");
        const std::size_t swept = server::recover_abandoned_publication_media_staging(runtime, true);
        require(swept == 1 && staging_file_count() == 0 &&
                std::filesystem::exists(pub_dir / a7.hex) && read_file_bytes(pub_dir / a7.hex) == a7.bytes,
                "Startup recovery removes abandoned staging files without touching finalized public blobs");
    }

    // -------------------------------------------------------------------------
    // 8. Two concurrent publishers racing on the exact same content_hash
    // -------------------------------------------------------------------------
    {
        const std::int32_t artA = create_draft("Race Publisher A", "Body A");
        const std::int32_t artB = create_draft("Race Publisher B", "Body B");
        const auto shared_bytes = make_blob(1024 * 1024, 88);
        const auto assetA = attach_asset(artA, 1, shared_bytes, true, "shared-a.png");
        const auto assetB = attach_asset(artB, 1, shared_bytes, true, "shared-b.png");
        require(assetA.hex == assetB.hex && !std::filesystem::exists(pub_dir / assetA.hex),
                "Both racing drafts share an identical missing content hash");

        pg::PgPool race_pool(cfg, 2);
        race_pool.prewarm(2);
        server::ServerRuntimeContext race_runtime{
            .capabilities = caps, .lease = lease, .pool = race_pool, .publications = pubs, .inbox_hub = inbox
        };
        http::Router race_router;
        server::map_identity_authoring_community_admin_endpoints(race_router, race_runtime);
        http::HttpServer race_server(race_router, http_cfg);

        std::mutex mu;
        std::condition_variable cv;
        int arrived = 0;
        race_runtime.test_media_stage_copy_hook = [&](const Uuid&, std::string_view hex) {
            require(hex == assetA.hex, "Both racing publishers stage the shared digest");
            std::unique_lock lk(mu);
            ++arrived;
            cv.notify_all();
            cv.wait(lk, [&] { return arrived >= 2; });
        };

        http::Response respA, respB;
        std::thread tA([&] { respA = dispatch_publish(race_server, artA, 1, "Race A Published", "Body A"); });
        std::thread tB([&] { respB = dispatch_publish(race_server, artB, 1, "Race B Published", "Body B"); });
        tA.join();
        tB.join();
        race_runtime.test_media_stage_copy_hook = {};

        const auto cntA = db.scalar_args("SELECT count(*) FROM public.article_publication_media WHERE article_id = $1", artA);
        const auto cntB = db.scalar_args("SELECT count(*) FROM public.article_publication_media WHERE article_id = $1", artB);
        require(respA.status == 200 && respB.status == 200 &&
                cntA && cntA->as_i64() == 1 && cntB && cntB->as_i64() == 1 &&
                std::filesystem::exists(pub_dir / assetA.hex) &&
                read_file_bytes(pub_dir / assetA.hex) == shared_bytes &&
                staging_file_count() == 0,
                "Concurrent publishers racing on identical content_hash both succeed cleanly with verified blob");
    }

    // -------------------------------------------------------------------------
    // 9. Separated connection occupancy vs total publish latency telemetry
    //    (text-only, first publish with 2x2.5 MiB new blobs, republish existing)
    // -------------------------------------------------------------------------
    {
        auto measure_mode = [&](std::string_view label, int mode) {
            pg::PgPool mpool(cfg, 2);
            mpool.prewarm(2);
            server::ServerRuntimeContext mruntime{
                .capabilities = caps, .lease = lease, .pool = mpool, .publications = pubs, .inbox_hub = inbox
            };
            http::Router mrouter;
            server::map_identity_authoring_community_admin_endpoints(mrouter, mruntime);
            http::HttpServer msrv(mrouter, http_cfg);

            std::vector<double> wall_us;
            constexpr int kIters = 5;
            wall_us.reserve(kIters);
            std::int32_t repub_art = 0;
            std::int64_t repub_rev = 1;
            bool sparse_republish = false;
            if (mode == 2) {
                repub_art = create_draft("Repub Bench", "Initial body");
                (void)attach_asset(repub_art, 1, make_blob(2500 * 1024, 191), true, "repub-1.png");
                (void)attach_asset(repub_art, 1, make_blob(2500 * 1024, 192), false, "repub-2.png");
                require(dispatch_publish(msrv, repub_art, 1, "Repub Warm", "Warm").status == 200, "Warmup republish");
                repub_rev = 2;
            }
            for (int i = 0; i < kIters; ++i) {
                std::int32_t art = repub_art;
                std::int64_t rev = repub_rev;
                if (mode == 0) {
                    art = create_draft("Text Bench", "Body text only");
                    rev = 1;
                } else if (mode == 1) {
                    art = create_draft("Media Bench", "Body with 2x2.5MiB new images");
                    rev = 1;
                    (void)attach_asset(art, 1, make_blob(2500 * 1024, static_cast<std::uint8_t>(100 + i * 2)), true, "new-a.png");
                    (void)attach_asset(art, 1, make_blob(2500 * 1024, static_cast<std::uint8_t>(101 + i * 2)), false, "new-b.png");
                }
                const auto t0 = std::chrono::steady_clock::now();
                const auto r = dispatch_publish(msrv, art, rev, std::format("Title {}", i), std::format("Body {}", i));
                const auto dt_us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count();
                require(r.status == 200, "Measured publish succeeds");
                wall_us.push_back(dt_us);
                if (mode == 2) {
                    ++repub_rev;
                    const auto snapshot = pubs.current();
                    const auto& changed = snapshot->articles.at(snapshot->article_index_by_id.at(art));
                    require(changed.revision == repub_rev && changed.title() == std::format("Title {}", i) &&
                            !changed.cover_url.empty() && snapshot->public_article_media_frames.contains(art),
                            "Republish exposes current article and media metadata");
                    sparse_republish |= snapshot->manifest_rows_read == 1;
                }
            }
            require(mode != 2 || sparse_republish, "An isolated author republish reads only its own manifest row");
            const auto stats = fsus::test::summarize_latencies(wall_us, 1.0, kIters);
            const auto lease_p99_us = mpool.p99_lease_us(pg::DbClass::Mutation);
            const auto wait_p99_us = mpool.p99_slot_wait_us(pg::DbClass::Mutation);
            require(lease_p99_us > 0 && wait_p99_us == 0, "Measured publish records clean Mutation lease with zero slot wait");
            if (sys::getenv_opt("FSUS_PRINT_STAGING_METRICS").has_value()) {
                std::println("[staging-metrics] {:22s} wall_p50={:.2f}ms wall_p99={:.2f}ms conn_lease_p99={:.2f}ms slot_wait_p99={:.2f}ms",
                             label, stats.p50_us / 1000.0, stats.p99_us / 1000.0,
                             static_cast<double>(lease_p99_us) / 1000.0,
                             static_cast<double>(wait_p99_us) / 1000.0);
            }
        };
        measure_mode("text-only", 0);
        measure_mode("first-publish-2x2.5MiB", 1);
        measure_mode("republish-existing", 2);
    }

    lease.stop();
}

void test_pg_snapshot_read_10k_soak() {
    run_snapshot_incremental_read_suite(10'000, true, true);
}

const fsus::test::Registrar reg_pub_media{"pg", "public_media_projection", fsus::test::Tier::Fast, test_pg_public_media_projection};
const fsus::test::Registrar reg_pub_stage{"pg", "publish_media_staging_outside_tx", fsus::test::Tier::Fast, test_pg_publish_media_staging_outside_tx};
const fsus::test::Registrar reg_comment_roots_timeout{"pg", "comment_roots_pipeline_timeout", fsus::test::Tier::Full, test_pg_comment_roots_pipeline_timeout};
const fsus::test::Registrar reg_hot_ref{"pg", "hot_articles_refresh_parity", fsus::test::Tier::Fast, test_pg_hot_articles_refresh_parity};
const fsus::test::Registrar reg_cold_fmt{"pg", "cold_artifact_format_parity", fsus::test::Tier::Fast, test_pg_cold_artifact_format_parity};
const fsus::test::Registrar reg_cold_reuse{"pg", "cold_html_reuse", fsus::test::Tier::Fast, test_pg_cold_html_reuse};
const fsus::test::Registrar reg_snap_inc{"pg", "snapshot_incremental_read_and_taxonomy", fsus::test::Tier::Fast, test_pg_snapshot_incremental_read_and_taxonomy};
const fsus::test::Registrar reg_neighbor_reuse{"pg", "neighbor_frame_incremental_reuse", fsus::test::Tier::Fast, test_pg_neighbor_frame_incremental_reuse};
const fsus::test::Registrar reg_prewarm{"pg", "prewarm_parallel_parity", fsus::test::Tier::Full, test_pg_prewarm_parallel_parity};
const fsus::test::Registrar reg_sitemap{"pg", "sitemap_page_boundary", fsus::test::Tier::Full, test_pg_sitemap_page_boundary};
const fsus::test::Registrar reg_snap_10k{"pg", "snapshot_read_10k_soak", fsus::test::Tier::Soak, test_pg_snapshot_read_10k_soak};

} // namespace
