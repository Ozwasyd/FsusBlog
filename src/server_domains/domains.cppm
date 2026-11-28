export module fsus.server.domains;

import std;
import fsus.http;
import fsus.server.context;

export namespace fsus::server {

// Registers Identity/Passkeys/MFA, Authoring/Canvas/Properties/Exports, Comments/PoW, Inbox/WebSocket, and Admin endpoints
void map_identity_endpoints(http::Router& router, ServerRuntimeContext& runtime);
void map_identity_extended_endpoints(http::Router& router, ServerRuntimeContext& runtime);
void map_identity_authoring_community_admin_endpoints(http::Router& router, ServerRuntimeContext& runtime);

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
