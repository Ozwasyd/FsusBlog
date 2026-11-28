module fsus.wire.generated;

import std;
import fsus.types;

namespace fsus::wire {

namespace {

inline void check(bool cond, std::string_view msg) {
    if (!cond) throw ProtocolError(msg);
}

inline void check_no_nul(std::string_view s, std::string_view msg = "AEDS text must not contain NUL bytes.") {
    check(!s.contains('\0') && is_valid_utf8(s), msg);
}

inline void check_non_empty_trimmed(std::string_view s, std::string_view msg) {
    check(!s.empty() && !s.contains('\0') && is_valid_utf8(s), msg);
    check(s.front() != ' ' && s.back() != ' ' && s.front() != '\t' && s.back() != '\t', msg);
}

inline void check_admin_handle(std::string_view h) {
    check(!h.empty() && h.size() <= 64, "Invalid administrator handle length.");
    check(h[0] >= 'a' && h[0] <= 'z', "Invalid administrator handle prefix.");
    for (char c : h) {
        bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-';
        check(ok, "Invalid administrator handle character.");
    }
}

inline void check_site_slug(std::string_view slug) {
    check(!slug.empty() && slug.size() <= limits::AdminSitePageSlugBytes, "Invalid site page slug.");
    for (char c : slug) {
        check(c >= 'a' && c <= 'z', "Invalid site page slug character.");
    }
}

inline void check_hex64_or_empty(std::string_view d, bool allow_empty) {
    if (allow_empty && d.empty()) return;
    check(is_lower_hex(d, 64), "Expected lowercase 64-char SHA-256 hex digest.");
}

inline void check_tabs(std::span<const std::int32_t> tabs, std::int32_t active_id) {
    std::unordered_set<std::int32_t> seen;
    seen.reserve(tabs.size());
    bool found_active = (active_id == 0);
    for (std::int32_t id : tabs) {
        check(id > 0, "Workspace tab article ID must be positive.");
        check(seen.insert(id).second, "Duplicate workspace tab article ID.");
        if (id == active_id) found_active = true;
    }
    if (tabs.empty()) {
        check(active_id == 0, "Empty workspace tab list must have activeArticleId == 0.");
    } else {
        check(found_active, "Active workspace article must belong to tabs.");
    }
}

// Validate UTF-16 highlight indices against UTF-8 snippet without splitting surrogate pairs
inline void validate_snippet_highlights_utf16(std::string_view snippet_utf8, std::span<const PublicSearchHighlight> highlights) {
    // Build cumulative UTF-16 code unit boundary set
    std::vector<bool> valid_utf16_boundary;
    std::size_t u16_pos = 0;
    valid_utf16_boundary.push_back(true);
    std::size_t i = 0;
    while (i < snippet_utf8.size()) {
        auto b = static_cast<std::uint8_t>(snippet_utf8[i]);
        if (b < 0x80) {
            ++i;
            ++u16_pos;
            valid_utf16_boundary.push_back(true);
        } else if ((b & 0xE0) == 0xC0) {
            i += 2;
            ++u16_pos;
            valid_utf16_boundary.push_back(true);
        } else if ((b & 0xF0) == 0xE0) {
            i += 3;
            ++u16_pos;
            valid_utf16_boundary.push_back(true);
        } else {
            i += 4;
            // Surrogate pair: u16_pos+1 is between high & low surrogate (invalid boundary!)
            valid_utf16_boundary.push_back(false);
            valid_utf16_boundary.push_back(true);
            u16_pos += 2;
        }
    }

    std::int32_t prev_end = 0;
    const auto total_u16 = static_cast<std::int32_t>(u16_pos);
    for (const auto& h : highlights) {
        check(h.start >= prev_end && h.end > h.start && h.end <= total_u16,
              "Invalid or overlapping public search highlight range.");
        check(valid_utf16_boundary[static_cast<std::size_t>(h.start)] &&
              valid_utf16_boundary[static_cast<std::size_t>(h.end)],
              "Public search highlight range splits a UTF-16 surrogate pair.");
        prev_end = h.end;
    }
}

} // namespace

void validate_record(const RecoveryKeyOperation& v) {
    check(v.operation >= 1 && v.operation <= 4, "Invalid recovery key operation.");
}

void validate_record(const RecoveryKeyIssued& v) {
    check(!v.key.empty() && !v.key.contains('\0'), "Invalid issued recovery key.");
    check(v.version > 0 && is_valid_unix_ms(v.created_at), "Invalid recovery key coordinates.");
}

void validate_record(const RecoveryKeyStatus&) {}

void validate_record(const RecoveryKeyVerify& v) {
    check(!v.key.empty() && !v.key.contains('\0'), "Invalid recovery key input.");
}

void validate_record(const AdminModerationClaimRequest& v) {
    check(v.article_id > 0 && v.comment_id > 0, "Invalid comment moderation claim coordinates.");
}

void validate_record(const AdminModerationClaim& v) {
    check(v.article_id > 0 && v.comment_id > 0 && v.comment_version > 0, "Invalid moderation claim target.");
    check(v.claim_token.size() == limits::AdminModerationClaimTokenBytes && is_base64url_chars(v.claim_token),
          "Invalid moderation claim token.");
    check(v.claim_generation > 0 && v.claim_version > 0 && is_valid_unix_ms(v.expires_at),
          "Invalid moderation claim metadata.");
}

void validate_record(const AdminModerationDecision& v) {
    check(v.article_id > 0 && v.comment_id > 0 && v.comment_version > 0, "Invalid moderation decision target.");
    check(v.expected_status >= 0 && v.decision >= 0, "Invalid moderation decision status.");
    check_no_nul(v.reason);
    check(v.claim_token.size() == limits::AdminModerationClaimTokenBytes && is_base64url_chars(v.claim_token),
          "Invalid moderation claim token.");
    check(v.claim_generation > 0 && v.claim_version > 0, "Invalid moderation claim witness.");
}

void validate_record(const AdminModerationIntent& v) {
    check(v.article_id > 0 && v.comment_id > 0, "Invalid moderation intent target.");
    check(v.expected_status >= 0 && v.decision >= 0, "Invalid moderation intent status.");
    check_no_nul(v.reason);
}

void validate_record(const AdminSessionSnapshot& v) {
    check_admin_handle(v.handle);
    check(v.generation > 0 && is_valid_unix_ms(v.expires_at), "Invalid admin session coordinates.");
}

void validate_record(const AdminOperationsStatus& v) {
    check(v.publication_watermark >= 0 && v.pending_publication_events >= 0, "Invalid operations watermark.");
    check(v.oldest_pending_at == 0 || is_valid_unix_ms(v.oldest_pending_at), "Invalid oldest pending timestamp.");
}

void validate_record(const AdminRiskReadiness& v) {
    check(v.public_read_mode >= 0 && v.root_write_mode >= 0 && v.reply_write_mode >= 0 &&
          v.forwarding_mode >= 0 && v.dynamic_risk >= 0 && v.strong_anonymous >= 0,
          "Invalid risk readiness mode.");
}

void validate_record(const AdminRootCommentPowPolicy& v) {
    check(v.generation >= 0, "Invalid root comment PoW generation.");
    check_hex64_or_empty(v.digest, v.generation == 0);
    check(v.proof_seconds >= 0 && v.previous_seconds >= 0, "Invalid root comment PoW seconds.");
}

void validate_record(const AdminRootCommentPowCommand& v) {
    check(v.expected_generation >= 0, "Invalid expected root comment PoW generation.");
    check_hex64_or_empty(v.expected_digest, v.expected_generation == 0);
    check(v.rollback || v.proof_seconds >= static_cast<std::int32_t>(limits::RootCommentPowMinSeconds) || v.proof_seconds == 0,
          "Invalid root comment PoW seconds.");
}

void validate_record(const AdminClusterStatus& v) {
    check(v.mode >= 0 && !v.instance_id.is_empty(), "Invalid cluster status identity.");
    check_no_nul(v.node_id);
    check_no_nul(v.build_version);
    check(is_valid_unix_ms(v.started_at) && is_valid_unix_ms(v.observed_at) && v.lease_age_ms >= 0,
          "Invalid cluster timestamps.");
}

void validate_record(const AdminSignInHistorySnapshot& v) {
    check(v.generation > 0, "Invalid admin sign-in history generation.");
    for (const auto& item : v.sign_ins) {
        check(is_valid_unix_ms(item.started_at) && is_valid_unix_ms(item.expires_at), "Invalid sign-in timestamps.");
        check(item.ended_at == 0 || is_valid_unix_ms(item.ended_at), "Invalid sign-in ended timestamp.");
    }
}

void validate_record(const AdminReaderAccountPage& v) {
    check(v.total >= 0 && v.enabled_total >= 0 && v.disabled_total >= 0, "Invalid reader account totals.");
    check(v.enabled_total + v.disabled_total == v.total, "Reader account totals do not add up.");
    if (!v.has_more) {
        check(v.next_cursor_account_id == 0 && v.next_cursor_user_id.is_empty(), "Unexpected reader page cursor.");
    } else {
        check(v.next_cursor_account_id > 0 && !v.next_cursor_user_id.is_empty(), "Missing reader page cursor.");
    }
    for (const auto& item : v.items) {
        check(!item.user_id.is_empty() && item.account_id >= 0 && item.generation > 0, "Invalid reader account item.");
        check_no_nul(item.name);
        check_no_nul(item.display_name);
        check_no_nul(item.last_governance_actor);
        check_no_nul(item.last_governance_reason);
    }
}

void validate_record(const AdminReaderStatusCommand& v) {
    check(!v.user_id.is_empty() && !v.idempotency_key.is_empty() && v.expected_generation > 0,
          "Invalid admin reader status command.");
    check(!v.reason.empty() && utf8_codepoints(v.reason) <= limits::AdminReaderReasonChars, "Invalid governance reason.");
    check_no_nul(v.reason);
}

void validate_record(const AdminReaderStatusReceipt& v) {
    check(!v.user_id.is_empty() && v.generation > 0 && v.revoked_session_count >= 0 && is_valid_unix_ms(v.happened_at_unix_ms),
          "Invalid admin reader status receipt.");
}

void validate_record(const SiteDisplayNameState& v) {
    check_no_nul(v.display_name);
    check(utf8_codepoints(v.display_name) <= limits::SiteDisplayNameChars, "Display name exceeds character limit.");
}

void validate_record(const SiteDisplayNameCommand& v) {
    check_non_empty_trimmed(v.display_name, "Invalid display name.");
    check(utf8_codepoints(v.display_name) <= limits::SiteDisplayNameChars, "Display name exceeds character limit.");
}

void validate_record(const AdminHandleCommand& v) {
    check_admin_handle(v.expected_handle);
    check_admin_handle(v.new_handle);
    check(v.expected_handle != v.new_handle && !v.idempotency_key.is_empty(), "Invalid admin handle rename command.");
}

void validate_record(const AdminHandleReceipt& v) {
    check_admin_handle(v.handle);
    check(is_valid_unix_ms(v.happened_at_unix_ms), "Invalid admin handle receipt timestamp.");
}

void validate_record(const AdminArticleRollbackIntent& v) {
    check(v.article_id > 0 && v.expected_revision > 0 && v.expected_publication_id > 0 && v.source_revision > 0 &&
          v.source_revision < v.expected_revision && !v.idempotency_key.is_empty(),
          "Invalid admin article rollback intent.");
    check(utf8_codepoints(v.reason) >= 8 && utf8_codepoints(v.reason) <= 500, "Invalid rollback reason length.");
    check_no_nul(v.reason);
}

void validate_record(const AdminArticleRollbackPreview& v) {
    check(v.article_id > 0 && v.current_revision > 0 && v.source_revision > 0, "Invalid rollback preview.");
    check_no_nul(v.source_title);
}

void validate_record(const AdminArticleRollbackReceipt& v) {
    check(v.article_id > 0 && v.revision > 0 && v.source_revision > 0 && v.publication_id > 0 && v.publication_no > 0 &&
          is_valid_unix_ms(v.published_unix_ms),
          "Invalid rollback receipt.");
}

void validate_record(const AdminArticleDraftRollbackIntent& v) {
    check(v.article_id > 0 && v.expected_revision > 0 && v.expected_publication_id > 0 && v.source_revision > 0 &&
          !v.idempotency_key.is_empty(),
          "Invalid draft rollback intent.");
    check_no_nul(v.reason);
}

void validate_record(const AdminArticleDraftRollbackReceipt& v) {
    check(v.article_id > 0 && v.revision > 0 && v.source_revision > 0 && is_valid_unix_ms(v.transitioned_unix_ms),
          "Invalid draft rollback receipt.");
}

void validate_record(const AdminArticleArchiveIntent& v) {
    check(v.article_id > 0 && v.expected_revision > 0 && v.source_revision > 0 && !v.idempotency_key.is_empty(),
          "Invalid archive intent.");
    check_no_nul(v.reason);
}

void validate_record(const AdminArticleArchiveReceipt& v) {
    check(v.article_id > 0 && v.revision > 0 && v.source_revision > 0 && is_valid_unix_ms(v.transitioned_unix_ms),
          "Invalid archive receipt.");
}

void validate_record(const AdminArticleArchivePreview& v) {
    check(v.article_id > 0 && v.revision > 0, "Invalid archive preview.");
    check_no_nul(v.title);
    check_no_nul(v.markdown);
}

void validate_record(const AdminArticleTrashRestoreIntent& v) {
    check(v.article_id > 0 && v.expected_revision > 0 && !v.idempotency_key.is_empty(), "Invalid trash restore intent.");
}

void validate_record(const AdminArticleTrashRestoreReceipt& v) {
    check(v.article_id > 0 && v.revision > 0, "Invalid trash restore receipt.");
}

void validate_record(const AdminArticleTrashPublicationPreview& v) {
    check(v.article_id > 0 && v.expected_revision > 0 && v.source_revision > 0 && v.source_publication_id > 0,
          "Invalid trash publication preview.");
    check_no_nul(v.title);
}

void validate_record(const AdminArticleTrashPublicationIntent& v) {
    check(v.article_id > 0 && v.expected_revision > 0 && v.source_revision > 0 && v.source_publication_id > 0 &&
          !v.idempotency_key.is_empty(),
          "Invalid trash publication intent.");
    check_no_nul(v.reason);
}

void validate_record(const AdminArticleTrashPublicationReceipt& v) {
    check(v.article_id > 0 && v.revision > 0 && v.source_revision > 0 && v.publication_id > 0,
          "Invalid trash publication receipt.");
}

void validate_record(const AdminSitePages& v) {
    check(v.configured_mask >= 0, "Invalid site pages mask.");
}

void validate_record(const AdminSitePageRevision& v) {
    check_site_slug(v.slug);
    check(v.revision >= 0, "Invalid site page revision.");
    check_hex64_or_empty(v.digest, v.revision == 0);
    check_no_nul(v.markdown);
}

void validate_record(const AdminSitePagePublish& v) {
    check_site_slug(v.slug);
    check(v.expected_revision >= 0, "Invalid site page expected revision.");
    check_hex64_or_empty(v.expected_digest, v.expected_revision == 0);
    check_no_nul(v.markdown);
    check(utf16_length(v.markdown) <= limits::PageContentChars, "Site page exceeds character limit.");
}

void validate_record(const AdminSiteConfigState& v) {
    check(v.revision >= 0, "Invalid site config revision.");
    check_hex64_or_empty(v.digest, v.revision == 0);
    check(v.region_mode == "global" || v.region_mode == "mainland-cn", "Invalid site compliance regionMode.");
    check(v.copyright_start_year >= 0 && v.copyright_start_year <= 9999, "Invalid copyright year.");
    check_no_nul(v.title);
    check_no_nul(v.description);
}

void validate_record(const AdminSiteConfigCommand& v) {
    check(v.expected_revision >= 0, "Invalid site config expected revision.");
    check_hex64_or_empty(v.expected_digest, v.expected_revision == 0);
    check(v.region_mode == "global" || v.region_mode == "mainland-cn", "Invalid site compliance regionMode.");
    check(v.copyright_start_year >= 0 && v.copyright_start_year <= 9999, "Invalid copyright year.");
    check_no_nul(v.title);
    check_no_nul(v.description);
}

void validate_record(const AuthoringWorkspaceSnapshot& v) {
    check(v.schema_version > 0 && v.revision >= 0 && v.skipped >= 0, "Invalid workspace snapshot.");
    check_tabs(v.tabs, v.active_article_id);
}

void validate_record(const AuthoringWorkspaceCommand& v) {
    check(v.schema_version > 0 && v.expected_revision >= 0, "Invalid workspace command.");
    check_tabs(v.tabs, v.active_article_id);
}

void validate_record(const AuthoringWorkspaceLayout& v) {
    check(v.schema_version > 0 && v.revision >= 0 && v.skipped >= 0, "Invalid workspace layout.");
    check_tabs(v.tabs, v.active_article_id);
}

void validate_record(const AuthoringWorkspaceLayoutCommand& v) {
    check(v.schema_version > 0 && v.expected_revision >= 0, "Invalid workspace layout command.");
    check_tabs(v.tabs, v.active_article_id);
}

void validate_record(const AuthoringWorkspaceGroups& v) {
    check(v.schema_version > 0 && v.revision >= 0 && v.skipped >= 0, "Invalid workspace groups.");
    check_tabs(v.tabs, v.active_article_id);
    check_tabs(v.secondary_tabs, v.secondary_active_article_id);
    check(v.focused_group == 0 || v.focused_group == 1, "Invalid workspace focused group.");
}

void validate_record(const AuthoringWorkspaceGroupsCommand& v) {
    check(v.schema_version > 0 && v.expected_revision >= 0, "Invalid workspace groups command.");
    check_tabs(v.tabs, v.active_article_id);
    check_tabs(v.secondary_tabs, v.secondary_active_article_id);
    check(v.focused_group == 0 || v.focused_group == 1, "Invalid workspace focused group.");
}

void validate_record(const AuthorRecentOpenCommand& v) {
    check(v.schema_version > 0 && v.expected_revision >= 0 && !v.request_id.is_empty() &&
          v.article_id > 0 && v.article_revision > 0,
          "Invalid recent-open command.");
}

void validate_record(const AuthorRecentOpenReceipt& v) {
    check(v.schema_version > 0 && v.revision > 0 && !v.request_id.is_empty() &&
          v.article_id > 0 && v.article_revision > 0 && is_valid_unix_ms(v.opened_at_unix_ms),
          "Invalid recent-open receipt.");
}

void validate_record(const AdminAppearanceState& v) {
    check(v.revision >= 0, "Invalid appearance revision.");
    check_hex64_or_empty(v.theme, true);
    check_hex64_or_empty(v.font, true);
    check_hex64_or_empty(v.previous_theme, true);
    check_hex64_or_empty(v.previous_font, true);
}

void validate_record(const AdminAppearanceCommand& v) {
    check(v.expected_revision >= 0, "Invalid appearance command revision.");
    check_hex64_or_empty(v.current_theme, true);
    check_hex64_or_empty(v.current_font, true);
    check_hex64_or_empty(v.theme, true);
    check_hex64_or_empty(v.font, true);
}

void validate_record(const AdminAppearanceFontDetail& v) {
    check(!v.id.empty() && !v.version.empty(), "Invalid appearance font identity.");
    check_hex64_or_empty(v.archive_digest, false);
    check_hex64_or_empty(v.face_digest, false);
    check(v.face_weight >= 100 && v.face_weight <= 900 && v.face_bytes > 0, "Invalid font face metrics.");
}

void validate_record(const DraftRecoveryScope& v) {
    check(!v.site_id.is_empty() && !v.user_id.is_empty(), "Invalid draft recovery scope.");
}

void validate_record(const PublicCommentEligibility& v) {
    check(v.article_id > 0 && v.publication > 0, "Invalid comment eligibility coordinates.");
    check_no_nul(v.display_name);
}

void validate_record(const CommentAuthorEditDetail& v) {
    check(v.article_id > 0 && v.publication > 0 && v.current_version > 0, "Invalid comment author edit detail.");
    check(!v.body.empty(), "Comment edit body cannot be empty.");
    check_no_nul(v.body);
}

void validate_record(const PublicCommentSubmission& v) {
    check(v.article_id > 0 && v.publication > 0 && !v.idempotency_key.is_empty(), "Invalid public comment submission.");
    check(!v.body.empty(), "Comment body cannot be empty.");
    check_no_nul(v.display_name);
    check_no_nul(v.body);
}

void validate_record(const PublicCommentReply& v) {
    check(v.article_id > 0 && v.publication > 0 && v.parent_id > 0 && !v.idempotency_key.is_empty(),
          "Invalid public comment reply.");
    check(!v.body.empty(), "Comment reply body cannot be empty.");
    check_no_nul(v.display_name);
    check_no_nul(v.body);
}

void validate_record(const PublicCommentSubmissionResult& v) {
    check(v.article_id > 0 && v.comment_id > 0 && v.moderation_status >= 0, "Invalid comment submission result.");
}

void validate_record(const SubscriptionPreferenceRequest& v) {
    check(!v.email.empty() && v.email.contains('@') && !v.email.contains('\0'), "Invalid subscription email.");
    check(v.channel == static_cast<std::int32_t>(layouts::SubscriptionRssChannel) ||
          v.channel == static_cast<std::int32_t>(layouts::SubscriptionEmailChannel),
          "Invalid subscription channel.");
}

void validate_record(const DraftTaxonomy& v) {
    check(v.id > 0 && v.revision > 0 && v.category_id >= 0, "Invalid draft taxonomy coordinates.");
    std::unordered_set<std::int32_t> seen;
    for (std::int32_t t : v.tag_ids) {
        check(t > 0 && seen.insert(t).second, "Invalid or duplicate draft taxonomy tag ID.");
    }
}

void validate_record(const TaxonomyAssignment& v) {
    check(v.id > 0 && v.expected_revision > 0 && !v.idempotency_key.is_empty() && v.category_id >= 0,
          "Invalid taxonomy assignment.");
    std::unordered_set<std::int32_t> seen;
    for (std::int32_t t : v.tag_ids) {
        check(t > 0 && seen.insert(t).second, "Invalid or duplicate assigned tag ID.");
    }
}

void validate_record(const SignIn& v) {
    check(!v.ticket.empty() && !v.ticket.contains('\0'), "Invalid sign-in ticket.");
}

void validate_record(const Session& v) {
    check(!v.name.empty() && v.generation > 0, "Invalid session record.");
    check_no_nul(v.name);
}

void validate_record(const Draft& v) {
    check(v.id > 0 && v.revision > 0, "Invalid draft coordinates.");
    check_no_nul(v.title);
    check_no_nul(v.body);
}

void validate_record(const DraftRollback& v) {
    check(v.id > 0 && v.expected_revision > 0 && v.source_revision > 0 && v.source_revision < v.expected_revision &&
          !v.idempotency_key.is_empty(),
          "Invalid draft rollback command.");
    check(utf8_codepoints(v.reason) >= 8 && utf8_codepoints(v.reason) <= 500, "Invalid draft rollback reason.");
    check_no_nul(v.reason);
}

void validate_record(const ArticleRightsPolicy& v) {
    check(v.id > 0 && v.revision > 0, "Invalid article rights policy coordinates.");
    check(v.copyright_year >= 0 && v.copyright_year <= 9999 &&
          v.max_excerpt_chars >= 0 && v.max_excerpt_chars <= 10000,
          "Invalid article rights bounds.");
    check_no_nul(v.license_type);
    check_no_nul(v.copyright_holder);
    check_no_nul(v.rights_statement);
    check_no_nul(v.attribution_template);
    check_no_nul(v.copy_policy);
}

void validate_record(const ArticleRightsCommand& v) {
    check(v.id > 0 && v.expected_revision > 0 && !v.idempotency_key.is_empty(), "Invalid article rights command.");
    check(v.copyright_year >= 0 && v.copyright_year <= 9999 &&
          v.max_excerpt_chars >= 0 && v.max_excerpt_chars <= 10000,
          "Invalid article rights command bounds.");
    check_no_nul(v.license_type);
    check_no_nul(v.copyright_holder);
    check_no_nul(v.rights_statement);
    check_no_nul(v.attribution_template);
    check_no_nul(v.copy_policy);
}

void validate_record(const ArticleSchedule& v) {
    check(v.id > 0 && v.revision > 0 && v.published_revision >= 0, "Invalid article schedule state.");
    check(v.due_unix_ms == 0 || is_valid_unix_ms(v.due_unix_ms), "Invalid article schedule due timestamp.");
}

void validate_record(const ArticleScheduleCommand& v) {
    check(v.id > 0 && v.expected_revision > 0 && !v.idempotency_key.is_empty(), "Invalid article schedule command.");
    check(v.due_unix_ms == 0 || is_valid_unix_ms(v.due_unix_ms), "Invalid article schedule due timestamp.");
}

void validate_record(const RevisionComparison& v) {
    check(v.id > 0 && v.revision > 0 && v.source_revision > 0, "Invalid revision comparison.");
    check_no_nul(v.title);
    check_no_nul(v.body);
    check_no_nul(v.source_title);
    check_no_nul(v.source_body);
}

void validate_record(const ArticleCommand& v) {
    check(v.id >= 0 && v.expected_revision >= 0 && !v.idempotency_key.is_empty(), "Invalid article command.");
    check((v.id == 0) == (v.expected_revision == 0), "New articles must use id=0 and expectedRevision=0.");
    check_no_nul(v.title);
    check_no_nul(v.body);
}

void validate_record(const ArticleBodyInsertionCommand& v) {
    check(v.id > 0 && v.expected_revision > 0 && !v.idempotency_key.is_empty(), "Invalid body insertion command.");
    check(v.offset >= 0 && v.length >= 0, "Invalid body insertion span.");
    check_no_nul(v.title);
    check_no_nul(v.body);
}

void validate_record(const DraftRevisionBodyInsertion& v) {
    check(v.id > 0 && v.revision > 0 && v.source_revision > 0, "Invalid draft revision body insertion.");
    if (v.available) {
        check_hex64_or_empty(v.source_digest, false);
        check_hex64_or_empty(v.digest, false);
    }
    check_no_nul(v.source_body);
    check_no_nul(v.body);
}

void validate_record(const CanvasCreate& v) {
    check(!v.canvas_id.is_empty() && !v.edge_id.is_empty() && v.host_article_id > 0 && v.target_article_id > 0 &&
          v.host_article_id != v.target_article_id,
          "Invalid canvas create request.");
}

void validate_record(const CanvasCreated& v) {
    check(!v.canvas_id.is_empty() && !v.edge_id.is_empty() && v.canvas_revision > 0, "Invalid canvas created receipt.");
}

void validate_record(const CanvasPreview& v) {
    check(!v.canvas_id.is_empty() && !v.edge_id.is_empty() && v.canvas_revision > 0 &&
          v.host_revision > 0 && v.target_revision > 0 && v.source_offset >= 0,
          "Invalid canvas link preview request.");
}

void validate_record(const CanvasLinkPlan& v) {
    check(!v.plan_id.is_empty() && v.canvas_revision > 0 && v.host_article_id > 0 && v.host_revision > 0 &&
          v.target_article_id > 0 && v.target_revision > 0 && v.source_offset >= 0 && !v.inserted_markdown.empty(),
          "Invalid canvas link plan.");
    check_no_nul(v.inserted_markdown);
}

void validate_record(const CanvasConfirm& v) {
    check(!v.plan_id.is_empty(), "Invalid canvas confirm request.");
}

void validate_record(const CanvasLinked& v) {
    check(!v.plan_id.is_empty() && v.article_id > 0 && v.article_revision > 0 && v.canvas_revision > 0,
          "Invalid canvas linked receipt.");
}

void validate_record(const PropertyDefinitionCommand& v) {
    check(v.operation >= 1 && !v.definition_id.is_empty() && !v.request_id.is_empty() &&
          v.schema_revision >= 0 && v.definition_revision >= 0,
          "Invalid property definition command.");
    check_no_nul(v.machine_key);
    check_no_nul(v.label);
}

void validate_record(const PropertyWorkspaceRequest& v) {
    check(v.article_id > 0 && v.article_revision > 0 && v.schema_revision >= 0 && v.value_revision >= 0,
          "Invalid property workspace request.");
    check_no_nul(v.after_key);
}

void validate_record(const PropertyFilterabilityCommand& v) {
    check(!v.definition_id.is_empty() && !v.request_id.is_empty() && v.schema_revision >= 0 && v.definition_revision > 0,
          "Invalid property filterability command.");
}

void validate_record(const PropertyDefinitionProjectionCommand& v) {
    check(!v.definition_id.is_empty() && !v.request_id.is_empty() && v.schema_revision >= 0 && v.definition_revision > 0,
          "Invalid property definition projection command.");
}

void validate_record(const PropertyDefinitionProjection& v) {
    check(!v.definition_id.is_empty() && v.schema_revision > 0 && v.definition_revision > 0,
          "Invalid property definition projection.");
    check_hex64_or_empty(v.digest, false);
}

void validate_record(const PropertyTextCommand& v) {
    check(v.article_id > 0 && v.article_revision > 0 && v.schema_revision > 0 && v.value_revision >= 0 &&
          !v.definition_id.is_empty() && v.definition_revision > 0 && !v.request_id.is_empty(),
          "Invalid property text command.");
    check_no_nul(v.value);
}

void validate_record(const PropertyCommandReceipt& v) {
    check(!v.definition_id.is_empty() && v.schema_revision > 0 && v.revision > 0, "Invalid property command receipt.");
}

void validate_record(const PropertyValueBatchReceipt& v) {
    check(v.article_id > 0 && v.schema_revision > 0 && v.value_revision > 0 && !v.request_id.is_empty(),
          "Invalid property value batch receipt.");
}

void validate_record(const PublicSearchResult& v) {
    check(v.generation >= 0, "Invalid public search generation.");
    check(v.profile_version > 0, "Invalid public search profile version.");
    check(v.analyzer_version > 0, "Invalid public search analyzer version.");
    check(v.total_count >= 0, "Invalid public search total count.");
    check(v.primary_count >= 0 && v.relaxed_count >= 0, "Invalid public search tier counts.");
    check(v.has_more == (!v.next_cursor.empty()), "Public search continuation cursor disagrees with hasMore.");
    if (!v.next_cursor.empty()) {
        check(is_base64url_chars(v.next_cursor), "Invalid public search cursor encoding.");
    }
    check(v.total_count >= static_cast<std::int32_t>(v.items.size()),
          "Public search total count is smaller than returned page.");
    std::int64_t tier_sum = static_cast<std::int64_t>(v.primary_count) + static_cast<std::int64_t>(v.relaxed_count);
    if (v.total_relation == PublicSearchTotalRelation::Exact) {
        check(tier_sum == v.total_count, "Exact public search total count must equal primaryCount + relaxedCount.");
    } else {
        check(tier_sum <= v.total_count, "Public search tier counts exceed lower-bound total.");
    }

    for (const auto& item : v.items) {
        check(item.id > 0 && item.revision > 0 && item.revision_no > 0 &&
              item.publication > 0 && item.publication_no > 0,
              "Invalid public search hit coordinates.");
        check(item.views >= 0, "Invalid public search hit view count.");
        check(is_valid_unix_ms(item.published_at_unix_ms) && is_valid_unix_ms(item.created_at_unix_ms),
              "Invalid public search hit timestamps.");
        check(item.category_id >= 0 && ((item.category_id == 0) == item.category_name.empty()),
              "Invalid public search hit category.");
        std::unordered_set<std::int32_t> seen_tags;
        for (const auto& tag : item.tags) {
            check(tag.id > 0 && !tag.name.empty() && !tag.name.contains('\0'), "Invalid public search hit tag.");
            check(seen_tags.insert(tag.id).second, "Duplicate public search hit tag.");
        }
        check(!item.title.empty() && !item.title.contains('\0'), "Invalid public search hit title.");
        if (item.snippet_field == PublicSearchSnippetField::None) {
            check(item.snippet.empty() && item.highlights.empty(),
                  "Public search hit with SnippetField.None must not carry snippet or highlights.");
        } else {
            validate_snippet_highlights_utf16(item.snippet, item.highlights);
        }
    }
}

} // namespace fsus::wire
