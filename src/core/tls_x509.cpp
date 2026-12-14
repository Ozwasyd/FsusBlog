module fsus.tls;

import std;
import fsus.types;
import fsus.secure_mem;
import fsus.crypto;
import fsus.drbg;
import fsus.pqc;
import fsus.v1_crypto;
import fsus.keystore;

namespace fsus::tls {

namespace {

// =============================================================================
// ASN.1 DER Reader & Writer Helpers
// =============================================================================
struct DerTlv {
    std::uint8_t tag = 0;
    std::span<const std::uint8_t> whole;
    std::span<const std::uint8_t> value;
};

[[nodiscard]] bool read_der_tlv(std::span<const std::uint8_t>& cur, DerTlv& out) noexcept {
    if (cur.size() < 2) return false;
    const std::uint8_t* base = cur.data();
    const std::uint8_t tag = cur[0];
    std::size_t off = 1;
    std::size_t len = 0;
    const std::uint8_t lb = cur[off++];
    if ((lb & 0x80u) == 0) {
        len = lb;
    } else {
        const std::size_t n = lb & 0x7Fu;
        if (n == 0 || n > 4 || off + n > cur.size()) return false;
        for (std::size_t i = 0; i < n; ++i) len = (len << 8) | cur[off++];
    }
    if (off + len > cur.size()) return false;
    out.tag = tag;
    out.whole = std::span<const std::uint8_t>(base, off + len);
    out.value = std::span<const std::uint8_t>(base + off, len);
    cur = cur.subspan(off + len);
    return true;
}

void der_append_len(std::vector<std::uint8_t>& out, std::size_t len) {
    if (len < 128) {
        out.push_back(static_cast<std::uint8_t>(len));
    } else if (len <= 0xFFu) {
        out.push_back(0x81u);
        out.push_back(static_cast<std::uint8_t>(len));
    } else if (len <= 0xFFFFu) {
        out.push_back(0x82u);
        out.push_back(static_cast<std::uint8_t>(len >> 8));
        out.push_back(static_cast<std::uint8_t>(len & 0xFFu));
    } else {
        out.push_back(0x83u);
        out.push_back(static_cast<std::uint8_t>(len >> 16));
        out.push_back(static_cast<std::uint8_t>((len >> 8) & 0xFFu));
        out.push_back(static_cast<std::uint8_t>(len & 0xFFu));
    }
}

std::vector<std::uint8_t> der_wrap(std::uint8_t tag, std::span<const std::uint8_t> content) {
    std::vector<std::uint8_t> out;
    out.reserve(content.size() + 6);
    out.push_back(tag);
    der_append_len(out, content.size());
    out.insert(out.end(), content.begin(), content.end());
    return out;
}

std::vector<std::uint8_t> der_bitstring(std::span<const std::uint8_t> bits) {
    std::vector<std::uint8_t> body;
    body.reserve(1 + bits.size());
    body.push_back(0x00u);
    body.insert(body.end(), bits.begin(), bits.end());
    return der_wrap(0x03u, body);
}

// Known ASN.1 OID encodings (value bytes only, without 0x06 tag+len)
constexpr std::array<std::uint8_t, 9>  kOidMlDsa65        = {0x60,0x86,0x48,0x01,0x65,0x03,0x04,0x03,0x12}; // 2.16.840.1.101.3.4.3.18
constexpr std::array<std::uint8_t, 3>  kOidEd25519        = {0x2B,0x65,0x70};                               // 1.3.101.112
constexpr std::array<std::uint8_t, 7>  kOidEcPublicKey    = {0x2A,0x86,0x48,0xCE,0x3D,0x02,0x01};           // 1.2.840.10045.2.1
constexpr std::array<std::uint8_t, 8>  kOidPrime256v1     = {0x2A,0x86,0x48,0xCE,0x3D,0x03,0x01,0x07};      // 1.2.840.10045.3.1.7
constexpr std::array<std::uint8_t, 8>  kOidEcdsaSha256    = {0x2A,0x86,0x48,0xCE,0x3D,0x04,0x03,0x02};      // 1.2.840.10045.4.3.2
constexpr std::array<std::uint8_t, 8>  kOidEcdsaSha384    = {0x2A,0x86,0x48,0xCE,0x3D,0x04,0x03,0x03};      // 1.2.840.10045.4.3.3
constexpr std::array<std::uint8_t, 9>  kOidRsaEncryption  = {0x2A,0x86,0x48,0x86,0xF7,0x0D,0x01,0x01,0x01}; // 1.2.840.113549.1.1.1
constexpr std::array<std::uint8_t, 9>  kOidRsaSha256      = {0x2A,0x86,0x48,0x86,0xF7,0x0D,0x01,0x01,0x0B}; // 1.2.840.113549.1.1.11
constexpr std::array<std::uint8_t, 9>  kOidRsaSha384      = {0x2A,0x86,0x48,0x86,0xF7,0x0D,0x01,0x01,0x0C}; // 1.2.840.113549.1.1.12
constexpr std::array<std::uint8_t, 9>  kOidRsaSha512      = {0x2A,0x86,0x48,0x86,0xF7,0x0D,0x01,0x01,0x0D}; // 1.2.840.113549.1.1.13
constexpr std::array<std::uint8_t, 9>  kOidRsaPss         = {0x2A,0x86,0x48,0x86,0xF7,0x0D,0x01,0x01,0x0A}; // 1.2.840.113549.1.1.10
constexpr std::array<std::uint8_t, 9>  kOidSha384         = {0x60,0x86,0x48,0x01,0x65,0x03,0x04,0x02,0x02}; // 2.16.840.1.101.3.4.2.2
constexpr std::array<std::uint8_t, 9>  kOidSha512         = {0x60,0x86,0x48,0x01,0x65,0x03,0x04,0x02,0x03}; // 2.16.840.1.101.3.4.2.3
constexpr std::array<std::uint8_t, 3>  kOidCommonName     = {0x55,0x04,0x03};                               // 2.5.4.3
constexpr std::array<std::uint8_t, 3>  kOidExtSan         = {0x55,0x1D,0x11};                               // 2.5.29.17
constexpr std::array<std::uint8_t, 3>  kOidExtBasicConstr = {0x55,0x1D,0x13};                               // 2.5.29.19
constexpr std::array<std::uint8_t, 3>  kOidExtKeyUsage    = {0x55,0x1D,0x0F};                               // 2.5.29.15

[[nodiscard]] bool oid_eq(std::span<const std::uint8_t> a, std::span<const std::uint8_t> b) noexcept {
    return a.size() == b.size() && std::memcmp(a.data(), b.data(), a.size()) == 0;
}

[[nodiscard]] bool parse_x509_time(const DerTlv& t, std::int64_t& out_unix_s) noexcept {
    if (t.tag != 0x17u && t.tag != 0x18u) return false;
    std::string_view sv(reinterpret_cast<const char*>(t.value.data()), t.value.size());
    if (sv.empty() || sv.back() != 'Z') return false;
    auto dec2 = [&](std::size_t pos) -> int {
        if (pos + 2 > sv.size()) return -1;
        if (sv[pos] < '0' || sv[pos] > '9' || sv[pos + 1] < '0' || sv[pos + 1] > '9') return -1;
        return (sv[pos] - '0') * 10 + (sv[pos + 1] - '0');
    };
    int year = 0, mon = 0, day = 0, hr = 0, min = 0, sec = 0;
    if (t.tag == 0x17u) { // UTCTime YYMMDDHHMMSSZ
        if (sv.size() != 13) return false;
        int yy = dec2(0);
        if (yy < 0) return false;
        year = (yy >= 50) ? (1900 + yy) : (2000 + yy);
        mon = dec2(2); day = dec2(4); hr = dec2(6); min = dec2(8); sec = dec2(10);
    } else { // GeneralizedTime YYYYMMDDHHMMSSZ
        if (sv.size() != 15) return false;
        int c = dec2(0), y = dec2(2);
        if (c < 0 || y < 0) return false;
        year = c * 100 + y;
        mon = dec2(4); day = dec2(6); hr = dec2(8); min = dec2(10); sec = dec2(12);
    }
    if (mon < 1 || mon > 12 || day < 1 || day > 31 || hr < 0 || hr > 23 || min < 0 || min > 59 || sec < 0 || sec > 60) {
        return false;
    }
    using namespace std::chrono;
    const year_month_day ymd{std::chrono::year{year}, std::chrono::month{static_cast<unsigned>(mon)}, std::chrono::day{static_cast<unsigned>(day)}};
    if (!ymd.ok()) return false;
    const sys_days sd{ymd};
    out_unix_s = duration_cast<seconds>(sd.time_since_epoch()).count() +
                 static_cast<std::int64_t>(hr) * 3600 +
                 static_cast<std::int64_t>(min) * 60 +
                 static_cast<std::int64_t>(sec);
    return true;
}

[[nodiscard]] std::string extract_cn_from_name(std::span<const std::uint8_t> name_val) {
    std::span<const std::uint8_t> cur = name_val;
    DerTlv rdn{};
    while (read_der_tlv(cur, rdn)) {
        if (rdn.tag != 0x31u) continue;
        std::span<const std::uint8_t> rc = rdn.value;
        DerTlv atv{};
        while (read_der_tlv(rc, atv)) {
            if (atv.tag != 0x30u) continue;
            std::span<const std::uint8_t> ac = atv.value;
            DerTlv oid{}, val{};
            if (read_der_tlv(ac, oid) && read_der_tlv(ac, val) &&
                oid.tag == 0x06u && oid_eq(oid.value, kOidCommonName)) {
                return std::string(reinterpret_cast<const char*>(val.value.data()), val.value.size());
            }
        }
    }
    return {};
}

// Stack-based hash dispatch (zero heap alloc for SHA-256 / SHA-384 / SHA-512)
std::size_t hash_select_into(std::uint16_t bits, std::span<const std::uint8_t> data, std::uint8_t out[64]) noexcept {
    if (bits == 512) {
        auto h = crypto::Sha512::hash(data);
        std::memcpy(out, h.data(), 64);
        return 64;
    }
    if (bits == 384) {
        auto h = crypto::Sha384::hash(data);
        std::memcpy(out, h.data(), 48);
        return 48;
    }
    auto h = crypto::Sha256::hash(data);
    std::memcpy(out, h.data(), 32);
    return 32;
}

[[nodiscard]] bool rsa_modpow_be_fast_or_big(
    std::span<const std::uint8_t> sig,
    std::span<const std::uint8_t> exp_be,
    std::span<const std::uint8_t> mod_be,
    std::uint8_t stack_out[512],
    std::vector<std::uint8_t>& heap_out,
    std::span<const std::uint8_t>& out_view) noexcept {
    if (mod_be.size() >= 256 && mod_be.size() <= 512) [[likely]] {
        if (!crypto::rsa_modpow_mont_be(sig, exp_be, mod_be, std::span<std::uint8_t>(stack_out, mod_be.size()))) {
            return false;
        }
        out_view = std::span<const std::uint8_t>(stack_out, mod_be.size());
        return true;
    }
    const auto n = v1_crypto::BigUint::from_be_bytes(mod_be);
    const auto e = v1_crypto::BigUint::from_be_bytes(exp_be);
    const auto s = v1_crypto::BigUint::from_be_bytes(sig);
    if (v1_crypto::BigUint::cmp(s, n) >= 0) return false;
    heap_out = v1_crypto::BigUint::mod_pow(s, e, n).to_be_bytes(mod_be.size());
    out_view = heap_out;
    return true;
}

[[nodiscard]] bool rsa_pkcs1_verify_any(
    std::span<const std::uint8_t> mod_be,
    std::span<const std::uint8_t> exp_be,
    std::uint16_t hash_bits,
    std::span<const std::uint8_t> msg,
    std::span<const std::uint8_t> sig) noexcept {
    if (hash_bits == 256) return crypto::rsa_pkcs1_sha256_verify(mod_be, exp_be, msg, sig);
    // Strip leading zero bytes from ASN.1 positive INTEGER encoding
    while (mod_be.size() > 1 && mod_be[0] == 0) mod_be = mod_be.subspan(1);
    while (exp_be.size() > 1 && exp_be[0] == 0) exp_be = exp_be.subspan(1);
    if (mod_be.size() < 256 || sig.size() != mod_be.size()) return false;

    std::uint8_t em_stack[512]{};
    std::vector<std::uint8_t> em_heap;
    std::span<const std::uint8_t> em;
    if (!rsa_modpow_be_fast_or_big(sig, exp_be, mod_be, em_stack, em_heap, em)) return false;

    static constexpr std::array<std::uint8_t, 19> kPrefix384 = {
        0x30,0x41,0x30,0x0d,0x06,0x09,0x60,0x86,0x48,0x01,0x65,0x03,0x04,0x02,0x02,0x05,0x00,0x04,0x30
    };
    static constexpr std::array<std::uint8_t, 19> kPrefix512 = {
        0x30,0x51,0x30,0x0d,0x06,0x09,0x60,0x86,0x48,0x01,0x65,0x03,0x04,0x02,0x03,0x05,0x00,0x04,0x40
    };
    std::uint8_t digest[64]{};
    const std::size_t d_len = hash_select_into(hash_bits, msg, digest);
    const std::span<const std::uint8_t> prefix = (hash_bits == 512)
        ? std::span<const std::uint8_t>(kPrefix512)
        : std::span<const std::uint8_t>(kPrefix384);
    const std::size_t t_len = prefix.size() + d_len;
    if (em.size() < t_len + 11) return false;

    std::uint8_t expected_stack[512];
    std::vector<std::uint8_t> expected_heap;
    std::uint8_t* exp_ptr = expected_stack;
    if (em.size() <= sizeof(expected_stack)) [[likely]] {
        std::memset(expected_stack, 0xFF, em.size());
    } else {
        expected_heap.assign(em.size(), 0xFFu);
        exp_ptr = expected_heap.data();
    }
    exp_ptr[0] = 0x00u;
    exp_ptr[1] = 0x01u;
    const std::size_t ps_end = em.size() - t_len - 1;
    exp_ptr[ps_end] = 0x00u;
    std::memcpy(exp_ptr + ps_end + 1, prefix.data(), prefix.size());
    std::memcpy(exp_ptr + ps_end + 1 + prefix.size(), digest, d_len);
    return sec::ct_equal(em, std::span<const std::uint8_t>(exp_ptr, em.size()));
}

[[nodiscard]] bool rsa_pss_verify_any(
    std::span<const std::uint8_t> mod_be,
    std::span<const std::uint8_t> exp_be,
    std::uint16_t hash_bits,
    std::span<const std::uint8_t> msg,
    std::span<const std::uint8_t> sig) noexcept {
    while (mod_be.size() > 1 && mod_be[0] == 0) mod_be = mod_be.subspan(1);
    while (exp_be.size() > 1 && exp_be[0] == 0) exp_be = exp_be.subspan(1);
    if (mod_be.size() < 256 || sig.size() != mod_be.size()) return false;
    const std::size_t h_len = hash_bits / 8;
    const std::size_t s_len = h_len; // TLS 1.3 RFC 8446 §4.2.3 fixes salt length == hash length
    const std::size_t em_len = mod_be.size();
    if (em_len < h_len + s_len + 2) return false;

    std::uint8_t em_stack[512]{};
    std::vector<std::uint8_t> em_heap;
    std::span<const std::uint8_t> em;
    if (!rsa_modpow_be_fast_or_big(sig, exp_be, mod_be, em_stack, em_heap, em)) return false;
    if (em.back() != 0xBCu) return false;

    // Count exact modBits to compute top mask
    std::size_t top_bits = 0;
    for (std::uint8_t b = mod_be[0]; b != 0; b >>= 1) ++top_bits;
    const std::size_t mod_bits = (mod_be.size() - 1) * 8 + top_bits;
    const std::size_t em_bits = mod_bits - 1;
    const std::size_t zero_top_bits = 8 * em_len - em_bits;
    if (zero_top_bits > 0 && (em[0] & static_cast<std::uint8_t>(0xFFu << (8 - zero_top_bits))) != 0) {
        return false;
    }

    const std::size_t db_len = em_len - h_len - 1;
    const std::span<const std::uint8_t> masked_db(em.data(), db_len);
    const std::span<const std::uint8_t> h_val(em.data() + db_len, h_len);

    // MGF1(h_val, db_len) on stack (<= 512 B for <= 4096-bit RSA, zero heap allocs!)
    std::uint8_t db_stack[512]{};
    std::vector<std::uint8_t> db_heap;
    std::uint8_t* db_ptr = db_stack;
    if (db_len > sizeof(db_stack)) [[unlikely]] {
        db_heap.resize(db_len);
        db_ptr = db_heap.data();
    }
    std::uint8_t mgf_in[68]{};
    std::memcpy(mgf_in, h_val.data(), h_len);
    std::uint8_t blk[64]{};
    std::size_t pos = 0;
    for (std::uint32_t ctr = 0; pos < db_len; ++ctr) {
        write_u32_be(mgf_in + h_len, ctr);
        const std::size_t blk_len = hash_select_into(hash_bits, std::span<const std::uint8_t>(mgf_in, h_len + 4), blk);
        const std::size_t take = std::min(blk_len, db_len - pos);
        for (std::size_t i = 0; i < take; ++i) db_ptr[pos + i] = masked_db[pos + i] ^ blk[i];
        pos += take;
    }
    if (zero_top_bits > 0) {
        db_ptr[0] &= static_cast<std::uint8_t>(0xFFu >> zero_top_bits);
    }

    // Check PS || 0x01 || salt (accept both fixed s_len == h_len and variable salt length for X.509 RSA-PSS)
    std::size_t sep = 0;
    while (sep < db_len && db_ptr[sep] == 0x00u) ++sep;
    if (sep >= db_len || db_ptr[sep] != 0x01u) return false;
    const std::span<const std::uint8_t> salt(db_ptr + sep + 1, db_len - sep - 1);

    std::uint8_t m_hash[64]{};
    (void)hash_select_into(hash_bits, msg, m_hash);
    const std::size_t mp_len = 8 + h_len + salt.size();
    std::uint8_t mp_stack[600]{};
    std::vector<std::uint8_t> mp_heap;
    std::uint8_t* mp_ptr = mp_stack;
    if (mp_len <= sizeof(mp_stack)) [[likely]] {
        std::memset(mp_stack, 0, 8);
    } else {
        mp_heap.assign(mp_len, 0u);
        mp_ptr = mp_heap.data();
    }
    std::memcpy(mp_ptr + 8, m_hash, h_len);
    if (!salt.empty()) std::memcpy(mp_ptr + 8 + h_len, salt.data(), salt.size());
    std::uint8_t h_prime[64]{};
    const std::size_t hp_len = hash_select_into(hash_bits, std::span<const std::uint8_t>(mp_ptr, mp_len), h_prime);
    return sec::ct_equal(std::span<const std::uint8_t>(h_prime, hp_len), h_val);
}

[[nodiscard]] bool verify_cert_signed_by(const ParsedX509Cert& child, const ParsedX509Cert& issuer) noexcept {
    if (child.sig_alg == X509SigAlg::MlDsa65 && issuer.pub_alg == X509PubKeyAlg::MlDsa65) {
        if (issuer.pub_key_raw.size() != pqc::kMlDsa65PkBytes || child.signature.size() != pqc::kMlDsa65SigBytes) return false;
        return pqc::ml_dsa_65_verify(
            std::span<const std::uint8_t, pqc::kMlDsa65PkBytes>(issuer.pub_key_raw.data(), pqc::kMlDsa65PkBytes),
            child.tbs_der,
            std::span<const std::uint8_t, pqc::kMlDsa65SigBytes>(child.signature.data(), pqc::kMlDsa65SigBytes));
    }
    if (child.sig_alg == X509SigAlg::Ed25519 && issuer.pub_alg == X509PubKeyAlg::Ed25519) {
        if (issuer.pub_key_raw.size() != 32 || child.signature.size() != 64) return false;
        return crypto::ed25519_verify(
            std::span<const std::uint8_t, 32>(issuer.pub_key_raw.data(), 32),
            child.tbs_der,
            std::span<const std::uint8_t, 64>(child.signature.data(), 64));
    }
    if (child.sig_alg == X509SigAlg::EcdsaSha256 && issuer.pub_alg == X509PubKeyAlg::EcdsaP256) {
        if (issuer.pub_key_raw.size() != 65) return false;
        return crypto::p256_verify_der(
            std::span<const std::uint8_t, 65>(issuer.pub_key_raw.data(), 65),
            child.tbs_der,
            child.signature);
    }
    if (issuer.pub_alg == X509PubKeyAlg::Rsa) {
        if (child.sig_alg == X509SigAlg::RsaPkcs1Sha256) {
            return rsa_pkcs1_verify_any(issuer.rsa_n, issuer.rsa_e, 256, child.tbs_der, child.signature);
        }
        if (child.sig_alg == X509SigAlg::RsaPkcs1Sha384) {
            return rsa_pkcs1_verify_any(issuer.rsa_n, issuer.rsa_e, 384, child.tbs_der, child.signature);
        }
        if (child.sig_alg == X509SigAlg::RsaPkcs1Sha512) {
            return rsa_pkcs1_verify_any(issuer.rsa_n, issuer.rsa_e, 512, child.tbs_der, child.signature);
        }
        if (child.sig_alg == X509SigAlg::RsaPss) {
            return rsa_pss_verify_any(issuer.rsa_n, issuer.rsa_e, child.rsa_pss_hash_bits, child.tbs_der, child.signature);
        }
    }
    return false;
}

[[nodiscard]] std::optional<std::array<std::uint8_t, 4>> parse_ipv4_literal(std::string_view host) noexcept {
    std::array<std::uint8_t, 4> out{};
    std::size_t pos = 0;
    for (std::size_t part = 0; part < 4; ++part) {
        auto dot = (part < 3) ? host.find('.', pos) : std::string_view::npos;
        if (part < 3 && dot == std::string_view::npos) return std::nullopt;
        std::string_view tok = (dot == std::string_view::npos) ? host.substr(pos) : host.substr(pos, dot - pos);
        if (tok.empty() || tok.size() > 3) return std::nullopt;
        int val = 0;
        for (char c : tok) {
            if (c < '0' || c > '9') return std::nullopt;
            val = val * 10 + (c - '0');
        }
        if (val < 0 || val > 255) return std::nullopt;
        out[part] = static_cast<std::uint8_t>(val);
        if (dot != std::string_view::npos) pos = dot + 1;
    }
    return out;
}

[[nodiscard]] bool dns_pattern_matches(std::string_view pattern, std::string_view host) noexcept {
    auto lower = [](std::string_view sv) {
        std::string r(sv);
        for (char& c : r) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        return r;
    };
    const std::string p = lower(pattern);
    const std::string h = lower(host);
    if (p == h) return true;
    // RFC 6125 single leftmost wildcard label: "*.example.com"
    if (p.size() >= 3 && p[0] == '*' && p[1] == '.') {
        const std::string_view suffix(p.data() + 1, p.size() - 1); // ".example.com"
        if (h.size() > suffix.size() && h.ends_with(suffix)) {
            const std::size_t prefix_len = h.size() - suffix.size();
            return std::string_view(h.data(), prefix_len).find('.') == std::string_view::npos;
        }
    }
    return false;
}

} // namespace

std::optional<ParsedX509Cert> parse_x509_der(std::span<const std::uint8_t> der) {
    std::span<const std::uint8_t> cur = der;
    DerTlv cert_seq{};
    if (!read_der_tlv(cur, cert_seq) || cert_seq.tag != 0x30u || !cur.empty()) return std::nullopt;

    std::span<const std::uint8_t> c_body = cert_seq.value;
    DerTlv tbs{}, sig_alg_seq{}, sig_bits{};
    if (!read_der_tlv(c_body, tbs) || tbs.tag != 0x30u) return std::nullopt;
    if (!read_der_tlv(c_body, sig_alg_seq) || sig_alg_seq.tag != 0x30u) return std::nullopt;
    if (!read_der_tlv(c_body, sig_bits) || sig_bits.tag != 0x03u || sig_bits.value.empty() || sig_bits.value[0] != 0) {
        return std::nullopt;
    }

    ParsedX509Cert out{};
    out.raw_der.assign(der.begin(), der.end());
    out.tbs_der.assign(tbs.whole.begin(), tbs.whole.end());
    out.signature.assign(sig_bits.value.begin() + 1, sig_bits.value.end());

    // Parse signature AlgorithmIdentifier
    {
        std::span<const std::uint8_t> sc = sig_alg_seq.value;
        DerTlv oid{};
        if (!read_der_tlv(sc, oid) || oid.tag != 0x06u) return std::nullopt;
        if (oid_eq(oid.value, kOidMlDsa65)) out.sig_alg = X509SigAlg::MlDsa65;
        else if (oid_eq(oid.value, kOidEd25519)) out.sig_alg = X509SigAlg::Ed25519;
        else if (oid_eq(oid.value, kOidEcdsaSha256)) out.sig_alg = X509SigAlg::EcdsaSha256;
        else if (oid_eq(oid.value, kOidEcdsaSha384)) out.sig_alg = X509SigAlg::EcdsaSha384;
        else if (oid_eq(oid.value, kOidRsaSha256)) out.sig_alg = X509SigAlg::RsaPkcs1Sha256;
        else if (oid_eq(oid.value, kOidRsaSha384)) out.sig_alg = X509SigAlg::RsaPkcs1Sha384;
        else if (oid_eq(oid.value, kOidRsaSha512)) out.sig_alg = X509SigAlg::RsaPkcs1Sha512;
        else if (oid_eq(oid.value, kOidRsaPss)) {
            out.sig_alg = X509SigAlg::RsaPss;
            out.rsa_pss_hash_bits = 256;
            DerTlv params{};
            if (read_der_tlv(sc, params) && params.tag == 0x30u) {
                std::span<const std::uint8_t> pc = params.value;
                DerTlv field{};
                while (read_der_tlv(pc, field)) {
                    if (field.tag == 0xA0u) { // [0] hashAlgorithm
                        std::span<const std::uint8_t> hc = field.value;
                        DerTlv hseq{}, hoid{};
                        if (read_der_tlv(hc, hseq) && hseq.tag == 0x30u) {
                            std::span<const std::uint8_t> hsc = hseq.value;
                            if (read_der_tlv(hsc, hoid) && hoid.tag == 0x06u) {
                                if (oid_eq(hoid.value, kOidSha384)) out.rsa_pss_hash_bits = 384;
                                else if (oid_eq(hoid.value, kOidSha512)) out.rsa_pss_hash_bits = 512;
                            }
                        }
                    }
                }
            }
        }
    }

    // Parse TBSCertificate
    std::span<const std::uint8_t> tc = tbs.value;
    DerTlv field{};
    if (!read_der_tlv(tc, field)) return std::nullopt;
    if (field.tag == 0xA0u) { // optional [0] EXPLICIT version
        if (!read_der_tlv(tc, field)) return std::nullopt;
    }
    if (field.tag != 0x02u) return std::nullopt; // serialNumber

    DerTlv tbs_sig{}, issuer{}, validity{}, subject{}, spki{};
    if (!read_der_tlv(tc, tbs_sig) || tbs_sig.tag != 0x30u) return std::nullopt;
    if (!read_der_tlv(tc, issuer) || issuer.tag != 0x30u) return std::nullopt;
    if (!read_der_tlv(tc, validity) || validity.tag != 0x30u) return std::nullopt;
    if (!read_der_tlv(tc, subject) || subject.tag != 0x30u) return std::nullopt;
    if (!read_der_tlv(tc, spki) || spki.tag != 0x30u) return std::nullopt;

    out.issuer_der.assign(issuer.whole.begin(), issuer.whole.end());
    out.subject_der.assign(subject.whole.begin(), subject.whole.end());
    out.subject_cn = extract_cn_from_name(subject.value);

    {
        std::span<const std::uint8_t> vc = validity.value;
        DerTlv nb{}, na{};
        if (!read_der_tlv(vc, nb) || !read_der_tlv(vc, na)) return std::nullopt;
        if (!parse_x509_time(nb, out.not_before_unix_s) || !parse_x509_time(na, out.not_after_unix_s)) {
            return std::nullopt;
        }
    }

    // Parse SubjectPublicKeyInfo
    {
        std::span<const std::uint8_t> sc = spki.value;
        DerTlv alg_seq{}, pk_bits{};
        if (!read_der_tlv(sc, alg_seq) || alg_seq.tag != 0x30u ||
            !read_der_tlv(sc, pk_bits) || pk_bits.tag != 0x03u || pk_bits.value.empty() || pk_bits.value[0] != 0) {
            return std::nullopt;
        }
        const auto key_bytes = pk_bits.value.subspan(1);
        std::span<const std::uint8_t> ac = alg_seq.value;
        DerTlv aoid{};
        if (!read_der_tlv(ac, aoid) || aoid.tag != 0x06u) return std::nullopt;

        if (oid_eq(aoid.value, kOidMlDsa65) && key_bytes.size() == pqc::kMlDsa65PkBytes) {
            out.pub_alg = X509PubKeyAlg::MlDsa65;
            out.pub_key_raw.assign(key_bytes.begin(), key_bytes.end());
        } else if (oid_eq(aoid.value, kOidEd25519) && key_bytes.size() == 32) {
            out.pub_alg = X509PubKeyAlg::Ed25519;
            out.pub_key_raw.assign(key_bytes.begin(), key_bytes.end());
        } else if (oid_eq(aoid.value, kOidEcPublicKey)) {
            DerTlv curve{};
            if (read_der_tlv(ac, curve) && curve.tag == 0x06u && oid_eq(curve.value, kOidPrime256v1) &&
                key_bytes.size() == 65 && key_bytes[0] == 0x04u) {
                out.pub_alg = X509PubKeyAlg::EcdsaP256;
                out.pub_key_raw.assign(key_bytes.begin(), key_bytes.end());
            }
        } else if (oid_eq(aoid.value, kOidRsaEncryption)) {
            std::span<const std::uint8_t> rc = key_bytes;
            DerTlv rseq{}, rn{}, re{};
            if (read_der_tlv(rc, rseq) && rseq.tag == 0x30u) {
                std::span<const std::uint8_t> rbody = rseq.value;
                if (read_der_tlv(rbody, rn) && rn.tag == 0x02u && read_der_tlv(rbody, re) && re.tag == 0x02u) {
                    out.pub_alg = X509PubKeyAlg::Rsa;
                    out.rsa_n.assign(rn.value.begin(), rn.value.end());
                    out.rsa_e.assign(re.value.begin(), re.value.end());
                }
            }
        }
    }

    // Parse optional [3] EXPLICIT extensions (SAN & BasicConstraints)
    while (read_der_tlv(tc, field)) {
        if (field.tag != 0xA3u) continue;
        std::span<const std::uint8_t> ec = field.value;
        DerTlv ext_seq{};
        if (!read_der_tlv(ec, ext_seq) || ext_seq.tag != 0x30u) continue;
        std::span<const std::uint8_t> elist = ext_seq.value;
        DerTlv ext{};
        while (read_der_tlv(elist, ext)) {
            if (ext.tag != 0x30u) continue;
            std::span<const std::uint8_t> xc = ext.value;
            DerTlv eoid{}, next{}, eval{};
            if (!read_der_tlv(xc, eoid) || eoid.tag != 0x06u) continue;
            if (!read_der_tlv(xc, next)) continue;
            if (next.tag == 0x01u) { // optional BOOLEAN critical
                if (!read_der_tlv(xc, eval)) continue;
            } else {
                eval = next;
            }
            if (eval.tag != 0x04u) continue;

            if (oid_eq(eoid.value, kOidExtBasicConstr)) {
                std::span<const std::uint8_t> bc = eval.value;
                DerTlv bseq{}, bca{};
                if (read_der_tlv(bc, bseq) && bseq.tag == 0x30u) {
                    std::span<const std::uint8_t> bsc = bseq.value;
                    if (read_der_tlv(bsc, bca) && bca.tag == 0x01u && bca.value.size() == 1 && bca.value[0] != 0) {
                        out.is_ca = true;
                    }
                }
            } else if (oid_eq(eoid.value, kOidExtSan)) {
                std::span<const std::uint8_t> sc = eval.value;
                DerTlv gseq{}, gn{};
                if (read_der_tlv(sc, gseq) && gseq.tag == 0x30u) {
                    std::span<const std::uint8_t> gsc = gseq.value;
                    while (read_der_tlv(gsc, gn)) {
                        if (gn.tag == 0x82u) { // dNSName
                            out.san_dns.emplace_back(reinterpret_cast<const char*>(gn.value.data()), gn.value.size());
                        } else if (gn.tag == 0x87u && (gn.value.size() == 4 || gn.value.size() == 16)) { // iPAddress
                            out.san_ips.emplace_back(gn.value.begin(), gn.value.end());
                        }
                    }
                }
            }
        }
    }

    return out;
}

bool verify_x509_hostname(const ParsedX509Cert& cert, std::string_view hostname) noexcept {
    if (hostname.empty()) return false;
    if (auto ip4 = parse_ipv4_literal(hostname)) {
        for (const auto& ip : cert.san_ips) {
            if (ip.size() == 4 && std::memcmp(ip.data(), ip4->data(), 4) == 0) return true;
        }
        return false;
    }
    if (hostname == "::1" || hostname == "[::1]") {
        static constexpr std::array<std::uint8_t, 16> kLoop6 = {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1};
        for (const auto& ip : cert.san_ips) {
            if (ip.size() == 16 && std::memcmp(ip.data(), kLoop6.data(), 16) == 0) return true;
        }
        return false;
    }
    if (!cert.san_dns.empty() || !cert.san_ips.empty()) {
        for (const auto& dns : cert.san_dns) {
            if (dns_pattern_matches(dns, hostname)) return true;
        }
        return false;
    }
    return !cert.subject_cn.empty() && dns_pattern_matches(cert.subject_cn, hostname);
}

bool verify_x509_chain(
    std::span<const std::vector<std::uint8_t>> chain_der,
    std::span<const std::vector<std::uint8_t>> trust_roots_der,
    std::string_view expected_hostname,
    bool check_hostname,
    std::int64_t now_unix_s,
    std::string* out_error) {
    auto fail = [&](std::string_view msg) -> bool {
        if (out_error) *out_error = std::string(msg);
        return false;
    };
    if (chain_der.empty()) return fail("Peer sent empty X.509 certificate chain.");
    if (trust_roots_der.empty()) return fail("No trusted CA root certificates configured (sslrootcert required for verify-ca/verify-full).");
    if (now_unix_s == 0) now_unix_s = unix_ms_now() / 1000;

    std::vector<ParsedX509Cert> chain;
    chain.reserve(chain_der.size());
    for (const auto& der : chain_der) {
        auto p = parse_x509_der(der);
        if (!p) return fail("Malformed X.509 certificate in peer chain.");
        if (now_unix_s < p->not_before_unix_s || now_unix_s > p->not_after_unix_s) {
            return fail("Peer X.509 certificate is expired or not yet valid.");
        }
        chain.push_back(std::move(*p));
    }

    if (check_hostname && !verify_x509_hostname(chain[0], expected_hostname)) {
        return fail(std::format("X.509 certificate hostname mismatch for '{}'.", expected_hostname));
    }

    std::vector<ParsedX509Cert> roots;
    roots.reserve(trust_roots_der.size());
    for (const auto& rder : trust_roots_der) {
        if (auto p = parse_x509_der(rder)) {
            if (now_unix_s >= p->not_before_unix_s && now_unix_s <= p->not_after_unix_s) {
                roots.push_back(std::move(*p));
            }
        }
    }
    if (roots.empty()) return fail("No valid non-expired root certificates in trust store.");

    // Direct pinned leaf certificate match (self-signed leaf explicitly pinned in sslrootcert)
    for (const auto& root : roots) {
        if (sec::ct_equal(chain[0].raw_der, root.raw_der)) {
            return true;
        }
    }

    // Walk chain up to 8 links until we verify directly under a trusted root
    const ParsedX509Cert* cur = &chain[0];
    for (std::size_t depth = 0; depth < 8; ++depth) {
        // Check if cur is signed directly by any trusted root
        for (const auto& root : roots) {
            if (cur->issuer_der == root.subject_der && verify_cert_signed_by(*cur, root)) {
                return true;
            }
        }
        // Otherwise advance to an intermediate CA in chain
        const ParsedX509Cert* next = nullptr;
        for (std::size_t i = 1; i < chain.size(); ++i) {
            if (&chain[i] != cur && chain[i].is_ca &&
                cur->issuer_der == chain[i].subject_der &&
                verify_cert_signed_by(*cur, chain[i])) {
                next = &chain[i];
                break;
            }
        }
        if (!next) return fail("X.509 certificate chain could not be verified against trusted CA roots.");
        cur = next;
    }
    return fail("X.509 certificate chain exceeded maximum verification depth.");
}

bool verify_tls_certificate_verify(
    const ParsedX509Cert& leaf,
    std::uint16_t sig_scheme,
    std::span<const std::uint8_t> cv_input,
    std::span<const std::uint8_t> signature) noexcept {
    if (sig_scheme == kSigMlDsa65) {
        if (leaf.pub_alg != X509PubKeyAlg::MlDsa65 || leaf.pub_key_raw.size() != pqc::kMlDsa65PkBytes ||
            signature.size() != pqc::kMlDsa65SigBytes) {
            return false;
        }
        return pqc::ml_dsa_65_verify(
            std::span<const std::uint8_t, pqc::kMlDsa65PkBytes>(leaf.pub_key_raw.data(), pqc::kMlDsa65PkBytes),
            cv_input,
            std::span<const std::uint8_t, pqc::kMlDsa65SigBytes>(signature.data(), pqc::kMlDsa65SigBytes));
    }
    if (sig_scheme == kSigEd25519) {
        if (leaf.pub_alg != X509PubKeyAlg::Ed25519 || leaf.pub_key_raw.size() != 32 || signature.size() != 64) return false;
        return crypto::ed25519_verify(
            std::span<const std::uint8_t, 32>(leaf.pub_key_raw.data(), 32),
            cv_input,
            std::span<const std::uint8_t, 64>(signature.data(), 64));
    }
    if (sig_scheme == kSigEcdsaP256Sha256) {
        if (leaf.pub_alg != X509PubKeyAlg::EcdsaP256 || leaf.pub_key_raw.size() != 65) return false;
        return crypto::p256_verify_der(
            std::span<const std::uint8_t, 65>(leaf.pub_key_raw.data(), 65),
            cv_input, signature);
    }
    if (leaf.pub_alg == X509PubKeyAlg::Rsa) {
        if (sig_scheme == kSigRsaPssSha256) return rsa_pss_verify_any(leaf.rsa_n, leaf.rsa_e, 256, cv_input, signature);
        if (sig_scheme == kSigRsaPssSha384) return rsa_pss_verify_any(leaf.rsa_n, leaf.rsa_e, 384, cv_input, signature);
        if (sig_scheme == kSigRsaPssSha512) return rsa_pss_verify_any(leaf.rsa_n, leaf.rsa_e, 512, cv_input, signature);
        if (sig_scheme == kSigRsaPkcs1Sha256) return rsa_pkcs1_verify_any(leaf.rsa_n, leaf.rsa_e, 256, cv_input, signature);
        if (sig_scheme == kSigRsaPkcs1Sha384) return rsa_pkcs1_verify_any(leaf.rsa_n, leaf.rsa_e, 384, cv_input, signature);
        if (sig_scheme == kSigRsaPkcs1Sha512) return rsa_pkcs1_verify_any(leaf.rsa_n, leaf.rsa_e, 512, cv_input, signature);
    }
    return false;
}

std::vector<std::uint8_t> compute_tls_server_end_point_hash(std::span<const std::uint8_t> leaf_cert_der) {
    // RFC 5929 §4.1 & PostgreSQL 18 pgtls_get_peer_certificate_hash exact rule:
    // Use SHA-384 for SHA-384-signed certs, SHA-512 for SHA-512-signed certs, and SHA-256 otherwise
    // (including SHA-256, SHA-1, MD5, Ed25519, and ML-DSA-65).
    if (auto parsed = parse_x509_der(leaf_cert_der)) {
        const bool use_384 = (parsed->sig_alg == X509SigAlg::EcdsaSha384 ||
                              parsed->sig_alg == X509SigAlg::RsaPkcs1Sha384 ||
                              (parsed->sig_alg == X509SigAlg::RsaPss && parsed->rsa_pss_hash_bits == 384));
        const bool use_512 = (parsed->sig_alg == X509SigAlg::RsaPkcs1Sha512 ||
                              (parsed->sig_alg == X509SigAlg::RsaPss && parsed->rsa_pss_hash_bits == 512));
        if (use_384) {
            auto d = crypto::Sha384::hash(leaf_cert_der);
            return std::vector<std::uint8_t>(d.begin(), d.end());
        }
        if (use_512) {
            auto d = crypto::Sha512::hash(leaf_cert_der);
            return std::vector<std::uint8_t>(d.begin(), d.end());
        }
    }
    auto d = crypto::Sha256::hash(leaf_cert_der);
    return std::vector<std::uint8_t>(d.begin(), d.end());
}

std::optional<crypto::TlsIdentity> load_tls_identity_any(
    std::string_view cert_pem,
    std::span<const std::uint8_t> key_pem_or_der,
    const keystore::MasterKeyring* keyring) {
    // First unwrap EnvelopeV3 if key file is sealed
    std::vector<std::uint8_t> unwrapped;
    std::span<const std::uint8_t> key_bytes = key_pem_or_der;
    if (key_pem_or_der.size() >= 6 && key_pem_or_der[0] == 'F' && key_pem_or_der[1] == '3' && key_pem_or_der[2] == 3) {
        if (!keyring) return std::nullopt;
        auto pt = keyring->open(key_pem_or_der, as_bytes("fsus:tls-key:v3"));
        if (!pt) pt = keyring->open(key_pem_or_der, as_bytes(keystore::kMlDsaEnvelopeAad));
        if (!pt) return std::nullopt;
        unwrapped = std::move(*pt);
        key_bytes = unwrapped;
    }

    auto certs = crypto::load_pem_certificates(cert_pem);
    if (!certs || certs->empty()) {
        if (!unwrapped.empty()) sec::secure_zero(unwrapped);
        return std::nullopt;
    }

    // Try ML-DSA-65 RFC 9881 PKCS#8 (PEM or DER)
    if (auto dsa_kp = pqc::ml_dsa_65_parse_pkcs8(key_bytes)) {
        crypto::TlsIdentity id{};
        id.key_type = crypto::TlsKeyType::MlDsa65;
        std::memcpy(id.private_key.data(), dsa_kp->seed.data(), 32);
        id.extended_private_key.assign(dsa_kp->sk.data(), dsa_kp->sk.data() + dsa_kp->sk.size());
        auto pre_ctx = std::make_shared<pqc::MlDsa65SigningContext>();
        if (pre_ctx->init_from_sk(dsa_kp->sk.cspan())) {
            id.preexpanded_mldsa65 = std::move(pre_ctx);
        }
        id.cert_chain_der = std::move(*certs);
        id.tls13_cert_handshake_msg = crypto::encode_tls13_certificate_message(id.cert_chain_der);
        if (!unwrapped.empty()) sec::secure_zero(unwrapped);
        return id;
    }

    // Fallback to P-256 / Ed25519
    auto classical = crypto::load_tls_identity_pem(cert_pem, key_bytes);
    if (!unwrapped.empty()) sec::secure_zero(unwrapped);
    return classical;
}

crypto::TlsIdentity generate_self_signed_mldsa65_identity(
    std::string_view common_name,
    std::span<const std::string_view> dns_sans,
    std::span<const std::array<std::uint8_t, 4>> ipv4_sans) {
    auto kp = pqc::ml_dsa_65_keygen();

    // AlgorithmIdentifier: SEQUENCE { OID 2.16.840.1.101.3.4.3.18 } (no NULL per RFC 9881)
    auto alg_id = der_wrap(0x30u, der_wrap(0x06u, kOidMlDsa65));

    // Name: SEQUENCE { SET { SEQUENCE { OID CN, UTF8String cn } } }
    std::vector<std::uint8_t> cn_seq_body;
    {
        auto o = der_wrap(0x06u, kOidCommonName);
        auto v = der_wrap(0x0Cu, as_bytes(common_name));
        cn_seq_body.insert(cn_seq_body.end(), o.begin(), o.end());
        cn_seq_body.insert(cn_seq_body.end(), v.begin(), v.end());
    }
    auto name_der = der_wrap(0x30u, der_wrap(0x31u, der_wrap(0x30u, cn_seq_body)));

    // Validity: 2025-01-01 .. 2035-01-01
    std::vector<std::uint8_t> val_body;
    {
        auto nb = der_wrap(0x17u, as_bytes("250101000000Z"));
        auto na = der_wrap(0x17u, as_bytes("350101000000Z"));
        val_body.insert(val_body.end(), nb.begin(), nb.end());
        val_body.insert(val_body.end(), na.begin(), na.end());
    }
    auto validity_der = der_wrap(0x30u, val_body);

    // SPKI (RFC 9881)
    auto spki_der = pqc::ml_dsa_65_encode_spki(kp.pk);

    // Extensions: BasicConstraints (CA:TRUE), KeyUsage (digitalSignature | keyCertSign), SAN
    std::vector<std::uint8_t> exts_list;
    {
        // BasicConstraints critical=TRUE, cA=TRUE
        const std::array<std::uint8_t, 3> bool_true = {0x01, 0x01, 0xFF};
        auto bc_val = der_wrap(0x30u, bool_true);
        std::vector<std::uint8_t> ext_b;
        auto eo = der_wrap(0x06u, kOidExtBasicConstr);
        auto ev = der_wrap(0x04u, bc_val);
        ext_b.insert(ext_b.end(), eo.begin(), eo.end());
        ext_b.insert(ext_b.end(), bool_true.begin(), bool_true.end());
        ext_b.insert(ext_b.end(), ev.begin(), ev.end());
        auto e = der_wrap(0x30u, ext_b);
        exts_list.insert(exts_list.end(), e.begin(), e.end());
    }
    {
        // KeyUsage: digitalSignature (bit 0) + keyCertSign (bit 5) = 0x84 with 2 unused bits
        const std::array<std::uint8_t, 2> ku_bits = {0x02, 0x84};
        auto ku_val = der_wrap(0x03u, ku_bits);
        std::vector<std::uint8_t> ext_b;
        auto eo = der_wrap(0x06u, kOidExtKeyUsage);
        auto ev = der_wrap(0x04u, ku_val);
        ext_b.insert(ext_b.end(), eo.begin(), eo.end());
        ext_b.insert(ext_b.end(), ev.begin(), ev.end());
        auto e = der_wrap(0x30u, ext_b);
        exts_list.insert(exts_list.end(), e.begin(), e.end());
    }
    {
        // SubjectAltName
        std::vector<std::uint8_t> san_items;
        auto add_dns = [&](std::string_view d) {
            auto item = der_wrap(0x82u, as_bytes(d));
            san_items.insert(san_items.end(), item.begin(), item.end());
        };
        auto add_ip4 = [&](const std::array<std::uint8_t, 4>& ip) {
            auto item = der_wrap(0x87u, ip);
            san_items.insert(san_items.end(), item.begin(), item.end());
        };
        if (dns_sans.empty() && ipv4_sans.empty()) {
            add_dns(common_name);
            if (common_name != "localhost") add_dns("localhost");
            add_ip4({127, 0, 0, 1});
            const std::array<std::uint8_t, 16> ip6_lo = {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1};
            auto item6 = der_wrap(0x87u, ip6_lo);
            san_items.insert(san_items.end(), item6.begin(), item6.end());
        } else {
            for (auto d : dns_sans) add_dns(d);
            for (const auto& ip : ipv4_sans) add_ip4(ip);
        }
        auto san_val = der_wrap(0x30u, san_items);
        std::vector<std::uint8_t> ext_b;
        auto eo = der_wrap(0x06u, kOidExtSan);
        auto ev = der_wrap(0x04u, san_val);
        ext_b.insert(ext_b.end(), eo.begin(), eo.end());
        ext_b.insert(ext_b.end(), ev.begin(), ev.end());
        auto e = der_wrap(0x30u, ext_b);
        exts_list.insert(exts_list.end(), e.begin(), e.end());
    }
    auto exts_field = der_wrap(0xA3u, der_wrap(0x30u, exts_list));

    // Random positive 16-byte serial number
    std::array<std::uint8_t, 16> serial{};
    drbg::fill_random(serial);
    serial[0] = static_cast<std::uint8_t>((serial[0] & 0x7Fu) | 0x01u);

    std::vector<std::uint8_t> tbs_body;
    const std::array<std::uint8_t, 3> ver_v3 = {0x02, 0x01, 0x02};
    auto ver_field = der_wrap(0xA0u, ver_v3);
    auto ser_field = der_wrap(0x02u, serial);
    tbs_body.insert(tbs_body.end(), ver_field.begin(), ver_field.end());
    tbs_body.insert(tbs_body.end(), ser_field.begin(), ser_field.end());
    tbs_body.insert(tbs_body.end(), alg_id.begin(), alg_id.end());
    tbs_body.insert(tbs_body.end(), name_der.begin(), name_der.end());
    tbs_body.insert(tbs_body.end(), validity_der.begin(), validity_der.end());
    tbs_body.insert(tbs_body.end(), name_der.begin(), name_der.end());
    tbs_body.insert(tbs_body.end(), spki_der.begin(), spki_der.end());
    tbs_body.insert(tbs_body.end(), exts_field.begin(), exts_field.end());
    auto tbs_der = der_wrap(0x30u, tbs_body);

    auto pre_ctx = std::make_shared<pqc::MlDsa65SigningContext>();
    const bool pre_ok = pre_ctx->init_from_sk(kp.sk.cspan());
    std::array<std::uint8_t, pqc::kMlDsa65SigBytes> sig{};
    if (pre_ok) {
        (void)pre_ctx->sign_hedged(tbs_der, sig, {}, true);
    } else {
        sig = pqc::ml_dsa_65_sign(kp.sk.cspan(), tbs_der, {}, true);
    }
    auto sig_bits = der_bitstring(sig);

    std::vector<std::uint8_t> cert_body;
    cert_body.insert(cert_body.end(), tbs_der.begin(), tbs_der.end());
    cert_body.insert(cert_body.end(), alg_id.begin(), alg_id.end());
    cert_body.insert(cert_body.end(), sig_bits.begin(), sig_bits.end());
    auto cert_der = der_wrap(0x30u, cert_body);

    crypto::TlsIdentity id{};
    id.key_type = crypto::TlsKeyType::MlDsa65;
    std::memcpy(id.private_key.data(), kp.seed.data(), 32);
    id.extended_private_key.assign(kp.sk.data(), kp.sk.data() + kp.sk.size());
    if (pre_ok) id.preexpanded_mldsa65 = std::move(pre_ctx);
    id.cert_chain_der.push_back(std::move(cert_der));
    id.tls13_cert_handshake_msg = crypto::encode_tls13_certificate_message(id.cert_chain_der);
    return id;
}

std::size_t sign_tls_cert_verify_into(
    const crypto::TlsIdentity& id,
    std::span<const std::uint8_t> cv_input,
    std::span<std::uint8_t> out_sig,
    std::uint16_t& out_sig_scheme) {
    if (id.key_type == crypto::TlsKeyType::MlDsa65) {
        out_sig_scheme = kSigMlDsa65;
        if (out_sig.size() < pqc::kMlDsa65SigBytes) return 0;
        auto sig_span = std::span<std::uint8_t, pqc::kMlDsa65SigBytes>(out_sig.data(), pqc::kMlDsa65SigBytes);
        if (id.preexpanded_mldsa65) [[likely]] {
            const auto* ctx = static_cast<const pqc::MlDsa65SigningContext*>(id.preexpanded_mldsa65.get());
            if (ctx->initialized() && ctx->sign_hedged(cv_input, sig_span, {}, false)) {
                return pqc::kMlDsa65SigBytes;
            }
        }
        if (id.extended_private_key.size() == pqc::kMlDsa65SkBytes) {
            auto sig = pqc::ml_dsa_65_sign(
                std::span<const std::uint8_t, pqc::kMlDsa65SkBytes>(id.extended_private_key.data(), pqc::kMlDsa65SkBytes),
                cv_input, {}, false);
            std::memcpy(out_sig.data(), sig.data(), pqc::kMlDsa65SigBytes);
            return pqc::kMlDsa65SigBytes;
        }
        auto kp = pqc::ml_dsa_65_keygen_internal(id.private_key);
        auto sig = pqc::ml_dsa_65_sign(kp.sk.cspan(), cv_input, {}, false);
        std::memcpy(out_sig.data(), sig.data(), pqc::kMlDsa65SigBytes);
        return pqc::kMlDsa65SigBytes;
    }
    if (id.key_type == crypto::TlsKeyType::Ed25519) {
        out_sig_scheme = kSigEd25519;
        if (out_sig.size() < 64) return 0;
        auto sig = crypto::ed25519_sign(id.private_key, cv_input);
        std::memcpy(out_sig.data(), sig.data(), 64);
        return 64;
    }
    out_sig_scheme = kSigEcdsaP256Sha256;
    auto der = crypto::p256_sign_der(id.private_key, cv_input);
    if (der.size() > out_sig.size()) return 0;
    std::memcpy(out_sig.data(), der.data(), der.size());
    return der.size();
}

std::vector<std::uint8_t> sign_tls_cert_verify(
    const crypto::TlsIdentity& id,
    std::span<const std::uint8_t> cv_input,
    std::uint16_t& out_sig_scheme) {
    std::array<std::uint8_t, pqc::kMlDsa65SigBytes> buf{};
    const std::size_t n = sign_tls_cert_verify_into(id, cv_input, buf, out_sig_scheme);
    return std::vector<std::uint8_t>(buf.data(), buf.data() + n);
}

} // namespace fsus::tls
