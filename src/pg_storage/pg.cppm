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

class PgCommitRolledBackError final : public PgError {
public:
    PgCommitRolledBackError() : PgError("PostgreSQL rolled back the transaction instead of committing.") {}
};

namespace wire_detail {

// Transport-independent framing. A returned view is valid until the next
// read advance, writable-span request or reset. Call writable() only after
// take() returns false, then commit just the bytes written to that span.
struct MessageView {
    char type = 0;
    std::span<const std::uint8_t> body;
};

class MessageReader {
public:
    static constexpr std::size_t BufferCapacity = 131'072;
    [[nodiscard]] bool take(MessageView& out);
    [[nodiscard]] std::span<std::uint8_t> writable() noexcept;
    void commit(std::size_t bytes);
    void reset() noexcept;
    void shrink_idle_buffers() noexcept;
    [[nodiscard]] bool has_buffered() const noexcept { return begin_ != end_ || needed_ != 0; }

private:
    std::array<std::uint8_t, BufferCapacity> buffer_{};
    std::unique_ptr<std::uint8_t[]> overflow_;
    std::size_t overflow_capacity_ = 0;
    std::size_t begin_ = 0;
    std::size_t end_ = 0;
    std::size_t needed_ = 0;
    std::size_t overflow_filled_ = 0;
    char pending_type_ = 0;
};

} // namespace wire_detail

enum class PgSslMode : std::uint8_t {
    Disable = 0,
    Prefer = 1,
    Require = 2,
    VerifyCa = 3,
    VerifyFull = 4,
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
    PgSslMode ssl_mode = PgSslMode::VerifyFull; // Fail-closed default for all TCP connections!
    bool ssl_mode_explicit = false;
    std::string ssl_root_cert;
    bool ssl_pq_only = false;

    [[nodiscard]] static PgConnectionConfig parse(std::string_view conn_str);
};

// Strong-typed OID tags for variadic PgConnection::*_args binding and PgRow::unpack
struct PgJsonb { std::string_view value; };
struct PgTimestamptz { std::int64_t unix_ms = 0; };
struct PgDateArray { std::span<const std::string> values; };
struct PgUnixMs {
    std::int64_t value = 0;
    constexpr operator std::int64_t() const noexcept { return value; }
};

// Small-Buffer-Optimized (48-byte inline SBO) + zero-copy borrowed-span PostgreSQL parameter:
// zero heap allocs for bool/i16/i32/i64/f64/uuid/timestamptz/SHA-384 digests/short text,
// AND zero heap allocs/double-copies for synchronous borrowed text/jsonb/bytea bindings.
struct PgParam {
    static constexpr std::size_t InlineCap = 48;

    std::uint32_t type_oid = 0;
    bool is_null = true;
    bool is_binary = false;
    bool use_heap = false;
    bool use_borrowed = false;
    std::uint8_t inline_len = 0;
    const std::uint8_t* borrowed_ptr = nullptr;
    std::size_t borrowed_len = 0;
    std::array<std::uint8_t, InlineCap> inline_buf{};
    std::vector<std::uint8_t> raw;

    [[nodiscard]] std::span<const std::uint8_t> data_span() const noexcept {
        if (is_null) return {};
        if (use_borrowed) return std::span<const std::uint8_t>(borrowed_ptr, borrowed_len);
        if (use_heap) return raw;
        return std::span<const std::uint8_t>(inline_buf.data(), inline_len);
    }

    static PgParam null(std::uint32_t oid_hint = 0) noexcept {
        PgParam p;
        p.type_oid = oid_hint;
        p.is_null = true;
        return p;
    }
    static PgParam boolean(bool v) noexcept;
    static PgParam i16(std::int16_t v) noexcept;
    static PgParam i32(std::int32_t v) noexcept;
    static PgParam i64(std::int64_t v) noexcept;
    static PgParam f64(double v) noexcept;
    static PgParam text(std::string_view s);
    static PgParam jsonb(std::string_view json_str);
    static PgParam bytea(std::span<const std::uint8_t> b);
    // Non-owning borrowed views: caller guarantees backing memory outlives the PG call.
    static PgParam text_view(std::string_view s) noexcept {
        PgParam p;
        p.type_oid = oid::Text;
        p.is_null = false;
        p.is_binary = false;
        p.use_borrowed = true;
        p.borrowed_ptr = reinterpret_cast<const std::uint8_t*>(s.data());
        p.borrowed_len = s.size();
        return p;
    }
    static PgParam jsonb_view(std::string_view json_str) noexcept {
        PgParam p;
        p.type_oid = oid::Jsonb;
        p.is_null = false;
        p.is_binary = false;
        p.use_borrowed = true;
        p.borrowed_ptr = reinterpret_cast<const std::uint8_t*>(json_str.data());
        p.borrowed_len = json_str.size();
        return p;
    }
    static PgParam bytea_view(std::span<const std::uint8_t> b) noexcept {
        PgParam p;
        p.type_oid = oid::Bytea;
        p.is_null = false;
        p.is_binary = true;
        p.use_borrowed = true;
        p.borrowed_ptr = b.data();
        p.borrowed_len = b.size();
        return p;
    }
    static PgParam uuid(const Uuid& u) noexcept;
    static PgParam timestamptz_ms(std::int64_t unix_ms) noexcept;
    static PgParam i32_array(std::span<const std::int32_t> vals);
    static PgParam i64_array(std::span<const std::int64_t> vals);
    static PgParam text_array(std::span<const std::string> vals);
    static PgParam date_array(std::span<const std::string> iso_dates);
    static PgParam uuid_array(std::span<const Uuid> vals);

    // Unified type-safe conversion overloads for variadic *_args APIs
    static PgParam from(const PgParam& v) { return v; }
    static PgParam from(std::nullptr_t) noexcept { return null(); }
    static PgParam from(bool v) noexcept { return boolean(v); }
    static PgParam from(std::int16_t v) noexcept { return i16(v); }
    static PgParam from(std::int32_t v) noexcept { return i32(v); }
    static PgParam from(std::int64_t v) noexcept { return i64(v); }
    static PgParam from(double v) noexcept { return f64(v); }
    static PgParam from(std::string_view v) { return text(v); }
    static PgParam from(const std::string& v) { return text(v); }
    static PgParam from(const char* v) { return v ? text(v) : null(oid::Text); }
    static PgParam from(const Uuid& v) noexcept { return uuid(v); }
    static PgParam from(PgJsonb v) { return jsonb(v.value); }
    static PgParam from(PgTimestamptz v) noexcept { return timestamptz_ms(v.unix_ms); }
    static PgParam from(PgDateArray v) { return date_array(v.values); }
    template <std::size_t E>
    static PgParam from(std::span<const std::uint8_t, E> v) { return bytea(v); }
    static PgParam from(const std::vector<std::uint8_t>& v) { return bytea(v); }
    template <std::size_t N>
    static PgParam from(const std::array<std::uint8_t, N>& v) { return bytea(v); }
    static PgParam from(std::span<const std::int32_t> v) { return i32_array(v); }
    static PgParam from(const std::vector<std::int32_t>& v) { return i32_array(v); }
    static PgParam from(std::span<const std::int64_t> v) { return i64_array(v); }
    static PgParam from(const std::vector<std::int64_t>& v) { return i64_array(v); }
    static PgParam from(std::span<const std::string> v) { return text_array(v); }
    static PgParam from(const std::vector<std::string>& v) { return text_array(v); }
    template <std::size_t N>
    static PgParam from(const std::array<std::string, N>& v) { return text_array(v); }
    static PgParam from(std::span<const Uuid> v) { return uuid_array(v); }
    static PgParam from(const std::vector<Uuid>& v) { return uuid_array(v); }
    template <typename T>
    static PgParam from(const std::optional<T>& v) {
        return v.has_value() ? from(*v) : null();
    }

    // Zero-copy borrowed conversion for synchronous PgConnection::*_args calls (args outlive the call).
    static PgParam from_borrowed(std::string_view v) noexcept { return text_view(v); }
    static PgParam from_borrowed(const std::string& v) noexcept { return text_view(v); }
    static PgParam from_borrowed(const char* v) noexcept { return v ? text_view(v) : null(oid::Text); }
    static PgParam from_borrowed(PgJsonb v) noexcept { return jsonb_view(v.value); }
    template <std::size_t E>
    static PgParam from_borrowed(std::span<const std::uint8_t, E> v) noexcept { return bytea_view(v); }
    static PgParam from_borrowed(const std::vector<std::uint8_t>& v) noexcept { return bytea_view(v); }
    template <std::size_t N>
    static PgParam from_borrowed(const std::array<std::uint8_t, N>& v) noexcept { return bytea_view(v); }
    template <typename T>
    static PgParam from_borrowed(const std::optional<T>& v) {
        return v.has_value() ? from_borrowed(*v) : null();
    }
    template <typename T>
    static PgParam from_borrowed(const T& v) { return from(v); }
};

template <typename T>
concept PgBindable = requires(const T& v) {
    { PgParam::from(v) } -> std::same_as<PgParam>;
};

// Small-Buffer-Optimized (48-byte inline SSO) PostgreSQL cell: zero heap allocs for scalars, UUIDs, and SHA-384 digests
struct PgCell {
    static constexpr std::size_t InlineCap = 48;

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

    template <typename T>
    [[nodiscard]] T as() const {
        if constexpr (std::same_as<T, bool>) return as_bool();
        else if constexpr (std::same_as<T, std::int16_t>) return as_i16();
        else if constexpr (std::same_as<T, std::int32_t>) return as_i32();
        else if constexpr (std::same_as<T, std::int64_t>) return as_i64();
        else if constexpr (std::same_as<T, double>) return as_f64();
        else if constexpr (std::same_as<T, std::string>) return as_str();
        else if constexpr (std::same_as<T, std::string_view>) return as_str_view();
        else if constexpr (std::same_as<T, std::vector<std::uint8_t>>) return as_bytes();
        else if constexpr (std::same_as<T, Uuid>) return as_uuid();
        else if constexpr (std::same_as<T, PgUnixMs>) return PgUnixMs{as_unix_ms()};
        else if constexpr (std::same_as<T, std::vector<std::int32_t>>) return as_i32_array();
        else if constexpr (std::same_as<T, std::vector<std::int64_t>>) return as_i64_array();
        else if constexpr (std::same_as<T, std::vector<std::string>>) return as_text_array();
        else if constexpr (requires { typename T::value_type; } && std::same_as<T, std::optional<typename T::value_type>>) {
            if (is_null) return std::nullopt;
            return as<typename T::value_type>();
        } else {
            static_assert(!sizeof(T), "Unsupported PgCell::as<T>() target type");
        }
    }
};

struct PgNotification {
    std::int32_t backend_pid = 0;
    std::string channel;
    std::string payload;
};

// Zero-overhead PostgreSQL COPY (FORMAT BINARY) tuple builder (fuses V2 Npgsql BeginBinaryImport)
class PgBinaryCopyWriter {
public:
    explicit PgBinaryCopyWriter(std::size_t reserve_bytes = 4096) {
        buf_.reserve(std::max<std::size_t>(reserve_bytes, 64));
        static constexpr std::uint8_t kHeader[19] = {
            'P', 'G', 'C', 'O', 'P', 'Y', '\n', 0xFF, '\r', '\n', '\0',
            0, 0, 0, 0, // flags
            0, 0, 0, 0  // header extension length
        };
        buf_.insert(buf_.end(), std::begin(kHeader), std::end(kHeader));
    }

    void reserve(std::size_t bytes) { buf_.reserve(bytes); }

    void begin_row(std::int16_t num_cols) {
        std::uint8_t tmp[2];
        write_i16_be(tmp, num_cols);
        buf_.insert(buf_.end(), tmp, tmp + 2);
    }
    void field_null() {
        std::uint8_t tmp[4];
        write_i32_be(tmp, -1);
        buf_.insert(buf_.end(), tmp, tmp + 4);
    }
    void field_i32(std::int32_t v) {
        std::uint8_t tmp[8];
        write_i32_be(tmp, 4);
        write_i32_be(tmp + 4, v);
        buf_.insert(buf_.end(), tmp, tmp + 8);
    }
    void field_i64(std::int64_t v) {
        std::uint8_t tmp[12];
        write_i32_be(tmp, 8);
        write_i64_be(tmp + 4, v);
        buf_.insert(buf_.end(), tmp, tmp + 12);
    }
    void field_bool(bool v) {
        std::uint8_t tmp[5];
        write_i32_be(tmp, 1);
        tmp[4] = v ? 1 : 0;
        buf_.insert(buf_.end(), tmp, tmp + 5);
    }
    void field_uuid(const Uuid& u) {
        std::uint8_t tmp[20];
        write_i32_be(tmp, 16);
        std::memcpy(tmp + 4, u.bytes.data(), 16);
        buf_.insert(buf_.end(), tmp, tmp + 20);
    }
    void field_bytes(std::span<const std::uint8_t> b) {
        std::uint8_t len_be[4];
        write_i32_be(len_be, static_cast<std::int32_t>(b.size()));
        buf_.insert(buf_.end(), len_be, len_be + 4);
        if (!b.empty()) buf_.insert(buf_.end(), b.data(), b.data() + b.size());
    }
    void field_text(std::string_view s) {
        field_bytes(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(s.data()), s.size()));
    }

    template <typename... Args>
    void write_row(const Args&... args) {
        begin_row(static_cast<std::int16_t>(sizeof...(Args)));
        (write_one_field(args), ...);
    }

    [[nodiscard]] std::vector<std::uint8_t> finish() {
        std::uint8_t tmp[2];
        write_i16_be(tmp, -1); // binary COPY trailer
        buf_.insert(buf_.end(), tmp, tmp + 2);
        return std::move(buf_);
    }

private:
    template <typename T>
    void write_one_field(const T& v) {
        using D = std::remove_cvref_t<T>;
        if constexpr (std::same_as<D, std::nullptr_t>) field_null();
        else if constexpr (std::same_as<D, bool>) field_bool(v);
        else if constexpr (std::same_as<D, std::int32_t>) field_i32(v);
        else if constexpr (std::same_as<D, std::int64_t>) field_i64(v);
        else if constexpr (std::same_as<D, Uuid>) field_uuid(v);
        else if constexpr (std::convertible_to<D, std::string_view>) field_text(v);
        else if constexpr (std::convertible_to<D, std::span<const std::uint8_t>>) field_bytes(v);
        else if constexpr (requires { typename D::value_type; } && std::same_as<D, std::optional<typename D::value_type>>) {
            if (v.has_value()) write_one_field(*v);
            else field_null();
        } else {
            static_assert(!sizeof(D), "Unsupported PgBinaryCopyWriter field type");
        }
    }

    std::vector<std::uint8_t> buf_;
};

// Streaming 256 KiB framed PostgreSQL COPY (FORMAT BINARY) sink (uninitialized raw buffer, zero zerofill!).
class PgBinaryCopyStream {
public:
    using FlushFn = void (*)(void*, std::span<const std::uint8_t>);

    PgBinaryCopyStream(void* ctx, FlushFn flush_fn)
        : ctx_(ctx), flush_fn_(flush_fn), cap_(kChunkBytes + 4096),
          buf_(std::make_unique_for_overwrite<std::uint8_t[]>(cap_)) {
        static constexpr std::uint8_t kHeader[19] = {
            'P', 'G', 'C', 'O', 'P', 'Y', '\n', 0xFF, '\r', '\n', '\0',
            0, 0, 0, 0,
            0, 0, 0, 0
        };
        std::memcpy(buf_.get(), kHeader, sizeof(kHeader));
        len_ = sizeof(kHeader);
    }

    void begin_row(std::int16_t num_cols) {
        maybe_flush();
        std::uint8_t* p = reserve_uninit(2);
        write_i16_be(p, num_cols);
    }
    void field_null() {
        std::uint8_t* p = reserve_uninit(4);
        write_i32_be(p, -1);
    }
    void field_i32(std::int32_t v) {
        std::uint8_t* p = reserve_uninit(8);
        write_i32_be(p, 4);
        write_i32_be(p + 4, v);
    }
    void field_i64(std::int64_t v) {
        std::uint8_t* p = reserve_uninit(12);
        write_i32_be(p, 8);
        write_i64_be(p + 4, v);
    }
    void field_bool(bool v) {
        std::uint8_t* p = reserve_uninit(5);
        write_i32_be(p, 1);
        p[4] = v ? 1 : 0;
    }
    void field_uuid(const Uuid& u) {
        std::uint8_t* p = reserve_uninit(20);
        write_i32_be(p, 16);
        std::memcpy(p + 4, u.bytes.data(), 16);
    }
    void field_bytes(std::span<const std::uint8_t> b) {
        std::uint8_t* p = reserve_uninit(4 + b.size());
        write_i32_be(p, static_cast<std::int32_t>(b.size()));
        if (!b.empty()) std::memcpy(p + 4, b.data(), b.size());
    }
    void field_text(std::string_view s) {
        field_bytes(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(s.data()), s.size()));
    }

    template <typename... Args>
    void write_row(const Args&... args) {
        begin_row(static_cast<std::int16_t>(sizeof...(Args)));
        (write_one_field(args), ...);
    }

    void flush_chunk() {
        if (len_ > 0) {
            flush_fn_(ctx_, std::span<const std::uint8_t>(buf_.get(), len_));
            len_ = 0;
        }
    }

    void finish() {
        std::uint8_t* p = reserve_uninit(2);
        write_i16_be(p, -1);
        flush_chunk();
    }

private:
    static constexpr std::size_t kChunkBytes = 262144;

    [[gnu::always_inline]] inline std::uint8_t* reserve_uninit(std::size_t n) {
        if (len_ + n > cap_) [[unlikely]] grow(len_ + n);
        std::uint8_t* p = buf_.get() + len_;
        len_ += n;
        return p;
    }

    [[gnu::noinline]] void grow(std::size_t need) {
        std::size_t new_cap = cap_ * 2;
        while (new_cap < need) new_cap *= 2;
        auto nb = std::make_unique_for_overwrite<std::uint8_t[]>(new_cap);
        if (len_ > 0) std::memcpy(nb.get(), buf_.get(), len_);
        buf_ = std::move(nb);
        cap_ = new_cap;
    }

    void maybe_flush() {
        if (len_ >= kChunkBytes) flush_chunk();
    }

    template <typename T>
    void write_one_field(const T& v) {
        using D = std::remove_cvref_t<T>;
        if constexpr (std::same_as<D, std::nullptr_t>) field_null();
        else if constexpr (std::same_as<D, bool>) field_bool(v);
        else if constexpr (std::same_as<D, std::int32_t>) field_i32(v);
        else if constexpr (std::same_as<D, std::int64_t>) field_i64(v);
        else if constexpr (std::same_as<D, Uuid>) field_uuid(v);
        else if constexpr (std::convertible_to<D, std::string_view>) field_text(v);
        else if constexpr (std::convertible_to<D, std::span<const std::uint8_t>>) field_bytes(v);
        else if constexpr (requires { typename D::value_type; } && std::same_as<D, std::optional<typename D::value_type>>) {
            if (v.has_value()) write_one_field(*v);
            else field_null();
        } else {
            static_assert(!sizeof(D), "Unsupported PgBinaryCopyStream field type");
        }
    }

    void* ctx_ = nullptr;
    FlushFn flush_fn_ = nullptr;
    std::size_t len_ = 0;
    std::size_t cap_ = 0;
    std::unique_ptr<std::uint8_t[]> buf_;
};

// Zero-copy streaming row view pointing directly into PgConnection's 128 KiB socket RX buffer!
// Valid only for the duration of the row callback; eliminates PgRow / PgCell / vector heap churn on bulk scans.
class PgRowView {
public:
    struct CellSlice {
        const std::uint8_t* ptr = nullptr;
        std::size_t len = 0;
        std::uint32_t type_oid = 0;
        bool is_null = true;
        bool is_binary = false;
    };

    struct CompactCell {
        const std::uint8_t* ptr = nullptr;
        std::int32_t len = -1; // < 0 means SQL NULL
    };

    struct ColMeta {
        std::uint32_t type_oid = 0;
        bool is_binary = false;
        bool want_binary = false;
    };

    PgRowView(const CellSlice* cells, std::size_t count) noexcept : cells_(cells), count_(count) {}
    PgRowView(const CompactCell* fast_cells, const ColMeta* cols, std::size_t col_count, std::size_t count) noexcept
        : fast_cells_(fast_cells), cols_(cols), col_count_(col_count), count_(count) {}

    [[nodiscard]] std::size_t size() const noexcept { return count_; }
    [[nodiscard]] bool is_null(std::size_t idx) const noexcept {
        if (idx >= count_) return true;
        if (fast_cells_ != nullptr) [[likely]] return fast_cells_[idx].len < 0;
        return cells_[idx].is_null;
    }
    [[nodiscard]] std::uint32_t type_oid(std::size_t idx) const noexcept {
        if (idx >= count_) return 0;
        if (fast_cells_ != nullptr) [[likely]] return idx < col_count_ ? cols_[idx].type_oid : 0u;
        return cells_[idx].type_oid;
    }
    [[nodiscard]] bool is_binary(std::size_t idx) const noexcept {
        if (idx >= count_) return false;
        if (fast_cells_ != nullptr) [[likely]] return idx < col_count_ && cols_[idx].is_binary;
        return cells_[idx].is_binary;
    }
    [[nodiscard]] std::span<const std::uint8_t> raw_span(std::size_t idx) const noexcept {
        if (idx >= count_) return {};
        if (fast_cells_ != nullptr) [[likely]] {
            const auto len = fast_cells_[idx].len;
            if (len < 0) return {};
            return std::span<const std::uint8_t>(fast_cells_[idx].ptr, static_cast<std::size_t>(len));
        }
        if (cells_[idx].is_null) return {};
        return std::span<const std::uint8_t>(cells_[idx].ptr, cells_[idx].len);
    }

    struct CellLookup {
        std::span<const std::uint8_t> raw;
        std::uint32_t type_oid = 0;
        bool is_null = true;
        bool is_binary = false;
    };

    [[nodiscard]] CellLookup lookup_cell(std::size_t idx) const noexcept {
        if (idx >= count_) [[unlikely]] return {};
        if (fast_cells_ != nullptr) [[likely]] {
            const auto& c = fast_cells_[idx];
            if (c.len < 0) return {};
            const bool has_meta = idx < col_count_;
            return {
                std::span<const std::uint8_t>(c.ptr, static_cast<std::size_t>(c.len)),
                has_meta ? cols_[idx].type_oid : 0u,
                false,
                has_meta && cols_[idx].is_binary,
            };
        }
        const auto& c = cells_[idx];
        if (c.is_null) return {};
        return {std::span<const std::uint8_t>(c.ptr, c.len), c.type_oid, false, c.is_binary};
    }

    [[nodiscard]] bool as_bool(std::size_t idx, bool def = false) const noexcept;
    [[nodiscard]] std::int16_t as_i16(std::size_t idx, std::int16_t def = 0) const noexcept;
    [[nodiscard]] std::vector<std::int32_t> as_i32_array(std::size_t idx) const;
    [[nodiscard]] std::int32_t as_i32(std::size_t idx, std::int32_t def = 0) const noexcept;
    [[nodiscard]] std::int64_t as_i64(std::size_t idx, std::int64_t def = 0) const noexcept;
    [[nodiscard]] double as_f64(std::size_t idx, double def = 0.0) const;
    [[nodiscard]] std::string_view as_str_view(std::size_t idx) const noexcept;
    [[nodiscard]] std::string as_str(std::size_t idx) const;
    [[nodiscard]] std::span<const std::uint8_t> as_bytes_view(std::size_t idx) const noexcept;
    [[nodiscard]] std::vector<std::uint8_t> as_bytes(std::size_t idx) const;
    [[nodiscard]] Uuid as_uuid(std::size_t idx) const noexcept;
    [[nodiscard]] std::int64_t as_unix_ms(std::size_t idx) const;

    template <typename T>
    [[nodiscard]] T as(std::size_t idx) const {
        if constexpr (std::same_as<T, bool>) return as_bool(idx);
        else if constexpr (std::same_as<T, std::int16_t>) return as_i16(idx);
        else if constexpr (std::same_as<T, std::int32_t>) return as_i32(idx);
        else if constexpr (std::same_as<T, std::int64_t>) return as_i64(idx);
        else if constexpr (std::same_as<T, double>) return as_f64(idx);
        else if constexpr (std::same_as<T, std::string>) return as_str(idx);
        else if constexpr (std::same_as<T, std::string_view>) return as_str_view(idx);
        else if constexpr (std::same_as<T, std::span<const std::uint8_t>>) return as_bytes_view(idx);
        else if constexpr (std::same_as<T, std::vector<std::uint8_t>>) return as_bytes(idx);
        else if constexpr (std::same_as<T, Uuid>) return as_uuid(idx);
        else if constexpr (std::same_as<T, PgUnixMs>) return PgUnixMs{as_unix_ms(idx)};
        else if constexpr (requires { typename T::value_type; } && std::same_as<T, std::optional<typename T::value_type>>) {
            if (is_null(idx)) return std::nullopt;
            return as<typename T::value_type>(idx);
        } else {
            static_assert(!sizeof(T), "Unsupported PgRowView::as<T>() target type");
        }
    }

    template <typename... Ts>
    [[nodiscard]] std::tuple<Ts...> unpack() const {
        return [&]<std::size_t... Is>(std::index_sequence<Is...>) {
            return std::tuple<Ts...>{as<Ts>(Is)...};
        }(std::index_sequence_for<Ts...>{});
    }

private:
    const CompactCell* fast_cells_ = nullptr;
    const ColMeta* cols_ = nullptr;
    std::size_t col_count_ = 0;
    const CellSlice* cells_ = nullptr;
    std::size_t count_ = 0;
};

// Non-owning 16-byte row callback reference (zero heap allocation for capturing lambdas in query_each).
class PgRowCallbackRef {
public:
    constexpr PgRowCallbackRef() noexcept = default;
    constexpr PgRowCallbackRef(std::nullptr_t) noexcept {}
    PgRowCallbackRef(const std::function<void(const PgRowView&)>& fn) noexcept
        : ctx_(fn ? const_cast<void*>(static_cast<const void*>(&fn)) : nullptr),
          invoke_(fn ? &call_std_fn : nullptr) {}
    template <typename Fn>
        requires (!std::same_as<std::remove_cvref_t<Fn>, PgRowCallbackRef> &&
                  !std::same_as<std::remove_cvref_t<Fn>, std::function<void(const PgRowView&)>> &&
                  std::invocable<Fn&, const PgRowView&>)
    PgRowCallbackRef(Fn&& fn) noexcept
        : ctx_(const_cast<void*>(static_cast<const void*>(std::addressof(fn)))),
          invoke_(&call_typed<std::remove_reference_t<Fn>>) {}

    [[nodiscard]] constexpr explicit operator bool() const noexcept { return invoke_ != nullptr; }
    void operator()(const PgRowView& row) const { invoke_(ctx_, row); }

private:
    void* ctx_ = nullptr;
    void (*invoke_)(void*, const PgRowView&) = nullptr;

    static void call_std_fn(void* p, const PgRowView& r) {
        (*static_cast<const std::function<void(const PgRowView&)>*>(p))(r);
    }
    template <typename Fn>
    static void call_typed(void* p, const PgRowView& r) {
        (*static_cast<Fn*>(p))(r);
    }
};

// Owning 48-byte SBO row callback for PgPipelineItem (zero heap allocation for lambdas up to 6 captured refs/ptrs,
// lifetime-safe for temporaries inside std::array/std::vector pipeline initializers, heap fallback if >48B).
class PgRowCallback {
public:
    static constexpr std::size_t kInlineBytes = 48;

    PgRowCallback() noexcept = default;
    PgRowCallback(std::nullptr_t) noexcept {}
    ~PgRowCallback() noexcept { reset(); }

    PgRowCallback(const PgRowCallback& other) {
        if (other.ops_) {
            other.ops_->copy(other.storage_, storage_);
            ops_ = other.ops_;
        }
    }
    PgRowCallback& operator=(const PgRowCallback& other) {
        if (this != &other) {
            PgRowCallback tmp(other);
            *this = std::move(tmp);
        }
        return *this;
    }
    PgRowCallback(PgRowCallback&& other) noexcept {
        if (other.ops_) {
            other.ops_->move(other.storage_, storage_);
            ops_ = other.ops_;
            other.ops_ = nullptr;
        }
    }
    PgRowCallback& operator=(PgRowCallback&& other) noexcept {
        if (this != &other) {
            reset();
            if (other.ops_) {
                other.ops_->move(other.storage_, storage_);
                ops_ = other.ops_;
                other.ops_ = nullptr;
            }
        }
        return *this;
    }

    template <typename Fn>
        requires (!std::same_as<std::remove_cvref_t<Fn>, PgRowCallback> &&
                  !std::same_as<std::remove_cvref_t<Fn>, std::nullptr_t> &&
                  std::invocable<const std::remove_cvref_t<Fn>&, const PgRowView&>)
    PgRowCallback(Fn&& fn) {
        using F = std::remove_cvref_t<Fn>;
        if constexpr (std::same_as<F, std::function<void(const PgRowView&)>>) {
            if (!fn) return;
        }
        if constexpr (sizeof(F) <= kInlineBytes && alignof(F) <= alignof(std::max_align_t) &&
                      std::is_nothrow_move_constructible_v<F>) {
            new (storage_) F(std::forward<Fn>(fn));
            ops_ = &kInlineOps<F>;
        } else {
            F* ptr = new F(std::forward<Fn>(fn));
            std::memcpy(storage_, &ptr, sizeof(ptr));
            ops_ = &kHeapOps<F>;
        }
    }

    void reset() noexcept {
        if (ops_) {
            ops_->destroy(storage_);
            ops_ = nullptr;
        }
    }

    [[nodiscard]] explicit operator bool() const noexcept { return ops_ != nullptr; }
    void operator()(const PgRowView& row) const { ops_->invoke(storage_, row); }

private:
    struct Ops {
        void (*invoke)(const std::byte*, const PgRowView&);
        void (*copy)(const std::byte*, std::byte*);
        void (*move)(std::byte*, std::byte*) noexcept;
        void (*destroy)(std::byte*) noexcept;
    };

    template <typename F>
    static constexpr Ops kInlineOps = {
        [](const std::byte* src, const PgRowView& r) { (*std::launder(reinterpret_cast<const F*>(src)))(r); },
        [](const std::byte* src, std::byte* dst) { new (dst) F(*std::launder(reinterpret_cast<const F*>(src))); },
        [](std::byte* src, std::byte* dst) noexcept {
            F* s = std::launder(reinterpret_cast<F*>(src));
            new (dst) F(std::move(*s));
            s->~F();
        },
        [](std::byte* src) noexcept { std::launder(reinterpret_cast<F*>(src))->~F(); },
    };

    template <typename F>
    static constexpr Ops kHeapOps = {
        [](const std::byte* src, const PgRowView& r) {
            F* p = nullptr;
            std::memcpy(&p, src, sizeof(p));
            (*p)(r);
        },
        [](const std::byte* src, std::byte* dst) {
            F* p = nullptr;
            std::memcpy(&p, src, sizeof(p));
            F* cp = new F(*p);
            std::memcpy(dst, &cp, sizeof(cp));
        },
        [](std::byte* src, std::byte* dst) noexcept {
            std::memcpy(dst, src, sizeof(F*));
        },
        [](std::byte* src) noexcept {
            F* p = nullptr;
            std::memcpy(&p, src, sizeof(p));
            delete p;
        },
    };

    alignas(std::max_align_t) std::byte storage_[kInlineBytes];
    const Ops* ops_ = nullptr;
};

struct PgPipelineItem {
    std::string_view sql;
    std::span<const PgParam> params{};
    PgRowCallback on_row;
    bool skip_describe = false;
};

struct PgRow {
    std::vector<PgCell> cells;
    [[nodiscard]] const PgCell& operator[](std::size_t idx) const { return cells.at(idx); }
    [[nodiscard]] std::size_t size() const noexcept { return cells.size(); }

    template <typename... Ts>
    [[nodiscard]] std::tuple<Ts...> unpack() const {
        return [&]<std::size_t... Is>(std::index_sequence<Is...>) {
            return std::tuple<Ts...>{cells.at(Is).template as<Ts>()...};
        }(std::index_sequence_for<Ts...>{});
    }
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
    [[nodiscard]] bool is_tls_active() const noexcept;
    [[nodiscard]] bool tls_is_pq_kex() const noexcept;
    [[nodiscard]] std::string_view tls_group_name() const noexcept;
    [[nodiscard]] bool used_scram_channel_binding() const noexcept;
    [[nodiscard]] bool in_transaction() const noexcept;
    void set_command_timeout_ms(int timeout_ms);
    void shrink_idle_buffers() noexcept;
    void close() noexcept;

    void execute_batch_sql(std::string_view multi_sql);

    enum class QueryStep { NeedRead, NeedReadWrite, Yield, Complete };
    // One ordinary extended query on an idle connection. Connect and authenticate
    // first; bind parameters are copied, and row callbacks must not re-enter the
    // connection. Call advance only on the owning thread. Yield means reschedule
    // promptly, not wait for a socket event. Owners must also wake at the deadline.
    void start_query(std::string_view sql, std::span<const PgParam> params,
                     std::function<void(const PgRowView&)> on_row,
                     std::chrono::steady_clock::time_point deadline, bool binary_results = false);
    [[nodiscard]] QueryStep advance_query();
    [[nodiscard]] QueryStep advance_query_nothrow(std::exception_ptr& out_error) noexcept;
    [[nodiscard]] int query_socket() const noexcept;
    void cancel_query() noexcept; // An unsynchronized exchange is never returned to the pool.

    [[nodiscard]] PgResult query(std::string_view sql, std::span<const PgParam> params = {});
    // Zero-copy streaming query directly over the 64 KiB socket RX buffer (zero PgRow/PgCell/std::function allocations!)
    std::int64_t query_each(std::string_view sql, std::span<const PgParam> params,
                            PgRowCallbackRef on_row);
    // Native PostgreSQL v3 Pipeline Mode: pack N prepared/extended commands + ONE Sync into 1 network RTT!
    std::vector<std::int64_t> execute_pipeline(std::span<const PgPipelineItem> items);
    void execute_pipeline_discard(std::span<const PgPipelineItem> items);

    std::int64_t execute(std::string_view sql, std::span<const PgParam> params = {});
    [[nodiscard]] std::optional<PgCell> scalar(std::string_view sql, std::span<const PgParam> params = {});

    // Zero-heap-param variadic facades (pack PgBindable args into stack std::array<PgParam, N> with borrowed views -> non-template core)
    template <PgBindable... Args>
    [[nodiscard]] PgResult query_args(std::string_view sql, const Args&... args) {
        if constexpr (sizeof...(Args) == 0) {
            return query(sql);
        } else {
            std::array<PgParam, sizeof...(Args)> p = {PgParam::from_borrowed(args)...};
            return query(sql, p);
        }
    }

    template <PgBindable... Args>
    std::int64_t execute_args(std::string_view sql, const Args&... args) {
        if constexpr (sizeof...(Args) == 0) {
            return execute(sql);
        } else {
            std::array<PgParam, sizeof...(Args)> p = {PgParam::from_borrowed(args)...};
            return execute(sql, p);
        }
    }

    template <PgBindable... Args>
    [[nodiscard]] std::optional<PgCell> scalar_args(std::string_view sql, const Args&... args) {
        if constexpr (sizeof...(Args) == 0) {
            return scalar(sql);
        } else {
            std::array<PgParam, sizeof...(Args)> p = {PgParam::from_borrowed(args)...};
            return scalar(sql, p);
        }
    }

    template <typename RowFn, PgBindable... Args>
    std::int64_t query_each_args(std::string_view sql, RowFn&& on_row, const Args&... args) {
        if constexpr (sizeof...(Args) == 0) {
            return query_each(sql, {}, std::forward<RowFn>(on_row));
        } else {
            std::array<PgParam, sizeof...(Args)> p = {PgParam::from_borrowed(args)...};
            return query_each(sql, p, std::forward<RowFn>(on_row));
        }
    }

    // Native PG Wire v3 COPY ... FROM STDIN (FORMAT BINARY) bulk loader (buffer & streaming)
    std::int64_t copy_in_binary(std::string_view copy_sql, std::span<const std::uint8_t> binary_stream);
    std::int64_t copy_in_binary_stream(std::string_view copy_sql,
                                       const std::function<void(PgBinaryCopyStream&)>& producer);

    // Native PG Wire v3 LISTEN / async NotificationResponse reader (for dedicated non-pooled connections)
    void listen(std::string_view channel);
    [[nodiscard]] std::optional<PgNotification> poll_notification(int timeout_ms);

    // Telemetry counters for wire-protocol & prepared-cache observability
    [[nodiscard]] std::uint64_t prepared_cache_hits() const noexcept;
    [[nodiscard]] std::uint64_t prepared_cache_misses() const noexcept;

private:
    friend class PgTransaction;
    friend class InstanceLease;
    void execute_simple_query(std::string_view sql, std::string_view expected_tag);
    void execute_pipeline_impl(std::span<const PgPipelineItem> items, std::int64_t* out_affected, bool append_commit);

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
    struct AlreadyBegun {};
    PgTransaction(PgConnection& conn, IsolationLevel level = IsolationLevel::ReadCommitted, bool read_only = false);
    PgTransaction(PgConnection& conn, AlreadyBegun) noexcept : conn_(conn), active_(true) {}
    ~PgTransaction();
    PgTransaction(const PgTransaction&) = delete;
    PgTransaction& operator=(const PgTransaction&) = delete;

    void commit();
    // Run application row callbacks before deciding whether to commit.
    std::vector<std::int64_t> commit_with_pipeline(std::span<const PgPipelineItem> items);
    void commit_with_pipeline_discard(std::span<const PgPipelineItem> items);
    // Fuses items + COMMIT into 1 RTT even when non-throwing on_row callbacks capture RETURNING values.
    // Callers MUST ensure no on_row callback can throw to abort the transaction.
    void commit_fused_discard(std::span<const PgPipelineItem> items);
    void rollback() noexcept;
    [[nodiscard]] bool is_active() const noexcept { return active_; }
    [[nodiscard]] PgConnection& connection() noexcept { return conn_; }

private:
    friend class InstanceLease;
    static bool has_row_callbacks(std::span<const PgPipelineItem> items) noexcept;
    std::vector<std::int64_t> commit_fused(std::span<const PgPipelineItem> items);

    PgConnection& conn_;
    bool active_ = true;
};

class PgPool {
public:
    class Lease {
    public:
        Lease(PgPool& pool, std::unique_ptr<PgConnection> conn, DbClass cls = DbClass::PublicRead) noexcept
            : pool_(&pool), conn_(std::move(conn)), cls_(cls), acquired_ns_(pool.sample_lease_start_ns(cls)) {}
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

    // Explicit DbClass enforces 4-class bulkhead isolation at every caller.
    [[nodiscard]] Lease acquire(DbClass cls);
    [[nodiscard]] Lease acquire(DbClass cls, std::chrono::milliseconds timeout);
    // Never waits for a slot; establishing a connection can still block.
    [[nodiscard]] std::optional<Lease> try_acquire_available(DbClass cls);
    enum class AsyncStatus { Granted, TimedOut, Cancelled };
    using AsyncReply = std::function<void(AsyncStatus, std::optional<Lease>)>;
    // Borrow an existing healthy connection asynchronously. The callback
    // must return promptly and post SQL to its executor, not run it inline.
    // The caller must drain posted lease holders before destroying the pool.
    // False means the bounded queue rejected registration (no callback).
    [[nodiscard]] bool acquire_idle_async(DbClass cls, std::chrono::steady_clock::time_point deadline,
                                          std::stop_token cancel, AsyncReply reply);
    void prewarm(std::size_t count);
    // Dedicated non-pooled connection for LISTEN/NOTIFY, pg_temp dedup sessions, or long-lived locks
    [[nodiscard]] std::unique_ptr<PgConnection> open_dedicated() const;
    [[nodiscard]] std::uint64_t p99_lease_us(DbClass cls) const noexcept;
    // Only requests that waited for class/global capacity contribute; excludes connect and lease hold.
    [[nodiscard]] std::uint64_t p99_slot_wait_us(DbClass cls) const noexcept;
    [[nodiscard]] std::size_t waiting_for_slot(DbClass cls) const noexcept;
    [[nodiscard]] const PgConnectionConfig& config() const noexcept { return cfg_; }

private:
    static constexpr std::size_t kFastSlotCap = 64;
    static constexpr std::uint8_t kSlotEmpty = 0;
    static constexpr std::uint8_t kSlotIdle = 1;
    static constexpr std::uint8_t kSlotClaimed = 2;

    struct alignas(kCacheLine) FastSlot {
        std::atomic<std::uint8_t> state{kSlotEmpty};
        std::unique_ptr<PgConnection> conn;
    };
    struct alignas(kCacheLine) PaddedAtomicSize {
        std::atomic<std::size_t> value{0};
    };
    struct AsyncCancelWaker {
        PgPool* pool = nullptr;
        void operator()() const noexcept;
    };

    [[nodiscard]] std::int64_t sample_lease_start_ns(DbClass cls) const noexcept;
    [[nodiscard]] bool try_reserve_class(std::size_t ci) noexcept;
    [[nodiscard]] bool has_fast_idle() const noexcept;
    [[nodiscard]] std::unique_ptr<PgConnection> try_pop_fast_idle() noexcept;
    [[nodiscard]] bool try_push_fast_idle(std::unique_ptr<PgConnection>& conn) noexcept;
    void notify_sync_waiters_locked() noexcept;
    void release(std::unique_ptr<PgConnection> conn, DbClass cls, std::int64_t held_ns) noexcept;
    PgConnectionConfig cfg_;
    std::size_t max_size_;
    std::size_t fast_cap_ = 0;
    std::array<std::size_t, 4> class_caps_{};
    std::array<PaddedAtomicSize, 4> class_active_{};
    alignas(kCacheLine) std::atomic<std::size_t> total_waiters_{0};
    alignas(kCacheLine) std::atomic<std::size_t> capacity_waiters_{0};
    alignas(kCacheLine) std::atomic<std::uint64_t> fast_idle_mask_{0};
    std::array<std::atomic<bool>, 4> has_first_lease_sample_{};
    std::array<FastSlot, kFastSlotCap> fast_slots_{};
    std::size_t active_total_ = 0;
    std::array<std::size_t, 4> class_sync_waiters_{};
    std::mutex mu_;
    std::array<std::condition_variable, 4> class_cv_;
    std::vector<std::unique_ptr<PgConnection>> idle_;

    struct AsyncWait {
        DbClass cls;
        std::chrono::steady_clock::time_point deadline;
        std::stop_token cancel;
        AsyncReply reply;
        std::int64_t queued_ns;
        bool counted_capacity = false;
        std::optional<std::stop_callback<AsyncCancelWaker>> wake_on_cancel;
    };
    static constexpr std::size_t AsyncWaitCap = 256;
    static constexpr std::size_t kMaxAsyncSpawners = 2;
    std::condition_variable async_cv_;
    std::deque<std::unique_ptr<AsyncWait>> async_queue_;
    std::jthread async_worker_;
    std::condition_variable spawn_cv_;
    std::deque<std::unique_ptr<AsyncWait>> spawn_queue_;
    std::array<std::jthread, kMaxAsyncSpawners> spawn_workers_;
    bool async_stopping_ = false;
    void dispatch_async_waiters();
    void run_async_spawner();

    // Recent, approximate per-class telemetry, sampled separately for queue wait and lease hold.
    struct alignas(kCacheLine) LatencyRing {
        std::array<std::atomic<std::uint32_t>, 64> samples_us{};
        std::atomic<std::uint32_t> write_idx{0};
        void record(std::int64_t elapsed_ns) noexcept;
        [[nodiscard]] std::uint64_t p99_us() const noexcept;
    };
    std::array<LatencyRing, 4> latency_rings_{};
    std::array<LatencyRing, 4> slot_wait_rings_{};
    std::array<PaddedAtomicSize, 4> slot_waiters_{};
};

// Bounded, single-threaded readiness driver for already-acquired leases.
// Row/done callbacks must be short and may not block or stop the scheduler.
// Stop and drain this driver before destroying the source pool.
class PgQueryScheduler {
public:
    using Clock = std::chrono::steady_clock;
    using Row = std::function<void(const PgRowView&)>;
    using Done = std::function<void(std::exception_ptr)>;

    explicit PgQueryScheduler(std::size_t capacity = 64);
    ~PgQueryScheduler();
    PgQueryScheduler(const PgQueryScheduler&) = delete;
    PgQueryScheduler& operator=(const PgQueryScheduler&) = delete;
    // A rejected submission returns the lease and does not call done.
    // A successful one returns/discards its lease before calling done once.
    [[nodiscard]] bool submit(PgPool::Lease lease, std::string_view sql, std::span<const PgParam> params,
                              Clock::time_point deadline, std::stop_token cancel, Row row, Done done,
                              bool binary_results = false);
    void stop() noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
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

namespace lease_detail {

inline constexpr std::int64_t kStopped = -1;
inline constexpr std::int64_t kDead = -2;

[[nodiscard]] inline bool replace_observed_deadline(
    std::atomic<std::int64_t>& deadline, std::int64_t& observed, std::int64_t next) noexcept {
    return observed > 0 && deadline.compare_exchange_strong(observed, next, std::memory_order_acq_rel);
}

template<class ReadClock>
[[nodiscard]] inline bool check_current(std::atomic<std::int64_t>& deadline,
                                        std::int64_t& observed, ReadClock read_clock) noexcept {
    while (observed > 0) {
        if (read_clock() < observed) return true;
        if (replace_observed_deadline(deadline, observed, kDead)) return false;
        // A concurrent renewal may already be expired by the time this reader sees it.
    }
    return false;
}

inline void mark_dead(std::atomic<std::int64_t>& deadline) noexcept {
    auto observed = deadline.load(std::memory_order_acquire);
    while (observed > 0 && !replace_observed_deadline(deadline, observed, kDead)) {}
}

} // namespace lease_detail

class InstanceLease {
public:
    explicit InstanceLease(const PgConnectionConfig& base_cfg);
    ~InstanceLease();
    InstanceLease(const InstanceLease&) = delete;
    InstanceLease& operator=(const InstanceLease&) = delete;

    SchemaVerificationReport start(SchemaAdmission admission = {});
    void stop() noexcept;

    [[nodiscard]] bool is_current() const noexcept {
        auto observed = valid_until_ns_.load(std::memory_order_acquire);
        return lease_detail::check_current(valid_until_ns_, observed, [] { return monotonic_ns(); });
    }

    [[nodiscard]] const std::atomic<std::int64_t>* valid_until_ns_ptr() const noexcept {
        return &valid_until_ns_;
    }

    void require_current() const {
        if (!is_current()) throw PublicUnavailableError();
    }

    [[nodiscard]] int observe_age_ms() const;
    [[nodiscard]] bool webp_media() const noexcept { return report_.webp_media; }
    [[nodiscard]] bool root_comment_pow_installed() const noexcept { return report_.root_comment_pow_installed; }
    [[nodiscard]] bool author_text_rebuild_installed() const noexcept { return report_.author_text_rebuild_installed; }

    template <typename Fn>
    auto run_protected(PgPool& pool, Fn&& fn, IsolationLevel level = IsolationLevel::ReadCommitted,
                       DbClass cls = DbClass::PublicRead) {
        auto conn_lease = pool.acquire(cls);
        return run_protected_on(conn_lease.get(), std::forward<Fn>(fn), level);
    }

    template <typename Fn>
    auto run_protected_on(PgConnection& db, Fn&& fn, IsolationLevel level = IsolationLevel::ReadCommitted) {
        require_current();
        begin_and_enter_protected_tx(db, level);
        PgTransaction tx(db, PgTransaction::AlreadyBegun{});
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

    // Variant exposing PgTransaction& so callers can fuse their final write pipeline + COMMIT into 1 RTT
    // (after checking require_current()), while still enforcing pre-commit & post-commit lease fencing.
    template <typename Fn>
    void run_protected_tx_on(PgConnection& db, Fn&& fn, IsolationLevel level = IsolationLevel::ReadCommitted) {
        require_current();
        begin_and_enter_protected_tx(db, level);
        PgTransaction tx(db, PgTransaction::AlreadyBegun{});
        fn(db, tx);
        if (tx.is_active()) {
            require_current();
            tx.commit();
        }
        require_current();
    }

    // Fuses BEGIN + pg_advisory_xact_lock_shared + fail-closed SQL lease guard + prelude queries into 1 RTT,
    // leaving the transaction open for subsequent statements and optional fused COMMIT.
    template <typename Fn>
    void run_protected_tx_with_prelude_on(
        PgConnection& db,
        std::span<const PgPipelineItem> prelude,
        Fn&& fn,
        IsolationLevel level = IsolationLevel::ReadCommitted) {
        require_current();
        begin_and_enter_protected_tx_with_prelude(db, prelude, level);
        PgTransaction tx(db, PgTransaction::AlreadyBegun{});
        fn(db, tx);
        if (tx.is_active()) {
            require_current();
            tx.commit();
        }
        require_current();
    }

    // Fuses BEGIN + pg_advisory_xact_lock_shared + fail-closed SQL lease guard + items + COMMIT into 1 single PG v3 RTT!
    std::vector<std::int64_t> run_protected_pipeline_on(
        PgConnection& db,
        std::span<const PgPipelineItem> items,
        IsolationLevel level = IsolationLevel::ReadCommitted);

    // Zero-allocation discard variant of run_protected_pipeline_on (skips affected-row vector allocations).
    void run_protected_pipeline_discard_on(
        PgConnection& db,
        std::span<const PgPipelineItem> items,
        IsolationLevel level = IsolationLevel::ReadCommitted);

    // Run one statement and commit together in 1 single PG v3 RTT, capturing the last non-null
    // integer in column zero. An empty result or null-only result returns zero.
    std::int64_t run_protected_returning_i64_on(
        PgConnection& db, std::string_view sql, std::span<const PgParam> params);

    std::vector<std::int64_t> run_protected_pipeline(
        PgPool& pool,
        std::span<const PgPipelineItem> items,
        IsolationLevel level = IsolationLevel::ReadCommitted,
        DbClass cls = DbClass::Mutation) {
        auto conn_lease = pool.acquire(cls);
        return run_protected_pipeline_on(conn_lease.get(), items, level);
    }

private:
    void begin_and_enter_protected_tx(PgConnection& db, IsolationLevel level);
    void begin_and_enter_protected_tx_with_prelude(
        PgConnection& db, std::span<const PgPipelineItem> prelude, IsolationLevel level);
    bool verify_ownership_on(PgConnection& db);
    void heartbeat_loop();

    PgConnectionConfig cfg_;
    std::unique_ptr<PgConnection> owner_;
    std::int32_t owner_pid_ = 0;
    std::int64_t owner_backend_start_us_ = 0;
    std::int64_t owner_epoch_ = 0;
    SchemaVerificationReport report_{};
    mutable std::atomic<std::int64_t> valid_until_ns_{lease_detail::kStopped};
    std::atomic<bool> stop_requested_{false};
    std::jthread monitor_thread_;
};

} // namespace fsus::pg
