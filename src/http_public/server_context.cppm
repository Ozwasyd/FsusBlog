export module fsus.server.context;

import std;
import fsus.types;
import fsus.secure_mem;
import fsus.keystore;
import fsus.aeds;
import fsus.pg;
import fsus.http;
import fsus.contracts;
import fsus.zip;

export namespace fsus::server {

enum class PublicSearchMode : std::uint8_t {
    Server = 0,
    Auto = 1,
    Local = 2,
};

struct IntegrityKeyConfig {
    std::string key_id;
    std::string public_key_b64url;
    std::string algorithm = "ML_DSA_65";
    int version = 1;
    std::optional<std::string> not_before_utc;
    std::optional<std::string> not_after_utc;
    std::optional<std::string> revoked_at_utc;
    std::optional<std::string> compromised_at_utc;
};

struct SiteCapabilities {
    std::string db_connection_string;
    std::optional<std::string> public_origin;
    std::optional<std::string> public_scheme;
    std::optional<std::string> public_authority;

    std::optional<std::string> passkey_origin;
    std::optional<std::string> passkey_rp_id;

    bool admin_enabled = true;

    std::string data_dir;
    std::string private_media_root;
    std::string public_media_root;
    std::string site_pages_dir;
    std::string appearance_root;
    std::string appearance_trust_keys;
    std::string traffic_regions_path;
    std::string web_dist_dir = ".";
    std::optional<std::int32_t> public_article_sfc_id;
    bool public_article_editor_prewarm = true;
    std::string node_id;
    std::size_t snapshot_prewarm_workers = 0; // Auto; 1 forces serial execution.
    std::size_t snapshot_search_workers = 0;

    bool trust_loopback_proxy = false;
    // -1 auto, 0 off, 1 on. Auto probes Linux affinity and socket locality at bind.
    int reactor_affinity = -1;
    // -1 auto, 0 off, >0 explicit microseconds.
    int busy_poll_us = -1;
    // -1 auto, 0 off, 1 on. Auto probes Linux TCP_ULP tls at bind.
    int ktls_tx = -1;
    // -1 auto, 0 off, 1 on. Auto probes Linux SO_ZEROCOPY at bind.
    int msg_zerocopy = -1;
    bool reader_registration = false;
    bool site_persistent_refresh = false;
    PublicSearchMode public_search_mode = PublicSearchMode::Server;
    bool local_search_corpus = true;
    bool wide_search_corpus = true;
    bool public_hot_articles = true;
    bool article_read_proof = false;
    bool site_traffic = false;
    bool site_traffic_collect = false;
    int site_traffic_retention_days = 180;
    int site_traffic_hourly_retention_days = 14;
    bool public_comment_submissions = true;
    bool signed_in_comment_replies = true;
    bool private_inbox_writes = true;
    bool document_export_tasks = true;
    bool private_media_resumable = false;
    bool appearance_activation = false;

    bool admin_inbox_replies = false;
    bool admin_inbox_status = false;
    bool admin_inbox_notice = false;
    bool admin_inbox_shared_read = false;
    bool admin_inbox_live = false;
    bool admin_inbox_activity_order = false;
    bool admin_comment_batch = false;
    bool admin_article_rollback = false;
    bool admin_tag_metadata = false;
    bool admin_category_metadata = false;
    bool site_config_editor = false;
    bool site_page_editor = false;

    std::optional<std::array<std::uint8_t, 32>> totp_key;
    std::optional<std::array<std::uint8_t, 48>> recovery_key_pepper;
    std::optional<std::vector<std::uint8_t>> subscription_hmac_key;
    std::optional<std::array<std::uint8_t, 48>> audit_hmac_key;
    std::int32_t anon_mix_window_ms = 5000;
    std::int32_t anon_mix_min_batch = 4;
    std::uint32_t argon2_memory_kib = 65536;
    std::uint32_t argon2_time_cost = 3;
    std::string pkcs11_module_path;
    std::uint64_t pkcs11_slot = 0;
    std::string pkcs11_pin_file;
    std::string pkcs11_key_label;
    std::string pdf_tool_root;
    std::string pdf_tool_sha256;
    std::string platform_plugin_root;
    bool platform_plugin_linux = false;
    std::string platform_plugin_linux_sha256;
    std::string author_plugin_preview_id;

    contracts::PublicSeoSettings baseline_seo;
    contracts::PublicComplianceSettings baseline_compliance;

    std::string current_signing_key_id;
    std::vector<IntegrityKeyConfig> integrity_keys;
    bool native_v2_signing_enabled = false;
    std::string native_v2_private_key_file;
    std::string native_v2_public_head_anchor;
    bool checkpoint_archive_enabled = false;
    std::string checkpoint_archive_path;
    std::string checkpoint_archive_sha256;
    std::string checkpoint_current_anchor;

    [[nodiscard]] static SiteCapabilities from_environment();

    [[nodiscard]] std::string_view session_cookie_name() const noexcept {
        if ((passkey_origin && passkey_origin->starts_with("https://")) ||
            (!passkey_origin && (public_scheme == "https" || trust_loopback_proxy))) {
            return "__Host-FsusSession";
        }
        return "fsus-v2-session";
    }
    [[nodiscard]] bool session_cookie_secure(bool req_is_https) const noexcept {
        return req_is_https || session_cookie_name() == "__Host-FsusSession";
    }
    [[nodiscard]] std::string_view site_refresh_cookie_name(bool req_is_https) const noexcept {
        return req_is_https || public_scheme == "https" ? "__Secure-FsusSiteRefresh" : "fsus-v2-site-refresh";
    }
};

struct PrecompressedBlob {
    std::vector<std::uint8_t> raw;
    std::vector<std::uint8_t> gzip;
};

struct SitemapProjection {
    PrecompressedBlob root;
    std::vector<std::shared_ptr<const PrecompressedBlob>> pages;
};

enum class ArticleArtifactFormat : std::uint8_t { Aeds, Html };

struct PublishedArticleArtifact {
    std::array<std::uint8_t, 48> fingerprint{};
    bool has_cover = false;
    bool sfc_requested = false;
    bool detail_gzip_has_views_prefix = false;
    bool detail_gzip_views_prefix_rejected = false;
    std::vector<std::uint8_t> detail_aeds;
    std::vector<std::uint8_t> detail_aeds_gzip;
    std::vector<std::uint8_t> page_html;
    std::vector<std::uint8_t> page_html_gzip;
};

struct PublishedMediaMeta {
    std::int16_t format = 0;
    std::size_t length = 0;
};

struct PublishedMediaKey {
    std::int32_t article_id = 0;
    std::int64_t publication_id = 0;
    std::array<std::uint8_t, 48> digest{};
    bool operator==(const PublishedMediaKey&) const noexcept = default;
};

struct PublishedMediaKeyHash {
    std::size_t operator()(const PublishedMediaKey& k) const noexcept {
        std::uint64_t h = static_cast<std::uint64_t>(k.article_id) * 0x9E3779B97F4A7C15ULL;
        h ^= static_cast<std::uint64_t>(k.publication_id) * 0xBF58476D1CE4E5B9ULL;
        h ^= read_u64_le(k.digest.data()) ^ read_u64_le(k.digest.data() + 8);
        return static_cast<std::size_t>(h);
    }
};

// Zero-copy shared immutable vector view (enables O(1) refcount sharing across snapshot rebuilds
// while keeping operator[] / size() / empty() source-compatible with std::vector<T>).
template <typename T>
class SharedImmutableVec {
public:
    SharedImmutableVec() noexcept = default;
    explicit SharedImmutableVec(std::shared_ptr<const std::vector<T>> ptr) noexcept : ptr_(std::move(ptr)) {}
    explicit SharedImmutableVec(std::vector<T> vec) : ptr_(std::make_shared<const std::vector<T>>(std::move(vec))) {}

    [[nodiscard]] const T& operator[](std::size_t idx) const noexcept { return (*ptr_)[idx]; }
    [[nodiscard]] std::size_t size() const noexcept { return ptr_ ? ptr_->size() : 0; }
    [[nodiscard]] bool empty() const noexcept { return !ptr_ || ptr_->empty(); }
    [[nodiscard]] const std::shared_ptr<const std::vector<T>>& shared() const noexcept { return ptr_; }

private:
    std::shared_ptr<const std::vector<T>> ptr_;
};

// Zero-copy shared table of immutable PrecompressedBlobs (O(1) refcount sharing both across snapshots
// and across repeated trailing slices in HotArticlesProjection while preserving operator[](sz).raw/.gzip).
class SharedBlobTable {
public:
    using Elem = std::shared_ptr<const PrecompressedBlob>;
    SharedBlobTable() noexcept = default;
    explicit SharedBlobTable(std::shared_ptr<const std::vector<Elem>> ptr) noexcept : ptr_(std::move(ptr)) {}

    [[nodiscard]] const PrecompressedBlob& operator[](std::size_t idx) const noexcept { return *(*ptr_)[idx]; }
    [[nodiscard]] const Elem& at_shared(std::size_t idx) const noexcept { return (*ptr_)[idx]; }
    [[nodiscard]] std::size_t size() const noexcept { return ptr_ ? ptr_->size() : 0; }
    [[nodiscard]] bool empty() const noexcept { return !ptr_ || ptr_->empty(); }

private:
    std::shared_ptr<const std::vector<Elem>> ptr_;
};

// Pre-encoded Hot Articles Projection for all sizes 1..PublicArticleHotMaxSize (V2 PublicHotArticles parity)
struct HotArticlesProjection {
    std::int64_t generation = 1;
    std::string generation_header = "1";
    std::weak_ptr<const struct PublicSnapshot> bound_snapshot;
    // Index [size] for size in 1..max_size (index 0 unused)
    SharedBlobTable frames_by_size;
    SharedImmutableVec<std::string> etags_by_size;
    std::vector<std::pair<std::int32_t, std::int32_t>> ranked_views;
};

struct SnapshotXorDigest {
    std::int64_t count = 0;
    std::uint64_t h0 = 0;
    std::uint64_t h1 = 0;
    bool valid = false;

    [[nodiscard]] bool matches(const SnapshotXorDigest& o) const noexcept {
        return valid && o.valid && count == o.count && h0 == o.h0 && h1 == o.h1;
    }
    void xor_in(std::int64_t c, std::uint64_t x0, std::uint64_t x1) noexcept {
        count += c;
        h0 ^= x0;
        h1 ^= x1;
    }
};

struct TableMvccFingerprints {
    SnapshotXorDigest rev_tag;
    SnapshotXorDigest rev_rights;
    SnapshotXorDigest pub_rights;
    SnapshotXorDigest rev_category;
    SnapshotXorDigest pub_media;
    SnapshotXorDigest pub_cover;
    SnapshotXorDigest pub_backdrop;
};

// Sharded Tiered Cold Article LRU + SingleFlight Cache (64-shard wait-free reactor probe + bounded work-pool build)
class ColdArticleCache {
public:
    static constexpr std::size_t NumShards = 64;

    explicit ColdArticleCache(std::size_t max_bytes = 96 * 1024 * 1024);

    // The reactor takes a wait-free RCU guard and probes one shard's hashed read-only index.
    [[nodiscard]] std::shared_ptr<const PublishedArticleArtifact> try_get_nonblocking(
        std::int32_t article_id, ArticleArtifactFormat format) noexcept;

    // Reactor hit path: keep the shard RCU pin and borrow the artifact without a
    // shared_ptr refcount. The pin must outlive every use of `get()`.
    class Borrow {
    public:
        Borrow() noexcept = default;
        Borrow(Borrow&&) noexcept = default;
        Borrow& operator=(Borrow&&) noexcept = default;
        Borrow(const Borrow&) = delete;
        Borrow& operator=(const Borrow&) = delete;

        [[nodiscard]] const PublishedArticleArtifact* get() const noexcept { return art_; }
        [[nodiscard]] explicit operator bool() const noexcept { return art_ != nullptr; }
        [[nodiscard]] RcuBorrowPin detach_pin() noexcept { return std::move(pin_); }

    private:
        friend class ColdArticleCache;
        RcuBorrowPin pin_{};
        const PublishedArticleArtifact* art_ = nullptr;
    };
    [[nodiscard]] Borrow try_borrow_nonblocking(
        std::int32_t article_id, ArticleArtifactFormat format) noexcept;

    using Artifact = std::shared_ptr<const PublishedArticleArtifact>;
    using Waiter = std::function<void(Artifact, std::exception_ptr)>;
    using WaitRegistration = std::function<void(Waiter)>;

    // Only workers render. Live followers can register for completion instead of waiting.
    // A nonempty registration accompanies an empty result only if another worker owns the render.
    [[nodiscard]] std::shared_ptr<const PublishedArticleArtifact> get_or_render(
        std::int32_t article_id, ArticleArtifactFormat format,
        const std::function<Artifact()>& render_fn, WaitRegistration* deferred = nullptr);

private:
    friend class Publications;

    void reuse_artifacts_from(
        const ColdArticleCache& previous,
        FunctionRef<bool(std::int32_t, ArticleArtifactFormat, const PublishedArticleArtifact&)> reusable);
    [[nodiscard]] static std::size_t artifact_bytes(const PublishedArticleArtifact& artifact) noexcept;

    struct LruItem {
        std::uint64_t key = 0;
        std::size_t bytes = 0;
        std::shared_ptr<const PublishedArticleArtifact> art;
    };
    struct InFlight {
        std::mutex mu;
        std::condition_variable cv;
        bool done = false;
        std::shared_ptr<const PublishedArticleArtifact> art;
        std::exception_ptr err;
        std::vector<Waiter> waiters;
    };
    struct ShardIndex {
        std::vector<std::uint64_t> keys;
        std::vector<std::shared_ptr<const PublishedArticleArtifact>> arts;
        // Open-addressed slots store index+1; 0 is empty. Built once when the RCU index is published.
        std::vector<std::uint32_t> slots;
        std::uint32_t mask = 0;
    };
    static void rebuild_lookup(ShardIndex& idx);
    [[nodiscard]] static const std::shared_ptr<const PublishedArticleArtifact>* find_art(
        const ShardIndex& idx, std::uint64_t key) noexcept;
    struct alignas(kCacheLine) Shard {
        WaitFreeStripedRcu<ShardIndex, 8, 8> read_index;
        FastParkingMutex mu;
        std::list<LruItem> lru;
        std::unordered_map<std::uint64_t, std::list<LruItem>::iterator> index;
        std::unordered_map<std::uint64_t, std::shared_ptr<InFlight>> pending;
        std::size_t current_bytes = 0;
    };
    std::size_t max_bytes_per_shard_;
    std::array<Shard, NumShards> shards_;
    std::counting_semaphore<4> render_sem_{4};
};

// Bounded 256-entry 64-shard 4-way wait-free RCU cache for related reading AEDS frames.
// Uses a single WaitFreeStripedRcu root (minimal PublicSnapshot construction/reclamation cost)
// whose 64x4 table is allocated lazily on first write; reactor probes scan 4 contiguous entries
// inside one 128B cache line with 0 mutex locks and 0 CAS writes.
class RelatedReadingLru {
public:
    static constexpr std::size_t MaxEntries = 256;
    static constexpr std::size_t NumShards = 64;
    static constexpr std::size_t Ways = MaxEntries / NumShards;

    RelatedReadingLru() = default;
    ~RelatedReadingLru();
    RelatedReadingLru(const RelatedReadingLru&) = delete;
    RelatedReadingLru& operator=(const RelatedReadingLru&) = delete;

    [[nodiscard]] std::shared_ptr<const PrecompressedBlob> get_blob(std::int32_t article_id) const noexcept;
    [[nodiscard]] std::shared_ptr<const PrecompressedBlob> try_get_blob_nonblocking(std::int32_t article_id) const noexcept;
    void put_blob(std::int32_t article_id, std::shared_ptr<const PrecompressedBlob> blob);

    [[nodiscard]] std::shared_ptr<const std::vector<std::uint8_t>> get(std::int32_t article_id) const noexcept;
    [[nodiscard]] std::shared_ptr<const std::vector<std::uint8_t>> try_get_nonblocking(
        std::int32_t article_id,
        std::shared_ptr<const std::vector<std::uint8_t>>* out_gzip = nullptr) const noexcept;
    void put(std::int32_t article_id, std::shared_ptr<const std::vector<std::uint8_t>> frame);
    void put_with_gzip(
        std::int32_t article_id,
        std::shared_ptr<const std::vector<std::uint8_t>> frame,
        std::shared_ptr<const std::vector<std::uint8_t>> gzip_frame);

private:
    struct Entry {
        std::int32_t article_id = 0;
        std::shared_ptr<const PrecompressedBlob> blob;
    };
    struct Bucket {
        std::array<Entry, Ways> ways{};
        std::uint32_t table_refs = 0;
        Bucket() = default;
        Bucket(const Bucket& other) : ways(other.ways), table_refs(0) {}
        Bucket& operator=(const Bucket&) = delete;
    };
    struct Table {
        std::array<Bucket*, NumShards> ptrs{};
    };
    static constexpr std::size_t shard_index(std::int32_t article_id) noexcept {
        return static_cast<std::size_t>(static_cast<std::uint32_t>(article_id) & (NumShards - 1u));
    }
    static void release_table_buckets(const Table* table) noexcept;
    mutable WaitFreeStripedRcu<Table, 16, 8> table_rcu_{};
    mutable FastParkingMutex writer_mu_{};
    std::shared_ptr<const Table> canonical_{};

public:
    // Reactor hit path: keep the RCU table pin and borrow blob bytes without a
    // shared_ptr refcount. The pin must outlive every use of `get()`.
    class Borrow {
    public:
        Borrow() noexcept = default;
        Borrow(Borrow&&) noexcept = default;
        Borrow& operator=(Borrow&&) noexcept = default;
        Borrow(const Borrow&) = delete;
        Borrow& operator=(const Borrow&) = delete;

        [[nodiscard]] const PrecompressedBlob* get() const noexcept { return blob_; }
        [[nodiscard]] explicit operator bool() const noexcept { return blob_ != nullptr; }
        [[nodiscard]] RcuBorrowPin detach_pin() noexcept { return guard_.detach_pin(); }

    private:
        friend class RelatedReadingLru;
        WaitFreeStripedRcu<Table, 16, 8>::ReadGuard guard_{};
        const PrecompressedBlob* blob_ = nullptr;
    };
    [[nodiscard]] Borrow try_borrow_nonblocking(std::int32_t article_id) const noexcept;
};

// Bounded reuse with worker-only admission for filtered list pages. The snapshot instance, not
// just its generation, owns these entries: view counts can change on rebuild.
// Wait-free O(1) lookup via compact striped RCU + atomic repeat-observation filter;
// writer_mu_ is touched only on rare cache admission after repeat observation.
class FilteredListFrameCache {
public:
    using Frame = std::shared_ptr<const std::vector<std::uint8_t>>;
    static constexpr std::size_t kMaxFrameCapacity = 32 * 1024;
    static constexpr std::size_t kNumSlots = 64;

    struct Key {
        std::string_view scope;
        std::size_t offset;
        int size;
        std::optional<std::int32_t> category;
        std::optional<std::int32_t> tag;

        [[nodiscard]] std::size_t hash() const noexcept {
            auto h = std::hash<std::string_view>{}(scope);
            h ^= offset + (h << 6) + (h >> 2);
            h ^= static_cast<std::size_t>(size) + (h << 6) + (h >> 2);
            return h;
        }
    };

    [[nodiscard]] Frame find(const Key& key) const {
        if (auto entry = find_entry(key)) return entry->frame;
        return {};
    }

    [[nodiscard]] bool gzip_resolved(const Key& key) const noexcept {
        if (auto entry = find_entry(key)) {
            return entry->gzip_resolved_.load(std::memory_order_acquire);
        }
        return false;
    }

    [[nodiscard]] Frame find_gzip(const Key& key) const noexcept {
        if (auto entry = find_entry(key);
            entry && entry->gzip_resolved_.load(std::memory_order_acquire)) {
            return entry->gzip_;
        }
        return {};
    }

    [[nodiscard]] std::shared_ptr<const void> find_owner(const Key& key) const {
        return find_entry(key);
    }

    void prepare_gzip(const Key& key) const {
        auto entry = find_entry(key);
        if (!entry || !entry->frame) return;
        if (!http::dynamic_gzip_size_eligible(entry->frame->size())) {
            entry->gzip_resolved_.store(true, std::memory_order_release);
            return;
        }
        std::call_once(entry->gzip_once_, [&]() {
            auto gzip = zip::gzip_compress(*entry->frame, 1);
            if (gzip.size() + 64 < entry->frame->size()) {
                entry->gzip_ = std::make_shared<const std::vector<std::uint8_t>>(std::move(gzip));
            }
            entry->gzip_resolved_.store(true, std::memory_order_release);
        });
    }

    [[nodiscard]] bool observe_miss(const Key& key) noexcept {
        const auto h = key.hash();
        const auto tag = h | 1ULL;
        return observed_[h & (kNumSlots - 1)].exchange(tag, std::memory_order_relaxed) == tag;
    }

    [[nodiscard]] Frame add(const Key& key, std::vector<std::uint8_t>&& bytes) {
        const std::size_t idx = key.hash() & (kNumSlots - 1);
        std::lock_guard lock(writer_mu_);
        if (canonical_table_) {
            if (const auto& existing = (*canonical_table_)[idx]; existing && matches(*existing, key)) {
                return existing->frame;
            }
        }
        auto entry = std::make_shared<Entry>();
        entry->scope = std::string(key.scope);
        entry->offset = key.offset;
        entry->size = key.size;
        entry->category = key.category;
        entry->tag = key.tag;
        entry->frame = std::make_shared<const std::vector<std::uint8_t>>(std::move(bytes));

        auto next_table = canonical_table_
            ? std::make_shared<Table>(*canonical_table_)
            : std::make_shared<Table>();
        (*next_table)[idx] = entry;
        canonical_table_ = next_table;
        table_rcu_.store(std::move(next_table));
        return entry->frame;
    }

private:
    struct Entry {
        std::string scope;
        std::size_t offset = 0;
        int size = 0;
        std::optional<std::int32_t> category;
        std::optional<std::int32_t> tag;
        Frame frame;
        mutable std::once_flag gzip_once_{};
        mutable std::atomic<bool> gzip_resolved_{false};
        mutable Frame gzip_{};
    };
    using Table = std::array<std::shared_ptr<const Entry>, kNumSlots>;

    static bool matches(const Entry& entry, const Key& key) noexcept {
        return entry.frame && entry.offset == key.offset && entry.size == key.size &&
               entry.category == key.category && entry.tag == key.tag && entry.scope == key.scope;
    }

    [[nodiscard]] std::shared_ptr<const Entry> find_entry(const Key& key) const {
        const auto h = key.hash();
        const std::size_t idx = h & (kNumSlots - 1);
        if (auto guard = table_rcu_.read_guard(); guard) {
            if (const auto& entry = (*guard.get())[idx]; entry && matches(*entry, key)) {
                return entry;
            }
        }
        return {};
    }

    std::array<std::atomic<std::size_t>, kNumSlots> observed_{};
    WaitFreeStripedRcu<Table, 16, 8> table_rcu_{};
    std::mutex writer_mu_{};
    std::shared_ptr<const Table> canonical_table_{};

public:
    // Reactor hit path: keep the RCU table pin and borrow frame bytes without a
    // shared_ptr refcount. The pin must outlive every use of `frame()`/`gzip()`.
    class Borrow {
    public:
        Borrow() noexcept = default;
        Borrow(Borrow&&) noexcept = default;
        Borrow& operator=(Borrow&&) noexcept = default;
        Borrow(const Borrow&) = delete;
        Borrow& operator=(const Borrow&) = delete;

        [[nodiscard]] const std::vector<std::uint8_t>* frame() const noexcept { return frame_; }
        [[nodiscard]] const std::vector<std::uint8_t>* gzip() const noexcept { return gzip_; }
        [[nodiscard]] bool gzip_resolved() const noexcept { return gzip_resolved_; }
        [[nodiscard]] explicit operator bool() const noexcept { return frame_ != nullptr; }
        [[nodiscard]] RcuBorrowPin detach_pin() noexcept { return guard_.detach_pin(); }

    private:
        friend class FilteredListFrameCache;
        WaitFreeStripedRcu<Table, 16, 8>::ReadGuard guard_{};
        const std::vector<std::uint8_t>* frame_ = nullptr;
        const std::vector<std::uint8_t>* gzip_ = nullptr;
        bool gzip_resolved_ = false;
    };

    [[nodiscard]] Borrow try_borrow(const Key& key) const noexcept {
        Borrow out;
        out.guard_ = table_rcu_.read_guard();
        if (!out.guard_) return out;
        const std::size_t idx = key.hash() & (kNumSlots - 1);
        const auto& entry = (*out.guard_.get())[idx];
        if (!entry || !matches(*entry, key) || !entry->frame) return out;
        out.frame_ = entry->frame.get();
        out.gzip_resolved_ = entry->gzip_resolved_.load(std::memory_order_acquire);
        if (out.gzip_resolved_ && entry->gzip_ && !entry->gzip_->empty()) {
            out.gzip_ = entry->gzip_.get();
        }
        return out;
    }
};

struct PublicArticleSfc;

struct TransparentStrHashCtx {
    using is_transparent = void;
    [[nodiscard]] std::size_t operator()(std::string_view sv) const noexcept {
        return std::hash<std::string_view>{}(sv);
    }
    [[nodiscard]] std::size_t operator()(const std::string& s) const noexcept {
        return std::hash<std::string_view>{}(s);
    }
};

struct SitePagesProjection {
    using BlobMap = std::unordered_map<std::string, PrecompressedBlob, TransparentStrHashCtx, std::equal_to<>>;

    BlobMap aeds_by_slug;
    BlobMap html_by_slug;
    BlobMap en_html_by_slug;
    std::unordered_map<std::string, bool, TransparentStrHashCtx, std::equal_to<>> configured_by_slug;
    std::array<std::uint8_t, 48> input_sha{};
};

struct PublicSnapshot {
    static constexpr std::size_t kArticlePrewarmLimit = 1200;
    static constexpr std::size_t kRelatedCandidateWindow = 121;

    struct ArticleLiteralText {
        std::string_view title;
        std::string_view summary;
    };

    std::int64_t generation = 1;
    std::string generation_header = "1";
    std::string base_url;

    // Raw publication watermark, independent of the public generation formula.
    std::int64_t max_publication_id = 0;
    // PostgreSQL 18 MVCC pg_current_snapshot()::text captured inside the REPEATABLE READ snapshot tx.
    std::string pg_xip_snapshot;
    // 128-bit MVCC (ctid, xmin) raw-table fingerprints for 100%-sound zero-join warm delta reuse.
    TableMvccFingerprints mvcc_fp;
    std::vector<std::uint8_t> article_has_category;
    std::size_t manifest_rows_read = 0;
    // Logical article-body columns received from PostgreSQL for this build.
    std::size_t body_rows_read = 0;
    std::size_t body_bytes_read = 0;
    std::vector<contracts::PublishedArticleRecord> articles;
    FlatIntMap<std::int32_t, std::size_t> article_index_by_id;

    // Pre-indexed taxonomy & sort projections (zero full-corpus copy on list/filter requests!)
    // These views borrow from the frozen article text owners at the same slots.
    std::vector<ArticleLiteralText> article_literal_text;
    FlatIntMap<std::int32_t, std::vector<std::uint32_t>> articles_by_category;
    FlatIntMap<std::int32_t, std::vector<std::uint32_t>> articles_by_tag;
    std::vector<std::uint32_t> popular_article_order;

    // Window-capped (121) newest-first related reading inverted indices (V2 RelatedReadingProjection parity)

    std::vector<contracts::CategoryItem> categories;
    FlatIntMap<std::int32_t, std::size_t> category_index_by_id;
    std::vector<contracts::TagItem> tags;
    std::vector<std::int32_t> tag_counts;
    FlatIntMap<std::int32_t, std::size_t> tag_index_by_id;
    std::unordered_map<std::string, std::size_t, TransparentStrHashCtx, std::equal_to<>> tag_index_by_name;

    // Zero-DB Public Media Projection (V2 PublishedMediaProjection parity)
    std::unordered_map<PublishedMediaKey, PublishedMediaMeta, PublishedMediaKeyHash> published_media;
    std::unordered_set<std::int32_t> articles_with_published_media;
    FlatIntMap<std::int32_t, std::vector<std::uint8_t>> public_article_media_frames;

    contracts::PublicSeoSettings seo;
    contracts::PublicComplianceSettings compliance;

    // Tier-1 Prewarmed Article Artifacts (newest 1200 articles, cross-gen reused!) + Tier-2 Cold LRU
    FlatIntMap<std::int32_t, std::shared_ptr<const PublishedArticleArtifact>> prewarmed_articles;
    // Legacy direct maps kept empty/optional for external test construction compatibility (tests/selftest.cpp)
    std::unordered_map<std::int32_t, std::vector<std::uint8_t>> preencoded_article_detail_aeds;
    std::unordered_map<std::int32_t, std::vector<std::uint8_t>> preencoded_article_html;
    mutable std::shared_ptr<ColdArticleCache> cold_article_cache;
    // Parallel to articles: immutable whole neighbor projection shared only across exact input matches.
    std::shared_ptr<const std::vector<std::vector<std::uint8_t>>> preencoded_neighbor_aeds;
    // FAS4 search-index pages (200 articles each) served without per-request encode.
    std::vector<std::vector<std::uint8_t>> preencoded_search_index_pages;

    // Pre-encoded hottest listing pages (V2 PublicListProjection parity: Home10, Home20, Archive10, Archive20)
    PrecompressedBlob preencoded_home_10;
    PrecompressedBlob preencoded_home_20;
    PrecompressedBlob preencoded_archive_10;
    PrecompressedBlob preencoded_archive_20;
    // Size-10 latest home/archive pages, including later cursor pages.
    std::vector<PrecompressedBlob> preencoded_home_10_pages;
    std::vector<PrecompressedBlob> preencoded_archive_10_pages;
    // Size-20 latest home/archive pages, including later cursor pages.
    std::vector<PrecompressedBlob> preencoded_home_20_pages;
    std::vector<PrecompressedBlob> preencoded_archive_20_pages;

    std::vector<std::uint8_t> preencoded_categories_aeds;
    std::vector<std::uint8_t> preencoded_categories_gzip;
    std::vector<std::uint8_t> preencoded_tags_aeds;
    std::vector<std::uint8_t> preencoded_tags_gzip;
    // Parallel to categories/tags: exact metadata frames served without per-request encode.
    std::vector<PrecompressedBlob> preencoded_category_metadata;
    std::vector<PrecompressedBlob> preencoded_tag_metadata;
    // Parallel to categories/tags: size-10 latest list pages served without per-request encode.
    std::vector<std::vector<PrecompressedBlob>> preencoded_category_10_pages;
    std::vector<std::vector<PrecompressedBlob>> preencoded_tag_10_pages;
    std::vector<std::uint8_t> preencoded_seo_aeds;
    std::vector<std::uint8_t> preencoded_compliance_aeds;
    PrecompressedBlob preencoded_rss;
    PrecompressedBlob preencoded_atom;
    PrecompressedBlob preencoded_feed_json_blob;
    std::shared_ptr<const SitemapProjection> sitemap;
    std::vector<std::uint8_t> preencoded_robots_txt;
    std::vector<std::uint8_t> preencoded_manifest_json;
    std::string web_template_html;
    std::shared_ptr<const PublicArticleSfc> article_sfc;
    std::string article_sfc_chrome_meta;
    std::string index_shell_chrome_meta;
    bool appearance_active = false;
    std::vector<std::uint8_t> preencoded_index_shell_html;
    std::vector<std::uint8_t> preencoded_index_shell_gzip;
    std::vector<std::uint8_t> preencoded_index_shell_en_html;
    std::vector<std::uint8_t> preencoded_index_shell_en_gzip;
    PrecompressedBlob preencoded_public_index;
    PrecompressedBlob preencoded_public_index_en;
    std::vector<std::uint8_t> preencoded_admin_shell_html;
    std::vector<std::uint8_t> preencoded_admin_shell_gzip;
    std::shared_ptr<const SitePagesProjection> site_pages;
    std::array<std::uint64_t, 12> site_pages_dir_sig{};

    contracts::PublicSearchEngine search_engine;

    mutable RelatedReadingLru related_lru;
    mutable FilteredListFrameCache filtered_list_frames;

    // Wait-free reactor lookup: returns prewarmed or already-cached cold artifact; NEVER renders or waits!
    [[nodiscard]] std::shared_ptr<const PublishedArticleArtifact> try_resolve_article_artifact_nonblocking(
        std::int32_t article_id, ArticleArtifactFormat format) const noexcept;
    // Full WorkPool lookup: SingleFlight + max-4 semaphore + on-demand Markdown/Gzip render for cold articles
    [[nodiscard]] std::shared_ptr<const PublishedArticleArtifact> resolve_article_artifact(
        std::int32_t article_id, ArticleArtifactFormat format,
        ColdArticleCache::WaitRegistration* deferred = nullptr) const;
};

// Strictly Wait-Free Striped RCU Snapshot Store + Off-Reactor Async Reaper + Coalesced Coordinator
class Publications {
public:
    Publications(const SiteCapabilities& caps, pg::InstanceLease& lease);
    ~Publications();
    void map_sfc_startup_assets(http::Router& router) const;

    // Strictly wait-free O(1) read (zero loops, zero spinlocks, zero CAS retries)
    [[nodiscard]] std::shared_ptr<const PublicSnapshot> current() const noexcept {
        return snap_rcu_.load();
    }

    // Strictly wait-free zero-refcount-bounce RCU borrow guard (0 shared_ptr control-block atomics!)
    [[nodiscard]] WaitFreeStripedRcu<PublicSnapshot>::ReadGuard current_guard() const noexcept {
        return snap_rcu_.read_guard();
    }

    // Strictly wait-free O(1) read (zero loops, zero spinlocks, zero CAS retries)
    [[nodiscard]] std::shared_ptr<const HotArticlesProjection> current_hot() const noexcept {
        return hot_rcu_.load();
    }

    // Strictly wait-free zero-refcount-bounce RCU borrow guard for hot-articles projection
    [[nodiscard]] WaitFreeStripedRcu<HotArticlesProjection>::ReadGuard current_hot_guard() const noexcept {
        return hot_rcu_.read_guard();
    }

    [[nodiscard]] bool has_current() const noexcept {
        return snap_rcu_.raw_current() != nullptr;
    }

    [[nodiscard]] bool is_current_raw(const PublicSnapshot* expected) const noexcept {
        return snap_rcu_.raw_current() == expected;
    }

    [[nodiscard]] bool is_current_media_owner(std::uintptr_t expected_address,
                                              const std::weak_ptr<const PublicSnapshot>& expected_owner) const noexcept {
        const auto current = snap_rcu_.read_guard();
        return reinterpret_cast<std::uintptr_t>(current.get()) == expected_address &&
            current.matches_owner(expected_owner) && is_current_raw(current.get());
    }

    void require_same(const std::shared_ptr<const PublicSnapshot>& snap) const {
        if (snap_rcu_.raw_current() != snap.get()) {
            throw PublicUnavailableError();
        }
    }

    void require_same_raw(const PublicSnapshot* snap) const {
        if (snap_rcu_.raw_current() != snap) {
            throw PublicUnavailableError();
        }
    }

    enum class RefreshHint : std::uint8_t {
        IdlePoll = 0,
        DirtyMutation = 1,
        MonotonicPublish = 2,
    };

    // Only for a committed, single-article transaction. The issuer must account
    // for every visible article affected by the transaction, including view counts.
    struct ArticleMutation {
        std::int32_t article_id;
        std::int64_t xid;
    };

    std::shared_ptr<const PublicSnapshot> rebuild_from_db(
        pg::PgPool& pool, pg::DbClass db_class, RefreshHint hint = RefreshHint::IdlePoll,
        std::optional<ArticleMutation> mutation = std::nullopt);

    // Out-of-transaction coalesced single-candidate refresh (fuses V2 PublicSnapshotCoordinator)
    std::shared_ptr<const PublicSnapshot> refresh_coalesced(
        pg::PgPool& pool, RefreshHint hint = RefreshHint::DirtyMutation,
        std::optional<ArticleMutation> mutation = std::nullopt);
    // Background commits do not wait for the new public snapshot.
    void request_background_refresh();
    void run_background_refresh(pg::PgPool& pool, std::stop_token stop);


    // 30s background hot-articles refresh without rebuilding the full PublicSnapshot (V2 PublicHotArticles)
    void refresh_hot_articles_from_db(pg::PgPool& pool, pg::DbClass db_class);

    // During service, keeps displaced snapshots alive until the background reaper is their sole owner.
    void retire_off_reactor(std::shared_ptr<const void> obj) noexcept;

    void store_snapshot(std::shared_ptr<const PublicSnapshot> next,
                        std::shared_ptr<const HotArticlesProjection> initial_hot = {}) noexcept;
    bool store_hot_if_current(std::shared_ptr<const HotArticlesProjection> next) noexcept;

    void set_cursor_key(const std::array<std::uint8_t, 48>& key) noexcept { cursor_key_ = key; }

private:
    const SiteCapabilities& caps_;
    std::shared_ptr<const PublicArticleSfc> article_sfc_;
    WaitFreeStripedRcu<PublicArticleSfc, 64, 16> article_sfc_rcu_;
    pg::InstanceLease& lease_;
    std::array<std::uint8_t, 48> cursor_key_{};
    WaitFreeStripedRcu<PublicSnapshot> snap_rcu_;
    WaitFreeStripedRcu<HotArticlesProjection> hot_rcu_;
    std::mutex publication_swap_mu_; // Writer-only; readers do not acquire it.
    void store_hot_unlocked(std::shared_ptr<const HotArticlesProjection> next) noexcept;


    // Off-reactor asynchronous destructor queue (prevents ~PublicSnapshot() from ever stalling a reactor thread!)
    std::mutex retired_mu_;
    std::condition_variable retired_cv_;
    std::vector<std::shared_ptr<const void>> retired_objects_;
    bool reaper_stop_ = false; // Guarded by retired_mu_.
    std::jthread reaper_thread_;

    // Single-candidate coordinator state
    std::atomic<std::uint64_t> requested_epoch_{0};
    std::atomic<std::uint64_t> built_epoch_{0};
    std::mutex coord_mu_;
    std::condition_variable_any coord_cv_;
    std::uint64_t background_requested_epoch_ = 0; // Guarded by coord_mu_.
    RefreshHint pending_hint_ = RefreshHint::IdlePoll; // Guarded by coord_mu_.
    std::optional<ArticleMutation> pending_mutation_; // Guarded by coord_mu_.
    bool build_in_flight_ = false;
    std::mutex rebuild_mu_;

    // Stat-validated cache for prepared index.html template (guarded by rebuild_mu_)
    bool template_cache_valid_ = false;
    bool template_cache_exists_ = false;
    std::uint64_t template_cache_size_ = 0;
    std::int64_t template_cache_mtime_ms_ = 0;
    std::uint64_t template_cache_inode_ = 0;
    std::string template_cache_html_;
    const std::string& load_web_template_html_cached();

    std::shared_ptr<const PublicSnapshot> build_requested_snapshot(pg::PgPool& pool,
                                                                  std::unique_lock<std::mutex>& lk);
    struct SnapshotBuildInput;
    SnapshotBuildInput load_snapshot_inputs(
        pg::PgConnection& db, const PublicSnapshot* previous, RefreshHint hint, bool allow_optimistic_commit,
        std::optional<ArticleMutation> mutation = std::nullopt);
    std::shared_ptr<const PublicSnapshot> assemble_snapshot(SnapshotBuildInput input,
                                                            std::shared_ptr<const PublicSnapshot> previous);

    // Cached optional schema table existence flags (probed once in 1 RTT; wait-free single-word atomic bitmask!)
    struct SchemaTableFlags {
        bool initialized = false;
        bool taxonomy_epoch = false;
        bool site_config_override = false;
        bool site_page_content = false;
        bool article_read_total = false;
        bool article_publication_media = false;
        bool article_publication_cover = false;
        bool article_publication_backdrop = false;
    };
    mutable std::atomic<std::uint32_t> table_flags_bits_{0};
    SchemaTableFlags ensure_table_flags(pg::PgConnection& db) const;
};

// Zero-copy shared-frame WebSocket hub with 250ms wake burst coalescing (V1 + V2 fusion)
class InboxStreamHub {
public:
    void register_reader_socket(Uuid user_uuid, std::shared_ptr<http::WebSocketConnection> ws);
    void unregister_reader_socket(Uuid user_uuid, const std::shared_ptr<http::WebSocketConnection>& ws);
    void unregister_reader_socket(const std::shared_ptr<http::WebSocketConnection>& ws);
    void notify_reader(Uuid user_uuid, std::span<const std::uint8_t> wake_frame);

    void register_admin_socket(std::shared_ptr<http::WebSocketConnection> ws);
    void unregister_admin_socket(const std::shared_ptr<http::WebSocketConnection>& ws);
    void notify_admins(std::span<const std::uint8_t> wake_frame);

private:
    std::mutex mu_;
    std::unordered_map<Uuid, std::vector<std::weak_ptr<http::WebSocketConnection>>, UuidHash> reader_sockets_;
    std::unordered_map<const http::WebSocketConnection*, Uuid> reader_socket_owner_;
    std::unordered_map<Uuid, std::int64_t, UuidHash> reader_last_wake_ns_;
    std::vector<std::weak_ptr<http::WebSocketConnection>> admin_sockets_;
    std::int64_t admin_last_wake_ns_ = 0;
};

struct AuthenticatedActor {
    Uuid uuid{};
    std::int32_t account_id = 0;
    std::string handle_or_name;
    std::int64_t generation = 1;
    std::int64_t expires_at_ms = 0;
    std::optional<std::int64_t> totp_verified_at_ms;
    bool is_admin = false;
    std::array<std::uint8_t, 48> token_digest{};
    std::optional<Uuid> device_pq_id;
    std::string session_id_hex;
    std::string permission_session;
    std::optional<Uuid> refresh_family_id;
    std::int64_t refresh_idle_expires_at_ms = 0;
};

enum class AdminStepUpAction : std::int32_t {
    ModerateComment = 1,
    PublishSitePage = 2,
    PublishArticleRollback = 3,
    ActivateAppearance = 4,
    ReviewCommentAppeal = 5,
    ModerateCommentBatch = 6,
    DraftArticleRollback = 7,
    ArticleArchive = 8,
    ActivateRootCommentPow = 9,
    RestoreArticleTrash = 10,
    RestoreDeletedPublication = 11,
    ChangeReaderStatus = 12,
    UpdateSiteConfig = 13,
    RenameAdminHandle = 14,
    PurgeArticleTrash = 15,
};

// Sharded Bounded In-Process Auth/Session Projection with Negative Caching & Explicit Revocation
// Uses 16-shard shared_mutex + flat open-addressed CLOCK table: concurrent authenticated hits
// take shared locks with zero LRU list splicing or exclusive lock serialization.
class SessionProjection {
public:
    static constexpr std::size_t NumShards = 16;
    static constexpr std::size_t MaxEntriesPerShard = 4096; // 65,536 sessions

    struct LookupResult {
        bool hit = false;
        std::optional<AuthenticatedActor> actor; // nullopt on negative cache hit
    };

    SessionProjection();
    [[nodiscard]] LookupResult lookup(const std::array<std::uint8_t, 48>& digest) const;
    // Non-blocking variant for reactor-thread fast paths: returns {false, nullopt} immediately on writer contention.
    [[nodiscard]] LookupResult try_lookup(const std::array<std::uint8_t, 48>& digest) const noexcept;
    void store_positive(const std::array<std::uint8_t, 48>& digest, const AuthenticatedActor& actor, std::int64_t ttl_ms);
    void store_negative(const std::array<std::uint8_t, 48>& digest, std::int64_t ttl_ms = 2000);

    void invalidate_digest(const std::array<std::uint8_t, 48>& digest);
    void invalidate_actor(const Uuid& actor_uuid, bool is_admin = false);

private:
    static std::size_t hash_digest(const std::array<std::uint8_t, 48>& k) noexcept {
        return static_cast<std::size_t>(read_u64_le(k.data()) ^ read_u64_le(k.data() + 16) ^ read_u64_le(k.data() + 32));
    }
    struct Slot {
        std::array<std::uint8_t, 48> key{};
        std::optional<AuthenticatedActor> actor;
        std::int64_t cache_until_ms = 0;
        std::size_t hash = 0;
        std::atomic<std::uint8_t> referenced{0};
        bool occupied = false;

        Slot() = default;
        Slot(Slot&& o) noexcept
            : key(o.key), actor(std::move(o.actor)), cache_until_ms(o.cache_until_ms),
              hash(o.hash), referenced(o.referenced.load(std::memory_order_relaxed)), occupied(o.occupied) {}
        Slot& operator=(Slot&& o) noexcept {
            key = o.key;
            actor = std::move(o.actor);
            cache_until_ms = o.cache_until_ms;
            hash = o.hash;
            referenced.store(o.referenced.load(std::memory_order_relaxed), std::memory_order_relaxed);
            occupied = o.occupied;
            return *this;
        }
    };
    struct alignas(kCacheLine) Shard {
        mutable std::shared_mutex mu;
        std::vector<Slot> slots;
        std::vector<std::uint32_t> ht; // 1-based slot index; 0 = empty
        std::size_t count = 0;
        std::size_t clock_hand = 0;
    };
    std::array<Shard, NumShards> shards_{};
    static std::pair<std::uint32_t, std::size_t> find_slot(const Shard& sh, const std::array<std::uint8_t, 48>& key, std::size_t h) noexcept;
    static void put_entry(Shard& sh, const std::array<std::uint8_t, 48>& key, std::size_t h,
                          std::optional<AuthenticatedActor> actor, std::int64_t until_ms);
};

enum class TrafficChannel : std::uint8_t {
    Direct = 0,
    Search = 1,
    Referral = 2,
    Feed = 3,
};

enum class TrafficDevice : std::uint8_t {
    Desktop = 0,
    Mobile = 1,
    Tablet = 2,
    Other = 3,
};

enum class TrafficBrowser : std::uint8_t {
    Other = 0,
    Chrome = 1,
    Safari = 2,
    Firefox = 3,
    Edge = 4,
    Bot = 5,
    FeedReader = 6,
};

struct TrafficReferrerInfo {
    TrafficChannel channel = TrafficChannel::Direct;
    std::string domain;
};

struct TrafficClientInfo {
    TrafficDevice device = TrafficDevice::Other;
    TrafficBrowser browser = TrafficBrowser::Other;
    bool is_bot = false;
};

struct TrafficObservation {
    std::size_t region_idx = 0;
    std::string_view path;
    std::string_view domain;
    std::string_view remote_ip;
    TrafficChannel channel = TrafficChannel::Direct;
    TrafficDevice device = TrafficDevice::Other;
    TrafficBrowser browser = TrafficBrowser::Other;
    bool is_bot = false;
    bool record_referrer = true;
};

[[nodiscard]] std::optional<std::string> normalize_public_traffic_path(std::string_view raw_path);
[[nodiscard]] std::optional<std::string_view> normalize_public_traffic_path_into(std::string_view raw_path, char (&buf)[64]) noexcept;
[[nodiscard]] std::optional<std::string_view> classify_feed_path(std::string_view raw_path) noexcept;
// Reuse the last SHA-384 session-token digest on this thread when the token bytes match.
[[nodiscard]] std::optional<std::array<std::uint8_t, 48>>
reuse_session_token_digest_384(std::string_view tok) noexcept;
[[nodiscard]] std::string normalize_traffic_host(std::string_view raw_host);
[[nodiscard]] TrafficReferrerInfo classify_referrer(std::string_view referer_hdr, std::string_view public_host);
[[nodiscard]] std::string_view classify_referrer_into(std::string_view referer_hdr,
                                                      std::string_view normalized_public_host,
                                                      char (&buf)[128],
                                                      TrafficChannel& out_channel) noexcept;
[[nodiscard]] TrafficClientInfo classify_user_agent(std::string_view ua) noexcept;

struct DrainedTrafficBatch {
    struct SummaryRow {
        std::string bucket; // YYYY-MM-DD (daily) or YYYY-MM-DDTHH:00:00Z (hourly)
        bool is_bot = false;
        std::int64_t views = 0;
        HyperLogLog4096 hll{};
    };
    struct RegionRow {
        std::string day;
        std::string region;
        bool is_bot = false;
        std::int64_t views = 0;
    };
    struct PathRow {
        std::string day;
        std::string path;
        bool is_bot = false;
        std::int64_t views = 0;
    };
    struct ReferrerRow {
        std::string day;
        std::int16_t channel = 0;
        std::string domain;
        std::int64_t views = 0;
    };
    struct ClientRow {
        std::string day;
        std::int16_t device = 0;
        std::int16_t browser = 0;
        bool is_bot = false;
        std::int64_t views = 0;
    };
    struct ArticleRegionRow {
        std::string day;
        std::int32_t article_id = 0;
        std::string region;
        bool is_bot = false;
        std::int64_t views = 0;
    };

    std::vector<SummaryRow> daily_summaries;
    std::vector<SummaryRow> hourly_summaries;
    std::vector<RegionRow> regions;
    std::vector<PathRow> paths;
    std::vector<ReferrerRow> referrers;
    std::vector<ClientRow> clients;
    std::vector<ArticleRegionRow> article_regions;

    [[nodiscard]] bool empty() const noexcept {
        return daily_summaries.empty() && hourly_summaries.empty() && regions.empty() &&
               paths.empty() && referrers.empty() && clients.empty() && article_regions.empty();
    }
};

// 10-Second Sharded Site Traffic Aggregator flushed via batch upserts (daily/hourly HLL UV + region/path/referrer/client)
class SiteTrafficAggregator {
public:
    static constexpr std::size_t MaxRegions = 512;
    static constexpr std::size_t NumStripes = 16;
    static constexpr std::size_t kInvalidRegion = MaxRegions;
    static constexpr std::size_t kMaxUniquePathsPerShard = 1024;
    static constexpr std::size_t kMaxUniqueDomainsPerShard = 256;
    static constexpr std::size_t kMaxUniqueArticleRegionsPerShard = 2048;

    SiteTrafficAggregator();

    // Lock-free idempotent region registration (slot 0 is always "unknown").
    [[nodiscard]] std::size_t register_region(std::string_view region) noexcept;
    [[nodiscard]] std::string region_name(std::size_t region_idx) const;

    // Legacy wait-free O(1) hot-path counter increment (updates human region + daily/hourly summary).
    void record_hit_indexed(std::size_t region_idx) noexcept;
    void record_hit(std::string_view region = "unknown") noexcept;

    // Full multi-dimensional observation (region, HLL UV with daily memory-only salt, path, referrer, client).
    void record_observation(const TrafficObservation& obs) noexcept;
    void record_observation_at(const TrafficObservation& obs, std::int64_t utc_day, std::int64_t utc_hour) noexcept;
    // Drain lock-free reactor event rings into per-shard detail banks (called on background thread).
    void drain_rings_to_banks() noexcept;

    // Legacy drain for unit tests exercising region-only counters.
    std::size_t drain_pending(std::vector<std::string>& days,
                              std::vector<std::string>& regions,
                              std::vector<std::int64_t>& counts);

    // Full multi-dimensional drain for 10s background DB flush and unit tests.
    bool drain_all_pending(DrainedTrafficBatch& out);

    std::size_t flush_to_db(pg::PgConnection& db);
    static void flush_drained_to_db(pg::PgConnection& db,
                                    const std::vector<std::string>& days,
                                    const std::vector<std::string>& regions,
                                    const std::vector<std::int64_t>& counts);
    static void flush_drained_batch_to_db(pg::PgConnection& db, const DrainedTrafficBatch& batch);

private:
    struct RegionSlot {
        std::atomic<std::uint8_t> state{0}; // 0=empty, 1=initializing, 2=ready
        std::uint8_t len = 0;
        char name[32]{};
    };

    struct DayCounter {
        std::atomic<std::int64_t> day{0};
        std::atomic<std::uint64_t> count{0};
    };

    struct alignas(kCacheLine) Stripe {
        std::array<std::array<DayCounter, MaxRegions>, 2> by_parity{};
    };

    struct SummaryAccum {
        std::int64_t views = 0;
        HyperLogLog4096 hll{};
    };

    struct ArticleRegionKey {
        std::int64_t day = 0;
        std::int32_t article_id = 0;
        std::uint16_t region_idx = 0;
        bool is_bot = false;
        bool operator==(const ArticleRegionKey&) const noexcept = default;
    };

    struct ArticleRegionKeyHash {
        std::size_t operator()(const ArticleRegionKey& k) const noexcept {
            std::uint64_t h = static_cast<std::uint64_t>(k.day) * 0x9E3779B97F4A7C15ULL;
            h ^= static_cast<std::uint64_t>(static_cast<std::uint32_t>(k.article_id)) * 0xBF58476D1CE4E5B9ULL;
            h ^= (static_cast<std::uint64_t>(k.region_idx) << 1) | (k.is_bot ? 1ULL : 0ULL);
            return static_cast<std::size_t>(h ^ (h >> 30));
        }
    };

    using TransparentCountMap = std::unordered_map<std::string, std::int64_t, TransparentStrHashCtx, std::equal_to<>>;

    static constexpr std::size_t kEventRingCap = 1024;
    static constexpr std::size_t kEventRingMask = kEventRingCap - 1;

    struct alignas(kCacheLine) EventSlot {
        std::atomic<std::uint64_t> seq{0};
        std::int64_t utc_day = 0;
        std::int64_t utc_hour = 0;
        std::uint16_t region_idx = 0;
        std::uint8_t device = 0;
        std::uint8_t browser = 0;
        std::uint8_t channel = 0;
        std::uint8_t flags = 0; // bit0=is_bot, bit1=record_referrer
        std::uint8_t ip_len = 0;
        std::uint8_t path_len = 0;
        std::uint8_t domain_len = 0;
        char ip[46]{};
        char path[128]{};
        char domain[128]{};
    };

    struct EventRing {
        EventRing() noexcept {
            for (std::size_t i = 0; i < kEventRingCap; ++i) {
                slots[i].seq.store(i, std::memory_order_relaxed);
            }
        }
        alignas(kCacheLine) std::atomic<std::uint64_t> enqueue{0};
        alignas(kCacheLine) std::uint64_t dequeue{0};
        std::array<EventSlot, kEventRingCap> slots{};
    };

    struct alignas(kCacheLine) DetailBank {
        FastParkingMutex mu;
        std::unordered_map<std::uint64_t, SummaryAccum> daily_summary;  // key: (day << 1) | is_bot
        std::unordered_map<std::uint64_t, SummaryAccum> hourly_summary; // key: (hour << 1) | is_bot
        std::unordered_map<std::uint64_t, std::int64_t> region_counts;  // key: (day << 11) | (ridx << 1) | is_bot
        TransparentCountMap path_counts;                                // key: "<day>\x1f<0|1>\x1f<path>"
        TransparentCountMap referrer_counts;                            // key: "<day>\x1f<ch>\x1f<domain>"
        std::unordered_map<std::uint64_t, std::int64_t> client_counts;  // key: (day<<8)|(dev<<5)|(br<<1)|bot
        std::unordered_map<ArticleRegionKey, std::int64_t, ArticleRegionKeyHash> article_region_counts;
    };

    struct alignas(kCacheLine) DetailShard {
        // Lazily-allocated lock-free MPSC ring keeps SHA-256, mutexes, and hash maps off the reactor thread.
        alignas(kCacheLine) std::atomic<EventRing*> ring{nullptr};
        std::unique_ptr<EventRing> ring_owner;
        FastParkingMutex ring_init_mu;
        DetailBank bank;
    };

    void fold_event_into_bank(DetailBank& bank,
                              std::int64_t utc_day,
                              std::int64_t utc_hour,
                              const TrafficObservation& obs) noexcept;
    void drain_shard_ring_locked(DetailShard& shard) noexcept;
    EventRing* ensure_shard_ring(DetailShard& shard) noexcept;

    static std::size_t thread_stripe() noexcept {
        static std::atomic<std::size_t> next_id{0};
        thread_local const std::size_t id = next_id.fetch_add(1, std::memory_order_relaxed) & (NumStripes - 1);
        return id;
    }

    [[nodiscard]] std::uint64_t hash_visitor_daily(std::int64_t utc_day,
                                                   std::string_view remote_ip,
                                                   TrafficDevice device,
                                                   TrafficBrowser browser) noexcept;

    std::array<RegionSlot, MaxRegions> regions_{};
    std::array<std::atomic<std::uint64_t>, MaxRegions / 64> active_mask_{};
    std::unique_ptr<std::array<Stripe, NumStripes>> stripes_;
    std::unique_ptr<std::array<DetailShard, NumStripes>> detail_shards_;

    // Daily memory-only rotating 32-byte salt (never persisted to disk or database).
    std::array<std::atomic<std::int64_t>, 2> salt_days_{{-1, -1}};
    std::array<std::array<std::uint8_t, 32>, 2> daily_salts_{};
    std::mutex salt_mu_;
};

// Unified IPv4 (/16 L1 direct table + binary search) and IPv6 (disjoint 128-bit interval binary search) CIDR region matcher.
class TrafficRegionMatcher {
public:
    bool load_from_file(std::string_view path, SiteTrafficAggregator& agg);
    bool load_from_stream(std::istream& in, SiteTrafficAggregator& agg);
    [[nodiscard]] std::size_t lookup(std::string_view ip_text) const noexcept;
    [[nodiscard]] std::size_t lookup_v4(std::uint32_t ip) const noexcept;
    [[nodiscard]] bool empty() const noexcept { return l1_direct_.empty() && intervals_v6_.empty(); }

private:
    struct IntervalV4 {
        std::uint32_t lo = 0;
        std::uint32_t hi = 0;
        std::uint32_t region_idx = 0;
    };
    struct BucketSlice {
        std::uint32_t begin = 0;
        std::uint32_t end = 0;
    };
    struct IntervalV6 {
        IpCidrTable::IpV6Addr lo{};
        IpCidrTable::IpV6Addr hi{};
        std::uint32_t region_idx = 0;
    };

    [[nodiscard]] std::size_t lookup_v6(IpCidrTable::IpV6Addr ip) const noexcept;

    std::vector<IntervalV4> intervals_v4_;
    std::vector<std::uint32_t> l1_direct_;
    std::vector<BucketSlice> l1_slices_;
    std::vector<IntervalV6> intervals_v6_;
};

// Wait-free RCU set of active admin session SHA-384 digests for zero-DB self-visit exclusion on public hot paths.
class AdminSessionDigestTracker {
public:
    using Digest = std::array<std::uint8_t, 48>;

    void replace_all(std::vector<Digest> digests);
    void mark_active(const Digest& digest);
    void evict(const Digest& digest);
    [[nodiscard]] bool contains(const Digest& digest) const noexcept;

private:
    std::mutex write_mu_;
    WaitFreeStripedRcu<std::vector<Digest>, 16, 16> rcu_{};
};

struct ServerRuntimeContext {
    SiteCapabilities& capabilities;
    pg::InstanceLease& lease;
    pg::PgPool& pool;
    Publications& publications;
    InboxStreamHub& inbox_hub;

    Uuid instance_id{};
    std::int64_t started_at_ms = 0;

    std::array<std::uint8_t, 48> cursor_key{};
    std::array<std::uint8_t, 48> pow_hmac_key{};
    std::array<std::uint8_t, 48> passkey_state_key{};
    std::array<std::uint8_t, 48> read_ticket_key{};

    // Persistent PQC keystore, HSM/local pre-expanded ML-DSA-65 signer, pinned trust store & persistent audit MAC key
    mutable std::shared_ptr<keystore::MasterKeyring> master_keyring{};
    mutable std::shared_ptr<keystore::PqSigningProvider> pq_signer{};
    mutable std::shared_ptr<const std::vector<keystore::PinnedMlDsa65Key>> appearance_trust_store{};
    mutable std::array<std::uint8_t, 48> persistent_audit_key{};
    mutable bool security_providers_initialized = false;

    void init_security_providers();
    [[nodiscard]] std::shared_ptr<const keystore::PqSigningProvider> get_pq_signer() const;
    [[nodiscard]] std::span<const std::uint8_t, 48> audit_hmac_key() const noexcept;
    [[nodiscard]] std::shared_ptr<const std::vector<keystore::PinnedMlDsa65Key>> get_appearance_trust_store() const;
    // EnvelopeV3 seal/open helper backed by MasterKeyring (or totp_key fallback KEK)
    [[nodiscard]] std::vector<std::uint8_t> seal_secret_envelope(std::span<const std::uint8_t> plaintext, std::string_view aad) const;
    [[nodiscard]] std::optional<std::vector<std::uint8_t>> open_secret_envelope(std::span<const std::uint8_t> envelope, std::string_view aad) const;
    // Verify mandatory per-device WASM ML-DSA-65 signature header (X-Fsus-Device-Pq-Id + X-Fsus-Device-Pq-Sig)
    [[nodiscard]] std::optional<Uuid> verify_bound_device_pq_signature(
        pg::PgConnection& db,
        const Uuid& user_id,
        const http::Request& req,
        std::string_view challenge_binding) const;

    mutable std::shared_ptr<SessionProjection> session_cache = std::make_shared<SessionProjection>();
    struct ProofKeyFingerprint {
        std::array<std::uint8_t, 48> file_sha384;
        std::array<std::uint8_t, 48> spki_sha384;
    };
    WaitFreeStripedRcu<ProofKeyFingerprint, 16, 16> proof_key_fingerprint_rcu{};
    mutable std::shared_ptr<SiteTrafficAggregator> traffic_agg = std::make_shared<SiteTrafficAggregator>();
    mutable std::shared_ptr<TrafficRegionMatcher> traffic_regions = std::make_shared<TrafficRegionMatcher>();
    mutable std::shared_ptr<AdminSessionDigestTracker> admin_session_digests = std::make_shared<AdminSessionDigestTracker>();
    // Optional deterministic test hooks for staging-outside-transaction verification (unset in production).
    std::function<void(const Uuid& asset_id, std::string_view content_hash_hex)> test_media_stage_copy_hook = {};
    std::function<void(std::int32_t article_id, std::int64_t revision)> test_media_after_stage_before_commit_hook = {};

    [[nodiscard]] bool is_active_admin_request(const http::Request& req) const noexcept;
    void refresh_active_admin_sessions(pg::PgConnection& db) const;

    pg::PgQueryScheduler* query_scheduler = nullptr;

    struct ParsedAdminPrecheck {
        std::array<std::uint8_t, 48> digest{};
        std::string expected_perm;
    };
    ParsedAdminPrecheck precheck_admin_request(const http::Request& req) const;
    [[nodiscard]] AuthenticatedActor require_reader(pg::PgConnection& db, const http::Request& req) const;
    [[nodiscard]] std::optional<AuthenticatedActor> optional_reader(pg::PgConnection& db, const http::Request& req) const;
    [[nodiscard]] std::optional<AuthenticatedActor> optional_reader_with_digest(
        pg::PgConnection& db, const std::array<std::uint8_t, 48>& digest, bool check_cache = true) const;
    enum class CachedAuthStatus : std::uint8_t { Hit, Miss, Unauthorized, Forbidden, NotFound };
    struct CachedAuthResult {
        CachedAuthStatus status = CachedAuthStatus::Miss;
        std::optional<AuthenticatedActor> actor;
    };

    [[nodiscard]] CachedAuthResult try_reader_cached_nonblocking(const http::Request& req) const noexcept;
    [[nodiscard]] CachedAuthResult try_admin_cached_nonblocking(const http::Request& req, bool require_permission_header = false) const noexcept;

    [[nodiscard]] std::optional<AuthenticatedActor> optional_reader_pooled(
        const http::Request& req, pg::DbClass cls = pg::DbClass::AuthSession) const;
    [[nodiscard]] AuthenticatedActor require_admin(pg::PgConnection& db, const http::Request& req, bool require_permission_header = false) const;
    [[nodiscard]] AuthenticatedActor require_admin_with_digest(
        pg::PgConnection& db, const std::array<std::uint8_t, 48>& digest, std::string expected_perm,
        bool require_permission_header, bool check_cache = true) const;
    [[nodiscard]] AuthenticatedActor require_admin_pooled(
        const http::Request& req, bool require_permission_header = false, pg::DbClass cls = pg::DbClass::AuthSession) const;
    [[nodiscard]] static std::string admin_permission_binding(std::span<const std::uint8_t, 48> session_digest) noexcept;
    [[nodiscard]] static std::string_view admin_step_up_table(AdminStepUpAction action);
    [[nodiscard]] std::vector<std::uint8_t> begin_admin_step_up(
        pg::PgConnection& db,
        const AuthenticatedActor& admin,
        AdminStepUpAction action,
        std::span<const std::uint8_t, 48> body_digest) const;
    [[nodiscard]] std::vector<std::uint8_t> complete_admin_step_up(
        pg::PgConnection& db,
        const AuthenticatedActor& admin,
        AdminStepUpAction action,
        const contracts::PasskeyLoginCompleteInput& assertion,
        const http::Request* req = nullptr) const;
    [[nodiscard]] bool consume_admin_step_up_proof(
        pg::PgConnection& db,
        const AuthenticatedActor& admin,
        AdminStepUpAction action,
        std::optional<std::string_view> proof_header,
        std::span<const std::uint8_t, 48> body_digest) const;

    // Unified V2-compatible Scoped PoW (32-hex salt + 43-char base64url HMAC + X-Fsus-Pow-Client-Nonce binding)
    [[nodiscard]] http::Response issue_scoped_pow(
        const http::Request& req,
        std::string_view scope_key,
        std::int32_t ttl_seconds = static_cast<std::int32_t>(wire::limits::PowChallengeSeconds)) const;
    [[nodiscard]] std::array<std::uint8_t, 48> verify_scoped_pow_digest(
        const http::Request& req,
        std::string_view scope_key,
        std::int32_t ttl_seconds = static_cast<std::int32_t>(wire::limits::PowChallengeSeconds)) const;
    void verify_and_consume_scoped_pow(
        pg::PgConnection& db,
        const http::Request& req,
        std::string_view scope_key,
        std::int32_t ttl_seconds = static_cast<std::int32_t>(wire::limits::PowChallengeSeconds)) const;
};

void map_public_and_media_endpoints(http::Router& router, ServerRuntimeContext& runtime);

} // namespace fsus::server
