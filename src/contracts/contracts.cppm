export module fsus.contracts;

import std;
import fsus.types;
import fsus.aeds;

export namespace fsus::contracts {

struct TagItem {
    std::int32_t id = 0;
    std::string name;
    std::string description;
};

struct ArticleTag {
    std::int32_t id = 0;
    std::string name;
};

struct CategoryItem {
    std::int32_t id = 0;
    std::string name;
    std::string description;
    std::int32_t article_count = 0;
};

struct ArticleRightsSummary {
    std::int64_t snapshot_id = 0;
    bool enabled = false;
    bool allow_code_copy = true;
    bool show_public_badge = false;
    bool proof_binding_enabled = false;
    std::int32_t copyright_year = 0;
    std::int32_t max_excerpt_chars = 0;
    std::string license_type;
    std::string copyright_holder;
    std::string rights_statement;
    std::string attribution_template;
    std::string copy_policy;
};

// One immutable text owner can outlive any snapshot that uses the revision.
struct PublishedRevisionText {
    std::string title;
    std::string body_markdown;
    std::string summary;
};

struct PublishedArticleRecord {
    // Hot incremental search / snapshot classification fields packed into first 96 bytes (1x 128B cache line)
    std::int32_t id = 0;
    std::int32_t category_id = 0;
    std::int64_t revision = 1;
    std::int64_t published_generation = 1;
    std::int64_t published_at_ms = 0;
    std::shared_ptr<const PublishedRevisionText> revision_text;
    std::vector<ArticleTag> tags;
    std::string category_name;

    // Cold rendering / export / archive metadata
    std::int32_t revision_no = 1;
    std::int32_t publication_no = 1;
    std::int32_t views = 0;
    std::int64_t created_at_ms = 0;
    std::int64_t updated_at_ms = 0;
    std::int64_t scheduled_at_ms = 0;
    std::string body_html;
    std::string cover_url;
    std::vector<std::uint8_t> backdrop_pack;
    std::shared_ptr<const ArticleRightsSummary> rights;

    [[nodiscard]] std::string_view title() const noexcept {
        return revision_text ? std::string_view(revision_text->title) : std::string_view{};
    }

    [[nodiscard]] std::string_view body_markdown() const noexcept {
        return revision_text ? std::string_view(revision_text->body_markdown) : std::string_view{};
    }

    [[nodiscard]] std::string_view summary() const noexcept {
        return revision_text ? std::string_view(revision_text->summary) : std::string_view{};
    }
};

// Custom variable-layout AEDS v2 Wire Encoders & Decoders (1:1 with src/Contracts/*Wire.cs & PublicArticles.cs)
[[nodiscard]] std::vector<std::uint8_t> encode_article_list_frame(
    std::int64_t generation,
    std::int32_t total_count,
    std::span<const PublishedArticleRecord> items,
    std::string_view next_cursor = {});

[[nodiscard]] std::vector<std::uint8_t> encode_article_list_frame_ptrs(
    std::int64_t generation,
    std::int32_t total_count,
    std::span<const PublishedArticleRecord* const> items,
    std::string_view next_cursor = {});

[[nodiscard]] std::vector<std::uint8_t> encode_article_detail_frame(
    std::int64_t generation,
    const PublishedArticleRecord& article);

[[nodiscard]] std::vector<std::uint8_t> encode_article_hot_frame(
    std::int64_t generation,
    std::span<const PublishedArticleRecord> hot_items);

[[nodiscard]] std::vector<std::uint8_t> encode_article_hot_frame_ptrs(
    std::int64_t generation,
    std::span<const PublishedArticleRecord* const> hot_items);

// Single-pass O(N) prefix batch encoder for HotArticlesProjection sizes [first_size..last_size]
// Validates IDs (via stack hash table) and UTF-8 titles ONCE instead of O(N^2) / O(N^3).
void encode_article_hot_frames_range(
    std::int64_t generation,
    std::span<const PublishedArticleRecord* const> ranked_ptrs,
    std::size_t first_size,
    std::size_t last_size,
    std::span<std::vector<std::uint8_t>> out_frames);

// Text is borrowed until encoding completes.
struct RelatedReadingEntry {
    std::int32_t id = 0;
    std::int64_t created_at_ms = 0;
    std::string_view title;
    std::optional<std::string_view> summary;
    std::string_view reason;
};

[[nodiscard]] std::vector<std::uint8_t> encode_related_reading_frame(
    std::int64_t generation,
    std::optional<RelatedReadingEntry> previous_article,
    std::optional<RelatedReadingEntry> next_article,
    std::span<const RelatedReadingEntry> related_items);

[[nodiscard]] std::vector<std::uint8_t> encode_category_list_frame(
    std::int64_t generation,
    std::span<const CategoryItem> categories);

[[nodiscard]] std::vector<std::uint8_t> encode_tag_list_frame(
    std::int64_t generation,
    std::span<const TagItem> tags,
    std::span<const std::int32_t> counts);

[[nodiscard]] std::vector<std::uint8_t> encode_taxonomy_exact_metadata_frame(
    std::int64_t generation,
    std::int32_t id,
    bool is_tag,
    std::string_view name,
    std::string_view description,
    std::int32_t article_count);

struct PublicSeoSettings {
    std::string title = "FsusBlog";
    std::string description;
    std::string keywords;
    std::string author;
    std::string og_image;
    std::string base_url;
    std::string favicon_svg_url;
    std::string favicon_ico_url;
    std::string favicon_png_url;
    std::string apple_touch_icon_url;
    std::string manifest_name = "FsusBlog";
    std::string manifest_short_name = "FsusBlog";
    std::string pwa_icon_192_url;
    std::string pwa_icon_512_url;
    std::string pwa_maskable_icon_url;
    std::string theme_color = "#000000";
    std::string background_color = "#000000";
    std::string site_logo_url;
    std::string site_logo_dark_url;
    std::string site_wordmark_url;
    std::string admin_logo_url;
    std::string admin_collapsed_icon_url;
    std::string login_logo_url;
    std::string login_icon_url;
    std::int64_t revision = 0;
};

struct PublicComplianceSettings {
    bool enabled = false;
    std::string region_mode = "global";
    std::int32_t copyright_start_year = 2026;
    std::string copyright_owner;
    std::string copyright_text;
    std::string content_license_name;
    std::string content_license_url;
    std::string icp_record_number;
    std::string icp_record_url;
    std::string police_record_number;
    std::string police_record_url;
    std::string police_badge_icon_url;
    std::string operator_name;
    std::string contact_email;
    std::int64_t revision = 0;
};

[[nodiscard]] std::vector<std::uint8_t> encode_seo_config_frame(const PublicSeoSettings& seo);
[[nodiscard]] std::vector<std::uint8_t> encode_compliance_config_frame(const PublicComplianceSettings& compliance);
[[nodiscard]] std::vector<std::uint8_t> encode_page_content_frame(
    std::string_view slug,
    std::int64_t revision,
    std::int64_t updated_at_ms,
    std::string_view markdown_body);
[[nodiscard]] std::pair<std::string, std::string> decode_page_content_update_frame(std::span<const std::uint8_t> frame);

// Passkey, AuthLoginFlow, MFA & PoW custom POD frames (matching PasskeyWire.cs, MfaWire.cs, PowWire.cs)
[[nodiscard]] std::vector<std::uint8_t> encode_auth_authenticated_reader_frame(
    std::int32_t account_id,
    std::optional<std::string_view> pending_mfa_token_43 = std::nullopt);
[[nodiscard]] std::vector<std::uint8_t> encode_auth_authenticated_admin_frame(std::int32_t account_id = 1);

[[nodiscard]] std::vector<std::uint8_t> encode_passkey_login_begin_frame(
    std::string_view state_token_43,
    std::uint32_t timeout_ms,
    std::string_view rp_id,
    std::span<const std::uint8_t> challenge,
    std::span<const std::vector<std::uint8_t>> allowed_credentials = {});

[[nodiscard]] std::vector<std::uint8_t> encode_passkey_register_begin_frame(
    std::string_view state_token_43,
    std::uint32_t timeout_ms,
    std::string_view rp_id,
    std::string_view rp_name,
    std::string_view user_name,
    std::string_view user_display_name,
    std::span<const std::uint8_t> user_handle,
    std::span<const std::uint8_t> challenge,
    std::span<const std::int32_t> cose_algs,
    std::span<const std::vector<std::uint8_t>> excluded_credentials = {});

struct PasskeyRegisterCompleteInput {
    std::string state_token;
    std::string credential_id;
    std::vector<std::uint8_t> raw_id;
    std::vector<std::uint8_t> client_data_json;
    std::vector<std::uint8_t> attestation_object;
    std::vector<std::int32_t> transports;
};
[[nodiscard]] PasskeyRegisterCompleteInput decode_passkey_register_complete_frame(std::span<const std::uint8_t> frame);

struct PasskeyLoginCompleteInput {
    std::string state_token;
    std::string credential_id;
    std::vector<std::uint8_t> raw_id;
    std::vector<std::uint8_t> client_data_json;
    std::vector<std::uint8_t> authenticator_data;
    std::vector<std::uint8_t> signature;
    std::vector<std::uint8_t> user_handle;
    bool remember_me = false;
};
[[nodiscard]] PasskeyLoginCompleteInput decode_passkey_login_complete_frame(std::span<const std::uint8_t> frame, bool discoverable = true);

struct SitePasskeyRow {
    std::int64_t created_at_ms = 0;
    std::optional<std::int64_t> last_used_at_ms;
    bool backup_eligible = false;
    bool backed_up = false;
    bool current = false;
};

struct SitePasskeyManagedRow {
    std::string reference_hex; // 64 lower hex chars (32 bytes)
    std::int64_t revision = 0;
    std::string name;
    SitePasskeyRow metadata;
};

struct SitePasskeyRenameInput {
    std::string reference_hex;
    std::int64_t expected_revision = 0;
    std::string name;
};

struct SitePasskeyRemoveInput {
    std::string reference_hex;
    std::int64_t expected_revision = 0;
};

[[nodiscard]] std::vector<std::uint8_t> encode_site_passkeys_frame(std::span<const SitePasskeyRow> rows);
[[nodiscard]] std::vector<std::uint8_t> encode_site_passkey_management_frame(std::span<const SitePasskeyManagedRow> rows);
[[nodiscard]] SitePasskeyRenameInput decode_site_passkey_rename_frame(std::span<const std::uint8_t> frame);
[[nodiscard]] SitePasskeyRemoveInput decode_site_passkey_remove_frame(std::span<const std::uint8_t> frame);

// MfaWire encoders/decoders
[[nodiscard]] std::vector<std::uint8_t> encode_mfa_setup_start_frame(
    std::string_view seed_base32,
    std::string_view otpauth_uri,
    std::string_view issuer,
    std::string_view account_name);
[[nodiscard]] std::vector<std::uint8_t> encode_mfa_setup_verified_frame(std::span<const std::string> recovery_codes);
[[nodiscard]] std::vector<std::uint8_t> encode_mfa_profile_frame(std::optional<std::int64_t> verified_at_ms);
[[nodiscard]] std::vector<std::uint8_t> encode_mfa_challenge_result_frame(
    bool verified,
    std::string_view action,
    std::optional<std::string_view> proof_token = std::nullopt,
    std::optional<std::int32_t> account_id = std::nullopt);
[[nodiscard]] std::string decode_mfa_single_field_frame(std::span<const std::uint8_t> frame, wire::FrameType expected_type, std::size_t max_bytes);

struct MfaAttemptInput {
    std::string token;
    std::string action;
    std::string code;
    std::string recovery_code;
};
[[nodiscard]] MfaAttemptInput decode_mfa_challenge_verify_frame(std::span<const std::uint8_t> frame);

// PowWire challenge & FPOW v1 header proof decoder
struct PowProofInput {
    std::string salt;
    std::string nonce;
    std::int32_t difficulty = 0;
    std::int64_t timestamp_ms = 0;
    std::string signature;
    std::string client_nonce;
};
[[nodiscard]] std::vector<std::uint8_t> encode_pow_challenge_frame(
    std::string_view salt_hex,
    std::int32_t difficulty_bits,
    std::int64_t issued_at_ms,
    std::string_view signature_hex);
[[nodiscard]] PowProofInput decode_pow_proof_header(std::string_view raw_header);

// CommentReadWire & InboxWire & InboxReplayWire
struct CommentAuthorWireView {
    std::uint8_t mode = 3; // 1=LegacyPseudonymous, 3=Public, 4=ZkAnonymous
    std::string display_name;
    std::string display_language = "zh-CN";
    std::string author_badge; // "", "author", or "admin"
    std::string scope_label;
};

struct CommentNodeWireView {
    std::int64_t id = 0;
    std::optional<std::int64_t> parent_id;
    std::int64_t root_id = 0;
    std::optional<std::int64_t> reply_to_id;
    std::int32_t depth = 0;
    std::int32_t child_count = 0;
    bool is_deleted = false;
    bool has_more_children = false;
    bool is_edited = false;
    std::int64_t created_at_ms = 0;
    std::string content;
    CommentAuthorWireView author;
    std::optional<CommentAuthorWireView> reply_to_author;
};

struct CommentRootWireView {
    CommentNodeWireView node;
    std::vector<CommentNodeWireView> children;
};

[[nodiscard]] std::vector<std::uint8_t> encode_comment_roots_frame(
    std::span<const CommentRootWireView> roots,
    std::optional<std::int64_t> next_cursor);
[[nodiscard]] std::vector<std::uint8_t> encode_comment_children_frame(
    std::int64_t parent_id,
    std::int64_t root_id,
    std::span<const CommentNodeWireView> children,
    std::optional<std::int64_t> next_cursor);
[[nodiscard]] std::vector<std::uint8_t> encode_comment_context_frame(
    const std::optional<CommentNodeWireView>& target,
    std::span<const CommentNodeWireView> ancestors,
    std::span<const CommentNodeWireView> siblings,
    bool has_previous = false,
    bool has_next = false);
[[nodiscard]] std::vector<std::uint8_t> encode_comment_thread_frame(
    std::int64_t root_id,
    std::span<const CommentNodeWireView> replies,
    std::optional<std::int64_t> next_cursor);

struct InboxPreviewWireItem {
    std::int32_t sender = 0;
    std::int64_t created_at_ms = 0;
    std::string body;
    std::string name;
};

struct InboxListWireItem {
    std::int64_t id = 0;
    std::string subject;
    std::int32_t status = 0;
    std::int32_t unread_count = 0;
    std::int64_t last_message_at_ms = 0;
    std::int64_t updated_at_ms = 0;
    bool is_system = false;
    bool can_reply = true;
    std::optional<InboxPreviewWireItem> last_message;
};

struct InboxMessageWireItem {
    std::int64_t id = 0;
    std::int64_t conversation_id = 0;
    std::int32_t sender = 0;
    std::int64_t created_at_ms = 0;
    std::string body;
    std::string name;
    bool replayed = false;
};

struct InboxDetailWireItem {
    std::int64_t id = 0;
    std::string subject;
    std::int32_t status = 0;
    std::int32_t unread_count = 0;
    std::int64_t last_message_at_ms = 0;
    std::int64_t read_snapshot = 1;
    bool is_system = false;
    bool can_reply = true;
    std::vector<InboxMessageWireItem> messages;
    std::optional<std::int64_t> previous_read;
    bool replayed = false;
};

[[nodiscard]] std::pair<std::string, std::string> decode_inbox_create_frame(std::span<const std::uint8_t> frame);
[[nodiscard]] std::pair<std::int64_t, std::string> decode_inbox_reply_frame(std::span<const std::uint8_t> frame);
[[nodiscard]] std::int64_t decode_inbox_read_frame(std::span<const std::uint8_t> frame);
[[nodiscard]] std::string decode_admin_inbox_reply_frame(std::span<const std::uint8_t> frame);
[[nodiscard]] std::pair<std::int32_t, std::string> decode_admin_inbox_status_frame(std::span<const std::uint8_t> frame);

[[nodiscard]] std::vector<std::uint8_t> encode_inbox_list_frame(
    std::span<const InboxListWireItem> items,
    std::int32_t total,
    std::string_view next_cursor = {});
[[nodiscard]] std::vector<std::uint8_t> encode_inbox_detail_frame(
    const InboxDetailWireItem& detail,
    bool create_response = false);
[[nodiscard]] std::vector<std::uint8_t> encode_inbox_message_frame(const InboxMessageWireItem& msg);
[[nodiscard]] std::vector<std::uint8_t> encode_admin_inbox_status_result_frame(std::int32_t previous_status, std::int32_t current_status);

struct InboxReplayWireEvent {
    std::int64_t sequence = 0;
    std::int32_t kind = 0;
    std::int64_t conversation_id = 0;
    std::int64_t message_id = 0;
    std::int64_t occurred_at_ms = 0;
};
[[nodiscard]] std::vector<std::uint8_t> encode_inbox_replay_frame(
    std::int64_t next_sequence,
    bool has_more,
    bool requires_resync,
    std::span<const InboxReplayWireEvent> events);

// Fixed-capacity inline highlight storage (PublicSearchMaxHighlights = 16 -> zero heap allocs per search hit!)
struct SmallHighlights {
    static constexpr std::size_t kCap = wire::limits::PublicSearchMaxHighlights;
    std::array<wire::PublicSearchHighlight, kCap> items_{};
    std::uint8_t count_ = 0;

    [[nodiscard]] inline std::size_t size() const noexcept { return count_; }
    [[nodiscard]] inline bool empty() const noexcept { return count_ == 0; }
    inline void clear() noexcept { count_ = 0; }
    inline void reserve(std::size_t) noexcept {}
    inline void push_back(wire::PublicSearchHighlight hl) noexcept {
        if (count_ < kCap) items_[count_++] = hl;
    }
    [[nodiscard]] inline wire::PublicSearchHighlight* data() noexcept { return items_.data(); }
    [[nodiscard]] inline const wire::PublicSearchHighlight* data() const noexcept { return items_.data(); }
    [[nodiscard]] inline wire::PublicSearchHighlight* begin() noexcept { return items_.data(); }
    [[nodiscard]] inline wire::PublicSearchHighlight* end() noexcept { return items_.data() + count_; }
    [[nodiscard]] inline const wire::PublicSearchHighlight* begin() const noexcept { return items_.data(); }
    [[nodiscard]] inline const wire::PublicSearchHighlight* end() const noexcept { return items_.data() + count_; }
    [[nodiscard]] inline const wire::PublicSearchHighlight& operator[](std::size_t i) const noexcept { return items_[i]; }
    [[nodiscard]] inline wire::PublicSearchHighlight& operator[](std::size_t i) noexcept { return items_[i]; }
    [[nodiscard]] inline bool operator==(const SmallHighlights& o) const noexcept {
        if (count_ != o.count_) return false;
        for (std::size_t i = 0; i < count_; ++i) {
            if (!(items_[i] == o.items_[i])) return false;
        }
        return true;
    }
    [[nodiscard]] inline bool operator==(const std::vector<wire::PublicSearchHighlight>& v) const noexcept {
        if (count_ != v.size()) return false;
        for (std::size_t i = 0; i < count_; ++i) {
            if (!(items_[i] == v[i])) return false;
        }
        return true;
    }
};

// FAS4 Server-Side BM25 Inverted Index & FSPK v4 / FHS2 v4 Local & Wide Search Corpus Builder
struct SearchHit {
    std::int32_t article_id = 0;
    double score = 0.0;
    wire::PublicSearchMatchTier match_tier = wire::PublicSearchMatchTier::Primary;
    wire::PublicSearchSnippetField snippet_field = wire::PublicSearchSnippetField::None;
    std::string snippet;
    SmallHighlights highlights; // UTF-16 code unit [start, end)
};

struct SearchPageResult {
    std::vector<SearchHit> page_hits;
    std::int32_t total_matches = 0;
    std::int32_t primary_count = 0;
    std::int32_t relaxed_count = 0;
    wire::PublicSearchTotalRelation total_relation = wire::PublicSearchTotalRelation::Exact;
    bool has_more = false;
};

struct WideSpoolSlice {
    int fd = -1;
    std::uint64_t offset = 0;
    std::size_t length = 0;
};

struct SearchBuildStats {
    std::size_t total_docs = 0;
    std::size_t reused_docs = 0;
    std::size_t analyzed_docs = 0;
    std::size_t segment_count = 0;
    std::size_t reused_fspk_pages = 0;
    bool wide_spooled_to_disk = false;
    bool has_local_delta_patch = false;
    // Raw spool bytes staged back into RAM while preparing corpus pages;
    // excludes bounded file-to-file consolidation copies and served reads.
    std::size_t wide_raw_restore_bytes = 0;
};

// FSPT v4 Binary Delta Patch helper (common prefix + common suffix compact patch, V2 parity)
[[nodiscard]] std::optional<std::vector<std::uint8_t>> create_fspk_delta_patch(
    std::span<const std::uint8_t> previous_bytes,
    std::span<const std::uint8_t> target_bytes,
    std::size_t max_patch_bytes = 512 * 1024);

[[nodiscard]] std::optional<std::vector<std::uint8_t>> apply_fspk_delta_patch(
    std::span<const std::uint8_t> previous_bytes,
    std::span<const std::uint8_t> patch_bytes,
    std::size_t max_output_bytes = 8 * 1024 * 1024);

class PublicSearchEngine {
public:
    PublicSearchEngine();
    ~PublicSearchEngine();
    PublicSearchEngine(PublicSearchEngine&&) noexcept;
    PublicSearchEngine& operator=(PublicSearchEngine&&) noexcept;

    void build(std::int64_t generation, std::span<const PublishedArticleRecord> articles, bool build_local_corpus, bool build_wide_corpus);

    // LSM incremental build reusing unchanged analyzed docs, segments, and FSPK shards from `previous`
    void build_incremental(
        std::int64_t generation,
        std::span<const PublishedArticleRecord> articles,
        const PublicSearchEngine* previous,
        bool build_local_corpus,
        bool build_wide_corpus,
        std::size_t wide_ram_cap_bytes = 32 * 1024 * 1024,
        std::size_t analysis_workers = 0);

    [[nodiscard]] std::vector<SearchHit> search(
        std::string_view query_text,
        std::optional<std::int32_t> category_id,
        std::optional<std::int32_t> tag_id,
        std::size_t limit = 100) const;

    // Adaptive Block-Max WAND Top-K search with lazy snippet extraction ONLY for [offset, offset + page_size)
    [[nodiscard]] SearchPageResult search_page(
        std::string_view query_text,
        std::optional<std::int32_t> category_id,
        std::optional<std::int32_t> tag_id,
        bool sort_latest,
        std::size_t offset,
        std::size_t page_size) const;

    class CachedFrame {
    public:
        CachedFrame(std::vector<std::uint8_t> frame, bool in_cache, std::uint32_t search_total = 0);

        const std::vector<std::uint8_t> raw;
        const bool may_cache_gzip;
        const std::uint32_t search_total;

        // An empty resolved span records that gzip was not worthwhile.
        [[nodiscard]] std::optional<std::span<const std::uint8_t>> gzip() const noexcept {
            if (!gzip_resolved_.load(std::memory_order_acquire)) return std::nullopt;
            return std::span<const std::uint8_t>(gzip_);
        }

        [[nodiscard]] bool gzip_resolved() const noexcept {
            return gzip_resolved_.load(std::memory_order_acquire);
        }

    private:
        friend class PublicSearchEngine;
        mutable std::once_flag gzip_once_;
        mutable std::atomic<bool> gzip_resolved_{false};
        mutable std::vector<std::uint8_t> gzip_;
    };

    // Raw and compressed bytes share the same bounded 512-entry / 8 MiB LRU.
    [[nodiscard]] std::shared_ptr<const CachedFrame> try_get_cached_frame_nonblocking(
        std::string_view cache_key) const noexcept;

    class CachedFrameBorrow {
    public:
        CachedFrameBorrow() noexcept = default;
        CachedFrameBorrow(CachedFrameBorrow&&) noexcept = default;
        CachedFrameBorrow& operator=(CachedFrameBorrow&&) noexcept = default;
        CachedFrameBorrow(const CachedFrameBorrow&) = delete;
        CachedFrameBorrow& operator=(const CachedFrameBorrow&) = delete;

        [[nodiscard]] const CachedFrame* get() const noexcept { return frame_; }
        [[nodiscard]] explicit operator bool() const noexcept { return frame_ != nullptr; }
        [[nodiscard]] RcuBorrowPin detach_pin() noexcept { return std::move(pin_); }

    private:
        friend class PublicSearchEngine;
        RcuBorrowPin pin_{};
        const CachedFrame* frame_ = nullptr;
    };
    [[nodiscard]] CachedFrameBorrow try_borrow_cached_frame_nonblocking(
        std::string_view cache_key) const noexcept;
    [[nodiscard]] std::shared_ptr<const CachedFrame> get_or_compute_cached_frame(
        std::string_view cache_key,
        const std::function<std::vector<std::uint8_t>()>& compute_fn) const;
    [[nodiscard]] std::shared_ptr<const CachedFrame> get_or_compute_cached_frame(
        std::string_view cache_key,
        const std::function<std::pair<std::vector<std::uint8_t>, std::uint32_t>()>& compute_fn) const;
    // The caller checks request negotiation and the HTTP body-size range.
    void prepare_cached_frame_gzip(std::string_view cache_key, const CachedFrame& frame) const;

    [[nodiscard]] std::vector<std::uint8_t> encode_legacy_fas4_frame(
        std::int64_t generation,
        std::span<const SearchHit> hits,
        std::span<const PublishedArticleRecord> all_articles) const;

    [[nodiscard]] std::vector<std::uint8_t> encode_public_search_v2_frame(
        std::int64_t generation,
        std::int32_t total_matches,
        std::span<const SearchHit> page_hits,
        std::span<const PublishedArticleRecord> all_articles,
        std::string_view next_cursor = {},
        wire::PublicSearchTotalRelation total_relation = wire::PublicSearchTotalRelation::Exact,
        std::int32_t exact_primary_count = -1,
        std::int32_t exact_relaxed_count = -1) const;

    [[nodiscard]] std::span<const std::uint8_t> local_fspk_package() const noexcept;
    [[nodiscard]] std::string_view local_fspk_etag() const noexcept;
    [[nodiscard]] std::size_t local_fspk_page_count() const noexcept;
    [[nodiscard]] std::span<const std::uint8_t> local_fspk_page(std::size_t page_index) const noexcept;
    [[nodiscard]] std::span<const std::uint8_t> local_fspk_page_gzip(std::size_t page_index) const noexcept;
    [[nodiscard]] std::string_view local_fspk_page_etag(std::size_t page_index) const noexcept;
    [[nodiscard]] std::optional<std::span<const std::uint8_t>> local_fspk_delta_for(std::string_view previous_etag) const noexcept;
    struct V2CorpusPatchView {
        std::span<const std::uint8_t> bytes;
        std::string_view target_digest_hex;
    };
    [[nodiscard]] std::optional<V2CorpusPatchView> local_fspk_v2_patch_for(
        std::size_t page_index,
        std::int64_t base_generation,
        std::string_view if_none_match_etag) const noexcept;

    [[nodiscard]] std::span<const std::uint8_t> wide_manifest_frame() const noexcept;
    [[nodiscard]] std::span<const std::uint8_t> wide_manifest_frame_gzip() const noexcept;
    [[nodiscard]] std::string_view wide_manifest_digest() const noexcept;
    [[nodiscard]] std::size_t wide_shard_page_count() const noexcept;
    [[nodiscard]] std::optional<std::span<const std::uint8_t>> wide_shard_page(std::size_t page_index) const noexcept;
    [[nodiscard]] std::span<const std::uint8_t> wide_shard_page_gzip(std::size_t page_index) const noexcept;
    [[nodiscard]] std::optional<WideSpoolSlice> wide_shard_spool_slice(std::size_t page_index) const noexcept;
    [[nodiscard]] std::optional<std::vector<std::uint8_t>> read_wide_shard_page_bytes(std::size_t page_index) const;
    [[nodiscard]] std::string_view wide_shard_page_sha256(std::size_t page_index) const noexcept;

    [[nodiscard]] SearchBuildStats build_stats() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Per-article Piecewise Waveform Backdrop binary pack (FBP1 v1) validator, SSR SVG renderer & AEDS codecs
struct BackdropPackMeta {
    std::uint8_t version = 1;
    std::uint8_t tone = 0;       // 0 = neutral, 1 = academic-blue
    std::uint8_t intensity = 255; // 77..255 (0.3..1.0 of theme ceiling)
    std::uint16_t mobile_vx = 0;
    std::uint16_t mobile_vy = 0;
    std::uint16_t mobile_vw = 1600;
    std::uint16_t mobile_vh = 1000;
    std::uint16_t path_count = 0;
    std::uint32_t subpath_count = 0;
    std::uint32_t cubic_count = 0;
};

[[nodiscard]] BackdropPackMeta validate_backdrop_pack(std::span<const std::uint8_t> pack);

[[nodiscard]] std::string render_backdrop_svg_html(std::span<const std::uint8_t> pack, bool has_cover = false);

struct ArticleBackdropRecord {
    std::int32_t article_id = 0;
    std::int64_t revision = 0;
    bool enabled = false;
    std::int32_t schema_version = 1;
    std::string source_json;
    std::vector<std::uint8_t> baked_pack;
};

struct ArticleBackdropCommandInput {
    std::int32_t article_id = 0;
    std::int64_t expected_revision = 0;
    Uuid command_id{};
    bool enabled = false;
    std::int32_t schema_version = 1;
    std::string source_json;
    std::vector<std::uint8_t> baked_pack;
};

[[nodiscard]] std::vector<std::uint8_t> encode_article_backdrop_frame(const ArticleBackdropRecord& record);
[[nodiscard]] ArticleBackdropCommandInput decode_article_backdrop_command_frame(std::span<const std::uint8_t> frame);

// Canonical Publication Hashing & Merkle Root
    // Public article canonical digest (48-byte SHA-384) & Merkle root (48-byte SHA-384)
[[nodiscard]] std::array<std::uint8_t, 48> compute_article_canonical_sha384(
    std::int32_t article_id,
    std::int64_t revision,
    std::int64_t published_at_ms,
    std::string_view title,
    std::string_view summary,
    std::string_view body_markdown,
    std::int32_t category_id,
    std::span<const std::int32_t> sorted_tag_ids);

[[nodiscard]] std::array<std::uint8_t, 48> compute_article_canonical_sha384_v4(
    std::int32_t article_id,
    std::int64_t revision,
    std::int64_t published_at_ms,
    std::string_view title,
    std::string_view summary,
    std::string_view body_markdown,
    std::int32_t category_id,
    std::span<const std::int32_t> sorted_tag_ids,
    std::span<const std::uint8_t> backdrop_sha384);

[[nodiscard]] std::array<std::uint8_t, 48> compute_merkle_root_384(std::span<const std::array<std::uint8_t, 48>> leaves);

} // namespace fsus::contracts
