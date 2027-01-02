export module fsus.server.domains;

import std;
import fsus.types;
import fsus.crypto;
import fsus.pqc;
import fsus.keystore;
import fsus.json;
import fsus.aeds;
import fsus.contracts;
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
void prewarm_moderation_filter(pg::PgConnection& db);
void map_v1_waf_challenge_audit_endpoints(http::Router& router, ServerRuntimeContext& runtime);
void map_v1_cluster_ops_telemetry_endpoints(http::Router& router, ServerRuntimeContext& runtime);
void map_v1_plugins_themes_vault_ssr_endpoints(http::Router& router, ServerRuntimeContext& runtime);
void map_identity_authoring_community_admin_endpoints(http::Router& router, ServerRuntimeContext& runtime);
http::Response handle_author_article_page_query(ServerRuntimeContext& runtime, const http::Request& req, bool owner_scoped);

// Shared domain helpers (single canonical implementations reused across all server_domains TUs)
void copy_revision_metadata(pg::PgConnection& db, std::int32_t article_id, std::int64_t from_rev, std::int64_t to_rev);
[[nodiscard]] std::int64_t append_inbox_event(
    pg::PgConnection& db, Uuid account_id, std::int16_t kind, std::int64_t conv_id, std::int64_t msg_id);
[[nodiscard]] http::Response aeds_json_resp(const json::Value& v, wire::FrameType ft = wire::FrameType::EmptySuccess);
[[nodiscard]] json::Value decode_aeds_json_body(const http::Request& req, std::size_t max_bytes = 262144);
[[nodiscard]] json::Value decode_json_or_aeds_body(const http::Request& req, std::size_t max_bytes = 512 * 1024);
[[nodiscard]] http::Response make_admin_availability_204(std::string_view permission_session);
[[nodiscard]] std::string to_ascii_lower(std::string_view s);
void attach_session_cookie(
    const SiteCapabilities& caps, const http::Request& req, http::Response& resp, std::string_view token, std::int64_t expires_ms);
void clear_session_cookie(const SiteCapabilities& caps, const http::Request& req, http::Response& resp);
void clear_admin_step_up_for_session(pg::PgConnection& db, std::span<const std::uint8_t> session_digest);
[[nodiscard]] std::optional<Uuid> try_register_device_pq_from_request(
    pg::PgConnection& db, const Uuid& user_id, const http::Request& req, std::string_view challenge_binding);

// =============================================================================
// C++23 Thin-Facade Route Combinators & Admin Step-Up Workflow Templates
// =============================================================================
template <typename Ret>
[[nodiscard]] inline http::Response into_route_response(Ret&& ret, std::string_view admin_perm = {}) {
    using D = std::remove_cvref_t<Ret>;
    if constexpr (std::same_as<D, http::Response>) {
        return std::forward<Ret>(ret);
    } else {
        http::Response resp;
        if constexpr (std::same_as<D, json::Value>) {
            resp = aeds_json_resp(ret);
        } else if constexpr (wire::DescribedWireRecord<D>) {
            resp = http::Response::aeds_owned(wire::Aeds::encode_record(ret));
            resp.set_no_store();
        } else if constexpr (std::same_as<D, std::vector<std::uint8_t>>) {
            resp = http::Response::aeds_owned(std::forward<Ret>(ret));
            resp.set_no_store();
        } else {
            static_assert(!sizeof(D), "Unsupported route handler return type");
        }
        if (!admin_perm.empty()) resp.set_header(wire::headers::AdminPermissionSession, admin_perm);
        return resp;
    }
}

template <typename Ret>
[[nodiscard]] inline http::Response aeds_no_store(Ret&& ret, std::string_view admin_perm = {}) {
    return into_route_response(std::forward<Ret>(ret), admin_perm);
}

[[nodiscard]] inline http::Response aeds_empty_no_store(std::string_view admin_perm = {}) {
    auto r = http::Response::aeds_empty_success();
    r.set_no_store();
    if (!admin_perm.empty()) r.set_header(wire::headers::AdminPermissionSession, admin_perm);
    return r;
}

inline http::Response make_cached_auth_error(const http::Request& req, ServerRuntimeContext::CachedAuthStatus st) {
    int code = 401;
    std::string_view msg = "Administrator authentication required.";
    if (st == ServerRuntimeContext::CachedAuthStatus::NotFound) {
        code = 404;
        msg = "Not found.";
    } else if (st == ServerRuntimeContext::CachedAuthStatus::Forbidden) {
        code = 403;
        msg = "Invalid or missing administrator permission session binding.";
    }
    auto r = http::Response::aeds_error(code, msg, {}, req.trace_id);
    r.set_no_store();
    return r;
}

inline void add_admin_availability(http::Router& router, ServerRuntimeContext& runtime, std::string_view path) {
    router.add(http::Method::Get, path, [&runtime](const http::Request& req) {
        if (req.on_reactor_thread) {
            auto auth = runtime.try_admin_cached_nonblocking(req, false);
            if (auth.status == ServerRuntimeContext::CachedAuthStatus::Miss) return http::Response::defer_to_work_pool();
            if (auth.status != ServerRuntimeContext::CachedAuthStatus::Hit) return make_cached_auth_error(req, auth.status);
            return make_admin_availability_204(auth.actor->permission_session);
        }
        auto admin = runtime.require_admin_pooled(req, false, pg::DbClass::AuthSession);
        return make_admin_availability_204(admin.permission_session);
    }, {.rate_policy = http::RatePolicy::Query, .admin_only_origin = true, .nonblocking_fast_path = true, .noexcept_fast_path = true});
}

template <typename Fn>
inline void add_admin_cached_route(
    http::Router& router,
    ServerRuntimeContext& runtime,
    http::Method method,
    std::string_view path,
    Fn&& fn,
    http::RatePolicy rate = http::RatePolicy::Query,
    bool require_perm = false,
    bool attach_perm_hdr = false,
    bool nonblocking_fast_path = false) {
    router.add(method, path, [&runtime, f = std::forward<Fn>(fn), require_perm, attach_perm_hdr, nonblocking_fast_path](const http::Request& req) -> http::Response {
        auto dispatch = [&](const AuthenticatedActor& admin) -> http::Response {
            std::string_view perm = attach_perm_hdr ? std::string_view(admin.permission_session) : std::string_view{};
            using Ret = std::invoke_result_t<const decltype(f)&, const AuthenticatedActor&, const http::Request&>;
            if constexpr (std::is_void_v<Ret>) {
                f(admin, req);
                auto r = http::Response::aeds_empty_success();
                r.set_no_store();
                if (!perm.empty()) r.set_header(wire::headers::AdminPermissionSession, perm);
                return r;
            } else {
                return into_route_response(f(admin, req), perm);
            }
        };
        if (nonblocking_fast_path && req.on_reactor_thread) {
            auto auth = runtime.try_admin_cached_nonblocking(req, require_perm);
            if (auth.status == ServerRuntimeContext::CachedAuthStatus::Miss) return http::Response::defer_to_work_pool();
            if (auth.status != ServerRuntimeContext::CachedAuthStatus::Hit) return make_cached_auth_error(req, auth.status);
            return dispatch(*auth.actor);
        }
        auto admin = runtime.require_admin_pooled(req, require_perm, pg::DbClass::AuthSession);
        return dispatch(admin);
    }, {.rate_policy = rate, .admin_only_origin = true, .nonblocking_fast_path = nonblocking_fast_path, .noexcept_fast_path = nonblocking_fast_path});
}

template <pg::DbClass Cls = pg::DbClass::AuthSession, typename Fn>
inline void add_admin_route(
    http::Router& router,
    ServerRuntimeContext& runtime,
    http::Method method,
    std::string_view path,
    Fn&& fn,
    http::RatePolicy rate = http::RatePolicy::Query,
    bool require_perm = false,
    bool attach_perm_hdr = false) {
    router.add(method, path, [&runtime, f = std::forward<Fn>(fn), require_perm, attach_perm_hdr](const http::Request& req) -> http::Response {
        runtime.precheck_admin_request(req);
        auto conn = runtime.pool.acquire(Cls);
        auto admin = runtime.require_admin(conn.get(), req, require_perm);
        std::string_view perm = attach_perm_hdr ? std::string_view(admin.permission_session) : std::string_view{};
        using Ret = std::invoke_result_t<const decltype(f)&, pg::PgConnection&, const AuthenticatedActor&, const http::Request&>;
        if constexpr (std::is_void_v<Ret>) {
            f(conn.get(), admin, req);
            auto r = http::Response::aeds_empty_success();
            r.set_no_store();
            if (!perm.empty()) r.set_header(wire::headers::AdminPermissionSession, perm);
            return r;
        } else {
            return into_route_response(f(conn.get(), admin, req), perm);
        }
    }, {rate, true});
}

template <bool RefreshSnap = false, typename Fn>
inline void add_admin_tx(
    http::Router& router,
    ServerRuntimeContext& runtime,
    http::Method method,
    std::string_view path,
    Fn&& fn,
    bool require_perm = false,
    bool attach_perm_hdr = false) {
    router.add(method, path, [&runtime, f = std::forward<Fn>(fn), require_perm, attach_perm_hdr](const http::Request& req) -> http::Response {
        runtime.precheck_admin_request(req);
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, require_perm);
        std::string perm_copy = attach_perm_hdr ? admin.permission_session : std::string{};
        using Ret = std::invoke_result_t<const decltype(f)&, pg::PgConnection&, const AuthenticatedActor&, const http::Request&>;
        if constexpr (std::is_void_v<Ret>) {
            runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) { f(db, admin, req); });
            if constexpr (RefreshSnap) {
                { auto rel = std::move(conn); }
                (void)runtime.publications.refresh_coalesced(runtime.pool);
            }
            auto r = http::Response::aeds_empty_success();
            r.set_no_store();
            if (!perm_copy.empty()) r.set_header(wire::headers::AdminPermissionSession, perm_copy);
            return r;
        } else {
            std::optional<Ret> out;
            runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) { out.emplace(f(db, admin, req)); });
            if constexpr (RefreshSnap) {
                { auto rel = std::move(conn); }
                (void)runtime.publications.refresh_coalesced(runtime.pool);
            }
            return into_route_response(std::move(*out), perm_copy);
        }
    }, {http::RatePolicy::Command, true});
}

template <pg::DbClass Cls = pg::DbClass::AuthSession, typename Fn>
inline void add_reader_route(
    http::Router& router,
    ServerRuntimeContext& runtime,
    http::Method method,
    std::string_view path,
    Fn&& fn,
    http::RatePolicy rate = http::RatePolicy::Query) {
    router.add(method, path, [&runtime, f = std::forward<Fn>(fn)](const http::Request& req) -> http::Response {
        if (!req.cookie(runtime.capabilities.session_cookie_name()).has_value()) {
            throw BusinessError(Rejection::Unauthorized, "Authentication required.");
        }
        auto conn = runtime.pool.acquire(Cls);
        auto actor = runtime.require_reader(conn.get(), req);
        using Ret = std::invoke_result_t<const decltype(f)&, pg::PgConnection&, const AuthenticatedActor&, const http::Request&>;
        if constexpr (std::is_void_v<Ret>) {
            f(conn.get(), actor, req);
            return aeds_empty_no_store();
        } else {
            return into_route_response(f(conn.get(), actor, req));
        }
    }, {rate});
}

// Reusable Admin Passkey Step-Up ceremony route factories (replaces 14x duplicated Availability/Begin/Complete/Execute routes)
template <AdminStepUpAction Action>
inline void add_admin_step_up_complete(http::Router& router, ServerRuntimeContext& runtime, std::string_view complete_path) {
    router.add(http::Method::Post, complete_path, [&runtime](const http::Request& req) {
        runtime.precheck_admin_request(req);
        auto assertion = contracts::decode_passkey_login_complete_frame(
            req.require_aeds_body(wire::limits::MaxPasskeyFrameBytes), false);
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        std::vector<std::uint8_t> frame;
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            frame = runtime.complete_admin_step_up(db, admin, Action, assertion, &req);
        });
        auto resp = http::Response::aeds_owned(std::move(frame));
        resp.set_no_store();
        return resp;
    }, {http::RatePolicy::Command, true});
}

template <AdminStepUpAction Action, wire::DescribedWireRecord IntentRec, std::uint32_t MaxBytes>
inline void add_admin_step_up_begin(http::Router& router, ServerRuntimeContext& runtime, std::string_view begin_path) {
    router.add(http::Method::Post, begin_path, [&runtime](const http::Request& req) {
        runtime.precheck_admin_request(req);
        auto cmd = wire::Aeds::decode_record<IntentRec>(req.require_aeds_body(MaxBytes), MaxBytes);
        auto fp = crypto::Sha384::hash(wire::Aeds::encode_record(cmd));
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        std::vector<std::uint8_t> frame;
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            frame = runtime.begin_admin_step_up(db, admin, Action, fp);
        });
        auto resp = http::Response::aeds_owned(std::move(frame));
        resp.set_no_store();
        return resp;
    }, {http::RatePolicy::Command, true});
}

template <AdminStepUpAction Action, wire::FrameType ExpectedFrame, std::uint32_t MaxBytes>
inline void add_admin_step_up_begin_frame(http::Router& router, ServerRuntimeContext& runtime, std::string_view begin_path) {
    router.add(http::Method::Post, begin_path, [&runtime](const http::Request& req) {
        runtime.precheck_admin_request(req);
        auto raw = req.require_aeds_body(MaxBytes);
        (void)wire::Aeds::decode(raw, ExpectedFrame);
        auto fp = crypto::Sha384::hash(raw);
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        std::vector<std::uint8_t> frame;
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            frame = runtime.begin_admin_step_up(db, admin, Action, fp);
        });
        auto resp = http::Response::aeds_owned(std::move(frame));
        resp.set_no_store();
        return resp;
    }, {http::RatePolicy::Command, true});
}

inline void add_admin_pow_route(http::Router& router, ServerRuntimeContext& runtime, std::string_view path, std::string_view scope_prefix) {
    router.add(http::Method::Post, path, [&runtime, prefix = std::string(scope_prefix)](const http::Request& req) {
        auto admin = runtime.require_admin_pooled(req, false, pg::DbClass::AuthSession);
        return runtime.issue_scoped_pow(req, std::format("{}:{}", prefix, admin.uuid.to_string()));
    }, {http::RatePolicy::Command, true});
}

template <AdminStepUpAction Action, wire::DescribedWireRecord IntentRec, std::uint32_t MaxBytes>
inline void add_admin_step_up_ceremony(
    http::Router& router,
    ServerRuntimeContext& runtime,
    std::string_view begin_path,
    std::string_view complete_path,
    std::string_view avail_path = {}) {
    if (!avail_path.empty()) add_admin_availability(router, runtime, avail_path);
    add_admin_step_up_begin<Action, IntentRec, MaxBytes>(router, runtime, begin_path);
    add_admin_step_up_complete<Action>(router, runtime, complete_path);
}

template <AdminStepUpAction Action, wire::DescribedWireRecord IntentRec, std::uint32_t MaxBytes, bool RefreshSnap = false, typename Fn>
inline void add_admin_step_up_execute(
    http::Router& router,
    ServerRuntimeContext& runtime,
    std::string_view exec_path,
    Fn&& fn,
    bool require_perm = true,
    bool attach_perm_hdr = true) {
    router.add(http::Method::Post, exec_path, [&runtime, f = std::forward<Fn>(fn), require_perm, attach_perm_hdr](const http::Request& req) -> http::Response {
        runtime.precheck_admin_request(req);
        auto cmd = wire::Aeds::decode_record<IntentRec>(req.require_aeds_body(MaxBytes), MaxBytes);
        auto fp = crypto::Sha384::hash(wire::Aeds::encode_record(cmd));
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, require_perm);
        std::string perm_copy = attach_perm_hdr ? admin.permission_session : std::string{};
        bool need_proof = false;
        using Ret = std::invoke_result_t<const decltype(f)&, pg::PgConnection&, const AuthenticatedActor&, const IntentRec&, const std::array<std::uint8_t, 48>&>;
        if constexpr (std::is_void_v<Ret>) {
            runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
                if (!runtime.consume_admin_step_up_proof(db, admin, Action, req.header(wire::headers::MfaProof), fp)) {
                    need_proof = true;
                    return;
                }
                f(db, admin, cmd, fp);
            });
            if (need_proof) return http::Response::aeds_error(428, "MFA_PROOF_REQUIRED", {}, req.trace_id);
            if constexpr (RefreshSnap) {
                { auto rel = std::move(conn); }
                (void)runtime.publications.refresh_coalesced(runtime.pool);
            }
            auto r = http::Response::aeds_empty_success();
            r.set_no_store();
            if (!perm_copy.empty()) r.set_header(wire::headers::AdminPermissionSession, perm_copy);
            return r;
        } else {
            std::optional<Ret> out;
            runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
                if (!runtime.consume_admin_step_up_proof(db, admin, Action, req.header(wire::headers::MfaProof), fp)) {
                    need_proof = true;
                    return;
                }
                out.emplace(f(db, admin, cmd, fp));
            });
            if (need_proof) return http::Response::aeds_error(428, "MFA_PROOF_REQUIRED", {}, req.trace_id);
            if constexpr (RefreshSnap) {
                { auto rel = std::move(conn); }
                (void)runtime.publications.refresh_coalesced(runtime.pool);
            }
            return into_route_response(std::move(*out), perm_copy);
        }
    }, {http::RatePolicy::Command, true});
}

// Pre-route WAF shield evaluation (O(log N) IpCidrTable + UA bot spoof check + custom rules + read-only circuit breaker)
[[nodiscard]] std::optional<http::Response> evaluate_v1_waf_shield(const http::Request& req);
[[nodiscard]] bool evaluate_v1_waf_shield_into(const http::Request& req, std::optional<http::Response>& out_blocked);
[[nodiscard]] bool v1_waf_allows_passkey_availability(const http::Request& req);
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

struct CommentScreeningPolicy {
    bool has_art_pol = false;
    std::string art_mode;
    bool art_allow_anon = true;
    bool art_pre_mod = false;

    bool has_reg_pol = false;
    std::string reg_mode;
    bool reg_pre_mod = false;
    bool reg_allow_anon = true;
    bool auto_block_kw = true;
};

// Screens comment text using pre-fetched article/region policies (0 PG RTTs!) + FlatAcAutomaton + anti-spam
[[nodiscard]] ContentScreeningDecision screen_comment_content_with_policy(
    const CommentScreeningPolicy& pol,
    std::string_view body,
    bool is_anonymous);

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
void run_scheduled_publish_tick(ServerRuntimeContext& runtime);
void run_v1_cluster_and_telemetry_tick(ServerRuntimeContext& runtime);
void run_v1_security_retention_tick(ServerRuntimeContext& runtime) noexcept;
std::int64_t purge_expired_v1_challenges(pg::PgConnection& db);
void record_v1_anonymous_report(pg::PgConnection& db, std::int64_t comment_id, std::string_view reason);
void run_v1_vault_sync_tick(ServerRuntimeContext& runtime);

struct PublicationMediaManifestEntry {
    Uuid asset_id{};
    std::array<std::uint8_t, 48> content_hash{};
    std::int32_t expected_length = 0;
};

// RAII batch of immutable blobs prepared inside `public_media_root/.staging/` outside any DB connection/tx.
// Cleans up un-installed `.staging/` temp files on scope exit; never unlinks finalized content-addressed blobs.
class StagedPublicationMedia {
public:
    struct Entry {
        Uuid asset_id{};
        std::array<std::uint8_t, 48> content_hash{};
        std::string hex;
        std::int32_t expected_length = 0;
        std::string staged_name;
        bool installed = false;
    };

    StagedPublicationMedia() = default;
    StagedPublicationMedia(const StagedPublicationMedia&) = delete;
    StagedPublicationMedia& operator=(const StagedPublicationMedia&) = delete;
    StagedPublicationMedia(StagedPublicationMedia&& other) noexcept
        : public_media_root(std::move(other.public_media_root)), entries_(std::move(other.entries_)) {
        other.entries_.clear();
    }
    StagedPublicationMedia& operator=(StagedPublicationMedia&& other) noexcept {
        if (this != &other) {
            cleanup_remaining();
            public_media_root = std::move(other.public_media_root);
            entries_ = std::move(other.entries_);
            other.entries_.clear();
        }
        return *this;
    }
    ~StagedPublicationMedia() { cleanup_remaining(); }

    [[nodiscard]] bool empty() const noexcept { return entries_.empty(); }
    [[nodiscard]] std::size_t size() const noexcept { return entries_.size(); }
    void cleanup_remaining() noexcept;

    std::string public_media_root;
    std::vector<Entry> entries_;
};

[[nodiscard]] std::vector<PublicationMediaManifestEntry> find_missing_publication_media(
    const ServerRuntimeContext& runtime,
    std::span<const PublicationMediaManifestEntry> manifest);

[[nodiscard]] StagedPublicationMedia stage_publication_media_files(
    const ServerRuntimeContext& runtime,
    std::span<const PublicationMediaManifestEntry> missing);

[[nodiscard]] StagedPublicationMedia prepare_article_revision_media_outside_tx(
    ServerRuntimeContext& runtime,
    std::optional<pg::PgPool::Lease>& conn,
    pg::DbClass db_class,
    std::int32_t article_id,
    std::int64_t revision,
    std::optional<Uuid> required_owner = std::nullopt,
    bool require_not_deleted = false,
    std::span<const Uuid> extra_assets = {});

[[nodiscard]] bool all_publication_media_ready_or_staged(
    const ServerRuntimeContext& runtime,
    pg::PgConnection& db,
    std::int32_t article_id,
    std::int64_t revision,
    const StagedPublicationMedia* staged);

std::size_t recover_abandoned_publication_media_staging(
    const ServerRuntimeContext& runtime,
    bool startup_sweep = false);

void materialize_publication_media(
    ServerRuntimeContext& runtime,
    pg::PgConnection& db,
    std::int32_t article_id,
    std::int64_t publication_id,
    std::int64_t revision,
    StagedPublicationMedia* staged = nullptr);
// Scoped to a single scheduled-publication database transaction.
struct ScheduledTransparencyHead {
    struct Receipt {
        std::int64_t publication_id;
        std::int64_t published_at_ms;
        std::array<std::uint8_t, 48> key_sha;
        std::array<std::uint8_t, 48> receipt_sha;
        std::array<std::uint8_t, pqc::kMlDsa65SigBytes> signature;
        std::string origin;
        std::string key_id;
    };
    std::vector<Receipt> receipts;
    std::shared_ptr<const keystore::PqSigningProvider> signer;

    ScheduledTransparencyHead() = default;
    ScheduledTransparencyHead(const ScheduledTransparencyHead&) = delete;
    ScheduledTransparencyHead& operator=(const ScheduledTransparencyHead&) = delete;
    ~ScheduledTransparencyHead() = default;

    void finish(pg::PgConnection& db);
};
// Bytes read from the source revision under a share lock (verify_against_prev=true)
// or freshly inserted directly into the target revision in the same transaction (verify_against_prev=false).
struct LockedPublicationSource {
    std::int64_t revision;
    std::string_view title;
    std::string_view body;
    bool verify_against_prev = true;
    // Optional pre-fetched proof metadata computed in the caller's write pipeline (saves 1 PG RTT).
    bool prefetched_proof = false;
    bool prefetched_proof_found = false;
    std::array<std::uint8_t, 48> prefetched_content_sha{};
    std::optional<std::array<std::uint8_t, 48>> prefetched_backdrop_sha;
    std::shared_ptr<const keystore::PqSigningProvider> prefetched_signer;
    // Optional pre-locked transparency head fetched in RTT 2 (eliminates RTT 3 and enables parallel 2x ML-DSA-65).
    bool prefetched_head = false;
    std::int64_t prefetched_next_seq = 1;
    std::array<std::uint8_t, 48> prefetched_prev_sha{};
};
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
    std::int64_t outbox_id,
    ScheduledTransparencyHead* deferred_head = nullptr,
    const LockedPublicationSource* locked_source = nullptr,
    pg::PgTransaction* commit_tx = nullptr);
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
