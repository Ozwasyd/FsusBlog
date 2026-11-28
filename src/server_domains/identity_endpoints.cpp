module fsus.server.domains;

import std;
import fsus.types;
import fsus.sys;
import fsus.crypto;
import fsus.json;
import fsus.aeds;
import fsus.contracts;
import fsus.pg;
import fsus.http;
import fsus.server.context;

namespace fsus::server {

namespace {

[[nodiscard]] std::span<const std::uint8_t> as_bytes(std::string_view sv) noexcept {
    return std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(sv.data()), sv.size());
}


[[nodiscard]] std::pair<std::string, std::array<std::uint8_t, 32>> generate_token_43() {
    auto raw = crypto::random_bytes(32);
    std::string tok = base64url_encode(raw);
    auto dig = crypto::Sha256::hash(raw);
    return {std::move(tok), dig};
}

[[nodiscard]] std::optional<std::array<std::uint8_t, 32>> hash_token_43(std::string_view tok) {
    if (tok.size() == 43) {
        auto raw = base64url_decode(tok);
        if (raw && raw->size() == 32) return crypto::Sha256::hash(*raw);
    }
    if (tok.size() == 64) {
        auto raw = from_hex(tok, false);
        if (raw && raw->size() == 32) return crypto::Sha256::hash(*raw);
    }
    if (!tok.empty() && tok.size() <= 256) {
        return crypto::Sha256::hash(tok);
    }
    return std::nullopt;
}

[[nodiscard]] std::string compute_site_config_digest(
    std::int64_t revision,
    std::string_view seo_json,
    std::string_view compliance_json) {
    auto h = crypto::Sha256::hash(std::format("{}|{}|{}", revision, seo_json, compliance_json));
    return to_lower_hex(h);
}

[[nodiscard]] http::Response issue_pow_challenge(
    ServerRuntimeContext& runtime,
    std::string_view scope_key,
    std::int32_t ttl_seconds = static_cast<std::int32_t>(wire::limits::PowChallengeSeconds)) {
    auto salt_raw = crypto::random_bytes(32);
    std::string salt_hex = to_lower_hex(salt_raw);
    const std::int32_t diff = static_cast<std::int32_t>(wire::limits::PowChallengeDifficulty);
    const std::int64_t ts_ms = unix_ms_now();
    std::string msg = std::format("{}|{}|{}|{}|{}", scope_key, salt_hex, diff, ts_ms, ttl_seconds);
    auto sig = crypto::hmac_sha256(runtime.pow_hmac_key, as_bytes(msg));
    auto frame = contracts::encode_pow_challenge_frame(salt_hex, diff, ts_ms, to_lower_hex(sig));
    auto resp = http::Response::aeds_owned(std::move(frame));
    resp.set_no_store();
    return resp;
}

void verify_and_consume_pow(
    ServerRuntimeContext& runtime,
    pg::PgConnection& db,
    const http::Request& req,
    std::string_view scope_key,
    std::int32_t ttl_seconds = static_cast<std::int32_t>(wire::limits::PowChallengeSeconds)) {
    auto hdr = req.header(wire::headers::PowProof);
    if (!hdr || hdr->empty()) {
        throw BusinessError(428, "Proof of work is required.", "pow_required");
    }
    auto proof = contracts::decode_pow_proof_header(*hdr);
    if (proof.difficulty < static_cast<std::int32_t>(wire::limits::PowChallengeDifficulty)) {
        throw BusinessError(Rejection::Invalid, "Proof-of-work difficulty is insufficient.");
    }
    const std::int64_t now_ms = unix_ms_now();
    if (now_ms < proof.timestamp_ms - 5000 || now_ms - proof.timestamp_ms > static_cast<std::int64_t>(ttl_seconds) * 1000LL) {
        throw BusinessError(Rejection::Invalid, "Proof-of-work challenge expired.");
    }
    std::string msg = std::format("{}|{}|{}|{}|{}", scope_key, proof.salt, proof.difficulty, proof.timestamp_ms, ttl_seconds);
    auto expected_sig = crypto::hmac_sha256(runtime.pow_hmac_key, as_bytes(msg));
    auto actual_sig = from_hex(proof.signature, true);
    if (!actual_sig || !crypto::fixed_time_equals(*actual_sig, expected_sig)) {
        throw BusinessError(Rejection::Invalid, "Invalid proof-of-work signature.");
    }

    std::string work_input = proof.salt + ":" + proof.nonce;
    if (!proof.client_nonce.empty()) work_input += ":" + proof.client_nonce;
    auto work_hash = crypto::Sha256::hash(work_input);
    if (!crypto::verify_leading_zero_bits(work_hash, static_cast<std::uint32_t>(proof.difficulty))) {
        auto alt_hash = crypto::Sha256::hash(proof.salt + proof.nonce);
        if (!crypto::verify_leading_zero_bits(alt_hash, static_cast<std::uint32_t>(proof.difficulty))) {
            throw BusinessError(Rejection::Invalid, "Proof-of-work solution is invalid.");
        }
    }

    auto replay_digest = crypto::Sha256::hash(std::format("{}|{}", scope_key, proof.salt));
    std::array<pg::PgParam, 1> p = {pg::PgParam::bytea(replay_digest)};
    auto inserted = db.execute(
        "INSERT INTO public.scoped_pow_consumed (digest, expires_at) "
        "VALUES ($1, pg_catalog.clock_timestamp() + interval '10 minutes') ON CONFLICT DO NOTHING",
        p);
    if (inserted == 0) {
        throw BusinessError(Rejection::Conflict, "Proof-of-work challenge was already consumed.");
    }
}

void attach_reader_session_cookie(
    const SiteCapabilities& caps,
    const http::Request& req,
    http::Response& resp,
    std::string_view token,
    std::int64_t expires_ms) {
    http::CookieOptions opts;
    opts.http_only = true;
    opts.secure = req.is_https || (caps.public_scheme == "https");
    opts.same_site = "Strict";
    opts.path = "/";
    opts.expires_unix_ms = expires_ms;
    resp.add_set_cookie(SiteCapabilities::reader_cookie_name(), token, opts);
    resp.set_header(wire::headers::AccessExpiresAtUtc, format_iso8601_utc(expires_ms));
}

void attach_admin_session_cookie(
    const SiteCapabilities& caps,
    const http::Request& req,
    http::Response& resp,
    std::string_view token,
    std::int64_t expires_ms) {
    http::CookieOptions opts;
    opts.http_only = true;
    opts.secure = req.is_https || (caps.admin_scheme == "https");
    opts.same_site = "Strict";
    opts.path = "/";
    opts.expires_unix_ms = expires_ms;
    resp.add_set_cookie(caps.author_cookie_name(), token, opts);
}

} // namespace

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
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto reader = runtime.optional_reader(conn.get(), req);
        if (reader) {
            wire::Session s;
            s.name = reader->handle_or_name;
            s.generation = reader->generation;
            s.can_author = false;
            auto resp = http::Response::aeds_owned(wire::Aeds::encode_record(s));
            resp.set_no_store();
            resp.set_header(wire::headers::AccessExpiresAtUtc, format_iso8601_utc(reader->expires_at_ms));
            resp.set_header(wire::headers::CurrentSession, reader->session_id_hex);
            if (runtime.capabilities.site_persistent_refresh) {
                std::array<pg::PgParam, 1> fp = {pg::PgParam::bytea(reader->token_sha256)};
                auto fam = conn.get().scalar(
                    "SELECT family_id FROM public.site_session_refresh "
                    "WHERE access_digest = $1 AND idle_expires_at > pg_catalog.clock_timestamp()",
                    fp);
                if (fam && !fam->is_null) {
                    resp.set_header(wire::headers::SiteRefresh, "persistent");
                    auto fam_u = fam->as_uuid();
                    crypto::Sha256 sha;
                    sha.update(std::string_view("FsusBlog v2 site session continuity"));
                    sha.update(reader->uuid.bytes);
                    sha.update(fam_u.bytes);
                    resp.set_header(wire::headers::SiteSessionContinuity, to_lower_hex(sha.finalize()));
                }
            }
            return resp;
        }
        throw BusinessError(Rejection::Unauthorized, "Authentication required.");
    }, {RatePolicy::Query});

    router.add(Method::Get, wire::routes::AuthoringSession, [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        wire::Session s{admin.handle_or_name, admin.generation, true};
        auto resp = http::Response::aeds_owned(wire::Aeds::encode_record(s));
        resp.set_no_store();
        resp.set_header(wire::headers::AccessExpiresAtUtc, format_iso8601_utc(admin.expires_at_ms));
        resp.set_header(wire::headers::CurrentSession, admin.session_id_hex);
        resp.set_header(wire::headers::AdminPermissionSession, admin.permission_session);
        return resp;
    }, {RatePolicy::Query, true});

    router.add(Method::Post, wire::routes::SignOut, [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        if (auto reader = runtime.optional_reader(conn.get(), req)) {
            runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
                std::array<pg::PgParam, 1> p = {pg::PgParam::bytea(reader->token_sha256)};
                db.execute("DELETE FROM public.user_session WHERE digest = $1", p);
            });
            if (runtime.session_cache) {
                runtime.session_cache->invalidate_digest(reader->token_sha256);
            }
        }
        auto resp = http::Response::aeds_empty_success();
        resp.set_no_store();
        resp.clear_cookie(SiteCapabilities::reader_cookie_name(), req.is_https);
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

    router.add(Method::Get, wire::routes::SiteSessions, [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire();
        auto actor = runtime.require_reader(conn.get(), req);
        std::array<pg::PgParam, 2> p = {pg::PgParam::uuid(actor.uuid), pg::PgParam::i64(actor.generation)};
        auto rows = conn.get().query(
            "SELECT encode(digest, 'hex'), expires_at, passkey_credential_id IS NOT NULL, totp_verified_at IS NOT NULL "
            "FROM public.user_session WHERE user_id = $1 AND generation = $2 AND expires_at > pg_catalog.clock_timestamp() "
            "ORDER BY expires_at DESC LIMIT 100",
            p);
        wire::Writer w;
        w.i32(static_cast<std::int32_t>(rows.row_count()));
        for (const auto& r : rows.rows) {
            std::string sid = r[0].as_str();
            w.text(sid, wire::limits::SiteSessionIdBytes);
            w.boolean(sid == actor.session_id_hex);
            w.i64(r[1].as_unix_ms());
            w.boolean(r[2].as_bool());
            w.boolean(r[3].as_bool());
        }
        auto resp = http::Response::aeds_owned(wire::Aeds::encode(wire::FrameType::SiteSessionList, w.written()));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Query});

    router.add(Method::Post, wire::routes::SiteSessionRevoke, [&runtime](const http::Request& req) {
        auto id_sv = req.route_param("id");
        if (!id_sv || !is_lower_hex(*id_sv, 64)) {
            throw BusinessError(Rejection::Invalid, "Invalid session identifier.");
        }
        auto target_dig = from_hex(*id_sv, true);
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto actor = runtime.require_reader(conn.get(), req);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 2> p = {pg::PgParam::bytea(*target_dig), pg::PgParam::uuid(actor.uuid)};
            auto del = db.execute("DELETE FROM public.user_session WHERE digest = $1 AND user_id = $2", p);
            if (del == 0) throw BusinessError(Rejection::NotFound, "Session not found.");
        });
        if (runtime.session_cache && target_dig && target_dig->size() == 32) {
            std::array<std::uint8_t, 32> d{};
            std::memcpy(d.data(), target_dig->data(), 32);
            runtime.session_cache->invalidate_digest(d);
        }
        return http::Response::aeds_empty_success();
    }, {RatePolicy::Command});

    router.add(Method::Post, wire::routes::SiteSessionsRevokeOthers, [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto actor = runtime.require_reader(conn.get(), req);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 2> p = {pg::PgParam::uuid(actor.uuid), pg::PgParam::bytea(actor.token_sha256)};
            db.execute("DELETE FROM public.user_session WHERE user_id = $1 AND digest <> $2", p);
        });
        if (runtime.session_cache) {
            runtime.session_cache->invalidate_actor(actor.uuid, false);
        }
        return http::Response::aeds_empty_success();
    }, {RatePolicy::Command});

    router.add(Method::Get, wire::routes::SiteDisplayName, [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire();
        auto actor = runtime.require_reader(conn.get(), req);
        std::array<pg::PgParam, 1> p = {pg::PgParam::uuid(actor.uuid)};
        auto cell = conn.get().scalar("SELECT display_name FROM public.comment_public_handle WHERE user_id = $1", p);
        wire::SiteDisplayNameState st;
        st.display_name = cell ? cell->as_str() : actor.handle_or_name;
        auto resp = http::Response::aeds_owned(wire::Aeds::encode_record(st));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Query});

    router.add(Method::Post, wire::routes::SiteDisplayName, [&runtime](const http::Request& req) {
        auto cmd = wire::Aeds::decode_record<wire::SiteDisplayNameCommand>(
            req.require_aeds_body(wire::limits::SiteDisplayNameFrameBytes),
            wire::limits::SiteDisplayNameFrameBytes);
        auto conn = runtime.pool.acquire();
        auto actor = runtime.require_reader(conn.get(), req);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 2> p = {pg::PgParam::uuid(actor.uuid), pg::PgParam::text(cmd.display_name)};
            db.execute(
                "INSERT INTO public.comment_public_handle (user_id, display_name) VALUES ($1, $2) "
                "ON CONFLICT (user_id) DO UPDATE SET display_name = EXCLUDED.display_name",
                p);
        });
        wire::SiteDisplayNameState st{cmd.display_name};
        auto resp = http::Response::aeds_owned(wire::Aeds::encode_record(st));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Command});

    // 3. Reader WebAuthn Passkeys & MFA (TOTP + Recovery Codes + Recovery Key)
    router.add(Method::Get, wire::routes::PasskeyAvailability, [&runtime](const http::Request&) {
        bool ok = runtime.capabilities.passkey_origin.has_value() && runtime.capabilities.passkey_rp_id.has_value();
        auto resp = ok
            ? http::Response::aeds_empty_success()
            : http::Response::aeds_error(404, "Passkey authentication is not configured.", {}, {});
        resp.set_no_store();
        return resp;
    });

    router.add(Method::Post, wire::routes::PasskeyLoginBegin, [&runtime](const http::Request&) {
        if (!runtime.capabilities.passkey_origin || !runtime.capabilities.passkey_rp_id) {
            throw BusinessError(Rejection::NotFound, "Passkey authentication is unavailable.");
        }
        auto [state_tok, state_dig] = generate_token_43();
        auto challenge = crypto::random_bytes(32);

        json::Object opts_json;
        opts_json.emplace_back("challenge", base64url_encode(challenge));
        opts_json.emplace_back("rpId", *runtime.capabilities.passkey_rp_id);
        std::string opts_str = json::stringify(json::Value(std::move(opts_json)));

        auto conn = runtime.pool.acquire();
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 2> p = {pg::PgParam::bytea(state_dig), pg::PgParam::text(opts_str)};
            db.execute(
                "INSERT INTO public.passkey_challenge (digest, options, expires_at) "
                "VALUES ($1, $2, pg_catalog.clock_timestamp() + interval '5 minutes')",
                p);
        });

        auto frame = contracts::encode_passkey_login_begin_frame(
            state_tok, 60000, *runtime.capabilities.passkey_rp_id, challenge);
        auto resp = http::Response::aeds_owned(std::move(frame));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Command});

    router.add(Method::Post, wire::routes::PasskeyLoginComplete, [&runtime](const http::Request& req) {
        if (!runtime.capabilities.passkey_origin || !runtime.capabilities.passkey_rp_id) {
            throw BusinessError(Rejection::NotFound, "Passkey authentication is unavailable.");
        }
        auto input = contracts::decode_passkey_login_complete_frame(
            req.require_aeds_body(wire::limits::MaxPasskeyFrameBytes), true);
        auto state_dig = hash_token_43(input.state_token);
        if (!state_dig) throw BusinessError(Rejection::Unauthorized, "Invalid passkey state token.");

        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        std::int32_t account_id = 0;
        std::optional<std::string> mfa_pending_token;
        std::optional<std::string> mfa_binding_cookie;
        std::string session_tok;
        std::optional<std::string> refresh_tok;
        std::int64_t refresh_expires_ms = 0;
        const bool persistent = input.remember_me && runtime.capabilities.site_persistent_refresh;
        const std::int64_t expires_ms = unix_ms_now() + 8LL * 3600 * 1000;

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 1> cp = {pg::PgParam::bytea(*state_dig)};
            auto crows = db.query(
                "DELETE FROM public.passkey_challenge WHERE digest = $1 AND user_id IS NULL "
                "AND expires_at > pg_catalog.clock_timestamp() RETURNING options",
                cp);
            if (crows.empty()) {
                throw BusinessError(Rejection::Unauthorized, "Passkey login challenge expired or invalid.");
            }
            auto opts_val = json::parse(crows[0][0].as_str());
            auto chall_b64 = opts_val ? opts_val->find("challenge") : nullptr;
            auto expected_challenge = chall_b64 ? base64url_decode(chall_b64->as_str()) : std::nullopt;
            if (!expected_challenge) throw BusinessError(Rejection::Unauthorized, "Corrupt passkey challenge.");

            std::array<pg::PgParam, 1> kp = {pg::PgParam::bytea(input.raw_id)};
            auto krows = db.query(
                "SELECT pc.user_id, pc.public_key, pc.sign_count, ps.account_id, ps.user_handle, u.enabled, u.generation "
                "FROM public.passkey_credential pc "
                "JOIN public.passkey_subject ps ON ps.user_id = pc.user_id "
                "JOIN public.blog_user u ON u.id = pc.user_id "
                "WHERE pc.credential_id = $1",
                kp);
            if (krows.empty() || !krows[0][5].as_bool()) {
                throw BusinessError(Rejection::Unauthorized, "Passkey credential is not recognized.");
            }
            Uuid user_id = krows[0][0].as_uuid();
            auto pub_key = krows[0][1].as_bytes();
            auto stored_cnt = static_cast<std::uint32_t>(krows[0][2].as_i64());
            account_id = krows[0][3].as_i32();
            auto expected_handle = krows[0][4].as_bytes();
            std::int64_t user_gen = krows[0][6].as_i64();

            if (!input.user_handle.empty() && !crypto::fixed_time_equals(input.user_handle, expected_handle)) {
                throw BusinessError(Rejection::Unauthorized, "Passkey user handle mismatch.");
            }

            auto verified = crypto::verify_webauthn_assertion(
                *runtime.capabilities.passkey_rp_id,
                *runtime.capabilities.passkey_origin,
                *expected_challenge,
                pub_key,
                stored_cnt,
                input.authenticator_data,
                input.client_data_json,
                input.signature,
                true);
            if (!verified) {
                throw BusinessError(Rejection::Unauthorized, "Passkey cryptographic assertion failed.");
            }

            std::array<pg::PgParam, 3> upd_p = {
                pg::PgParam::i64(verified->sign_count),
                pg::PgParam::boolean(verified->backup_state),
                pg::PgParam::bytea(input.raw_id),
            };
            db.execute(
                "UPDATE public.passkey_credential SET sign_count = $1, backed_up = $2, last_used_at = pg_catalog.clock_timestamp() "
                "WHERE credential_id = $3",
                upd_p);

            std::array<pg::PgParam, 1> mp = {pg::PgParam::uuid(user_id)};
            auto has_mfa = db.scalar("SELECT EXISTS (SELECT 1 FROM public.mfa_totp WHERE user_id = $1)", mp);
            if (has_mfa && has_mfa->as_bool() && runtime.capabilities.totp_key.has_value()) {
                auto [mtok, _mdig_unused] = generate_token_43();
                auto [btok, _bdig_unused] = generate_token_43();
                auto mdig = crypto::Sha256::hash(mtok);
                auto bdig = crypto::Sha256::hash(btok);
                std::vector<std::uint8_t> scope;
                scope.reserve(32 + input.raw_id.size());
                scope.insert(scope.end(), bdig.begin(), bdig.end());
                scope.insert(scope.end(), input.raw_id.begin(), input.raw_id.end());

                mfa_pending_token = mtok;
                mfa_binding_cookie = btok;
                std::array<pg::PgParam, 5> fp = {
                    pg::PgParam::bytea(mdig),
                    pg::PgParam::uuid(user_id),
                    pg::PgParam::i64(user_gen),
                    pg::PgParam::bytea(scope),
                    pg::PgParam::text(persistent ? "persistent" : ""),
                };
                db.execute(
                    "INSERT INTO public.mfa_flow (digest, user_id, generation, kind, scope, options, expires_at) "
                    "VALUES ($1, $2, $3, 3, $4, $5, pg_catalog.clock_timestamp() + interval '5 minutes')",
                    fp);
            } else {
                auto raw_s = crypto::random_bytes(32);
                session_tok = to_lower_hex(raw_s);
                auto sdig = crypto::Sha256::hash(raw_s);
                std::array<pg::PgParam, 5> sp = {
                    pg::PgParam::bytea(sdig),
                    pg::PgParam::uuid(user_id),
                    pg::PgParam::i64(user_gen),
                    pg::PgParam::timestamptz_ms(expires_ms),
                    pg::PgParam::bytea(input.raw_id),
                };
                db.execute(
                    "INSERT INTO public.user_session (digest, user_id, generation, expires_at, passkey_credential_id) "
                    "VALUES ($1, $2, $3, $4, $5)",
                    sp);
                if (persistent) {
                    auto raw_r = crypto::random_bytes(32);
                    refresh_tok = to_lower_hex(raw_r);
                    auto rdig = crypto::Sha256::hash(raw_r);
                    Uuid fam_id{};
                    crypto::fill_random(fam_id.bytes);
                    fam_id.bytes[6] = static_cast<std::uint8_t>((fam_id.bytes[6] & 0x0Fu) | 0x40u);
                    fam_id.bytes[8] = static_cast<std::uint8_t>((fam_id.bytes[8] & 0x3Fu) | 0x80u);
                    std::array<pg::PgParam, 3> rp = {
                        pg::PgParam::uuid(fam_id),
                        pg::PgParam::bytea(sdig),
                        pg::PgParam::bytea(rdig),
                    };
                    auto idle_c = db.scalar(
                        "INSERT INTO public.site_session_refresh "
                        "(family_id, access_digest, refresh_digest, generation, idle_expires_at, absolute_expires_at, rotated_at) "
                        "VALUES ($1, $2, $3, 0, statement_timestamp() + interval '720 hours', "
                        "        statement_timestamp() + interval '2160 hours', statement_timestamp()) "
                        "RETURNING idle_expires_at",
                        rp);
                    refresh_expires_ms = idle_c ? idle_c->as_unix_ms() : (unix_ms_now() + 30LL * 24 * 3600 * 1000);
                }
            }
        });

        auto frame = contracts::encode_auth_authenticated_reader_frame(
            account_id,
            mfa_pending_token ? std::optional<std::string_view>(*mfa_pending_token) : std::nullopt);
        auto resp = http::Response::aeds_owned(std::move(frame));
        resp.set_no_store();
        if (!session_tok.empty()) {
            attach_reader_session_cookie(runtime.capabilities, req, resp, session_tok,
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
        auto ticket_dig = hash_token_43(cmd.ticket);
        if (!ticket_dig) {
            throw BusinessError(Rejection::Unauthorized, "Invalid provisioning ticket.");
        }

        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto [state_tok, state_dig] = generate_token_43();
        auto [bind_tok, bind_dig] = generate_token_43();
        auto challenge = crypto::random_bytes(32);
        std::string user_name;
        std::vector<std::uint8_t> user_handle;
        std::vector<std::vector<std::uint8_t>> existing_creds;

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 1> tp = {pg::PgParam::bytea(*ticket_dig)};
            auto trows = db.query(
                "SELECT lt.user_id, u.name, u.enabled, u.generation "
                "FROM public.login_ticket lt JOIN public.blog_user u ON u.id = lt.user_id "
                "WHERE lt.digest = $1 AND lt.expires_at > pg_catalog.clock_timestamp() FOR UPDATE OF lt, u",
                tp);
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
                std::array<pg::PgParam, 2> ip = {pg::PgParam::uuid(uid), pg::PgParam::bytea(user_handle)};
                db.execute("INSERT INTO public.passkey_subject (user_id, user_handle) VALUES ($1, $2)", ip);
            } else {
                user_handle = srows[0][0].as_bytes();
            }

            auto crows = db.query("SELECT credential_id FROM public.passkey_credential WHERE user_id = $1", up);
            for (const auto& r : crows.rows) existing_creds.push_back(r[0].as_bytes());

            json::Object opts;
            opts.emplace_back("challenge", base64url_encode(challenge));
            opts.emplace_back("rpId", *runtime.capabilities.passkey_rp_id);
            opts.emplace_back("ticketDigestHex", to_lower_hex(*ticket_dig));
            std::string opts_str = json::stringify(json::Value(std::move(opts)));

            std::array<pg::PgParam, 5> cp = {
                pg::PgParam::bytea(state_dig),
                pg::PgParam::uuid(uid),
                pg::PgParam::i64(ugen),
                pg::PgParam::text(opts_str),
                pg::PgParam::bytea(bind_dig),
            };
            db.execute(
                "INSERT INTO public.passkey_challenge (digest, user_id, generation, options, expires_at, binding_digest) "
                "VALUES ($1, $2, $3, $4, pg_catalog.clock_timestamp() + interval '5 minutes', $5)",
                cp);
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
        auto state_dig = hash_token_43(input.state_token);
        auto ceremony_tok = req.cookie("fsus-v2-passkey-ceremony");
        auto bind_dig = ceremony_tok ? hash_token_43(*ceremony_tok) : std::nullopt;
        if (!state_dig || !bind_dig) {
            throw BusinessError(Rejection::Unauthorized, "Passkey provisioning ceremony binding is required.");
        }

        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 2> cp = {
                pg::PgParam::bytea(*state_dig),
                pg::PgParam::bytea(*bind_dig),
            };
            auto crows = db.query(
                "DELETE FROM public.passkey_challenge "
                "WHERE digest = $1 AND binding_digest = $2 AND user_id IS NOT NULL "
                "  AND expires_at > pg_catalog.clock_timestamp() "
                "RETURNING user_id, generation, options",
                cp);
            if (crows.empty()) {
                throw BusinessError(Rejection::Unauthorized, "Passkey registration challenge expired or invalid.");
            }
            Uuid uid = crows[0][0].as_uuid();
            std::int64_t expected_gen = crows[0][1].as_i64();
            auto opts_val = json::parse(crows[0][2].as_str());
            auto chall_b64 = opts_val ? opts_val->find("challenge") : nullptr;
            auto expected_challenge = chall_b64 ? base64url_decode(chall_b64->as_str()) : std::nullopt;
            if (!expected_challenge) throw BusinessError(Rejection::Invalid, "Corrupt passkey challenge.");

            if (auto td_hex = opts_val ? opts_val->find("ticketDigestHex") : nullptr; td_hex && td_hex->is_string()) {
                if (auto td_bytes = from_hex(td_hex->as_str(), true); td_bytes && td_bytes->size() == 32) {
                    std::array<pg::PgParam, 2> tp = {pg::PgParam::bytea(*td_bytes), pg::PgParam::uuid(uid)};
                    auto del_t = db.execute(
                        "DELETE FROM public.login_ticket WHERE digest = $1 AND user_id = $2 "
                        "AND expires_at > pg_catalog.clock_timestamp()",
                        tp);
                    if (del_t == 0) {
                        throw BusinessError(Rejection::Unauthorized, "Provisioning ticket was already consumed.");
                    }
                }
            }

            std::array<pg::PgParam, 2> up = {pg::PgParam::uuid(uid), pg::PgParam::i64(expected_gen)};
            auto uok = db.scalar("SELECT 1 FROM public.blog_user WHERE id = $1 AND enabled AND generation = $2", up);
            if (!uok) throw BusinessError(Rejection::Unauthorized, "Account state changed.");

            auto att = crypto::verify_webauthn_registration(
                *runtime.capabilities.passkey_rp_id,
                *runtime.capabilities.passkey_origin,
                *expected_challenge,
                input.raw_id,
                input.client_data_json,
                input.attestation_object,
                true);
            if (!att) {
                throw BusinessError(Rejection::Invalid, "Passkey attestation verification failed.");
            }

            std::array<pg::PgParam, 6> ip = {
                pg::PgParam::bytea(att->credential_id),
                pg::PgParam::uuid(uid),
                pg::PgParam::bytea(att->cose_public_key),
                pg::PgParam::i64(att->sign_count),
                pg::PgParam::boolean(att->backup_eligible),
                pg::PgParam::boolean(att->backup_state),
            };
            db.execute(
                "INSERT INTO public.passkey_credential "
                "(credential_id, user_id, public_key, sign_count, backup_eligible, backed_up) "
                "VALUES ($1, $2, $3, $4, $5, $6)",
                ip);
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
        resp.clear_cookie(SiteCapabilities::reader_cookie_name(), sec);
        return resp;
    }, {RatePolicy::Command});

    // MFA Endpoints
    router.add(Method::Get, wire::routes::MfaProfile, [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire();
        auto actor = runtime.require_reader(conn.get(), req);
        std::array<pg::PgParam, 1> p = {pg::PgParam::uuid(actor.uuid)};
        auto cell = conn.get().scalar("SELECT verified_at FROM public.mfa_totp WHERE user_id = $1", p);
        std::optional<std::int64_t> ver_ms;
        if (cell && !cell->is_null) ver_ms = cell->as_unix_ms();
        auto resp = http::Response::aeds_owned(contracts::encode_mfa_profile_frame(ver_ms));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Query});

    router.add(Method::Post, wire::routes::MfaSetupStart, [&runtime](const http::Request& req) {
        if (!runtime.capabilities.totp_key) {
            throw BusinessError(Rejection::NotFound, "TOTP MFA is not configured.");
        }
        auto proof_hdr = req.header(wire::headers::MfaProof);
        if (!proof_hdr || proof_hdr->empty()) {
            return http::Response::aeds_error(428, "ANONYMOUS_MFA_STEP_UP_REQUIRED", {}, req.trace_id);
        }
        auto proof_dig = crypto::Sha256::hash(*proof_hdr);

        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto actor = runtime.require_reader(conn.get(), req);
        auto seed = crypto::random_bytes(21); // 21 + 12(nonce) + 16(tag) = 49 bytes sealed_seed
        auto sealed = crypto::seal_envelope(*runtime.capabilities.totp_key, seed, actor.uuid.bytes);
        std::string b32 = crypto::base32_encode(seed);
        std::string acct = actor.account_id > 0 ? std::format("Account {}", actor.account_id) : actor.handle_or_name;
        std::string uri = std::format("otpauth://totp/FsusBlog:{}?secret={}&issuer=FsusBlog&algorithm=SHA1&digits=6&period=30",
                                      acct, b32);
        bool proof_ok = false;

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 1> up = {pg::PgParam::uuid(actor.uuid)};
            auto already = db.scalar("SELECT EXISTS (SELECT 1 FROM public.mfa_totp WHERE user_id = $1)", up);
            if (already && already->as_bool()) {
                throw BusinessError(Rejection::Unauthorized, "MFA is already enabled.");
            }
            std::array<pg::PgParam, 4> pp = {
                pg::PgParam::bytea(proof_dig),
                pg::PgParam::uuid(actor.uuid),
                pg::PgParam::i64(actor.generation),
                pg::PgParam::bytea(actor.token_sha256),
            };
            auto del = db.execute(
                "DELETE FROM public.mfa_flow "
                "WHERE digest = $1 AND user_id = $2 AND generation = $3 AND kind = 2 AND scope = $4 "
                "  AND expires_at > pg_catalog.clock_timestamp()",
                pp);
            if (del == 0) return;
            proof_ok = true;

            auto subj = db.scalar("SELECT EXISTS (SELECT 1 FROM public.passkey_subject WHERE user_id = $1)", up);
            if (!subj || !subj->as_bool()) {
                auto uh = crypto::random_bytes(32);
                std::array<pg::PgParam, 2> sp = {pg::PgParam::uuid(actor.uuid), pg::PgParam::bytea(uh)};
                db.execute("INSERT INTO public.passkey_subject (user_id, user_handle) VALUES ($1, $2)", sp);
            }
            std::array<pg::PgParam, 4> mp = {
                pg::PgParam::uuid(actor.uuid),
                pg::PgParam::i64(actor.generation),
                pg::PgParam::bytea(actor.token_sha256),
                pg::PgParam::bytea(sealed),
            };
            db.execute(
                "INSERT INTO public.mfa_setup (user_id, generation, session_digest, sealed_seed, expires_at, failed_count) "
                "VALUES ($1, $2, $3, $4, pg_catalog.clock_timestamp() + interval '5 minutes', 0) "
                "ON CONFLICT (user_id) DO UPDATE SET generation = EXCLUDED.generation, "
                "session_digest = EXCLUDED.session_digest, sealed_seed = EXCLUDED.sealed_seed, "
                "expires_at = EXCLUDED.expires_at, failed_count = 0",
                mp);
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
        if (!runtime.capabilities.totp_key) {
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

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 3> sp = {
                pg::PgParam::uuid(actor.uuid),
                pg::PgParam::i64(actor.generation),
                pg::PgParam::bytea(actor.token_sha256),
            };
            auto rows = db.query(
                "SELECT sealed_seed FROM public.mfa_setup "
                "WHERE user_id = $1 AND generation = $2 AND session_digest = $3 "
                "  AND expires_at > pg_catalog.clock_timestamp() AND failed_count < 5 FOR UPDATE",
                sp);
            if (rows.empty()) {
                throw BusinessError(Rejection::Unauthorized, "MFA setup session expired or locked.");
            }
            auto sealed = rows[0][0].as_bytes();
            auto seed = crypto::open_envelope(*runtime.capabilities.totp_key, sealed, actor.uuid.bytes);
            if (!seed) throw BusinessError(Rejection::Internal, "Unable to unseal MFA setup secret.");

            const std::int64_t now_sec = unix_ms_now() / 1000;
            if (!crypto::totp_verify(*seed, code, now_sec, 1)) {
                std::array<pg::PgParam, 1> fp = {pg::PgParam::uuid(actor.uuid)};
                db.execute("UPDATE public.mfa_setup SET failed_count = failed_count + 1 WHERE user_id = $1", fp);
                invalid_code = true;
                return;
            }

            std::array<pg::PgParam, 3> tp = {
                pg::PgParam::uuid(actor.uuid),
                pg::PgParam::bytea(sealed),
                pg::PgParam::i64(now_sec / 30),
            };
            db.execute(
                "INSERT INTO public.mfa_totp (user_id, sealed_seed, last_step, verified_at, retry_after, failed_count) "
                "VALUES ($1, $2, $3, pg_catalog.clock_timestamp(), pg_catalog.clock_timestamp(), 0) "
                "ON CONFLICT (user_id) DO UPDATE SET sealed_seed = EXCLUDED.sealed_seed, "
                "last_step = EXCLUDED.last_step, verified_at = pg_catalog.clock_timestamp(), failed_count = 0",
                tp);

            std::array<pg::PgParam, 1> up = {pg::PgParam::uuid(actor.uuid)};
            db.execute("DELETE FROM public.mfa_recovery_code WHERE user_id = $1", up);
            db.execute("DELETE FROM public.mfa_setup WHERE user_id = $1", up);

            for (std::uint32_t i = 0; i < wire::limits::MfaCodeCount; ++i) {
                auto rc_bytes = crypto::random_bytes(16);
                std::string hex32 = to_lower_hex(rc_bytes);
                for (char& ch : hex32) if (ch >= 'a' && ch <= 'f') ch = static_cast<char>(ch - 'a' + 'A');
                std::string formatted;
                formatted.reserve(39);
                for (std::size_t g = 0; g < 8; ++g) {
                    if (g > 0) formatted.push_back('-');
                    formatted.append(hex32, g * 4, 4);
                }
                auto dig = crypto::Sha256::hash(rc_bytes);
                recovery_codes.push_back(std::move(formatted));
                std::array<pg::PgParam, 2> rcp = {pg::PgParam::uuid(actor.uuid), pg::PgParam::bytea(dig)};
                db.execute("INSERT INTO public.mfa_recovery_code (user_id, digest) VALUES ($1, $2)", rcp);
            }

            // Rotate session & bump user generation (V2 MfaStore.RotateSession parity)
            db.execute("UPDATE public.blog_user SET generation = generation + 1 WHERE id = $1", up);
            auto raw_tok = crypto::random_bytes(32);
            rotated_tok = to_lower_hex(raw_tok);
            auto next_dig = crypto::Sha256::hash(raw_tok);
            std::array<pg::PgParam, 2> rot_p = {pg::PgParam::bytea(next_dig), pg::PgParam::bytea(actor.token_sha256)};
            auto exp_c = db.scalar(
                "INSERT INTO public.user_session (digest, user_id, generation, expires_at, passkey_credential_id, totp_verified_at) "
                "SELECT $1, s.user_id, u.generation, s.expires_at, s.passkey_credential_id, pg_catalog.clock_timestamp() "
                "FROM public.user_session s JOIN public.blog_user u ON u.id = s.user_id "
                "WHERE s.digest = $2 AND s.expires_at > pg_catalog.clock_timestamp() RETURNING expires_at",
                rot_p);
            if (exp_c) rotated_expires_ms = exp_c->as_unix_ms();
            std::array<pg::PgParam, 2> del_p = {pg::PgParam::uuid(actor.uuid), pg::PgParam::bytea(next_dig)};
            db.execute("DELETE FROM public.user_session WHERE user_id = $1 AND digest <> $2", del_p);
            db.execute("DELETE FROM public.mfa_flow WHERE user_id = $1", up);
        });
        if (invalid_code) {
            return http::Response::aeds_error(422, "Invalid authenticator verification code.", {}, req.trace_id);
        }

        if (runtime.session_cache) {
            runtime.session_cache->invalidate_actor(actor.uuid, false);
        }
        auto resp = http::Response::aeds_owned(contracts::encode_mfa_setup_verified_frame(recovery_codes));
        resp.set_no_store();
        if (!rotated_tok.empty()) {
            attach_reader_session_cookie(runtime.capabilities, req, resp, rotated_tok, rotated_expires_ms);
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
        auto conn = runtime.pool.acquire();
        auto actor = runtime.require_reader(conn.get(), req);
        std::array<pg::PgParam, 1> p = {pg::PgParam::uuid(actor.uuid)};
        auto active = conn.get().scalar(
            "SELECT EXISTS (SELECT 1 FROM public.site_recovery_key WHERE user_id = $1 AND used_at IS NULL)", p);
        wire::RecoveryKeyStatus st{active && active->as_bool()};
        auto resp = http::Response::aeds_owned(wire::Aeds::encode_record(st));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Query});

    // 4. Administrator Bootstrap, Passkey Login, Session, Operations, SiteConfig & SitePages
    router.add(Method::Post, wire::routes::AdminBootstrapBegin, [&runtime](const http::Request& req) {
        if (!runtime.capabilities.admin_enabled || !runtime.capabilities.admin_rp_id) {
            throw BusinessError(Rejection::NotFound, "Administrator identity is not enabled.");
        }
        auto boot_tok = req.header(wire::headers::AdminBootstrapToken);
        auto boot_dig = boot_tok ? hash_token_43(*boot_tok) : std::nullopt;
        if (!boot_dig) {
            throw BusinessError(Rejection::Unauthorized, "Administrator bootstrap token is required.");
        }

        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto [state_tok, state_dig] = generate_token_43();
        auto [cer_tok, cer_dig] = generate_token_43();
        auto challenge = crypto::random_bytes(32);
        std::string handle;
        std::vector<std::uint8_t> user_handle;

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 1> bp = {pg::PgParam::bytea(*boot_dig)};
            auto irows = db.query(
                "SELECT ap.id, ap.handle, ap.user_handle, ap.generation "
                "FROM public.admin_invitation ai "
                "JOIN public.admin_principal ap ON ap.id = ai.principal_id "
                "WHERE ai.digest = $1 AND ai.generation = ap.generation AND ap.enabled "
                "  AND ai.expires_at > pg_catalog.clock_timestamp()",
                bp);
            if (irows.empty()) {
                throw BusinessError(Rejection::Unauthorized, "Administrator invitation is invalid or expired.");
            }
            Uuid pid = irows[0][0].as_uuid();
            handle = irows[0][1].as_str();
            user_handle = irows[0][2].as_bytes();
            std::int64_t gen = irows[0][3].as_i64();

            json::Object opts;
            opts.emplace_back("challenge", base64url_encode(challenge));
            opts.emplace_back("rpId", *runtime.capabilities.admin_rp_id);
            std::string opts_str = json::stringify(json::Value(std::move(opts)));

            std::array<pg::PgParam, 5> cp = {
                pg::PgParam::bytea(state_dig),
                pg::PgParam::uuid(pid),
                pg::PgParam::i64(gen),
                pg::PgParam::bytea(cer_dig),
                pg::PgParam::text(opts_str),
            };
            db.execute(
                "INSERT INTO public.admin_challenge (digest, principal_id, generation, binding_digest, kind, options, expires_at) "
                "VALUES ($1, $2, $3, $4, 2, $5, pg_catalog.clock_timestamp() + interval '2 minutes')",
                cp);
        });

        auto frame = contracts::encode_passkey_register_begin_frame(
            state_tok, 60000, *runtime.capabilities.admin_rp_id, "FsusBlog Admin",
            handle, handle, user_handle, challenge, crypto::DefaultCoseAlgorithms);
        auto resp = http::Response::aeds_owned(std::move(frame));
        resp.set_no_store();
        const bool sec = req.is_https || (runtime.capabilities.admin_scheme == "https");
        http::CookieOptions copts;
        copts.http_only = true;
        copts.secure = sec;
        copts.same_site = "Strict";
        copts.path = sec ? "/" : wire::routes::AdminBootstrapComplete;
        copts.max_age_seconds = 120;
        resp.add_set_cookie(sec ? "__Host-FsusAdminBootstrap" : "fsus-v2-admin-bootstrap", cer_tok, copts);
        return resp;
    }, {RatePolicy::Command, true});

    router.add(Method::Post, wire::routes::AdminBootstrapComplete, [&runtime](const http::Request& req) {
        if (!runtime.capabilities.admin_enabled || !runtime.capabilities.admin_rp_id) {
            throw BusinessError(Rejection::NotFound, "Administrator identity is not enabled.");
        }
        auto boot_tok = req.header(wire::headers::AdminBootstrapToken);
        auto boot_dig = boot_tok ? hash_token_43(*boot_tok) : std::nullopt;
        if (!boot_dig) {
            throw BusinessError(Rejection::Unauthorized, "Administrator bootstrap token is required.");
        }
        const bool sec = req.is_https || (runtime.capabilities.admin_scheme == "https");
        auto cer_name = sec ? "__Host-FsusAdminBootstrap" : "fsus-v2-admin-bootstrap";
        auto cer_tok = req.cookie(cer_name);
        auto cer_dig = cer_tok ? hash_token_43(*cer_tok) : std::nullopt;
        if (!cer_dig) {
            throw BusinessError(Rejection::Unauthorized, "Administrator bootstrap browser binding is required.");
        }
        auto input = contracts::decode_passkey_register_complete_frame(
            req.require_aeds_body(wire::limits::MaxPasskeyFrameBytes));
        auto state_dig = hash_token_43(input.state_token);
        if (!state_dig) throw BusinessError(Rejection::Unauthorized, "Invalid state token.");

        std::string expected_origin = runtime.capabilities.admin_origin
            .value_or(runtime.capabilities.passkey_origin.value_or(""));
        if (expected_origin.empty()) {
            throw BusinessError(Rejection::Invalid, "Administrator origin is not configured.");
        }

        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto [sess_tok, sess_dig] = generate_token_43();
        const std::int64_t expires_ms = unix_ms_now() + 12LL * 3600 * 1000;

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 2> cp = {pg::PgParam::bytea(*state_dig), pg::PgParam::bytea(*cer_dig)};
            auto crows = db.query(
                "DELETE FROM public.admin_challenge "
                "WHERE digest = $1 AND binding_digest = $2 AND kind = 2 AND expires_at > pg_catalog.clock_timestamp() "
                "RETURNING principal_id, generation, options",
                cp);
            if (crows.empty()) {
                throw BusinessError(Rejection::Unauthorized, "Administrator bootstrap challenge expired or invalid.");
            }
            Uuid pid = crows[0][0].as_uuid();
            std::int64_t gen = crows[0][1].as_i64();
            auto opts_val = json::parse(crows[0][2].as_str());
            auto chall_b64 = opts_val ? opts_val->find("challenge") : nullptr;
            auto expected_challenge = chall_b64 ? base64url_decode(chall_b64->as_str()) : std::nullopt;
            if (!expected_challenge) throw BusinessError(Rejection::Invalid, "Corrupt challenge.");

            std::array<pg::PgParam, 2> ip = {pg::PgParam::bytea(*boot_dig), pg::PgParam::uuid(pid)};
            auto inv = db.execute(
                "DELETE FROM public.admin_invitation WHERE digest = $1 AND principal_id = $2 "
                "AND expires_at > pg_catalog.clock_timestamp()",
                ip);
            if (inv == 0) {
                throw BusinessError(Rejection::Unauthorized, "Administrator invitation was already consumed.");
            }

            auto att = crypto::verify_webauthn_registration(
                *runtime.capabilities.admin_rp_id,
                expected_origin,
                *expected_challenge,
                input.raw_id,
                input.client_data_json,
                input.attestation_object,
                true);
            if (!att) {
                throw BusinessError(Rejection::Unauthorized, "Administrator passkey attestation failed.");
            }

            std::array<pg::PgParam, 6> kp = {
                pg::PgParam::bytea(att->credential_id),
                pg::PgParam::uuid(pid),
                pg::PgParam::bytea(att->cose_public_key),
                pg::PgParam::i64(att->sign_count),
                pg::PgParam::boolean(att->backup_eligible),
                pg::PgParam::boolean(att->backup_state),
            };
            db.execute(
                "INSERT INTO public.admin_passkey_credential "
                "(credential_id, principal_id, public_key, sign_count, backup_eligible, backed_up) "
                "VALUES ($1, $2, $3, $4, $5, $6) "
                "ON CONFLICT (principal_id) DO UPDATE SET credential_id = EXCLUDED.credential_id, "
                "public_key = EXCLUDED.public_key, sign_count = EXCLUDED.sign_count, "
                "backup_eligible = EXCLUDED.backup_eligible, backed_up = EXCLUDED.backed_up",
                kp);

            std::array<pg::PgParam, 2> sip = {pg::PgParam::uuid(pid), pg::PgParam::timestamptz_ms(expires_ms)};
            auto si_cell = db.scalar(
                "INSERT INTO public.admin_sign_in (principal_id, started_at, expires_at) "
                "VALUES ($1, pg_catalog.clock_timestamp(), $2) RETURNING id",
                sip);
            std::int64_t sign_in_id = si_cell ? si_cell->as_i64() : 1;

            std::array<pg::PgParam, 5> sp = {
                pg::PgParam::bytea(sess_dig),
                pg::PgParam::uuid(pid),
                pg::PgParam::i64(gen),
                pg::PgParam::timestamptz_ms(expires_ms),
                pg::PgParam::i64(sign_in_id),
            };
            db.execute(
                "INSERT INTO public.admin_session (digest, principal_id, generation, expires_at, sign_in_id) "
                "VALUES ($1, $2, $3, $4, $5) "
                "ON CONFLICT (principal_id) DO UPDATE SET digest = EXCLUDED.digest, "
                "generation = EXCLUDED.generation, expires_at = EXCLUDED.expires_at, sign_in_id = EXCLUDED.sign_in_id",
                sp);

            std::array<pg::PgParam, 1> aud_p = {pg::PgParam::uuid(pid)};
            db.execute(
                "INSERT INTO public.admin_identity_audit (principal_id, action, happened_at, actor) "
                "VALUES ($1, 'bootstrap-passkey', pg_catalog.clock_timestamp(), 'admin-bootstrap')",
                aud_p);
        });

        auto resp = http::Response::aeds_owned(contracts::encode_auth_authenticated_admin_frame());
        resp.set_no_store();
        http::CookieOptions del_cer;
        del_cer.http_only = true;
        del_cer.secure = sec;
        del_cer.same_site = "Strict";
        del_cer.path = sec ? "/" : wire::routes::AdminBootstrapComplete;
        del_cer.max_age_seconds = 0;
        resp.add_set_cookie(cer_name, "", del_cer);
        attach_admin_session_cookie(runtime.capabilities, req, resp, sess_tok, expires_ms);
        return resp;
    }, {RatePolicy::Command, true});

    router.add(Method::Post, wire::routes::AdminPasskeyBegin, [&runtime](const http::Request& req) {
        if (!runtime.capabilities.admin_enabled || !runtime.capabilities.admin_rp_id) {
            throw BusinessError(Rejection::NotFound, "Administrator identity is not enabled.");
        }
        auto [state_tok, state_dig] = generate_token_43();
        auto [cer_tok, cer_dig] = generate_token_43();
        auto challenge = crypto::random_bytes(32);

        json::Object opts;
        opts.emplace_back("challenge", base64url_encode(challenge));
        opts.emplace_back("rpId", *runtime.capabilities.admin_rp_id);
        std::string opts_str = json::stringify(json::Value(std::move(opts)));

        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 3> p = {
                pg::PgParam::bytea(state_dig),
                pg::PgParam::bytea(cer_dig),
                pg::PgParam::text(opts_str),
            };
            db.execute(
                "INSERT INTO public.admin_challenge (digest, binding_digest, kind, options, expires_at) "
                "VALUES ($1, $2, 1, $3, pg_catalog.clock_timestamp() + interval '2 minutes')",
                p);
        });

        auto frame = contracts::encode_passkey_login_begin_frame(
            state_tok, 60000, *runtime.capabilities.admin_rp_id, challenge);
        auto resp = http::Response::aeds_owned(std::move(frame));
        resp.set_no_store();
        const bool sec = req.is_https || (runtime.capabilities.admin_scheme == "https");
        http::CookieOptions copts;
        copts.http_only = true;
        copts.secure = sec;
        copts.same_site = "Strict";
        copts.path = sec ? "/" : wire::routes::AdminPasskeyComplete;
        copts.max_age_seconds = 120;
        resp.add_set_cookie(sec ? "__Host-FsusAdminAssertion" : "fsus-v2-admin-assertion", cer_tok, copts);
        return resp;
    }, {RatePolicy::Command, true});

    router.add(Method::Post, wire::routes::AdminPasskeyComplete, [&runtime](const http::Request& req) {
        if (!runtime.capabilities.admin_enabled || !runtime.capabilities.admin_rp_id) {
            throw BusinessError(Rejection::NotFound, "Administrator identity is not enabled.");
        }
        const bool sec = req.is_https || (runtime.capabilities.admin_scheme == "https");
        auto cer_name = sec ? "__Host-FsusAdminAssertion" : "fsus-v2-admin-assertion";
        auto cer_tok = req.cookie(cer_name);
        auto cer_dig = cer_tok ? hash_token_43(*cer_tok) : std::nullopt;
        if (!cer_dig) {
            throw BusinessError(Rejection::Unauthorized, "Administrator login browser binding is required.");
        }
        auto input = contracts::decode_passkey_login_complete_frame(
            req.require_aeds_body(wire::limits::MaxPasskeyFrameBytes), true);
        auto state_dig = hash_token_43(input.state_token);
        if (!state_dig) throw BusinessError(Rejection::Unauthorized, "Invalid state token.");
        std::string expected_origin = runtime.capabilities.admin_origin
            .value_or(runtime.capabilities.passkey_origin.value_or(""));

        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto [sess_tok, sess_dig] = generate_token_43();
        const std::int64_t expires_ms = unix_ms_now() + 12LL * 3600 * 1000;

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 2> cp = {pg::PgParam::bytea(*state_dig), pg::PgParam::bytea(*cer_dig)};
            auto crows = db.query(
                "DELETE FROM public.admin_challenge "
                "WHERE digest = $1 AND binding_digest = $2 AND kind = 1 AND expires_at > pg_catalog.clock_timestamp() "
                "RETURNING options",
                cp);
            if (crows.empty()) {
                throw BusinessError(Rejection::Unauthorized, "Administrator login challenge expired or invalid.");
            }
            auto opts_val = json::parse(crows[0][0].as_str());
            auto chall_b64 = opts_val ? opts_val->find("challenge") : nullptr;
            auto expected_challenge = chall_b64 ? base64url_decode(chall_b64->as_str()) : std::nullopt;
            if (!expected_challenge) throw BusinessError(Rejection::Unauthorized, "Corrupt challenge.");

            std::array<pg::PgParam, 1> kp = {pg::PgParam::bytea(input.raw_id)};
            auto krows = db.query(
                "SELECT apc.principal_id, apc.public_key, apc.sign_count, ap.user_handle, ap.enabled, ap.generation "
                "FROM public.admin_passkey_credential apc "
                "JOIN public.admin_principal ap ON ap.id = apc.principal_id "
                "WHERE apc.credential_id = $1",
                kp);
            if (krows.empty() || !krows[0][4].as_bool()) {
                throw BusinessError(Rejection::Unauthorized, "Administrator credential not recognized.");
            }
            Uuid pid = krows[0][0].as_uuid();
            auto pub_key = krows[0][1].as_bytes();
            auto stored_cnt = static_cast<std::uint32_t>(krows[0][2].as_i64());
            auto expected_uh = krows[0][3].as_bytes();
            std::int64_t gen = krows[0][5].as_i64();

            if (!input.user_handle.empty() && !crypto::fixed_time_equals(input.user_handle, expected_uh)) {
                throw BusinessError(Rejection::Unauthorized, "Administrator user handle mismatch.");
            }

            auto verified = crypto::verify_webauthn_assertion(
                *runtime.capabilities.admin_rp_id,
                expected_origin,
                *expected_challenge,
                pub_key,
                stored_cnt,
                input.authenticator_data,
                input.client_data_json,
                input.signature,
                true);
            if (!verified) {
                throw BusinessError(Rejection::Unauthorized, "Administrator passkey assertion failed.");
            }

            std::array<pg::PgParam, 3> upd = {
                pg::PgParam::i64(verified->sign_count),
                pg::PgParam::boolean(verified->backup_state),
                pg::PgParam::bytea(input.raw_id),
            };
            db.execute(
                "UPDATE public.admin_passkey_credential SET sign_count = $1, backed_up = $2 WHERE credential_id = $3",
                upd);

            std::array<pg::PgParam, 2> sip = {pg::PgParam::uuid(pid), pg::PgParam::timestamptz_ms(expires_ms)};
            auto si_cell = db.scalar(
                "INSERT INTO public.admin_sign_in (principal_id, started_at, expires_at) "
                "VALUES ($1, pg_catalog.clock_timestamp(), $2) RETURNING id",
                sip);
            std::int64_t sign_in_id = si_cell ? si_cell->as_i64() : 1;

            std::array<pg::PgParam, 5> sp = {
                pg::PgParam::bytea(sess_dig),
                pg::PgParam::uuid(pid),
                pg::PgParam::i64(gen),
                pg::PgParam::timestamptz_ms(expires_ms),
                pg::PgParam::i64(sign_in_id),
            };
            db.execute(
                "INSERT INTO public.admin_session (digest, principal_id, generation, expires_at, sign_in_id) "
                "VALUES ($1, $2, $3, $4, $5) "
                "ON CONFLICT (principal_id) DO UPDATE SET digest = EXCLUDED.digest, "
                "generation = EXCLUDED.generation, expires_at = EXCLUDED.expires_at, sign_in_id = EXCLUDED.sign_in_id",
                sp);
        });

        auto resp = http::Response::aeds_owned(contracts::encode_auth_authenticated_admin_frame());
        resp.set_no_store();
        http::CookieOptions del_cer;
        del_cer.http_only = true;
        del_cer.secure = sec;
        del_cer.same_site = "Strict";
        del_cer.path = sec ? "/" : wire::routes::AdminPasskeyComplete;
        del_cer.max_age_seconds = 0;
        resp.add_set_cookie(cer_name, "", del_cer);
        attach_admin_session_cookie(runtime.capabilities, req, resp, sess_tok, expires_ms);
        return resp;
    }, {RatePolicy::Command, true});

    router.add(Method::Get, wire::routes::AdminSession, [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        wire::AdminSessionSnapshot snap{admin.handle_or_name, admin.generation, admin.expires_at_ms};
        auto resp = http::Response::aeds_owned(wire::Aeds::encode_record(snap));
        resp.set_no_store();
        resp.set_header(wire::headers::AdminPermissionSession, admin.permission_session);
        if (runtime.capabilities.site_page_editor) resp.set_header(wire::headers::AdminSitePageEditor, "1");
        if (runtime.capabilities.site_config_editor) resp.set_header(wire::headers::AdminSiteConfigEnabled, "1");
        if (runtime.capabilities.appearance_activation) resp.set_header(wire::headers::AdminAppearanceEnabled, "1");
        if (runtime.lease.root_comment_pow_installed()) resp.set_header(wire::headers::AdminRootCommentPowPolicy, "1");
        return resp;
    }, {RatePolicy::Query, true});

    router.add(Method::Post, wire::routes::AdminSignOut, [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        try {
            auto admin = runtime.require_admin(conn.get(), req, false);
            runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
                std::array<pg::PgParam, 1> p = {pg::PgParam::bytea(admin.token_sha256)};
                auto rows = db.query(
                    "DELETE FROM public.admin_session WHERE digest = $1 RETURNING principal_id, sign_in_id", p);
                if (!rows.empty() && !rows[0][1].is_null) {
                    std::array<pg::PgParam, 2> sp = {
                        pg::PgParam::uuid(rows[0][0].as_uuid()),
                        pg::PgParam::i64(rows[0][1].as_i64()),
                    };
                    db.execute(
                        "UPDATE public.admin_sign_in SET ended_at = LEAST(expires_at, pg_catalog.clock_timestamp()) "
                        "WHERE principal_id = $1 AND id = $2 AND ended_at IS NULL",
                        sp);
                }
            });
            if (runtime.session_cache) {
                runtime.session_cache->invalidate_digest(admin.token_sha256);
            }
        } catch (...) {}
        auto resp = http::Response::aeds_empty_success();
        resp.set_no_store();
        resp.clear_cookie(runtime.capabilities.author_cookie_name(), req.is_https);
        return resp;
    }, {RatePolicy::Command, true});

    // 5. Admin Operations, Risk Readiness, Cluster Status & Sign-In History
    router.add(Method::Get, wire::routes::AdminOperationsStatus, [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        auto snap = runtime.publications.current();
        auto outbox_rows = conn.get().query(
            "SELECT COUNT(*), MIN(created_at) FROM public.blog_outbox WHERE processed_at IS NULL");
        wire::AdminOperationsStatus st;
        st.snapshot_ready = (snap != nullptr);
        st.publication_watermark = snap ? snap->generation : 0;
        st.pending_publication_events = outbox_rows.empty() ? 0 : outbox_rows[0][0].as_i64();
        st.oldest_pending_at = (!outbox_rows.empty() && !outbox_rows[0][1].is_null)
            ? outbox_rows[0][1].as_unix_ms() : 0;
        auto resp = http::Response::aeds_owned(wire::Aeds::encode_record(st));
        resp.set_no_store();
        resp.set_header(wire::headers::AdminPermissionSession, admin.permission_session);
        return resp;
    }, {RatePolicy::Query, true});

    router.add(Method::Get, wire::routes::AdminRiskReadiness, [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        wire::AdminRiskReadiness rr{
            runtime.capabilities.public_comment_submissions ? 1 : 0,
            runtime.capabilities.signed_in_comment_replies ? 1 : 0,
            runtime.lease.root_comment_pow_installed() ? 1 : 0,
            runtime.capabilities.trust_loopback_proxy ? 1 : 0,
            0, // dynamic_risk (set dynamically when V1 RiskControl active)
            0, // strong_anonymous (set dynamically when V1 ZK active)
        };
        auto resp = http::Response::aeds_owned(wire::Aeds::encode_record(rr));
        resp.set_no_store();
        resp.set_header(wire::headers::AdminPermissionSession, admin.permission_session);
        return resp;
    }, {RatePolicy::Query, true});

    router.add(Method::Get, wire::routes::AdminClusterStatus, [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire();
        (void)runtime.require_admin(conn.get(), req, false);
        wire::AdminClusterStatus cs;
        cs.mode = 1;
        cs.node_id = runtime.capabilities.node_id;
        cs.instance_id = runtime.instance_id;
        cs.build_version = "fsusblog-v3-cpp23-1.0.0";
        cs.started_at = runtime.started_at_ms;
        cs.observed_at = unix_ms_now();
        cs.lease_age_ms = std::max(0, runtime.lease.observe_age_ms());
        cs.snapshot_ready = (runtime.publications.current() != nullptr);
        auto resp = http::Response::aeds_owned(wire::Aeds::encode_record(cs));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Query, true});

    router.add(Method::Get, wire::routes::AdminSignInHistory, [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire();
        auto admin = runtime.require_admin(conn.get(), req, false);
        std::array<pg::PgParam, 1> p = {pg::PgParam::uuid(admin.uuid)};
        auto rows = conn.get().query(
            "SELECT si.id, si.started_at, si.expires_at, si.ended_at, s.sign_in_id "
            "FROM public.admin_sign_in si "
            "LEFT JOIN public.admin_session s ON s.principal_id = si.principal_id AND s.sign_in_id = si.id "
            "WHERE si.principal_id = $1 ORDER BY si.id DESC LIMIT 50",
            p);
        const std::int64_t now_ms = unix_ms_now();
        wire::AdminSignInHistorySnapshot hist;
        hist.generation = admin.generation;
        for (const auto& r : rows.rows) {
            wire::AdminSignIn item;
            item.started_at = r[1].as_unix_ms();
            item.expires_at = r[2].as_unix_ms();
            item.ended_at = r[3].is_null ? 0 : r[3].as_unix_ms();
            if (!r[4].is_null && item.ended_at == 0 && item.expires_at > now_ms) {
                item.state = wire::AdminSignInState::Current;
            } else if (item.ended_at != 0) {
                item.state = wire::AdminSignInState::Ended;
            } else {
                item.state = wire::AdminSignInState::Expired;
            }
            hist.sign_ins.push_back(item);
        }
        auto resp = http::Response::aeds_owned(wire::Aeds::encode_record(hist));
        resp.set_no_store();
        resp.set_header(wire::headers::AdminPermissionSession, admin.permission_session);
        return resp;
    }, {RatePolicy::Query, true});

    // 6. Admin Site Config & Site Page Editor
    router.add(Method::Get, wire::routes::AdminSiteConfig, [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire();
        (void)runtime.require_admin(conn.get(), req, false);
        auto rows = conn.get().query(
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

        auto resp = http::Response::aeds_owned(wire::Aeds::encode_record(st));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Query, true});

    router.add(Method::Post, wire::routes::AdminSiteConfigPow, [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire();
        auto admin = runtime.require_admin(conn.get(), req, false);
        return issue_pow_challenge(runtime, std::format("admin-site-config:{}", admin.uuid.to_string()));
    }, {RatePolicy::Command, true});

    router.add(Method::Post, wire::routes::AdminSiteConfigSave, [&runtime](const http::Request& req) {
        auto cmd = wire::Aeds::decode_record<wire::AdminSiteConfigCommand>(
            req.require_aeds_body(wire::limits::AdminSiteConfigFrameBytes),
            wire::limits::AdminSiteConfigFrameBytes);

        auto conn = runtime.pool.acquire();
        auto admin = runtime.require_admin(conn.get(), req, false);

        json::Object sj;
        sj.emplace_back("title", cmd.title);
        sj.emplace_back("description", cmd.description);
        sj.emplace_back("author", cmd.author);
        sj.emplace_back("ogImage", cmd.og_image);
        sj.emplace_back("faviconSvgUrl", cmd.favicon_svg_url);
        sj.emplace_back("faviconIcoUrl", cmd.favicon_ico_url);
        sj.emplace_back("faviconPngUrl", cmd.favicon_png_url);
        sj.emplace_back("appleTouchIconUrl", cmd.apple_touch_icon_url);
        sj.emplace_back("manifestName", cmd.manifest_name);
        sj.emplace_back("manifestShortName", cmd.manifest_short_name);
        sj.emplace_back("pwaIcon192Url", cmd.pwa_icon192_url);
        sj.emplace_back("pwaIcon512Url", cmd.pwa_icon512_url);
        sj.emplace_back("pwaMaskableIconUrl", cmd.pwa_maskable_icon_url);
        sj.emplace_back("themeColor", cmd.theme_color);
        sj.emplace_back("backgroundColor", cmd.background_color);
        sj.emplace_back("siteLogoUrl", cmd.site_logo_url);
        sj.emplace_back("siteLogoDarkUrl", cmd.site_logo_dark_url);
        sj.emplace_back("siteWordmarkUrl", cmd.site_wordmark_url);
        std::string next_seo_str = json::stringify(json::Value(std::move(sj)));

        json::Object cj;
        cj.emplace_back("enabled", cmd.compliance_enabled);
        cj.emplace_back("regionMode", cmd.region_mode);
        cj.emplace_back("copyrightStartYear", static_cast<std::int64_t>(cmd.copyright_start_year));
        cj.emplace_back("copyrightOwner", cmd.copyright_owner);
        cj.emplace_back("copyrightText", cmd.copyright_text);
        cj.emplace_back("contentLicenseName", cmd.content_license_name);
        cj.emplace_back("contentLicenseUrl", cmd.content_license_url);
        cj.emplace_back("icpRecordNumber", cmd.icp_record_number);
        cj.emplace_back("icpRecordUrl", cmd.icp_record_url);
        cj.emplace_back("policeRecordNumber", cmd.police_record_number);
        cj.emplace_back("policeRecordUrl", cmd.police_record_url);
        cj.emplace_back("policeBadgeIconUrl", cmd.police_badge_icon_url);
        cj.emplace_back("operatorName", cmd.operator_name);
        cj.emplace_back("contactEmail", cmd.contact_email);
        std::string next_comp_str = json::stringify(json::Value(std::move(cj)));

        std::int64_t next_rev = 0;
        std::string next_dig;
        auto cmd_digest = crypto::Sha256::hash(wire::Aeds::encode_record(cmd));
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            if (!runtime.consume_admin_step_up_proof(
                    db, admin, AdminStepUpAction::UpdateSiteConfig,
                    req.header(wire::headers::MfaProof), cmd_digest)) {
                throw BusinessError(428, "MFA_PROOF_REQUIRED", "admin_step_up_required");
            }
            verify_and_consume_pow(runtime, db, req, std::format("admin-site-config:{}", admin.uuid.to_string()));
            auto rows = db.query(
                "SELECT revision, COALESCE(seo_json, ''), COALESCE(compliance_json, '') "
                "FROM public.site_config_override WHERE singleton FOR UPDATE");
            std::int64_t cur_rev = rows.empty() ? 0 : rows[0][0].as_i64();
            std::string cur_dig = compute_site_config_digest(
                cur_rev, rows.empty() ? "" : rows[0][1].as_str(), rows.empty() ? "" : rows[0][2].as_str());
            if (cur_rev != cmd.expected_revision || cur_dig != cmd.expected_digest) {
                throw BusinessError(Rejection::Conflict, "Site configuration changed concurrently.");
            }
            next_rev = cur_rev + 1;
            next_dig = compute_site_config_digest(next_rev, next_seo_str, next_comp_str);

            std::array<pg::PgParam, 3> up = {
                pg::PgParam::i64(next_rev),
                pg::PgParam::text(next_seo_str),
                pg::PgParam::text(next_comp_str),
            };
            db.execute(
                "UPDATE public.site_config_override SET revision = $1, seo_json = $2, compliance_json = $3 WHERE singleton",
                up);

            auto prev_b = from_hex(cur_dig, true);
            auto next_b = from_hex(next_dig, true);
            std::array<pg::PgParam, 4> ap = {
                pg::PgParam::i64(next_rev),
                pg::PgParam::uuid(admin.uuid),
                pg::PgParam::bytea(*prev_b),
                pg::PgParam::bytea(*next_b),
            };
            db.execute(
                "INSERT INTO public.site_config_audit (revision, principal_id, previous_digest, next_digest, happened_at) "
                "VALUES ($1, $2, $3, $4, pg_catalog.clock_timestamp())",
                ap);
        });

        {
            auto release_conn = std::move(conn);
        }
        (void)runtime.publications.refresh_coalesced(runtime.pool);
        wire::AdminSiteConfigState out;
        out.revision = next_rev;
        out.digest = next_dig;
        out.origin = runtime.capabilities.public_origin.value_or("");
        out.title = cmd.title;
        out.description = cmd.description;
        out.author = cmd.author;
        out.og_image = cmd.og_image;
        out.favicon_svg_url = cmd.favicon_svg_url;
        out.favicon_ico_url = cmd.favicon_ico_url;
        out.favicon_png_url = cmd.favicon_png_url;
        out.apple_touch_icon_url = cmd.apple_touch_icon_url;
        out.manifest_name = cmd.manifest_name;
        out.manifest_short_name = cmd.manifest_short_name;
        out.pwa_icon192_url = cmd.pwa_icon192_url;
        out.pwa_icon512_url = cmd.pwa_icon512_url;
        out.pwa_maskable_icon_url = cmd.pwa_maskable_icon_url;
        out.theme_color = cmd.theme_color;
        out.background_color = cmd.background_color;
        out.site_logo_url = cmd.site_logo_url;
        out.site_logo_dark_url = cmd.site_logo_dark_url;
        out.site_wordmark_url = cmd.site_wordmark_url;
        out.compliance_enabled = cmd.compliance_enabled;
        out.region_mode = cmd.region_mode;
        out.copyright_start_year = cmd.copyright_start_year;
        out.copyright_owner = cmd.copyright_owner;
        out.copyright_text = cmd.copyright_text;
        out.content_license_name = cmd.content_license_name;
        out.content_license_url = cmd.content_license_url;
        out.icp_record_number = cmd.icp_record_number;
        out.icp_record_url = cmd.icp_record_url;
        out.police_record_number = cmd.police_record_number;
        out.police_record_url = cmd.police_record_url;
        out.police_badge_icon_url = cmd.police_badge_icon_url;
        out.operator_name = cmd.operator_name;
        out.contact_email = cmd.contact_email;
        auto resp = http::Response::aeds_owned(wire::Aeds::encode_record(out));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Command, true});

    router.add(Method::Get, wire::routes::AdminSitePages, [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire();
        (void)runtime.require_admin(conn.get(), req, false);
        auto rows = conn.get().query("SELECT slug, revision FROM public.site_page_content");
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
        return resp;
    }, {RatePolicy::Query, true});

    router.add(Method::Get, wire::routes::AdminSitePageRevision, [&runtime](const http::Request& req) {
        auto slug = req.route_param("slug").value_or("");
        auto conn = runtime.pool.acquire();
        (void)runtime.require_admin(conn.get(), req, false);
        std::array<pg::PgParam, 1> p = {pg::PgParam::text(slug)};
        auto rows = conn.get().query(
            "SELECT revision, COALESCE(markdown, '') FROM public.site_page_content WHERE slug = $1", p);
        if (rows.empty()) throw BusinessError(Rejection::NotFound, "Site page slug is unknown.");
        wire::AdminSitePageRevision rev;
        rev.slug = std::string(slug);
        rev.revision = rows[0][0].as_i64();
        rev.markdown = rows[0][1].as_str();
        rev.digest = to_lower_hex(crypto::Sha256::hash(rev.markdown));
        auto resp = http::Response::aeds_owned(wire::Aeds::encode_record(rev));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Query, true});

    router.add(Method::Post, wire::routes::AdminSitePagePublish, [&runtime](const http::Request& req) {
        auto cmd = wire::Aeds::decode_record<wire::AdminSitePagePublish>(
            req.require_aeds_body(wire::limits::AdminSitePagePublishFrameBytes),
            wire::limits::AdminSitePagePublishFrameBytes);
        auto conn = runtime.pool.acquire();
        auto admin = runtime.require_admin(conn.get(), req, false);
        std::int64_t next_rev = 0;
        auto next_dig_arr = crypto::Sha256::hash(cmd.markdown);

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            auto cmd_dig = crypto::Sha256::hash(wire::Aeds::encode_record(cmd));
            if (!runtime.consume_admin_step_up_proof(db, admin, AdminStepUpAction::PublishSitePage,
                                                     req.header(wire::headers::MfaProof), cmd_dig)) {
                throw BusinessError(428, "MFA_PROOF_REQUIRED", "admin_step_up_required");
            }
            verify_and_consume_pow(runtime, db, req, std::format("admin-site-page:{}", admin.uuid.to_string()));
            std::array<pg::PgParam, 1> sp = {pg::PgParam::text(cmd.slug)};
            auto rows = db.query(
                "SELECT revision, COALESCE(markdown, '') FROM public.site_page_content WHERE slug = $1 FOR UPDATE", sp);
            if (rows.empty()) throw BusinessError(Rejection::NotFound, "Site page slug is unknown.");
            std::int64_t cur_rev = rows[0][0].as_i64();
            auto prev_dig_arr = crypto::Sha256::hash(rows[0][1].as_str());
            if (cur_rev != cmd.expected_revision || to_lower_hex(prev_dig_arr) != cmd.expected_digest) {
                throw BusinessError(Rejection::Conflict, "Site page changed concurrently.");
            }
            next_rev = cur_rev + 1;
            std::array<pg::PgParam, 3> up = {
                pg::PgParam::i64(next_rev),
                pg::PgParam::text(cmd.markdown),
                pg::PgParam::text(cmd.slug),
            };
            db.execute("UPDATE public.site_page_content SET revision = $1, markdown = $2 WHERE slug = $3", up);

            std::array<pg::PgParam, 5> ap = {
                pg::PgParam::text(cmd.slug),
                pg::PgParam::i64(next_rev),
                pg::PgParam::uuid(admin.uuid),
                pg::PgParam::bytea(prev_dig_arr),
                pg::PgParam::bytea(next_dig_arr),
            };
            db.execute(
                "INSERT INTO public.site_page_publish_audit (slug, revision, principal_id, previous_digest, next_digest, happened_at) "
                "VALUES ($1, $2, $3, $4, $5, pg_catalog.clock_timestamp())",
                ap);
        });

        {
            auto release_conn = std::move(conn);
        }
        (void)runtime.publications.refresh_coalesced(runtime.pool);
        wire::AdminSitePageRevision rev{cmd.slug, next_rev, to_lower_hex(next_dig_arr), cmd.markdown};
        auto resp = http::Response::aeds_owned(wire::Aeds::encode_record(rev));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Command, true});

    // 7. Admin Taxonomy Create / Edit / List
    router.add(Method::Post, wire::routes::AdminCategoryCreate, [&runtime](const http::Request& req) {
        wire::Reader r(wire::Aeds::decode(req.require_aeds_body(4096), wire::FrameType::AdminCategoryMetadataCommand));
        Uuid req_id = r.uuid();
        std::string name = r.text(wire::limits::AdminCategoryNameBytes);
        std::string desc = r.text(wire::limits::TaxonomyDescriptionBytes);
        r.finish();

        auto conn = runtime.pool.acquire();
        auto admin = runtime.require_admin(conn.get(), req, false);
        std::int32_t cat_id = 0;
        std::int64_t tax_rev = 0;

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 2> ip = {
                pg::PgParam::text(name),
                desc.empty() ? pg::PgParam::null(pg::oid::Text) : pg::PgParam::text(desc),
            };
            auto c = db.scalar(
                "INSERT INTO public.category (name, description) VALUES ($1, $2) RETURNING id", ip);
            cat_id = c ? c->as_i32() : 1;
            auto rev_c = db.scalar(
                "UPDATE public.taxonomy_epoch SET revision = revision + 1 WHERE singleton RETURNING revision");
            tax_rev = rev_c ? rev_c->as_i64() : 1;
            (void)req_id;
            (void)admin;
        });

        {
            auto release_conn = std::move(conn);
        }
        (void)runtime.publications.refresh_coalesced(runtime.pool);
        wire::Writer w;
        w.i32(cat_id);
        w.i64(tax_rev);
        w.text(name, wire::limits::AdminCategoryNameBytes);
        w.text(desc, wire::limits::TaxonomyDescriptionBytes);
        auto resp = http::Response::aeds_owned(wire::Aeds::encode(wire::FrameType::AdminCategoryMetadata, w.written()));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Command, true});

    router.add(Method::Post, wire::routes::AdminTagCreate, [&runtime](const http::Request& req) {
        wire::Reader r(wire::Aeds::decode(req.require_aeds_body(4096), wire::FrameType::AdminTagCreateCommand));
        Uuid req_id = r.uuid();
        std::string name = r.text(wire::limits::AdminTagNameBytes);
        std::string desc = r.text(wire::limits::TaxonomyDescriptionBytes);
        r.finish();

        auto conn = runtime.pool.acquire();
        auto admin = runtime.require_admin(conn.get(), req, false);
        std::int32_t tag_id = 0;
        std::int64_t tax_rev = 0;

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 2> ip = {
                pg::PgParam::text(name),
                desc.empty() ? pg::PgParam::null(pg::oid::Text) : pg::PgParam::text(desc),
            };
            auto c = db.scalar("INSERT INTO public.tag (name, description) VALUES ($1, $2) RETURNING id", ip);
            tag_id = c ? c->as_i32() : 1;
            auto rev_c = db.scalar(
                "UPDATE public.taxonomy_epoch SET revision = revision + 1 WHERE singleton RETURNING revision");
            tax_rev = rev_c ? rev_c->as_i64() : 1;
            (void)req_id;
            (void)admin;
        });

        {
            auto release_conn = std::move(conn);
        }
        (void)runtime.publications.refresh_coalesced(runtime.pool);
        wire::Writer w;
        w.i32(tag_id);
        w.i64(tax_rev);
        w.text(name, wire::limits::AdminTagNameBytes);
        w.text(desc, wire::limits::TaxonomyDescriptionBytes);
        auto resp = http::Response::aeds_owned(wire::Aeds::encode(wire::FrameType::AdminTagMetadata, w.written()));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Command, true});

    map_identity_extended_endpoints(router, runtime);
}

} // namespace fsus::server
