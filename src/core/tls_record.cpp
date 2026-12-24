module fsus.tls;

import std;
import fsus.types;
import fsus.secure_mem;
import fsus.crypto;
import fsus.drbg;
import fsus.pqc;

namespace fsus::tls {

namespace {

constexpr std::uint8_t kRecChangeCipherSpec = 20;
constexpr std::uint8_t kRecAlert            = 21;
constexpr std::uint8_t kRecHandshake        = 22;
constexpr std::uint8_t kRecApplicationData  = 23;

constexpr std::uint8_t kHsClientHello         = 1;
constexpr std::uint8_t kHsServerHello         = 2;
constexpr std::uint8_t kHsNewSessionTicket    = 4;
constexpr std::uint8_t kHsEncryptedExtensions = 8;
constexpr std::uint8_t kHsCertificate         = 11;
constexpr std::uint8_t kHsCertificateVerify   = 15;
constexpr std::uint8_t kHsFinished            = 20;
constexpr std::uint8_t kHsKeyUpdate           = 24;

// RFC 8446 §5.5 permits 2^24.5 full AES-GCM records. Leave ample margin
// on local sends and accept interoperable peers up to the specified limit.
constexpr std::uint64_t kRotateAfterRecords = 1ULL << 23;
constexpr std::uint64_t kMaxReceivedRecords = 23'726'566;

constexpr std::uint16_t kExtServerName         = 0x0000u;
constexpr std::uint16_t kExtSupportedGroups    = 0x000Au;
constexpr std::uint16_t kExtSigAlgs            = 0x000Du;
constexpr std::uint16_t kExtAlpn               = 0x0010u;
constexpr std::uint16_t kExtPreSharedKey       = 0x0029u;
constexpr std::uint16_t kExtSupportedVers      = 0x002Bu;
constexpr std::uint16_t kExtPskKeyExchangeModes= 0x002Du;
constexpr std::uint16_t kExtKeyShare           = 0x0033u;

constexpr std::uint8_t kPskModeDheKe           = 1u;
constexpr std::uint8_t kTicketFormatVersion    = 1u;
constexpr std::uint32_t kDefaultTicketLifetimeS = 3600u;
constexpr std::int64_t kStekRotateIntervalS    = 3600;

constexpr std::uint8_t kAlertCloseNotify          = 0;
constexpr std::uint8_t kAlertUnexpectedMessage    = 10;
constexpr std::uint8_t kAlertBadRecordMac         = 20;
constexpr std::uint8_t kAlertRecordOverflow       = 22;
constexpr std::uint8_t kAlertHandshakeFailure     = 40;
constexpr std::uint8_t kAlertIllegalParameter     = 47;
constexpr std::uint8_t kAlertDecodeError          = 50;
constexpr std::uint8_t kAlertDecryptError         = 51;
constexpr std::uint8_t kAlertProtocolVersion      = 70;
constexpr std::uint8_t kAlertInternalError        = 80;
constexpr std::uint8_t kAlertNoApplicationProtocol= 120;

constexpr std::array<std::uint8_t, 32> kHrrRandom = {
    0xCF,0x21,0xAD,0x74,0xE5,0x9A,0x61,0x11,0xBE,0x1D,0x8C,0x02,0x1E,0x65,0xB8,0x91,
    0xC2,0xA2,0x11,0x16,0x7A,0xBB,0x8C,0x5E,0x07,0x9E,0x09,0xE2,0xC8,0xA8,0x33,0x9C
};

inline void push_u16(std::vector<std::uint8_t>& out, std::uint16_t v) {
    out.push_back(static_cast<std::uint8_t>(v >> 8));
    out.push_back(static_cast<std::uint8_t>(v & 0xFFu));
}

inline void push_u24(std::vector<std::uint8_t>& out, std::size_t v) {
    out.push_back(static_cast<std::uint8_t>((v >> 16) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>(v & 0xFFu));
}

inline void push_u32(std::vector<std::uint8_t>& out, std::uint32_t v) {
    out.push_back(static_cast<std::uint8_t>((v >> 24) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((v >> 16) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>(v & 0xFFu));
}

[[nodiscard]] inline std::int64_t steady_now_ms() noexcept {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

[[nodiscard]] inline std::int64_t steady_now_s() noexcept {
    return steady_now_ms() / 1000;
}

[[nodiscard]] std::size_t encode_ticket_payload_into(
    std::uint16_t cipher,
    bool pq_only,
    std::span<const std::uint8_t> psk,
    std::int64_t issued_s,
    std::int64_t expires_s,
    std::uint32_t age_add,
    std::string_view alpn,
    std::string_view sni,
    std::span<std::uint8_t> dst) noexcept {
    const std::size_t alpn_n = std::min<std::size_t>(alpn.size(), 255u);
    const std::size_t sni_n = std::min<std::size_t>(sni.size(), 255u);
    const std::size_t total = 4u + psk.size() + 20u + 1u + alpn_n + 2u + sni_n;
    if (total > dst.size()) return 0;
    std::uint8_t* p = dst.data();
    write_u16_be(p, cipher); p += 2;
    *p++ = pq_only ? 1u : 0u;
    *p++ = static_cast<std::uint8_t>(psk.size());
    if (!psk.empty()) { std::memcpy(p, psk.data(), psk.size()); p += psk.size(); }
    write_u64_be(p, static_cast<std::uint64_t>(issued_s)); p += 8;
    write_u64_be(p, static_cast<std::uint64_t>(expires_s)); p += 8;
    write_u32_be(p, age_add); p += 4;
    *p++ = static_cast<std::uint8_t>(alpn_n);
    if (alpn_n > 0) { std::memcpy(p, alpn.data(), alpn_n); p += alpn_n; }
    write_u16_be(p, static_cast<std::uint16_t>(sni_n)); p += 2;
    if (sni_n > 0) { std::memcpy(p, sni.data(), sni_n); p += sni_n; }
    return total;
}

[[nodiscard]] bool decode_ticket_payload(std::span<const std::uint8_t> buf, TlsSealedTicketPayload& out) {
    if (buf.size() < 4 + 32 + 20 + 3) return false;
    std::size_t pos = 0;
    out.cipher = read_u16_be(buf.data() + pos); pos += 2;
    out.pq_only = (buf[pos++] != 0u);
    out.psk_len = buf[pos++];
    if ((out.psk_len != 32u && out.psk_len != 48u) || pos + out.psk_len + 23u > buf.size()) return false;
    std::memcpy(out.psk.data(), buf.data() + pos, out.psk_len);
    pos += out.psk_len;
    out.issued_s = static_cast<std::int64_t>(read_u64_be(buf.data() + pos)); pos += 8;
    out.expires_s = static_cast<std::int64_t>(read_u64_be(buf.data() + pos)); pos += 8;
    out.age_add = read_u32_be(buf.data() + pos); pos += 4;
    const std::size_t alpn_len = buf[pos++];
    if (pos + alpn_len + 2u > buf.size()) return false;
    out.alpn.assign(reinterpret_cast<const char*>(buf.data() + pos), alpn_len);
    pos += alpn_len;
    const std::size_t sni_len = read_u16_be(buf.data() + pos); pos += 2;
    if (pos + sni_len != buf.size() || sni_len > 255u) return false;
    out.sni.assign(reinterpret_cast<const char*>(buf.data() + pos), sni_len);
    return true;
}

// Process-local hourly-rotating stateless AES-256-GCM Session Ticket Encryption Key (STEK).
// Strictly wait-free readers via WaitFreeStripedRcu (zero cross-core mutex bounce); rotation runs once per hour.
class StekManager {
public:
    static StekManager& instance() {
        static StekManager mgr;
        return mgr;
    }

    [[nodiscard]] std::size_t seal_ticket_into(std::span<const std::uint8_t> plaintext, std::span<std::uint8_t> out) {
        const std::int64_t now_s = steady_now_s();
        {
            auto guard = state_rcu_.read_guard();
            const StekState* st = guard.get();
            if (st && st->cur.valid && (now_s - st->cur.created_s) < kStekRotateIntervalS) [[likely]] {
                return seal_with_key_into(st->cur, plaintext, out);
            }
        }
        std::unique_lock wlk(rotate_mu_);
        const auto cur_sp = state_rcu_.load();
        if (!cur_sp || !cur_sp->cur.valid || (now_s - cur_sp->cur.created_s) >= kStekRotateIntervalS) {
            auto next = std::make_shared<StekState>();
            if (cur_sp && cur_sp->cur.valid) next->prev = cur_sp->cur;
            std::array<std::uint8_t, 32> raw_key{};
            drbg::fill_random(raw_key);
            drbg::fill_random(next->cur.key_id);
            next->cur.aead.init_aes256(raw_key);
            sec::secure_zero(raw_key);
            next->cur.created_s = now_s;
            next->cur.valid = true;
            state_rcu_.store(next);
            return seal_with_key_into(next->cur, plaintext, out);
        }
        return seal_with_key_into(cur_sp->cur, plaintext, out);
    }

    [[nodiscard]] bool open_ticket(std::span<const std::uint8_t> wire, std::vector<std::uint8_t>& out_plain) const {
        if (wire.size() < 1u + 8u + 12u + 16u || wire.size() > 1024u) return false;
        if (wire[0] != kTicketFormatVersion) return false;
        const auto aad = wire.first(9);
        const auto key_id = wire.subspan(1, 8);
        const auto nonce = std::span<const std::uint8_t, 12>(wire.data() + 9, 12);
        const std::size_t ct_len = wire.size() - 9u - 12u - 16u;
        const auto ct = wire.subspan(21, ct_len);
        const auto tag = std::span<const std::uint8_t, 16>(wire.data() + 21 + ct_len, 16);

        auto guard = state_rcu_.read_guard();
        const StekState* st = guard.get();
        if (!st) return false;
        const StekKey* match = nullptr;
        if (st->cur.valid && sec::ct_equal(st->cur.key_id, key_id)) match = &st->cur;
        else if (st->prev.valid && sec::ct_equal(st->prev.key_id, key_id)) match = &st->prev;
        if (!match) return false;

        out_plain.resize(ct_len);
        if (!match->aead.open(nonce, aad, ct, tag, out_plain.data())) {
            sec::secure_zero(out_plain);
            out_plain.clear();
            return false;
        }
        return true;
    }

private:
    struct StekKey {
        std::array<std::uint8_t, 8> key_id{};
        crypto::AesGcmContext aead{};
        std::int64_t created_s = 0;
        bool valid = false;
    };

    struct StekState {
        StekKey cur{};
        StekKey prev{};
        ~StekState() noexcept {
            cur.aead.wipe();
            prev.aead.wipe();
            sec::secure_zero(cur.key_id);
            sec::secure_zero(prev.key_id);
        }
    };

    static std::size_t seal_with_key_into(const StekKey& k, std::span<const std::uint8_t> plaintext, std::span<std::uint8_t> out) noexcept {
        const std::size_t total = 1u + 8u + 12u + plaintext.size() + 16u;
        if (total > out.size()) return 0;
        std::array<std::uint8_t, 12> nonce{};
        drbg::fill_random(nonce);
        out[0] = kTicketFormatVersion;
        std::memcpy(out.data() + 1, k.key_id.data(), 8);
        std::memcpy(out.data() + 9, nonce.data(), 12);
        std::array<std::uint8_t, 16> tag{};
        k.aead.seal(nonce, std::span<const std::uint8_t>(out.data(), 9), plaintext, out.data() + 21, tag);
        std::memcpy(out.data() + 21 + plaintext.size(), tag.data(), 16);
        return total;
    }

    mutable WaitFreeStripedRcu<StekState, 64, 8> state_rcu_{};
    std::mutex rotate_mu_;
};

inline void push_ext(std::vector<std::uint8_t>& out, std::uint16_t type, std::span<const std::uint8_t> data) {
    push_u16(out, type);
    push_u16(out, static_cast<std::uint16_t>(data.size()));
    out.insert(out.end(), data.begin(), data.end());
}

[[nodiscard]] std::vector<std::uint8_t> wrap_hs_msg(std::uint8_t type, std::span<const std::uint8_t> body) {
    std::vector<std::uint8_t> msg;
    msg.reserve(4 + body.size());
    msg.push_back(type);
    push_u24(msg, body.size());
    msg.insert(msg.end(), body.begin(), body.end());
    return msg;
}

[[nodiscard]] std::size_t make_server_cv_input_into(
    std::span<const std::uint8_t> th,
    std::array<std::uint8_t, 160>& buf) noexcept {
    static constexpr std::string_view kCtx = "TLS 1.3, server CertificateVerify";
    std::memset(buf.data(), 0x20, 64);
    std::memcpy(buf.data() + 64, kCtx.data(), kCtx.size());
    buf[64 + kCtx.size()] = 0x00u;
    std::memcpy(buf.data() + 64 + kCtx.size() + 1, th.data(), th.size());
    return 64 + kCtx.size() + 1 + th.size();
}

inline std::size_t cipher_hlen(std::uint16_t cipher) noexcept {
    return (cipher == kCipherAes256GcmSha384) ? 48 : 32;
}

// Unified pre-compressed PRK helper dispatching SHA-384 vs SHA-256 with automatic RAII secure_zero.
struct HkdfPrkAny {
    crypto::HkdfPrk384 p384{};
    crypto::HkdfPrk256 p256{};
    bool sha384 = true;

    HkdfPrkAny(std::uint16_t cipher, std::span<const std::uint8_t> secret) noexcept
        : sha384(cipher == kCipherAes256GcmSha384) {
        if (sha384) p384.init(std::span<const std::uint8_t, 48>(secret.data(), 48));
        else p256.init(std::span<const std::uint8_t, 32>(secret.data(), 32));
    }

    void expand_label(std::string_view label, std::span<const std::uint8_t> ctx, std::span<std::uint8_t> out) const noexcept {
        if (sha384) p384.expand_label(label, ctx, out);
        else p256.expand_label(label, ctx, out);
    }
};

inline void copy_derived_zero_early_secret(std::uint16_t cipher, std::uint8_t* dst) noexcept {
    if (cipher == kCipherAes256GcmSha384) {
        static const auto kDerivedZeroEarly384 = []() noexcept {
            std::array<std::uint8_t, 48> z{}, d{};
            const auto e = crypto::hkdf_extract_sha384(z, z);
            const auto eh = crypto::Sha384::hash(std::span<const std::uint8_t>{});
            crypto::hkdf_expand_label_sha384(e, "derived", eh, d);
            return d;
        }();
        std::memcpy(dst, kDerivedZeroEarly384.data(), 48);
    } else {
        static const auto kDerivedZeroEarly256 = []() noexcept {
            std::array<std::uint8_t, 32> z{}, d{};
            const auto e = crypto::hkdf_extract_sha256(z, z);
            const auto eh = crypto::Sha256::hash(std::span<const std::uint8_t>{});
            crypto::hkdf_expand_label_sha256(e, "derived", eh, d);
            return d;
        }();
        std::memcpy(dst, kDerivedZeroEarly256.data(), 32);
    }
}

void init_record_keys(
    std::uint16_t cipher,
    std::span<const std::uint8_t> secret,
    crypto::AesGcmContext& aead,
    std::array<std::uint8_t, 12>& iv,
    std::uint64_t& seq,
    std::array<std::uint8_t, 48>& saved_secret,
    std::size_t& saved_hlen,
    bool& active,
    bool light_ghash = false,
    std::uint8_t* finished_key_out = nullptr) noexcept {
    saved_hlen = cipher_hlen(cipher);
    std::memcpy(saved_secret.data(), secret.data(), saved_hlen);
    HkdfPrkAny prk(cipher, secret);
    if (cipher == kCipherAes256GcmSha384) {
        std::array<std::uint8_t, 32> key{};
        prk.expand_label("key", {}, key);
        prk.expand_label("iv", {}, iv);
        if (finished_key_out) prk.expand_label("finished", {}, std::span<std::uint8_t>(finished_key_out, 48));
        if (light_ghash) aead.init_aes256_light(key);
        else aead.init_aes256(key);
        sec::secure_zero(key);
    } else {
        std::array<std::uint8_t, 16> key{};
        prk.expand_label("key", {}, key);
        prk.expand_label("iv", {}, iv);
        if (finished_key_out) prk.expand_label("finished", {}, std::span<std::uint8_t>(finished_key_out, 32));
        if (light_ghash) aead.init_aes128_light(key);
        else aead.init_aes128(key);
        sec::secure_zero(key);
    }
    seq = 0;
    active = true;
}

void rotate_record_keys(
    std::uint16_t cipher,
    crypto::AesGcmContext& aead,
    std::array<std::uint8_t, 12>& iv,
    std::uint64_t& seq,
    std::array<std::uint8_t, 48>& saved_secret,
    std::size_t& saved_hlen,
    bool& active) noexcept {
    std::array<std::uint8_t, 48> next_sec{};
    if (cipher == kCipherAes256GcmSha384) {
        crypto::hkdf_expand_label_sha384(std::span<const std::uint8_t, 48>(saved_secret.data(), 48), "traffic upd", {}, next_sec);
    } else {
        crypto::hkdf_expand_label_sha256(std::span<const std::uint8_t, 32>(saved_secret.data(), 32), "traffic upd", {},
                                         std::span<std::uint8_t>(next_sec.data(), 32));
    }
    init_record_keys(cipher, std::span(next_sec).first(saved_hlen), aead, iv, seq, saved_secret, saved_hlen, active);
    sec::secure_zero(next_sec);
}

inline std::array<std::uint8_t, 12> make_record_nonce(const std::array<std::uint8_t, 12>& iv, std::uint64_t seq) noexcept {
    std::array<std::uint8_t, 12> nonce = iv;
    write_u64_be(nonce.data() + 4, read_u64_be(iv.data() + 4) ^ seq);
    return nonce;
}

// A read can span several records. Only the record straddling a read boundary
// touches the connection buffer. The next call releases the borrowed record.
class RecordInput {
    std::span<const std::uint8_t> wire_;
    std::vector<std::uint8_t>& partial_;
    bool borrowed_ = false;
    std::size_t borrowed_len_ = 0;

    bool fill(std::size_t total) {
        const auto take = std::min(wire_.size(), total - partial_.size());
        if (take) {
            partial_.insert(partial_.end(), wire_.begin(), wire_.begin() + take);
            wire_ = wire_.subspan(take);
        }
        return partial_.size() == total;
    }

public:
    RecordInput(std::span<const std::uint8_t> wire, std::vector<std::uint8_t>& partial) noexcept
        : wire_(wire), partial_(partial) {}

    enum class Result { Ready, Partial, Oversize };

    Result next(std::span<const std::uint8_t>& record) {
        if (borrowed_) {
            if (borrowed_len_ >= partial_.size()) partial_.clear();
            else partial_.erase(partial_.begin(), partial_.begin() + static_cast<std::ptrdiff_t>(borrowed_len_));
            borrowed_ = false;
            borrowed_len_ = 0;
        }
        if (wire_.empty() && partial_.empty()) return Result::Partial;
        const bool direct = partial_.empty();
        if (direct && wire_.size() < 5) {
            partial_.assign(wire_.begin(), wire_.end());
            wire_ = {};
            return Result::Partial;
        }
        if (!direct && partial_.size() < 5 && !fill(5)) return Result::Partial;
        const auto* hdr = direct ? wire_.data() : partial_.data();
        const auto n = read_u16_be(hdr + 3);
        // Both supported suites have a 16-byte tag. TLSInnerPlaintext
        // (including the type and all padding) cannot exceed 2^14 + 1.
        const auto limit = Tls13TcpServer::kMaxRecordPlaintext + (hdr[0] == kRecApplicationData ? 17u : 0u);
        if (n > limit) return Result::Oversize;
        const std::size_t total = 5u + n;
        if (direct && wire_.size() >= total) [[likely]] {
            record = wire_.first(total);
            wire_ = wire_.subspan(total);
        } else {
            if (partial_.size() < total && !fill(total)) return Result::Partial;
            record = std::span<const std::uint8_t>(partial_.data(), total);
            borrowed_ = true;
            borrowed_len_ = total;
        }
        return Result::Ready;
    }

    void flush_remaining() {
        if (borrowed_) {
            if (borrowed_len_ >= partial_.size()) partial_.clear();
            else partial_.erase(partial_.begin(), partial_.begin() + static_cast<std::ptrdiff_t>(borrowed_len_));
            borrowed_ = false;
            borrowed_len_ = 0;
        }
        if (!wire_.empty()) {
            partial_.insert(partial_.end(), wire_.begin(), wire_.end());
            wire_ = {};
        }
    }
};

struct OpenedRecord {
    std::size_t size = 0;
    std::uint8_t type = 0;
    std::uint8_t error = 0;
};

template <typename Keys>
OpenedRecord open_tls_record(Keys& keys, std::span<const std::uint8_t> record,
                             std::uint8_t* dst, bool fragmented_handshake) noexcept {
    const auto n = record.size() - 5 - 16;
    if (keys.seq >= kMaxReceivedRecords) [[unlikely]] return {0, 0, kAlertUnexpectedMessage};
    const auto nonce = make_record_nonce(keys.iv, keys.seq++);
    if (!keys.aead.open(nonce, record.first<5>(), record.subspan(5, n), record.last<16>(), dst)) [[unlikely]] {
        sec::secure_zero(dst, n);
        return {0, 0, kAlertBadRecordMac};
    }
    std::size_t end = n;
    while (end && !dst[end - 1]) --end;
    if (!end || (fragmented_handshake && dst[end - 1] != kRecHandshake)) [[unlikely]] {
        sec::secure_zero(dst, n);
        return {0, 0, kAlertUnexpectedMessage};
    }
    return {end - 1, dst[end - 1], 0};
}

// The caller owns the output storage. Fragmentation and nonce advancement are identical
// for the vector-backed handshake/client path and the bounded reactor scratch buffer.
template <typename RecordKeysT>
void seal_tls_record(RecordKeysT& keys, std::uint8_t inner_type,
                     std::span<const std::span<const std::uint8_t>> parts,
                     std::size_t plaintext, std::uint8_t* dst) noexcept {
    const auto ct_len = plaintext + 1u + 16u;
    const std::array<std::uint8_t, 5> hdr = {
        kRecApplicationData, 0x03u, 0x03u,
        static_cast<std::uint8_t>(ct_len >> 8),
        static_cast<std::uint8_t>(ct_len & 0xFFu),
    };
    std::memcpy(dst, hdr.data(), hdr.size());
    std::array<std::uint8_t, 16> tag{};
    const auto nonce = make_record_nonce(keys.iv, keys.seq++);
    keys.aead.seal_with_trailer(nonce, hdr, parts, inner_type, dst + hdr.size(), tag);
    std::memcpy(dst + hdr.size() + plaintext + 1u, tag.data(), tag.size());
}

// KeyUpdate is the final record under the current write key. Its receiver
// switches to sequence zero before reading any subsequent application bytes.
template <typename Keys>
void seal_key_update(Keys& keys, std::uint8_t* dst) noexcept {
    constexpr std::array<std::uint8_t, 5> message{kHsKeyUpdate, 0, 0, 1, 0};
    const std::array parts{std::span<const std::uint8_t>(message)};
    seal_tls_record(keys, kRecHandshake, parts, message.size(), dst);
    keys.rotate(keys.hash_len == 48 ? kCipherAes256GcmSha384 : kCipherAes128GcmSha256);
}

template <typename Keys>
void append_key_update(Keys& keys, std::vector<std::uint8_t>& out) {
    const auto offset = out.size();
    out.resize(offset + Tls13TcpServer::kKeyUpdateWireBytes);
    seal_key_update(keys, out.data() + offset);
}

template <typename RecordKeysT, typename Allocate>
void seal_fragmented_records(
    RecordKeysT& keys, std::uint8_t inner_type,
    std::span<const std::span<const std::uint8_t>> parts, std::size_t max_plain,
    Allocate&& allocate) {
    std::size_t pi = 0;
    std::size_t poff = 0;
    std::array<std::span<const std::uint8_t>, Tls13TcpServer::kBurstMaxParts> rec_parts{};
    bool emitted_any = false;

    while (pi < parts.size() || !emitted_any) {
        std::size_t rec_cnt = 0;
        std::size_t rec_len = 0;
        while (pi < parts.size() && rec_len < max_plain && rec_cnt < rec_parts.size()) {
            const auto& cur = parts[pi];
            if (poff >= cur.size()) {
                ++pi;
                poff = 0;
                continue;
            }
            const std::size_t take = std::min<std::size_t>(cur.size() - poff, max_plain - rec_len);
            rec_parts[rec_cnt++] = cur.subspan(poff, take);
            rec_len += take;
            poff += take;
            if (poff >= cur.size()) {
                ++pi;
                poff = 0;
            }
        }
        while (pi < parts.size() && poff >= parts[pi].size()) {
            ++pi;
            poff = 0;
        }
        emitted_any = true;

        auto* dst = allocate(rec_len + Tls13TcpServer::kRecordOverhead);
        seal_tls_record(keys, inner_type, std::span(rec_parts).first(rec_cnt), rec_len, dst);
    }
}

template <typename RecordKeysT>
void seal_tls_records_iov(
    RecordKeysT& keys, std::uint8_t inner_type,
    std::span<const std::span<const std::uint8_t>> parts,
    std::vector<std::uint8_t>& out_tx, std::size_t max_plain) {
    std::size_t total_plain = 0;
    for (const auto& sp : parts) total_plain += sp.size();
    const std::size_t num_recs = total_plain == 0 ? 1u : (total_plain + max_plain - 1u) / max_plain;
    const auto reserve_target = out_tx.size() + total_plain + num_recs * Tls13TcpServer::kRecordOverhead;
    if (out_tx.capacity() < reserve_target) out_tx.reserve(reserve_target);
    auto append = [&](std::size_t bytes) {
        if (inner_type == kRecApplicationData && keys.seq >= kRotateAfterRecords) [[unlikely]] {
            append_key_update(keys, out_tx);
        }
        const auto off = out_tx.size();
        out_tx.resize(off + bytes);
        return out_tx.data() + off;
    };
    if (num_recs == 1 && parts.size() <= Tls13TcpServer::kBurstMaxParts) {
        seal_tls_record(keys, inner_type, parts, total_plain, append(total_plain + Tls13TcpServer::kRecordOverhead));
        return;
    }
    seal_fragmented_records(keys, inner_type, parts, max_plain, append);
}

} // namespace

// =============================================================================
// Tls13TcpServer
// =============================================================================
void Tls13TcpServer::RecordKeys::init(std::uint16_t cipher, std::span<const std::uint8_t> secret, bool light_ghash) noexcept {
    init_record_keys(cipher, secret, aead, iv, seq, traffic_secret, hash_len, active, light_ghash);
}
void Tls13TcpServer::RecordKeys::rotate(std::uint16_t cipher) noexcept {
    rotate_record_keys(cipher, aead, iv, seq, traffic_secret, hash_len, active);
}
void Tls13TcpServer::RecordKeys::wipe() noexcept {
    sec::secure_zero(&aead, sizeof(aead));
    sec::secure_zero(iv);
    sec::secure_zero(traffic_secret);
    seq = 0;
    active = false;
}

std::size_t seal_stateless_session_ticket_into(
    std::uint16_t cipher,
    bool pq_only,
    std::span<const std::uint8_t> psk,
    std::int64_t issued_s,
    std::int64_t expires_s,
    std::uint32_t age_add,
    std::string_view alpn,
    std::string_view sni,
    std::span<std::uint8_t> out) noexcept {
    std::array<std::uint8_t, 608> plain_buf;
    const std::size_t plain_len = encode_ticket_payload_into(
        cipher, pq_only, psk, issued_s, expires_s, age_add, alpn, sni, plain_buf);
    std::size_t sealed_len = 0;
    if (plain_len > 0) {
        try {
            sealed_len = StekManager::instance().seal_ticket_into(
                std::span<const std::uint8_t>(plain_buf.data(), plain_len), out);
        } catch (...) {
            sealed_len = 0;
        }
    }
    sec::secure_zero(plain_buf.data(), plain_len);
    return sealed_len;
}

std::vector<std::uint8_t> seal_stateless_session_ticket(const TlsSealedTicketPayload& payload) {
    std::array<std::uint8_t, kMaxSealedSessionTicketBytes> buf;
    const std::size_t n = seal_stateless_session_ticket_into(
        payload.cipher,
        payload.pq_only,
        std::span<const std::uint8_t>(payload.psk.data(), payload.psk_len),
        payload.issued_s,
        payload.expires_s,
        payload.age_add,
        payload.alpn,
        payload.sni,
        buf);
    return std::vector<std::uint8_t>(buf.data(), buf.data() + n);
}

bool open_stateless_session_ticket(std::span<const std::uint8_t> wire, TlsSealedTicketPayload& out) {
    std::vector<std::uint8_t> plain;
    if (!StekManager::instance().open_ticket(wire, plain)) return false;
    const bool ok = decode_ticket_payload(plain, out);
    sec::secure_zero(plain);
    if (!ok) sec::secure_zero(out.psk);
    return ok;
}

Tls13TcpServer::Tls13TcpServer(TlsTcpServerConfig cfg) : cfg_(std::move(cfg)) {}

Tls13TcpServer::~Tls13TcpServer() noexcept {
    sec::secure_zero(client_hs_secret_);
    sec::secure_zero(server_hs_secret_);
    sec::secure_zero(master_secret_);
    sec::secure_zero(th_server_finished_);
    transcript_.wipe();
    rx_hs_keys_.wipe();
    tx_hs_keys_.wipe();
    rx_app_keys_.wipe();
    tx_app_keys_.wipe();
    ktls_tx_offloaded_ = false;
    ktls_tx_rekey_ = false;
    ktls_tx_control_type_ = 0;
}

void Tls13TcpServer::reset_for_reuse(TlsTcpServerConfig cfg) noexcept {
    sec::secure_zero(client_hs_secret_);
    sec::secure_zero(server_hs_secret_);
    sec::secure_zero(master_secret_);
    sec::secure_zero(th_server_finished_);
    transcript_.wipe();
    rx_hs_keys_.wipe();
    tx_hs_keys_.wipe();
    rx_app_keys_.wipe();
    tx_app_keys_.wipe();
    if (!wire_rx_buf_.empty()) sec::secure_zero(wire_rx_buf_);
    if (!hs_rx_buf_.empty()) sec::secure_zero(hs_rx_buf_);
    if (wire_rx_buf_.capacity() > 32768) std::vector<std::uint8_t>{}.swap(wire_rx_buf_);
    else wire_rx_buf_.clear();
    if (hs_rx_buf_.capacity() > 16384) std::vector<std::uint8_t>{}.swap(hs_rx_buf_);
    else hs_rx_buf_.clear();
    hs_rx_head_ = 0;
    staged_ch_len_ = 0;
    cfg_ = std::move(cfg);
    state_ = State::ExpectClientHello;
    cipher_ = kCipherAes256GcmSha384;
    hash_len_ = 48;
    selected_group_ = 0;
    hrr_group_ = 0;
    client_sni_.clear();
    negotiated_alpn_.clear();
    error_.clear();
    peer_closed_ = false;
    resumed_psk_ = false;
    ktls_tx_offloaded_ = false;
    ktls_tx_rekey_ = false;
    ktls_tx_control_type_ = 0;
}

void Tls13TcpServer::compute_transcript_hash(std::span<std::uint8_t> out) const noexcept {
    transcript_.snapshot(out, cipher_ == kCipherAes256GcmSha384);
}

void Tls13TcpServer::compute_empty_hash(std::span<std::uint8_t> out) const noexcept {
    if (cipher_ == kCipherAes256GcmSha384) {
        static const auto kEmpty384 = crypto::Sha384::hash(std::span<const std::uint8_t>{});
        std::memcpy(out.data(), kEmpty384.data(), 48);
    } else {
        static const auto kEmpty256 = crypto::Sha256::hash(std::span<const std::uint8_t>{});
        std::memcpy(out.data(), kEmpty256.data(), 32);
    }
}

void Tls13TcpServer::hkdf_extract(std::span<const std::uint8_t> salt, std::span<const std::uint8_t> ikm, std::span<std::uint8_t> out) const noexcept {
    if (cipher_ == kCipherAes256GcmSha384) {
        auto prk = crypto::hkdf_extract_sha384(salt, ikm);
        std::memcpy(out.data(), prk.data(), 48);
    } else {
        auto prk = crypto::hkdf_extract_sha256(salt, ikm);
        std::memcpy(out.data(), prk.data(), 32);
    }
}

void Tls13TcpServer::hkdf_expand_label(std::span<const std::uint8_t> secret, std::string_view label, std::span<const std::uint8_t> ctx, std::span<std::uint8_t> out) const noexcept {
    if (cipher_ == kCipherAes256GcmSha384) {
        crypto::hkdf_expand_label_sha384(std::span<const std::uint8_t, 48>(secret.data(), 48), label, ctx, out);
    } else {
        crypto::hkdf_expand_label_sha256(std::span<const std::uint8_t, 32>(secret.data(), 32), label, ctx, out);
    }
}

void Tls13TcpServer::hmac_hash(std::span<const std::uint8_t> key, std::span<const std::uint8_t> msg, std::span<std::uint8_t> out) const noexcept {
    if (cipher_ == kCipherAes256GcmSha384) {
        auto m = crypto::hmac_sha384(key, msg);
        std::memcpy(out.data(), m.data(), 48);
    } else {
        auto m = crypto::hmac_sha256(key, msg);
        std::memcpy(out.data(), m.data(), 32);
    }
}

void Tls13TcpServer::write_plaintext_record(std::uint8_t content_type, std::span<const std::uint8_t> payload, std::vector<std::uint8_t>& out_tx) {
    std::size_t off = 0;
    do {
        const std::size_t chunk = std::min<std::size_t>(payload.size() - off, kMaxRecordPlaintext);
        out_tx.push_back(content_type);
        out_tx.push_back(0x03u);
        out_tx.push_back(0x03u);
        push_u16(out_tx, static_cast<std::uint16_t>(chunk));
        out_tx.insert(out_tx.end(), payload.data() + off, payload.data() + off + chunk);
        off += chunk;
    } while (off < payload.size());
}

void Tls13TcpServer::write_encrypted_record(RecordKeys& keys, std::uint8_t inner_type, std::span<const std::uint8_t> payload, std::vector<std::uint8_t>& out_tx) {
    const std::array<std::span<const std::uint8_t>, 1> one{payload};
    seal_tls_records_iov(keys, inner_type, one, out_tx, kMaxRecordPlaintext);
}

bool Tls13TcpServer::fail_with_alert(std::uint8_t alert_desc, std::string_view reason, std::vector<std::uint8_t>& out_tx) {
    state_ = State::Failed;
    error_ = std::string(reason);
    const std::array<std::uint8_t, 2> alert_msg = {2u, alert_desc}; // fatal
    if (ktls_tx_offloaded_ && tx_app_keys_.active) {
        out_tx.insert(out_tx.end(), alert_msg.begin(), alert_msg.end());
        ktls_tx_control_type_ = kRecAlert;
    } else if (tx_app_keys_.active) write_encrypted_record(tx_app_keys_, kRecAlert, alert_msg, out_tx);
    else if (tx_hs_keys_.active) write_encrypted_record(tx_hs_keys_, kRecAlert, alert_msg, out_tx);
    else write_plaintext_record(kRecAlert, alert_msg, out_tx);
    return false;
}

void Tls13TcpServer::encrypt_app_data(std::span<const std::uint8_t> plain, std::vector<std::uint8_t>& out_wire_tx) {
    if (state_ != State::Complete || !tx_app_keys_.active || plain.empty()) return;
    write_encrypted_record(tx_app_keys_, kRecApplicationData, plain, out_wire_tx);
}

void Tls13TcpServer::encrypt_app_data_iov(
    std::span<const std::span<const std::uint8_t>> parts,
    std::vector<std::uint8_t>& out_wire_tx) {
    if (state_ != State::Complete || !tx_app_keys_.active || parts.empty()) return;
    bool has_bytes = false;
    for (const auto& sp : parts) {
        if (!sp.empty()) { has_bytes = true; break; }
    }
    if (!has_bytes) return;
    seal_tls_records_iov(tx_app_keys_, kRecApplicationData, parts, out_wire_tx, kMaxRecordPlaintext);
}

std::size_t Tls13TcpServer::encrypt_app_data_into(
    std::span<const std::span<const std::uint8_t>> parts,
    std::uint8_t* dst,
    std::size_t dst_cap) noexcept {
    if (state_ != State::Complete || !tx_app_keys_.active || !dst) return 0;
    std::size_t total_plain = 0;
    for (const auto& sp : parts) {
        if (sp.size() > kMaxRecordPlaintext - total_plain) return 0;
        total_plain += sp.size();
    }
    const auto prefix = tx_app_keys_.seq >= kRotateAfterRecords ? kKeyUpdateWireBytes : 0;
    if (!total_plain || prefix + total_plain + kRecordOverhead > dst_cap) return 0;
    if (prefix) [[unlikely]] seal_key_update(tx_app_keys_, dst);
    seal_tls_record(tx_app_keys_, kRecApplicationData, parts, total_plain, dst + prefix);
    return prefix + total_plain + kRecordOverhead;
}

std::size_t Tls13TcpServer::encrypt_app_data_burst(
    std::span<const std::span<const std::uint8_t>> parts, std::span<std::uint8_t> dst) noexcept {
    if (state_ != State::Complete || !tx_app_keys_.active || parts.size() > kBurstMaxParts) return 0;
    std::size_t total_plain = 0;
    for (const auto& part : parts) {
        if (part.size() > kBurstPlaintext - total_plain) return 0;
        total_plain += part.size();
    }
    // The part count bound guarantees no record has to split for lack of span slots.
    const auto records = (total_plain + kMaxRecordPlaintext - 1) / kMaxRecordPlaintext;
    const auto prefix = tx_app_keys_.seq + records > kRotateAfterRecords ? kKeyUpdateWireBytes : 0;
    const auto wire_size = prefix + total_plain + records * kRecordOverhead;
    if (!total_plain || wire_size > dst.size()) return 0;
    if (prefix) [[unlikely]] {
        seal_key_update(tx_app_keys_, dst.data());
        dst = dst.subspan(prefix);
    }
    if (records == 1) [[likely]] {
        seal_tls_record(tx_app_keys_, kRecApplicationData, parts, total_plain, dst.data());
    } else {
        auto* cursor = dst.data();
        seal_fragmented_records(tx_app_keys_, kRecApplicationData, parts, kMaxRecordPlaintext,
            [&](std::size_t bytes) noexcept { return std::exchange(cursor, cursor + bytes); });
    }
    return wire_size;
}

void Tls13TcpServer::append_close_notify(std::vector<std::uint8_t>& out_wire_tx) {
    if (!tx_app_keys_.active) return;
    const std::array<std::uint8_t, 2> cn = {1u, kAlertCloseNotify};
    if (ktls_tx_offloaded_) {
        out_wire_tx.insert(out_wire_tx.end(), cn.begin(), cn.end());
        ktls_tx_control_type_ = kRecAlert;
        return;
    }
    write_encrypted_record(tx_app_keys_, kRecAlert, cn, out_wire_tx);
}

bool Tls13TcpServer::export_ktls_tx_keys(KtlsTxKeys& out) const noexcept {
    out.wipe();
    if (state_ != State::Complete || !tx_app_keys_.active) return false;
    if (cipher_ != kCipherAes128GcmSha256 && cipher_ != kCipherAes256GcmSha384) return false;
    out.cipher = cipher_;
    out.iv = tx_app_keys_.iv;
    out.seq = tx_app_keys_.seq;
    HkdfPrkAny prk(cipher_, std::span(tx_app_keys_.traffic_secret).first(tx_app_keys_.hash_len));
    if (cipher_ == kCipherAes256GcmSha384) {
        out.key_len = 32;
        prk.expand_label("key", {}, out.key);
    } else {
        out.key_len = 16;
        prk.expand_label("key", {}, std::span<std::uint8_t>(out.key.data(), 16));
    }
    return true;
}

void Tls13TcpServer::set_ktls_tx_offload(bool enabled) noexcept {
    ktls_tx_offloaded_ = enabled;
    if (!enabled) {
        ktls_tx_rekey_ = false;
        ktls_tx_control_type_ = 0;
    }
}

std::uint8_t Tls13TcpServer::take_ktls_tx_control_type() noexcept {
    return std::exchange(ktls_tx_control_type_, 0);
}

bool Tls13TcpServer::take_ktls_tx_rekey() noexcept {
    return std::exchange(ktls_tx_rekey_, false);
}

bool Tls13TcpServer::ktls_tx_needs_key_update(std::uint64_t records_sent) const noexcept {
    return ktls_tx_offloaded_ && records_sent >= kRotateAfterRecords;
}

void Tls13TcpServer::emit_ktls_tx_key_update(std::vector<std::uint8_t>& out_wire_tx) {
    if (!ktls_tx_offloaded_ || !tx_app_keys_.active) return;
    constexpr std::array<std::uint8_t, 5> message{kHsKeyUpdate, 0, 0, 1, 0};
    out_wire_tx.insert(out_wire_tx.end(), message.begin(), message.end());
    ktls_tx_control_type_ = kRecHandshake;
    tx_app_keys_.rotate(cipher_);
    ktls_tx_rekey_ = true;
}

Tls13TcpServer::ClientHelloStage Tls13TcpServer::stage_client_hello(
    std::span<const std::uint8_t> wire_rx,
    std::vector<std::uint8_t>& out_wire_tx) {
    if (is_failed()) return ClientHelloStage::Error;
    if (peer_closed_ || !awaiting_client_hello()) return ClientHelloStage::Inline;
    if (staged_ch_len_ > 0) return ClientHelloStage::ReadyToOffload;
    if (wire_rx.size() > 512 * 1024 - wire_rx_buf_.size()) {
        (void)fail_with_alert(kAlertDecodeError, "TLS RX buffer overflow", out_wire_tx);
        return ClientHelloStage::Error;
    }
    RecordInput input(wire_rx, wire_rx_buf_);
    std::span<const std::uint8_t> record;
    while (true) {
        const auto status = input.next(record);
        if (status == RecordInput::Result::Partial) return ClientHelloStage::NeedMore;
        if (status == RecordInput::Result::Oversize) {
            (void)fail_with_alert(kAlertRecordOverflow, "TLS record exceeds RFC 8446 limit", out_wire_tx);
            return ClientHelloStage::Error;
        }
        const bool fragmented = hs_rx_buf_.size() != hs_rx_head_;
        const auto body = record.subspan(5);
        if (record[0] == kRecChangeCipherSpec && !fragmented &&
            state_ != State::ExpectClientHello && body.size() == 1 && body[0] == 1) {
            continue;
        }
        if (record[0] != kRecHandshake) {
            (void)fail_with_alert(kAlertUnexpectedMessage, "Unexpected plaintext TLS record", out_wire_tx);
            return ClientHelloStage::Error;
        }
        if (body.empty()) {
            (void)fail_with_alert(kAlertUnexpectedMessage, "Empty TLS handshake record", out_wire_tx);
            return ClientHelloStage::Error;
        }
        const std::size_t avail = hs_rx_buf_.size() - hs_rx_head_;
        if (avail + body.size() > 64 * 1024) {
            (void)fail_with_alert(kAlertDecodeError, "Handshake buffer overflow", out_wire_tx);
            return ClientHelloStage::Error;
        }
        if (avail == 0) {
            hs_rx_buf_.clear();
            hs_rx_head_ = 0;
        } else if (hs_rx_head_ >= 4096) {
            std::memmove(hs_rx_buf_.data(), hs_rx_buf_.data() + hs_rx_head_, avail);
            hs_rx_buf_.resize(avail);
            hs_rx_head_ = 0;
        }
        hs_rx_buf_.insert(hs_rx_buf_.end(), body.begin(), body.end());

        if (hs_rx_buf_.size() - hs_rx_head_ >= 4) {
            const std::uint8_t* hp = hs_rx_buf_.data() + hs_rx_head_;
            const std::uint8_t mtype = hp[0];
            const std::size_t mlen = (std::size_t{hp[1]} << 16) | (std::size_t{hp[2]} << 8) | hp[3];
            if (mlen > 64 * 1024) {
                (void)fail_with_alert(kAlertDecodeError, "Handshake message too large", out_wire_tx);
                return ClientHelloStage::Error;
            }
            if (hs_rx_buf_.size() - hs_rx_head_ >= 4 + mlen) {
                if (mtype != kHsClientHello) {
                    (void)fail_with_alert(kAlertUnexpectedMessage, "Expected plaintext ClientHello", out_wire_tx);
                    return ClientHelloStage::Error;
                }
                if (hs_rx_head_ + 4 + mlen != hs_rx_buf_.size()) {
                    (void)fail_with_alert(kAlertUnexpectedMessage, "TLS key transition inside a record", out_wire_tx);
                    return ClientHelloStage::Error;
                }
                staged_ch_len_ = 4 + mlen;
                input.flush_remaining();
                return ClientHelloStage::ReadyToOffload;
            }
        }
    }
}

bool Tls13TcpServer::complete_staged_client_hello(std::vector<std::uint8_t>& out_wire_tx) {
    if (is_failed()) return false;
    if (staged_ch_len_ < 4 || hs_rx_head_ + staged_ch_len_ > hs_rx_buf_.size()) {
        return fail_with_alert(kAlertInternalError, "No staged ClientHello", out_wire_tx);
    }
    const std::span<const std::uint8_t> full(hs_rx_buf_.data() + hs_rx_head_, staged_ch_len_);
    const std::span<const std::uint8_t> body = full.subspan(4);
    const bool ok = handle_client_hello(full, body, out_wire_tx);
    hs_rx_buf_.clear();
    hs_rx_head_ = 0;
    staged_ch_len_ = 0;
    return ok;
}

bool Tls13TcpServer::feed_encrypted(
    std::span<const std::uint8_t> wire_rx,
    std::string& out_app_plain,
    std::vector<std::uint8_t>& out_wire_tx) {
    std::size_t unused = 0;
    return feed_encrypted_into(wire_rx, nullptr, unused, 0, out_app_plain, out_wire_tx);
}

bool Tls13TcpServer::feed_encrypted_into(
    std::span<const std::uint8_t> wire_rx,
    std::uint8_t* dst,
    std::size_t& dst_end,
    std::size_t dst_cap,
    std::string& overflow_plain,
    std::vector<std::uint8_t>& out_wire_tx) {
    if (is_failed()) return false;
    if (peer_closed_) return true;
    if (dst_end > dst_cap || (!dst && dst_cap)) {
        return fail_with_alert(kAlertInternalError, "Invalid TLS output buffer", out_wire_tx);
    }
    if (wire_rx.size() > 512 * 1024 - wire_rx_buf_.size()) {
        return fail_with_alert(kAlertDecodeError, "TLS RX buffer overflow", out_wire_tx);
    }
    RecordInput input(wire_rx, wire_rx_buf_);
    std::span<const std::uint8_t> record;
    while (true) {
        const auto status = input.next(record);
        if (status == RecordInput::Result::Partial) return true;
        if (status == RecordInput::Result::Oversize) {
            return fail_with_alert(kAlertRecordOverflow, "TLS record exceeds RFC 8446 limit", out_wire_tx);
        }
        const bool fragmented = hs_rx_buf_.size() != hs_rx_head_;
        if (record[0] != kRecApplicationData) [[unlikely]] {
            const auto body = record.subspan(5);
            if (record[0] == kRecHandshake &&
                (state_ == State::ExpectClientHello || state_ == State::ExpectClientHelloAfterHrr)) {
                if (!process_handshake_bytes(body, false, out_wire_tx)) return false;
                continue;
            }
            if (record[0] == kRecChangeCipherSpec && !fragmented && !is_complete() &&
                state_ != State::ExpectClientHello && body.size() == 1 && body[0] == 1) continue;
            return fail_with_alert(kAlertUnexpectedMessage, "Unexpected plaintext TLS record", out_wire_tx);
        }
        auto& keys = is_complete() ? rx_app_keys_ : rx_hs_keys_;
        if (!keys.active || record.size() < 22) {
            return fail_with_alert(kAlertBadRecordMac, "Invalid encrypted TLS record", out_wire_tx);
        }
        const auto pt_len = record.size() - 5 - 16;
        const bool direct = overflow_plain.empty() && pt_len <= dst_cap - dst_end;
        const auto old_size = overflow_plain.size();
        std::uint8_t* plain;
        OpenedRecord opened;
        if (direct) {
            plain = dst + dst_end;
            opened = open_tls_record(keys, record, plain, fragmented);
            if (opened.type == kRecApplicationData && is_complete()) [[likely]] {
                dst_end += opened.size;
                continue;
            }
        } else {
            // Decrypt directly into the string's spare capacity. No unauthenticated
            // byte can change its published size or advance the binary cursor.
            overflow_plain.resize_and_overwrite(old_size + pt_len, [&](char* buf, std::size_t) noexcept {
                auto* out = reinterpret_cast<std::uint8_t*>(buf + old_size);
                opened = open_tls_record(keys, record, out, fragmented);
                if (opened.error) return old_size;
                if (opened.type != kRecApplicationData || !is_complete()) return old_size + pt_len;
                if (!old_size && dst_end < dst_cap) [[unlikely]] {
                    const auto take = std::min(opened.size, dst_cap - dst_end);
                    std::memcpy(dst + dst_end, out, take);
                    dst_end += take;
                    std::memmove(out, out + take, opened.size - take);
                    return opened.size - take;
                }
                return old_size + opened.size;
            });
            if (opened.type == kRecApplicationData && is_complete()) [[likely]] continue;
            plain = reinterpret_cast<std::uint8_t*>(overflow_plain.data() + old_size);
        }
        if (opened.error) {
            return fail_with_alert(opened.error, "Invalid TLS inner plaintext", out_wire_tx);
        }
        const bool handshake = opened.type == kRecHandshake;
        const bool close = opened.type == kRecAlert && opened.size == 2 && plain[1] == kAlertCloseNotify;
        const bool ok = handshake && process_handshake_bytes({plain, opened.size}, true, out_wire_tx);
        sec::secure_zero(plain, pt_len);
        if (!direct) overflow_plain.resize(old_size);
        if (handshake) {
            if (!ok) return false;
        } else if (close) {
            peer_closed_ = true;
            return true;
        } else {
            return fail_with_alert(kAlertUnexpectedMessage, "Unexpected encrypted TLS message", out_wire_tx);
        }
    }
}

bool Tls13TcpServer::process_handshake_bytes(std::span<const std::uint8_t> data, bool encrypted, std::vector<std::uint8_t>& out_tx) {
    if (data.empty()) return fail_with_alert(kAlertUnexpectedMessage, "Empty TLS handshake record", out_tx);
    const std::size_t avail = hs_rx_buf_.size() - hs_rx_head_;
    if (avail + data.size() > 64 * 1024) {
        return fail_with_alert(kAlertDecodeError, "Handshake buffer overflow", out_tx);
    }
    if (avail == 0) {
        hs_rx_buf_.clear();
        hs_rx_head_ = 0;
    } else if (hs_rx_head_ >= 4096) {
        std::memmove(hs_rx_buf_.data(), hs_rx_buf_.data() + hs_rx_head_, avail);
        hs_rx_buf_.resize(avail);
        hs_rx_head_ = 0;
    }
    hs_rx_buf_.insert(hs_rx_buf_.end(), data.begin(), data.end());

    while (hs_rx_buf_.size() - hs_rx_head_ >= 4) {
        const std::uint8_t* hp = hs_rx_buf_.data() + hs_rx_head_;
        const std::uint8_t mtype = hp[0];
        const std::size_t mlen = (std::size_t{hp[1]} << 16) | (std::size_t{hp[2]} << 8) | hp[3];
        if (mlen > 64 * 1024) return fail_with_alert(kAlertDecodeError, "Handshake message too large", out_tx);
        if (hs_rx_buf_.size() - hs_rx_head_ < 4 + mlen) break;

        const std::span<const std::uint8_t> full(hp, 4 + mlen);
        const std::span<const std::uint8_t> body = full.subspan(4);
        hs_rx_head_ += 4 + mlen;
        if (hs_rx_head_ != hs_rx_buf_.size() &&
            (mtype == kHsClientHello || mtype == kHsFinished || mtype == kHsKeyUpdate)) {
            return fail_with_alert(kAlertUnexpectedMessage, "TLS key transition inside a record", out_tx);
        }

        if (state_ == State::ExpectClientHello || state_ == State::ExpectClientHelloAfterHrr) {
            if (encrypted || mtype != kHsClientHello) {
                return fail_with_alert(kAlertUnexpectedMessage, "Expected plaintext ClientHello", out_tx);
            }
            if (!handle_client_hello(full, body, out_tx)) return false;
        } else if (state_ == State::ExpectClientFinished) {
            if (!encrypted || mtype != kHsFinished) {
                return fail_with_alert(kAlertUnexpectedMessage, "Expected encrypted ClientFinished", out_tx);
            }
            if (!handle_client_finished(full, body, out_tx)) return false;
        } else if (state_ == State::Complete) {
            if (mtype == kHsKeyUpdate && encrypted) {
                if (body.size() != 1 || body[0] > 1) {
                    return fail_with_alert(kAlertIllegalParameter, "Invalid TLS KeyUpdate", out_tx);
                }
                rx_app_keys_.rotate(cipher_);
                if (body[0] == 1) {
                    if (ktls_tx_offloaded_) emit_ktls_tx_key_update(out_tx);
                    else append_key_update(tx_app_keys_, out_tx);
                }
            } else {
                return fail_with_alert(kAlertUnexpectedMessage, "Unexpected post-handshake message", out_tx);
            }
        }
    }
    if (hs_rx_head_ >= hs_rx_buf_.size()) {
        hs_rx_buf_.clear();
        hs_rx_head_ = 0;
    }
    return true;
}

bool Tls13TcpServer::handle_client_hello(
    std::span<const std::uint8_t> full_msg,
    std::span<const std::uint8_t> body,
    std::vector<std::uint8_t>& out_tx) {
    if (!cfg_.identity || cfg_.identity->cert_chain_der.empty()) {
        return fail_with_alert(kAlertInternalError, "Missing TLS server identity", out_tx);
    }
    if (body.size() < 2 + 32 + 1) return fail_with_alert(kAlertDecodeError, "Truncated ClientHello", out_tx);
    std::size_t pos = 0;
    const std::uint16_t legacy_ver = read_u16_be(body.data() + pos); pos += 2;
    if (legacy_ver != 0x0303u) return fail_with_alert(kAlertProtocolVersion, "Unsupported legacy_version", out_tx);
    pos += 32; // client_random

    const std::uint8_t sess_len = body[pos++];
    if (sess_len > 32 || pos + sess_len + 2 > body.size()) return fail_with_alert(kAlertDecodeError, "Invalid session_id", out_tx);
    const auto legacy_session_id = body.subspan(pos, sess_len);
    pos += sess_len;

    const std::uint16_t cs_len = read_u16_be(body.data() + pos); pos += 2;
    if (cs_len < 2 || (cs_len & 1u) != 0 || pos + cs_len + 1 > body.size()) {
        return fail_with_alert(kAlertDecodeError, "Invalid cipher_suites", out_tx);
    }
    bool offered_256 = false, offered_128 = false;
    for (std::size_t i = 0; i < cs_len; i += 2) {
        const std::uint16_t cs = read_u16_be(body.data() + pos + i);
        if (cs == kCipherAes256GcmSha384) offered_256 = true;
        else if (cs == kCipherAes128GcmSha256) offered_128 = true;
    }
    pos += cs_len;

    std::optional<std::uint16_t> chosen_cipher;
    if (offered_256) chosen_cipher = kCipherAes256GcmSha384;
    else if (offered_128 && !cfg_.pq_only) chosen_cipher = kCipherAes128GcmSha256;
    if (!chosen_cipher) return fail_with_alert(kAlertHandshakeFailure, "No mutually acceptable TLS 1.3 cipher suite (PQ-only requires AES-256-GCM-SHA384)", out_tx);

    const std::uint8_t comp_len = body[pos++];
    if (comp_len < 1 || pos + comp_len + 2 > body.size()) return fail_with_alert(kAlertIllegalParameter, "Invalid compression", out_tx);
    pos += comp_len;

    const std::uint16_t exts_len = read_u16_be(body.data() + pos); pos += 2;
    if (pos + exts_len != body.size()) return fail_with_alert(kAlertDecodeError, "Invalid extensions length", out_tx);
    const auto exts_span = body.subspan(pos, exts_len);

    bool supports_tls13 = false;
    bool supports_hybrid = false, supports_mlkem = false, supports_x25519 = false, supports_p256 = false;
    bool supports_our_sig = false;
    bool supports_psk_dhe_ke = false;
    bool saw_alpn = false;
    bool saw_sni = false;
    std::vector<std::string> client_alpns;
    std::vector<std::span<const std::uint8_t>> offered_psk_ids;
    std::vector<std::span<const std::uint8_t>> offered_psk_binders;
    std::size_t psk_binders_wire_len = 0;

    const std::uint16_t required_sig = (cfg_.identity->key_type == crypto::TlsKeyType::MlDsa65)
        ? kSigMlDsa65
        : ((cfg_.identity->key_type == crypto::TlsKeyType::Ed25519) ? kSigEd25519 : kSigEcdsaP256Sha256);

    std::optional<std::array<std::uint8_t, pqc::kMlKem768EkBytes + 32>> peer_hybrid;
    std::optional<std::array<std::uint8_t, pqc::kMlKem768EkBytes>> peer_mlkem;
    std::optional<std::array<std::uint8_t, 32>> peer_x25519;
    std::optional<std::array<std::uint8_t, 65>> peer_p256;

    std::size_t epos = 0;
    while (epos < exts_span.size()) {
        if (epos + 4 > exts_span.size()) return fail_with_alert(kAlertDecodeError, "Truncated extension", out_tx);
        const std::uint16_t etype = read_u16_be(exts_span.data() + epos);
        const std::uint16_t elen = read_u16_be(exts_span.data() + epos + 2);
        epos += 4;
        if (epos + elen > exts_span.size()) return fail_with_alert(kAlertDecodeError, "Extension overflow", out_tx);
        const auto edata = exts_span.subspan(epos, elen);
        epos += elen;

        if (etype == kExtServerName && edata.size() >= 5) {
            std::size_t sp = 2;
            while (sp + 3 <= edata.size()) {
                const std::uint8_t nt = edata[sp];
                const std::uint16_t nlen = read_u16_be(edata.data() + sp + 1);
                sp += 3;
                if (sp + nlen > edata.size()) break;
                if (nt == 0 && nlen > 0 && nlen <= 255) {
                    client_sni_.assign(reinterpret_cast<const char*>(edata.data() + sp), nlen);
                    saw_sni = true;
                }
                sp += nlen;
            }
        } else if (etype == kExtSupportedVers && edata.size() >= 3) {
            const std::uint8_t vlen = edata[0];
            if (1u + vlen == edata.size()) {
                for (std::size_t i = 1; i + 1 < edata.size(); i += 2) {
                    if (read_u16_be(edata.data() + i) == 0x0304u) supports_tls13 = true;
                }
            }
        } else if (etype == kExtSupportedGroups && edata.size() >= 4) {
            for (std::size_t i = 2; i + 1 < edata.size(); i += 2) {
                const std::uint16_t g = read_u16_be(edata.data() + i);
                if (g == kGroupX25519MlKem768) supports_hybrid = true;
                else if (g == kGroupMlKem768) supports_mlkem = true;
                else if (g == kGroupX25519) supports_x25519 = true;
                else if (g == kGroupSecp256r1) supports_p256 = true;
            }
        } else if (etype == kExtSigAlgs && edata.size() >= 4) {
            for (std::size_t i = 2; i + 1 < edata.size(); i += 2) {
                if (read_u16_be(edata.data() + i) == required_sig) supports_our_sig = true;
            }
        } else if (etype == kExtAlpn && edata.size() >= 3) {
            saw_alpn = true;
            std::size_t ap = 2;
            while (ap < edata.size()) {
                const std::uint8_t plen = edata[ap++];
                if (plen == 0 || ap + plen > edata.size()) break;
                client_alpns.emplace_back(reinterpret_cast<const char*>(edata.data() + ap), plen);
                ap += plen;
            }
        } else if (etype == kExtPskKeyExchangeModes && edata.size() >= 2) {
            const std::uint8_t mlen = edata[0];
            if (1u + mlen == edata.size()) {
                for (std::size_t i = 1; i < edata.size(); ++i) {
                    if (edata[i] == kPskModeDheKe) supports_psk_dhe_ke = true;
                }
            }
        } else if (etype == kExtPreSharedKey) {
            // RFC 8446 §4.2.11: pre_shared_key MUST be the last extension in ClientHello.
            if (epos != exts_span.size()) {
                return fail_with_alert(kAlertIllegalParameter, "pre_shared_key must be the last ClientHello extension", out_tx);
            }
            if (edata.size() < 4) return fail_with_alert(kAlertDecodeError, "Malformed pre_shared_key extension", out_tx);
            const std::uint16_t ids_len = read_u16_be(edata.data());
            if (2u + ids_len + 2u > edata.size()) {
                return fail_with_alert(kAlertDecodeError, "Invalid pre_shared_key identities length", out_tx);
            }
            std::size_t ip = 2;
            while (ip < 2u + ids_len) {
                if (ip + 2u > 2u + ids_len) return fail_with_alert(kAlertDecodeError, "Truncated PSK identity", out_tx);
                const std::uint16_t idl = read_u16_be(edata.data() + ip);
                ip += 2u;
                if (idl == 0 || ip + idl + 4u > 2u + ids_len) {
                    return fail_with_alert(kAlertDecodeError, "Malformed PSK identity entry", out_tx);
                }
                offered_psk_ids.push_back(edata.subspan(ip, idl));
                ip += idl + 4u; // identity + obfuscated_ticket_age
            }
            const std::uint16_t binders_len = read_u16_be(edata.data() + 2u + ids_len);
            if (2u + ids_len + 2u + binders_len != edata.size()) {
                return fail_with_alert(kAlertDecodeError, "Invalid pre_shared_key binders length", out_tx);
            }
            std::size_t bp = 2u + ids_len + 2u;
            while (bp < edata.size()) {
                const std::uint8_t bl = edata[bp++];
                if (bl < 32u || bp + bl > edata.size()) {
                    return fail_with_alert(kAlertDecodeError, "Malformed PSK binder entry", out_tx);
                }
                offered_psk_binders.push_back(edata.subspan(bp, bl));
                bp += bl;
            }
            if (offered_psk_ids.empty() || offered_psk_ids.size() != offered_psk_binders.size()) {
                return fail_with_alert(kAlertIllegalParameter, "Mismatched PSK identity and binder counts", out_tx);
            }
            psk_binders_wire_len = 2u + binders_len;
        } else if (etype == kExtKeyShare && edata.size() >= 2) {
            std::size_t kp = 2;
            while (kp + 4 <= edata.size()) {
                const std::uint16_t grp = read_u16_be(edata.data() + kp);
                const std::uint16_t dlen = read_u16_be(edata.data() + kp + 2);
                kp += 4;
                if (kp + dlen > edata.size()) break;
                if (grp == kGroupX25519MlKem768 && dlen == pqc::kMlKem768EkBytes + 32 && !peer_hybrid) {
                    std::array<std::uint8_t, pqc::kMlKem768EkBytes + 32> v{};
                    std::memcpy(v.data(), edata.data() + kp, v.size());
                    peer_hybrid = v;
                } else if (grp == kGroupMlKem768 && dlen == pqc::kMlKem768EkBytes && !peer_mlkem) {
                    std::array<std::uint8_t, pqc::kMlKem768EkBytes> v{};
                    std::memcpy(v.data(), edata.data() + kp, v.size());
                    peer_mlkem = v;
                } else if (grp == kGroupX25519 && dlen == 32 && !peer_x25519) {
                    std::array<std::uint8_t, 32> v{};
                    std::memcpy(v.data(), edata.data() + kp, 32);
                    peer_x25519 = v;
                } else if (grp == kGroupSecp256r1 && dlen == 65 && edata[kp] == 0x04u && !peer_p256) {
                    std::array<std::uint8_t, 65> v{};
                    std::memcpy(v.data(), edata.data() + kp, 65);
                    peer_p256 = v;
                }
                kp += dlen;
            }
        }
    }

    if (!supports_tls13) return fail_with_alert(kAlertProtocolVersion, "Client does not support TLS 1.3", out_tx);

    // Server-preference ALPN selection
    negotiated_alpn_.clear();
    if (saw_alpn && !cfg_.supported_alpns.empty()) {
        for (const auto& sp : cfg_.supported_alpns) {
            for (const auto& cp : client_alpns) {
                if (sp == cp) { negotiated_alpn_ = sp; break; }
            }
            if (!negotiated_alpn_.empty()) break;
        }
        if (negotiated_alpn_.empty()) {
            return fail_with_alert(kAlertNoApplicationProtocol, "No mutually supported ALPN", out_tx);
        }
    }

    if (state_ == State::ExpectClientHello) {
        cipher_ = *chosen_cipher;
        hash_len_ = cipher_hlen(cipher_);
    } else if (*chosen_cipher != cipher_) {
        return fail_with_alert(kAlertIllegalParameter, "Cipher changed across HRR", out_tx);
    }

    // Priority order: X25519MLKEM768 > ML-KEM-768 > X25519 > secp256r1 (fail-closed if pq_only!)
    selected_group_ = 0;
    if (peer_hybrid) selected_group_ = kGroupX25519MlKem768;
    else if (peer_mlkem) selected_group_ = kGroupMlKem768;
    else if (!cfg_.pq_only && peer_x25519) selected_group_ = kGroupX25519;
    else if (!cfg_.pq_only && peer_p256) selected_group_ = kGroupSecp256r1;

    if (selected_group_ == 0) {
        if (state_ == State::ExpectClientHelloAfterHrr) {
            return fail_with_alert(kAlertIllegalParameter, "Client failed to supply requested key share after HRR", out_tx);
        }
        if (supports_hybrid) hrr_group_ = kGroupX25519MlKem768;
        else if (supports_mlkem) hrr_group_ = kGroupMlKem768;
        else if (!cfg_.pq_only && supports_x25519) hrr_group_ = kGroupX25519;
        else if (!cfg_.pq_only && supports_p256) hrr_group_ = kGroupSecp256r1;
        else return fail_with_alert(kAlertHandshakeFailure, "No mutually supported PQ/hybrid key exchange group", out_tx);

        transcript_.init_from_message_hash(full_msg, cipher_ == kCipherAes256GcmSha384);

        std::vector<std::uint8_t> hrr_body;
        push_u16(hrr_body, 0x0303u);
        hrr_body.insert(hrr_body.end(), kHrrRandom.begin(), kHrrRandom.end());
        hrr_body.push_back(static_cast<std::uint8_t>(legacy_session_id.size()));
        hrr_body.insert(hrr_body.end(), legacy_session_id.begin(), legacy_session_id.end());
        push_u16(hrr_body, cipher_);
        hrr_body.push_back(0x00u);
        std::vector<std::uint8_t> hrr_exts;
        const std::array<std::uint8_t, 2> v13{0x03, 0x04};
        push_ext(hrr_exts, kExtSupportedVers, v13);
        const std::array<std::uint8_t, 2> gb{static_cast<std::uint8_t>(hrr_group_ >> 8), static_cast<std::uint8_t>(hrr_group_ & 0xFFu)};
        push_ext(hrr_exts, kExtKeyShare, gb);
        push_u16(hrr_body, static_cast<std::uint16_t>(hrr_exts.size()));
        hrr_body.insert(hrr_body.end(), hrr_exts.begin(), hrr_exts.end());

        auto hrr_msg = wrap_hs_msg(kHsServerHello, hrr_body);
        transcript_.update(hrr_msg);
        write_plaintext_record(kRecHandshake, hrr_msg, out_tx);
        const std::array<std::uint8_t, 1> ccs = {0x01u};
        write_plaintext_record(kRecChangeCipherSpec, ccs, out_tx);
        state_ = State::ExpectClientHelloAfterHrr;
        return true;
    }

    if (state_ == State::ExpectClientHelloAfterHrr && selected_group_ != hrr_group_) {
        return fail_with_alert(kAlertIllegalParameter, "Key share group mismatch after HRR", out_tx);
    }

    if (state_ == State::ExpectClientHello) {
        transcript_.select_hash(cipher_ == kCipherAes256GcmSha384);
    }

    // Attempt RFC 8446 §4.2.11 stateless PSK (psk_dhe_ke only) resumption before certificate auth.
    resumed_psk_ = false;
    std::uint16_t selected_psk_identity = 0;
    std::array<std::uint8_t, 48> zeros{}, empty_hash{}, early_sec{};
    compute_empty_hash(std::span(empty_hash).first(hash_len_));
    if (supports_psk_dhe_ke && !offered_psk_ids.empty() && psk_binders_wire_len < full_msg.size()) {
        const std::int64_t now_s = steady_now_s();
        const auto truncated_ch = full_msg.first(full_msg.size() - psk_binders_wire_len);
        for (std::size_t idx = 0; idx < offered_psk_ids.size(); ++idx) {
            TlsSealedTicketPayload tkt{};
            if (!open_stateless_session_ticket(offered_psk_ids[idx], tkt)) continue;
            const bool compatible =
                (now_s >= tkt.issued_s && now_s <= tkt.expires_s) &&
                (tkt.cipher == cipher_) &&
                (tkt.psk_len == hash_len_) &&
                (!cfg_.pq_only || tkt.pq_only) &&
                (tkt.alpn == negotiated_alpn_) &&
                (tkt.sni == client_sni_);
            if (!compatible) {
                sec::secure_zero(tkt.psk);
                continue;
            }
            // Ticket decrypted and matched policy -> RFC 8446 §4.2.11.2 MUST verify binder or abort with decrypt_error!
            if (offered_psk_binders[idx].size() != hash_len_) {
                sec::secure_zero(tkt.psk);
                return fail_with_alert(kAlertDecryptError, "PSK binder length mismatch", out_tx);
            }
            hkdf_extract(std::span(zeros).first(hash_len_), std::span(tkt.psk).first(hash_len_), std::span(early_sec).first(hash_len_));
            sec::secure_zero(tkt.psk);
            std::array<std::uint8_t, 48> binder_key{}, fin_key{}, partial_th{}, expected_binder{};
            hkdf_expand_label(std::span(early_sec).first(hash_len_), "res binder", std::span(empty_hash).first(hash_len_), std::span(binder_key).first(hash_len_));
            hkdf_expand_label(std::span(binder_key).first(hash_len_), "finished", {}, std::span(fin_key).first(hash_len_));
            transcript_.snapshot_with_extra(truncated_ch, std::span(partial_th).first(hash_len_), cipher_ == kCipherAes256GcmSha384);
            hmac_hash(std::span(fin_key).first(hash_len_), std::span(partial_th).first(hash_len_), std::span(expected_binder).first(hash_len_));
            sec::secure_zero(binder_key);
            sec::secure_zero(fin_key);
            if (!sec::ct_equal(std::span(expected_binder).first(hash_len_), offered_psk_binders[idx])) {
                sec::secure_zero(early_sec);
                return fail_with_alert(kAlertDecryptError, "PSK binder verification failed", out_tx);
            }
            resumed_psk_ = true;
            selected_psk_identity = static_cast<std::uint16_t>(idx);
            break;
        }
    }

    if (!resumed_psk_ && !supports_our_sig) {
        return fail_with_alert(kAlertHandshakeFailure, "Client does not support server certificate signature scheme", out_tx);
    }

    // Perform PQ / Hybrid / Classical Key Exchange (ALWAYS fresh ephemeral KEX even on PSK resumption!)
    // Fixed stack buffers eliminate all temporary heap allocations across ServerHello & flight assembly.
    std::array<std::uint8_t, 64> shared_secret_buf{};
    std::size_t shared_secret_len = 0;
    std::array<std::uint8_t, pqc::kMlKem768CtBytes + 32> server_key_share_buf{};
    std::size_t server_key_share_len = 0;
    if (selected_group_ == kGroupX25519MlKem768) {
        // IETF draft-ietf-tls-ecdhe-mlkem: client = ek(1184)||x25519(32), server = ct(1088)||x25519(32), ss = kem_ss(32)||x25519_ss(32)
        auto ek_span = std::span<const std::uint8_t, pqc::kMlKem768EkBytes>(peer_hybrid->data(), pqc::kMlKem768EkBytes);
        auto xpub_span = std::span<const std::uint8_t, 32>(peer_hybrid->data() + pqc::kMlKem768EkBytes, 32);
        auto kem_enc = pqc::ml_kem_768_encaps(ek_span);
        if (!kem_enc) return fail_with_alert(kAlertIllegalParameter, "Invalid ML-KEM-768 encapsulation key", out_tx);
        sec::SecretBytes<32> xpriv{};
        drbg::fill_random(xpriv.span());
        auto xpub = crypto::x25519_public_from_private(xpriv.cspan());
        auto xss = crypto::x25519_shared_secret(xpriv.cspan(), xpub_span);
        if (!xss) return fail_with_alert(kAlertIllegalParameter, "Invalid X25519 key share", out_tx);
        shared_secret_len = 64;
        std::memcpy(shared_secret_buf.data(), kem_enc->ss.data(), 32);
        std::memcpy(shared_secret_buf.data() + 32, xss->data(), 32);
        server_key_share_len = pqc::kMlKem768CtBytes + 32;
        std::memcpy(server_key_share_buf.data(), kem_enc->ct.data(), pqc::kMlKem768CtBytes);
        std::memcpy(server_key_share_buf.data() + pqc::kMlKem768CtBytes, xpub.data(), 32);
    } else if (selected_group_ == kGroupMlKem768) {
        auto kem_enc = pqc::ml_kem_768_encaps(*peer_mlkem);
        if (!kem_enc) return fail_with_alert(kAlertIllegalParameter, "Invalid ML-KEM-768 encapsulation key", out_tx);
        shared_secret_len = 32;
        std::memcpy(shared_secret_buf.data(), kem_enc->ss.data(), 32);
        server_key_share_len = pqc::kMlKem768CtBytes;
        std::memcpy(server_key_share_buf.data(), kem_enc->ct.data(), pqc::kMlKem768CtBytes);
    } else if (selected_group_ == kGroupX25519) {
        sec::SecretBytes<32> xpriv{};
        drbg::fill_random(xpriv.span());
        auto xpub = crypto::x25519_public_from_private(xpriv.cspan());
        auto xss = crypto::x25519_shared_secret(xpriv.cspan(), *peer_x25519);
        if (!xss) return fail_with_alert(kAlertIllegalParameter, "Invalid X25519 key share", out_tx);
        shared_secret_len = 32;
        std::memcpy(shared_secret_buf.data(), xss->data(), 32);
        server_key_share_len = 32;
        std::memcpy(server_key_share_buf.data(), xpub.data(), 32);
    } else {
        auto kp = crypto::p256_generate_keypair();
        auto ss = crypto::p256_ecdhe_shared_secret(kp.private_scalar, *peer_p256);
        if (!ss) return fail_with_alert(kAlertIllegalParameter, "Invalid P-256 key share", out_tx);
        shared_secret_len = 32;
        std::memcpy(shared_secret_buf.data(), ss->data(), 32);
        server_key_share_len = 65;
        std::memcpy(server_key_share_buf.data(), kp.uncompressed_public.data(), 65);
    }
    const auto shared_secret = std::span<const std::uint8_t>(shared_secret_buf.data(), shared_secret_len);

    transcript_.update(full_msg);

    // 1. ServerHello (plaintext record, assembled in a single stack buffer — zero heap allocs!)
    const std::size_t sh_exts_len = 6u + (8u + server_key_share_len) + (resumed_psk_ ? 6u : 0u);
    const std::size_t sh_body_len = 2u + 32u + 1u + legacy_session_id.size() + 2u + 1u + 2u + sh_exts_len;
    std::array<std::uint8_t, 4 + 2 + 32 + 1 + 32 + 2 + 1 + 2 + 6 + 8 + pqc::kMlKem768CtBytes + 32 + 6> sh_buf{};
    std::size_t sp = 0;
    sh_buf[sp++] = kHsServerHello;
    sh_buf[sp++] = static_cast<std::uint8_t>((sh_body_len >> 16) & 0xFFu);
    sh_buf[sp++] = static_cast<std::uint8_t>((sh_body_len >> 8) & 0xFFu);
    sh_buf[sp++] = static_cast<std::uint8_t>(sh_body_len & 0xFFu);
    write_u16_be(sh_buf.data() + sp, 0x0303u); sp += 2;
    drbg::fill_random(std::span<std::uint8_t>(sh_buf.data() + sp, 32));
    sh_buf[sp + 24] ^= 0x01u;
    sp += 32;
    sh_buf[sp++] = static_cast<std::uint8_t>(legacy_session_id.size());
    if (!legacy_session_id.empty()) {
        std::memcpy(sh_buf.data() + sp, legacy_session_id.data(), legacy_session_id.size());
        sp += legacy_session_id.size();
    }
    write_u16_be(sh_buf.data() + sp, cipher_); sp += 2;
    sh_buf[sp++] = 0x00u;
    write_u16_be(sh_buf.data() + sp, static_cast<std::uint16_t>(sh_exts_len)); sp += 2;
    // supported_versions = 0x0304
    write_u16_be(sh_buf.data() + sp, kExtSupportedVers); sp += 2;
    write_u16_be(sh_buf.data() + sp, 2u); sp += 2;
    sh_buf[sp++] = 0x03u; sh_buf[sp++] = 0x04u;
    // key_share
    write_u16_be(sh_buf.data() + sp, kExtKeyShare); sp += 2;
    write_u16_be(sh_buf.data() + sp, static_cast<std::uint16_t>(4u + server_key_share_len)); sp += 2;
    write_u16_be(sh_buf.data() + sp, selected_group_); sp += 2;
    write_u16_be(sh_buf.data() + sp, static_cast<std::uint16_t>(server_key_share_len)); sp += 2;
    std::memcpy(sh_buf.data() + sp, server_key_share_buf.data(), server_key_share_len);
    sp += server_key_share_len;
    if (resumed_psk_) {
        write_u16_be(sh_buf.data() + sp, kExtPreSharedKey); sp += 2;
        write_u16_be(sh_buf.data() + sp, 2u); sp += 2;
        write_u16_be(sh_buf.data() + sp, selected_psk_identity); sp += 2;
    }
    const auto sh_msg = std::span<const std::uint8_t>(sh_buf.data(), sp);
    transcript_.update(sh_msg);
    write_plaintext_record(kRecHandshake, sh_msg, out_tx);

    // Middlebox compatibility CCS
    const std::array<std::uint8_t, 1> ccs = {0x01u};
    write_plaintext_record(kRecChangeCipherSpec, ccs, out_tx);

    // 2. Derive Handshake Traffic Secrets (reuse cached RFC 8446 §7.1 Derived(Early(0,0)) for non-PSK!)
    std::array<std::uint8_t, 48> derived1{}, hs_secret{}, th_sh{};
    if (!resumed_psk_) {
        copy_derived_zero_early_secret(cipher_, derived1.data());
    } else {
        hkdf_expand_label(std::span(early_sec).first(hash_len_), "derived", std::span(empty_hash).first(hash_len_), std::span(derived1).first(hash_len_));
        sec::secure_zero(early_sec);
    }
    hkdf_extract(std::span(derived1).first(hash_len_), shared_secret, std::span(hs_secret).first(hash_len_));
    sec::secure_zero(shared_secret_buf);

    compute_transcript_hash(std::span(th_sh).first(hash_len_));
    HkdfPrkAny hs_prk(cipher_, std::span(hs_secret).first(hash_len_));
    hs_prk.expand_label("c hs traffic", std::span(th_sh).first(hash_len_), std::span(client_hs_secret_).first(hash_len_));
    hs_prk.expand_label("s hs traffic", std::span(th_sh).first(hash_len_), std::span(server_hs_secret_).first(hash_len_));
    // rx_hs_keys_ only ever decrypts the 36/52-byte ClientFinished record -> skip H^2..H^12 precomputation!
    rx_hs_keys_.init(cipher_, std::span(client_hs_secret_).first(hash_len_), /*light_ghash=*/true);
    std::array<std::uint8_t, 48> srv_fin_key{};
    init_record_keys(
        cipher_, std::span(server_hs_secret_).first(hash_len_),
        tx_hs_keys_.aead, tx_hs_keys_.iv, tx_hs_keys_.seq,
        tx_hs_keys_.traffic_secret, tx_hs_keys_.hash_len, tx_hs_keys_.active,
        /*light_ghash=*/resumed_psk_, srv_fin_key.data());

    // 3. EncryptedExtensions + [Certificate + CertificateVerify unless PSK-resumed] + ServerFinished
    // Zero-heap-alloc scatter-gather flight: references pre-encoded cert_msg directly without copying 5-6 KiB!
    std::array<std::uint8_t, 320> ee_buf{};
    std::size_t ee_len = 0;
    const std::size_t ee_exts_len = (saw_sni ? 4u : 0u) + (!negotiated_alpn_.empty() ? (7u + negotiated_alpn_.size()) : 0u);
    const std::size_t ee_body_len = 2u + ee_exts_len;
    ee_buf[ee_len++] = kHsEncryptedExtensions;
    ee_buf[ee_len++] = static_cast<std::uint8_t>((ee_body_len >> 16) & 0xFFu);
    ee_buf[ee_len++] = static_cast<std::uint8_t>((ee_body_len >> 8) & 0xFFu);
    ee_buf[ee_len++] = static_cast<std::uint8_t>(ee_body_len & 0xFFu);
    write_u16_be(ee_buf.data() + ee_len, static_cast<std::uint16_t>(ee_exts_len));
    ee_len += 2;
    if (saw_sni) {
        write_u16_be(ee_buf.data() + ee_len, kExtServerName); ee_len += 2;
        write_u16_be(ee_buf.data() + ee_len, 0u); ee_len += 2;
    }
    if (!negotiated_alpn_.empty()) {
        write_u16_be(ee_buf.data() + ee_len, kExtAlpn); ee_len += 2;
        write_u16_be(ee_buf.data() + ee_len, static_cast<std::uint16_t>(3u + negotiated_alpn_.size())); ee_len += 2;
        write_u16_be(ee_buf.data() + ee_len, static_cast<std::uint16_t>(1u + negotiated_alpn_.size())); ee_len += 2;
        ee_buf[ee_len++] = static_cast<std::uint8_t>(negotiated_alpn_.size());
        std::memcpy(ee_buf.data() + ee_len, negotiated_alpn_.data(), negotiated_alpn_.size());
        ee_len += negotiated_alpn_.size();
    }
    const std::span<const std::uint8_t> ee_span(ee_buf.data(), ee_len);
    transcript_.update(ee_span);

    std::vector<std::uint8_t> cert_msg_fallback;
    std::span<const std::uint8_t> cert_span{};
    std::array<std::uint8_t, 12u + pqc::kMlDsa65SigBytes + 4u + 48u> cv_sf_buf{};
    std::size_t cv_sf_len = 0;

    if (!resumed_psk_) {
        if (!cfg_.identity->tls13_cert_handshake_msg.empty()) [[likely]] {
            cert_span = cfg_.identity->tls13_cert_handshake_msg;
        } else {
            cert_msg_fallback = crypto::encode_tls13_certificate_message(cfg_.identity->cert_chain_der);
            cert_span = cert_msg_fallback;
        }
        transcript_.update(cert_span);

        std::array<std::uint8_t, 48> th_cert{};
        compute_transcript_hash(std::span(th_cert).first(hash_len_));
        std::array<std::uint8_t, 160> cv_in_buf{};
        const std::size_t cv_in_len = make_server_cv_input_into(std::span(th_cert).first(hash_len_), cv_in_buf);
        std::uint16_t used_sig_scheme = 0;
        const std::size_t sig_len = sign_tls_cert_verify_into(
            *cfg_.identity, std::span(cv_in_buf).first(cv_in_len),
            std::span<std::uint8_t, pqc::kMlDsa65SigBytes>(cv_sf_buf.data() + 8u, pqc::kMlDsa65SigBytes),
            used_sig_scheme);
        const std::size_t cv_body_len = 4u + sig_len;
        cv_sf_buf[0] = kHsCertificateVerify;
        cv_sf_buf[1] = static_cast<std::uint8_t>((cv_body_len >> 16) & 0xFFu);
        cv_sf_buf[2] = static_cast<std::uint8_t>((cv_body_len >> 8) & 0xFFu);
        cv_sf_buf[3] = static_cast<std::uint8_t>(cv_body_len & 0xFFu);
        write_u16_be(cv_sf_buf.data() + 4u, used_sig_scheme);
        write_u16_be(cv_sf_buf.data() + 6u, static_cast<std::uint16_t>(sig_len));
        cv_sf_len = 4u + cv_body_len;
        transcript_.update(std::span<const std::uint8_t>(cv_sf_buf.data(), cv_sf_len));
    }

    std::array<std::uint8_t, 48> th_cv{}, srv_verify{};
    compute_transcript_hash(std::span(th_cv).first(hash_len_));
    hmac_hash(std::span(srv_fin_key).first(hash_len_), std::span(th_cv).first(hash_len_), std::span(srv_verify).first(hash_len_));
    sec::secure_zero(srv_fin_key);
    const std::size_t sf_off = cv_sf_len;
    cv_sf_buf[cv_sf_len++] = kHsFinished;
    cv_sf_buf[cv_sf_len++] = 0;
    cv_sf_buf[cv_sf_len++] = 0;
    cv_sf_buf[cv_sf_len++] = static_cast<std::uint8_t>(hash_len_);
    std::memcpy(cv_sf_buf.data() + cv_sf_len, srv_verify.data(), hash_len_);
    cv_sf_len += hash_len_;
    transcript_.update(std::span<const std::uint8_t>(cv_sf_buf.data() + sf_off, 4u + hash_len_));

    std::array<std::span<const std::uint8_t>, 3> flight_parts{};
    std::size_t flight_n = 0;
    flight_parts[flight_n++] = ee_span;
    if (!cert_span.empty()) flight_parts[flight_n++] = cert_span;
    flight_parts[flight_n++] = std::span<const std::uint8_t>(cv_sf_buf.data(), cv_sf_len);
    seal_tls_records_iov(tx_hs_keys_, kRecHandshake, std::span(flight_parts).first(flight_n), out_tx, kMaxRecordPlaintext);

    // 4. Derive Application Traffic Secrets (retain master_secret_ until ClientFinished for NewSessionTicket)
    compute_transcript_hash(std::span(th_server_finished_).first(hash_len_));
    std::array<std::uint8_t, 48> derived2{}, c_app{}, s_app{};
    hs_prk.expand_label("derived", std::span(empty_hash).first(hash_len_), std::span(derived2).first(hash_len_));
    hkdf_extract(std::span(derived2).first(hash_len_), std::span(zeros).first(hash_len_), std::span(master_secret_).first(hash_len_));
    {
        HkdfPrkAny master_prk(cipher_, std::span(master_secret_).first(hash_len_));
        master_prk.expand_label("c ap traffic", std::span(th_server_finished_).first(hash_len_), std::span(c_app).first(hash_len_));
        master_prk.expand_label("s ap traffic", std::span(th_server_finished_).first(hash_len_), std::span(s_app).first(hash_len_));
    }
    rx_app_keys_.init(cipher_, std::span(c_app).first(hash_len_));
    tx_app_keys_.init(cipher_, std::span(s_app).first(hash_len_));
    sec::secure_zero(hs_secret);
    sec::secure_zero(c_app);
    sec::secure_zero(s_app);

    state_ = State::ExpectClientFinished;
    return true;
}

bool Tls13TcpServer::handle_client_finished(
    std::span<const std::uint8_t> full_msg,
    std::span<const std::uint8_t> body,
    std::vector<std::uint8_t>& out_tx) {
    if (body.size() != hash_len_) return fail_with_alert(kAlertDecodeError, "Invalid ClientFinished length", out_tx);
    std::array<std::uint8_t, 48> cli_fin_key{}, expected{};
    hkdf_expand_label(std::span(client_hs_secret_).first(hash_len_), "finished", {}, std::span(cli_fin_key).first(hash_len_));
    hmac_hash(std::span(cli_fin_key).first(hash_len_), std::span(th_server_finished_).first(hash_len_), std::span(expected).first(hash_len_));
    if (!sec::ct_equal(std::span(expected).first(hash_len_), body)) {
        return fail_with_alert(kAlertDecryptError, "ClientFinished MAC mismatch", out_tx);
    }

    // Derive RFC 8446 §4.6.1 / §7.1 stateless NewSessionTicket (psk_dhe_ke only; zero early_data).
    transcript_.update(full_msg);
    std::array<std::uint8_t, 48> th_cf{}, res_master{};
    compute_transcript_hash(std::span(th_cf).first(hash_len_));
    hkdf_expand_label(std::span(master_secret_).first(hash_len_), "res master", std::span(th_cf).first(hash_len_), std::span(res_master).first(hash_len_));

    std::array<std::uint8_t, 8> ticket_nonce{};
    std::array<std::uint8_t, 4> age_add_bytes{};
    drbg::fill_random(ticket_nonce);
    drbg::fill_random(age_add_bytes);
    const std::uint32_t age_add = read_u32_be(age_add_bytes.data());

    std::array<std::uint8_t, 48> psk{};
    hkdf_expand_label(std::span(res_master).first(hash_len_), "resumption", ticket_nonce, std::span(psk).first(hash_len_));
    const std::int64_t issued_s = steady_now_s();
    const std::int64_t expires_s = issued_s + static_cast<std::int64_t>(kDefaultTicketLifetimeS);

    std::array<std::uint8_t, 4u + 19u + kMaxSealedSessionTicketBytes + 2u> nst_msg;
    const std::size_t sealed_len = seal_stateless_session_ticket_into(
        cipher_, cfg_.pq_only, std::span(psk).first(hash_len_),
        issued_s, expires_s, age_add, negotiated_alpn_, client_sni_,
        std::span<std::uint8_t>(nst_msg.data() + 4u + 19u, kMaxSealedSessionTicketBytes));
    sec::secure_zero(psk);
    sec::secure_zero(res_master);
    sec::secure_zero(master_secret_);

    const std::size_t body_len = 19u + sealed_len + 2u;
    std::uint8_t* p = nst_msg.data();
    *p++ = kHsNewSessionTicket;
    *p++ = static_cast<std::uint8_t>((body_len >> 16) & 0xFFu);
    *p++ = static_cast<std::uint8_t>((body_len >> 8) & 0xFFu);
    *p++ = static_cast<std::uint8_t>(body_len & 0xFFu);
    write_u32_be(p, kDefaultTicketLifetimeS); p += 4;
    write_u32_be(p, age_add); p += 4;
    *p++ = static_cast<std::uint8_t>(ticket_nonce.size());
    std::memcpy(p, ticket_nonce.data(), ticket_nonce.size()); p += ticket_nonce.size();
    write_u16_be(p, static_cast<std::uint16_t>(sealed_len)); p += 2;
    p += sealed_len; // sealed ticket already written in-place
    write_u16_be(p, 0u); // Zero extensions (strictly NO early_data!)
    write_encrypted_record(tx_app_keys_, kRecHandshake, std::span<const std::uint8_t>(nst_msg.data(), 4u + body_len), out_tx);

    rx_hs_keys_.wipe();
    tx_hs_keys_.wipe();
    transcript_.wipe();
    state_ = State::Complete;
    return true;
}

// =============================================================================
// Tls13TcpClient (Full-Chain PQ-TLS 1.3 TCP Client for PostgreSQL 18 & HTTPS)
// =============================================================================
void Tls13TcpClient::RecordKeys::init(std::uint16_t cipher, std::span<const std::uint8_t> secret, bool light_ghash) noexcept {
    init_record_keys(cipher, secret, aead, iv, seq, traffic_secret, hash_len, active, light_ghash);
}
void Tls13TcpClient::RecordKeys::rotate(std::uint16_t cipher) noexcept {
    rotate_record_keys(cipher, aead, iv, seq, traffic_secret, hash_len, active);
}
void Tls13TcpClient::RecordKeys::wipe() noexcept {
    sec::secure_zero(&aead, sizeof(aead));
    sec::secure_zero(iv);
    sec::secure_zero(traffic_secret);
    seq = 0;
    active = false;
}

Tls13TcpClient::Tls13TcpClient(TlsTcpClientConfig cfg) : cfg_(std::move(cfg)) {
    drbg::fill_random(legacy_session_id_);
    drbg::fill_random(x25519_priv_.span());
    x25519_pub_ = crypto::x25519_public_from_private(x25519_priv_.cspan());
    mlkem_kp_ = pqc::ml_kem_768_keygen();
    // Lazy P-256 keygen: only generated on demand if a peer sends HelloRetryRequest(secp256r1).
}

Tls13TcpClient::~Tls13TcpClient() noexcept {
    sec::secure_zero(handshake_secret_);
    sec::secure_zero(client_hs_secret_);
    sec::secure_zero(server_hs_secret_);
    sec::secure_zero(resumption_master_secret_);
    sec::secure_zero(p256_kp_.private_scalar);
    if (cfg_.resumption_ticket) sec::secure_zero(cfg_.resumption_ticket->psk);
    if (received_ticket_) sec::secure_zero(received_ticket_->psk);
    transcript_.wipe();
    rx_hs_keys_.wipe();
    tx_hs_keys_.wipe();
    rx_app_keys_.wipe();
    tx_app_keys_.wipe();
}

bool Tls13TcpClient::fail(std::string_view reason) noexcept {
    failed_ = true;
    complete_ = false;
    error_ = std::string(reason);
    return false;
}

void Tls13TcpClient::compute_transcript_hash(std::span<std::uint8_t> out) const noexcept {
    transcript_.snapshot(out, cipher_ == kCipherAes256GcmSha384);
}

void Tls13TcpClient::compute_empty_hash(std::span<std::uint8_t> out) const noexcept {
    if (cipher_ == kCipherAes256GcmSha384) {
        auto d = crypto::Sha384::hash(std::span<const std::uint8_t>{});
        std::memcpy(out.data(), d.data(), 48);
    } else {
        auto d = crypto::Sha256::hash(std::span<const std::uint8_t>{});
        std::memcpy(out.data(), d.data(), 32);
    }
}

void Tls13TcpClient::hkdf_extract(std::span<const std::uint8_t> salt, std::span<const std::uint8_t> ikm, std::span<std::uint8_t> out) const noexcept {
    if (cipher_ == kCipherAes256GcmSha384) {
        auto prk = crypto::hkdf_extract_sha384(salt, ikm);
        std::memcpy(out.data(), prk.data(), 48);
    } else {
        auto prk = crypto::hkdf_extract_sha256(salt, ikm);
        std::memcpy(out.data(), prk.data(), 32);
    }
}

void Tls13TcpClient::hkdf_expand_label(std::span<const std::uint8_t> secret, std::string_view label, std::span<const std::uint8_t> ctx, std::span<std::uint8_t> out) const noexcept {
    if (cipher_ == kCipherAes256GcmSha384) {
        crypto::hkdf_expand_label_sha384(std::span<const std::uint8_t, 48>(secret.data(), 48), label, ctx, out);
    } else {
        crypto::hkdf_expand_label_sha256(std::span<const std::uint8_t, 32>(secret.data(), 32), label, ctx, out);
    }
}

void Tls13TcpClient::hmac_hash(std::span<const std::uint8_t> key, std::span<const std::uint8_t> msg, std::span<std::uint8_t> out) const noexcept {
    if (cipher_ == kCipherAes256GcmSha384) {
        auto m = crypto::hmac_sha384(key, msg);
        std::memcpy(out.data(), m.data(), 48);
    } else {
        auto m = crypto::hmac_sha256(key, msg);
        std::memcpy(out.data(), m.data(), 32);
    }
}

void Tls13TcpClient::write_plaintext_record(std::uint8_t content_type, std::span<const std::uint8_t> payload, std::vector<std::uint8_t>& out_tx) {
    out_tx.push_back(content_type);
    out_tx.push_back(0x03u);
    out_tx.push_back((content_type == kRecHandshake && !saw_server_hello_) ? 0x01u : 0x03u);
    push_u16(out_tx, static_cast<std::uint16_t>(payload.size()));
    out_tx.insert(out_tx.end(), payload.begin(), payload.end());
}

void Tls13TcpClient::write_encrypted_record(RecordKeys& keys, std::uint8_t inner_type, std::span<const std::uint8_t> payload, std::vector<std::uint8_t>& out_tx) {
    const std::array<std::span<const std::uint8_t>, 1> one{payload};
    seal_tls_records_iov(keys, inner_type, one, out_tx, kMaxRecordPlaintext);
}

std::vector<std::uint8_t> Tls13TcpClient::build_client_hello(std::uint16_t hrr_group) {
    std::vector<std::uint8_t> body;
    push_u16(body, 0x0303u);
    std::array<std::uint8_t, 32> rnd{};
    drbg::fill_random(rnd);
    body.insert(body.end(), rnd.begin(), rnd.end());
    body.push_back(static_cast<std::uint8_t>(legacy_session_id_.size()));
    body.insert(body.end(), legacy_session_id_.begin(), legacy_session_id_.end());

    if (cfg_.pq_only) {
        push_u16(body, 2);
        push_u16(body, kCipherAes256GcmSha384);
    } else {
        push_u16(body, 4);
        push_u16(body, kCipherAes256GcmSha384);
        push_u16(body, kCipherAes128GcmSha256);
    }
    body.push_back(1);
    body.push_back(0);

    std::vector<std::uint8_t> exts;
    // SNI (skip RFC 6066 SNI for raw IP literals)
    if (!cfg_.sni.empty() && cfg_.sni.find(':') == std::string::npos) {
        bool is_ip4 = true;
        for (char c : cfg_.sni) if (!((c >= '0' && c <= '9') || c == '.')) { is_ip4 = false; break; }
        if (!is_ip4) {
            std::vector<std::uint8_t> sv;
            push_u16(sv, static_cast<std::uint16_t>(3 + cfg_.sni.size()));
            sv.push_back(0x00u);
            push_u16(sv, static_cast<std::uint16_t>(cfg_.sni.size()));
            sv.insert(sv.end(), cfg_.sni.begin(), cfg_.sni.end());
            push_ext(exts, kExtServerName, sv);
        }
    }
    {
        const std::array<std::uint8_t, 3> sv{2, 0x03, 0x04};
        push_ext(exts, kExtSupportedVers, sv);
    }
    {
        std::vector<std::uint8_t> sg;
        if (cfg_.pq_only) {
            push_u16(sg, 4);
            push_u16(sg, kGroupX25519MlKem768);
            push_u16(sg, kGroupMlKem768);
        } else {
            push_u16(sg, 8);
            push_u16(sg, kGroupX25519MlKem768);
            push_u16(sg, kGroupMlKem768);
            push_u16(sg, kGroupX25519);
            push_u16(sg, kGroupSecp256r1);
        }
        push_ext(exts, kExtSupportedGroups, sg);
    }
    {
        static constexpr std::array<std::uint16_t, 9> kSigs = {
            kSigMlDsa65, kSigEd25519, kSigEcdsaP256Sha256,
            kSigRsaPssSha256, kSigRsaPssSha384, kSigRsaPssSha512,
            kSigRsaPkcs1Sha256, kSigRsaPkcs1Sha384, kSigRsaPkcs1Sha512
        };
        std::vector<std::uint8_t> sa;
        push_u16(sa, static_cast<std::uint16_t>(kSigs.size() * 2));
        for (std::uint16_t s : kSigs) push_u16(sa, s);
        push_ext(exts, kExtSigAlgs, sa);
    }
    if (!cfg_.alpns.empty()) {
        std::vector<std::uint8_t> list;
        for (const auto& a : cfg_.alpns) {
            list.push_back(static_cast<std::uint8_t>(a.size()));
            list.insert(list.end(), a.begin(), a.end());
        }
        std::vector<std::uint8_t> av;
        push_u16(av, static_cast<std::uint16_t>(list.size()));
        av.insert(av.end(), list.begin(), list.end());
        push_ext(exts, kExtAlpn, av);
    }
    {
        std::vector<std::uint8_t> shares;
        auto push_share = [&](std::uint16_t grp) {
            if (grp == kGroupX25519MlKem768) {
                push_u16(shares, kGroupX25519MlKem768);
                push_u16(shares, static_cast<std::uint16_t>(pqc::kMlKem768EkBytes + 32));
                shares.insert(shares.end(), mlkem_kp_.ek.begin(), mlkem_kp_.ek.end());
                shares.insert(shares.end(), x25519_pub_.begin(), x25519_pub_.end());
            } else if (grp == kGroupMlKem768) {
                push_u16(shares, kGroupMlKem768);
                push_u16(shares, static_cast<std::uint16_t>(pqc::kMlKem768EkBytes));
                shares.insert(shares.end(), mlkem_kp_.ek.begin(), mlkem_kp_.ek.end());
            } else if (grp == kGroupX25519) {
                push_u16(shares, kGroupX25519);
                push_u16(shares, 32);
                shares.insert(shares.end(), x25519_pub_.begin(), x25519_pub_.end());
            } else if (grp == kGroupSecp256r1) {
                if (!has_p256_kp_) {
                    p256_kp_ = crypto::p256_generate_keypair();
                    has_p256_kp_ = true;
                }
                push_u16(shares, kGroupSecp256r1);
                push_u16(shares, 65);
                shares.insert(shares.end(), p256_kp_.uncompressed_public.begin(), p256_kp_.uncompressed_public.end());
            }
        };
        if (hrr_group != 0) {
            push_share(hrr_group);
        } else {
            push_share(kGroupX25519MlKem768);
            if (!cfg_.pq_only) push_share(kGroupX25519);
        }
        std::vector<std::uint8_t> ks;
        push_u16(ks, static_cast<std::uint16_t>(shares.size()));
        ks.insert(ks.end(), shares.begin(), shares.end());
        push_ext(exts, kExtKeyShare, ks);
    }

    // RFC 8446 §4.2.11 PSK resumption (psk_dhe_ke only; pre_shared_key MUST be last extension!)
    offered_psk_ = false;
    bool emit_psk = false;
    std::size_t psk_binder_len = 0;
    if (cfg_.resumption_ticket) {
        const auto& tkt = *cfg_.resumption_ticket;
        const std::size_t expected_hlen = cipher_hlen(tkt.cipher);
        const std::int64_t elapsed_ms = std::max<std::int64_t>(0, steady_now_ms() - tkt.received_mono_ms);
        const bool cipher_ok = (tkt.cipher == kCipherAes256GcmSha384) ||
                               (tkt.cipher == kCipherAes128GcmSha256 && !cfg_.pq_only);
        if (!tkt.ticket.empty() && tkt.ticket.size() <= 4096 && cipher_ok &&
            tkt.psk_len == expected_hlen && tkt.lifetime_s > 0 &&
            elapsed_ms < static_cast<std::int64_t>(tkt.lifetime_s) * 1000) {
            const std::array<std::uint8_t, 2> ke_modes{1u, kPskModeDheKe};
            push_ext(exts, kExtPskKeyExchangeModes, ke_modes);

            std::vector<std::uint8_t> psk_ext;
            const std::size_t id_entry_len = 2u + tkt.ticket.size() + 4u;
            const std::size_t binders_list_len = 1u + tkt.psk_len;
            psk_ext.reserve(2u + id_entry_len + 2u + binders_list_len);
            push_u16(psk_ext, static_cast<std::uint16_t>(id_entry_len));
            push_u16(psk_ext, static_cast<std::uint16_t>(tkt.ticket.size()));
            psk_ext.insert(psk_ext.end(), tkt.ticket.begin(), tkt.ticket.end());
            const std::uint32_t obf_age = static_cast<std::uint32_t>(elapsed_ms) + tkt.age_add;
            push_u32(psk_ext, obf_age);
            push_u16(psk_ext, static_cast<std::uint16_t>(binders_list_len));
            psk_ext.push_back(static_cast<std::uint8_t>(tkt.psk_len));
            psk_ext.insert(psk_ext.end(), tkt.psk_len, 0u); // Placeholder binder patched below
            push_ext(exts, kExtPreSharedKey, psk_ext);

            emit_psk = true;
            psk_binder_len = tkt.psk_len;
        }
    }

    push_u16(body, static_cast<std::uint16_t>(exts.size()));
    body.insert(body.end(), exts.begin(), exts.end());
    auto full_ch = wrap_hs_msg(kHsClientHello, body);

    if (emit_psk) {
        const auto& tkt = *cfg_.resumption_ticket;
        const bool tkt_is_384 = (tkt.cipher == kCipherAes256GcmSha384);
        const std::size_t hlen = psk_binder_len;
        const std::size_t binders_wire_len = 2u + 1u + hlen;
        const auto truncated_ch = std::span<const std::uint8_t>(full_ch).first(full_ch.size() - binders_wire_len);

        std::array<std::uint8_t, 48> zeros{}, empty_h{}, early_s{}, binder_key{}, fin_key{}, partial_th{}, binder{};
        transcript_.snapshot_with_extra(truncated_ch, std::span(partial_th).first(hlen), tkt_is_384);
        if (tkt_is_384) {
            const auto eh = crypto::Sha384::hash(std::span<const std::uint8_t>{});
            std::memcpy(empty_h.data(), eh.data(), 48);
            const auto es = crypto::hkdf_extract_sha384(std::span(zeros).first(48), std::span(tkt.psk).first(48));
            std::memcpy(early_s.data(), es.data(), 48);
            crypto::hkdf_expand_label_sha384(std::span<const std::uint8_t, 48>(early_s.data(), 48), "res binder", std::span(empty_h).first(48), std::span(binder_key).first(48));
            crypto::hkdf_expand_label_sha384(std::span<const std::uint8_t, 48>(binder_key.data(), 48), "finished", {}, std::span(fin_key).first(48));
            const auto b = crypto::hmac_sha384(std::span(fin_key).first(48), std::span(partial_th).first(48));
            std::memcpy(binder.data(), b.data(), 48);
        } else {
            const auto eh = crypto::Sha256::hash(std::span<const std::uint8_t>{});
            std::memcpy(empty_h.data(), eh.data(), 32);
            const auto es = crypto::hkdf_extract_sha256(std::span(zeros).first(32), std::span(tkt.psk).first(32));
            std::memcpy(early_s.data(), es.data(), 32);
            crypto::hkdf_expand_label_sha256(std::span<const std::uint8_t, 32>(early_s.data(), 32), "res binder", std::span(empty_h).first(32), std::span(binder_key).first(32));
            crypto::hkdf_expand_label_sha256(std::span<const std::uint8_t, 32>(binder_key.data(), 32), "finished", {}, std::span(fin_key).first(32));
            const auto b = crypto::hmac_sha256(std::span(fin_key).first(32), std::span(partial_th).first(32));
            std::memcpy(binder.data(), b.data(), 32);
        }
        std::memcpy(full_ch.data() + full_ch.size() - hlen, binder.data(), hlen);
        sec::secure_zero(early_s);
        sec::secure_zero(binder_key);
        sec::secure_zero(fin_key);
        offered_psk_ = true;
    }
    return full_ch;
}

void Tls13TcpClient::start(std::vector<std::uint8_t>& out_wire_tx) {
    transcript_.reset();
    auto ch = build_client_hello(0);
    transcript_.update(ch);
    write_plaintext_record(kRecHandshake, ch, out_wire_tx);
}

void Tls13TcpClient::encrypt_app_data(std::span<const std::uint8_t> plain, std::vector<std::uint8_t>& out_wire_tx) {
    if (!complete_ || !tx_app_keys_.active || plain.empty()) return;
    write_encrypted_record(tx_app_keys_, kRecApplicationData, plain, out_wire_tx);
}

void Tls13TcpClient::encrypt_app_data_iov(
    std::span<const std::span<const std::uint8_t>> parts,
    std::vector<std::uint8_t>& out_wire_tx) {
    if (!complete_ || !tx_app_keys_.active || parts.empty()) return;
    bool has_bytes = false;
    for (const auto& sp : parts) {
        if (!sp.empty()) { has_bytes = true; break; }
    }
    if (!has_bytes) return;
    seal_tls_records_iov(tx_app_keys_, kRecApplicationData, parts, out_wire_tx, kMaxRecordPlaintext);
}

void Tls13TcpClient::append_close_notify(std::vector<std::uint8_t>& out_wire_tx) {
    if (!tx_app_keys_.active) return;
    const std::array<std::uint8_t, 2> cn = {1u, kAlertCloseNotify};
    write_encrypted_record(tx_app_keys_, kRecAlert, cn, out_wire_tx);
}

bool Tls13TcpClient::feed_encrypted(
    std::span<const std::uint8_t> wire_rx,
    std::vector<std::uint8_t>& out_app_plain,
    std::vector<std::uint8_t>& out_wire_tx) {
    std::size_t unused = 0;
    return feed_encrypted_into(wire_rx, nullptr, unused, 0, out_app_plain, out_wire_tx);
}

bool Tls13TcpClient::feed_encrypted_into(
    std::span<const std::uint8_t> wire_rx,
    std::uint8_t* dst,
    std::size_t& dst_end,
    std::size_t dst_cap,
    std::vector<std::uint8_t>& overflow_plain,
    std::vector<std::uint8_t>& out_wire_tx) {
    if (failed_) return false;
    if (peer_closed_) return true;
    if (dst_end > dst_cap || (!dst && dst_cap != 0)) {
        return fail("Invalid TLS output buffer");
    }
    RecordInput input(wire_rx, wire_rx_buf_);
    std::span<const std::uint8_t> record;
    alignas(16) std::array<std::uint8_t, kMaxRecordPlaintext + 1> plain;
    while (true) {
        const auto status = input.next(record);
        if (status == RecordInput::Result::Partial) return true;
        if (status == RecordInput::Result::Oversize) return fail("Peer sent oversized TLS record");
        const bool fragmented = hs_rx_buf_.size() != hs_rx_head_;
        if (record[0] != kRecApplicationData) [[unlikely]] {
            const auto body = record.subspan(5);
            if (record[0] == kRecHandshake && !saw_server_hello_) {
                if (!process_handshake_bytes(body, false, out_wire_tx)) return false;
                continue;
            }
            if (record[0] == kRecChangeCipherSpec && !fragmented && !complete_ &&
                body.size() == 1 && body[0] == 1) continue;
            return fail("Unexpected plaintext TLS record");
        }
        auto& keys = complete_ ? rx_app_keys_ : rx_hs_keys_;
        if (!keys.active || record.size() < 22) return fail("Invalid encrypted TLS record");
        const std::size_t pt_len = record.size() - 5 - 16;
        const bool direct = complete_ && overflow_plain.empty() && pt_len <= dst_cap - dst_end;
        std::uint8_t* target = direct ? (dst + dst_end) : plain.data();
        const auto opened = open_tls_record(keys, record, target, fragmented);
        if (opened.error) return fail("Invalid TLS inner plaintext");
        if (opened.type == kRecApplicationData && complete_) [[likely]] {
            if (direct) {
                dst_end += opened.size;
            } else {
                overflow_plain.insert(overflow_plain.end(), target, target + opened.size);
            }
            continue;
        }
        const bool handshake = opened.type == kRecHandshake;
        const bool close = opened.type == kRecAlert && opened.size == 2 && target[1] == kAlertCloseNotify;
        const bool ok = handshake && process_handshake_bytes(std::span<const std::uint8_t>(target, opened.size), true, out_wire_tx);
        sec::secure_zero(target, pt_len);
        if (handshake) {
            if (!ok) return false;
        } else if (close) {
            peer_closed_ = true;
            return true;
        } else {
            return fail("Unexpected encrypted TLS message");
        }
    }
}

bool Tls13TcpClient::handle_server_hello(
    std::span<const std::uint8_t> full_msg,
    std::span<const std::uint8_t> body,
    std::vector<std::uint8_t>& out_tx) {
    if (body.size() < 2 + 32 + 1) return fail("Truncated ServerHello");
    const bool is_hrr = (std::memcmp(body.data() + 2, kHrrRandom.data(), 32) == 0);
    std::size_t pos = 34;
    const std::uint8_t slen = body[pos++];
    if (pos + slen + 3 + 2 > body.size()) return fail("Malformed ServerHello");
    pos += slen;
    const std::uint16_t cs = read_u16_be(body.data() + pos); pos += 2;
    pos += 1; // compression
    if (cs == kCipherAes256GcmSha384) cipher_ = kCipherAes256GcmSha384;
    else if (cs == kCipherAes128GcmSha256 && !cfg_.pq_only) cipher_ = kCipherAes128GcmSha256;
    else return fail("Server selected disallowed cipher suite");
    hash_len_ = cipher_hlen(cipher_);

    const std::uint16_t exts_len = read_u16_be(body.data() + pos); pos += 2;
    if (pos + exts_len != body.size()) return fail("Invalid ServerHello extensions");
    const auto exts = body.subspan(pos, exts_len);

    bool tls13_ok = false;
    bool saw_psk_ext = false;
    std::uint16_t selected_psk_id = 0;
    std::uint16_t ks_grp = 0;
    std::span<const std::uint8_t> ks_data;
    std::size_t ep = 0;
    while (ep + 4 <= exts.size()) {
        const std::uint16_t et = read_u16_be(exts.data() + ep);
        const std::uint16_t el = read_u16_be(exts.data() + ep + 2);
        ep += 4;
        if (ep + el > exts.size()) return fail("Truncated ServerHello extension");
        const auto ed = exts.subspan(ep, el);
        ep += el;
        if (et == kExtSupportedVers && el == 2 && read_u16_be(ed.data()) == 0x0304u) tls13_ok = true;
        else if (et == kExtPreSharedKey && !is_hrr && el == 2) {
            saw_psk_ext = true;
            selected_psk_id = read_u16_be(ed.data());
        } else if (et == kExtKeyShare) {
            if (is_hrr && el == 2) {
                ks_grp = read_u16_be(ed.data());
            } else if (!is_hrr && el >= 4) {
                ks_grp = read_u16_be(ed.data());
                const std::uint16_t kl = read_u16_be(ed.data() + 2);
                if (4u + kl == el) ks_data = ed.subspan(4, kl);
            }
        }
    }
    if (!tls13_ok) return fail("Server did not negotiate TLS 1.3");
    if (cfg_.pq_only && !is_pq_group(ks_grp)) {
        return fail("Server attempted classical KEX downgrade under PQ-only mode");
    }

    if (is_hrr) {
        if (did_hrr_) return fail("Server sent duplicate HelloRetryRequest");
        did_hrr_ = true;
        transcript_.replace_with_current_message_hash(cipher_ == kCipherAes256GcmSha384);
        transcript_.update(full_msg);
        auto ch2 = build_client_hello(ks_grp);
        transcript_.update(ch2);
        write_plaintext_record(kRecHandshake, ch2, out_tx);
        return true;
    }

    resumed_psk_ = false;
    if (saw_psk_ext) {
        if (!offered_psk_ || selected_psk_id != 0 || !cfg_.resumption_ticket ||
            cfg_.resumption_ticket->cipher != cipher_ || cfg_.resumption_ticket->psk_len != hash_len_) {
            return fail("Server selected unoffered or mismatched PSK identity");
        }
        resumed_psk_ = true;
    }

    selected_group_ = ks_grp;
    std::vector<std::uint8_t> shared_secret;
    if (ks_grp == kGroupX25519MlKem768 && ks_data.size() == pqc::kMlKem768CtBytes + 32) {
        auto ct_span = std::span<const std::uint8_t, pqc::kMlKem768CtBytes>(ks_data.data(), pqc::kMlKem768CtBytes);
        auto xpub_span = std::span<const std::uint8_t, 32>(ks_data.data() + pqc::kMlKem768CtBytes, 32);
        auto kem_ss = pqc::ml_kem_768_decaps(mlkem_kp_.dk.cspan(), ct_span);
        auto xss = crypto::x25519_shared_secret(x25519_priv_.cspan(), xpub_span);
        if (!kem_ss || !xss) return fail("X25519MLKEM768 decapsulation failed");
        shared_secret.resize(64);
        std::memcpy(shared_secret.data(), kem_ss->data(), 32);
        std::memcpy(shared_secret.data() + 32, xss->data(), 32);
    } else if (ks_grp == kGroupMlKem768 && ks_data.size() == pqc::kMlKem768CtBytes) {
        auto kem_ss = pqc::ml_kem_768_decaps(
            mlkem_kp_.dk.cspan(),
            std::span<const std::uint8_t, pqc::kMlKem768CtBytes>(ks_data.data(), pqc::kMlKem768CtBytes));
        if (!kem_ss) return fail("ML-KEM-768 decapsulation failed");
        shared_secret.assign(kem_ss->data(), kem_ss->data() + 32);
    } else if (ks_grp == kGroupX25519 && ks_data.size() == 32 && !cfg_.pq_only) {
        auto xss = crypto::x25519_shared_secret(x25519_priv_.cspan(), std::span<const std::uint8_t, 32>(ks_data.data(), 32));
        if (!xss) return fail("X25519 shared secret failed");
        shared_secret.assign(xss->begin(), xss->end());
    } else if (ks_grp == kGroupSecp256r1 && ks_data.size() == 65 && !cfg_.pq_only) {
        auto ss = crypto::p256_ecdhe_shared_secret(p256_kp_.private_scalar, std::span<const std::uint8_t, 65>(ks_data.data(), 65));
        if (!ss) return fail("P-256 ECDHE shared secret failed");
        shared_secret.assign(ss->begin(), ss->end());
    } else {
        return fail("Server sent unsupported or malformed key_share");
    }

    transcript_.select_hash(cipher_ == kCipherAes256GcmSha384);
    transcript_.update(full_msg);
    std::array<std::uint8_t, 48> zeros{}, empty_h{}, early_s{}, derived1{}, th_sh{};
    compute_empty_hash(std::span(empty_h).first(hash_len_));
    if (resumed_psk_) {
        hkdf_extract(std::span(zeros).first(hash_len_),
                     std::span(cfg_.resumption_ticket->psk).first(hash_len_),
                     std::span(early_s).first(hash_len_));
        hkdf_expand_label(std::span(early_s).first(hash_len_), "derived", std::span(empty_h).first(hash_len_), std::span(derived1).first(hash_len_));
        sec::secure_zero(early_s);
    } else {
        copy_derived_zero_early_secret(cipher_, derived1.data());
    }
    hkdf_extract(std::span(derived1).first(hash_len_), shared_secret, std::span(handshake_secret_).first(hash_len_));
    sec::secure_zero(shared_secret);

    compute_transcript_hash(std::span(th_sh).first(hash_len_));
    {
        HkdfPrkAny hs_prk(cipher_, std::span(handshake_secret_).first(hash_len_));
        hs_prk.expand_label("c hs traffic", std::span(th_sh).first(hash_len_), std::span(client_hs_secret_).first(hash_len_));
        hs_prk.expand_label("s hs traffic", std::span(th_sh).first(hash_len_), std::span(server_hs_secret_).first(hash_len_));
    }
    // Client tx_hs_keys_ only encrypts the single 36/52-byte ClientFinished record -> skip H^2..H^12 precompute!
    tx_hs_keys_.init(cipher_, std::span(client_hs_secret_).first(hash_len_), /*light_ghash=*/true);
    rx_hs_keys_.init(cipher_, std::span(server_hs_secret_).first(hash_len_), /*light_ghash=*/resumed_psk_);
    saw_server_hello_ = true;
    return true;
}

bool Tls13TcpClient::process_handshake_bytes(std::span<const std::uint8_t> data, bool encrypted, std::vector<std::uint8_t>& out_tx) {
    if (data.empty()) return fail("Empty TLS handshake record");
    const std::size_t avail = hs_rx_buf_.size() - hs_rx_head_;
    if (avail == 0) {
        hs_rx_buf_.clear();
        hs_rx_head_ = 0;
    } else if (hs_rx_head_ >= 4096) {
        std::memmove(hs_rx_buf_.data(), hs_rx_buf_.data() + hs_rx_head_, avail);
        hs_rx_buf_.resize(avail);
        hs_rx_head_ = 0;
    }
    hs_rx_buf_.insert(hs_rx_buf_.end(), data.begin(), data.end());
    while (hs_rx_buf_.size() - hs_rx_head_ >= 4) {
        const std::uint8_t* hp = hs_rx_buf_.data() + hs_rx_head_;
        const std::uint8_t mtype = hp[0];
        const std::size_t mlen = (std::size_t{hp[1]} << 16) | (std::size_t{hp[2]} << 8) | hp[3];
        if (mlen > 256 * 1024) return fail("Peer handshake message too large");
        if (hs_rx_buf_.size() - hs_rx_head_ < 4 + mlen) break;

        const std::span<const std::uint8_t> full(hp, 4 + mlen);
        const std::span<const std::uint8_t> body = full.subspan(4);
        hs_rx_head_ += 4 + mlen;
        if (hs_rx_head_ != hs_rx_buf_.size() &&
            (mtype == kHsServerHello || mtype == kHsFinished || mtype == kHsKeyUpdate)) {
            return fail("TLS key transition inside a record");
        }

        if (!saw_server_hello_) {
            if (encrypted || mtype != kHsServerHello) return fail("Expected ServerHello");
            if (!handle_server_hello(full, body, out_tx)) return false;
            continue;
        }

        if (complete_) {
            if (mtype == kHsNewSessionTicket) {
                if (body.size() >= 13) {
                    const std::uint32_t lifetime = read_u32_be(body.data());
                    const std::uint32_t age_add = read_u32_be(body.data() + 4);
                    const std::uint8_t nlen = body[8];
                    std::size_t np = 9u + nlen;
                    if (np + 2u <= body.size()) {
                        const auto nonce = body.subspan(9, nlen);
                        const std::uint16_t tlen = read_u16_be(body.data() + np);
                        np += 2u;
                        if (tlen > 0 && tlen <= 4096 && np + tlen + 2u <= body.size() &&
                            lifetime > 0 && lifetime <= 604800u) {
                            Tls13SessionTicket tkt{};
                            tkt.ticket.assign(body.data() + np, body.data() + np + tlen);
                            tkt.psk_len = hash_len_;
                            hkdf_expand_label(std::span(resumption_master_secret_).first(hash_len_),
                                              "resumption", nonce, std::span(tkt.psk).first(hash_len_));
                            tkt.cipher = cipher_;
                            tkt.lifetime_s = lifetime;
                            tkt.age_add = age_add;
                            tkt.received_mono_ms = steady_now_ms();
                            tkt.alpn = negotiated_alpn_;
                            tkt.sni = cfg_.sni;
                            if (received_ticket_) sec::secure_zero(received_ticket_->psk);
                            received_ticket_ = std::move(tkt);
                        }
                    }
                }
                continue;
            }
            if (mtype == kHsKeyUpdate && encrypted) {
                if (body.size() != 1 || body[0] > 1) return fail("Invalid TLS KeyUpdate");
                rx_app_keys_.rotate(cipher_);
                if (body[0] == 1) append_key_update(tx_app_keys_, out_tx);
                continue;
            }
            return fail("Unexpected TLS post-handshake message");
        }

        if (!encrypted) return fail("Received plaintext handshake after ServerHello");

        if (mtype == kHsEncryptedExtensions) {
            if (body.size() >= 2) {
                const std::uint16_t elen = read_u16_be(body.data());
                std::size_t ep = 2;
                while (ep + 4 <= 2u + elen && ep + 4 <= body.size()) {
                    const std::uint16_t et = read_u16_be(body.data() + ep);
                    const std::uint16_t l = read_u16_be(body.data() + ep + 2);
                    ep += 4;
                    if (ep + l > body.size()) break;
                    if (et == kExtAlpn && l >= 4) {
                        const std::uint8_t plen = body[ep + 2];
                        if (3u + plen <= l) {
                            negotiated_alpn_.assign(reinterpret_cast<const char*>(body.data() + ep + 3), plen);
                        }
                    }
                    ep += l;
                }
            }
            transcript_.update(full);
            saw_ee_ = true;
        } else if (mtype == kHsCertificate) {
            if (resumed_psk_) return fail("Unexpected Certificate message on PSK-resumed handshake");
            if (body.size() < 4) return fail("Truncated Certificate message");
            const std::uint8_t ctx_len = body[0];
            if (1u + ctx_len + 3 > body.size()) return fail("Malformed Certificate context");
            std::size_t cp = 1u + ctx_len;
            const std::size_t list_len = (std::size_t{body[cp]} << 16) | (std::size_t{body[cp + 1]} << 8) | body[cp + 2];
            cp += 3;
            if (cp + list_len != body.size()) return fail("Malformed Certificate list length");
            peer_chain_der_.clear();
            while (cp + 3 <= body.size()) {
                const std::size_t clen = (std::size_t{body[cp]} << 16) | (std::size_t{body[cp + 1]} << 8) | body[cp + 2];
                cp += 3;
                if (cp + clen + 2 > body.size()) return fail("Truncated certificate entry");
                peer_chain_der_.emplace_back(body.data() + cp, body.data() + cp + clen);
                cp += clen;
                const std::uint16_t cel = read_u16_be(body.data() + cp);
                cp += 2u + cel;
            }
            if (peer_chain_der_.empty()) return fail("Server sent empty certificate chain");
            peer_leaf_cert_der_ = peer_chain_der_[0];
            peer_leaf_parsed_ = parse_x509_der(peer_leaf_cert_der_);
            if (!peer_leaf_parsed_) return fail("Failed to parse peer leaf X.509 certificate");

            if (cfg_.verify_peer) {
                std::string verr;
                if (!verify_x509_chain(peer_chain_der_, cfg_.trust_roots_der, cfg_.sni, cfg_.verify_hostname, 0, &verr)) {
                    return fail(verr);
                }
            }
            transcript_.update(full);
            saw_cert_ = true;
        } else if (mtype == kHsCertificateVerify) {
            if (resumed_psk_) return fail("Unexpected CertificateVerify message on PSK-resumed handshake");
            if (!saw_cert_ || !peer_leaf_parsed_ || body.size() < 4) return fail("Invalid CertificateVerify");
            const std::uint16_t sig_alg = read_u16_be(body.data());
            const std::uint16_t slen = read_u16_be(body.data() + 2);
            if (4u + slen != body.size()) return fail("Malformed CertificateVerify length");
            std::array<std::uint8_t, 48> th_cert{};
            compute_transcript_hash(std::span(th_cert).first(hash_len_));
            std::array<std::uint8_t, 160> cv_in_buf{};
            const std::size_t cv_in_len = make_server_cv_input_into(std::span(th_cert).first(hash_len_), cv_in_buf);
            if (!verify_tls_certificate_verify(*peer_leaf_parsed_, sig_alg, std::span(cv_in_buf).first(cv_in_len), body.subspan(4, slen))) {
                return fail("TLS 1.3 Server CertificateVerify signature verification failed");
            }
            transcript_.update(full);
            saw_cv_ = true;
        } else if (mtype == kHsFinished) {
            if (!saw_ee_ || (!resumed_psk_ && (!saw_cert_ || !saw_cv_)) || body.size() != hash_len_) {
                return fail("Unexpected or malformed ServerFinished");
            }
            std::array<std::uint8_t, 48> srv_fin_key{}, th_cv{}, expected{};
            hkdf_expand_label(std::span(server_hs_secret_).first(hash_len_), "finished", {}, std::span(srv_fin_key).first(hash_len_));
            compute_transcript_hash(std::span(th_cv).first(hash_len_));
            hmac_hash(std::span(srv_fin_key).first(hash_len_), std::span(th_cv).first(hash_len_), std::span(expected).first(hash_len_));
            if (!sec::ct_equal(std::span(expected).first(hash_len_), body)) {
                return fail("ServerFinished MAC verification failed");
            }
            transcript_.update(full);

            // Derive application keys
            std::array<std::uint8_t, 48> th_sf{}, zeros{}, empty_h{}, derived2{}, master_s{}, c_app{}, s_app{};
            compute_transcript_hash(std::span(th_sf).first(hash_len_));
            compute_empty_hash(std::span(empty_h).first(hash_len_));
            hkdf_expand_label(std::span(handshake_secret_).first(hash_len_), "derived", std::span(empty_h).first(hash_len_), std::span(derived2).first(hash_len_));
            hkdf_extract(std::span(derived2).first(hash_len_), std::span(zeros).first(hash_len_), std::span(master_s).first(hash_len_));
            HkdfPrkAny master_prk(cipher_, std::span(master_s).first(hash_len_));
            master_prk.expand_label("c ap traffic", std::span(th_sf).first(hash_len_), std::span(c_app).first(hash_len_));
            master_prk.expand_label("s ap traffic", std::span(th_sf).first(hash_len_), std::span(s_app).first(hash_len_));

            // Send Client Finished encrypted under client handshake keys (stack-allocated, 0 heap allocs!)
            std::array<std::uint8_t, 48> cli_fin_key{}, cli_verify{}, th_cf{};
            hkdf_expand_label(std::span(client_hs_secret_).first(hash_len_), "finished", {}, std::span(cli_fin_key).first(hash_len_));
            hmac_hash(std::span(cli_fin_key).first(hash_len_), std::span(th_sf).first(hash_len_), std::span(cli_verify).first(hash_len_));
            sec::secure_zero(cli_fin_key);
            std::array<std::uint8_t, 52> cf_msg{};
            cf_msg[0] = kHsFinished;
            cf_msg[3] = static_cast<std::uint8_t>(hash_len_);
            std::memcpy(cf_msg.data() + 4, cli_verify.data(), hash_len_);
            const std::span<const std::uint8_t> cf_span(cf_msg.data(), 4u + hash_len_);
            write_encrypted_record(tx_hs_keys_, kRecHandshake, cf_span, out_tx);

            // Derive resumption_master_secret over ClientHello..ClientFinished for incoming NewSessionTicket
            transcript_.update(cf_span);
            compute_transcript_hash(std::span(th_cf).first(hash_len_));
            master_prk.expand_label("res master", std::span(th_cf).first(hash_len_),
                                    std::span(resumption_master_secret_).first(hash_len_));

            rx_app_keys_.init(cipher_, std::span(s_app).first(hash_len_));
            tx_app_keys_.init(cipher_, std::span(c_app).first(hash_len_));
            rx_hs_keys_.wipe();
            tx_hs_keys_.wipe();
            sec::secure_zero(handshake_secret_);
            sec::secure_zero(master_s);
            sec::secure_zero(c_app);
            sec::secure_zero(s_app);
            transcript_.wipe();
            complete_ = true;
        }
    }
    if (hs_rx_head_ >= hs_rx_buf_.size()) {
        hs_rx_buf_.clear();
        hs_rx_head_ = 0;
    }
    return true;
}

} // namespace fsus::tls
