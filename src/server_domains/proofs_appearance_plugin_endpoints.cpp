module fsus.server.domains;

import std;
import fsus.types;
import fsus.sys;
import fsus.crypto;
import fsus.pqc;
import fsus.keystore;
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

[[nodiscard]] http::Response json_ok(const json::Value& v, std::string_view cache_control = "public, max-age=60") {
    auto resp = http::Response::text(json::stringify(v), 200, "application/json; charset=utf-8");
    resp.set_header("Cache-Control", cache_control);
    return resp;
}

[[nodiscard]] bool is_css_safe_v2(std::string_view css) noexcept {
    if (css.size() > 256 * 1024 || css.contains('\0')) return false;
    std::string lower = to_ascii_lower(css);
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
    std::string woff2_digest; // Precomputed SHA-384 hex of woff2_bytes (zero per-request re-hashing!)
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

struct AppearanceCatalogSnapshot {
    std::string root;
    std::array<std::uint8_t, 48> stat_sha{};
    std::int64_t catalog_checked_ns = 0;
    std::shared_ptr<const std::vector<AppearancePackageInfo>> pkgs;
};

struct AppearanceActiveSnapshot {
    std::string active_theme_digest;
    std::int64_t active_checked_ns = 0;
};

struct AppearanceHotState {
    std::mutex writer_mu; // Writer-only; public CSS/font reads are strictly wait-free via Striped RCU!
    WaitFreeStripedRcu<AppearanceCatalogSnapshot, 16, 16> catalog_rcu;
    WaitFreeStripedRcu<AppearanceActiveSnapshot, 16, 16> active_rcu;
    std::shared_ptr<const AppearanceCatalogSnapshot> canonical_catalog;
    std::shared_ptr<const AppearanceActiveSnapshot> canonical_active;
};

AppearanceHotState& appearance_hot_state() {
    static AppearanceHotState st;
    return st;
}

void invalidate_appearance_hot_cache() noexcept {
    auto& st = appearance_hot_state();
    std::lock_guard lk(st.writer_mu);
    if (st.canonical_catalog) {
        auto c = std::make_shared<AppearanceCatalogSnapshot>(*st.canonical_catalog);
        c->catalog_checked_ns = 0;
        st.canonical_catalog = c;
        st.catalog_rcu.store(std::move(c));
    }
    if (st.canonical_active) {
        auto a = std::make_shared<AppearanceActiveSnapshot>(*st.canonical_active);
        a->active_checked_ns = 0;
        st.canonical_active = a;
        st.active_rcu.store(std::move(a));
    }
}

// Scans FSUSBLOG_APPEARANCE_ROOT for .fstheme / .fsfont ZIP bundles (validating manifest + CSS safety + ML-DSA-65 signature).
// Wait-free Striped RCU TTL-guarded stat-fingerprinted cache avoids disk syscalls, ZIP decompression, SHA-384 & ML-DSA-65 verify on hot requests.
[[nodiscard]] std::shared_ptr<const std::vector<AppearancePackageInfo>> scan_appearance_catalog_cached(
    const ServerRuntimeContext& runtime,
    bool force_revalidate = false) {
    static const auto kEmpty = std::make_shared<const std::vector<AppearancePackageInfo>>();
    const std::string& root = runtime.capabilities.appearance_root;
    if (root.empty()) {
        return kEmpty;
    }

    auto& st = appearance_hot_state();
    const std::int64_t now_ns = monotonic_ns();
    constexpr std::int64_t kCatalogTtlNs = 2'000'000'000LL; // 2s TTL (bypassed on admin routes & mutations)
    if (!force_revalidate) {
        if (auto g = st.catalog_rcu.read_guard(); g && g.get()->pkgs && g.get()->root == root &&
            (now_ns - g.get()->catalog_checked_ns) < kCatalogTtlNs) {
            return g.get()->pkgs;
        }
    }

    if (!sys::stat_path(root).is_directory) {
        return kEmpty;
    }

    std::vector<std::string> candidate_names;
    std::array<std::uint8_t, 48> stat_sha{};
    try {
        auto dir = sys::DirFd::open_dir(root, false, false);
        auto entries = dir.list_entries();
        std::ranges::sort(entries);
        crypto::Sha384 h;
        h.update(root);
        auto feed_u64 = [&](std::uint64_t v) { std::uint8_t b[8]; write_u64_le(b, v); h.update(b); };
        for (const auto& name : entries) {
            bool is_theme = name.ends_with(".fstheme") || name.ends_with(".css");
            bool is_font = name.ends_with(".fsfont") || name.ends_with(".woff2");
            if (!is_theme && !is_font) continue;
            const auto fst = dir.stat_no_follow(name);
            if (!fst.exists || !fst.is_regular) continue;
            candidate_names.push_back(name);
            h.update(name);
            feed_u64(fst.size);
            feed_u64(static_cast<std::uint64_t>(fst.mtime_unix_ms));
            feed_u64(fst.inode);
        }
        stat_sha = h.finalize();
        {
            std::lock_guard wlk(st.writer_mu);
            if (st.canonical_catalog && st.canonical_catalog->pkgs &&
                st.canonical_catalog->root == root && st.canonical_catalog->stat_sha == stat_sha) {
                auto refreshed = std::make_shared<AppearanceCatalogSnapshot>(*st.canonical_catalog);
                refreshed->catalog_checked_ns = now_ns;
                auto pkgs = refreshed->pkgs;
                st.canonical_catalog = refreshed;
                st.catalog_rcu.store(std::move(refreshed));
                return pkgs;
            }
        }

        auto out = std::make_shared<std::vector<AppearancePackageInfo>>();
        out->reserve(std::min<std::size_t>(candidate_names.size(), wire::limits::AdminAppearanceMaximumItems));
        for (const auto& name : candidate_names) {
            bool is_font = name.ends_with(".fsfont") || name.ends_with(".woff2");
            auto raw = dir.open_readonly_no_follow(name).read_all(2 * 1024 * 1024);
            std::string dig = to_lower_hex(crypto::Sha384::hash(raw));
            AppearancePackageInfo info;
            info.digest = dig;
            info.is_font = is_font;
            info.id = name;
            info.version = "1.0.0";

            if (name.ends_with(".css")) {
                std::string css(reinterpret_cast<const char*>(raw.data()), raw.size());
                if (!is_css_safe_v2(css)) continue;
                info.css_content = std::move(css);
                out->push_back(std::move(info));
                continue;
            }
            if (name.ends_with(".woff2")) {
                info.woff2_digest = dig;
                info.woff2_bytes = std::move(raw);
                info.name = name;
                info.family = "FsusCustomFont";
                info.license_name = "OFL-1.1";
                out->push_back(std::move(info));
                continue;
            }
            auto zip_entries = zip::read_zip_archive(raw, 64, 4 * 1024 * 1024);
            if (!zip_entries) continue;
            const std::vector<std::uint8_t>* manifest_b = nullptr;
            const std::vector<std::uint8_t>* sig_mldsa_b = nullptr;
            for (const auto& e : *zip_entries) {
                if (e.path == "manifest.json") manifest_b = &e.data;
                else if (e.path == "signature.mldsa65") sig_mldsa_b = &e.data;
                else if (e.path.ends_with(".css")) {
                    info.css_content.assign(reinterpret_cast<const char*>(e.data.data()), e.data.size());
                } else if (e.path.ends_with(".woff2")) {
                    info.woff2_bytes = e.data;
                }
            }
            // Bank-grade fail-closed supply chain: .fstheme/.fsfont ZIP bundles MUST carry a valid
            // ML-DSA-65 signature verified strictly against the server's pinned ML-DSA-65 trust store.
            // Self-signed ZIPs carrying an embedded public key are unconditionally rejected!
            auto trust_store = runtime.get_appearance_trust_store();
            if (!manifest_b || !sig_mldsa_b || !trust_store || trust_store->empty() ||
                !keystore::verify_against_pinned_keys(*trust_store, *manifest_b, *sig_mldsa_b, as_bytes("fsus:appearance:v3"))) {
                continue;
            }
            if (!info.woff2_bytes.empty()) {
                info.woff2_digest = to_lower_hex(crypto::Sha384::hash(info.woff2_bytes));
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
            out->push_back(std::move(info));
            if (out->size() >= wire::limits::AdminAppearanceMaximumItems) break;
        }
        std::shared_ptr<const std::vector<AppearancePackageInfo>> frozen = std::move(out);
        {
            std::lock_guard wlk(st.writer_mu);
            auto next = std::make_shared<AppearanceCatalogSnapshot>();
            next->root = root;
            next->stat_sha = stat_sha;
            next->catalog_checked_ns = now_ns;
            next->pkgs = frozen;
            st.canonical_catalog = next;
            st.catalog_rcu.store(std::move(next));
        }
        return frozen;
    } catch (...) {}
    return kEmpty;
}

} // namespace

// =============================================================================
// Native Publication Proofs v2: Canonical Hash + ECDSA P-256 Proof + Transparency Log Head
// =============================================================================
namespace {
constexpr std::string_view kUpsertTransparencyHead =
            "INSERT INTO public.publication_transparency_head "
            "(singleton, seq, entry_sha384, origin, key_id, key_version, key_sha384, attested_at, signature) "
            "VALUES (true, $1, $2, $3, $4, 1, $5, pg_catalog.clock_timestamp(), $6) "
            "ON CONFLICT (singleton) DO UPDATE SET seq = EXCLUDED.seq, entry_sha384 = EXCLUDED.entry_sha384, "
            "origin = EXCLUDED.origin, key_id = EXCLUDED.key_id, key_version = EXCLUDED.key_version, key_sha384 = EXCLUDED.key_sha384, "
            "attested_at = EXCLUDED.attested_at, signature = EXCLUDED.signature";
}

namespace {
constexpr std::string_view kInsertPublicationReceipt =
            "INSERT INTO public.article_publication_proof "
            "(publication_id, origin, key_id, key_version, key_sha384, issued_at, signature, transparency_seq) "
            "VALUES ($1, $2, $3, 1, $4, $7, $5, $6) ON CONFLICT DO NOTHING";
constexpr std::string_view kInsertTransparencyEntry =
            "INSERT INTO public.article_publication_transparency (seq, publication_id, prev_sha384, receipt_sha384, entry_sha384) "
            "VALUES ($1, $2, $3, $4, $5) ON CONFLICT DO NOTHING";
}

void ScheduledTransparencyHead::finish(pg::PgConnection& db) {
    if (receipts.empty()) return;
    // Article writes and receipt signing are complete; acquire the shared
    // head row only for the ordered append and commit.
    bool has_head = false;
    std::int64_t seq = 0;
    std::array<std::uint8_t, 48> previous{};
    (void)db.query_each(
        "SELECT seq, entry_sha384 FROM public.publication_transparency_head WHERE singleton FOR UPDATE",
        {},
        [&](const pg::PgRowView& rv) {
            if (rv.size() >= 2 && !has_head) {
                has_head = true;
                seq = rv.as_i64(0);
                if (rv.is_binary(1)) {
                    auto b = rv.as_bytes_view(1);
                    if (b.size() == 48) std::memcpy(previous.data(), b.data(), 48);
                } else {
                    auto b = rv.as_bytes(1);
                    if (b.size() == 48) std::memcpy(previous.data(), b.data(), 48);
                }
            }
        });
    if (!has_head) throw pg::PgError("Established transparency head vanished during scheduled batch.");
    using P = pg::PgParam;
    struct AppendParams {
        std::array<P, 7> proof;
        std::array<P, 5> entry;
    };
    std::vector<AppendParams> params;
    params.reserve(receipts.size());
    std::vector<pg::PgPipelineItem> pipe;
    pipe.reserve(receipts.size() * 2 + 1);
    for (const auto& r : receipts) {
        ++seq;
        crypto::Sha384 hash;
        hash.update("fsusblog:transparency-entry:v3");
        hash.update(previous);
        hash.update(r.receipt_sha);
        const auto next = hash.finalize();
        std::array proof = {
            P::i64(r.publication_id), P::text(r.origin), P::text(r.key_id), P::bytea(r.key_sha),
            P::bytea(r.signature), P::i64(seq), P::timestamptz_ms(r.published_at_ms),
        };
        std::array entry = {
            P::i64(seq), P::i64(r.publication_id), P::bytea(previous), P::bytea(r.receipt_sha), P::bytea(next),
        };
        const auto& stored = params.emplace_back(AppendParams{std::move(proof), std::move(entry)});
        pipe.push_back({kInsertPublicationReceipt, stored.proof, {}, true});
        pipe.push_back({kInsertTransparencyEntry, stored.entry, {}, true});
        previous = next;
    }
    const auto& last = receipts.back();
    if (!signer || !signer->ready()) {
        throw std::runtime_error("ML-DSA-65 signing provider unavailable during scheduled transparency batch.");
    }
    auto payload = std::format("fsusblog:transparency-head:v3|{}|{}|{}", last.origin, seq, to_lower_hex(previous));
    const auto sig = signer->sign_ml_dsa_65(as_bytes(payload), as_bytes("fsusblog:transparency-head:v3"), false);
    const std::array head = {
        P::i64(seq), P::bytea(previous), P::text(last.origin), P::text(last.key_id),
        P::bytea(last.key_sha), P::bytea(sig),
    };
    pipe.push_back({kUpsertTransparencyHead, head, {}, true});
    // FIFO statement order preserves each proof's FK and the final head.
    (void)db.execute_pipeline(pipe);
}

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
    ScheduledTransparencyHead* deferred_head,
    const LockedPublicationSource* locked_source,
    pg::PgTransaction* commit_tx) {
    if (!runtime.capabilities.native_v2_signing_enabled ||
        rights_snapshot_id <= 0 || outbox_id <= 0) {
        return;
    }

    auto signer = (locked_source && locked_source->prefetched_signer)
        ? locked_source->prefetched_signer
        : runtime.get_pq_signer();
    if (!signer || !signer->ready()) {
        return;
    }
    const std::array<std::uint8_t, 48> spki_sha = signer->spki_sha384();
    const std::vector<std::uint8_t>& spki_der = signer->spki_der();
    std::string key_id(signer->key_id());
    std::string origin = runtime.capabilities.public_origin.value_or("https://localhost");

    using P = pg::PgParam;
    std::array<std::uint8_t, 48> content_sha{};
    std::optional<std::array<std::uint8_t, 48>> backdrop_sha;
    bool found = false;
    std::int64_t next_seq = 1;
    std::array<std::uint8_t, 48> prev_sha{};

    if (locked_source && locked_source->prefetched_proof) {
        found = locked_source->prefetched_proof_found;
        content_sha = locked_source->prefetched_content_sha;
        backdrop_sha = locked_source->prefetched_backdrop_sha;
    } else {
        constexpr std::string_view key_sql =
            "INSERT INTO public.publication_proof_key (key_id, version, algorithm, spki_sha384, public_key, not_before, not_after) "
            "VALUES ($1, 1, 'ML_DSA_65', $2, $3, pg_catalog.clock_timestamp() - interval '1 day', pg_catalog.clock_timestamp() + interval '10 years') "
            "ON CONFLICT (key_id) DO NOTHING";
        constexpr std::string_view revision_sql =
            "SELECT r.title, r.body, COALESCE(r.author_summary, ''), COALESCE(c.category_id, 0), "
            "ARRAY(SELECT t.tag_id FROM public.article_revision_tag t "
            "WHERE t.article_id = r.article_id AND t.revision = r.revision ORDER BY t.tag_id), "
            "b.baked_sha384 "
            "FROM public.article_revision r LEFT JOIN public.article_revision_category c "
            "ON c.article_id = r.article_id AND c.revision = r.revision "
            "LEFT JOIN public.article_revision_backdrop b "
            "ON b.article_id = r.article_id AND b.revision = r.revision "
            "WHERE r.article_id = $1 AND r.revision = $2";
        // A deterministic C collation compares the stored text byte for byte even
        // when the surrounding database uses a nondeterministic collation.
        constexpr std::string_view saved_revision_sql =
            "SELECT COALESCE(r.author_summary, ''), COALESCE(c.category_id, 0), "
            "       ARRAY(SELECT t.tag_id FROM public.article_revision_tag t "
            "       WHERE t.article_id = r.article_id AND t.revision = r.revision ORDER BY t.tag_id), "
            "       b.baked_sha384 "
            "FROM public.article_revision r "
            "JOIN public.article_revision src ON src.article_id = r.article_id AND src.revision = $3 "
            "LEFT JOIN public.article_revision_category c ON c.article_id = r.article_id AND c.revision = r.revision "
            "LEFT JOIN public.article_revision_backdrop b ON b.article_id = r.article_id AND b.revision = r.revision "
            "WHERE r.article_id = $1 AND r.revision = $2 "
            "AND r.title COLLATE pg_catalog.\"C\" = src.title AND r.body COLLATE pg_catalog.\"C\" = src.body";
        // Direct publish inserted title/body into (article_id, revision) in this same locked tx:
        // skip transferring up to 500 KiB of title+body back from PG!
        constexpr std::string_view metadata_only_sql =
            "SELECT COALESCE(r.author_summary, ''), COALESCE(c.category_id, 0), "
            "       ARRAY(SELECT t.tag_id FROM public.article_revision_tag t "
            "       WHERE t.article_id = r.article_id AND t.revision = r.revision ORDER BY t.tag_id), "
            "       b.baked_sha384 "
            "FROM public.article_revision r "
            "LEFT JOIN public.article_revision_category c ON c.article_id = r.article_id AND c.revision = r.revision "
            "LEFT JOIN public.article_revision_backdrop b ON b.article_id = r.article_id AND b.revision = r.revision "
            "WHERE r.article_id = $1 AND r.revision = $2";

        const bool verify_prev = locked_source != nullptr && locked_source->verify_against_prev;
        const std::string_view rev_query = locked_source
            ? (verify_prev ? saved_revision_sql : metadata_only_sql)
            : revision_sql;
        const std::array kp{P::text_view(key_id), P::bytea_view(spki_sha), P::bytea_view(spki_der)};
        const std::array rp{
            P::i32(article_id), P::i64(revision),
            P::i64(verify_prev ? locked_source->revision : 0),
        };
        const auto revision_params = std::span{rp}.first(verify_prev ? 3 : 2);

        auto on_rev_row = [&](const pg::PgRowView& row) {
            const std::size_t metadata = locked_source ? 0 : 2;
            const auto title = locked_source ? locked_source->title : row.as_str_view(0);
            const auto body = locked_source ? locked_source->body : row.as_str_view(1);
            std::span<const std::uint8_t> bd_span{};
            if (row.size() > metadata + 3 && !row.is_null(metadata + 3)) {
                std::array<std::uint8_t, 48> bd{};
                if (row.is_binary(metadata + 3)) {
                    auto bv = row.as_bytes_view(metadata + 3);
                    if (bv.size() == 48) {
                        std::memcpy(bd.data(), bv.data(), 48);
                        backdrop_sha = bd;
                        bd_span = *backdrop_sha;
                    }
                } else {
                    auto bv = row.as_bytes(metadata + 3);
                    if (bv.size() == 48) {
                        std::memcpy(bd.data(), bv.data(), 48);
                        backdrop_sha = bd;
                        bd_span = *backdrop_sha;
                    }
                }
            }
            content_sha = contracts::compute_article_canonical_sha384_v4(
                article_id, revision, published_at_ms, title, body,
                row.as_str_view(metadata), row.as_i32(metadata + 1), row.as_i32_array(metadata + 2), bd_span);
            found = true;
        };

        // Fetch revision & upsert key metadata BEFORE locking singleton transparency_head FOR UPDATE,
        // so canonical SHA-384 and receipt ML-DSA-65 signing run completely outside the global head lock!
        const std::array<pg::PgPipelineItem, 2> work{{
            {key_sql, kp, {}, true},
            {rev_query, revision_params, on_rev_row, false},
        }};
        db.execute_pipeline_discard(work);
    }
    if (!found) {
        if (locked_source) throw std::logic_error("Published revision text could not be verified against the locked source.");
        return;
    }
    auto policy_sha = crypto::Sha384::hash(std::format("rights:{}:{}", rights_snapshot_id, publication_id));
    const std::string backdrop_hex = backdrop_sha ? to_lower_hex(*backdrop_sha) : std::string{};

    std::string receipt_payload = std::format(
        "fsusblog:publication-proof:v4|{}|{}|{}|{}|{}|{}|{}|{}",
        origin, article_id, publication_id, revision, publication_no,
        to_lower_hex(content_sha), to_lower_hex(policy_sha), backdrop_hex);
    auto receipt_sha = crypto::Sha384::hash(receipt_payload);

    constexpr std::string_view kInsertCanonical =
        "INSERT INTO public.article_publication_canonical "
        "(publication_id, article_id, revision, publication_no, published_at, transition, rights_snapshot_id, outbox_id, outbox_kind, canonical_version, content_sha384, policy_sha384, backdrop_sha384) "
        "VALUES ($1, $2, $3, $4, $5, $6, $7, $8, 'publish', $9, $10, $11, $12) ON CONFLICT DO NOTHING";

    if (deferred_head) {
        auto sig = signer->sign_ml_dsa_65(as_bytes(receipt_payload), as_bytes("fsusblog:publication-proof:v4"), false);
        db.execute_args(kInsertCanonical,
            publication_id, article_id, revision, publication_no,
            pg::PgTimestamptz{published_at_ms}, transition, rights_snapshot_id, outbox_id,
            4, content_sha, policy_sha,
            backdrop_sha ? P::bytea_view(*backdrop_sha) : P::null(pg::oid::Bytea));
        deferred_head->receipts.push_back(ScheduledTransparencyHead::Receipt{
            publication_id, published_at_ms, spki_sha, receipt_sha, sig, std::move(origin), std::move(key_id),
        });
        deferred_head->signer = std::move(signer);
        return;
    }

    std::array<std::uint8_t, pqc::kMlDsa65SigBytes> sig{};
    std::array<std::uint8_t, pqc::kMlDsa65SigBytes> head_sig{};
    std::array<std::uint8_t, 48> entry_sha{};

    if (locked_source && locked_source->prefetched_head) {
        // Transparency head was already locked FOR UPDATE in RTT 2 (eliminates RTT 3!).
        // receipt_sha, entry_sha, and head_msg are independent of sig -> sign both ML-DSA-65 proofs in parallel!
        next_seq = locked_source->prefetched_next_seq;
        prev_sha = locked_source->prefetched_prev_sha;
        crypto::Sha384 eh;
        eh.update("fsusblog:transparency-entry:v3");
        eh.update(prev_sha);
        eh.update(receipt_sha);
        entry_sha = eh.finalize();
        std::string head_msg = std::format("fsusblog:transparency-head:v3|{}|{}|{}", origin, next_seq, to_lower_hex(entry_sha));
        if (!signer->is_hsm_backed()) {
            sys::run_heavy_cpu_batch(2, 2, [&](std::size_t idx) {
                if (idx == 0) {
                    sig = signer->sign_ml_dsa_65(as_bytes(receipt_payload), as_bytes("fsusblog:publication-proof:v4"), false);
                } else {
                    head_sig = signer->sign_ml_dsa_65(as_bytes(head_msg), as_bytes("fsusblog:transparency-head:v3"), false);
                }
            });
        } else {
            sig = signer->sign_ml_dsa_65(as_bytes(receipt_payload), as_bytes("fsusblog:publication-proof:v4"), false);
            head_sig = signer->sign_ml_dsa_65(as_bytes(head_msg), as_bytes("fsusblog:transparency-head:v3"), false);
        }
    } else {
        sig = signer->sign_ml_dsa_65(as_bytes(receipt_payload), as_bytes("fsusblog:publication-proof:v4"), false);
        // Acquire singleton transparency head FOR UPDATE only AFTER receipt ML-DSA-65 signing is done (halves global head lock hold time!).
        (void)db.query_each(
            "SELECT seq, entry_sha384 FROM public.publication_transparency_head WHERE singleton FOR UPDATE",
            {}, [&](const pg::PgRowView& rv) {
                if (rv.size() < 2) return;
                next_seq = rv.as_i64(0) + 1;
                if (rv.is_binary(1)) {
                    auto pb = rv.as_bytes_view(1);
                    if (pb.size() == 48) std::memcpy(prev_sha.data(), pb.data(), 48);
                } else {
                    auto pb = rv.as_bytes(1);
                    if (pb.size() == 48) std::memcpy(prev_sha.data(), pb.data(), 48);
                }
            });

        crypto::Sha384 eh;
        eh.update("fsusblog:transparency-entry:v3");
        eh.update(prev_sha);
        eh.update(receipt_sha);
        entry_sha = eh.finalize();

        std::string head_msg = std::format("fsusblog:transparency-head:v3|{}|{}|{}", origin, next_seq, to_lower_hex(entry_sha));
        head_sig = signer->sign_ml_dsa_65(as_bytes(head_msg), as_bytes("fsusblog:transparency-head:v3"), false);
    }

    // A single ordered pipeline sync: canonical -> proof -> digest entry -> singleton head (+ optional fused COMMIT!).
    const std::array<P, 12> canonical_p = {
        P::i64(publication_id), P::i32(article_id), P::i64(revision), P::i32(publication_no),
        P::timestamptz_ms(published_at_ms), P::text_view(transition), P::i64(rights_snapshot_id),
        P::i64(outbox_id), P::i32(4), P::bytea_view(content_sha), P::bytea_view(policy_sha),
        backdrop_sha ? P::bytea_view(*backdrop_sha) : P::null(pg::oid::Bytea),
    };
    const std::array proof = {
        P::i64(publication_id), P::text_view(origin), P::text_view(key_id), P::bytea_view(spki_sha),
        P::bytea_view(sig), P::i64(next_seq), P::timestamptz_ms(published_at_ms),
    };
    const std::array entry = {
        P::i64(next_seq), P::i64(publication_id), P::bytea_view(prev_sha),
        P::bytea_view(receipt_sha), P::bytea_view(entry_sha),
    };
    const std::array head = {
        P::i64(next_seq), P::bytea_view(entry_sha), P::text_view(origin), P::text_view(key_id),
        P::bytea_view(spki_sha), P::bytea_view(head_sig),
    };
    const std::array<pg::PgPipelineItem, 4> pipe = {{
        {kInsertCanonical, canonical_p, {}, true},
        {kInsertPublicationReceipt, proof, {}, true},
        {kInsertTransparencyEntry, entry, {}, true},
        {kUpsertTransparencyHead, head, {}, true},
    }};
    if (commit_tx != nullptr) {
        runtime.lease.require_current();
        commit_tx->commit_with_pipeline_discard(pipe);
    } else {
        db.execute_pipeline_discard(pipe);
    }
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
            "SELECT key_id, version, algorithm, spki_sha384, public_key, not_before, not_after, revoked_at, compromised_at "
            "FROM public.publication_proof_key ORDER BY key_id ASC");
        json::Array keys;
        for (const auto& r : rows.rows) {
            json::Object k;
            k.emplace_back("keyId", r[0].as_str());
            k.emplace_back("version", static_cast<std::int64_t>(r[1].as_i32()));
            k.emplace_back("algorithm", r[2].as_str());
            k.emplace_back("spkiSha384", to_lower_hex(r[3].as_bytes()));
            if (!r[4].is_null) {
                auto pk_bytes = r[4].as_bytes();
                k.emplace_back("publicKey", base64url_encode(pk_bytes));
            }
            k.emplace_back("notBeforeUtc", format_iso8601_utc(r[5].as_unix_ms()));
            k.emplace_back("notAfterUtc", format_iso8601_utc(r[6].as_unix_ms()));
            if (!r[7].is_null) k.emplace_back("revokedAtUtc", format_iso8601_utc(r[7].as_unix_ms()));
            if (!r[8].is_null) k.emplace_back("compromisedAtUtc", format_iso8601_utc(r[8].as_unix_ms()));
            keys.emplace_back(std::move(k));
        }
        json::Object root;
        root.emplace_back("version", std::int64_t{3});
        root.emplace_back("origin", runtime.capabilities.public_origin.value_or(""));
        root.emplace_back("keys", std::move(keys));
        return json_ok(json::Value(std::move(root)), "public, max-age=300");
    }, {RatePolicy::Query});

    router.add(Method::Get, "/integrity/v2/log/head.json", [&runtime](const http::Request&) {
        auto conn = runtime.pool.acquire(pg::DbClass::PublicRead);
        auto rows = conn.get().query(
            "SELECT seq, entry_sha384, origin, key_id, key_version, key_sha384, "
            "       attested_at, signature FROM public.publication_transparency_head WHERE singleton");
        if (rows.empty()) return http::Response::text("Not found.", 404);
        json::Object o;
        o.emplace_back("seq", rows[0][0].as_i64());
        o.emplace_back("entrySha384", to_lower_hex(rows[0][1].as_bytes()));
        o.emplace_back("origin", rows[0][2].as_str());
        o.emplace_back("keyId", rows[0][3].as_str());
        o.emplace_back("keyVersion", static_cast<std::int64_t>(rows[0][4].as_i32()));
        o.emplace_back("keySha384", to_lower_hex(rows[0][5].as_bytes()));
        o.emplace_back("attestedAtUtc", format_iso8601_utc(rows[0][6].as_unix_ms()));
        o.emplace_back("signatureHex", to_lower_hex(rows[0][7].as_bytes()));
        return json_ok(json::Value(std::move(o)), "public, max-age=30");
    }, {RatePolicy::Query});

    router.add(Method::Get, "/integrity/v2/article/{id:int}/{pub:long}/rights.json", [&runtime](const http::Request& req) {
        std::int32_t art_id = req.route_i32("id").value_or(0);
        auto pub_id = parse_int<std::int64_t>(req.route_param("pub").value_or(""));
        if (art_id <= 0 || !pub_id || *pub_id <= 0) return http::Response::text("Not found.", 404);
        auto conn = runtime.pool.acquire(pg::DbClass::PublicRead);
        auto rows = conn.get().query_args("SELECT r.id, r.revision, rr.enabled, rr.license_type, rr.copyright_holder, rr.copyright_year, "
            "       rr.rights_statement, rr.attribution_template, rr.copy_policy, rr.max_excerpt_chars, "
            "       rr.allow_code_copy, rr.show_public_badge, rr.proof_binding_enabled, "
            "       c.content_sha384, c.policy_sha384, pf.signature, c.canonical_version, c.backdrop_sha384 "
            "FROM public.article_publication_rights r "
            "JOIN public.article_revision_rights rr ON rr.article_id = r.article_id AND rr.revision = r.revision "
            "LEFT JOIN public.article_publication_canonical c ON c.publication_id = r.publication_id "
            "LEFT JOIN public.article_publication_proof pf ON pf.publication_id = r.publication_id "
            "WHERE r.article_id = $1 AND r.publication_id = $2",
            art_id, *pub_id);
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
        if (!r[13].is_null) o.emplace_back("contentSha384", to_lower_hex(r[13].as_bytes()));
        if (!r[14].is_null) o.emplace_back("policySha384", to_lower_hex(r[14].as_bytes()));
        if (!r[15].is_null) o.emplace_back("signatureHex", to_lower_hex(r[15].as_bytes()));
        if (!r[16].is_null) o.emplace_back("canonicalVersion", static_cast<std::int64_t>(r[16].as_i32()));
        if (!r[17].is_null) o.emplace_back("backdropSha384", to_lower_hex(r[17].as_bytes()));
        return json_ok(json::Value(std::move(o)), "public, max-age=300");
    }, {RatePolicy::Query});

    router.add(Method::Get, "/integrity/v2/article/{id:int}/{pub:long}/daily-proof.json", [&runtime](const http::Request& req) {
        std::int32_t art_id = req.route_i32("id").value_or(0);
        auto pub_id = parse_int<std::int64_t>(req.route_param("pub").value_or(""));
        if (art_id <= 0 || !pub_id || *pub_id <= 0) return http::Response::text("Not found.", 404);
        auto conn = runtime.pool.acquire(pg::DbClass::PublicRead);
        auto rows = conn.get().query_args("SELECT c.revision, c.publication_no, c.published_at, c.content_sha384, "
            "       c.policy_sha384, pf.key_id, pf.signature, "
            "       t.seq, t.prev_sha384, t.entry_sha384, c.canonical_version, c.backdrop_sha384 "
            "FROM public.article_publication_canonical c "
            "JOIN public.article_publication_proof pf ON pf.publication_id = c.publication_id "
            "LEFT JOIN public.article_publication_transparency t ON t.publication_id = c.publication_id "
            "WHERE c.article_id = $1 AND c.publication_id = $2",
            art_id, *pub_id);
        if (rows.empty()) return http::Response::text("Not found.", 404);
        const auto& r = rows[0];
        json::Object o;
        o.emplace_back("articleId", static_cast<std::int64_t>(art_id));
        o.emplace_back("publicationId", *pub_id);
        o.emplace_back("revision", r[0].as_i64());
        o.emplace_back("publicationNo", static_cast<std::int64_t>(r[1].as_i32()));
        o.emplace_back("publishedAtUtc", format_iso8601_utc(r[2].as_unix_ms()));
        o.emplace_back("canonicalVersion", static_cast<std::int64_t>(r[10].as_i32()));
        o.emplace_back("contentSha384", to_lower_hex(r[3].as_bytes()));
        o.emplace_back("policySha384", to_lower_hex(r[4].as_bytes()));
        if (!r[11].is_null) o.emplace_back("backdropSha384", to_lower_hex(r[11].as_bytes()));
        o.emplace_back("keyId", r[5].as_str());
        o.emplace_back("signatureHex", to_lower_hex(r[6].as_bytes()));
        if (!r[7].is_null) {
            o.emplace_back("transparencySeq", r[7].as_i64());
            o.emplace_back("prevSha384", to_lower_hex(r[8].as_bytes()));
            o.emplace_back("entrySha384", to_lower_hex(r[9].as_bytes()));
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
        auto rows = conn.get().query_args("SELECT r.id, r.revision, r.responsible_party, r.basis, r.reference, r.recorded_by, r.recorded_at "
            "FROM public.article_publication ap "
            "JOIN public.article_revision_responsibility r ON r.article_id = ap.article_id AND r.revision = ap.revision "
            "WHERE ap.article_id = $1",
            art_id);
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
        auto rev = parse_int<std::int64_t>(req.route_param("rev").value_or(""));
        if (art_id <= 0 || !rev || *rev <= 0) return http::Response::text("Not found.", 404);
        auto conn = runtime.pool.acquire(pg::DbClass::PublicRead);
        auto rows = conn.get().query_args("SELECT id, responsible_party, basis, reference, recorded_by, recorded_at "
            "FROM public.article_revision_responsibility WHERE article_id = $1 AND revision = $2",
            art_id, *rev);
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
        auto rows = conn.get().query_args("SELECT id, revision, responsible_party, basis, reference, recorded_by, recorded_at "
            "FROM public.article_revision_responsibility WHERE article_id = $1 ORDER BY revision ASC",
            art_id);
        json::Array arr;
        for (const auto& r : rows.rows) {
            arr.emplace_back(json::obj(
                "snapshotId", r[0].as_i64(),
                "revision", r[1].as_i64(),
                "responsibleParty", r[2].as_str(),
                "basis", r[3].as_str(),
                "reference", r[4].as_str(),
                "recordedBy", r[5].as_str(),
                "recordedAtUtc", format_iso8601_utc(r[6].as_unix_ms())));
        }
        return json_ok(json::Value(std::move(arr)));
    }, {RatePolicy::Query});

    router.add(Method::Get, "/integrity/article/{id:int}/rights/archive.json", [&runtime](const http::Request& req) {
        std::int32_t art_id = req.route_i32("id").value_or(0);
        auto conn = runtime.pool.acquire(pg::DbClass::PublicRead);
        auto rows = conn.get().query_args("SELECT r.id, r.publication_id, r.revision, rr.license_type, rr.copyright_holder, rr.copyright_year, rr.copy_policy "
            "FROM public.article_publication_rights r "
            "JOIN public.article_revision_rights rr ON rr.article_id = r.article_id AND rr.revision = r.revision "
            "WHERE r.article_id = $1 ORDER BY r.publication_id ASC",
            art_id);
        json::Array arr;
        for (const auto& r : rows.rows) {
            arr.emplace_back(json::obj(
                "snapshotId", r[0].as_i64(),
                "publicationId", r[1].as_i64(),
                "revision", r[2].as_i64(),
                "licenseType", r[3].as_str(),
                "copyrightHolder", r[4].as_str(),
                "copyrightYear", static_cast<std::int64_t>(r[5].as_i32()),
                "copyPolicy", r[6].as_str()));
        }
        return json_ok(json::Value(std::move(arr)));
    }, {RatePolicy::Query});

    // =========================================================================
    // 2. Signed Appearance System (8 admin wire routes + 5 public asset routes)
    // =========================================================================
    add_admin_route(router, runtime, Method::Get, wire::routes::AdminAppearanceState, [&runtime](pg::PgConnection& db, const AuthenticatedActor& admin, const http::Request&) {
        auto cur = db.query("SELECT revision, theme_digest, font_digest FROM public.appearance_activation WHERE singleton");
        auto prev = db.query("SELECT previous_theme_digest, previous_font_digest FROM public.appearance_activation_audit ORDER BY revision DESC LIMIT 1");
        wire::AdminAppearanceState st{
            cur.empty() ? 0 : cur[0][0].as_i64(),
            cur.empty() ? "" : cur[0][1].as_str(),
            cur.empty() ? "" : cur[0][2].as_str(),
            !runtime.capabilities.appearance_root.empty(),
            !prev.empty(),
            prev.empty() ? "" : prev[0][0].as_str(),
            prev.empty() ? "" : prev[0][1].as_str(),
        };
        return aeds_no_store(st, admin.permission_session);
    });

    add_admin_cached_route(router, runtime, Method::Get, wire::routes::AdminAppearanceCatalog, [&runtime](const AuthenticatedActor& admin, const http::Request&) {
        auto pkgs_ptr = scan_appearance_catalog_cached(runtime, true);
        const auto& pkgs = *pkgs_ptr;
        auto w = wire::Writer::for_aeds_frame();
        w.i32(static_cast<std::int32_t>(pkgs.size()));
        for (const auto& p : pkgs) {
            w.text(p.id, wire::limits::AdminAppearanceIdBytes)
             .text(p.version, wire::limits::AdminAppearanceVersionBytes)
             .text(p.digest, wire::limits::AdminAppearanceDigestBytes)
             .boolean(p.is_font);
        }
        auto resp = http::Response::aeds_owned(wire::Aeds::seal_writer(std::move(w), wire::FrameType::AdminAppearanceCatalog));
        resp.set_no_store();
        resp.set_header(wire::headers::AdminPermissionSession, admin.permission_session);
        return resp;
    });

    add_admin_route(router, runtime, Method::Get, wire::routes::AdminAppearanceHistory, [](pg::PgConnection& db, const AuthenticatedActor& admin, const http::Request& req) {
        std::int64_t before = parse_int<std::int64_t>(req.query_bounded("before", 19).value_or("")).value_or(0);
        std::size_t page_limit = wire::limits::AdminAppearanceHistoryPageSize;
        if (auto lq = req.query_bounded("limit", 8); lq && !lq->empty()) {
            auto lv = parse_int<std::int64_t>(*lq);
            if (!lv || *lv < 1 || *lv > static_cast<std::int64_t>(wire::limits::AdminAppearanceHistoryMaximumItems)) {
                throw BusinessError(Rejection::Invalid, "Invalid appearance history limit.");
            }
            page_limit = static_cast<std::size_t>(*lv);
        }
        auto rows = db.query_args("SELECT a.revision, a.happened_at, ap.name, a.rollback, a.previous_theme_digest, a.previous_font_digest, a.theme_digest, a.font_digest "
            "FROM public.appearance_activation_audit a JOIN public.blog_user ap ON ap.id = a.principal_id "
            "WHERE ($1 = 0 OR a.revision < $1) ORDER BY a.revision DESC LIMIT $2",
            before, static_cast<std::int32_t>(page_limit + 1));
        bool has_more = rows.row_count() > page_limit;
        std::size_t cnt = std::min<std::size_t>(page_limit, rows.row_count());
        std::int64_t next_before = (has_more && cnt > 0) ? rows[cnt - 1][0].as_i64() : 0;
        auto w = wire::Writer::for_aeds_frame();
        w.i64(next_before).i32(static_cast<std::int32_t>(cnt));
        for (std::size_t i = 0; i < cnt; ++i) {
            const auto& r = rows[i];
            w.i64(r[0].as_i64()).i64(r[1].as_unix_ms()).text(r[2].as_str(), wire::limits::AdminHandleBytes)
             .boolean(r[3].as_bool()).text(r[4].as_str(), 64).text(r[5].as_str(), 64)
             .text(r[6].as_str(), 96).text(r[7].as_str(), 96);
        }
        auto resp = http::Response::aeds_owned(wire::Aeds::seal_writer(std::move(w), wire::FrameType::AdminAppearanceHistory));
        resp.set_no_store();
        resp.set_header(wire::headers::AdminPermissionSession, admin.permission_session);
        return resp;
    });

    router.add(Method::Get, wire::routes::AdminAppearanceFontDetail, [&runtime](const http::Request& req) {
        auto dig = req.query_bounded("digest", 96).value_or("");
        std::string perm_session;
        {
            auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
            auto admin = runtime.require_admin(conn.get(), req, false);
            perm_session = std::move(admin.permission_session);
        } // Release DB connection BEFORE disk ZIP/ML-DSA-65 catalog scan!
        for (const auto& p : *scan_appearance_catalog_cached(runtime, true)) {
            if (p.is_font && p.digest == dig) {
                wire::AdminAppearanceFontDetail det{
                    p.id, p.version, p.digest, p.name, p.family, p.license_name, p.license_text,
                    p.face_weight, p.face_style, p.woff2_digest.empty() ? p.digest : p.woff2_digest,
                    static_cast<std::int32_t>(p.woff2_bytes.size()), p.unicode_range,
                    p.source_kind, p.source_package, p.source_version, p.source_upstream
                };
                return aeds_no_store(det, perm_session);
            }
        }
        throw BusinessError(Rejection::NotFound, "Appearance font package not found.");
    }, {RatePolicy::Query, true});

    add_admin_pow_route(router, runtime, wire::routes::AdminAppearancePow, "admin-appearance");
    add_admin_step_up_ceremony<AdminStepUpAction::ActivateAppearance, wire::AdminAppearanceCommand,
                               wire::limits::AdminAppearanceCommandFrameBytes>(
        router, runtime, wire::routes::AdminAppearanceStepUpBegin, wire::routes::AdminAppearanceStepUpComplete);

    router.add(Method::Post, wire::routes::AdminAppearanceApply, [&runtime](const http::Request& req) {
        auto cmd = wire::Aeds::decode_record<wire::AdminAppearanceCommand>(
            req.require_aeds_body(wire::limits::AdminAppearanceCommandFrameBytes),
            wire::limits::AdminAppearanceCommandFrameBytes);
        if ((!cmd.theme.empty() && !is_lower_hex(cmd.theme, 96)) || (!cmd.font.empty() && !is_lower_hex(cmd.font, 96))) {
            throw BusinessError(Rejection::Invalid, "Invalid appearance package digest.");
        }
        auto fp = crypto::Sha384::hash(wire::Aeds::encode_record(cmd));
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto admin = runtime.require_admin(conn.get(), req, true);
        bool need_proof = false;

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            if (!runtime.consume_admin_step_up_proof(db, admin, AdminStepUpAction::ActivateAppearance,
                                                     req.header(wire::headers::MfaProof), fp)) {
                need_proof = true;
                return;
            }
            runtime.verify_and_consume_scoped_pow(db, req, std::format("admin-appearance:{}", admin.uuid.to_string()));
            auto cur = db.query("SELECT revision, theme_digest, font_digest FROM public.appearance_activation WHERE singleton FOR UPDATE");
            auto [cur_rev, prev_t, prev_f] = cur[0].unpack<std::int64_t, std::string, std::string>();
            if (cur_rev != cmd.expected_revision || prev_t != cmd.current_theme || prev_f != cmd.current_font) {
                throw BusinessError(Rejection::Conflict, "Appearance state changed concurrently.");
            }
            std::int64_t next_rev = cur_rev + 1;
            db.execute_args("UPDATE public.appearance_activation SET revision = $1, theme_digest = $2, font_digest = $3 WHERE singleton",
                            next_rev, cmd.theme, cmd.font);
            db.execute_args(
                "INSERT INTO public.appearance_activation_audit "
                "(revision, principal_id, rollback, previous_theme_digest, previous_font_digest, theme_digest, font_digest, happened_at) "
                "VALUES ($1, $2, $3, $4, $5, $6, $7, pg_catalog.clock_timestamp())",
                next_rev, admin.uuid, cmd.rollback, prev_t, prev_f, cmd.theme, cmd.font);
        });
        if (need_proof) return http::Response::aeds_error(428, "MFA_PROOF_REQUIRED", {}, req.trace_id);
        invalidate_appearance_hot_cache();
        return aeds_empty_no_store(admin.permission_session);
    }, {RatePolicy::Command, true});

    // Public Appearance Asset Serving (5 routes — zero-copy shared_body, TTL-cached active digest, precomputed font digest, ETag 304!)
    auto serve_appearance_css = [&runtime](const http::Request& req, std::string_view expected_digest) -> http::Response {
        auto& st = appearance_hot_state();
        const std::int64_t now_ns = monotonic_ns();
        constexpr std::int64_t kActiveTtlNs = 2'000'000'000LL;
        std::string active;
        bool cache_hit = false;
        if (auto g = st.active_rcu.read_guard(); g && g.get()->active_checked_ns > 0 &&
            (now_ns - g.get()->active_checked_ns) < kActiveTtlNs) {
            active = g.get()->active_theme_digest;
            cache_hit = true;
        }
        if (!cache_hit) {
            {
                auto conn = runtime.pool.acquire(pg::DbClass::PublicRead);
                auto cur = conn.get().query("SELECT theme_digest FROM public.appearance_activation WHERE singleton");
                active = cur.empty() ? "" : cur[0][0].as_str();
            }
            std::lock_guard wlk(st.writer_mu);
            auto next = std::make_shared<AppearanceActiveSnapshot>(AppearanceActiveSnapshot{active, now_ns});
            st.canonical_active = next;
            st.active_rcu.store(std::move(next));
        }
        if (active.empty() || (!expected_digest.empty() && active != expected_digest)) {
            auto r = http::Response::bytes_owned({}, "text/css; charset=utf-8", expected_digest.empty() ? 200 : 404);
            r.set_header("Cache-Control", expected_digest.empty() ? "public, max-age=60" : "no-store");
            return r;
        }
        const std::string etag = std::format("\"{}\"", active);
        if (const auto inm = req.header("if-none-match"); inm && *inm == etag) {
            http::Response r;
            r.status = 304;
            r.set_header("ETag", etag);
            r.set_header("Cache-Control", expected_digest.empty() ? "public, max-age=60" : "public, max-age=31536000, immutable");
            r.allow_dynamic_gzip = false;
            return r;
        }
        auto catalog = scan_appearance_catalog_cached(runtime, false);
        for (const auto& p : *catalog) {
            if (!p.is_font && p.digest == active) {
                http::Response r;
                r.status = 200;
                r.set_content_type("text/css; charset=utf-8");
                r.shared_body = std::span<const std::uint8_t>(
                    reinterpret_cast<const std::uint8_t*>(p.css_content.data()), p.css_content.size());
                r.lifetime_guard = std::move(catalog);
                r.set_header("Cache-Control", expected_digest.empty() ? "public, max-age=60" : "public, max-age=31536000, immutable");
                r.set_header("ETag", etag);
                return r;
            }
        }
        return http::Response::text("Not found.", 404);
    };

    auto serve_appearance_font = [&runtime](const http::Request& req, std::string_view expected_digest) -> http::Response {
        if (!is_lower_hex(expected_digest, 96)) return http::Response::text("Not found.", 404);
        const std::string etag = std::format("\"{}\"", expected_digest);
        if (const auto inm = req.header("if-none-match"); inm && *inm == etag) {
            http::Response r;
            r.status = 304;
            r.set_header("ETag", etag);
            r.set_header("Cache-Control", "public, max-age=31536000, immutable");
            r.allow_dynamic_gzip = false;
            return r;
        }
        auto catalog = scan_appearance_catalog_cached(runtime, false);
        for (const auto& p : *catalog) {
            if (p.is_font && (p.digest == expected_digest || (!p.woff2_digest.empty() && p.woff2_digest == expected_digest))) {
                http::Response r;
                r.status = 200;
                r.set_content_type("font/woff2");
                r.shared_body = p.woff2_bytes;
                r.lifetime_guard = std::move(catalog);
                r.set_header("Cache-Control", "public, max-age=31536000, immutable");
                r.set_header("ETag", etag);
                r.allow_dynamic_gzip = false;
                return r;
            }
        }
        return http::Response::text("Not found.", 404);
    };

    router.add(Method::Get, "/site-appearance/current.css", [serve_appearance_css](const http::Request& req) {
        return serve_appearance_css(req, "");
    }, {RatePolicy::Query});
    router.add(Method::Get, "/site-appearance/{digest}.css", [serve_appearance_css](const http::Request& req) {
        return serve_appearance_css(req, req.route_param("digest").value_or(""));
    }, {RatePolicy::Query});
    router.add(Method::Get, "/site-appearance/{rev:long}/{digest}.css", [serve_appearance_css](const http::Request& req) {
        return serve_appearance_css(req, req.route_param("digest").value_or(""));
    }, {RatePolicy::Query});
    router.add(Method::Get, "/site-appearance/font/{digest}.woff2", [serve_appearance_font](const http::Request& req) {
        return serve_appearance_font(req, req.route_param("digest").value_or(""));
    }, {RatePolicy::Query});
    router.add(Method::Get, "/site-appearance/font/{rev:long}/{digest}.woff2", [serve_appearance_font](const http::Request& req) {
        return serve_appearance_font(req, req.route_param("digest").value_or(""));
    }, {RatePolicy::Query});

    // =========================================================================
    // 3. Author Sandboxed Plugin Preview Endpoint (POST /api/v2/authoring/draft/{id:int}/plugin-preview.md)
    // =========================================================================
    struct PluginConsentEntry {
        Uuid admin_id;
        std::int64_t generation = 0;
        std::array<std::uint8_t, 48> session_digest{};
        std::int32_t article_id = 0;
        std::int64_t revision = 0;
        std::int64_t expires_ms = 0;
    };
    struct PluginConsentStore {
        std::mutex mu;
        std::unordered_map<std::string, PluginConsentEntry> entries;
    };
    auto consent_store = std::make_shared<PluginConsentStore>();

    router.add(Method::Post, "/api/v2/authoring/draft/{id:int}/plugin-preview.md", [&runtime, consent_store](const http::Request& req) {
        std::int32_t art_id = req.route_i32("id").value_or(0);
        if (art_id <= 0) throw BusinessError(Rejection::NotFound, "Draft not found.");
        runtime.precheck_admin_request(req);

        auto rev_q = req.query_bounded("revision", 19);
        std::optional<std::int64_t> req_rev;
        if (rev_q && !rev_q->empty()) {
            req_rev = parse_int<std::int64_t>(*rev_q);
            if (!req_rev || *req_rev <= 0) throw BusinessError(Rejection::Invalid, "Invalid plugin preview revision.");
        }

        AuthenticatedActor admin{};
        std::string markdown_body;
        std::int64_t effective_rev = 0;
        {
            // Release PgPool::Lease immediately after fetching draft text — never pin a DB slot across disk I/O or 4s plugin subprocess!
            auto conn = runtime.pool.acquire(pg::DbClass::AuthSession);
            admin = runtime.require_admin(conn.get(), req, false);
            bool found = false;
            if (req_rev) {
                (void)conn.get().query_each_args("SELECT r.revision, r.body FROM public.article a "
                    "JOIN public.article_revision r ON r.article_id = a.id AND r.revision = $3 "
                    "WHERE a.id = $1 AND a.owner_id = $2 AND NOT a.deleted",
                    [&](const pg::PgRowView& rv) {
                        if (found) return;
                        effective_rev = rv.as_i64(0);
                        markdown_body = rv.as_str(1);
                        found = true;
                    },
                    art_id, admin.uuid, *req_rev);
                if (!found) throw BusinessError(Rejection::NotFound, "Draft revision not found.");
            } else {
                (void)conn.get().query_each_args("SELECT revision, body FROM public.article WHERE id = $1 AND owner_id = $2 AND NOT deleted",
                    [&](const pg::PgRowView& rv) {
                        if (found) return;
                        effective_rev = rv.as_i64(0);
                        markdown_body = rv.as_str(1);
                        found = true;
                    },
                    art_id, admin.uuid);
                if (!found) throw BusinessError(Rejection::NotFound, "Draft not found.");
            }
        }

        std::string plugin_id = std::string(req.query_bounded("pluginId", 128).value_or(runtime.capabilities.author_plugin_preview_id));
        if (plugin_id.empty()) plugin_id = "fsus.markdown-preview";
        std::string plugin_version = "1.0.0";
        std::string script_src;
        if (!runtime.capabilities.platform_plugin_root.empty()) {
            try {
                auto pdir = sys::DirFd::open_dir(runtime.capabilities.platform_plugin_root, false, false);
                std::string rel = plugin_id + ".mjs";
                if (pdir.stat_no_follow(rel).exists) {
                    auto b = pdir.open_readonly_no_follow(rel).read_all(256 * 1024);
                    script_src.assign(reinterpret_cast<const char*>(b.data()), b.size());
                }
            } catch (...) {}
        }
        std::string plugin_digest = to_lower_hex(crypto::Sha384::hash(
            script_src.empty() ? std::string_view("fsus-builtin-preview-v1") : std::string_view(script_src)));

        auto add_security_headers = [](http::Response& resp) {
            resp.set_header("Cache-Control", "private, no-store");
            resp.set_header("X-Content-Type-Options", "nosniff");
            resp.set_header("Cross-Origin-Resource-Policy", "same-origin");
            resp.set_header("Referrer-Policy", "no-referrer");
        };

        auto consent_q = req.query_bounded("consent", 8);
        if (consent_q && *consent_q == "1") {
            std::array<std::uint8_t, 32> rnd{};
            crypto::fill_random(rnd);
            std::string tok = to_lower_hex(rnd);
            const std::int64_t now_ms = unix_ms_now();
            {
                std::lock_guard lk(consent_store->mu);
                for (auto it = consent_store->entries.begin(); it != consent_store->entries.end(); ) {
                    if (it->second.expires_ms <= now_ms) it = consent_store->entries.erase(it);
                    else ++it;
                }
                if (consent_store->entries.size() >= 1024) consent_store->entries.clear();
                consent_store->entries.emplace(tok, PluginConsentEntry{
                    admin.uuid, admin.generation, admin.token_digest, art_id, effective_rev, now_ms + 90'000LL
                });
            }
            http::Response resp;
            resp.status = 204;
            add_security_headers(resp);
            resp.set_header("X-Fsus-Plugin-Consent", tok);
            resp.set_header("X-Fsus-Plugin-Id", plugin_id);
            resp.set_header("X-Fsus-Plugin-Version", plugin_version);
            resp.set_header("X-Fsus-Plugin-Digest", plugin_digest);
            return resp;
        }
        if (consent_q && *consent_q == "0") {
            auto tok_h = req.header("X-Fsus-Plugin-Consent");
            if (!tok_h || !is_lower_hex(*tok_h, 64)) throw BusinessError(Rejection::Invalid, "Invalid plugin consent token.");
            {
                std::lock_guard lk(consent_store->mu);
                auto it = consent_store->entries.find(std::string(*tok_h));
                if (it != consent_store->entries.end() && it->second.admin_id == admin.uuid &&
                    it->second.article_id == art_id && it->second.revision == effective_rev) {
                    consent_store->entries.erase(it);
                }
            }
            http::Response resp;
            resp.status = 204;
            add_security_headers(resp);
            return resp;
        }

        // Execute phase: validate & single-use consume X-Fsus-Plugin-Consent when ?revision= or header is supplied
        auto tok_h = req.header("X-Fsus-Plugin-Consent");
        if (req_rev.has_value() || tok_h.has_value()) {
            if (!tok_h || !is_lower_hex(*tok_h, 64)) throw BusinessError(Rejection::Forbidden, "Plugin preview consent is required.");
            const std::int64_t now_ms = unix_ms_now();
            bool valid = false;
            {
                std::lock_guard lk(consent_store->mu);
                auto it = consent_store->entries.find(std::string(*tok_h));
                if (it != consent_store->entries.end()) {
                    const auto& e = it->second;
                    if (e.expires_ms > now_ms && e.admin_id == admin.uuid && e.generation == admin.generation &&
                        crypto::fixed_time_equals(e.session_digest, admin.token_digest) &&
                        e.article_id == art_id && e.revision == effective_rev) {
                        valid = true;
                    }
                    consent_store->entries.erase(it);
                }
            }
            if (!valid) throw BusinessError(Rejection::Forbidden, "Plugin preview consent expired or invalid.");
        }

        if (script_src.empty() && !req.body.empty() && req.body.size() <= 256 * 1024) {
            script_src.assign(reinterpret_cast<const char*>(req.body.data()), req.body.size());
        }
        std::vector<std::uint8_t> out_md;
        if (script_src.empty()) {
            out_md.assign(markdown_body.begin(), markdown_body.end());
        } else {
            std::string req_str = json::stringify(json::obj(
                "id", plugin_id,
                "source", script_src,
                "markdown", markdown_body,
                "timeoutMs", std::int64_t{200}));
            std::vector<std::uint8_t> stdin_b(req_str.begin(), req_str.end());

            std::string worker_exe = sys::resolve_sibling_executable("fsusblog-plugin-worker");
            if (!worker_exe.empty()) {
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
        }
        if (out_md.size() > 16384) {
            std::size_t cap = 16384;
            while (cap > 0 && (out_md[cap] & 0xC0u) == 0x80u) --cap;
            out_md.resize(cap);
        }
        auto resp = http::Response::bytes_owned(std::move(out_md), "text/plain; charset=utf-8", 200);
        add_security_headers(resp);
        return resp;
    }, {RatePolicy::Command, true});
}

} // namespace fsus::server
