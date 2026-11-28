module fsus.server.domains;

import std;
import fsus.types;
import fsus.sys;
import fsus.crypto;
import fsus.json;
import fsus.js;
import fsus.zip;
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

[[nodiscard]] std::optional<std::int64_t> parse_i64(std::string_view sv) noexcept {
    if (sv.empty() || sv.size() > 19) return std::nullopt;
    std::int64_t v = 0;
    auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), v);
    if (ec != std::errc{} || ptr != sv.data() + sv.size()) return std::nullopt;
    return v;
}

[[nodiscard]] bool is_lower_hex_64(std::string_view s) noexcept {
    if (s.size() != 64) return false;
    for (char c : s) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    }
    return true;
}

[[nodiscard]] http::Response json_ok(const json::Value& v, std::string_view cache_control = "public, max-age=60") {
    std::string s = json::stringify(v);
    std::vector<std::uint8_t> b(reinterpret_cast<const std::uint8_t*>(s.data()),
                                reinterpret_cast<const std::uint8_t*>(s.data()) + s.size());
    auto resp = http::Response::bytes_owned(std::move(b), "application/json; charset=utf-8", 200);
    resp.set_header("Cache-Control", cache_control);
    return resp;
}

[[nodiscard]] bool is_css_safe_v2(std::string_view css) noexcept {
    if (css.size() > 256 * 1024 || css.contains('\0')) return false;
    std::string lower;
    lower.reserve(css.size());
    for (char c : css) lower.push_back((c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c);
    static constexpr std::array<std::string_view, 9> kForbidden = {
        "@import", "javascript:", "vbscript:", "expression(", "behavior:", "-moz-binding", "<script", "</style", "url(http"
    };
    for (auto pat : kForbidden) {
        if (lower.find(pat) != std::string::npos) return false;
    }
    return true;
}

struct AppearancePackageInfo {
    std::string id;
    std::string version;
    std::string digest;
    bool is_font = false;
    std::string css_content;
    std::vector<std::uint8_t> woff2_bytes;
    std::string name;
    std::string family;
    std::string license_name;
    std::string license_text;
    std::int32_t face_weight = 400;
    std::string face_style = "normal";
    std::string unicode_range;
    std::string source_kind = "local";
    std::string source_package;
    std::string source_version;
    std::string source_upstream;
};

// Scans FSUSBLOG_APPEARANCE_ROOT for .fstheme / .fsfont ZIP bundles (validating manifest + CSS safety + optional Ed25519 signature)
[[nodiscard]] std::vector<AppearancePackageInfo> scan_appearance_catalog(const ServerRuntimeContext& runtime) {
    std::vector<AppearancePackageInfo> out;
    if (runtime.capabilities.appearance_root.empty() || !sys::stat_path(runtime.capabilities.appearance_root).is_directory) {
        return out;
    }
    try {
        auto dir = sys::DirFd::open_dir(runtime.capabilities.appearance_root, false, false);
        for (const auto& name : dir.list_entries()) {
            bool is_theme = name.ends_with(".fstheme") || name.ends_with(".css");
            bool is_font = name.ends_with(".fsfont") || name.ends_with(".woff2");
            if (!is_theme && !is_font) continue;
            auto raw = dir.open_readonly_no_follow(name).read_all(2 * 1024 * 1024);
            std::string dig = to_lower_hex(crypto::Sha256::hash(raw));
            AppearancePackageInfo info;
            info.digest = dig;
            info.is_font = is_font;
            info.id = name;
            info.version = "1.0.0";

            if (name.ends_with(".css")) {
                std::string css(reinterpret_cast<const char*>(raw.data()), raw.size());
                if (!is_css_safe_v2(css)) continue;
                info.css_content = std::move(css);
                out.push_back(std::move(info));
                continue;
            }
            if (name.ends_with(".woff2")) {
                info.woff2_bytes = std::move(raw);
                info.name = name;
                info.family = "FsusCustomFont";
                info.license_name = "OFL-1.1";
                out.push_back(std::move(info));
                continue;
            }
            auto entries = zip::read_zip_archive(raw, 64, 4 * 1024 * 1024);
            if (!entries) continue;
            const std::vector<std::uint8_t>* manifest_b = nullptr;
            const std::vector<std::uint8_t>* sig_b = nullptr;
            const std::vector<std::uint8_t>* pub_b = nullptr;
            for (const auto& e : *entries) {
                if (e.path == "manifest.json") manifest_b = &e.data;
                else if (e.path == "signature.ed25519") sig_b = &e.data;
                else if (e.path == "public.ed25519") pub_b = &e.data;
                else if (e.path.ends_with(".css")) {
                    info.css_content.assign(reinterpret_cast<const char*>(e.data.data()), e.data.size());
                } else if (e.path.ends_with(".woff2")) {
                    info.woff2_bytes = e.data;
                }
            }
            if (manifest_b && sig_b && pub_b && sig_b->size() == 64 && pub_b->size() == 32) {
                if (!crypto::ed25519_verify(
                        std::span<const std::uint8_t, 32>(pub_b->data(), 32),
                        *manifest_b,
                        std::span<const std::uint8_t, 64>(sig_b->data(), 64))) {
                    continue; // fail-closed invalid signature
                }
            }
            if (manifest_b) {
                if (auto doc = json::parse(*manifest_b); doc && doc->is_object()) {
                    if (auto* v = doc->find("id")) info.id = std::string(v->as_str());
                    if (auto* v = doc->find("version")) info.version = std::string(v->as_str());
                    if (auto* v = doc->find("name")) info.name = std::string(v->as_str());
                    if (auto* v = doc->find("family")) info.family = std::string(v->as_str());
                    if (auto* v = doc->find("license")) info.license_name = std::string(v->as_str());
                    if (auto* v = doc->find("unicodeRange")) info.unicode_range = std::string(v->as_str());
                }
            }
            if (!info.css_content.empty() && !is_css_safe_v2(info.css_content)) continue;
            out.push_back(std::move(info));
            if (out.size() >= wire::limits::AdminAppearanceMaximumItems) break;
        }
    } catch (...) {}
    return out;
}

[[nodiscard]] http::Response issue_app_pow(ServerRuntimeContext& runtime, std::string_view scope) {
    auto salt = crypto::random_bytes(32);
    std::string salt_hex = to_lower_hex(salt);
    const std::int32_t diff = static_cast<std::int32_t>(wire::limits::PowChallengeDifficulty);
    const std::int32_t ttl = static_cast<std::int32_t>(wire::limits::PowChallengeSeconds);
    const std::int64_t ts_ms = unix_ms_now();
    std::string msg = std::format("{}|{}|{}|{}|{}", scope, salt_hex, diff, ts_ms, ttl);
    auto sig = crypto::hmac_sha256(runtime.pow_hmac_key, as_bytes(msg));
    auto resp = http::Response::aeds_owned(
        contracts::encode_pow_challenge_frame(salt_hex, diff, ts_ms, to_lower_hex(sig)));
    resp.set_no_store();
    return resp;
}

void consume_app_pow(ServerRuntimeContext& runtime, pg::PgConnection& db, const http::Request& req, std::string_view scope) {
    auto hdr = req.header(wire::headers::PowProof);
    if (!hdr || hdr->empty()) throw BusinessError(428, "Proof of work is required.", "pow_required");
    auto proof = contracts::decode_pow_proof_header(*hdr);
    const std::int32_t ttl = static_cast<std::int32_t>(wire::limits::PowChallengeSeconds);
    std::string msg = std::format("{}|{}|{}|{}|{}", scope, proof.salt, proof.difficulty, proof.timestamp_ms, ttl);
    auto exp_sig = crypto::hmac_sha256(runtime.pow_hmac_key, as_bytes(msg));
    auto act_sig = from_hex(proof.signature, true);
    if (!act_sig || !crypto::fixed_time_equals(*act_sig, exp_sig)) throw BusinessError(Rejection::Invalid, "Invalid PoW signature.");
    std::string work = proof.salt + ":" + proof.nonce;
    if (!proof.client_nonce.empty()) work += ":" + proof.client_nonce;
    if (!crypto::verify_leading_zero_bits(crypto::Sha256::hash(work), static_cast<std::uint32_t>(proof.difficulty)) &&
        !crypto::verify_leading_zero_bits(crypto::Sha256::hash(proof.salt + proof.nonce), static_cast<std::uint32_t>(proof.difficulty))) {
        throw BusinessError(Rejection::Invalid, "Invalid PoW nonce.");
    }
    auto rdig = crypto::Sha256::hash(std::format("{}|{}", scope, proof.salt));
    std::array<pg::PgParam, 1> p = {pg::PgParam::bytea(rdig)};
    if (db.execute("INSERT INTO public.scoped_pow_consumed (digest, expires_at) VALUES ($1, pg_catalog.clock_timestamp() + interval '10 minutes') ON CONFLICT DO NOTHING", p) == 0) {
        throw BusinessError(Rejection::Conflict, "PoW challenge already consumed.");
    }
}

} // namespace

// =============================================================================
// Native Publication Proofs v2: Canonical Hash + ECDSA P-256 Proof + Transparency Log Head
// =============================================================================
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
    std::int64_t outbox_id) {
    if (!runtime.capabilities.native_v2_signing_enabled ||
        runtime.capabilities.native_v2_private_key_file.empty() ||
        rights_snapshot_id <= 0 || outbox_id <= 0) {
        return;
    }

    auto key_raw = sys::read_file_secure_0600(runtime.capabilities.native_v2_private_key_file, 16384);
    auto kp = crypto::p256_load_pkcs8(key_raw);
    if (!kp) return;
    auto spki_sha = crypto::Sha256::hash(kp->spki_der);
    std::string key_id = runtime.capabilities.current_signing_key_id.empty() ? "key-v1" : runtime.capabilities.current_signing_key_id;
    std::string origin = runtime.capabilities.public_origin.value_or("https://localhost");

    // Ensure key row exists in publication_proof_key
    std::array<pg::PgParam, 2> kkp = {pg::PgParam::text(key_id), pg::PgParam::bytea(spki_sha)};
    db.execute(
        "INSERT INTO public.publication_proof_key (key_id, version, spki_sha256, not_before, not_after) "
        "VALUES ($1, 1, $2, pg_catalog.clock_timestamp() - interval '1 day', pg_catalog.clock_timestamp() + interval '10 years') "
        "ON CONFLICT (key_id) DO NOTHING", kkp);

    std::array<pg::PgParam, 2> rp = {pg::PgParam::i32(article_id), pg::PgParam::i64(revision)};
    auto rev = db.query("SELECT title, body, COALESCE(author_summary, '') FROM public.article_revision WHERE article_id = $1 AND revision = $2", rp);
    if (rev.empty()) return;
    auto cat = db.scalar("SELECT category_id FROM public.article_revision_category WHERE article_id = $1 AND revision = $2", rp);
    auto trows = db.query("SELECT tag_id FROM public.article_revision_tag WHERE article_id = $1 AND revision = $2 ORDER BY tag_id ASC", rp);
    std::vector<std::int32_t> tids;
    for (const auto& tr : trows.rows) tids.push_back(tr[0].as_i32());

    auto content_sha = contracts::compute_article_canonical_sha256(
        article_id, revision, published_at_ms, rev[0][0].as_str(), rev[0][1].as_str(), rev[0][2].as_str(),
        cat ? cat->as_i32() : 0, tids);
    auto policy_sha = crypto::Sha256::hash(std::format("rights:{}:{}", rights_snapshot_id, publication_id));

    std::array<pg::PgParam, 11> can_p = {
        pg::PgParam::i64(publication_id), pg::PgParam::i32(article_id), pg::PgParam::i64(revision),
        pg::PgParam::i32(publication_no), pg::PgParam::timestamptz_ms(published_at_ms),
        pg::PgParam::text(transition), pg::PgParam::i64(rights_snapshot_id), pg::PgParam::i64(outbox_id),
        pg::PgParam::i32(3), pg::PgParam::bytea(content_sha), pg::PgParam::bytea(policy_sha),
    };
    db.execute(
        "INSERT INTO public.article_publication_canonical "
        "(publication_id, article_id, revision, publication_no, published_at, transition, rights_snapshot_id, outbox_id, outbox_kind, canonical_version, content_sha256, policy_sha256) "
        "VALUES ($1, $2, $3, $4, $5, $6, $7, $8, 'publish', $9, $10, $11) ON CONFLICT DO NOTHING", can_p);

    std::string receipt_payload = std::format(
        "fsusblog:publication-proof:v2|{}|{}|{}|{}|{}|{}|{}",
        origin, article_id, publication_id, revision, publication_no,
        to_lower_hex(content_sha), to_lower_hex(policy_sha));
    auto sig = crypto::p256_sign_p1363(kp->private_scalar, as_bytes(receipt_payload));
    auto receipt_sha = crypto::Sha256::hash(receipt_payload);

    // Append to transparency log chain
    auto prev_head = db.query("SELECT seq, entry_sha256 FROM public.publication_transparency_head WHERE singleton FOR UPDATE");
    std::int64_t next_seq = prev_head.empty() ? 1 : (prev_head[0][0].as_i64() + 1);
    std::array<std::uint8_t, 32> prev_sha{};
    if (!prev_head.empty()) {
        auto pb = prev_head[0][1].as_bytes();
        if (pb.size() == 32) std::memcpy(prev_sha.data(), pb.data(), 32);
    }
    crypto::Sha256 eh;
    eh.update("fsusblog:transparency-entry:v2");
    eh.update(prev_sha);
    eh.update(receipt_sha);
    auto entry_sha = eh.finalize();

    std::array<pg::PgParam, 7> prf_p = {
        pg::PgParam::i64(publication_id), pg::PgParam::text(origin), pg::PgParam::text(key_id),
        pg::PgParam::bytea(spki_sha), pg::PgParam::bytea(sig), pg::PgParam::i64(next_seq),
        pg::PgParam::timestamptz_ms(published_at_ms),
    };
    db.execute(
        "INSERT INTO public.article_publication_proof "
        "(publication_id, origin, key_id, key_version, key_sha256, issued_at, signature, transparency_seq) "
        "VALUES ($1, $2, $3, 1, $4, $7, $5, $6) ON CONFLICT DO NOTHING", prf_p);

    std::array<pg::PgParam, 5> tr_p = {
        pg::PgParam::i64(next_seq), pg::PgParam::i64(publication_id),
        pg::PgParam::bytea(prev_sha), pg::PgParam::bytea(receipt_sha), pg::PgParam::bytea(entry_sha),
    };
    db.execute(
        "INSERT INTO public.article_publication_transparency (seq, publication_id, prev_sha256, receipt_sha256, entry_sha256) "
        "VALUES ($1, $2, $3, $4, $5) ON CONFLICT DO NOTHING", tr_p);

    std::string head_msg = std::format("fsusblog:transparency-head:v2|{}|{}|{}", origin, next_seq, to_lower_hex(entry_sha));
    auto head_sig = crypto::p256_sign_p1363(kp->private_scalar, as_bytes(head_msg));
    std::array<pg::PgParam, 6> hd_p = {
        pg::PgParam::i64(next_seq), pg::PgParam::bytea(entry_sha), pg::PgParam::text(origin),
        pg::PgParam::text(key_id), pg::PgParam::bytea(spki_sha), pg::PgParam::bytea(head_sig),
    };
    db.execute(
        "INSERT INTO public.publication_transparency_head "
        "(singleton, seq, entry_sha256, origin, key_id, key_version, key_sha256, attested_at, signature) "
        "VALUES (true, $1, $2, $3, $4, 1, $5, pg_catalog.clock_timestamp(), $6) "
        "ON CONFLICT (singleton) DO UPDATE SET seq = EXCLUDED.seq, entry_sha256 = EXCLUDED.entry_sha256, "
        "origin = EXCLUDED.origin, key_id = EXCLUDED.key_id, key_sha256 = EXCLUDED.key_sha256, "
        "attested_at = EXCLUDED.attested_at, signature = EXCLUDED.signature", hd_p);
}

void map_proofs_appearance_plugin_endpoints(http::Router& router, ServerRuntimeContext& runtime) {
    using http::Method;
    using http::RatePolicy;

    // =========================================================================
    // 1. Native Publication Proofs v2 & Responsibility/Rights Endpoints (11 routes)
    // =========================================================================
    router.add(Method::Get, "/integrity/v2/keys.json", [&runtime](const http::Request&) {
        auto conn = runtime.pool.acquire(pg::DbClass::PublicRead);
        auto rows = conn.get().query(
            "SELECT key_id, version, encode(spki_sha256, 'hex'), not_before, not_after, revoked_at, compromised_at "
            "FROM public.publication_proof_key ORDER BY key_id ASC");
        json::Array keys;
        for (const auto& r : rows.rows) {
            json::Object k;
            k.emplace_back("keyId", r[0].as_str());
            k.emplace_back("version", static_cast<std::int64_t>(r[1].as_i32()));
            k.emplace_back("algorithm", "ECDSA_P256_SHA256");
            k.emplace_back("spkiSha256", r[2].as_str());
            k.emplace_back("notBeforeUtc", format_iso8601_utc(r[3].as_unix_ms()));
            k.emplace_back("notAfterUtc", format_iso8601_utc(r[4].as_unix_ms()));
            if (!r[5].is_null) k.emplace_back("revokedAtUtc", format_iso8601_utc(r[5].as_unix_ms()));
            if (!r[6].is_null) k.emplace_back("compromisedAtUtc", format_iso8601_utc(r[6].as_unix_ms()));
            keys.emplace_back(std::move(k));
        }
        json::Object root;
        root.emplace_back("version", std::int64_t{2});
        root.emplace_back("origin", runtime.capabilities.public_origin.value_or(""));
        root.emplace_back("keys", std::move(keys));
        return json_ok(json::Value(std::move(root)), "public, max-age=300");
    }, {RatePolicy::Query});

    router.add(Method::Get, "/integrity/v2/log/head.json", [&runtime](const http::Request&) {
        auto conn = runtime.pool.acquire(pg::DbClass::PublicRead);
        auto rows = conn.get().query(
            "SELECT seq, encode(entry_sha256, 'hex'), origin, key_id, key_version, encode(key_sha256, 'hex'), "
            "       attested_at, encode(signature, 'hex') FROM public.publication_transparency_head WHERE singleton");
        if (rows.empty()) return http::Response::text("Not found.", 404);
        json::Object o;
        o.emplace_back("seq", rows[0][0].as_i64());
        o.emplace_back("entrySha256", rows[0][1].as_str());
        o.emplace_back("origin", rows[0][2].as_str());
        o.emplace_back("keyId", rows[0][3].as_str());
        o.emplace_back("keyVersion", static_cast<std::int64_t>(rows[0][4].as_i32()));
        o.emplace_back("keySha256", rows[0][5].as_str());
        o.emplace_back("attestedAtUtc", format_iso8601_utc(rows[0][6].as_unix_ms()));
        o.emplace_back("signatureHex", rows[0][7].as_str());
        return json_ok(json::Value(std::move(o)), "public, max-age=30");
    }, {RatePolicy::Query});

    router.add(Method::Get, "/integrity/v2/article/{id:int}/{pub:long}/rights.json", [&runtime](const http::Request& req) {
        std::int32_t art_id = req.route_i32("id").value_or(0);
        auto pub_id = parse_i64(req.route_param("pub").value_or(""));
        if (art_id <= 0 || !pub_id || *pub_id <= 0) return http::Response::text("Not found.", 404);
        auto conn = runtime.pool.acquire(pg::DbClass::PublicRead);
        std::array<pg::PgParam, 2> p = {pg::PgParam::i32(art_id), pg::PgParam::i64(*pub_id)};
        auto rows = conn.get().query(
            "SELECT r.id, r.revision, rr.enabled, rr.license_type, rr.copyright_holder, rr.copyright_year, "
            "       rr.rights_statement, rr.attribution_template, rr.copy_policy, rr.max_excerpt_chars, "
            "       rr.allow_code_copy, rr.show_public_badge, rr.proof_binding_enabled, "
            "       encode(c.content_sha256, 'hex'), encode(c.policy_sha256, 'hex'), encode(pf.signature, 'hex') "
            "FROM public.article_publication_rights r "
            "JOIN public.article_revision_rights rr ON rr.article_id = r.article_id AND rr.revision = r.revision "
            "LEFT JOIN public.article_publication_canonical c ON c.publication_id = r.publication_id "
            "LEFT JOIN public.article_publication_proof pf ON pf.publication_id = r.publication_id "
            "WHERE r.article_id = $1 AND r.publication_id = $2", p);
        if (rows.empty()) return http::Response::text("Not found.", 404);
        const auto& r = rows[0];
        json::Object o;
        o.emplace_back("snapshotId", r[0].as_i64());
        o.emplace_back("articleId", static_cast<std::int64_t>(art_id));
        o.emplace_back("publicationId", *pub_id);
        o.emplace_back("revision", r[1].as_i64());
        o.emplace_back("enabled", r[2].as_bool());
        o.emplace_back("licenseType", r[3].as_str());
        o.emplace_back("copyrightHolder", r[4].as_str());
        o.emplace_back("copyrightYear", static_cast<std::int64_t>(r[5].as_i32()));
        o.emplace_back("rightsStatement", r[6].as_str());
        o.emplace_back("attributionTemplate", r[7].as_str());
        o.emplace_back("copyPolicy", r[8].as_str());
        o.emplace_back("maxExcerptChars", static_cast<std::int64_t>(r[9].as_i32()));
        o.emplace_back("allowCodeCopy", r[10].as_bool());
        o.emplace_back("showPublicBadge", r[11].as_bool());
        o.emplace_back("proofBindingEnabled", r[12].as_bool());
        if (!r[13].is_null) o.emplace_back("contentSha256", r[13].as_str());
        if (!r[14].is_null) o.emplace_back("policySha256", r[14].as_str());
        if (!r[15].is_null) o.emplace_back("signatureHex", r[15].as_str());
        return json_ok(json::Value(std::move(o)), "public, max-age=300");
    }, {RatePolicy::Query});

    router.add(Method::Get, "/integrity/v2/article/{id:int}/{pub:long}/daily-proof.json", [&runtime](const http::Request& req) {
        std::int32_t art_id = req.route_i32("id").value_or(0);
        auto pub_id = parse_i64(req.route_param("pub").value_or(""));
        if (art_id <= 0 || !pub_id || *pub_id <= 0) return http::Response::text("Not found.", 404);
        auto conn = runtime.pool.acquire(pg::DbClass::PublicRead);
        std::array<pg::PgParam, 2> p = {pg::PgParam::i32(art_id), pg::PgParam::i64(*pub_id)};
        auto rows = conn.get().query(
            "SELECT c.revision, c.publication_no, c.published_at, encode(c.content_sha256, 'hex'), "
            "       encode(c.policy_sha256, 'hex'), pf.key_id, encode(pf.signature, 'hex'), "
            "       t.seq, encode(t.prev_sha256, 'hex'), encode(t.entry_sha256, 'hex') "
            "FROM public.article_publication_canonical c "
            "JOIN public.article_publication_proof pf ON pf.publication_id = c.publication_id "
            "LEFT JOIN public.article_publication_transparency t ON t.publication_id = c.publication_id "
            "WHERE c.article_id = $1 AND c.publication_id = $2", p);
        if (rows.empty()) return http::Response::text("Not found.", 404);
        const auto& r = rows[0];
        json::Object o;
        o.emplace_back("articleId", static_cast<std::int64_t>(art_id));
        o.emplace_back("publicationId", *pub_id);
        o.emplace_back("revision", r[0].as_i64());
        o.emplace_back("publicationNo", static_cast<std::int64_t>(r[1].as_i32()));
        o.emplace_back("publishedAtUtc", format_iso8601_utc(r[2].as_unix_ms()));
        o.emplace_back("contentSha256", r[3].as_str());
        o.emplace_back("policySha256", r[4].as_str());
        o.emplace_back("keyId", r[5].as_str());
        o.emplace_back("signatureHex", r[6].as_str());
        if (!r[7].is_null) {
            o.emplace_back("transparencySeq", r[7].as_i64());
            o.emplace_back("prevSha256", r[8].as_str());
            o.emplace_back("entrySha256", r[9].as_str());
        }
        return json_ok(json::Value(std::move(o)), "public, max-age=300");
    }, {RatePolicy::Query});

    auto serve_checkpoint_file = [&runtime](std::string_view rel_name) -> http::Response {
        if (runtime.capabilities.checkpoint_archive_path.empty()) return http::Response::text("Not found.", 404);
        try {
            auto dir = sys::DirFd::open_dir(runtime.capabilities.checkpoint_archive_path, false, false);
            if (!dir.stat_no_follow(rel_name).exists) return http::Response::text("Not found.", 404);
            auto bytes = dir.open_readonly_no_follow(rel_name).read_all(2 * 1024 * 1024);
            auto resp = http::Response::bytes_owned(std::move(bytes), "application/json; charset=utf-8", 200);
            resp.set_header("Cache-Control", "public, max-age=60");
            return resp;
        } catch (...) {
            return http::Response::text("Not found.", 404);
        }
    };

    router.add(Method::Get, "/integrity/v2/checkpoints/head.json", [serve_checkpoint_file](const http::Request&) {
        return serve_checkpoint_file("head.json");
    }, {RatePolicy::Query});
    router.add(Method::Get, "/integrity/v2/checkpoints/latest.json", [serve_checkpoint_file](const http::Request&) {
        return serve_checkpoint_file("latest.json");
    }, {RatePolicy::Query});
    router.add(Method::Get, "/integrity/v2/checkpoints/daily/{day}.json", [serve_checkpoint_file](const http::Request& req) {
        auto day = req.route_param("day").value_or("");
        if (day.size() != 10 || day[4] != '-' || day[7] != '-') return http::Response::text("Not found.", 404);
        return serve_checkpoint_file(std::format("daily-{}.json", day));
    }, {RatePolicy::Query});

    router.add(Method::Get, "/integrity/article/{id:int}/responsibility.json", [&runtime](const http::Request& req) {
        std::int32_t art_id = req.route_i32("id").value_or(0);
        auto conn = runtime.pool.acquire(pg::DbClass::PublicRead);
        std::array<pg::PgParam, 1> p = {pg::PgParam::i32(art_id)};
        auto rows = conn.get().query(
            "SELECT r.id, r.revision, r.responsible_party, r.basis, r.reference, r.recorded_by, r.recorded_at "
            "FROM public.article_publication ap "
            "JOIN public.article_revision_responsibility r ON r.article_id = ap.article_id AND r.revision = ap.revision "
            "WHERE ap.article_id = $1", p);
        if (rows.empty()) return http::Response::text("Not found.", 404);
        json::Object o;
        o.emplace_back("snapshotId", rows[0][0].as_i64());
        o.emplace_back("articleId", static_cast<std::int64_t>(art_id));
        o.emplace_back("revision", rows[0][1].as_i64());
        o.emplace_back("responsibleParty", rows[0][2].as_str());
        o.emplace_back("basis", rows[0][3].as_str());
        o.emplace_back("reference", rows[0][4].as_str());
        o.emplace_back("recordedBy", rows[0][5].as_str());
        o.emplace_back("recordedAtUtc", format_iso8601_utc(rows[0][6].as_unix_ms()));
        return json_ok(json::Value(std::move(o)));
    }, {RatePolicy::Query});

    router.add(Method::Get, "/integrity/article/{id:int}/revisions/{rev:long}/responsibility.json", [&runtime](const http::Request& req) {
        std::int32_t art_id = req.route_i32("id").value_or(0);
        auto rev = parse_i64(req.route_param("rev").value_or(""));
        if (art_id <= 0 || !rev || *rev <= 0) return http::Response::text("Not found.", 404);
        auto conn = runtime.pool.acquire(pg::DbClass::PublicRead);
        std::array<pg::PgParam, 2> p = {pg::PgParam::i32(art_id), pg::PgParam::i64(*rev)};
        auto rows = conn.get().query(
            "SELECT id, responsible_party, basis, reference, recorded_by, recorded_at "
            "FROM public.article_revision_responsibility WHERE article_id = $1 AND revision = $2", p);
        if (rows.empty()) return http::Response::text("Not found.", 404);
        json::Object o;
        o.emplace_back("snapshotId", rows[0][0].as_i64());
        o.emplace_back("articleId", static_cast<std::int64_t>(art_id));
        o.emplace_back("revision", *rev);
        o.emplace_back("responsibleParty", rows[0][1].as_str());
        o.emplace_back("basis", rows[0][2].as_str());
        o.emplace_back("reference", rows[0][3].as_str());
        o.emplace_back("recordedBy", rows[0][4].as_str());
        o.emplace_back("recordedAtUtc", format_iso8601_utc(rows[0][5].as_unix_ms()));
        return json_ok(json::Value(std::move(o)));
    }, {RatePolicy::Query});

    router.add(Method::Get, "/integrity/article/{id:int}/responsibility/archive.json", [&runtime](const http::Request& req) {
        std::int32_t art_id = req.route_i32("id").value_or(0);
        auto conn = runtime.pool.acquire(pg::DbClass::PublicRead);
        std::array<pg::PgParam, 1> p = {pg::PgParam::i32(art_id)};
        auto rows = conn.get().query(
            "SELECT id, revision, responsible_party, basis, reference, recorded_by, recorded_at "
            "FROM public.article_revision_responsibility WHERE article_id = $1 ORDER BY revision ASC", p);
        json::Array arr;
        for (const auto& r : rows.rows) {
            json::Object o;
            o.emplace_back("snapshotId", r[0].as_i64());
            o.emplace_back("revision", r[1].as_i64());
            o.emplace_back("responsibleParty", r[2].as_str());
            o.emplace_back("basis", r[3].as_str());
            o.emplace_back("reference", r[4].as_str());
            o.emplace_back("recordedBy", r[5].as_str());
            o.emplace_back("recordedAtUtc", format_iso8601_utc(r[6].as_unix_ms()));
            arr.emplace_back(std::move(o));
        }
        return json_ok(json::Value(std::move(arr)));
    }, {RatePolicy::Query});

    router.add(Method::Get, "/integrity/article/{id:int}/rights/archive.json", [&runtime](const http::Request& req) {
        std::int32_t art_id = req.route_i32("id").value_or(0);
        auto conn = runtime.pool.acquire(pg::DbClass::PublicRead);
        std::array<pg::PgParam, 1> p = {pg::PgParam::i32(art_id)};
        auto rows = conn.get().query(
            "SELECT r.id, r.publication_id, r.revision, rr.license_type, rr.copyright_holder, rr.copyright_year, rr.copy_policy "
            "FROM public.article_publication_rights r "
            "JOIN public.article_revision_rights rr ON rr.article_id = r.article_id AND rr.revision = r.revision "
            "WHERE r.article_id = $1 ORDER BY r.publication_id ASC", p);
        json::Array arr;
        for (const auto& r : rows.rows) {
            json::Object o;
            o.emplace_back("snapshotId", r[0].as_i64());
            o.emplace_back("publicationId", r[1].as_i64());
            o.emplace_back("revision", r[2].as_i64());
            o.emplace_back("licenseType", r[3].as_str());
            o.emplace_back("copyrightHolder", r[4].as_str());
            o.emplace_back("copyrightYear", static_cast<std::int64_t>(r[5].as_i32()));
            o.emplace_back("copyPolicy", r[6].as_str());
            arr.emplace_back(std::move(o));
        }
        return json_ok(json::Value(std::move(arr)));
    }, {RatePolicy::Query});

    // =========================================================================
    // 2. Signed Appearance System (8 admin wire routes + 5 public asset routes)
    // =========================================================================
    router.add(Method::Get, wire::routes::AdminAppearanceState, [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        auto cur = conn.get().query("SELECT revision, theme_digest, font_digest FROM public.appearance_activation WHERE singleton");
        auto prev = conn.get().query("SELECT previous_theme_digest, previous_font_digest FROM public.appearance_activation_audit ORDER BY revision DESC LIMIT 1");
        wire::AdminAppearanceState st{
            cur.empty() ? 0 : cur[0][0].as_i64(),
            cur.empty() ? "" : cur[0][1].as_str(),
            cur.empty() ? "" : cur[0][2].as_str(),
            !runtime.capabilities.appearance_root.empty(),
            !prev.empty(),
            prev.empty() ? "" : prev[0][0].as_str(),
            prev.empty() ? "" : prev[0][1].as_str(),
        };
        auto resp = http::Response::aeds_owned(wire::Aeds::encode_record(st));
        resp.set_no_store();
        resp.set_header(wire::headers::AdminPermissionSession, admin.permission_session);
        return resp;
    }, {RatePolicy::Query, true});

    router.add(Method::Get, wire::routes::AdminAppearanceCatalog, [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        auto pkgs = scan_appearance_catalog(runtime);
        wire::Writer w;
        w.i32(static_cast<std::int32_t>(pkgs.size()));
        for (const auto& p : pkgs) {
            w.text(p.id, wire::limits::AdminAppearanceIdBytes)
             .text(p.version, wire::limits::AdminAppearanceVersionBytes)
             .text(p.digest, wire::limits::AdminAppearanceDigestBytes)
             .boolean(p.is_font);
        }
        auto resp = http::Response::aeds_owned(wire::Aeds::encode(wire::FrameType::AdminAppearanceCatalog, w.written()));
        resp.set_no_store();
        resp.set_header(wire::headers::AdminPermissionSession, admin.permission_session);
        return resp;
    }, {RatePolicy::Query, true});

    router.add(Method::Get, wire::routes::AdminAppearanceHistory, [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        std::int64_t before = parse_i64(req.query_bounded("before", 19).value_or("")).value_or(0);
        std::array<pg::PgParam, 1> p = {pg::PgParam::i64(before)};
        auto rows = conn.get().query(
            "SELECT a.revision, a.happened_at, ap.handle, a.rollback, a.previous_theme_digest, a.previous_font_digest, a.theme_digest, a.font_digest "
            "FROM public.appearance_activation_audit a JOIN public.admin_principal ap ON ap.id = a.principal_id "
            "WHERE ($1 = 0 OR a.revision < $1) ORDER BY a.revision DESC LIMIT 21", p);
        bool has_more = rows.row_count() > wire::limits::AdminAppearanceHistoryPageSize;
        std::size_t cnt = std::min<std::size_t>(wire::limits::AdminAppearanceHistoryPageSize, rows.row_count());
        std::int64_t next_before = (has_more && cnt > 0) ? rows[cnt - 1][0].as_i64() : 0;
        wire::Writer w;
        w.i64(next_before).i32(static_cast<std::int32_t>(cnt));
        for (std::size_t i = 0; i < cnt; ++i) {
            const auto& r = rows[i];
            w.i64(r[0].as_i64()).i64(r[1].as_unix_ms()).text(r[2].as_str(), wire::limits::AdminHandleBytes)
             .boolean(r[3].as_bool()).text(r[4].as_str(), 64).text(r[5].as_str(), 64)
             .text(r[6].as_str(), 64).text(r[7].as_str(), 64);
        }
        auto resp = http::Response::aeds_owned(wire::Aeds::encode(wire::FrameType::AdminAppearanceHistory, w.written()));
        resp.set_no_store();
        resp.set_header(wire::headers::AdminPermissionSession, admin.permission_session);
        return resp;
    }, {RatePolicy::Query, true});

    router.add(Method::Get, wire::routes::AdminAppearanceFontDetail, [&runtime](const http::Request& req) {
        auto dig = req.query_bounded("digest", 64).value_or("");
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        for (const auto& p : scan_appearance_catalog(runtime)) {
            if (p.is_font && p.digest == dig) {
                wire::AdminAppearanceFontDetail det{
                    p.id, p.version, p.digest, p.name, p.family, p.license_name, p.license_text,
                    p.face_weight, p.face_style, p.woff2_bytes.empty() ? p.digest : to_lower_hex(crypto::Sha256::hash(p.woff2_bytes)),
                    static_cast<std::int32_t>(p.woff2_bytes.size()), p.unicode_range,
                    p.source_kind, p.source_package, p.source_version, p.source_upstream
                };
                auto resp = http::Response::aeds_owned(wire::Aeds::encode_record(det));
                resp.set_no_store();
                resp.set_header(wire::headers::AdminPermissionSession, admin.permission_session);
                return resp;
            }
        }
        throw BusinessError(Rejection::NotFound, "Appearance font package not found.");
    }, {RatePolicy::Query, true});

    router.add(Method::Post, wire::routes::AdminAppearancePow, [&runtime](const http::Request& req) {
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        return issue_app_pow(runtime, std::format("admin-appearance:{}", admin.uuid.to_string()));
    }, {RatePolicy::Command, true});

    router.add(Method::Post, wire::routes::AdminAppearanceStepUpBegin, [&runtime](const http::Request& req) {
        auto cmd = wire::Aeds::decode_record<wire::AdminAppearanceCommand>(
            req.require_aeds_body(wire::limits::AdminAppearanceCommandFrameBytes),
            wire::limits::AdminAppearanceCommandFrameBytes);
        auto fp = crypto::Sha256::hash(wire::Aeds::encode_record(cmd));
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        std::vector<std::uint8_t> frame;
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            frame = runtime.begin_admin_step_up(db, admin, AdminStepUpAction::ActivateAppearance, fp);
        });
        auto resp = http::Response::aeds_owned(std::move(frame));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Command, true});

    router.add(Method::Post, wire::routes::AdminAppearanceStepUpComplete, [&runtime](const http::Request& req) {
        auto assertion = contracts::decode_passkey_login_complete_frame(
            req.require_aeds_body(wire::limits::MaxPasskeyFrameBytes), false);
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);
        std::vector<std::uint8_t> frame;
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            frame = runtime.complete_admin_step_up(db, admin, AdminStepUpAction::ActivateAppearance, assertion);
        });
        auto resp = http::Response::aeds_owned(std::move(frame));
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Command, true});

    router.add(Method::Post, wire::routes::AdminAppearanceApply, [&runtime](const http::Request& req) {
        auto cmd = wire::Aeds::decode_record<wire::AdminAppearanceCommand>(
            req.require_aeds_body(wire::limits::AdminAppearanceCommandFrameBytes),
            wire::limits::AdminAppearanceCommandFrameBytes);
        if ((!cmd.theme.empty() && !is_lower_hex_64(cmd.theme)) || (!cmd.font.empty() && !is_lower_hex_64(cmd.font))) {
            throw BusinessError(Rejection::Invalid, "Invalid appearance package digest.");
        }
        auto fp = crypto::Sha256::hash(wire::Aeds::encode_record(cmd));
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, true);
        wire::AdminAppearanceState out{};
        bool need_proof = false;

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            if (!runtime.consume_admin_step_up_proof(db, admin, AdminStepUpAction::ActivateAppearance,
                                                     req.header(wire::headers::MfaProof), fp)) {
                need_proof = true;
                return;
            }
            consume_app_pow(runtime, db, req, std::format("admin-appearance:{}", admin.uuid.to_string()));
            auto cur = db.query("SELECT revision, theme_digest, font_digest FROM public.appearance_activation WHERE singleton FOR UPDATE");
            std::int64_t cur_rev = cur[0][0].as_i64();
            std::string prev_t = cur[0][1].as_str();
            std::string prev_f = cur[0][2].as_str();
            if (cur_rev != cmd.expected_revision || prev_t != cmd.current_theme || prev_f != cmd.current_font) {
                throw BusinessError(Rejection::Conflict, "Appearance state changed concurrently.");
            }
            std::int64_t next_rev = cur_rev + 1;
            std::array<pg::PgParam, 3> up = {pg::PgParam::i64(next_rev), pg::PgParam::text(cmd.theme), pg::PgParam::text(cmd.font)};
            db.execute("UPDATE public.appearance_activation SET revision = $1, theme_digest = $2, font_digest = $3 WHERE singleton", up);
            std::array<pg::PgParam, 7> ap = {
                pg::PgParam::i64(next_rev), pg::PgParam::uuid(admin.uuid), pg::PgParam::boolean(cmd.rollback),
                pg::PgParam::text(prev_t), pg::PgParam::text(prev_f), pg::PgParam::text(cmd.theme), pg::PgParam::text(cmd.font),
            };
            db.execute(
                "INSERT INTO public.appearance_activation_audit "
                "(revision, principal_id, rollback, previous_theme_digest, previous_font_digest, theme_digest, font_digest, happened_at) "
                "VALUES ($1, $2, $3, $4, $5, $6, $7, pg_catalog.clock_timestamp())", ap);
            out = wire::AdminAppearanceState{next_rev, cmd.theme, cmd.font, !runtime.capabilities.appearance_root.empty(), true, prev_t, prev_f};
        });
        if (need_proof) return http::Response::aeds_error(428, "MFA_PROOF_REQUIRED", {}, req.trace_id);
        auto resp = http::Response::aeds_owned(wire::Aeds::encode_record(out));
        resp.set_no_store();
        resp.set_header(wire::headers::AdminPermissionSession, admin.permission_session);
        return resp;
    }, {RatePolicy::Command, true});

    // Public Appearance Asset Serving (5 routes)
    auto serve_appearance_css = [&runtime](std::string_view expected_digest) -> http::Response {
        auto conn = runtime.pool.acquire(pg::DbClass::PublicRead);
        auto cur = conn.get().query("SELECT theme_digest FROM public.appearance_activation WHERE singleton");
        std::string active = cur.empty() ? "" : cur[0][0].as_str();
        if (active.empty() || (!expected_digest.empty() && active != expected_digest)) {
            auto r = http::Response::bytes_owned({}, "text/css; charset=utf-8", expected_digest.empty() ? 200 : 404);
            r.set_header("Cache-Control", expected_digest.empty() ? "public, max-age=60" : "no-store");
            return r;
        }
        for (const auto& p : scan_appearance_catalog(runtime)) {
            if (!p.is_font && p.digest == active) {
                std::vector<std::uint8_t> b(p.css_content.begin(), p.css_content.end());
                auto r = http::Response::bytes_owned(std::move(b), "text/css; charset=utf-8", 200);
                r.set_header("Cache-Control", expected_digest.empty() ? "public, max-age=60" : "public, max-age=31536000, immutable");
                r.set_header("ETag", std::format("\"{}\"", active));
                return r;
            }
        }
        return http::Response::text("Not found.", 404);
    };

    auto serve_appearance_font = [&runtime](std::string_view expected_digest) -> http::Response {
        if (!is_lower_hex_64(expected_digest)) return http::Response::text("Not found.", 404);
        for (const auto& p : scan_appearance_catalog(runtime)) {
            if (p.is_font && (p.digest == expected_digest || (!p.woff2_bytes.empty() && to_lower_hex(crypto::Sha256::hash(p.woff2_bytes)) == expected_digest))) {
                auto r = http::Response::bytes_owned(p.woff2_bytes, "font/woff2", 200);
                r.set_header("Cache-Control", "public, max-age=31536000, immutable");
                r.set_header("ETag", std::format("\"{}\"", expected_digest));
                return r;
            }
        }
        return http::Response::text("Not found.", 404);
    };

    router.add(Method::Get, "/site-appearance/current.css", [serve_appearance_css](const http::Request&) {
        return serve_appearance_css("");
    }, {RatePolicy::Query});
    router.add(Method::Get, "/site-appearance/{digest}.css", [serve_appearance_css](const http::Request& req) {
        return serve_appearance_css(req.route_param("digest").value_or(""));
    }, {RatePolicy::Query});
    router.add(Method::Get, "/site-appearance/{rev:long}/{digest}.css", [serve_appearance_css](const http::Request& req) {
        return serve_appearance_css(req.route_param("digest").value_or(""));
    }, {RatePolicy::Query});
    router.add(Method::Get, "/site-appearance/font/{digest}.woff2", [serve_appearance_font](const http::Request& req) {
        return serve_appearance_font(req.route_param("digest").value_or(""));
    }, {RatePolicy::Query});
    router.add(Method::Get, "/site-appearance/font/{rev:long}/{digest}.woff2", [serve_appearance_font](const http::Request& req) {
        return serve_appearance_font(req.route_param("digest").value_or(""));
    }, {RatePolicy::Query});

    // =========================================================================
    // 3. Author Sandboxed Plugin Preview Endpoint (POST /api/v2/authoring/draft/{id:int}/plugin-preview.md)
    // =========================================================================
    router.add(Method::Post, "/api/v2/authoring/draft/{id:int}/plugin-preview.md", [&runtime](const http::Request& req) {
        std::int32_t art_id = req.route_i32("id").value_or(0);
        if (art_id <= 0) throw BusinessError(Rejection::NotFound, "Draft not found.");
        auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
        auto admin = runtime.require_admin(conn.get(), req, false);

        std::array<pg::PgParam, 2> ap = {pg::PgParam::i32(art_id), pg::PgParam::uuid(admin.uuid)};
        auto arows = conn.get().query("SELECT revision, title, body FROM public.article WHERE id = $1 AND owner_id = $2 AND NOT deleted", ap);
        if (arows.empty()) throw BusinessError(Rejection::NotFound, "Draft not found.");

        std::string plugin_id = std::string(req.query_bounded("pluginId", 128).value_or(runtime.capabilities.author_plugin_preview_id));
        std::string script_src;
        if (!plugin_id.empty() && !runtime.capabilities.platform_plugin_root.empty()) {
            try {
                auto pdir = sys::DirFd::open_dir(runtime.capabilities.platform_plugin_root, false, false);
                std::string rel = plugin_id + ".mjs";
                if (pdir.stat_no_follow(rel).exists) {
                    auto b = pdir.open_readonly_no_follow(rel).read_all(256 * 1024);
                    script_src.assign(reinterpret_cast<const char*>(b.data()), b.size());
                }
            } catch (...) {}
        }
        if (script_src.empty() && !req.body.empty() && req.body.size() <= 256 * 1024) {
            script_src.assign(reinterpret_cast<const char*>(req.body.data()), req.body.size());
        }
        if (script_src.empty()) {
            // Identity transform fallback when no plugin script installed
            std::string body = arows[0][2].as_str();
            auto resp = http::Response::bytes_owned(
                std::vector<std::uint8_t>(body.begin(), body.end()), "text/markdown; charset=utf-8", 200);
            resp.set_no_store();
            return resp;
        }

        json::Object jreq;
        jreq.emplace_back("id", plugin_id.empty() ? "preview" : plugin_id);
        jreq.emplace_back("source", script_src);
        jreq.emplace_back("markdown", arows[0][2].as_str());
        jreq.emplace_back("timeoutMs", std::int64_t{200});
        std::string req_str = json::stringify(json::Value(std::move(jreq)));
        std::vector<std::uint8_t> stdin_b(req_str.begin(), req_str.end());

        std::vector<std::uint8_t> out_md;
        std::string worker_exe = "build/bin/fsusblog-plugin-worker";
        if (sys::stat_path(worker_exe).exists) {
            sys::SandboxPolicy pol;
            pol.deny_network = true;
            pol.deny_host_files = true;
            pol.cpu_seconds = 3;
            pol.memory_bytes = 128ULL * 1024 * 1024;
            std::vector<std::string> args;
            std::vector<std::pair<std::string, std::string>> env;
            auto res = sys::run_sandboxed_subprocess(worker_exe, args, env, stdin_b, 4000, pol, 2 * 1024 * 1024);
            if (!res.timed_out && res.exit_code == 0 && !res.stdout_bytes.empty()) {
                out_md = std::move(res.stdout_bytes);
            }
        }
        if (out_md.empty()) {
            int rc = js::execute_pure_plugin_stdio(stdin_b, out_md);
            if (rc != 0) throw BusinessError(Rejection::Invalid, "Plugin preview execution rejected.");
        }
        auto resp = http::Response::bytes_owned(std::move(out_md), "text/markdown; charset=utf-8", 200);
        resp.set_no_store();
        return resp;
    }, {RatePolicy::Command, true});
}

} // namespace fsus::server
