export module fsus.server.domains;

import std;
import fsus.pg;
import fsus.http;
import fsus.server.context;

export namespace fsus::server {

// Registers Identity/Passkeys/MFA, Authoring/Canvas/Properties/Exports, Comments/PoW, Inbox/WebSocket, and Admin endpoints
void map_identity_endpoints(http::Router& router, ServerRuntimeContext& runtime);
void map_identity_extended_endpoints(http::Router& router, ServerRuntimeContext& runtime);
void map_authoring_extended_endpoints(http::Router& router, ServerRuntimeContext& runtime);
void map_media_and_export_endpoints(http::Router& router, ServerRuntimeContext& runtime);
void map_admin_governance_endpoints(http::Router& router, ServerRuntimeContext& runtime);
void map_comments_extended_endpoints(http::Router& router, ServerRuntimeContext& runtime);
void map_proofs_appearance_plugin_endpoints(http::Router& router, ServerRuntimeContext& runtime);
void map_v1_zk_comments_endpoints(http::Router& router, ServerRuntimeContext& runtime);
void map_v1_moderation_filter_endpoints(http::Router& router, ServerRuntimeContext& runtime);
void map_v1_waf_challenge_audit_endpoints(http::Router& router, ServerRuntimeContext& runtime);
void map_v1_cluster_ops_telemetry_endpoints(http::Router& router, ServerRuntimeContext& runtime);
void map_v1_plugins_themes_vault_ssr_endpoints(http::Router& router, ServerRuntimeContext& runtime);
void map_identity_authoring_community_admin_endpoints(http::Router& router, ServerRuntimeContext& runtime);
http::Response handle_author_article_page_query(ServerRuntimeContext& runtime, const http::Request& req, bool owner_scoped);

// Pre-route WAF shield evaluation (O(log N) IpCidrTable + UA bot spoof check + custom rules + read-only circuit breaker)
[[nodiscard]] std::optional<http::Response> evaluate_v1_waf_shield(const http::Request& req);
void set_v1_read_only_circuit_breaker(bool enabled) noexcept;
[[nodiscard]] bool is_v1_read_only_circuit_breaker() noexcept;

// Tamper-evident hash-chained + HMAC audit log writer (with disk spill fallback)
void record_v1_audit_event(
    ServerRuntimeContext& runtime,
    pg::PgConnection* db_opt,
    std::string_view stream,
    std::string_view actor_id,
    std::string_view actor_role,
    std::string_view action,
    std::string_view target_type,
    std::string_view target_id,
    std::string_view outcome,
    std::string_view detail_json = "{}");

struct ContentScreeningDecision {
    bool blocked = false;
    bool requires_moderation = true;
    double spam_score = 0.0;
    std::string reason;
    std::vector<std::string> matched_sensitive;
    std::vector<std::string> matched_ad;
};

// Screens comment text using FlatAcAutomaton + TC/SC folding + signed token-weight anti-spam + legal region/article policy
[[nodiscard]] ContentScreeningDecision screen_comment_content(
    ServerRuntimeContext& runtime,
    pg::PgConnection& db,
    std::int32_t article_id,
    std::string_view region_code,
    std::string_view body,
    bool is_anonymous);

// Background worker ticks & publication hooks
void run_author_text_rebuild_tick(ServerRuntimeContext& runtime);
void run_document_export_worker_tick(ServerRuntimeContext& runtime, std::stop_token stop);
void run_media_orphan_gc_tick(ServerRuntimeContext& runtime);
void run_v1_cluster_and_telemetry_tick(ServerRuntimeContext& runtime);
void run_v1_vault_sync_tick(ServerRuntimeContext& runtime);
void materialize_publication_media(
    ServerRuntimeContext& runtime,
    pg::PgConnection& db,
    std::int32_t article_id,
    std::int64_t publication_id,
    std::int64_t revision);
void record_publication_proof_v2(
    ServerRuntimeContext& runtime,
    pg::PgConnection& db,
    std::int32_t article_id,
    std::int64_t publication_id,
    std::int64_t revision,
    std::int32_t publication_no,
    std::int64_t published_at_ms,
    std::string_view transition,
    std::int64_t rights_snapshot_id,
    std::int64_t outbox_id);
void deliver_approved_reply_notice(
    ServerRuntimeContext& runtime,
    pg::PgConnection& db,
    std::int32_t article_id,
    std::int64_t reply_id,
    std::int64_t moderation_version);

// Starts background workers (scheduled article publishing, async document export tasks, author text index rebuild)
class BackgroundWorkers {
public:
    explicit BackgroundWorkers(ServerRuntimeContext& runtime);
    ~BackgroundWorkers();
    void start();
    void stop() noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace fsus::server
