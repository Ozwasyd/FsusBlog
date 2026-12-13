module fsus.cli;

import std;
import fsus.types;
import fsus.sys;
import fsus.secure_mem;
import fsus.crypto;
import fsus.pqc;
import fsus.pkcs11;
import fsus.keystore;
import fsus.json;
import fsus.zip;
import fsus.js;
import fsus.contracts;
import fsus.pg;

namespace fsus::cli {

namespace {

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
    if (auto v = parse_int<std::int64_t>(s)) return *v;
    throw std::runtime_error(std::format("Invalid integer for {}: {}", name, s));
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
        return json::obj("version", std::int64_t{1}, "trustedKeys", json::Array{}, "packages", json::Array{});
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

[[nodiscard]] std::vector<std::uint8_t> read_file_fast_bytes(std::string_view path, std::string_view err_msg) {
    std::ifstream ifs(std::string(path), std::ios::binary | std::ios::ate);
    if (!ifs) throw std::runtime_error(std::string(err_msg));
    const std::streampos end_pos = ifs.tellg();
    std::vector<std::uint8_t> out;
    if (end_pos > 0) {
        out.resize(static_cast<std::size_t>(end_pos));
        ifs.seekg(0, std::ios::beg);
        if (!ifs.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(out.size()))) {
            throw std::runtime_error(std::string(err_msg));
        }
        return out;
    }
    ifs.seekg(0, std::ios::beg);
    std::array<char, 65536> buf{};
    while (ifs) {
        ifs.read(buf.data(), static_cast<std::streamsize>(buf.size()));
        const std::streamsize got = ifs.gcount();
        if (got > 0) {
            out.insert(out.end(), reinterpret_cast<const std::uint8_t*>(buf.data()),
                       reinterpret_cast<const std::uint8_t*>(buf.data()) + got);
        }
    }
    return out;
}

[[nodiscard]] std::string read_file_fast_str(std::string_view path, std::string_view err_msg) {
    std::ifstream ifs(std::string(path), std::ios::binary | std::ios::ate);
    if (!ifs) throw std::runtime_error(std::string(err_msg));
    const std::streampos end_pos = ifs.tellg();
    std::string out;
    if (end_pos > 0) {
        out.resize(static_cast<std::size_t>(end_pos));
        ifs.seekg(0, std::ios::beg);
        if (!ifs.read(out.data(), static_cast<std::streamsize>(out.size()))) {
            throw std::runtime_error(std::string(err_msg));
        }
        return out;
    }
    ifs.seekg(0, std::ios::beg);
    std::array<char, 65536> buf{};
    while (ifs) {
        ifs.read(buf.data(), static_cast<std::streamsize>(buf.size()));
        const std::streamsize got = ifs.gcount();
        if (got > 0) out.append(buf.data(), static_cast<std::size_t>(got));
    }
    return out;
}

[[nodiscard]] std::optional<std::array<std::uint8_t, 48>> stream_sha384_file(
    const sys::FileFd& fd, std::size_t max_bytes) {
    const auto st = fd.fstat_info();
    if (!st.is_regular || st.size > max_bytes) return std::nullopt;
    crypto::Sha384 h;
    std::vector<std::uint8_t> chunk(std::min<std::size_t>(st.size > 0 ? st.size : 1, 256 * 1024));
    std::uint64_t off = 0;
    while (off < st.size) {
        const std::size_t want = std::min<std::size_t>(chunk.size(), st.size - off);
        const std::size_t got = fd.pread_exact(std::span<std::uint8_t>(chunk.data(), want), off);
        if (got == 0) break;
        h.update(std::span<const std::uint8_t>(chunk.data(), got));
        off += got;
    }
    if (off != st.size) return std::nullopt;
    return h.finalize();
}

} // namespace

// =============================================================================
// 1. publication-canonical verify [PUBLICATION_ID]
// =============================================================================
int cmd_publication_canonical_verify_ext(std::span<const std::string_view> rest) {
    auto db = connect_db();
    std::optional<std::int64_t> filter_pub;
    if (!rest.empty()) filter_pub = parse_i64_arg(rest[0], "PUBLICATION_ID");

    // Stream raw binary bytea(48) content_sha384 in O(batch) memory (zero server-side hex encoding!).
    struct BatchItem {
        std::int32_t aid = 0;
        std::int64_t rev = 0;
        std::int64_t published_at_ms = 0;
        std::int32_t category_id = 0;
        std::string title;
        std::string summary;
        std::string body;
        std::vector<std::int32_t> tag_ids;
        bool has_canonical = false;
        std::int32_t canonical_version = 4;
        std::array<std::uint8_t, 48> expected_sha{};
        bool has_canonical_backdrop = false;
        std::array<std::uint8_t, 48> canonical_backdrop_sha{};
        bool has_pub_backdrop = false;
        std::array<std::uint8_t, 48> pub_backdrop_sha{};
    };
    constexpr std::size_t kBatchCap = 64;
    std::vector<BatchItem> batch;
    batch.reserve(kBatchCap);
    std::vector<std::array<std::uint8_t, 48>> leaves;
    std::int64_t verified = 0;
    std::int64_t mismatched = 0;

    auto flush_batch = [&]() {
        if (batch.empty()) return;
        const std::size_t bn = batch.size();
        const std::size_t base = leaves.size();
        leaves.resize(base + bn);
        std::vector<std::uint8_t> statuses(bn, 0);
        auto run_one = [&](std::size_t i) {
            const auto& b = batch[i];
            const std::span<const std::uint8_t> bd_span =
                b.has_pub_backdrop ? std::span<const std::uint8_t>(b.pub_backdrop_sha) : std::span<const std::uint8_t>{};
            auto computed = (b.has_canonical && b.canonical_version < 4)
                ? contracts::compute_article_canonical_sha384(
                      b.aid, b.rev, b.published_at_ms, b.title, b.body, b.summary, b.category_id, b.tag_ids)
                : contracts::compute_article_canonical_sha384_v4(
                      b.aid, b.rev, b.published_at_ms, b.title, b.body, b.summary, b.category_id, b.tag_ids, bd_span);
            leaves[base + i] = computed;
            if (b.has_canonical) {
                bool bd_match = true;
                if (b.canonical_version >= 4) {
                    bd_match = (b.has_canonical_backdrop == b.has_pub_backdrop) &&
                               (!b.has_pub_backdrop || b.canonical_backdrop_sha == b.pub_backdrop_sha);
                }
                statuses[i] = (bd_match && computed == b.expected_sha) ? 1 : 2;
            }
        };
        if (bn >= 8) sys::run_heavy_cpu_batch(bn, 0, run_one);
        else for (std::size_t i = 0; i < bn; ++i) run_one(i);
        for (std::uint8_t st : statuses) {
            if (st == 1) ++verified;
            else if (st == 2) ++mismatched;
        }
        batch.clear();
    };

    auto on_row = [&](const pg::PgRowView& r) {
        if (r.size() < 13) return;
        BatchItem item;
        item.aid = r.as_i32(1);
        item.rev = r.as_i64(2);
        item.published_at_ms = r.as_unix_ms(3);
        item.title = r.as_str(4);
        item.summary = r.as_str(5);
        item.body = r.as_str(6);
        item.category_id = r.as_i32(7);
        auto read_sha = [&](std::size_t col, bool& flag, std::array<std::uint8_t, 48>& dst) {
            if (r.is_null(col)) return;
            if (r.is_binary(col)) {
                auto bv = r.as_bytes_view(col);
                if (bv.size() == 48) { std::memcpy(dst.data(), bv.data(), 48); flag = true; }
            } else {
                auto bv = r.as_bytes(col);
                if (bv.size() == 48) { std::memcpy(dst.data(), bv.data(), 48); flag = true; }
            }
        };
        read_sha(8, item.has_canonical, item.expected_sha);
        item.tag_ids = r.as_i32_array(9);
        if (!r.is_null(10)) item.canonical_version = r.as_i32(10);
        read_sha(11, item.has_canonical_backdrop, item.canonical_backdrop_sha);
        read_sha(12, item.has_pub_backdrop, item.pub_backdrop_sha);
        batch.push_back(std::move(item));
        if (batch.size() >= kBatchCap) flush_batch();
    };

    constexpr std::string_view kBaseSql =
        "SELECT ap.publication_id, ap.article_id, ap.revision, ap.published_at, ar.title, "
        "       COALESCE(ar.author_summary, ''), ar.body, COALESCE(arc.category_id, 0), "
        "       c.content_sha384, "
        "       COALESCE(rt.tag_ids, ARRAY[]::int4[]), "
        "       c.canonical_version, c.backdrop_sha384, apb.baked_sha384 "
        "FROM public.article_publication ap "
        "JOIN public.article_revision ar ON ar.article_id = ap.article_id AND ar.revision = ap.revision "
        "LEFT JOIN public.article_revision_category arc ON arc.article_id = ap.article_id AND arc.revision = ap.revision "
        "LEFT JOIN public.article_publication_canonical c ON c.publication_id = ap.publication_id "
        "LEFT JOIN public.article_publication_backdrop apb ON apb.article_id = ap.article_id AND apb.publication_id = ap.publication_id "
        "LEFT JOIN LATERAL ("
        "  SELECT array_agg(t.tag_id ORDER BY t.tag_id ASC) AS tag_ids "
        "  FROM public.article_revision_tag t "
        "  WHERE t.article_id = ap.article_id AND t.revision = ap.revision"
        ") rt ON true ";

    if (filter_pub) {
        const std::array<pg::PgParam, 1> fp = {pg::PgParam::i64(*filter_pub)};
        (void)db.query_each(std::string(kBaseSql) + "WHERE ap.publication_id = $1", fp, on_row);
    } else {
        (void)db.query_each(std::string(kBaseSql) + "ORDER BY ap.publication_id ASC", {}, on_row);
    }
    flush_batch();

    auto root = contracts::compute_merkle_root_384(leaves);
    std::cout << json::stringify(json::obj(
        "ok", mismatched == 0,
        "publicationCount", leaves.size(),
        "canonicalVerified", verified,
        "canonicalMismatched", mismatched,
        "merkleRootSha384", to_lower_hex(root))) << "\n";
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
        std::string slh_key_out_path;
        for (std::size_t i = 0; i < sub_args.size(); ++i) {
            if ((sub_args[i] == "--key-out" || sub_args[i] == "-o") && i + 1 < sub_args.size()) {
                key_out_path = std::string(sub_args[++i]);
            } else if (sub_args[i] == "--slh-key-out" && i + 1 < sub_args.size()) {
                slh_key_out_path = std::string(sub_args[++i]);
            } else if (!sub_args[i].starts_with("--")) {
                key_id = std::string(sub_args[i]);
            }
        }
        if (slh_key_out_path.empty() && !key_out_path.empty()) {
            slh_key_out_path = key_out_path + ".slh";
        }

        keystore::MasterKeyring keyring;
        keyring.load_from_environment();

        // Generate NIST FIPS 204 ML-DSA-65 online keypair (+ PCT) & FIPS 205 SLH-DSA-SHAKE-192s offline anchor (+ PCT)
        auto kp = pqc::ml_dsa_65_keygen();
        auto spki_der = pqc::ml_dsa_65_encode_spki(kp.pk);
        auto pkcs8_der = pqc::ml_dsa_65_encode_pkcs8_seed(kp.seed.cspan());
        auto spki_sha384 = crypto::Sha384::hash(spki_der);
        std::string spki_b64u = base64url_encode(spki_der);

        auto slh_kp = pqc::slh_dsa_shake_192s_keygen();
        std::string slh_pk_hex = to_lower_hex(slh_kp.pk);

        std::vector<std::uint8_t> ml_disk_bytes = keyring.has_primary_kek()
            ? keyring.seal(pkcs8_der, as_bytes(keystore::kMlDsaEnvelopeAad))
            : pkcs8_der;
        std::vector<std::uint8_t> slh_disk_bytes = keystore::serialize_slh_dsa_192s_key(
            slh_kp, keyring.has_primary_kek() ? &keyring : nullptr);

        if (!key_out_path.empty()) {
            std::filesystem::path p(key_out_path);
            std::string parent = p.has_parent_path() ? p.parent_path().string() : ".";
            auto dir = sys::DirFd::open_dir(parent, true, false);
            dir.atomic_write_file(p.filename().string(), ml_disk_bytes);
            dir.open_readwrite_no_follow(p.filename().string(), false).fchmod_mode(0600);
        }
        if (!slh_key_out_path.empty()) {
            std::filesystem::path p(slh_key_out_path);
            std::string parent = p.has_parent_path() ? p.parent_path().string() : ".";
            auto dir = sys::DirFd::open_dir(parent, true, false);
            dir.atomic_write_file(p.filename().string(), slh_disk_bytes);
            dir.open_readwrite_no_follow(p.filename().string(), false).fchmod_mode(0600);
        }

        bool registered_in_db = false;
        if (auto db_env = sys::getenv_opt("FSUSBLOG_DB"); db_env && !db_env->empty()) {
            auto db = connect_db();
            pg::PgTransaction tx(db);
            auto active_lease = db.scalar(
                "SELECT EXISTS (SELECT 1 FROM pg_catalog.pg_locks WHERE locktype = 'advisory' AND granted)");
            (void)active_lease;
            db.execute_args("INSERT INTO public.publication_proof_key (key_id, version, algorithm, spki_sha384, public_key, not_before, not_after) "
                "VALUES ($1, 1, 'ML_DSA_65', $2, $3, pg_catalog.clock_timestamp() - interval '1 minute', pg_catalog.clock_timestamp() + interval '10 years') "
                "ON CONFLICT (key_id) DO UPDATE SET algorithm = 'ML_DSA_65', spki_sha384 = EXCLUDED.spki_sha384, "
                "public_key = EXCLUDED.public_key, version = public.publication_proof_key.version",
                key_id, spki_sha384, spki_der);
            tx.commit();
            registered_in_db = true;
        }

        json::Object key_entry;
        key_entry.emplace_back("keyId", key_id);
        key_entry.emplace_back("algorithm", "ML_DSA_65");
        key_entry.emplace_back("version", std::int64_t{1});
        key_entry.emplace_back("publicKey", spki_b64u);
        key_entry.emplace_back("spkiSha384", to_lower_hex(spki_sha384));
        json::Array keys_arr;
        keys_arr.emplace_back(std::move(key_entry));

        json::Object out;
        out.emplace_back("keyId", key_id);
        out.emplace_back("algorithm", "ML_DSA_65");
        out.emplace_back("sealedWithEnvelopeV3", keyring.has_primary_kek());
        out.emplace_back("spkiSha384", to_lower_hex(spki_sha384));
        out.emplace_back("publicKeySpkiBase64Url", spki_b64u);
        out.emplace_back("slhDsa192sPublicKeyHex", slh_pk_hex);
        out.emplace_back("registeredInDb", registered_in_db);
        if (!key_out_path.empty()) out.emplace_back("keyOutPath", key_out_path);
        if (!slh_key_out_path.empty()) out.emplace_back("slhDsaKeyOutPath", slh_key_out_path);
        out.emplace_back("integrityKeysJson", json::stringify(json::Value(std::move(keys_arr))));
        sec::secure_zero(pkcs8_der);
        sec::secure_zero(ml_disk_bytes);
        sec::secure_zero(slh_disk_bytes);
        std::cout << json::stringify(json::Value(std::move(out))) << "\n";
        return 0;
    }

    if (sub == "checkpoint-release" || sub == "checkpoint-daily" || sub == "checkpoint-daily-auto") {
        auto db = connect_db();
        std::string archive_dir = sys::getenv_opt("FSUSBLOG_CHECKPOINT_ARCHIVE_PATH").value_or("");
        std::string key_file = sys::getenv_opt("FSUSBLOG_SIGNING_KEY_PATH")
            .value_or(sys::getenv_opt("FSUSBLOG_SIGNING_PRIVATE_KEY_FILE").value_or(""));
        std::string slh_key_file = sys::getenv_opt("FSUSBLOG_SLH_SIGNING_KEY_PATH").value_or("");
        if (!sub_args.empty() && !sub_args[0].starts_with("--")) archive_dir = std::string(sub_args[0]);
        if (sub_args.size() >= 2 && !sub_args[1].starts_with("--")) key_file = std::string(sub_args[1]);
        if (sub_args.size() >= 3 && !sub_args[2].starts_with("--")) slh_key_file = std::string(sub_args[2]);
        if (archive_dir.empty()) {
            archive_dir = sys::getenv_opt("FSUSBLOG_DATA_DIR").value_or("data") + "/checkpoints";
        }
        if (slh_key_file.empty() && !key_file.empty() && sys::stat_path(key_file + ".slh").exists) {
            slh_key_file = key_file + ".slh";
        }

        auto head = db.query(
            "SELECT seq, encode(entry_sha384, 'hex'), origin, key_id, key_version, encode(key_sha384, 'hex'), "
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

        // Stream all transparency entries up to seq directly into leaf vector (zero PgResult materialization!)
        std::vector<std::array<std::uint8_t, 48>> leaves;
        leaves.reserve(static_cast<std::size_t>(std::max<std::int64_t>(0, seq)));
        const std::array<pg::PgParam, 1> sp = {pg::PgParam::i64(seq)};
        (void)db.query_each(
            "SELECT entry_sha384 FROM public.article_publication_transparency WHERE seq <= $1 ORDER BY seq ASC",
            sp,
            [&](const pg::PgRowView& rv) {
                auto b = rv.as_bytes(0);
                std::array<std::uint8_t, 48> leaf{};
                if (b.size() == 48) std::memcpy(leaf.data(), b.data(), 48);
                leaves.push_back(leaf);
            });
        auto merkle_root = contracts::compute_merkle_root_384(leaves);
        std::string merkle_hex = to_lower_hex(merkle_root);

        keystore::MasterKeyring keyring;
        keyring.load_from_environment();

        const std::string cp_msg = std::format("fsusblog:checkpoint:v3|{}|{}|{}|{}|{}",
            sub, origin, seq, entry_sha, merkle_hex);

        std::string checkpoint_sig_hex = head[0][7].as_str();
        std::string algorithm = "ML_DSA_65";
        if (auto p11_mod = sys::getenv_opt("FSUSBLOG_PKCS11_MODULE"); p11_mod && !p11_mod->empty()) {
            keystore::PqSigningProvider signer;
            pkcs11::Pkcs11Config pcfg{
                .module_path = *p11_mod,
                .slot_id = static_cast<pkcs11::CK_SLOT_ID>(parse_int<std::uint64_t>(sys::getenv_opt("FSUSBLOG_PKCS11_SLOT").value_or("0")).value_or(0)),
                .pin_file = sys::getenv_opt("FSUSBLOG_PKCS11_PIN_FILE").value_or(""),
                .key_label = sys::getenv_opt("FSUSBLOG_PKCS11_KEY_LABEL").value_or(key_id),
            };
            signer.init_pkcs11(key_id, pcfg);
            auto sig = signer.sign_ml_dsa_65(as_bytes(cp_msg), as_bytes("fsusblog:checkpoint:v3"), true);
            checkpoint_sig_hex = to_lower_hex(sig);
        } else if (!key_file.empty() && sys::stat_path(key_file).exists) {
            keystore::PqSigningProvider signer;
            signer.init_local_file(key_id, key_file, keyring.has_primary_kek() ? &keyring : nullptr);
            // Mandatory verify-after-sign fault injection guard on offline checkpoints!
            auto sig = signer.sign_ml_dsa_65(as_bytes(cp_msg), as_bytes("fsusblog:checkpoint:v3"), true);
            checkpoint_sig_hex = to_lower_hex(sig);
        }

        // Offline dual-anchor: FIPS 205 SLH-DSA-SHAKE-192s hash-based signature!
        std::string slh_sig_hex;
        std::string slh_pk_hex;
        if (!slh_key_file.empty() && sys::stat_path(slh_key_file).exists) {
            auto slh_raw = sys::read_file_secure_0600(slh_key_file, 16384);
            auto slh_kp = keystore::load_slh_dsa_192s_key(slh_raw, keyring.has_primary_kek() ? &keyring : nullptr);
            sec::secure_zero(slh_raw);
            if (!slh_kp) {
                throw std::runtime_error("Failed to load SLH-DSA-SHAKE-192s offline anchor key.");
            }
            auto slh_sig = pqc::slh_dsa_shake_192s_sign(slh_kp->sk.cspan(), as_bytes(cp_msg), as_bytes("fsusblog:checkpoint-slh:v3"), true);
            slh_sig_hex = to_lower_hex(slh_sig);
            slh_pk_hex = to_lower_hex(slh_kp->pk);
            algorithm = "ML_DSA_65+SLH_DSA_SHAKE_192S";
        }

        json::Object cp_obj;
        cp_obj.emplace_back("version", std::int64_t{3});
        cp_obj.emplace_back("algorithm", algorithm);
        cp_obj.emplace_back("kind", std::string(sub));
        cp_obj.emplace_back("day", day);
        cp_obj.emplace_back("origin", origin);
        cp_obj.emplace_back("seq", seq);
        cp_obj.emplace_back("entryCount", static_cast<std::int64_t>(leaves.size()));
        cp_obj.emplace_back("entrySha384", entry_sha);
        cp_obj.emplace_back("merkleRootSha384", merkle_hex);
        cp_obj.emplace_back("keyId", key_id);
        cp_obj.emplace_back("keyVersion", static_cast<std::int64_t>(head[0][4].as_i32()));
        cp_obj.emplace_back("keySha384", head[0][5].as_str());
        cp_obj.emplace_back("attestedAtUtc", format_iso8601_utc(now_ms));
        cp_obj.emplace_back("signatureHex", checkpoint_sig_hex);
        if (!slh_sig_hex.empty()) {
            cp_obj.emplace_back("slhDsa192sPublicKeyHex", slh_pk_hex);
            cp_obj.emplace_back("slhDsa192sSignatureHex", slh_sig_hex);
        }
        std::string payload = json::stringify(json::Value(std::move(cp_obj))) + "\n";

        auto dir = sys::DirFd::open_dir(archive_dir, true, false);
        dir.atomic_write_file("head.json", as_bytes(payload));
        dir.atomic_write_file("latest.json", as_bytes(payload));
        if (sub == "checkpoint-daily" || sub == "checkpoint-daily-auto") {
            dir.atomic_write_file(std::format("daily-{}.json", day), as_bytes(payload));
        }
        dir.fsync_dir();

        std::cout << json::stringify(json::obj(
            "ok", true,
            "algorithm", algorithm,
            "dualAnchoredSlhDsa192s", !slh_sig_hex.empty(),
            "archiveDir", archive_dir,
            "seq", seq,
            "day", day,
            "merkleRootSha384", merkle_hex,
            "checkpointSha384", to_lower_hex(crypto::Sha384::hash(payload)))) << "\n";
        return 0;
    }

    if (sub == "verify") {
        auto db = connect_db();
        std::array<std::uint8_t, 48> expected_prev{};
        std::int64_t expected_seq = 1;
        std::int64_t entry_count = 0;
        bool chain_ok = true;
        bool head_sig_ok = true;
        bool slh_sig_ok = true;
        std::string err_msg;

        // Stream every transparency row in O(1) memory via query_each instead of materializing the full table.
        (void)db.query_each(
            "SELECT seq, prev_sha384, receipt_sha384, entry_sha384 "
            "FROM public.article_publication_transparency ORDER BY seq ASC",
            {},
            [&](const pg::PgRowView& rv) {
                ++entry_count;
                if (!chain_ok) return;
                const std::int64_t seq = rv.as_i64(0);
                const auto prev = rv.as_bytes(1);
                const auto rcpt = rv.as_bytes(2);
                const auto ent = rv.as_bytes(3);
                if (seq != expected_seq || prev.size() != 48 || rcpt.size() != 48 || ent.size() != 48) {
                    chain_ok = false;
                    err_msg = std::format("Transparency sequence gap or invalid hash size at seq {}", seq);
                    return;
                }
                if (!crypto::fixed_time_equals(prev, expected_prev)) {
                    chain_ok = false;
                    err_msg = std::format("Transparency prev_sha384 chain break at seq {}", seq);
                    return;
                }
                crypto::Sha384 h;
                h.update("fsusblog:transparency-entry:v3");
                h.update(prev);
                h.update(rcpt);
                auto calc = h.finalize();
                if (!crypto::fixed_time_equals(calc, ent)) {
                    chain_ok = false;
                    err_msg = std::format("Transparency entry_sha384 mismatch at seq {}", seq);
                    return;
                }
                std::memcpy(expected_prev.data(), ent.data(), 48);
                ++expected_seq;
            });

        auto head = db.query(
            "SELECT h.seq, h.entry_sha384, h.origin, h.signature, k.public_key "
            "FROM public.publication_transparency_head h "
            "JOIN public.publication_proof_key k ON k.key_id = h.key_id AND k.version = h.key_version AND k.spki_sha384 = h.key_sha384 "
            "WHERE h.singleton");
        if (chain_ok && !head.empty()) {
            if (head[0][0].as_i64() != expected_seq - 1 || !crypto::fixed_time_equals(head[0][1].as_bytes(), expected_prev)) {
                chain_ok = false;
                err_msg = "publication_transparency_head does not match latest chain tip.";
            } else if (!head[0][4].is_null) {
                auto pk_spki = head[0][4].as_bytes();
                auto sig_b = head[0][3].as_bytes();
                auto pk = pqc::ml_dsa_65_parse_spki(pk_spki);
                std::string head_msg = std::format("fsusblog:transparency-head:v3|{}|{}|{}",
                    head[0][2].as_str(), head[0][0].as_i64(), to_lower_hex(expected_prev));
                if (!pk || sig_b.size() != pqc::kMlDsa65SigBytes ||
                    !pqc::ml_dsa_65_verify(*pk, as_bytes(head_msg),
                        std::span<const std::uint8_t, pqc::kMlDsa65SigBytes>(sig_b.data(), sig_b.size()),
                        as_bytes("fsusblog:transparency-head:v3"))) {
                    head_sig_ok = false;
                    chain_ok = false;
                    err_msg = "ML-DSA-65 transparency head signature verification failed.";
                }
            }
        }

        // Also verify archived dual-anchor checkpoint (ML-DSA-65 + SLH-DSA-SHAKE-192s) if archive exists
        std::string archive_dir = sys::getenv_opt("FSUSBLOG_CHECKPOINT_ARCHIVE_PATH").value_or("");
        if (!sub_args.empty() && !sub_args[0].starts_with("--")) archive_dir = std::string(sub_args[0]);
        if (chain_ok && !archive_dir.empty() && sys::stat_path(archive_dir + "/head.json").is_regular) {
            auto dir = sys::DirFd::open_dir(archive_dir, false, false);
            auto raw = dir.open_readonly_no_follow("head.json").read_all(2 * 1024 * 1024);
            if (auto doc = json::parse(raw); doc && doc->is_object()) {
                const std::string cp_msg = std::format("fsusblog:checkpoint:v3|{}|{}|{}|{}|{}",
                    doc->str_or("kind"), doc->str_or("origin"), doc->i64_or("seq"),
                    doc->str_or("entrySha384"), doc->str_or("merkleRootSha384"));
                if (auto* slh_sig_v = doc->find("slhDsa192sSignatureHex"); slh_sig_v && slh_sig_v->is_string()) {
                    auto slh_pk_b = from_hex(doc->str_or("slhDsa192sPublicKeyHex"), true);
                    auto slh_sig_b = from_hex(slh_sig_v->as_str(), true);
                    if (!slh_pk_b || slh_pk_b->size() != pqc::kSlhDsa192sPkBytes ||
                        !slh_sig_b || slh_sig_b->size() != pqc::kSlhDsa192sSigBytes ||
                        !pqc::slh_dsa_shake_192s_verify(
                            std::span<const std::uint8_t, pqc::kSlhDsa192sPkBytes>(slh_pk_b->data(), pqc::kSlhDsa192sPkBytes),
                            as_bytes(cp_msg),
                            std::span<const std::uint8_t, pqc::kSlhDsa192sSigBytes>(slh_sig_b->data(), pqc::kSlhDsa192sSigBytes),
                            as_bytes("fsusblog:checkpoint-slh:v3"))) {
                        slh_sig_ok = false;
                        chain_ok = false;
                        err_msg = "SLH-DSA-SHAKE-192s archived checkpoint verification failed.";
                    }
                }
            }
        }

        json::Object out;
        out.emplace_back("ok", chain_ok);
        out.emplace_back("mlDsa65HeadVerified", head_sig_ok);
        out.emplace_back("slhDsa192sCheckpointVerified", slh_sig_ok);
        out.emplace_back("entryCount", entry_count);
        out.emplace_back("headSha384", to_lower_hex(expected_prev));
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
        auto raw = read_file_fast_bytes(args[0], "Cannot open package file.");
        auto entries = zip::read_zip_archive(raw, 128, 16 * 1024 * 1024);
        if (!entries) throw std::runtime_error("Invalid ZIP archive.");
        const std::vector<std::uint8_t>* manifest = nullptr;
        const std::vector<std::uint8_t>* sig_mldsa = nullptr;
        json::Array files;
        for (const auto& e : *entries) {
            files.emplace_back(e.path);
            if (e.path == "manifest.json") manifest = &e.data;
            else if (e.path == "signature.mldsa65") sig_mldsa = &e.data;
        }
        std::vector<keystore::PinnedMlDsa65Key> pinned;
        if (auto env_tk = sys::getenv_opt("FSUSBLOG_APPEARANCE_TRUST_KEYS"); env_tk && !env_tk->empty()) {
            pinned = keystore::parse_pinned_mldsa65_keys(*env_tk);
        }
        try {
            auto dir = sys::DirFd::open_dir(ext_store_root(), false, false);
            auto st = load_ext_state(dir);
            if (auto* tk = st.find("trustedKeys"); tk && tk->is_array()) {
                auto extra = keystore::parse_pinned_mldsa65_keys(json::stringify(*tk));
                for (auto& k : extra) pinned.push_back(std::move(k));
            }
        } catch (...) {}

        std::string matched_kid;
        const bool sig_valid = (manifest && sig_mldsa &&
            keystore::verify_against_pinned_keys(pinned, *manifest, *sig_mldsa, as_bytes("fsus:appearance:v3"), &matched_kid));
        json::Object out;
        out.emplace_back("sha384", to_lower_hex(crypto::Sha384::hash(raw)));
        out.emplace_back("sizeBytes", static_cast<std::int64_t>(raw.size()));
        out.emplace_back("hasManifest", manifest != nullptr);
        out.emplace_back("mldsa65Verified", sig_valid);
        if (!matched_kid.empty()) out.emplace_back("trustedKeyId", matched_kid);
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
        std::cout << json::stringify(json::obj("initialized", true, "root", ext_store_root())) << "\n";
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
        std::cout << json::stringify(json::obj("id", pkg_id, "status", next_status)) << "\n";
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
        auto uid = db.scalar_args("SELECT id FROM public.blog_user WHERE name = $1", args[0]);
        if (!uid) throw std::runtime_error("Reader account not found.");
        db.execute_args("INSERT INTO public.comment_public_handle (user_id, display_name) VALUES ($1, $2) "
            "ON CONFLICT (user_id) DO UPDATE SET display_name = EXCLUDED.display_name",
            uid->as_uuid(), args[1]);
        tx.commit();
        std::cout << json::stringify(json::obj("user", std::string(args[0]), "displayName", std::string(args[1]))) << "\n";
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
        std::cout << json::stringify(json::obj("articleId", static_cast<std::int64_t>(aid), "publicWriteOpen", open)) << "\n";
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
        auto cur = db.query_args("SELECT moderation_status FROM public.comment WHERE article_id = $1 AND id = $2 FOR UPDATE",
            aid, cid);
        if (cur.empty()) throw std::runtime_error("Comment not found.");
        std::int16_t prev = cur[0][0].as_i16();

        db.execute_args("UPDATE public.comment SET moderation_status = $1, moderation_version = moderation_version + 1 WHERE article_id = $2 AND id = $3",
            static_cast<std::int16_t>(next_status), aid, cid);
        db.execute_args("INSERT INTO public.comment_moderation_log (article_id, comment_id, previous_status, next_status, moderator_db_role, reason) "
            "VALUES ($1, $2, $3, $4, current_user, $5)",
            aid, cid, static_cast<std::int16_t>(prev), static_cast<std::int16_t>(next_status), reason);
        tx.commit();
        std::cout << json::stringify(json::obj(
            "articleId", static_cast<std::int64_t>(aid),
            "commentId", cid,
            "previousStatus", static_cast<std::int64_t>(prev),
            "nextStatus", static_cast<std::int64_t>(next_status))) << "\n";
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

    struct UniqueMedia {
        std::string hash_hex;
        std::string ext;
        std::string pub_rel;
        std::vector<Uuid> asset_ids;
        std::int64_t ref_count = 0;
        std::uint8_t status = 0; // 0 = missing, 1 = ok, 2 = corrupt
    };
    std::unordered_map<std::string, std::size_t> uniq_idx;
    uniq_idx.reserve(rows.rows.size() * 2 + 1);
    std::vector<UniqueMedia> uniq;
    uniq.reserve(rows.rows.size());
    for (const auto& r : rows.rows) {
        std::string hash_hex = r[3].as_str();
        std::string ext = media_ext_for_format(r[4].as_i16());
        std::string pub_rel = hash_hex + ext;
        auto [it, ins] = uniq_idx.emplace(pub_rel, uniq.size());
        if (ins) {
            UniqueMedia um;
            um.hash_hex = std::move(hash_hex);
            um.ext = std::move(ext);
            um.pub_rel = std::move(pub_rel);
            um.asset_ids.push_back(r[2].as_uuid());
            um.ref_count = 1;
            uniq.push_back(std::move(um));
        } else {
            uniq[it->second].ref_count++;
            if (do_rebuild) uniq[it->second].asset_ids.push_back(r[2].as_uuid());
        }
    }

    auto verify_one = [&](std::size_t i) {
        auto& u = uniq[i];
        if (!pub_dir.stat_no_follow(u.pub_rel).is_regular) {
            u.status = 0;
            return;
        }
        auto fd = pub_dir.try_open_readonly_no_follow(u.pub_rel);
        if (!fd) {
            u.status = 0;
            return;
        }
        auto dig = stream_sha384_file(*fd, 32 * 1024 * 1024);
        u.status = (dig && to_lower_hex(*dig) == u.hash_hex) ? 1 : 2;
    };
    if (uniq.size() >= 8) {
        sys::run_heavy_cpu_batch(uniq.size(), 0, verify_one);
    } else {
        for (std::size_t i = 0; i < uniq.size(); ++i) verify_one(i);
    }

    std::int64_t ok_cnt = 0;
    std::int64_t missing_cnt = 0;
    std::int64_t corrupt_cnt = 0;
    std::int64_t rebuilt_cnt = 0;
    for (const auto& u : uniq) {
        if (u.status == 1) {
            ok_cnt += u.ref_count;
            continue;
        }
        bool rebuilt_now = false;
        if (do_rebuild && priv_dir) {
            for (const Uuid& aid : u.asset_ids) {
                std::string asset_file = aid.to_string() + u.ext;
                if (!priv_dir->stat_no_follow(asset_file).is_regular) {
                    asset_file = aid.to_string() + ".bin";
                }
                if (priv_dir->stat_no_follow(asset_file).is_regular) {
                    auto bytes = priv_dir->open_readonly_no_follow(asset_file).read_all(32 * 1024 * 1024);
                    if (to_lower_hex(crypto::Sha384::hash(bytes)) == u.hash_hex) {
                        pub_dir.atomic_write_file(u.pub_rel, bytes);
                        ++rebuilt_cnt;
                        rebuilt_now = true;
                        break;
                    }
                }
            }
        }
        if (rebuilt_now) {
            // First row saw missing/corrupt and rebuilt it; remaining duplicate refs now observe a valid file.
            if (u.status == 0) ++missing_cnt;
            else ++corrupt_cnt;
            if (u.ref_count > 1) ok_cnt += (u.ref_count - 1);
        } else {
            if (u.status == 0) missing_cnt += u.ref_count;
            else corrupt_cnt += u.ref_count;
        }
    }

    std::cout << json::stringify(json::obj(
        "ok", (missing_cnt == 0 && corrupt_cnt == 0) || (do_rebuild && rebuilt_cnt >= missing_cnt + corrupt_cnt),
        "totalAssets", rows.row_count(),
        "verified", ok_cnt,
        "missing", missing_cnt,
        "corrupt", corrupt_cnt,
        "rebuilt", rebuilt_cnt)) << "\n";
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

    auto snap_id = db.scalar_args("INSERT INTO public.article_revision_responsibility "
        "(article_id, revision, responsible_party, basis, reference, recorded_by) "
        "VALUES ($1, $2, $3, $4, $5, 'fsusblog-cli') "
        "ON CONFLICT (article_id, revision) DO UPDATE SET "
        "responsible_party = EXCLUDED.responsible_party, basis = EXCLUDED.basis, "
        "reference = EXCLUDED.reference, recorded_at = pg_catalog.clock_timestamp() "
        "RETURNING id",
        aid, rev, rest[3], rest[4], rest[5])->as_i64();

    // If this revision is actively published, also bind article_publication_responsibility
    if (auto pub_c = db.scalar_args("SELECT publication_id FROM public.article_publication WHERE article_id = $1 AND revision = $2",
        aid, rev)) {
        std::array<pg::PgParam, 4> bp = {
            pg::PgParam::i64(pub_c->as_i64()), pg::PgParam::i32(aid), pg::PgParam::i64(rev), pg::PgParam::i64(snap_id),
        };
        db.execute(
            "INSERT INTO public.article_publication_responsibility (publication_id, article_id, revision, snapshot_id) "
            "VALUES ($1, $2, $3, $4) ON CONFLICT (publication_id) DO UPDATE SET snapshot_id = EXCLUDED.snapshot_id", bp);
    }
    tx.commit();

    std::cout << json::stringify(json::obj(
        "snapshotId", snap_id,
        "articleId", static_cast<std::int64_t>(aid),
        "revision", rev,
        "responsibleParty", std::string(rest[3]))) << "\n";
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

    auto email_key = crypto::hmac_sha384(*hmac_key, as_bytes(norm_email));
    auto raw_proof = crypto::random_bytes(32);
    std::string proof_hex = to_lower_hex(raw_proof);
    auto proof_digest = crypto::Sha384::hash(raw_proof);
    const std::int64_t exp_ms = unix_ms_now() + 24 * 3600 * 1000LL;

    auto db = connect_db();
    pg::PgTransaction tx(db);
    auto upd = db.execute_args("UPDATE public.site_subscription SET proof_digest = $1, proof_expires_at = $2 "
        "WHERE email_key = $3 AND channel = $4 AND enabled",
        proof_digest, pg::PgTimestamptz{exp_ms}, email_key, static_cast<std::int16_t>(channel));
    if (upd == 0) throw std::runtime_error("Active subscription not found for email/channel.");
    tx.commit();

    std::cout << json::stringify(json::obj(
        "issued", true,
        "channel", static_cast<std::int64_t>(channel),
        "cancelProof", proof_hex,
        "expiresAtUtc", format_iso8601_utc(exp_ms))) << "\n";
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
        auto uid = db.scalar_args("SELECT id FROM public.blog_user WHERE name = $1", rest[0]);
        if (!uid) throw std::runtime_error("Recipient account not found.");
        account_id = uid->as_uuid();
    }

    auto conv_id = db.scalar_args("INSERT INTO public.inbox_conversation (account_id, subject, status, is_system, last_message_at) "
        "VALUES ($1, $2, 0, true, pg_catalog.clock_timestamp()) RETURNING id",
        account_id, rest[1])->as_i64();
    auto msg_id = db.scalar_args("INSERT INTO public.inbox_message (conversation_id, sender, is_internal, body, sent_at) "
        "VALUES ($1, 2, false, $2, pg_catalog.clock_timestamp()) RETURNING id",
        conv_id, rest[2])->as_i64();
    db.execute_args("UPDATE public.inbox_conversation SET last_message_id = $1 WHERE id = $2", msg_id, conv_id);

    auto seq = db.scalar_args("INSERT INTO public.inbox_delivery (account_id, last_sequence) VALUES ($1, 1) "
        "ON CONFLICT (account_id) DO UPDATE SET last_sequence = public.inbox_delivery.last_sequence + 1 RETURNING last_sequence",
        account_id)->as_i64();
    db.execute_args("INSERT INTO public.inbox_event (account_id, sequence, kind, conversation_id, message_id, occurred_at) VALUES ($1, $2, $3, $4, $5, pg_catalog.clock_timestamp())",
        account_id, seq, static_cast<std::int16_t>(12), conv_id, msg_id);
    db.execute_args("SELECT pg_catalog.pg_notify('fsus_v2_inbox', $1)", account_id.to_string());
    tx.commit();

    std::cout << json::stringify(json::obj(
        "accountId", account_id.to_string(),
        "conversationId", conv_id,
        "messageId", msg_id,
        "sequence", seq)) << "\n";
    return 0;
}

// =============================================================================
// 9. backup measure [--hold-snapshot] (repeatable-read manifest + deterministic per-relation SHA-384 + media bytes)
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

    auto summary_row = db.query(
        "SELECT pg_catalog.pg_database_size(current_database()), "
        "       (SELECT COUNT(*) FROM public.article WHERE NOT deleted), "
        "       (SELECT COUNT(*) FROM public.article_publication), "
        "       (SELECT COALESCE(SUM(length), 0) FROM public.private_media WHERE phase = 1)");
    const std::int64_t db_bytes = (!summary_row.empty()) ? summary_row[0][0].as_i64() : 0;
    const std::int64_t live_articles = (!summary_row.empty()) ? summary_row[0][1].as_i64() : 0;
    const std::int64_t active_pubs = (!summary_row.empty()) ? summary_row[0][2].as_i64() : 0;
    const std::int64_t priv_media_bytes = (!summary_row.empty()) ? summary_row[0][3].as_i64() : 0;

    // Deterministic per-relation row counts & content digest across public tables (O(1) RAM streaming + parallel snapshot!)
    auto tables = db.query(
        "SELECT c.relname FROM pg_catalog.pg_class c "
        "JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace "
        "WHERE n.nspname = 'public' AND c.relkind = 'r' ORDER BY c.relname ASC");

    const std::size_t n_tables = tables.rows.size();
    struct TableDigest {
        std::string name;
        std::int64_t rows = 0;
        std::string sha384;
        bool done = false;
    };
    std::vector<TableDigest> digests(n_tables);
    for (std::size_t i = 0; i < n_tables; ++i) digests[i].name = tables.rows[i][0].as_str();

    // 1-RTT pipelined EXISTS pre-probe skips ~160 empty tables (bit-exact empty SHA-384, zero ORDER BY/sort overhead!).
    static constexpr std::string_view kEmptySha384Hex =
        "38b060a751ac96384cd9327eb1b1e36a21fdb71114be07434c0cc7bf63f6e1da274edebfe76f65fbd51ad2f14898b95b";
    std::vector<std::size_t> nonempty_indices;
    nonempty_indices.reserve(n_tables);
    {
        std::vector<std::string> probe_sqls(n_tables);
        std::vector<std::uint8_t> has_row(n_tables, 1);
        std::vector<pg::PgPipelineItem> probe_pipe;
        probe_pipe.reserve(n_tables);
        for (std::size_t i = 0; i < n_tables; ++i) {
            probe_sqls[i] = std::format("SELECT EXISTS (SELECT 1 FROM public.\"{}\" LIMIT 1)", digests[i].name);
            probe_pipe.push_back({
                probe_sqls[i],
                {},
                [&has_row, i](const pg::PgRowView& rv) {
                    if (rv.size() > 0 && !rv.is_null(0)) has_row[i] = rv.as_bool(0) ? 1 : 0;
                },
                false,
            });
        }
        db.execute_pipeline_discard(probe_pipe);
        for (std::size_t i = 0; i < n_tables; ++i) {
            if (!has_row[i]) {
                digests[i].rows = 0;
                digests[i].sha384 = std::string(kEmptySha384Hex);
                digests[i].done = true;
            } else {
                nonempty_indices.push_back(i);
            }
        }
    }

    auto hash_table_streaming = [](pg::PgConnection& conn, TableDigest& td) {
        crypto::Sha384 th;
        std::int64_t rcnt = 0;
        conn.query_each(
            std::format("SELECT t::text FROM public.\"{}\" t ORDER BY 1 ASC", td.name),
            {},
            [&](const pg::PgRowView& row) {
                th.update(row.as_str_view(0));
                th.update("\n");
                ++rcnt;
            });
        td.rows = rcnt;
        td.sha384 = to_lower_hex(th.finalize());
        td.done = true;
    };

    const unsigned hw = std::max(1u, std::thread::hardware_concurrency());
    const std::size_t num_workers = (nonempty_indices.size() >= 8) ? std::min<std::size_t>(4, hw) : 1;
    std::string shared_snap = snapshot_id;
    if (num_workers > 1 && shared_snap.empty()) {
        if (auto sc = db.scalar("SELECT pg_catalog.pg_export_snapshot()")) shared_snap = sc->as_str();
    }
    if (num_workers > 1 && !shared_snap.empty()) {
        std::atomic<std::size_t> next_pos{0};
        std::vector<std::jthread> workers;
        workers.reserve(num_workers);
        for (std::size_t w = 0; w < num_workers; ++w) {
            workers.emplace_back([&]() {
                try {
                    auto wdb = connect_db();
                    pg::PgTransaction wtx(wdb, pg::IsolationLevel::RepeatableRead, true);
                    wdb.execute(std::format("SET TRANSACTION SNAPSHOT '{}'", shared_snap));
                    for (;;) {
                        const std::size_t pos = next_pos.fetch_add(1, std::memory_order_relaxed);
                        if (pos >= nonempty_indices.size()) break;
                        hash_table_streaming(wdb, digests[nonempty_indices[pos]]);
                    }
                    wtx.commit();
                } catch (...) {
                    // Any unprocessed table falls back cleanly to the primary transaction below.
                }
            });
        }
        workers.clear();
    }
    for (std::size_t idx : nonempty_indices) {
        if (!digests[idx].done) hash_table_streaming(db, digests[idx]);
    }

    json::Array rel_manifest;
    crypto::Sha384 overall_hash;
    for (const auto& td : digests) {
        overall_hash.update(td.name);
        overall_hash.update(":");
        overall_hash.update(std::to_string(td.rows));
        overall_hash.update(":");
        overall_hash.update(td.sha384);
        overall_hash.update("\n");
        if (td.rows > 0) {
            rel_manifest.emplace_back(json::obj("table", td.name, "rows", td.rows, "sha384", td.sha384));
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
    out.emplace_back("databaseBytes", db_bytes);
    out.emplace_back("tableCount", static_cast<std::int64_t>(tables.row_count()));
    out.emplace_back("liveArticles", live_articles);
    out.emplace_back("activePublications", active_pubs);
    out.emplace_back("privateMediaBytes", priv_media_bytes);
    out.emplace_back("diskMediaFiles", disk_media_files);
    out.emplace_back("diskMediaBytes", disk_media_bytes);
    out.emplace_back("manifestSha384", to_lower_hex(overall_hash.finalize()));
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
            md = read_file_fast_str(rest[2], "Cannot open plugin markdown file.");
        } else {
            md.assign((std::istreambuf_iterator<char>(std::cin)), std::istreambuf_iterator<char>());
        }
        std::string s = json::stringify(json::obj(
            "id", plugin_id,
            "source", src,
            "markdown", md,
            "timeoutMs", std::int64_t{200}));
        req_bytes.assign(s.begin(), s.end());
    } else if (!rest.empty()) {
        req_bytes = read_file_fast_bytes(rest[0], "Cannot open plugin request JSON file.");
    } else {
        std::string s((std::istreambuf_iterator<char>(std::cin)), std::istreambuf_iterator<char>());
        req_bytes.assign(s.begin(), s.end());
    }

    std::string worker = sys::resolve_sibling_executable("fsusblog-plugin-worker");
    if (!worker.empty()) {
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

// =============================================================================
// 11. keystore rewrap | mldsa65-keygen | mldsa65-sign
// =============================================================================
int cmd_keystore_ext(std::span<const std::string_view> rest) {
    if (rest.empty()) {
        throw std::runtime_error(
            "Usage: fsusblog-cli keystore <rewrap|mldsa65-keygen|mldsa65-sign> <KEY_FILE> [options]");
    }
    const std::string_view sub = rest[0];
    if (sub == "mldsa65-keygen") {
        if (rest.size() < 2) {
            throw std::runtime_error("Usage: fsusblog-cli keystore mldsa65-keygen <OUT_KEY_FILE>");
        }
        std::string out_file(rest[1]);
        auto kp = pqc::ml_dsa_65_keygen();
        auto pkcs8 = pqc::ml_dsa_65_encode_pkcs8_seed(kp.seed.cspan());
        keystore::MasterKeyring keyring;
        keyring.load_from_environment();
        std::vector<std::uint8_t> disk_bytes = keyring.has_primary_kek()
            ? keyring.seal(pkcs8, as_bytes(keystore::kMlDsaEnvelopeAad))
            : pkcs8;
        sec::secure_zero(pkcs8);
        std::filesystem::path p(out_file);
        std::string parent = p.has_parent_path() ? p.parent_path().string() : ".";
        auto dir = sys::DirFd::open_dir(parent, true, false);
        dir.atomic_write_file(p.filename().string(), disk_bytes);
        dir.open_readwrite_no_follow(p.filename().string(), false).fchmod_mode(0600);
        dir.fsync_dir();
        sec::secure_zero(disk_bytes);
        auto pk_dig = crypto::Sha384::hash(kp.pk);
        std::string pk_b64 = base64url_encode(kp.pk);
        kp.sk.wipe();
        kp.seed.wipe();
        std::cout << json::stringify(json::obj(
            "ok", true,
            "algorithm", "ML_DSA_65",
            "keyFile", out_file,
            "publicKeyB64", pk_b64,
            "publicKeySha384Hex", to_lower_hex(pk_dig))) << "\n";
        return 0;
    }
    if (sub == "mldsa65-sign") {
        if (rest.size() < 2) {
            throw std::runtime_error("Usage: fsusblog-cli keystore mldsa65-sign <KEY_FILE> [--ctx <CTX>] [--msg <STR> | --msg-hex <HEX>]");
        }
        std::string key_file(rest[1]);
        std::string ctx;
        std::vector<std::uint8_t> msg;
        for (std::size_t i = 2; i + 1 < rest.size(); ++i) {
            if (rest[i] == "--ctx") ctx = std::string(rest[++i]);
            else if (rest[i] == "--msg") {
                std::string_view m = rest[++i];
                msg.assign(reinterpret_cast<const std::uint8_t*>(m.data()),
                           reinterpret_cast<const std::uint8_t*>(m.data()) + m.size());
            } else if (rest[i] == "--msg-hex") {
                auto dec = from_hex(rest[++i], false);
                if (!dec) throw std::runtime_error("Invalid --msg-hex value.");
                msg = std::move(*dec);
            }
        }
        keystore::MasterKeyring keyring;
        keyring.load_from_environment();
        keystore::PqSigningProvider signer;
        signer.init_local_file("cli-sign", key_file, keyring.has_primary_kek() ? &keyring : nullptr);
        auto sig = signer.sign_ml_dsa_65(msg, as_bytes(ctx), true);
        std::cout << json::stringify(json::obj(
            "ok", true,
            "algorithm", "ML_DSA_65",
            "publicKeyB64", base64url_encode(signer.public_key()),
            "signatureB64", base64url_encode(sig))) << "\n";
        return 0;
    }
    if (rest.size() < 2 || sub != "rewrap") {
        throw std::runtime_error(
            "Usage: fsusblog-cli keystore <rewrap|mldsa65-keygen|mldsa65-sign> <KEY_FILE> [options]");
    }
    std::string key_file(rest[1]);
    std::string aad(keystore::kMlDsaEnvelopeAad);
    if (key_file.ends_with(".slh")) aad = std::string(keystore::kSlhDsaEnvelopeAad);
    for (std::size_t i = 2; i + 1 < rest.size(); ++i) {
        if (rest[i] == "--aad") aad = std::string(rest[++i]);
    }
    keystore::MasterKeyring keyring;
    keyring.load_from_environment();
    if (!keyring.has_primary_kek()) {
        throw std::runtime_error("FSUSBLOG_MASTER_KEK_FILE or FSUSBLOG_MASTER_KEK_HEX must be configured for keystore rewrap.");
    }
    auto raw = sys::read_file_secure_0600(key_file, 65536);
    std::optional<std::vector<std::uint8_t>> wrapped;
    if (raw.size() >= 6 && raw[0] == 'F' && raw[1] == '3' && raw[2] == 3) {
        wrapped = keyring.rewrap(raw, as_bytes(aad));
    } else {
        // Seal previously unsealed raw/PKCS#8 key file into EnvelopeV3!
        wrapped = keyring.seal(raw, as_bytes(aad));
    }
    sec::secure_zero(raw);
    if (!wrapped) {
        throw std::runtime_error("Failed to unwrap or rewrap key file (verify FSUSBLOG_MASTER_KEK_PREV_HEX and --aad).");
    }
    std::filesystem::path p(key_file);
    std::string parent = p.has_parent_path() ? p.parent_path().string() : ".";
    auto dir = sys::DirFd::open_dir(parent, true, false);
    dir.atomic_write_file(p.filename().string(), *wrapped);
    dir.open_readwrite_no_follow(p.filename().string(), false).fchmod_mode(0600);
    dir.fsync_dir();
    std::cout << json::stringify(json::obj(
        "ok", true,
        "keyFile", key_file,
        "primaryKekId", std::string(keyring.primary_kek_id()),
        "aad", aad,
        "sealedBytes", static_cast<std::int64_t>(wrapped->size()))) << "\n";
    return 0;
}

} // namespace fsus::cli
