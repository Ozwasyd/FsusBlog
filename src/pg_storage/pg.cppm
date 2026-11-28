export module fsus.pg;

import std;
import fsus.types;

export namespace fsus::pg {

namespace oid {
inline constexpr std::uint32_t Bool = 16;
inline constexpr std::uint32_t Bytea = 17;
inline constexpr std::uint32_t Int8 = 20;
inline constexpr std::uint32_t Int2 = 21;
inline constexpr std::uint32_t Int4 = 23;
inline constexpr std::uint32_t Text = 25;
inline constexpr std::uint32_t Oid = 26;
inline constexpr std::uint32_t Json = 114;
inline constexpr std::uint32_t Float4 = 700;
inline constexpr std::uint32_t Float8 = 701;
inline constexpr std::uint32_t Varchar = 1043;
inline constexpr std::uint32_t Date = 1082;
inline constexpr std::uint32_t Timestamp = 1114;
inline constexpr std::uint32_t Timestamptz = 1184;
inline constexpr std::uint32_t Numeric = 1700;
inline constexpr std::uint32_t Uuid = 2950;
inline constexpr std::uint32_t Jsonb = 3802;
inline constexpr std::uint32_t Int4Array = 1007;
inline constexpr std::uint32_t Int8Array = 1016;
inline constexpr std::uint32_t TextArray = 1009;
inline constexpr std::uint32_t DateArray = 1182;
inline constexpr std::uint32_t UuidArray = 2951;
} // namespace oid

class PgError : public std::runtime_error {
public:
    std::string sqlstate;
    std::string detail;
    std::string constraint_name;

    PgError(std::string_view msg, std::string_view state = {}, std::string_view det = {}, std::string_view cname = {})
        : std::runtime_error(std::string(msg)), sqlstate(state), detail(det), constraint_name(cname) {}

    [[nodiscard]] bool is_unique_violation() const noexcept { return sqlstate == "23505"; }
    [[nodiscard]] bool is_foreign_key_violation() const noexcept { return sqlstate == "23503"; }
    [[nodiscard]] bool is_serialization_failure() const noexcept { return sqlstate == "40001" || sqlstate == "40P01"; }
};

struct PgConnectionConfig {
    std::string host = "127.0.0.1";
    std::uint16_t port = 5432;
    std::string unix_socket_dir;
    std::string username;
    std::string password;
    std::string database;
    std::string application_name = "fsusblog-v3";
    int connect_timeout_ms = 5000;
    int command_timeout_ms = 15000;

    [[nodiscard]] static PgConnectionConfig parse(std::string_view conn_str);
};

struct PgParam {
    std::uint32_t type_oid = 0;
    bool is_null = true;
    bool is_binary = false;
    std::vector<std::uint8_t> raw;

    static PgParam null(std::uint32_t oid_hint = 0) { return PgParam{oid_hint, true, false, {}}; }
    static PgParam boolean(bool v);
    static PgParam i16(std::int16_t v);
    static PgParam i32(std::int32_t v);
    static PgParam i64(std::int64_t v);
    static PgParam f64(double v);
    static PgParam text(std::string_view s);
    static PgParam jsonb(std::string_view json_str);
    static PgParam bytea(std::span<const std::uint8_t> b);
    static PgParam uuid(const Uuid& u);
    static PgParam timestamptz_ms(std::int64_t unix_ms);
    static PgParam i32_array(std::span<const std::int32_t> vals);
    static PgParam i64_array(std::span<const std::int64_t> vals);
    static PgParam text_array(std::span<const std::string> vals);
    static PgParam date_array(std::span<const std::string> iso_dates);
    static PgParam uuid_array(std::span<const Uuid> vals);
};

// Small-Buffer-Optimized (24-byte inline SSO) PostgreSQL cell: eliminates ~90% of per-cell heap allocations
struct PgCell {
    static constexpr std::size_t InlineCap = 24;

    bool is_null = true;
    bool is_binary = false;
    bool use_heap = false;
    std::uint8_t inline_len = 0;
    std::uint32_t type_oid = 0;
    std::array<std::uint8_t, InlineCap> inline_buf{};
    std::vector<std::uint8_t> heap_bytes;

    void assign_bytes(const std::uint8_t* src, std::size_t len) {
        is_null = false;
        if (len <= InlineCap) {
            use_heap = false;
            inline_len = static_cast<std::uint8_t>(len);
            if (len > 0) std::memcpy(inline_buf.data(), src, len);
            heap_bytes.clear();
        } else {
            use_heap = true;
            inline_len = 0;
            heap_bytes.assign(src, src + len);
        }
    }

    [[nodiscard]] std::span<const std::uint8_t> raw_span() const noexcept {
        if (is_null) return {};
        if (use_heap) return heap_bytes;
        return std::span<const std::uint8_t>(inline_buf.data(), inline_len);
    }

    [[nodiscard]] bool as_bool(bool def = false) const;
    [[nodiscard]] std::int16_t as_i16(std::int16_t def = 0) const;
    [[nodiscard]] std::int32_t as_i32(std::int32_t def = 0) const;
    [[nodiscard]] std::int64_t as_i64(std::int64_t def = 0) const;
    [[nodiscard]] double as_f64(double def = 0.0) const;
    [[nodiscard]] std::string as_str() const;
    [[nodiscard]] std::string_view as_str_view() const noexcept;
    [[nodiscard]] std::vector<std::uint8_t> as_bytes() const;
    [[nodiscard]] Uuid as_uuid() const;
    [[nodiscard]] std::int64_t as_unix_ms() const;
    [[nodiscard]] std::vector<std::int32_t> as_i32_array() const;
    [[nodiscard]] std::vector<std::int64_t> as_i64_array() const;
    [[nodiscard]] std::vector<std::string> as_text_array() const;
};

struct PgNotification {
    std::int32_t backend_pid = 0;
    std::string channel;
    std::string payload;
};

// Zero-overhead PostgreSQL COPY (FORMAT BINARY) tuple builder (fuses V2 Npgsql BeginBinaryImport)
class PgBinaryCopyWriter {
public:
    PgBinaryCopyWriter() {
        buf_.reserve(4096);
        static constexpr std::uint8_t kHeader[19] = {
            'P', 'G', 'C', 'O', 'P', 'Y', '\n', 0xFF, '\r', '\n', '\0',
            0, 0, 0, 0, // flags
            0, 0, 0, 0  // header extension length
        };
        buf_.insert(buf_.end(), std::begin(kHeader), std::end(kHeader));
    }

    void begin_row(std::int16_t num_cols) {
        const std::size_t off = buf_.size();
        buf_.resize(off + 2);
        write_i16_be(buf_.data() + off, num_cols);
    }
    void field_null() {
        const std::size_t off = buf_.size();
        buf_.resize(off + 4);
        write_i32_be(buf_.data() + off, -1);
    }
    void field_i32(std::int32_t v) {
        const std::size_t off = buf_.size();
        buf_.resize(off + 8);
        write_i32_be(buf_.data() + off, 4);
        write_i32_be(buf_.data() + off + 4, v);
    }
    void field_i64(std::int64_t v) {
        const std::size_t off = buf_.size();
        buf_.resize(off + 12);
        write_i32_be(buf_.data() + off, 8);
        write_i64_be(buf_.data() + off + 4, v);
    }
    void field_bool(bool v) {
        const std::size_t off = buf_.size();
        buf_.resize(off + 5);
        write_i32_be(buf_.data() + off, 1);
        buf_[off + 4] = v ? 1 : 0;
    }
    void field_uuid(const Uuid& u) {
        const std::size_t off = buf_.size();
        buf_.resize(off + 20);
        write_i32_be(buf_.data() + off, 16);
        std::memcpy(buf_.data() + off + 4, u.bytes.data(), 16);
    }
    void field_bytes(std::span<const std::uint8_t> b) {
        const std::size_t off = buf_.size();
        buf_.resize(off + 4 + b.size());
        write_i32_be(buf_.data() + off, static_cast<std::int32_t>(b.size()));
        if (!b.empty()) std::memcpy(buf_.data() + off + 4, b.data(), b.size());
    }
    void field_text(std::string_view s) {
        field_bytes(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(s.data()), s.size()));
    }

    [[nodiscard]] std::vector<std::uint8_t> finish() {
        const std::size_t off = buf_.size();
        buf_.resize(off + 2);
        write_i16_be(buf_.data() + off, -1); // binary COPY trailer
        return std::move(buf_);
    }

private:
    std::vector<std::uint8_t> buf_;
};

struct PgRow {
    std::vector<PgCell> cells;
    [[nodiscard]] const PgCell& operator[](std::size_t idx) const { return cells.at(idx); }
    [[nodiscard]] std::size_t size() const noexcept { return cells.size(); }
};

struct PgResult {
    std::vector<std::string> column_names;
    std::vector<PgRow> rows;
    std::int64_t affected_rows = 0;
    std::string command_tag;

    [[nodiscard]] bool empty() const noexcept { return rows.empty(); }
    [[nodiscard]] std::size_t row_count() const noexcept { return rows.size(); }
    [[nodiscard]] const PgRow& operator[](std::size_t r) const { return rows.at(r); }
};

class PgConnection {
public:
    explicit PgConnection(const PgConnectionConfig& cfg);
    ~PgConnection();
    PgConnection(const PgConnection&) = delete;
    PgConnection& operator=(const PgConnection&) = delete;
    PgConnection(PgConnection&&) noexcept;
    PgConnection& operator=(PgConnection&&) noexcept;

    [[nodiscard]] std::int32_t backend_pid() const noexcept;
    [[nodiscard]] std::int32_t secret_key() const noexcept;
    [[nodiscard]] bool is_healthy() const noexcept;
    void set_command_timeout_ms(int timeout_ms);
    void close() noexcept;

    void execute_batch_sql(std::string_view multi_sql);

    [[nodiscard]] PgResult query(std::string_view sql, std::span<const PgParam> params = {});
    std::int64_t execute(std::string_view sql, std::span<const PgParam> params = {});
    [[nodiscard]] std::optional<PgCell> scalar(std::string_view sql, std::span<const PgParam> params = {});

    // Native PG Wire v3 COPY ... FROM STDIN (FORMAT BINARY) bulk loader
    std::int64_t copy_in_binary(std::string_view copy_sql, std::span<const std::uint8_t> binary_stream);

    // Native PG Wire v3 LISTEN / async NotificationResponse reader (for dedicated non-pooled connections)
    void listen(std::string_view channel);
    [[nodiscard]] std::optional<PgNotification> poll_notification(int timeout_ms);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// 4-Class DB Workload Bulkhead Isolation (fuses V1 DbConcurrencyGate directly into PgPool)
enum class DbClass : std::uint8_t {
    PublicRead = 0,
    AuthSession = 1,
    Mutation = 2,
    Background = 3,
};

enum class IsolationLevel : std::uint8_t {
    ReadCommitted = 0,
    RepeatableRead = 1,
    Serializable = 2,
};

class PgTransaction {
public:
    PgTransaction(PgConnection& conn, IsolationLevel level = IsolationLevel::ReadCommitted, bool read_only = false);
    ~PgTransaction();
    PgTransaction(const PgTransaction&) = delete;
    PgTransaction& operator=(const PgTransaction&) = delete;

    void commit();
    void rollback() noexcept;
    [[nodiscard]] PgConnection& connection() noexcept { return conn_; }

private:
    PgConnection& conn_;
    bool active_ = true;
};

class PgPool {
public:
    class Lease {
    public:
        Lease(PgPool& pool, std::unique_ptr<PgConnection> conn, DbClass cls = DbClass::PublicRead) noexcept
            : pool_(&pool), conn_(std::move(conn)), cls_(cls), acquired_ns_(monotonic_ns()) {}
        ~Lease();
        Lease(const Lease&) = delete;
        Lease& operator=(const Lease&) = delete;
        Lease(Lease&& other) noexcept
            : pool_(std::exchange(other.pool_, nullptr)),
              conn_(std::move(other.conn_)),
              cls_(other.cls_),
              acquired_ns_(other.acquired_ns_) {}
        [[nodiscard]] PgConnection& get() noexcept { return *conn_; }
        [[nodiscard]] PgConnection* operator->() noexcept { return conn_.get(); }
        [[nodiscard]] PgConnection& operator*() noexcept { return *conn_; }
    private:
        PgPool* pool_ = nullptr;
        std::unique_ptr<PgConnection> conn_;
        DbClass cls_ = DbClass::PublicRead;
        std::int64_t acquired_ns_ = 0;
    };

    PgPool(PgConnectionConfig cfg, std::size_t max_connections = 32);
    ~PgPool();

    [[nodiscard]] Lease acquire(DbClass cls = DbClass::PublicRead);
    // Dedicated non-pooled connection for LISTEN/NOTIFY, pg_temp dedup sessions, or long-lived locks
    [[nodiscard]] std::unique_ptr<PgConnection> open_dedicated() const;
    [[nodiscard]] std::uint64_t p99_lease_us(DbClass cls) const noexcept;
    [[nodiscard]] const PgConnectionConfig& config() const noexcept { return cfg_; }

private:
    void release(std::unique_ptr<PgConnection> conn, DbClass cls, std::int64_t held_ns) noexcept;
    PgConnectionConfig cfg_;
    std::size_t max_size_;
    std::array<std::size_t, 4> class_caps_{};
    std::array<std::size_t, 4> class_active_{};
    std::size_t active_total_ = 0;
    std::mutex mu_;
    std::condition_variable cv_;
    std::vector<std::unique_ptr<PgConnection>> idle_;

    // Lock-free 64-slot ring buffer per DbClass for zero-overhead p99 lease telemetry
    struct alignas(64) LatencyRing {
        std::array<std::atomic<std::uint32_t>, 64> samples_us{};
        std::atomic<std::uint32_t> write_idx{0};
    };
    std::array<LatencyRing, 4> latency_rings_{};
};

namespace locks {
inline constexpr std::int64_t Ownership = 0x46535553'424C4F47LL;
inline constexpr std::int32_t HandoffClass = 0x46535553;
inline constexpr std::int32_t HandoffObject = 0x484E4446;
} // namespace locks

struct SchemaAdmission {
    bool article_summary = true;
    bool document_exports = false;
    bool admin_identity = false;
};

struct SchemaVerificationReport {
    bool ok = false;
    bool webp_media = false;
    bool root_comment_pow_installed = false;
    bool author_text_rebuild_installed = false;
    bool document_export_provider_current = false;
    int table_count = 0;
    std::vector<std::string> errors;
};

[[nodiscard]] SchemaVerificationReport verify_current_schema(PgConnection& conn, SchemaAdmission admission = {});

class InstanceLease {
public:
    explicit InstanceLease(const PgConnectionConfig& base_cfg);
    ~InstanceLease();
    InstanceLease(const InstanceLease&) = delete;
    InstanceLease& operator=(const InstanceLease&) = delete;

    SchemaVerificationReport start(SchemaAdmission admission = {});
    void stop() noexcept;

    [[nodiscard]] bool is_current() const noexcept {
        std::int64_t deadline = valid_until_ns_.load(std::memory_order_acquire);
        if (deadline <= 0) return false;
        if (monotonic_ns() < deadline) return true;
        valid_until_ns_.compare_exchange_strong(deadline, -2, std::memory_order_acq_rel);
        return false;
    }

    void require_current() const {
        if (!is_current()) throw PublicUnavailableError();
    }

    [[nodiscard]] int observe_age_ms() const;
    [[nodiscard]] bool webp_media() const noexcept { return report_.webp_media; }
    [[nodiscard]] bool root_comment_pow_installed() const noexcept { return report_.root_comment_pow_installed; }
    [[nodiscard]] bool author_text_rebuild_installed() const noexcept { return report_.author_text_rebuild_installed; }

    template <typename Fn>
    auto run_protected(PgPool& pool, Fn&& fn, IsolationLevel level = IsolationLevel::ReadCommitted) {
        auto conn_lease = pool.acquire();
        return run_protected_on(conn_lease.get(), std::forward<Fn>(fn), level);
    }

    template <typename Fn>
    auto run_protected_on(PgConnection& db, Fn&& fn, IsolationLevel level = IsolationLevel::ReadCommitted) {
        require_current();
        PgTransaction tx(db, level, false);
        enter_protected_tx(db);
        if constexpr (std::is_void_v<std::invoke_result_t<Fn, PgConnection&>>) {
            fn(db);
            require_current();
            tx.commit();
            require_current();
        } else {
            auto result = fn(db);
            require_current();
            tx.commit();
            require_current();
            return result;
        }
    }

private:
    void enter_protected_tx(PgConnection& db);
    bool verify_ownership_on(PgConnection& db);
    void heartbeat_loop();

    PgConnectionConfig cfg_;
    std::unique_ptr<PgConnection> owner_;
    std::int32_t owner_pid_ = 0;
    std::int64_t owner_backend_start_us_ = 0;
    SchemaVerificationReport report_{};
    mutable std::atomic<std::int64_t> valid_until_ns_{-1};
    std::atomic<bool> stop_requested_{false};
    std::jthread monitor_thread_;
};

} // namespace fsus::pg
