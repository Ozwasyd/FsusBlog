module fsus.redis;

import std;
import fsus.types;
import fsus.sys;

namespace fsus::redis {

namespace {

[[nodiscard]] std::optional<std::size_t> find_crlf(std::string_view sv, std::size_t from) noexcept {
    auto p = fsus::find_crlf(sv, from);
    return p == std::string_view::npos ? std::nullopt : std::optional<std::size_t>(p);
}

[[nodiscard]] std::optional<std::pair<RedisValue, std::size_t>> parse_at(std::string_view buf, std::size_t pos, int depth) {
    if (pos >= buf.size() || depth > 16) return std::nullopt;
    char prefix = buf[pos++];
    auto eol = find_crlf(buf, pos);
    if (!eol) return std::nullopt;
    std::string_view line = buf.substr(pos, *eol - pos);
    std::size_t next = *eol + 2;

    if (prefix == '+') {
        RedisValue v; v.kind = RedisValue::Kind::SimpleString; v.str_val = std::string(line);
        return std::pair{std::move(v), next};
    }
    if (prefix == '-') {
        RedisValue v; v.kind = RedisValue::Kind::Error; v.str_val = std::string(line);
        return std::pair{std::move(v), next};
    }
    if (prefix == ':') {
        std::int64_t iv = 0;
        std::from_chars(line.data(), line.data() + line.size(), iv);
        RedisValue v; v.kind = RedisValue::Kind::Integer; v.int_val = iv;
        return std::pair{std::move(v), next};
    }
    if (prefix == '_') {
        return std::pair{RedisValue{}, next}; // RESP3 Null
    }
    if (prefix == '#') { // RESP3 Boolean
        RedisValue v; v.kind = RedisValue::Kind::Integer; v.int_val = (!line.empty() && line[0] == 't') ? 1 : 0;
        return std::pair{std::move(v), next};
    }
    if (prefix == '$' || prefix == '=' || prefix == '!') {
        std::int64_t len = -1;
        std::from_chars(line.data(), line.data() + line.size(), len);
        if (len < 0) return std::pair{RedisValue{}, next};
        std::size_t ulen = static_cast<std::size_t>(len);
        if (next + ulen + 2 > buf.size()) return std::nullopt;
        RedisValue v;
        v.kind = (prefix == '!') ? RedisValue::Kind::Error : RedisValue::Kind::BulkString;
        v.str_val.assign(buf.data() + next, ulen);
        return std::pair{std::move(v), next + ulen + 2};
    }
    if (prefix == '*' || prefix == '~' || prefix == '>') {
        std::int64_t cnt = -1;
        std::from_chars(line.data(), line.data() + line.size(), cnt);
        if (cnt < 0) return std::pair{RedisValue{}, next};
        RedisValue v; v.kind = RedisValue::Kind::Array;
        v.arr_val.reserve(static_cast<std::size_t>(cnt));
        for (std::int64_t i = 0; i < cnt; ++i) {
            auto item = parse_at(buf, next, depth + 1);
            if (!item) return std::nullopt;
            v.arr_val.push_back(std::move(item->first));
            next = item->second;
        }
        return std::pair{std::move(v), next};
    }
    if (prefix == '%') { // RESP3 Map -> flattened key/value array
        std::int64_t cnt = -1;
        std::from_chars(line.data(), line.data() + line.size(), cnt);
        if (cnt < 0) return std::pair{RedisValue{}, next};
        RedisValue v; v.kind = RedisValue::Kind::Array;
        for (std::int64_t i = 0; i < cnt * 2; ++i) {
            auto item = parse_at(buf, next, depth + 1);
            if (!item) return std::nullopt;
            v.arr_val.push_back(std::move(item->first));
            next = item->second;
        }
        return std::pair{std::move(v), next};
    }
    return std::nullopt;
}

} // namespace

RedisConfig RedisConfig::parse(std::string_view url_or_hostport) {
    RedisConfig cfg{};
    if (url_or_hostport.empty()) return cfg;
    cfg.enabled = true;
    std::string_view s = url_or_hostport;
    if (s.starts_with("redis://")) s.remove_prefix(8);
    if (auto at = s.find('@'); at != std::string_view::npos) {
        std::string_view auth = s.substr(0, at);
        s.remove_prefix(at + 1);
        if (auto col = auth.find(':'); col != std::string_view::npos) {
            cfg.username = std::string(auth.substr(0, col));
            cfg.password = std::string(auth.substr(col + 1));
        } else {
            cfg.password = std::string(auth);
        }
    }
    if (auto sl = s.find('/'); sl != std::string_view::npos) {
        std::string_view db_sv = s.substr(sl + 1);
        int dbv = 0;
        std::from_chars(db_sv.data(), db_sv.data() + db_sv.size(), dbv);
        cfg.db = dbv;
        s = s.substr(0, sl);
    }
    if (auto col = s.rfind(':'); col != std::string_view::npos) {
        cfg.host = std::string(s.substr(0, col));
        std::string_view psv = s.substr(col + 1);
        std::uint16_t pv = 6379;
        std::from_chars(psv.data(), psv.data() + psv.size(), pv);
        cfg.port = pv;
    } else {
        cfg.host = std::string(s);
    }
    return cfg;
}

void RedisClient::encode_resp_array_into(std::span<const std::string_view> args, std::string& out) {
    std::size_t extra = 16;
    for (auto a : args) extra += a.size() + 16;
    if (out.capacity() - out.size() < extra) {
        out.reserve(out.size() + extra);
    }
    char num_buf[24];
    auto append_uint = [&](char prefix, std::size_t v) {
        out.push_back(prefix);
        auto [p, ec] = std::to_chars(num_buf, num_buf + sizeof(num_buf), v);
        out.append(num_buf, static_cast<std::size_t>(p - num_buf));
        out.append("\r\n", 2);
    };
    append_uint('*', args.size());
    for (auto a : args) {
        append_uint('$', a.size());
        out.append(a);
        out.append("\r\n", 2);
    }
}

std::string RedisClient::encode_resp_array(std::span<const std::string_view> args) {
    std::string out;
    encode_resp_array_into(args, out);
    return out;
}

std::optional<std::pair<RedisValue, std::size_t>> RedisClient::parse_resp_frame(std::string_view buf) {
    return parse_at(buf, 0, 0);
}

RedisClient::RedisClient(RedisConfig cfg)
    : cfg_(std::move(cfg)),
      fast_cap_(std::min<std::size_t>(cfg_.pool_size, kFastSlotCap)) {
    const std::uint64_t init_empty =
        (fast_cap_ == 64) ? ~0ULL : ((fast_cap_ == 0) ? 0ULL : ((1ULL << fast_cap_) - 1ULL));
    fast_empty_mask_.store(init_empty, std::memory_order_relaxed);
}

RedisClient::~RedisClient() { stop_subscriber(); }

std::unique_ptr<RedisClient::ConnSlot> RedisClient::borrow_slot() {
    std::uint64_t m = fast_idle_mask_.load(std::memory_order_acquire);
    while (m != 0) {
        const unsigned bit = static_cast<unsigned>(std::countr_zero(m));
        const std::uint64_t mask = 1ULL << bit;
        if (fast_idle_mask_.compare_exchange_weak(m, m & ~mask, std::memory_order_acq_rel, std::memory_order_acquire)) {
            auto slot = std::move(fast_slots_[bit]);
            fast_empty_mask_.fetch_or(mask, std::memory_order_release);
            return slot;
        }
    }
    if (cfg_.pool_size > kFastSlotCap) [[unlikely]] {
        std::lock_guard lk(pool_mu_);
        if (!pool_.empty()) {
            auto slot = std::move(pool_.back());
            pool_.pop_back();
            return slot;
        }
    }
    return nullptr;
}

void RedisClient::return_slot(std::unique_ptr<ConnSlot> slot) noexcept {
    if (!slot || !slot->healthy) return;
    if (slot->rx_buf.capacity() > 64 * 1024 && slot->rx_off >= slot->rx_buf.size()) {
        std::string slim;
        slot->rx_buf.swap(slim);
        slot->rx_off = 0;
    }
    if (slot->tx_buf.capacity() > 64 * 1024) {
        std::string slim;
        slot->tx_buf.swap(slim);
    }
    std::uint64_t m = fast_empty_mask_.load(std::memory_order_acquire);
    while (m != 0) {
        const unsigned bit = static_cast<unsigned>(std::countr_zero(m));
        const std::uint64_t mask = 1ULL << bit;
        if (fast_empty_mask_.compare_exchange_weak(m, m & ~mask, std::memory_order_acq_rel, std::memory_order_acquire)) {
            fast_slots_[bit] = std::move(slot);
            fast_idle_mask_.fetch_or(mask, std::memory_order_release);
            return;
        }
    }
    if (cfg_.pool_size > kFastSlotCap) [[unlikely]] {
        std::lock_guard lk(pool_mu_);
        if (pool_.size() < cfg_.pool_size - kFastSlotCap) {
            pool_.push_back(std::move(slot));
        }
    }
}

std::unique_ptr<RedisClient::ConnSlot> RedisClient::open_connection() {
    auto slot = std::make_unique<ConnSlot>();
    slot->sock = sys::BlockingSocket::connect_tcp(cfg_.host, cfg_.port, cfg_.connect_timeout_ms);
    slot->sock.set_timeout_ms(cfg_.io_timeout_ms);
    slot->healthy = true;
    // Try RESP3 HELLO 3 (fall back transparently to RESP2 AUTH if server is older)
    if (!cfg_.password.empty()) {
        if (!cfg_.username.empty()) {
            std::array<std::string_view, 5> hello = {"HELLO", "3", "AUTH", cfg_.username, cfg_.password};
            auto r = exec_on(*slot, hello);
            if (!r || !r->is_ok()) {
                std::array<std::string_view, 3> auth = {"AUTH", cfg_.username, cfg_.password};
                auto ar = exec_on(*slot, auth);
                if (!ar || !ar->is_ok()) throw std::runtime_error("Redis AUTH failed.");
            }
        } else {
            std::array<std::string_view, 2> auth = {"AUTH", cfg_.password};
            auto ar = exec_on(*slot, auth);
            if (!ar || !ar->is_ok()) throw std::runtime_error("Redis AUTH failed.");
        }
    } else {
        std::array<std::string_view, 2> hello = {"HELLO", "3"};
        (void)exec_on(*slot, hello);
    }
    if (cfg_.db > 0) {
        std::string dbs = std::to_string(cfg_.db);
        std::array<std::string_view, 2> sel = {"SELECT", dbs};
        auto sr = exec_on(*slot, sel);
        if (!sr || !sr->is_ok()) throw std::runtime_error("Redis SELECT failed.");
    }
    return slot;
}

std::optional<RedisValue> RedisClient::read_reply(ConnSlot& slot) {
    std::array<std::uint8_t, 4096> tmp;
    while (true) {
        if (slot.rx_off < slot.rx_buf.size()) {
            std::string_view view(slot.rx_buf.data() + slot.rx_off, slot.rx_buf.size() - slot.rx_off);
            if (auto parsed = parse_resp_frame(view)) {
                slot.rx_off += parsed->second;
                if (slot.rx_off >= slot.rx_buf.size()) {
                    slot.rx_buf.clear();
                    slot.rx_off = 0;
                } else if (slot.rx_off >= 4096 && slot.rx_off * 2 >= slot.rx_buf.size()) {
                    slot.rx_buf.erase(0, slot.rx_off);
                    slot.rx_off = 0;
                }
                return std::move(parsed->first);
            }
        }
        // Speculative non-blocking recv skips poll() syscall when reply is already in kernel buffer
        bool would_block = false;
        auto n = sys::recv_nonblocking(slot.sock.native(), tmp, would_block);
        if (would_block) {
            if (!slot.sock.poll_readable(cfg_.io_timeout_ms)) {
                slot.healthy = false;
                return std::nullopt;
            }
            would_block = false;
            n = sys::recv_nonblocking(slot.sock.native(), tmp, would_block);
            if (would_block) continue;
        }
        if (n <= 0) {
            slot.healthy = false;
            return std::nullopt;
        }
        const auto got = static_cast<std::size_t>(n);
        if (slot.rx_off >= slot.rx_buf.size()) [[likely]] {
            slot.rx_buf.clear();
            slot.rx_off = 0;
            std::string_view direct(reinterpret_cast<const char*>(tmp.data()), got);
            if (auto parsed = parse_resp_frame(direct)) [[likely]] {
                if (parsed->second < got) {
                    slot.rx_buf.append(direct.data() + parsed->second, got - parsed->second);
                }
                return std::move(parsed->first);
            }
            slot.rx_buf.append(direct.data(), got);
        } else {
            if (slot.rx_off >= 4096) {
                slot.rx_buf.erase(0, slot.rx_off);
                slot.rx_off = 0;
            }
            slot.rx_buf.append(reinterpret_cast<const char*>(tmp.data()), got);
        }
        if (slot.rx_buf.size() - slot.rx_off > 16 * 1024 * 1024) {
            slot.healthy = false;
            return std::nullopt;
        }
    }
}

std::optional<RedisValue> RedisClient::exec_on(ConnSlot& slot, std::span<const std::string_view> args) {
    try {
        slot.tx_buf.clear();
        encode_resp_array_into(args, slot.tx_buf);
        slot.sock.write_all(as_bytes(slot.tx_buf));
        return read_reply(slot);
    } catch (...) {
        slot.healthy = false;
        return std::nullopt;
    }
}

std::pair<std::optional<RedisValue>, std::optional<RedisValue>> RedisClient::exec_pipeline_two_on(
    ConnSlot& slot,
    std::span<const std::string_view> cmd1,
    std::span<const std::string_view> cmd2) {
    try {
        slot.tx_buf.clear();
        encode_resp_array_into(cmd1, slot.tx_buf);
        encode_resp_array_into(cmd2, slot.tx_buf);
        slot.sock.write_all(as_bytes(slot.tx_buf));
        auto r1 = read_reply(slot);
        if (!r1) return {std::nullopt, std::nullopt};
        auto r2 = read_reply(slot);
        return {std::move(r1), std::move(r2)};
    } catch (...) {
        slot.healthy = false;
        return {std::nullopt, std::nullopt};
    }
}

std::optional<RedisValue> RedisClient::command(std::span<const std::string_view> args) {
    if (!cfg_.enabled) return std::nullopt;
    auto slot = borrow_slot();
    try {
        if (!slot || !slot->healthy) slot = open_connection();
        auto res = exec_on(*slot, args);
        if (!res && !slot->healthy) {
            slot = open_connection();
            res = exec_on(*slot, args);
        }
        return_slot(std::move(slot));
        return res;
    } catch (...) {
        return std::nullopt;
    }
}

std::pair<std::optional<RedisValue>, std::optional<RedisValue>> RedisClient::pipeline_two(
    std::span<const std::string_view> cmd1,
    std::span<const std::string_view> cmd2) {
    if (!cfg_.enabled) return {std::nullopt, std::nullopt};
    auto slot = borrow_slot();
    try {
        if (!slot || !slot->healthy) slot = open_connection();
        auto res = exec_pipeline_two_on(*slot, cmd1, cmd2);
        if (!res.first && !slot->healthy) {
            slot = open_connection();
            res = exec_pipeline_two_on(*slot, cmd1, cmd2);
        }
        return_slot(std::move(slot));
        return res;
    } catch (...) {
        return {std::nullopt, std::nullopt};
    }
}

bool RedisClient::ping() {
    std::array<std::string_view, 1> cmd = {"PING"};
    auto r = command(cmd);
    return r && r->is_ok();
}

std::optional<std::string> RedisClient::get(std::string_view key) {
    std::array<std::string_view, 2> cmd = {"GET", key};
    auto r = command(cmd);
    if (!r || r->kind != RedisValue::Kind::BulkString) return std::nullopt;
    return r->str_val;
}

bool RedisClient::set_ex(std::string_view key, std::string_view value, std::int64_t ttl_seconds) {
    char ttl_buf[24];
    auto [p, ec] = std::to_chars(ttl_buf, ttl_buf + sizeof(ttl_buf), std::max<std::int64_t>(1, ttl_seconds));
    std::string_view ttl_s(ttl_buf, static_cast<std::size_t>(p - ttl_buf));
    std::array<std::string_view, 5> cmd = {"SET", key, value, "EX", ttl_s};
    auto r = command(cmd);
    return r && r->is_ok();
}

std::int64_t RedisClient::del(std::string_view key) {
    std::array<std::string_view, 2> cmd = {"DEL", key};
    auto r = command(cmd);
    return (r && r->kind == RedisValue::Kind::Integer) ? r->int_val : 0;
}

std::int64_t RedisClient::incr_ex(std::string_view key, std::int64_t ttl_seconds) {
    if (!cfg_.enabled) return 0;
    auto slot = borrow_slot();
    try {
        if (!slot || !slot->healthy) slot = open_connection();
        std::array<std::string_view, 2> cmd = {"INCR", key};
        auto r = exec_on(*slot, cmd);
        if (!r && !slot->healthy) {
            slot = open_connection();
            r = exec_on(*slot, cmd);
        }
        if (!r || r->kind != RedisValue::Kind::Integer) {
            return_slot(std::move(slot));
            return 0;
        }
        if (r->int_val == 1) {
            char ttl_buf[24];
            auto [p, ec] = std::to_chars(ttl_buf, ttl_buf + sizeof(ttl_buf), std::max<std::int64_t>(1, ttl_seconds));
            std::string_view ttl_s(ttl_buf, static_cast<std::size_t>(p - ttl_buf));
            std::array<std::string_view, 3> ex = {"EXPIRE", key, ttl_s};
            auto er = exec_on(*slot, ex);
            if (!er && !slot->healthy) {
                slot = open_connection();
                (void)exec_on(*slot, ex);
            }
        }
        return_slot(std::move(slot));
        return r->int_val;
    } catch (...) {
        return 0;
    }
}

std::int64_t RedisClient::publish(std::string_view channel, std::string_view message) {
    std::array<std::string_view, 3> cmd = {"PUBLISH", channel, message};
    auto r = command(cmd);
    return (r && r->kind == RedisValue::Kind::Integer) ? r->int_val : 0;
}

std::vector<std::optional<std::string>> RedisClient::mget(std::span<const std::string_view> keys) {
    std::vector<std::optional<std::string>> out(keys.size(), std::nullopt);
    if (keys.empty() || !cfg_.enabled) return out;
    std::vector<std::string_view> cmd;
    cmd.reserve(keys.size() + 1);
    cmd.push_back("MGET");
    for (auto k : keys) cmd.push_back(k);
    auto r = command(cmd);
    if (!r || r->kind != RedisValue::Kind::Array) return out;
    for (std::size_t i = 0; i < std::min(out.size(), r->arr_val.size()); ++i) {
        if (r->arr_val[i].kind == RedisValue::Kind::BulkString) out[i] = r->arr_val[i].str_val;
    }
    return out;
}

void RedisClient::start_subscriber(
    std::vector<std::string> channels,
    std::function<void(std::string_view channel, std::string_view payload)> on_message) {
    stop_subscriber();
    if (!cfg_.enabled || channels.empty()) return;
    sub_stop_.store(false, std::memory_order_release);
    sub_thread_ = std::jthread([this, chans = std::move(channels), cb = std::move(on_message)]() {
        while (!sub_stop_.load(std::memory_order_acquire)) {
            try {
                auto slot = open_connection();
                std::vector<std::string_view> sub_cmd;
                sub_cmd.push_back("SUBSCRIBE");
                for (const auto& ch : chans) sub_cmd.push_back(ch);
                std::string wire = encode_resp_array(sub_cmd);
                slot->sock.write_all(as_bytes(wire));
                while (!sub_stop_.load(std::memory_order_acquire) && slot->healthy) {
                    auto msg = read_reply(*slot);
                    if (!msg) continue;
                    if (msg->kind == RedisValue::Kind::Array && msg->arr_val.size() >= 3 &&
                        msg->arr_val[0].str_val == "message") {
                        cb(msg->arr_val[1].str_val, msg->arr_val[2].str_val);
                    }
                }
            } catch (...) {}
            for (int i = 0; i < 20 && !sub_stop_.load(std::memory_order_relaxed); ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
        }
    });
}

void RedisClient::stop_subscriber() noexcept {
    sub_stop_.store(true, std::memory_order_release);
    if (sub_thread_.joinable()) sub_thread_.join();
}

// =============================================================================
// TieredL2Cache Implementation (backed by 16-shard transparent ShardedLruCache)
// =============================================================================
TieredL2Cache::TieredL2Cache(std::size_t l1_max_entries, std::shared_ptr<RedisClient> redis, std::string key_prefix)
    : redis_(std::move(redis)),
      prefix_(std::move(key_prefix)),
      l1_(std::max<std::size_t>(4, (std::max<std::size_t>(64, l1_max_entries) + kL1Shards - 1) / kL1Shards)) {}

std::optional<std::string> TieredL2Cache::get(std::string_view key) {
    if (auto val = l1_.get_if_map(
            key,
            [](const L1Entry& v) noexcept { return v.expires_ticks > fast_monotonic_ticks(); },
            [](const L1Entry& v) -> const std::string& { return v.value; })) [[likely]] {
        stat_stripes_[stat_stripe_index()].l1_hits.fetch_add(1, std::memory_order_relaxed);
        return val;
    }
    if (redis_ && redis_->enabled()) {
        std::optional<std::string> v;
        const std::size_t total_len = prefix_.size() + key.size();
        if (total_len <= 256) [[likely]] {
            char key_buf[256];
            if (!prefix_.empty()) std::memcpy(key_buf, prefix_.data(), prefix_.size());
            if (!key.empty()) std::memcpy(key_buf + prefix_.size(), key.data(), key.size());
            v = redis_->get(std::string_view(key_buf, total_len));
        } else {
            std::string full_key;
            full_key.reserve(total_len);
            full_key.append(prefix_);
            full_key.append(key);
            v = redis_->get(full_key);
        }
        if (v) {
            stat_stripes_[stat_stripe_index()].l2_hits.fetch_add(1, std::memory_order_relaxed);
            // Backfill L1 only — do NOT issue a redundant Redis SETEX or overwrite L2's TTL!
            l1_.put(std::string(key), L1Entry{*v, fast_monotonic_ticks() + 60ULL * ticks_per_sec_});
            return v;
        }
    }
    stat_stripes_[stat_stripe_index()].misses.fetch_add(1, std::memory_order_relaxed);
    return std::nullopt;
}

void TieredL2Cache::put(std::string_view key, std::string value, std::int64_t ttl_seconds) {
    const std::int64_t clamped_ttl = std::max<std::int64_t>(1, ttl_seconds);
    const std::uint64_t exp = fast_monotonic_ticks() + static_cast<std::uint64_t>(clamped_ttl) * ticks_per_sec_;
    if (redis_ && redis_->enabled()) {
        const std::size_t total_len = prefix_.size() + key.size();
        if (total_len <= 256) [[likely]] {
            char key_buf[256];
            if (!prefix_.empty()) std::memcpy(key_buf, prefix_.data(), prefix_.size());
            if (!key.empty()) std::memcpy(key_buf + prefix_.size(), key.data(), key.size());
            (void)redis_->set_ex(std::string_view(key_buf, total_len), value, clamped_ttl);
        } else {
            std::string full_key;
            full_key.reserve(total_len);
            full_key.append(prefix_);
            full_key.append(key);
            (void)redis_->set_ex(full_key, value, clamped_ttl);
        }
    }
    l1_.put(std::string(key), L1Entry{std::move(value), exp});
}

void TieredL2Cache::invalidate(std::string_view key, bool broadcast) {
    invalidate_local_only(key);
    if (redis_ && redis_->enabled()) {
        auto dispatch = [&](std::string_view full_key) {
            if (broadcast) {
                std::array<std::string_view, 2> del_cmd = {"DEL", full_key};
                std::array<std::string_view, 3> pub_cmd = {"PUBLISH", "fsus:v3:invalidate", key};
                (void)redis_->pipeline_two(del_cmd, pub_cmd);
            } else {
                (void)redis_->del(full_key);
            }
        };
        const std::size_t total_len = prefix_.size() + key.size();
        if (total_len <= 256) [[likely]] {
            char key_buf[256];
            if (!prefix_.empty()) std::memcpy(key_buf, prefix_.data(), prefix_.size());
            if (!key.empty()) std::memcpy(key_buf + prefix_.size(), key.data(), key.size());
            dispatch(std::string_view(key_buf, total_len));
        } else {
            std::string full_key;
            full_key.reserve(total_len);
            full_key.append(prefix_);
            full_key.append(key);
            dispatch(full_key);
        }
    }
}

void TieredL2Cache::invalidate_local_only(std::string_view key) {
    stat_stripes_[stat_stripe_index()].invalidations.fetch_add(1, std::memory_order_relaxed);
    l1_.erase(key);
}

void TieredL2Cache::clear_local() {
    l1_.clear();
}

TieredL2Cache::Stats TieredL2Cache::stats() const {
    Stats out{};
    for (const auto& s : stat_stripes_) {
        out.l1_hits += s.l1_hits.load(std::memory_order_relaxed);
        out.l2_hits += s.l2_hits.load(std::memory_order_relaxed);
        out.misses += s.misses.load(std::memory_order_relaxed);
        out.invalidations += s.invalidations.load(std::memory_order_relaxed);
    }
    out.l1_entries = l1_.size();
    return out;
}

} // namespace fsus::redis
