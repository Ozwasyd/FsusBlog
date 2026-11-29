module fsus.contracts;

import std;
import fsus.types;
import fsus.aeds;
import fsus.crypto;

namespace fsus::contracts {

namespace {

inline void check_proto(bool cond, std::string_view msg) {
    if (!cond) throw ProtocolError(msg);
}

inline void check_utf8_no_nul(std::string_view s, std::size_t max_bytes, std::string_view msg) {
    check_proto(s.size() <= max_bytes && !s.contains('\0') && is_valid_utf8(s), msg);
}

inline void write_slice(std::uint8_t* slot, std::uint8_t* blob_base, std::string_view text, std::int32_t& offset) {
    write_i32_le(slot, offset);
    write_i32_le(slot + 4, static_cast<std::int32_t>(text.size()));
    if (!text.empty()) {
        std::memcpy(blob_base + offset, text.data(), text.size());
        offset += static_cast<std::int32_t>(text.size());
    }
}

inline void write_coordinates(std::uint8_t* dst, const PublishedArticleRecord& a) noexcept {
    write_i64_le(dst + 0, a.revision);
    write_i32_le(dst + 8, a.revision_no > 0 ? a.revision_no : static_cast<std::int32_t>(a.revision));
    write_i64_le(dst + 12, a.published_generation);
    write_i32_le(dst + 20, a.publication_no > 0 ? a.publication_no : 1);
}

inline void validate_published_article(const PublishedArticleRecord& a) {
    check_proto(a.id > 0 && a.revision > 0 && a.published_generation > 0 && a.published_at_ms != 0,
                "Invalid public article publication coordinates");
    check_proto(!a.title.empty() && !a.title.contains('\0') &&
                a.title.size() <= wire::layouts::ArticleSearchTitleBytes && is_valid_utf8(a.title),
                "Invalid public article title");
    check_utf8_no_nul(a.summary, 2048, "Public article summary exceeds its byte limit");
    if (a.category_id > 0) {
        check_proto(!a.category_name.empty(), "Category name cannot be empty when category_id > 0");
        check_utf8_no_nul(a.category_name, wire::limits::TaxonomyNameBytes, "Invalid category name");
    }
    check_proto(a.tags.size() <= wire::limits::TaxonomyTagCount, "Too many article tags");
    for (const auto& t : a.tags) {
        check_proto(t.id > 0 && !t.name.empty(), "Invalid article tag");
        check_utf8_no_nul(t.name, wire::limits::TaxonomyNameBytes, "Invalid article tag name");
    }
}

[[nodiscard]] std::vector<std::uint8_t> pack_wire_fields(
    std::size_t length_offset,
    std::size_t reference_offset,
    std::span<const std::span<const std::uint8_t>> fields,
    std::size_t reference_count) {
    std::size_t blob_len = 0;
    for (const auto& f : fields) blob_len += f.size();
    std::vector<std::uint8_t> payload(length_offset + 4 + blob_len, 0);
    write_i32_le(payload.data() + length_offset, static_cast<std::int32_t>(blob_len));
    std::uint8_t* blob = payload.data() + length_offset + 4;
    std::int32_t offset = 0;
    for (std::size_t i = 0; i < fields.size(); ++i) {
        const auto& f = fields[i];
        if (i < reference_count) {
            std::uint8_t* ref_slot = payload.data() + reference_offset + i * 8;
            write_i32_le(ref_slot, offset);
            write_i32_le(ref_slot + 4, static_cast<std::int32_t>(f.size()));
        }
        if (!f.empty()) {
            std::memcpy(blob + offset, f.data(), f.size());
            offset += static_cast<std::int32_t>(f.size());
        }
    }
    return payload;
}

} // namespace

std::vector<std::uint8_t> encode_article_list_frame_ptrs(
    std::int64_t /*generation*/,
    std::int32_t total_count,
    std::span<const PublishedArticleRecord* const> items,
    std::string_view next_cursor) {
    using namespace wire;
    check_proto(total_count >= static_cast<std::int32_t>(items.size()) &&
                items.size() <= limits::MaxPayloadBytes / layouts::ArticleListRecordSizeCurrent,
                "Invalid public article count");
    if (!next_cursor.empty()) {
        check_proto(next_cursor.size() <= layouts::ArticleListCursorMaxBytes && is_base64url_chars(next_cursor),
                    "Invalid public article cursor");
    }

    std::size_t blob_len = 0;
    std::size_t tag_count = 0;
    for (const auto* ap : items) {
        const auto& a = *ap;
        validate_published_article(a);
        blob_len += a.title.size() + a.summary.size();
        if (a.category_id > 0) blob_len += a.category_name.size();
        tag_count += a.tags.size();
        for (const auto& t : a.tags) blob_len += t.name.size();
    }

    const std::size_t blob_meta_off = layouts::ArticleListCursorOffset + next_cursor.size();
    const std::size_t blob_off = blob_meta_off + 12;
    const std::size_t records_off = blob_off + blob_len;
    const std::size_t tags_off = records_off + items.size() * layouts::ArticleListRecordSizeCurrent;
    const std::size_t total_payload = tags_off + tag_count * layouts::ArticleTagRecordSize;
    check_proto(total_payload <= limits::MaxPayloadBytes, "Public article list payload exceeds byte limit");

    // Single-buffer in-place AEDS framing: allocate HeaderSize + payload once, zero second copy!
    std::vector<std::uint8_t> frame(Aeds::HeaderSize + total_payload, 0);
    std::uint8_t* pay = frame.data() + Aeds::HeaderSize;
    write_u32_le(pay + 0, layouts::ArticleListCursorMagic);
    write_u32_le(pay + 4, layouts::ArticleListCursorVersion);
    pay[layouts::ArticleListCursorFlagOffset] = next_cursor.empty() ? 0 : 1;
    write_i32_le(pay + layouts::ArticleListTotalOffset, total_count);
    write_i32_le(pay + layouts::ArticleListCursorLengthOffset, static_cast<std::int32_t>(next_cursor.size()));
    if (!next_cursor.empty()) {
        std::memcpy(pay + layouts::ArticleListCursorOffset, next_cursor.data(), next_cursor.size());
    }
    write_i32_le(pay + blob_meta_off + 0, static_cast<std::int32_t>(items.size()));
    write_i32_le(pay + blob_meta_off + 4, static_cast<std::int32_t>(tag_count));
    write_i32_le(pay + blob_meta_off + 8, static_cast<std::int32_t>(blob_len));

    std::uint8_t* blob_base = pay + blob_off;
    std::int32_t text_offset = 0;
    std::int32_t next_tag = 0;

    for (std::size_t i = 0; i < items.size(); ++i) {
        const auto& a = *items[i];
        std::uint8_t* rec = pay + records_off + i * layouts::ArticleListRecordSizeCurrent;
        write_i32_le(rec + layouts::ArticleIdOffset, a.id);
        write_i32_le(rec + layouts::ArticleViewsOffset, a.views);
        write_i64_le(rec + layouts::ArticleCreatedAtOffset, a.created_at_ms);
        write_i32_le(rec + layouts::ArticleCategoryIdOffset, a.category_id);

        write_i32_le(rec + layouts::ArticleListTagStartOffset, next_tag);
        write_i32_le(rec + layouts::ArticleListTagCountOffset, static_cast<std::int32_t>(a.tags.size()));
        for (const auto& t : a.tags) {
            std::uint8_t* trec = pay + tags_off + static_cast<std::size_t>(next_tag) * layouts::ArticleTagRecordSize;
            write_i32_le(trec + 0, t.id);
            write_slice(trec + 4, blob_base, t.name, text_offset);
            ++next_tag;
        }

        write_slice(rec + layouts::ArticleListCategoryOffset, blob_base,
                    a.category_id > 0 ? std::string_view(a.category_name) : std::string_view{}, text_offset);
        write_slice(rec + layouts::ArticleListTitleOffset, blob_base, a.title, text_offset);
        write_slice(rec + layouts::ArticleListSummaryOffset, blob_base, a.summary, text_offset);

        rec[layouts::ArticleListDeletedOffset + 1] = 1;
        write_i32_le(rec + layouts::ArticleListStatusOffset, static_cast<std::int32_t>(layouts::ArticlePublishedStatus));
        write_i64_le(rec + layouts::ArticleListScheduledAtOffset, a.scheduled_at_ms);
        write_i64_le(rec + layouts::ArticleListPublishedAtOffset, a.published_at_ms);
        write_coordinates(rec + layouts::ArticleListCoordinatesOffset, a);
    }

    Aeds::seal_in_place(frame, FrameType::ArticleList);
    return frame;
}

std::vector<std::uint8_t> encode_article_list_frame(
    std::int64_t generation,
    std::int32_t total_count,
    std::span<const PublishedArticleRecord> items,
    std::string_view next_cursor) {
    std::vector<const PublishedArticleRecord*> ptrs;
    ptrs.reserve(items.size());
    for (const auto& a : items) ptrs.push_back(&a);
    return encode_article_list_frame_ptrs(generation, total_count, ptrs, next_cursor);
}

std::vector<std::uint8_t> encode_article_detail_frame(
    std::int64_t /*generation*/,
    const PublishedArticleRecord& a) {
    using namespace wire;
    validate_published_article(a);
    check_proto(a.body_markdown.size() <= limits::BodyBytes && is_valid_utf8(a.body_markdown),
                "Public article body exceeds its byte limit");
    check_utf8_no_nul(a.cover_url, 512, "Invalid article cover path");

    const std::size_t record_off = layouts::ArticleDetailHeaderSize;
    const std::size_t tag_off = record_off + layouts::ArticleDetailV5RecordSize;
    const std::size_t rights_off = tag_off + a.tags.size() * layouts::ArticleTagRecordSize;
    const std::size_t blob_off = rights_off + layouts::ArticleRightsRecordSize;

    std::size_t rights_blob_len = 0;
    if (a.rights.has_value()) {
        const auto& r = *a.rights;
        rights_blob_len = r.license_type.size() + r.copyright_holder.size() +
                          r.rights_statement.size() + r.attribution_template.size() + r.copy_policy.size();
    }

    std::size_t tax_blob_len = (a.category_id > 0 ? a.category_name.size() : 0);
    for (const auto& t : a.tags) tax_blob_len += t.name.size();

    const std::size_t blob_len = a.title.size() + a.body_markdown.size() + a.summary.size() +
                                 a.cover_url.size() + tax_blob_len + rights_blob_len;
    const std::size_t total_payload = blob_off + blob_len;
    check_proto(total_payload <= limits::MaxPayloadBytes, "Public article detail payload exceeds byte limit");

    // Single-buffer in-place AEDS framing
    std::vector<std::uint8_t> frame(Aeds::HeaderSize + total_payload, 0);
    std::uint8_t* pay = frame.data() + Aeds::HeaderSize;
    write_u32_le(pay + 0, layouts::ArticleDetailV5Magic);
    write_u32_le(pay + 4, layouts::ArticleDetailV5Version);
    write_i32_le(pay + 12, static_cast<std::int32_t>(record_off));
    write_i32_le(pay + 16, static_cast<std::int32_t>(layouts::ArticleDetailV5RecordSize));
    write_i32_le(pay + 20, static_cast<std::int32_t>(tag_off));
    write_i32_le(pay + 24, static_cast<std::int32_t>(a.tags.size()));
    write_i32_le(pay + 28, static_cast<std::int32_t>(rights_off));
    write_i32_le(pay + 32, static_cast<std::int32_t>(layouts::ArticleRightsRecordSize));
    write_i32_le(pay + 36, static_cast<std::int32_t>(blob_off));
    write_i32_le(pay + 40, static_cast<std::int32_t>(blob_len));

    std::uint8_t* rec = pay + record_off;
    std::uint8_t* blob_base = pay + blob_off;
    std::int32_t offset = 0;

    write_i32_le(rec + layouts::ArticleIdOffset, a.id);
    write_i32_le(rec + layouts::ArticleViewsOffset, a.views);
    write_i64_le(rec + layouts::ArticleCreatedAtOffset, a.created_at_ms);
    write_i32_le(rec + layouts::ArticleCategoryIdOffset, a.category_id);
    write_i32_le(rec + layouts::ArticleDetailStatusOffset, static_cast<std::int32_t>(layouts::ArticlePublishedStatus));
    write_i64_le(rec + layouts::ArticleDetailScheduledAtOffset, a.scheduled_at_ms);
    write_i64_le(rec + layouts::ArticleDetailPublishedAtOffset, a.published_at_ms);
    write_i64_le(rec + layouts::ArticleDetailUpdatedAtOffset, a.updated_at_ms);
    write_coordinates(rec + layouts::ArticleDetailCoordinatesOffset, a);

    write_slice(rec + layouts::ArticleDetailTitleOffset, blob_base, a.title, offset);
    write_slice(rec + layouts::ArticleDetailBodyOffset, blob_base, a.body_markdown, offset);
    write_slice(rec + layouts::ArticleDetailSummaryOffset, blob_base, a.summary, offset);
    write_slice(rec + layouts::ArticleDetailCoverOffset, blob_base, a.cover_url, offset);
    write_slice(rec + layouts::ArticleDetailCategoryOffset, blob_base,
                a.category_id > 0 ? std::string_view(a.category_name) : std::string_view{}, offset);

    for (std::size_t i = 0; i < a.tags.size(); ++i) {
        std::uint8_t* trec = pay + tag_off + i * layouts::ArticleTagRecordSize;
        write_i32_le(trec + 0, a.tags[i].id);
        write_slice(trec + 4, blob_base, a.tags[i].name, offset);
    }

    std::uint8_t* rights_rec = pay + rights_off;
    if (a.rights.has_value()) {
        const auto& r = *a.rights;
        std::int32_t flags = (r.enabled ? 1 : 0) |
                             (r.allow_code_copy ? 2 : 0) |
                             (r.show_public_badge ? 4 : 0) |
                             (r.proof_binding_enabled ? 8 : 0) |
                             (r.copyright_year != 0 ? 16 : 0) |
                             (!r.copyright_holder.empty() ? 32 : 0) |
                             (!r.rights_statement.empty() ? 64 : 0) |
                             (!r.attribution_template.empty() ? 128 : 0);
        write_i64_le(rights_rec + 0, r.snapshot_id);
        write_i64_le(rights_rec + 8, a.revision);
        write_i32_le(rights_rec + 16, a.revision_no > 0 ? a.revision_no : static_cast<std::int32_t>(a.revision));
        write_i32_le(rights_rec + 20, flags);
        write_i32_le(rights_rec + 24, r.copyright_year);
        write_i32_le(rights_rec + 28, r.max_excerpt_chars);

        std::array<std::string_view, 5> rtexts = {
            r.license_type, r.copyright_holder, r.rights_statement, r.attribution_template, r.copy_policy
        };
        for (std::size_t i = 0; i < 5; ++i) {
            write_slice(rights_rec + 32 + i * 8, blob_base, rtexts[i], offset);
        }
        for (std::size_t slot = 32 + 5 * 8; slot < layouts::ArticleRightsRecordSize; slot += 8) {
            write_i32_le(rights_rec + slot, offset);
            write_i32_le(rights_rec + slot + 4, 0);
        }
    } else {
        for (std::size_t slot = 32; slot < layouts::ArticleRightsRecordSize; slot += 8) {
            write_i32_le(rights_rec + slot, offset);
            write_i32_le(rights_rec + slot + 4, 0);
        }
    }

    Aeds::seal_in_place(frame, FrameType::ArticleDetail);
    return frame;
}

std::vector<std::uint8_t> encode_article_hot_frame_ptrs(
    std::int64_t /*generation*/,
    std::span<const PublishedArticleRecord* const> hot_items) {
    using namespace wire;
    check_proto(hot_items.size() <= limits::PublicArticleHotMaxSize, "Too many popular articles");
    std::size_t blob_size = 0;
    std::unordered_set<std::int32_t> ids;
    for (const auto* ip : hot_items) {
        const auto& item = *ip;
        check_proto(item.id > 0 && item.views >= 0 && ids.insert(item.id).second, "Invalid popular article identity or views");
        check_utf8_no_nul(item.title, limits::TitleBytes, "Popular article title exceeds limit");
        blob_size += item.title.size();
    }

    const std::size_t records_at = layouts::ArticleHotHeaderSize + blob_size;
    const std::size_t total_payload = records_at + hot_items.size() * layouts::ArticleHotRecordSize;
    std::vector<std::uint8_t> frame(Aeds::HeaderSize + total_payload, 0);
    std::uint8_t* pay = frame.data() + Aeds::HeaderSize;
    write_i32_le(pay + 0, static_cast<std::int32_t>(hot_items.size()));
    write_i32_le(pay + 4, static_cast<std::int32_t>(blob_size));

    std::int32_t offset = 0;
    std::uint8_t* blob_base = pay + layouts::ArticleHotHeaderSize;
    for (std::size_t i = 0; i < hot_items.size(); ++i) {
        const auto& item = *hot_items[i];
        std::uint8_t* rec = pay + records_at + i * layouts::ArticleHotRecordSize;
        write_i32_le(rec + 0, item.id);
        write_i32_le(rec + layouts::ArticleHotViewsOffset, item.views);
        write_slice(rec + layouts::ArticleHotTitleOffset, blob_base, item.title, offset);
    }
    Aeds::seal_in_place(frame, FrameType::ArticleHot);
    return frame;
}

std::vector<std::uint8_t> encode_article_hot_frame(
    std::int64_t generation,
    std::span<const PublishedArticleRecord> hot_items) {
    std::vector<const PublishedArticleRecord*> ptrs;
    ptrs.reserve(hot_items.size());
    for (const auto& a : hot_items) ptrs.push_back(&a);
    return encode_article_hot_frame_ptrs(generation, ptrs);
}

std::vector<std::uint8_t> encode_related_reading_frame(
    std::int64_t /*generation*/,
    std::optional<RelatedReadingEntry> previous_article,
    std::optional<RelatedReadingEntry> next_article,
    std::span<const RelatedReadingEntry> related_items) {
    using namespace wire;
    check_proto(related_items.size() <= limits::RelatedReadingMaxItems, "Too many related articles");
    std::vector<const RelatedReadingEntry*> all;
    all.reserve(related_items.size() + 2);
    for (const auto& r : related_items) all.push_back(&r);
    if (previous_article) all.push_back(&*previous_article);
    if (next_article) all.push_back(&*next_article);

    std::size_t blob_len = 0;
    for (const auto* item : all) {
        check_proto(item->id > 0 && !item->title.empty() && !item->reason.empty(), "Invalid related article");
        check_utf8_no_nul(item->title, limits::TitleBytes, "Related title exceeds limit");
        if (item->summary.has_value()) {
            check_utf8_no_nul(*item->summary, limits::RelatedReadingMaxTextBytes, "Related summary exceeds limit");
            blob_len += item->summary->size();
        }
        check_utf8_no_nul(item->reason, limits::RelatedReadingMaxTextBytes, "Related reason exceeds limit");
        blob_len += item->title.size() + item->reason.size();
    }

    const std::size_t blob_at = layouts::RelatedReadingHeaderSize + all.size() * layouts::RelatedReadingItemSize + 4;
    std::vector<std::uint8_t> frame(Aeds::HeaderSize + blob_at + blob_len, 0);
    std::uint8_t* pay = frame.data() + Aeds::HeaderSize;
    write_i32_le(pay + 0, static_cast<std::int32_t>(related_items.size()));
    pay[layouts::RelatedReadingPreviousOffset] = previous_article.has_value() ? 1 : 0;
    pay[layouts::RelatedReadingNextOffset] = next_article.has_value() ? 1 : 0;
    write_i32_le(pay + blob_at - 4, static_cast<std::int32_t>(blob_len));

    std::uint8_t* blob_base = pay + blob_at;
    std::int32_t offset = 0;
    for (std::size_t i = 0; i < all.size(); ++i) {
        const auto* item = all[i];
        std::uint8_t* row = pay + layouts::RelatedReadingHeaderSize + i * layouts::RelatedReadingItemSize;
        write_i32_le(row + 0, item->id);
        write_i64_le(row + layouts::RelatedReadingItemCreatedAtOffset, item->created_at_ms);
        row[layouts::RelatedReadingItemHasSummaryOffset] = item->summary.has_value() ? 1 : 0;
        write_slice(row + layouts::RelatedReadingItemTitleOffset, blob_base, item->title, offset);
        if (item->summary.has_value()) {
            write_slice(row + layouts::RelatedReadingItemSummaryOffset, blob_base, *item->summary, offset);
        }
        write_slice(row + layouts::RelatedReadingItemReasonOffset, blob_base, item->reason, offset);
    }
    Aeds::seal_in_place(frame, FrameType::ArticleRelatedReading);
    return frame;
}

std::vector<std::uint8_t> encode_category_list_frame(
    std::int64_t /*generation*/,
    std::span<const CategoryItem> categories) {
    using namespace wire;
    std::size_t blob_len = 0;
    for (const auto& c : categories) {
        check_proto(c.id > 0 && !c.name.empty() && c.article_count >= 0, "Invalid category item");
        check_utf8_no_nul(c.name, limits::TaxonomyNameBytes, "Category name exceeds limit");
        blob_len += c.name.size();
    }
    const std::size_t records_at = layouts::TaxonomyHeaderBytes + blob_len;
    std::vector<std::uint8_t> frame(Aeds::HeaderSize + records_at + categories.size() * layouts::TaxonomyListRecordSize, 0);
    std::uint8_t* pay = frame.data() + Aeds::HeaderSize;
    write_i32_le(pay + 0, static_cast<std::int32_t>(categories.size()));
    write_i32_le(pay + 4, static_cast<std::int32_t>(blob_len));

    std::uint8_t* blob_base = pay + layouts::TaxonomyHeaderBytes;
    std::int32_t offset = 0;
    for (std::size_t i = 0; i < categories.size(); ++i) {
        std::uint8_t* rec = pay + records_at + i * layouts::TaxonomyListRecordSize;
        write_i32_le(rec + 0, categories[i].id);
        write_i32_le(rec + 4, categories[i].article_count);
        write_slice(rec + 8, blob_base, categories[i].name, offset);
    }
    Aeds::seal_in_place(frame, FrameType::CategoryList);
    return frame;
}

std::vector<std::uint8_t> encode_tag_list_frame(
    std::int64_t /*generation*/,
    std::span<const TagItem> tags,
    std::span<const std::int32_t> counts) {
    using namespace wire;
    check_proto(tags.size() == counts.size(), "Tag list and counts length mismatch");
    std::size_t blob_len = 0;
    for (std::size_t i = 0; i < tags.size(); ++i) {
        check_proto(tags[i].id > 0 && !tags[i].name.empty() && counts[i] >= 0, "Invalid tag item");
        check_utf8_no_nul(tags[i].name, limits::TaxonomyNameBytes, "Tag name exceeds limit");
        blob_len += tags[i].name.size();
    }
    const std::size_t records_at = layouts::TaxonomyHeaderBytes + blob_len;
    std::vector<std::uint8_t> frame(Aeds::HeaderSize + records_at + tags.size() * layouts::TaxonomyListRecordSize, 0);
    std::uint8_t* pay = frame.data() + Aeds::HeaderSize;
    write_i32_le(pay + 0, static_cast<std::int32_t>(tags.size()));
    write_i32_le(pay + 4, static_cast<std::int32_t>(blob_len));

    std::uint8_t* blob_base = pay + layouts::TaxonomyHeaderBytes;
    std::int32_t offset = 0;
    for (std::size_t i = 0; i < tags.size(); ++i) {
        std::uint8_t* rec = pay + records_at + i * layouts::TaxonomyListRecordSize;
        write_i32_le(rec + 0, tags[i].id);
        write_i32_le(rec + 4, counts[i]);
        write_slice(rec + 8, blob_base, tags[i].name, offset);
    }
    Aeds::seal_in_place(frame, FrameType::TagList);
    return frame;
}

std::vector<std::uint8_t> encode_taxonomy_exact_metadata_frame(
    std::int64_t /*generation*/,
    std::int32_t id,
    bool /*is_tag*/,
    std::string_view name,
    std::string_view description,
    std::int32_t /*article_count*/) {
    using namespace wire;
    check_proto(id > 0 && !name.empty(), "Invalid taxonomy metadata ID or name");
    check_utf8_no_nul(name, limits::TaxonomyNameBytes, "Invalid taxonomy name");
    check_utf8_no_nul(description, limits::TaxonomyDescriptionBytes, "Invalid taxonomy description");
    const std::size_t blob_len = name.size() + description.size();
    const std::size_t rec_at = layouts::TaxonomyHeaderBytes + blob_len;
    std::vector<std::uint8_t> frame(Aeds::HeaderSize + rec_at + layouts::TaxonomyMetadataRecordSize, 0);
    std::uint8_t* pay = frame.data() + Aeds::HeaderSize;
    write_i32_le(pay + 0, id);
    write_i32_le(pay + 4, static_cast<std::int32_t>(blob_len));

    std::uint8_t* blob_base = pay + layouts::TaxonomyHeaderBytes;
    std::int32_t offset = 0;
    write_slice(pay + rec_at + 0, blob_base, name, offset);
    write_slice(pay + rec_at + 8, blob_base, description, offset);
    Aeds::seal_in_place(frame, FrameType::TaxonomyExactMetadata);
    return frame;
}

std::vector<std::uint8_t> encode_seo_config_frame(const PublicSeoSettings& seo) {
    using namespace wire;
    check_utf8_no_nul(seo.description, limits::SiteConfigBlobBytes, "SEO description exceeds limit");
    std::vector<std::uint8_t> payload(layouts::SeoConfigPodBytes + 4 + seo.description.size(), 0);
    write_i32_le(payload.data() + layouts::SeoConfigDescriptionOffset + 4, static_cast<std::int32_t>(seo.description.size()));
    write_i32_le(payload.data() + layouts::SeoConfigPodBytes, static_cast<std::int32_t>(seo.description.size()));
    if (!seo.description.empty()) {
        std::memcpy(payload.data() + layouts::SeoConfigBlobOffset, seo.description.data(), seo.description.size());
    }

    auto put_fixed = [&](std::string_view text, std::uint32_t start, std::uint32_t end) {
        std::size_t width = end - start;
        check_utf8_no_nul(text, width, "SEO config field exceeds fixed width");
        if (!text.empty()) std::memcpy(payload.data() + start, text.data(), text.size());
    };

    put_fixed(seo.title, layouts::SeoConfigTitleOffset, layouts::SeoConfigDescriptionOffset);
    put_fixed(seo.keywords, layouts::SeoConfigKeywordsOffset, layouts::SeoConfigAuthorOffset);
    put_fixed(seo.author, layouts::SeoConfigAuthorOffset, layouts::SeoConfigOgImageOffset);
    put_fixed(seo.og_image, layouts::SeoConfigOgImageOffset, layouts::SeoConfigBaseUrlOffset);
    put_fixed(seo.base_url, layouts::SeoConfigBaseUrlOffset, layouts::SeoConfigFaviconSvgUrlOffset);
    put_fixed(seo.favicon_svg_url, layouts::SeoConfigFaviconSvgUrlOffset, layouts::SeoConfigFaviconIcoUrlOffset);
    put_fixed(seo.favicon_ico_url, layouts::SeoConfigFaviconIcoUrlOffset, layouts::SeoConfigFaviconPngUrlOffset);
    put_fixed(seo.favicon_png_url, layouts::SeoConfigFaviconPngUrlOffset, layouts::SeoConfigAppleTouchIconUrlOffset);
    put_fixed(seo.apple_touch_icon_url, layouts::SeoConfigAppleTouchIconUrlOffset, layouts::SeoConfigManifestNameOffset);
    put_fixed(seo.manifest_name, layouts::SeoConfigManifestNameOffset, layouts::SeoConfigManifestShortNameOffset);
    put_fixed(seo.manifest_short_name, layouts::SeoConfigManifestShortNameOffset, layouts::SeoConfigPwaIcon192UrlOffset);
    put_fixed(seo.pwa_icon_192_url, layouts::SeoConfigPwaIcon192UrlOffset, layouts::SeoConfigPwaIcon512UrlOffset);
    put_fixed(seo.pwa_icon_512_url, layouts::SeoConfigPwaIcon512UrlOffset, layouts::SeoConfigPwaMaskableIconUrlOffset);
    put_fixed(seo.pwa_maskable_icon_url, layouts::SeoConfigPwaMaskableIconUrlOffset, layouts::SeoConfigThemeColorOffset);
    put_fixed(seo.theme_color, layouts::SeoConfigThemeColorOffset, layouts::SeoConfigBackgroundColorOffset);
    put_fixed(seo.background_color, layouts::SeoConfigBackgroundColorOffset, layouts::SeoConfigSiteLogoUrlOffset);
    put_fixed(seo.site_logo_url, layouts::SeoConfigSiteLogoUrlOffset, layouts::SeoConfigSiteLogoDarkUrlOffset);
    put_fixed(seo.site_logo_dark_url, layouts::SeoConfigSiteLogoDarkUrlOffset, layouts::SeoConfigSiteWordmarkUrlOffset);
    put_fixed(seo.site_wordmark_url, layouts::SeoConfigSiteWordmarkUrlOffset, layouts::SeoConfigAdminLogoUrlOffset);
    put_fixed(seo.admin_logo_url, layouts::SeoConfigAdminLogoUrlOffset, layouts::SeoConfigAdminCollapsedIconUrlOffset);
    put_fixed(seo.admin_collapsed_icon_url, layouts::SeoConfigAdminCollapsedIconUrlOffset, layouts::SeoConfigLoginLogoUrlOffset);
    put_fixed(seo.login_logo_url, layouts::SeoConfigLoginLogoUrlOffset, layouts::SeoConfigLoginIconUrlOffset);
    put_fixed(seo.login_icon_url, layouts::SeoConfigLoginIconUrlOffset, layouts::SeoConfigPodBytes);

    return Aeds::encode(FrameType::SeoConfig, payload);
}

std::vector<std::uint8_t> encode_compliance_config_frame(const PublicComplianceSettings& c) {
    using namespace wire;
    check_proto(c.region_mode == "global" || c.region_mode == "mainland-cn", "Unknown site compliance region");
    check_proto(c.copyright_start_year >= 0 && c.copyright_start_year <= 9999, "Invalid compliance copyright year");
    check_utf8_no_nul(c.copyright_text, limits::SiteConfigBlobBytes, "Compliance copyright text exceeds limit");

    std::vector<std::uint8_t> payload(layouts::SiteCompliancePodBytes + 4 + c.copyright_text.size(), 0);
    payload[layouts::SiteComplianceEnabledOffset] = c.enabled ? 1 : 0;
    write_i32_le(payload.data() + layouts::SiteComplianceCopyrightStartYearOffset, c.copyright_start_year);
    write_i32_le(payload.data() + layouts::SiteComplianceCopyrightTextOffset + 4, static_cast<std::int32_t>(c.copyright_text.size()));
    write_i32_le(payload.data() + layouts::SiteCompliancePodBytes, static_cast<std::int32_t>(c.copyright_text.size()));
    if (!c.copyright_text.empty()) {
        std::memcpy(payload.data() + layouts::SiteComplianceBlobOffset, c.copyright_text.data(), c.copyright_text.size());
    }

    auto put_fixed = [&](std::string_view text, std::uint32_t start, std::uint32_t end) {
        std::size_t width = end - start;
        check_utf8_no_nul(text, width, "Compliance field exceeds fixed width");
        if (!text.empty()) std::memcpy(payload.data() + start, text.data(), text.size());
    };

    put_fixed(c.region_mode, layouts::SiteComplianceRegionModeOffset, layouts::SiteComplianceCopyrightStartYearOffset);
    put_fixed(c.copyright_owner, layouts::SiteComplianceCopyrightOwnerOffset, layouts::SiteComplianceCopyrightTextOffset);
    put_fixed(c.content_license_name, layouts::SiteComplianceContentLicenseNameOffset, layouts::SiteComplianceContentLicenseUrlOffset);
    put_fixed(c.content_license_url, layouts::SiteComplianceContentLicenseUrlOffset, layouts::SiteComplianceIcpRecordNumberOffset);
    put_fixed(c.icp_record_number, layouts::SiteComplianceIcpRecordNumberOffset, layouts::SiteComplianceIcpRecordUrlOffset);
    put_fixed(c.icp_record_url, layouts::SiteComplianceIcpRecordUrlOffset, layouts::SiteCompliancePoliceRecordNumberOffset);
    put_fixed(c.police_record_number, layouts::SiteCompliancePoliceRecordNumberOffset, layouts::SiteCompliancePoliceRecordUrlOffset);
    put_fixed(c.police_record_url, layouts::SiteCompliancePoliceRecordUrlOffset, layouts::SiteCompliancePoliceBadgeIconUrlOffset);
    put_fixed(c.police_badge_icon_url, layouts::SiteCompliancePoliceBadgeIconUrlOffset, layouts::SiteComplianceOperatorNameOffset);
    put_fixed(c.operator_name, layouts::SiteComplianceOperatorNameOffset, layouts::SiteComplianceContactEmailOffset);
    put_fixed(c.contact_email, layouts::SiteComplianceContactEmailOffset, layouts::SiteCompliancePodBytes);

    return Aeds::encode(FrameType::SiteComplianceConfig, payload);
}

std::vector<std::uint8_t> encode_page_content_frame(
    std::string_view slug,
    std::int64_t /*revision*/,
    std::int64_t /*updated_at_ms*/,
    std::string_view markdown_body) {
    using namespace wire;
    check_proto(!slug.empty() && slug.size() < layouts::PageContentSlugBytes, "Invalid site page slug");
    for (char ch : slug) check_proto(ch >= 'a' && ch <= 'z', "Invalid site page slug character");
    check_utf8_no_nul(markdown_body, limits::PageContentBytes, "Site page exceeds byte limit");
    check_proto(utf16_length(markdown_body) <= limits::PageContentChars, "Site page exceeds character limit");

    std::vector<std::uint8_t> payload(layouts::PageContentBlobOffset + markdown_body.size(), 0);
    std::memcpy(payload.data(), slug.data(), slug.size());
    write_i32_le(payload.data() + layouts::PageContentSlugBytes + 4, static_cast<std::int32_t>(markdown_body.size()));
    write_i32_le(payload.data() + layouts::PageContentSlugBytes + 8, static_cast<std::int32_t>(markdown_body.size()));
    if (!markdown_body.empty()) {
        std::memcpy(payload.data() + layouts::PageContentBlobOffset, markdown_body.data(), markdown_body.size());
    }
    return Aeds::encode(FrameType::PageContent, payload);
}

std::pair<std::string, std::string> decode_page_content_update_frame(std::span<const std::uint8_t> frame) {
    using namespace wire;
    constexpr std::size_t kMaxUpdateFrame = Aeds::HeaderSize + layouts::PageContentBlobOffset + limits::PageContentBytes;
    check_proto(frame.size() <= kMaxUpdateFrame, "Invalid site page payload size");
    auto payload = Aeds::decode(frame, FrameType::PageContentUpdateRequest);
    check_proto(payload.size() >= layouts::PageContentBlobOffset, "Truncated site page update payload");

    auto md_span = payload.subspan(layouts::PageContentBlobOffset);
    const std::uint8_t* lengths = payload.data() + layouts::PageContentSlugBytes;
    check_proto(read_i32_le(lengths) == 0 &&
                read_i32_le(lengths + 4) == static_cast<std::int32_t>(md_span.size()) &&
                read_i32_le(lengths + 8) == static_cast<std::int32_t>(md_span.size()),
                "Invalid site page Markdown slice");

    auto slug_span = payload.first(layouts::PageContentSlugBytes);
    std::size_t nul_pos = 0;
    while (nul_pos < slug_span.size() && slug_span[nul_pos] != 0) ++nul_pos;
    check_proto(nul_pos > 0 && nul_pos < slug_span.size(), "Invalid site page slug terminator");
    for (std::size_t i = nul_pos; i < slug_span.size(); ++i) check_proto(slug_span[i] == 0, "Non-zero bytes after slug");
    for (std::uint8_t b : md_span) check_proto(b != 0, "NUL byte in site page Markdown");
    check_proto(is_valid_utf8(slug_span.first(nul_pos)) && is_valid_utf8(md_span), "Invalid site page UTF-8");

    std::string slug(reinterpret_cast<const char*>(slug_span.data()), nul_pos);
    std::string md(reinterpret_cast<const char*>(md_span.data()), md_span.size());
    check_proto(utf16_length(md) <= limits::PageContentChars, "Site page exceeds character limit");
    return {std::move(slug), std::move(md)};
}

std::vector<std::uint8_t> encode_auth_authenticated_reader_frame(
    std::int32_t account_id,
    std::optional<std::string_view> pending_mfa_token_43) {
    using namespace wire;
    check_proto(account_id > 0, "Account ID must be positive");
    std::vector<std::uint8_t> payload(layouts::PasskeyAuthLoginFlowSize, 0);
    write_i32_le(payload.data(), account_id);
    bool has_mfa = pending_mfa_token_43.has_value();
    payload[4] = has_mfa ? 2 : 1;
    payload[5] = has_mfa ? 2 : 0;
    payload[6] = has_mfa ? 1 : 0;
    payload[7] = 1;
    static constexpr std::string_view kRole = "anonymous_account";
    std::memcpy(payload.data() + 8, kRole.data(), kRole.size());
    if (has_mfa) {
        check_proto(pending_mfa_token_43->size() == 43 && is_base64url_chars(*pending_mfa_token_43),
                    "Invalid pending MFA token");
        std::memcpy(payload.data() + 104, pending_mfa_token_43->data(), 43);
    }
    return Aeds::encode(FrameType::AuthLoginFlow, payload);
}

std::vector<std::uint8_t> encode_auth_authenticated_admin_frame() {
    using namespace wire;
    std::vector<std::uint8_t> payload(layouts::PasskeyAuthLoginFlowSize, 0);
    write_i32_le(payload.data(), 1);
    payload[4] = 1;
    payload[7] = 1;
    static constexpr std::string_view kAdmin = "administrator";
    std::memcpy(payload.data() + 8, kAdmin.data(), kAdmin.size());
    return Aeds::encode(FrameType::AuthLoginFlow, payload);
}

std::vector<std::uint8_t> encode_passkey_login_begin_frame(
    std::string_view state_token_43,
    std::uint32_t timeout_ms,
    std::string_view rp_id,
    std::span<const std::uint8_t> challenge,
    std::span<const std::vector<std::uint8_t>> allowed_credentials) {
    using namespace wire;
    check_proto(state_token_43.size() == 43 && is_base64url_chars(state_token_43), "Invalid passkey state token");
    std::vector<std::uint8_t> descriptors(allowed_credentials.size() * layouts::PasskeyCredentialDescriptorSize, 0);
    std::int32_t desc_offset = static_cast<std::int32_t>(rp_id.size() + challenge.size());
    for (std::size_t i = 0; i < allowed_credentials.size(); ++i) {
        std::uint8_t* d = descriptors.data() + i * layouts::PasskeyCredentialDescriptorSize;
        write_i32_le(d + 8, desc_offset);
        write_i32_le(d + 12, static_cast<std::int32_t>(allowed_credentials[i].size()));
        desc_offset += static_cast<std::int32_t>(allowed_credentials[i].size());
    }

    std::vector<std::span<const std::uint8_t>> fields;
    fields.reserve(2 + allowed_credentials.size());
    fields.emplace_back(reinterpret_cast<const std::uint8_t*>(rp_id.data()), rp_id.size());
    fields.push_back(challenge);
    for (const auto& cred : allowed_credentials) fields.emplace_back(cred);

    auto payload = pack_wire_fields(
        layouts::PasskeyLoginBeginSize + descriptors.size(),
        layouts::PasskeyLoginBeginTokenOffset + layouts::PasskeyTokenSize,
        fields,
        2);
    write_u64_le(payload.data(), timeout_ms);
    write_i32_le(payload.data() + 8, static_cast<std::int32_t>(allowed_credentials.size()));
    std::memcpy(payload.data() + layouts::PasskeyLoginBeginTokenOffset, state_token_43.data(), 43);
    if (!descriptors.empty()) {
        std::memcpy(payload.data() + layouts::PasskeyLoginBeginSize, descriptors.data(), descriptors.size());
    }
    return Aeds::encode(FrameType::PasskeyLoginBegin, payload);
}

std::vector<std::uint8_t> encode_passkey_register_begin_frame(
    std::string_view state_token_43,
    std::uint32_t timeout_ms,
    std::string_view rp_id,
    std::string_view rp_name,
    std::string_view user_name,
    std::string_view user_display_name,
    std::span<const std::uint8_t> user_handle,
    std::span<const std::uint8_t> challenge,
    std::span<const std::int32_t> cose_algs,
    std::span<const std::vector<std::uint8_t>> excluded_credentials) {
    using namespace wire;
    check_proto(state_token_43.size() == 43 && is_base64url_chars(state_token_43), "Invalid passkey state token");
    std::size_t base_fields_bytes = rp_id.size() + rp_name.size() + user_name.size() +
                                    user_display_name.size() + user_handle.size() + challenge.size();

    std::vector<std::uint8_t> extra(cose_algs.size() * 8 + excluded_credentials.size() * layouts::PasskeyCredentialDescriptorSize, 0);
    for (std::size_t i = 0; i < cose_algs.size(); ++i) {
        write_i32_le(extra.data() + i * 8 + 4, cose_algs[i]);
    }
    std::int32_t desc_off = static_cast<std::int32_t>(base_fields_bytes);
    for (std::size_t i = 0; i < excluded_credentials.size(); ++i) {
        std::uint8_t* d = extra.data() + cose_algs.size() * 8 + i * layouts::PasskeyCredentialDescriptorSize;
        write_i32_le(d + 8, desc_off);
        write_i32_le(d + 12, static_cast<std::int32_t>(excluded_credentials[i].size()));
        desc_off += static_cast<std::int32_t>(excluded_credentials[i].size());
    }

    std::vector<std::span<const std::uint8_t>> fields;
    fields.reserve(6 + excluded_credentials.size());
    fields.emplace_back(reinterpret_cast<const std::uint8_t*>(rp_id.data()), rp_id.size());
    fields.emplace_back(reinterpret_cast<const std::uint8_t*>(rp_name.data()), rp_name.size());
    fields.emplace_back(reinterpret_cast<const std::uint8_t*>(user_name.data()), user_name.size());
    fields.emplace_back(reinterpret_cast<const std::uint8_t*>(user_display_name.data()), user_display_name.size());
    fields.push_back(user_handle);
    fields.push_back(challenge);
    for (const auto& ex : excluded_credentials) fields.emplace_back(ex);

    auto payload = pack_wire_fields(
        layouts::PasskeyRegisterBeginSize + extra.size(),
        layouts::PasskeyRegisterBeginTokenOffset + layouts::PasskeyTokenSize,
        fields,
        6);
    write_u64_le(payload.data(), timeout_ms);
    write_i32_le(payload.data() + 8, static_cast<std::int32_t>(cose_algs.size()));
    write_i32_le(payload.data() + 12, static_cast<std::int32_t>(excluded_credentials.size()));
    payload[33] = 1;
    std::memcpy(payload.data() + layouts::PasskeyRegisterBeginTokenOffset, state_token_43.data(), 43);
    if (!extra.empty()) {
        std::memcpy(payload.data() + layouts::PasskeyRegisterBeginSize, extra.data(), extra.size());
    }
    return Aeds::encode(FrameType::PasskeyRegisterBegin, payload);
}

namespace {

struct PasskeyCompletionReader {
    std::span<const std::uint8_t> meta;
    std::span<const std::uint8_t> extra;
    std::span<const std::uint8_t> blob;
    std::string token;
    std::size_t pos = 0;

    PasskeyCompletionReader(std::span<const std::uint8_t> payload, std::size_t header_sz, std::size_t extra_sz) {
        using namespace wire;
        check_proto(payload.size() >= header_sz + extra_sz + 4 &&
                    payload.size() + Aeds::HeaderSize <= limits::MaxPasskeyFrameBytes,
                    "Invalid Passkey AEDS payload.");
        meta = payload.first(header_sz);
        extra = payload.subspan(header_sz, extra_sz);
        blob = payload.subspan(header_sz + extra_sz + 4);
        check_proto(read_i32_le(payload.data() + header_sz + extra_sz) == static_cast<std::int32_t>(blob.size()),
                    "Invalid Passkey AEDS blob length.");
        auto tok_span = meta.subspan(layouts::PasskeyCompleteTokenOffset, layouts::PasskeyTokenSize);
        check_proto(tok_span[43] == 0, "Invalid Passkey challenge token terminator.");
        for (std::size_t i = 0; i < 43; ++i) check_proto(tok_span[i] != 0, "Truncated Passkey token.");
        for (std::size_t i = 43; i < layouts::PasskeyTokenSize; ++i) check_proto(tok_span[i] == 0, "Trailing Passkey token bytes.");
        token.assign(reinterpret_cast<const char*>(tok_span.data()), 43);
        check_proto(is_base64url_chars(token), "Invalid Passkey challenge token characters.");
    }

    std::pair<std::int32_t, std::int32_t> read_slice(std::size_t field_idx) const {
        const std::uint8_t* p = meta.data() + wire::layouts::PasskeyCompleteBlobRefsOffset + field_idx * wire::layouts::PasskeySliceSize;
        return {read_i32_le(p), read_i32_le(p + 4)};
    }

    std::vector<std::uint8_t> read_bytes(std::size_t field_idx, std::size_t max_len) {
        auto [off, len] = read_slice(field_idx);
        check_proto(len > 0 && static_cast<std::size_t>(len) <= max_len &&
                    static_cast<std::size_t>(off) == pos &&
                    static_cast<std::size_t>(len) <= blob.size() - pos,
                    "Invalid Passkey AEDS slice.");
        auto s = blob.subspan(pos, static_cast<std::size_t>(len));
        pos += static_cast<std::size_t>(len);
        return std::vector<std::uint8_t>(s.begin(), s.end());
    }

    std::string read_text(std::size_t field_idx, std::size_t max_len) {
        auto b = read_bytes(field_idx, max_len);
        check_proto(is_valid_utf8(b), "Invalid Passkey UTF-8 text.");
        return std::string(reinterpret_cast<const char*>(b.data()), b.size());
    }

    void require_absent(std::size_t field_idx) const {
        auto [off, len] = read_slice(field_idx);
        check_proto(static_cast<std::size_t>(off) == pos && len == 0, "Expected absent Passkey AEDS field.");
    }

    void finish() const {
        check_proto(pos == blob.size(), "Trailing Passkey AEDS blob bytes.");
    }
};

} // namespace

PasskeyRegisterCompleteInput decode_passkey_register_complete_frame(std::span<const std::uint8_t> frame) {
    using namespace wire;
    auto payload = Aeds::decode(frame, FrameType::PasskeyRegisterCompleteRequest);
    check_proto(payload.size() >= layouts::PasskeyRegisterCompleteSize &&
                read_u32_le(payload.data()) == 0,
                "Invalid Passkey register complete header.");
    std::int32_t transport_count = read_i32_le(payload.data() + 4);
    check_proto(transport_count >= 0 && static_cast<std::uint32_t>(transport_count) <= limits::PasskeyTransportCount,
                "Invalid Passkey transport count.");

    PasskeyCompletionReader r(payload, layouts::PasskeyRegisterCompleteSize, static_cast<std::size_t>(transport_count) * 4);
    PasskeyRegisterCompleteInput out;
    out.state_token = r.token;
    out.transports.reserve(static_cast<std::size_t>(transport_count));
    for (std::int32_t i = 0; i < transport_count; ++i) {
        std::int32_t tv = read_i32_le(r.extra.data() + static_cast<std::size_t>(i) * 4);
        check_proto(tv >= 0 && static_cast<std::uint32_t>(tv) < limits::PasskeyTransportCount, "Invalid transport enum.");
        for (std::int32_t prev : out.transports) check_proto(prev != tv, "Duplicate transport enum.");
        out.transports.push_back(tv);
    }
    out.credential_id = r.read_text(0, limits::PasskeyCredentialIdBytes * 2);
    out.raw_id = r.read_bytes(1, limits::PasskeyCredentialIdBytes);
    out.client_data_json = r.read_bytes(2, limits::PasskeyClientDataBytes);
    out.attestation_object = r.read_bytes(3, limits::PasskeyAttestationBytes);
    r.require_absent(4);
    r.require_absent(5);
    r.finish();
    return out;
}

PasskeyLoginCompleteInput decode_passkey_login_complete_frame(std::span<const std::uint8_t> frame, bool discoverable) {
    using namespace wire;
    auto payload = Aeds::decode(frame, FrameType::PasskeyLoginCompleteRequest);
    PasskeyCompletionReader r(payload, layouts::PasskeyLoginCompleteSize, 0);
    check_proto(r.meta[0] <= 1 && r.meta[1] <= 1 && (!discoverable || r.meta[1] == 1), "Invalid Passkey login flags.");
    for (std::size_t i = 2; i < 8; ++i) check_proto(r.meta[i] == 0, "Non-zero reserved Passkey login bytes.");

    PasskeyLoginCompleteInput out;
    out.state_token = r.token;
    out.remember_me = (r.meta[0] == 1);
    out.credential_id = r.read_text(0, limits::PasskeyCredentialIdBytes * 2);
    out.raw_id = r.read_bytes(1, limits::PasskeyCredentialIdBytes);
    out.client_data_json = r.read_bytes(2, limits::PasskeyClientDataBytes);
    out.authenticator_data = r.read_bytes(3, limits::PasskeyAuthenticatorDataBytes);
    out.signature = r.read_bytes(4, limits::PasskeySignatureBytes);
    if (r.meta[1] == 1) {
        out.user_handle = r.read_bytes(5, limits::PasskeyUserHandleBytes);
        check_proto(out.user_handle.size() == limits::PasskeyUserHandleBytes, "Invalid Passkey userHandle size.");
    } else {
        r.require_absent(5);
    }
    r.finish();
    return out;
}

std::vector<std::uint8_t> encode_mfa_setup_start_frame(
    std::string_view seed_base32,
    std::string_view otpauth_uri,
    std::string_view issuer,
    std::string_view account_name) {
    using namespace wire;
    std::array<std::span<const std::uint8_t>, 4> fields = {
        std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(seed_base32.data()), seed_base32.size()),
        std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(otpauth_uri.data()), otpauth_uri.size()),
        std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(issuer.data()), issuer.size()),
        std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(account_name.data()), account_name.size()),
    };
    return Aeds::encode(FrameType::MfaSetupStart, pack_wire_fields(layouts::MfaSetupStartBytes, 4, fields, 4));
}

std::vector<std::uint8_t> encode_mfa_setup_verified_frame(std::span<const std::string> recovery_codes) {
    using namespace wire;
    std::vector<std::uint8_t> payload(layouts::MfaSetupVerifyBytes + recovery_codes.size() * layouts::MfaFixedCodeBytes, 0);
    payload[0] = 1;
    write_i32_le(payload.data() + 4, static_cast<std::int32_t>(recovery_codes.size()));
    for (std::size_t i = 0; i < recovery_codes.size(); ++i) {
        check_utf8_no_nul(recovery_codes[i], layouts::MfaFixedCodeBytes - 1, "MFA recovery code too long");
        std::memcpy(payload.data() + layouts::MfaSetupVerifyBytes + i * layouts::MfaFixedCodeBytes,
                    recovery_codes[i].data(), recovery_codes[i].size());
    }
    return Aeds::encode(FrameType::MfaSetupVerify, payload);
}

std::vector<std::uint8_t> encode_mfa_profile_frame(std::optional<std::int64_t> verified_at_ms) {
    using namespace wire;
    std::vector<std::uint8_t> payload(layouts::MfaProfileBytes, 0);
    if (verified_at_ms.has_value()) {
        write_i64_le(payload.data(), *verified_at_ms);
        payload[8] = 1;
        payload[9] = 1;
    }
    return Aeds::encode(FrameType::MfaProfile, payload);
}

std::vector<std::uint8_t> encode_mfa_challenge_result_frame(
    bool verified,
    std::string_view action,
    std::optional<std::string_view> proof_token,
    std::optional<std::int32_t> account_id) {
    using namespace wire;
    std::vector<std::uint8_t> payload(layouts::MfaChallengeResultBytes, 0);
    payload[4] = verified ? 1 : 0;
    if (proof_token.has_value()) {
        check_utf8_no_nul(*proof_token, layouts::MfaChallengeResultBytes - layouts::MfaChallengeProofOffset - 1, "MFA proof token too long");
        payload[5] = 1;
        std::memcpy(payload.data() + layouts::MfaChallengeProofOffset, proof_token->data(), proof_token->size());
    }
    if (account_id.has_value()) {
        write_i32_le(payload.data(), *account_id);
        payload[6] = 1;
        payload[7] = 1;
        static constexpr std::string_view kRole = "anonymous_account";
        std::memcpy(payload.data() + 8, kRole.data(), kRole.size());
    }
    check_utf8_no_nul(action, 63, "MFA action name too long");
    std::memcpy(payload.data() + layouts::MfaChallengeActionOffset, action.data(), action.size());
    return Aeds::encode(FrameType::MfaChallengeResult, payload);
}

namespace {

std::vector<std::string> read_mfa_fields(std::span<const std::uint8_t> packet, std::span<const std::size_t> bounds) {
    using namespace wire;
    const std::size_t header = bounds.size() * 8;
    check_proto(packet.size() >= header + 4 && packet.size() + Aeds::HeaderSize <= limits::MaxMfaFrameBytes,
                "Invalid MFA AEDS payload.");
    auto blob = packet.subspan(header + 4);
    check_proto(read_i32_le(packet.data() + header) == static_cast<std::int32_t>(blob.size()),
                "Invalid MFA AEDS blob length.");
    std::vector<std::string> out(bounds.size());
    std::size_t pos = 0;
    for (std::size_t i = 0; i < bounds.size(); ++i) {
        std::int32_t off = read_i32_le(packet.data() + i * 8);
        std::int32_t len = read_i32_le(packet.data() + i * 8 + 4);
        check_proto(off >= 0 && len >= 0 && static_cast<std::size_t>(off) == pos &&
                    static_cast<std::size_t>(len) <= bounds[i] &&
                    static_cast<std::size_t>(len) <= blob.size() - pos,
                    "Invalid MFA AEDS field range.");
        auto s = blob.subspan(pos, static_cast<std::size_t>(len));
        check_proto(is_valid_utf8(s), "Invalid MFA UTF-8.");
        out[i].assign(reinterpret_cast<const char*>(s.data()), s.size());
        pos += static_cast<std::size_t>(len);
    }
    check_proto(pos == blob.size(), "Trailing MFA blob bytes.");
    return out;
}

} // namespace

std::string decode_mfa_single_field_frame(std::span<const std::uint8_t> frame, wire::FrameType expected_type, std::size_t max_bytes) {
    std::array<std::size_t, 1> bounds = {max_bytes};
    return read_mfa_fields(wire::Aeds::decode(frame, expected_type), bounds)[0];
}

MfaAttemptInput decode_mfa_challenge_verify_frame(std::span<const std::uint8_t> frame) {
    std::array<std::size_t, 4> bounds = {64, 64, 6, 40};
    auto f = read_mfa_fields(wire::Aeds::decode(frame, wire::FrameType::MfaChallengeVerifyRequest), bounds);
    return MfaAttemptInput{std::move(f[0]), std::move(f[1]), std::move(f[2]), std::move(f[3])};
}

std::vector<std::uint8_t> encode_pow_challenge_frame(
    std::string_view salt_hex,
    std::int32_t difficulty_bits,
    std::int64_t issued_at_ms,
    std::string_view signature_hex) {
    using namespace wire;
    check_utf8_no_nul(salt_hex, layouts::PowChallengeSaltBytes, "PoW salt exceeds fixed field");
    check_utf8_no_nul(signature_hex, layouts::PowChallengeBytes - layouts::PowChallengeSignatureOffset,
                      "PoW signature exceeds fixed field");
    std::array<std::uint8_t, layouts::PowChallengeBytes> body{};
    std::memcpy(body.data(), salt_hex.data(), salt_hex.size());
    write_i32_le(body.data() + layouts::PowChallengeSaltBytes, difficulty_bits);
    write_i64_le(body.data() + layouts::PowChallengeTimestampOffset, issued_at_ms);
    std::memcpy(body.data() + layouts::PowChallengeSignatureOffset, signature_hex.data(), signature_hex.size());
    return Aeds::encode(FrameType::PowChallenge, body);
}

PowProofInput decode_pow_proof_header(std::string_view raw_header) {
    using namespace wire;
    check_proto(!raw_header.empty() && raw_header.size() <= limits::PowProofHeaderChars, "Invalid FPOW proof encoding");
    auto decoded_opt = base64_decode(raw_header, false, true);
    check_proto(decoded_opt.has_value(), "Invalid FPOW base64");
    const auto& bytes = *decoded_opt;
    check_proto(base64_encode(bytes, false, true) == raw_header, "Non-canonical FPOW base64");
    check_proto(bytes.size() >= layouts::PowProofHeaderBytes &&
                bytes[0] == 'F' && bytes[1] == 'P' && bytes[2] == 'O' && bytes[3] == 'W' && bytes[4] == 1,
                "Invalid FPOW magic");

    std::size_t off = layouts::PowProofHeaderBytes;
    auto read_txt = [&](std::size_t max_len) -> std::string {
        check_proto(bytes.size() - off >= 2, "Truncated FPOW field");
        std::uint16_t sz = read_u16_le(bytes.data() + off);
        off += 2;
        check_proto(sz > 0 && sz <= max_len && bytes.size() - off >= sz, "Invalid FPOW field length");
        auto sp = std::span<const std::uint8_t>(bytes.data() + off, sz);
        off += sz;
        check_proto(is_valid_utf8(sp), "Invalid FPOW UTF-8");
        return std::string(reinterpret_cast<const char*>(sp.data()), sz);
    };

    PowProofInput out;
    out.difficulty = read_i32_le(bytes.data() + 5);
    out.timestamp_ms = read_i64_le(bytes.data() + 9);
    out.salt = read_txt(128);
    out.nonce = read_txt(64);
    out.signature = read_txt(128);
    out.client_nonce = read_txt(256);
    check_proto(off == bytes.size(), "Trailing FPOW proof bytes");
    return out;
}

namespace {

std::vector<std::uint8_t> encode_comment_author_blob(const CommentAuthorWireView& a) {
    std::array<std::string_view, 4> strs = {a.display_name, a.display_language, "", a.scope_label};
    std::size_t total_str = 0;
    for (auto s : strs) total_str += s.size();
    std::vector<std::uint8_t> out(36 + total_str, 0);
    out[0] = a.mode;
    std::int32_t offset = 0;
    for (std::size_t i = 0; i < 4; ++i) {
        write_slice(out.data() + 4 + i * 8, out.data() + 36, strs[i], offset);
    }
    return out;
}

void write_comment_node(wire::Writer& w, const CommentNodeWireView& node, bool flat_reply = false) {
    auto author_bytes = encode_comment_author_blob(node.author);
    std::vector<std::uint8_t> reply_bytes;
    if (node.reply_to_author.has_value()) {
        reply_bytes = encode_comment_author_blob(*node.reply_to_author);
    }
    const auto content_span = std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(node.content.data()), node.content.size());

    w.i64(node.id).i64(node.parent_id.value_or(0)).i64(node.root_id);
    if (flat_reply) w.i32(0);
    w.i64(node.reply_to_id.value_or(0)).i32(node.depth);
    if (!flat_reply) w.i32(node.child_count);
    w.boolean(node.is_deleted)
     .boolean(!flat_reply && node.has_more_children)
     .boolean(node.is_edited)
     .u8(0)
     .i64(node.created_at_ms)
     .i32(0)
     .i32(static_cast<std::int32_t>(content_span.size()))
     .i32(static_cast<std::int32_t>(content_span.size() + author_bytes.size() + reply_bytes.size() + 8))
     .fixed_bytes(content_span)
     .bytes(author_bytes)
     .bytes(reply_bytes);
}

} // namespace

std::vector<std::uint8_t> encode_comment_roots_frame(
    std::span<const CommentRootWireView> roots,
    std::optional<std::int64_t> next_cursor) {
    wire::Writer w;
    w.i64(next_cursor.value_or(0)).boolean(next_cursor.has_value()).i32(static_cast<std::int32_t>(roots.size()));
    for (const auto& r : roots) {
        write_comment_node(w, r.node, false);
        w.i32(static_cast<std::int32_t>(r.children.size()));
        for (const auto& ch : r.children) write_comment_node(w, ch, false);
    }
    return wire::Aeds::encode(wire::FrameType::CommentTreeRootCursor, w.written());
}

std::vector<std::uint8_t> encode_comment_children_frame(
    std::int64_t parent_id,
    std::int64_t root_id,
    std::span<const CommentNodeWireView> children,
    std::optional<std::int64_t> next_cursor) {
    wire::Writer w;
    w.i64(parent_id).i64(root_id).i64(next_cursor.value_or(0))
     .i32(static_cast<std::int32_t>(children.size())).i32(next_cursor.has_value() ? 1 : 0);
    for (const auto& ch : children) write_comment_node(w, ch, false);
    return wire::Aeds::encode(wire::FrameType::CommentChildCursor, w.written());
}

std::vector<std::uint8_t> encode_comment_context_frame(
    const std::optional<CommentNodeWireView>& target,
    std::span<const CommentNodeWireView> ancestors,
    std::span<const CommentNodeWireView> siblings,
    bool has_previous,
    bool has_next) {
    wire::Writer w;
    w.i64(target ? target->id : 0)
     .i64(target ? target->root_id : 0)
     .i32(static_cast<std::int32_t>(ancestors.size()))
     .i32(static_cast<std::int32_t>(siblings.size()))
     .boolean(!target.has_value())
     .boolean(target.has_value())
     .boolean(has_previous)
     .boolean(has_next)
     .i32(0);
    for (const auto& anc : ancestors) write_comment_node(w, anc, false);
    if (target) write_comment_node(w, *target, false);
    for (const auto& sib : siblings) write_comment_node(w, sib, false);
    return wire::Aeds::encode(wire::FrameType::CommentPermalinkContext, w.written());
}

std::vector<std::uint8_t> encode_comment_thread_frame(
    std::int64_t root_id,
    std::span<const CommentNodeWireView> replies,
    std::optional<std::int64_t> next_cursor) {
    wire::Writer w;
    w.i64(root_id).i64(next_cursor.value_or(0)).boolean(next_cursor.has_value()).i32(static_cast<std::int32_t>(replies.size()));
    for (const auto& r : replies) write_comment_node(w, r, true);
    return wire::Aeds::encode(wire::FrameType::CommentThreadReplyCursor, w.written());
}

namespace {

class InboxPodWriter {
public:
    InboxPodWriter& i32(std::int32_t v) { head_.i32(v); return *this; }
    InboxPodWriter& i64(std::int64_t v) { head_.i64(v); return *this; }
    InboxPodWriter& boolean(bool v) { head_.boolean(v); return *this; }
    InboxPodWriter& pad(std::size_t n) {
        for (std::size_t i = 0; i < n; ++i) head_.u8(0);
        return *this;
    }
    InboxPodWriter& fixed_bytes(std::string_view s) {
        head_.fixed_bytes(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(s.data()), s.size()));
        return *this;
    }
    InboxPodWriter& text(std::string_view s, std::size_t limit) {
        check_proto(s.size() <= limit && is_valid_utf8(s), "Invalid inbox text");
        head_.i32(static_cast<std::int32_t>(arena_.size()));
        head_.i32(static_cast<std::int32_t>(s.size()));
        if (!s.empty()) {
            const auto* p = reinterpret_cast<const std::uint8_t*>(s.data());
            arena_.insert(arena_.end(), p, p + s.size());
        }
        return *this;
    }
    std::vector<std::uint8_t> finish(wire::FrameType type) {
        head_.i32(static_cast<std::int32_t>(arena_.size()));
        return wire::Aeds::encode(type, head_.written(), arena_);
    }
private:
    wire::Writer head_;
    std::vector<std::uint8_t> arena_;
};

std::span<const std::uint8_t> read_inbox_arena(std::span<const std::uint8_t> payload, std::size_t header_bytes) {
    check_proto(payload.size() >= header_bytes + 4, "Invalid inbox AEDS payload");
    std::int32_t arena_len = read_i32_le(payload.data() + header_bytes);
    check_proto(arena_len >= 0 && static_cast<std::size_t>(arena_len) == payload.size() - header_bytes - 4,
                "Invalid inbox AEDS arena length");
    return payload.subspan(header_bytes + 4);
}

std::string read_inbox_slice(const std::uint8_t* slice_ptr, std::span<const std::uint8_t> arena, std::size_t limit) {
    std::int32_t off = read_i32_le(slice_ptr);
    std::int32_t len = read_i32_le(slice_ptr + 4);
    check_proto(off >= 0 && len >= 0 && static_cast<std::size_t>(len) <= limit &&
                static_cast<std::size_t>(off) <= arena.size() - static_cast<std::size_t>(len),
                "Invalid inbox slice");
    auto s = arena.subspan(static_cast<std::size_t>(off), static_cast<std::size_t>(len));
    check_proto(is_valid_utf8(s), "Invalid inbox UTF-8");
    return std::string(reinterpret_cast<const char*>(s.data()), s.size());
}

void write_inbox_msg(InboxPodWriter& w, const InboxMessageWireItem& m) {
    check_proto(m.id > 0 && m.conversation_id > 0 && m.sender >= 0 && m.sender <= 2, "Invalid inbox message");
    bool has_name = !m.name.empty();
    w.i64(m.id).i64(m.conversation_id).i32(m.sender).i64(m.created_at_ms)
     .boolean(has_name).boolean(m.replayed).pad(2)
     .text(m.name, 640).text(m.body, 16000);
}

} // namespace

std::pair<std::string, std::string> decode_inbox_create_frame(std::span<const std::uint8_t> frame) {
    check_proto(frame.size() <= 20 * 1024, "Inbox frame exceeds limit");
    auto payload = wire::Aeds::decode(frame, wire::FrameType::ConversationCreateRequest);
    auto arena = read_inbox_arena(payload, 16);
    return {read_inbox_slice(payload.data(), arena, 640), read_inbox_slice(payload.data() + 8, arena, 16000)};
}

std::pair<std::int64_t, std::string> decode_inbox_reply_frame(std::span<const std::uint8_t> frame) {
    check_proto(frame.size() <= 20 * 1024, "Inbox frame exceeds limit");
    auto payload = wire::Aeds::decode(frame, wire::FrameType::AccountConversationReplyRequest);
    auto arena = read_inbox_arena(payload, 16);
    std::int64_t read_through = read_i64_le(payload.data());
    check_proto(read_through > 0, "Invalid inbox read-through message ID");
    return {read_through, read_inbox_slice(payload.data() + 8, arena, 16000)};
}

std::int64_t decode_inbox_read_frame(std::span<const std::uint8_t> frame) {
    check_proto(frame.size() <= 20 * 1024, "Inbox frame exceeds limit");
    auto payload = wire::Aeds::decode(frame, wire::FrameType::ConversationReadRequest);
    check_proto(payload.size() == 8, "Invalid inbox read payload size");
    std::int64_t pos = read_i64_le(payload.data());
    check_proto(pos > 0, "Invalid inbox read position");
    return pos;
}

std::string decode_admin_inbox_reply_frame(std::span<const std::uint8_t> frame) {
    check_proto(frame.size() <= 20 * 1024, "Inbox frame exceeds limit");
    auto payload = wire::Aeds::decode(frame, wire::FrameType::ConversationReplyRequest);
    auto arena = read_inbox_arena(payload, 8);
    return read_inbox_slice(payload.data(), arena, 16000);
}

std::pair<std::int32_t, std::string> decode_admin_inbox_status_frame(std::span<const std::uint8_t> frame) {
    check_proto(frame.size() <= wire::Aeds::HeaderSize + 16 + 1024, "Inbox status frame exceeds limit");
    auto payload = wire::Aeds::decode(frame, wire::FrameType::ConversationStatusRequest);
    auto arena = read_inbox_arena(payload, 12);
    std::int32_t target = read_i32_le(payload.data());
    check_proto(target >= 0 && target <= 2, "Invalid inbox status target");
    return {target, read_inbox_slice(payload.data() + 4, arena, 1024)};
}

std::vector<std::uint8_t> encode_inbox_list_frame(
    std::span<const InboxListWireItem> items,
    std::int32_t total,
    std::string_view next_cursor) {
    check_proto(items.size() <= 50 && total >= static_cast<std::int32_t>(items.size()), "Invalid inbox list counts");
    InboxPodWriter w;
    if (!next_cursor.empty()) {
        check_proto(next_cursor.size() == 32, "Invalid inbox list cursor");
        w.i32(0x4D534743).i32(1).boolean(true).i32(32).fixed_bytes(next_cursor);
    }
    w.i32(total).i32(static_cast<std::int32_t>(items.size()));
    for (const auto& item : items) {
        check_proto(item.id > 0 && item.status >= 0 && item.status <= 2 && item.unread_count >= 0, "Invalid inbox item");
        w.i64(item.id).i32(item.status).i32(item.unread_count)
         .i64(item.last_message_at_ms).i64(item.updated_at_ms)
         .boolean(item.is_system).boolean(item.can_reply).boolean(item.last_message.has_value()).pad(1)
         .text(item.subject, 640);
        if (item.last_message.has_value()) {
            const auto& lm = *item.last_message;
            w.i32(lm.sender).i64(lm.created_at_ms).boolean(!lm.name.empty()).pad(3)
             .text(lm.name, 640).text(lm.body, 16000);
        } else {
            w.pad(32);
        }
    }
    return w.finish(wire::FrameType::ConversationList);
}

std::vector<std::uint8_t> encode_inbox_detail_frame(
    const InboxDetailWireItem& d,
    bool create_response) {
    check_proto(d.id > 0 && d.status >= 0 && d.status <= 2 && d.unread_count >= 0 &&
                d.read_snapshot > 0 && d.messages.size() <= 100,
                "Invalid inbox detail");
    InboxPodWriter w;
    w.i64(d.id).i32(d.status).i32(d.unread_count).i64(d.last_message_at_ms).i64(d.read_snapshot);
    if (!create_response) w.i64(d.previous_read.value_or(0));
    w.boolean(d.is_system)
     .boolean(d.can_reply)
     .boolean(create_response ? d.replayed : d.previous_read.has_value())
     .pad(1)
     .text(d.subject, 640)
     .i32(static_cast<std::int32_t>(d.messages.size()));
    for (const auto& m : d.messages) write_inbox_msg(w, m);
    return w.finish(create_response ? wire::FrameType::ConversationDetailV2 : wire::FrameType::ConversationDetailV3);
}

std::vector<std::uint8_t> encode_inbox_message_frame(const InboxMessageWireItem& msg) {
    InboxPodWriter w;
    write_inbox_msg(w, msg);
    return w.finish(wire::FrameType::ConversationMessage);
}

std::vector<std::uint8_t> encode_admin_inbox_status_result_frame(std::int32_t previous_status, std::int32_t current_status) {
    check_proto(previous_status >= 0 && previous_status <= 2 && current_status >= 0 && current_status <= 2,
                "Invalid inbox status");
    std::array<std::uint8_t, 12> payload{};
    write_i32_le(payload.data(), previous_status);
    write_i32_le(payload.data() + 4, current_status);
    payload[8] = (previous_status == current_status) ? 1 : 0;
    return wire::Aeds::encode(wire::FrameType::ConversationStatusMutationResult, payload);
}

std::vector<std::uint8_t> encode_inbox_replay_frame(
    std::int64_t next_sequence,
    bool has_more,
    bool requires_resync,
    std::span<const InboxReplayWireEvent> events) {
    using namespace wire;
    check_proto(next_sequence >= 0 && events.size() <= limits::InboxReplayMaxEvents &&
                (!has_more || !events.empty()) &&
                (!requires_resync || (!has_more && events.empty())),
                "Invalid private inbox replay page.");
    std::vector<std::uint8_t> payload(layouts::InboxReplayHeaderBytes + events.size() * layouts::InboxReplayEventBytes, 0);
    payload[0] = static_cast<std::uint8_t>(layouts::InboxReplayVersion);
    payload[1] = static_cast<std::uint8_t>((has_more ? layouts::InboxReplayHasMore : 0) |
                                           (requires_resync ? layouts::InboxReplayRequiresResync : 0));
    write_i32_le(payload.data() + 4, static_cast<std::int32_t>(events.size()));
    write_i64_le(payload.data() + 8, next_sequence);

    for (std::size_t i = 0; i < events.size(); ++i) {
        const auto& ev = events[i];
        std::uint8_t* dst = payload.data() + layouts::InboxReplayHeaderBytes + i * layouts::InboxReplayEventBytes;
        write_i64_le(dst + 0, ev.sequence);
        write_i32_le(dst + 8, ev.kind);
        write_i64_le(dst + 12, ev.conversation_id);
        write_i64_le(dst + 20, ev.message_id);
        write_i64_le(dst + 28, ev.occurred_at_ms);
    }
    return Aeds::encode(FrameType::InboxReplay, payload);
}

std::array<std::uint8_t, 32> compute_article_canonical_sha256(
    std::int32_t article_id,
    std::int64_t revision,
    std::int64_t published_at_ms,
    std::string_view title,
    std::string_view summary,
    std::string_view body_markdown,
    std::int32_t category_id,
    std::span<const std::int32_t> sorted_tag_ids) {
    crypto::Sha256 sha;
    static constexpr std::string_view kDomain = "fsusblog-article-canonical-v3\0";
    sha.update(kDomain);

    std::uint8_t nums[28];
    write_i32_le(nums + 0, article_id);
    write_i64_le(nums + 4, revision);
    write_i64_le(nums + 12, published_at_ms);
    write_i32_le(nums + 20, category_id);
    write_i32_le(nums + 24, static_cast<std::int32_t>(sorted_tag_ids.size()));
    sha.update(nums);

    for (std::int32_t tid : sorted_tag_ids) {
        std::uint8_t tb[4];
        write_i32_le(tb, tid);
        sha.update(tb);
    }

    auto update_len_str = [&](std::string_view s) {
        std::uint8_t lb[4];
        write_u32_le(lb, static_cast<std::uint32_t>(s.size()));
        sha.update(lb);
        sha.update(s);
    };
    update_len_str(title);
    update_len_str(summary);
    update_len_str(body_markdown);
    return sha.finalize();
}

std::array<std::uint8_t, 32> compute_merkle_root(std::span<const std::array<std::uint8_t, 32>> leaves) {
    if (leaves.empty()) {
        return crypto::Sha256::hash(std::string_view("fsusblog-merkle-empty-v2"));
    }
    std::vector<std::array<std::uint8_t, 32>> level;
    level.reserve(leaves.size());
    for (const auto& leaf : leaves) {
        crypto::Sha256 s;
        std::uint8_t prefix = 0x00;
        s.update(std::span<const std::uint8_t>(&prefix, 1));
        s.update(leaf);
        level.push_back(s.finalize());
    }
    while (level.size() > 1) {
        std::vector<std::array<std::uint8_t, 32>> next;
        next.reserve((level.size() + 1) / 2);
        for (std::size_t i = 0; i < level.size(); i += 2) {
            if (i + 1 < level.size()) {
                crypto::Sha256 s;
                std::uint8_t prefix = 0x01;
                s.update(std::span<const std::uint8_t>(&prefix, 1));
                s.update(level[i]);
                s.update(level[i + 1]);
                next.push_back(s.finalize());
            } else {
                next.push_back(level[i]);
            }
        }
        level = std::move(next);
    }
    return level[0];
}

namespace {
void write_site_passkey_row(wire::Writer& w, const SitePasskeyRow& row, bool expect_current) {
    if (row.created_at_ms <= 0 || !is_valid_unix_ms(row.created_at_ms) ||
        (row.last_used_at_ms && (*row.last_used_at_ms <= 0 || !is_valid_unix_ms(*row.last_used_at_ms))) ||
        (row.backed_up && !row.backup_eligible) || (row.current != expect_current)) {
        throw ProtocolError("Invalid site Passkey row.");
    }
    w.i64(row.created_at_ms);
    w.i64(row.last_used_at_ms.value_or(0));
    w.boolean(row.backup_eligible).boolean(row.backed_up).boolean(row.current);
}
} // namespace

std::vector<std::uint8_t> encode_site_passkeys_frame(std::span<const SitePasskeyRow> rows) {
    if (rows.empty() || rows.size() > wire::limits::SitePasskeyListSize) {
        throw ProtocolError("Invalid site Passkey list.");
    }
    wire::Writer w = wire::Writer::for_aeds_frame(4 + rows.size() * 24);
    w.i32(static_cast<std::int32_t>(rows.size()));
    for (std::size_t i = 0; i < rows.size(); ++i) {
        write_site_passkey_row(w, rows[i], i == 0);
    }
    return wire::Aeds::seal_writer(std::move(w), wire::FrameType::SitePasskeys);
}

std::vector<std::uint8_t> encode_site_passkey_management_frame(std::span<const SitePasskeyManagedRow> rows) {
    if (rows.empty() || rows.size() > wire::limits::SitePasskeyListSize) {
        throw ProtocolError("Invalid site Passkey management list.");
    }
    wire::Writer w = wire::Writer::for_aeds_frame(4 + rows.size() * 80);
    w.i32(static_cast<std::int32_t>(rows.size()));
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const auto& row = rows[i];
        auto ref_bytes = from_hex(row.reference_hex, true);
        if (!ref_bytes || ref_bytes->size() != wire::limits::SitePasskeyReferenceBytes || row.revision < 0) {
            throw ProtocolError("Invalid managed site Passkey row.");
        }
        w.fixed_bytes(*ref_bytes).i64(row.revision).text(row.name, wire::limits::SitePasskeyNameBytes);
        write_site_passkey_row(w, row.metadata, i == 0);
    }
    return wire::Aeds::seal_writer(std::move(w), wire::FrameType::SitePasskeyManagement);
}

SitePasskeyRenameInput decode_site_passkey_rename_frame(std::span<const std::uint8_t> frame) {
    if (frame.size() > wire::limits::MaxSitePasskeyRenameFrameBytes) {
        throw ProtocolError("Site Passkey rename frame exceeds size limit.");
    }
    auto pay = wire::Aeds::decode(frame, wire::FrameType::SitePasskeyRename);
    wire::Reader r(pay);
    SitePasskeyRenameInput out;
    out.reference_hex = to_lower_hex(r.fixed_bytes(wire::limits::SitePasskeyReferenceBytes));
    out.expected_revision = r.i64();
    out.name = r.text(wire::limits::SitePasskeyNameBytes);
    r.finish();
    if (out.expected_revision < 0 || out.name.empty() || utf8_codepoints(out.name) > wire::limits::SitePasskeyNameChars) {
        throw ProtocolError("Invalid site Passkey rename payload.");
    }
    return out;
}

SitePasskeyRemoveInput decode_site_passkey_remove_frame(std::span<const std::uint8_t> frame) {
    if (frame.size() > wire::limits::MaxSitePasskeyRemoveFrameBytes) {
        throw ProtocolError("Site Passkey remove frame exceeds size limit.");
    }
    auto pay = wire::Aeds::decode(frame, wire::FrameType::SitePasskeyRemove);
    wire::Reader r(pay);
    SitePasskeyRemoveInput out;
    out.reference_hex = to_lower_hex(r.fixed_bytes(wire::limits::SitePasskeyReferenceBytes));
    out.expected_revision = r.i64();
    r.finish();
    if (out.expected_revision < 0) {
        throw ProtocolError("Invalid site Passkey remove payload.");
    }
    return out;
}

} // namespace fsus::contracts
