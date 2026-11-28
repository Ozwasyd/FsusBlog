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
    static PgParam uuid_array(std::span<const Uuid> vals);
};

struct PgCell {
    bool is_null = true;
    bool is_binary = false;
    std::uint32_t type_oid = 0;
    std::vector<std::uint8_t> bytes;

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

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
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
        Lease(PgPool& pool, std::unique_ptr<PgConnection> conn) noexcept : pool_(&pool), conn_(std::move(conn)) {}
        ~Lease();
        Lease(const Lease&) = delete;
        Lease& operator=(const Lease&) = delete;
        Lease(Lease&& other) noexcept : pool_(std::exchange(other.pool_, nullptr)), conn_(std::move(other.conn_)) {}
        [[nodiscard]] PgConnection& get() noexcept { return *conn_; }
        [[nodiscard]] PgConnection* operator->() noexcept { return conn_.get(); }
        [[nodiscard]] PgConnection& operator*() noexcept { return *conn_; }
    private:
        PgPool* pool_ = nullptr;
        std::unique_ptr<PgConnection> conn_;
    };

    PgPool(PgConnectionConfig cfg, std::size_t max_connections = 32);
    ~PgPool();

    [[nodiscard]] Lease acquire();
    [[nodiscard]] const PgConnectionConfig& config() const noexcept { return cfg_; }

private:
    void release(std::unique_ptr<PgConnection> conn) noexcept;
    PgConnectionConfig cfg_;
    std::size_t max_size_;
    std::size_t active_total_ = 0;
    std::mutex mu_;
    std::condition_variable cv_;
    std::vector<std::unique_ptr<PgConnection>> idle_;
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
