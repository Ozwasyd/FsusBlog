export module fsus.server.context;

import std;
import fsus.types;
import fsus.aeds;
import fsus.pg;
import fsus.http;
import fsus.contracts;

export namespace fsus::server {

enum class PublicSearchMode : std::uint8_t {
    Server = 0,
    Auto = 1,
    Local = 2,
};

struct IntegrityKeyConfig {
    std::string key_id;
    std::string public_key_b64url;
    std::string algorithm = "ECDSA_P256_SHA256";
    int version = 1;
    std::optional<std::string> not_before_utc;
    std::optional<std::string> not_after_utc;
    std::optional<std::string> revoked_at_utc;
    std::optional<std::string> compromised_at_utc;
};

struct SiteCapabilities {
    std::string db_connection_string;
    std::optional<std::string> public_origin;
    std::optional<std::string> public_scheme;
    std::optional<std::string> public_authority;

    std::optional<std::string> passkey_origin;
    std::optional<std::string> passkey_rp_id;

    std::optional<std::string> admin_origin;
    std::optional<std::string> admin_scheme;
    std::optional<std::string> admin_authority;
    std::optional<std::string> admin_rp_id;
    bool admin_enabled = false;

    std::string data_dir;
    std::string private_media_root;
    std::string public_media_root;
    std::string site_pages_dir;
    std::string appearance_root;
    std::string traffic_regions_path;
    std::string web_dist_dir = ".";
    std::string node_id;

    bool trust_loopback_proxy = false;
    bool reader_registration = false;
    bool site_persistent_refresh = false;
    PublicSearchMode public_search_mode = PublicSearchMode::Server;
    bool local_search_corpus = true;
    bool wide_search_corpus = true;
    bool public_hot_articles = true;
    bool article_read_proof = false;
    bool site_traffic = false;
    bool site_traffic_collect = false;
    bool public_comment_submissions = true;
    bool signed_in_comment_replies = true;
    bool private_inbox_writes = true;
    bool document_export_tasks = true;
    bool private_media_resumable = false;
    bool appearance_activation = false;

    bool admin_inbox_replies = false;
    bool admin_inbox_status = false;
    bool admin_inbox_notice = false;
    bool admin_inbox_shared_read = false;
    bool admin_inbox_live = false;
    bool admin_inbox_activity_order = false;
    bool admin_comment_batch = false;
    bool admin_article_rollback = false;
    bool admin_tag_metadata = false;
    bool admin_category_metadata = false;
    bool site_config_editor = false;
    bool site_page_editor = false;

    std::optional<std::array<std::uint8_t, 32>> totp_key;
    std::optional<std::array<std::uint8_t, 32>> recovery_key_pepper;
    std::optional<std::vector<std::uint8_t>> subscription_hmac_key;
    std::string pdf_tool_root;
    std::string pdf_tool_sha256;
    std::string platform_plugin_root;
    bool platform_plugin_linux = false;
    std::string platform_plugin_linux_sha256;
    std::string author_plugin_preview_id;

    contracts::PublicSeoSettings baseline_seo;
    contracts::PublicComplianceSettings baseline_compliance;

    std::string current_signing_key_id;
    std::vector<IntegrityKeyConfig> integrity_keys;
    bool native_v2_signing_enabled = false;
    std::string native_v2_private_key_file;
    std::string native_v2_public_head_anchor;
    bool checkpoint_archive_enabled = false;
    std::string checkpoint_archive_path;
    std::string checkpoint_archive_sha256;
    std::string checkpoint_current_anchor;

    [[nodiscard]] static SiteCapabilities from_environment();

    [[nodiscard]] std::string author_cookie_name() const {
        if (!admin_enabled) return "fsus-v2-session";
        return (admin_scheme == "https") ? "__Host-FsusAdminSession" : "fsus-v2-admin-session";
    }
    [[nodiscard]] static constexpr std::string_view reader_cookie_name() noexcept { return "fsus-v2-session"; }
};

struct PublicSnapshot {
    std::int64_t generation = 1;
    std::string generation_header = "1";

    std::vector<contracts::PublishedArticleRecord> articles;
    std::unordered_map<std::int32_t, std::size_t> article_index_by_id;

    std::vector<contracts::CategoryItem> categories;
    std::vector<contracts::TagItem> tags;
    std::vector<std::int32_t> tag_counts;

    contracts::PublicSeoSettings seo;
    contracts::PublicComplianceSettings compliance;

    std::unordered_map<std::int32_t, std::vector<std::uint8_t>> preencoded_article_detail_aeds;
    std::unordered_map<std::int32_t, std::vector<std::uint8_t>> preencoded_article_html;
    std::vector<std::uint8_t> preencoded_categories_aeds;
    std::vector<std::uint8_t> preencoded_tags_aeds;
    std::vector<std::uint8_t> preencoded_seo_aeds;
    std::vector<std::uint8_t> preencoded_compliance_aeds;
    std::vector<std::uint8_t> preencoded_hot_top10_aeds;
    std::vector<std::uint8_t> preencoded_rss_xml;
    std::vector<std::uint8_t> preencoded_atom_xml;
    std::vector<std::uint8_t> preencoded_feed_json;
    std::vector<std::uint8_t> preencoded_sitemap_xml;
    std::vector<std::uint8_t> preencoded_robots_txt;
    std::vector<std::uint8_t> preencoded_manifest_json;
    std::vector<std::uint8_t> preencoded_index_shell_html;
    std::unordered_map<std::string, std::vector<std::uint8_t>> preencoded_site_pages_aeds;

    contracts::PublicSearchEngine search_engine;

    mutable std::mutex related_mu;
    mutable std::unordered_map<std::int32_t, std::vector<std::uint8_t>> related_aeds_cache;
};

class Publications {
public:
    Publications(const SiteCapabilities& caps, pg::InstanceLease& lease);

    [[nodiscard]] std::shared_ptr<const PublicSnapshot> current() const noexcept {
        while (ptr_lock_.test_and_set(std::memory_order_acquire)) {}
        auto snap = snapshot_;
        ptr_lock_.clear(std::memory_order_release);
        return snap;
    }

    void require_same(const std::shared_ptr<const PublicSnapshot>& snap) const {
        if (raw_ptr_.load(std::memory_order_acquire) != snap.get()) {
            throw PublicUnavailableError();
        }
    }

    std::shared_ptr<const PublicSnapshot> rebuild_from_db(pg::PgConnection& db);

    void store_snapshot(std::shared_ptr<const PublicSnapshot> next) noexcept {
        const PublicSnapshot* raw = next.get();
        while (ptr_lock_.test_and_set(std::memory_order_acquire)) {}
        snapshot_ = std::move(next);
        raw_ptr_.store(raw, std::memory_order_release);
        ptr_lock_.clear(std::memory_order_release);
    }

private:
    const SiteCapabilities& caps_;
    pg::InstanceLease& lease_;
    alignas(64) mutable std::atomic_flag ptr_lock_{};
    std::shared_ptr<const PublicSnapshot> snapshot_;
    alignas(64) std::atomic<const PublicSnapshot*> raw_ptr_{nullptr};
    std::mutex rebuild_mu_;
};

class InboxStreamHub {
public:
    void register_reader_socket(Uuid user_uuid, std::shared_ptr<http::WebSocketConnection> ws);
    void unregister_reader_socket(Uuid user_uuid, const std::shared_ptr<http::WebSocketConnection>& ws);
    void notify_reader(Uuid user_uuid, std::span<const std::uint8_t> wake_frame);

    void register_admin_socket(std::shared_ptr<http::WebSocketConnection> ws);
    void unregister_admin_socket(const std::shared_ptr<http::WebSocketConnection>& ws);
    void notify_admins(std::span<const std::uint8_t> wake_frame);

private:
    struct UuidHash {
        std::size_t operator()(const Uuid& u) const noexcept {
            return static_cast<std::size_t>(read_u64_le(u.bytes.data()) ^ read_u64_le(u.bytes.data() + 8));
        }
    };
    std::mutex mu_;
    std::unordered_map<Uuid, std::vector<std::weak_ptr<http::WebSocketConnection>>, UuidHash> reader_sockets_;
    std::vector<std::weak_ptr<http::WebSocketConnection>> admin_sockets_;
};

struct AuthenticatedActor {
    Uuid uuid{};
    std::int32_t account_id = 0;
    std::string handle_or_name;
    std::int64_t generation = 1;
    std::int64_t expires_at_ms = 0;
    std::optional<std::int64_t> totp_verified_at_ms;
    bool is_admin = false;
    std::array<std::uint8_t, 32> token_sha256{};
    std::string session_id_hex;
};

struct ServerRuntimeContext {
    SiteCapabilities& capabilities;
    pg::InstanceLease& lease;
    pg::PgPool& pool;
    Publications& publications;
    InboxStreamHub& inbox_hub;

    Uuid instance_id{};
    std::int64_t started_at_ms = 0;

    std::array<std::uint8_t, 32> cursor_key{};
    std::array<std::uint8_t, 32> pow_hmac_key{};
    std::array<std::uint8_t, 32> passkey_state_key{};
    std::array<std::uint8_t, 32> read_ticket_key{};

    [[nodiscard]] AuthenticatedActor require_reader(pg::PgConnection& db, const http::Request& req) const;
    [[nodiscard]] std::optional<AuthenticatedActor> optional_reader(pg::PgConnection& db, const http::Request& req) const;
    [[nodiscard]] AuthenticatedActor require_admin(pg::PgConnection& db, const http::Request& req, bool require_permission_header = false) const;
};

void map_public_and_media_endpoints(http::Router& router, ServerRuntimeContext& runtime);

} // namespace fsus::server
