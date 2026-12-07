module fsus.server.domains;

import std;
import fsus.types;
import fsus.resources;
import fsus.sys;
import fsus.secure_mem;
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

constexpr std::string_view kAnonSchemeId = "fsus.anonymous.comment.mldsa65.v1";
constexpr std::string_view kAnonCredCtx = "fsus:anon-cred:v1";
constexpr std::string_view kAnonMgmtCtx = "fsus:anon-mgmt:v1";
constexpr std::string_view kAnonIssuerEnvelopeAad = "fsus:anon-issuer:v3";

void reject_credentials_on_anonymous_surface(const http::Request& req) {
    if (req.header("Cookie").has_value() || req.header("Authorization").has_value()) {
        throw BusinessError(Rejection::Invalid, "Anonymous endpoints strictly forbid session cookies or Authorization headers.");
    }
}

[[nodiscard]] bool is_valid_hex_range(std::string_view s, std::size_t min_len, std::size_t max_len) noexcept {
    if (s.size() < min_len || s.size() > max_len || (s.size() & 1u) != 0) return false;
    for (char c : s) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) return false;
    }
    return true;
}

[[nodiscard]] std::optional<std::vector<std::uint8_t>> decode_sig_hex_or_b64(
    const json::Value& doc,
    std::string_view hex_field,
    std::string_view b64_field) {
    if (const auto* b = doc.find(b64_field); b && b->is_string() && !b->as_str().empty()) {
        auto raw = base64url_decode(b->as_str());
        if (raw && raw->size() == pqc::kMlDsa65SigBytes) return raw;
    }
    if (const auto* h = doc.find(hex_field); h && h->is_string() && !h->as_str().empty()) {
        auto raw = from_hex(h->as_str(), false);
        if (raw && raw->size() == pqc::kMlDsa65SigBytes) return raw;
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<std::string> decode_mldsa65_pk_as_lower_hex(const json::Value& doc) {
    if (const auto* b = doc.find("managementPublicKeyB64"); b && b->is_string() && !b->as_str().empty()) {
        auto raw = base64url_decode(b->as_str());
        if (raw && raw->size() == pqc::kMlDsa65PkBytes) return to_lower_hex(*raw);
        return std::nullopt;
    }
    if (const auto* h = doc.find("managementPublicKeyHex"); h && h->is_string() && !h->as_str().empty()) {
        auto raw = from_hex(h->as_str(), false);
        if (raw && raw->size() == pqc::kMlDsa65PkBytes) return to_lower_hex(*raw);
        return std::nullopt;
    }
    return std::nullopt;
}

struct PqAnonIssuerRecord {
    std::string key_id;
    std::array<std::uint8_t, pqc::kMlDsa65PkBytes> pk{};
    std::string pk_b64url;
    std::string pub_hash_hex;
    std::unique_ptr<pqc::MlDsa65SigningContext> sign_ctx;
    std::unique_ptr<pqc::MlDsa65VerifyContext> verify_ctx;
    std::vector<std::uint8_t> public_frame;
    std::vector<std::uint8_t> circuit_frame;
};

void prepare_pq_issuer_frame(
    PqAnonIssuerRecord& record,
    std::int32_t mix_window_ms,
    std::int32_t mix_min_batch,
    std::int32_t epoch = 1,
    std::string_view scheme_id = kAnonSchemeId) {
    auto dig = crypto::Sha384::hash(record.pk);
    record.pub_hash_hex = to_lower_hex(dig);
    record.pk_b64url = base64url_encode(record.pk);
    record.public_frame = aeds_json_resp(json::obj(
        "keyId", record.key_id,
        "scheme", std::string(kAnonSchemeId),
        "algorithm", "ML_DSA_65",
        "hashAlgorithm", "SHA-384",
        "publicKeyB64", record.pk_b64url,
        "publicKeyBytes", static_cast<std::int64_t>(pqc::kMlDsa65PkBytes),
        "signatureBytes", static_cast<std::int64_t>(pqc::kMlDsa65SigBytes),
        "issuerPublicKeyHash", record.pub_hash_hex,
        "mixWindowMs", static_cast<std::int64_t>(mix_window_ms),
        "mixMinBatch", static_cast<std::int64_t>(mix_min_batch))).owned_body;
    record.circuit_frame = aeds_json_resp(json::obj(
        "epoch", static_cast<std::int64_t>(epoch),
        "schemeId", std::string(scheme_id),
        "circuitId", std::string(scheme_id),
        "proofSystem", "ML-DSA-65-Mixed",
        "signatureAlgorithm", "ML_DSA_65",
        "hashAlgorithm", "SHA-384",
        "mixWindowMs", static_cast<std::int64_t>(mix_window_ms),
        "mixMinBatch", static_cast<std::int64_t>(mix_min_batch),
        "specJson", std::string(resources::zk_comment_v5_circuit_json()))).owned_body;
}

[[nodiscard]] std::shared_ptr<const PqAnonIssuerRecord> load_pq_issuer(
    const ServerRuntimeContext& runtime,
    pg::PgConnection& db) {
    std::shared_ptr<PqAnonIssuerRecord> loaded;
    std::int32_t active_epoch = 1;
    std::string active_scheme(kAnonSchemeId);
    std::int32_t active_window = runtime.capabilities.anon_mix_window_ms;
    std::int32_t active_batch = runtime.capabilities.anon_mix_min_batch;
    const std::array<pg::PgPipelineItem, 2> pipe = {{
        {
            "SELECT key_id, public_key, public_key_digest, sealed_private_key "
            "FROM public.v1_anon_issuer_key WHERE active ORDER BY created_at DESC LIMIT 1",
            {},
            [&](const pg::PgRowView& row) {
                auto pk_bytes = row.as_bytes(1);
                auto dig_bytes = row.as_bytes(2);
                auto sealed_sk = row.as_bytes(3);
                if (pk_bytes.size() != pqc::kMlDsa65PkBytes || dig_bytes.size() != 48 || sealed_sk.empty()) {
                    throw PublicUnavailableError();
                }
                auto opened = runtime.open_secret_envelope(sealed_sk, kAnonIssuerEnvelopeAad);
                if (!opened || opened->size() != pqc::kMlDsa65SkBytes) {
                    throw PublicUnavailableError();
                }
                auto record = std::make_shared<PqAnonIssuerRecord>();
                record->key_id = row.as_str(0);
                std::memcpy(record->pk.data(), pk_bytes.data(), pqc::kMlDsa65PkBytes);
                record->sign_ctx = std::make_unique<pqc::MlDsa65SigningContext>();
                const bool sk_ok = record->sign_ctx->init_from_sk(
                    std::span<const std::uint8_t, pqc::kMlDsa65SkBytes>(opened->data(), pqc::kMlDsa65SkBytes));
                sec::secure_zero(*opened);
                record->verify_ctx = std::make_unique<pqc::MlDsa65VerifyContext>();
                const bool pk_ok = record->verify_ctx->init_from_pk(record->pk);
                if (!sk_ok || !pk_ok) throw PublicUnavailableError();
                loaded = std::move(record);
            },
            false,
        },
        {
            "SELECT epoch, scheme_id, mix_window_ms, mix_min_batch FROM public.v1_anon_credential_epoch WHERE active ORDER BY epoch DESC LIMIT 1",
            {},
            [&](const pg::PgRowView& row) {
                active_epoch = row.as_i32(0);
                active_scheme = row.as_str(1);
                active_window = row.as_i32(2);
                active_batch = row.as_i32(3);
            },
            false,
        },
    }};
    (void)db.execute_pipeline(pipe);
    if (loaded) {
        prepare_pq_issuer_frame(*loaded, active_window, active_batch, active_epoch, active_scheme);
    }
    return loaded;
}

std::shared_ptr<const PqAnonIssuerRecord> initialize_pq_issuer(
    ServerRuntimeContext& runtime,
    pg::PgConnection& db) {
    auto kp = pqc::ml_dsa_65_keygen();
    auto record = std::make_shared<PqAnonIssuerRecord>();
    record->key_id = "mldsa65-anon-v1";
    record->pk = kp.pk;
    auto pk_dig = crypto::Sha384::hash(kp.pk);
    auto sealed_sk = runtime.seal_secret_envelope(kp.sk.cspan(), kAnonIssuerEnvelopeAad);
    record->sign_ctx = std::make_unique<pqc::MlDsa65SigningContext>();
    record->verify_ctx = std::make_unique<pqc::MlDsa65VerifyContext>();
    if (!record->sign_ctx->init_from_sk(kp.sk.cspan()) || !record->verify_ctx->init_from_pk(kp.pk)) {
        throw PublicUnavailableError();
    }
    kp.sk.wipe();

    const std::string init_root = to_lower_hex(crypto::Sha384::hash("fsus.anonymous.comment.mldsa65.v1:genesis-root"));
    const std::string salt_hex = to_lower_hex(crypto::random_bytes(48));

    const bool inserted = runtime.lease.run_protected_on(db, [&](pg::PgConnection& txdb) {
        const auto rows = txdb.execute_args(
            "INSERT INTO public.v1_anon_issuer_key (key_id, algorithm, public_key, public_key_digest, sealed_private_key, active) "
            "VALUES ($1, 'ML_DSA_65', $2, $3, $4, true) ON CONFLICT (key_id) DO NOTHING",
            record->key_id,
            std::span<const std::uint8_t>(record->pk),
            std::span<const std::uint8_t>(pk_dig),
            sealed_sk);

        txdb.execute_args(
            "INSERT INTO public.v1_anon_credential_epoch (epoch, scheme_id, spec_json, salt_hex, mix_window_ms, mix_min_batch, expires_at, active) "
            "VALUES (1, $1, $2, $3, $4, $5, pg_catalog.clock_timestamp() + interval '90 days', true) ON CONFLICT (epoch) DO NOTHING",
            kAnonSchemeId,
            resources::zk_comment_v5_circuit_json(),
            salt_hex,
            runtime.capabilities.anon_mix_window_ms,
            runtime.capabilities.anon_mix_min_batch);

        std::array<pg::PgParam, 1> rp = {pg::PgParam::text(init_root)};
        if (!txdb.scalar("SELECT 1 FROM public.v1_anon_identity_root WHERE epoch = 1 LIMIT 1")) {
            txdb.execute("INSERT INTO public.v1_anon_identity_root (epoch, root_hex, member_count, status) VALUES (1, $1, 0, 'active')", rp);
        }
        txdb.execute_args(
            "INSERT INTO public.v1_anon_revocation_accumulator (epoch, version, root_hex, payload) "
            "VALUES (1, 0, $1, $2) ON CONFLICT (epoch, version) DO NOTHING",
            init_root, as_bytes("{}"));
        return rows == 1;
    });

    if (inserted) {
        prepare_pq_issuer_frame(*record, runtime.capabilities.anon_mix_window_ms, runtime.capabilities.anon_mix_min_batch);
        return record;
    }

    auto persisted = load_pq_issuer(runtime, db);
    if (!persisted) throw PublicUnavailableError();
    return persisted;
}

std::shared_ptr<const PqAnonIssuerRecord> ensure_pq_issuer(
    ServerRuntimeContext& runtime,
    pg::PgConnection* db = nullptr) {
    struct CachedIssuer {
        Uuid instance_id{};
        std::shared_ptr<const PqAnonIssuerRecord> record;
    };
    struct CacheSlot {
        WaitFreeStripedRcu<CachedIssuer, 16, 8> rcu;
        std::mutex writer_mu;
        std::shared_ptr<const CachedIssuer> canonical;
    };
    static CacheSlot cache;
    // Strictly wait-free fast path (0 locks on every anonymous credential verification!)
    if (auto g = cache.rcu.read_guard(); g && g.get()->record && g.get()->instance_id == runtime.instance_id) {
        return g.get()->record;
    }

    std::optional<pg::PgPool::Lease> conn;
    if (!db) {
        conn.emplace(runtime.pool.acquire(pg::DbClass::PublicRead));
        db = &conn->get();
    }
    std::lock_guard lk(cache.writer_mu);
    if (cache.canonical && cache.canonical->record && cache.canonical->instance_id == runtime.instance_id) {
        return cache.canonical->record;
    }

    auto record = load_pq_issuer(runtime, *db);
    if (!record) record = initialize_pq_issuer(runtime, *db);
    auto entry = std::make_shared<CachedIssuer>(CachedIssuer{runtime.instance_id, record});
    cache.canonical = entry;
    cache.rcu.store(std::move(entry));
    return record;
}

struct QueuedMixItem {
    std::int64_t queue_id = 0;
    std::array<std::uint8_t, 48> claim_tag_digest{};
    std::int32_t epoch = 1;
    std::string ticket_message;
    bool is_cover = false;
};

// Atomically drain, pad with dummy cover traffic, CSPRNG-shuffle, ML-DSA-65 sign (OUTSIDE DB tx!),
// and release into v1_anon_mix_released_ticket (which holds ZERO user_id column!).
std::size_t flush_anon_mix_pool_if_due(
    ServerRuntimeContext& runtime,
    pg::PgConnection& db,
    const PqAnonIssuerRecord& issuer,
    bool force_if_window_elapsed = true) {
    const std::int32_t min_batch = std::max<std::int32_t>(1, runtime.capabilities.anon_mix_min_batch);
    const std::int32_t window_ms = std::max<std::int32_t>(0, runtime.capabilities.anon_mix_window_ms);

    // Single-flight flush guard ensures zero duplicate signing while allowing ML-DSA-65 signing completely outside DB tx!
    static std::atomic<bool> mix_flushing{false};
    bool expected = false;
    if (!mix_flushing.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        return 0;
    }
    struct FlushGuard {
        std::atomic<bool>& flag;
        ~FlushGuard() { flag.store(false, std::memory_order_release); }
    } guard{mix_flushing};

    // Fast-path non-transactional probe: avoid opening a write transaction on every
    // collect poll when v1_anon_mix_queue is empty or not yet due for flush!
    static std::atomic<std::int64_t> last_cleanup_ns{0};
    constexpr std::int64_t kCleanupIntervalNs = 30'000'000'000LL;
    auto should_cleanup_expired = [&]() noexcept -> bool {
        const std::int64_t now = monotonic_ns();
        std::int64_t prev = last_cleanup_ns.load(std::memory_order_relaxed);
        if (prev != 0 && (now - prev) < kCleanupIntervalNs) return false;
        return last_cleanup_ns.compare_exchange_strong(prev, now, std::memory_order_relaxed);
    };

    constexpr std::string_view kQueueStatsSql =
        "SELECT COUNT(*), "
        "       COALESCE(EXTRACT(EPOCH FROM (pg_catalog.clock_timestamp() - MIN(enqueued_at))) * 1000.0, 0)::bigint "
        "FROM public.v1_anon_mix_queue";
    {
        auto pre_stats = db.query(kQueueStatsSql);
        const std::int64_t pending = pre_stats.empty() ? 0 : pre_stats[0][0].as_i64(0);
        const std::int64_t oldest_ms = pre_stats.empty() ? 0 : pre_stats[0][1].as_i64(0);
        const bool pre_due = pending > 0 &&
                             ((window_ms == 0) || (pending >= min_batch) ||
                              (force_if_window_elapsed && oldest_ms >= window_ms));
        if (!pre_due) {
            if (should_cleanup_expired()) {
                runtime.lease.run_protected_on(db, [&](pg::PgConnection& txdb) {
                    txdb.execute("DELETE FROM public.v1_anon_mix_released_ticket WHERE expires_at <= pg_catalog.clock_timestamp()");
                });
            }
            return 0;
        }
    }

    // Phase 1: Snapshot queued rows (read-only, NO open tx or row lock during batch ML-DSA-65 signing!).
    auto snap_rows = db.query(
        "SELECT id, claim_tag_digest, epoch, ticket_message FROM public.v1_anon_mix_queue ORDER BY id ASC");
    if (snap_rows.empty()) return 0;

    std::vector<QueuedMixItem> batch;
    std::vector<std::int64_t> queue_ids;
    batch.reserve(static_cast<std::size_t>(std::max<std::int64_t>(snap_rows.rows.size(), min_batch)));
    queue_ids.reserve(snap_rows.rows.size());
    for (const auto& r : snap_rows.rows) {
        auto tag_b = r[1].as_bytes();
        if (tag_b.size() != 48) continue;
        QueuedMixItem item{};
        item.queue_id = r[0].as_i64();
        std::memcpy(item.claim_tag_digest.data(), tag_b.data(), 48);
        item.epoch = r[2].as_i32();
        item.ticket_message = r[3].as_str();
        item.is_cover = false;
        queue_ids.push_back(item.queue_id);
        batch.push_back(std::move(item));
    }
    if (queue_ids.empty()) return 0;

    // Phase 2: Cover traffic padding, CSPRNG Fisher-Yates shuffle & parallel ML-DSA-65 signing (0 DB tx held!).
    const std::size_t target_size = (window_ms > 0) ? static_cast<std::size_t>(min_batch) : batch.size();
    while (batch.size() < target_size) {
        QueuedMixItem dummy{};
        crypto::fill_random(dummy.claim_tag_digest);
        dummy.epoch = 1;
        dummy.ticket_message = std::format("fsus:anon-cred:v1:{}:1:{}", issuer.key_id, to_lower_hex(crypto::random_bytes(32)));
        dummy.is_cover = true;
        batch.push_back(std::move(dummy));
    }

    for (std::size_t i = batch.size(); i > 1; --i) {
        auto rb = crypto::random_bytes(8);
        const std::uint64_t rnd = read_u64_le(rb.data());
        const std::size_t j = static_cast<std::size_t>(rnd % i);
        if (j != i - 1) std::swap(batch[i - 1], batch[j]);
    }

    const std::size_t total = batch.size();
    std::vector<std::array<std::uint8_t, pqc::kMlDsa65SigBytes>> sigs(total);
    std::atomic<bool> all_signed{true};
    const std::size_t hw = std::clamp<std::size_t>(std::thread::hardware_concurrency(), 1u, 8u);
    const std::size_t threads = (total >= 4 && hw > 1) ? std::min<std::size_t>(total, hw) : 1u;
    if (threads == 1) {
        for (std::size_t i = 0; i < total; ++i) {
            if (!issuer.sign_ctx->sign_hedged(as_bytes(batch[i].ticket_message), sigs[i], as_bytes(kAnonCredCtx))) {
                all_signed.store(false, std::memory_order_relaxed);
                break;
            }
        }
    } else {
        sys::run_heavy_cpu_batch(total, threads, [&](std::size_t idx) {
            if (!all_signed.load(std::memory_order_relaxed)) return;
            if (!issuer.sign_ctx->sign_hedged(as_bytes(batch[idx].ticket_message), sigs[idx], as_bytes(kAnonCredCtx))) {
                all_signed.store(false, std::memory_order_relaxed);
            }
        });
    }
    if (!all_signed.load(std::memory_order_relaxed)) {
        throw PublicUnavailableError();
    }

    // Phase 3: Ultra-short atomic 1-RTT pipeline tx: DELETE exact snapshotted queue_ids + INSERT released tickets + UPDATE root!
    std::size_t released = 0;
    const bool do_cleanup = should_cleanup_expired();
    constexpr std::string_view kInsertReleasedSql =
        "INSERT INTO public.v1_anon_mix_released_ticket "
        "(claim_tag_digest, epoch, key_id, ticket_message, signature, expires_at) "
        "VALUES ($1, $2, $3, $4, $5, pg_catalog.clock_timestamp() + interval '30 minutes') "
        "ON CONFLICT (claim_tag_digest) DO UPDATE SET "
        "ticket_message = EXCLUDED.ticket_message, signature = EXCLUDED.signature, expires_at = EXCLUDED.expires_at";
    std::deque<std::vector<pg::PgParam>> param_arena;
    std::vector<pg::PgPipelineItem> pipe;
    pipe.reserve(total + 3);

    if (do_cleanup) {
        pipe.push_back({"DELETE FROM public.v1_anon_mix_released_ticket WHERE expires_at <= pg_catalog.clock_timestamp()", {}, {}, true});
    }
    const std::array<pg::PgParam, 1> del_p = {pg::PgParam::i64_array(queue_ids)};
    pipe.push_back({"DELETE FROM public.v1_anon_mix_queue WHERE id = ANY($1::int8[])", del_p, {}, true});

    std::int64_t real_count = 0;
    for (std::size_t i = 0; i < total; ++i) {
        if (batch[i].is_cover) continue; // Discard cover traffic after signing (constant-time cover)
        auto& p = param_arena.emplace_back(std::vector<pg::PgParam>{
            pg::PgParam::bytea_view(batch[i].claim_tag_digest),
            pg::PgParam::i32(batch[i].epoch),
            pg::PgParam::text_view(issuer.key_id),
            pg::PgParam::text_view(batch[i].ticket_message),
            pg::PgParam::bytea_view(sigs[i]),
        });
        pipe.push_back({kInsertReleasedSql, p, {}, true});
        ++real_count;
        ++released;
    }
    std::string new_root;
    if (real_count > 0) {
        new_root = to_lower_hex(crypto::Sha384::hash(
            std::format("anon-root:{}:{}:{}", issuer.pub_hash_hex, unix_ms_now(), real_count)));
        auto& rp = param_arena.emplace_back(std::vector<pg::PgParam>{
            pg::PgParam::text_view(new_root),
            pg::PgParam::i32(static_cast<std::int32_t>(real_count)),
        });
        pipe.push_back({
            "UPDATE public.v1_anon_identity_root SET root_hex = $1, member_count = member_count + $2 "
            "WHERE id = (SELECT id FROM public.v1_anon_identity_root WHERE status = 'active' ORDER BY id DESC LIMIT 1)",
            rp, {}, true,
        });
    }
    runtime.lease.run_protected_pipeline_on(db, pipe);
    return released;
}

// One-time management challenge cache (memory-bounded) for ML-DSA-65 anonymous comment self-management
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

[[nodiscard]] bool verify_anon_mgmt_sig_out_of_pool(
    ServerRuntimeContext& runtime,
    std::int64_t cid,
    std::string_view nonce,
    const json::Value& doc,
    std::string_view extra_msg,
    std::int32_t& out_article_id) {
    auto sig = decode_sig_hex_or_b64(doc, "signatureHex", "signatureB64");
    if (!sig || sig->size() != pqc::kMlDsa65SigBytes) return false;
    std::string pk_hex;
    {
        auto conn = runtime.pool.acquire(pg::DbClass::PublicRead);
        auto rows = conn.get().query_args("SELECT article_id, mgmt_pubkey_hex FROM public.v1_anon_comment_meta WHERE comment_id = $1", cid);
        if (rows.empty()) return false;
        out_article_id = rows[0][0].as_i32();
        pk_hex = rows[0][1].as_str();
    } // Release DB connection BEFORE ML-DSA-65 verification!
    auto pk = from_hex(pk_hex, false);
    if (!pk || pk->size() != pqc::kMlDsa65PkBytes) return false;
    std::string msg = std::format("fsus:anon-mgmt:{}:{}:{}", cid, nonce, extra_msg);
    return pqc::ml_dsa_65_verify(
        std::span<const std::uint8_t, pqc::kMlDsa65PkBytes>(pk->data(), pqc::kMlDsa65PkBytes),
        as_bytes(msg),
        std::span<const std::uint8_t, pqc::kMlDsa65SigBytes>(sig->data(), pqc::kMlDsa65SigBytes),
        as_bytes(kAnonMgmtCtx));
}

} // namespace

void map_v1_zk_comments_endpoints(http::Router& router, ServerRuntimeContext& runtime) {
    using http::Method;
    using http::RatePolicy;

    // =========================================================================
    // 1. Post-Quantum ML-DSA-65 + SHA-384 Mixed Anonymous Credential Infrastructure
    // =========================================================================
    router.add(Method::Get, "/api/binary/anonymous-credential/root", [&runtime](const http::Request&) {
        auto conn = runtime.pool.acquire(pg::DbClass::PublicRead);
        auto issuer = ensure_pq_issuer(runtime, &conn.get());
        std::int32_t root_epoch = 1;
        std::string cred_root;
        std::int32_t member_count = 0;
        std::int64_t rev_ver = 0;
        std::string rev_root;
        const std::array<pg::PgPipelineItem, 2> pipe = {{
            {
                "SELECT epoch, root_hex, member_count FROM public.v1_anon_identity_root WHERE status = 'active' ORDER BY id DESC LIMIT 1",
                {},
                [&](const pg::PgRowView& rv) {
                    root_epoch = rv.as_i32(0);
                    cred_root = rv.as_str(1);
                    member_count = rv.as_i32(2);
                },
                false,
            },
            {
                "SELECT version, root_hex FROM public.v1_anon_revocation_accumulator ORDER BY epoch DESC, version DESC LIMIT 1",
                {},
                [&](const pg::PgRowView& rv) {
                    rev_ver = rv.as_i64(0);
                    rev_root = rv.as_str(1);
                },
                false,
            },
        }};
        (void)conn.get().execute_pipeline(pipe);
        return aeds_json_resp(json::obj(
            "schemeId", std::string(kAnonSchemeId),
            "circuitId", std::string(kAnonSchemeId),
            "algorithm", "ML_DSA_65",
            "hashAlgorithm", "SHA-384",
            "publicInputLayoutVersion", std::int64_t{7},
            "epoch", static_cast<std::int64_t>(root_epoch),
            "credentialRoot", std::move(cred_root),
            "memberCount", static_cast<std::int64_t>(member_count),
            "revocationVersion", rev_ver,
            "revocationRoot", std::move(rev_root),
            "issuerPublicKeyHash", issuer->pub_hash_hex,
            "mixWindowMs", static_cast<std::int64_t>(runtime.capabilities.anon_mix_window_ms),
            "mixMinBatch", static_cast<std::int64_t>(runtime.capabilities.anon_mix_min_batch)));
    }, {RatePolicy::Query});

    router.add(Method::Get, "/api/binary/anonymous-credential/circuit", [&runtime](const http::Request&) {
        auto issuer = ensure_pq_issuer(runtime);
        const std::span<const std::uint8_t> frame = issuer->circuit_frame;
        auto response = http::Response::aeds_shared(std::move(issuer), frame);
        response.set_no_store();
        return response;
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

    auto serve_issuer = [&runtime](const http::Request&) {
        auto issuer = ensure_pq_issuer(runtime);
        const std::span<const std::uint8_t> frame = issuer->public_frame;
        auto response = http::Response::aeds_shared(std::move(issuer), frame);
        response.set_no_store();
        return response;
    };
    router.add(Method::Get, "/api/binary/anonymous-credential/issuer", serve_issuer, {RatePolicy::Query});
    router.add(Method::Get, "/api/binary/anonymous-credential/blind-issuer", serve_issuer, {RatePolicy::Query});

    // Authenticated Phase-1 Enqueue into Batch/Time-Window Mix Pool (atomically DELETEd on release!)
    auto enqueue_mix_credential = [&runtime](const http::Request& req) {
        auto doc = decode_aeds_json_body(req, 32768);
        std::string claim_tag = std::string(doc.str_or("claimTagHex"));
        std::string cred_token = std::string(doc.str_or("credentialTokenHex"));
        std::int32_t epoch = doc.i32_or("epoch", 1);
        for (char& c : claim_tag) if (c >= 'A' && c <= 'F') c = static_cast<char>(c - 'A' + 'a');
        for (char& c : cred_token) if (c >= 'A' && c <= 'F') c = static_cast<char>(c - 'A' + 'a');
        auto claim_tag_bytes = from_hex(claim_tag, true);
        if (!claim_tag_bytes || claim_tag_bytes->size() != 48 || !is_valid_hex_range(cred_token, 64, 128) || epoch <= 0) {
            throw BusinessError(Rejection::Invalid, "Missing or invalid 96-hex claimTagHex or 64..128-hex credentialTokenHex.");
        }

        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto actor = runtime.require_reader(conn.get(), req);
        auto issuer_ptr = ensure_pq_issuer(runtime, &conn.get());
        const std::string ticket_msg = std::format("fsus:anon-cred:v1:{}:{}:{}", issuer_ptr->key_id, epoch, cred_token);

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            auto inserted = db.execute_args(
                "INSERT INTO public.v1_anon_mix_queue (epoch, user_id, ticket_message, claim_tag_digest) "
                "VALUES ($1, $2, $3, $4) ON CONFLICT (claim_tag_digest) DO NOTHING",
                epoch, actor.uuid, ticket_msg, *claim_tag_bytes);
            if (inserted == 0) {
                throw BusinessError(Rejection::Conflict, "Duplicate anonymous credential claim tag.");
            }
        });

        const std::size_t released = flush_anon_mix_pool_if_due(runtime, conn.get(), *issuer_ptr, true);
        return aeds_json_resp(json::obj(
            "queued", true,
            "released", released > 0,
            "keyId", issuer_ptr->key_id,
            "epoch", static_cast<std::int64_t>(epoch),
            "mixWindowMs", static_cast<std::int64_t>(runtime.capabilities.anon_mix_window_ms),
            "mixMinBatch", static_cast<std::int64_t>(runtime.capabilities.anon_mix_min_batch)));
    };
    router.add(Method::Post, "/api/binary/anonymous-credential/request", enqueue_mix_credential, {RatePolicy::Command});
    router.add(Method::Post, "/api/binary/anonymous-credential/blind-issue", enqueue_mix_credential, {RatePolicy::Command});

    // Credential-Free Phase-2 Burn-on-Read Collection (forbids Cookie/Authorization!)
    router.add(Method::Post, "/api/binary/anonymous-credential/collect", [&runtime](const http::Request& req) {
        reject_credentials_on_anonymous_surface(req);
        auto doc = decode_aeds_json_body(req, 16384);
        std::string claim_secret_hex = std::string(doc.str_or("claimSecretHex"));
        auto secret_bytes = from_hex(claim_secret_hex, false);
        if (!secret_bytes || secret_bytes->size() < 32 || secret_bytes->size() > 64) {
            throw BusinessError(Rejection::Invalid, "Invalid claimSecretHex.");
        }
        const auto claim_tag_digest = crypto::Sha384::hash(*secret_bytes);
        sec::secure_zero(*secret_bytes);

        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        auto issuer_ptr = ensure_pq_issuer(runtime, &conn.get());
        (void)flush_anon_mix_pool_if_due(runtime, conn.get(), *issuer_ptr, true);

        bool found = false;
        std::int32_t epoch = 1;
        std::string key_id;
        std::string ticket_message;
        std::vector<std::uint8_t> signature;
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            auto rows = db.query_args(
                "DELETE FROM public.v1_anon_mix_released_ticket "
                "WHERE claim_tag_digest = $1 AND expires_at > pg_catalog.clock_timestamp() "
                "RETURNING epoch, key_id, ticket_message, signature",
                std::span<const std::uint8_t>(claim_tag_digest));
            if (!rows.empty()) {
                found = true;
                epoch = rows[0][0].as_i32();
                key_id = rows[0][1].as_str();
                ticket_message = rows[0][2].as_str();
                signature = rows[0][3].as_bytes();
            }
        });

        if (!found) {
            return aeds_json_resp(json::obj(
                "ready", false,
                "released", false,
                "retryAfterMs", static_cast<std::int64_t>(std::max<std::int32_t>(250, runtime.capabilities.anon_mix_window_ms))));
        }

        return aeds_json_resp(json::obj(
            "ready", true,
            "released", true,
            "epoch", static_cast<std::int64_t>(epoch),
            "keyId", key_id,
            "algorithm", "ML_DSA_65",
            "credentialMessage", ticket_message,
            "credentialSignatureB64", base64url_encode(signature)));
    }, {RatePolicy::Command});

    // =========================================================================
    // 2. Credential-Free Anonymous Comment Ticket & Submission + ML-DSA-65 Management
    // =========================================================================
    router.add(Method::Post, "/api/binary/comment/anonymous-ticket", [&runtime](const http::Request& req) {
        reject_credentials_on_anonymous_surface(req);
        auto doc = decode_aeds_json_body(req, 65536);
        std::int32_t article_id = doc.i32_or("articleId", 0);
        std::string scope = std::string(doc.str_or("scope"));
        std::string nullifier = std::string(doc.str_or("nullifierHash"));
        for (char& c : nullifier) if (c >= 'A' && c <= 'F') c = static_cast<char>(c - 'A' + 'a');
        std::int32_t epoch = doc.i32_or("epoch", 1);

        std::string expected_top = std::format("comment:v1:article:{}:top", article_id);
        std::string expected_thread_prefix = std::format("comment:v1:article:{}:thread:", article_id);
        if (article_id <= 0 || !is_valid_hex_range(nullifier, 96, 96) ||
            (scope != expected_top && !scope.starts_with(expected_thread_prefix))) {
            throw BusinessError(Rejection::Invalid, "Invalid anonymous comment scope or 96-hex SHA-384 nullifier.");
        }

        // Wait-free issuer fetch + ML-DSA-65 cryptographic verification BEFORE acquiring any DB connection!
        auto issuer_ptr = ensure_pq_issuer(runtime, nullptr);
        const auto& issuer = *issuer_ptr;

        std::string cred_msg = std::string(doc.str_or("credentialMessage"));
        auto sig_b = decode_sig_hex_or_b64(doc, "credentialSignatureHex", "credentialSignatureB64");
        if (cred_msg.empty() || !sig_b) {
            throw BusinessError(Rejection::Unauthorized, "Missing ML-DSA-65 anonymous credential or signature.");
        }
        const std::string expected_prefix = std::format("fsus:anon-cred:v1:{}:{}:", issuer.key_id, epoch);
        if (!cred_msg.starts_with(expected_prefix)) {
            throw BusinessError(Rejection::Unauthorized, "Anonymous credential epoch or issuer mismatch.");
        }
        const std::string expected_nullifier = to_lower_hex(crypto::Sha384::hash(
            std::format("fsus:anon-nullifier:{}:{}:{}", epoch, article_id, cred_msg)));
        if (!crypto::fixed_time_equals(as_bytes(nullifier), as_bytes(expected_nullifier))) {
            throw BusinessError(Rejection::Unauthorized, "Anonymous credential nullifier binding mismatch.");
        }
        if (!issuer.verify_ctx->verify(
                as_bytes(cred_msg),
                std::span<const std::uint8_t, pqc::kMlDsa65SigBytes>(sig_b->data(), pqc::kMlDsa65SigBytes),
                as_bytes(kAnonCredCtx))) {
            throw BusinessError(Rejection::Unauthorized, "ML-DSA-65 anonymous credential signature verification failed.");
        }

        {
            auto conn = runtime.pool.acquire(pg::DbClass::PublicRead);
            auto ex_n = conn.get().query_args(
                "SELECT blocked FROM public.v1_anon_nullifier WHERE epoch = $1 AND nullifier_hex = $2 AND article_id = $3",
                epoch, nullifier, article_id);
            if (!ex_n.empty()) {
                if (ex_n[0][0].as_bool()) throw BusinessError(Rejection::Forbidden, "Anonymous credential nullifier is blocked.");
                throw BusinessError(Rejection::Conflict, "Anonymous credential nullifier already used for this article.");
            }
        }

        const std::int64_t exp_ms = unix_ms_now() + 3 * 60 * 1000LL;
        std::string payload = std::format("{}|{}|{}|{}|{}", epoch, article_id, scope, nullifier, exp_ms);
        std::string mac = to_lower_hex(crypto::hmac_sha384(runtime.pow_hmac_key, as_bytes(payload)));
        std::string ticket = base64url_encode(as_bytes(payload)) + "." + mac;

        return aeds_json_resp(json::obj(
            "ticket", ticket,
            "epoch", static_cast<std::int64_t>(epoch),
            "scope", scope,
            "expiresAtUtc", format_iso8601_utc(exp_ms)));
    }, {RatePolicy::Command});

    router.add(Method::Post, "/api/binary/comment/anonymous", [&runtime](const http::Request& req) {
        reject_credentials_on_anonymous_surface(req);
        auto doc = decode_aeds_json_body(req, 65536);
        std::string ticket = std::string(doc.str_or("ticket"));
        std::string body = std::string(doc.str_or("body"));
        std::string display_name = std::string(doc.str_or("displayName", "Anonymous"));
        auto mgmt_pk = decode_mldsa65_pk_as_lower_hex(doc);
        std::int64_t parent_id = doc.i64_or("parentId", 0);

        auto dot = ticket.find('.');
        if (dot == std::string::npos || body.empty() || body.size() > wire::limits::PublicCommentBodyBytes || !mgmt_pk) {
            throw BusinessError(Rejection::Invalid, "Invalid anonymous comment payload or ML-DSA-65 management public key.");
        }
        auto raw_pay = base64url_decode(ticket.substr(0, dot));
        auto sig_b = from_hex(ticket.substr(dot + 1), false);
        if (!raw_pay || !sig_b || sig_b->size() != 48) throw BusinessError(Rejection::Unauthorized, "Malformed anonymous ticket.");
        std::string pay_str(reinterpret_cast<const char*>(raw_pay->data()), raw_pay->size());
        auto exp_mac = crypto::hmac_sha384(runtime.pow_hmac_key, as_bytes(pay_str));
        if (!crypto::fixed_time_equals(*sig_b, exp_mac)) throw BusinessError(Rejection::Unauthorized, "Invalid anonymous ticket signature.");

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
        auto proof_sha = crypto::Sha384::hash(ticket);

        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            // Pipeline nullifier reserve + sequence nextval (+ optional parent lookup) in ONE PG v3 RTT!
            std::int64_t root_id = 0;
            std::int32_t pd = 0;
            bool parent_found = false;
            const std::array<pg::PgParam, 3> p_null = {
                pg::PgParam::i32(epoch), pg::PgParam::text_view(nullifier), pg::PgParam::i32(article_id),
            };
            const std::array<pg::PgParam, 2> p_par = {pg::PgParam::i32(article_id), pg::PgParam::i64(parent_id)};
            std::array<pg::PgPipelineItem, 3> pre_pipe = {{
                {"INSERT INTO public.v1_anon_nullifier (epoch, nullifier_hex, article_id) VALUES ($1, $2, $3) ON CONFLICT DO NOTHING",
                 p_null, {}, true},
                {"SELECT nextval(pg_get_serial_sequence('public.comment', 'id'))",
                 {}, [&](const pg::PgRowView& rv) { if (rv.size() > 0 && !rv.is_null(0)) cid = rv.as_i64(0); }, false},
                {"SELECT root_id, depth FROM public.comment WHERE article_id = $1 AND id = $2 AND moderation_status = 1 AND NOT deleted",
                 p_par,
                 [&](const pg::PgRowView& rv) {
                     if (rv.size() >= 2) { parent_found = true; root_id = rv.as_i64(0); pd = rv.as_i32(1); }
                 }, false},
            }};
            auto pre_aff = db.execute_pipeline(parent_id > 0 ? std::span(pre_pipe) : std::span(pre_pipe).first(2));
            if (pre_aff[0] == 0) {
                throw BusinessError(Rejection::Conflict, "Anonymous nullifier already consumed.");
            }
            if (parent_id > 0 && !parent_found) {
                throw BusinessError(Rejection::NotFound, "Parent comment not available.");
            }

            // Pipeline comment insert + nullifier back-link + anon meta insert in ONE strict-FIFO PG v3 RTT!
            const std::array<pg::PgParam, 4> p_upd_null = {
                pg::PgParam::i64(cid), pg::PgParam::i32(epoch), pg::PgParam::text_view(nullifier), pg::PgParam::i32(article_id),
            };
            const std::array<pg::PgParam, 6> p_meta = {
                pg::PgParam::i32(article_id), pg::PgParam::i64(cid), pg::PgParam::i32(epoch),
                pg::PgParam::text_view(nullifier), pg::PgParam::text_view(*mgmt_pk), pg::PgParam::bytea_view(proof_sha),
            };
            if (parent_id > 0) {
                const std::array<pg::PgParam, 10> p_c = {
                    pg::PgParam::i32(article_id), pg::PgParam::i64(cid), pg::PgParam::i64(parent_id),
                    pg::PgParam::i64(root_id), pg::PgParam::i32(pd), pg::PgParam::i32(pd + 1),
                    pg::PgParam::i16(init_status), pg::PgParam::text_view(body),
                    pg::PgParam::text_view(display_name), pg::PgParam::text_view(scope),
                };
                const std::array<pg::PgPipelineItem, 3> ins_pipe = {{
                    {"INSERT INTO public.comment (article_id, id, parent_id, root_id, parent_depth, reply_to_id, depth, "
                     " moderation_status, deleted, body, author_mode, display_name, display_language, scope_label, created_at) "
                     "VALUES ($1, $2, $3, $4, $5, $3, $6, $7, false, $8, 1, $9, 'zh-CN', $10, pg_catalog.clock_timestamp())",
                     p_c, {}, true},
                    {"UPDATE public.v1_anon_nullifier SET comment_id = $1 WHERE epoch = $2 AND nullifier_hex = $3 AND article_id = $4",
                     p_upd_null, {}, true},
                    {"INSERT INTO public.v1_anon_comment_meta (article_id, comment_id, epoch, nullifier_hex, mgmt_pubkey_hex, proof_sha384) "
                     "VALUES ($1, $2, $3, $4, $5, $6)",
                     p_meta, {}, true},
                }};
                db.execute_pipeline_discard(ins_pipe);
            } else {
                const std::array<pg::PgParam, 6> p_c = {
                    pg::PgParam::i32(article_id), pg::PgParam::i64(cid), pg::PgParam::i16(init_status),
                    pg::PgParam::text_view(body), pg::PgParam::text_view(display_name), pg::PgParam::text_view(scope),
                };
                const std::array<pg::PgPipelineItem, 3> ins_pipe = {{
                    {"INSERT INTO public.comment (article_id, id, parent_id, root_id, parent_depth, reply_to_id, depth, "
                     " moderation_status, deleted, body, author_mode, display_name, display_language, scope_label, created_at) "
                     "VALUES ($1, $2, NULL, $2, NULL, NULL, 0, $3, false, $4, 1, $5, 'zh-CN', $6, pg_catalog.clock_timestamp())",
                     p_c, {}, true},
                    {"UPDATE public.v1_anon_nullifier SET comment_id = $1 WHERE epoch = $2 AND nullifier_hex = $3 AND article_id = $4",
                     p_upd_null, {}, true},
                    {"INSERT INTO public.v1_anon_comment_meta (article_id, comment_id, epoch, nullifier_hex, mgmt_pubkey_hex, proof_sha384) "
                     "VALUES ($1, $2, $3, $4, $5, $6)",
                     p_meta, {}, true},
                }};
                db.execute_pipeline_discard(ins_pipe);
            }
        });

        return aeds_json_resp(json::obj(
            "articleId", static_cast<std::int64_t>(article_id),
            "commentId", cid,
            "moderationStatus", static_cast<std::int64_t>(init_status),
            "spamScore", screen.spam_score));
    }, {RatePolicy::Command});

    // Anonymous Comment Self-Management (ML-DSA-65 challenge-response, strictly credential-free!)
    router.add(Method::Post, "/api/binary/comment/{id:long}/management/challenge", [](const http::Request& req) {
        reject_credentials_on_anonymous_surface(req);
        auto cid = parse_int<std::int64_t>(req.route_param("id").value_or(""));
        if (!cid || *cid <= 0) throw BusinessError(Rejection::NotFound, "Comment not found.");
        auto doc = decode_aeds_json_body(req);
        std::string purpose = std::string(doc.str_or("purpose", "status"));
        std::string nonce = anon_mgmt_store().issue(*cid, purpose);
        return aeds_json_resp(json::obj("commentId", *cid, "purpose", purpose, "nonce", nonce, "algorithm", "ML_DSA_65"));
    }, {RatePolicy::Command});

    router.add(Method::Post, "/api/binary/comment/{id:long}/management/status", [&runtime](const http::Request& req) {
        reject_credentials_on_anonymous_surface(req);
        auto cid = parse_int<std::int64_t>(req.route_param("id").value_or("")).value_or(0);
        auto doc = decode_aeds_json_body(req, 65536);
        std::string nonce = std::string(doc.str_or("nonce"));
        if (!anon_mgmt_store().consume(nonce, cid, "status")) throw BusinessError(Rejection::Unauthorized, "Challenge expired.");
        std::int32_t art_id = 0;
        if (!verify_anon_mgmt_sig_out_of_pool(runtime, cid, nonce, doc, "status", art_id)) {
            throw BusinessError(Rejection::Unauthorized, "Invalid ML-DSA-65 management signature.");
        }
        auto conn = runtime.pool.acquire(pg::DbClass::PublicRead);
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
        auto doc = decode_aeds_json_body(req, 65536);
        std::string nonce = std::string(doc.str_or("nonce"));
        std::string content = std::string(doc.str_or("content"));
        if (content.empty() || !anon_mgmt_store().consume(nonce, cid, "edit")) {
            throw BusinessError(Rejection::Unauthorized, "Invalid challenge or content.");
        }
        std::int32_t art_id = 0;
        if (!verify_anon_mgmt_sig_out_of_pool(runtime, cid, nonce, doc, content, art_id)) {
            throw BusinessError(Rejection::Unauthorized, "Invalid ML-DSA-65 management signature.");
        }
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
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
        auto doc = decode_aeds_json_body(req, 65536);
        std::string nonce = std::string(doc.str_or("nonce"));
        if (!anon_mgmt_store().consume(nonce, cid, "delete")) throw BusinessError(Rejection::Unauthorized, "Invalid challenge.");
        std::int32_t art_id = 0;
        if (!verify_anon_mgmt_sig_out_of_pool(runtime, cid, nonce, doc, "delete", art_id)) {
            throw BusinessError(Rejection::Unauthorized, "Invalid ML-DSA-65 management signature.");
        }
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
        runtime.lease.run_protected_on(conn.get(), [&](pg::PgConnection& db) {
            db.execute_args("UPDATE public.comment SET deleted = true, body = '', moderation_version = moderation_version + 1 WHERE article_id = $1 AND id = $2",
                art_id, cid);
        });
        return aeds_json_resp(json::obj("commentId", cid, "deleted", true));
    }, {RatePolicy::Command});

    router.add(Method::Post, "/api/binary/comment/{id:long}/management/appeal", [&runtime](const http::Request& req) {
        reject_credentials_on_anonymous_surface(req);
        auto cid = parse_int<std::int64_t>(req.route_param("id").value_or("")).value_or(0);
        auto doc = decode_aeds_json_body(req, 65536);
        std::string nonce = std::string(doc.str_or("nonce"));
        std::string reason = std::string(doc.str_or("reason"));
        if (reason.size() < 10 || !anon_mgmt_store().consume(nonce, cid, "appeal")) {
            throw BusinessError(Rejection::Invalid, "Invalid appeal challenge or reason.");
        }
        std::int32_t art_id = 0;
        if (!verify_anon_mgmt_sig_out_of_pool(runtime, cid, nonce, doc, reason, art_id)) {
            throw BusinessError(Rejection::Unauthorized, "Invalid ML-DSA-65 management signature.");
        }
        auto conn = runtime.pool.acquire(pg::DbClass::Mutation);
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
    // 3. Admin Anonymous Governance
    // =========================================================================
    add_admin_route(router, runtime, Method::Get, "/api/binary/admin/anonymous-governance/status", [&runtime](pg::PgConnection& db, const AuthenticatedActor&, const http::Request&) {
        auto issuer = ensure_pq_issuer(runtime, &db);
        auto n_total = db.scalar("SELECT COUNT(*) FROM public.v1_anon_nullifier")->as_i64(0);
        auto n_blocked = db.scalar("SELECT COUNT(*) FROM public.v1_anon_nullifier WHERE blocked")->as_i64(0);
        auto q_pending = db.scalar("SELECT COUNT(*) FROM public.v1_anon_mix_queue")->as_i64(0);
        auto rev_ver = db.scalar("SELECT COALESCE(MAX(version), 0) FROM public.v1_anon_revocation_accumulator")->as_i64(0);
        return json::obj(
            "activeKeyId", issuer->key_id,
            "algorithm", "ML_DSA_65",
            "scheme", std::string(kAnonSchemeId),
            "mixQueuePending", q_pending,
            "mixWindowMs", static_cast<std::int64_t>(runtime.capabilities.anon_mix_window_ms),
            "mixMinBatch", static_cast<std::int64_t>(runtime.capabilities.anon_mix_min_batch),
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
        if (!is_valid_hex_range(nul, 96, 96)) throw BusinessError(Rejection::Invalid, "Invalid 96-hex nullifierHash.");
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
            new_root = to_lower_hex(crypto::Sha384::hash(std::format("rev:{}:{}:{}", prev_r, next_ver, cred_hash)));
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
