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

void reject_credentials_on_anonymous_surface(const http::Request& req) {
    if (req.header("Cookie").has_value() || req.header("Authorization").has_value()) {
        throw BusinessError(Rejection::Invalid, "Anonymous ZK endpoints strictly forbid session cookies or Authorization headers.");
    }
}

struct BlindIssuerRecord {
    std::string key_id;
    v1_crypto::BlindRsaKeyPair kp;
    std::string pub_hash_hex;
    std::vector<std::uint8_t> public_frame;
};

void prepare_blind_issuer_frame(BlindIssuerRecord& record, std::string_view n_hex, std::string_view e_hex) {
    crypto::Sha256 hash;
    hash.update(n_hex);
    hash.update(":");
    hash.update(e_hex);
    record.pub_hash_hex = to_lower_hex(hash.finalize());
    record.public_frame = aeds_json_resp(json::obj(
        "keyId", record.key_id,
        "scheme", "rfc9474-rsabssa-sha256-pss",
        "nHex", std::string(n_hex),
        "eHex", std::string(e_hex),
        "modBytes", static_cast<std::int64_t>(record.kp.pub.mod_bytes),
        "issuerPublicKeyHash", record.pub_hash_hex)).owned_body;
}

[[nodiscard]] std::shared_ptr<const BlindIssuerRecord> load_blind_issuer(pg::PgConnection& db) {
    std::shared_ptr<const BlindIssuerRecord> loaded;
    (void)db.query_each(
        "SELECT key_id, n_hex, e_hex, d_hex FROM public.v1_anon_blind_issuer_key WHERE active ORDER BY created_at DESC LIMIT 1",
        {}, [&](const pg::PgRowView& row) {
            const auto n_hex = row.as_str_view(1);
            const auto e_hex = row.as_str_view(2);
            auto n = v1_crypto::BigUint::from_hex(n_hex);
            auto e = v1_crypto::BigUint::from_hex(e_hex);
            auto d = v1_crypto::BigUint::from_hex(row.as_str_view(3));
            if (!n || !e || !d || n->is_zero() || e->is_zero() || d->is_zero()) {
                throw PublicUnavailableError();
            }
            auto record = std::make_shared<BlindIssuerRecord>();
            record->key_id = row.as_str(0);
            record->kp.pub.mod_bytes = (n->bit_length() + 7) / 8;
            record->kp.pub.n = std::move(*n);
            record->kp.pub.e = std::move(*e);
            record->kp.d = std::move(*d);
            prepare_blind_issuer_frame(*record, n_hex, e_hex);
            loaded = std::move(record);
        });
    return loaded;
}

std::shared_ptr<const BlindIssuerRecord> initialize_blind_issuer(
    ServerRuntimeContext& runtime, pg::PgConnection& db) {
    auto record = std::make_shared<BlindIssuerRecord>();
    record->kp = v1_crypto::blind_rsa_generate_key(1024);
    record->key_id = "blind-rsa-v1";
    const std::string n_hex = record->kp.pub.n.to_hex();
    const std::string e_hex = record->kp.pub.e.to_hex();
    const std::string d_hex = record->kp.d.to_hex();
    const std::string init_root = to_lower_hex(crypto::Sha256::hash("fsus.anonymous.comment.v5:genesis-root"));
    const std::string salt_hex = to_lower_hex(crypto::random_bytes(32));

    const bool inserted = runtime.lease.run_protected_on(db, [&](pg::PgConnection& txdb) {
        const auto rows = txdb.execute_args(
            "INSERT INTO public.v1_anon_blind_issuer_key (key_id, n_hex, e_hex, d_hex, bits, active) "
            "VALUES ($1, $2, $3, $4, $5, true) ON CONFLICT (key_id) DO NOTHING",
            record->key_id, n_hex, e_hex, d_hex, 1024);

        txdb.execute_args("INSERT INTO public.v1_anon_credential_epoch (epoch, circuit_id, vk_json, salt_hex, expires_at, active) "
            "VALUES (1, $1, $2, $3, pg_catalog.clock_timestamp() + interval '90 days', true) ON CONFLICT (epoch) DO NOTHING",
            "fsus.anonymous.comment.v5", resources::zk_comment_v5_circuit_json(), salt_hex);

        std::array<pg::PgParam, 1> rp = {pg::PgParam::text(init_root)};
        if (!txdb.scalar("SELECT 1 FROM public.v1_anon_identity_root WHERE epoch = 1 LIMIT 1")) {
            txdb.execute("INSERT INTO public.v1_anon_identity_root (epoch, root_hex, member_count, status) VALUES (1, $1, 0, 'active')", rp);
        }
        txdb.execute_args("INSERT INTO public.v1_anon_revocation_accumulator (epoch, version, root_hex, payload) "
            "VALUES (1, 0, $1, $2) ON CONFLICT (epoch, version) DO NOTHING",
            init_root, as_bytes("{}"));
        return rows == 1;
    });

    if (inserted) {
        prepare_blind_issuer_frame(*record, n_hex, e_hex);
        return record;
    }

    // A conflicting insert never makes the generated key authoritative.
    auto persisted = load_blind_issuer(db);
    if (!persisted) throw PublicUnavailableError();
    return persisted;
}

// Serialize lazy initialization and publish the result only once the lease-protected transaction has committed.
std::shared_ptr<const BlindIssuerRecord> ensure_blind_issuer(
    ServerRuntimeContext& runtime, pg::PgConnection* db = nullptr) {
    struct CacheSlot {
        std::mutex mu;
        Uuid instance_id{};
        std::shared_ptr<const BlindIssuerRecord> record;
    };
    static CacheSlot cache;
    {
        std::lock_guard lk(cache.mu);
        if (cache.record && cache.instance_id == runtime.instance_id) return cache.record;
    }

    // Callers can already hold a connection. Acquire one before taking the initialization lock.
    std::optional<pg::PgPool::Lease> conn;
    if (!db) {
        conn.emplace(runtime.pool.acquire(pg::DbClass::PublicRead));
        db = &conn->get();
    }
    std::lock_guard lk(cache.mu);
    if (cache.record && cache.instance_id == runtime.instance_id) return cache.record;

    auto record = load_blind_issuer(*db);
    if (!record) record = initialize_blind_issuer(runtime, *db);
    cache.instance_id = runtime.instance_id;
    cache.record = std::move(record);
    return cache.record;
}

[[nodiscard]] std::shared_ptr<const v1_crypto::Groth16VerifyingKey> parse_groth16_vk_cached(std::string_view vk_json) {
    struct VkCache {
        std::mutex mu;
        std::array<std::uint8_t, 32> sha{};
        std::shared_ptr<const v1_crypto::Groth16VerifyingKey> vk;
    };
    static VkCache cache;
    const auto sha = crypto::Sha256::hash(vk_json);
    {
        std::lock_guard lk(cache.mu);
        if (cache.vk && cache.sha == sha) return cache.vk;
    }
    auto parsed = v1_crypto::parse_groth16_vk_json(vk_json);
    if (!parsed) return nullptr;
    auto sp = std::make_shared<const v1_crypto::Groth16VerifyingKey>(std::move(*parsed));
    {
        std::lock_guard lk(cache.mu);
        cache.sha = sha;
        cache.vk = sp;
    }
    return sp;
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
    auto rows = db.query_args("SELECT article_id, mgmt_pubkey_hex FROM public.v1_anon_comment_meta WHERE comment_id = $1", cid);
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
        auto issuer = ensure_blind_issuer(runtime, &conn.get());
        auto root_r = conn.get().query("SELECT epoch, root_hex, member_count FROM public.v1_anon_identity_root WHERE status = 'active' ORDER BY id DESC LIMIT 1");
        auto rev_r = conn.get().query("SELECT version, root_hex FROM public.v1_anon_revocation_accumulator ORDER BY epoch DESC, version DESC LIMIT 1");
        return aeds_json_resp(json::obj(
            "circuitId", "fsus.anonymous.comment.v5",
            "publicInputLayoutVersion", std::int64_t{6},
            "epoch", static_cast<std::int64_t>(root_r.empty() ? 1 : root_r[0][0].as_i32()),
            "credentialRoot", root_r.empty() ? "" : root_r[0][1].as_str(),
            "memberCount", static_cast<std::int64_t>(root_r.empty() ? 0 : root_r[0][2].as_i32()),
            "revocationVersion", rev_r.empty() ? std::int64_t{0} : rev_r[0][0].as_i64(),
            "revocationRoot", rev_r.empty() ? "" : rev_r[0][1].as_str(),
            "issuerPublicKeyHash", issuer->pub_hash_hex));
    }, {RatePolicy::Query});

    router.add(Method::Get, "/api/binary/anonymous-credential/circuit", [&runtime](const http::Request&) {
        auto conn = runtime.pool.acquire(pg::DbClass::PublicRead);
        (void)ensure_blind_issuer(runtime, &conn.get());
        auto ep = conn.get().query("SELECT epoch, circuit_id, vk_json FROM public.v1_anon_credential_epoch WHERE active ORDER BY epoch DESC LIMIT 1");
        return aeds_json_resp(json::obj(
            "epoch", static_cast<std::int64_t>(ep.empty() ? 1 : ep[0][0].as_i32()),
            "circuitId", ep.empty() ? "fsus.anonymous.comment.v5" : ep[0][1].as_str(),
            "proofSystem", "Groth16",
            "curve", "bn254",
            "specJson", std::string(resources::zk_comment_v5_circuit_json()),
            "vkConfigured", !ep.empty() && v1_crypto::parse_groth16_vk_json(ep[0][2].as_str()).has_value()));
    }, {RatePolicy::Query});

    router.add(Method::Get, "/api/binary/anonymous-credential/revocation/{epoch:long}/{version:long}/{revocationRoot}/full.aeds",
               [&runtime](const http::Request& req) {
        auto ep = parse_int<std::int64_t>(req.route_param("epoch").value_or("")).value_or(1);
        auto ver = parse_int<std::int64_t>(req.route_param("version").value_or("")).value_or(0);
        auto rroot = std::string(req.route_param("revocationRoot").value_or(""));
        auto conn = runtime.pool.acquire(pg::DbClass::PublicRead);
        auto rows = conn.get().query_args("SELECT root_hex, payload FROM public.v1_anon_revocation_accumulator WHERE epoch = $1 AND version = $2 AND root_hex = $3",
            static_cast<std::int32_t>(ep), ver, rroot);
        if (rows.empty()) throw BusinessError(Rejection::NotFound, "Revocation snapshot not found.");
        auto b = rows[0][1].as_bytes();
        auto resp = http::Response::aeds_owned(wire::Aeds::encode(wire::FrameType::EmptySuccess, b));
        resp.set_header("Cache-Control", "public, max-age=300, immutable");
        return resp;
    }, {RatePolicy::Query});

    router.add(Method::Get, "/api/binary/anonymous-credential/revocation/{epoch:long}/{version:long}/{revocationRoot}/delta/{baseVersion:long}.aeds",
               [&runtime](const http::Request& req) {
        auto ep = parse_int<std::int64_t>(req.route_param("epoch").value_or("")).value_or(1);
        auto ver = parse_int<std::int64_t>(req.route_param("version").value_or("")).value_or(0);
        auto base_v = parse_int<std::int64_t>(req.route_param("baseVersion").value_or("")).value_or(0);
        auto conn = runtime.pool.acquire(pg::DbClass::PublicRead);
        auto rows = conn.get().query_args("SELECT version, root_hex FROM public.v1_anon_revocation_accumulator WHERE epoch = $1 AND version > $2 AND version <= $3 ORDER BY version ASC",
            static_cast<std::int32_t>(ep), base_v, ver);
        json::Array steps;
        for (const auto& r : rows.rows) {
            steps.emplace_back(json::obj("version", r[0].as_i64(), "rootHex", r[1].as_str()));
        }
        return aeds_json_resp(json::obj("epoch", ep, "baseVersion", base_v, "targetVersion", ver, "steps", std::move(steps)));
    }, {RatePolicy::Query});

    // Fail-closed retired V1 revocation witness endpoint (410 Gone)
    router.add(Method::Post, "/api/binary/anonymous-credential/revocation-witness", [](const http::Request& req) {
        return http::Response::aeds_error(410, "RETIRED_REVOCATION_WITNESS_ENDPOINT", {}, req.trace_id);
    }, {RatePolicy::Command});

    router.add(Method::Get, "/api/binary/anonymous-credential/blind-issuer", [&runtime](const http::Request&) {
        auto issuer = ensure_blind_issuer(runtime);
        const std::span<const std::uint8_t> frame = issuer->public_frame;
        auto response = http::Response::aeds_shared(std::move(issuer), frame);
        response.set_no_store();
        return response;
    }, {RatePolicy::Query});

    router.add(Method::Post, "/api/binary/anonymous-credential/blind-issue", [&runtime](const http::Request& req) {
        auto doc = decode_aeds_json_body(req);
        std::string blinded_hex = std::string(doc.str_or("blindedMessageHex"));
        auto blinded_bytes = from_hex(blinded_hex, false);
        if (!blinded_bytes || blinded_bytes->empty()) {
            throw BusinessError(Rejection::Invalid, "Missing or invalid blindedMessageHex.");
        }
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        (void)runtime.require_reader(conn.get(), req);
        auto issuer_ptr = ensure_blind_issuer(runtime, &conn.get());
        const auto& issuer = *issuer_ptr;

        auto bsig = v1_crypto::blind_rsa_sign(issuer.kp, *blinded_bytes);
        if (!bsig) throw BusinessError(Rejection::Invalid, "Blinded message does not match issuer modulus length.");

        // Update anonymity set root & member count (never stores reader_id -> blinded_msg link!)
        std::string new_root = to_lower_hex(crypto::Sha256::hash(std::format("anon-root:{}:{}", issuer.pub_hash_hex, unix_ms_now())));
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            db.execute_args("UPDATE public.v1_anon_identity_root SET root_hex = $1, member_count = member_count + 1 "
                "WHERE id = (SELECT id FROM public.v1_anon_identity_root WHERE status = 'active' ORDER BY id DESC LIMIT 1)",
                new_root);
        });

        return aeds_json_resp(json::obj(
            "keyId", issuer.key_id,
            "epoch", std::int64_t{1},
            "blindSignatureHex", to_lower_hex(*bsig),
            "credentialRoot", new_root));
    }, {RatePolicy::Command});

    // =========================================================================
    // 2. Credential-Free Anonymous Comment Ticket & Submission + Management (8 routes)
    // =========================================================================
    router.add(Method::Post, "/api/binary/comment/anonymous-ticket", [&runtime](const http::Request& req) {
        reject_credentials_on_anonymous_surface(req);
        auto doc = decode_aeds_json_body(req, 32768);
        std::int32_t article_id = doc.i32_or("articleId", 0);
        std::string scope = std::string(doc.str_or("scope"));
        std::string nullifier = std::string(doc.str_or("nullifierHash"));
        std::int32_t epoch = doc.i32_or("epoch", 1);

        std::string expected_top = std::format("comment:v1:article:{}:top", article_id);
        std::string expected_thread_prefix = std::format("comment:v1:article:{}:thread:", article_id);
        if (article_id <= 0 || nullifier.size() < 32 || nullifier.size() > 128 ||
            (scope != expected_top && !scope.starts_with(expected_thread_prefix))) {
            throw BusinessError(Rejection::Invalid, "Invalid anonymous comment scope or nullifier.");
        }

        auto conn = runtime.pool.acquire(pg::DbClass::PublicRead);
        auto issuer_ptr = ensure_blind_issuer(runtime, &conn.get());
        const auto& issuer = *issuer_ptr;

        // Check nullifier not blocked or already consumed for this article
        auto ex_n = conn.get().query_args("SELECT blocked FROM public.v1_anon_nullifier WHERE epoch = $1 AND nullifier_hex = $2 AND article_id = $3",
            epoch, nullifier, article_id);
        if (!ex_n.empty()) {
            if (ex_n[0][0].as_bool()) throw BusinessError(Rejection::Forbidden, "Anonymous credential nullifier is blocked.");
            throw BusinessError(Rejection::Conflict, "Anonymous credential nullifier already used for this article.");
        }

        // Verify cryptographic proof: EITHER Groth16 BN254 proof (against epoch VK or inline VK) OR RFC 9474 unblinded RSA-PSS credential!
        bool verified = false;
        if (const auto* proof_v = doc.find("proof"); proof_v && doc.find("publicInputs")) {
            std::string pjson = json::stringify(*proof_v);
            auto proof = v1_crypto::parse_groth16_proof_json(pjson);
            std::shared_ptr<const v1_crypto::Groth16VerifyingKey> vk;
            std::array<pg::PgParam, 1> ep_p = {pg::PgParam::i32(epoch)};
            if (auto vkr = conn.get().scalar("SELECT vk_json FROM public.v1_anon_credential_epoch WHERE epoch = $1 AND active", ep_p)) {
                vk = parse_groth16_vk_cached(vkr->as_str_view());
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

        return aeds_json_resp(json::obj(
            "ticket", ticket,
            "epoch", static_cast<std::int64_t>(epoch),
            "scope", scope,
            "expiresAtUtc", format_iso8601_utc(exp_ms)));
    }, {RatePolicy::Command});

    router.add(Method::Post, "/api/binary/comment/anonymous", [&runtime](const http::Request& req) {
        reject_credentials_on_anonymous_surface(req);
        auto doc = decode_aeds_json_body(req, 32768);
        std::string ticket = std::string(doc.str_or("ticket"));
        std::string body = std::string(doc.str_or("body"));
        std::string display_name = std::string(doc.str_or("displayName", "Anonymous"));
        std::string mgmt_pk = std::string(doc.str_or("managementPublicKeyHex"));
        std::int64_t parent_id = doc.i64_or("parentId", 0);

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
        std::int32_t epoch = static_cast<std::int32_t>(parse_int<std::int64_t>(parts[0]).value_or(0));
        std::int32_t article_id = static_cast<std::int32_t>(parse_int<std::int64_t>(parts[1]).value_or(0));
        std::string scope = parts[2];
        std::string nullifier = parts[3];
        std::int64_t exp_ms = parse_int<std::int64_t>(parts[4]).value_or(0);
        if (unix_ms_now() > exp_ms) throw BusinessError(Rejection::Unauthorized, "Anonymous comment ticket expired.");

        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        std::string region = std::string(req.header("X-Fsus-Region").value_or(""));
        auto screen = screen_comment_content(runtime, conn.get(), article_id, region, body, true);
        if (screen.blocked) throw BusinessError(Rejection::Forbidden, screen.reason);

        std::int64_t cid = 0;
        std::int16_t init_status = screen.requires_moderation ? 0 : 1;
        auto proof_sha = crypto::Sha256::hash(ticket);

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            if (db.execute_args("INSERT INTO public.v1_anon_nullifier (epoch, nullifier_hex, article_id) VALUES ($1, $2, $3) ON CONFLICT DO NOTHING",
                epoch, nullifier, article_id) == 0) {
                throw BusinessError(Rejection::Conflict, "Anonymous nullifier already consumed.");
            }
            cid = db.scalar("SELECT nextval(pg_get_serial_sequence('public.comment', 'id'))")->as_i64();
            if (parent_id > 0) {
                auto pr = db.query_args("SELECT root_id, depth FROM public.comment WHERE article_id = $1 AND id = $2 AND moderation_status = 1 AND NOT deleted",
                    article_id, parent_id);
                if (pr.empty()) throw BusinessError(Rejection::NotFound, "Parent comment not available.");
                std::int64_t root_id = pr[0][0].as_i64();
                std::int32_t pd = pr[0][1].as_i32();
                db.execute_args("INSERT INTO public.comment (article_id, id, parent_id, root_id, parent_depth, reply_to_id, depth, "
                    " moderation_status, deleted, body, author_mode, display_name, display_language, scope_label, created_at) "
                    "VALUES ($1, $2, $3, $4, $5, $3, $6, $7, false, $8, 1, $9, 'zh-CN', $10, pg_catalog.clock_timestamp())",
                    article_id,
                    cid,
                    parent_id,
                    root_id,
                    pd,
                    pd + 1,
                    static_cast<std::int16_t>(init_status),
                    body,
                    display_name,
                    scope);
            } else {
                db.execute_args("INSERT INTO public.comment (article_id, id, parent_id, root_id, parent_depth, reply_to_id, depth, "
                    " moderation_status, deleted, body, author_mode, display_name, display_language, scope_label, created_at) "
                    "VALUES ($1, $2, NULL, $2, NULL, NULL, 0, $3, false, $4, 1, $5, 'zh-CN', $6, pg_catalog.clock_timestamp())",
                    article_id, cid, static_cast<std::int16_t>(init_status), body, display_name, scope);
            }

            db.execute_args("UPDATE public.v1_anon_nullifier SET comment_id = $1 WHERE epoch = $2 AND nullifier_hex = $3 AND article_id = $4",
                cid, epoch, nullifier, article_id);

            db.execute_args("INSERT INTO public.v1_anon_comment_meta (article_id, comment_id, epoch, nullifier_hex, mgmt_pubkey_hex, proof_sha256) "
                "VALUES ($1, $2, $3, $4, $5, $6)",
                article_id, cid, epoch, nullifier, mgmt_pk, proof_sha);
        });

        return aeds_json_resp(json::obj(
            "articleId", static_cast<std::int64_t>(article_id),
            "commentId", cid,
            "moderationStatus", static_cast<std::int64_t>(init_status),
            "spamScore", screen.spam_score));
    }, {RatePolicy::Command});

    // Anonymous Comment Self-Management (Ed25519 challenge-response, strictly credential-free!)
    router.add(Method::Post, "/api/binary/comment/{id:long}/management/challenge", [](const http::Request& req) {
        reject_credentials_on_anonymous_surface(req);
        auto cid = parse_int<std::int64_t>(req.route_param("id").value_or(""));
        if (!cid || *cid <= 0) throw BusinessError(Rejection::NotFound, "Comment not found.");
        auto doc = decode_aeds_json_body(req);
        std::string purpose = std::string(doc.str_or("purpose", "status"));
        std::string nonce = anon_mgmt_store().issue(*cid, purpose);
        return aeds_json_resp(json::obj("commentId", *cid, "purpose", purpose, "nonce", nonce));
    }, {RatePolicy::Command});

    router.add(Method::Post, "/api/binary/comment/{id:long}/management/status", [&runtime](const http::Request& req) {
        reject_credentials_on_anonymous_surface(req);
        auto cid = parse_int<std::int64_t>(req.route_param("id").value_or("")).value_or(0);
        auto doc = decode_aeds_json_body(req);
        std::string nonce = std::string(doc.str_or("nonce"));
        std::string sig = std::string(doc.str_or("signatureHex"));
        if (!anon_mgmt_store().consume(nonce, cid, "status")) throw BusinessError(Rejection::Unauthorized, "Challenge expired.");
        auto conn = runtime.pool.acquire(pg::DbClass::PublicRead);
        std::int32_t art_id = 0;
        if (!verify_anon_mgmt_sig(conn.get(), cid, nonce, sig, "status", art_id)) throw BusinessError(Rejection::Unauthorized, "Invalid Ed25519 management signature.");
        auto r = conn.get().query_args("SELECT moderation_status, deleted, moderation_version FROM public.comment WHERE article_id = $1 AND id = $2",
            art_id, cid);
        if (r.empty()) throw BusinessError(Rejection::NotFound, "Comment not found.");
        return aeds_json_resp(json::obj(
            "commentId", cid,
            "moderationStatus", static_cast<std::int64_t>(r[0][0].as_i16()),
            "deleted", r[0][1].as_bool(),
            "version", r[0][2].as_i64()));
    }, {RatePolicy::Command});

    router.add(Method::Post, "/api/binary/comment/{id:long}/management/edit", [&runtime](const http::Request& req) {
        reject_credentials_on_anonymous_surface(req);
        auto cid = parse_int<std::int64_t>(req.route_param("id").value_or("")).value_or(0);
        auto doc = decode_aeds_json_body(req);
        std::string nonce = std::string(doc.str_or("nonce"));
        std::string sig = std::string(doc.str_or("signatureHex"));
        std::string content = std::string(doc.str_or("content"));
        if (content.empty() || !anon_mgmt_store().consume(nonce, cid, "edit")) throw BusinessError(Rejection::Unauthorized, "Invalid challenge or content.");
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        std::int32_t art_id = 0;
        if (!verify_anon_mgmt_sig(conn.get(), cid, nonce, sig, content, art_id)) throw BusinessError(Rejection::Unauthorized, "Invalid Ed25519 management signature.");
        auto screen = screen_comment_content(runtime, conn.get(), art_id, "", content, true);
        if (screen.blocked) throw BusinessError(Rejection::Forbidden, screen.reason);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            db.execute_args("UPDATE public.comment SET body = $1, moderation_status = 0, moderation_version = moderation_version + 1, edited_at = pg_catalog.clock_timestamp() WHERE article_id = $2 AND id = $3 AND NOT deleted",
                content, art_id, cid);
        });
        return aeds_json_resp(json::obj("commentId", cid, "edited", true));
    }, {RatePolicy::Command});

    router.add(Method::Post, "/api/binary/comment/{id:long}/management/delete", [&runtime](const http::Request& req) {
        reject_credentials_on_anonymous_surface(req);
        auto cid = parse_int<std::int64_t>(req.route_param("id").value_or("")).value_or(0);
        auto doc = decode_aeds_json_body(req);
        std::string nonce = std::string(doc.str_or("nonce"));
        std::string sig = std::string(doc.str_or("signatureHex"));
        if (!anon_mgmt_store().consume(nonce, cid, "delete")) throw BusinessError(Rejection::Unauthorized, "Invalid challenge.");
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        std::int32_t art_id = 0;
        if (!verify_anon_mgmt_sig(conn.get(), cid, nonce, sig, "delete", art_id)) throw BusinessError(Rejection::Unauthorized, "Invalid Ed25519 management signature.");
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            db.execute_args("UPDATE public.comment SET deleted = true, body = '', moderation_version = moderation_version + 1 WHERE article_id = $1 AND id = $2",
                art_id, cid);
        });
        return aeds_json_resp(json::obj("commentId", cid, "deleted", true));
    }, {RatePolicy::Command});

    router.add(Method::Post, "/api/binary/comment/{id:long}/management/appeal", [&runtime](const http::Request& req) {
        reject_credentials_on_anonymous_surface(req);
        auto cid = parse_int<std::int64_t>(req.route_param("id").value_or("")).value_or(0);
        auto doc = decode_aeds_json_body(req);
        std::string nonce = std::string(doc.str_or("nonce"));
        std::string sig = std::string(doc.str_or("signatureHex"));
        std::string reason = std::string(doc.str_or("reason"));
        if (reason.size() < 10 || !anon_mgmt_store().consume(nonce, cid, "appeal")) throw BusinessError(Rejection::Invalid, "Invalid appeal challenge or reason.");
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        std::int32_t art_id = 0;
        if (!verify_anon_mgmt_sig(conn.get(), cid, nonce, sig, reason, art_id)) throw BusinessError(Rejection::Unauthorized, "Invalid Ed25519 management signature.");
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            db.execute_args("UPDATE public.comment SET moderation_status = 0, moderation_version = moderation_version + 1 WHERE article_id = $1 AND id = $2 AND moderation_status = 2",
                art_id, cid);
        });
        return aeds_json_resp(json::obj("commentId", cid, "appealAccepted", true));
    }, {RatePolicy::Command});

    router.add(Method::Post, "/api/binary/comment/{id:long}/anonymous-report", [&runtime](const http::Request& req) {
        reject_credentials_on_anonymous_surface(req);
        auto cid = parse_int<std::int64_t>(req.route_param("id").value_or("")).value_or(0);
        auto doc = decode_aeds_json_body(req);
        std::string reason = std::string(doc.str_or("reasonCode", "other"));
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            db.execute_args("INSERT INTO public.v1_waf_risk_event (ip_text, path, action, rule_id, score, detail_json) VALUES ($1, $2, 'log', 'anon_report', 10, $3)",
                req.remote_ip, std::format("/api/binary/comment/{}/anonymous-report", cid), json::stringify(doc));
        });
        return aeds_json_resp(json::obj("recorded", true, "commentId", cid, "reasonCode", reason));
    }, {RatePolicy::Command});

    // =========================================================================
    // 3. Admin Anonymous Governance (4 endpoints + 2 V1 moderation aliases)
    // =========================================================================
    add_admin_route(router, runtime, Method::Get, "/api/binary/admin/anonymous-governance/status", [&runtime](pg::PgConnection& db, const AuthenticatedActor&, const http::Request&) {
        auto issuer = ensure_blind_issuer(runtime, &db);
        auto n_total = db.scalar("SELECT COUNT(*) FROM public.v1_anon_nullifier")->as_i64(0);
        auto n_blocked = db.scalar("SELECT COUNT(*) FROM public.v1_anon_nullifier WHERE blocked")->as_i64(0);
        auto rev_ver = db.scalar("SELECT COALESCE(MAX(version), 0) FROM public.v1_anon_revocation_accumulator")->as_i64(0);
        return json::obj(
            "activeKeyId", issuer->key_id,
            "nullifierTotal", n_total,
            "nullifierBlocked", n_blocked,
            "revocationVersion", rev_ver);
    });

    add_admin_route(router, runtime, Method::Get, "/api/binary/admin/anonymous-governance/nullifiers", [](pg::PgConnection& db, const AuthenticatedActor&, const http::Request&) {
        auto rows = db.query(
            "SELECT epoch, nullifier_hex, article_id, COALESCE(comment_id, 0), blocked, COALESCE(block_reason, '') "
            "FROM public.v1_anon_nullifier ORDER BY created_at DESC LIMIT 100");
        json::Array arr;
        for (const auto& r : rows.rows) {
            arr.emplace_back(json::obj(
                "epoch", static_cast<std::int64_t>(r[0].as_i32()),
                "nullifierHash", r[1].as_str(),
                "articleId", static_cast<std::int64_t>(r[2].as_i32()),
                "commentId", r[3].as_i64(),
                "blocked", r[4].as_bool(),
                "blockReason", r[5].as_str()));
        }
        return json::obj("nullifiers", std::move(arr));
    });

    auto block_nullifier = [&runtime](const http::Request& req) {
        auto doc = decode_aeds_json_body(req);
        std::string nul = std::string(doc.str_or("nullifierHash"));
        std::string reason = std::string(doc.str_or("reason", "admin-block"));
        std::int32_t epoch = doc.i32_or("epoch", 1);
        if (nul.size() < 32) throw BusinessError(Rejection::Invalid, "Invalid nullifierHash.");
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        (void)runtime.require_admin(conn.get(), req, false);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            db.execute_args("UPDATE public.v1_anon_nullifier SET blocked = true, block_reason = $1 WHERE epoch = $2 AND nullifier_hex = $3",
                reason, epoch, nul);
        });
        return aeds_json_resp(json::obj("blocked", true, "nullifierHash", nul));
    };
    router.add(Method::Post, "/api/binary/admin/anonymous-governance/nullifiers/block", block_nullifier, {RatePolicy::Command, true});
    router.add(Method::Post, "/api/binary/author/comments/moderation/nullifiers/block", block_nullifier, {RatePolicy::Command, true});

    auto revoke_cred = [&runtime](const http::Request& req) {
        auto doc = decode_aeds_json_body(req);
        std::string cred_hash = doc.find("credentialHash") ? std::string(doc.find("credentialHash")->as_str())
            : std::string(req.route_param("credentialId").value_or("revoked"));
        std::int32_t epoch = doc.i32_or("epoch", 1);
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        (void)runtime.require_admin(conn.get(), req, false);
        std::int64_t next_ver = 1;
        std::string new_root;
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            auto cur = db.query_args("SELECT version, root_hex FROM public.v1_anon_revocation_accumulator WHERE epoch = $1 ORDER BY version DESC LIMIT 1 FOR UPDATE",
                epoch);
            std::int64_t prev_v = cur.empty() ? 0 : cur[0][0].as_i64();
            std::string prev_r = cur.empty() ? "" : cur[0][1].as_str();
            next_ver = prev_v + 1;
            new_root = to_lower_hex(crypto::Sha256::hash(std::format("rev:{}:{}:{}", prev_r, next_ver, cred_hash)));
            std::string pay = json::stringify(json::obj(
                "epoch", static_cast<std::int64_t>(epoch),
                "version", next_ver,
                "rootHex", new_root,
                "revokedHash", cred_hash));
            db.execute_args("INSERT INTO public.v1_anon_revocation_accumulator (epoch, version, root_hex, delta_from_version, payload) "
                "VALUES ($1, $2, $3, $4, $5)",
                epoch, next_ver, new_root, prev_v, as_bytes(pay));
        });
        return aeds_json_resp(json::obj(
            "revoked", true,
            "epoch", static_cast<std::int64_t>(epoch),
            "revocationVersion", next_ver,
            "revocationRoot", new_root));
    };
    router.add(Method::Post, "/api/binary/admin/anonymous-governance/credentials/revoke", revoke_cred, {RatePolicy::Command, true});
    router.add(Method::Post, "/api/binary/author/comments/moderation/anonymous-credentials/{credentialId:long}/revoke", revoke_cred, {RatePolicy::Command, true});
}

} // namespace fsus::server
