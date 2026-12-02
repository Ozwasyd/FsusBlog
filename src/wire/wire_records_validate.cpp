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

template <typename... Ss>
inline void check_no_nul_all(const Ss&... strs) { (check_no_nul(strs), ...); }

template <typename... Ts>
inline void check_pos(std::string_view msg, Ts... vals) { check(((vals > 0) && ...), msg); }

template <typename... Ts>
inline void check_nonneg(std::string_view msg, Ts... vals) { check(((vals >= 0) && ...), msg); }

template <typename... Us>
inline void check_uuids(std::string_view msg, const Us&... ids) { check(((!ids.is_empty()) && ...), msg); }

inline void check_non_empty_trimmed(std::string_view s, std::string_view msg) {
    check(!s.empty() && !s.contains('\0') && is_valid_utf8(s), msg);
    check(s.front() != ' ' && s.back() != ' ' && s.front() != '\t' && s.back() != '\t', msg);
}

inline void check_admin_handle(std::string_view h) {
    check(!h.empty() && h.size() <= 64 && h[0] >= 'a' && h[0] <= 'z', "Invalid administrator handle.");
    for (char c : h) {
        check((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-',
              "Invalid administrator handle character.");
    }
}

inline void check_site_slug(std::string_view slug) {
    check(!slug.empty() && slug.size() <= limits::AdminSitePageSlugBytes, "Invalid site page slug.");
    for (char c : slug) check(c >= 'a' && c <= 'z', "Invalid site page slug character.");
}

inline void check_hex64_or_empty(std::string_view d, bool allow_empty) {
    if (allow_empty && d.empty()) return;
    check(is_lower_hex(d, 64), "Expected lowercase 64-char SHA-256 hex digest.");
}

template <typename... Ss>
inline void check_hex64_opt_all(const Ss&... ds) { (check_hex64_or_empty(ds, true), ...); }

inline void check_unique_pos_ids(std::span<const std::int32_t> ids, std::string_view msg) {
    const std::size_t n = ids.size();
    if (n <= 16) {
        for (std::size_t i = 0; i < n; ++i) {
            const std::int32_t id = ids[i];
            check(id > 0, msg);
            for (std::size_t j = 0; j < i; ++j) check(ids[j] != id, msg);
        }
        return;
    }
    if (n <= 128) {
        std::array<std::int32_t, 128> sorted{};
        for (std::size_t i = 0; i < n; ++i) {
            check(ids[i] > 0, msg);
            sorted[i] = ids[i];
        }
        std::sort(sorted.begin(), sorted.begin() + static_cast<std::ptrdiff_t>(n));
        for (std::size_t i = 1; i < n; ++i) check(sorted[i] != sorted[i - 1], msg);
        return;
    }
    std::unordered_set<std::int32_t> seen;
    seen.reserve(n);
    for (std::int32_t id : ids) check(id > 0 && seen.insert(id).second, msg);
}

inline void check_tabs(std::span<const std::int32_t> tabs, std::int32_t active_id) {
    check_unique_pos_ids(tabs, "Invalid or duplicate workspace tab article ID.");
    if (tabs.empty()) {
        check(active_id == 0, "Empty workspace tab list must have activeArticleId == 0.");
    } else if (active_id != 0) {
        check(std::ranges::contains(tabs, active_id), "Active workspace article must belong to tabs.");
    }
}

template <typename T>
inline void validate_site_config_common(const T& v, std::int64_t rev, std::string_view digest) {
    check(rev >= 0, "Invalid site config revision.");
    check_hex64_or_empty(digest, rev == 0);
    check(v.region_mode == "global" || v.region_mode == "mainland-cn", "Invalid site compliance regionMode.");
    check(v.copyright_start_year >= 0 && v.copyright_start_year <= 9999, "Invalid copyright year.");
    check_no_nul_all(v.title, v.description);
}

template <typename T>
inline void validate_rights_common(const T& v) {
    check(v.copyright_year >= 0 && v.copyright_year <= 9999 &&
          v.max_excerpt_chars >= 0 && v.max_excerpt_chars <= 10000,
          "Invalid article rights bounds.");
    check_no_nul_all(v.license_type, v.copyright_holder, v.rights_statement, v.attribution_template, v.copy_policy);
}

template <typename T>
inline void validate_workspace_snapshot_base(const T& v) {
    check(v.schema_version > 0 && v.revision >= 0 && v.skipped >= 0, "Invalid workspace snapshot.");
    check_tabs(v.tabs, v.active_article_id);
}

template <typename T>
inline void validate_workspace_command_base(const T& v) {
    check(v.schema_version > 0 && v.expected_revision >= 0, "Invalid workspace command.");
    check_tabs(v.tabs, v.active_article_id);
}

// Validate UTF-16 highlight indices against UTF-8 snippet without splitting surrogate pairs
inline void validate_snippet_highlights_utf16(std::string_view snippet_utf8, std::span<const PublicSearchHighlight> highlights) {
    if (highlights.empty()) return;
    // Fast zero-alloc check: scan UTF-8 for any 4-byte sequence (surrogate pair in UTF-16).
    std::size_t u16_pos = 0;
    std::size_t i = 0;
    const std::size_t n = snippet_utf8.size();
    bool has_surrogate = false;
    while (i < n) {
        while (i + 8 <= n) {
            std::uint64_t w;
            std::memcpy(&w, snippet_utf8.data() + i, 8);
            if ((w & 0x8080808080808080ULL) != 0) break;
            u16_pos += 8;
            i += 8;
        }
        if (i >= n) break;
        const auto b = static_cast<std::uint8_t>(snippet_utf8[i]);
        if (b < 0x80) { ++i; ++u16_pos; }
        else if ((b & 0xE0) == 0xC0) { i += 2; ++u16_pos; }
        else if ((b & 0xF0) == 0xE0) { i += 3; ++u16_pos; }
        else { has_surrogate = true; break; }
    }
    if (!has_surrogate) {
        std::int32_t prev_end = 0;
        const auto total_u16 = static_cast<std::int32_t>(u16_pos);
        for (const auto& h : highlights) {
            check(h.start >= prev_end && h.end > h.start && h.end <= total_u16,
                  "Invalid or overlapping public search highlight range.");
            prev_end = h.end;
        }
        return;
    }

    // Surrogate pair present: track invalid mid-surrogate offsets (zero-alloc for <= 1024 UTF-16 units)
    std::array<std::uint8_t, 1025> stack_valid{};
    std::vector<std::uint8_t> heap_valid;
    std::uint8_t* valid = stack_valid.data();
    const std::size_t max_u16 = snippet_utf8.size() + 1;
    if (max_u16 > stack_valid.size()) {
        heap_valid.assign(max_u16, 0);
        valid = heap_valid.data();
    } else {
        std::memset(valid, 0, max_u16);
    }
    valid[0] = 1;
    u16_pos = 0;
    i = 0;
    while (i < n) {
        const auto b = static_cast<std::uint8_t>(snippet_utf8[i]);
        if (b < 0x80) { ++i; valid[++u16_pos] = 1; }
        else if ((b & 0xE0) == 0xC0) { i += 2; valid[++u16_pos] = 1; }
        else if ((b & 0xF0) == 0xE0) { i += 3; valid[++u16_pos] = 1; }
        else { i += 4; valid[++u16_pos] = 0; valid[++u16_pos] = 1; }
    }
    std::int32_t prev_end = 0;
    const auto total_u16 = static_cast<std::int32_t>(u16_pos);
    for (const auto& h : highlights) {
        check(h.start >= prev_end && h.end > h.start && h.end <= total_u16,
              "Invalid or overlapping public search highlight range.");
        check(valid[static_cast<std::size_t>(h.start)] != 0 && valid[static_cast<std::size_t>(h.end)] != 0,
              "Public search highlight range splits a UTF-16 surrogate pair.");
        prev_end = h.end;
    }
}

} // namespace

void validate_record(const RecoveryKeyOperation& v) { check(v.operation >= 1 && v.operation <= 4, "Invalid recovery key operation."); }
void validate_record(const RecoveryKeyIssued& v) {
    check(!v.key.empty() && !v.key.contains('\0') && v.version > 0 && is_valid_unix_ms(v.created_at), "Invalid issued recovery key.");
}
void validate_record(const RecoveryKeyStatus&) {}
void validate_record(const RecoveryKeyVerify& v) { check(!v.key.empty() && !v.key.contains('\0'), "Invalid recovery key input."); }

void validate_record(const AdminModerationClaimRequest& v) { check_pos("Invalid comment moderation claim coordinates.", v.article_id, v.comment_id); }
void validate_record(const AdminModerationClaim& v) {
    check_pos("Invalid moderation claim target.", v.article_id, v.comment_id, v.comment_version, v.claim_generation, v.claim_version);
    check(v.claim_token.size() == limits::AdminModerationClaimTokenBytes && is_base64url_chars(v.claim_token) && is_valid_unix_ms(v.expires_at),
          "Invalid moderation claim metadata.");
}
void validate_record(const AdminModerationDecision& v) {
    check_pos("Invalid moderation decision target.", v.article_id, v.comment_id, v.comment_version, v.claim_generation, v.claim_version);
    check_nonneg("Invalid moderation decision status.", v.expected_status, v.decision);
    check_no_nul(v.reason);
    check(v.claim_token.size() == limits::AdminModerationClaimTokenBytes && is_base64url_chars(v.claim_token), "Invalid moderation claim token.");
}
void validate_record(const AdminModerationIntent& v) {
    check_pos("Invalid moderation intent target.", v.article_id, v.comment_id);
    check_nonneg("Invalid moderation intent status.", v.expected_status, v.decision);
    check_no_nul(v.reason);
}
void validate_record(const AdminSessionSnapshot& v) {
    check(!v.handle.empty() && v.handle.size() <= 64 && !v.handle.contains('\0') && is_valid_utf8(v.handle), "Invalid administrator handle.");
    check(v.generation > 0 && is_valid_unix_ms(v.expires_at), "Invalid admin session coordinates.");
}
void validate_record(const AdminOperationsStatus& v) {
    check_nonneg("Invalid operations watermark.", v.publication_watermark, v.pending_publication_events);
    check(v.oldest_pending_at == 0 || is_valid_unix_ms(v.oldest_pending_at), "Invalid oldest pending timestamp.");
}
void validate_record(const AdminRiskReadiness& v) {
    check_nonneg("Invalid risk readiness mode.", v.public_read_mode, v.root_write_mode, v.reply_write_mode, v.forwarding_mode, v.dynamic_risk, v.strong_anonymous);
}
void validate_record(const AdminRootCommentPowPolicy& v) {
    check_nonneg("Invalid root comment PoW policy.", v.generation, v.proof_seconds, v.previous_seconds);
    check_hex64_or_empty(v.digest, v.generation == 0);
}
void validate_record(const AdminRootCommentPowCommand& v) {
    check(v.expected_generation >= 0, "Invalid expected root comment PoW generation.");
    check_hex64_or_empty(v.expected_digest, v.expected_generation == 0);
    check(v.rollback || v.proof_seconds >= static_cast<std::int32_t>(limits::RootCommentPowMinSeconds) || v.proof_seconds == 0,
          "Invalid root comment PoW seconds.");
}
void validate_record(const AdminClusterStatus& v) {
    check(v.mode >= 0 && !v.instance_id.is_empty() && is_valid_unix_ms(v.started_at) && is_valid_unix_ms(v.observed_at) && v.lease_age_ms >= 0,
          "Invalid cluster status.");
    check_no_nul_all(v.node_id, v.build_version);
}
void validate_record(const AdminSignInHistorySnapshot& v) {
    check(v.generation > 0, "Invalid admin sign-in history generation.");
    for (const auto& item : v.sign_ins) {
        check(is_valid_unix_ms(item.started_at) && is_valid_unix_ms(item.expires_at) &&
              (item.ended_at == 0 || is_valid_unix_ms(item.ended_at)), "Invalid sign-in timestamps.");
    }
}
void validate_record(const AdminReaderAccountPage& v) {
    check_nonneg("Invalid reader account totals.", v.total, v.enabled_total, v.disabled_total);
    check(v.enabled_total + v.disabled_total == v.total, "Reader account totals do not add up.");
    check(v.has_more ? (v.next_cursor_account_id > 0 && !v.next_cursor_user_id.is_empty())
                     : (v.next_cursor_account_id == 0 && v.next_cursor_user_id.is_empty()),
          "Invalid reader page cursor.");
    for (const auto& item : v.items) {
        check(!item.user_id.is_empty() && item.account_id >= 0 && item.generation > 0, "Invalid reader account item.");
        check_no_nul_all(item.name, item.display_name, item.last_governance_actor, item.last_governance_reason);
    }
}
void validate_record(const AdminReaderStatusCommand& v) {
    check_uuids("Invalid admin reader status command.", v.user_id, v.idempotency_key);
    check(v.expected_generation > 0 && !v.reason.empty() && utf8_codepoints(v.reason) <= limits::AdminReaderReasonChars,
          "Invalid admin reader status command.");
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
    check_pos("Invalid admin article rollback intent.", v.article_id, v.expected_revision, v.expected_publication_id, v.source_revision);
    check(v.source_revision < v.expected_revision && !v.idempotency_key.is_empty(), "Invalid admin article rollback intent.");
    check(utf8_codepoints(v.reason) >= 8 && utf8_codepoints(v.reason) <= 500, "Invalid rollback reason length.");
    check_no_nul(v.reason);
}
void validate_record(const AdminArticleRollbackPreview& v) {
    check_pos("Invalid rollback preview.", v.article_id, v.current_revision, v.source_revision);
    check_no_nul(v.source_title);
}
void validate_record(const AdminArticleRollbackReceipt& v) {
    check_pos("Invalid rollback receipt.", v.article_id, v.revision, v.source_revision, v.publication_id, v.publication_no);
    check(is_valid_unix_ms(v.published_unix_ms), "Invalid rollback receipt.");
}
void validate_record(const AdminArticleDraftRollbackIntent& v) {
    check_pos("Invalid draft rollback intent.", v.article_id, v.expected_revision, v.expected_publication_id, v.source_revision);
    check(!v.idempotency_key.is_empty(), "Invalid draft rollback intent.");
    check_no_nul(v.reason);
}
void validate_record(const AdminArticleDraftRollbackReceipt& v) {
    check_pos("Invalid draft rollback receipt.", v.article_id, v.revision, v.source_revision);
    check(is_valid_unix_ms(v.transitioned_unix_ms), "Invalid draft rollback receipt.");
}
void validate_record(const AdminArticleArchiveIntent& v) {
    check_pos("Invalid archive intent.", v.article_id, v.expected_revision, v.source_revision);
    check(!v.idempotency_key.is_empty(), "Invalid archive intent.");
    check_no_nul(v.reason);
}
void validate_record(const AdminArticleArchiveReceipt& v) {
    check_pos("Invalid archive receipt.", v.article_id, v.revision, v.source_revision);
    check(is_valid_unix_ms(v.transitioned_unix_ms), "Invalid archive receipt.");
}
void validate_record(const AdminArticleArchivePreview& v) {
    check_pos("Invalid archive preview.", v.article_id, v.revision);
    check_no_nul_all(v.title, v.markdown);
}
void validate_record(const AdminArticleTrashRestoreIntent& v) {
    check_pos("Invalid trash restore intent.", v.article_id, v.expected_revision);
    check(!v.idempotency_key.is_empty(), "Invalid trash restore intent.");
}
void validate_record(const AdminArticleTrashRestoreReceipt& v) { check_pos("Invalid trash restore receipt.", v.article_id, v.revision); }
void validate_record(const AdminArticleTrashPublicationPreview& v) {
    check_pos("Invalid trash publication preview.", v.article_id, v.expected_revision, v.source_revision, v.source_publication_id);
    check_no_nul(v.title);
}
void validate_record(const AdminArticleTrashPublicationIntent& v) {
    check_pos("Invalid trash publication intent.", v.article_id, v.expected_revision, v.source_revision, v.source_publication_id);
    check(!v.idempotency_key.is_empty(), "Invalid trash publication intent.");
    check_no_nul(v.reason);
}
void validate_record(const AdminArticleTrashPublicationReceipt& v) {
    check_pos("Invalid trash publication receipt.", v.article_id, v.revision, v.source_revision, v.publication_id);
}
void validate_record(const AdminArticleTrashPurgePreview& v) {
    check_pos("Invalid trash purge preview.", v.article_id, v.expected_revision);
    check(v.disposition == ArticleTrashPurgeDisposition::HardDelete ||
          v.disposition == ArticleTrashPurgeDisposition::SealLedgerRetained,
          "Invalid trash purge disposition.");
    check(v.blocking_canvas_count >= 0, "Invalid blocking canvas count.");
    check_no_nul(v.title);
}
void validate_record(const AdminArticleTrashPurgeIntent& v) {
    check_pos("Invalid trash purge intent.", v.article_id, v.expected_revision);
    check(v.disposition == ArticleTrashPurgeDisposition::HardDelete ||
          v.disposition == ArticleTrashPurgeDisposition::SealLedgerRetained,
          "Invalid trash purge disposition.");
    check(!v.idempotency_key.is_empty(), "Invalid trash purge intent.");
}
void validate_record(const AdminArticleTrashPurgeReceipt& v) {
    check_pos("Invalid trash purge receipt.", v.article_id, v.expected_revision);
    check(v.disposition == ArticleTrashPurgeDisposition::HardDelete ||
          v.disposition == ArticleTrashPurgeDisposition::SealLedgerRetained,
          "Invalid trash purge disposition.");
}

void validate_record(const AdminSitePages& v) { check(v.configured_mask >= 0, "Invalid site pages mask."); }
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
void validate_record(const AdminSiteConfigState& v) { validate_site_config_common(v, v.revision, v.digest); }
void validate_record(const AdminSiteConfigCommand& v) { validate_site_config_common(v, v.expected_revision, v.expected_digest); }

void validate_record(const AuthoringWorkspaceSnapshot& v) { validate_workspace_snapshot_base(v); }
void validate_record(const AuthoringWorkspaceCommand& v) { validate_workspace_command_base(v); }
void validate_record(const AuthoringWorkspaceLayout& v) { validate_workspace_snapshot_base(v); }
void validate_record(const AuthoringWorkspaceLayoutCommand& v) { validate_workspace_command_base(v); }
void validate_record(const AuthoringWorkspaceGroups& v) {
    validate_workspace_snapshot_base(v);
    check_tabs(v.secondary_tabs, v.secondary_active_article_id);
    check(v.focused_group == 0 || v.focused_group == 1, "Invalid workspace focused group.");
}
void validate_record(const AuthoringWorkspaceGroupsCommand& v) {
    validate_workspace_command_base(v);
    check_tabs(v.secondary_tabs, v.secondary_active_article_id);
    check(v.focused_group == 0 || v.focused_group == 1, "Invalid workspace focused group.");
}
void validate_record(const AuthorRecentOpenCommand& v) {
    check(v.schema_version > 0 && v.expected_revision >= 0 && !v.request_id.is_empty() && v.article_id > 0 && v.article_revision > 0,
          "Invalid recent-open command.");
}
void validate_record(const AuthorRecentOpenReceipt& v) {
    check_pos("Invalid recent-open receipt.", v.schema_version, v.revision, v.article_id, v.article_revision);
    check(!v.request_id.is_empty() && is_valid_unix_ms(v.opened_at_unix_ms), "Invalid recent-open receipt.");
}

void validate_record(const AdminAppearanceState& v) {
    check(v.revision >= 0, "Invalid appearance revision.");
    check_hex64_opt_all(v.theme, v.font, v.previous_theme, v.previous_font);
}
void validate_record(const AdminAppearanceCommand& v) {
    check(v.expected_revision >= 0, "Invalid appearance command revision.");
    check_hex64_opt_all(v.current_theme, v.current_font, v.theme, v.font);
}
void validate_record(const AdminAppearanceFontDetail& v) {
    check(!v.id.empty() && !v.version.empty() && v.face_weight >= 100 && v.face_weight <= 900 && v.face_bytes > 0, "Invalid font detail.");
    check_hex64_or_empty(v.archive_digest, false);
    check_hex64_or_empty(v.face_digest, false);
}
void validate_record(const DraftRecoveryScope& v) { check_uuids("Invalid draft recovery scope.", v.site_id, v.user_id); }
void validate_record(const PublicCommentEligibility& v) {
    check_pos("Invalid comment eligibility coordinates.", v.article_id, v.publication);
    check_no_nul(v.display_name);
}
void validate_record(const CommentAuthorEditDetail& v) {
    check_pos("Invalid comment author edit detail.", v.article_id, v.publication, v.current_version);
    check(!v.body.empty(), "Comment edit body cannot be empty.");
    check_no_nul(v.body);
}
void validate_record(const PublicCommentSubmission& v) {
    check_pos("Invalid public comment submission.", v.article_id, v.publication);
    check(!v.idempotency_key.is_empty() && !v.body.empty(), "Invalid public comment submission.");
    check_no_nul_all(v.display_name, v.body);
}
void validate_record(const PublicCommentReply& v) {
    check_pos("Invalid public comment reply.", v.article_id, v.publication, v.parent_id);
    check(!v.idempotency_key.is_empty() && !v.body.empty(), "Invalid public comment reply.");
    check_no_nul_all(v.display_name, v.body);
}
void validate_record(const PublicCommentSubmissionResult& v) {
    check(v.article_id > 0 && v.comment_id > 0 && v.moderation_status >= 0, "Invalid comment submission result.");
}
void validate_record(const SubscriptionPreferenceRequest& v) {
    check(!v.email.empty() && v.email.contains('@') && !v.email.contains('\0'), "Invalid subscription email.");
    check(v.channel == static_cast<std::int32_t>(layouts::SubscriptionRssChannel) ||
          v.channel == static_cast<std::int32_t>(layouts::SubscriptionEmailChannel), "Invalid subscription channel.");
}
void validate_record(const DraftTaxonomy& v) {
    check(v.id > 0 && v.revision > 0 && v.category_id >= 0, "Invalid draft taxonomy coordinates.");
    check_unique_pos_ids(v.tag_ids, "Invalid or duplicate draft taxonomy tag ID.");
}
void validate_record(const TaxonomyAssignment& v) {
    check(v.id > 0 && v.expected_revision > 0 && !v.idempotency_key.is_empty() && v.category_id >= 0, "Invalid taxonomy assignment.");
    check_unique_pos_ids(v.tag_ids, "Invalid or duplicate assigned tag ID.");
}
void validate_record(const SignIn& v) { check(!v.ticket.empty() && !v.ticket.contains('\0'), "Invalid sign-in ticket."); }
void validate_record(const Session& v) { check(!v.name.empty() && v.generation > 0, "Invalid session record."); check_no_nul(v.name); }
void validate_record(const Draft& v) { check_pos("Invalid draft coordinates.", v.id, v.revision); check_no_nul_all(v.title, v.body); }
void validate_record(const DraftRollback& v) {
    check_pos("Invalid draft rollback command.", v.id, v.expected_revision, v.source_revision);
    check(v.source_revision < v.expected_revision && !v.idempotency_key.is_empty(), "Invalid draft rollback command.");
    check(utf8_codepoints(v.reason) >= 8 && utf8_codepoints(v.reason) <= 500, "Invalid draft rollback reason.");
    check_no_nul(v.reason);
}
void validate_record(const ArticleRightsPolicy& v) { check_pos("Invalid article rights policy.", v.id, v.revision); validate_rights_common(v); }
void validate_record(const ArticleRightsCommand& v) {
    check_pos("Invalid article rights command.", v.id, v.expected_revision);
    check(!v.idempotency_key.is_empty(), "Invalid article rights command.");
    validate_rights_common(v);
}
void validate_record(const ArticleSchedule& v) {
    check(v.id > 0 && v.revision > 0 && v.published_revision >= 0 && (v.due_unix_ms == 0 || is_valid_unix_ms(v.due_unix_ms)),
          "Invalid article schedule state.");
}
void validate_record(const ArticleScheduleCommand& v) {
    check(v.id > 0 && v.expected_revision > 0 && !v.idempotency_key.is_empty() && (v.due_unix_ms == 0 || is_valid_unix_ms(v.due_unix_ms)),
          "Invalid article schedule command.");
}
void validate_record(const RevisionComparison& v) {
    check_pos("Invalid revision comparison.", v.id, v.revision, v.source_revision);
    check_no_nul_all(v.title, v.body, v.source_title, v.source_body);
}
void validate_record(const ArticleCommand& v) {
    check(v.id >= 0 && v.expected_revision >= 0 && !v.idempotency_key.is_empty() && ((v.id == 0) == (v.expected_revision == 0)),
          "Invalid article command.");
    check_no_nul_all(v.title, v.body);
}
void validate_record(const ArticleBodyInsertionCommand& v) {
    check(v.id > 0 && v.expected_revision > 0 && !v.idempotency_key.is_empty() && v.offset >= 0 && v.length >= 0,
          "Invalid body insertion command.");
    check_no_nul_all(v.title, v.body);
}
void validate_record(const DraftRevisionBodyInsertion& v) {
    check_pos("Invalid draft revision body insertion.", v.id, v.revision, v.source_revision);
    if (v.available) { check_hex64_or_empty(v.source_digest, false); check_hex64_or_empty(v.digest, false); }
    check_no_nul_all(v.source_body, v.body);
}

void validate_record(const CanvasCreate& v) {
    check_uuids("Invalid canvas create request.", v.canvas_id, v.edge_id);
    check(v.host_article_id > 0 && v.target_article_id > 0 && v.host_article_id != v.target_article_id, "Invalid canvas create request.");
}
void validate_record(const CanvasCreated& v) {
    check_uuids("Invalid canvas created receipt.", v.canvas_id, v.edge_id);
    check(v.canvas_revision > 0, "Invalid canvas created receipt.");
}
void validate_record(const CanvasPreview& v) {
    check_uuids("Invalid canvas link preview request.", v.canvas_id, v.edge_id);
    check(v.canvas_revision > 0 && v.host_revision > 0 && v.target_revision > 0 && v.source_offset >= 0, "Invalid canvas link preview request.");
}
void validate_record(const CanvasLinkPlan& v) {
    check_pos("Invalid canvas link plan.", v.canvas_revision, v.host_article_id, v.host_revision, v.target_article_id, v.target_revision);
    check(!v.plan_id.is_empty() && v.source_offset >= 0 && !v.inserted_markdown.empty(), "Invalid canvas link plan.");
    check_no_nul(v.inserted_markdown);
}
void validate_record(const CanvasConfirm& v) { check(!v.plan_id.is_empty(), "Invalid canvas confirm request."); }
void validate_record(const CanvasLinked& v) {
    check(!v.plan_id.is_empty(), "Invalid canvas linked receipt.");
    check_pos("Invalid canvas linked receipt.", v.article_id, v.article_revision, v.canvas_revision);
}

void validate_record(const PropertyDefinitionCommand& v) {
    check_uuids("Invalid property definition command.", v.definition_id, v.request_id);
    check(v.operation >= 1 && v.schema_revision >= 0 && v.definition_revision >= 0, "Invalid property definition command.");
    check_no_nul_all(v.machine_key, v.label);
}
void validate_record(const PropertyWorkspaceRequest& v) {
    check(v.article_id > 0 && v.article_revision > 0 && v.schema_revision >= 0 && v.value_revision >= 0, "Invalid property workspace request.");
    check_no_nul(v.after_key);
}
void validate_record(const PropertyFilterabilityCommand& v) {
    check_uuids("Invalid property filterability command.", v.definition_id, v.request_id);
    check(v.schema_revision >= 0 && v.definition_revision > 0, "Invalid property filterability command.");
}
void validate_record(const PropertyDefinitionProjectionCommand& v) {
    check_uuids("Invalid property definition projection command.", v.definition_id, v.request_id);
    check(v.schema_revision >= 0 && v.definition_revision > 0, "Invalid property definition projection command.");
}
void validate_record(const PropertyDefinitionProjection& v) {
    check(!v.definition_id.is_empty() && v.schema_revision > 0 && v.definition_revision > 0, "Invalid property definition projection.");
    check_hex64_or_empty(v.digest, false);
}
void validate_record(const PropertyTextCommand& v) {
    check_uuids("Invalid property text command.", v.definition_id, v.request_id);
    check(v.article_id > 0 && v.article_revision > 0 && v.schema_revision > 0 && v.value_revision >= 0 && v.definition_revision > 0,
          "Invalid property text command.");
    check_no_nul(v.value);
}
void validate_record(const PropertyCommandReceipt& v) {
    check(!v.definition_id.is_empty() && v.schema_revision > 0 && v.revision > 0, "Invalid property command receipt.");
}
void validate_record(const PropertyValueBatchReceipt& v) {
    check(!v.request_id.is_empty(), "Invalid property value batch receipt.");
    check_pos("Invalid property value batch receipt.", v.article_id, v.schema_revision, v.value_revision);
}

void validate_record(const PublicSearchResult& v) {
    check_nonneg("Invalid public search counts.", v.generation, v.total_count, v.primary_count, v.relaxed_count);
    check_pos("Invalid public search versions.", v.profile_version, v.analyzer_version);
    check(v.has_more == (!v.next_cursor.empty()), "Public search continuation cursor disagrees with hasMore.");
    if (!v.next_cursor.empty()) check(is_base64url_chars(v.next_cursor), "Invalid public search cursor encoding.");
    check(v.total_count >= static_cast<std::int32_t>(v.items.size()), "Public search total count is smaller than returned page.");
    std::int64_t tier_sum = static_cast<std::int64_t>(v.primary_count) + static_cast<std::int64_t>(v.relaxed_count);
    check(v.total_relation == PublicSearchTotalRelation::Exact ? (tier_sum == v.total_count) : (tier_sum <= v.total_count),
          "Public search tier counts disagree with total.");
    for (const auto& item : v.items) {
        check_pos("Invalid public search hit coordinates.", item.id, item.revision, item.revision_no, item.publication, item.publication_no);
        check(item.views >= 0 && is_valid_unix_ms(item.published_at_unix_ms) && is_valid_unix_ms(item.created_at_unix_ms),
              "Invalid public search hit metadata.");
        check(item.category_id >= 0 && ((item.category_id == 0) == item.category_name.empty()), "Invalid public search hit category.");
        const std::size_t nt = item.tags.size();
        for (std::size_t ti = 0; ti < nt; ++ti) {
            const auto& tag = item.tags[ti];
            check(tag.id > 0 && !tag.name.empty() && !tag.name.contains('\0'),
                  "Invalid or duplicate public search hit tag.");
            for (std::size_t tj = 0; tj < ti; ++tj) {
                check(item.tags[tj].id != tag.id, "Invalid or duplicate public search hit tag.");
            }
        }
        check(!item.title.empty() && !item.title.contains('\0'), "Invalid public search hit title.");
        if (item.snippet_field == PublicSearchSnippetField::None) {
            check(item.snippet.empty() && item.highlights.empty(), "Public search hit with SnippetField.None must not carry snippet or highlights.");
        } else {
            validate_snippet_highlights_utf16(item.snippet, item.highlights);
        }
    }
}

} // namespace fsus::wire
