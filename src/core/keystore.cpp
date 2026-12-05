module fsus.keystore;

import std;
import fsus.types;
import fsus.sys;
import fsus.secure_mem;
import fsus.crypto;
import fsus.drbg;
import fsus.pqc;
import fsus.pkcs11;
import fsus.json;

namespace fsus::keystore {

namespace {

[[nodiscard]] std::optional<std::array<std::uint8_t, 32>> parse_kek32_bytes_or_hex(std::span<const std::uint8_t> raw) {
    // Strip trailing ASCII whitespace for file inputs
    std::size_t len = raw.size();
    while (len > 0 && (raw[len - 1] == '\n' || raw[len - 1] == '\r' || raw[len - 1] == ' ' || raw[len - 1] == '\t')) {
        --len;
    }
    if (len == 32) {
        std::array<std::uint8_t, 32> out{};
        std::memcpy(out.data(), raw.data(), 32);
        return out;
    }
    if (len == 64) {
        std::string_view sv(reinterpret_cast<const char*>(raw.data()), len);
        auto dec = from_hex(sv, false);
        if (dec && dec->size() == 32) {
            std::array<std::uint8_t, 32> out{};
            std::memcpy(out.data(), dec->data(), 32);
            sec::secure_zero(*dec);
            return out;
        }
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<std::array<std::uint8_t, pqc::kMlDsa65PkBytes>> decode_mldsa65_pk_any(std::string_view text) {
    // Trim whitespace
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t' || text.front() == '\r' || text.front() == '\n')) {
        text.remove_prefix(1);
    }
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r' || text.back() == '\n')) {
        text.remove_suffix(1);
    }
    if (text.empty()) return std::nullopt;

    std::vector<std::uint8_t> raw;
    if (text.size() == pqc::kMlDsa65PkBytes * 2) {
        if (auto h = from_hex(text, false)) raw = std::move(*h);
    }
    if (raw.empty()) {
        if (auto b = base64url_decode(text)) raw = std::move(*b);
        else if (auto b2 = base64_decode(text)) raw = std::move(*b2);
    }
    if (raw.size() == pqc::kMlDsa65PkBytes) {
        std::array<std::uint8_t, pqc::kMlDsa65PkBytes> pk{};
        std::memcpy(pk.data(), raw.data(), pk.size());
        return pk;
    }
    return pqc::ml_dsa_65_parse_spki(raw);
}

} // namespace

// =============================================================================
// MasterKeyring
// =============================================================================
void MasterKeyring::wipe() noexcept {
    primary_id_.clear();
    primary_kek_.wipe_and_release();
    for (auto& s : previous_keks_) {
        s.id.clear();
        s.key.wipe_and_release();
    }
    previous_keks_.clear();
}

void MasterKeyring::set_primary_kek(std::string_view kek_id, std::span<const std::uint8_t, 32> kek) {
    if (kek_id.empty() || kek_id.size() > 64) {
        throw std::runtime_error("Master KEK id must be 1..64 bytes.");
    }
    primary_id_ = std::string(kek_id);
    primary_kek_ = sec::SecretBuffer::copy_from(kek);
}

void MasterKeyring::add_previous_kek(std::string_view kek_id, std::span<const std::uint8_t, 32> kek) {
    if (kek_id.empty() || kek_id.size() > 64) {
        throw std::runtime_error("Previous KEK id must be 1..64 bytes.");
    }
    KekSlot slot;
    slot.id = std::string(kek_id);
    slot.key = sec::SecretBuffer::copy_from(kek);
    previous_keks_.push_back(std::move(slot));
}

void MasterKeyring::load_from_environment() {
    wipe();
    std::string kek_id = sys::getenv_opt("FSUSBLOG_MASTER_KEK_ID").value_or("kek-v1");
    if (kek_id.empty()) kek_id = "kek-v1";

    if (auto path = sys::getenv_opt("FSUSBLOG_MASTER_KEK_FILE"); path && !path->empty()) {
        auto raw = sys::read_file_secure_0600(*path, 256);
        auto parsed = parse_kek32_bytes_or_hex(raw);
        sec::secure_zero(raw);
        if (!parsed) {
            throw std::runtime_error("FSUSBLOG_MASTER_KEK_FILE must contain 32 raw bytes or 64 hex chars.");
        }
        set_primary_kek(kek_id, *parsed);
        sec::secure_zero(*parsed);
    } else if (auto hex = sys::getenv_opt("FSUSBLOG_MASTER_KEK_HEX"); hex && !hex->empty()) {
        auto parsed = parse_kek32_bytes_or_hex(as_bytes(*hex));
        if (!parsed) {
            throw std::runtime_error("FSUSBLOG_MASTER_KEK_HEX must be 64 hexadecimal characters (32 bytes).");
        }
        set_primary_kek(kek_id, *parsed);
        sec::secure_zero(*parsed);
    }

    if (auto prev = sys::getenv_opt("FSUSBLOG_MASTER_KEK_PREV_HEX"); prev && !prev->empty()) {
        std::size_t start = 0;
        std::size_t idx = 0;
        while (start <= prev->size()) {
            auto comma = prev->find(',', start);
            std::string_view item = (comma == std::string::npos)
                ? std::string_view(*prev).substr(start)
                : std::string_view(*prev).substr(start, comma - start);
            if (!item.empty()) {
                std::string pid;
                std::string_view hex_part = item;
                if (auto col = item.find(':'); col != std::string_view::npos) {
                    pid = std::string(item.substr(0, col));
                    hex_part = item.substr(col + 1);
                } else {
                    pid = (idx == 0) ? "kek-prev" : std::format("kek-prev-{}", idx);
                }
                auto parsed = parse_kek32_bytes_or_hex(as_bytes(hex_part));
                if (!parsed) {
                    throw std::runtime_error("Invalid entry in FSUSBLOG_MASTER_KEK_PREV_HEX.");
                }
                add_previous_kek(pid, *parsed);
                sec::secure_zero(*parsed);
                ++idx;
            }
            if (comma == std::string::npos) break;
            start = comma + 1;
        }
    }
}

std::vector<std::uint8_t> MasterKeyring::seal(
    std::span<const std::uint8_t> plaintext,
    std::span<const std::uint8_t> aad) const {
    if (!has_primary_kek()) {
        throw std::runtime_error("MasterKeyring has no primary KEK configured.");
    }
    return pqc::envelope_v3_seal(
        primary_id_,
        std::span<const std::uint8_t, 32>(primary_kek_.data(), 32),
        plaintext,
        aad);
}

std::optional<std::vector<std::uint8_t>> MasterKeyring::open(
    std::span<const std::uint8_t> envelope,
    std::span<const std::uint8_t> aad) const {
    return pqc::envelope_v3_open([this](std::string_view id) -> std::optional<std::array<std::uint8_t, 32>> {
        if (has_primary_kek() && id == primary_id_) {
            std::array<std::uint8_t, 32> out{};
            std::memcpy(out.data(), primary_kek_.data(), 32);
            return out;
        }
        for (const auto& s : previous_keks_) {
            if (s.id == id && s.key.size() == 32) {
                std::array<std::uint8_t, 32> out{};
                std::memcpy(out.data(), s.key.data(), 32);
                return out;
            }
        }
        return std::nullopt;
    }, envelope, aad);
}

sec::SecretBytes<48> MasterKeyring::derive_subkey_48(std::string_view domain) const {
    if (!has_primary_kek()) {
        throw std::runtime_error("MasterKeyring has no primary KEK configured for subkey derivation.");
    }
    auto derived = crypto::hkdf_sha384(primary_kek_.cspan(), as_bytes("fsus:subkey:v3"), as_bytes(domain), 48);
    sec::SecretBytes<48> out{};
    std::memcpy(out.data(), derived.data(), 48);
    sec::secure_zero(derived);
    return out;
}

std::optional<std::vector<std::uint8_t>> MasterKeyring::rewrap(
    std::span<const std::uint8_t> old_envelope,
    std::span<const std::uint8_t> aad) const {
    if (!has_primary_kek()) return std::nullopt;
    auto pt = open(old_envelope, aad);
    if (!pt) return std::nullopt;
    auto fresh = seal(*pt, aad);
    sec::secure_zero(*pt);
    return fresh;
}

// =============================================================================
// PqSigningProvider
// =============================================================================
void PqSigningProvider::clear() noexcept {
    key_id_.clear();
    local_key_path_.clear();
    pk_.fill(0);
    spki_der_.clear();
    spki_sha384_.fill(0);
    local_ctx_.wipe();
    verify_ctx_ = {};
    if (hsm_client_) {
        hsm_client_->close();
        hsm_client_.reset();
    }
    hsm_priv_handle_ = pkcs11::CK_INVALID_HANDLE;
    hsm_backed_ = false;
    ready_ = false;
}

void PqSigningProvider::init_local_file(
    std::string_view key_id,
    const std::string& key_file_path,
    const MasterKeyring* keyring) {
    auto raw = sys::read_file_secure_0600(key_file_path, 65536);
    try {
        init_local_bytes(key_id, raw, keyring);
        local_key_path_ = key_file_path;
    } catch (...) {
        sec::secure_zero(raw);
        throw;
    }
    sec::secure_zero(raw);
}

void PqSigningProvider::init_local_bytes(
    std::string_view key_id,
    std::span<const std::uint8_t> raw_bytes,
    const MasterKeyring* keyring) {
    clear();

    std::vector<std::uint8_t> unwrapped;
    std::span<const std::uint8_t> key_material = raw_bytes;
    // Detect EnvelopeV3 magic ('F','3', 3, 1)
    if (raw_bytes.size() >= 6 && raw_bytes[0] == 'F' && raw_bytes[1] == '3' && raw_bytes[2] == 3) {
        if (!keyring) {
            throw std::runtime_error("EnvelopeV3-sealed ML-DSA-65 key requires a configured MasterKeyring.");
        }
        auto pt = keyring->open(raw_bytes, as_bytes(kMlDsaEnvelopeAad));
        if (!pt) {
            throw std::runtime_error("Failed to unwrap EnvelopeV3-sealed ML-DSA-65 signing key.");
        }
        unwrapped = std::move(*pt);
        key_material = unwrapped;
    }

    bool ok = false;
    if (key_material.size() == pqc::kMlDsa65SeedBytes) {
        ok = local_ctx_.init_from_seed(std::span<const std::uint8_t, pqc::kMlDsa65SeedBytes>(key_material.data(), pqc::kMlDsa65SeedBytes));
    } else if (key_material.size() == pqc::kMlDsa65SkBytes) {
        ok = local_ctx_.init_from_sk(std::span<const std::uint8_t, pqc::kMlDsa65SkBytes>(key_material.data(), pqc::kMlDsa65SkBytes));
    } else if (auto parsed = pqc::ml_dsa_65_parse_pkcs8(key_material)) {
        ok = local_ctx_.init_from_sk(parsed->sk.cspan());
    }
    if (!unwrapped.empty()) sec::secure_zero(unwrapped);

    if (!ok) {
        clear();
        throw std::runtime_error("Failed to load ML-DSA-65 signing key (expected RFC 9881 PKCS#8, 32B seed, 4032B sk, or EnvelopeV3).");
    }

    key_id_ = std::string(key_id.empty() ? "key-v1" : key_id);
    pk_ = local_ctx_.public_key();
    if (!verify_ctx_.init_from_pk(pk_)) {
        clear();
        throw std::runtime_error("Failed to initialize ML-DSA-65 verify context.");
    }
    spki_der_ = pqc::ml_dsa_65_encode_spki(pk_);
    spki_sha384_ = crypto::Sha384::hash(spki_der_);
    hsm_backed_ = false;
    ready_ = true;
}

void PqSigningProvider::init_pkcs11(
    std::string_view key_id,
    const pkcs11::Pkcs11Config& cfg,
    std::optional<std::string_view> pin_override) {
    clear();
    auto client = std::make_unique<pkcs11::Pkcs11Client>();
    client->open(cfg, pin_override);

    const std::string label = cfg.key_label.empty() ? std::string(key_id) : cfg.key_label;
    auto priv_h = client->find_object(pkcs11::CKO_PRIVATE_KEY, label);
    auto pub_h = client->find_object(pkcs11::CKO_PUBLIC_KEY, label);
    if (!priv_h || !pub_h) {
        throw std::runtime_error(std::format("PKCS#11 ML-DSA-65 keypair '{}' not found on slot {}.", label, cfg.slot_id));
    }

    pk_ = client->read_ml_dsa_65_public_key(*pub_h);
    if (!verify_ctx_.init_from_pk(pk_)) {
        throw std::runtime_error("Failed to initialize ML-DSA-65 verify context for HSM public key.");
    }
    spki_der_ = pqc::ml_dsa_65_encode_spki(pk_);
    spki_sha384_ = crypto::Sha384::hash(spki_der_);
    key_id_ = std::string(key_id.empty() ? label : key_id);
    hsm_priv_handle_ = *priv_h;
    hsm_client_ = std::move(client);
    hsm_backed_ = true;
    ready_ = true;
}

std::array<std::uint8_t, pqc::kMlDsa65SigBytes> PqSigningProvider::sign_ml_dsa_65(
    std::span<const std::uint8_t> msg,
    std::span<const std::uint8_t> ctx,
    bool verify_after_sign) const {
    if (!ready_) {
        throw std::runtime_error("PqSigningProvider is not initialized.");
    }
    if (!hsm_backed_ && !local_key_path_.empty()) {
        auto st = sys::stat_path(local_key_path_);
        if (!st.exists || !st.is_regular || st.is_symlink || (st.mode & 0077u) != 0) {
            throw std::runtime_error("Local ML-DSA-65 signing key file violated fail-closed 0600 permission check.");
        }
    }
    std::array<std::uint8_t, pqc::kMlDsa65SigBytes> sig{};
    if (hsm_backed_) {
        sig = hsm_client_->sign_ml_dsa_65(hsm_priv_handle_, msg, ctx);
        if (verify_after_sign && !verify_ctx_.verify(msg, sig, ctx)) {
            throw std::runtime_error("HSM ML-DSA-65 verify-after-sign fault detected!");
        }
        return sig;
    }
    if (!local_ctx_.sign_hedged(msg, sig, ctx, verify_after_sign)) {
        throw std::runtime_error("Local ML-DSA-65 signing failed.");
    }
    return sig;
}

// =============================================================================
// Offline SLH-DSA-SHAKE-192s Key Codec
// =============================================================================
std::vector<std::uint8_t> serialize_slh_dsa_192s_key(
    const pqc::SlhDsa192sKeyPair& kp,
    const MasterKeyring* keyring) {
    if (keyring && keyring->has_primary_kek()) {
        return keyring->seal(kp.sk.cspan(), as_bytes(kSlhDsaEnvelopeAad));
    }
    return std::vector<std::uint8_t>(kp.sk.data(), kp.sk.data() + pqc::kSlhDsa192sSkBytes);
}

std::optional<pqc::SlhDsa192sKeyPair> load_slh_dsa_192s_key(
    std::span<const std::uint8_t> raw,
    const MasterKeyring* keyring) {
    std::vector<std::uint8_t> unwrapped;
    std::span<const std::uint8_t> sk_bytes = raw;
    if (raw.size() >= 6 && raw[0] == 'F' && raw[1] == '3' && raw[2] == 3) {
        if (!keyring) return std::nullopt;
        auto pt = keyring->open(raw, as_bytes(kSlhDsaEnvelopeAad));
        if (!pt) return std::nullopt;
        unwrapped = std::move(*pt);
        sk_bytes = unwrapped;
    }
    if (sk_bytes.size() != pqc::kSlhDsa192sSkBytes) {
        if (!unwrapped.empty()) sec::secure_zero(unwrapped);
        return std::nullopt;
    }
    pqc::SlhDsa192sKeyPair kp{};
    std::memcpy(kp.sk.data(), sk_bytes.data(), pqc::kSlhDsa192sSkBytes);
    // FIPS 205 SLH-DSA sk layout: SK.seed (24) || SK.prf (24) || PK.seed (24) || PK.root (24); pk = PK.seed || PK.root
    std::memcpy(kp.pk.data(), sk_bytes.data() + 48, pqc::kSlhDsa192sPkBytes);
    if (!unwrapped.empty()) sec::secure_zero(unwrapped);
    return kp;
}

// =============================================================================
// Pinned ML-DSA-65 Trust Store
// =============================================================================
std::vector<PinnedMlDsa65Key> parse_pinned_mldsa65_keys(std::string_view spec) {
    std::vector<PinnedMlDsa65Key> out;
    if (spec.empty()) return out;

    auto add_key = [&](std::string kid, std::string_view pk_text) {
        auto pk = decode_mldsa65_pk_any(pk_text);
        if (!pk) return;
        auto vctx = std::make_shared<pqc::MlDsa65VerifyContext>();
        if (!vctx->init_from_pk(*pk)) return;
        PinnedMlDsa65Key entry;
        entry.key_id = std::move(kid);
        entry.pk = *pk;
        entry.fingerprint_sha384 = crypto::Sha384::hash(*pk);
        entry.vctx = std::move(vctx);
        out.push_back(std::move(entry));
    };

    // Trim leading whitespace to check for JSON array
    std::string_view trimmed = spec;
    while (!trimmed.empty() && (trimmed.front() == ' ' || trimmed.front() == '\t' || trimmed.front() == '\n' || trimmed.front() == '\r')) {
        trimmed.remove_prefix(1);
    }
    if (!trimmed.empty() && trimmed.front() == '[') {
        if (auto doc = json::parse(trimmed); doc && doc->is_array()) {
            for (const auto& item : doc->as_array()) {
                if (!item.is_object()) continue;
                std::string kid(item.str_or("keyId"));
                std::string_view pks = item.str_or("publicKey");
                if (!pks.empty()) add_key(kid.empty() ? "pinned" : std::move(kid), pks);
            }
            return out;
        }
    }

    // Comma-separated "keyId:b64_or_hex" or raw "b64_or_hex"
    std::size_t pos = 0;
    std::size_t idx = 0;
    while (pos <= trimmed.size()) {
        auto comma = trimmed.find(',', pos);
        std::string_view tok = (comma == std::string_view::npos)
            ? trimmed.substr(pos)
            : trimmed.substr(pos, comma - pos);
        if (!tok.empty()) {
            std::string kid;
            std::string_view pks = tok;
            if (auto col = tok.find(':'); col != std::string_view::npos) {
                kid = std::string(tok.substr(0, col));
                pks = tok.substr(col + 1);
            } else {
                kid = std::format("pinned-{}", idx);
            }
            add_key(std::move(kid), pks);
            ++idx;
        }
        if (comma == std::string_view::npos) break;
        pos = comma + 1;
    }
    return out;
}

bool verify_against_pinned_keys(
    std::span<const PinnedMlDsa65Key> trust_store,
    std::span<const std::uint8_t> msg,
    std::span<const std::uint8_t> sig,
    std::span<const std::uint8_t> ctx,
    std::string* matched_key_id) noexcept {
    if (trust_store.empty() || sig.size() != pqc::kMlDsa65SigBytes) return false;
    auto sig_span = std::span<const std::uint8_t, pqc::kMlDsa65SigBytes>(sig.data(), pqc::kMlDsa65SigBytes);
    for (const auto& k : trust_store) {
        if (k.vctx && k.vctx->verify(msg, sig_span, ctx)) {
            if (matched_key_id) *matched_key_id = k.key_id;
            return true;
        }
    }
    return false;
}

} // namespace fsus::keystore
