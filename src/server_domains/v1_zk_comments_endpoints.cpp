module fsus.server.domains;

import std;
import fsus.types;
import fsus.resources;
import fsus.sys;
import fsus.crypto;
import fsus.v1_crypto;
import fsus.json;
import fsus.aeds;
import fsus.contracts;
import fsus.pg;
import fsus.http;
import fsus.server.context;

namespace fsus::server {

namespace {

[[nodiscard]] std::span<const std::uint8_t> as_bytes(std::string_view s) noexcept {
    return std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(s.data()), s.size());
}

[[nodiscard]] http::Response aeds_json_resp(const json::Value& v, wire::FrameType ft = wire::FrameType::EmptySuccess) {
    std::string s = json::stringify(v);
    auto resp = http::Response::aeds_owned(wire::Aeds::encode(ft, as_bytes(s)));
    resp.set_no_store();
    return resp;
}

[[nodiscard]] json::Value decode_aeds_json_body(const http::Request& req, std::size_t max_bytes = 65536) {
    if (req.body.empty()) return json::Value(json::Object{});
    auto raw = req.require_aeds_body(max_bytes);
    wire::FrameType ft{};
    auto payload = wire::Aeds::decode_any(raw, ft);
    if (payload.empty()) return json::Value(json::Object{});
    auto parsed = json::parse(payload);
    if (!parsed || !parsed->is_object()) throw BusinessError(Rejection::Invalid, "Expected JSON object inside AEDS frame.");
    return std::move(*parsed);
}

[[nodiscard]] std::optional<std::int64_t> parse_i64(std::string_view s) noexcept {
    if (s.empty() || s.size() > 19) return std::nullopt;
    std::int64_t v = 0;
    auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    if (ec != std::errc{} || ptr != s.data() + s.size()) return std::nullopt;
    return v;
}

void reject_credentials_on_anonymous_surface(const http::Request& req) {
    if (req.header("Cookie").has_value() || req.header("Authorization").has_value()) {
        throw BusinessError(Rejection::Invalid, "Anonymous ZK endpoints strictly forbid session cookies or Authorization headers.");
    }
}

struct BlindIssuerRecord {
    std::string key_id;
    v1_crypto::BlindRsaKeyPair kp;
    std::string pub_hash_hex;
};

// Lazily ensures epoch 1, identity root, revocation accumulator v0, and an active RFC 9474 Blind RSA issuer key exist
BlindIssuerRecord ensure_blind_issuer(ServerRuntimeContext& runtime, pg::PgConnection& db) {
    auto rows = db.query("SELECT key_id, n_hex, e_hex, d_hex FROM public.v1_anon_blind_issuer_key WHERE active ORDER BY created_at DESC LIMIT 1");
    if (!rows.empty()) {
        BlindIssuerRecord rec;
        rec.key_id = rows[0][0].as_str();
        rec.kp.pub.n = *v1_crypto::BigUint::from_hex(rows[0][1].as_str());
        rec.kp.pub.e = *v1_crypto::BigUint::from_hex(rows[0][2].as_str());
        rec.kp.pub.mod_bytes = (rec.kp.pub.n.bit_length() + 7) / 8;
        rec.kp.d = *v1_crypto::BigUint::from_hex(rows[0][3].as_str());
        rec.pub_hash_hex = to_lower_hex(crypto::Sha256::hash(rows[0][1].as_str() + ":" + rows[0][2].as_str()));
        return rec;
    }

    auto kp = v1_crypto::blind_rsa_generate_key(1024);
    std::string kid = "blind-rsa-v1";
    std::string n_hex = kp.pub.n.to_hex();
    std::string e_hex = kp.pub.e.to_hex();
    std::string d_hex = kp.d.to_hex();
    std::string init_root = to_lower_hex(crypto::Sha256::hash("fsus.anonymous.comment.v5:genesis-root"));
    std::string salt_hex = to_lower_hex(crypto::random_bytes(32));

    runtime.lease.run_protected_on(db, [&](pg::PgConnection& txdb) {
        std::array<pg::PgParam, 5> kp_p = {
            pg::PgParam::text(kid), pg::PgParam::text(n_hex), pg::PgParam::text(e_hex),
            pg::PgParam::text(d_hex), pg::PgParam::i32(1024),
        };
        txdb.execute(
            "INSERT INTO public.v1_anon_blind_issuer_key (key_id, n_hex, e_hex, d_hex, bits, active) "
            "VALUES ($1, $2, $3, $4, $5, true) ON CONFLICT (key_id) DO NOTHING", kp_p);

        std::array<pg::PgParam, 3> ep_p = {
            pg::PgParam::text("fsus.anonymous.comment.v5"),
            pg::PgParam::text(resources::zk_comment_v5_circuit_json()),
            pg::PgParam::text(salt_hex),
        };
        txdb.execute(
            "INSERT INTO public.v1_anon_credential_epoch (epoch, circuit_id, vk_json, salt_hex, expires_at, active) "
            "VALUES (1, $1, $2, $3, pg_catalog.clock_timestamp() + interval '90 days', true) ON CONFLICT (epoch) DO NOTHING", ep_p);

        std::array<pg::PgParam, 1> rp = {pg::PgParam::text(init_root)};
        if (!txdb.scalar("SELECT 1 FROM public.v1_anon_identity_root WHERE epoch = 1 LIMIT 1")) {
            txdb.execute("INSERT INTO public.v1_anon_identity_root (epoch, root_hex, member_count, status) VALUES (1, $1, 0, 'active')", rp);
        }
        std::array<pg::PgParam, 2> rvp = {pg::PgParam::text(init_root), pg::PgParam::bytea(as_bytes("{}"))};
        txdb.execute(
            "INSERT INTO public.v1_anon_revocation_accumulator (epoch, version, root_hex, payload) "
            "VALUES (1, 0, $1, $2) ON CONFLICT (epoch, version) DO NOTHING", rvp);
    });

    BlindIssuerRecord rec{kid, std::move(kp), to_lower_hex(crypto::Sha256::hash(n_hex + ":" + e_hex))};
    return rec;
}

// One-time management challenge cache (memory-bounded) for Ed25519 anonymous comment self-management
struct AnonMgmtChallenge {
    std::int64_t comment_id = 0;
    std::string purpose;
    std::int64_t expires_ms = 0;
};

struct AnonMgmtStore {
    std::mutex mu;
    std::unordered_map<std::string, AnonMgmtChallenge> challenges;

    std::string issue(std::int64_t cid, std::string purpose) {
        std::string nonce = to_lower_hex(crypto::random_bytes(24));
        const std::int64_t now = unix_ms_now();
        std::lock_guard lk(mu);
        if (challenges.size() > 4096) {
            for (auto it = challenges.begin(); it != challenges.end();) {
                if (it->second.expires_ms <= now) it = challenges.erase(it);
                else ++it;
            }
        }
        challenges[nonce] = AnonMgmtChallenge{cid, std::move(purpose), now + 5 * 60 * 1000LL};
        return nonce;
    }

    bool consume(std::string_view nonce, std::int64_t cid, std::string_view expected_purpose) {
        std::lock_guard lk(mu);
        auto it = challenges.find(std::string(nonce));
        if (it == challenges.end()) return false;
        bool ok = (it->second.comment_id == cid && it->second.purpose == expected_purpose && it->second.expires_ms > unix_ms_now());
        challenges.erase(it);
        return ok;
    }
};

AnonMgmtStore& anon_mgmt_store() {
    static AnonMgmtStore st;
    return st;
}

[[nodiscard]] bool verify_anon_mgmt_sig(
    pg::PgConnection& db,
    std::int64_t cid,
    std::string_view nonce,
    std::string_view sig_hex,
    std::string_view extra_msg,
    std::int32_t& out_article_id) {
    std::array<pg::PgParam, 1> p = {pg::PgParam::i64(cid)};
    auto rows = db.query("SELECT article_id, mgmt_pubkey_hex FROM public.v1_anon_comment_meta WHERE comment_id = $1", p);
    if (rows.empty()) return false;
    out_article_id = rows[0][0].as_i32();
    auto pk = from_hex(rows[0][1].as_str(), false);
    auto sig = from_hex(sig_hex, false);
    if (!pk || pk->size() != 32 || !sig || sig->size() != 64) return false;
    std::string msg = std::format("fsus:anon-mgmt:{}:{}:{}", cid, nonce, extra_msg);
    return crypto::ed25519_verify(
        std::span<const std::uint8_t, 32>(pk->data(), 32),
        as_bytes(msg),
        std::span<const std::uint8_t, 64>(sig->data(), 64));
}

} // namespace

void map_v1_zk_comments_endpoints(http::Router& router, ServerRuntimeContext& runtime) {
    using http::Method;
    using http::RatePolicy;

    // =========================================================================
    // 1. Anonymous Credential Infrastructure (7 routes)
    // =========================================================================
    router.add(Method::Get, "/api/binary/anonymous-credential/root", [&runtime](const http::Request&) {
        auto conn = runtime.pool.acquire(pg::DbClass::PublicRead);
        auto issuer = ensure_blind_issuer(runtime, conn.get());
        auto root_r = conn.get().query("SELECT epoch, root_hex, member_count FROM public.v1_anon_identity_root WHERE status = 'active' ORDER BY id DESC LIMIT 1");
        auto rev_r = conn.get().query("SELECT version, root_hex FROM public.v1_anon_revocation_accumulator ORDER BY epoch DESC, version DESC LIMIT 1");
        json::Object o;
        o.emplace_back("circuitId", "fsus.anonymous.comment.v5");
        o.emplace_back("publicInputLayoutVersion", std::int64_t{6});
        o.emplace_back("epoch", static_cast<std::int64_t>(root_r.empty() ? 1 : root_r[0][0].as_i32()));
        o.emplace_back("credentialRoot", root_r.empty() ? "" : root_r[0][1].as_str());
        o.emplace_back("memberCount", static_cast<std::int64_t>(root_r.empty() ? 0 : root_r[0][2].as_i32()));
        o.emplace_back("revocationVersion", rev_r.empty() ? std::int64_t{0} : rev_r[0][0].as_i64());
        o.emplace_back("revocationRoot", rev_r.empty() ? "" : rev_r[0][1].as_str());
        o.emplace_back("issuerPublicKeyHash", issuer.pub_hash_hex);
        return aeds_json_resp(json::Value(std::move(o)));
    }, {RatePolicy::Query});

    router.add(Method::Get, "/api/binary/anonymous-credential/circuit", [&runtime](const http::Request&) {
        auto conn = runtime.pool.acquire(pg::DbClass::PublicRead);
        (void)ensure_blind_issuer(runtime, conn.get());
        auto ep = conn.get().query("SELECT epoch, circuit_id, vk_json FROM public.v1_anon_credential_epoch WHERE active ORDER BY epoch DESC LIMIT 1");
        json::Object o;
        o.emplace_back("epoch", static_cast<std::int64_t>(ep.empty() ? 1 : ep[0][0].as_i32()));
        o.emplace_back("circuitId", ep.empty() ? "fsus.anonymous.comment.v5" : ep[0][1].as_str());
        o.emplace_back("proofSystem", "Groth16");
        o.emplace_back("curve", "bn254");
        o.emplace_back("specJson", std::string(resources::zk_comment_v5_circuit_json()));
        o.emplace_back("vkConfigured", !ep.empty() && v1_crypto::parse_groth16_vk_json(ep[0][2].as_str()).has_value());
        return aeds_json_resp(json::Value(std::move(o)));
    }, {RatePolicy::Query});

    router.add(Method::Get, "/api/binary/anonymous-credential/revocation/{epoch:long}/{version:long}/{revocationRoot}/full.aeds",
               [&runtime](const http::Request& req) {
        auto ep = parse_i64(req.route_param("epoch").value_or("")).value_or(1);
        auto ver = parse_i64(req.route_param("version").value_or("")).value_or(0);
        auto rroot = std::string(req.route_param("revocationRoot").value_or(""));
        auto conn = runtime.pool.acquire(pg::DbClass::PublicRead);
        std::array<pg::PgParam, 3> p = {pg::PgParam::i32(static_cast<std::int32_t>(ep)), pg::PgParam::i64(ver), pg::PgParam::text(rroot)};
        auto rows = conn.get().query(
            "SELECT root_hex, payload FROM public.v1_anon_revocation_accumulator WHERE epoch = $1 AND version = $2 AND root_hex = $3", p);
        if (rows.empty()) throw BusinessError(Rejection::NotFound, "Revocation snapshot not found.");
        auto b = rows[0][1].as_bytes();
        auto resp = http::Response::aeds_owned(wire::Aeds::encode(wire::FrameType::EmptySuccess, b));
        resp.set_header("Cache-Control", "public, max-age=300, immutable");
        return resp;
    }, {RatePolicy::Query});

    router.add(Method::Get, "/api/binary/anonymous-credential/revocation/{epoch:long}/{version:long}/{revocationRoot}/delta/{baseVersion:long}.aeds",
               [&runtime](const http::Request& req) {
        auto ep = parse_i64(req.route_param("epoch").value_or("")).value_or(1);
        auto ver = parse_i64(req.route_param("version").value_or("")).value_or(0);
        auto base_v = parse_i64(req.route_param("baseVersion").value_or("")).value_or(0);
        auto conn = runtime.pool.acquire(pg::DbClass::PublicRead);
        std::array<pg::PgParam, 3> p = {pg::PgParam::i32(static_cast<std::int32_t>(ep)), pg::PgParam::i64(base_v), pg::PgParam::i64(ver)};
        auto rows = conn.get().query(
            "SELECT version, root_hex FROM public.v1_anon_revocation_accumulator WHERE epoch = $1 AND version > $2 AND version <= $3 ORDER BY version ASC", p);
        json::Array steps;
        for (const auto& r : rows.rows) {
            json::Object s;
            s.emplace_back("version", r[0].as_i64());
            s.emplace_back("rootHex", r[1].as_str());
            steps.emplace_back(std::move(s));
        }
        json::Object out;
        out.emplace_back("epoch", ep);
        out.emplace_back("baseVersion", base_v);
        out.emplace_back("targetVersion", ver);
        out.emplace_back("steps", std::move(steps));
        return aeds_json_resp(json::Value(std::move(out)));
    }, {RatePolicy::Query});

    // Fail-closed retired V1 revocation witness endpoint (410 Gone)
    router.add(Method::Post, "/api/binary/anonymous-credential/revocation-witness", [](const http::Request& req) {
        return http::Response::aeds_error(410, "RETIRED_REVOCATION_WITNESS_ENDPOINT", {}, req.trace_id);
    }, {RatePolicy::Command});

    router.add(Method::Get, "/api/binary/anonymous-credential/blind-issuer", [&runtime](const http::Request&) {
        auto conn = runtime.pool.acquire(pg::DbClass::PublicRead);
        auto issuer = ensure_blind_issuer(runtime, conn.get());
        json::Object o;
        o.emplace_back("keyId", issuer.key_id);
        o.emplace_back("scheme", "rfc9474-rsabssa-sha256-pss");
        o.emplace_back("nHex", issuer.kp.pub.n.to_hex());
        o.emplace_back("eHex", issuer.kp.pub.e.to_hex());
        o.emplace_back("modBytes", static_cast<std::int64_t>(issuer.kp.pub.mod_bytes));
        o.emplace_back("issuerPublicKeyHash", issuer.pub_hash_hex);
        return aeds_json_resp(json::Value(std::move(o)));
    }, {RatePolicy::Query});

    router.add(Method::Post, "/api/binary/anonymous-credential/blind-issue", [&runtime](const http::Request& req) {
        auto doc = decode_aeds_json_body(req);
        std::string blinded_hex = doc.find("blindedMessageHex") ? std::string(doc.find("blindedMessageHex")->as_str()) : "";
        auto blinded_bytes = from_hex(blinded_hex, false);
        if (!blinded_bytes || blinded_bytes->empty()) {
            throw BusinessError(Rejection::Invalid, "Missing or invalid blindedMessageHex.");
        }
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        (void)runtime.require_reader(conn.get(), req);
        auto issuer = ensure_blind_issuer(runtime, conn.get());

        auto bsig = v1_crypto::blind_rsa_sign(issuer.kp, *blinded_bytes);
        if (!bsig) throw BusinessError(Rejection::Invalid, "Blinded message does not match issuer modulus length.");

        // Update anonymity set root & member count (never stores reader_id -> blinded_msg link!)
        std::string new_root = to_lower_hex(crypto::Sha256::hash(std::format("anon-root:{}:{}", issuer.pub_hash_hex, unix_ms_now())));
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 1> rp = {pg::PgParam::text(new_root)};
            db.execute(
                "UPDATE public.v1_anon_identity_root SET root_hex = $1, member_count = member_count + 1 "
                "WHERE id = (SELECT id FROM public.v1_anon_identity_root WHERE status = 'active' ORDER BY id DESC LIMIT 1)", rp);
        });

        json::Object o;
        o.emplace_back("keyId", issuer.key_id);
        o.emplace_back("epoch", std::int64_t{1});
        o.emplace_back("blindSignatureHex", to_lower_hex(*bsig));
        o.emplace_back("credentialRoot", new_root);
        return aeds_json_resp(json::Value(std::move(o)));
    }, {RatePolicy::Command});

    // =========================================================================
    // 2. Credential-Free Anonymous Comment Ticket & Submission + Management (8 routes)
    // =========================================================================
    router.add(Method::Post, "/api/binary/comment/anonymous-ticket", [&runtime](const http::Request& req) {
        reject_credentials_on_anonymous_surface(req);
        auto doc = decode_aeds_json_body(req, 32768);
        std::int32_t article_id = doc.find("articleId") ? static_cast<std::int32_t>(doc.find("articleId")->as_i64(0)) : 0;
        std::string scope = doc.find("scope") ? std::string(doc.find("scope")->as_str()) : "";
        std::string nullifier = doc.find("nullifierHash") ? std::string(doc.find("nullifierHash")->as_str()) : "";
        std::int32_t epoch = doc.find("epoch") ? static_cast<std::int32_t>(doc.find("epoch")->as_i64(1)) : 1;

        std::string expected_top = std::format("comment:v1:article:{}:top", article_id);
        std::string expected_thread_prefix = std::format("comment:v1:article:{}:thread:", article_id);
        if (article_id <= 0 || nullifier.size() < 32 || nullifier.size() > 128 ||
            (scope != expected_top && !scope.starts_with(expected_thread_prefix))) {
            throw BusinessError(Rejection::Invalid, "Invalid anonymous comment scope or nullifier.");
        }

        auto conn = runtime.pool.acquire(pg::DbClass::PublicRead);
        auto issuer = ensure_blind_issuer(runtime, conn.get());

        // Check nullifier not blocked or already consumed for this article
        std::array<pg::PgParam, 3> np = {pg::PgParam::i32(epoch), pg::PgParam::text(nullifier), pg::PgParam::i32(article_id)};
        auto ex_n = conn.get().query("SELECT blocked FROM public.v1_anon_nullifier WHERE epoch = $1 AND nullifier_hex = $2 AND article_id = $3", np);
        if (!ex_n.empty()) {
            if (ex_n[0][0].as_bool()) throw BusinessError(Rejection::Forbidden, "Anonymous credential nullifier is blocked.");
            throw BusinessError(Rejection::Conflict, "Anonymous credential nullifier already used for this article.");
        }

        // Verify cryptographic proof: EITHER Groth16 BN254 proof (against epoch VK or inline VK) OR RFC 9474 unblinded RSA-PSS credential!
        bool verified = false;
        if (const auto* proof_v = doc.find("proof"); proof_v && doc.find("publicInputs")) {
            std::string pjson = json::stringify(*proof_v);
            auto proof = v1_crypto::parse_groth16_proof_json(pjson);
            std::optional<v1_crypto::Groth16VerifyingKey> vk;
            std::array<pg::PgParam, 1> ep_p = {pg::PgParam::i32(epoch)};
            if (auto vkr = conn.get().scalar("SELECT vk_json FROM public.v1_anon_credential_epoch WHERE epoch = $1 AND active", ep_p)) {
                vk = v1_crypto::parse_groth16_vk_json(vkr->as_str());
            }
            if (proof && vk && doc.find("publicInputs")->is_array()) {
                std::vector<v1_crypto::Bn254Scalar> inputs;
                for (const auto& iv : doc.find("publicInputs")->as_array()) {
                    if (auto sc = v1_crypto::Bn254Scalar::from_dec_or_hex(iv.as_str())) inputs.push_back(*sc);
                }
                verified = v1_crypto::groth16_verify(*vk, *proof, inputs);
            }
        } else if (doc.find("credentialMessage") && doc.find("credentialSignatureHex")) {
            auto msg_s = doc.find("credentialMessage")->as_str();
            auto sig_b = from_hex(doc.find("credentialSignatureHex")->as_str(), false);
            if (sig_b) {
                verified = v1_crypto::blind_rsa_verify(issuer.kp.pub, as_bytes(msg_s), *sig_b);
            }
        }
        if (!verified) {
            throw BusinessError(Rejection::Unauthorized, "ZK Groth16 or Blind RSA-PSS anonymous credential verification failed.");
        }

        const std::int64_t exp_ms = unix_ms_now() + 3 * 60 * 1000LL;
        std::string payload = std::format("{}|{}|{}|{}|{}", epoch, article_id, scope, nullifier, exp_ms);
        std::string mac = to_lower_hex(crypto::hmac_sha256(runtime.pow_hmac_key, as_bytes(payload)));
        std::string ticket = base64url_encode(as_bytes(payload)) + "." + mac;

        json::Object o;
        o.emplace_back("ticket", ticket);
        o.emplace_back("epoch", static_cast<std::int64_t>(epoch));
        o.emplace_back("scope", scope);
        o.emplace_back("expiresAtUtc", format_iso8601_utc(exp_ms));
        return aeds_json_resp(json::Value(std::move(o)));
    }, {RatePolicy::Command});

    router.add(Method::Post, "/api/binary/comment/anonymous", [&runtime](const http::Request& req) {
        reject_credentials_on_anonymous_surface(req);
        auto doc = decode_aeds_json_body(req, 32768);
        std::string ticket = doc.find("ticket") ? std::string(doc.find("ticket")->as_str()) : "";
        std::string body = doc.find("body") ? std::string(doc.find("body")->as_str()) : "";
        std::string display_name = doc.find("displayName") ? std::string(doc.find("displayName")->as_str()) : "Anonymous";
        std::string mgmt_pk = doc.find("managementPublicKeyHex") ? std::string(doc.find("managementPublicKeyHex")->as_str()) : "";
        std::int64_t parent_id = doc.find("parentId") ? doc.find("parentId")->as_i64(0) : 0;

        auto dot = ticket.find('.');
        if (dot == std::string::npos || body.empty() || body.size() > wire::limits::PublicCommentBodyBytes || mgmt_pk.size() != 64) {
            throw BusinessError(Rejection::Invalid, "Invalid anonymous comment payload or management Ed25519 key.");
        }
        auto raw_pay = base64url_decode(ticket.substr(0, dot));
        auto sig_b = from_hex(ticket.substr(dot + 1), false);
        if (!raw_pay || !sig_b) throw BusinessError(Rejection::Unauthorized, "Malformed anonymous ticket.");
        std::string pay_str(reinterpret_cast<const char*>(raw_pay->data()), raw_pay->size());
        auto exp_mac = crypto::hmac_sha256(runtime.pow_hmac_key, as_bytes(pay_str));
        if (!crypto::fixed_time_equals(*sig_b, exp_mac)) throw BusinessError(Rejection::Unauthorized, "Invalid anonymous ticket signature.");

        // Parse epoch|article_id|scope|nullifier|exp_ms
        std::vector<std::string> parts;
        for (std::size_t pos = 0; pos <= pay_str.size();) {
            auto bar = pay_str.find('|', pos);
            if (bar == std::string::npos) { parts.push_back(pay_str.substr(pos)); break; }
            parts.push_back(pay_str.substr(pos, bar - pos));
            pos = bar + 1;
        }
        if (parts.size() != 5) throw BusinessError(Rejection::Unauthorized, "Corrupt anonymous ticket.");
        std::int32_t epoch = static_cast<std::int32_t>(parse_i64(parts[0]).value_or(0));
        std::int32_t article_id = static_cast<std::int32_t>(parse_i64(parts[1]).value_or(0));
        std::string scope = parts[2];
        std::string nullifier = parts[3];
        std::int64_t exp_ms = parse_i64(parts[4]).value_or(0);
        if (unix_ms_now() > exp_ms) throw BusinessError(Rejection::Unauthorized, "Anonymous comment ticket expired.");

        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        std::string region = std::string(req.header("X-Fsus-Region").value_or(""));
        auto screen = screen_comment_content(runtime, conn.get(), article_id, region, body, true);
        if (screen.blocked) throw BusinessError(Rejection::Forbidden, screen.reason);

        std::int64_t cid = 0;
        std::int16_t init_status = screen.requires_moderation ? 0 : 1;
        auto proof_sha = crypto::Sha256::hash(ticket);

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 3> np = {pg::PgParam::i32(epoch), pg::PgParam::text(nullifier), pg::PgParam::i32(article_id)};
            if (db.execute(
                    "INSERT INTO public.v1_anon_nullifier (epoch, nullifier_hex, article_id) VALUES ($1, $2, $3) ON CONFLICT DO NOTHING", np) == 0) {
                throw BusinessError(Rejection::Conflict, "Anonymous nullifier already consumed.");
            }
            cid = db.scalar("SELECT nextval(pg_get_serial_sequence('public.comment', 'id'))")->as_i64();
            if (parent_id > 0) {
                std::array<pg::PgParam, 2> pp = {pg::PgParam::i32(article_id), pg::PgParam::i64(parent_id)};
                auto pr = db.query("SELECT root_id, depth FROM public.comment WHERE article_id = $1 AND id = $2 AND moderation_status = 1 AND NOT deleted", pp);
                if (pr.empty()) throw BusinessError(Rejection::NotFound, "Parent comment not available.");
                std::int64_t root_id = pr[0][0].as_i64();
                std::int32_t pd = pr[0][1].as_i32();
                std::array<pg::PgParam, 10> ip = {
                    pg::PgParam::i32(article_id), pg::PgParam::i64(cid), pg::PgParam::i64(parent_id),
                    pg::PgParam::i64(root_id), pg::PgParam::i32(pd), pg::PgParam::i32(pd + 1),
                    pg::PgParam::i16(init_status), pg::PgParam::text(body), pg::PgParam::text(display_name), pg::PgParam::text(scope),
                };
                db.execute(
                    "INSERT INTO public.comment (article_id, id, parent_id, root_id, parent_depth, reply_to_id, depth, "
                    " moderation_status, deleted, body, author_mode, display_name, display_language, scope_label, created_at) "
                    "VALUES ($1, $2, $3, $4, $5, $3, $6, $7, false, $8, 1, $9, 'zh-CN', $10, pg_catalog.clock_timestamp())", ip);
            } else {
                std::array<pg::PgParam, 6> ip = {
                    pg::PgParam::i32(article_id), pg::PgParam::i64(cid), pg::PgParam::i16(init_status),
                    pg::PgParam::text(body), pg::PgParam::text(display_name), pg::PgParam::text(scope),
                };
                db.execute(
                    "INSERT INTO public.comment (article_id, id, parent_id, root_id, parent_depth, reply_to_id, depth, "
                    " moderation_status, deleted, body, author_mode, display_name, display_language, scope_label, created_at) "
                    "VALUES ($1, $2, NULL, $2, NULL, NULL, 0, $3, false, $4, 1, $5, 'zh-CN', $6, pg_catalog.clock_timestamp())", ip);
            }

            std::array<pg::PgParam, 4> un = {pg::PgParam::i64(cid), pg::PgParam::i32(epoch), pg::PgParam::text(nullifier), pg::PgParam::i32(article_id)};
            db.execute("UPDATE public.v1_anon_nullifier SET comment_id = $1 WHERE epoch = $2 AND nullifier_hex = $3 AND article_id = $4", un);

            std::array<pg::PgParam, 6> mp = {
                pg::PgParam::i32(article_id), pg::PgParam::i64(cid), pg::PgParam::i32(epoch),
                pg::PgParam::text(nullifier), pg::PgParam::text(mgmt_pk), pg::PgParam::bytea(proof_sha),
            };
            db.execute(
                "INSERT INTO public.v1_anon_comment_meta (article_id, comment_id, epoch, nullifier_hex, mgmt_pubkey_hex, proof_sha256) "
                "VALUES ($1, $2, $3, $4, $5, $6)", mp);
        });

        json::Object o;
        o.emplace_back("articleId", static_cast<std::int64_t>(article_id));
        o.emplace_back("commentId", cid);
        o.emplace_back("moderationStatus", static_cast<std::int64_t>(init_status));
        o.emplace_back("spamScore", screen.spam_score);
        return aeds_json_resp(json::Value(std::move(o)));
    }, {RatePolicy::Command});

    // Anonymous Comment Self-Management (Ed25519 challenge-response, strictly credential-free!)
    router.add(Method::Post, "/api/binary/comment/{id:long}/management/challenge", [](const http::Request& req) {
        reject_credentials_on_anonymous_surface(req);
        auto cid = parse_i64(req.route_param("id").value_or(""));
        if (!cid || *cid <= 0) throw BusinessError(Rejection::NotFound, "Comment not found.");
        auto doc = decode_aeds_json_body(req);
        std::string purpose = doc.find("purpose") ? std::string(doc.find("purpose")->as_str()) : "status";
        std::string nonce = anon_mgmt_store().issue(*cid, purpose);
        json::Object o;
        o.emplace_back("commentId", *cid);
        o.emplace_back("purpose", purpose);
        o.emplace_back("nonce", nonce);
        return aeds_json_resp(json::Value(std::move(o)));
    }, {RatePolicy::Command});

    router.add(Method::Post, "/api/binary/comment/{id:long}/management/status", [&runtime](const http::Request& req) {
        reject_credentials_on_anonymous_surface(req);
        auto cid = parse_i64(req.route_param("id").value_or("")).value_or(0);
        auto doc = decode_aeds_json_body(req);
        std::string nonce = doc.find("nonce") ? std::string(doc.find("nonce")->as_str()) : "";
        std::string sig = doc.find("signatureHex") ? std::string(doc.find("signatureHex")->as_str()) : "";
        if (!anon_mgmt_store().consume(nonce, cid, "status")) throw BusinessError(Rejection::Unauthorized, "Challenge expired.");
        auto conn = runtime.pool.acquire(pg::DbClass::PublicRead);
        std::int32_t art_id = 0;
        if (!verify_anon_mgmt_sig(conn.get(), cid, nonce, sig, "status", art_id)) throw BusinessError(Rejection::Unauthorized, "Invalid Ed25519 management signature.");
        std::array<pg::PgParam, 2> p = {pg::PgParam::i32(art_id), pg::PgParam::i64(cid)};
        auto r = conn.get().query("SELECT moderation_status, deleted, moderation_version FROM public.comment WHERE article_id = $1 AND id = $2", p);
        if (r.empty()) throw BusinessError(Rejection::NotFound, "Comment not found.");
        json::Object o;
        o.emplace_back("commentId", cid);
        o.emplace_back("moderationStatus", static_cast<std::int64_t>(r[0][0].as_i16()));
        o.emplace_back("deleted", r[0][1].as_bool());
        o.emplace_back("version", r[0][2].as_i64());
        return aeds_json_resp(json::Value(std::move(o)));
    }, {RatePolicy::Command});

    router.add(Method::Post, "/api/binary/comment/{id:long}/management/edit", [&runtime](const http::Request& req) {
        reject_credentials_on_anonymous_surface(req);
        auto cid = parse_i64(req.route_param("id").value_or("")).value_or(0);
        auto doc = decode_aeds_json_body(req);
        std::string nonce = doc.find("nonce") ? std::string(doc.find("nonce")->as_str()) : "";
        std::string sig = doc.find("signatureHex") ? std::string(doc.find("signatureHex")->as_str()) : "";
        std::string content = doc.find("content") ? std::string(doc.find("content")->as_str()) : "";
        if (content.empty() || !anon_mgmt_store().consume(nonce, cid, "edit")) throw BusinessError(Rejection::Unauthorized, "Invalid challenge or content.");
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        std::int32_t art_id = 0;
        if (!verify_anon_mgmt_sig(conn.get(), cid, nonce, sig, content, art_id)) throw BusinessError(Rejection::Unauthorized, "Invalid Ed25519 management signature.");
        auto screen = screen_comment_content(runtime, conn.get(), art_id, "", content, true);
        if (screen.blocked) throw BusinessError(Rejection::Forbidden, screen.reason);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 3> p = {pg::PgParam::text(content), pg::PgParam::i32(art_id), pg::PgParam::i64(cid)};
            db.execute("UPDATE public.comment SET body = $1, moderation_status = 0, moderation_version = moderation_version + 1, edited_at = pg_catalog.clock_timestamp() WHERE article_id = $2 AND id = $3 AND NOT deleted", p);
        });
        json::Object o;
        o.emplace_back("commentId", cid);
        o.emplace_back("edited", true);
        return aeds_json_resp(json::Value(std::move(o)));
    }, {RatePolicy::Command});

    router.add(Method::Post, "/api/binary/comment/{id:long}/management/delete", [&runtime](const http::Request& req) {
        reject_credentials_on_anonymous_surface(req);
        auto cid = parse_i64(req.route_param("id").value_or("")).value_or(0);
        auto doc = decode_aeds_json_body(req);
        std::string nonce = doc.find("nonce") ? std::string(doc.find("nonce")->as_str()) : "";
        std::string sig = doc.find("signatureHex") ? std::string(doc.find("signatureHex")->as_str()) : "";
        if (!anon_mgmt_store().consume(nonce, cid, "delete")) throw BusinessError(Rejection::Unauthorized, "Invalid challenge.");
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        std::int32_t art_id = 0;
        if (!verify_anon_mgmt_sig(conn.get(), cid, nonce, sig, "delete", art_id)) throw BusinessError(Rejection::Unauthorized, "Invalid Ed25519 management signature.");
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 2> p = {pg::PgParam::i32(art_id), pg::PgParam::i64(cid)};
            db.execute("UPDATE public.comment SET deleted = true, body = '', moderation_version = moderation_version + 1 WHERE article_id = $1 AND id = $2", p);
        });
        json::Object o;
        o.emplace_back("commentId", cid);
        o.emplace_back("deleted", true);
        return aeds_json_resp(json::Value(std::move(o)));
    }, {RatePolicy::Command});

    router.add(Method::Post, "/api/binary/comment/{id:long}/management/appeal", [&runtime](const http::Request& req) {
        reject_credentials_on_anonymous_surface(req);
        auto cid = parse_i64(req.route_param("id").value_or("")).value_or(0);
        auto doc = decode_aeds_json_body(req);
        std::string nonce = doc.find("nonce") ? std::string(doc.find("nonce")->as_str()) : "";
        std::string sig = doc.find("signatureHex") ? std::string(doc.find("signatureHex")->as_str()) : "";
        std::string reason = doc.find("reason") ? std::string(doc.find("reason")->as_str()) : "";
        if (reason.size() < 10 || !anon_mgmt_store().consume(nonce, cid, "appeal")) throw BusinessError(Rejection::Invalid, "Invalid appeal challenge or reason.");
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        std::int32_t art_id = 0;
        if (!verify_anon_mgmt_sig(conn.get(), cid, nonce, sig, reason, art_id)) throw BusinessError(Rejection::Unauthorized, "Invalid Ed25519 management signature.");
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 2> p = {pg::PgParam::i32(art_id), pg::PgParam::i64(cid)};
            db.execute("UPDATE public.comment SET moderation_status = 0, moderation_version = moderation_version + 1 WHERE article_id = $1 AND id = $2 AND moderation_status = 2", p);
        });
        json::Object o;
        o.emplace_back("commentId", cid);
        o.emplace_back("appealAccepted", true);
        return aeds_json_resp(json::Value(std::move(o)));
    }, {RatePolicy::Command});

    router.add(Method::Post, "/api/binary/comment/{id:long}/anonymous-report", [&runtime](const http::Request& req) {
        reject_credentials_on_anonymous_surface(req);
        auto cid = parse_i64(req.route_param("id").value_or("")).value_or(0);
        auto doc = decode_aeds_json_body(req);
        std::string reason = doc.find("reasonCode") ? std::string(doc.find("reasonCode")->as_str()) : "other";
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 3> p = {
                pg::PgParam::text(req.remote_ip), pg::PgParam::text(std::format("/api/binary/comment/{}/anonymous-report", cid)),
                pg::PgParam::text(json::stringify(doc)),
            };
            db.execute("INSERT INTO public.v1_waf_risk_event (ip_text, path, action, rule_id, score, detail_json) VALUES ($1, $2, 'log', 'anon_report', 10, $3)", p);
        });
        json::Object o;
        o.emplace_back("recorded", true);
        o.emplace_back("commentId", cid);
        o.emplace_back("reasonCode", reason);
        return aeds_json_resp(json::Value(std::move(o)));
    }, {RatePolicy::Command});

    // =========================================================================
    // 3. Admin Anonymous Governance (4 endpoints + 2 V1 moderation aliases)
    // =========================================================================
    router.add(Method::Get, "/api/binary/admin/anonymous-governance/status", [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        auto issuer = ensure_blind_issuer(runtime, conn.get());
        auto n_total = conn.get().scalar("SELECT COUNT(*) FROM public.v1_anon_nullifier")->as_i64(0);
        auto n_blocked = conn.get().scalar("SELECT COUNT(*) FROM public.v1_anon_nullifier WHERE blocked")->as_i64(0);
        auto rev_ver = conn.get().scalar("SELECT COALESCE(MAX(version), 0) FROM public.v1_anon_revocation_accumulator")->as_i64(0);
        json::Object o;
        o.emplace_back("activeKeyId", issuer.key_id);
        o.emplace_back("nullifierTotal", n_total);
        o.emplace_back("nullifierBlocked", n_blocked);
        o.emplace_back("revocationVersion", rev_ver);
        return aeds_json_resp(json::Value(std::move(o)));
    }, {RatePolicy::Query, true});

    router.add(Method::Get, "/api/binary/admin/anonymous-governance/nullifiers", [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        (void)runtime.require_admin(conn.get(), req, false);
        auto rows = conn.get().query(
            "SELECT epoch, nullifier_hex, article_id, COALESCE(comment_id, 0), blocked, COALESCE(block_reason, '') "
            "FROM public.v1_anon_nullifier ORDER BY created_at DESC LIMIT 100");
        json::Array arr;
        for (const auto& r : rows.rows) {
            json::Object item;
            item.emplace_back("epoch", static_cast<std::int64_t>(r[0].as_i32()));
            item.emplace_back("nullifierHash", r[1].as_str());
            item.emplace_back("articleId", static_cast<std::int64_t>(r[2].as_i32()));
            item.emplace_back("commentId", r[3].as_i64());
            item.emplace_back("blocked", r[4].as_bool());
            item.emplace_back("blockReason", r[5].as_str());
            arr.emplace_back(std::move(item));
        }
        json::Object out;
        out.emplace_back("nullifiers", std::move(arr));
        return aeds_json_resp(json::Value(std::move(out)));
    }, {RatePolicy::Query, true});

    auto block_nullifier = [&runtime](const http::Request& req) {
        auto doc = decode_aeds_json_body(req);
        std::string nul = doc.find("nullifierHash") ? std::string(doc.find("nullifierHash")->as_str()) : "";
        std::string reason = doc.find("reason") ? std::string(doc.find("reason")->as_str()) : "admin-block";
        std::int32_t epoch = doc.find("epoch") ? static_cast<std::int32_t>(doc.find("epoch")->as_i64(1)) : 1;
        if (nul.size() < 32) throw BusinessError(Rejection::Invalid, "Invalid nullifierHash.");
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        (void)runtime.require_admin(conn.get(), req, false);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 3> p = {pg::PgParam::text(reason), pg::PgParam::i32(epoch), pg::PgParam::text(nul)};
            db.execute("UPDATE public.v1_anon_nullifier SET blocked = true, block_reason = $1 WHERE epoch = $2 AND nullifier_hex = $3", p);
        });
        json::Object o;
        o.emplace_back("blocked", true);
        o.emplace_back("nullifierHash", nul);
        return aeds_json_resp(json::Value(std::move(o)));
    };
    router.add(Method::Post, "/api/binary/admin/anonymous-governance/nullifiers/block", block_nullifier, {RatePolicy::Command, true});
    router.add(Method::Post, "/api/binary/author/comments/moderation/nullifiers/block", block_nullifier, {RatePolicy::Command, true});

    auto revoke_cred = [&runtime](const http::Request& req) {
        auto doc = decode_aeds_json_body(req);
        std::string cred_hash = doc.find("credentialHash") ? std::string(doc.find("credentialHash")->as_str())
            : std::string(req.route_param("credentialId").value_or("revoked"));
        std::int32_t epoch = doc.find("epoch") ? static_cast<std::int32_t>(doc.find("epoch")->as_i64(1)) : 1;
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        (void)runtime.require_admin(conn.get(), req, false);
        std::int64_t next_ver = 1;
        std::string new_root;
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            std::array<pg::PgParam, 1> ep = {pg::PgParam::i32(epoch)};
            auto cur = db.query("SELECT version, root_hex FROM public.v1_anon_revocation_accumulator WHERE epoch = $1 ORDER BY version DESC LIMIT 1 FOR UPDATE", ep);
            std::int64_t prev_v = cur.empty() ? 0 : cur[0][0].as_i64();
            std::string prev_r = cur.empty() ? "" : cur[0][1].as_str();
            next_ver = prev_v + 1;
            new_root = to_lower_hex(crypto::Sha256::hash(std::format("rev:{}:{}:{}", prev_r, next_ver, cred_hash)));
            json::Object snap_j;
            snap_j.emplace_back("epoch", static_cast<std::int64_t>(epoch));
            snap_j.emplace_back("version", next_ver);
            snap_j.emplace_back("rootHex", new_root);
            snap_j.emplace_back("revokedHash", cred_hash);
            std::string pay = json::stringify(json::Value(std::move(snap_j)));
            std::array<pg::PgParam, 5> ip = {
                pg::PgParam::i32(epoch), pg::PgParam::i64(next_ver), pg::PgParam::text(new_root),
                pg::PgParam::i64(prev_v), pg::PgParam::bytea(as_bytes(pay)),
            };
            db.execute(
                "INSERT INTO public.v1_anon_revocation_accumulator (epoch, version, root_hex, delta_from_version, payload) "
                "VALUES ($1, $2, $3, $4, $5)", ip);
        });
        json::Object o;
        o.emplace_back("revoked", true);
        o.emplace_back("epoch", static_cast<std::int64_t>(epoch));
        o.emplace_back("revocationVersion", next_ver);
        o.emplace_back("revocationRoot", new_root);
        return aeds_json_resp(json::Value(std::move(o)));
    };
    router.add(Method::Post, "/api/binary/admin/anonymous-governance/credentials/revoke", revoke_cred, {RatePolicy::Command, true});
    router.add(Method::Post, "/api/binary/author/comments/moderation/anonymous-credentials/{credentialId:long}/revoke", revoke_cred, {RatePolicy::Command, true});
}

} // namespace fsus::server
