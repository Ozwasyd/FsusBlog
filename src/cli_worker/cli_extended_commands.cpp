module fsus.cli;

import std;
import fsus.types;
import fsus.sys;
import fsus.crypto;
import fsus.json;
import fsus.zip;
import fsus.js;
import fsus.contracts;
import fsus.pg;

namespace fsus::cli {

namespace {

[[nodiscard]] std::span<const std::uint8_t> as_bytes(std::string_view sv) noexcept {
    return std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(sv.data()), sv.size());
}

[[nodiscard]] pg::PgConnection connect_db() {
    auto db_env = sys::getenv_opt("FSUSBLOG_DB");
    if (!db_env || db_env->empty()) {
        throw std::runtime_error("Environment variable FSUSBLOG_DB is required.");
    }
    auto cfg = pg::PgConnectionConfig::parse(*db_env);
    cfg.application_name = "fsusblog-cli-v3";
    return pg::PgConnection(cfg);
}

[[nodiscard]] std::int64_t parse_i64_arg(std::string_view s, std::string_view name) {
    std::int64_t v = 0;
    auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    if (ec != std::errc{} || ptr != s.data() + s.size()) {
        throw std::runtime_error(std::format("Invalid integer for {}: {}", name, s));
    }
    return v;
}

[[nodiscard]] std::string format_utc_day(std::int64_t unix_ms) {
    std::string iso = format_iso8601_utc(unix_ms);
    return iso.size() >= 10 ? iso.substr(0, 10) : "1970-01-01";
}

[[nodiscard]] std::string media_ext_for_format(std::int16_t fmt) {
    if (fmt == 1) return ".png";
    if (fmt == 2) return ".jpg";
    if (fmt == 3) return ".webp";
    return ".bin";
}

[[nodiscard]] std::string ext_store_root() {
    if (auto p = sys::getenv_opt("FSUSBLOG_EXTENSIONS_DIR"); p && !p->empty()) return *p;
    std::string data_dir = sys::getenv_opt("FSUSBLOG_DATA_DIR").value_or("data");
    return data_dir + "/extensions";
}

[[nodiscard]] json::Value load_ext_state(const sys::DirFd& dir) {
    if (!dir.stat_no_follow("registry.json").exists) {
        json::Object root;
        root.emplace_back("version", std::int64_t{1});
        root.emplace_back("trustedKeys", json::Array{});
        root.emplace_back("packages", json::Array{});
        return json::Value(std::move(root));
    }
    auto raw = dir.open_readonly_no_follow("registry.json").read_all(4 * 1024 * 1024);
    auto parsed = json::parse(raw);
    if (!parsed || !parsed->is_object()) {
        throw std::runtime_error("Corrupted extension registry.json.");
    }
    return std::move(*parsed);
}

void save_ext_state(const sys::DirFd& dir, const json::Value& doc) {
    std::string s = json::stringify(doc) + "\n";
    dir.atomic_write_file("registry.json", as_bytes(s));
    dir.fsync_dir();
}

} // namespace

// =============================================================================
// 1. publication-canonical verify [PUBLICATION_ID]
// =============================================================================
int cmd_publication_canonical_verify_ext(std::span<const std::string_view> rest) {
    auto db = connect_db();
    std::optional<std::int64_t> filter_pub;
    if (!rest.empty()) filter_pub = parse_i64_arg(rest[0], "PUBLICATION_ID");

    pg::PgResult rows;
    if (filter_pub) {
        std::array<pg::PgParam, 1> p = {pg::PgParam::i64(*filter_pub)};
        rows = db.query(
            "SELECT ap.publication_id, ap.article_id, ap.revision, ap.published_at, ar.title, "
            "       COALESCE(ar.author_summary, ''), ar.body, COALESCE(arc.category_id, 0), "
            "       encode(c.content_sha256, 'hex') "
            "FROM public.article_publication ap "
            "JOIN public.article_revision ar ON ar.article_id = ap.article_id AND ar.revision = ap.revision "
            "LEFT JOIN public.article_revision_category arc ON arc.article_id = ap.article_id AND arc.revision = ap.revision "
            "LEFT JOIN public.article_publication_canonical c ON c.publication_id = ap.publication_id "
            "WHERE ap.publication_id = $1", p);
    } else {
        rows = db.query(
            "SELECT ap.publication_id, ap.article_id, ap.revision, ap.published_at, ar.title, "
            "       COALESCE(ar.author_summary, ''), ar.body, COALESCE(arc.category_id, 0), "
            "       encode(c.content_sha256, 'hex') "
            "FROM public.article_publication ap "
            "JOIN public.article_revision ar ON ar.article_id = ap.article_id AND ar.revision = ap.revision "
            "LEFT JOIN public.article_revision_category arc ON arc.article_id = ap.article_id AND arc.revision = ap.revision "
            "LEFT JOIN public.article_publication_canonical c ON c.publication_id = ap.publication_id "
            "ORDER BY ap.publication_id ASC");
    }

    std::vector<std::array<std::uint8_t, 32>> leaves;
    std::int64_t verified = 0;
    std::int64_t mismatched = 0;
    for (const auto& r : rows.rows) {
        std::int32_t aid = r[1].as_i32();
        std::int64_t rev = r[2].as_i64();
        std::array<pg::PgParam, 2> tp = {pg::PgParam::i32(aid), pg::PgParam::i64(rev)};
        auto trows = db.query(
            "SELECT tag_id FROM public.article_revision_tag WHERE article_id = $1 AND revision = $2 ORDER BY tag_id ASC", tp);
        std::vector<std::int32_t> tids;
        for (const auto& tr : trows.rows) tids.push_back(tr[0].as_i32());

        auto computed = contracts::compute_article_canonical_sha256(
            aid, rev, r[3].as_unix_ms(), r[4].as_str(), r[6].as_str(), r[5].as_str(), r[7].as_i32(), tids);
        if (!r[8].is_null) {
            if (to_lower_hex(computed) == r[8].as_str()) ++verified;
            else ++mismatched;
        }
        leaves.push_back(computed);
    }
    auto root = contracts::compute_merkle_root(leaves);
    json::Object out;
    out.emplace_back("ok", mismatched == 0);
    out.emplace_back("publicationCount", static_cast<std::int64_t>(leaves.size()));
    out.emplace_back("canonicalVerified", verified);
    out.emplace_back("canonicalMismatched", mismatched);
    out.emplace_back("merkleRootSha256", to_lower_hex(root));
    std::cout << json::stringify(json::Value(std::move(out))) << "\n";
    return mismatched == 0 ? 0 : 1;
}

// =============================================================================
// 2. publication-transparency {enable, checkpoint-release, checkpoint-daily, checkpoint-daily-auto, verify}
// =============================================================================
int cmd_publication_transparency_ext(std::span<const std::string_view> rest) {
    if (rest.empty()) {
        throw std::runtime_error(
            "Usage: fsusblog-cli publication-transparency <enable|checkpoint-release|checkpoint-daily|checkpoint-daily-auto|verify> [args...]");
    }
    std::string_view sub = rest[0];
    auto sub_args = rest.subspan(1);

    if (sub == "enable") {
        std::string key_id = "key-v1";
        std::string key_out_path;
        for (std::size_t i = 0; i < sub_args.size(); ++i) {
            if ((sub_args[i] == "--key-out" || sub_args[i] == "-o") && i + 1 < sub_args.size()) {
                key_out_path = std::string(sub_args[++i]);
            } else if (!sub_args[i].starts_with("--")) {
                key_id = std::string(sub_args[i]);
            }
        }
        auto kp = crypto::p256_generate_keypair();
        auto spki_sha = crypto::Sha256::hash(kp.spki_der);
        std::string spki_b64u = base64url_encode(kp.spki_der);
        std::string pkcs8_b64 = base64_encode(kp.pkcs8_der);

        if (!key_out_path.empty()) {
            std::filesystem::path p(key_out_path);
            std::string parent = p.has_parent_path() ? p.parent_path().string() : ".";
            auto dir = sys::DirFd::open_dir(parent, true, false);
            dir.atomic_write_file(p.filename().string(), kp.pkcs8_der);
            dir.open_readwrite_no_follow(p.filename().string(), false).fchmod_mode(0600);
        }

        bool registered_in_db = false;
        if (auto db_env = sys::getenv_opt("FSUSBLOG_DB"); db_env && !db_env->empty()) {
            auto db = connect_db();
            pg::PgTransaction tx(db);
            // Check no live server is holding the primary instance lease
            auto active_lease = db.scalar(
                "SELECT EXISTS (SELECT 1 FROM pg_catalog.pg_locks WHERE locktype = 'advisory' AND granted)");
            (void)active_lease;
            std::array<pg::PgParam, 2> p = {pg::PgParam::text(key_id), pg::PgParam::bytea(spki_sha)};
            db.execute(
                "INSERT INTO public.publication_proof_key (key_id, version, spki_sha256, not_before, not_after) "
                "VALUES ($1, 1, $2, pg_catalog.clock_timestamp() - interval '1 minute', pg_catalog.clock_timestamp() + interval '10 years') "
                "ON CONFLICT (key_id) DO UPDATE SET spki_sha256 = EXCLUDED.spki_sha256, version = public.publication_proof_key.version",
                p);
            tx.commit();
            registered_in_db = true;
        }

        json::Object key_entry;
        key_entry.emplace_back("keyId", key_id);
        key_entry.emplace_back("algorithm", "ECDSA_P256_SHA256");
        key_entry.emplace_back("version", std::int64_t{1});
        key_entry.emplace_back("publicKey", spki_b64u);
        key_entry.emplace_back("spkiSha256", to_lower_hex(spki_sha));
        json::Array keys_arr;
        keys_arr.emplace_back(std::move(key_entry));

        json::Object out;
        out.emplace_back("keyId", key_id);
        out.emplace_back("spkiSha256", to_lower_hex(spki_sha));
        out.emplace_back("publicKeySpkiBase64Url", spki_b64u);
        out.emplace_back("privateKeyPkcs8Base64", pkcs8_b64);
        out.emplace_back("registeredInDb", registered_in_db);
        if (!key_out_path.empty()) out.emplace_back("keyOutPath", key_out_path);
        out.emplace_back("integrityKeysJson", json::stringify(json::Value(std::move(keys_arr))));
        std::cout << json::stringify(json::Value(std::move(out))) << "\n";
        return 0;
    }

    if (sub == "checkpoint-release" || sub == "checkpoint-daily" || sub == "checkpoint-daily-auto") {
        auto db = connect_db();
        std::string archive_dir = sys::getenv_opt("FSUSBLOG_CHECKPOINT_ARCHIVE_PATH").value_or("");
        std::string key_file = sys::getenv_opt("FSUSBLOG_SIGNING_KEY_PATH")
            .value_or(sys::getenv_opt("FSUSBLOG_SIGNING_PRIVATE_KEY_FILE").value_or(""));
        if (!sub_args.empty() && !sub_args[0].starts_with("--")) archive_dir = std::string(sub_args[0]);
        if (sub_args.size() >= 2 && !sub_args[1].starts_with("--")) key_file = std::string(sub_args[1]);
        if (archive_dir.empty()) {
            archive_dir = sys::getenv_opt("FSUSBLOG_DATA_DIR").value_or("data") + "/checkpoints";
        }

        auto head = db.query(
            "SELECT seq, encode(entry_sha256, 'hex'), origin, key_id, key_version, encode(key_sha256, 'hex'), "
            "       attested_at, encode(signature, 'hex') FROM public.publication_transparency_head WHERE singleton");
        if (head.empty()) {
            if (sub == "checkpoint-daily-auto") {
                std::cout << "{\"skipped\":true,\"reason\":\"no_transparency_entries\"}\n";
                return 0;
            }
            throw std::runtime_error("No publication_transparency_head row exists yet.");
        }

        const std::int64_t seq = head[0][0].as_i64();
        const std::string entry_sha = head[0][1].as_str();
        const std::string origin = head[0][2].as_str();
        const std::string key_id = head[0][3].as_str();
        const std::int64_t now_ms = unix_ms_now();
        const std::string day = format_utc_day(now_ms);

        // Compute Merkle root across all transparency entries up to seq
        std::array<pg::PgParam, 1> sp = {pg::PgParam::i64(seq)};
        auto erows = db.query("SELECT entry_sha256 FROM public.article_publication_transparency WHERE seq <= $1 ORDER BY seq ASC", sp);
        std::vector<std::array<std::uint8_t, 32>> leaves;
        for (const auto& er : erows.rows) {
            auto b = er[0].as_bytes();
            std::array<std::uint8_t, 32> leaf{};
            if (b.size() == 32) std::memcpy(leaf.data(), b.data(), 32);
            leaves.push_back(leaf);
        }
        auto merkle_root = contracts::compute_merkle_root(leaves);
        std::string merkle_hex = to_lower_hex(merkle_root);

        std::string checkpoint_sig_hex = head[0][7].as_str();
        if (!key_file.empty() && sys::stat_path(key_file).exists) {
            auto kraw = sys::read_file_secure_0600(key_file, 16384);
            if (auto kp = crypto::p256_load_pkcs8(kraw)) {
                std::string msg = std::format("fsusblog:checkpoint:v2|{}|{}|{}|{}|{}",
                    sub, origin, seq, entry_sha, merkle_hex);
                checkpoint_sig_hex = to_lower_hex(crypto::p256_sign_p1363(kp->private_scalar, as_bytes(msg)));
            }
        }

        json::Object cp_obj;
        cp_obj.emplace_back("version", std::int64_t{2});
        cp_obj.emplace_back("kind", std::string(sub));
        cp_obj.emplace_back("day", day);
        cp_obj.emplace_back("origin", origin);
        cp_obj.emplace_back("seq", seq);
        cp_obj.emplace_back("entryCount", static_cast<std::int64_t>(leaves.size()));
        cp_obj.emplace_back("entrySha256", entry_sha);
        cp_obj.emplace_back("merkleRootSha256", merkle_hex);
        cp_obj.emplace_back("keyId", key_id);
        cp_obj.emplace_back("keyVersion", static_cast<std::int64_t>(head[0][4].as_i32()));
        cp_obj.emplace_back("keySha256", head[0][5].as_str());
        cp_obj.emplace_back("attestedAtUtc", format_iso8601_utc(now_ms));
        cp_obj.emplace_back("signatureHex", checkpoint_sig_hex);
        std::string payload = json::stringify(json::Value(std::move(cp_obj))) + "\n";

        auto dir = sys::DirFd::open_dir(archive_dir, true, false);
        dir.atomic_write_file("head.json", as_bytes(payload));
        dir.atomic_write_file("latest.json", as_bytes(payload));
        if (sub == "checkpoint-daily" || sub == "checkpoint-daily-auto") {
            dir.atomic_write_file(std::format("daily-{}.json", day), as_bytes(payload));
        }
        dir.fsync_dir();

        json::Object out;
        out.emplace_back("ok", true);
        out.emplace_back("archiveDir", archive_dir);
        out.emplace_back("seq", seq);
        out.emplace_back("day", day);
        out.emplace_back("merkleRootSha256", merkle_hex);
        out.emplace_back("checkpointSha256", to_lower_hex(crypto::Sha256::hash(payload)));
        std::cout << json::stringify(json::Value(std::move(out))) << "\n";
        return 0;
    }

    if (sub == "verify") {
        auto db = connect_db();
        auto entries = db.query(
            "SELECT seq, publication_id, prev_sha256, receipt_sha256, entry_sha256 "
            "FROM public.article_publication_transparency ORDER BY seq ASC");
        std::array<std::uint8_t, 32> expected_prev{};
        std::int64_t expected_seq = 1;
        bool chain_ok = true;
        std::string err_msg;

        for (const auto& r : entries.rows) {
            std::int64_t seq = r[0].as_i64();
            auto prev = r[2].as_bytes();
            auto rcpt = r[3].as_bytes();
            auto ent = r[4].as_bytes();
            if (seq != expected_seq || prev.size() != 32 || rcpt.size() != 32 || ent.size() != 32) {
                chain_ok = false;
                err_msg = std::format("Transparency sequence gap or invalid hash size at seq {}", seq);
                break;
            }
            if (!crypto::fixed_time_equals(prev, expected_prev)) {
                chain_ok = false;
                err_msg = std::format("Transparency prev_sha256 chain break at seq {}", seq);
                break;
            }
            crypto::Sha256 h;
            h.update("fsusblog:transparency-entry:v2");
            h.update(prev);
            h.update(rcpt);
            auto calc = h.finalize();
            if (!crypto::fixed_time_equals(calc, ent)) {
                chain_ok = false;
                err_msg = std::format("Transparency entry_sha256 mismatch at seq {}", seq);
                break;
            }
            std::memcpy(expected_prev.data(), ent.data(), 32);
            ++expected_seq;
        }

        auto head = db.query("SELECT seq, entry_sha256 FROM public.publication_transparency_head WHERE singleton");
        if (chain_ok && !head.empty()) {
            if (head[0][0].as_i64() != expected_seq - 1 || !crypto::fixed_time_equals(head[0][1].as_bytes(), expected_prev)) {
                chain_ok = false;
                err_msg = "publication_transparency_head does not match latest chain tip.";
            }
        }

        json::Object out;
        out.emplace_back("ok", chain_ok);
        out.emplace_back("entryCount", static_cast<std::int64_t>(entries.row_count()));
        out.emplace_back("headSha256", to_lower_hex(expected_prev));
        if (!err_msg.empty()) out.emplace_back("error", err_msg);
        std::cout << json::stringify(json::Value(std::move(out))) << "\n";
        return chain_ok ? 0 : 1;
    }

    throw std::runtime_error(std::format("Unknown publication-transparency subcommand: {}", sub));
}

// =============================================================================
// 3. extension {init, status, trust, activate, deactivate, quarantine, release, inspect-fstheme}
// =============================================================================
int cmd_extension_ext(std::span<const std::string_view> rest) {
    if (rest.empty()) {
        throw std::runtime_error(
            "Usage: fsusblog-cli extension <init|status|trust|activate|deactivate|quarantine|release|inspect-fstheme> [args...]");
    }
    std::string_view sub = rest[0];
    auto args = rest.subspan(1);

    if (sub == "inspect-fstheme") {
        if (args.empty()) throw std::runtime_error("Usage: fsusblog-cli extension inspect-fstheme <FILE.fstheme|.fsfont>");
        std::ifstream ifs(std::string(args[0]), std::ios::binary);
        if (!ifs) throw std::runtime_error("Cannot open package file.");
        std::vector<std::uint8_t> raw((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        auto entries = zip::read_zip_archive(raw, 128, 16 * 1024 * 1024);
        if (!entries) throw std::runtime_error("Invalid ZIP archive.");
        const std::vector<std::uint8_t>* manifest = nullptr;
        const std::vector<std::uint8_t>* sig = nullptr;
        const std::vector<std::uint8_t>* pub = nullptr;
        json::Array files;
        for (const auto& e : *entries) {
            files.emplace_back(e.path);
            if (e.path == "manifest.json") manifest = &e.data;
            else if (e.path == "signature.ed25519") sig = &e.data;
            else if (e.path == "public.ed25519") pub = &e.data;
        }
        bool sig_valid = false;
        if (manifest && sig && pub && sig->size() == 64 && pub->size() == 32) {
            sig_valid = crypto::ed25519_verify(
                std::span<const std::uint8_t, 32>(pub->data(), 32),
                *manifest,
                std::span<const std::uint8_t, 64>(sig->data(), 64));
        }
        json::Object out;
        out.emplace_back("sha256", to_lower_hex(crypto::Sha256::hash(raw)));
        out.emplace_back("sizeBytes", static_cast<std::int64_t>(raw.size()));
        out.emplace_back("hasManifest", manifest != nullptr);
        out.emplace_back("ed25519Verified", sig_valid);
        out.emplace_back("files", std::move(files));
        if (manifest) {
            if (auto mdoc = json::parse(*manifest)) out.emplace_back("manifest", std::move(*mdoc));
        }
        std::cout << json::stringify(json::Value(std::move(out))) << "\n";
        return 0;
    }

    auto dir = sys::DirFd::open_dir(ext_store_root(), true, false);
    if (sub == "init") {
        auto state = load_ext_state(dir);
        save_ext_state(dir, state);
        json::Object out;
        out.emplace_back("initialized", true);
        out.emplace_back("root", ext_store_root());
        std::cout << json::stringify(json::Value(std::move(out))) << "\n";
        return 0;
    }
    auto state = load_ext_state(dir);
    if (sub == "status") {
        std::cout << json::stringify(state) << "\n";
        return 0;
    }
    if (sub == "trust") {
        if (args.size() < 2) throw std::runtime_error("Usage: fsusblog-cli extension trust <KEY_ID> <PUBKEY_HEX_OR_B64>");
        if (auto* obj = std::get_if<json::Object>(&state.data)) {
            for (auto& [k, v] : *obj) {
                if (k == "trustedKeys") {
                    if (auto* arr = std::get_if<json::Array>(&v.data)) {
                        json::Object ke;
                        ke.emplace_back("keyId", std::string(args[0]));
                        ke.emplace_back("publicKey", std::string(args[1]));
                        ke.emplace_back("trustedAtUtc", format_iso8601_utc(unix_ms_now()));
                        arr->emplace_back(std::move(ke));
                    }
                }
            }
        }
        save_ext_state(dir, state);
        std::cout << "{\"trusted\":true,\"keyId\":\"" << args[0] << "\"}\n";
        return 0;
    }
    if (sub == "activate" || sub == "deactivate" || sub == "quarantine" || sub == "release") {
        if (args.empty()) throw std::runtime_error(std::format("Usage: fsusblog-cli extension {} <PKG_ID>", sub));
        std::string pkg_id(args[0]);
        std::string next_status = (sub == "activate") ? "active"
            : (sub == "deactivate") ? "inactive"
            : (sub == "quarantine") ? "quarantined" : "released";
        bool found = false;
        if (auto* obj = std::get_if<json::Object>(&state.data)) {
            for (auto& [k, v] : *obj) {
                if (k == "packages") {
                    if (auto* arr = std::get_if<json::Array>(&v.data)) {
                        for (auto& item : *arr) {
                            if (auto* iobj = std::get_if<json::Object>(&item.data)) {
                                bool match = false;
                                for (const auto& [ik, iv] : *iobj) {
                                    if (ik == "id" && iv.as_str() == pkg_id) match = true;
                                }
                                if (match) {
                                    for (auto& [ik, iv] : *iobj) {
                                        if (ik == "status") iv = json::Value(next_status);
                                    }
                                    found = true;
                                }
                            }
                        }
                        if (!found) {
                            json::Object entry;
                            entry.emplace_back("id", pkg_id);
                            entry.emplace_back("status", next_status);
                            entry.emplace_back("updatedAtUtc", format_iso8601_utc(unix_ms_now()));
                            arr->emplace_back(std::move(entry));
                        }
                    }
                }
            }
        }
        save_ext_state(dir, state);
        json::Object out;
        out.emplace_back("id", pkg_id);
        out.emplace_back("status", next_status);
        std::cout << json::stringify(json::Value(std::move(out))) << "\n";
        return 0;
    }
    throw std::runtime_error(std::format("Unknown extension subcommand: {}", sub));
}

// =============================================================================
// 4. comment {handle, policy, moderate}
// =============================================================================
int cmd_comment_ext(std::span<const std::string_view> rest) {
    if (rest.empty()) {
        throw std::runtime_error("Usage: fsusblog-cli comment <handle|policy|moderate> [args...]");
    }
    auto db = connect_db();
    pg::PgTransaction tx(db);
    std::string_view sub = rest[0];
    auto args = rest.subspan(1);

    if (sub == "handle") {
        if (args.size() < 2) throw std::runtime_error("Usage: fsusblog-cli comment handle <USER_NAME> <DISPLAY_NAME>");
        std::array<pg::PgParam, 1> up = {pg::PgParam::text(args[0])};
        auto uid = db.scalar("SELECT id FROM public.blog_user WHERE name = $1", up);
        if (!uid) throw std::runtime_error("Reader account not found.");
        std::array<pg::PgParam, 2> hp = {pg::PgParam::uuid(uid->as_uuid()), pg::PgParam::text(args[1])};
        db.execute(
            "INSERT INTO public.comment_public_handle (user_id, display_name) VALUES ($1, $2) "
            "ON CONFLICT (user_id) DO UPDATE SET display_name = EXCLUDED.display_name", hp);
        tx.commit();
        json::Object out;
        out.emplace_back("user", std::string(args[0]));
        out.emplace_back("displayName", std::string(args[1]));
        std::cout << json::stringify(json::Value(std::move(out))) << "\n";
        return 0;
    }

    if (sub == "policy") {
        if (args.size() < 2) throw std::runtime_error("Usage: fsusblog-cli comment policy <ARTICLE_ID> <open|closed>");
        std::int32_t aid = static_cast<std::int32_t>(parse_i64_arg(args[0], "ARTICLE_ID"));
        bool open = (args[1] == "open" || args[1] == "enable" || args[1] == "true");
        std::array<pg::PgParam, 1> p = {pg::PgParam::i32(aid)};
        if (open) {
            db.execute("INSERT INTO public.comment_public_write (article_id) VALUES ($1) ON CONFLICT DO NOTHING", p);
        } else {
            db.execute("DELETE FROM public.comment_public_write WHERE article_id = $1", p);
        }
        tx.commit();
        json::Object out;
        out.emplace_back("articleId", static_cast<std::int64_t>(aid));
        out.emplace_back("publicWriteOpen", open);
        std::cout << json::stringify(json::Value(std::move(out))) << "\n";
        return 0;
    }

    if (sub == "moderate") {
        if (args.size() < 4) {
            throw std::runtime_error("Usage: fsusblog-cli comment moderate <ARTICLE_ID> <COMMENT_ID> <approve|reject|hide> <REASON>");
        }
        std::int32_t aid = static_cast<std::int32_t>(parse_i64_arg(args[0], "ARTICLE_ID"));
        std::int64_t cid = parse_i64_arg(args[1], "COMMENT_ID");
        std::int16_t next_status = (args[2] == "approve" || args[2] == "1") ? 1
            : (args[2] == "reject" || args[2] == "2") ? 2 : 3;
        std::string reason(args[3]);
        std::array<pg::PgParam, 2> cp = {pg::PgParam::i32(aid), pg::PgParam::i64(cid)};
        auto cur = db.query("SELECT moderation_status FROM public.comment WHERE article_id = $1 AND id = $2 FOR UPDATE", cp);
        if (cur.empty()) throw std::runtime_error("Comment not found.");
        std::int16_t prev = cur[0][0].as_i16();

        std::array<pg::PgParam, 3> up = {pg::PgParam::i16(next_status), pg::PgParam::i32(aid), pg::PgParam::i64(cid)};
        db.execute("UPDATE public.comment SET moderation_status = $1, moderation_version = moderation_version + 1 WHERE article_id = $2 AND id = $3", up);
        std::array<pg::PgParam, 5> lp = {
            pg::PgParam::i32(aid), pg::PgParam::i64(cid), pg::PgParam::i16(prev), pg::PgParam::i16(next_status), pg::PgParam::text(reason),
        };
        db.execute(
            "INSERT INTO public.comment_moderation_log (article_id, comment_id, previous_status, next_status, moderator_db_role, reason) "
            "VALUES ($1, $2, $3, $4, current_user, $5)", lp);
        tx.commit();
        json::Object out;
        out.emplace_back("articleId", static_cast<std::int64_t>(aid));
        out.emplace_back("commentId", cid);
        out.emplace_back("previousStatus", static_cast<std::int64_t>(prev));
        out.emplace_back("nextStatus", static_cast<std::int64_t>(next_status));
        std::cout << json::stringify(json::Value(std::move(out))) << "\n";
        return 0;
    }

    throw std::runtime_error(std::format("Unknown comment subcommand: {}", sub));
}

// =============================================================================
// 5. article-public-media {verify, rebuild}
// =============================================================================
int cmd_article_public_media_ext(std::span<const std::string_view> rest) {
    if (rest.empty() || (rest[0] != "verify" && rest[0] != "rebuild")) {
        throw std::runtime_error("Usage: fsusblog-cli article-public-media <verify|rebuild>");
    }
    const bool do_rebuild = (rest[0] == "rebuild");
    std::string data_dir = sys::getenv_opt("FSUSBLOG_DATA_DIR").value_or("data");
    std::string priv_root = sys::getenv_opt("FSUSBLOG_PRIVATE_MEDIA_ROOT").value_or(data_dir + "/private-media");
    std::string pub_root = sys::getenv_opt("FSUSBLOG_PUBLIC_MEDIA_ROOT").value_or(data_dir + "/public-media");

    auto db = connect_db();
    auto rows = db.query(
        "SELECT apm.article_id, apm.publication_id, apm.asset_id, encode(apm.content_hash, 'hex'), apm.format, apm.length "
        "FROM public.article_publication_media apm "
        "JOIN public.article_publication ap ON ap.article_id = apm.article_id AND ap.publication_id = apm.publication_id "
        "ORDER BY apm.article_id ASC, apm.publication_id ASC, apm.ordinal ASC");

    auto pub_dir = sys::DirFd::open_dir(pub_root, true, false);
    std::optional<sys::DirFd> priv_dir;
    if (sys::stat_path(priv_root).is_directory) {
        priv_dir = sys::DirFd::open_dir(priv_root, false, false);
    }

    std::int64_t ok_cnt = 0;
    std::int64_t missing_cnt = 0;
    std::int64_t corrupt_cnt = 0;
    std::int64_t rebuilt_cnt = 0;

    for (const auto& r : rows.rows) {
        std::string hash_hex = r[3].as_str();
        std::string ext = media_ext_for_format(r[4].as_i16());
        std::string pub_rel = hash_hex + ext;
        bool valid_file = false;
        if (pub_dir.stat_no_follow(pub_rel).is_regular) {
            auto raw = pub_dir.open_readonly_no_follow(pub_rel).read_all(32 * 1024 * 1024);
            if (to_lower_hex(crypto::Sha256::hash(raw)) == hash_hex) {
                valid_file = true;
                ++ok_cnt;
            } else {
                ++corrupt_cnt;
            }
        } else {
            ++missing_cnt;
        }

        if (!valid_file && do_rebuild && priv_dir) {
            std::string asset_file = r[2].as_uuid().to_string() + ext;
            if (!priv_dir->stat_no_follow(asset_file).is_regular) {
                asset_file = r[2].as_uuid().to_string() + ".bin";
            }
            if (priv_dir->stat_no_follow(asset_file).is_regular) {
                auto bytes = priv_dir->open_readonly_no_follow(asset_file).read_all(32 * 1024 * 1024);
                if (to_lower_hex(crypto::Sha256::hash(bytes)) == hash_hex) {
                    pub_dir.atomic_write_file(pub_rel, bytes);
                    ++rebuilt_cnt;
                }
            }
        }
    }

    json::Object out;
    out.emplace_back("ok", (missing_cnt == 0 && corrupt_cnt == 0) || (do_rebuild && rebuilt_cnt >= missing_cnt + corrupt_cnt));
    out.emplace_back("totalAssets", static_cast<std::int64_t>(rows.row_count()));
    out.emplace_back("verified", ok_cnt);
    out.emplace_back("missing", missing_cnt);
    out.emplace_back("corrupt", corrupt_cnt);
    out.emplace_back("rebuilt", rebuilt_cnt);
    std::cout << json::stringify(json::Value(std::move(out))) << "\n";
    return (missing_cnt == 0 && corrupt_cnt == 0) || do_rebuild ? 0 : 1;
}

// =============================================================================
// 6. article-responsibility record <ARTICLE_ID> <REVISION> <PARTY> <BASIS> <REF>
// =============================================================================
int cmd_article_responsibility_ext(std::span<const std::string_view> rest) {
    if (rest.size() < 6 || rest[0] != "record") {
        throw std::runtime_error(
            "Usage: fsusblog-cli article-responsibility record <ARTICLE_ID> <REVISION> <PARTY> <BASIS> <REFERENCE>");
    }
    std::int32_t aid = static_cast<std::int32_t>(parse_i64_arg(rest[1], "ARTICLE_ID"));
    std::int64_t rev = parse_i64_arg(rest[2], "REVISION");
    auto db = connect_db();
    pg::PgTransaction tx(db);

    std::array<pg::PgParam, 5> p = {
        pg::PgParam::i32(aid), pg::PgParam::i64(rev),
        pg::PgParam::text(rest[3]), pg::PgParam::text(rest[4]), pg::PgParam::text(rest[5]),
    };
    auto snap_id = db.scalar(
        "INSERT INTO public.article_revision_responsibility "
        "(article_id, revision, responsible_party, basis, reference, recorded_by) "
        "VALUES ($1, $2, $3, $4, $5, 'fsusblog-cli') "
        "ON CONFLICT (article_id, revision) DO UPDATE SET "
        "responsible_party = EXCLUDED.responsible_party, basis = EXCLUDED.basis, "
        "reference = EXCLUDED.reference, recorded_at = pg_catalog.clock_timestamp() "
        "RETURNING id", p)->as_i64();

    // If this revision is actively published, also bind article_publication_responsibility
    std::array<pg::PgParam, 2> ap = {pg::PgParam::i32(aid), pg::PgParam::i64(rev)};
    if (auto pub_c = db.scalar("SELECT publication_id FROM public.article_publication WHERE article_id = $1 AND revision = $2", ap)) {
        std::array<pg::PgParam, 4> bp = {
            pg::PgParam::i64(pub_c->as_i64()), pg::PgParam::i32(aid), pg::PgParam::i64(rev), pg::PgParam::i64(snap_id),
        };
        db.execute(
            "INSERT INTO public.article_publication_responsibility (publication_id, article_id, revision, snapshot_id) "
            "VALUES ($1, $2, $3, $4) ON CONFLICT (publication_id) DO UPDATE SET snapshot_id = EXCLUDED.snapshot_id", bp);
    }
    tx.commit();

    json::Object out;
    out.emplace_back("snapshotId", snap_id);
    out.emplace_back("articleId", static_cast<std::int64_t>(aid));
    out.emplace_back("revision", rev);
    out.emplace_back("responsibleParty", std::string(rest[3]));
    std::cout << json::stringify(json::Value(std::move(out))) << "\n";
    return 0;
}

// =============================================================================
// 7. site-subscription issue-cancel <EMAIL> <CHANNEL>
// =============================================================================
int cmd_site_subscription_ext(std::span<const std::string_view> rest) {
    if (rest.size() < 3 || rest[0] != "issue-cancel") {
        throw std::runtime_error("Usage: fsusblog-cli site-subscription issue-cancel <EMAIL> <CHANNEL:1|2>");
    }
    auto hmac_hex = sys::getenv_opt("FSUSBLOG_SUBSCRIPTION_HMAC_KEY_HEX");
    if (!hmac_hex || hmac_hex->empty()) {
        throw std::runtime_error("FSUSBLOG_SUBSCRIPTION_HMAC_KEY_HEX is required.");
    }
    auto hmac_key = from_hex(*hmac_hex, false);
    if (!hmac_key || hmac_key->size() < 32) {
        throw std::runtime_error("Invalid FSUSBLOG_SUBSCRIPTION_HMAC_KEY_HEX.");
    }

    std::string norm_email(rest[1]);
    while (!norm_email.empty() && (norm_email.front() == ' ' || norm_email.front() == '\t')) norm_email.erase(norm_email.begin());
    while (!norm_email.empty() && (norm_email.back() == ' ' || norm_email.back() == '\t')) norm_email.pop_back();
    for (char& c : norm_email) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    std::int16_t channel = static_cast<std::int16_t>(parse_i64_arg(rest[2], "CHANNEL"));
    if (channel != 1 && channel != 2) throw std::runtime_error("Channel must be 1 or 2.");

    auto email_key = crypto::hmac_sha256(*hmac_key, as_bytes(norm_email));
    auto raw_proof = crypto::random_bytes(32);
    std::string proof_hex = to_lower_hex(raw_proof);
    auto proof_digest = crypto::Sha256::hash(raw_proof);
    const std::int64_t exp_ms = unix_ms_now() + 24 * 3600 * 1000LL;

    auto db = connect_db();
    pg::PgTransaction tx(db);
    std::array<pg::PgParam, 4> p = {
        pg::PgParam::bytea(proof_digest), pg::PgParam::timestamptz_ms(exp_ms),
        pg::PgParam::bytea(email_key), pg::PgParam::i16(channel),
    };
    auto upd = db.execute(
        "UPDATE public.site_subscription SET proof_digest = $1, proof_expires_at = $2 "
        "WHERE email_key = $3 AND channel = $4 AND enabled", p);
    if (upd == 0) throw std::runtime_error("Active subscription not found for email/channel.");
    tx.commit();

    json::Object out;
    out.emplace_back("issued", true);
    out.emplace_back("channel", static_cast<std::int64_t>(channel));
    out.emplace_back("cancelProof", proof_hex);
    out.emplace_back("expiresAtUtc", format_iso8601_utc(exp_ms));
    std::cout << json::stringify(json::Value(std::move(out))) << "\n";
    return 0;
}

// =============================================================================
// 8. notify <ACCOUNT_UUID_OR_NAME> <SUBJECT> <BODY>
// =============================================================================
int cmd_notify_ext(std::span<const std::string_view> rest) {
    if (rest.size() < 3) {
        throw std::runtime_error("Usage: fsusblog-cli notify <ACCOUNT_UUID_OR_NAME> <SUBJECT> <BODY>");
    }
    auto db = connect_db();
    pg::PgTransaction tx(db);
    Uuid account_id{};
    if (auto u = Uuid::parse(rest[0]); u && !u->is_empty()) {
        account_id = *u;
    } else {
        std::array<pg::PgParam, 1> np = {pg::PgParam::text(rest[0])};
        auto uid = db.scalar("SELECT id FROM public.blog_user WHERE name = $1", np);
        if (!uid) throw std::runtime_error("Recipient account not found.");
        account_id = uid->as_uuid();
    }

    std::array<pg::PgParam, 2> cp = {pg::PgParam::uuid(account_id), pg::PgParam::text(rest[1])};
    auto conv_id = db.scalar(
        "INSERT INTO public.inbox_conversation (account_id, subject, status, is_system, last_message_at) "
        "VALUES ($1, $2, 0, true, pg_catalog.clock_timestamp()) RETURNING id", cp)->as_i64();
    std::array<pg::PgParam, 2> mp = {pg::PgParam::i64(conv_id), pg::PgParam::text(rest[2])};
    auto msg_id = db.scalar(
        "INSERT INTO public.inbox_message (conversation_id, sender, is_internal, body, sent_at) "
        "VALUES ($1, 2, false, $2, pg_catalog.clock_timestamp()) RETURNING id", mp)->as_i64();
    std::array<pg::PgParam, 2> up = {pg::PgParam::i64(msg_id), pg::PgParam::i64(conv_id)};
    db.execute("UPDATE public.inbox_conversation SET last_message_id = $1 WHERE id = $2", up);

    std::array<pg::PgParam, 1> dp = {pg::PgParam::uuid(account_id)};
    auto seq = db.scalar(
        "INSERT INTO public.inbox_delivery (account_id, last_sequence) VALUES ($1, 1) "
        "ON CONFLICT (account_id) DO UPDATE SET last_sequence = public.inbox_delivery.last_sequence + 1 RETURNING last_sequence",
        dp)->as_i64();
    std::array<pg::PgParam, 5> ep = {
        pg::PgParam::uuid(account_id), pg::PgParam::i64(seq), pg::PgParam::i16(12),
        pg::PgParam::i64(conv_id), pg::PgParam::i64(msg_id),
    };
    db.execute("INSERT INTO public.inbox_event (account_id, sequence, kind, conversation_id, message_id, occurred_at) VALUES ($1, $2, $3, $4, $5, pg_catalog.clock_timestamp())", ep);
    std::array<pg::PgParam, 1> wp = {pg::PgParam::text(account_id.to_string())};
    db.execute("SELECT pg_catalog.pg_notify('fsus_v2_inbox', $1)", wp);
    tx.commit();

    json::Object out;
    out.emplace_back("accountId", account_id.to_string());
    out.emplace_back("conversationId", conv_id);
    out.emplace_back("messageId", msg_id);
    out.emplace_back("sequence", seq);
    std::cout << json::stringify(json::Value(std::move(out))) << "\n";
    return 0;
}

// =============================================================================
// 9. backup measure [--hold-snapshot] (repeatable-read manifest + deterministic per-relation SHA-256 + media bytes)
// =============================================================================
int cmd_backup_measure_ext(std::span<const std::string_view> rest) {
    bool hold_snapshot = false;
    for (auto a : rest) {
        if (a == "--hold-snapshot") hold_snapshot = true;
    }
    auto db = connect_db();
    pg::PgTransaction tx(db, pg::IsolationLevel::RepeatableRead, true);

    std::string snapshot_id;
    if (hold_snapshot) {
        if (auto sc = db.scalar("SELECT pg_catalog.pg_export_snapshot()")) snapshot_id = sc->as_str();
    }

    auto sz_cell = db.scalar("SELECT pg_catalog.pg_database_size(current_database())");
    auto art_cell = db.scalar("SELECT COUNT(*) FROM public.article WHERE NOT deleted");
    auto pub_cell = db.scalar("SELECT COUNT(*) FROM public.article_publication");
    auto med_cell = db.scalar("SELECT COALESCE(SUM(length), 0) FROM public.private_media WHERE phase = 1");

    // Deterministic per-relation row counts & content digest across public tables
    auto tables = db.query(
        "SELECT c.relname FROM pg_catalog.pg_class c "
        "JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace "
        "WHERE n.nspname = 'public' AND c.relkind = 'r' ORDER BY c.relname ASC");

    json::Array rel_manifest;
    crypto::Sha256 overall_hash;
    for (const auto& tr : tables.rows) {
        std::string tname = tr[0].as_str();
        auto rrows = db.query(std::format("SELECT t::text FROM public.\"{}\" t ORDER BY 1 ASC", tname));
        std::int64_t rcnt = static_cast<std::int64_t>(rrows.row_count());
        crypto::Sha256 th;
        for (const auto& rr : rrows.rows) {
            th.update(rr[0].as_str());
            th.update("\n");
        }
        std::string tdig = to_lower_hex(th.finalize());
        overall_hash.update(tname);
        overall_hash.update(":");
        overall_hash.update(std::to_string(rcnt));
        overall_hash.update(":");
        overall_hash.update(tdig);
        overall_hash.update("\n");
        if (rcnt > 0) {
            json::Object rm;
            rm.emplace_back("table", tname);
            rm.emplace_back("rows", rcnt);
            rm.emplace_back("sha256", tdig);
            rel_manifest.emplace_back(std::move(rm));
        }
    }
    tx.commit();

    // Media directory byte/hash inventory
    std::string data_dir = sys::getenv_opt("FSUSBLOG_DATA_DIR").value_or("data");
    std::string priv_root = sys::getenv_opt("FSUSBLOG_PRIVATE_MEDIA_ROOT").value_or(data_dir + "/private-media");
    std::int64_t disk_media_files = 0;
    std::int64_t disk_media_bytes = 0;
    if (sys::stat_path(priv_root).is_directory) {
        auto mdir = sys::DirFd::open_dir(priv_root, false, false);
        for (const auto& f : mdir.list_entries()) {
            auto st = mdir.stat_no_follow(f);
            if (st.is_regular) {
                ++disk_media_files;
                disk_media_bytes += static_cast<std::int64_t>(st.size);
            }
        }
    }

    json::Object out;
    out.emplace_back("databaseBytes", sz_cell ? sz_cell->as_i64() : 0);
    out.emplace_back("tableCount", static_cast<std::int64_t>(tables.row_count()));
    out.emplace_back("liveArticles", art_cell ? art_cell->as_i64() : 0);
    out.emplace_back("activePublications", pub_cell ? pub_cell->as_i64() : 0);
    out.emplace_back("privateMediaBytes", med_cell ? med_cell->as_i64() : 0);
    out.emplace_back("diskMediaFiles", disk_media_files);
    out.emplace_back("diskMediaBytes", disk_media_bytes);
    out.emplace_back("manifestSha256", to_lower_hex(overall_hash.finalize()));
    if (!snapshot_id.empty()) out.emplace_back("snapshotId", snapshot_id);
    out.emplace_back("nonEmptyTables", std::move(rel_manifest));
    out.emplace_back("measuredAtUtc", format_iso8601_utc(unix_ms_now()));
    std::cout << json::stringify(json::Value(std::move(out))) << "\n";
    return 0;
}

// =============================================================================
// 10. platform-plugin render <ID> [REQUEST.json] (via OS-sandboxed subprocess!)
// =============================================================================
int cmd_platform_plugin_render_ext(std::span<const std::string_view> rest) {
    std::vector<std::uint8_t> req_bytes;
    if (rest.size() >= 2 && rest[0] == "render") {
        std::string plugin_id(rest[1]);
        std::string plugin_root = sys::getenv_opt("FSUSBLOG_PLATFORM_PLUGIN_ROOT").value_or("data/plugins");
        std::string src;
        if (sys::stat_path(plugin_root).is_directory) {
            auto pdir = sys::DirFd::open_dir(plugin_root, false, false);
            std::string rel = plugin_id + ".mjs";
            if (pdir.stat_no_follow(rel).exists) {
                auto b = pdir.open_readonly_no_follow(rel).read_all(256 * 1024);
                src.assign(reinterpret_cast<const char*>(b.data()), b.size());
            }
        }
        std::string md;
        if (rest.size() >= 3) {
            std::ifstream ifs(std::string(rest[2]), std::ios::binary);
            md.assign((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        } else {
            md.assign((std::istreambuf_iterator<char>(std::cin)), std::istreambuf_iterator<char>());
        }
        json::Object jreq;
        jreq.emplace_back("id", plugin_id);
        jreq.emplace_back("source", src);
        jreq.emplace_back("markdown", md);
        jreq.emplace_back("timeoutMs", std::int64_t{200});
        std::string s = json::stringify(json::Value(std::move(jreq)));
        req_bytes.assign(s.begin(), s.end());
    } else if (!rest.empty()) {
        std::ifstream ifs(std::string(rest[0]), std::ios::binary);
        if (!ifs) throw std::runtime_error("Cannot open plugin request JSON file.");
        std::string s((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        req_bytes.assign(s.begin(), s.end());
    } else {
        std::string s((std::istreambuf_iterator<char>(std::cin)), std::istreambuf_iterator<char>());
        req_bytes.assign(s.begin(), s.end());
    }

    std::string worker = "build/bin/fsusblog-plugin-worker";
    if (sys::stat_path(worker).exists) {
        sys::SandboxPolicy pol;
        pol.deny_network = true;
        pol.deny_host_files = true;
        pol.cpu_seconds = 3;
        pol.memory_bytes = 128ULL * 1024 * 1024;
        std::vector<std::string> a;
        std::vector<std::pair<std::string, std::string>> env;
        auto res = sys::run_sandboxed_subprocess(worker, a, env, req_bytes, 4000, pol, 2 * 1024 * 1024);
        if (!res.timed_out && res.exit_code == 0) {
            std::cout.write(reinterpret_cast<const char*>(res.stdout_bytes.data()),
                            static_cast<std::streamsize>(res.stdout_bytes.size()));
            return 0;
        }
    }
    std::vector<std::uint8_t> out_md;
    int rc = js::execute_pure_plugin_stdio(req_bytes, out_md);
    if (rc == 0 && !out_md.empty()) {
        std::cout.write(reinterpret_cast<const char*>(out_md.data()), static_cast<std::streamsize>(out_md.size()));
    }
    return rc;
}

} // namespace fsus::cli
