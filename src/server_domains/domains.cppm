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
void map_identity_authoring_community_admin_endpoints(http::Router& router, ServerRuntimeContext& runtime);

// Background worker ticks called by BackgroundWorkers
void run_author_text_rebuild_tick(ServerRuntimeContext& runtime);
void run_document_export_worker_tick(ServerRuntimeContext& runtime);
void run_media_orphan_gc_tick(ServerRuntimeContext& runtime);
void materialize_publication_media(
    ServerRuntimeContext& runtime,
    pg::PgConnection& db,
    std::int32_t article_id,
    std::int64_t publication_id,
    std::int64_t revision);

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
