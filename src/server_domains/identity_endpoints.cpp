module fsus.server.domains;

import std;
import fsus.types;
import fsus.sys;
import fsus.secure_mem;
import fsus.drbg;
import fsus.crypto;
import fsus.pqc;
import fsus.json;
import fsus.aeds;
import fsus.contracts;
import fsus.pg;
import fsus.http;
import fsus.server.context;

namespace fsus::server {

namespace {

[[nodiscard]] bool site_passkey_configured(const SiteCapabilities& caps) noexcept {
    return caps.passkey_origin.has_value() && caps.passkey_rp_id.has_value();
}

[[nodiscard]] http::Response make_site_session_response(const SiteCapabilities& caps, const AuthenticatedActor& reader) {
    const bool can_author = reader.is_admin && caps.admin_enabled;
    wire::Session session{reader.handle_or_name, reader.generation, can_author};
    auto resp = http::Response::aeds_owned(wire::Aeds::encode_record(session));
    resp.set_no_store();
    resp.set_header(wire::headers::AccessExpiresAtUtc, format_iso8601_utc(reader.expires_at_ms));
    resp.set_header(wire::headers::CurrentSession, reader.session_id_hex);
    if (can_author) {
        resp.set_header(wire::headers::AdminPermissionSession, reader.permission_session);
        if (caps.appearance_activation) {
            resp.set_header(wire::headers::AdminAppearanceEnabled, "1");
        }
        if (caps.site_config_editor) {
            resp.set_header(wire::headers::AdminSiteConfigEnabled, "1");
        }
    }
    if (caps.site_persistent_refresh && reader.refresh_family_id.has_value() &&
        unix_ms_now() < reader.refresh_idle_expires_at_ms) {
        resp.set_header(wire::headers::SiteRefresh, "persistent");
        crypto::Sha384 sha;
        sha.update(std::string_view("FsusBlog v3 site session continuity"));
        sha.update(reader.uuid.bytes);
        sha.update(reader.refresh_family_id->bytes);
        resp.set_header(wire::headers::SiteSessionContinuity, to_lower_hex(sha.finalize()));
    }
    return resp;
}

[[nodiscard]] std::string compute_site_config_digest(
    std::int64_t revision,
    std::string_view seo_json,
    std::string_view compliance_json) {
    auto h = crypto::Sha384::hash(std::format("{}|{}|{}", revision, seo_json, compliance_json));
    return to_lower_hex(h);
}

} // namespace

std::optional<Uuid> try_register_device_pq_from_request(
    pg::PgConnection& db,
    const Uuid& user_id,
    const http::Request& req,
    std::string_view challenge_binding) {
    auto pk_hdr = req.header(wire::headers::DevicePqPubKey);
    auto sig_hdr = req.header(wire::headers::DevicePqSig);
    const bool has_any = (pk_hdr && !pk_hdr->empty()) || (sig_hdr && !sig_hdr->empty());
    if (!has_any) return std::nullopt;
    if (!pk_hdr || pk_hdr->empty() || !sig_hdr || sig_hdr->empty()) {
        throw BusinessError(Rejection::Invalid, "Both X-Fsus-Device-Pq-PubKey and X-Fsus-Device-Pq-Sig are required to bind a device key.");
    }
    auto pk_bytes = base64url_decode(*pk_hdr);
    auto sig_bytes = base64url_decode(*sig_hdr);
    if (!pk_bytes || pk_bytes->size() != pqc::kMlDsa65PkBytes ||
        !sig_bytes || sig_bytes->size() != pqc::kMlDsa65SigBytes) {
        throw BusinessError(Rejection::Invalid, "Invalid ML-DSA-65 device public key or signature.");
    }
    std::span<const std::uint8_t, pqc::kMlDsa65PkBytes> pk_span(pk_bytes->data(), pqc::kMlDsa65PkBytes);
    std::span<const std::uint8_t, pqc::kMlDsa65SigBytes> sig_span(sig_bytes->data(), pqc::kMlDsa65SigBytes);
    if (!pqc::ml_dsa_65_verify(pk_span, as_bytes(challenge_binding), sig_span, as_bytes("fsus:device-pq:v1"))) {
        throw BusinessError(Rejection::Unauthorized, "Post-quantum device key proof-of-possession signature failed.");
    }

    Uuid dev_id = crypto::make_uuid_v4();
    if (auto id_hdr = req.header(wire::headers::DevicePqId); id_hdr && !id_hdr->empty()) {
        auto parsed = Uuid::parse(*id_hdr);
        if (!parsed || parsed->is_empty()) {
            throw BusinessError(Rejection::Invalid, "Invalid X-Fsus-Device-Pq-Id header.");
        }
        dev_id = *parsed;
    }
    std::string label = "Browser Device";
    if (auto lbl_hdr = req.header(wire::headers::DevicePqLabel); lbl_hdr && !lbl_hdr->empty()) {
        label = std::string(lbl_hdr->substr(0, std::min<std::size_t>(lbl_hdr->size(), 128)));
    }
    auto pk_dig = crypto::Sha384::hash(pk_span);
    db.execute_args(
        "INSERT INTO public.passkey_device_pq_key (device_id, user_id, label, algorithm, public_key, public_key_digest) "
        "VALUES ($1, $2, $3, 'ML_DSA_65', $4, $5) "
        "ON CONFLICT (device_id) DO NOTHING",
        dev_id, user_id, label,
        std::span<const std::uint8_t>(pk_span),
        std::span<const std::uint8_t>(pk_dig));
    return dev_id;
}

void map_identity_endpoints(http::Router& router, ServerRuntimeContext& runtime) {
    using http::Method;
    using http::RatePolicy;

    // 1. Reader SignIn (V2 fail-closed: Passkey required; tickets provision Passkeys, never mint admin sessions!)
    router.add(Method::Post, wire::routes::SignIn, [](const http::Request& req) {
        auto resp = http::Response::aeds_error(401, "Sign in with a Passkey.", "passkey_required", req.trace_id);
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Command});

    router.add(Method::Get, wire::routes::Session, [&runtime](const http::Request& req) {
        if (req.on_reactor_thread) {
            auto auth = runtime.try_reader_cached_nonblocking(req);
            if (auth.status == ServerRuntimeContext::CachedAuthStatus::Miss) return http::Response::defer_to_work_pool();
            if (auth.actor) return make_site_session_response(runtime.capabilities, *auth.actor);
            auto r = http::Response::aeds_error(401, "Authentication required.", {}, req.trace_id);
            r.set_no_store();
            return r;
        }
        if (auto reader = runtime.optional_reader_pooled(req, pg::DbClass::AuthSession)) {
            return make_site_session_response(runtime.capabilities, *reader);
        }
        throw BusinessError(Rejection::Unauthorized, "Authentication required.");
    }, {.rate_policy = RatePolicy::Query, .nonblocking_fast_path = true, .noexcept_fast_path = true});

    router.add(Method::Get, wire::routes::SiteRefreshAuthority, [&runtime](const http::Request& req) {
        const auto& caps = runtime.capabilities;
        if (req.on_reactor_thread) {
            auto auth = runtime.try_reader_cached_nonblocking(req);
            if (auth.status == ServerRuntimeContext::CachedAuthStatus::Miss) return http::Response::defer_to_work_pool();
            if (auth.actor) return make_site_session_response(caps, *auth.actor);
        } else if (auto reader = runtime.optional_reader_pooled(req, pg::DbClass::AuthSession)) {
            return make_site_session_response(caps, *reader);
        }
        const bool has_refresh = req.cookie(caps.site_refresh_cookie_name(req.is_https)).has_value();
        auto resp = http::Response::aeds_error(401, "Authentication required.",
            has_refresh ? "" : "site_refresh_unavailable", req.trace_id);
        if (!has_refresh && v1_waf_allows_passkey_availability(req)) {
            resp.set_header(wire::headers::SitePasskeyAvailable, site_passkey_configured(caps) ? "1" : "0");
        }
        return resp;
    }, {.rate_policy = RatePolicy::Query, .nonblocking_fast_path = true, .noexcept_fast_path = true});

    add_admin_cached_route(router, runtime, Method::Get, wire::routes::AuthoringSession, [](const AuthenticatedActor& admin, const http::Request&) {
        wire::Session s{admin.handle_or_name, admin.generation, true};
        auto resp = http::Response::aeds_owned(wire::Aeds::encode_record(s));
        resp.set_no_store();
        resp.set_header(wire::headers::AccessExpiresAtUtc, format_iso8601_utc(admin.expires_at_ms));
        resp.set_header(wire::headers::CurrentSession, admin.session_id_hex);
        resp.set_header(wire::headers::AdminPermissionSession, admin.permission_session);
        return resp;
    }, RatePolicy::Query, false, false, true);

    router.add(Method::Post, wire::routes::SignOut, [&runtime](const http::Request& req) {
        if (req.cookie(runtime.capabilities.session_cookie_name()).has_value()) {
            auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
            if (auto reader = runtime.optional_reader(conn.get(), req)) {
                runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
                    db.execute_args(
                        "WITH retired AS (DELETE FROM public.user_session WHERE digest = $1 RETURNING user_id, sign_in_id) "
                        "UPDATE public.admin_sign_in si "
                        "SET ended_at = LEAST(si.expires_at, GREATEST(si.started_at, date_trunc('milliseconds', pg_catalog.clock_timestamp()))) "
                        "FROM retired WHERE retired.sign_in_id IS NOT NULL "
                        "  AND si.principal_id = retired.user_id AND si.id = retired.sign_in_id AND si.ended_at IS NULL",
                        reader->token_digest);
                });
                if (runtime.session_cache) {
                    runtime.session_cache->invalidate_digest(reader->token_digest);
                }
                if (runtime.admin_session_digests) {
                    runtime.admin_session_digests->evict(reader->token_digest);
                }
            }
        }
        auto resp = http::Response::aeds_empty_success();
        resp.set_no_store();
        clear_session_cookie(runtime.capabilities, req, resp);
        if (runtime.capabilities.site_persistent_refresh) {
            const bool sec = req.is_https || (runtime.capabilities.public_scheme == "https");
            http::CookieOptions ropts;
            ropts.http_only = true;
            ropts.secure = sec;
            ropts.same_site = "Strict";
            ropts.path = "/api/v2/identity/refresh";
            ropts.max_age_seconds = 0;
            resp.add_set_cookie(sec ? "__Secure-FsusSiteRefresh" : "fsus-v2-site-refresh", "", ropts);
        }
        return resp;
    }, {RatePolicy::Command});

    // 2. Site Refresh, Sessions & Display Name
    router.add(Method::Get, wire::routes::SiteRefreshAvailability, [&runtime](const http::Request&) {
        auto resp = runtime.capabilities.site_persistent_refresh
            ? http::Response::aeds_empty_success()
            : http::Response::aeds_error(404, "Persistent refresh is disabled.", {}, {});
        resp.set_no_store();
        if (runtime.capabilities.site_persistent_refresh) {
            resp.set_header(wire::headers::SiteRefresh, "1");
        }
        return resp;
    });

    add_reader_route(router, runtime, Method::Get, wire::routes::SiteSessions, [](pg::PgConnection& db, const AuthenticatedActor& actor, const http::Request&) {
        const std::size_t max_rows = static_cast<std::size_t>(wire::limits::SiteSessionListSize);
        auto rows = db.query_args(
            "SELECT encode(digest, 'hex'), expires_at, passkey_credential_id IS NOT NULL, totp_verified_at IS NOT NULL "
            "FROM public.user_session WHERE user_id = $1 AND generation = $2 AND expires_at > pg_catalog.clock_timestamp() "
            "ORDER BY (digest = $3) DESC, expires_at DESC, digest ASC LIMIT $4",
            actor.uuid, actor.generation, actor.token_digest, static_cast<std::int32_t>(max_rows + 1));
        const bool has_more = rows.row_count() > max_rows;
        const std::size_t count = std::min(rows.row_count(), max_rows);
        auto w = wire::Writer::for_aeds_frame();
        w.boolean(has_more);
        w.i32(static_cast<std::int32_t>(count));
        for (std::size_t i = 0; i < count; ++i) {
            const auto& r = rows.rows[i];
            std::string sid = r[0].as_str();
            const bool is_cur = (sid == actor.session_id_hex);
            const bool is_passkey = r[2].as_bool();
            const std::int32_t method = is_passkey ? 2 : 1; // 1=ticket, 2=passkey (V2 site-sessions.ts parity)
            const bool mfa = is_passkey && r[3].as_bool();
            w.text(sid, wire::limits::SiteSessionIdBytes);
            w.i64(r[1].as_unix_ms());
            w.boolean(is_cur);
            w.i32(method);
            w.boolean(mfa);
        }
        auto resp = http::Response::aeds_owned(wire::Aeds::seal_writer(std::move(w), wire::FrameType::SiteSessionList));
        resp.set_no_store();
        return resp;
    });

    router.add(Method::Post, wire::routes::SiteSessionRevoke, [&runtime](const http::Request& req) {
        auto id_sv = req.route_param("id");
        if (!id_sv || !is_lower_hex(*id_sv, 96)) {
            throw BusinessError(Rejection::Invalid, "Invalid session identifier.");
        }
        auto target_dig = from_hex(*id_sv, true);
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto actor = runtime.require_reader(conn.get(), req);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            auto del = db.scalar_args(
                "WITH retired AS (DELETE FROM public.user_session WHERE digest = $1 AND user_id = $2 RETURNING user_id, sign_in_id), "
                "stamped AS ("
                "  UPDATE public.admin_sign_in si "
                "  SET ended_at = LEAST(si.expires_at, GREATEST(si.started_at, date_trunc('milliseconds', pg_catalog.clock_timestamp()))) "
                "  FROM retired WHERE retired.sign_in_id IS NOT NULL "
                "    AND si.principal_id = retired.user_id AND si.id = retired.sign_in_id AND si.ended_at IS NULL"
                ") SELECT COUNT(*) FROM retired",
                *target_dig, actor.uuid);
            if (!del || del->as_i64() == 0) throw BusinessError(Rejection::NotFound, "Session not found.");
        });
        if (target_dig && target_dig->size() == 48) {
            std::array<std::uint8_t, 48> d{};
            std::memcpy(d.data(), target_dig->data(), 48);
            if (runtime.session_cache) runtime.session_cache->invalidate_digest(d);
            if (runtime.admin_session_digests) runtime.admin_session_digests->evict(d);
        }
        return http::Response::aeds_empty_success();
    }, {RatePolicy::Command});

    add_reader_route(router, runtime, Method::Post, wire::routes::SiteSessionsRevokeOthers, [&runtime](pg::PgConnection& conn_db, const AuthenticatedActor& actor, const http::Request&) {
        runtime.lease.run_protected_on(conn_db, [&](pg::PgConnection& db) {
            db.execute_args(
                "WITH retired AS (DELETE FROM public.user_session WHERE user_id = $1 AND digest <> $2 RETURNING user_id, sign_in_id) "
                "UPDATE public.admin_sign_in si "
                "SET ended_at = LEAST(si.expires_at, GREATEST(si.started_at, date_trunc('milliseconds', pg_catalog.clock_timestamp()))) "
                "FROM retired WHERE retired.sign_in_id IS NOT NULL "
                "  AND si.principal_id = retired.user_id AND si.id = retired.sign_in_id AND si.ended_at IS NULL",
                actor.uuid, actor.token_digest);
        });
        if (runtime.session_cache) {
            runtime.session_cache->invalidate_actor(actor.uuid, false);
        }
        if (actor.is_admin) {
            runtime.refresh_active_admin_sessions(conn_db);
        }
        return http::Response::aeds_empty_success();
    }, RatePolicy::Command);

    add_reader_route(router, runtime, Method::Get, wire::routes::SiteDisplayName, [](pg::PgConnection& db, const AuthenticatedActor& actor, const http::Request&) {
        auto cell = db.scalar_args("SELECT display_name FROM public.comment_public_handle WHERE user_id = $1", actor.uuid);
        wire::SiteDisplayNameState st;
        st.display_name = cell ? cell->as_str() : actor.handle_or_name;
        return aeds_no_store(st);
    });

    router.add(Method::Post, wire::routes::SiteDisplayName, [&runtime](const http::Request& req) {
        auto cmd = wire::Aeds::decode_record<wire::SiteDisplayNameCommand>(
            req.require_aeds_body(wire::limits::SiteDisplayNameFrameBytes),
            wire::limits::SiteDisplayNameFrameBytes);
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto actor = runtime.require_reader(conn.get(), req);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            db.execute_args("INSERT INTO public.comment_public_handle (user_id, display_name) VALUES ($1, $2) "
                "ON CONFLICT (user_id) DO UPDATE SET display_name = EXCLUDED.display_name",
                actor.uuid, cmd.display_name);
        });
        wire::SiteDisplayNameState st{cmd.display_name};
        return aeds_no_store(st);
    }, {RatePolicy::Command});

    // 3. Reader WebAuthn Passkeys & MFA (TOTP + Recovery Codes + Recovery Key)
    router.add(Method::Get, wire::routes::PasskeyAvailability, [&runtime](const http::Request&) {
        auto resp = site_passkey_configured(runtime.capabilities)
            ? http::Response::aeds_empty_success()
            : http::Response::aeds_error(404, "Passkey authentication is not configured.", {}, {});
        resp.set_no_store();
        return resp;
    });

    router.add(Method::Post, wire::routes::PasskeyLoginBegin, [&runtime](const http::Request&) {
        if (!runtime.capabilities.passkey_origin || !runtime.capabilities.passkey_rp_id) {
            throw BusinessError(Rejection::NotFound, "Passkey authentication is unavailable.");
        }
        auto [state_tok, state_dig] = crypto::generate_token_43_sha384();
        auto challenge = crypto::random_bytes(32);

        std::string opts_str = json::stringify(json::obj(
            "challenge", base64url_encode(challenge),
            "rpId", *runtime.capabilities.passkey_rp_id));

        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            db.execute_args("INSERT INTO public.passkey_challenge (digest, options, expires_at) "
                "VALUES ($1, $2, pg_catalog.clock_timestamp() + interval '5 minutes')",
                state_dig, opts_str);
        });

        auto frame = contracts::encode_passkey_login_begin_frame(
            state_tok, 60000, *runtime.capabilities.passkey_rp_id, challenge);
        return aeds_no_store(std::move(frame));
    }, {RatePolicy::Command});

    router.add(Method::Post, wire::routes::PasskeyLoginComplete, [&runtime](const http::Request& req) {
        if (!runtime.capabilities.passkey_origin || !runtime.capabilities.passkey_rp_id) {
            throw BusinessError(Rejection::NotFound, "Passkey authentication is unavailable.");
        }
        auto input = contracts::decode_passkey_login_complete_frame(
            req.require_aeds_body(wire::limits::MaxPasskeyFrameBytes), true);
        auto state_dig = crypto::hash_session_token_384(input.state_token);
        if (!state_dig) throw BusinessError(Rejection::Unauthorized, "Invalid passkey state token.");

        std::int32_t account_id = 0;
        bool is_admin_account = false;
        std::optional<std::string> mfa_pending_token;
        std::optional<std::string> mfa_binding_cookie;
        std::string session_tok;
        std::optional<std::string> refresh_tok;
        std::int64_t refresh_expires_ms = 0;
        const bool persistent = input.remember_me && runtime.capabilities.site_persistent_refresh;
        std::int64_t expires_ms = unix_ms_now() + 8LL * 3600 * 1000;

        // Phase 1 (1 RTT): Atomically consume one-time challenge (gated on enabled credential) + fetch credential & active PQ keys, then release DB conn!
        std::vector<std::uint8_t> expected_challenge;
        std::int64_t challenge_started_ms = 0;
        Uuid user_id{};
        std::vector<std::uint8_t> pub_key;
        std::uint32_t stored_cnt = 0;
        std::vector<std::uint8_t> expected_handle;
        std::int64_t user_gen = 0;
        std::int64_t gen_changed_ms = 0;
        std::vector<std::pair<Uuid, std::vector<std::uint8_t>>> active_pq_keys;
        {
            bool ch_existed = false;
            bool cred_ok = false;
            std::string ch_opts_str;
            const std::array<pg::PgParam, 2> p_phase1 = {
                pg::PgParam::bytea_view(*state_dig),
                pg::PgParam::bytea_view(input.raw_id),
            };
            const std::array<pg::PgParam, 1> p_pq = {
                pg::PgParam::bytea_view(input.raw_id),
            };
            const std::array<pg::PgPipelineItem, 2> phase1_pipe = {{
                {
                    "WITH cred AS ("
                    "  SELECT pc.user_id, pc.public_key, pc.sign_count, ps.account_id, ps.user_handle,"
                    "         u.enabled, u.generation, u.role, u.generation_changed_at "
                    "  FROM public.passkey_credential pc "
                    "  JOIN public.passkey_subject ps ON ps.user_id = pc.user_id "
                    "  JOIN public.blog_user u ON u.id = pc.user_id "
                    "  WHERE pc.credential_id = $2"
                    "), ch_exists AS ("
                    "  SELECT 1 AS ok FROM public.passkey_challenge "
                    "  WHERE digest = $1 AND user_id IS NULL AND expires_at > pg_catalog.clock_timestamp()"
                    "), ch AS ("
                    "  DELETE FROM public.passkey_challenge "
                    "  WHERE digest = $1 AND user_id IS NULL AND expires_at > pg_catalog.clock_timestamp() "
                    "    AND EXISTS (SELECT 1 FROM cred WHERE enabled) "
                    "  RETURNING options, started_at"
                    ") "
                    "SELECT EXISTS (SELECT 1 FROM ch_exists), ch.options, ch.started_at, "
                    "       cred.user_id, cred.public_key, cred.sign_count, cred.account_id, "
                    "       cred.user_handle, cred.enabled, cred.generation, cred.role, cred.generation_changed_at "
                    "FROM (SELECT 1) AS _one LEFT JOIN ch ON true LEFT JOIN cred ON true",
                    p_phase1,
                    [&](const pg::PgRowView& rv) {
                        if (rv.size() < 12) return;
                        ch_existed = !rv.is_null(0) && rv.as_bool(0);
                        if (!rv.is_null(1)) ch_opts_str = rv.as_str(1);
                        if (!rv.is_null(2)) challenge_started_ms = rv.as_unix_ms(2);
                        if (!rv.is_null(3) && !rv.is_null(8) && rv.as_bool(8)) {
                            cred_ok = true;
                            user_id = rv.as_uuid(3);
                            pub_key = rv.as_bytes(4);
                            stored_cnt = static_cast<std::uint32_t>(rv.as_i64(5));
                            account_id = rv.as_i32(6);
                            expected_handle = rv.as_bytes(7);
                            user_gen = rv.as_i64(9);
                            is_admin_account = (rv.as_str(10) == "admin");
                            gen_changed_ms = rv.as_unix_ms(11);
                        }
                    },
                    false,
                },
                {
                    "SELECT pq.device_id, pq.public_key "
                    "FROM public.passkey_device_pq_key pq "
                    "JOIN public.passkey_credential pc ON pc.user_id = pq.user_id "
                    "WHERE pc.credential_id = $1 AND pq.revoked_at IS NULL",
                    p_pq,
                    [&](const pg::PgRowView& rv) {
                        if (rv.size() >= 2) {
                            active_pq_keys.emplace_back(rv.as_uuid(0), rv.as_bytes(1));
                        }
                    },
                    false,
                },
            }};
            auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
            runtime.lease.run_protected_pipeline_discard_on(conn.get(), phase1_pipe);
            if (!ch_existed) {
                throw BusinessError(Rejection::Unauthorized, "Passkey login challenge expired or invalid.");
            }
            if (!cred_ok) {
                throw BusinessError(Rejection::Unauthorized, "Passkey credential is not recognized.");
            }
            auto opts_val = json::parse(ch_opts_str);
            auto chall_b64 = opts_val ? opts_val->find("challenge") : nullptr;
            auto ec = chall_b64 ? base64url_decode(chall_b64->as_str()) : std::nullopt;
            if (!ec) throw BusinessError(Rejection::Unauthorized, "Corrupt passkey challenge.");
            expected_challenge = std::move(*ec);
        } // DB connection & row locks released BEFORE WebAuthn & ML-DSA-65 cryptographic verification!

        // Phase 2: Pure CPU cryptography (ECDSA/Ed25519/RSA WebAuthn + ML-DSA-65 device binding) with 0 DB locks!
        if (challenge_started_ms < gen_changed_ms) {
            throw BusinessError(Rejection::Unauthorized, "Account security state changed before sign-in completed.");
        }
        if (!input.user_handle.empty() && !crypto::fixed_time_equals(input.user_handle, expected_handle)) {
            throw BusinessError(Rejection::Unauthorized, "Passkey user handle mismatch.");
        }
        auto verified = crypto::verify_webauthn_assertion(
            *runtime.capabilities.passkey_rp_id,
            *runtime.capabilities.passkey_origin,
            expected_challenge,
            pub_key,
            stored_cnt,
            input.authenticator_data,
            input.client_data_json,
            input.signature,
            true);
        if (!verified) {
            throw BusinessError(Rejection::Unauthorized, "Passkey cryptographic assertion failed.");
        }

        std::optional<Uuid> bound_device_pq_id;
        {
            auto id_hdr = req.header(wire::headers::DevicePqId);
            auto sig_hdr = req.header(wire::headers::DevicePqSig);
            const bool has_headers = (id_hdr && !id_hdr->empty()) || (sig_hdr && !sig_hdr->empty());
            if (active_pq_keys.empty()) {
                if (has_headers) {
                    throw BusinessError(Rejection::Unauthorized, "No active bound post-quantum device key exists for this account.");
                }
            } else {
                if (!id_hdr || id_hdr->empty() || !sig_hdr || sig_hdr->empty()) {
                    throw BusinessError(Rejection::Unauthorized, "Post-quantum device signature headers are required for this account.");
                }
                auto dev_id = Uuid::parse(*id_hdr);
                if (!dev_id || dev_id->is_empty()) {
                    throw BusinessError(Rejection::Unauthorized, "Invalid post-quantum device identifier.");
                }
                auto sig_bytes = base64url_decode(*sig_hdr);
                if (!sig_bytes || sig_bytes->size() != pqc::kMlDsa65SigBytes) {
                    throw BusinessError(Rejection::Unauthorized, "Invalid ML-DSA-65 device signature.");
                }
                const std::vector<std::uint8_t>* matched_pk = nullptr;
                for (const auto& [did, pk] : active_pq_keys) {
                    if (did == *dev_id && pk.size() == pqc::kMlDsa65PkBytes) { matched_pk = &pk; break; }
                }
                if (!matched_pk) {
                    throw BusinessError(Rejection::Unauthorized, "Unrecognized or revoked post-quantum device key.");
                }
                if (!pqc::ml_dsa_65_verify(
                        std::span<const std::uint8_t, pqc::kMlDsa65PkBytes>(matched_pk->data(), pqc::kMlDsa65PkBytes),
                        as_bytes(input.state_token),
                        std::span<const std::uint8_t, pqc::kMlDsa65SigBytes>(sig_bytes->data(), pqc::kMlDsa65SigBytes),
                        as_bytes("fsus:device-pq:v1"))) {
                    throw BusinessError(Rejection::Unauthorized, "Post-quantum device signature verification failed.");
                }
                bound_device_pq_id = *dev_id;
            }
        }

        // Phase 3 (2 RTTs): Ultra-short CAS write tx enforcing sign_count & user generation atomicity!
        // RTT 1: BEGIN+guard + SELECT blog_user FOR UPDATE + optional PQ touch + passkey sign_count CAS + MFA check (strict FIFO lock order).
        // RTT 2: mfa_flow OR (admin_sign_in + user_session + optional refresh) + fused COMMIT.
        std::optional<std::array<std::uint8_t, 48>> active_admin_sdig;
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        bool user_ok = false;
        bool pq_updated = false;
        bool cred_updated = false;
        bool has_mfa = false;
        const std::array<pg::PgParam, 1> u_p = {pg::PgParam::uuid(user_id)};
        std::array<pg::PgParam, 2> pq_p{};
        const std::array<pg::PgParam, 4> cred_p = {
            pg::PgParam::i64(static_cast<std::int64_t>(verified->sign_count)),
            pg::PgParam::boolean(verified->backup_state),
            pg::PgParam::bytea_view(input.raw_id),
            pg::PgParam::i64(static_cast<std::int64_t>(stored_cnt)),
        };
        const std::array<pg::PgParam, 1> mfa_p = {pg::PgParam::uuid(user_id)};
        std::array<pg::PgPipelineItem, 4> pre_pipe{};
        std::size_t npre = 0;
        pre_pipe[npre++] = {
            "SELECT enabled, generation, generation_changed_at FROM public.blog_user WHERE id = $1 FOR UPDATE",
            u_p,
            [&](const pg::PgRowView& rv) {
                if (rv.size() >= 3 && rv.as_bool(0) && rv.as_i64(1) == user_gen &&
                    challenge_started_ms >= rv.as_unix_ms(2)) {
                    user_ok = true;
                }
            },
            false,
        };
        if (bound_device_pq_id) {
            pq_p = {pg::PgParam::uuid(user_id), pg::PgParam::uuid(*bound_device_pq_id)};
            pre_pipe[npre++] = {
                "UPDATE public.passkey_device_pq_key SET last_used_at = pg_catalog.clock_timestamp() "
                "WHERE user_id = $1 AND device_id = $2 AND revoked_at IS NULL RETURNING 1",
                pq_p,
                [&](const pg::PgRowView&) { pq_updated = true; },
                false,
            };
        }
        pre_pipe[npre++] = {
            "UPDATE public.passkey_credential SET sign_count = $1, backed_up = $2, last_used_at = pg_catalog.clock_timestamp() "
            "WHERE credential_id = $3 AND sign_count = $4 RETURNING 1",
            cred_p,
            [&](const pg::PgRowView&) { cred_updated = true; },
            false,
        };
        pre_pipe[npre++] = {
            "SELECT EXISTS (SELECT 1 FROM public.mfa_totp WHERE user_id = $1)",
            mfa_p,
            [&](const pg::PgRowView& rv) {
                if (!rv.is_null(0)) has_mfa = rv.as_bool(0);
            },
            true,
        };
        runtime.lease.run_protected_tx_with_prelude_on(
            conn.get(), std::span<const pg::PgPipelineItem>(pre_pipe.data(), npre),
            [&](pg::PgConnection&, pg::PgTransaction& tx) {
            if (!user_ok) {
                throw BusinessError(Rejection::Unauthorized, "Account security state changed before sign-in completed.");
            }
            if (bound_device_pq_id && !pq_updated) {
                throw BusinessError(Rejection::Unauthorized, "Unrecognized or revoked post-quantum device key.");
            }
            if (!cred_updated) {
                throw BusinessError(Rejection::Unauthorized, "Passkey credential state changed concurrently.");
            }

            if (has_mfa) {
                auto [mtok, _mdig_unused] = crypto::generate_token_43_sha384();
                auto [btok, _bdig_unused] = crypto::generate_token_43_sha384();
                auto mdig = crypto::Sha384::hash(mtok);
                auto bdig = crypto::Sha384::hash(btok);
                std::vector<std::uint8_t> scope;
                scope.reserve(48 + input.raw_id.size());
                scope.insert(scope.end(), bdig.begin(), bdig.end());
                scope.insert(scope.end(), input.raw_id.begin(), input.raw_id.end());

                mfa_pending_token = mtok;
                mfa_binding_cookie = btok;
                std::string mfa_opts = bound_device_pq_id
                    ? json::stringify(json::obj("persistent", persistent, "devicePqId", bound_device_pq_id->to_string()))
                    : (persistent ? "persistent" : "");
                std::array<pg::PgParam, 5> mp = {
                    pg::PgParam::bytea_view(mdig), pg::PgParam::uuid(user_id),
                    pg::PgParam::i64(user_gen), pg::PgParam::bytea_view(scope),
                    pg::PgParam::text_view(mfa_opts),
                };
                std::array<pg::PgPipelineItem, 1> mpipe = {{
                    {
                        "INSERT INTO public.mfa_flow (digest, user_id, generation, kind, scope, options, expires_at) "
                        "VALUES ($1, $2, $3, 3, $4, $5, pg_catalog.clock_timestamp() + interval '5 minutes')",
                        mp, {}, true,
                    }
                }};
                runtime.lease.require_current();
                tx.commit_fused_discard(mpipe);
            } else {
                std::array<std::uint8_t, 32> raw_s{};
                drbg::fill_random(raw_s);
                session_tok.resize_and_overwrite(64, [&](char* dst, std::size_t n) noexcept {
                    to_lower_hex_into(dst, raw_s);
                    return n;
                });
                const auto sdig = crypto::Sha384::hash(raw_s);
                sec::secure_zero(raw_s);

                std::array<pg::PgParam, 5> sp = {
                    pg::PgParam::bytea_view(sdig),
                    pg::PgParam::uuid(user_id),
                    pg::PgParam::i64(user_gen),
                    pg::PgParam::bytea_view(input.raw_id),
                    bound_device_pq_id ? pg::PgParam::uuid(*bound_device_pq_id) : pg::PgParam::null(pg::oid::Uuid),
                };
                std::array<pg::PgPipelineItem, 2> final_pipe{};
                std::size_t nfinal = 0;
                final_pipe[nfinal++] = {
                    is_admin_account
                        ? "WITH ts AS ("
                          "  SELECT date_trunc('milliseconds', pg_catalog.clock_timestamp()) AS started_at,"
                          "         date_trunc('milliseconds', pg_catalog.clock_timestamp() + interval '8 hours') AS expires_at"
                          "), si AS ("
                          "  INSERT INTO public.admin_sign_in (principal_id, started_at, expires_at)"
                          "  SELECT $2, ts.started_at, ts.expires_at FROM ts RETURNING id, expires_at"
                          ") "
                          "INSERT INTO public.user_session (digest, user_id, generation, expires_at, passkey_credential_id, device_pq_id, sign_in_id) "
                          "SELECT $1, $2, $3, si.expires_at, $4, $5, si.id FROM si RETURNING expires_at"
                        : "INSERT INTO public.user_session (digest, user_id, generation, expires_at, passkey_credential_id, device_pq_id, sign_in_id) "
                          "VALUES ($1, $2, $3, date_trunc('milliseconds', pg_catalog.clock_timestamp() + interval '8 hours'), $4, $5, NULL) "
                          "RETURNING expires_at",
                    sp,
                    [&](const pg::PgRowView& rv) {
                        if (!rv.is_null(0)) expires_ms = rv.as_unix_ms(0);
                    },
                    true,
                };
                std::array<std::uint8_t, 48> rdig{};
                Uuid fam_id{};
                std::array<pg::PgParam, 3> rp{};
                if (persistent) {
                    std::array<std::uint8_t, 32> raw_r{};
                    drbg::fill_random(raw_r);
                    std::string rtok;
                    rtok.resize_and_overwrite(64, [&](char* dst, std::size_t n) noexcept {
                        to_lower_hex_into(dst, raw_r);
                        return n;
                    });
                    refresh_tok = std::move(rtok);
                    rdig = crypto::Sha384::hash(raw_r);
                    sec::secure_zero(raw_r);
                    fam_id = crypto::make_uuid_v4();
                    refresh_expires_ms = unix_ms_now() + 30LL * 24 * 3600 * 1000;
                    rp = {pg::PgParam::uuid(fam_id), pg::PgParam::bytea_view(sdig), pg::PgParam::bytea_view(rdig)};
                    final_pipe[nfinal++] = {
                        "INSERT INTO public.site_session_refresh "
                        "(family_id, access_digest, refresh_digest, generation, idle_expires_at, absolute_expires_at, rotated_at) "
                        "VALUES ($1, $2, $3, 0, statement_timestamp() + interval '720 hours', "
                        "        statement_timestamp() + interval '2160 hours', statement_timestamp()) "
                        "RETURNING idle_expires_at",
                        rp,
                        [&](const pg::PgRowView& rv) {
                            if (!rv.is_null(0)) refresh_expires_ms = rv.as_unix_ms(0);
                        },
                        true,
                    };
                }
                runtime.lease.require_current();
                tx.commit_fused_discard(std::span<const pg::PgPipelineItem>(final_pipe.data(), nfinal));
                if (is_admin_account) active_admin_sdig = sdig;
            }
        });
        if (active_admin_sdig && runtime.admin_session_digests) {
            runtime.admin_session_digests->mark_active(*active_admin_sdig);
        }

        auto frame = (!mfa_pending_token && is_admin_account && runtime.capabilities.admin_enabled)
            ? contracts::encode_auth_authenticated_admin_frame(account_id)
            : contracts::encode_auth_authenticated_reader_frame(
                  account_id,
                  mfa_pending_token ? std::optional<std::string_view>(*mfa_pending_token) : std::nullopt);
        auto resp = http::Response::aeds_owned(std::move(frame));
        resp.set_no_store();
        if (!session_tok.empty()) {
            attach_session_cookie(runtime.capabilities, req, resp, session_tok,
                                  refresh_tok ? refresh_expires_ms : expires_ms);
            if (refresh_tok) {
                const bool sec = req.is_https || (runtime.capabilities.public_scheme == "https");
                http::CookieOptions ropts;
                ropts.http_only = true;
                ropts.secure = sec;
                ropts.same_site = "Strict";
                ropts.path = "/api/v2/identity/refresh";
                ropts.expires_unix_ms = refresh_expires_ms;
                resp.add_set_cookie(sec ? "__Secure-FsusSiteRefresh" : "fsus-v2-site-refresh", *refresh_tok, ropts);
                resp.set_header(wire::headers::SiteRefresh, "persistent");
            }
        }
        if (mfa_binding_cookie) {
            http::CookieOptions mopts;
            mopts.http_only = true;
            mopts.secure = req.is_https || (runtime.capabilities.public_scheme == "https");
            mopts.same_site = "Strict";
            mopts.path = wire::routes::MfaChallengeVerify;
            mopts.max_age_seconds = 300;
            resp.add_set_cookie("fsus-v2-mfa-login", *mfa_binding_cookie, mopts);
        }
        return resp;
    }, {RatePolicy::Command});

    // PasskeyProvisionBegin/Complete: V2 ticket + ceremony cookie (not active reader session!)
    router.add(Method::Post, wire::routes::PasskeyProvisionBegin, [&runtime](const http::Request& req) {
        if (!runtime.capabilities.passkey_origin || !runtime.capabilities.passkey_rp_id) {
            throw BusinessError(Rejection::NotFound, "Passkey provisioning is unavailable.");
        }
        auto cmd = wire::Aeds::decode_record<wire::SignIn>(
            req.require_aeds_body(wire::limits::MaxSignInFrameBytes),
            wire::limits::MaxSignInFrameBytes);
        auto ticket_dig = crypto::hash_session_token_384(cmd.ticket);
        if (!ticket_dig) {
            throw BusinessError(Rejection::Unauthorized, "Invalid provisioning ticket.");
        }

        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto [state_tok, state_dig] = crypto::generate_token_43_sha384();
        auto [bind_tok, bind_dig] = crypto::generate_token_43_sha384();
        auto challenge = crypto::random_bytes(32);
        std::string user_name;
        std::vector<std::uint8_t> user_handle;
        std::vector<std::vector<std::uint8_t>> existing_creds;

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            auto trows = db.query_args("SELECT lt.user_id, u.name, u.enabled, u.generation "
                "FROM public.login_ticket lt JOIN public.blog_user u ON u.id = lt.user_id "
                "WHERE lt.digest = $1 AND lt.expires_at > pg_catalog.clock_timestamp() FOR UPDATE OF lt, u",
                *ticket_dig);
            if (trows.empty() || !trows[0][2].as_bool()) {
                throw BusinessError(Rejection::Unauthorized, "Provisioning ticket is invalid or expired.");
            }
            Uuid uid = trows[0][0].as_uuid();
            user_name = trows[0][1].as_str();
            std::int64_t ugen = trows[0][3].as_i64();

            std::array<pg::PgParam, 1> up = {pg::PgParam::uuid(uid)};
            auto srows = db.query("SELECT user_handle FROM public.passkey_subject WHERE user_id = $1", up);
            if (srows.empty()) {
                user_handle = crypto::random_bytes(32);
                db.execute_args("INSERT INTO public.passkey_subject (user_id, user_handle) VALUES ($1, $2)", uid, user_handle);
            } else {
                user_handle = srows[0][0].as_bytes();
            }

            auto crows = db.query("SELECT credential_id FROM public.passkey_credential WHERE user_id = $1", up);
            for (const auto& r : crows.rows) existing_creds.push_back(r[0].as_bytes());

            std::string opts_str = json::stringify(json::obj(
                "challenge", base64url_encode(challenge),
                "rpId", *runtime.capabilities.passkey_rp_id,
                "ticketDigestHex", to_lower_hex(*ticket_dig)));

            db.execute_args("INSERT INTO public.passkey_challenge (digest, user_id, generation, options, expires_at, binding_digest) "
                "VALUES ($1, $2, $3, $4, pg_catalog.clock_timestamp() + interval '5 minutes', $5)",
                state_dig, uid, ugen, opts_str, bind_dig);
        });

        auto frame = contracts::encode_passkey_register_begin_frame(
            state_tok, 60000, *runtime.capabilities.passkey_rp_id, "FsusBlog",
            user_name, user_name, user_handle, challenge,
            crypto::DefaultCoseAlgorithms, existing_creds);
        auto resp = http::Response::aeds_owned(std::move(frame));
        resp.set_no_store();
        http::CookieOptions copts;
        copts.http_only = true;
        copts.secure = req.is_https || (runtime.capabilities.public_scheme == "https");
        copts.same_site = "Strict";
        copts.path = "/api/v2/identity/passkey/register";
        copts.max_age_seconds = 300;
        resp.add_set_cookie("fsus-v2-passkey-ceremony", bind_tok, copts);
        return resp;
    }, {RatePolicy::Command});

    router.add(Method::Post, wire::routes::PasskeyProvisionComplete, [&runtime](const http::Request& req) {
        if (!runtime.capabilities.passkey_origin || !runtime.capabilities.passkey_rp_id) {
            throw BusinessError(Rejection::NotFound, "Passkey provisioning is unavailable.");
        }
        auto input = contracts::decode_passkey_register_complete_frame(
            req.require_aeds_body(wire::limits::MaxPasskeyFrameBytes));
        auto state_dig = crypto::hash_session_token_384(input.state_token);
        auto ceremony_tok = req.cookie("fsus-v2-passkey-ceremony");
        auto bind_dig = ceremony_tok ? crypto::hash_session_token_384(*ceremony_tok) : std::nullopt;
        if (!state_dig || !bind_dig) {
            throw BusinessError(Rejection::Unauthorized, "Passkey provisioning ceremony binding is required.");
        }

        // Phase 1: Read challenge options (without holding a DB tx across CBOR/WebAuthn & ML-DSA-65 verification!).
        Uuid uid{};
        std::int64_t expected_gen = 0;
        std::vector<std::uint8_t> expected_challenge;
        std::optional<std::vector<std::uint8_t>> ticket_digest_bytes;
        {
            auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
            auto crows = conn.get().query_args(
                "SELECT user_id, generation, options FROM public.passkey_challenge "
                "WHERE digest = $1 AND binding_digest = $2 AND user_id IS NOT NULL "
                "  AND expires_at > pg_catalog.clock_timestamp()",
                *state_dig, *bind_dig);
            if (crows.empty()) {
                throw BusinessError(Rejection::Unauthorized, "Passkey registration challenge expired or invalid.");
            }
            uid = crows[0][0].as_uuid();
            expected_gen = crows[0][1].as_i64();
            auto opts_val = json::parse(crows[0][2].as_str());
            auto chall_b64 = opts_val ? opts_val->find("challenge") : nullptr;
            auto ec = chall_b64 ? base64url_decode(chall_b64->as_str()) : std::nullopt;
            if (!ec) throw BusinessError(Rejection::Invalid, "Corrupt passkey challenge.");
            expected_challenge = std::move(*ec);
            if (auto td_hex = opts_val ? opts_val->find("ticketDigestHex") : nullptr; td_hex && td_hex->is_string()) {
                if (auto td_bytes = from_hex(td_hex->as_str(), true); td_bytes && td_bytes->size() == 48) {
                    ticket_digest_bytes = std::move(*td_bytes);
                }
            }
        } // DB connection returned to pool BEFORE WebAuthn attestation verification!

        // Phase 2: Pure CPU WebAuthn attestation verification (0 DB connections/locks held!).
        auto att = crypto::verify_webauthn_registration(
            *runtime.capabilities.passkey_rp_id,
            *runtime.capabilities.passkey_origin,
            expected_challenge,
            input.raw_id,
            input.client_data_json,
            input.attestation_object,
            true);
        if (!att) {
            throw BusinessError(Rejection::Invalid, "Passkey attestation verification failed.");
        }

        // Phase 3: Atomic consume challenge + consume ticket + verify account generation + insert credential!
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            auto del_c = db.execute_args(
                "DELETE FROM public.passkey_challenge "
                "WHERE digest = $1 AND binding_digest = $2 AND user_id = $3 AND generation = $4 "
                "  AND expires_at > pg_catalog.clock_timestamp()",
                *state_dig, *bind_dig, uid, expected_gen);
            if (del_c == 0) {
                throw BusinessError(Rejection::Unauthorized, "Passkey registration challenge expired or invalid.");
            }
            if (ticket_digest_bytes) {
                auto del_t = db.execute_args("DELETE FROM public.login_ticket WHERE digest = $1 AND user_id = $2 "
                    "AND expires_at > pg_catalog.clock_timestamp()",
                    *ticket_digest_bytes, uid);
                if (del_t == 0) {
                    throw BusinessError(Rejection::Unauthorized, "Provisioning ticket was already consumed.");
                }
            }
            auto uok = db.scalar_args("SELECT 1 FROM public.blog_user WHERE id = $1 AND enabled AND generation = $2",
                uid, expected_gen);
            if (!uok) throw BusinessError(Rejection::Unauthorized, "Account state changed.");

            db.execute_args("INSERT INTO public.passkey_credential "
                "(credential_id, user_id, public_key, sign_count, backup_eligible, backed_up) "
                "VALUES ($1, $2, $3, $4, $5, $6)",
                att->credential_id, uid, att->cose_public_key, static_cast<std::int64_t>(att->sign_count), att->backup_eligible, att->backup_state);
            (void)try_register_device_pq_from_request(db, uid, req, input.state_token);
        });

        auto resp = http::Response::aeds_empty_success();
        resp.set_no_store();
        const bool sec = req.is_https || (runtime.capabilities.public_scheme == "https");
        http::CookieOptions del_cer;
        del_cer.http_only = true;
        del_cer.secure = sec;
        del_cer.same_site = "Strict";
        del_cer.path = "/api/v2/identity/passkey/register";
        del_cer.max_age_seconds = 0;
        resp.add_set_cookie("fsus-v2-passkey-ceremony", "", del_cer);
        clear_session_cookie(runtime.capabilities, req, resp);
        if (runtime.capabilities.site_persistent_refresh) {
            http::CookieOptions ropts;
            ropts.http_only = true;
            ropts.secure = sec;
            ropts.same_site = "Strict";
            ropts.path = "/api/v2/identity/refresh";
            ropts.max_age_seconds = 0;
            resp.add_set_cookie(sec ? "__Secure-FsusSiteRefresh" : "fsus-v2-site-refresh", "", ropts);
        }
        return resp;
    }, {RatePolicy::Command});

    // MFA Endpoints
    add_reader_route(router, runtime, Method::Get, wire::routes::MfaProfile, [](pg::PgConnection& db, const AuthenticatedActor& actor, const http::Request&) {
        auto cell = db.scalar_args("SELECT verified_at FROM public.mfa_totp WHERE user_id = $1", actor.uuid);
        std::optional<std::int64_t> ver_ms;
        if (cell && !cell->is_null) ver_ms = cell->as_unix_ms();
        auto resp = http::Response::aeds_owned(contracts::encode_mfa_profile_frame(ver_ms));
        resp.set_no_store();
        return resp;
    });

    router.add(Method::Post, wire::routes::MfaSetupStart, [&runtime](const http::Request& req) {
        if (!runtime.capabilities.totp_key && (!runtime.master_keyring || !runtime.master_keyring->has_primary_kek())) {
            throw BusinessError(Rejection::NotFound, "TOTP MFA is not configured.");
        }
        auto proof_hdr = req.header(wire::headers::MfaProof);
        if (!proof_hdr || proof_hdr->empty()) {
            return http::Response::aeds_error(428, "ANONYMOUS_MFA_STEP_UP_REQUIRED", {}, req.trace_id);
        }
        auto proof_dig = crypto::Sha384::hash(*proof_hdr);

        std::string totp_alg = "SHA1";
        if (auto ah = req.header("X-Fsus-Totp-Algorithm"); ah && *ah == "SHA512") {
            totp_alg = "SHA512";
        }

        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto actor = runtime.require_reader(conn.get(), req);
        auto seed = crypto::random_bytes(32); // 256-bit TOTP seed sealed in AES-256-GCM-SIV EnvelopeV3
        std::string aad = std::format("fsus:mfa-totp:v3:{}", actor.uuid.to_string());
        auto sealed = runtime.seal_secret_envelope(seed, aad);
        std::string b32 = crypto::base32_encode(seed);
        sec::secure_zero(seed);
        std::string acct = actor.account_id > 0 ? std::format("Account {}", actor.account_id) : actor.handle_or_name;
        std::string uri = std::format("otpauth://totp/FsusBlog:{}?secret={}&issuer=FsusBlog&algorithm={}&digits=6&period=30",
                                      acct, b32, totp_alg);
        bool proof_ok = false;

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 1> up = {pg::PgParam::uuid(actor.uuid)};
            auto already = db.scalar("SELECT EXISTS (SELECT 1 FROM public.mfa_totp WHERE user_id = $1)", up);
            if (already && already->as_bool()) {
                throw BusinessError(Rejection::Unauthorized, "MFA is already enabled.");
            }
            auto del = db.execute_args("DELETE FROM public.mfa_flow "
                "WHERE digest = $1 AND user_id = $2 AND generation = $3 AND kind = 2 AND scope = $4 "
                "  AND expires_at > pg_catalog.clock_timestamp()",
                proof_dig, actor.uuid, actor.generation, actor.token_digest);
            if (del == 0) return;
            proof_ok = true;

            auto subj = db.scalar("SELECT EXISTS (SELECT 1 FROM public.passkey_subject WHERE user_id = $1)", up);
            if (!subj || !subj->as_bool()) {
                auto uh = crypto::random_bytes(32);
                db.execute_args("INSERT INTO public.passkey_subject (user_id, user_handle) VALUES ($1, $2)", actor.uuid, uh);
            }
            db.execute_args("INSERT INTO public.mfa_setup (user_id, generation, session_digest, sealed_seed, algorithm, expires_at, failed_count) "
                "VALUES ($1, $2, $3, $4, $5, pg_catalog.clock_timestamp() + interval '5 minutes', 0) "
                "ON CONFLICT (user_id) DO UPDATE SET generation = EXCLUDED.generation, "
                "session_digest = EXCLUDED.session_digest, sealed_seed = EXCLUDED.sealed_seed, "
                "algorithm = EXCLUDED.algorithm, expires_at = EXCLUDED.expires_at, failed_count = 0",
                actor.uuid, actor.generation, actor.token_digest, sealed, totp_alg);
        });
        if (!proof_ok) {
            return http::Response::aeds_error(428, "ANONYMOUS_MFA_STEP_UP_REQUIRED", {}, req.trace_id);
        }

        auto resp = http::Response::aeds_owned(
            contracts::encode_mfa_setup_start_frame(b32, uri, "FsusBlog", acct));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Command});

    router.add(Method::Post, wire::routes::MfaSetupVerify, [&runtime](const http::Request& req) {
        if (!runtime.capabilities.totp_key && (!runtime.master_keyring || !runtime.master_keyring->has_primary_kek())) {
            throw BusinessError(Rejection::NotFound, "TOTP MFA is not configured.");
        }
        std::string code = contracts::decode_mfa_single_field_frame(
            req.require_aeds_body(wire::limits::MaxMfaFrameBytes),
            wire::FrameType::MfaSetupVerifyRequest, 6);

        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto actor = runtime.require_reader(conn.get(), req);
        std::vector<std::string> recovery_codes;
        std::string rotated_tok;
        std::int64_t rotated_expires_ms = actor.expires_at_ms;
        bool invalid_code = false;

        runtime.lease.run_protected_tx_on(conn.get(), [&](pg::PgConnection& db, pg::PgTransaction& tx) {
            auto rows = db.query_args("SELECT sealed_seed, algorithm FROM public.mfa_setup "
                "WHERE user_id = $1 AND generation = $2 AND session_digest = $3 "
                "  AND expires_at > pg_catalog.clock_timestamp() AND failed_count < 5 FOR UPDATE",
                actor.uuid, actor.generation, actor.token_digest);
            if (rows.empty()) {
                throw BusinessError(Rejection::Unauthorized, "MFA setup session expired or locked.");
            }
            auto sealed = rows[0][0].as_bytes();
            std::string alg = rows[0][1].as_str();
            std::string aad = std::format("fsus:mfa-totp:v3:{}", actor.uuid.to_string());
            auto seed = runtime.open_secret_envelope(sealed, aad);
            if (!seed) throw BusinessError(Rejection::Internal, "Unable to unseal MFA setup secret.");

            const std::int64_t now_sec = unix_ms_now() / 1000;
            const bool code_ok = (alg == "SHA512")
                ? crypto::totp_verify_sha512(*seed, code, now_sec, 1)
                : crypto::totp_verify(*seed, code, now_sec, 1);
            sec::secure_zero(*seed);
            if (!code_ok) {
                std::array<pg::PgParam, 1> fp = {pg::PgParam::uuid(actor.uuid)};
                std::array<pg::PgPipelineItem, 1> fpipe = {{
                    {"UPDATE public.mfa_setup SET failed_count = failed_count + 1 WHERE user_id = $1", fp, {}, true}
                }};
                runtime.lease.require_current();
                tx.commit_fused_discard(fpipe);
                invalid_code = true;
                return;
            }

            // Generate all recovery codes & session rotation secret on the stack, then fuse all DML + COMMIT into 1 RTT.
            constexpr std::size_t kCodeCount = static_cast<std::size_t>(wire::limits::MfaCodeCount);
            std::array<std::array<std::uint8_t, 48>, kCodeCount> rc_digests{};
            std::array<std::array<pg::PgParam, 2>, kCodeCount> rc_params{};
            recovery_codes.reserve(kCodeCount);
            for (std::size_t i = 0; i < kCodeCount; ++i) {
                std::array<std::uint8_t, 16> rc_bytes{};
                drbg::fill_random(rc_bytes);
                char hex32[32];
                to_lower_hex_into(hex32, rc_bytes);
                std::string formatted;
                formatted.resize_and_overwrite(39, [&](char* dst, std::size_t) noexcept {
                    std::size_t out_i = 0;
                    for (std::size_t g = 0; g < 8; ++g) {
                        if (g > 0) dst[out_i++] = '-';
                        for (std::size_t k = 0; k < 4; ++k) {
                            char ch = hex32[g * 4 + k];
                            dst[out_i++] = (ch >= 'a' && ch <= 'f') ? static_cast<char>(ch - 'a' + 'A') : ch;
                        }
                    }
                    return out_i;
                });
                rc_digests[i] = crypto::Sha384::hash(rc_bytes);
                sec::secure_zero(rc_bytes);
                recovery_codes.push_back(std::move(formatted));
                rc_params[i] = {pg::PgParam::uuid(actor.uuid), pg::PgParam::bytea_view(rc_digests[i])};
            }

            std::array<std::uint8_t, 32> raw_tok{};
            drbg::fill_random(raw_tok);
            rotated_tok.resize_and_overwrite(64, [&](char* dst, std::size_t n) noexcept {
                to_lower_hex_into(dst, raw_tok);
                return n;
            });
            const auto next_dig = crypto::Sha384::hash(raw_tok);
            sec::secure_zero(raw_tok);

            std::array<pg::PgParam, 4> totp_p = {
                pg::PgParam::uuid(actor.uuid), pg::PgParam::bytea_view(sealed),
                pg::PgParam::text_view(alg), pg::PgParam::i64(now_sec / 30),
            };
            std::array<pg::PgParam, 1> up = {pg::PgParam::uuid(actor.uuid)};
            std::array<pg::PgParam, 2> sess_p = {
                pg::PgParam::bytea_view(next_dig), pg::PgParam::bytea_view(actor.token_digest)
            };
            std::array<pg::PgParam, 2> retire_p = {
                pg::PgParam::uuid(actor.uuid), pg::PgParam::bytea_view(next_dig)
            };

            std::vector<pg::PgPipelineItem> pipe;
            pipe.reserve(kCodeCount + 7);
            pipe.push_back({
                "INSERT INTO public.mfa_totp (user_id, sealed_seed, algorithm, last_step, verified_at, retry_after, failed_count) "
                "VALUES ($1, $2, $3, $4, pg_catalog.clock_timestamp(), pg_catalog.clock_timestamp(), 0) "
                "ON CONFLICT (user_id) DO UPDATE SET sealed_seed = EXCLUDED.sealed_seed, algorithm = EXCLUDED.algorithm, "
                "last_step = EXCLUDED.last_step, verified_at = pg_catalog.clock_timestamp(), failed_count = 0",
                totp_p, {}, true,
            });
            pipe.push_back({"DELETE FROM public.mfa_recovery_code WHERE user_id = $1", up, {}, true});
            pipe.push_back({"DELETE FROM public.mfa_setup WHERE user_id = $1", up, {}, true});
            for (std::size_t i = 0; i < kCodeCount; ++i) {
                pipe.push_back({
                    "INSERT INTO public.mfa_recovery_code (user_id, digest) VALUES ($1, $2)",
                    rc_params[i], {}, true,
                });
            }
            // Rotate session & bump user generation (preserving device_pq_id!)
            pipe.push_back({
                "UPDATE public.blog_user SET generation = generation + 1, generation_changed_at = pg_catalog.clock_timestamp() WHERE id = $1",
                up, {}, true,
            });
            pipe.push_back({
                "INSERT INTO public.user_session (digest, user_id, generation, expires_at, passkey_credential_id, device_pq_id, totp_verified_at, sign_in_id) "
                "SELECT $1, s.user_id, u.generation, s.expires_at, s.passkey_credential_id, s.device_pq_id, pg_catalog.clock_timestamp(), s.sign_in_id "
                "FROM public.user_session s JOIN public.blog_user u ON u.id = s.user_id "
                "WHERE s.digest = $2 AND s.expires_at > pg_catalog.clock_timestamp() RETURNING expires_at",
                sess_p,
                [&](const pg::PgRowView& rv) {
                    if (!rv.is_null(0)) rotated_expires_ms = rv.as_unix_ms(0);
                },
                true,
            });
            pipe.push_back({
                "WITH retired AS (DELETE FROM public.user_session WHERE user_id = $1 AND digest <> $2 RETURNING user_id, sign_in_id) "
                "UPDATE public.admin_sign_in si "
                "SET ended_at = LEAST(si.expires_at, GREATEST(si.started_at, date_trunc('milliseconds', pg_catalog.clock_timestamp()))) "
                "FROM retired WHERE retired.sign_in_id IS NOT NULL "
                "  AND si.principal_id = retired.user_id AND si.id = retired.sign_in_id AND si.ended_at IS NULL",
                retire_p, {}, true,
            });
            pipe.push_back({"DELETE FROM public.mfa_flow WHERE user_id = $1", up, {}, true});

            runtime.lease.require_current();
            tx.commit_fused_discard(pipe);
        });
        if (invalid_code) {
            return http::Response::aeds_error(422, "Invalid authenticator verification code.", {}, req.trace_id);
        }

        if (runtime.session_cache) {
            runtime.session_cache->invalidate_actor(actor.uuid, false);
        }
        if (actor.is_admin) {
            runtime.refresh_active_admin_sessions(conn.get());
        }
        auto resp = http::Response::aeds_owned(contracts::encode_mfa_setup_verified_frame(recovery_codes));
        resp.set_no_store();
        if (!rotated_tok.empty()) {
            attach_session_cookie(runtime.capabilities, req, resp, rotated_tok, rotated_expires_ms);
        }
        return resp;
    }, {RatePolicy::Command});

    // Recovery Key Availability & Status
    router.add(Method::Get, wire::routes::RecoveryKeyAvailability, [&runtime](const http::Request&) {
        auto resp = runtime.capabilities.recovery_key_pepper.has_value()
            ? http::Response::aeds_empty_success()
            : http::Response::aeds_error(404, "Recovery keys are not enabled.", {}, {});
        resp.set_no_store();
        return resp;
    });

    router.add(Method::Get, wire::routes::RecoveryKeyStatus, [&runtime](const http::Request& req) {
        if (!runtime.capabilities.recovery_key_pepper) {
            return http::Response::aeds_error(404, "Recovery keys are not enabled.", {}, req.trace_id);
        }
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto actor = runtime.require_reader(conn.get(), req);
        auto active = conn.get().scalar_args("SELECT EXISTS (SELECT 1 FROM public.site_recovery_key WHERE user_id = $1 AND used_at IS NULL)",
            actor.uuid);
        wire::RecoveryKeyStatus st{active && active->as_bool()};
        return aeds_no_store(st);
    }, {RatePolicy::Query});

    // 4. Administrator Session, Operations, Risk Readiness, Cluster Status & Sign-In History
    add_admin_cached_route(router, runtime, Method::Get, wire::routes::AdminSession, [&runtime](const AuthenticatedActor& admin, const http::Request&) {
        wire::AdminSessionSnapshot snap{admin.handle_or_name, admin.generation, admin.expires_at_ms};
        auto resp = http::Response::aeds_owned(wire::Aeds::encode_record(snap));
        resp.set_no_store();
        resp.set_header(wire::headers::AdminPermissionSession, admin.permission_session);
        if (runtime.capabilities.site_page_editor) resp.set_header(wire::headers::AdminSitePageEditor, "1");
        if (runtime.capabilities.site_config_editor) resp.set_header(wire::headers::AdminSiteConfigEnabled, "1");
        if (runtime.capabilities.appearance_activation) resp.set_header(wire::headers::AdminAppearanceEnabled, "1");
        if (runtime.lease.root_comment_pow_installed()) resp.set_header(wire::headers::AdminRootCommentPowPolicy, "1");
        return resp;
    }, RatePolicy::Query, false, false, true);

    // 5. Admin Operations, Risk Readiness, Cluster Status & Sign-In History
    add_admin_route(router, runtime, Method::Get, wire::routes::AdminOperationsStatus, [&runtime](pg::PgConnection& db, const AuthenticatedActor& admin, const http::Request&) {
        auto snap = runtime.publications.current();
        auto outbox_rows = db.query(
            "SELECT COUNT(*), MIN(created_at) FROM public.blog_outbox WHERE processed_at IS NULL");
        wire::AdminOperationsStatus st;
        st.snapshot_ready = (snap != nullptr);
        st.publication_watermark = snap ? snap->generation : 0;
        st.pending_publication_events = outbox_rows.empty() ? 0 : outbox_rows[0][0].as_i64();
        st.oldest_pending_at = (!outbox_rows.empty() && !outbox_rows[0][1].is_null)
            ? outbox_rows[0][1].as_unix_ms() : 0;
        return aeds_no_store(st, admin.permission_session);
    });

    add_admin_cached_route(router, runtime, Method::Get, wire::routes::AdminRiskReadiness, [&runtime](const AuthenticatedActor& admin, const http::Request&) {
        wire::AdminRiskReadiness rr{
            runtime.capabilities.public_comment_submissions ? 1 : 0,
            runtime.capabilities.signed_in_comment_replies ? 1 : 0,
            runtime.lease.root_comment_pow_installed() ? 1 : 0,
            runtime.capabilities.trust_loopback_proxy ? 1 : 0,
            1, // V3 dynamic risk control (WAF + anti-crawler + 8-provider challenge) active
            1, // V3 strong anonymous (BN254 Groth16 + RFC 9474 Blind RSA) active
        };
        auto resp = http::Response::aeds_owned(wire::Aeds::encode_record(rr));
        resp.set_no_store();
        resp.set_header(wire::headers::AdminPermissionSession, admin.permission_session);
        if (runtime.lease.root_comment_pow_installed()) {
            resp.set_header(wire::headers::AdminRootCommentPowPolicy, "1");
        }
        return resp;
    });

    add_admin_cached_route(router, runtime, Method::Get, wire::routes::AdminClusterStatus, [&runtime](const AuthenticatedActor& admin, const http::Request&) {
        wire::AdminClusterStatus cs;
        cs.mode = 1;
        cs.node_id = runtime.capabilities.node_id;
        cs.instance_id = runtime.instance_id;
        cs.build_version = "fsusblog-v3-cpp23-1.0.0";
        cs.started_at = runtime.started_at_ms;
        cs.observed_at = unix_ms_now();
        cs.lease_age_ms = std::max(0, runtime.lease.observe_age_ms());
        cs.snapshot_ready = (runtime.publications.current() != nullptr);
        return aeds_no_store(cs, admin.permission_session);
    });

    add_admin_route(router, runtime, Method::Get, wire::routes::AdminSignInHistory, [](pg::PgConnection& db, const AuthenticatedActor& admin, const http::Request&) {
        auto rows = db.query_args(
            "SELECT si.id, si.started_at, si.expires_at, si.ended_at, "
            "       EXISTS(SELECT 1 FROM public.user_session s WHERE s.user_id = si.principal_id AND s.sign_in_id = si.id AND s.expires_at > pg_catalog.clock_timestamp()) "
            "FROM public.admin_sign_in si "
            "WHERE si.principal_id = $1 ORDER BY si.id DESC LIMIT 50",
            admin.uuid);
        const std::int64_t now_ms = unix_ms_now();
        wire::AdminSignInHistorySnapshot hist;
        hist.generation = admin.generation;
        for (const auto& r : rows.rows) {
            wire::AdminSignIn item;
            item.started_at = r[1].as_unix_ms();
            item.expires_at = r[2].as_unix_ms();
            item.ended_at = r[3].is_null ? 0 : r[3].as_unix_ms();
            const bool has_live_session = r[4].as_bool();
            if (has_live_session && item.ended_at == 0 && item.expires_at > now_ms) {
                item.state = wire::AdminSignInState::Current;
            } else if (item.ended_at != 0) {
                item.state = (item.ended_at >= item.expires_at) ? wire::AdminSignInState::Expired : wire::AdminSignInState::Ended;
                if (item.state == wire::AdminSignInState::Expired) item.ended_at = item.expires_at;
            } else {
                item.state = wire::AdminSignInState::Expired;
                item.ended_at = item.expires_at;
            }
            hist.sign_ins.push_back(item);
        }
        return aeds_no_store(hist, admin.permission_session);
    });

    // 6. Admin Site Config & Site Page Editor
    add_admin_route(router, runtime, Method::Get, wire::routes::AdminSiteConfig, [&runtime](pg::PgConnection& db, const AuthenticatedActor&, const http::Request&) {
        auto rows = db.query(
            "SELECT revision, COALESCE(seo_json, ''), COALESCE(compliance_json, '') "
            "FROM public.site_config_override WHERE singleton");
        auto snap = runtime.publications.current();
        const auto& seo = snap ? snap->seo : runtime.capabilities.baseline_seo;
        const auto& comp = snap ? snap->compliance : runtime.capabilities.baseline_compliance;

        wire::AdminSiteConfigState st;
        st.revision = rows.empty() ? 0 : rows[0][0].as_i64();
        std::string seo_j = rows.empty() ? "" : rows[0][1].as_str();
        std::string comp_j = rows.empty() ? "" : rows[0][2].as_str();
        st.digest = compute_site_config_digest(st.revision, seo_j, comp_j);
        st.origin = runtime.capabilities.public_origin.value_or("");
        st.title = seo.title;
        st.description = seo.description;
        st.author = seo.author;
        st.og_image = seo.og_image;
        st.favicon_svg_url = seo.favicon_svg_url;
        st.favicon_ico_url = seo.favicon_ico_url;
        st.favicon_png_url = seo.favicon_png_url;
        st.apple_touch_icon_url = seo.apple_touch_icon_url;
        st.manifest_name = seo.manifest_name;
        st.manifest_short_name = seo.manifest_short_name;
        st.pwa_icon192_url = seo.pwa_icon_192_url;
        st.pwa_icon512_url = seo.pwa_icon_512_url;
        st.pwa_maskable_icon_url = seo.pwa_maskable_icon_url;
        st.theme_color = seo.theme_color;
        st.background_color = seo.background_color;
        st.site_logo_url = seo.site_logo_url;
        st.site_logo_dark_url = seo.site_logo_dark_url;
        st.site_wordmark_url = seo.site_wordmark_url;
        st.compliance_enabled = comp.enabled;
        st.region_mode = comp.region_mode;
        st.copyright_start_year = comp.copyright_start_year;
        st.copyright_owner = comp.copyright_owner;
        st.copyright_text = comp.copyright_text;
        st.content_license_name = comp.content_license_name;
        st.content_license_url = comp.content_license_url;
        st.icp_record_number = comp.icp_record_number;
        st.icp_record_url = comp.icp_record_url;
        st.police_record_number = comp.police_record_number;
        st.police_record_url = comp.police_record_url;
        st.police_badge_icon_url = comp.police_badge_icon_url;
        st.operator_name = comp.operator_name;
        st.contact_email = comp.contact_email;

        return aeds_no_store(st);
    });

    add_admin_pow_route(router, runtime, wire::routes::AdminSiteConfigPow, "admin-site-config");

    router.add(Method::Post, wire::routes::AdminSiteConfigSave, [&runtime](const http::Request& req) {
        auto cmd = wire::Aeds::decode_record<wire::AdminSiteConfigCommand>(
            req.require_aeds_body(wire::limits::AdminSiteConfigFrameBytes),
            wire::limits::AdminSiteConfigFrameBytes);

        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, false);

        std::string next_seo_str = json::stringify(json::obj(
            "title", cmd.title,
            "description", cmd.description,
            "author", cmd.author,
            "ogImage", cmd.og_image,
            "faviconSvgUrl", cmd.favicon_svg_url,
            "faviconIcoUrl", cmd.favicon_ico_url,
            "faviconPngUrl", cmd.favicon_png_url,
            "appleTouchIconUrl", cmd.apple_touch_icon_url,
            "manifestName", cmd.manifest_name,
            "manifestShortName", cmd.manifest_short_name,
            "pwaIcon192Url", cmd.pwa_icon192_url,
            "pwaIcon512Url", cmd.pwa_icon512_url,
            "pwaMaskableIconUrl", cmd.pwa_maskable_icon_url,
            "themeColor", cmd.theme_color,
            "backgroundColor", cmd.background_color,
            "siteLogoUrl", cmd.site_logo_url,
            "siteLogoDarkUrl", cmd.site_logo_dark_url,
            "siteWordmarkUrl", cmd.site_wordmark_url));

        std::string next_comp_str = json::stringify(json::obj(
            "enabled", cmd.compliance_enabled,
            "regionMode", cmd.region_mode,
            "copyrightStartYear", static_cast<std::int64_t>(cmd.copyright_start_year),
            "copyrightOwner", cmd.copyright_owner,
            "copyrightText", cmd.copyright_text,
            "contentLicenseName", cmd.content_license_name,
            "contentLicenseUrl", cmd.content_license_url,
            "icpRecordNumber", cmd.icp_record_number,
            "icpRecordUrl", cmd.icp_record_url,
            "policeRecordNumber", cmd.police_record_number,
            "policeRecordUrl", cmd.police_record_url,
            "policeBadgeIconUrl", cmd.police_badge_icon_url,
            "operatorName", cmd.operator_name,
            "contactEmail", cmd.contact_email));

        std::int64_t next_rev = 0;
        std::string next_dig;
        auto cmd_digest = crypto::Sha384::hash(wire::Aeds::encode_record(cmd));
        const std::int64_t planned_next_rev = cmd.expected_revision + 1;
        const std::string planned_next_dig = compute_site_config_digest(planned_next_rev, next_seo_str, next_comp_str);
        const auto planned_next_b = from_hex(planned_next_dig, true);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            if (!runtime.consume_admin_step_up_proof(
                    db, admin, AdminStepUpAction::UpdateSiteConfig,
                    req.header(wire::headers::MfaProof), cmd_digest)) {
                throw BusinessError(428, "MFA_PROOF_REQUIRED", "admin_step_up_required");
            }
            runtime.verify_and_consume_scoped_pow( db, req, std::format("admin-site-config:{}", admin.uuid.to_string()));
            auto rows = db.query(
                "SELECT revision, COALESCE(seo_json, ''), COALESCE(compliance_json, '') "
                "FROM public.site_config_override WHERE singleton FOR UPDATE");
            std::int64_t cur_rev = rows.empty() ? 0 : rows[0][0].as_i64();
            std::string cur_dig = compute_site_config_digest(
                cur_rev, rows.empty() ? "" : rows[0][1].as_str(), rows.empty() ? "" : rows[0][2].as_str());
            if (cur_rev != cmd.expected_revision || cur_dig != cmd.expected_digest) {
                throw BusinessError(Rejection::Conflict, "Site configuration changed concurrently.");
            }
            next_rev = planned_next_rev;
            next_dig = planned_next_dig;

            auto prev_b = from_hex(cur_dig, true);
            using P = pg::PgParam;
            const std::array<P, 3> upd_p = {P::i64(next_rev), P::text(next_seo_str), P::text(next_comp_str)};
            const std::array<P, 4> aud_p = {P::i64(next_rev), P::uuid(admin.uuid), P::bytea(*prev_b), P::bytea(*planned_next_b)};
            const std::array<pg::PgPipelineItem, 2> pipe = {{
                {"UPDATE public.site_config_override SET revision = $1, seo_json = $2, compliance_json = $3 WHERE singleton", upd_p, {}, true},
                {"INSERT INTO public.site_config_audit (revision, principal_id, previous_digest, next_digest, happened_at) "
                 "VALUES ($1, $2, $3, $4, pg_catalog.clock_timestamp())", aud_p, {}, true},
            }};
            (void)db.execute_pipeline(pipe);
        });

        {
            auto release_conn = std::move(conn);
        }
        (void)runtime.publications.refresh_coalesced(runtime.pool);
        return aeds_empty_no_store();
    }, {RatePolicy::Command, true});

    add_admin_route(router, runtime, Method::Get, wire::routes::AdminSitePages, [&runtime](pg::PgConnection& db, const AuthenticatedActor&, const http::Request&) {
        auto rows = db.query("SELECT slug, revision FROM public.site_page_content");
        std::int32_t mask = 0;
        for (const auto& r : rows.rows) {
            if (r[1].as_i64() <= 0) continue;
            std::string s = r[0].as_str();
            if (s == "about") mask |= 1;
            else if (s == "privacy") mask |= 2;
            else if (s == "guidelines") mask |= 4;
            else if (s == "copyright") mask |= 8;
        }
        wire::AdminSitePages sp{mask};
        auto resp = http::Response::aeds_owned(wire::Aeds::encode_record(sp));
        resp.set_no_store();
        if (runtime.capabilities.site_page_editor) {
            resp.set_header(wire::headers::AdminSitePageEditor, "1");
        }
        return resp;
    });

    router.add(Method::Get, wire::routes::AdminSitePageRevision, [&runtime](const http::Request& req) {
        auto slug = req.route_param("slug").value_or("");
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        auto rows = conn.get().query_args("SELECT revision, COALESCE(markdown, '') FROM public.site_page_content WHERE slug = $1",
            slug);
        if (rows.empty()) throw BusinessError(Rejection::NotFound, "Site page slug is unknown.");
        wire::AdminSitePageRevision rev;
        rev.slug = std::string(slug);
        rev.revision = rows[0][0].as_i64();
        rev.markdown = rows[0][1].as_str();
        rev.digest = to_lower_hex(crypto::Sha384::hash(rev.markdown));
        return aeds_no_store(rev);
    }, {RatePolicy::Query, true});

    router.add(Method::Post, wire::routes::AdminSitePagePublish, [&runtime](const http::Request& req) {
        auto cmd = wire::Aeds::decode_record<wire::AdminSitePagePublish>(
            req.require_aeds_body(wire::limits::AdminSitePagePublishFrameBytes),
            wire::limits::AdminSitePagePublishFrameBytes);
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, false);
        std::int64_t next_rev = 0;
        const auto next_dig_arr = crypto::Sha384::hash(cmd.markdown);
        const auto cmd_dig = crypto::Sha384::hash(wire::Aeds::encode_record(cmd));

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            if (!runtime.consume_admin_step_up_proof(db, admin, AdminStepUpAction::PublishSitePage,
                                                     req.header(wire::headers::MfaProof), cmd_dig)) {
                throw BusinessError(428, "MFA_PROOF_REQUIRED", "admin_step_up_required");
            }
            runtime.verify_and_consume_scoped_pow( db, req, std::format("admin-site-page:{}", admin.uuid.to_string()));
            auto rows = db.query_args("SELECT revision, COALESCE(markdown, '') FROM public.site_page_content WHERE slug = $1 FOR UPDATE",
                cmd.slug);
            if (rows.empty()) throw BusinessError(Rejection::NotFound, "Site page slug is unknown.");
            std::int64_t cur_rev = rows[0][0].as_i64();
            auto prev_dig_arr = crypto::Sha384::hash(rows[0][1].as_str());
            if (cur_rev != cmd.expected_revision || to_lower_hex(prev_dig_arr) != cmd.expected_digest) {
                throw BusinessError(Rejection::Conflict, "Site page changed concurrently.");
            }
            next_rev = cur_rev + 1;
            using P = pg::PgParam;
            const std::array<P, 3> upd_p = {P::i64(next_rev), P::text(cmd.markdown), P::text(cmd.slug)};
            const std::array<P, 5> aud_p = {P::text(cmd.slug), P::i64(next_rev), P::uuid(admin.uuid), P::bytea(prev_dig_arr), P::bytea(next_dig_arr)};
            const std::array<pg::PgPipelineItem, 2> pipe = {{
                {"UPDATE public.site_page_content SET revision = $1, markdown = $2 WHERE slug = $3", upd_p, {}, true},
                {"INSERT INTO public.site_page_publish_audit (slug, revision, principal_id, previous_digest, next_digest, happened_at) "
                 "VALUES ($1, $2, $3, $4, $5, pg_catalog.clock_timestamp())", aud_p, {}, true},
            }};
            (void)db.execute_pipeline(pipe);
        });

        {
            auto release_conn = std::move(conn);
        }
        (void)runtime.publications.refresh_coalesced(runtime.pool);
        return aeds_empty_no_store();
    }, {RatePolicy::Command, true});

    // 7. Admin Taxonomy Create / Edit / List
    router.add(Method::Post, wire::routes::AdminCategoryCreate, [&runtime](const http::Request& req) {
        auto raw = req.require_aeds_body(4096);
        wire::Reader r(wire::Aeds::decode(raw, wire::FrameType::AdminCategoryMetadataCommand));
        std::int32_t id = r.i32();
        std::int64_t expected_rev = r.i64();
        Uuid req_id = r.uuid();
        std::string name = r.text(wire::limits::AdminCategoryNameBytes);
        std::string desc = r.text(wire::limits::TaxonomyDescriptionBytes);
        r.finish();
        if (id != 0 || expected_rev != 0 || name.empty()) {
            throw BusinessError(Rejection::Invalid, "Invalid category create command.");
        }

        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, false);
        std::int32_t cat_id = 0;
        std::int64_t tax_rev = 0;

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            if (req.header(wire::headers::PowProof).has_value()) {
                runtime.verify_and_consume_scoped_pow(db, req, std::format("admin-category-create:{}", admin.uuid.to_string()));
            }
            auto c = db.scalar_args("INSERT INTO public.category (name, description) VALUES ($1, $2) RETURNING id",
                name, desc.empty() ? pg::PgParam::null(pg::oid::Text) : pg::PgParam::text(desc));
            cat_id = c ? c->as_i32() : 1;
            auto rev_c = db.scalar(
                "UPDATE public.taxonomy_epoch SET revision = revision + 1 WHERE singleton RETURNING revision");
            tax_rev = rev_c ? rev_c->as_i64() : 1;
            (void)req_id;
        });

        {
            auto release_conn = std::move(conn);
        }
        (void)runtime.publications.refresh_coalesced(runtime.pool);
        auto w = wire::Writer::for_aeds_frame();
        w.i32(cat_id);
        w.i64(tax_rev);
        w.text(name, wire::limits::TaxonomyNameBytes);
        w.text(desc, wire::limits::TaxonomyDescriptionBytes);
        w.boolean(true);
        auto resp = http::Response::aeds_owned(wire::Aeds::seal_writer(std::move(w), wire::FrameType::AdminCategoryMetadata));
        resp.set_no_store();
        resp.set_header(wire::headers::AdminPermissionSession, admin.permission_session);
        return resp;
    }, {RatePolicy::Command, true});

    router.add(Method::Post, wire::routes::AdminTagCreate, [&runtime](const http::Request& req) {
        auto raw = req.require_aeds_body(4096);
        wire::Reader r(wire::Aeds::decode(raw, wire::FrameType::AdminTagCreateCommand));
        std::int32_t id = r.i32();
        std::int64_t expected_rev = r.i64();
        Uuid req_id = r.uuid();
        std::string name = r.text(wire::limits::AdminTagNameBytes);
        std::string desc = r.text(wire::limits::TaxonomyDescriptionBytes);
        r.finish();
        if (id != 0 || expected_rev != 0 || name.empty()) {
            throw BusinessError(Rejection::Invalid, "Invalid tag create command.");
        }

        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, false);
        std::int32_t tag_id = 0;
        std::int64_t tax_rev = 0;

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            if (req.header(wire::headers::PowProof).has_value()) {
                runtime.verify_and_consume_scoped_pow(db, req, std::format("admin-tag-create:{}", admin.uuid.to_string()));
            }
            auto c = db.scalar_args("INSERT INTO public.tag (name, description) VALUES ($1, $2) RETURNING id",
                name, desc.empty() ? pg::PgParam::null(pg::oid::Text) : pg::PgParam::text(desc));
            tag_id = c ? c->as_i32() : 1;
            auto rev_c = db.scalar(
                "UPDATE public.taxonomy_epoch SET revision = revision + 1 WHERE singleton RETURNING revision");
            tax_rev = rev_c ? rev_c->as_i64() : 1;
            (void)req_id;
        });

        {
            auto release_conn = std::move(conn);
        }
        (void)runtime.publications.refresh_coalesced(runtime.pool);
        auto w = wire::Writer::for_aeds_frame();
        w.i32(tag_id);
        w.i64(tax_rev);
        w.text(name, wire::limits::TaxonomyNameBytes);
        w.text(desc, wire::limits::TaxonomyDescriptionBytes);
        w.boolean(true);
        auto resp = http::Response::aeds_owned(wire::Aeds::seal_writer(std::move(w), wire::FrameType::AdminTagMetadata));
        resp.set_no_store();
        resp.set_header(wire::headers::AdminPermissionSession, admin.permission_session);
        return resp;
    }, {RatePolicy::Command, true});

    map_identity_extended_endpoints(router, runtime);
}

} // namespace fsus::server
