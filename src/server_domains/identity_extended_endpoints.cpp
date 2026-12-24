module fsus.server.domains;

import std;
import fsus.types;
import fsus.sys;
import fsus.secure_mem;
import fsus.crypto;
import fsus.pqc;
import fsus.v1_crypto;
import fsus.json;
import fsus.aeds;
import fsus.contracts;
import fsus.pg;
import fsus.http;
import fsus.server.context;

namespace fsus::server {

namespace {

[[nodiscard]] std::array<std::uint8_t, 48> mfa_flow_digest(std::string_view token, std::string_view action = {}) {
    if (action == "regenerate") {
        return crypto::Sha384::hash(std::format("regenerate:{}", token));
    }
    return crypto::Sha384::hash(token);
}

[[nodiscard]] std::optional<std::array<std::uint8_t, 48>> parse_recovery_code_digest(std::string_view input) {
    if (input.size() != 39) return std::nullopt;
    std::string hex32;
    hex32.reserve(32);
    for (std::size_t i = 0; i < 39; ++i) {
        char c = input[i];
        if ((i % 5) == 4) {
            if (c != '-') return std::nullopt;
        } else {
            if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) return std::nullopt;
            hex32.push_back(c);
        }
    }
    auto raw = from_hex(hex32, false);
    if (!raw || raw->size() != 16) return std::nullopt;
    auto dig = crypto::Sha384::hash(*raw);
    sec::secure_zero(*raw);
    return dig;
}

[[nodiscard]] std::vector<std::string> issue_mfa_recovery_codes(pg::PgConnection& db, const Uuid& user_id, std::size_t count) {
    std::vector<std::string> out;
    out.reserve(count);
    std::vector<std::array<pg::PgParam, 2>> params;
    params.reserve(count);
    std::vector<pg::PgPipelineItem> pipe;
    pipe.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        auto raw = crypto::random_bytes(16);
        std::string hex32 = to_lower_hex(raw);
        for (char& ch : hex32) if (ch >= 'a' && ch <= 'f') ch = static_cast<char>(ch - 'a' + 'A');
        std::string fmt;
        fmt.reserve(39);
        for (std::size_t g = 0; g < 8; ++g) {
            if (g > 0) fmt.push_back('-');
            fmt.append(hex32, g * 4, 4);
        }
        auto dig = crypto::Sha384::hash(raw);
        sec::secure_zero(raw);
        params.push_back({pg::PgParam::uuid(user_id), pg::PgParam::bytea(dig)});
        out.push_back(std::move(fmt));
    }
    constexpr std::string_view kSql = "INSERT INTO public.mfa_recovery_code (user_id, digest) VALUES ($1, $2)";
    for (std::size_t i = 0; i < count; ++i) {
        pipe.push_back({kSql, params[i], {}, true});
    }
    if (!pipe.empty()) (void)db.execute_pipeline(pipe);
    return out;
}

[[nodiscard]] bool verify_mfa_factor(
    const ServerRuntimeContext& runtime,
    pg::PgConnection& db,
    const Uuid& user_id,
    const contracts::MfaAttemptInput& attempt) {
    if (attempt.code.empty() == attempt.recovery_code.empty()) return false;
    auto rows = db.query_args("SELECT sealed_seed, algorithm, last_step, CASE WHEN failed_count >= 5 THEN 0 ELSE failed_count END "
        "FROM public.mfa_totp WHERE user_id = $1 AND retry_after <= pg_catalog.clock_timestamp() FOR UPDATE",
        user_id);
    if (rows.empty()) return false;
    auto sealed = rows[0][0].as_bytes();
    std::string alg = rows[0][1].as_str();
    std::int64_t last_step = rows[0][2].as_i64();
    std::int32_t failed_count = rows[0][3].as_i32();

    bool verified = false;
    std::int64_t next_step = last_step;
    if (!attempt.code.empty()) {
        std::string aad = std::format("fsus:mfa-totp:v3:{}", user_id.to_string());
        auto seed = runtime.open_secret_envelope(sealed, aad);
        if (seed) {
            const std::int64_t now_sec = unix_ms_now() / 1000;
            const std::int64_t cur_step = now_sec / 30;
            for (std::int64_t delta : {-1LL, 0LL, 1LL}) {
                std::int64_t cand_step = cur_step + delta;
                if (cand_step <= last_step) continue;
                std::uint32_t expected = (alg == "SHA512")
                    ? crypto::totp_compute_sha512(*seed, cand_step * 30)
                    : crypto::totp_compute(*seed, cand_step * 30);
                if (std::format("{:06}", expected) == attempt.code) {
                    verified = true;
                    next_step = cand_step;
                    break;
                }
            }
            sec::secure_zero(*seed);
        }
    } else if (auto rc_dig = parse_recovery_code_digest(attempt.recovery_code)) {
        verified = (db.execute_args("DELETE FROM public.mfa_recovery_code WHERE user_id = $1 AND digest = $2", user_id, *rc_dig) == 1);
    }

    std::int32_t next_fails = verified ? 0 : (failed_count + 1);
    db.execute_args("UPDATE public.mfa_totp SET last_step = $2, failed_count = $3, "
        "retry_after = CASE WHEN $3 >= 5 THEN pg_catalog.clock_timestamp() + interval '5 minutes' ELSE pg_catalog.clock_timestamp() END "
        "WHERE user_id = $1",
        user_id, next_step, next_fails);
    return verified;
}

[[nodiscard]] v1_crypto::Argon2Params parse_recovery_kdf_params(
    std::string_view kdf_params,
    std::uint32_t fallback_m,
    std::uint32_t fallback_t) noexcept {
    v1_crypto::Argon2Params p{fallback_t, fallback_m, 1, 48};
    if (!kdf_params.starts_with("argon2id:")) return p;
    std::string_view rest = kdf_params.substr(9);
    while (!rest.empty()) {
        auto comma = rest.find(',');
        std::string_view part = (comma == std::string_view::npos) ? rest : rest.substr(0, comma);
        if (part.starts_with("m=")) {
            if (auto v = parse_int<std::uint32_t>(part.substr(2)); v && *v >= 64 && *v <= 1048576) p.memory_kib = *v;
        } else if (part.starts_with("t=")) {
            if (auto v = parse_int<std::uint32_t>(part.substr(2)); v && *v >= 1 && *v <= 32) p.time_cost = *v;
        } else if (part.starts_with("p=")) {
            if (auto v = parse_int<std::uint32_t>(part.substr(2)); v && *v >= 1 && *v <= 8) p.parallelism = *v;
        }
        if (comma == std::string_view::npos) break;
        rest.remove_prefix(comma + 1);
    }
    return p;
}

void attach_refresh_cookie(
    const SiteCapabilities& caps,
    const http::Request& req,
    http::Response& resp,
    std::string_view refresh_tok,
    std::int64_t expires_ms) {
    const bool sec = req.is_https || (caps.public_scheme == "https");
    http::CookieOptions ropts;
    ropts.http_only = true;
    ropts.secure = sec;
    ropts.same_site = "Strict";
    ropts.path = "/api/v2/identity/refresh";
    ropts.expires_unix_ms = expires_ms;
    resp.add_set_cookie(sec ? "__Secure-FsusSiteRefresh" : "fsus-v2-site-refresh", refresh_tok, ropts);
    resp.set_header(wire::headers::SiteRefresh, "persistent");
}

void clear_refresh_cookie(const SiteCapabilities& caps, const http::Request& req, http::Response& resp) {
    const bool sec = req.is_https || (caps.public_scheme == "https");
    http::CookieOptions ropts;
    ropts.http_only = true;
    ropts.secure = sec;
    ropts.same_site = "Strict";
    ropts.path = "/api/v2/identity/refresh";
    ropts.max_age_seconds = 0;
    resp.add_set_cookie(sec ? "__Secure-FsusSiteRefresh" : "fsus-v2-site-refresh", "", ropts);
}

[[nodiscard]] std::string site_passkey_ref(
    std::span<const std::uint8_t, 48> session_digest,
    std::span<const std::uint8_t> credential_id) {
    static constexpr std::string_view kDom = "FsusBlog v3 site passkey management v1";
    std::vector<std::uint8_t> msg;
    msg.reserve(kDom.size() + credential_id.size());
    msg.insert(msg.end(), kDom.begin(), kDom.end());
    msg.insert(msg.end(), credential_id.begin(), credential_id.end());
    return to_lower_hex(crypto::hmac_sha384(session_digest, msg));
}

[[nodiscard]] bool valid_admin_handle(std::string_view h) noexcept {
    if (h.empty() || h.size() > 64) return false;
    if (!(h[0] >= 'a' && h[0] <= 'z')) return false;
    for (char c : h) {
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-')) return false;
    }
    return true;
}

} // namespace

void map_identity_extended_endpoints(http::Router& router, ServerRuntimeContext& runtime) {
    using http::Method;
    using http::RatePolicy;

    // =========================================================================
    // 1. Complete MFA Step-Up, Login Verification, Disable & Recovery Regen (6 routes)
    // =========================================================================
    router.add(Method::Post, wire::routes::PasskeyStepUpBegin, [&runtime](const http::Request& req) {
        if (!runtime.capabilities.passkey_rp_id || !runtime.capabilities.passkey_origin) {
            throw BusinessError(Rejection::NotFound, "Passkey verification is not configured.");
        }
        std::string action = contracts::decode_mfa_single_field_frame(
            req.require_aeds_body(wire::limits::MaxMfaFrameBytes),
            wire::FrameType::MfaChallengeStartRequest, 64);
        if (action != "setup") throw BusinessError(Rejection::Forbidden, "This MFA action is not supported.");

        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto actor = runtime.require_reader(conn.get(), req);
        auto [state_tok, _unused] = crypto::generate_token_43_sha384();
        auto state_dig = mfa_flow_digest(state_tok);
        auto challenge = crypto::random_bytes(32);
        std::vector<std::vector<std::uint8_t>> allowed;

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            auto crows = db.query_args("SELECT credential_id FROM public.passkey_credential WHERE user_id = $1", actor.uuid);
            if (crows.empty()) throw BusinessError(Rejection::Unauthorized, "No Passkey credential available.");
            for (const auto& r : crows.rows) allowed.push_back(r[0].as_bytes());

            std::string opts_str = json::stringify(json::obj(
                "challenge", base64url_encode(challenge),
                "rpId", *runtime.capabilities.passkey_rp_id));

            db.execute_args("DELETE FROM public.mfa_flow WHERE user_id = $1 AND (kind = $2 OR expires_at <= pg_catalog.clock_timestamp())",
                actor.uuid, 1);

            db.execute_args("INSERT INTO public.mfa_flow (digest, user_id, generation, kind, scope, options, expires_at) "
                "VALUES ($1, $2, $3, 1, $4, $5, pg_catalog.clock_timestamp() + interval '5 minutes')",
                state_dig, actor.uuid, actor.generation, actor.token_digest, opts_str);
        });

        auto resp = http::Response::aeds_owned(
            contracts::encode_passkey_login_begin_frame(state_tok, 60000, *runtime.capabilities.passkey_rp_id, challenge, allowed));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Command});

    router.add(Method::Post, wire::routes::PasskeyStepUpComplete, [&runtime](const http::Request& req) {
        if (!runtime.capabilities.passkey_rp_id || !runtime.capabilities.passkey_origin) {
            throw BusinessError(Rejection::NotFound, "Passkey verification is not configured.");
        }
        auto input = contracts::decode_passkey_login_complete_frame(
            req.require_aeds_body(wire::limits::MaxPasskeyFrameBytes), false);
        auto state_dig = mfa_flow_digest(input.state_token);

        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto actor = runtime.require_reader(conn.get(), req);
        auto [proof_tok, _unused] = crypto::generate_token_43_sha384();
        auto proof_dig = mfa_flow_digest(proof_tok);

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            auto frows = db.query_args("DELETE FROM public.mfa_flow "
                "WHERE digest = $1 AND user_id = $2 AND generation = $3 AND kind = 1 AND scope = $4 "
                "  AND expires_at > pg_catalog.clock_timestamp() RETURNING options",
                state_dig, actor.uuid, actor.generation, actor.token_digest);
            if (frows.empty()) throw BusinessError(Rejection::Unauthorized, "Passkey step-up challenge expired.");
            auto opts_val = json::parse(frows[0][0].as_str());
            auto ch_b64 = opts_val ? opts_val->find("challenge") : nullptr;
            auto expected_ch = ch_b64 ? base64url_decode(ch_b64->as_str()) : std::nullopt;
            if (!expected_ch) throw BusinessError(Rejection::Unauthorized, "Corrupt challenge.");

            auto crows = db.query_args("SELECT public_key, sign_count FROM public.passkey_credential WHERE credential_id = $1 AND user_id = $2 FOR UPDATE",
                input.raw_id, actor.uuid);
            if (crows.empty()) throw BusinessError(Rejection::Unauthorized, "Passkey credential mismatch.");
            auto ver = crypto::verify_webauthn_assertion(
                *runtime.capabilities.passkey_rp_id, *runtime.capabilities.passkey_origin, *expected_ch,
                crows[0][0].as_bytes(), static_cast<std::uint32_t>(crows[0][1].as_i64()),
                input.authenticator_data, input.client_data_json, input.signature, true);
            if (!ver) throw BusinessError(Rejection::Unauthorized, "Passkey step-up assertion failed.");
            (void)runtime.verify_bound_device_pq_signature(db, actor.uuid, req, input.state_token);

            db.execute_args("UPDATE public.passkey_credential SET sign_count = $1, backed_up = $2, last_used_at = pg_catalog.clock_timestamp() WHERE credential_id = $3",
                static_cast<std::int64_t>(ver->sign_count), ver->backup_state, input.raw_id);

            db.execute_args("DELETE FROM public.mfa_flow WHERE user_id = $1 AND kind = $2", actor.uuid, 2);
            db.execute_args("INSERT INTO public.mfa_flow (digest, user_id, generation, kind, scope, options, expires_at) "
                "VALUES ($1, $2, $3, 2, $4, '', pg_catalog.clock_timestamp() + interval '5 minutes')",
                proof_dig, actor.uuid, actor.generation, actor.token_digest);
        });

        auto resp = http::Response::aeds_owned(contracts::encode_mfa_challenge_result_frame(true, "setup", proof_tok));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Command});

    router.add(Method::Post, wire::routes::MfaChallengeStart, [&runtime](const http::Request& req) {
        if (!runtime.capabilities.totp_key && (!runtime.master_keyring || !runtime.master_keyring->has_primary_kek())) {
            throw BusinessError(Rejection::NotFound, "TOTP MFA is not configured.");
        }
        std::string action = contracts::decode_mfa_single_field_frame(
            req.require_aeds_body(wire::limits::MaxMfaFrameBytes),
            wire::FrameType::MfaChallengeStartRequest, 64);
        if (action != "disable" && action != "regenerate") {
            throw BusinessError(Rejection::Forbidden, "This MFA action is not supported.");
        }
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto actor = runtime.require_reader(conn.get(), req);
        auto [tok, _unused] = crypto::generate_token_43_sha384();
        std::string opt_scope = (action == "disable") ? "" : action;
        auto dig = mfa_flow_digest(tok, opt_scope);

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            auto en = db.scalar_args("SELECT EXISTS (SELECT 1 FROM public.mfa_totp WHERE user_id = $1)", actor.uuid);
            if (!en || !en->as_bool()) throw BusinessError(Rejection::Unauthorized, "MFA is not enabled.");
            db.execute_args("DELETE FROM public.mfa_flow WHERE user_id = $1 AND (kind = $2 OR expires_at <= pg_catalog.clock_timestamp())",
                actor.uuid, 4);
            db.execute_args("INSERT INTO public.mfa_flow (digest, user_id, generation, kind, scope, options, expires_at) "
                "VALUES ($1, $2, $3, 4, $4, $5, pg_catalog.clock_timestamp() + interval '5 minutes')",
                dig, actor.uuid, actor.generation, actor.token_digest, opt_scope);
        });

        auto resp = http::Response::aeds_owned(contracts::encode_mfa_challenge_result_frame(false, action, tok));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Command});

    router.add(Method::Post, wire::routes::MfaChallengeVerify, [&runtime](const http::Request& req) {
        if (!runtime.capabilities.totp_key && (!runtime.master_keyring || !runtime.master_keyring->has_primary_kek())) {
            throw BusinessError(Rejection::NotFound, "TOTP MFA is not configured.");
        }
        auto attempt = contracts::decode_mfa_challenge_verify_frame(
            req.require_aeds_body(wire::limits::MaxMfaFrameBytes));
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);

        if (attempt.action == "disable" || attempt.action == "regenerate") {
            auto actor = runtime.require_reader(conn.get(), req);
            std::string opt_scope = (attempt.action == "disable") ? "" : attempt.action;
            auto ch_dig = mfa_flow_digest(attempt.token, opt_scope);
            auto [proof_tok, _u] = crypto::generate_token_43_sha384();
            auto proof_dig = mfa_flow_digest(proof_tok, opt_scope);
            bool ok = false;

            runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
                std::array<pg::PgParam, 5> fp = {
                    pg::PgParam::bytea(ch_dig),
                    pg::PgParam::uuid(actor.uuid),
                    pg::PgParam::i64(actor.generation),
                    pg::PgParam::bytea(actor.token_digest),
                    pg::PgParam::text(opt_scope),
                };
                auto frows = db.query(
                    "SELECT 1 FROM public.mfa_flow "
                    "WHERE digest = $1 AND user_id = $2 AND generation = $3 AND kind = 4 AND scope = $4 "
                    "  AND options = $5 AND expires_at > pg_catalog.clock_timestamp() FOR UPDATE",
                    fp);
                if (frows.empty()) throw BusinessError(Rejection::Unauthorized, "MFA challenge expired or invalid.");
                if (!verify_mfa_factor(runtime, db, actor.uuid, attempt)) return;
                db.execute(
                    "DELETE FROM public.mfa_flow "
                    "WHERE digest = $1 AND user_id = $2 AND generation = $3 AND kind = 4 AND scope = $4 AND options = $5",
                    fp);
                db.execute_args("DELETE FROM public.mfa_flow WHERE user_id = $1 AND kind = $2", actor.uuid, 5);
                db.execute_args("INSERT INTO public.mfa_flow (digest, user_id, generation, kind, scope, options, expires_at) "
                    "VALUES ($1, $2, $3, 5, $4, $5, pg_catalog.clock_timestamp() + interval '5 minutes')",
                    proof_dig, actor.uuid, actor.generation, actor.token_digest, opt_scope);
                ok = true;
            });
            if (!ok) throw BusinessError(Rejection::Unauthorized, "MFA verification failed or expired.");
            auto resp = http::Response::aeds_owned(
                contracts::encode_mfa_challenge_result_frame(true, attempt.action, proof_tok));
            resp.set_no_store();
            return resp;
        }

        if (attempt.action != "login") {
            throw BusinessError(Rejection::Forbidden, "This MFA action is not supported.");
        }

        auto bind_cookie = req.cookie("fsus-v2-mfa-login");
        if (!bind_cookie || bind_cookie->empty()) {
            throw BusinessError(Rejection::Unauthorized, "MFA login browser binding is required.");
        }
        auto tok_dig = crypto::Sha384::hash(attempt.token);
        auto bind_dig = crypto::Sha384::hash(*bind_cookie);

        std::int32_t account_id = 0;
        std::string sess_tok;
        std::optional<std::string> refresh_tok;
        std::int64_t access_exp_ms = unix_ms_now() + 8LL * 3600 * 1000;
        std::int64_t refresh_exp_ms = 0;
        bool ok = false;

        std::optional<std::array<std::uint8_t, 48>> active_admin_sdig;
        bool flow_found = false;
        Uuid uid{};
        std::int64_t ugen = 0;
        std::vector<std::uint8_t> scope;
        std::string opts;
        bool is_admin_acct = false;
        bool totp_found = false;
        std::vector<std::uint8_t> sealed_seed;
        std::string totp_alg;
        std::int64_t last_step = 0;
        std::int32_t failed_count = 0;

        const std::array<pg::PgParam, 1> fp = {pg::PgParam::bytea_view(tok_dig)};
        const std::array<pg::PgPipelineItem, 2> pre_pipe = {{
            {
                "SELECT u.id, u.generation, ps.account_id, f.scope, f.options, u.role "
                "FROM public.blog_user u "
                "JOIN public.passkey_subject ps ON ps.user_id = u.id "
                "JOIN public.mfa_flow f ON f.user_id = u.id AND f.generation = u.generation "
                "WHERE u.enabled AND f.digest = $1 AND f.kind = 3 AND f.expires_at > pg_catalog.clock_timestamp() "
                "FOR UPDATE OF u, f",
                fp,
                [&](const pg::PgRowView& rv) {
                    if (rv.size() < 6) return;
                    flow_found = true;
                    uid = rv.as_uuid(0);
                    ugen = rv.as_i64(1);
                    account_id = rv.as_i32(2);
                    scope = rv.as_bytes(3);
                    opts = rv.as_str(4);
                    is_admin_acct = (rv.as_str(5) == "admin");
                },
                false,
            },
            {
                "SELECT t.sealed_seed, t.algorithm, t.last_step, "
                "       CASE WHEN t.failed_count >= 5 THEN 0 ELSE t.failed_count END "
                "FROM public.mfa_totp t "
                "JOIN public.mfa_flow f ON f.user_id = t.user_id "
                "WHERE f.digest = $1 AND f.kind = 3 AND f.expires_at > pg_catalog.clock_timestamp() "
                "  AND t.retry_after <= pg_catalog.clock_timestamp() "
                "FOR UPDATE OF t",
                fp,
                [&](const pg::PgRowView& rv) {
                    if (rv.size() < 4) return;
                    totp_found = true;
                    sealed_seed = rv.as_bytes(0);
                    totp_alg = rv.as_str(1);
                    last_step = rv.as_i64(2);
                    failed_count = rv.as_i32(3);
                },
                false,
            },
        }};

        // Collapse 9-10 sequential PG RTTs into 2 RTTs (prelude lock+fetch, then fused TOTP update + session create + COMMIT).
        runtime.lease.run_protected_tx_with_prelude_on(conn.get(), pre_pipe, [&](pg::PgConnection& db, pg::PgTransaction& tx) {
            if (!flow_found) throw BusinessError(Rejection::Unauthorized, "MFA login challenge expired or invalid.");
            if (scope.size() <= 48 || !crypto::fixed_time_equals(std::span<const std::uint8_t>(scope.data(), 48), bind_dig)) {
                throw BusinessError(Rejection::Unauthorized, "MFA login binding mismatch.");
            }
            bool persistent = false;
            std::optional<Uuid> bound_dev_id;
            if (!opts.empty() && opts.front() == '{') {
                if (auto pj = json::parse(opts); pj && pj->is_object()) {
                    persistent = pj->bool_or("persistent", false) && runtime.capabilities.site_persistent_refresh;
                    if (auto dpq = pj->str_or("devicePqId"); !dpq.empty()) {
                        bound_dev_id = Uuid::parse(dpq);
                    }
                }
            } else {
                persistent = (opts == "persistent") && runtime.capabilities.site_persistent_refresh;
                if (opts != "" && !persistent) throw BusinessError(Rejection::Unauthorized, "Invalid MFA login mode.");
            }
            if (attempt.code.empty() == attempt.recovery_code.empty() || !totp_found) return;

            bool verified = false;
            std::int64_t next_step = last_step;
            if (!attempt.code.empty()) {
                const std::string aad = std::format("fsus:mfa-totp:v3:{}", uid.to_string());
                auto seed = runtime.open_secret_envelope(sealed_seed, aad);
                if (seed) {
                    const std::int64_t cur_step = (unix_ms_now() / 1000) / 30;
                    for (std::int64_t delta : {-1LL, 0LL, 1LL}) {
                        const std::int64_t cand_step = cur_step + delta;
                        if (cand_step <= last_step) continue;
                        const std::uint32_t expected = (totp_alg == "SHA512")
                            ? crypto::totp_compute_sha512(*seed, cand_step * 30)
                            : crypto::totp_compute(*seed, cand_step * 30);
                        if (std::format("{:06}", expected) == attempt.code) {
                            verified = true;
                            next_step = cand_step;
                            break;
                        }
                    }
                    sec::secure_zero(*seed);
                }
            } else if (auto rc_dig = parse_recovery_code_digest(attempt.recovery_code)) {
                verified = (db.execute_args("DELETE FROM public.mfa_recovery_code WHERE user_id = $1 AND digest = $2", uid, *rc_dig) == 1);
            }

            if (!verified) {
                const std::int32_t next_fails = failed_count + 1;
                const std::array<pg::PgParam, 3> fail_p = {
                    pg::PgParam::uuid(uid),
                    pg::PgParam::i64(next_step),
                    pg::PgParam::i32(next_fails),
                };
                const std::array<pg::PgPipelineItem, 1> fail_pipe = {{
                    {
                        "UPDATE public.mfa_totp SET last_step = $2, failed_count = $3, "
                        "retry_after = CASE WHEN $3 >= 5 THEN pg_catalog.clock_timestamp() + interval '5 minutes' ELSE pg_catalog.clock_timestamp() END "
                        "WHERE user_id = $1",
                        fail_p, {}, true,
                    },
                }};
                runtime.lease.require_current();
                tx.commit_fused_discard(fail_pipe);
                return;
            }

            const std::span<const std::uint8_t> cred_id(scope.data() + 48, scope.size() - 48);
            auto [stok, sdig] = crypto::generate_token_hex_sha384();
            sess_tok = std::move(stok);

            const std::array<pg::PgParam, 2> totp_ok_p = {
                pg::PgParam::uuid(uid),
                pg::PgParam::i64(next_step),
            };
            const std::array<pg::PgParam, 5> sess_p = {
                pg::PgParam::bytea_view(sdig),
                pg::PgParam::uuid(uid),
                pg::PgParam::i64(ugen),
                pg::PgParam::bytea_view(cred_id),
                bound_dev_id ? pg::PgParam::uuid(*bound_dev_id) : pg::PgParam::null(pg::oid::Uuid),
            };
            std::array<pg::PgPipelineItem, 4> fin_pipe{};
            std::size_t nfin = 0;
            fin_pipe[nfin++] = {
                "UPDATE public.mfa_totp SET last_step = $2, failed_count = 0, retry_after = pg_catalog.clock_timestamp() WHERE user_id = $1",
                totp_ok_p, {}, true,
            };
            fin_pipe[nfin++] = {
                "DELETE FROM public.mfa_flow WHERE digest = $1 AND kind = 3",
                fp, {}, true,
            };
            fin_pipe[nfin++] = {
                is_admin_acct
                    ? "WITH ts AS ("
                      "  SELECT date_trunc('milliseconds', pg_catalog.clock_timestamp()) AS started_at,"
                      "         date_trunc('milliseconds', pg_catalog.clock_timestamp() + interval '8 hours') AS expires_at"
                      "), si AS ("
                      "  INSERT INTO public.admin_sign_in (principal_id, started_at, expires_at)"
                      "  SELECT $2, ts.started_at, ts.expires_at FROM ts RETURNING id, expires_at"
                      ") "
                      "INSERT INTO public.user_session (digest, user_id, generation, expires_at, passkey_credential_id, device_pq_id, totp_verified_at, sign_in_id) "
                      "SELECT $1, $2, $3, si.expires_at, $4, $5, pg_catalog.clock_timestamp(), si.id FROM si RETURNING expires_at"
                    : "INSERT INTO public.user_session (digest, user_id, generation, expires_at, passkey_credential_id, device_pq_id, totp_verified_at, sign_in_id) "
                      "VALUES ($1, $2, $3, date_trunc('milliseconds', pg_catalog.clock_timestamp() + interval '8 hours'), $4, $5, pg_catalog.clock_timestamp(), NULL) "
                      "RETURNING expires_at",
                sess_p,
                [&](const pg::PgRowView& rv) {
                    if (rv.size() > 0 && !rv.is_null(0)) access_exp_ms = rv.as_unix_ms(0);
                },
                true,
            };
            std::array<std::uint8_t, 48> rdig{};
            Uuid fam{};
            std::array<pg::PgParam, 3> ref_p{};
            if (persistent) {
                auto [rtok, rdig_val] = crypto::generate_token_hex_sha384();
                refresh_tok = std::move(rtok);
                rdig = rdig_val;
                fam = crypto::make_uuid_v4();
                refresh_exp_ms = unix_ms_now() + 30LL * 24 * 3600 * 1000;
                ref_p = {pg::PgParam::uuid(fam), pg::PgParam::bytea_view(sdig), pg::PgParam::bytea_view(rdig)};
                fin_pipe[nfin++] = {
                    "INSERT INTO public.site_session_refresh "
                    "(family_id, access_digest, refresh_digest, generation, idle_expires_at, absolute_expires_at, rotated_at) "
                    "VALUES ($1, $2, $3, 0, statement_timestamp() + interval '720 hours', "
                    "        statement_timestamp() + interval '2160 hours', statement_timestamp()) RETURNING idle_expires_at",
                    ref_p,
                    [&](const pg::PgRowView& rv) {
                        if (rv.size() > 0 && !rv.is_null(0)) refresh_exp_ms = rv.as_unix_ms(0);
                    },
                    true,
                };
            }
            runtime.lease.require_current();
            tx.commit_fused_discard(std::span<const pg::PgPipelineItem>(fin_pipe.data(), nfin));
            if (is_admin_acct) active_admin_sdig = sdig;
            ok = true;
        });
        if (active_admin_sdig && runtime.admin_session_digests) {
            runtime.admin_session_digests->mark_active(*active_admin_sdig);
        }
        if (!ok) throw BusinessError(Rejection::Unauthorized, "MFA verification failed or expired.");

        auto resp = http::Response::aeds_owned(
            contracts::encode_mfa_challenge_result_frame(true, "login", std::nullopt, account_id));
        resp.set_no_store();
        http::CookieOptions del_mfa;
        del_mfa.http_only = true;
        del_mfa.secure = req.is_https || (runtime.capabilities.public_scheme == "https");
        del_mfa.same_site = "Strict";
        del_mfa.path = wire::routes::MfaChallengeVerify;
        del_mfa.max_age_seconds = 0;
        resp.add_set_cookie("fsus-v2-mfa-login", "", del_mfa);
        attach_session_cookie(runtime.capabilities, req, resp, sess_tok, refresh_tok ? refresh_exp_ms : access_exp_ms);
        if (refresh_tok) attach_refresh_cookie(runtime.capabilities, req, resp, *refresh_tok, refresh_exp_ms);
        return resp;
    }, {RatePolicy::Command});

    router.add(Method::Post, wire::routes::MfaDisable, [&runtime](const http::Request& req) {
        if (!runtime.capabilities.totp_key && (!runtime.master_keyring || !runtime.master_keyring->has_primary_kek())) {
            throw BusinessError(Rejection::NotFound, "TOTP MFA is not configured.");
        }
        auto proof_hdr = req.header(wire::headers::MfaProof);
        if (!proof_hdr || proof_hdr->empty()) {
            return http::Response::aeds_error(428, "ANONYMOUS_MFA_STEP_UP_REQUIRED", {}, req.trace_id);
        }
        auto proof_dig = mfa_flow_digest(*proof_hdr);
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto actor = runtime.require_reader(conn.get(), req);
        std::string next_tok;
        std::int64_t next_exp_ms = actor.expires_at_ms;
        bool ok = false;

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            if (db.execute_args("DELETE FROM public.mfa_flow WHERE digest = $1 AND user_id = $2 AND generation = $3 "
                           "AND kind = 5 AND scope = $4 AND options = '' AND expires_at > pg_catalog.clock_timestamp()",
                proof_dig, actor.uuid, actor.generation, actor.token_digest) == 0) {
                return;
            }
            std::array<pg::PgParam, 1> up = {pg::PgParam::uuid(actor.uuid)};
            db.execute("DELETE FROM public.mfa_recovery_code WHERE user_id = $1", up);
            db.execute("DELETE FROM public.mfa_totp WHERE user_id = $1", up);
            db.execute("UPDATE public.blog_user SET generation = generation + 1, generation_changed_at = pg_catalog.clock_timestamp() WHERE id = $1", up);

            auto [ntok, ndig] = crypto::generate_token_hex_sha384();
            next_tok = std::move(ntok);
            auto exp_c = db.scalar_args("INSERT INTO public.user_session (digest, user_id, generation, expires_at, passkey_credential_id, device_pq_id, totp_verified_at, sign_in_id) "
                "SELECT $1, s.user_id, u.generation, s.expires_at, s.passkey_credential_id, s.device_pq_id, NULL, s.sign_in_id "
                "FROM public.user_session s JOIN public.blog_user u ON u.id = s.user_id "
                "WHERE s.digest = $2 AND s.expires_at > pg_catalog.clock_timestamp() RETURNING expires_at",
                ndig, actor.token_digest);
            if (exp_c) next_exp_ms = exp_c->as_unix_ms();
            db.execute_args(
                "WITH retired AS (DELETE FROM public.user_session WHERE user_id = $1 AND digest <> $2 RETURNING user_id, sign_in_id) "
                "UPDATE public.admin_sign_in si "
                "SET ended_at = LEAST(si.expires_at, GREATEST(si.started_at, date_trunc('milliseconds', pg_catalog.clock_timestamp()))) "
                "FROM retired WHERE retired.sign_in_id IS NOT NULL "
                "  AND si.principal_id = retired.user_id AND si.id = retired.sign_in_id AND si.ended_at IS NULL",
                actor.uuid, ndig);
            db.execute("DELETE FROM public.mfa_flow WHERE user_id = $1", up);
            ok = true;
        });
        if (!ok) return http::Response::aeds_error(428, "ANONYMOUS_MFA_STEP_UP_REQUIRED", {}, req.trace_id);
        if (runtime.session_cache) runtime.session_cache->invalidate_actor(actor.uuid, false);

        auto resp = http::Response::aeds_empty_success();
        resp.set_no_store();
        if (!next_tok.empty()) attach_session_cookie(runtime.capabilities, req, resp, next_tok, next_exp_ms);
        return resp;
    }, {RatePolicy::Command});

    router.add(Method::Post, wire::routes::MfaRecoveryRegenerate, [&runtime](const http::Request& req) {
        if (!runtime.capabilities.totp_key && (!runtime.master_keyring || !runtime.master_keyring->has_primary_kek())) {
            throw BusinessError(Rejection::NotFound, "TOTP MFA is not configured.");
        }
        if (!req.body.empty()) throw BusinessError(Rejection::Invalid, "This operation does not accept a body.");
        auto proof_hdr = req.header(wire::headers::MfaProof);
        if (!proof_hdr || proof_hdr->empty()) {
            return http::Response::aeds_error(428, "ANONYMOUS_MFA_STEP_UP_REQUIRED", {}, req.trace_id);
        }
        auto proof_dig = mfa_flow_digest(*proof_hdr, "regenerate");
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto actor = runtime.require_reader(conn.get(), req);
        std::vector<std::string> codes;
        bool proof_ok = false;

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            if (db.execute_args("DELETE FROM public.mfa_flow WHERE digest = $1 AND user_id = $2 AND generation = $3 "
                           "AND kind = 5 AND scope = $4 AND options = 'regenerate' AND expires_at > pg_catalog.clock_timestamp()",
                proof_dig, actor.uuid, actor.generation, actor.token_digest) == 0) {
                return;
            }
            proof_ok = true;
            std::array<pg::PgParam, 1> up = {pg::PgParam::uuid(actor.uuid)};
            auto en = db.scalar("SELECT EXISTS (SELECT 1 FROM public.mfa_totp WHERE user_id = $1)", up);
            if (!en || !en->as_bool()) throw BusinessError(Rejection::Invalid, "Authenticator verification is not enabled.");
            db.execute("DELETE FROM public.mfa_recovery_code WHERE user_id = $1", up);
            codes = issue_mfa_recovery_codes(db, actor.uuid, wire::limits::MfaRegeneratedCodeCount);
        });
        if (!proof_ok) return http::Response::aeds_error(428, "ANONYMOUS_MFA_STEP_UP_REQUIRED", {}, req.trace_id);
        auto resp = http::Response::aeds_owned(contracts::encode_mfa_setup_verified_frame(codes));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Command});

    // =========================================================================
    // 2. Site Persistent Refresh Token Family (3 routes)
    // =========================================================================
    if (runtime.capabilities.site_persistent_refresh) {
        router.add(Method::Get, wire::routes::SiteRefreshStatus, [&runtime](const http::Request& req) {
            auto rtok = req.cookie(runtime.capabilities.site_refresh_cookie_name(req.is_https));
            auto rdig = rtok ? crypto::hash_session_token_384(*rtok) : std::nullopt;
            if (!rdig) return http::Response::aeds_error(401, "REFRESH_EXPIRED_OR_UNKNOWN", {}, req.trace_id);
            auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
            auto ok = conn.get().scalar_args("SELECT EXISTS (SELECT 1 FROM public.site_session_refresh f "
                "JOIN public.user_session s ON s.digest = f.access_digest "
                "JOIN public.blog_user u ON u.id = s.user_id "
                "WHERE f.refresh_digest = $1 AND f.idle_expires_at > pg_catalog.clock_timestamp() "
                "  AND u.enabled AND s.generation = u.generation)",
                *rdig);
            if (!ok || !ok->as_bool()) {
                return http::Response::aeds_error(401, "REFRESH_EXPIRED_OR_UNKNOWN", {}, req.trace_id);
            }
            return aeds_empty_no_store();
        }, {RatePolicy::Query});

        router.add(Method::Post, wire::routes::SiteRefreshRotate, [&runtime](const http::Request& req) {
            if (!req.body.empty()) throw BusinessError(Rejection::Invalid, "This action does not accept a request body.");
            auto rtok = req.cookie(runtime.capabilities.site_refresh_cookie_name(req.is_https));
            auto rdig = rtok ? crypto::hash_session_token_384(*rtok) : std::nullopt;
            if (!rdig) return http::Response::aeds_error(401, "REFRESH_EXPIRED_OR_UNKNOWN", {}, req.trace_id);
            auto atok = req.cookie(runtime.capabilities.session_cookie_name());
            auto adig = atok ? reuse_session_token_digest_384(*atok) : std::nullopt;

            enum class RStatus { Rotated, Contention, Rejected, Compromised };
            RStatus status = RStatus::Rejected;
            std::string next_access, next_refresh;
            std::int64_t next_access_exp = 0, next_idle_exp = 0;
            std::optional<std::array<std::uint8_t, 48>> old_access_to_evict;

            auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
            bool found_family = false;
            Uuid fam_id{};
            Uuid uid{};
            const std::array<pg::PgParam, 1> p_find = {pg::PgParam::bytea_view(*rdig)};
            const std::array<pg::PgPipelineItem, 1> find_prelude = {{
                {
                    "SELECT f.family_id, s.user_id FROM public.site_session_refresh f "
                    "JOIN public.user_session s ON s.digest = f.access_digest "
                    "WHERE f.family_id = COALESCE("
                    "  (SELECT family_id FROM public.site_session_refresh WHERE refresh_digest = $1),"
                    "  (SELECT family_id FROM public.site_session_refresh_tombstone WHERE refresh_digest = $1 AND expires_at > pg_catalog.clock_timestamp()))",
                    p_find,
                    [&](const pg::PgRowView& r) {
                        if (r.size() >= 2 && !found_family) {
                            found_family = true;
                            fam_id = r.as_uuid(0);
                            uid = r.as_uuid(1);
                        }
                    },
                    false,
                },
            }};
            // Collapse 6 PG RTTs into 3 RTTs (prelude family lookup -> lock pipe -> fused rotation + COMMIT)
            // and skip all 11 admin step-up DELETEs for reader sessions (sign_in_id IS NULL).
            runtime.lease.run_protected_tx_with_prelude_on(conn.get(), find_prelude, [&](pg::PgConnection& db, pg::PgTransaction& tx) {
                if (!found_family) return;

                // Lock blog_user strictly before user_session & site_session_refresh in 1 pipelined RTT.
                bool user_enabled = false;
                bool frow_found = false;
                bool frow_valid = false;
                bool has_admin_sign_in = false;
                std::vector<std::uint8_t> cur_access;
                std::vector<std::uint8_t> cur_refresh;
                std::vector<std::uint8_t> prev_access;
                std::int64_t fam_gen = 0;
                bool recent = false;
                std::int64_t acct_gen = 0;
                {
                    const std::array<pg::PgParam, 1> p_u = {pg::PgParam::uuid(uid)};
                    const std::array<pg::PgParam, 2> p_f = {pg::PgParam::uuid(fam_id), pg::PgParam::uuid(uid)};
                    const std::array<pg::PgPipelineItem, 2> lock_pipe = {{
                        {
                            "SELECT 1 FROM public.blog_user WHERE id = $1 AND enabled FOR UPDATE",
                            p_u, [&](const pg::PgRowView&) { user_enabled = true; }
                        },
                        {
                            "SELECT f.access_digest, f.refresh_digest, f.previous_access_digest, f.generation, "
                            "       (f.idle_expires_at > pg_catalog.clock_timestamp() AND f.absolute_expires_at > pg_catalog.clock_timestamp() AND s.generation = u.generation), "
                            "       (f.rotated_at >= pg_catalog.clock_timestamp() - interval '5 seconds'), s.generation, (s.sign_in_id IS NOT NULL) "
                            "FROM public.site_session_refresh f "
                            "JOIN public.user_session s ON s.digest = f.access_digest "
                            "JOIN public.blog_user u ON u.id = s.user_id "
                            "WHERE f.family_id = $1 AND s.user_id = $2 FOR UPDATE OF s, f",
                            p_f,
                            [&](const pg::PgRowView& r) {
                                frow_found = true;
                                frow_valid = r.as_bool(4);
                                cur_access = r.as_bytes(0);
                                cur_refresh = r.as_bytes(1);
                                prev_access = r.is_null(2) ? std::vector<std::uint8_t>{} : r.as_bytes(2);
                                fam_gen = r.as_i64(3);
                                recent = r.as_bool(5);
                                acct_gen = r.as_i64(6);
                                has_admin_sign_in = !r.is_null(7) && r.as_bool(7);
                            }
                        },
                    }};
                    db.execute_pipeline_discard(lock_pipe);
                }
                if (!user_enabled || !frow_found || !frow_valid) return;

                bool is_cur = crypto::fixed_time_equals(cur_refresh, *rdig);
                bool matches_cur_acc = adig.has_value() && crypto::fixed_time_equals(cur_access, *adig);
                bool matches_prev_acc = adig.has_value() && !prev_access.empty() && crypto::fixed_time_equals(prev_access, *adig);

                if (is_cur && (!adig.has_value() || matches_cur_acc)) {
                    auto [na, na_dig] = crypto::generate_token_hex_sha384();
                    auto [nr, nr_dig] = crypto::generate_token_hex_sha384();

                    // Single commit RTT: atomic CTE (refresh rotation + gated tombstone) -> optional 11 admin step-up deletes
                    // (admin sessions only) -> separate user_session rotation (+ admin_sign_in extension CTE so ON UPDATE CASCADE
                    // runs cleanly) -> bounded tombstone prune -> fused COMMIT!
                    bool got_idle = false;
                    bool got_acc = false;
                    {
                        const std::array<pg::PgParam, 5> p_ref = {
                            pg::PgParam::uuid(fam_id), pg::PgParam::bytea_view(nr_dig),
                            pg::PgParam::bytea_view(cur_access), pg::PgParam::bytea_view(cur_refresh),
                            pg::PgParam::i64(fam_gen)};
                        const std::array<pg::PgParam, 1> p_sd = {pg::PgParam::bytea_view(cur_access)};
                        const std::array<pg::PgParam, 6> p_acc = {
                            pg::PgParam::bytea_view(cur_access), pg::PgParam::bytea_view(na_dig),
                            pg::PgParam::i64(acct_gen), pg::PgParam::uuid(fam_id),
                            pg::PgParam::bytea_view(nr_dig), pg::PgParam::i64(fam_gen + 1)};
                        std::array<pg::PgPipelineItem, 14> fin_pipe{};
                        std::size_t nfin = 0;
                        fin_pipe[nfin++] = {
                            "WITH rot AS ("
                            "  UPDATE public.site_session_refresh SET refresh_digest = $2, previous_access_digest = $3, "
                            "  generation = generation + 1, idle_expires_at = LEAST(absolute_expires_at, statement_timestamp() + interval '720 hours'), "
                            "  rotated_at = statement_timestamp() "
                            "  WHERE family_id = $1 AND refresh_digest = $4 AND generation = $5 AND idle_expires_at > pg_catalog.clock_timestamp() "
                            "  RETURNING idle_expires_at"
                            "), tomb AS ("
                            "  INSERT INTO public.site_session_refresh_tombstone (refresh_digest, family_id, generation, used_at, expires_at) "
                            "  SELECT $4, $1, $5, statement_timestamp(), statement_timestamp() + interval '720 hours' FROM rot"
                            ") SELECT idle_expires_at FROM rot",
                            p_ref,
                            [&](const pg::PgRowView& r) { got_idle = true; next_idle_exp = r.as_unix_ms(0); },
                            false,
                        };
                        if (has_admin_sign_in) {
                            static constexpr std::array<std::string_view, 11> kAdminStepUpDeletes = {
                                "DELETE FROM public.admin_step_up WHERE session_digest = $1",
                                "DELETE FROM public.admin_site_page_step_up WHERE session_digest = $1",
                                "DELETE FROM public.admin_article_rollback_step_up WHERE session_digest = $1",
                                "DELETE FROM public.admin_appearance_step_up WHERE session_digest = $1",
                                "DELETE FROM public.comment_appeal_admin_step_up WHERE session_digest = $1",
                                "DELETE FROM public.admin_comment_batch_step_up WHERE session_digest = $1",
                                "DELETE FROM public.admin_root_comment_pow_step_up WHERE session_digest = $1",
                                "DELETE FROM public.admin_article_trash_step_up WHERE session_digest = $1",
                                "DELETE FROM public.admin_reader_governance_step_up WHERE session_digest = $1",
                                "DELETE FROM public.admin_site_config_step_up WHERE session_digest = $1",
                                "DELETE FROM public.admin_handle_step_up WHERE session_digest = $1",
                            };
                            for (const auto sql : kAdminStepUpDeletes) {
                                fin_pipe[nfin++] = {sql, p_sd, {}, true};
                            }
                        }
                        fin_pipe[nfin++] = {
                            "WITH ref AS ("
                            "  SELECT idle_expires_at FROM public.site_session_refresh "
                            "  WHERE family_id = $4 AND refresh_digest = $5 AND generation = $6"
                            "), upd_sess AS ("
                            "  UPDATE public.user_session SET digest = $2, "
                            "         expires_at = LEAST((SELECT idle_expires_at FROM ref), statement_timestamp() + interval '8 hours') "
                            "  WHERE digest = $1 AND generation = $3 AND EXISTS (SELECT 1 FROM ref) RETURNING user_id, expires_at, sign_in_id"
                            "), upd_admin AS ("
                            "  UPDATE public.admin_sign_in a SET expires_at = GREATEST(a.expires_at, s.expires_at) "
                            "  FROM upd_sess s "
                            "  WHERE s.sign_in_id IS NOT NULL AND a.principal_id = s.user_id AND a.id = s.sign_in_id AND a.ended_at IS NULL"
                            ") SELECT expires_at FROM upd_sess",
                            p_acc,
                            [&](const pg::PgRowView& r) { got_acc = true; next_access_exp = r.as_unix_ms(0); },
                            false,
                        };
                        fin_pipe[nfin++] = {
                            "WITH expired AS ("
                            "  SELECT refresh_digest FROM public.site_session_refresh_tombstone "
                            "  WHERE expires_at <= pg_catalog.clock_timestamp() ORDER BY expires_at LIMIT 32 FOR UPDATE SKIP LOCKED"
                            ") DELETE FROM public.site_session_refresh_tombstone t USING expired WHERE t.refresh_digest = expired.refresh_digest",
                            {}, {}, true,
                        };
                        runtime.lease.require_current();
                        tx.commit_fused_discard(std::span<const pg::PgPipelineItem>(fin_pipe.data(), nfin));
                    }
                    if (!got_idle || !got_acc) throw BusinessError(Rejection::Unauthorized, "The site session is no longer available.");

                    next_access = std::move(na);
                    next_refresh = std::move(nr);
                    if (cur_access.size() == 48) {
                        std::array<std::uint8_t, 48> ev{};
                        std::memcpy(ev.data(), cur_access.data(), 48);
                        old_access_to_evict = ev;
                    }
                    status = RStatus::Rotated;
                    return;
                }
                if (is_cur && recent && matches_prev_acc) {
                    status = RStatus::Contention;
                    return;
                }
                if (is_cur) {
                    status = RStatus::Rejected;
                    return;
                }
                auto trows = db.query_args("SELECT generation, (used_at >= pg_catalog.clock_timestamp() - interval '5 seconds') "
                    "FROM public.site_session_refresh_tombstone "
                    "WHERE refresh_digest = $1 AND family_id = $2 AND expires_at > pg_catalog.clock_timestamp()",
                    *rdig, fam_id);
                if (trows.empty()) return;
                bool context_ok = !adig.has_value() || matches_cur_acc || matches_prev_acc;
                if (context_ok && recent && trows[0][1].as_bool() && trows[0][0].as_i64() == fam_gen - 1) {
                    status = RStatus::Contention;
                    return;
                }
                // Replay outside contention window -> compromise detected -> revoke entire family in 1 commit RTT!
                const std::array<pg::PgParam, 1> p_rev = {pg::PgParam::bytea_view(cur_access)};
                const std::array<pg::PgPipelineItem, 1> rev_pipe = {{
                    {
                        "WITH retired AS (DELETE FROM public.user_session WHERE digest = $1 RETURNING user_id, sign_in_id) "
                        "UPDATE public.admin_sign_in si "
                        "SET ended_at = LEAST(si.expires_at, GREATEST(si.started_at, date_trunc('milliseconds', pg_catalog.clock_timestamp()))) "
                        "FROM retired WHERE retired.sign_in_id IS NOT NULL "
                        "  AND si.principal_id = retired.user_id AND si.id = retired.sign_in_id AND si.ended_at IS NULL",
                        p_rev, {}, true,
                    },
                }};
                runtime.lease.require_current();
                tx.commit_fused_discard(rev_pipe);
                if (cur_access.size() == 48) {
                    std::array<std::uint8_t, 48> ev{};
                    std::memcpy(ev.data(), cur_access.data(), 48);
                    old_access_to_evict = ev;
                }
                status = RStatus::Compromised;
            });

            if (old_access_to_evict && runtime.session_cache) {
                runtime.session_cache->invalidate_digest(*old_access_to_evict);
            }
            if (status == RStatus::Rotated) {
                auto resp = http::Response::aeds_empty_success();
                resp.set_no_store();
                attach_session_cookie(runtime.capabilities, req, resp, next_access, next_idle_exp);
                resp.set_header(wire::headers::AccessExpiresAtUtc, format_iso8601_utc(next_access_exp));
                attach_refresh_cookie(runtime.capabilities, req, resp, next_refresh, next_idle_exp);
                return resp;
            }
            if (status == RStatus::Contention) {
                return http::Response::aeds_error(409, "REFRESH_ROTATION_CONFLICT", {}, req.trace_id);
            }
            return http::Response::aeds_error(
                401, status == RStatus::Compromised ? "REFRESH_FAMILY_COMPROMISED" : "REFRESH_EXPIRED_OR_UNKNOWN",
                {}, req.trace_id);
        }, {RatePolicy::Command});

        router.add(Method::Post, wire::routes::SiteRefreshSignOut, [&runtime](const http::Request& req) {
            if (!req.body.empty()) throw BusinessError(Rejection::Invalid, "This action does not accept a request body.");
            auto rtok = req.cookie(runtime.capabilities.site_refresh_cookie_name(req.is_https));
            auto rdig = rtok ? crypto::hash_session_token_384(*rtok) : std::nullopt;
            auto atok = req.cookie(runtime.capabilities.session_cookie_name());
            auto adig = atok ? reuse_session_token_digest_384(*atok) : std::nullopt;

            auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
            runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
                auto retire_digest = [&](std::span<const std::uint8_t> d) {
                    db.execute_args(
                        "WITH retired AS (DELETE FROM public.user_session WHERE digest = $1 RETURNING user_id, sign_in_id) "
                        "UPDATE public.admin_sign_in si "
                        "SET ended_at = LEAST(si.expires_at, GREATEST(si.started_at, date_trunc('milliseconds', pg_catalog.clock_timestamp()))) "
                        "FROM retired WHERE retired.sign_in_id IS NOT NULL "
                        "  AND si.principal_id = retired.user_id AND si.id = retired.sign_in_id AND si.ended_at IS NULL",
                        d);
                };
                if (rdig) {
                    auto acc = db.scalar_args("SELECT f.access_digest FROM public.site_session_refresh f "
                        "WHERE f.refresh_digest = $1 OR f.family_id = ("
                        "  SELECT family_id FROM public.site_session_refresh_tombstone WHERE refresh_digest = $1 LIMIT 1)",
                        *rdig);
                    if (acc && !acc->is_null) {
                        retire_digest(acc->as_bytes());
                    }
                }
                if (adig) {
                    retire_digest(*adig);
                }
            });
            if (adig && runtime.session_cache) runtime.session_cache->invalidate_digest(*adig);

            auto resp = http::Response::aeds_empty_success();
            resp.set_no_store();
            clear_session_cookie(runtime.capabilities, req, resp);
            clear_refresh_cookie(runtime.capabilities, req, resp);
            return resp;
        }, {RatePolicy::Command});
    }

    // =========================================================================
    // 3. Reader Self-Registration (4 routes)
    // =========================================================================
    if (runtime.capabilities.reader_registration) {
        static constexpr std::string_view kRegBase = "/api/v2/identity/reader-registration";
        static constexpr std::string_view kRegCookie = "fsus-v2-reader-registration";

        router.add(Method::Get, "/api/v2/identity/reader-registration/status.aeds", [](const http::Request&) {
            auto resp = http::Response::aeds_empty_success();
            resp.set_header("Cache-Control", "private, no-store");
            return resp;
        }, {RatePolicy::Query});

        router.add(Method::Post, "/api/v2/identity/reader-registration/pow.aeds", [&runtime](const http::Request& req) {
            auto body = req.require_aeds_body(64);
            if (!crypto::fixed_time_equals(body, wire::Aeds::empty_success_frame_view())) {
                throw BusinessError(Rejection::Invalid, "Explicit reader registration acceptance is required.");
            }
            auto [bind_tok, _bdig] = crypto::generate_token_43_sha384();
            auto resp = runtime.issue_scoped_pow( req, std::format("reader-registration:{}", bind_tok));
            resp.set_header("Cache-Control", "private, no-store");
            http::CookieOptions opts;
            opts.http_only = true;
            opts.secure = req.is_https || (runtime.capabilities.public_scheme == "https");
            opts.same_site = "Strict";
            opts.path = kRegBase;
            opts.max_age_seconds = 300;
            resp.add_set_cookie(kRegCookie, bind_tok, opts);
            return resp;
        }, {RatePolicy::Command});

        router.add(Method::Post, "/api/v2/identity/reader-registration/begin.aeds", [&runtime](const http::Request& req) {
            if (!runtime.capabilities.passkey_rp_id || !runtime.capabilities.passkey_origin) {
                throw BusinessError(Rejection::NotFound, "Passkey relying party is not configured.");
            }
            auto body = req.require_aeds_body(64);
            if (!crypto::fixed_time_equals(body, wire::Aeds::empty_success_frame_view())) {
                throw BusinessError(Rejection::Invalid, "Explicit reader registration acceptance is required.");
            }
            auto bind_tok = req.cookie(kRegCookie);
            if (!bind_tok || bind_tok->size() != 43) {
                throw BusinessError(Rejection::Unauthorized, "Reader registration browser binding is required.");
            }
            auto [state_tok, state_dig] = crypto::generate_token_43_sha384();
            auto challenge = crypto::random_bytes(32);
            auto user_handle = crypto::random_bytes(32);

            std::string opts_str = json::stringify(json::obj(
                "challenge", base64url_encode(challenge),
                "rpId", *runtime.capabilities.passkey_rp_id,
                "userHandle", base64url_encode(user_handle),
                "regBindHash", to_lower_hex(crypto::Sha384::hash(*bind_tok))));

            auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
            runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
                runtime.verify_and_consume_scoped_pow( db, req, std::format("reader-registration:{}", *bind_tok));
                db.execute_args("INSERT INTO public.passkey_challenge (digest, options, expires_at) "
                    "VALUES ($1, $2, pg_catalog.clock_timestamp() + interval '5 minutes')",
                    state_dig, opts_str);
            });

            auto resp = http::Response::aeds_owned(contracts::encode_passkey_register_begin_frame(
                state_tok, 60000, *runtime.capabilities.passkey_rp_id, "FsusBlog",
                "Reader", "Reader", user_handle, challenge, crypto::DefaultCoseAlgorithms));
            resp.set_header("Cache-Control", "private, no-store");
            return resp;
        }, {RatePolicy::Command});

        router.add(Method::Post, "/api/v2/identity/reader-registration/complete.aeds", [&runtime](const http::Request& req) {
            if (!runtime.capabilities.passkey_rp_id || !runtime.capabilities.passkey_origin) {
                throw BusinessError(Rejection::NotFound, "Passkey relying party is not configured.");
            }
            auto bind_tok = req.cookie(kRegCookie);
            if (!bind_tok || bind_tok->size() != 43) {
                throw BusinessError(Rejection::Unauthorized, "Reader registration browser binding is required.");
            }
            auto input = contracts::decode_passkey_register_complete_frame(
                req.require_aeds_body(wire::limits::MaxPasskeyFrameBytes));
            auto state_dig = crypto::hash_session_token_384(input.state_token);
            if (!state_dig) throw BusinessError(Rejection::Invalid, "Invalid state token.");
            std::string expected_bind_hex = to_lower_hex(crypto::Sha384::hash(*bind_tok));

            auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
            runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
                auto crows = db.query_args("DELETE FROM public.passkey_challenge WHERE digest = $1 AND user_id IS NULL "
                    "AND expires_at > pg_catalog.clock_timestamp() RETURNING options",
                    *state_dig);
                if (crows.empty()) throw BusinessError(Rejection::Unauthorized, "Registration challenge expired or invalid.");
                auto opts_val = json::parse(crows[0][0].as_str());
                auto ch_b64 = opts_val ? opts_val->find("challenge") : nullptr;
                auto uh_b64 = opts_val ? opts_val->find("userHandle") : nullptr;
                auto bh = opts_val ? opts_val->find("regBindHash") : nullptr;
                if (!ch_b64 || !uh_b64 || !bh || bh->as_str() != expected_bind_hex) {
                    throw BusinessError(Rejection::Unauthorized, "Reader registration binding mismatch.");
                }
                auto expected_ch = base64url_decode(ch_b64->as_str());
                auto user_handle = base64url_decode(uh_b64->as_str());
                if (!expected_ch || !user_handle || user_handle->size() != 32) {
                    throw BusinessError(Rejection::Invalid, "Corrupt registration challenge.");
                }
                auto att = crypto::verify_webauthn_registration(
                    *runtime.capabilities.passkey_rp_id, *runtime.capabilities.passkey_origin,
                    *expected_ch, input.raw_id, input.client_data_json, input.attestation_object, true);
                if (!att) throw BusinessError(Rejection::Invalid, "Passkey registration attestation failed.");

                Uuid uid = crypto::make_uuid_v4();
                std::string uname = "reader-" + to_lower_hex(std::span<const std::uint8_t>(uid.bytes.data(), 6));
                db.execute_args("INSERT INTO public.blog_user (id, name, enabled, generation) VALUES ($1, $2, true, 1)", uid, uname);
                db.execute_args("INSERT INTO public.passkey_subject (user_id, user_handle) VALUES ($1, $2)", uid, *user_handle);
                db.execute_args("INSERT INTO public.passkey_credential "
                    "(credential_id, user_id, public_key, sign_count, backup_eligible, backed_up) "
                    "VALUES ($1, $2, $3, $4, $5, $6)",
                    att->credential_id, uid, att->cose_public_key, static_cast<std::int64_t>(att->sign_count), att->backup_eligible, att->backup_state);
                (void)try_register_device_pq_from_request(db, uid, req, input.state_token);
            });

            auto resp = http::Response::aeds_empty_success();
            resp.set_header("Cache-Control", "private, no-store");
            http::CookieOptions del;
            del.http_only = true;
            del.secure = req.is_https || (runtime.capabilities.public_scheme == "https");
            del.same_site = "Strict";
            del.path = kRegBase;
            del.max_age_seconds = 0;
            resp.add_set_cookie(kRegCookie, "", del);
            return resp;
        }, {RatePolicy::Command});
    }

    // =========================================================================
    // 4. Site Passkey Management (9 routes: List, Manage, Rename, Remove, Enroll)
    // =========================================================================
    add_reader_route(router, runtime, Method::Get, wire::routes::SitePasskeys, [](pg::PgConnection& db, const AuthenticatedActor& actor, const http::Request&) {
        auto rows = db.query_args("SELECT c.created_at, c.last_used_at, c.backup_eligible, c.backed_up, "
            "       (c.credential_id = s.passkey_credential_id) AS is_current "
            "FROM public.passkey_credential c "
            "JOIN public.user_session s ON s.user_id = c.user_id "
            "WHERE c.user_id = $1 AND s.digest = $2 AND s.passkey_credential_id IS NOT NULL "
            "ORDER BY is_current DESC, c.created_at ASC, c.credential_id ASC LIMIT $3",
            actor.uuid, actor.token_digest, static_cast<std::int32_t>(wire::limits::SitePasskeyListSize) + 1);
        if (rows.empty()) throw BusinessError(Rejection::Unauthorized, "Passkey session is required.");
        if (rows.row_count() > wire::limits::SitePasskeyListSize) throw PublicUnavailableError();
        std::vector<contracts::SitePasskeyRow> items;
        items.reserve(rows.row_count());
        for (const auto& r : rows.rows) {
            contracts::SitePasskeyRow item;
            item.created_at_ms = r[0].as_unix_ms();
            if (!r[1].is_null) item.last_used_at_ms = r[1].as_unix_ms();
            item.backup_eligible = r[2].as_bool();
            item.backed_up = r[3].as_bool();
            item.current = r[4].as_bool();
            items.push_back(item);
        }
        auto resp = http::Response::aeds_owned(contracts::encode_site_passkeys_frame(items));
        resp.set_no_store();
        return resp;
    });

    add_reader_route(router, runtime, Method::Get, wire::routes::SitePasskeyManagement, [](pg::PgConnection& db, const AuthenticatedActor& actor, const http::Request&) {
        auto rows = db.query_args("SELECT c.credential_id, c.created_at, c.last_used_at, c.backup_eligible, c.backed_up, "
            "       (c.credential_id = s.passkey_credential_id) AS is_current, COALESCE(n.revision, 0), COALESCE(n.name, '') "
            "FROM public.passkey_credential c "
            "JOIN public.user_session s ON s.user_id = c.user_id "
            "LEFT JOIN public.site_passkey_name n ON n.credential_id = c.credential_id AND n.user_id = c.user_id "
            "WHERE c.user_id = $1 AND s.digest = $2 AND s.passkey_credential_id IS NOT NULL "
            "ORDER BY is_current DESC, c.created_at ASC, c.credential_id ASC LIMIT $3",
            actor.uuid, actor.token_digest, static_cast<std::int32_t>(wire::limits::SitePasskeyListSize) + 1);
        if (rows.empty() || !rows[0][5].as_bool()) {
            throw BusinessError(Rejection::Unauthorized, "Passkey session is required.");
        }
        if (rows.row_count() > wire::limits::SitePasskeyListSize) throw PublicUnavailableError();
        std::vector<contracts::SitePasskeyManagedRow> items;
        items.reserve(rows.row_count());
        for (const auto& r : rows.rows) {
            contracts::SitePasskeyManagedRow item;
            item.reference_hex = site_passkey_ref(actor.token_digest, r[0].as_bytes());
            item.revision = r[6].as_i64();
            item.name = r[7].as_str();
            item.metadata.created_at_ms = r[1].as_unix_ms();
            if (!r[2].is_null) item.metadata.last_used_at_ms = r[2].as_unix_ms();
            item.metadata.backup_eligible = r[3].as_bool();
            item.metadata.backed_up = r[4].as_bool();
            item.metadata.current = r[5].as_bool();
            items.push_back(std::move(item));
        }
        auto resp = http::Response::aeds_owned(contracts::encode_site_passkey_management_frame(items));
        resp.set_header("Cache-Control", "private, no-store");
        return resp;
    });

    auto resolve_managed_cred = [](pg::PgConnection& db, const AuthenticatedActor& actor, std::string_view ref_hex)
        -> std::optional<std::pair<std::vector<std::uint8_t>, std::int64_t>> {
        auto rows = db.query_args("SELECT c.credential_id, COALESCE(n.revision, 0) FROM public.passkey_credential c "
            "LEFT JOIN public.site_passkey_name n ON n.credential_id = c.credential_id AND n.user_id = c.user_id "
            "WHERE c.user_id = $1",
            actor.uuid);
        for (const auto& r : rows.rows) {
            auto cid = r[0].as_bytes();
            if (site_passkey_ref(actor.token_digest, cid) == ref_hex) {
                return std::pair{std::move(cid), r[1].as_i64()};
            }
        }
        return std::nullopt;
    };

    router.add(Method::Post, wire::routes::SitePasskeyRenameBegin, [&runtime, resolve_managed_cred](const http::Request& req) {
        if (!runtime.capabilities.passkey_rp_id) throw BusinessError(Rejection::NotFound, "Passkey not configured.");
        auto input = contracts::decode_site_passkey_rename_frame(
            req.require_aeds_body(wire::limits::MaxSitePasskeyRenameFrameBytes));
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto actor = runtime.require_reader(conn.get(), req);
        auto [state_tok, state_dig] = crypto::generate_token_43_sha384();
        auto challenge = crypto::random_bytes(32);
        std::vector<std::vector<std::uint8_t>> allowed;

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            auto target = resolve_managed_cred(db, actor, input.reference_hex);
            if (!target) throw BusinessError(Rejection::NotFound, "Passkey credential not found.");
            if (target->second != input.expected_revision) throw BusinessError(Rejection::Conflict, "Passkey name revision changed.");

            auto crows = db.query_args("SELECT credential_id FROM public.passkey_credential WHERE user_id = $1", actor.uuid);
            for (const auto& r : crows.rows) allowed.push_back(r[0].as_bytes());

            json::Object opts;
            opts.emplace_back("action", "rename");
            opts.emplace_back("challenge", base64url_encode(challenge));
            opts.emplace_back("targetCredB64", base64url_encode(target->first));
            opts.emplace_back("expectedRevision", input.expected_revision);
            opts.emplace_back("name", input.name);
            db.execute_args("INSERT INTO public.passkey_challenge (digest, user_id, generation, options, expires_at, binding_digest) "
                "VALUES ($1, $2, $3, $4, pg_catalog.clock_timestamp() + interval '5 minutes', $5)",
                state_dig, actor.uuid, actor.generation, json::stringify(json::Value(std::move(opts))), actor.token_digest);
        });
        auto resp = http::Response::aeds_owned(
            contracts::encode_passkey_login_begin_frame(state_tok, 60000, *runtime.capabilities.passkey_rp_id, challenge, allowed));
        resp.set_header("Cache-Control", "private, no-store");
        return resp;
    }, {RatePolicy::Command});

    router.add(Method::Post, wire::routes::SitePasskeyRenameComplete, [&runtime](const http::Request& req) {
        if (!runtime.capabilities.passkey_rp_id || !runtime.capabilities.passkey_origin) {
            throw BusinessError(Rejection::NotFound, "Passkey not configured.");
        }
        auto input = contracts::decode_passkey_login_complete_frame(
            req.require_aeds_body(wire::limits::MaxPasskeyFrameBytes), false);
        auto state_dig = crypto::hash_session_token_384(input.state_token);
        if (!state_dig) throw BusinessError(Rejection::Unauthorized, "Invalid state token.");
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto actor = runtime.require_reader(conn.get(), req);

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            auto crows = db.query_args("DELETE FROM public.passkey_challenge WHERE digest = $1 AND user_id = $2 AND binding_digest = $3 "
                "AND expires_at > pg_catalog.clock_timestamp() RETURNING options",
                *state_dig, actor.uuid, actor.token_digest);
            if (crows.empty()) throw BusinessError(Rejection::Unauthorized, "Challenge expired or invalid.");
            auto opts = json::parse(crows[0][0].as_str());
            if (!opts || !opts->find("action") || opts->find("action")->as_str() != "rename") {
                throw BusinessError(Rejection::Unauthorized, "Challenge action mismatch.");
            }
            auto ch = base64url_decode(opts->find("challenge")->as_str());
            auto target_cred = base64url_decode(opts->find("targetCredB64")->as_str());
            std::int64_t exp_rev = opts->find("expectedRevision")->as_i64();
            std::string new_name(opts->find("name")->as_str());
            if (!ch || !target_cred) throw BusinessError(Rejection::Invalid, "Corrupt challenge.");

            auto krows = db.query_args("SELECT public_key, sign_count FROM public.passkey_credential WHERE credential_id = $1 AND user_id = $2 FOR UPDATE",
                input.raw_id, actor.uuid);
            if (krows.empty()) throw BusinessError(Rejection::Unauthorized, "Passkey not found.");
            auto ver = crypto::verify_webauthn_assertion(
                *runtime.capabilities.passkey_rp_id, *runtime.capabilities.passkey_origin, *ch,
                krows[0][0].as_bytes(), static_cast<std::uint32_t>(krows[0][1].as_i64()),
                input.authenticator_data, input.client_data_json, input.signature, true);
            if (!ver) throw BusinessError(Rejection::Unauthorized, "Passkey verification failed.");
            (void)runtime.verify_bound_device_pq_signature(db, actor.uuid, req, input.state_token);

            db.execute_args("UPDATE public.passkey_credential SET sign_count = $1, backed_up = $2, last_used_at = pg_catalog.clock_timestamp() WHERE credential_id = $3",
                static_cast<std::int64_t>(ver->sign_count), ver->backup_state, input.raw_id);

            auto cur_rev_c = db.scalar_args("SELECT COALESCE((SELECT revision FROM public.site_passkey_name WHERE credential_id = $1 AND user_id = $2 FOR UPDATE), 0)",
                *target_cred, actor.uuid);
            if ((cur_rev_c ? cur_rev_c->as_i64() : 0) != exp_rev) {
                throw BusinessError(Rejection::Conflict, "Passkey name revision changed.");
            }
            db.execute_args("INSERT INTO public.site_passkey_name (credential_id, user_id, revision, name) VALUES ($1, $2, $3, $4) "
                "ON CONFLICT (credential_id) DO UPDATE SET revision = EXCLUDED.revision, name = EXCLUDED.name",
                *target_cred, actor.uuid, exp_rev + 1, new_name);
        });
        auto resp = http::Response::aeds_empty_success();
        resp.set_header("Cache-Control", "private, no-store");
        return resp;
    }, {RatePolicy::Command});

    router.add(Method::Post, wire::routes::SitePasskeyRemoveBegin, [&runtime, resolve_managed_cred](const http::Request& req) {
        if (!runtime.capabilities.passkey_rp_id) throw BusinessError(Rejection::NotFound, "Passkey not configured.");
        auto input = contracts::decode_site_passkey_remove_frame(
            req.require_aeds_body(wire::limits::MaxSitePasskeyRemoveFrameBytes));
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto actor = runtime.require_reader(conn.get(), req);
        auto [state_tok, state_dig] = crypto::generate_token_43_sha384();
        auto challenge = crypto::random_bytes(32);
        std::vector<std::vector<std::uint8_t>> allowed;

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            auto target = resolve_managed_cred(db, actor, input.reference_hex);
            if (!target) throw BusinessError(Rejection::NotFound, "Passkey credential not found.");
            if (target->second != input.expected_revision) throw BusinessError(Rejection::Conflict, "Passkey revision changed.");
            auto crows = db.query_args("SELECT credential_id FROM public.passkey_credential WHERE user_id = $1", actor.uuid);
            if (crows.row_count() <= 1) throw BusinessError(Rejection::Conflict, "Cannot remove the only remaining Passkey.");
            for (const auto& r : crows.rows) allowed.push_back(r[0].as_bytes());

            json::Object opts;
            opts.emplace_back("action", "remove");
            opts.emplace_back("challenge", base64url_encode(challenge));
            opts.emplace_back("targetCredB64", base64url_encode(target->first));
            db.execute_args("INSERT INTO public.passkey_challenge (digest, user_id, generation, options, expires_at, binding_digest) "
                "VALUES ($1, $2, $3, $4, pg_catalog.clock_timestamp() + interval '5 minutes', $5)",
                state_dig, actor.uuid, actor.generation, json::stringify(json::Value(std::move(opts))), actor.token_digest);
        });
        auto resp = http::Response::aeds_owned(
            contracts::encode_passkey_login_begin_frame(state_tok, 60000, *runtime.capabilities.passkey_rp_id, challenge, allowed));
        resp.set_header("Cache-Control", "private, no-store");
        return resp;
    }, {RatePolicy::Command});

    router.add(Method::Post, wire::routes::SitePasskeyRemoveComplete, [&runtime](const http::Request& req) {
        if (!runtime.capabilities.passkey_rp_id || !runtime.capabilities.passkey_origin) {
            throw BusinessError(Rejection::NotFound, "Passkey not configured.");
        }
        auto input = contracts::decode_passkey_login_complete_frame(
            req.require_aeds_body(wire::limits::MaxPasskeyFrameBytes), false);
        auto state_dig = crypto::hash_session_token_384(input.state_token);
        if (!state_dig) throw BusinessError(Rejection::Unauthorized, "Invalid state token.");
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto actor = runtime.require_reader(conn.get(), req);
        bool removed_current = false;

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            auto crows = db.query_args("DELETE FROM public.passkey_challenge WHERE digest = $1 AND user_id = $2 AND binding_digest = $3 "
                "AND expires_at > pg_catalog.clock_timestamp() RETURNING options",
                *state_dig, actor.uuid, actor.token_digest);
            if (crows.empty()) throw BusinessError(Rejection::Unauthorized, "Challenge expired or invalid.");
            auto opts = json::parse(crows[0][0].as_str());
            if (!opts || !opts->find("action") || opts->find("action")->as_str() != "remove") {
                throw BusinessError(Rejection::Unauthorized, "Challenge action mismatch.");
            }
            auto ch = base64url_decode(opts->find("challenge")->as_str());
            auto target_cred = base64url_decode(opts->find("targetCredB64")->as_str());
            if (!ch || !target_cred) throw BusinessError(Rejection::Invalid, "Corrupt challenge.");

            auto krows = db.query_args("SELECT public_key, sign_count FROM public.passkey_credential WHERE credential_id = $1 AND user_id = $2 FOR UPDATE",
                input.raw_id, actor.uuid);
            if (krows.empty()) throw BusinessError(Rejection::Unauthorized, "Passkey not found.");
            auto ver = crypto::verify_webauthn_assertion(
                *runtime.capabilities.passkey_rp_id, *runtime.capabilities.passkey_origin, *ch,
                krows[0][0].as_bytes(), static_cast<std::uint32_t>(krows[0][1].as_i64()),
                input.authenticator_data, input.client_data_json, input.signature, true);
            if (!ver) throw BusinessError(Rejection::Unauthorized, "Passkey verification failed.");
            (void)runtime.verify_bound_device_pq_signature(db, actor.uuid, req, input.state_token);

            auto cnt = db.scalar_args("SELECT COUNT(*) FROM public.passkey_credential WHERE user_id = $1", actor.uuid);
            if (!cnt || cnt->as_i64() <= 1) throw BusinessError(Rejection::Conflict, "Cannot remove the only remaining Passkey.");

            auto cur_cred = db.scalar_args("SELECT passkey_credential_id FROM public.user_session WHERE digest = $1",
                actor.token_digest);
            if (cur_cred && !cur_cred->is_null && crypto::fixed_time_equals(cur_cred->as_bytes(), *target_cred)) {
                removed_current = true;
            }
            std::array<pg::PgParam, 2> del_p = {pg::PgParam::bytea(*target_cred), pg::PgParam::uuid(actor.uuid)};
            db.execute(
                "WITH retired AS (DELETE FROM public.user_session WHERE user_id = $2 AND passkey_credential_id = $1 RETURNING user_id, sign_in_id) "
                "UPDATE public.admin_sign_in si "
                "SET ended_at = LEAST(si.expires_at, GREATEST(si.started_at, date_trunc('milliseconds', pg_catalog.clock_timestamp()))) "
                "FROM retired WHERE retired.sign_in_id IS NOT NULL "
                "  AND si.principal_id = retired.user_id AND si.id = retired.sign_in_id AND si.ended_at IS NULL",
                del_p);
            db.execute("DELETE FROM public.passkey_credential WHERE credential_id = $1 AND user_id = $2", del_p);
        });
        if (runtime.session_cache) runtime.session_cache->invalidate_actor(actor.uuid, false);
        auto resp = http::Response::aeds_empty_success();
        resp.set_header("Cache-Control", "private, no-store");
        if (removed_current) {
            clear_session_cookie(runtime.capabilities, req, resp);
            clear_refresh_cookie(runtime.capabilities, req, resp);
        }
        return resp;
    }, {RatePolicy::Command});

    router.add(Method::Post, wire::routes::SitePasskeyEnrollBegin, [&runtime](const http::Request& req) {
        if (!runtime.capabilities.passkey_rp_id) throw BusinessError(Rejection::NotFound, "Passkey not configured.");
        if (!req.body.empty()) throw BusinessError(Rejection::Invalid, "Passkey enrollment begins without a body.");
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto actor = runtime.require_reader(conn.get(), req);
        auto [state_tok, state_dig] = crypto::generate_token_43_sha384();
        auto challenge = crypto::random_bytes(32);
        std::vector<std::vector<std::uint8_t>> allowed;

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            auto crows = db.query_args("SELECT credential_id FROM public.passkey_credential WHERE user_id = $1", actor.uuid);
            if (crows.empty()) throw BusinessError(Rejection::Unauthorized, "Existing Passkey required.");
            if (crows.row_count() >= wire::limits::SitePasskeyListSize) {
                throw BusinessError(Rejection::Conflict, "Maximum Passkey count reached.");
            }
            for (const auto& r : crows.rows) allowed.push_back(r[0].as_bytes());
            json::Object opts;
            opts.emplace_back("action", "enroll-approve");
            opts.emplace_back("challenge", base64url_encode(challenge));
            db.execute_args("INSERT INTO public.passkey_challenge (digest, user_id, generation, options, expires_at, binding_digest) "
                "VALUES ($1, $2, $3, $4, pg_catalog.clock_timestamp() + interval '5 minutes', $5)",
                state_dig, actor.uuid, actor.generation, json::stringify(json::Value(std::move(opts))), actor.token_digest);
        });
        auto resp = http::Response::aeds_owned(
            contracts::encode_passkey_login_begin_frame(state_tok, 60000, *runtime.capabilities.passkey_rp_id, challenge, allowed));
        resp.set_header("Cache-Control", "private, no-store");
        return resp;
    }, {RatePolicy::Command});

    router.add(Method::Post, wire::routes::SitePasskeyEnrollApprove, [&runtime](const http::Request& req) {
        if (!runtime.capabilities.passkey_rp_id || !runtime.capabilities.passkey_origin) {
            throw BusinessError(Rejection::NotFound, "Passkey not configured.");
        }
        auto input = contracts::decode_passkey_login_complete_frame(
            req.require_aeds_body(wire::limits::MaxPasskeyFrameBytes), false);
        auto state_dig = crypto::hash_session_token_384(input.state_token);
        if (!state_dig) throw BusinessError(Rejection::Unauthorized, "Invalid state token.");
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto actor = runtime.require_reader(conn.get(), req);
        auto [next_state, next_dig] = crypto::generate_token_43_sha384();
        auto next_ch = crypto::random_bytes(32);
        std::vector<std::uint8_t> user_handle;
        std::vector<std::vector<std::uint8_t>> excluded;

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            auto crows = db.query_args("DELETE FROM public.passkey_challenge WHERE digest = $1 AND user_id = $2 AND binding_digest = $3 "
                "AND expires_at > pg_catalog.clock_timestamp() RETURNING options",
                *state_dig, actor.uuid, actor.token_digest);
            if (crows.empty()) throw BusinessError(Rejection::Unauthorized, "Approval challenge expired.");
            auto opts = json::parse(crows[0][0].as_str());
            if (!opts || !opts->find("action") || opts->find("action")->as_str() != "enroll-approve") {
                throw BusinessError(Rejection::Unauthorized, "Challenge action mismatch.");
            }
            auto ch = base64url_decode(opts->find("challenge")->as_str());
            if (!ch) throw BusinessError(Rejection::Invalid, "Corrupt challenge.");

            auto krows = db.query_args("SELECT public_key, sign_count FROM public.passkey_credential WHERE credential_id = $1 AND user_id = $2 FOR UPDATE",
                input.raw_id, actor.uuid);
            if (krows.empty()) throw BusinessError(Rejection::Unauthorized, "Passkey not found.");
            auto ver = crypto::verify_webauthn_assertion(
                *runtime.capabilities.passkey_rp_id, *runtime.capabilities.passkey_origin, *ch,
                krows[0][0].as_bytes(), static_cast<std::uint32_t>(krows[0][1].as_i64()),
                input.authenticator_data, input.client_data_json, input.signature, true);
            if (!ver) throw BusinessError(Rejection::Unauthorized, "Passkey approval failed.");
            (void)runtime.verify_bound_device_pq_signature(db, actor.uuid, req, input.state_token);

            std::array<pg::PgParam, 1> up = {pg::PgParam::uuid(actor.uuid)};
            auto uh_c = db.scalar("SELECT user_handle FROM public.passkey_subject WHERE user_id = $1", up);
            if (!uh_c) throw BusinessError(Rejection::Unauthorized, "Passkey subject missing.");
            user_handle = uh_c->as_bytes();
            auto ex_rows = db.query("SELECT credential_id FROM public.passkey_credential WHERE user_id = $1", up);
            for (const auto& r : ex_rows.rows) excluded.push_back(r[0].as_bytes());

            json::Object nopts;
            nopts.emplace_back("action", "enroll-complete");
            nopts.emplace_back("challenge", base64url_encode(next_ch));
            db.execute_args("INSERT INTO public.passkey_challenge (digest, user_id, generation, options, expires_at, binding_digest) "
                "VALUES ($1, $2, $3, $4, pg_catalog.clock_timestamp() + interval '5 minutes', $5)",
                next_dig, actor.uuid, actor.generation, json::stringify(json::Value(std::move(nopts))), actor.token_digest);
        });
        auto resp = http::Response::aeds_owned(contracts::encode_passkey_register_begin_frame(
            next_state, 60000, *runtime.capabilities.passkey_rp_id, "FsusBlog",
            actor.handle_or_name, actor.handle_or_name, user_handle, next_ch, crypto::DefaultCoseAlgorithms, excluded));
        resp.set_header("Cache-Control", "private, no-store");
        return resp;
    }, {RatePolicy::Command});

    router.add(Method::Post, wire::routes::SitePasskeyEnrollComplete, [&runtime](const http::Request& req) {
        if (!runtime.capabilities.passkey_rp_id || !runtime.capabilities.passkey_origin) {
            throw BusinessError(Rejection::NotFound, "Passkey not configured.");
        }
        auto input = contracts::decode_passkey_register_complete_frame(
            req.require_aeds_body(wire::limits::MaxPasskeyFrameBytes));
        auto state_dig = crypto::hash_session_token_384(input.state_token);
        if (!state_dig) throw BusinessError(Rejection::Unauthorized, "Invalid state token.");
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto actor = runtime.require_reader(conn.get(), req);

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            auto crows = db.query_args("DELETE FROM public.passkey_challenge WHERE digest = $1 AND user_id = $2 AND binding_digest = $3 "
                "AND expires_at > pg_catalog.clock_timestamp() RETURNING options",
                *state_dig, actor.uuid, actor.token_digest);
            if (crows.empty()) throw BusinessError(Rejection::Unauthorized, "Enrollment challenge expired.");
            auto opts = json::parse(crows[0][0].as_str());
            if (!opts || !opts->find("action") || opts->find("action")->as_str() != "enroll-complete") {
                throw BusinessError(Rejection::Unauthorized, "Challenge action mismatch.");
            }
            auto ch = base64url_decode(opts->find("challenge")->as_str());
            if (!ch) throw BusinessError(Rejection::Invalid, "Corrupt challenge.");
            auto att = crypto::verify_webauthn_registration(
                *runtime.capabilities.passkey_rp_id, *runtime.capabilities.passkey_origin, *ch,
                input.raw_id, input.client_data_json, input.attestation_object, true);
            if (!att) throw BusinessError(Rejection::Invalid, "Passkey attestation failed.");
            db.execute_args("INSERT INTO public.passkey_credential "
                "(credential_id, user_id, public_key, sign_count, backup_eligible, backed_up) "
                "VALUES ($1, $2, $3, $4, $5, $6)",
                att->credential_id, actor.uuid, att->cose_public_key, static_cast<std::int64_t>(att->sign_count), att->backup_eligible, att->backup_state);
            (void)try_register_device_pq_from_request(db, actor.uuid, req, input.state_token);
        });
        auto resp = http::Response::aeds_empty_success();
        resp.set_header("Cache-Control", "private, no-store");
        return resp;
    }, {RatePolicy::Command});

    // =========================================================================
    // 5. Recovery Key Full Lifecycle (Argon2id + SHA-384, 9 routes)
    // =========================================================================
    if (runtime.capabilities.recovery_key_pepper.has_value()) {
        static constexpr std::string_view kRebindCookie = "fsus-v2-site-recovery";
        static constexpr std::string_view kRebindPath = "/api/v2/identity/recovery-key/rebind";

        auto recovery_lookup = [&runtime](std::string_view raw_key) {
            return crypto::hmac_sha384(*runtime.capabilities.recovery_key_pepper, as_bytes(raw_key));
        };

        router.add(Method::Post, wire::routes::RecoveryKeyStepUpBegin, [&runtime](const http::Request& req) {
            if (!runtime.capabilities.passkey_rp_id) throw BusinessError(Rejection::NotFound, "Passkey not configured.");
            auto op = wire::Aeds::decode_record<wire::RecoveryKeyOperation>(
                req.require_aeds_body(wire::limits::RecoveryKeyOperationFrameBytes),
                wire::limits::RecoveryKeyOperationFrameBytes);
            if (op.operation != 1 && op.operation != 2) throw BusinessError(Rejection::Invalid, "Invalid recovery key operation.");
            auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
            auto actor = runtime.require_reader(conn.get(), req);
            auto [state_tok, state_dig] = crypto::generate_token_43_sha384();
            auto ch = crypto::random_bytes(32);
            std::vector<std::vector<std::uint8_t>> allowed;

            runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
                auto crows = db.query_args("SELECT credential_id FROM public.passkey_credential WHERE user_id = $1", actor.uuid);
                if (crows.empty()) throw BusinessError(Rejection::Unauthorized, "Passkey credential required.");
                for (const auto& r : crows.rows) allowed.push_back(r[0].as_bytes());
                json::Object opts;
                opts.emplace_back("challenge", base64url_encode(ch));
                opts.emplace_back("operation", static_cast<std::int64_t>(op.operation));
                db.execute_args("INSERT INTO public.site_recovery_flow (digest, user_id, generation, session_digest, purpose, kind, options, expires_at) "
                    "VALUES ($1, $2, $3, $4, $5, 1, $6, pg_catalog.clock_timestamp() + interval '3 minutes') "
                    "ON CONFLICT (user_id, purpose, kind) DO UPDATE SET digest = EXCLUDED.digest, generation = EXCLUDED.generation, "
                    "session_digest = EXCLUDED.session_digest, options = EXCLUDED.options, expires_at = EXCLUDED.expires_at",
                    state_dig,
                    actor.uuid,
                    actor.generation,
                    actor.token_digest,
                    static_cast<std::int16_t>(op.operation),
                    json::stringify(json::Value(std::move(opts))));
            });
            auto resp = http::Response::aeds_owned(
                contracts::encode_passkey_login_begin_frame(state_tok, 60000, *runtime.capabilities.passkey_rp_id, ch, allowed));
            resp.set_no_store();
            return resp;
        }, {RatePolicy::Command});

        router.add(Method::Post, wire::routes::RecoveryKeyStepUpComplete, [&runtime](const http::Request& req) {
            if (!runtime.capabilities.passkey_rp_id || !runtime.capabilities.passkey_origin) {
                throw BusinessError(Rejection::NotFound, "Passkey not configured.");
            }
            auto input = contracts::decode_passkey_login_complete_frame(
                req.require_aeds_body(wire::limits::MaxPasskeyFrameBytes), false);
            auto state_dig = crypto::hash_session_token_384(input.state_token);
            if (!state_dig) throw BusinessError(Rejection::Unauthorized, "Invalid state token.");
            auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
            auto actor = runtime.require_reader(conn.get(), req);
            auto [proof_tok, proof_dig] = crypto::generate_token_43_sha384();

            runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
                auto frows = db.query_args("DELETE FROM public.site_recovery_flow "
                    "WHERE digest = $1 AND user_id = $2 AND generation = $3 AND session_digest = $4 AND kind = 1 "
                    "  AND expires_at > pg_catalog.clock_timestamp() RETURNING purpose, options",
                    *state_dig, actor.uuid, actor.generation, actor.token_digest);
                if (frows.empty()) throw BusinessError(Rejection::Unauthorized, "Recovery step-up challenge expired.");
                std::int16_t purpose = frows[0][0].as_i16();
                auto opts = json::parse(frows[0][1].as_str());
                auto ch = opts && opts->find("challenge") ? base64url_decode(opts->find("challenge")->as_str()) : std::nullopt;
                if (!ch) throw BusinessError(Rejection::Invalid, "Corrupt challenge.");

                auto krows = db.query_args("SELECT public_key, sign_count FROM public.passkey_credential WHERE credential_id = $1 AND user_id = $2 FOR UPDATE",
                    input.raw_id, actor.uuid);
                if (krows.empty()) throw BusinessError(Rejection::Unauthorized, "Passkey not found.");
                auto ver = crypto::verify_webauthn_assertion(
                    *runtime.capabilities.passkey_rp_id, *runtime.capabilities.passkey_origin, *ch,
                    krows[0][0].as_bytes(), static_cast<std::uint32_t>(krows[0][1].as_i64()),
                    input.authenticator_data, input.client_data_json, input.signature, true);
                if (!ver) throw BusinessError(Rejection::Unauthorized, "Passkey verification failed.");
                (void)runtime.verify_bound_device_pq_signature(db, actor.uuid, req, input.state_token);

                db.execute_args("INSERT INTO public.site_recovery_flow (digest, user_id, generation, session_digest, purpose, kind, options, expires_at) "
                    "VALUES ($1, $2, $3, $4, $5, 2, NULL, pg_catalog.clock_timestamp() + interval '2 minutes') "
                    "ON CONFLICT (user_id, purpose, kind) DO UPDATE SET digest = EXCLUDED.digest, generation = EXCLUDED.generation, "
                    "session_digest = EXCLUDED.session_digest, options = NULL, expires_at = EXCLUDED.expires_at",
                    proof_dig, actor.uuid, actor.generation, actor.token_digest, static_cast<std::int16_t>(purpose));
            });
            auto resp = http::Response::aeds_owned(contracts::encode_mfa_challenge_result_frame(true, "recovery-key", proof_tok));
            resp.set_no_store();
            return resp;
        }, {RatePolicy::Command});

        router.add(Method::Post, wire::routes::RecoveryKeyIssue, [&runtime, recovery_lookup](const http::Request& req) {
            auto op = wire::Aeds::decode_record<wire::RecoveryKeyOperation>(
                req.require_aeds_body(wire::limits::RecoveryKeyOperationFrameBytes),
                wire::limits::RecoveryKeyOperationFrameBytes);
            auto proof_hdr = req.header(wire::headers::MfaProof);
            auto proof_dig = proof_hdr ? crypto::hash_session_token_384(*proof_hdr) : std::nullopt;
            if (!proof_dig) return http::Response::aeds_error(428, "MFA_PROOF_REQUIRED", {}, req.trace_id);

            auto actor = [&] {
                auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
                auto a = runtime.require_reader(conn.get(), req);
                // Pre-check MFA proof existence before spending 64 MiB Argon2id CPU (zero DB lock held during KDF!).
                auto has_proof = conn.get().scalar_args(
                    "SELECT 1 FROM public.site_recovery_flow WHERE digest = $1 AND user_id = $2 AND generation = $3 "
                    "AND session_digest = $4 AND purpose = $5 AND kind = 2 AND expires_at > pg_catalog.clock_timestamp()",
                    *proof_dig, a.uuid, a.generation, a.token_digest, static_cast<std::int16_t>(op.operation));
                if (!has_proof) {
                    return std::optional<AuthenticatedActor>{};
                }
                return std::optional<AuthenticatedActor>{std::move(a)};
            }();
            if (!actor) return http::Response::aeds_error(428, "MFA_PROOF_REQUIRED", {}, req.trace_id);

            // Compute 64 MiB Argon2id verifier completely outside DB connection & transaction lock!
            auto raw_key = crypto::random_bytes(24);
            std::string key_str = "FSUS-" + base64url_encode(raw_key);
            sec::secure_zero(raw_key);
            auto lookup = recovery_lookup(key_str);
            auto salt = crypto::random_bytes(16);
            const v1_crypto::Argon2Params kdf{
                runtime.capabilities.argon2_time_cost,
                runtime.capabilities.argon2_memory_kib,
                1,
                48,
            };
            const std::string kdf_params = std::format("argon2id:m={},t={},p=1", kdf.memory_kib, kdf.time_cost);
            auto verifier = v1_crypto::argon2id_hash(
                as_bytes(key_str), salt, kdf, *runtime.capabilities.recovery_key_pepper, as_bytes("fsus:recovery-key:v3"));

            wire::RecoveryKeyIssued issued{};
            bool ok = false;
            {
                auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
                runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
                    if (db.execute_args("DELETE FROM public.site_recovery_flow WHERE digest = $1 AND user_id = $2 AND generation = $3 "
                                   "AND session_digest = $4 AND purpose = $5 AND kind = 2 AND expires_at > pg_catalog.clock_timestamp()",
                        *proof_dig, actor->uuid, actor->generation, actor->token_digest, static_cast<std::int16_t>(op.operation)) == 0) {
                        return;
                    }
                    auto r = db.query_args(
                        "INSERT INTO public.site_recovery_key (user_id, lookup_digest, salt, verifier, kdf_params, version, created_at, used_at, failed_count, failure_until) "
                        "VALUES ($1, $2, $3, $4, $5, 1, pg_catalog.clock_timestamp(), NULL, 0, pg_catalog.clock_timestamp()) "
                        "ON CONFLICT (user_id) DO UPDATE SET lookup_digest = EXCLUDED.lookup_digest, salt = EXCLUDED.salt, "
                        "verifier = EXCLUDED.verifier, kdf_params = EXCLUDED.kdf_params, version = public.site_recovery_key.version + 1, "
                        "created_at = pg_catalog.clock_timestamp(), used_at = NULL, failed_count = 0, failure_until = pg_catalog.clock_timestamp() "
                        "RETURNING version, created_at",
                        actor->uuid, lookup, salt, verifier, kdf_params);
                    issued.key = std::move(key_str);
                    issued.version = r[0][0].as_i64();
                    issued.created_at = r[0][1].as_unix_ms();
                    ok = true;
                });
            }
            sec::secure_zero(key_str.data(), key_str.size());
            sec::secure_zero(verifier);
            if (!ok) return http::Response::aeds_error(428, "MFA_PROOF_REQUIRED", {}, req.trace_id);
            return aeds_no_store(issued);
        }, {RatePolicy::Command});

        router.add(Method::Post, wire::routes::RecoveryKeyPow, [&runtime, recovery_lookup](const http::Request& req) {
            auto rk = wire::Aeds::decode_record<wire::RecoveryKeyVerify>(
                req.require_aeds_body(wire::limits::RecoveryKeyVerifyFrameBytes),
                wire::limits::RecoveryKeyVerifyFrameBytes);
            return runtime.issue_scoped_pow( req, std::format("site-recovery:{}", to_lower_hex(recovery_lookup(rk.key))));
        }, {RatePolicy::Command});

        router.add(Method::Post, wire::routes::RecoveryKeyVerify, [&runtime, recovery_lookup](const http::Request& req) {
            auto rk = wire::Aeds::decode_record<wire::RecoveryKeyVerify>(
                req.require_aeds_body(wire::limits::RecoveryKeyVerifyFrameBytes),
                wire::limits::RecoveryKeyVerifyFrameBytes);
            auto lookup = recovery_lookup(rk.key);
            auto [rebind_tok, rebind_dig] = crypto::generate_token_43_sha384();
            // Phase 1 (<0.2 ms): consume scoped PoW and fetch KDF parameters without holding FOR UPDATE across Argon2id!
            Uuid uid{};
            std::vector<std::uint8_t> salt, expected_ver;
            std::string kdf_str;
            {
                auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
                runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
                    runtime.verify_and_consume_scoped_pow(db, req, std::format("site-recovery:{}", to_lower_hex(lookup)));
                    auto rows = db.query_args(
                        "SELECT r.user_id, r.salt, r.verifier, r.kdf_params, u.enabled "
                        "FROM public.site_recovery_key r JOIN public.blog_user u ON u.id = r.user_id "
                        "WHERE r.lookup_digest = $1 AND r.used_at IS NULL AND r.failure_until <= pg_catalog.clock_timestamp()",
                        lookup);
                    if (rows.empty() || !rows[0][4].as_bool()) {
                        throw BusinessError(Rejection::Unauthorized, "Recovery key is invalid or unavailable.");
                    }
                    uid = rows[0][0].as_uuid();
                    salt = rows[0][1].as_bytes();
                    expected_ver = rows[0][2].as_bytes();
                    kdf_str = rows[0][3].as_str();
                });
            }

            // Phase 2: 64 MiB Argon2id completely outside DB pool slot and row locks!
            auto kdf = parse_recovery_kdf_params(kdf_str, runtime.capabilities.argon2_memory_kib, runtime.capabilities.argon2_time_cost);
            auto actual_ver = v1_crypto::argon2id_hash(
                as_bytes(rk.key), salt, kdf, *runtime.capabilities.recovery_key_pepper, as_bytes("fsus:recovery-key:v3"));
            const bool ver_ok = crypto::fixed_time_equals(actual_ver, expected_ver);
            sec::secure_zero(actual_ver);

            // Phase 3 (<0.2 ms): commit failure backoff (so rollback never erases failed_count!) or re-verify TOCTOU + issue rebind!
            {
                auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
                if (!ver_ok) {
                    runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
                        db.execute_args(
                            "UPDATE public.site_recovery_key SET failed_count = LEAST(8, failed_count + 1), "
                            "failure_until = pg_catalog.clock_timestamp() + (LEAST(8, failed_count + 1) * interval '30 seconds') "
                            "WHERE user_id = $1 AND used_at IS NULL",
                            uid);
                    });
                    throw BusinessError(Rejection::Unauthorized, "Recovery key is invalid.");
                }
                runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
                    auto recheck = db.query_args(
                        "SELECT u.generation FROM public.site_recovery_key r JOIN public.blog_user u ON u.id = r.user_id "
                        "WHERE r.user_id = $1 AND r.verifier = $2 AND r.used_at IS NULL "
                        "  AND r.failure_until <= pg_catalog.clock_timestamp() AND u.enabled FOR UPDATE OF r, u",
                        uid, expected_ver);
                    if (recheck.empty()) {
                        throw BusinessError(Rejection::Unauthorized, "Recovery key is invalid or unavailable.");
                    }
                    const std::int64_t ugen = recheck[0][0].as_i64();
                    db.execute_args("INSERT INTO public.site_recovery_rebind (user_id, generation, ticket_digest, expires_at) "
                        "VALUES ($1, $2, $3, pg_catalog.clock_timestamp() + interval '10 minutes') "
                        "ON CONFLICT (user_id) DO UPDATE SET generation = EXCLUDED.generation, ticket_digest = EXCLUDED.ticket_digest, "
                        "expires_at = EXCLUDED.expires_at, challenge_digest = NULL, options = NULL, challenge_expires_at = NULL, "
                        "request_digest = NULL, completed_at = NULL",
                        uid, ugen, rebind_dig);
                });
            }
            auto resp = http::Response::aeds_empty_success();
            resp.set_no_store();
            http::CookieOptions copts;
            copts.http_only = true;
            copts.secure = req.is_https || (runtime.capabilities.public_scheme == "https");
            copts.same_site = "Strict";
            copts.path = kRebindPath;
            copts.max_age_seconds = 600;
            resp.add_set_cookie(kRebindCookie, rebind_tok, copts);
            return resp;
        }, {RatePolicy::Command});

        router.add(Method::Post, wire::routes::RecoveryKeyRebindBegin, [&runtime](const http::Request& req) {
            if (!runtime.capabilities.passkey_rp_id) throw BusinessError(Rejection::NotFound, "Passkey not configured.");
            auto rtok = req.cookie(kRebindCookie);
            auto rdig = rtok ? crypto::hash_session_token_384(*rtok) : std::nullopt;
            if (!rdig) throw BusinessError(Rejection::Unauthorized, "Recovery rebind ticket is required.");

            auto [state_tok, state_dig] = crypto::generate_token_43_sha384();
            auto ch = crypto::random_bytes(32);
            std::string uname;
            std::vector<std::uint8_t> user_handle;

            auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
            runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
                auto rows = db.query_args("SELECT rr.user_id, u.name, ps.user_handle FROM public.site_recovery_rebind rr "
                    "JOIN public.blog_user u ON u.id = rr.user_id JOIN public.passkey_subject ps ON ps.user_id = rr.user_id "
                    "WHERE rr.ticket_digest = $1 AND rr.expires_at > pg_catalog.clock_timestamp() AND rr.completed_at IS NULL AND u.enabled FOR UPDATE OF rr",
                    *rdig);
                if (rows.empty()) throw BusinessError(Rejection::Unauthorized, "Recovery rebind session expired.");
                Uuid uid = rows[0][0].as_uuid();
                uname = rows[0][1].as_str();
                user_handle = rows[0][2].as_bytes();
                json::Object opts;
                opts.emplace_back("challenge", base64url_encode(ch));
                db.execute_args("UPDATE public.site_recovery_rebind SET challenge_digest = $2, options = $3, "
                    "challenge_expires_at = pg_catalog.clock_timestamp() + interval '5 minutes' WHERE user_id = $1",
                    uid, state_dig, json::stringify(json::Value(std::move(opts))));
            });
            auto resp = http::Response::aeds_owned(contracts::encode_passkey_register_begin_frame(
                state_tok, 60000, *runtime.capabilities.passkey_rp_id, "FsusBlog",
                uname, uname, user_handle, ch, crypto::DefaultCoseAlgorithms));
            resp.set_no_store();
            return resp;
        }, {RatePolicy::Command});

        router.add(Method::Post, wire::routes::RecoveryKeyRebindComplete, [&runtime](const http::Request& req) {
            if (!runtime.capabilities.passkey_rp_id || !runtime.capabilities.passkey_origin) {
                throw BusinessError(Rejection::NotFound, "Passkey not configured.");
            }
            auto rtok = req.cookie(kRebindCookie);
            auto rdig = rtok ? crypto::hash_session_token_384(*rtok) : std::nullopt;
            if (!rdig) throw BusinessError(Rejection::Unauthorized, "Recovery rebind ticket is required.");
            auto body = req.require_aeds_body(wire::limits::MaxPasskeyFrameBytes);
            auto req_dig = crypto::Sha384::hash(body);
            auto input = contracts::decode_passkey_register_complete_frame(body);
            auto state_dig = crypto::hash_session_token_384(input.state_token);
            if (!state_dig) throw BusinessError(Rejection::Unauthorized, "Invalid state token.");

            auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
            Uuid affected_uid{};
            runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
                auto rows = db.query_args("SELECT user_id, options FROM public.site_recovery_rebind "
                    "WHERE ticket_digest = $1 AND challenge_digest = $2 AND expires_at > pg_catalog.clock_timestamp() "
                    "  AND challenge_expires_at > pg_catalog.clock_timestamp() AND completed_at IS NULL FOR UPDATE",
                    *rdig, *state_dig);
                if (rows.empty()) throw BusinessError(Rejection::Unauthorized, "Recovery rebind challenge expired.");
                affected_uid = rows[0][0].as_uuid();
                auto opts = json::parse(rows[0][1].as_str());
                auto ch = opts && opts->find("challenge") ? base64url_decode(opts->find("challenge")->as_str()) : std::nullopt;
                if (!ch) throw BusinessError(Rejection::Invalid, "Corrupt challenge.");
                auto att = crypto::verify_webauthn_registration(
                    *runtime.capabilities.passkey_rp_id, *runtime.capabilities.passkey_origin, *ch,
                    input.raw_id, input.client_data_json, input.attestation_object, true);
                if (!att) throw BusinessError(Rejection::Invalid, "Passkey attestation failed.");

                db.execute_args("INSERT INTO public.passkey_credential "
                    "(credential_id, user_id, public_key, sign_count, backup_eligible, backed_up) VALUES ($1, $2, $3, $4, $5, $6)",
                    att->credential_id,
                    affected_uid,
                    att->cose_public_key,
                    static_cast<std::int64_t>(att->sign_count),
                    att->backup_eligible,
                    att->backup_state);
                (void)try_register_device_pq_from_request(db, affected_uid, req, input.state_token);
                db.execute_args("UPDATE public.site_recovery_rebind SET request_digest = $2, completed_at = pg_catalog.clock_timestamp(), "
                    "challenge_digest = NULL, options = NULL, challenge_expires_at = NULL WHERE user_id = $1",
                    affected_uid, req_dig);
                std::array<pg::PgParam, 1> up = {pg::PgParam::uuid(affected_uid)};
                db.execute("UPDATE public.site_recovery_key SET used_at = pg_catalog.clock_timestamp() WHERE user_id = $1", up);
                db.execute("UPDATE public.blog_user SET generation = generation + 1 WHERE id = $1", up);
                db.execute("DELETE FROM public.user_session WHERE user_id = $1", up);
            });
            if (runtime.session_cache && !affected_uid.is_empty()) {
                runtime.session_cache->invalidate_actor(affected_uid, false);
            }
            return aeds_empty_no_store();
        }, {RatePolicy::Command});

        router.add(Method::Post, wire::routes::SitePasskeyRemoveCurrentBegin, [&runtime](const http::Request& req) {
            if (!runtime.capabilities.passkey_rp_id) throw BusinessError(Rejection::NotFound, "Passkey not configured.");
            if (!req.body.empty()) throw BusinessError(Rejection::Invalid, "Passkey removal begins without a body.");
            auto rtok = req.cookie(kRebindCookie);
            auto rdig = rtok ? crypto::hash_session_token_384(*rtok) : std::nullopt;
            if (!rdig) throw BusinessError(Rejection::Unauthorized, "Recovery rebind session required.");
            auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
            auto actor = runtime.require_reader(conn.get(), req);
            auto [state_tok, state_dig] = crypto::generate_token_43_sha384();
            auto ch = crypto::random_bytes(32);
            std::vector<std::vector<std::uint8_t>> allowed;

            runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
                auto ok = db.scalar_args("SELECT 1 FROM public.site_recovery_rebind WHERE user_id = $1 AND ticket_digest = $2 AND expires_at > pg_catalog.clock_timestamp()",
                    actor.uuid, *rdig);
                if (!ok) throw BusinessError(Rejection::Unauthorized, "Recovery rebind ticket invalid.");
                auto cur = db.scalar_args("SELECT passkey_credential_id FROM public.user_session WHERE digest = $1",
                    actor.token_digest);
                if (!cur || cur->is_null) throw BusinessError(Rejection::Unauthorized, "Passkey session required.");
                allowed.push_back(cur->as_bytes());
                json::Object opts;
                opts.emplace_back("action", "remove-current");
                opts.emplace_back("challenge", base64url_encode(ch));
                db.execute_args("INSERT INTO public.passkey_challenge (digest, user_id, generation, options, expires_at, binding_digest) "
                    "VALUES ($1, $2, $3, $4, pg_catalog.clock_timestamp() + interval '5 minutes', $5)",
                    state_dig, actor.uuid, actor.generation, json::stringify(json::Value(std::move(opts))), actor.token_digest);
            });
            auto resp = http::Response::aeds_owned(
                contracts::encode_passkey_login_begin_frame(state_tok, 60000, *runtime.capabilities.passkey_rp_id, ch, allowed));
            resp.set_no_store();
            return resp;
        }, {RatePolicy::Command});

        router.add(Method::Post, wire::routes::SitePasskeyRemoveCurrentComplete, [&runtime](const http::Request& req) {
            if (!runtime.capabilities.passkey_rp_id || !runtime.capabilities.passkey_origin) {
                throw BusinessError(Rejection::NotFound, "Passkey not configured.");
            }
            auto rtok = req.cookie(kRebindCookie);
            auto rdig = rtok ? crypto::hash_session_token_384(*rtok) : std::nullopt;
            if (!rdig) throw BusinessError(Rejection::Unauthorized, "Recovery rebind session required.");
            auto input = contracts::decode_passkey_login_complete_frame(
                req.require_aeds_body(wire::limits::MaxPasskeyFrameBytes), false);
            auto state_dig = crypto::hash_session_token_384(input.state_token);
            if (!state_dig) throw BusinessError(Rejection::Unauthorized, "Invalid state token.");
            auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
            auto actor = runtime.require_reader(conn.get(), req);

            runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
                auto crows = db.query_args("DELETE FROM public.passkey_challenge WHERE digest = $1 AND user_id = $2 AND binding_digest = $3 "
                    "AND expires_at > pg_catalog.clock_timestamp() RETURNING options",
                    *state_dig, actor.uuid, actor.token_digest);
                if (crows.empty()) throw BusinessError(Rejection::Unauthorized, "Challenge expired.");
                auto opts = json::parse(crows[0][0].as_str());
                auto ch = opts && opts->find("challenge") ? base64url_decode(opts->find("challenge")->as_str()) : std::nullopt;
                if (!ch) throw BusinessError(Rejection::Invalid, "Corrupt challenge.");

                std::array<pg::PgParam, 2> kp = {pg::PgParam::bytea(input.raw_id), pg::PgParam::uuid(actor.uuid)};
                auto krows = db.query("SELECT public_key, sign_count FROM public.passkey_credential WHERE credential_id = $1 AND user_id = $2 FOR UPDATE", kp);
                if (krows.empty()) throw BusinessError(Rejection::Unauthorized, "Passkey not found.");
                auto ver = crypto::verify_webauthn_assertion(
                    *runtime.capabilities.passkey_rp_id, *runtime.capabilities.passkey_origin, *ch,
                    krows[0][0].as_bytes(), static_cast<std::uint32_t>(krows[0][1].as_i64()),
                    input.authenticator_data, input.client_data_json, input.signature, true);
                if (!ver) throw BusinessError(Rejection::Unauthorized, "Passkey verification failed.");
                (void)runtime.verify_bound_device_pq_signature(db, actor.uuid, req, input.state_token);

                std::array<pg::PgParam, 1> up = {pg::PgParam::uuid(actor.uuid)};
                db.execute(
                    "WITH retired AS (DELETE FROM public.user_session WHERE user_id = $1 RETURNING user_id, sign_in_id) "
                    "UPDATE public.admin_sign_in si "
                    "SET ended_at = LEAST(si.expires_at, GREATEST(si.started_at, date_trunc('milliseconds', pg_catalog.clock_timestamp()))) "
                    "FROM retired WHERE retired.sign_in_id IS NOT NULL "
                    "  AND si.principal_id = retired.user_id AND si.id = retired.sign_in_id AND si.ended_at IS NULL",
                    up);
                db.execute("DELETE FROM public.passkey_credential WHERE credential_id = $1 AND user_id = $2", kp);
                db.execute("DELETE FROM public.site_recovery_rebind WHERE user_id = $1", up);
            });
            if (runtime.session_cache) runtime.session_cache->invalidate_actor(actor.uuid, false);
            auto resp = http::Response::aeds_empty_success();
            resp.set_no_store();
            const bool sec = req.is_https || (runtime.capabilities.public_scheme == "https");
            clear_session_cookie(runtime.capabilities, req, resp);
            clear_refresh_cookie(runtime.capabilities, req, resp);
            http::CookieOptions del_rb;
            del_rb.http_only = true;
            del_rb.secure = sec;
            del_rb.same_site = "Strict";
            del_rb.path = kRebindPath;
            del_rb.max_age_seconds = 0;
            resp.add_set_cookie(kRebindCookie, "", del_rb);
            return resp;
        }, {RatePolicy::Command});

        // Recover / enroll a new per-device ML-DSA-65 key via Argon2id Recovery Key (when all devices are lost)
        router.add(Method::Post, "/api/v2/identity/device-pq-keys/recover", [&runtime, recovery_lookup](const http::Request& req) {
            auto doc = decode_aeds_json_body(req, 65536);
            std::string rec_key = std::string(doc.str_or("recoveryKey"));
            std::string label = std::string(doc.str_or("label", "Recovered Device"));
            if (label.size() > 128) label.resize(128);
            auto pk_bytes = base64url_decode(doc.str_or("devicePublicKeyB64"));
            auto sig_bytes = base64url_decode(doc.str_or("deviceSignatureB64"));
            const bool revoke_existing = doc.bool_or("revokeExisting", false);
            if (rec_key.empty() || !pk_bytes || pk_bytes->size() != pqc::kMlDsa65PkBytes ||
                !sig_bytes || sig_bytes->size() != pqc::kMlDsa65SigBytes) {
                throw BusinessError(Rejection::Invalid, "Invalid recovery key or ML-DSA-65 device key material.");
            }
            std::span<const std::uint8_t, pqc::kMlDsa65PkBytes> pk_span(pk_bytes->data(), pqc::kMlDsa65PkBytes);
            std::span<const std::uint8_t, pqc::kMlDsa65SigBytes> sig_span(sig_bytes->data(), pqc::kMlDsa65SigBytes);
            auto pk_dig = crypto::Sha384::hash(pk_span);
            if (!pqc::ml_dsa_65_verify(pk_span, pk_dig, sig_span, as_bytes("fsus:device-pq-pop:v1"))) {
                throw BusinessError(Rejection::Unauthorized, "Device ML-DSA-65 proof-of-possession signature failed.");
            }

            Uuid dev_id = crypto::make_uuid_v4();
            if (auto id_s = doc.str_or("deviceId"); !id_s.empty()) {
                auto parsed = Uuid::parse(id_s);
                if (!parsed || parsed->is_empty()) throw BusinessError(Rejection::Invalid, "Invalid deviceId.");
                dev_id = *parsed;
            }

            auto lookup = recovery_lookup(rec_key);
            Uuid affected_uid{};
            std::vector<std::uint8_t> salt, expected_ver;
            std::string kdf_str;
            {
                auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
                auto rows = conn.get().query_args(
                    "SELECT r.user_id, r.salt, r.verifier, r.kdf_params, u.enabled "
                    "FROM public.site_recovery_key r JOIN public.blog_user u ON u.id = r.user_id "
                    "WHERE r.lookup_digest = $1 AND r.used_at IS NULL AND r.failure_until <= pg_catalog.clock_timestamp()",
                    lookup);
                if (rows.empty() || !rows[0][4].as_bool()) {
                    throw BusinessError(Rejection::Unauthorized, "Recovery key is invalid or unavailable.");
                }
                affected_uid = rows[0][0].as_uuid();
                salt = rows[0][1].as_bytes();
                expected_ver = rows[0][2].as_bytes();
                kdf_str = rows[0][3].as_str();
            }

            // Compute 64 MiB Argon2id outside DB connection & transaction locks!
            auto kdf = parse_recovery_kdf_params(kdf_str, runtime.capabilities.argon2_memory_kib, runtime.capabilities.argon2_time_cost);
            auto actual_ver = v1_crypto::argon2id_hash(
                as_bytes(rec_key), salt, kdf, *runtime.capabilities.recovery_key_pepper, as_bytes("fsus:recovery-key:v3"));
            const bool ver_ok = crypto::fixed_time_equals(actual_ver, expected_ver);
            sec::secure_zero(actual_ver);

            {
                auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
                if (!ver_ok) {
                    runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
                        db.execute_args(
                            "UPDATE public.site_recovery_key SET failed_count = LEAST(8, failed_count + 1), "
                            "failure_until = pg_catalog.clock_timestamp() + (LEAST(8, failed_count + 1) * interval '30 seconds') "
                            "WHERE user_id = $1 AND used_at IS NULL",
                            affected_uid);
                    });
                    throw BusinessError(Rejection::Unauthorized, "Recovery key is invalid.");
                }
                runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
                    auto recheck = db.query_args(
                        "SELECT 1 FROM public.site_recovery_key r JOIN public.blog_user u ON u.id = r.user_id "
                        "WHERE r.user_id = $1 AND r.verifier = $2 AND r.used_at IS NULL "
                        "  AND r.failure_until <= pg_catalog.clock_timestamp() AND u.enabled FOR UPDATE OF r, u",
                        affected_uid, expected_ver);
                    if (recheck.empty()) {
                        throw BusinessError(Rejection::Unauthorized, "Recovery key is invalid or unavailable.");
                    }
                    if (revoke_existing) {
                        db.execute_args("UPDATE public.passkey_device_pq_key SET revoked_at = pg_catalog.clock_timestamp() "
                            "WHERE user_id = $1 AND revoked_at IS NULL", affected_uid);
                        db.execute_args("DELETE FROM public.user_session WHERE user_id = $1", affected_uid);
                    }
                    db.execute_args(
                        "INSERT INTO public.passkey_device_pq_key (device_id, user_id, label, algorithm, public_key, public_key_digest) "
                        "VALUES ($1, $2, $3, 'ML_DSA_65', $4, $5)",
                        dev_id, affected_uid, label,
                        std::span<const std::uint8_t>(pk_span),
                        std::span<const std::uint8_t>(pk_dig));
                });
            }
            if (revoke_existing && runtime.session_cache && !affected_uid.is_empty()) {
                runtime.session_cache->invalidate_actor(affected_uid, false);
            }
            return aeds_json_resp(json::obj(
                "enrolled", true,
                "deviceId", dev_id.to_string(),
                "algorithm", "ML_DSA_65"));
        }, {RatePolicy::Command});
    }

    // =========================================================================
    // 5B. Per-Device WASM ML-DSA-65 Key Management & Multi-Device Enrollment (4 routes)
    // =========================================================================
    add_reader_route(router, runtime, Method::Get, "/api/v2/identity/device-pq-keys", [](pg::PgConnection& db, const AuthenticatedActor& actor, const http::Request&) {
        auto rows = db.query_args(
            "SELECT device_id, label, algorithm, encode(public_key_digest, 'hex'), created_at, last_used_at, revoked_at "
            "FROM public.passkey_device_pq_key WHERE user_id = $1 ORDER BY created_at DESC",
            actor.uuid);
        json::Array arr;
        for (const auto& r : rows.rows) {
            Uuid did = r[0].as_uuid();
            const bool is_current = actor.device_pq_id.has_value() && (*actor.device_pq_id == did);
            arr.emplace_back(json::obj(
                "deviceId", did.to_string(),
                "label", r[1].as_str(),
                "algorithm", r[2].as_str(),
                "publicKeyDigestHex", r[3].as_str(),
                "createdAtUtc", format_iso8601_utc(r[4].as_unix_ms()),
                "lastUsedAtUtc", r[5].is_null ? std::string{} : format_iso8601_utc(r[5].as_unix_ms()),
                "revoked", !r[6].is_null,
                "revokedAtUtc", r[6].is_null ? std::string{} : format_iso8601_utc(r[6].as_unix_ms()),
                "current", is_current));
        }
        return json::obj("devices", std::move(arr));
    });

    router.add(Method::Post, "/api/v2/identity/device-pq-keys/{id}/revoke", [&runtime](const http::Request& req) {
        auto id_sv = req.route_param("id");
        auto target_id = id_sv ? Uuid::parse(*id_sv) : std::nullopt;
        if (!target_id || target_id->is_empty()) {
            throw BusinessError(Rejection::Invalid, "Invalid post-quantum device identifier.");
        }
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto actor = runtime.require_reader(conn.get(), req);
        std::int64_t terminated_sessions = 0;
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            auto updated = db.execute_args(
                "UPDATE public.passkey_device_pq_key SET revoked_at = pg_catalog.clock_timestamp() "
                "WHERE device_id = $1 AND user_id = $2 AND revoked_at IS NULL",
                *target_id, actor.uuid);
            if (updated == 0) {
                throw BusinessError(Rejection::NotFound, "Active post-quantum device key not found.");
            }
            auto del_c = db.scalar_args(
                "WITH retired AS (DELETE FROM public.user_session WHERE user_id = $1 AND device_pq_id = $2 RETURNING user_id, sign_in_id), "
                "stamped AS ("
                "  UPDATE public.admin_sign_in si "
                "  SET ended_at = LEAST(si.expires_at, GREATEST(si.started_at, date_trunc('milliseconds', pg_catalog.clock_timestamp()))) "
                "  FROM retired WHERE retired.sign_in_id IS NOT NULL "
                "    AND si.principal_id = retired.user_id AND si.id = retired.sign_in_id AND si.ended_at IS NULL"
                ") SELECT COUNT(*) FROM retired",
                actor.uuid, *target_id);
            if (del_c) terminated_sessions = del_c->as_i64();
        });
        if (runtime.session_cache) runtime.session_cache->invalidate_actor(actor.uuid, false);
        return aeds_json_resp(json::obj(
            "revoked", true,
            "deviceId", target_id->to_string(),
            "terminatedSessions", terminated_sessions));
    }, {RatePolicy::Command});

    // Trusted-device enrollment code issuance (existing signed-in device approves a new device)
    router.add(Method::Post, "/api/v2/identity/device-pq-keys/enroll/begin", [&runtime](const http::Request& req) {
        auto doc = req.body.empty() ? json::Value(json::Object{}) : decode_aeds_json_body(req, 16384);
        std::string label = std::string(doc.str_or("label", "Enrolled Device"));
        if (label.size() > 128) label.resize(128);
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto actor = runtime.require_reader(conn.get(), req);

        auto code_raw = crypto::random_bytes(16);
        std::string code_hex = to_lower_hex(code_raw);
        for (char& c : code_hex) if (c >= 'a' && c <= 'f') c = static_cast<char>(c - 'a' + 'A');
        auto code_dig = crypto::Sha384::hash(code_hex);
        sec::secure_zero(code_raw);

        Uuid placeholder_dev = crypto::make_uuid_v4();
        std::vector<std::uint8_t> placeholder_pk(pqc::kMlDsa65PkBytes, 0);
        std::int64_t expires_ms = unix_ms_now() + 10LL * 60 * 1000;

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            auto exp_c = db.scalar_args(
                "INSERT INTO public.passkey_device_pq_enroll "
                "(code_digest, user_id, generation, new_device_id, new_public_key, new_label, approved_by_device_id, approved_at, expires_at) "
                "VALUES ($1, $2, $3, $4, $5, $6, $7, pg_catalog.clock_timestamp(), pg_catalog.clock_timestamp() + interval '10 minutes') "
                "RETURNING expires_at",
                code_dig, actor.uuid, actor.generation, placeholder_dev, placeholder_pk, label,
                actor.device_pq_id ? pg::PgParam::uuid(*actor.device_pq_id) : pg::PgParam::null(pg::oid::Uuid));
            if (exp_c) expires_ms = exp_c->as_unix_ms();
        });
        return aeds_json_resp(json::obj(
            "enrollCode", code_hex,
            "expiresAtUtc", format_iso8601_utc(expires_ms)));
    }, {RatePolicy::Command});

    // New device redeems trusted-device enrollment code with ML-DSA-65 PoP
    router.add(Method::Post, "/api/v2/identity/device-pq-keys/enroll/complete", [&runtime](const http::Request& req) {
        auto doc = decode_aeds_json_body(req, 65536);
        std::string enroll_code = std::string(doc.str_or("enrollCode"));
        for (char& c : enroll_code) if (c >= 'a' && c <= 'f') c = static_cast<char>(c - 'a' + 'A');
        std::string label_override = std::string(doc.str_or("label"));
        if (label_override.size() > 128) label_override.resize(128);
        auto pk_bytes = base64url_decode(doc.str_or("devicePublicKeyB64"));
        auto sig_bytes = base64url_decode(doc.str_or("deviceSignatureB64"));
        if (enroll_code.size() != 32 || !pk_bytes || pk_bytes->size() != pqc::kMlDsa65PkBytes ||
            !sig_bytes || sig_bytes->size() != pqc::kMlDsa65SigBytes) {
            throw BusinessError(Rejection::Invalid, "Invalid enrollment code or ML-DSA-65 device key material.");
        }
        std::span<const std::uint8_t, pqc::kMlDsa65PkBytes> pk_span(pk_bytes->data(), pqc::kMlDsa65PkBytes);
        std::span<const std::uint8_t, pqc::kMlDsa65SigBytes> sig_span(sig_bytes->data(), pqc::kMlDsa65SigBytes);
        auto pk_dig = crypto::Sha384::hash(pk_span);
        if (!pqc::ml_dsa_65_verify(pk_span, pk_dig, sig_span, as_bytes("fsus:device-pq-pop:v1"))) {
            throw BusinessError(Rejection::Unauthorized, "Device ML-DSA-65 proof-of-possession signature failed.");
        }

        Uuid dev_id = crypto::make_uuid_v4();
        if (auto id_s = doc.str_or("deviceId"); !id_s.empty()) {
            auto parsed = Uuid::parse(id_s);
            if (!parsed || parsed->is_empty()) throw BusinessError(Rejection::Invalid, "Invalid deviceId.");
            dev_id = *parsed;
        }
        auto code_dig = crypto::Sha384::hash(enroll_code);
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            auto rows = db.query_args(
                "DELETE FROM public.passkey_device_pq_enroll "
                "WHERE code_digest = $1 AND approved_at IS NOT NULL AND expires_at > pg_catalog.clock_timestamp() "
                "RETURNING user_id, generation, new_label",
                code_dig);
            if (rows.empty()) {
                throw BusinessError(Rejection::Unauthorized, "Device enrollment code is invalid or expired.");
            }
            Uuid uid = rows[0][0].as_uuid();
            std::int64_t expected_gen = rows[0][1].as_i64();
            std::string final_label = !label_override.empty() ? label_override : rows[0][2].as_str();
            if (final_label.empty()) final_label = "Enrolled Device";

            auto uok = db.scalar_args("SELECT 1 FROM public.blog_user WHERE id = $1 AND enabled AND generation = $2", uid, expected_gen);
            if (!uok) throw BusinessError(Rejection::Unauthorized, "Account security state changed before device enrollment completed.");

            db.execute_args(
                "INSERT INTO public.passkey_device_pq_key (device_id, user_id, label, algorithm, public_key, public_key_digest) "
                "VALUES ($1, $2, $3, 'ML_DSA_65', $4, $5)",
                dev_id, uid, final_label,
                std::span<const std::uint8_t>(pk_span),
                std::span<const std::uint8_t>(pk_dig));
        });
        return aeds_json_resp(json::obj(
            "enrolled", true,
            "deviceId", dev_id.to_string(),
            "algorithm", "ML_DSA_65"));
    }, {RatePolicy::Command});

    // =========================================================================
    // 6. Admin Step-Up (Moderation & SiteConfig), Admin Handle Rename & Reader Governance (11 routes)
    // =========================================================================
    router.add(Method::Post, wire::routes::AdminStepUpBegin, [&runtime](const http::Request& req) {
        auto intent = wire::Aeds::decode_record<wire::AdminModerationIntent>(
            req.require_aeds_body(wire::limits::AdminModerationFrameBytes),
            wire::limits::AdminModerationFrameBytes);
        auto digest = crypto::Sha384::hash(wire::Aeds::encode_record(intent));
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        std::vector<std::uint8_t> frame;
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            auto exists = db.scalar_args("SELECT 1 FROM public.comment c JOIN public.article a ON a.id = c.article_id "
                "WHERE c.article_id = $1 AND c.id = $2 AND c.moderation_status = 0 AND NOT c.deleted AND NOT a.deleted",
                intent.article_id, intent.comment_id);
            if (!exists) throw BusinessError(Rejection::NotFound, "The pending comment is no longer available.");
            frame = runtime.begin_admin_step_up(db, admin, AdminStepUpAction::ModerateComment, digest);
        });
        return aeds_no_store(std::move(frame));
    }, {RatePolicy::Command, true});

    add_admin_step_up_complete<AdminStepUpAction::ModerateComment>(router, runtime, wire::routes::AdminStepUpComplete);
    add_admin_step_up_ceremony<AdminStepUpAction::UpdateSiteConfig, wire::AdminSiteConfigCommand,
                               wire::limits::AdminSiteConfigFrameBytes>(
        router, runtime, wire::routes::AdminSiteConfigStepUpBegin, wire::routes::AdminSiteConfigStepUpComplete);

    // Admin Handle Rename (3 routes)
    router.add(Method::Post, wire::routes::AdminHandleStepUpBegin, [&runtime](const http::Request& req) {
        auto cmd = wire::Aeds::decode_record<wire::AdminHandleCommand>(
            req.require_aeds_body(wire::limits::AdminHandleCommandFrameBytes),
            wire::limits::AdminHandleCommandFrameBytes);
        if (cmd.idempotency_key.is_empty() || !valid_admin_handle(cmd.expected_handle) ||
            !valid_admin_handle(cmd.new_handle) || cmd.expected_handle == cmd.new_handle) {
            throw BusinessError(Rejection::Invalid, "Invalid administrator handle rename command.");
        }
        auto fp = crypto::Sha384::hash(wire::Aeds::encode_record(cmd));
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        std::vector<std::uint8_t> frame;
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            if (admin.handle_or_name != cmd.expected_handle) {
                throw BusinessError(Rejection::Conflict, "Administrator handle changed.");
            }
            frame = runtime.begin_admin_step_up(db, admin, AdminStepUpAction::RenameAdminHandle, fp);
        });
        return aeds_no_store(std::move(frame));
    }, {RatePolicy::Command, true});

    add_admin_step_up_complete<AdminStepUpAction::RenameAdminHandle>(router, runtime, wire::routes::AdminHandleStepUpComplete);

    router.add(Method::Post, wire::routes::AdminHandleExecute, [&runtime](const http::Request& req) {
        auto cmd = wire::Aeds::decode_record<wire::AdminHandleCommand>(
            req.require_aeds_body(wire::limits::AdminHandleCommandFrameBytes),
            wire::limits::AdminHandleCommandFrameBytes);
        if (cmd.idempotency_key.is_empty() || !valid_admin_handle(cmd.expected_handle) ||
            !valid_admin_handle(cmd.new_handle) || cmd.expected_handle == cmd.new_handle) {
            throw BusinessError(Rejection::Invalid, "Invalid administrator handle rename command.");
        }
        auto fp = crypto::Sha384::hash(wire::Aeds::encode_record(cmd));
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, true);
        wire::AdminHandleReceipt receipt{};
        bool need_proof = false;

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            auto ex = db.query_args("SELECT fingerprint, next_handle, happened_at FROM public.admin_handle_rename_audit "
                "WHERE principal_id = $1 AND command_id = $2",
                admin.uuid, cmd.idempotency_key);
            if (!ex.empty()) {
                if (!crypto::fixed_time_equals(ex[0][0].as_bytes(), fp)) {
                    throw BusinessError(Rejection::Conflict, "This administrator command key is already in use.");
                }
                receipt = wire::AdminHandleReceipt{ex[0][1].as_str(), ex[0][2].as_unix_ms(), true};
                return;
            }
            if (!runtime.consume_admin_step_up_proof(db, admin, AdminStepUpAction::RenameAdminHandle,
                                                     req.header(wire::headers::MfaProof), fp)) {
                need_proof = true;
                return;
            }
            auto cur = db.scalar_args("SELECT name FROM public.blog_user WHERE id = $1 AND role = 'admin' AND enabled FOR UPDATE", admin.uuid);
            if (!cur || cur->as_str() != cmd.expected_handle) {
                throw BusinessError(Rejection::Conflict, "Administrator handle changed.");
            }
            if (db.scalar_args("SELECT 1 FROM public.blog_user WHERE name = $1 AND id <> $2", cmd.new_handle, admin.uuid)) {
                throw BusinessError(Rejection::Conflict, "This administrator handle is already in use.");
            }
            db.execute_args("UPDATE public.blog_user SET name = $2 WHERE id = $1 AND role = 'admin' AND enabled", admin.uuid, cmd.new_handle);
            auto ts = db.scalar_args("INSERT INTO public.admin_handle_rename_audit (principal_id, command_id, fingerprint, previous_handle, next_handle) "
                "VALUES ($1, $2, $3, $4, $5) RETURNING happened_at",
                admin.uuid, cmd.idempotency_key, fp, cmd.expected_handle, cmd.new_handle);
            std::int64_t happened_ms = ts ? ts->as_unix_ms() : unix_ms_now();
            db.execute_args("INSERT INTO public.admin_identity_audit (principal_id, action, happened_at, actor) "
                "VALUES ($1, 'rename-handle', $2, $3)",
                admin.uuid, pg::PgTimestamptz{happened_ms}, std::format("{}->{}", cmd.expected_handle, cmd.new_handle));
            receipt = wire::AdminHandleReceipt{cmd.new_handle, happened_ms, false};
        });
        if (need_proof) return http::Response::aeds_error(428, "MFA_PROOF_REQUIRED", {}, req.trace_id);
        if (runtime.session_cache) runtime.session_cache->invalidate_actor(admin.uuid, true);
        return aeds_no_store(receipt, admin.permission_session);
    }, {RatePolicy::Command, true});

    // Admin Reader Governance (4 routes: List, Status StepUp Begin/Complete, Status Execute)
    add_admin_route(router, runtime, Method::Get, wire::routes::AdminReaderAccounts, [](pg::PgConnection& db, const AuthenticatedActor& admin, const http::Request& req) {
        std::optional<bool> enabled_filter;
        if (auto st = req.query_bounded("status", 16)) {
            if (*st == "enabled") enabled_filter = true;
            else if (*st == "disabled") enabled_filter = false;
            else if (!st->empty() && *st != "all") throw BusinessError(Rejection::Invalid, "Invalid reader status filter.");
        }
        std::string kw = std::string(req.query_bounded("keyword", wire::limits::AdminReaderKeywordChars).value_or(""));
        std::string like_pat = kw.empty() ? "" : ("%" + escape_sql_like(kw) + "%");
        bool exact_acct = false;
        std::optional<std::int32_t> acct_filter;
        if (kw.size() > 1 && kw[0] == '#') {
            std::int32_t v = 0;
            auto [p, ec] = std::from_chars(kw.data() + 1, kw.data() + kw.size(), v);
            if (ec == std::errc{} && p == kw.data() + kw.size() && v > 0) { exact_acct = true; acct_filter = v; }
        } else if (!kw.empty()) {
            std::int32_t v = 0;
            auto [p, ec] = std::from_chars(kw.data(), kw.data() + kw.size(), v);
            if (ec == std::errc{} && p == kw.data() + kw.size() && v > 0) acct_filter = v;
        }
        auto after_acct_q = req.query_bounded("afterAccountId", 10);
        auto after_user_q = req.query_bounded("afterUserId", 36);
        if (after_acct_q.has_value() != after_user_q.has_value()) {
            throw BusinessError(Rejection::Invalid, "Invalid reader pagination cursor.");
        }
        bool has_cursor = after_acct_q.has_value();
        std::int32_t after_acct = 0;
        Uuid after_user{};
        if (has_cursor) {
            auto [p, ec] = std::from_chars(after_acct_q->data(), after_acct_q->data() + after_acct_q->size(), after_acct);
            auto u = Uuid::parse(*after_user_q);
            if (ec != std::errc{} || p != after_acct_q->data() + after_acct_q->size() || after_acct < 0 || !u || u->is_empty()) {
                throw BusinessError(Rejection::Invalid, "Invalid reader pagination cursor.");
            }
            after_user = *u;
        }

        auto rows = db.query_args("WITH matched AS ("
            "  SELECT u.id, u.name, u.enabled, u.generation, COALESCE(s.account_id, 0) AS account_id, COALESCE(h.display_name, '') AS display_name "
            "  FROM public.blog_user u "
            "  LEFT JOIN public.passkey_subject s ON s.user_id = u.id "
            "  LEFT JOIN public.comment_public_handle h ON h.user_id = u.id "
            "  WHERE u.role = 'user' AND ($1 = '' OR ($9 AND s.account_id = $3) OR (NOT $9 AND ("
            "        u.name ILIKE $2 ESCAPE '\\' OR COALESCE(h.display_name, '') ILIKE $2 ESCAPE '\\' OR ($3::int4 IS NOT NULL AND s.account_id = $3))))"
            "), totals AS ("
            "  SELECT COUNT(*) FILTER (WHERE $4::bool IS NULL OR enabled = $4)::int AS total, "
            "         COUNT(*) FILTER (WHERE enabled)::int AS enabled_total, "
            "         COUNT(*) FILTER (WHERE NOT enabled)::int AS disabled_total FROM matched"
            "), page AS ("
            "  SELECT m.id, m.name, m.enabled, m.generation, m.account_id, m.display_name FROM matched m "
            "  WHERE ($4::bool IS NULL OR m.enabled = $4) AND (NOT $5 OR (m.account_id, m.id) < ($6, $7)) "
            "  ORDER BY m.account_id DESC, m.id DESC LIMIT $8"
            ") "
            "SELECT t.total, t.enabled_total, t.disabled_total, p.id, p.account_id, p.name, p.display_name, p.enabled, p.generation, "
            "       COALESCE(pk.cnt, 0), EXISTS(SELECT 1 FROM public.site_recovery_key rk WHERE rk.user_id = p.id), "
            "       EXISTS(SELECT 1 FROM public.mfa_totp mt WHERE mt.user_id = p.id), COALESCE(sess.cnt, 0), COALESCE(cm.cnt, 0), "
            "       pk.registered_at, pk.last_used_at, ga.happened_at, COALESCE(ga.actor_handle, ''), COALESCE(ga.reason, '') "
            "FROM totals t "
            "LEFT JOIN page p ON true "
            "LEFT JOIN LATERAL (SELECT COUNT(*)::int AS cnt, MIN(c.created_at) AS registered_at, MAX(c.last_used_at) AS last_used_at "
            "                   FROM public.passkey_credential c WHERE c.user_id = p.id) pk ON p.id IS NOT NULL "
            "LEFT JOIN LATERAL (SELECT COUNT(*)::int AS cnt FROM public.user_session us "
            "                   WHERE us.user_id = p.id AND us.generation = p.generation AND us.expires_at > pg_catalog.clock_timestamp()) sess ON p.id IS NOT NULL "
            "LEFT JOIN LATERAL (SELECT COUNT(*)::int AS cnt FROM public.comment_account_owner co WHERE co.user_id = p.id) cm ON p.id IS NOT NULL "
            "LEFT JOIN LATERAL (SELECT a.happened_at, ap.name AS actor_handle, a.reason FROM public.admin_reader_governance_audit a "
            "                   JOIN public.blog_user ap ON ap.id = a.principal_id WHERE a.user_id = p.id ORDER BY a.id DESC LIMIT 1) ga ON p.id IS NOT NULL "
            "ORDER BY p.account_id DESC NULLS LAST, p.id DESC NULLS LAST",
            kw,
            like_pat,
            acct_filter ? pg::PgParam::i32(*acct_filter) : pg::PgParam::null(pg::oid::Int4),
            enabled_filter ? pg::PgParam::boolean(*enabled_filter) : pg::PgParam::null(pg::oid::Bool),
            has_cursor,
            after_acct,
            after_user,
            static_cast<std::int32_t>(wire::limits::AdminReaderPageSize) + 1,
            exact_acct);

        wire::AdminReaderAccountPage page{};
        for (const auto& r : rows.rows) {
            page.total = r[0].as_i32();
            page.enabled_total = r[1].as_i32();
            page.disabled_total = r[2].as_i32();
            if (r[3].is_null) continue;
            if (page.items.size() >= wire::limits::AdminReaderPageSize) {
                page.has_more = true;
                break;
            }
            wire::AdminReaderAccount item;
            item.user_id = r[3].as_uuid();
            item.account_id = r[4].as_i32();
            item.name = r[5].as_str();
            item.display_name = r[6].as_str();
            item.enabled = r[7].as_bool();
            item.generation = r[8].as_i64();
            item.passkey_count = r[9].as_i32();
            item.has_recovery_key = r[10].as_bool();
            item.has_totp = r[11].as_bool();
            item.active_session_count = r[12].as_i32();
            item.comment_count = r[13].as_i32();
            item.registered_at_unix_ms = r[14].is_null ? 0 : r[14].as_unix_ms();
            item.last_used_at_unix_ms = r[15].is_null ? 0 : r[15].as_unix_ms();
            item.last_governance_at_unix_ms = r[16].is_null ? 0 : r[16].as_unix_ms();
            item.last_governance_actor = r[17].as_str();
            item.last_governance_reason = r[18].as_str();
            page.items.push_back(std::move(item));
        }
        if (page.has_more && !page.items.empty()) {
            page.next_cursor_account_id = page.items.back().account_id;
            page.next_cursor_user_id = page.items.back().user_id;
        }
        return aeds_no_store(page, admin.permission_session);
    });

    router.add(Method::Post, wire::routes::AdminReaderStatusStepUpBegin, [&runtime](const http::Request& req) {
        auto cmd = wire::Aeds::decode_record<wire::AdminReaderStatusCommand>(
            req.require_aeds_body(wire::limits::AdminReaderStatusCommandFrameBytes),
            wire::limits::AdminReaderStatusCommandFrameBytes);
        if (cmd.user_id.is_empty() || cmd.expected_generation <= 0 || cmd.idempotency_key.is_empty() || cmd.reason.empty()) {
            throw BusinessError(Rejection::Invalid, "Invalid reader governance status command.");
        }
        auto fp = crypto::Sha384::hash(wire::Aeds::encode_record(cmd));
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        std::vector<std::uint8_t> frame;
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            auto urows = db.query_args("SELECT enabled, generation FROM public.blog_user WHERE id = $1 AND role = 'user'", cmd.user_id);
            if (urows.empty()) throw BusinessError(Rejection::NotFound, "Reader account not found.");
            if (urows[0][1].as_i64() != cmd.expected_generation || urows[0][0].as_bool() == cmd.target_enabled) {
                throw BusinessError(Rejection::Conflict, "The reader account state changed.");
            }
            frame = runtime.begin_admin_step_up(db, admin, AdminStepUpAction::ChangeReaderStatus, fp);
        });
        return aeds_no_store(std::move(frame));
    }, {RatePolicy::Command, true});

    add_admin_step_up_complete<AdminStepUpAction::ChangeReaderStatus>(router, runtime, wire::routes::AdminReaderStatusStepUpComplete);

    router.add(Method::Post, wire::routes::AdminReaderStatusExecute, [&runtime](const http::Request& req) {
        auto cmd = wire::Aeds::decode_record<wire::AdminReaderStatusCommand>(
            req.require_aeds_body(wire::limits::AdminReaderStatusCommandFrameBytes),
            wire::limits::AdminReaderStatusCommandFrameBytes);
        if (cmd.user_id.is_empty() || cmd.expected_generation <= 0 || cmd.idempotency_key.is_empty() || cmd.reason.empty()) {
            throw BusinessError(Rejection::Invalid, "Invalid reader governance status command.");
        }
        auto fp = crypto::Sha384::hash(wire::Aeds::encode_record(cmd));
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, true);
        wire::AdminReaderStatusReceipt receipt{};
        bool need_proof = false;

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            auto ex = db.query_args("SELECT fingerprint, user_id, next_enabled, next_generation, revoked_session_count, happened_at "
                "FROM public.admin_reader_governance_audit WHERE principal_id = $1 AND command_id = $2",
                admin.uuid, cmd.idempotency_key);
            if (!ex.empty()) {
                if (!crypto::fixed_time_equals(ex[0][0].as_bytes(), fp)) {
                    throw BusinessError(Rejection::Conflict, "This administrator command key is already in use.");
                }
                receipt = wire::AdminReaderStatusReceipt{
                    ex[0][1].as_uuid(), ex[0][2].as_bool(), ex[0][3].as_i64(), ex[0][4].as_i32(), ex[0][5].as_unix_ms(), true
                };
                return;
            }
            if (!runtime.consume_admin_step_up_proof(db, admin, AdminStepUpAction::ChangeReaderStatus,
                                                     req.header(wire::headers::MfaProof), fp)) {
                need_proof = true;
                return;
            }
            std::array<pg::PgParam, 1> up = {pg::PgParam::uuid(cmd.user_id)};
            auto urows = db.query("SELECT enabled, generation FROM public.blog_user WHERE id = $1 AND role = 'user' FOR UPDATE", up);
            if (urows.empty()) throw BusinessError(Rejection::NotFound, "Reader account not found.");
            bool prev_enabled = urows[0][0].as_bool();
            if (urows[0][1].as_i64() != cmd.expected_generation || prev_enabled == cmd.target_enabled) {
                throw BusinessError(Rejection::Conflict, "The reader account state changed.");
            }
            auto ng = db.scalar_args("UPDATE public.blog_user SET enabled = $2, generation = generation + 1, generation_changed_at = pg_catalog.clock_timestamp() WHERE id = $1 RETURNING generation",
                cmd.user_id, cmd.target_enabled);
            std::int64_t next_gen = ng ? ng->as_i64() : (cmd.expected_generation + 1);
            std::int32_t revoked = 0;
            if (!cmd.target_enabled) {
                auto rc = db.scalar_args("WITH deleted AS (DELETE FROM public.user_session WHERE user_id = $1 RETURNING generation, expires_at) "
                    "SELECT COUNT(*) FILTER (WHERE generation = $2 AND expires_at > pg_catalog.clock_timestamp())::int FROM deleted",
                    cmd.user_id, cmd.expected_generation);
                if (rc) revoked = rc->as_i32();
                db.execute("DELETE FROM public.mfa_setup WHERE user_id = $1", up);
                db.execute("DELETE FROM public.mfa_flow WHERE user_id = $1", up);
                db.execute("DELETE FROM public.site_recovery_flow WHERE user_id = $1", up);
                db.execute("DELETE FROM public.site_recovery_rebind WHERE user_id = $1", up);
            }
            db.execute("DELETE FROM public.login_ticket WHERE user_id = $1", up);
            db.execute("DELETE FROM public.passkey_challenge WHERE user_id = $1", up);

            auto ts = db.scalar_args("INSERT INTO public.admin_reader_governance_audit "
                "(user_id, principal_id, command_id, fingerprint, previous_enabled, next_enabled, "
                " previous_generation, next_generation, revoked_session_count, reason) "
                "VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10) RETURNING happened_at",
                cmd.user_id,
                admin.uuid,
                cmd.idempotency_key,
                fp,
                prev_enabled,
                cmd.target_enabled,
                cmd.expected_generation,
                next_gen,
                revoked,
                cmd.reason);
            receipt = wire::AdminReaderStatusReceipt{
                cmd.user_id, cmd.target_enabled, next_gen, revoked, ts ? ts->as_unix_ms() : unix_ms_now(), false
            };
        });
        if (need_proof) return http::Response::aeds_error(428, "MFA_PROOF_REQUIRED", {}, req.trace_id);
        if (runtime.session_cache) runtime.session_cache->invalidate_actor(cmd.user_id, false);
        return aeds_no_store(receipt, admin.permission_session);
    }, {RatePolicy::Command, true});
}

} // namespace fsus::server
