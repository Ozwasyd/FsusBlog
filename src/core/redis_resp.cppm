export module fsus.redis;

import std;
import fsus.types;
import fsus.sys;

export namespace fsus::redis {

struct RedisConfig {
    bool enabled = false;
    std::string host = "127.0.0.1";
    std::uint16_t port = 6379;
    std::string username;
    std::string password;
    int db = 0;
    int connect_timeout_ms = 1500;
    int io_timeout_ms = 2000;
    std::size_t pool_size = 8;

    [[nodiscard]] static RedisConfig parse(std::string_view url_or_hostport);
};

struct RedisValue {
    enum class Kind : std::uint8_t { Null, SimpleString, Error, Integer, BulkString, Array };
    Kind kind = Kind::Null;
    std::int64_t int_val = 0;
    std::string str_val;
    std::vector<RedisValue> arr_val;

    [[nodiscard]] bool is_ok() const noexcept { return kind != Kind::Error; }
    [[nodiscard]] bool is_null() const noexcept { return kind == Kind::Null; }
};

// Pure-std RESP2/RESP3 TCP client with connection pool, automatic reconnect & Pub/Sub
class RedisClient {
public:
    explicit RedisClient(RedisConfig cfg);
    ~RedisClient();
    RedisClient(const RedisClient&) = delete;
    RedisClient& operator=(const RedisClient&) = delete;

    [[nodiscard]] bool enabled() const noexcept { return cfg_.enabled; }
    [[nodiscard]] bool ping();
    [[nodiscard]] std::optional<RedisValue> command(std::span<const std::string_view> args);
    [[nodiscard]] std::optional<std::string> get(std::string_view key);
    [[nodiscard]] bool set_ex(std::string_view key, std::string_view value, std::int64_t ttl_seconds);
    [[nodiscard]] std::int64_t del(std::string_view key);
    [[nodiscard]] std::int64_t incr_ex(std::string_view key, std::int64_t ttl_seconds);
    [[nodiscard]] std::int64_t publish(std::string_view channel, std::string_view message);
    [[nodiscard]] std::vector<std::optional<std::string>> mget(std::span<const std::string_view> keys);
    [[nodiscard]] std::pair<std::optional<RedisValue>, std::optional<RedisValue>> pipeline_two(
        std::span<const std::string_view> cmd1,
        std::span<const std::string_view> cmd2);

    // Starts a dedicated RESP Pub/Sub subscriber thread for cross-node invalidation
    void start_subscriber(
        std::vector<std::string> channels,
        std::function<void(std::string_view channel, std::string_view payload)> on_message);
    void stop_subscriber() noexcept;

    // RESP3/RESP2 wire framing helpers (exposed for self-tests)
    static void encode_resp_array_into(std::span<const std::string_view> args, std::string& out);
    [[nodiscard]] static std::string encode_resp_array(std::span<const std::string_view> args);
    [[nodiscard]] static std::optional<std::pair<RedisValue, std::size_t>> parse_resp_frame(std::string_view buf);

private:
    static constexpr std::size_t kFastSlotCap = 64;

    struct ConnSlot {
        sys::BlockingSocket sock;
        std::string rx_buf;
        std::string tx_buf;
        std::size_t rx_off = 0;
        bool healthy = false;
    };

    std::unique_ptr<ConnSlot> borrow_slot();
    void return_slot(std::unique_ptr<ConnSlot> slot) noexcept;
    std::unique_ptr<ConnSlot> open_connection();
    std::optional<RedisValue> exec_on(ConnSlot& slot, std::span<const std::string_view> args);
    std::pair<std::optional<RedisValue>, std::optional<RedisValue>> exec_pipeline_two_on(
        ConnSlot& slot,
        std::span<const std::string_view> cmd1,
        std::span<const std::string_view> cmd2);
    std::optional<RedisValue> read_reply(ConnSlot& slot);

    RedisConfig cfg_;
    std::size_t fast_cap_ = 0;
    alignas(kCacheLine) std::atomic<std::uint64_t> fast_idle_mask_{0};
    alignas(kCacheLine) std::atomic<std::uint64_t> fast_empty_mask_{0};
    std::array<std::unique_ptr<ConnSlot>, kFastSlotCap> fast_slots_{};
    std::mutex pool_mu_;
    std::vector<std::unique_ptr<ConnSlot>> pool_;
    std::atomic<bool> sub_stop_{false};
    std::jthread sub_thread_;
};

// Tiered L1 In-Process LRU + Optional Redis L2 Read-Through / Write-Through / Pub-Sub Invalidation Cache
class TieredL2Cache {
public:
    TieredL2Cache(std::size_t l1_max_entries, std::shared_ptr<RedisClient> redis, std::string key_prefix = "fsus:v3:");

    [[nodiscard]] std::optional<std::string> get(std::string_view key);
    void put(std::string_view key, std::string value, std::int64_t ttl_seconds);
    void invalidate(std::string_view key, bool broadcast = true);
    void invalidate_local_only(std::string_view key);
    void clear_local();

    struct Stats {
        std::uint64_t l1_hits = 0;
        std::uint64_t l2_hits = 0;
        std::uint64_t misses = 0;
        std::uint64_t invalidations = 0;
        std::size_t l1_entries = 0;
    };
    [[nodiscard]] Stats stats() const;

private:
    struct L1Entry {
        std::string value;
        std::uint64_t expires_ticks = 0;
    };
    struct alignas(kCacheLine) StatsStripe {
        std::atomic<std::uint64_t> l1_hits{0};
        std::atomic<std::uint64_t> l2_hits{0};
        std::atomic<std::uint64_t> misses{0};
        std::atomic<std::uint64_t> invalidations{0};
    };
    static constexpr std::size_t kL1Shards = 16;
    static constexpr std::size_t kStatStripes = 16;
    static inline std::size_t stat_stripe_index() noexcept {
        int stack_anchor = 0;
        const auto sp = reinterpret_cast<std::uintptr_t>(&stack_anchor);
        return ((sp >> 19) ^ (sp >> 23)) & (kStatStripes - 1);
    }
    std::shared_ptr<RedisClient> redis_;
    std::string prefix_;
    std::uint64_t ticks_per_sec_ = fast_monotonic_ticks_per_sec();
    ShardedLruCache<std::string, L1Entry, kL1Shards, TransparentStringHash, false, std::equal_to<>> l1_;
    std::array<StatsStripe, kStatStripes> stat_stripes_{};
};

} // namespace fsus::redis
